#pragma once

#include "gp_core.hpp"
#include "gp_shaders_dxbc.hpp"
#include "gp_vram.hpp"

#include <atomic>
#include <chrono>
#include <d3d11.h>
#include <dxgi.h>
#include <dxgi1_3.h>
#include <immintrin.h>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace csp_turbo::gp {

// ============================================================================
// Abstract Tile Data Source (Implemented by CspTileDataSource & Headless Mocks)
// ============================================================================

struct TileReadMeta {
    TileIdentity id{};
    bool         uniform      = false;
    uint32_t     uniform_bgra = 0u;
    bool         all_opaque   = false;
    bool         all_empty    = false;
};

struct MaskReadMeta {
    TileIdentity id{};
    bool         uniform   = false;
    uint8_t      uniform_a = 0u;
};

struct TileDataSource {
    // Fast lock-free identity check on UI thread (returns true if tile currently has pixels or def_fill)
    virtual bool peek_color_identity(const SurfaceDesc& sd, Lod lod, TileXY tile, TileIdentity& out_id) const noexcept = 0;
    virtual bool peek_mask_identity(const SurfaceDesc& sd, Lod lod, TileXY tile, TileIdentity& out_id) const noexcept = 0;

    // Thread-safe (fork-join worker callable): reads & packs one 256x256 tile into BGRA32 (or A8 mask),
    // automatically box-downsampling from Level-0 if lod > 0 and CSP's mip tile is dirty/missing!
    virtual bool read_color_tile(
        const SurfaceDesc& sd, Lod lod, TileXY tile,
        uint32_t* dst_bgra, uint32_t dst_stride_px,
        TileReadMeta& out_meta
    ) noexcept = 0;

    virtual bool read_mask_tile(
        const SurfaceDesc& sd, Lod lod, TileXY tile,
        uint8_t* dst_a8, uint32_t dst_stride,
        MaskReadMeta& out_meta
    ) noexcept = 0;

    // Residency state of one color tile (I-LAZY-OCC). Eager CSP surfaces are Ready whenever they
    // have pixels; lazy surfaces (PR 1C) report Stale for dirty/unrasterized tiles at ANY LOD.
    virtual TileState tile_state(const SurfaceDesc& sd, Lod lod, TileXY tile) const noexcept {
        TileIdentity id{};
        return peek_color_identity(sd, lod, tile, id) ? TileState::Ready : TileState::Absent;
    }

    // UI-thread-only materialization of Stale tiles (I-UI-TOKEN / I-UI-ORDER). PR 1A: no-op seam;
    // eager sources never produce Stale tiles, so nothing is ever requested.
    virtual MaterializeResult materialize(const UiThreadToken& ui, std::span<const MaterializeReq> reqs) noexcept {
        (void)ui;
        MaterializeResult r{};
        r.tiles_deferred = static_cast<uint32_t>(reqs.size());
        return r;
    }

    virtual ~TileDataSource() = default;
};

// ============================================================================
// Fast AVX2 Tile Fact Analyzer (Detects uniform / empty / all-opaque in ~2 us!)
// ============================================================================

inline void analyze_bgra_tile_facts(
    const uint32_t* px, uint32_t stride_px,
    bool& out_empty, bool& out_uniform, uint32_t& out_uniform_bgra, bool& out_all_opaque
) noexcept {
    const uint32_t first = px[0];
    const __m256i v_first = _mm256_set1_epi32(static_cast<int>(first));
    const __m256i v_amask = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    __m256i v_or_a  = _mm256_setzero_si256();
    __m256i v_and_a = v_amask;
    __m256i v_diff  = _mm256_setzero_si256();

    for (uint32_t y = 0u; y < 256u; ++y) {
        const uint32_t* row = px + static_cast<size_t>(y) * stride_px;
        for (uint32_t x = 0u; x < 256u; x += 8u) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
            v_or_a  = _mm256_or_si256(v_or_a, v);
            v_and_a = _mm256_and_si256(v_and_a, v);
            v_diff  = _mm256_or_si256(v_diff, _mm256_xor_si256(v, v_first));
        }
    }
    const __m256i a_or_masked  = _mm256_and_si256(v_or_a, v_amask);
    const __m256i a_and_masked = _mm256_and_si256(v_and_a, v_amask);
    out_empty      = (_mm256_testz_si256(a_or_masked, a_or_masked) != 0);
    out_all_opaque = (_mm256_testc_si256(a_and_masked, v_amask) != 0);
    out_uniform    = (_mm256_testz_si256(v_diff, v_diff) != 0);
    out_uniform_bgra = first;
}

inline void analyze_mask_tile_facts(
    const uint8_t* px, uint32_t stride,
    bool& out_uniform, uint8_t& out_uniform_a
) noexcept {
    const uint8_t first = px[0];
    const __m256i v_first = _mm256_set1_epi8(static_cast<char>(first));
    __m256i v_diff = _mm256_setzero_si256();
    for (uint32_t y = 0u; y < 256u; ++y) {
        const uint8_t* row = px + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0u; x < 256u; x += 32u) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + x));
            v_diff = _mm256_or_si256(v_diff, _mm256_xor_si256(v, v_first));
        }
    }
    out_uniform   = (_mm256_testz_si256(v_diff, v_diff) != 0);
    out_uniform_a = first;
}

// ============================================================================
// Sparse VRAM Page Pool (Lazy-Growth Arenas + Clock-LRU + Memo + Frame Keys)
// ============================================================================

struct PoolStats {
    uint64_t color_pages_resident = 0u;
    uint64_t color_pages_uploaded = 0u;
    uint64_t color_pages_evicted  = 0u;
    uint64_t color_pages_uniform  = 0u;
    uint64_t mask_pages_resident  = 0u;
    uint64_t memo_pages_resident  = 0u;
    uint64_t memo_pages_evicted   = 0u;
    uint64_t vram_bytes_allocated = 0u;
    // E82 pose cache (live values are filled by PagePool::stats()).
    uint64_t pose_pages_resident  = 0u; // non-uniform pose pages in color slots
    uint64_t pose_pages_uniform   = 0u; // uniform / empty pose tiles stored at zero VRAM (cumulative commits)
    uint64_t poses_live           = 0u; // pose directory entries
    uint64_t pose_evictions       = 0u; // whole poses evicted (LRU / directory cap)
    uint64_t pose_commit_fail     = 0u; // pose tiles that found no slot (pool full / frozen admission)
    uint64_t pose_cap_slots       = 0u; // gpu_playback_pose3d_vram_pct of the color slot capacity
    uint64_t cel_pages_resident   = 0u; // non-uniform cel (2D / lazy / ProxyFx) pages in color slots
    // E82 pose hygiene + canonical 3D (appended; internal to one DLL generation).
    uint64_t pose_rollbacks        = 0u; // new poses removed whole after a partial commit (I-POSE-WHOLE)
    uint64_t pose_orphans          = 0u; // pose slots found with no PoseRec (released; expected 0)
    uint64_t canon_slots_live      = 0u; // canonical 3D tile pages in color slots
    uint64_t canon_spaces_live     = 0u; // canonical spaces in the directory
    uint64_t canon_rects_committed = 0u; // canonical rects uploaded (strips + aprons)
    uint64_t canon_commit_fail     = 0u; // canonical rects that found no slot
    uint64_t canon_cap_slots       = 0u; // dedicated canonical 3D cap (separate from pose_cap_slots)
};

// E82 pose cache (Section 4.9): each color slot holds a cel page, a pose page or a canonical 3D tile.
// Cel and Canon slots may be evicted one at a time; Pose slots only leave with their whole pose (I-POSE-WHOLE).
enum class SlotClass : uint8_t { Cel = 0u, Pose = 1u, Canon = 2u };

class PagePool final : public PageResolver {
public:
    static constexpr uint32_t kMaxSrcArenas    = 4u;
    static constexpr uint32_t kTilesPerSlice   = 64u;   // 8x8 tiles inside 2048x2048 slice
    static constexpr uint64_t kColorSliceBytes = 16ULL * 1024ULL * 1024ULL; // 2048x2048x4
    static constexpr uint64_t kMaskSliceBytes  =  4ULL * 1024ULL * 1024ULL; // 2048x2048x1

    struct PageKey {
        uint64_t surface_key = 0ULL;
        uint8_t  lod         = 0u;
        uint8_t  is_mask     = 0u;
        int16_t  tx          = 0;
        int16_t  ty          = 0;
        bool operator==(const PageKey& o) const noexcept {
            return surface_key == o.surface_key && lod == o.lod && is_mask == o.is_mask &&
                   tx == o.tx && ty == o.ty;
        }
    };
    struct PageKeyHash {
        size_t operator()(const PageKey& k) const noexcept {
            uint64_t h = k.surface_key ^ (static_cast<uint64_t>(k.lod) << 56) ^
                         (static_cast<uint64_t>(k.is_mask) << 48) ^
                         (static_cast<uint64_t>(static_cast<uint16_t>(k.ty)) << 16) ^
                         static_cast<uint16_t>(k.tx);
            h ^= (h >> 33); h *= 0xFF51AFD7ED558CCDULL; h ^= (h >> 33);
            return static_cast<size_t>(h);
        }
    };

    struct RelaxedFrameStamp {
        std::atomic<uint64_t> val{ 0ULL };
        RelaxedFrameStamp() noexcept = default;
        explicit RelaxedFrameStamp(uint64_t v) noexcept : val(v) {}
        RelaxedFrameStamp(const RelaxedFrameStamp& o) noexcept : val(o.val.load(std::memory_order_relaxed)) {}
        RelaxedFrameStamp& operator=(const RelaxedFrameStamp& o) noexcept {
            val.store(o.val.load(std::memory_order_relaxed), std::memory_order_relaxed);
            return *this;
        }
        RelaxedFrameStamp& operator=(uint64_t v) noexcept {
            val.store(v, std::memory_order_relaxed);
            return *this;
        }
        uint64_t load() const noexcept { return val.load(std::memory_order_relaxed); }
        void touch(uint64_t f) noexcept {
            if (val.load(std::memory_order_relaxed) != f) {
                val.store(f, std::memory_order_relaxed);
            }
        }
    };

    struct ColorSlot {
        PageRef           ref = PageRef::transparent();
        PageKey           key{};
        TileIdentity      id{};
        uint64_t          id_hash     = 0ULL;
        RelaxedFrameStamp last_frame{};
        uint32_t          solid_bgra  = 0u;
        bool              occupied    = false;
        bool              all_opaque  = false;
        bool              is_uniform  = false;
        bool              is_empty    = false;
        SlotClass         klass       = SlotClass::Cel; // E82 pose cache: owner class (Section 4.9 floors)
        ContentKey        content{};                    // pose pages: 128-bit hash of the committed pixels (audit)
        CanonCover        cover{};                      // canonical tiles: written coverage (I-CANON-COVER)
        uint32_t          canon_serial = 0u;            // canonical tiles: bumped on every write (id_hash input)
        bool              canon_opaque = false;         // canonical tiles: every write so far was opaque
        uint64_t          canon_pin    = 0ULL;          // canonical tiles: pin epoch of the last paint that needed it
        uint64_t          px_hash      = 0ULL;          // cel pages of lazy surfaces: content hash of the resident pixels
    };

    // E82 pose cache: one directory entry per resident pose (UI thread mutates; workers find + touch last_frame).
    struct PoseRec {
        uint64_t              page_key   = 0ULL;
        uint64_t              stable_key = 0ULL;
        uint64_t              pose_key   = 0ULL;
        RelaxedFrameStamp     last_frame{};   // touched by compile workers (relaxed atomic), read on the UI thread
        std::vector<uint32_t> slots;          // color slot indices (slot.key is verified before freeing: a cel may steal one)
        std::vector<PageKey>  uniform_keys;   // zero-VRAM uniform / empty tiles of this pose
        bool                  canon = false;  // canonical space: slots is a superset (verified by key on use)
    };

    struct MaskSlot {
        PageRef           ref = PageRef::transparent();
        PageKey           key{};
        TileIdentity      id{};
        uint64_t          id_hash    = 0ULL;
        RelaxedFrameStamp last_frame{};
        uint8_t           uniform_a  = 0u;
        bool              occupied   = false;
        bool              is_uniform = false;
    };

    struct MemoSlot {
        PageRef           ref = PageRef::transparent();
        ContentKey        key{};
        RelaxedFrameStamp last_frame{}; // recency (find_memo / pin / reserve)
        RelaxedFrameStamp pin_frame{};  // I-MEMO-PIN: read or reserved by the plan being merged (never evicted)
        bool              occupied   = false;
        bool              committed  = false;
        bool              ephemeral  = false;  // resample output: recycled first, promoted when read in a later frame
        uint64_t          born_frame = 0ULL;
    };

    // Arena step of the fixed reservation order (I-VRAM-ORDER): the pool only ever sizes itself from the
    // headroom left after the FrameWindow and LUT reservations.
    void bind_device(ID3D11Device* dev, ID3D11DeviceContext* ctx, VramLedger* ledger, uint64_t arena_headroom,
                     uint32_t memo_share_pct = kDefaultMemoSharePct) noexcept {
        dev_ = dev;
        ctx_ = ctx;
        led_ = ledger ? ledger : &null_ledger_;
        set_arena_headroom(arena_headroom, memo_share_pct);
    }

    static constexpr uint64_t kLargeHeadroomBytes  = 1024ULL << 20;
    static constexpr uint64_t kLargeMemoCapBytes   = 384ULL << 20;
    static constexpr uint32_t kDefaultMemoSharePct = 33u;
    static constexpr uint32_t kMinMemoSharePct     = 15u;
    static constexpr uint32_t kMaxMemoSharePct     = 60u;
    static constexpr uint32_t clamp_memo_share_pct(uint32_t pct) noexcept {
        return (pct < kMinMemoSharePct) ? kMinMemoSharePct : ((pct > kMaxMemoSharePct) ? kMaxMemoSharePct : pct);
    }

    // Recompute arena growth caps from a new headroom. Never shrinks an arena that is already allocated
    // (no mid-session shrinking); a lower cap only stops future growth. The memo arena is one texture array
    // allocated at its full cap on first use, so a new memo_share_pct takes effect at the next engine init.
    void set_arena_headroom(uint64_t arena_headroom, uint32_t memo_share_pct = kDefaultMemoSharePct) noexcept {
        arena_headroom_ = arena_headroom;
        memo_share_pct_ = clamp_memo_share_pct(memo_share_pct);
        // gpu_playback_memo_share_pct (default 33 = exactly one third) of headroom to memo when headroom >= 256 MB
        // (heavy keyframed resample bursts + prefix saves without strip bisection), three quarters of that share
        // below 256 MB (33 -> exactly one quarter), clamped to 32..512 MB; ~6% to masks.
        const uint64_t big_share = (memo_share_pct_ == kDefaultMemoSharePct)
            ? (arena_headroom / 3ULL)
            : (arena_headroom * memo_share_pct_) / 100ULL;
        const uint64_t small_share = (memo_share_pct_ == kDefaultMemoSharePct)
            ? (arena_headroom / 4ULL)
            : (arena_headroom * memo_share_pct_ * 3ULL) / 400ULL;
        const uint64_t memo_share = (arena_headroom >= (256ULL << 20)) ? big_share : small_share;
        // Large (GPU-sized) budgets: resample outputs recycle as ephemeral slots, so Memo never needs more than
        // kLargeMemoCapBytes; the rest of a 2-3 GB headroom goes to the Color pool (Cel + Pose + Canon).
        const uint64_t memo_hi    = (arena_headroom >= kLargeHeadroomBytes) ? kLargeMemoCapBytes : (512ULL << 20);
        const uint64_t memo_cap   = std::clamp<uint64_t>(memo_share, 32ULL << 20, memo_hi);
        const uint64_t mask_cap = std::clamp<uint64_t>(arena_headroom / 16ULL, 8ULL << 20, 64ULL << 20);
        // Remaining headroom goes to the source color arenas (4 arenas: 4, 16, 32, rest slices)
        const uint64_t src_cap  = std::max<uint64_t>(32ULL << 20,
            (arena_headroom > memo_cap + mask_cap) ? (arena_headroom - memo_cap - mask_cap) : 0ULL);
        uint32_t memo_s = static_cast<uint32_t>(std::max<uint64_t>(2ULL, memo_cap / kColorSliceBytes));
        uint32_t mask_s = static_cast<uint32_t>(std::max<uint64_t>(2ULL, mask_cap / kMaskSliceBytes));
        uint32_t src_s  = static_cast<uint32_t>(std::max<uint64_t>(2ULL, src_cap / kColorSliceBytes));
        if (memo_tex_) memo_s = std::max<uint32_t>(memo_s, memo_max_slices_);
        if (mask_tex_) mask_s = std::max<uint32_t>(mask_s, mask_max_slices_);
        uint32_t src_alloc = 0u;
        for (uint32_t a = 0u; a < kMaxSrcArenas; ++a) src_alloc += src_arena_slices_[a];
        src_s = std::max<uint32_t>(src_s, src_alloc);
        memo_max_slices_      = memo_s;
        mask_max_slices_      = mask_s;
        src_max_slices_total_ = src_s;
    }

    uint64_t arena_headroom() const noexcept { return arena_headroom_; }
    uint32_t src_slice_cap()  const noexcept { return src_max_slices_total_; }
    uint32_t memo_slice_cap() const noexcept { return memo_max_slices_; }
    uint32_t memo_slot_cap()  const noexcept { return memo_max_slices_ * kTilesPerSlice; }
    uint32_t memo_share_pct() const noexcept { return memo_share_pct_; }
    uint32_t mask_slice_cap() const noexcept { return mask_max_slices_; }

    void begin_frame(const SurfaceTable* surfaces, const TileDataSource* src, uint64_t frame_no) noexcept {
        cur_surfaces_ = surfaces;
        cur_src_      = src;
        cur_frame_    = frame_no;
    }

    // Must be called on the D3D11 owner thread BEFORE spawning parallel compile_frame workers
    // so workers never lazily create D3D11 memo textures off-thread!
    void prepare_parallel_compile(bool need_memo) noexcept {
        if (need_memo) {
            ensure_memo_arena();
        }
    }

    // Frame keys are window-relative (I-WINDOW): one key per FrameWindow tile slot. A new grid (LOD,
    // canvas size or allocation) re-creates them; an origin shift invalidates them all, since every
    // slot now maps to a different canvas tile.
    void set_frame_window(const FrameWindow& fw) {
        const bool new_grid = fw.lod != frame_win_.lod || fw.canvas_w_lod != frame_win_.canvas_w_lod ||
                              fw.canvas_h_lod != frame_win_.canvas_h_lod ||
                              fw.tiles_x != frame_win_.tiles_x || fw.tiles_y != frame_win_.tiles_y;
        if (new_grid) {
            frame_keys_.assign(static_cast<size_t>(std::max<int32_t>(0, fw.tiles_x * fw.tiles_y)), ContentKey{});
        } else if (fw.t0 != frame_win_.t0) {
            invalidate_frame_keys();
        }
        frame_win_ = fw;
    }

    const FrameWindow& frame_window() const noexcept { return frame_win_; }

    void invalidate_frame_keys() noexcept {
        std::fill(frame_keys_.begin(), frame_keys_.end(), ContentKey{});
    }

    void invalidate_frame_tiles(Lod lod, int32_t tx0, int32_t ty0, int32_t tx1, int32_t ty1) noexcept {
        if (lod != frame_win_.lod || frame_keys_.empty() || tx1 <= tx0 || ty1 <= ty0) return;
        const int32_t rx0 = std::clamp<int32_t>(tx0 - frame_win_.t0.x, 0, frame_win_.tiles_x);
        const int32_t ry0 = std::clamp<int32_t>(ty0 - frame_win_.t0.y, 0, frame_win_.tiles_y);
        const int32_t rx1 = std::clamp<int32_t>(tx1 - frame_win_.t0.x, rx0, frame_win_.tiles_x);
        const int32_t ry1 = std::clamp<int32_t>(ty1 - frame_win_.t0.y, ry0, frame_win_.tiles_y);
        for (int32_t ry = ry0; ry < ry1; ++ry) {
            const size_t row = static_cast<size_t>(ry) * static_cast<size_t>(frame_win_.tiles_x);
            for (int32_t rx = rx0; rx < rx1; ++rx) {
                frame_keys_[row + static_cast<size_t>(rx)] = ContentKey{};
            }
        }
    }

    void record_frame_tile_key(TileXY tile, ContentKey key) noexcept {
        const int32_t rx = static_cast<int32_t>(tile.x) - frame_win_.t0.x;
        const int32_t ry = static_cast<int32_t>(tile.y) - frame_win_.t0.y;
        if (rx >= 0 && ry >= 0 && rx < frame_win_.tiles_x && ry < frame_win_.tiles_y) {
            frame_keys_[static_cast<size_t>(ry) * static_cast<size_t>(frame_win_.tiles_x) + static_cast<size_t>(rx)] = key;
        }
    }

    bool frame_tile_matches(TileXY tile, Lod lod, ContentKey root_key) const noexcept override {
        if (lod != frame_win_.lod || root_key.empty()) return false;
        const int32_t rx = static_cast<int32_t>(tile.x) - frame_win_.t0.x;
        const int32_t ry = static_cast<int32_t>(tile.y) - frame_win_.t0.y;
        if (rx < 0 || ry < 0 || rx >= frame_win_.tiles_x || ry >= frame_win_.tiles_y) return false;
        return frame_keys_[static_cast<size_t>(ry) * static_cast<size_t>(frame_win_.tiles_x) + static_cast<size_t>(rx)] == root_key;
    }

    static uint64_t hash_identity(const TileIdentity& id) noexcept {
        uint64_t h = reinterpret_cast<uintptr_t>(id.te) ^ (id.tb_ptr * 0x9E3779B97F4A7C15ULL);
        h ^= (id.tb_ctrl * 0xBF58476D1CE4E5B9ULL) ^ (id.epoch * 0x94D049BB133111EBULL) ^ id.format_sig;
        h ^= (h >> 33); h *= 0xFF51AFD7ED558CCDULL; h ^= (h >> 33);
        return h ? h : 1ULL;
    }

    // I-LAZY-OCC: a CspLazy tile that is dirty / unrasterized (or not yet ensured this frame) is Stale at
    // ANY LOD: the compiler marks the tile inexact and records a MaterializeReq. The last resident pixels
    // are still used for display (never occlusion-culled) until the UI thread materializes the tile.
    TileState lazy_tile_state(SurfaceId sid, Lod lod, TileXY tile) const noexcept {
        if (!cur_surfaces_ || !cur_src_) return TileState::Ready;
        const SurfaceDesc* sd = cur_surfaces_->get(sid);
        if (!sd || !sd->is_lazy()) return TileState::Ready;
        return cur_src_->tile_state(*sd, lod, tile);
    }

    // Check if (sid, lod, tile) is resident and valid against live TileIdentity!
    TilePageFacts resolve_color(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept override {
        const SurfaceDesc* sd = cur_surfaces_ ? cur_surfaces_->get(sid) : nullptr;
        // E82 canonical 3D: resident tile -> Ready page; absent -> transparent Ready (I-CANON-COVER guarantees no visible
        // pixel maps to one). Never sets missing_want: nothing is streamed.
        if (sd && sd->is_canon()) return resolve_color_canon(*sd, want_lod, tile);
        // E82 pose cache (I-POSE-NOSTREAM / I-POSE-NOHOLE): exact pose page, or Stale with the last good pose.
        // Never sets missing_want, so the compiler never emits a StreamWant for a pose surface.
        if (sd && sd->is_pose_keyed()) return resolve_color_pose(*sd, want_lod, tile);
        // CspLazy Stale tiles: look up the last resident VRAM/uniform page by PageKey BEFORE probing live
        // TileIdentity (CSP clears bit 28 / frees tile blocks before EnsureRendered runs, so live_id mismatches
        // or peek_color_identity() returns false). Never flash transparent holes on deferred lazy tiles!
        if (sd && sd->is_lazy() && lazy_tile_state(sid, want_lod, tile) == TileState::Stale) {
            return resolve_color_stale_resident(*sd, want_lod, tile);
        }
        TilePageFacts out = resolve_color_resident(sid, want_lod, tile);
        // PR 3B (PagePool-first): a ProxyFx page is valid iff its TileIdentity(ProxyFx) matches (zero CSP calls).
        // A miss is Stale (never streamed: only the UI-thread CompositeLayerFx materialize produces its pixels).
        if (sd && sd->is_proxy_fx()) {
            if (out.missing_want) {
                out.state            = TileState::Stale;
                out.missing_want     = false;
                out.missing_resident = true; // its page was evicted after the materialize pass saw it: a hole, not "slightly old"
                out.is_opaque        = false;
            }
            return out;
        }
        return out;
    }

    TilePageFacts resolve_mask(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept override {
        const SurfaceDesc* sd = cur_surfaces_ ? cur_surfaces_->get(sid) : nullptr;
        if (sd && sd->is_lazy() && lazy_tile_state(sid, want_lod, tile) == TileState::Stale) {
            return resolve_mask_stale_resident(*sd, want_lod, tile);
        }
        return resolve_mask_resident(sid, want_lod, tile);
    }

    // PR 3B: UI-thread PagePool-first probe (between frames, no workers): is the exact page for `id` resident?
    bool color_resident(const SurfaceDesc& sd, Lod lod, TileXY tile, const TileIdentity& id) const noexcept {
        const PageKey pk{ sd.stable_key, lod.k, 0u, tile.x, tile.y };
        if (!color_map_.empty()) {
            auto it = color_map_.find(pk);
            if (it != color_map_.end()) {
                const ColorSlot& cs = color_slots_[it->second];
                if (cs.occupied && cs.id == id) return true;
            }
        }
        if (!uniform_map_.empty()) {
            auto itu = uniform_map_.find(pk);
            if (itu != uniform_map_.end() && itu->second.id == id) return true;
        }
        return false;
    }

    // ---- E82 pose cache (Section 4.13). UI thread only, no compile worker running (I-UI-ORDER). ----
    static constexpr uint32_t kMinPoseVramPct  = 10u, kMaxPoseVramPct  = 90u,    kDefaultPoseVramPct  = 50u;
    static constexpr uint32_t kMinPoseMaxPoses = 64u, kMaxPoseMaxPoses = 16384u, kDefaultPoseMaxPoses = 2048u;

    static PageKey pose_page_pk(const SurfaceDesc& sd, Lod lod, TileXY tile) noexcept {
        return PageKey{ pose_page_key(sd.stable_key, sd.pose_key), lod.k, 0u, tile.x, tile.y };
    }

    // Is the exact page of this pose tile resident? No LRU touch.
    bool pose_color_resident(const SurfaceDesc& sd, Lod lod, TileXY tile) const noexcept {
        if (!sd.is_pose_keyed()) return false;
        const TileIdentity id = pose_tile_identity(sd, lod, tile);
        TilePageFacts f{};
        return try_hit_color_key(pose_page_pk(sd, lod, tile), &id, false, f);
    }

    // Audit (Section 4.8): the content hash stored with the resident pose page.
    bool pose_content(const SurfaceDesc& sd, Lod lod, TileXY tile, ContentKey& out) const noexcept {
        out = ContentKey{};
        if (!sd.is_pose_keyed()) return false;
        const TileIdentity id = pose_tile_identity(sd, lod, tile);
        const PageKey pk = pose_page_pk(sd, lod, tile);
        if (!color_map_.empty()) {
            auto it = color_map_.find(pk);
            if (it != color_map_.end()) {
                const ColorSlot& cs = color_slots_[it->second];
                if (cs.occupied && cs.klass == SlotClass::Pose && cs.id == id) { out = cs.content; return true; }
            }
        }
        if (!uniform_map_.empty()) {
            auto itu = uniform_map_.find(pk);
            if (itu != uniform_map_.end() && itu->second.pose && itu->second.id == id) { out = itu->second.content; return true; }
        }
        return false;
    }

    // I-POSE-UI: commit one pose tile read right after EnsureRendered. Uniform / empty tiles cost no VRAM.
    // allow_evict_pose = false (frozen admission): free room only, never evicts another pose.
    bool commit_pose_color_tile(const SurfaceDesc& sd, Lod lod, TileXY tile, const TileReadMeta& meta,
                                const uint32_t* bgra_256x256, ContentKey content, bool allow_evict_pose) noexcept {
        if (!sd.is_pose_keyed() || !bgra_256x256) return false;
        const uint64_t pgk = pose_page_key(sd.stable_key, sd.pose_key);
        const PageKey pk{ pgk, lod.k, 0u, tile.x, tile.y };
        const TileIdentity id = pose_tile_identity(sd, lod, tile);
        const bool known = pose_dir_.find(pgk) != pose_dir_.end();
        PoseRec* rec = find_or_add_pose(pgk, sd, allow_evict_pose);
        if (!rec) { ++stats_.pose_commit_fail; return false; }
        rec->last_frame = cur_frame_;
        // I-POSE-WHOLE (Section 4.3): the pose this commit created leaves whole (never a partial pose in the directory).
        auto rollback = [&]() noexcept {
            if (known) return;
            if (pose_dir_.find(pgk) != pose_dir_.end()) { evict_pose_impl(pgk, false); ++stats_.pose_rollbacks; }
        };

        if (meta.all_empty || meta.uniform) {
            auto it_old = color_map_.find(pk);
            if (it_old != color_map_.end()) {
                const uint32_t old_idx = it_old->second;
                release_color_slot(old_idx);
                auto& sl = rec->slots;
                sl.erase(std::remove(sl.begin(), sl.end(), old_idx), sl.end());
            }
            UniformEntry ue{};
            ue.id           = id;
            ue.uniform_bgra = meta.all_empty ? 0u : meta.uniform_bgra;
            ue.id_hash      = pose_uniform_pixel_hash(meta.all_empty, ue.uniform_bgra);
            ue.all_empty    = meta.all_empty;
            ue.all_opaque   = !meta.all_empty && ((meta.uniform_bgra >> 24) == 255u);
            ue.pose         = true;
            ue.content      = content;
            const bool fresh = (uniform_map_.find(pk) == uniform_map_.end());
            try {
                uniform_map_[pk] = ue;
                if (fresh) rec->uniform_keys.push_back(pk);
            } catch (...) {
                if (fresh) uniform_map_.erase(pk);
                ++stats_.pose_commit_fail;
                rollback();
                return false;
            }
            ++stats_.color_pages_uniform;
            ++stats_.pose_pages_uniform;
            return true;
        }

        uniform_map_.erase(pk);
        uint32_t slot_idx = UINT32_MAX;
        auto it = color_map_.find(pk);
        if (it != color_map_.end() && color_slots_[it->second].occupied) {
            slot_idx = it->second;
        } else {
            slot_idx = alloc_color_slot(SlotClass::Pose, allow_evict_pose);
            if (slot_idx == UINT32_MAX) { ++stats_.pose_commit_fail; rollback(); return false; }
        }
        ColorSlot& cs = color_slots_[slot_idx];
        if (!upload_color_slot(cs, bgra_256x256)) {
            if (cs.occupied) {
                release_color_slot(slot_idx);
                auto& sl = rec->slots;
                sl.erase(std::remove(sl.begin(), sl.end(), slot_idx), sl.end());
            }
            ++stats_.pose_commit_fail;
            rollback();
            return false;
        }
        if (!cs.occupied) {
            try {
                rec->slots.push_back(slot_idx);
                color_map_[pk] = slot_idx;
            } catch (...) {
                ++stats_.pose_commit_fail;
                rollback();
                return false;
            }
            ++stats_.color_pages_resident;
            ++pose_slots_live_;
        } else {
            try {
                color_map_[pk] = slot_idx;
            } catch (...) {
                ++stats_.pose_commit_fail;
                rollback();
                return false;
            }
        }
        cs.occupied   = true;
        cs.klass      = SlotClass::Pose;
        cs.key        = pk;
        cs.id         = id;
        cs.content    = content;
        cs.id_hash    = content.empty() ? hash_identity(id) : pose_content_pixel_hash(content);
        cs.last_frame = cur_frame_;
        cs.all_opaque = meta.all_opaque;
        cs.is_uniform = false;
        cs.is_empty   = false;
        ++stats_.color_pages_uploaded;
        return true;
    }

    void set_pose_limits(uint32_t vram_pct, uint32_t max_poses) noexcept {
        pose_cap_pct_ = std::clamp<uint32_t>(vram_pct, kMinPoseVramPct, kMaxPoseVramPct);
        max_poses_    = std::clamp<uint32_t>(max_poses, kMinPoseMaxPoses, kMaxPoseMaxPoses);
    }
    uint32_t pose_cap_pct()   const noexcept { return pose_cap_pct_; }
    uint32_t pose_max_poses() const noexcept { return max_poses_; }
    // Color slot capacity at the current headroom (allocated or not) and the class split of Section 4.9.
    uint32_t color_slot_capacity() const noexcept {
        return std::max<uint32_t>(static_cast<uint32_t>(color_slots_.size()), src_max_slices_total_ * kTilesPerSlice);
    }
    uint32_t pose_cap_slots()   const noexcept { return static_cast<uint32_t>((static_cast<uint64_t>(color_slot_capacity()) * pose_cap_pct_) / 100u); }
    uint32_t pose_floor_slots() const noexcept { return pose_cap_slots() / 2u; }
    // Canonical 3D has its own cap (never taken out of Pose3D's): half the pose share, at least kMinCanonVramPct, and
    // never past the pool (pose_pct + canon_pct <= 100).
    static constexpr uint32_t kMinCanonVramPct = 5u;
    static constexpr uint32_t canon_pct_for(uint32_t pose_pct) noexcept {
        const uint32_t half = pose_pct / 2u;
        const uint32_t room = (pose_pct < 100u) ? (100u - pose_pct) : 0u;
        const uint32_t want = (half < kMinCanonVramPct) ? kMinCanonVramPct : half;
        return (want < room) ? want : room;
    }
    uint32_t canon_cap_pct()    const noexcept { return canon_pct_for(pose_cap_pct_); }
    uint32_t canon_cap_slots()  const noexcept { return static_cast<uint32_t>((static_cast<uint64_t>(color_slot_capacity()) * canon_cap_pct()) / 100u); }
    uint32_t cel_floor_slots()  const noexcept {
        const uint32_t cap = color_slot_capacity(), three_d = pose_cap_slots() + canon_cap_slots();
        return (cap > three_d) ? (cap - three_d) : 0u;
    }
    // Thrash guard state of the renderer (Section 4.9): while frozen, canonical allocations never evict a pose.
    void set_pose_frozen(bool frozen) noexcept { pose_frozen_ = frozen; }
    bool pose_frozen() const noexcept { return pose_frozen_; }
    uint32_t pose_slots_live()  const noexcept { return pose_slots_live_; }
    uint32_t cel_slots_live()   const noexcept { return cel_slots_live_; }
    size_t   poses_live()       const noexcept { return pose_dir_.size(); }
    bool     pose_known(uint64_t page_key) const noexcept { return pose_dir_.find(page_key) != pose_dir_.end(); }
    // Test seam: slot indices recorded for a pose (empty when unknown).
    std::vector<uint32_t> debug_pose_slots(uint64_t page_key) const {
        auto it = pose_dir_.find(page_key);
        return (it != pose_dir_.end()) ? it->second.slots : std::vector<uint32_t>{};
    }
    bool debug_slot_is_pose(uint32_t idx) const noexcept {
        return idx < color_slots_.size() && color_slots_[idx].occupied && color_slots_[idx].klass == SlotClass::Pose;
    }
    bool debug_uniform_present(const PageKey& k) const noexcept { return uniform_map_.find(k) != uniform_map_.end(); }

    // I-POSE-EVICT: a pose leaves whole (its slots, each verified by slot.key, and every uniform entry).
    void evict_pose(uint64_t page_key) noexcept { evict_pose_impl(page_key, true); }

    // Drops every pose page, pose uniform entry and canonical tile (feature off, teardown, tests). Cel pages stay.
    void purge_poses() noexcept {
        for (uint32_t i = 0u; i < static_cast<uint32_t>(color_slots_.size()); ++i) {
            if (color_slots_[i].occupied && color_slots_[i].klass != SlotClass::Cel) release_color_slot(i);
        }
        for (auto it = uniform_map_.begin(); it != uniform_map_.end();) {
            if (it->second.pose) it = uniform_map_.erase(it);
            else ++it;
        }
        pose_dir_.clear();
        pose_slots_live_  = 0u;
        canon_slots_live_ = 0u;
    }

    // ---- E82 pose hygiene (canonical design Section 4). UI thread only, quiet pool. ----
    // Room a new / growing pose may take without evicting another pose:
    // min(pose_cap - pose, unoccupied + growable + untouched cel above cel_floor). Canonical tiles have their own cap.
    uint32_t pose_free_room() const noexcept {
        const uint32_t cap  = pose_cap_slots();
        const uint32_t used = pose_slots_live_;
        const uint32_t cap_room = (cap > used) ? (cap - used) : 0u;
        uint32_t unocc = 0u, untouched_cel = 0u;
        for (const ColorSlot& cs : color_slots_) {
            if (!cs.occupied) ++unocc;
            else if (cs.klass == SlotClass::Cel && cs.last_frame.load() < cur_frame_) ++untouched_cel;
        }
        const uint32_t n = static_cast<uint32_t>(color_slots_.size());
        const uint32_t cap_all = color_slot_capacity();
        const uint32_t growable = (cap_all > n) ? (cap_all - n) : 0u;
        const uint32_t cel_floor = cel_floor_slots();
        const uint32_t cel_above = (cel_slots_live_ > cel_floor) ? std::min<uint32_t>(untouched_cel, cel_slots_live_ - cel_floor) : 0u;
        return std::min<uint32_t>(cap_room, unocc + growable + cel_above);
    }
    // Slots of non-canon poses not touched in the current frame (whole-pose eviction candidates), except `except_key`.
    uint32_t pose_evictable_slots(uint64_t except_key = 0ULL) const noexcept {
        uint32_t n = 0u;
        for (const auto& kv : pose_dir_) {
            if (kv.second.canon || kv.first == except_key) continue;
            if (kv.second.last_frame.load() < cur_frame_) n += static_cast<uint32_t>(kv.second.slots.size());
        }
        return n;
    }
    // Makes room for `need` slots of pose `page_key` by evicting whole LRU poses. Returns false and changes nothing when
    // it cannot (feasibility is checked first). I-POSE-ADMIT: called before any pixel is packed or hashed.
    bool pose_reserve(uint64_t page_key, uint32_t need, bool allow_evict) noexcept {
        if (need == 0u) return true;
        const uint32_t room = pose_free_room();
        if (need <= room) return true;
        if (!allow_evict) return false;
        if (need > room + pose_evictable_slots(page_key)) return false;
        while (pose_free_room() < need) {
            if (!evict_lru_pose(page_key)) return false;
        }
        return true;
    }
    // Test seam (I-POSE-WHOLE): every slot of every non-canon PoseRec is occupied, of class Pose and keyed by that pose,
    // and pose_slots_live_ equals the sum.
    bool debug_pose_dir_consistent() const noexcept {
        uint64_t sum = 0u;
        for (const auto& kv : pose_dir_) {
            if (kv.second.canon) continue;
            for (const uint32_t idx : kv.second.slots) {
                if (idx >= color_slots_.size()) return false;
                const ColorSlot& cs = color_slots_[idx];
                if (!cs.occupied || cs.klass != SlotClass::Pose || cs.key.surface_key != kv.first) return false;
            }
            sum += kv.second.slots.size();
        }
        return sum == pose_slots_live_;
    }
    // I-POSE-WHOLE (canonical design Section 4.3): commits a batch of tiles of one pose, stopping at the first failed
    // tile; a pose this call created leaves whole (rollback). `read(tile, px, meta, content)` packs one tile (false =
    // not clean yet: skipped).
    struct PoseBatchResult { uint32_t committed = 0u, uniform = 0u; bool failed = false, rolled_back = false; };
    template <typename ReadFn>
    PoseBatchResult commit_pose_batch(const SurfaceDesc& sd, Lod lod, const TileXY* tiles, size_t n, bool allow_evict_pose,
                                      ReadFn&& read) noexcept {
        PoseBatchResult r{};
        if (!sd.is_pose_keyed() || !tiles) return r;
        const uint64_t pgk = pose_page_key(sd.stable_key, sd.pose_key);
        const bool known_before = pose_dir_.find(pgk) != pose_dir_.end();
        for (size_t i = 0u; i < n; ++i) {
            const uint32_t* px = nullptr;
            TileReadMeta meta{};
            ContentKey ck{};
            if (!read(tiles[i], px, meta, ck) || !px) continue;
            if (commit_pose_color_tile(sd, lod, tiles[i], meta, px, ck, allow_evict_pose)) {
                ++r.committed;
                if (meta.uniform || meta.all_empty) ++r.uniform;
                continue;
            }
            r.failed = true;
            if (!known_before) {
                if (pose_dir_.find(pgk) != pose_dir_.end()) { evict_pose_impl(pgk, false); ++stats_.pose_rollbacks; }
                r.rolled_back = true;
            }
            break;
        }
        return r;
    }
    uint32_t pose_slots_of(uint64_t page_key) const noexcept {
        auto it = pose_dir_.find(page_key);
        return (it != pose_dir_.end() && !it->second.canon) ? static_cast<uint32_t>(it->second.slots.size()) : 0u;
    }

    // ---- E82 canonical 3D cache (canonical design Section 3.7). UI thread only, quiet pool (I-CANON-UI). ----
    // Writes src rows (BGRA, src_stride_px per row) into `rect` of canonical tile `t`, allocating the slot on first use
    // (SlotClass::Canon, zero-filled). `cover` (inside rect, may be empty for an apron) is added to the tile's coverage.
    // Bumps canon_serial and sets id_hash = mix(page_key, lod, t, canon_serial).
    bool commit_canon_rect(const SurfaceDesc& canon_sd, Lod lod, TileXY t, CanonRect rect, CanonRect cover,
                           const uint32_t* src, uint32_t src_stride_px, bool all_opaque) noexcept {
        rect = canon_rect_clamp(rect);
        if (!canon_sd.is_canon() || !src || rect.empty() || t.x < 0 || t.y < 0) return false;
        const uint64_t pgk = canon_sd.stable_key;
        const PageKey pk{ pgk, lod.k, 0u, t.x, t.y };
        PoseRec* rec = find_or_add_canon(pgk, canon_sd);
        if (!rec) { ++stats_.canon_commit_fail; return false; }
        rec->last_frame = cur_frame_;
        uint32_t slot_idx = UINT32_MAX;
        bool fresh = false;
        auto it = color_map_.find(pk);
        if (it != color_map_.end() && it->second < color_slots_.size() && color_slots_[it->second].occupied &&
            color_slots_[it->second].klass == SlotClass::Canon) {
            slot_idx = it->second;
        } else {
            slot_idx = alloc_color_slot(SlotClass::Canon, true);
            if (slot_idx == UINT32_MAX) { ++stats_.canon_commit_fail; return false; }
            fresh = true;
        }
        ColorSlot& cs = color_slots_[slot_idx];
        if (fresh) {
            if (canon_zero_.size() < 65536u) canon_zero_.assign(65536u, 0u);
            if (!upload_color_slot(cs, canon_zero_.data())) { ++stats_.canon_commit_fail; return false; }
            cs.cover        = CanonCover{};
            cs.canon_serial = 0u;
            cs.canon_opaque = true;
            if (rec->slots.size() >= 512u && (rec->slots.size() & 255u) == 0u) compact_canon_slots(*rec);
            try {
                color_map_[pk] = slot_idx;
                rec->slots.push_back(slot_idx);
            } catch (...) {
                color_map_.erase(pk);
                release_color_slot(slot_idx);
                ++stats_.canon_commit_fail;
                return false;
            }
            cs.occupied     = true;
            cs.klass        = SlotClass::Canon;
            cs.key          = pk;
            cs.content      = ContentKey{};
            cs.id           = TileIdentity{};
            cs.is_uniform   = false;
            cs.is_empty     = false;
            ++canon_slots_live_;
            ++stats_.color_pages_resident;
        }
        if (!upload_color_slot_rect(cs, rect, src, src_stride_px)) { ++stats_.canon_commit_fail; return false; }
        try {
            canon_cover_add(cs.cover, canon_rect_and(canon_rect_clamp(cover), rect));
        } catch (...) {
            ++stats_.canon_commit_fail; // coverage not recorded: the pixels are re-requested, never shown uncovered
            return false;
        }
        ++cs.canon_serial;
        cs.canon_opaque = cs.canon_opaque && all_opaque;
        cs.all_opaque   = cs.canon_opaque && canon_cover_full(cs.cover);
        uint64_t z = pgk ^ (static_cast<uint64_t>(lod.k) << 56) ^ (static_cast<uint64_t>(static_cast<uint16_t>(t.y)) << 40) ^
                     (static_cast<uint64_t>(static_cast<uint16_t>(t.x)) << 24) ^ (static_cast<uint64_t>(cs.canon_serial) * 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        z ^= (z >> 31);
        cs.id_hash    = z ? z : 1ULL;
        cs.last_frame = cur_frame_;
        cs.canon_pin  = canon_pin_epoch_; // Bug B: never evicted again by this paint (other layers, Cel / Pose)
        ++stats_.canon_rects_committed;
        ++stats_.color_pages_uploaded;
        return true;
    }
    // Bug B (per-paint pinning, I-CANON-COVER): a canonical tile the current paint verified as covered or just committed
    // stays resident until the next begin_canon_paint(): through every canonical layer of the paint and through the
    // engine's own Cel / Pose allocations of the frame that shows it. clock_take never takes a pinned canonical slot
    // (whole-space eviction, purge and the debug seam still may).
    void     begin_canon_paint() noexcept { ++canon_pin_epoch_; }
    uint64_t canon_pin_epoch() const noexcept { return canon_pin_epoch_; }
    bool pin_canon_tile(const SurfaceDesc& canon_sd, Lod lod, TileXY t) noexcept {
        if (!canon_sd.is_canon() || color_map_.empty()) return false;
        auto it = color_map_.find(PageKey{ canon_sd.stable_key, lod.k, 0u, t.x, t.y });
        if (it == color_map_.end() || it->second >= color_slots_.size()) return false;
        ColorSlot& cs = color_slots_[it->second];
        if (!cs.occupied || cs.klass != SlotClass::Canon) return false;
        cs.canon_pin = canon_pin_epoch_;
        cs.last_frame.touch(cur_frame_);
        return true;
    }
    bool canon_pinned(const ColorSlot& cs) const noexcept {
        return cs.occupied && cs.klass == SlotClass::Canon && canon_pin_epoch_ != 0ULL && cs.canon_pin == canon_pin_epoch_;
    }
    // Test seam: the canonical tile page exists and is pinned by the current paint.
    bool debug_canon_tile_pinned(const SurfaceDesc& canon_sd, Lod lod, TileXY t) const noexcept {
        auto it = color_map_.find(PageKey{ canon_sd.stable_key, lod.k, 0u, t.x, t.y });
        return it != color_map_.end() && it->second < color_slots_.size() && canon_pinned(color_slots_[it->second]);
    }
    // Coverage of a canonical tile; false = no page.
    bool canon_cover(const SurfaceDesc& canon_sd, Lod lod, TileXY t, CanonCover& out) const noexcept {
        out = CanonCover{};
        if (!canon_sd.is_canon() || color_map_.empty()) return false;
        auto it = color_map_.find(PageKey{ canon_sd.stable_key, lod.k, 0u, t.x, t.y });
        if (it == color_map_.end() || it->second >= color_slots_.size()) return false;
        const ColorSlot& cs = color_slots_[it->second];
        if (!cs.occupied || cs.klass != SlotClass::Canon) return false;
        out = cs.cover;
        return true;
    }
    // A canonical space leaves whole (epoch / salt / shape change, latch, audit failure).
    void evict_canon_space(uint64_t page_key) noexcept {
        auto it = pose_dir_.find(page_key);
        if (it == pose_dir_.end() || !it->second.canon) return;
        evict_pose_impl(page_key, false);
    }
    bool     canon_space_known(uint64_t page_key) const noexcept {
        auto it = pose_dir_.find(page_key);
        return it != pose_dir_.end() && it->second.canon;
    }
    uint32_t canon_slots_live() const noexcept { return canon_slots_live_; }
    uint32_t canon_spaces_live() const noexcept {
        uint32_t n = 0u;
        for (const auto& kv : pose_dir_) n += kv.second.canon ? 1u : 0u;
        return n;
    }
    bool debug_slot_is_canon(uint32_t idx) const noexcept {
        return idx < color_slots_.size() && color_slots_[idx].occupied && color_slots_[idx].klass == SlotClass::Canon;
    }
    // Section 3.6 step 6: commits one packed level-k cache tile (256 x 256 BGRA, stride 256) of a canonical layer.
    // Pieces whose rect is already covered are skipped; nothing is ever resampled (I-CANON-PHASE). With `apron`, the
    // pieces at the cache edge also write a 2 px replicated apron beyond it, only into canonical pixels nobody covered
    // yet and never counted as coverage, so the Keys kernel of a fractional frame never reads unwritten texels.
    // Returns false when a slot could not be found (the paint then goes Stock).
    bool commit_canon_cache_tile(const SurfaceDesc& canon_sd, const CanonLayerRef& ref, TileXY st, const uint32_t* px,
                                 bool all_opaque, bool apron, uint32_t* out_rects = nullptr) noexcept {
        if (out_rects) *out_rects = 0u;
        if (!canon_sd.is_canon() || !px || st.x < 0 || st.y < 0 || ref.lod_k > kMaxLod) return false;
        const uint8_t k = ref.lod_k;
        const Lod lod{ k };
        const int32_t cox = floor_div_pow2(ref.cache_ox, k), coy = floor_div_pow2(ref.cache_oy, k);
        uint32_t rects = 0u;
        CanonPiece pcs[4];
        const uint32_t n = canon_pieces(st.x, st.y, ref.cache_w_lod, ref.cache_h_lod, cox, coy, ref.split.dx, ref.split.dy, k, pcs);
        for (uint32_t i = 0u; i < n; ++i) {
            const CanonPiece& p = pcs[i];
            const CanonRect r{ p.dx0, p.dy0, p.dx1, p.dy1 };
            CanonCover cv{};
            if (canon_cover(canon_sd, lod, p.ctile, cv) && canon_cover_test(cv, r, nullptr)) continue;
            const uint32_t* src = px + static_cast<size_t>(p.sy0) * 256u + static_cast<size_t>(p.sx0);
            if (!commit_canon_rect(canon_sd, lod, p.ctile, r, r, src, 256u, all_opaque)) return false;
            ++rects;
        }
        if (apron && n > 0u) {
            const int32_t x0 = st.x * kTileSize, y0 = st.y * kTileSize;
            const int32_t x1 = std::min<int32_t>(x0 + kTileSize, ref.cache_w_lod), y1 = std::min<int32_t>(y0 + kTileSize, ref.cache_h_lod);
            const bool el = (st.x == 0), et = (st.y == 0), er = (x1 == ref.cache_w_lod), eb = (y1 == ref.cache_h_lod);
            if (el || et || er || eb) {
                const int32_t ax0 = x0 - (el ? kCanonApronPx : 0), ax1 = x1 + (er ? kCanonApronPx : 0);
                const int32_t ay0 = y0 - (et ? kCanonApronPx : 0), ay1 = y1 + (eb ? kCanonApronPx : 0);
                const int32_t aw = ax1 - ax0, ah = ay1 - ay0;
                try {
                    canon_apron_.resize(static_cast<size_t>(aw) * static_cast<size_t>(ah));
                } catch (...) {
                    return false;
                }
                for (int32_t y = 0; y < ah; ++y) {
                    const int32_t cy = std::clamp<int32_t>(ay0 + y, y0, y1 - 1) - y0;
                    for (int32_t x = 0; x < aw; ++x) {
                        const int32_t cx = std::clamp<int32_t>(ax0 + x, x0, x1 - 1) - x0;
                        canon_apron_[static_cast<size_t>(y) * aw + x] = px[static_cast<size_t>(cy) * 256u + static_cast<size_t>(cx)];
                    }
                }
                const int32_t strips[4][4] = {
                    { ax0, ay0, x0,  ay1 },   // left (with corners)
                    { x1,  ay0, ax1, ay1 },   // right (with corners)
                    { x0,  ay0, x1,  y0  },   // top
                    { x0,  y1,  x1,  ay1 },   // bottom
                };
                for (const auto& sr : strips) {
                    if (sr[2] <= sr[0] || sr[3] <= sr[1]) continue;
                    CanonPiece ap[4];
                    const uint32_t an = canon_pieces_rect(sr[0], sr[1], sr[2], sr[3], cox, coy, ref.split.dx, ref.split.dy, k, ap);
                    for (uint32_t i = 0u; i < an; ++i) {
                        const CanonPiece& p = ap[i];
                        CanonCover cv{};
                        bool any_cov = false;
                        if (canon_cover(canon_sd, lod, p.ctile, cv)) {
                            for (int32_t yy = p.dy0; yy < p.dy1 && !any_cov; ++yy)
                                for (int32_t xx = p.dx0; xx < p.dx1 && !any_cov; ++xx)
                                    any_cov = canon_cover_pixel(cv, xx, yy);
                        }
                        if (any_cov) continue; // never overwrite a valid canonical pixel with a replicated edge
                        const uint32_t* src = canon_apron_.data() + static_cast<size_t>(sr[1] - ay0 + p.sy0) * aw +
                                              static_cast<size_t>(sr[0] - ax0 + p.sx0);
                        if (!commit_canon_rect(canon_sd, lod, p.ctile, CanonRect{ p.dx0, p.dy0, p.dx1, p.dy1 }, CanonRect{},
                                               src, static_cast<uint32_t>(aw), false)) {
                            return false;
                        }
                        ++rects;
                    }
                }
            }
        }
        if (out_rects) *out_rects = rects;
        return true;
    }
    // Cache tiles (at the layer's lod) holding the uncovered parts of the window's need rect N. True = fully covered.
    bool canon_missing_tiles(const SurfaceDesc& canon_sd, const CanonLayerRef& ref, const ViewWindow& win, std::vector<TileXY>& out) const {
        return canon_collect_missing(ref, win, [&](TileXY t, CanonCover& c) noexcept {
            return canon_cover(canon_sd, Lod{ ref.lod_k }, t, c);
        }, out);
    }
    // Same test, pinning every visible canonical tile that has a page (Bug B): what this paint verified stays resident.
    bool canon_missing_tiles_pin(const SurfaceDesc& canon_sd, const CanonLayerRef& ref, const ViewWindow& win, std::vector<TileXY>& out) {
        return canon_collect_missing(ref, win, [&](TileXY t, CanonCover& c) noexcept {
            if (!canon_cover(canon_sd, Lod{ ref.lod_k }, t, c)) return false;
            (void)pin_canon_tile(canon_sd, Lod{ ref.lod_k }, t);
            return true;
        }, out);
    }

    // Test seam: evicts one canonical tile page (pool-pressure simulation, G6).
    bool debug_evict_canon_tile(const SurfaceDesc& canon_sd, Lod lod, TileXY t) noexcept {
        auto it = color_map_.find(PageKey{ canon_sd.stable_key, lod.k, 0u, t.x, t.y });
        if (it == color_map_.end()) return false;
        const uint32_t idx = it->second;
        if (idx >= color_slots_.size() || !color_slots_[idx].occupied || color_slots_[idx].klass != SlotClass::Canon) return false;
        release_color_slot(idx);
        ++stats_.color_pages_evicted;
        return true;
    }

    TilePageFacts resolve_color_resident(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept {
        TilePageFacts out{};
        if (!cur_surfaces_ || !cur_src_) return out;
        const SurfaceDesc* sd = cur_surfaces_->get(sid);
        if (!sd) return out;

        // 1. Try exact requested LOD
        if (try_hit_color_lod(*sd, want_lod, tile, out)) {
            return out;
        }

        // Exact LOD not resident -> mark missing_want so engine streams it!
        out.missing_want = true;

        // 2. Fallback to finest resident coarser ancestor (progressive sharpening / LOD floor!)
        for (uint8_t s = 1u; static_cast<uint32_t>(want_lod.k) + s <= kMaxLod; ++s) {
            const Lod clod{ static_cast<uint8_t>(want_lod.k + s) };
            const TileXY ct{ static_cast<int16_t>(tile.x >> s), static_cast<int16_t>(tile.y >> s) };
            TilePageFacts anc{};
            if (try_hit_color_lod(*sd, clod, ct, anc)) {
                anc.shift        = s;
                anc.missing_want = true;
                anc.is_opaque    = false; // never occlusion-cull using a coarser substitute
                return anc;
            }
        }
        // 3. Last-resort resident fallback (ignoring stale TileIdentity): if upload is deferred on this pass,
        //    keep showing the previous valid VRAM page instead of flashing a 1-frame transparent hole!
        //    (Genuinely empty/erased non-lazy tiles already returned early in step 1 via peek_color_identity == false.)
        TilePageFacts stale{};
        if (try_hit_color_lod_stale(*sd, want_lod, tile, stale)) {
            stale_tile_fallbacks_pass_.fetch_add(1, std::memory_order_relaxed);
            stale.missing_want = true;
            stale.is_opaque    = false;
            return stale;
        }
        for (uint8_t s = 1u; static_cast<uint32_t>(want_lod.k) + s <= kMaxLod; ++s) {
            const Lod clod{ static_cast<uint8_t>(want_lod.k + s) };
            const TileXY ct{ static_cast<int16_t>(tile.x >> s), static_cast<int16_t>(tile.y >> s) };
            TilePageFacts anc{};
            if (try_hit_color_lod_stale(*sd, clod, ct, anc)) {
                stale_tile_fallbacks_pass_.fetch_add(1, std::memory_order_relaxed);
                anc.shift        = s;
                anc.missing_want = true;
                anc.is_opaque    = false;
                return anc;
            }
        }
        return out;
    }

    TilePageFacts resolve_color_stale_resident(const SurfaceDesc& sd, Lod want_lod, TileXY tile) const noexcept {
        TilePageFacts out{};
        if (try_hit_color_lod_stale(sd, want_lod, tile, out)) {
            out.state            = TileState::Stale;
            out.missing_want     = false;
            out.missing_resident = false;
            out.is_opaque        = false;
            return out;
        }
        for (uint8_t s = 1u; static_cast<uint32_t>(want_lod.k) + s <= kMaxLod; ++s) {
            const Lod clod{ static_cast<uint8_t>(want_lod.k + s) };
            const TileXY ct{ static_cast<int16_t>(tile.x >> s), static_cast<int16_t>(tile.y >> s) };
            TilePageFacts anc{};
            if (try_hit_color_lod_stale(sd, clod, ct, anc)) {
                anc.shift            = s;
                anc.state            = TileState::Stale;
                anc.missing_want     = false;
                anc.missing_resident = true;
                anc.is_opaque        = false;
                return anc;
            }
        }
        out.state            = TileState::Stale;
        out.missing_want     = false;
        out.missing_resident = true;
        out.is_opaque        = false;
        return out;
    }

    TilePageFacts resolve_mask_stale_resident(const SurfaceDesc& sd, Lod want_lod, TileXY tile) const noexcept {
        TilePageFacts out{};
        if (try_hit_mask_lod_stale(sd, want_lod, tile, out)) {
            out.state            = TileState::Stale;
            out.missing_want     = false;
            out.missing_resident = false;
            return out;
        }
        out.state            = TileState::Stale;
        out.missing_want     = false;
        out.missing_resident = true;
        out.ref              = PageRef::solid_mask(sd.def_fill);
        out.pixel_hash       = 0x4D41534B5354414CULL ^ sd.def_fill;
        return out;
    }

    TilePageFacts resolve_mask_resident(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept {
        TilePageFacts out{};
        if (!cur_surfaces_ || !cur_src_) return out;
        const SurfaceDesc* sd = cur_surfaces_->get(sid);
        if (!sd) {
            out.ref = PageRef::solid_mask(255u);
            return out;
        }
        TileIdentity live_id{};
        if (!cur_src_->peek_mask_identity(*sd, want_lod, tile, live_id)) {
            out.ref        = PageRef::solid_mask(sd->def_fill);
            out.pixel_hash = 0x4D41534B00000000ULL ^ sd->def_fill;
            return out;
        }
        const PageKey pk{ sd->stable_key, want_lod.k, 1u, tile.x, tile.y };
        if (!mask_map_.empty()) {
            auto it = mask_map_.find(pk);
            if (it != mask_map_.end()) {
                MaskSlot& ms = mask_slots_[it->second];
                if (ms.occupied && ms.id == live_id) {
                    ms.last_frame.touch(cur_frame_);
                    out.ref        = ms.is_uniform ? PageRef::solid_mask(ms.uniform_a) : ms.ref;
                    out.pixel_hash = ms.id_hash;
                    return out;
                }
                if (ms.occupied) {
                    // Identity changed -> queue fresh upload, but keep last resident mask if upload defers.
                    ms.last_frame.touch(cur_frame_);
                    out.missing_want = true;
                    out.ref          = ms.is_uniform ? PageRef::solid_mask(ms.uniform_a) : ms.ref;
                    out.pixel_hash   = ms.id_hash ^ 0x5354414C454D534BULL;
                    return out;
                }
            }
        }
        out.missing_want = true;
        out.ref          = PageRef::solid_mask(sd->def_fill);
        out.pixel_hash   = 0x4D41534B00000000ULL ^ sd->def_fill;
        return out;
    }

    // Lock-free read-only lookup during parallel compile_one (reserve_memo only runs in sequential merge pass #3!)
    // Touches recency (last_frame) only: a found memo is pinned by the merge pass only if a live op reads it.
    PageRef find_memo(ContentKey key) const noexcept override {
        MemoSlot* ms = lookup_committed_memo(key);
        if (!ms) return PageRef::transparent();
        ms->last_frame.touch(cur_frame_);
        return ms->ref;
    }

    // M1: read-only lookup; touches neither last_frame nor pin_frame.
    PageRef peek_memo(ContentKey key) const noexcept override {
        MemoSlot* ms = lookup_committed_memo(key);
        return ms ? ms->ref : PageRef::transparent();
    }

    // M2 (I-MEMO-PIN), sequential merge only: stamp a memo an op of the plan reads so no reserve evicts it.
    void pin_memo(PageRef ref) noexcept override {
        const uint32_t idx = memo_slot_index(ref);
        if (idx >= memo_slots_.size()) return;
        MemoSlot& ms = memo_slots_[idx];
        if (!ms.occupied || ms.ref != ref) return;
        ms.pin_frame.touch(cur_frame_);
        ms.last_frame.touch(cur_frame_);
        // An ephemeral resample output read again in a later frame is a static transform: keep it like any memo.
        if (ms.ephemeral && ms.born_frame < cur_frame_) ms.ephemeral = false;
    }

    // M3: slots a reserve_memo may still take this frame: never-used slots (the arena is allocated at its full
    // cap on first use) plus every slot not pinned in the current frame.
    uint32_t memo_evictable() const noexcept override {
        if (!memo_tex_ || !memo_uav_ || memo_slots_.empty()) return memo_slot_cap();
        const uint32_t n = static_cast<uint32_t>(memo_slots_.size());
        uint32_t free_cnt = (memo_free_next_ < n) ? (n - memo_free_next_) : 0u;
        const uint32_t used = (memo_free_next_ < n) ? memo_free_next_ : n;
        for (uint32_t i = 0u; i < used; ++i) {
            const MemoSlot& ms = memo_slots_[i];
            if (!ms.occupied || ms.pin_frame.load() != cur_frame_) ++free_cnt;
        }
        return free_cnt;
    }

    // Called sequentially in merge pass #3 after all parallel compile_one workers finish!
    PageRef reserve_memo(ContentKey key) noexcept override { return reserve_memo_impl(key, false); }
    // Required ResampleCS outputs: write-once / read-once for animated transforms. They take recycled ephemeral slots
    // first and never displace a persistent prefix / folder memo while a stale ephemeral slot exists.
    PageRef reserve_memo_ephemeral(ContentKey key) noexcept override { return reserve_memo_impl(key, true); }
    uint64_t memo_ephemeral_recycled() const noexcept { return memo_ephemeral_recycled_; }
    uint32_t debug_memo_ephemeral_live() const noexcept {
        uint32_t n = 0u;
        for (const MemoSlot& ms : memo_slots_) n += (ms.occupied && ms.ephemeral) ? 1u : 0u;
        return n;
    }
    bool debug_memo_resident(ContentKey key) const noexcept { return lookup_committed_memo(key) != nullptr; }

    PageRef reserve_memo_impl(ContentKey key, bool ephemeral) noexcept {
        if (key.empty()) return PageRef::transparent();
        if (!memo_tex_ || !memo_uav_) {
            if (!ensure_memo_arena()) return PageRef::transparent();
        }
        auto it = memo_map_.find(key);
        if (it != memo_map_.end()) {
            MemoSlot& ms = memo_slots_[it->second];
            ms.pin_frame.touch(cur_frame_);
            ms.last_frame.touch(cur_frame_);
            return ms.ref;
        }
        // Victim order: (1) never-used slot; (2) clock over slots untouched this frame; (3) clock over slots only
        // looked up this frame (root-skipped tiles) but not pinned. Never a slot pinned this frame (I-MEMO-PIN).
        uint32_t chosen = UINT32_MAX;
        if (memo_free_next_ < memo_slots_.size()) {
            chosen = memo_free_next_++;
        } else if ((chosen = take_stale_ephemeral_memo()) != UINT32_MAX) {
            ++memo_ephemeral_recycled_;
        } else {
            const uint32_t n = static_cast<uint32_t>(memo_slots_.size());
            for (int pass = 0; pass < 2 && chosen == UINT32_MAX; ++pass) {
                for (uint32_t tries = 0u; tries < n; ++tries) {
                    const uint32_t idx = (memo_clock_ + tries) % n;
                    const MemoSlot& cand = memo_slots_[idx];
                    const bool unpinned = cand.pin_frame.load() < cur_frame_;
                    const bool ok = !cand.occupied ||
                                    (pass == 0 ? (unpinned && cand.last_frame.load() < cur_frame_) : unpinned);
                    if (ok) {
                        chosen = idx;
                        memo_clock_ = (idx + 1u) % n;
                        break;
                    }
                }
            }
        }
        if (chosen == UINT32_MAX) return PageRef::transparent();
        MemoSlot& ms = memo_slots_[chosen];
        if (ms.occupied) {
            memo_map_.erase(ms.key);
            ++stats_.memo_pages_evicted;
        } else {
            ++stats_.memo_pages_resident;
        }
        try {
            memo_map_[key] = chosen;
            pending_memo_slots_.push_back(chosen);
        } catch (...) {
            memo_map_.erase(key);
            return PageRef{};
        }
        ms.occupied   = true;
        ms.committed  = false;
        ms.ephemeral  = ephemeral;
        ms.born_frame = cur_frame_;
        ms.key        = key;
        ms.last_frame = cur_frame_;
        ms.pin_frame  = cur_frame_;
        return ms.ref;
    }

    // Oldest committed ephemeral slot that is neither pinned nor touched in the current frame (O(1) amortized).
    uint32_t take_stale_ephemeral_memo() noexcept {
        while (memo_eph_head_ < memo_eph_ring_.size()) {
            const uint32_t idx = memo_eph_ring_[memo_eph_head_++];
            if (idx >= memo_slots_.size()) continue;
            const MemoSlot& c = memo_slots_[idx];
            if (!c.occupied || !c.committed || !c.ephemeral) continue;
            if (c.pin_frame.load() >= cur_frame_ || c.last_frame.load() >= cur_frame_) {
                try {
                    memo_eph_defer_.push_back(idx); // still live this frame: retry in a later frame
                } catch (...) {}
                continue;
            }
            return idx;
        }
        return UINT32_MAX;
    }
    void compact_ephemeral_ring() noexcept {
        if (memo_eph_head_ > 0u) {
            memo_eph_ring_.erase(memo_eph_ring_.begin(), memo_eph_ring_.begin() + static_cast<ptrdiff_t>(memo_eph_head_));
            memo_eph_head_ = 0u;
        }
        if (!memo_eph_defer_.empty()) {
            try {
                memo_eph_ring_.insert(memo_eph_ring_.end(), memo_eph_defer_.begin(), memo_eph_defer_.end());
            } catch (...) {}
            memo_eph_defer_.clear();
        }
        const size_t cap = memo_slots_.size() * 2u + 64u;
        if (memo_eph_ring_.size() > cap) {
            memo_eph_ring_.erase(memo_eph_ring_.begin(), memo_eph_ring_.begin() + static_cast<ptrdiff_t>(memo_eph_ring_.size() - cap));
        }
    }

    void rollback_pending_memos() noexcept {
        for (uint32_t idx : pending_memo_slots_) {
            if (idx < memo_slots_.size()) {
                MemoSlot& ms = memo_slots_[idx];
                if (ms.occupied && !ms.committed) {
                    memo_map_.erase(ms.key);
                    ms.occupied   = false;
                    ms.committed  = false;
                    ms.last_frame = 0ULL;
                    ms.pin_frame  = 0ULL;
                    if (stats_.memo_pages_resident > 0u) --stats_.memo_pages_resident;
                }
            }
        }
        pending_memo_slots_.clear();
    }

    // Commit ONLY pending memo slots whose writes actually survived into the dispatched plan
    // (SaveAcc / SaveSrc / PlannedResample); roll back any slots dropped by root_skip, LoadAcc,
    // occlusion culling, or empty-folder elimination so stale VRAM pixels can never be exposed!
    void commit_dispatched_memos(const FramePlan& plan) noexcept {
        if (pending_memo_slots_.empty()) return;
        written_memo_refs_scratch_.clear();
        try {
            written_memo_refs_scratch_.reserve(plan.resamples.size() + pending_memo_slots_.size());
            for (const auto& pr : plan.resamples) {
                if (pr.dst_memo.kind() == PageKind::Memo) {
                    written_memo_refs_scratch_.push_back(pr.dst_memo.bits);
                }
            }
            for (const auto& op : plan.ops) {
                const OpCode oc = op.op();
                if (oc == OpCode::SaveAcc || oc == OpCode::SaveSrc) {
                    written_memo_refs_scratch_.push_back(op.quad[0]);
                }
            }
        } catch (...) {
            rollback_pending_memos();
            return;
        }
        std::sort(written_memo_refs_scratch_.begin(), written_memo_refs_scratch_.end());
        for (uint32_t idx : pending_memo_slots_) {
            if (idx >= memo_slots_.size()) continue;
            MemoSlot& ms = memo_slots_[idx];
            if (!ms.occupied || ms.committed) continue;
            const bool written = std::binary_search(
                written_memo_refs_scratch_.begin(), written_memo_refs_scratch_.end(), ms.ref.bits
            );
            if (written) {
                ms.committed = true;
                if (ms.ephemeral) {
                    try { memo_eph_ring_.push_back(idx); } catch (...) {}
                }
            } else {
                memo_map_.erase(ms.key);
                ms.occupied   = false;
                ms.committed  = false;
                ms.last_frame = 0ULL;
                ms.pin_frame  = 0ULL;
                if (stats_.memo_pages_resident > 0u) --stats_.memo_pages_resident;
            }
        }
        pending_memo_slots_.clear();
        compact_ephemeral_ring();
    }

    // Upload one packed 256x256 color tile (or store as zero-VRAM uniform/empty record!)
    bool commit_color_tile(
        const SurfaceDesc& sd, Lod lod, TileXY tile,
        const TileReadMeta& meta, const uint32_t* bgra_256x256, uint64_t px_hash = 0ULL, bool* out_hash_skip = nullptr
    ) noexcept {
        if (!bgra_256x256 && !meta.all_empty && !meta.uniform) return false;
        return commit_color_tile_impl(sd, lod, tile, meta, px_hash, out_hash_skip,
            [&](const ColorSlot& cs) noexcept { return upload_color_slot(cs, bgra_256x256); });
    }

    // Same commit, pixels already in a D3D11_USAGE_STAGING R32_UINT texture at (stage_x, stage_y): one GPU-side
    // CopySubresourceRegion instead of a CPU UpdateSubresource (the workers packed straight into the mapped memory).
    bool commit_color_tile_staged(
        const SurfaceDesc& sd, Lod lod, TileXY tile, const TileReadMeta& meta,
        ID3D11Texture2D* stage, uint32_t stage_x, uint32_t stage_y, uint64_t px_hash = 0ULL, bool* out_hash_skip = nullptr
    ) noexcept {
        if (!stage) return false;
        return commit_color_tile_impl(sd, lod, tile, meta, px_hash, out_hash_skip,
            [&](const ColorSlot& cs) noexcept { return copy_color_slot_from_staging(cs, stage, stage_x, stage_y); });
    }

    // Test seam: the content hash stored with a resident cel page (0 = none / not a cel page).
    uint64_t debug_color_px_hash(const SurfaceDesc& sd, Lod lod, TileXY tile) const noexcept {
        auto it = color_map_.find(PageKey{ sd.stable_key, lod.k, 0u, tile.x, tile.y });
        if (it == color_map_.end() || it->second >= color_slots_.size()) return 0ULL;
        const ColorSlot& cs = color_slots_[it->second];
        return (cs.occupied && cs.klass == SlotClass::Cel) ? cs.px_hash : 0ULL;
    }
    uint64_t hash_skips() const noexcept { return hash_skips_; }

    template <typename UploadFn>
    bool commit_color_tile_impl(
        const SurfaceDesc& sd, Lod lod, TileXY tile, const TileReadMeta& meta, uint64_t px_hash, bool* out_hash_skip,
        UploadFn&& upload
    ) noexcept {
        if (out_hash_skip) *out_hash_skip = false;
        const PageKey pk{ sd.stable_key, lod.k, 0u, tile.x, tile.y };
        const uint64_t idh = hash_identity(meta.id);

        // Zero-VRAM fast path for uniform or completely empty tiles!
        if (meta.all_empty || meta.uniform) {
            // Release any old VRAM slot held by this key first
            auto it_old = color_map_.find(pk);
            if (it_old != color_map_.end()) {
                release_color_slot(it_old->second);
            }
            UniformEntry ue{};
            ue.id           = meta.id;
            ue.id_hash      = idh;
            ue.uniform_bgra = meta.all_empty ? 0u : meta.uniform_bgra;
            ue.all_empty    = meta.all_empty;
            ue.all_opaque   = !meta.all_empty && ((meta.uniform_bgra >> 24) == 255u);
            uniform_map_[pk] = ue;
            ++stats_.color_pages_uniform;
            return true;
        }

        // Remove from uniform map if previously uniform
        uniform_map_.erase(pk);

        uint32_t slot_idx = UINT32_MAX;
        auto it = color_map_.find(pk);
        if (it != color_map_.end()) {
            slot_idx = it->second;
            // Unchanged lazy / 3D tile (same 128-bit content hash as the resident page): no VRAM upload and no pixel
            // identity churn. The new TileIdentity is adopted; id_hash (the pixel identity the frame keys use) stays.
            ColorSlot& hs = color_slots_[slot_idx];
            if (px_hash != 0ULL && hs.occupied && hs.klass == SlotClass::Cel && hs.key == pk && hs.px_hash == px_hash &&
                hs.all_opaque == meta.all_opaque) {
                hs.id         = meta.id;
                hs.last_frame = cur_frame_;
                ++hash_skips_;
                if (out_hash_skip) *out_hash_skip = true;
                return true;
            }
        } else {
            slot_idx = alloc_color_slot(SlotClass::Cel, true);
            if (slot_idx == UINT32_MAX) return false;
        }

        ColorSlot& cs = color_slots_[slot_idx];
        if (!upload(cs)) return false;

        if (!cs.occupied) {
            ++stats_.color_pages_resident;
            ++cel_slots_live_;
        } else if (cs.key != pk) {
            color_map_.erase(cs.key);
        }
        if (cs.occupied && cs.klass != SlotClass::Cel) { // defensive: a cel never reuses a live pose / canon key
            if (cs.klass == SlotClass::Pose) { if (pose_slots_live_ > 0u) --pose_slots_live_; }
            else                             { if (canon_slots_live_ > 0u) --canon_slots_live_; }
            ++cel_slots_live_;
            cs.cover = CanonCover{};
            cs.canon_serial = 0u;
        }
        cs.klass        = SlotClass::Cel;
        cs.content      = ContentKey{};
        cs.occupied     = true;
        cs.key          = pk;
        cs.id           = meta.id;
        cs.id_hash      = idh;
        cs.px_hash      = px_hash;
        cs.last_frame   = cur_frame_;
        cs.all_opaque   = meta.all_opaque;
        cs.is_uniform   = false;
        cs.is_empty     = false;
        color_map_[pk]  = slot_idx;
        ++stats_.color_pages_uploaded;
        return true;
    }

    bool commit_mask_tile(
        const SurfaceDesc& sd, Lod lod, TileXY tile,
        const MaskReadMeta& meta, const uint8_t* a8_256x256
    ) noexcept {
        if (!ensure_mask_arena()) return false;
        const PageKey pk{ sd.stable_key, lod.k, 1u, tile.x, tile.y };
        const uint64_t idh = hash_identity(meta.id);

        uint32_t slot_idx = UINT32_MAX;
        auto it = mask_map_.find(pk);
        if (it != mask_map_.end()) {
            slot_idx = it->second;
        } else if (mask_free_next_ < mask_slots_.size()) {
            slot_idx = mask_free_next_++;
        } else {
            const uint32_t n = static_cast<uint32_t>(mask_slots_.size());
            for (uint32_t tries = 0u; tries < n; ++tries) {
                const uint32_t idx = (mask_clock_ + tries) % n;
                if (!mask_slots_[idx].occupied || mask_slots_[idx].last_frame.load() < cur_frame_) {
                    slot_idx = idx;
                    mask_clock_ = (idx + 1u) % n;
                    break;
                }
            }
        }
        if (slot_idx == UINT32_MAX) return false;
        MaskSlot& ms = mask_slots_[slot_idx];
        if (!meta.uniform) {
            D3D11_BOX box{};
            box.left   = ms.ref.slot_x() * 256u;
            box.top    = ms.ref.slot_y() * 256u;
            box.front  = 0u;
            box.right  = box.left + 256u;
            box.bottom = box.top + 256u;
            box.back   = 1u;
            const UINT subres = D3D11CalcSubresource(0u, ms.ref.slice(), 1u);
            ctx_->UpdateSubresource(mask_tex_.get(), subres, &box, a8_256x256, 256u, 0u);
        }
        if (ms.occupied && ms.key != pk) mask_map_.erase(ms.key);
        if (!ms.occupied) ++stats_.mask_pages_resident;
        ms.occupied   = true;
        ms.key        = pk;
        ms.id         = meta.id;
        ms.id_hash    = idh;
        ms.last_frame = cur_frame_;
        ms.is_uniform = meta.uniform;
        ms.uniform_a  = meta.uniform_a;
        mask_map_[pk] = slot_idx;
        return true;
    }

    ID3D11ShaderResourceView* src_srv(uint32_t arena) const noexcept {
        return (arena < kMaxSrcArenas) ? src_srv_[arena] : nullptr;
    }
    ID3D11ShaderResourceView* mask_srv() const noexcept { return mask_srv_; }
    ID3D11UnorderedAccessView* memo_uav() noexcept {
        ensure_memo_arena();
        return memo_uav_;
    }

    PoolStats stats() const noexcept {
        PoolStats s = stats_;
        s.pose_pages_resident = pose_slots_live_;
        s.cel_pages_resident  = cel_slots_live_;
        s.poses_live          = pose_dir_.size() - canon_spaces_live();
        s.pose_cap_slots      = pose_cap_slots();
        s.canon_slots_live    = canon_slots_live_;
        s.canon_spaces_live   = canon_spaces_live();
        s.canon_cap_slots     = canon_cap_slots();
        return s;
    }

    void reset_compile_stale_fallbacks() noexcept {
        stale_tile_fallbacks_pass_.store(0ULL, std::memory_order_relaxed);
    }
    void commit_compile_stale_fallbacks() noexcept {
        const uint64_t n = stale_tile_fallbacks_pass_.exchange(0ULL, std::memory_order_relaxed);
        if (n > 0ULL) stale_tile_fallbacks_.fetch_add(n, std::memory_order_relaxed);
    }
    uint64_t stale_tile_fallbacks() const noexcept {
        return stale_tile_fallbacks_.load(std::memory_order_relaxed);
    }

    bool debug_lookup_color_key(PageRef ref, PageKey& out) const noexcept {
        for (const auto& cs : color_slots_) {
            if (cs.occupied && cs.ref.bits == ref.bits) {
                out = cs.key;
                return true;
            }
        }
        return false;
    }

    bool debug_lookup_mask_key(PageRef ref, PageKey& out) const noexcept {
        for (const auto& ms : mask_slots_) {
            if (ms.occupied && ms.ref.bits == ref.bits) {
                out = ms.key;
                return true;
            }
        }
        return false;
    }

    void release_all() noexcept {
        for (uint32_t i = 0u; i < kMaxSrcArenas; ++i) {
            if (src_srv_[i]) { src_srv_[i]->Release(); src_srv_[i] = nullptr; }
            src_tex_[i].reset(); // bytes stay charged until the ledger's next fence retires
            src_arena_slices_[i] = 0u;
        }
        if (mask_srv_) { mask_srv_->Release(); mask_srv_ = nullptr; }
        mask_tex_.reset();
        if (memo_uav_) { memo_uav_->Release(); memo_uav_ = nullptr; }
        memo_tex_.reset();
        color_slots_.clear();
        color_map_.clear();
        uniform_map_.clear();
        color_free_next_ = 0u;
        color_clock_     = 0u;
        pose_dir_.clear();      // E82 pose cache: every pose page / canonical space died with the arenas
        pose_slots_live_ = 0u;
        canon_slots_live_ = 0u;
        cel_slots_live_  = 0u;
        mask_slots_.clear();
        mask_map_.clear();
        mask_free_next_  = 0u;
        mask_clock_      = 0u;
        memo_slots_.clear();
        memo_map_.clear();
        pending_memo_slots_.clear();
        memo_eph_ring_.clear();
        memo_eph_defer_.clear();
        memo_eph_head_   = 0u;
        memo_free_next_  = 0u;
        memo_clock_      = 0u;
        frame_keys_.clear();
        frame_win_ = FrameWindow{};
        stats_ = PoolStats{};
    }

private:
    struct UniformEntry {
        TileIdentity id{};
        uint64_t     id_hash      = 0ULL;
        uint32_t     uniform_bgra = 0u;
        bool         all_empty    = false;
        bool         all_opaque   = false;
        bool         pose         = false; // E82 pose cache: owned by a PoseRec (evicted with its pose)
        ContentKey   content{};            // pose tiles: content hash (audit)
    };

    // Shared by cel and pose lookups. id == nullptr = any identity (stale lookup: is_opaque forced false).
    bool try_hit_color_key(const PageKey& pk, const TileIdentity* id, bool touch, TilePageFacts& out) const noexcept {
        if (!color_map_.empty()) {
            auto it = color_map_.find(pk);
            if (it != color_map_.end()) {
                ColorSlot& cs = color_slots_[it->second];
                if (cs.occupied && (!id || cs.id == *id)) {
                    if (touch) cs.last_frame.touch(cur_frame_);
                    out.ref        = cs.ref;
                    out.is_opaque  = id ? cs.all_opaque : false;
                    out.pixel_hash = cs.id_hash;
                    return true;
                }
            }
        }
        if (!uniform_map_.empty()) {
            auto itu = uniform_map_.find(pk);
            if (itu != uniform_map_.end() && (!id || itu->second.id == *id)) {
                const auto& ue = itu->second;
                out.ref        = ue.all_empty ? PageRef::transparent() : PageRef::solid();
                out.solid_bgra = ue.uniform_bgra;
                out.is_uniform = true;
                out.is_opaque  = id ? ue.all_opaque : false;
                out.pixel_hash = ue.id_hash;
                return true;
            }
        }
        return false;
    }

    void touch_pose(uint64_t page_key) const noexcept {
        auto it = pose_dir_.find(page_key);
        if (it != pose_dir_.end()) const_cast<PoseRec&>(it->second).last_frame.touch(cur_frame_);
    }

    // E82 canonical 3D (Section 3.7): exact page or transparent; always Ready, never streamed, never a coarser LOD.
    TilePageFacts resolve_color_canon(const SurfaceDesc& sd, Lod lod, TileXY tile) const noexcept {
        TilePageFacts out{};
        out.state = TileState::Ready;
        if (!color_map_.empty() && tile.x >= 0 && tile.y >= 0) {
            auto it = color_map_.find(PageKey{ sd.stable_key, lod.k, 0u, tile.x, tile.y });
            if (it != color_map_.end() && it->second < color_slots_.size()) {
                ColorSlot& cs = color_slots_[it->second];
                if (cs.occupied && cs.klass == SlotClass::Canon) {
                    cs.last_frame.touch(cur_frame_);
                    touch_pose(sd.stable_key);
                    out.ref        = cs.ref;
                    out.is_opaque  = cs.all_opaque;
                    out.pixel_hash = cs.id_hash;
                    return out;
                }
            }
        }
        out.ref        = PageRef::transparent();
        out.pixel_hash = 0ULL;
        out.is_opaque  = false;
        return out;
    }

    // I-POSE-NOSTREAM / I-POSE-NOHOLE: hit -> exact Ready fact; miss -> Stale with (in order) the last good pose at
    // the same LOD, the last good pose at a coarser LOD, then transparent with missing_resident (first frame only).
    TilePageFacts resolve_color_pose(const SurfaceDesc& sd, Lod want_lod, TileXY tile) const noexcept {
        TilePageFacts out{};
        const uint64_t pgk = pose_page_key(sd.stable_key, sd.pose_key);
        const TileIdentity id = pose_tile_identity(sd, want_lod, tile);
        if (try_hit_color_key(PageKey{ pgk, want_lod.k, 0u, tile.x, tile.y }, &id, true, out)) {
            touch_pose(pgk);
            out.state = TileState::Ready;
            return out;
        }
        out = TilePageFacts{};
        const uint64_t fbk = sd.pose_fallback_key;
        if (fbk != 0ULL && fbk != pgk) {
            if (try_hit_color_key(PageKey{ fbk, want_lod.k, 0u, tile.x, tile.y }, nullptr, true, out)) {
                touch_pose(fbk);
                out.pixel_hash      ^= 0x5354414C45504F53ULL; // "STALEPOS": never equal to an exact key
                out.state            = TileState::Stale;
                out.missing_want     = false;
                out.missing_resident = false;
                out.is_opaque        = false;
                return out;
            }
            for (uint8_t s = 1u; static_cast<uint32_t>(want_lod.k) + s <= kMaxLod; ++s) {
                const TileXY ct{ static_cast<int16_t>(tile.x >> s), static_cast<int16_t>(tile.y >> s) };
                TilePageFacts anc{};
                if (try_hit_color_key(PageKey{ fbk, static_cast<uint8_t>(want_lod.k + s), 0u, ct.x, ct.y }, nullptr, true, anc)) {
                    touch_pose(fbk);
                    anc.pixel_hash      ^= 0x5354414C45504F53ULL;
                    anc.shift            = s;
                    anc.state            = TileState::Stale;
                    anc.missing_want     = false;
                    anc.missing_resident = true;
                    anc.is_opaque        = false;
                    return anc;
                }
            }
        }
        out.state            = TileState::Stale;
        out.missing_want     = false;
        out.missing_resident = true;
        out.is_opaque        = false;
        return out;
    }

    bool upload_color_slot(const ColorSlot& cs, const uint32_t* bgra_256x256) noexcept {
        const uint32_t arena = cs.ref.arena();
        if (arena >= kMaxSrcArenas || !src_tex_[arena] || !ctx_) return false;
        D3D11_BOX box{};
        box.left   = cs.ref.slot_x() * 256u;
        box.top    = cs.ref.slot_y() * 256u;
        box.front  = 0u;
        box.right  = box.left + 256u;
        box.bottom = box.top + 256u;
        box.back   = 1u;
        const UINT subres = D3D11CalcSubresource(0u, cs.ref.slice(), 1u);
        ctx_->UpdateSubresource(src_tex_[arena].get(), subres, &box, bgra_256x256, 256u * 4u, 0u);
        return true;
    }

    // GPU-side copy of one 256 x 256 tile from a staging texture into the slot (no CPU memcpy on the UI thread).
    bool copy_color_slot_from_staging(const ColorSlot& cs, ID3D11Texture2D* stage, uint32_t sx, uint32_t sy) noexcept {
        const uint32_t arena = cs.ref.arena();
        if (arena >= kMaxSrcArenas || !src_tex_[arena] || !ctx_ || !stage) return false;
        D3D11_BOX box{ sx, sy, 0u, sx + 256u, sy + 256u, 1u };
        const UINT subres = D3D11CalcSubresource(0u, cs.ref.slice(), 1u);
        ctx_->CopySubresourceRegion(src_tex_[arena].get(), subres, cs.ref.slot_x() * 256u, cs.ref.slot_y() * 256u, 0u,
                                    stage, 0u, &box);
        return true;
    }

    // Uploads `rect` of one slot (canonical strips); src points at the rect's top-left pixel.
    bool upload_color_slot_rect(const ColorSlot& cs, CanonRect rect, const uint32_t* src, uint32_t src_stride_px) noexcept {
        const uint32_t arena = cs.ref.arena();
        if (arena >= kMaxSrcArenas || !src_tex_[arena] || !ctx_ || !src || rect.empty() || src_stride_px == 0u) return false;
        D3D11_BOX box{};
        box.left   = cs.ref.slot_x() * 256u + static_cast<UINT>(rect.x0);
        box.top    = cs.ref.slot_y() * 256u + static_cast<UINT>(rect.y0);
        box.front  = 0u;
        box.right  = cs.ref.slot_x() * 256u + static_cast<UINT>(rect.x1);
        box.bottom = cs.ref.slot_y() * 256u + static_cast<UINT>(rect.y1);
        box.back   = 1u;
        const UINT subres = D3D11CalcSubresource(0u, cs.ref.slice(), 1u);
        ctx_->UpdateSubresource(src_tex_[arena].get(), subres, &box, src, src_stride_px * 4u, 0u);
        return true;
    }

    // Frees one occupied color slot (map entry + class counters). The slot keeps its PageRef.
    void release_color_slot(uint32_t idx) noexcept {
        if (idx >= color_slots_.size()) return;
        ColorSlot& cs = color_slots_[idx];
        if (!cs.occupied) return;
        auto it = color_map_.find(cs.key);
        if (it != color_map_.end() && it->second == idx) color_map_.erase(it);
        if (cs.klass == SlotClass::Pose)       { if (pose_slots_live_ > 0u) --pose_slots_live_; }
        else if (cs.klass == SlotClass::Canon) { if (canon_slots_live_ > 0u) --canon_slots_live_; }
        else                                   { if (cel_slots_live_ > 0u) --cel_slots_live_; }
        if (stats_.color_pages_resident > 0u) --stats_.color_pages_resident;
        cs.occupied     = false;
        cs.klass        = SlotClass::Cel;
        cs.content      = ContentKey{};
        cs.cover        = CanonCover{};
        cs.canon_serial = 0u;
        cs.canon_opaque = false;
        cs.canon_pin    = 0ULL;
        cs.px_hash      = 0ULL;
    }

    // Whole-pose / whole-space removal (slots verified by key and class, uniform entries, directory entry).
    void evict_pose_impl(uint64_t page_key, bool count_eviction) noexcept {
        auto it = pose_dir_.find(page_key);
        if (it == pose_dir_.end()) return;
        const SlotClass want = it->second.canon ? SlotClass::Canon : SlotClass::Pose;
        for (const uint32_t idx : it->second.slots) {
            if (idx >= color_slots_.size()) continue;
            const ColorSlot& cs = color_slots_[idx];
            if (cs.occupied && cs.klass == want && cs.key.surface_key == page_key) release_color_slot(idx);
        }
        for (const PageKey& k : it->second.uniform_keys) {
            auto itu = uniform_map_.find(k);
            if (itu != uniform_map_.end() && itu->second.pose) uniform_map_.erase(itu);
        }
        pose_dir_.erase(it);
        if (count_eviction) ++stats_.pose_evictions;
    }

    void compact_canon_slots(PoseRec& rec) noexcept {
        auto& sl = rec.slots;
        sl.erase(std::remove_if(sl.begin(), sl.end(), [&](uint32_t idx) {
            return idx >= color_slots_.size() || !color_slots_[idx].occupied || color_slots_[idx].klass != SlotClass::Canon ||
                   color_slots_[idx].key.surface_key != rec.page_key;
        }), sl.end());
        std::sort(sl.begin(), sl.end());
        sl.erase(std::unique(sl.begin(), sl.end()), sl.end());
    }

    PoseRec* find_or_add_canon(uint64_t page_key, const SurfaceDesc& sd) noexcept {
        auto it = pose_dir_.find(page_key);
        if (it != pose_dir_.end()) return it->second.canon ? &it->second : nullptr;
        while (pose_dir_.size() >= max_poses_) {
            if (!evict_lru_pose()) return nullptr;
        }
        PoseRec r{};
        r.page_key   = page_key;
        r.stable_key = sd.stable_key;
        r.pose_key   = sd.pose_key;
        r.last_frame = cur_frame_;
        r.canon      = true;
        auto ins = pose_dir_.emplace(page_key, std::move(r));
        return &ins.first->second;
    }

    // Directory entry of a pose, created on its first commit (capped at max_poses_: the LRU pose that was not
    // touched this frame is evicted first; with frozen admission a full directory refuses).
    PoseRec* find_or_add_pose(uint64_t page_key, const SurfaceDesc& sd, bool allow_evict_pose) noexcept {
        auto it = pose_dir_.find(page_key);
        if (it != pose_dir_.end()) return &it->second;
        // while, not if: after a live set_pose_limits() lowered max_poses, a single eviction per new pose would keep
        // the directory above the cap forever.
        while (pose_dir_.size() >= max_poses_) {
            if (!allow_evict_pose || !evict_lru_pose()) return nullptr;
        }
        PoseRec r{};
        r.page_key   = page_key;
        r.stable_key = sd.stable_key;
        r.pose_key   = sd.pose_key;
        r.last_frame = cur_frame_;
        auto ins = pose_dir_.emplace(page_key, std::move(r));
        return &ins.first->second;
    }

    // Evicts the least recently used (non-canon) pose whose pages were not touched in the current frame (I-POSE-EVICT).
    bool evict_lru_pose(uint64_t except_key = 0ULL) noexcept {
        uint64_t best_key = 0ULL, best_frame = UINT64_MAX;
        for (const auto& kv : pose_dir_) {
            if (kv.second.canon || kv.first == except_key) continue;
            const uint64_t lf = kv.second.last_frame.load();
            if (lf >= cur_frame_) continue;
            if (lf < best_frame) { best_frame = lf; best_key = kv.first; }
        }
        if (best_frame == UINT64_MAX) return false;
        evict_pose(best_key);
        return true;
    }

    bool try_hit_color_lod(const SurfaceDesc& sd, Lod lod, TileXY tile, TilePageFacts& out) const noexcept {
        TileIdentity live_id{};
        if (!cur_src_->peek_color_identity(sd, lod, tile, live_id)) {
            if (sd.def_fill == 0u) {
                out.ref        = PageRef::transparent();
                out.pixel_hash = 0ULL;
                return true;
            }
            out.ref        = PageRef::solid();
            out.solid_bgra = (static_cast<uint32_t>(sd.def_fill) << 24) | 0x00FFFFFFu;
            out.is_uniform = true;
            out.is_opaque  = (sd.def_fill == 255u);
            out.pixel_hash = 0x534F4C4944000000ULL ^ out.solid_bgra;
            return true;
        }
        // VRAM color atlas first (99%+ of occupied non-uniform tiles hit on first lookup), then the uniform cache.
        return try_hit_color_key(PageKey{ sd.stable_key, lod.k, 0u, tile.x, tile.y }, &live_id, true, out);
    }

    // Lookup last resident color page by PageKey alone (ignoring live TileIdentity mismatch or released CPU tile).
    bool try_hit_color_lod_stale(const SurfaceDesc& sd, Lod lod, TileXY tile, TilePageFacts& out) const noexcept {
        if (!try_hit_color_key(PageKey{ sd.stable_key, lod.k, 0u, tile.x, tile.y }, nullptr, true, out)) return false;
        out.pixel_hash ^= 0x5354414C454C4F44ULL;
        return true;
    }

    bool try_hit_mask_lod_stale(const SurfaceDesc& sd, Lod lod, TileXY tile, TilePageFacts& out) const noexcept {
        const PageKey pk{ sd.stable_key, lod.k, 1u, tile.x, tile.y };
        if (!mask_map_.empty()) {
            auto it = mask_map_.find(pk);
            if (it != mask_map_.end()) {
                MaskSlot& ms = mask_slots_[it->second];
                if (ms.occupied) {
                    ms.last_frame.touch(cur_frame_);
                    out.ref        = ms.is_uniform ? PageRef::solid_mask(ms.uniform_a) : ms.ref;
                    out.pixel_hash = ms.id_hash ^ 0x5354414C454D534BULL;
                    return true;
                }
            }
        }
        return false;
    }

    bool grow_src_arena() noexcept {
        if (!dev_) return false;
        uint32_t total_slices = 0u;
        uint32_t next_arena   = kMaxSrcArenas;
        for (uint32_t a = 0u; a < kMaxSrcArenas; ++a) {
            total_slices += src_arena_slices_[a];
            if (!src_tex_[a] && next_arena == kMaxSrcArenas) next_arena = a;
        }
        if (next_arena >= kMaxSrcArenas || total_slices >= src_max_slices_total_) return false;

        static constexpr uint32_t kArenaSchedule[4] = { 4u, 16u, 32u, 128u };
        uint32_t want_slices = kArenaSchedule[next_arena];
        const uint32_t rem = src_max_slices_total_ - total_slices;
        if (want_slices > rem) want_slices = rem;
        if (want_slices == 0u) return false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width          = 2048u;
        td.Height         = 2048u;
        td.MipLevels      = 1u;
        td.ArraySize      = want_slices;
        td.Format         = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1u;
        td.Usage          = D3D11_USAGE_DEFAULT;
        td.BindFlags      = D3D11_BIND_SHADER_RESOURCE;

        GpuTex tex;
        if (!tex.create(dev_, td, nullptr, *led_, VramCat::Arena)) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Texture2DArray.MipLevels = 1u;
        sd.Texture2DArray.ArraySize = want_slices;
        ID3D11ShaderResourceView* srv = nullptr;
        if (FAILED(dev_->CreateShaderResourceView(tex.get(), &sd, &srv)) || !srv) {
            return false; // `tex` releases itself into the ledger's pending list
        }
        src_tex_[next_arena]          = std::move(tex);
        src_srv_[next_arena]          = srv;
        src_arena_slices_[next_arena] = want_slices;
        stats_.vram_bytes_allocated  += static_cast<uint64_t>(want_slices) * kColorSliceBytes;

        try {
            color_slots_.reserve(color_slots_.size() + static_cast<size_t>(want_slices) * kTilesPerSlice);
            for (uint32_t s = 0u; s < want_slices; ++s) {
                for (uint32_t ty = 0u; ty < 8u; ++ty) {
                    for (uint32_t tx = 0u; tx < 8u; ++tx) {
                        ColorSlot cs{};
                        cs.ref = PageRef::make_src(next_arena, s, tx, ty);
                        color_slots_.push_back(cs);
                    }
                }
            }
        } catch (...) {
            return false;
        }
        return true;
    }

    // Canonical design Section 3.7 / 4.1 (I-POSE-WHOLE): returns a free (unoccupied) slot for class `want`. A Pose slot
    // is never taken singly by anyone; a pose leaves whole through evict_lru_pose(). A page touched in the current frame
    // is never evicted. Pose and Canon each count against their OWN cap (pose_cap_slots / canon_cap_slots).
    // A canonical tile pinned by the current paint (canon_pinned, Bug B) is never taken by any class.
    //   Cel:   free slot; grow; untouched Cel; untouched Canon while canon > canon_cap / 2; then whole LRU poses while
    //          pose > pose_floor.
    //   Pose:  at pose_cap one whole LRU pose, only when allow_evict_pose; then free slot; grow; untouched Cel while
    //          cel > cel_floor; with nothing else one whole LRU pose (allow_evict_pose). Never a Canon slot.
    //   Canon: at canon_cap an untouched Canon tile (never a pose); below it free slot; grow; untouched Cel while
    //          cel > cel_floor (Bug A: excess Cel before anything else); untouched Canon (clock); only then one whole
    //          LRU pose above pose_floor, and never while the pose thrash guard is frozen.
    uint32_t first_unoccupied_slot() noexcept {
        const uint32_t n = static_cast<uint32_t>(color_slots_.size());
        for (uint32_t tries = 0u; tries < n; ++tries) {
            const uint32_t idx = (color_clock_ + tries) % n;
            if (!color_slots_[idx].occupied) { color_clock_ = (idx + 1u) % n; return idx; }
        }
        return UINT32_MAX;
    }
    template <typename Pred>
    uint32_t clock_take(Pred&& ok) noexcept {
        const uint32_t n = static_cast<uint32_t>(color_slots_.size());
        for (uint32_t tries = 0u; tries < n; ++tries) {
            const uint32_t idx = (color_clock_ + tries) % n;
            const ColorSlot& cs = color_slots_[idx];
            if (!ok(cs)) continue;
            color_clock_ = (idx + 1u) % n;
            if (cs.occupied) {
                if (cs.klass == SlotClass::Pose) ++stats_.pose_orphans; // only an orphan pose slot is ever a victim
                ++stats_.color_pages_evicted;
                release_color_slot(idx);
            }
            return idx;
        }
        return UINT32_MAX;
    }
    bool orphan_pose_slot(const ColorSlot& cs) const noexcept {
        if (!cs.occupied || cs.klass != SlotClass::Pose) return false;
        auto it = pose_dir_.find(cs.key.surface_key);
        return it == pose_dir_.end() || it->second.canon;
    }
    uint32_t alloc_color_slot(SlotClass want, bool allow_evict_pose) noexcept {
        const uint32_t cap        = pose_cap_slots();
        const uint32_t ccap       = canon_cap_slots();
        const uint32_t pose_floor = pose_floor_slots();
        const uint32_t cel_floor  = cel_floor_slots();
        auto untouched = [&](const ColorSlot& cs) noexcept {
            return cs.occupied && cs.last_frame.load() < cur_frame_ && !canon_pinned(cs);
        };
        auto take_free = [&]() noexcept -> uint32_t {
            if (color_free_next_ < color_slots_.size()) return color_free_next_++;
            if (grow_src_arena() && color_free_next_ < color_slots_.size()) return color_free_next_++;
            return UINT32_MAX;
        };
        uint32_t idx = UINT32_MAX;
        if (want == SlotClass::Pose) {
            while (pose_slots_live_ >= cap) {
                if (!allow_evict_pose || !evict_lru_pose()) return UINT32_MAX;
            }
            if ((idx = take_free()) != UINT32_MAX) return idx;
            idx = clock_take([&](const ColorSlot& cs) noexcept {
                return !canon_pinned(cs) && (!cs.occupied || orphan_pose_slot(cs) ||
                       (untouched(cs) && cs.klass == SlotClass::Cel && cel_slots_live_ > cel_floor));
            });
            if (idx != UINT32_MAX) return idx;
            if (allow_evict_pose && evict_lru_pose()) return first_unoccupied_slot();
            return UINT32_MAX;
        }
        if (want == SlotClass::Cel) {
            if ((idx = take_free()) != UINT32_MAX) return idx;
            idx = clock_take([&](const ColorSlot& cs) noexcept {
                return !canon_pinned(cs) && (!cs.occupied || orphan_pose_slot(cs) || (untouched(cs) && cs.klass == SlotClass::Cel));
            });
            if (idx != UINT32_MAX) return idx;
            idx = clock_take([&](const ColorSlot& cs) noexcept {
                return untouched(cs) && cs.klass == SlotClass::Canon && canon_slots_live_ > ccap / 2u;
            });
            if (idx != UINT32_MAX) return idx;
            while (pose_slots_live_ > pose_floor) {
                if (!evict_lru_pose()) break;
                if ((idx = first_unoccupied_slot()) != UINT32_MAX) return idx;
            }
            return UINT32_MAX;
        }
        // SlotClass::Canon: its own cap; at the cap it recycles its own untouched tiles only (never a pose).
        if (canon_slots_live_ >= ccap) {
            return clock_take([&](const ColorSlot& cs) noexcept { return untouched(cs) && cs.klass == SlotClass::Canon; });
        }
        if ((idx = take_free()) != UINT32_MAX) return idx;
        idx = clock_take([&](const ColorSlot& cs) noexcept { return !canon_pinned(cs) && (!cs.occupied || orphan_pose_slot(cs)); });
        if (idx != UINT32_MAX) return idx;
        // Bug A: excess untouched Cel pages above cel_floor go first (else Canon stays trapped far below its cap while
        // Cel hogs the slots above its floor); then untouched canonical tiles; a whole pose only as the last resort.
        idx = clock_take([&](const ColorSlot& cs) noexcept {
            return untouched(cs) && cs.klass == SlotClass::Cel && cel_slots_live_ > cel_floor;
        });
        if (idx != UINT32_MAX) return idx;
        idx = clock_take([&](const ColorSlot& cs) noexcept { return untouched(cs) && cs.klass == SlotClass::Canon; });
        if (idx != UINT32_MAX) return idx;
        if (!pose_frozen_ && pose_slots_live_ > pose_floor && evict_lru_pose()) return first_unoccupied_slot();
        return UINT32_MAX;
    }

    bool ensure_mask_arena() noexcept {
        if (mask_tex_ && mask_srv_) return true;
        if (!dev_) return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width          = 2048u;
        td.Height         = 2048u;
        td.MipLevels      = 1u;
        td.ArraySize      = mask_max_slices_;
        td.Format         = DXGI_FORMAT_R8_UINT;
        td.SampleDesc.Count = 1u;
        td.Usage          = D3D11_USAGE_DEFAULT;
        td.BindFlags      = D3D11_BIND_SHADER_RESOURCE;
        if (!mask_tex_.create(dev_, td, nullptr, *led_, VramCat::Arena)) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Texture2DArray.MipLevels = 1u;
        sd.Texture2DArray.ArraySize = mask_max_slices_;
        if (FAILED(dev_->CreateShaderResourceView(mask_tex_.get(), &sd, &mask_srv_)) || !mask_srv_) {
            mask_tex_.reset();
            return false;
        }
        stats_.vram_bytes_allocated += static_cast<uint64_t>(mask_max_slices_) * kMaskSliceBytes;
        mask_slots_.clear();
        try {
            mask_slots_.reserve(static_cast<size_t>(mask_max_slices_) * kTilesPerSlice);
            for (uint32_t s = 0u; s < mask_max_slices_; ++s) {
                for (uint32_t ty = 0u; ty < 8u; ++ty) {
                    for (uint32_t tx = 0u; tx < 8u; ++tx) {
                        MaskSlot ms{};
                        ms.ref = PageRef::make_mask(s, tx, ty);
                        mask_slots_.push_back(ms);
                    }
                }
            }
        } catch (...) {
            return false;
        }
        return true;
    }

    MemoSlot* lookup_committed_memo(ContentKey key) const noexcept { // memo_slots_ is mutable (atomic stamps)
        if (key.empty() || memo_map_.empty()) return nullptr;
        auto it = memo_map_.find(key);
        if (it == memo_map_.end()) return nullptr;
        MemoSlot& ms = memo_slots_[it->second];
        if (!ms.occupied || !ms.committed || ms.key != key) return nullptr;
        return &ms;
    }

    // Slot index of a Memo PageRef (ensure_memo_arena lays slots out slice-major, then row, then column).
    static uint32_t memo_slot_index(PageRef ref) noexcept {
        if (ref.kind() != PageKind::Memo) return UINT32_MAX;
        return ref.slice() * kTilesPerSlice + ref.slot_y() * 8u + ref.slot_x();
    }

    bool ensure_memo_arena() noexcept {
        if (memo_tex_ && memo_uav_) return true;
        if (!dev_) return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width          = 2048u;
        td.Height         = 2048u;
        td.MipLevels      = 1u;
        td.ArraySize      = memo_max_slices_;
        td.Format         = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1u;
        td.Usage          = D3D11_USAGE_DEFAULT;
        td.BindFlags      = D3D11_BIND_UNORDERED_ACCESS;
        if (!memo_tex_.create(dev_, td, nullptr, *led_, VramCat::Arena)) return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
        ud.Texture2DArray.ArraySize = memo_max_slices_;
        if (FAILED(dev_->CreateUnorderedAccessView(memo_tex_.get(), &ud, &memo_uav_)) || !memo_uav_) {
            memo_tex_.reset();
            return false;
        }
        stats_.vram_bytes_allocated += static_cast<uint64_t>(memo_max_slices_) * kColorSliceBytes;
        memo_slots_.clear();
        try {
            memo_slots_.reserve(static_cast<size_t>(memo_max_slices_) * kTilesPerSlice);
            for (uint32_t s = 0u; s < memo_max_slices_; ++s) {
                for (uint32_t ty = 0u; ty < 8u; ++ty) {
                    for (uint32_t tx = 0u; tx < 8u; ++tx) {
                        MemoSlot ms{};
                        ms.ref = PageRef::make_memo(s, tx, ty);
                        memo_slots_.push_back(ms);
                    }
                }
            }
        } catch (...) {
            return false;
        }
        return true;
    }

    ID3D11Device*        dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    VramLedger           null_ledger_{};
    VramLedger*          led_ = &null_ledger_;
    uint64_t             arena_headroom_       = 0ULL;
    uint32_t             memo_share_pct_       = kDefaultMemoSharePct;
    uint32_t             src_max_slices_total_ = 48u;
    uint32_t             memo_max_slices_      = 12u;
    uint32_t             mask_max_slices_      = 4u;

    const SurfaceTable*   cur_surfaces_ = nullptr;
    const TileDataSource* cur_src_      = nullptr;
    uint64_t              cur_frame_    = 1ULL;

    GpuTex                    src_tex_[kMaxSrcArenas]{};
    ID3D11ShaderResourceView* src_srv_[kMaxSrcArenas]{};
    uint32_t                  src_arena_slices_[kMaxSrcArenas]{};
    mutable std::vector<ColorSlot>                 color_slots_;
    std::unordered_map<PageKey, uint32_t, PageKeyHash> color_map_;
    std::unordered_map<PageKey, UniformEntry, PageKeyHash> uniform_map_;
    uint32_t                  color_free_next_ = 0u;
    uint32_t                  color_clock_     = 0u;
    // E82 pose cache (Section 4.9 / 4.13): directory mutated on the UI thread only; class counters.
    std::unordered_map<uint64_t, PoseRec> pose_dir_;
    uint32_t                  pose_slots_live_ = 0u;
    uint32_t                  canon_slots_live_ = 0u;   // E82 canonical 3D tile pages
    uint64_t                  canon_pin_epoch_  = 0ULL; // Bug B: bumped once per canonical paint (begin_canon_paint)
    std::vector<uint32_t>     canon_zero_;              // zero tile for a fresh canonical slot
    std::vector<uint32_t>     canon_apron_;             // replicated-edge staging for canonical aprons
    uint32_t                  cel_slots_live_  = 0u;
    uint32_t                  pose_cap_pct_    = kDefaultPoseVramPct;
    uint32_t                  max_poses_       = kDefaultPoseMaxPoses;
    bool                      pose_frozen_     = false;

    GpuTex                    mask_tex_{};
    ID3D11ShaderResourceView* mask_srv_ = nullptr;
    mutable std::vector<MaskSlot>                  mask_slots_;
    std::unordered_map<PageKey, uint32_t, PageKeyHash> mask_map_;
    uint32_t                  mask_free_next_ = 0u;
    uint32_t                  mask_clock_     = 0u;

    GpuTex                     memo_tex_{};
    ID3D11UnorderedAccessView* memo_uav_ = nullptr;
    mutable std::vector<MemoSlot>                        memo_slots_;
    std::unordered_map<ContentKey, uint32_t, ContentKeyHash> memo_map_;
    std::vector<uint32_t>                                pending_memo_slots_;
    std::vector<uint32_t>                                written_memo_refs_scratch_;
    uint32_t                   memo_free_next_ = 0u;
    uint32_t                   memo_clock_     = 0u;
    uint64_t                   hash_skips_ = 0ULL;
    std::vector<uint32_t>      memo_eph_ring_;          // committed ephemeral slots, oldest first
    std::vector<uint32_t>      memo_eph_defer_;         // popped while still live this frame
    size_t                     memo_eph_head_  = 0u;
    uint64_t                   memo_ephemeral_recycled_ = 0ULL;

    FrameWindow             frame_win_{};
    std::vector<ContentKey> frame_keys_;

    PoolStats               stats_{};
    mutable std::atomic<uint64_t> stale_tile_fallbacks_{0};
    mutable std::atomic<uint64_t> stale_tile_fallbacks_pass_{0};
};

// ============================================================================
// Headless-Capable D3D11 GPU Playback Renderer Engine
// ============================================================================

struct FrameRenderStats {
    uint32_t plan_us          = 0u;
    uint32_t upload_us        = 0u;
    uint32_t dispatch_us      = 0u;
    uint32_t tiles_dispatched = 0u;
    uint32_t tiles_skipped    = 0u;
    uint32_t tiles_uploaded   = 0u;
    uint32_t tiles_deferred   = 0u;
    uint32_t read_failures    = 0u;
    uint32_t resample_jobs    = 0u;
    uint32_t total_ops        = 0u;
    uint32_t prefix_memo_hits = 0u;
    uint32_t folder_memo_hits = 0u;
    uint32_t occluded_ops     = 0u;
    bool     exact            = true;
};

struct FrameResult {
    bool                      ok         = false;
    ID3D11ShaderResourceView* canvas_srv = nullptr;
    int32_t                   w          = 0; // FrameWindow allocation width (texture), not the canvas
    int32_t                   h          = 0;
    int32_t                   org_x      = 0; // composite-LOD pixel of texel (0, 0) (= FrameWindow origin)
    int32_t                   org_y      = 0;
    FrameWindow               window{};
    Lod                       lod{ 0u };
    bool                      exact               = true;
    bool                      has_stale           = false; // PR 1C: a Stale CspLazy tile was displayed (retry next frame)
    bool                      has_missing_content = false; // deferred uploads, missing/coarser stale tiles, or pool/memo drop
    bool                      device_lost         = false;
    FrameRenderStats          stats{};
};

// Engine VRAM configuration (I-VRAM-ORDER). `caps` is the fixed FrameWindow reservation (derived from
// the largest monitor in the live renderer); `external` = presenter bytes charged to the same budget.
struct EngineVramConfig {
    FrameWindowCaps caps{};
    uint32_t        lut_mb   = kDefaultLutMb;
    uint64_t        external = 0ULL;
    uint32_t        memo_share_pct = PagePool::kDefaultMemoSharePct; // gpu_playback_memo_share_pct (15..60)
};

class GpuPlaybackEngine {
public:
    bool init(ID3D11Device* dev, ID3D11DeviceContext* ctx, uint64_t dev_gen, uint64_t vram_budget_bytes,
              const EngineVramConfig& vcfg = EngineVramConfig{}) noexcept {
        if (!dev || !ctx) return false;
        if (ready_ && dev_ == dev && dev_gen_ == dev_gen) return true;
        release_all();
        device_lost_ = false;
        last_device_lost_hr_ = S_OK;
        // Fixed reservation order (I-VRAM-ORDER): FrameWindow -> LutBank/ProofLut -> PagePool arenas.
        FrameWindowCaps caps = vcfg.caps;
        caps.cap_w = std::clamp<int32_t>(snap_up_i32(caps.cap_w, kWindowSnapPx), kWindowSnapPx, kMaxWindowDim);
        caps.cap_h = std::clamp<int32_t>(snap_up_i32(caps.cap_h, kWindowSnapPx), kWindowSnapPx, kMaxWindowDim);
        const VramPlan plan = plan_vram_reservations(
            vram_budget_bytes, vcfg.external, frame_window_bytes(caps), static_cast<uint64_t>(vcfg.lut_mb) << 20);
        last_plan_status_ = plan.status;
        if (!plan.ok()) {
            ++budget_refusals_;
            return false; // BudgetTooSmall: caller stays on Stock; nothing was allocated
        }
        caps_    = caps;
        vcfg_    = vcfg;
        vcfg_.caps = caps;
        dev_     = dev;
        ctx_     = ctx;
        dev_gen_ = dev_gen;
        ledger_.bind(dev_, ctx_);
        ledger_.set_plan(plan);
        ledger_.set_external(VramCat::Presenter, vcfg.external);

        if (FAILED(dev_->CreateComputeShader(dxbc::kTileVmCS, sizeof(dxbc::kTileVmCS), nullptr, &cs_tile_vm_)) || !cs_tile_vm_) {
            release_all();
            return false;
        }
        if (FAILED(dev_->CreateComputeShader(dxbc::kResampleAffineCS, sizeof(dxbc::kResampleAffineCS), nullptr, &cs_resample_)) || !cs_resample_) {
            release_all();
            return false;
        }
        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth      = 16u;
        cbd.Usage          = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (!frame_cb_.create(dev_, cbd, nullptr, ledger_, VramCat::Buffer)) {
            release_all();
            return false;
        }
        D3D11_BUFFER_DESC mcbd{};
        mcbd.ByteWidth      = 32u;
        mcbd.Usage          = D3D11_USAGE_DYNAMIC;
        mcbd.BindFlags      = D3D11_BIND_CONSTANT_BUFFER;
        mcbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        // Zoomed-out views need the edge-clamped mips: GenerateMips() averages the padding outside the canvas into its
        // border. Without this shader the engine is not usable.
        const bool edge_cb_ok = edge_mip_cb_.create(dev_, mcbd, nullptr, ledger_, VramCat::Buffer);
        init_edge_mip_cs();
        if (!edge_cb_ok || !cs_edge_mip_) {
            release_all();
            return false;
        }
        // I-VRAM-ORDER step 2: the LutBank atlas lives inside the fixed `lut_reserve` (charged VramCat::Lut).
        if (!create_lut_texture()) {
            release_all();
            return false;
        }
        pool_.bind_device(dev_, ctx_, &ledger_, plan.arena_headroom, vcfg_.memo_share_pct);
        ready_ = true;
        return true;
    }

    // PR 2A: generation-immutable LUT store (I-LUT-IMMUTABLE). Mutated only on the D3D11 owner / UI thread
    // between wait_preplan_done() and the next kick_async_preplan() (I-UI-ORDER); dirty rows are uploaded
    // right before the next TileVmCS dispatch.
    LutBank&       lut_bank() noexcept { return lut_bank_; }
    const LutBank& lut_bank() const noexcept { return lut_bank_; }
    uint64_t       lut_uploads() const noexcept { return lut_uploads_; }
    // PR 2B: tetrahedral 3D LUT atlas (t8). Slot count sized from the lut reserve (0 = 3D LUTs disabled).
    Lut3DBank&       lut3d_bank() noexcept { return lut3d_bank_; }
    const Lut3DBank& lut3d_bank() const noexcept { return lut3d_bank_; }
    uint64_t         lut_vram_bytes() const noexcept { return lut_tex_.bytes() + lut3d_tex_.bytes() + proof_tex_.bytes(); }

    // PR 2B: Color Profile Proofing LUT (52^3 tetrahedral nodes, VramCat::Lut) sampled by the presenter's
    // vp_ps_ proof pass. Uploaded on the D3D11 owner / UI thread; `proof_key()` = content hash resident.
    bool proof_available() const noexcept { return proof_srv_ != nullptr; }
    bool upload_proof_lut(const uint32_t* nodes, uint32_t n, uint64_t content_hash) noexcept {
        if (!ctx_ || !proof_tex_ || !nodes || n < 2u || static_cast<uint64_t>(n) * n * n > Lut3DBank::kSlotWords) return false;
        if (content_hash == 0ULL) return false;
        if (proof_key_ == content_hash && proof_n_ == n) return true;
        try {
            std::vector<uint32_t> words(Lut3DBank::kSlotWords, 0u);
            std::memcpy(words.data(), nodes, static_cast<size_t>(n) * n * n * sizeof(uint32_t));
            ctx_->UpdateSubresource(proof_tex_.get(), 0u, nullptr, words.data(), GP_LUT3D_ATLAS_W * sizeof(uint32_t), 0u);
        } catch (...) {
            return false;
        }
        proof_key_ = content_hash;
        proof_n_   = n;
        ++proof_uploads_;
        return true;
    }
    void     clear_proof() noexcept { proof_key_ = 0ULL; proof_n_ = 0u; }
    uint64_t proof_key() const noexcept { return proof_key_; }
    uint32_t proof_n() const noexcept { return proof_n_; }
    uint64_t proof_uploads() const noexcept { return proof_uploads_; }
    ID3D11ShaderResourceView* proof_srv() const noexcept { return (proof_key_ != 0ULL) ? proof_srv_ : nullptr; }

    // Session arm (Idle -> Armed): re-plan the budget against a freshly sampled non-E82 private usage
    // and the presenter's live bytes. Never frees or shrinks arenas that already exist; returns false
    // (BudgetTooSmall -> Stock) when the floor is not met.
    bool rebudget(uint64_t vram_budget_bytes, uint64_t external_bytes) noexcept {
        if (!ready_) return false;
        const VramPlan plan = plan_vram_reservations(
            vram_budget_bytes, external_bytes, frame_window_bytes(caps_), static_cast<uint64_t>(vcfg_.lut_mb) << 20);
        last_plan_status_ = plan.status;
        ledger_.set_external(VramCat::Presenter, external_bytes);
        if (!plan.ok()) {
            ++budget_refusals_;
            return false;
        }
        vcfg_.external = external_bytes;
        ledger_.set_plan(plan);
        pool_.set_arena_headroom(plan.arena_headroom, vcfg_.memo_share_pct);
        return true;
    }

    // Retire fence-pending frees (cheap; call once per frame on the D3D11 owner thread).
    void poll_vram() noexcept {
        ledger_.fence_pending();
        ledger_.poll();
    }

    const VramLedger&     ledger()           const noexcept { return ledger_; }
    VramPlanStatus        last_plan_status() const noexcept { return last_plan_status_; }
    uint64_t              budget_refusals()  const noexcept { return budget_refusals_; }
    const FrameWindowCaps& frame_caps()      const noexcept { return caps_; }
    const FrameWindow&    frame_window()     const noexcept { return fw_; }
    uint64_t              window_shifts()         const noexcept { return window_shifts_; }
    uint64_t              window_reallocs()       const noexcept { return window_reallocs_; }
    uint64_t              window_refusals()       const noexcept { return window_refusals_; }
    uint64_t              pool_exhausted_frames() const noexcept { return pool_exhausted_frames_; }
    uint64_t              memo_exhausted_frames() const noexcept { return memo_exhausted_frames_; }
    uint64_t              solid_palette_overflows() const noexcept { return solid_palette_overflows_; }
    // I-SOLID-PAL test seams: the last built ResampleCS page table + palette.
    const std::vector<uint32_t>& debug_resample_page_table() const noexcept { return pt_cpu_; }
    const std::vector<uint32_t>& debug_resample_palette()    const noexcept { return rpal_cpu_; }
    uint32_t              hint_y_strips()         const noexcept { return hint_y_strips_; }
    // M4: memo slots (pinned + required) the last finished frame needed, summed over its strips / sub-windows.
    uint32_t              memo_need_last()        const noexcept { return memo_need_last_; }
    ID3D11Texture2D*      debug_frame_tex()  const noexcept { return frame_tex_.get(); }

    bool     is_ready()   const noexcept { return ready_; }
    uint64_t device_gen() const noexcept { return dev_gen_; }
    bool     device_lost() const noexcept { return device_lost_; }
    HRESULT  last_device_lost_hr() const noexcept { return last_device_lost_hr_; }
    bool     note_d3d_hr(HRESULT hr) noexcept {
        if (is_device_removed(dev_, hr)) {
            device_lost_ = true;
            last_device_lost_hr_ = is_device_lost_hr(hr)
                ? hr
                : (dev_ ? dev_->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED);
            return true;
        }
        return false;
    }
    PoolStats pool_stats() const noexcept { return pool_.stats(); }
    uint64_t stale_tile_fallbacks() const noexcept { return pool_.stale_tile_fallbacks(); }
    std::vector<MaterializeReq> last_stale_;   // Section 5.3: Stale notes of the last frame (all strips)
    uint32_t                    last_wants_ = 0u;
    PagePool& debug_pool() noexcept { return pool_; }

    // Section 5.3: Stale notes / stream wants of the frame being finished (capped like FramePlan::mat_reqs).
    void note_frame_notes(const FramePlan& pl) noexcept {
        const size_t room = (last_stale_.size() < kMaxMatReqs) ? (kMaxMatReqs - last_stale_.size()) : 0u;
        const size_t n = std::min(room, pl.mat_reqs.size());
        try {
            last_stale_.insert(last_stale_.end(), pl.mat_reqs.begin(), pl.mat_reqs.begin() + static_cast<ptrdiff_t>(n));
        } catch (...) {}
        last_wants_ += static_cast<uint32_t>(std::min<size_t>(pl.wants.size(), 0xFFFFFFu));
    }
    const FramePlan& debug_plan() const noexcept { return plan_; }

    void invalidate_frame_cache() noexcept {
        pool_.invalidate_frame_keys();
    }

    void invalidate_frame_tiles(Lod lod, int32_t tx0, int32_t ty0, int32_t tx1, int32_t ty1) noexcept {
        pool_.invalidate_frame_tiles(lod, tx0, ty0, tx1, ty1);
    }

    // PR 3B (ProxyFx, UI thread between wait_preplan_done() and kick_async_preplan(), I-UI-ORDER): PagePool-first
    // probe and direct upload of a CompositeLayerFx tile read back from the transient scratch offscreen.
    bool proxy_color_resident(const SurfaceDesc& sd, Lod lod, TileXY tile, const TileIdentity& id) const noexcept {
        return ready_ && pool_.color_resident(sd, lod, tile, id);
    }
    bool commit_proxy_color_tile(const SurfaceDesc& sd, Lod lod, TileXY tile, const TileReadMeta& meta,
                                 const uint32_t* bgra_256x256) noexcept {
        if (!ready_ || !bgra_256x256 || !sd.is_proxy_fx()) return false;
        return pool_.commit_color_tile(sd, lod, tile, meta, bgra_256x256);
    }

    // E82 pose cache (UI thread between wait_preplan_done() and kick_async_preplan(), I-UI-ORDER / I-POSE-UI).
    bool pose_color_resident(const SurfaceDesc& sd, Lod lod, TileXY tile) const noexcept {
        return ready_ && pool_.pose_color_resident(sd, lod, tile);
    }
    bool pose_content(const SurfaceDesc& sd, Lod lod, TileXY tile, ContentKey& out) const noexcept {
        out = ContentKey{};
        return ready_ && pool_.pose_content(sd, lod, tile, out);
    }
    bool commit_pose_color_tile(const SurfaceDesc& sd, Lod lod, TileXY tile, const TileReadMeta& meta,
                                const uint32_t* bgra_256x256, ContentKey content, bool allow_evict_pose) noexcept {
        if (!ready_ || !bgra_256x256 || !sd.is_pose_keyed()) return false;
        return pool_.commit_pose_color_tile(sd, lod, tile, meta, bgra_256x256, content, allow_evict_pose);
    }
    void set_pose_limits(uint32_t vram_pct, uint32_t max_poses) noexcept { pool_.set_pose_limits(vram_pct, max_poses); }
    void purge_poses() noexcept { pool_.purge_poses(); }
    uint32_t pose_cap_slots() const noexcept { return pool_.pose_cap_slots(); }
    uint32_t canon_cap_slots() const noexcept { return pool_.canon_cap_slots(); }
    void     set_pose_frozen(bool frozen) noexcept { pool_.set_pose_frozen(frozen); }
    uint64_t memo_ephemeral_recycled() const noexcept { return pool_.memo_ephemeral_recycled(); }
    ID3D11Device* device() const noexcept { return dev_; }
    // E82 pose hygiene (canonical design Section 4; UI thread, quiet pool).
    bool     pose_known(uint64_t page_key) const noexcept { return ready_ && pool_.pose_known(page_key); }
    void     evict_pose(uint64_t page_key) noexcept { if (ready_) pool_.evict_pose(page_key); }
    uint32_t pose_free_room() const noexcept { return ready_ ? pool_.pose_free_room() : 0u; }
    uint32_t pose_evictable_slots(uint64_t except_key = 0ULL) const noexcept { return ready_ ? pool_.pose_evictable_slots(except_key) : 0u; }
    bool     pose_reserve(uint64_t page_key, uint32_t need, bool allow_evict) noexcept {
        return ready_ && pool_.pose_reserve(page_key, need, allow_evict);
    }
    bool     debug_pose_dir_consistent() const noexcept { return pool_.debug_pose_dir_consistent(); }
    template <typename ReadFn>
    PagePool::PoseBatchResult commit_pose_batch(const SurfaceDesc& sd, Lod lod, const TileXY* tiles, size_t n, bool allow_evict,
                                                ReadFn&& read) noexcept {
        if (!ready_) return PagePool::PoseBatchResult{};
        return pool_.commit_pose_batch(sd, lod, tiles, n, allow_evict, read);
    }
    // E82 canonical 3D cache (canonical design Section 3; UI thread, quiet pool, I-CANON-UI).
    bool commit_canon_cache_tile(const SurfaceDesc& canon_sd, const CanonLayerRef& ref, TileXY st, const uint32_t* px,
                                 bool all_opaque, bool apron, uint32_t* out_rects = nullptr) noexcept {
        return ready_ && pool_.commit_canon_cache_tile(canon_sd, ref, st, px, all_opaque, apron, out_rects);
    }
    bool canon_missing_tiles(const SurfaceDesc& canon_sd, const CanonLayerRef& ref, const ViewWindow& win, std::vector<TileXY>& out) const {
        out.clear();
        if (!ready_) { return false; }
        return pool_.canon_missing_tiles(canon_sd, ref, win, out);
    }
    // Bug B: the paint's coverage test pins what it verified (see PagePool::begin_canon_paint).
    bool canon_missing_tiles_pin(const SurfaceDesc& canon_sd, const CanonLayerRef& ref, const ViewWindow& win, std::vector<TileXY>& out) {
        out.clear();
        if (!ready_) { return false; }
        return pool_.canon_missing_tiles_pin(canon_sd, ref, win, out);
    }
    void     begin_canon_paint() noexcept { if (ready_) pool_.begin_canon_paint(); }
    uint64_t canon_commit_fail() const noexcept { return pool_.stats().canon_commit_fail; }
    bool     canon_cover(const SurfaceDesc& canon_sd, Lod lod, TileXY t, CanonCover& out) const noexcept {
        return ready_ && pool_.canon_cover(canon_sd, lod, t, out);
    }
    void     evict_canon_space(uint64_t page_key) noexcept { if (ready_) pool_.evict_canon_space(page_key); }
    bool     canon_space_known(uint64_t page_key) const noexcept { return ready_ && pool_.canon_space_known(page_key); }
    uint32_t canon_slots_live() const noexcept { return pool_.canon_slots_live(); }
    uint32_t canon_spaces_live() const noexcept { return pool_.canon_spaces_live(); }
    // Pillar 3 (Section 5.3): Stale notes and stream wants of the last finished frame (all strips).
    const std::vector<MaterializeReq>& last_stale_notes() const noexcept { return last_stale_; }
    uint32_t last_stream_wants() const noexcept { return last_wants_; }

    struct PreplannedFrame {
        struct StagedTile {
            StreamWant   want{};
            bool         is_mask = false;
            TileReadMeta cmeta{};
            MaskReadMeta mmeta{};
            uint32_t     buf_idx = 0u;
        };
        bool                    prepared          = false;
        bool                    cpu_done          = false;
        bool                    covered_full_win  = false;
        bool                    resamples_prepped = false;
        bool                    staged_had_more   = false;
        bool                    has_stale         = false; // I-UI-ORDER: a Stale CspLazy tile -> never preplan_match
        size_t                  staged_src_n      = 0u;
        uint32_t                n_strips          = 1u;
        ViewWindow              full_win{};
        ViewWindow              sub_win{};
        CompileOptions          opt{};
        uint64_t                f_before          = 0ULL;
        uint32_t                plan_us           = 0u;
        uint32_t                stage_us          = 0u;
        std::vector<StagedTile> staged;
        std::vector<StreamWant> failed_wants;
        std::vector<uint32_t>   color_buf;
        std::vector<uint8_t>    mask_buf;

        void reset_job() noexcept {
            prepared          = false;
            cpu_done          = false;
            covered_full_win  = false;
            resamples_prepped = false;
            staged_had_more   = false;
            has_stale         = false;
            staged_src_n      = 0u;
            n_strips          = 1u;
            f_before          = 0ULL;
            plan_us           = 0u;
            stage_us          = 0u;
            staged.clear();
            failed_wants.clear();
        }
        void release_buffers() noexcept {
            reset_job();
            staged.shrink_to_fit();
            failed_wants.shrink_to_fit();
            color_buf.clear(); color_buf.shrink_to_fit();
            mask_buf.clear();  mask_buf.shrink_to_fit();
        }
    };

    // UI thread ONLY: prepares D3D11 state & pool frame metadata so a background worker
    // can safely run `run_async_preplan_cpu()` with zero D3D11 calls!
    bool prepare_async_preplan(
        const FrameScene&     scene,
        const SurfaceTable&   surfaces,
        const ViewWindow&     win,
        TileDataSource&       src,
        const CompileOptions& opt,
        PreplannedFrame&      out
    ) noexcept {
        out.reset_job();
        if (!ready_ || !dev_ || !ctx_ || win.empty() || scene.ineligible.any()) return false;
        if (!ensure_frame_window(win)) return false;

        ++frame_no_;
        pool_.begin_frame(&surfaces, &src, frame_no_);
        last_stale_.clear();
        last_wants_ = 0u;

        const bool need_memo = opt.enable_memo || !scene.affines.empty() || !scene.homographies.empty();
        pool_.prepare_parallel_compile(need_memo);

        const int32_t win_rows = std::max<int32_t>(1, win.t1.y - win.t0.y);
        if (hint_doc_id_ != scene.doc_id || hint_lod_ != win.lod || hint_win_rows_ != win_rows) {
            hint_doc_id_    = scene.doc_id;
            hint_lod_       = win.lod;
            hint_win_rows_  = win_rows;
            hint_y_strips_  = 1u;
            hint_probe_cnt_ = 0u;
        } else {
            step_strip_hint(win_rows, /*exhausted=*/false);
        }
        memo_need_acc_ = 0u;

        const uint32_t n_strips = std::clamp<uint32_t>(hint_y_strips_, 1u, static_cast<uint32_t>(win_rows));
        out.full_win         = win;
        out.opt              = opt;
        out.opt.frame_origin = fw_.t0;
        out.n_strips         = n_strips;
        out.covered_full_win = (n_strips == 1u);
        out.f_before         = frame_no_;
        if (n_strips == 1u) {
            out.sub_win = win;
        } else {
            const int32_t y1 = win.t0.y + static_cast<int32_t>(static_cast<uint64_t>(win_rows) / n_strips);
            out.sub_win      = win;
            out.sub_win.t1.y = static_cast<int16_t>(std::max<int32_t>(win.t0.y + 1, y1));
        }
        out.prepared = true;
        return true;
    }

    // Worker thread callable (ZERO D3D11 calls!): compiles tile programs, pre-stages any
    // missing CSP tiles into CPU buffers, and pre-builds resample GPU job/page-table buffers.
    template <typename ParallelForFn>
    void run_async_preplan_cpu(
        PreplannedFrame&    pre,
        const FrameScene&   scene,
        const SurfaceTable& surfaces,
        TileDataSource&     src,
        ParallelForFn&&     parallel_for_fn
    ) noexcept {
        if (!pre.prepared) return;
        LARGE_INTEGER freq{}; QueryPerformanceFrequency(&freq);
        auto now_qpc = []() noexcept -> int64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q); return q.QuadPart;
        };
        auto to_us = [&](int64_t d) noexcept -> uint32_t {
            return (d > 0 && freq.QuadPart > 0) ? static_cast<uint32_t>((d * 1000000LL) / freq.QuadPart) : 0u;
        };

        const int64_t tp0 = now_qpc();
        pool_.reset_compile_stale_fallbacks();
        compile_frame_parallel(scene, surfaces, pre.sub_win, pool_, history_, pre.opt, plan_, parallel_for_fn, &compile_scratch_);
        pre.plan_us = to_us(now_qpc() - tp0);
        if (plan_.has_stale) pre.has_stale = true; // the UI thread must materialize() before display

        if (!plan_.wants.empty()) {
            const int64_t ts0 = now_qpc();
            static constexpr size_t kMaxPreStage = 64u;
            const size_t n = std::min<size_t>(kMaxPreStage, plan_.wants.size());
            pre.staged_src_n = n;
            pre.staged_had_more = (plan_.wants.size() > n);
            pre.staged.clear();
            pre.failed_wants.clear();
            uint32_t c_cnt = 0u, m_cnt = 0u;
            std::vector<uint8_t> ok_flags;
            try {
                pre.staged.resize(n);
                for (size_t i = 0u; i < n; ++i) {
                    const StreamWant& w = plan_.wants[i];
                    const SurfaceDesc* sd = surfaces.get(w.sid);
                    pre.staged[i].want = w;
                    if (sd && sd->is_mask) {
                        pre.staged[i].is_mask = true;
                        pre.staged[i].buf_idx = m_cnt++;
                    } else {
                        pre.staged[i].is_mask = false;
                        pre.staged[i].buf_idx = c_cnt++;
                    }
                }
                if (pre.color_buf.size() < static_cast<size_t>(c_cnt) * 65536u) {
                    pre.color_buf.resize(static_cast<size_t>(c_cnt) * 65536u);
                }
                if (pre.mask_buf.size() < static_cast<size_t>(m_cnt) * 65536u) {
                    pre.mask_buf.resize(static_cast<size_t>(m_cnt) * 65536u);
                }
                ok_flags.assign(n, 0u);
            } catch (...) {
                pre.staged.clear();
                return;
            }
            parallel_for_fn(n, [&](size_t i) {
                auto& st = pre.staged[i];
                const SurfaceDesc* sd = surfaces.get(st.want.sid);
                if (!sd) return;
                if (st.is_mask) {
                    uint8_t* dst = pre.mask_buf.data() + static_cast<size_t>(st.buf_idx) * 65536u;
                    ok_flags[i] = src.read_mask_tile(*sd, st.want.lod, st.want.tile, dst, 256u, st.mmeta) ? 1u : 0u;
                } else {
                    uint32_t* dst = pre.color_buf.data() + static_cast<size_t>(st.buf_idx) * 65536u;
                    ok_flags[i] = src.read_color_tile(*sd, st.want.lod, st.want.tile, dst, 256u, st.cmeta) ? 1u : 0u;
                }
            });
            // Compact only succeeded staged tiles; preserve failed wants so UI path retries & counts them.
            size_t out_n = 0u;
            for (size_t i = 0u; i < n; ++i) {
                if (ok_flags[i]) {
                    if (out_n != i) pre.staged[out_n] = pre.staged[i];
                    ++out_n;
                } else {
                    try { pre.failed_wants.push_back(pre.staged[i].want); } catch (...) {}
                }
            }
            pre.staged.resize(out_n);
            pre.stage_us = to_us(now_qpc() - ts0);
            pre.resamples_prepped = false;
        } else if (!plan_.memo_exhausted && !plan_.resamples.empty()) {
            const int64_t tr0 = now_qpc();
            build_resamples_cpu(plan_.resamples, surfaces, parallel_for_fn);
            pre.plan_us += to_us(now_qpc() - tr0);
            pre.resamples_prepped = true;
        }
        pre.cpu_done = true;
    }

    // UI thread ONLY: rolls back any unconsumed preplan memos safely.
    void cancel_preplan(PreplannedFrame& pre) noexcept {
        if (pre.prepared) {
            pool_.rollback_pending_memos();
            pre.reset_job();
        }
    }

    // UI thread ONLY: finishes a background-preplanned frame on the GPU with minimal UI-thread work!
    template <typename ParallelForFn>
    FrameResult finish_preplanned_render(
        PreplannedFrame&      pre,
        const FrameScene&     scene,
        const SurfaceTable&   surfaces,
        TileDataSource&       src,
        uint32_t              upload_deadline_ms,
        bool                  generate_mips,
        ParallelForFn&&       parallel_for_fn
    ) noexcept {
        FrameResult res{};
        if (!ready_ || !dev_ || !ctx_ || !pre.prepared || !pre.cpu_done || pre.full_win.empty() || scene.ineligible.any() ||
            pre.opt.frame_origin != fw_.t0 || !fw_.covers(pre.full_win)) {
            cancel_preplan(pre);
            return res;
        }

        LARGE_INTEGER freq{}; QueryPerformanceFrequency(&freq);
        auto now_qpc = []() noexcept -> int64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q); return q.QuadPart;
        };
        auto to_us = [&](int64_t d) noexcept -> uint32_t {
            return (d > 0 && freq.QuadPart > 0) ? static_cast<uint32_t>((d * 1000000LL) / freq.QuadPart) : 0u;
        };

        gpu_timer_begin(); // D3D11 timestamps around this frame's uploads + dispatches (read back 3 frames later)
        const ViewWindow win     = pre.full_win;
        const CompileOptions opt = pre.opt;
        const uint32_t n_strips  = pre.n_strips;
        const int32_t win_rows   = std::max<int32_t>(1, win.t1.y - win.t0.y);

        uint32_t uploaded_cnt = 0u;
        uint32_t deferred_cnt = 0u;
        uint32_t read_fail_cnt = 0u;
        uint32_t tot_disp = 0u, tot_skip = 0u, tot_resamp = 0u, tot_ops = 0u;
        uint32_t tot_pre_hits = 0u, tot_fld_hits = 0u, tot_occ = 0u;
        bool all_exact = true;
        bool any_stale = false;
        bool any_missing_content = false;
        int64_t plan_acc_qpc = 0LL;
        int64_t upload_acc_qpc = 0LL;
        int64_t disp_acc_qpc = 0LL;

        auto execute_current_plan = [&](const ViewWindow& sub_win, bool resamples_already_built, bool& out_ok) noexcept {
            out_ok = false;
            const int64_t td0 = now_qpc();
            if (!plan_.resamples.empty()) {
                const bool rok = resamples_already_built
                    ? submit_resamples_gpu()
                    : dispatch_resamples(plan_.resamples, surfaces, parallel_for_fn);
                if (!rok) {
                    pool_.rollback_pending_memos();
                    return;
                }
            }
            if (!plan_.programs.empty()) {
                if (!dispatch_tile_vm(plan_, sub_win, opt.premul_output)) {
                    pool_.rollback_pending_memos();
                    return;
                }
                for (const auto& prog : plan_.programs) {
                    pool_.record_frame_tile_key(prog.tile, prog.exact ? prog.root_key : ContentKey{});
                }
            }
            pool_.commit_dispatched_memos(plan_);
            memo_need_acc_ += plan_.memo_need_slots;
            disp_acc_qpc += (now_qpc() - td0);
            tot_disp     += static_cast<uint32_t>(plan_.programs.size());
            tot_skip     += plan_.tiles_skipped_root_hit;
            tot_resamp   += static_cast<uint32_t>(plan_.resamples.size());
            tot_ops      += static_cast<uint32_t>(plan_.ops.size());
            tot_pre_hits += plan_.tiles_prefix_memo_hit;
            tot_fld_hits += plan_.tiles_folder_memo_hit;
            tot_occ      += plan_.tiles_occluded_ops;
            if (!plan_.all_exact) all_exact = false;
            if (plan_.has_stale) any_stale = true;
            if (plan_.has_missing_content || !plan_.wants.empty() || plan_.memo_exhausted) {
                any_missing_content = true;
            }
            note_frame_notes(plan_);
            pool_.commit_compile_stale_fallbacks();
            out_ok = true;
        };

        const int64_t upload_frame_t0 = now_qpc();
        auto remaining_upload_ms = [&]() noexcept -> uint32_t {
            if (upload_deadline_ms == 0u) return 0u;
            const uint32_t spent_ms = to_us(now_qpc() - upload_frame_t0) / 1000u;
            return (spent_ms < upload_deadline_ms)
                ? std::max<uint32_t>(8u, upload_deadline_ms - spent_ms)
                : 8u;
        };

        auto run_sub_window = [&](auto&& self_fn, const ViewWindow& sw, bool do_stream, uint32_t budget_ms) -> bool {
            const int64_t tp0 = now_qpc();
            pool_.reset_compile_stale_fallbacks();
            compile_frame_parallel(scene, surfaces, sw, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
            plan_acc_qpc += (now_qpc() - tp0);

            bool pool_exhausted = false;
            if (do_stream && !plan_.wants.empty()) {
                const int64_t tu0 = now_qpc();
                uint32_t up_now = 0u, def_now = 0u, rf_now = 0u;
                stream_wants_parallel(
                    plan_.wants, surfaces, src, budget_ms,
                    parallel_for_fn, up_now, def_now, &pool_exhausted, &rf_now
                );
                uploaded_cnt += up_now;
                deferred_cnt += def_now;
                read_fail_cnt += rf_now;
                upload_acc_qpc += (now_qpc() - tu0);
                if (up_now > 0u && !pool_exhausted) {
                    pool_.rollback_pending_memos();
                    const int64_t tp1 = now_qpc();
                    pool_.reset_compile_stale_fallbacks();
                    compile_frame_parallel(scene, surfaces, sw, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
                    plan_acc_qpc += (now_qpc() - tp1);
                }
            }

            if (!plan_.memo_exhausted && !pool_exhausted) {
                bool ok = false;
                execute_current_plan(sw, false, ok);
                return ok;
            }

            pool_.rollback_pending_memos();
            if (pool_exhausted)       ++pool_exhausted_frames_;
            if (plan_.memo_exhausted) ++memo_exhausted_frames_;
            if (plan_.solid_palette_exhausted) ++solid_palette_overflows_;
            const bool need_stream_sub = pool_exhausted;
            const int32_t rows = sw.t1.y - sw.t0.y;
            if (rows > 1) {
                const int32_t mid = sw.t0.y + (rows / 2);
                ViewWindow top_w = sw; top_w.t1.y = static_cast<int16_t>(mid);
                ViewWindow bot_w = sw; bot_w.t0.y = static_cast<int16_t>(mid);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                if (!self_fn(self_fn, top_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u)) return false;
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                return self_fn(self_fn, bot_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
            }
            const int32_t cols = sw.t1.x - sw.t0.x;
            if (cols > 1) {
                const int32_t mid = sw.t0.x + (cols / 2);
                ViewWindow lft_w = sw; lft_w.t1.x = static_cast<int16_t>(mid);
                ViewWindow rgt_w = sw; rgt_w.t0.x = static_cast<int16_t>(mid);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                if (!self_fn(self_fn, lft_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u)) return false;
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                return self_fn(self_fn, rgt_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
            }
            if (pool_exhausted && !plan_.memo_exhausted) {
                // Recompile after rollback_pending_memos so any tiles uploaded in up_now are bound
                // and fresh valid memo slots are reserved before executing the 1x1 base tile.
                const int64_t tp_re = now_qpc();
                pool_.reset_compile_stale_fallbacks();
                compile_frame_parallel(scene, surfaces, sw, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
                plan_acc_qpc += (now_qpc() - tp_re);
                if (!plan_.memo_exhausted) {
                    bool ok = false;
                    execute_current_plan(sw, false, ok);
                    return ok;
                }
            }
            return false;
        };

        // 1. Finish preplanned strip 0 (or full viewport when n_strips == 1)
        bool use_prepped_resamples = pre.resamples_prepped;
        bool strip0_pool_exhausted = false;
        if (!pre.staged.empty() || !pre.failed_wants.empty() || pre.staged_had_more) {
            const int64_t tu0 = now_qpc();
            uint32_t up_now = 0u;
            for (const auto& st : pre.staged) {
                const SurfaceDesc* sd = surfaces.get(st.want.sid);
                if (!sd) continue;
                bool ok = false;
                if (st.is_mask) {
                    ok = pool_.commit_mask_tile(*sd, st.want.lod, st.want.tile, st.mmeta, pre.mask_buf.data() + static_cast<size_t>(st.buf_idx) * 65536u);
                } else {
                    ok = pool_.commit_color_tile(*sd, st.want.lod, st.want.tile, st.cmeta, pre.color_buf.data() + static_cast<size_t>(st.buf_idx) * 65536u);
                }
                if (ok) ++up_now;
                else { ++deferred_cnt; strip0_pool_exhausted = true; }
            }
            const bool has_tail_wants = pre.staged_had_more && plan_.wants.size() > pre.staged_src_n;
            if ((!pre.failed_wants.empty() || has_tail_wants) && !strip0_pool_exhausted) {
                try {
                    std::vector<StreamWant> rem_wants;
                    const size_t tail_n = has_tail_wants ? (plan_.wants.size() - pre.staged_src_n) : 0u;
                    rem_wants.reserve(pre.failed_wants.size() + tail_n);
                    rem_wants.insert(rem_wants.end(), pre.failed_wants.begin(), pre.failed_wants.end());
                    if (has_tail_wants) {
                        rem_wants.insert(rem_wants.end(),
                                         plan_.wants.begin() + static_cast<ptrdiff_t>(pre.staged_src_n),
                                         plan_.wants.end());
                    }
                    uint32_t rem_up = 0u, rem_def = 0u, rem_rf = 0u;
                    stream_wants_parallel(rem_wants, surfaces, src, remaining_upload_ms(), parallel_for_fn, rem_up, rem_def, &strip0_pool_exhausted, &rem_rf);
                    up_now += rem_up;
                    deferred_cnt += rem_def;
                    read_fail_cnt += rem_rf;
                } catch (...) {
                    strip0_pool_exhausted = true;
                }
            }
            uploaded_cnt += up_now;
            upload_acc_qpc += (now_qpc() - tu0);
            if (up_now > 0u && !strip0_pool_exhausted) {
                pool_.rollback_pending_memos();
                const int64_t tp1 = now_qpc();
                pool_.reset_compile_stale_fallbacks();
                compile_frame_parallel(scene, surfaces, pre.sub_win, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
                plan_acc_qpc += (now_qpc() - tp1);
                use_prepped_resamples = false;
            }
        }

        bool strip0_ok = false;
        if (!plan_.memo_exhausted && !strip0_pool_exhausted) {
            execute_current_plan(pre.sub_win, use_prepped_resamples, strip0_ok);
        } else {
            pool_.rollback_pending_memos();
            if (strip0_pool_exhausted) ++pool_exhausted_frames_;
            if (plan_.memo_exhausted)  ++memo_exhausted_frames_;
            if (plan_.solid_palette_exhausted) ++solid_palette_overflows_;
            const bool need_stream_sub = strip0_pool_exhausted;
            const int32_t rows = pre.sub_win.t1.y - pre.sub_win.t0.y;
            const int32_t cols = pre.sub_win.t1.x - pre.sub_win.t0.x;
            if (rows > 1) {
                const int32_t mid = pre.sub_win.t0.y + (rows / 2);
                ViewWindow top_w = pre.sub_win; top_w.t1.y = static_cast<int16_t>(mid);
                ViewWindow bot_w = pre.sub_win; bot_w.t0.y = static_cast<int16_t>(mid);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                strip0_ok = run_sub_window(run_sub_window, top_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
                if (strip0_ok) {
                    ++frame_no_;
                    pool_.begin_frame(&surfaces, &src, frame_no_);
                    strip0_ok = run_sub_window(run_sub_window, bot_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
                }
            } else if (cols > 1) {
                const int32_t mid = pre.sub_win.t0.x + (cols / 2);
                ViewWindow lft_w = pre.sub_win; lft_w.t1.x = static_cast<int16_t>(mid);
                ViewWindow rgt_w = pre.sub_win; rgt_w.t0.x = static_cast<int16_t>(mid);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                strip0_ok = run_sub_window(run_sub_window, lft_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
                if (strip0_ok) {
                    ++frame_no_;
                    pool_.begin_frame(&surfaces, &src, frame_no_);
                    strip0_ok = run_sub_window(run_sub_window, rgt_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
                }
            } else if (strip0_pool_exhausted && !plan_.memo_exhausted) {
                const int64_t tp_re = now_qpc();
                pool_.reset_compile_stale_fallbacks();
                compile_frame_parallel(scene, surfaces, pre.sub_win, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
                plan_acc_qpc += (now_qpc() - tp_re);
                if (!plan_.memo_exhausted) {
                    execute_current_plan(pre.sub_win, false, strip0_ok);
                }
            }
        }
        const bool strip0_split = (frame_no_ > pre.f_before);
        pre.reset_job();
        if (!strip0_ok) {
            res.device_lost = device_lost_ || note_d3d_hr(S_OK);
            return res;
        }

        // 2. Finish any remaining strips (when hint_y_strips_ > 1 on 8K heavy frames)
        bool split_further = strip0_split;
        if (n_strips > 1u) {
            for (uint32_t s = 1u; s < n_strips; ++s) {
                const int32_t y0 = win.t0.y + static_cast<int32_t>((static_cast<uint64_t>(win_rows) * s) / n_strips);
                const int32_t y1 = win.t0.y + static_cast<int32_t>((static_cast<uint64_t>(win_rows) * (s + 1u)) / n_strips);
                if (y0 >= y1) continue;
                ViewWindow sw = win;
                sw.t0.y = static_cast<int16_t>(y0);
                sw.t1.y = static_cast<int16_t>(y1);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                const uint64_t fb = frame_no_;
                if (!run_sub_window(run_sub_window, sw, true, remaining_upload_ms())) {
                    res.device_lost = device_lost_ || note_d3d_hr(S_OK);
                    return res;
                }
                if (frame_no_ > fb) split_further = true;
            }
        }
        if (split_further) step_strip_hint(win_rows, /*exhausted=*/true);
        memo_need_last_ = memo_need_acc_;

        if (generate_mips && frame_srv_ && (tot_disp > 0u || !mips_valid_win_.contains(win))) {
            const int64_t tm0 = now_qpc();
            if (generate_frame_mips(win)) {
                mips_valid_win_ = win;
            } else {
                mips_valid_win_ = ViewWindow{};
                gpu_timer_end();
                res.device_lost = device_lost_ || note_d3d_hr(S_OK);
                return res;
            }
            disp_acc_qpc += (now_qpc() - tm0);
        } else if (tot_disp > 0u) {
            mips_valid_win_ = ViewWindow{};
        }

        gpu_timer_end();
        poll_vram();
        res.ok                   = true;
        res.canvas_srv           = frame_srv_;
        res.w                    = frame_w_;
        res.h                    = frame_h_;
        res.org_x                = fw_.org_px_x();
        res.org_y                = fw_.org_px_y();
        res.window               = fw_;
        res.lod                  = win.lod;
        if (read_fail_cnt > 0u) all_exact = false;
        res.exact                = all_exact && !any_stale;
        res.has_stale            = any_stale;
        res.has_missing_content  = any_missing_content || (deferred_cnt > 0u);
        res.stats.plan_us        = to_us(plan_acc_qpc);
        res.stats.upload_us      = to_us(upload_acc_qpc);
        res.stats.dispatch_us    = to_us(disp_acc_qpc);
        res.stats.tiles_dispatched = tot_disp;
        res.stats.tiles_skipped    = tot_skip;
        res.stats.tiles_uploaded   = uploaded_cnt;
        res.stats.tiles_deferred   = deferred_cnt;
        res.stats.read_failures    = read_fail_cnt;
        res.stats.resample_jobs    = tot_resamp;
        res.stats.total_ops        = tot_ops;
        res.stats.prefix_memo_hits = tot_pre_hits;
        res.stats.folder_memo_hits = tot_fld_hits;
        res.stats.occluded_ops     = tot_occ;
        res.stats.exact            = all_exact;
        return res;
    }

    template <typename ParallelForFn>
    FrameResult render(
        const FrameScene&     scene,
        const SurfaceTable&   surfaces,
        const ViewWindow&     win,
        TileDataSource&       src,
        uint32_t              upload_deadline_ms,
        const CompileOptions& opt_in,
        bool                  generate_mips,
        ParallelForFn&&       parallel_for_fn
    ) noexcept {
        FrameResult res{};
        if (!ready_ || !dev_ || !ctx_ || win.empty() || scene.ineligible.any()) return res;

        LARGE_INTEGER freq{}; QueryPerformanceFrequency(&freq);
        auto now_qpc = []() noexcept -> int64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q); return q.QuadPart;
        };
        auto to_us = [&](int64_t d) noexcept -> uint32_t {
            return (d > 0 && freq.QuadPart > 0) ? static_cast<uint32_t>((d * 1000000LL) / freq.QuadPart) : 0u;
        };

        const int64_t t0 = now_qpc();
        if (!ensure_frame_window(win)) {
            res.device_lost = device_lost_ || note_d3d_hr(S_OK);
            return res;
        }
        gpu_timer_begin(); // D3D11 timestamps around this frame's uploads + dispatches (read back 3 frames later)
        CompileOptions opt = opt_in;
        opt.frame_origin = fw_.t0; // I-KEY-COMPLETE: window origin in every root key

        ++frame_no_;
        pool_.begin_frame(&surfaces, &src, frame_no_);
        last_stale_.clear();
        last_wants_ = 0u;

        const bool need_memo = opt.enable_memo || !scene.affines.empty() || !scene.homographies.empty();
        pool_.prepare_parallel_compile(need_memo);

        // Reset adaptive strip hint whenever document/LOD/window rows change, or probe down every 60 frames
        const int32_t win_rows = std::max<int32_t>(1, win.t1.y - win.t0.y);
        if (hint_doc_id_ != scene.doc_id || hint_lod_ != win.lod || hint_win_rows_ != win_rows) {
            hint_doc_id_   = scene.doc_id;
            hint_lod_      = win.lod;
            hint_win_rows_ = win_rows;
            hint_y_strips_ = 1u;
            hint_probe_cnt_ = 0u;
        } else {
            step_strip_hint(win_rows, /*exhausted=*/false);
        }
        memo_need_acc_ = 0u;

        uint32_t uploaded_cnt = 0u;
        uint32_t deferred_cnt = 0u;
        uint32_t read_fail_cnt = 0u;
        uint32_t tot_disp = 0u, tot_skip = 0u, tot_resamp = 0u, tot_ops = 0u;
        uint32_t tot_pre_hits = 0u, tot_fld_hits = 0u, tot_occ = 0u;
        bool all_exact = true;
        bool any_stale = false;
        bool any_missing_content = false;
        int64_t plan_acc_qpc = 0LL;
        int64_t upload_acc_qpc = 0LL;
        int64_t disp_acc_qpc = 0LL;

        auto execute_current_plan = [&](const ViewWindow& sub_win, bool& out_ok) noexcept {
            out_ok = false;
            const int64_t td0 = now_qpc();
            if (!plan_.resamples.empty()) {
                if (!dispatch_resamples(plan_.resamples, surfaces, parallel_for_fn)) {
                    pool_.rollback_pending_memos();
                    return;
                }
            }
            if (!plan_.programs.empty()) {
                if (!dispatch_tile_vm(plan_, sub_win, opt.premul_output)) {
                    pool_.rollback_pending_memos();
                    return;
                }
                for (const auto& prog : plan_.programs) {
                    pool_.record_frame_tile_key(prog.tile, prog.exact ? prog.root_key : ContentKey{});
                }
            }
            pool_.commit_dispatched_memos(plan_);
            memo_need_acc_ += plan_.memo_need_slots;
            disp_acc_qpc += (now_qpc() - td0);
            tot_disp     += static_cast<uint32_t>(plan_.programs.size());
            tot_skip     += plan_.tiles_skipped_root_hit;
            tot_resamp   += static_cast<uint32_t>(plan_.resamples.size());
            tot_ops      += static_cast<uint32_t>(plan_.ops.size());
            tot_pre_hits += plan_.tiles_prefix_memo_hit;
            tot_fld_hits += plan_.tiles_folder_memo_hit;
            tot_occ      += plan_.tiles_occluded_ops;
            if (!plan_.all_exact) all_exact = false;
            if (plan_.has_stale) any_stale = true;
            if (plan_.has_missing_content || !plan_.wants.empty() || plan_.memo_exhausted) {
                any_missing_content = true;
            }
            note_frame_notes(plan_);
            pool_.commit_compile_stale_fallbacks();
            out_ok = true;
        };

        const int64_t upload_frame_t0 = now_qpc();
        auto remaining_upload_ms = [&]() noexcept -> uint32_t {
            if (upload_deadline_ms == 0u) return 0u;
            const uint32_t spent_ms = to_us(now_qpc() - upload_frame_t0) / 1000u;
            return (spent_ms < upload_deadline_ms)
                ? std::max<uint32_t>(8u, upload_deadline_ms - spent_ms)
                : 8u;
        };

        // Recursive parallel strip execution: compiles sub_win in parallel, streams missing tiles,
        // and bisects Y (half-viewport -> quarter -> row -> tile) if memo OR color pool saturates!
        auto run_sub_window = [&](auto&& self_fn, const ViewWindow& sw, bool do_stream, uint32_t budget_ms) -> bool {
            const int64_t tp0 = now_qpc();
            pool_.reset_compile_stale_fallbacks();
            compile_frame_parallel(scene, surfaces, sw, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
            plan_acc_qpc += (now_qpc() - tp0);

            bool pool_exhausted = false;
            if (do_stream && !plan_.wants.empty()) {
                const int64_t tu0 = now_qpc();
                uint32_t up_now = 0u, def_now = 0u, rf_now = 0u;
                stream_wants_parallel(
                    plan_.wants, surfaces, src, budget_ms,
                    parallel_for_fn, up_now, def_now, &pool_exhausted, &rf_now
                );
                uploaded_cnt += up_now;
                deferred_cnt += def_now;
                read_fail_cnt += rf_now;
                upload_acc_qpc += (now_qpc() - tu0);
                if (up_now > 0u && !pool_exhausted) {
                    pool_.rollback_pending_memos();
                    const int64_t tp1 = now_qpc();
                    pool_.reset_compile_stale_fallbacks();
                    compile_frame_parallel(scene, surfaces, sw, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
                    plan_acc_qpc += (now_qpc() - tp1);
                }
            }

            if (!plan_.memo_exhausted && !pool_exhausted) {
                bool ok = false;
                execute_current_plan(sw, ok);
                return ok;
            }

            // Memo or color pool exhausted -> bisect along Y (or X for single row)
            pool_.rollback_pending_memos();
            if (pool_exhausted)       ++pool_exhausted_frames_;
            if (plan_.memo_exhausted) ++memo_exhausted_frames_;
            if (plan_.solid_palette_exhausted) ++solid_palette_overflows_;
            const bool need_stream_sub = pool_exhausted;
            const int32_t rows = sw.t1.y - sw.t0.y;
            if (rows > 1) {
                const int32_t mid = sw.t0.y + (rows / 2);
                ViewWindow top_w = sw; top_w.t1.y = static_cast<int16_t>(mid);
                ViewWindow bot_w = sw; bot_w.t0.y = static_cast<int16_t>(mid);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                if (!self_fn(self_fn, top_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u)) return false;
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                return self_fn(self_fn, bot_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
            }
            const int32_t cols = sw.t1.x - sw.t0.x;
            if (cols > 1) {
                const int32_t mid = sw.t0.x + (cols / 2);
                ViewWindow lft_w = sw; lft_w.t1.x = static_cast<int16_t>(mid);
                ViewWindow rgt_w = sw; rgt_w.t0.x = static_cast<int16_t>(mid);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                if (!self_fn(self_fn, lft_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u)) return false;
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                return self_fn(self_fn, rgt_w, need_stream_sub, need_stream_sub ? remaining_upload_ms() : 0u);
            }
            if (pool_exhausted && !plan_.memo_exhausted) {
                const int64_t tp_re = now_qpc();
                pool_.reset_compile_stale_fallbacks();
                compile_frame_parallel(scene, surfaces, sw, pool_, history_, opt, plan_, parallel_for_fn, &compile_scratch_);
                plan_acc_qpc += (now_qpc() - tp_re);
                if (!plan_.memo_exhausted) {
                    bool ok = false;
                    execute_current_plan(sw, ok);
                    return ok;
                }
            }
            return false;
        };

        const uint32_t n_strips = std::clamp<uint32_t>(hint_y_strips_, 1u, static_cast<uint32_t>(win_rows));
        if (n_strips == 1u) {
            const uint64_t f_before = frame_no_;
            if (!run_sub_window(run_sub_window, win, true, remaining_upload_ms())) {
                res.device_lost = device_lost_ || note_d3d_hr(S_OK);
                return res;
            }
            if (frame_no_ > f_before) step_strip_hint(win_rows, /*exhausted=*/true);
        } else {
            bool split_further = false;
            for (uint32_t s = 0u; s < n_strips; ++s) {
                const int32_t y0 = win.t0.y + static_cast<int32_t>((static_cast<uint64_t>(win_rows) * s) / n_strips);
                const int32_t y1 = win.t0.y + static_cast<int32_t>((static_cast<uint64_t>(win_rows) * (s + 1u)) / n_strips);
                if (y0 >= y1) continue;
                ViewWindow sw = win;
                sw.t0.y = static_cast<int16_t>(y0);
                sw.t1.y = static_cast<int16_t>(y1);
                if (s > 0u) {
                    ++frame_no_;
                    pool_.begin_frame(&surfaces, &src, frame_no_);
                }
                const uint64_t f_before = frame_no_;
                if (!run_sub_window(run_sub_window, sw, true, remaining_upload_ms())) {
                    res.device_lost = device_lost_ || note_d3d_hr(S_OK);
                    return res;
                }
                if (frame_no_ > f_before) split_further = true;
            }
            if (split_further) step_strip_hint(win_rows, /*exhausted=*/true);
        }
        memo_need_last_ = memo_need_acc_;
        if (generate_mips && frame_srv_ && (tot_disp > 0u || !mips_valid_win_.contains(win))) {
            const int64_t tm0 = now_qpc();
            if (generate_frame_mips(win)) {
                mips_valid_win_ = win;
            } else {
                mips_valid_win_ = ViewWindow{};
                gpu_timer_end();
                res.device_lost = device_lost_ || note_d3d_hr(S_OK);
                return res;
            }
            disp_acc_qpc += (now_qpc() - tm0);
        } else if (tot_disp > 0u) {
            mips_valid_win_ = ViewWindow{};
        }

        gpu_timer_end();
        poll_vram();
        res.ok                   = true;
        res.canvas_srv           = frame_srv_;
        res.w                    = frame_w_;
        res.h                    = frame_h_;
        res.org_x                = fw_.org_px_x();
        res.org_y                = fw_.org_px_y();
        res.window               = fw_;
        res.lod                  = win.lod;
        if (read_fail_cnt > 0u) all_exact = false;
        res.exact                = all_exact && !any_stale;
        res.has_stale            = any_stale;
        res.has_missing_content  = any_missing_content || (deferred_cnt > 0u);
        res.stats.plan_us        = to_us(plan_acc_qpc);
        res.stats.upload_us      = to_us(upload_acc_qpc);
        res.stats.dispatch_us    = to_us(disp_acc_qpc);
        res.stats.tiles_dispatched = tot_disp;
        res.stats.tiles_skipped    = tot_skip;
        res.stats.tiles_uploaded   = uploaded_cnt;
        res.stats.tiles_deferred   = deferred_cnt;
        res.stats.read_failures    = read_fail_cnt;
        res.stats.resample_jobs    = tot_resamp;
        res.stats.total_ops        = tot_ops;
        res.stats.prefix_memo_hits = tot_pre_hits;
        res.stats.folder_memo_hits = tot_fld_hits;
        res.stats.occluded_ops     = tot_occ;
        res.stats.exact            = all_exact;
        return res;
    }

    // Exact readback of the GPU-composited frame into packed BGRA32 (B|G<<8|R<<16|A<<24)
    // for headless parity unit tests AND live settle parity audit!
    // Returns the FrameWindow region that lies on the canvas: texel (0, 0) is composite-LOD pixel
    // (readback_origin_x(), readback_origin_y()). For a window at origin 0 covering the canvas this is
    // exactly the canvas_w_lod x canvas_h_lod frame.
    bool readback_frame_bgra(std::vector<uint32_t>& out_bgra, int32_t& out_w, int32_t& out_h) noexcept {
        if (!dev_ || !ctx_ || !frame_tex_ || frame_w_ <= 0 || frame_h_ <= 0 || !fw_.valid()) return false;
        const int32_t rw = std::min<int32_t>(frame_w_, fw_.limit_w());
        const int32_t rh = std::min<int32_t>(frame_h_, fw_.limit_h());
        if (rw <= 0 || rh <= 0) return false;
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width          = static_cast<UINT>(rw);
        sd.Height         = static_cast<UINT>(rh);
        sd.MipLevels      = 1u;
        sd.ArraySize      = 1u;
        sd.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1u;
        sd.Usage          = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        GpuTex stage_tex;
        if (!stage_tex.create(dev_, sd, nullptr, ledger_, VramCat::Staging)) {
            note_d3d_hr(stage_tex.last_hr());
            return false;
        }
        ID3D11Texture2D* stage = stage_tex.get();

        D3D11_BOX box{ 0u, 0u, 0u, static_cast<UINT>(rw), static_cast<UINT>(rh), 1u };
        ctx_->CopySubresourceRegion(stage, 0u, 0u, 0u, 0u, frame_tex_.get(), 0u, &box);

        D3D11_MAPPED_SUBRESOURCE m{};
        bool ok = false;
        const HRESULT hr_m = ctx_->Map(stage, 0u, D3D11_MAP_READ, 0u, &m);
        if (SUCCEEDED(hr_m) && m.pData) {
            out_w = rw;
            out_h = rh;
            bool resized = false;
            try {
                out_bgra.resize(static_cast<size_t>(rw) * static_cast<size_t>(rh));
                resized = true;
            } catch (...) {
                resized = false;
            }
            if (resized) {
                for (int32_t y = 0; y < rh; ++y) {
                    const auto* srow = reinterpret_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                    uint32_t*   drow = out_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(rw);
                    for (int32_t x = 0; x < rw; ++x) {
                        const uint32_t r = srow[x * 4 + 0];
                        const uint32_t g = srow[x * 4 + 1];
                        const uint32_t b = srow[x * 4 + 2];
                        const uint32_t a = srow[x * 4 + 3];
                        drow[x] = b | (g << 8) | (r << 16) | (a << 24);
                    }
                }
                ok = true;
            }
            ctx_->Unmap(stage, 0u);
        } else {
            if (SUCCEEDED(hr_m)) ctx_->Unmap(stage, 0u);
            note_d3d_hr(hr_m);
        }
        stage_tex.reset();
        return ok;
    }

    int32_t readback_origin_x() const noexcept { return fw_.org_px_x(); }
    int32_t readback_origin_y() const noexcept { return fw_.org_px_y(); }

    void release_all() noexcept {
        pool_.release_all();
        history_ = MemoHistory{};
        if (cs_tile_vm_)  { cs_tile_vm_->Release();  cs_tile_vm_  = nullptr; }
        if (cs_resample_) { cs_resample_->Release(); cs_resample_ = nullptr; }
        if (cs_edge_mip_) { cs_edge_mip_->Release(); cs_edge_mip_ = nullptr; }
        frame_cb_.reset();
        edge_mip_cb_.reset();
        if (lut_srv_) { lut_srv_->Release(); lut_srv_ = nullptr; }
        lut_tex_.reset();
        lut_bank_.reset();
        lut_dirty_scratch_.clear(); lut_dirty_scratch_.shrink_to_fit();
        if (lut3d_srv_) { lut3d_srv_->Release(); lut3d_srv_ = nullptr; }
        lut3d_tex_.reset();
        lut3d_bank_.reset(0u);
        if (proof_srv_) { proof_srv_->Release(); proof_srv_ = nullptr; }
        proof_tex_.reset();
        proof_key_ = 0ULL;
        proof_n_   = 0u;
        release_dyn_buf(hdr_buf_, hdr_srv_, hdr_cap_);
        release_dyn_buf(ops_buf_, ops_srv_, ops_cap_);
        release_dyn_buf(rjobs_buf_, rjobs_srv_, rjobs_cap_);
        release_dyn_buf(pt_buf_, pt_srv_, pt_cap_);
        release_dyn_buf(rpal_buf_, rpal_srv_, rpal_cap_);
        release_dyn_buf(tpal_buf_, tpal_srv_, tpal_cap_);
        release_frame_texture();
        plan_ = FramePlan{};
        compile_scratch_.release();
        hint_doc_id_    = 0ULL;
        hint_win_rows_  = 0;
        hint_y_strips_  = 1u;
        hint_probe_cnt_ = 0u;
        memo_need_acc_  = 0u;
        memo_need_last_ = 0u;
        hdrs_cpu_.clear();           hdrs_cpu_.shrink_to_fit();
        rjobs_cpu_.clear();          rjobs_cpu_.shrink_to_fit();
        pt_bases_cpu_.clear();       pt_bases_cpu_.shrink_to_fit();
        pt_cpu_.clear();             pt_cpu_.shrink_to_fit();
        pt_solid_cpu_.clear();       pt_solid_cpu_.shrink_to_fit();
        rpal_cpu_.clear();           rpal_cpu_.shrink_to_fit();
        rpal_lookup_.clear();        rpal_lookup_.rehash(0u);
        rpal_overflow_ = false;
        pack_color_scratch_.clear(); pack_color_scratch_.shrink_to_fit();
        pack_mask_scratch_.clear();  pack_mask_scratch_.shrink_to_fit();
        bres_.clear();               bres_.shrink_to_fit();
        release_staging();
        release_gpu_timers();
        // Flush deferred D3D11 destructions and trim WDDM backing commit immediately so
        // GetProcessMemoryInfo().PrivateUsage drops right away (preventing CSP's MemCheck
        // from crushing SlabMgr_A to 64 MB and thrashing SWP_0 after GPU playback!).
        if (ctx_) {
            ctx_->ClearState();
            ctx_->Flush();
        }
        // I-VRAM-ORDER / I-TEARDOWN: released allocations stay charged until their fence retires; the
        // UI-thread wait is bounded to the 2 ms micro-budget, then the (flushed) remainder is retired.
        ledger_.drain(2u);
        if (dev_) {
            IDXGIDevice3* dxgi3 = nullptr;
            if (SUCCEEDED(dev_->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&dxgi3))) && dxgi3) {
                dxgi3->Trim();
                dxgi3->Release();
            }
        }
        ledger_.forget_device();
        ledger_.set_external(VramCat::Presenter, 0ULL);
        dev_     = nullptr;
        ctx_     = nullptr;
        dev_gen_ = 0ULL;
        ready_   = false;
        device_lost_ = false;
        last_device_lost_hr_ = S_OK;
    }

private:
    // M4: one strip-hint step from the last finished frame's measured memo demand (next_strip_hint).
    void step_strip_hint(int32_t win_rows, bool exhausted) noexcept {
        StripHintIn in{};
        in.cur        = hint_y_strips_;
        in.win_rows   = static_cast<uint32_t>(std::max<int32_t>(1, win_rows));
        in.probe_cnt  = hint_probe_cnt_;
        in.exhausted  = exhausted;
        in.need_slots = memo_need_last_;
        in.cap_slots  = pool_.memo_slot_cap();
        const StripHintOut out = next_strip_hint(in);
        hint_y_strips_  = out.hint;
        hint_probe_cnt_ = out.probe_cnt;
    }

    bool create_lut_texture() noexcept {
        D3D11_TEXTURE2D_DESC td{};
        td.Width            = 256u;
        td.Height           = LutBank::kSlots;
        td.MipLevels        = 1u;
        td.ArraySize        = 1u;
        td.Format           = DXGI_FORMAT_R32_UINT;
        td.SampleDesc.Count = 1u;
        td.Usage            = D3D11_USAGE_DEFAULT;
        td.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
        if (!lut_tex_.create(dev_, td, nullptr, ledger_, VramCat::Lut)) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format              = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension       = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1u;
        if (FAILED(dev_->CreateShaderResourceView(lut_tex_.get(), &sd, &lut_srv_)) || !lut_srv_) return false;
        lut_bank_.reset();
        // PR 2B (I-VRAM-ORDER step 2, same lut_reserve): the proof LUT (one 3D slot), then as many 3D
        // correction slots as the remaining reservation holds (<= Lut3DBank::kMaxSlots; 0 -> 3D Stock).
        const uint64_t reserve = static_cast<uint64_t>(vcfg_.lut_mb) << 20;
        uint64_t used = lut_tex_.bytes();
        auto make_3d_atlas = [&](GpuTex& tex, ID3D11ShaderResourceView*& srv, uint32_t slots) -> bool {
            D3D11_TEXTURE2D_DESC t3{};
            t3.Width            = GP_LUT3D_ATLAS_W;
            t3.Height           = GP_LUT3D_SLOT_ROWS * slots;
            t3.MipLevels        = 1u;
            t3.ArraySize        = 1u;
            t3.Format           = DXGI_FORMAT_R32_UINT;
            t3.SampleDesc.Count = 1u;
            t3.Usage            = D3D11_USAGE_DEFAULT;
            t3.BindFlags        = D3D11_BIND_SHADER_RESOURCE;
            if (!tex.create(dev_, t3, nullptr, ledger_, VramCat::Lut)) return false;
            if (FAILED(dev_->CreateShaderResourceView(tex.get(), &sd, &srv)) || !srv) { tex.reset(); return false; }
            return true;
        };
        if (used + Lut3DBank::slot_bytes() <= reserve && make_3d_atlas(proof_tex_, proof_srv_, 1u)) {
            used += proof_tex_.bytes();
        }
        const uint64_t left = (reserve > used) ? reserve - used : 0ULL;
        const uint32_t slots3d = static_cast<uint32_t>(std::min<uint64_t>(Lut3DBank::kMaxSlots, left / Lut3DBank::slot_bytes()));
        if (slots3d > 0u && make_3d_atlas(lut3d_tex_, lut3d_srv_, slots3d)) {
            lut3d_bank_.reset(slots3d);
        } else {
            lut3d_bank_.reset(0u);
        }
        proof_key_ = 0ULL;
        proof_n_   = 0u;
        return true;
    }

    // Upload every LutBank row written since the last dispatch (rows of in-flight slots never change).
    void sync_lut_gpu() noexcept {
        if (!lut_tex_ || !ctx_) return;
        lut_bank_.take_dirty(lut_dirty_scratch_);
        for (uint32_t slot : lut_dirty_scratch_) {
            const uint32_t* row = lut_bank_.row(slot);
            if (!row) continue;
            D3D11_BOX box{ 0u, slot, 0u, 256u, slot + 1u, 1u };
            ctx_->UpdateSubresource(lut_tex_.get(), 0u, &box, row, 256u * sizeof(uint32_t), 0u);
            ++lut_uploads_;
        }
        lut_dirty_scratch_.clear();
        // PR 2B: whole 3D slots written since the last dispatch (in-flight slots never change).
        if (lut3d_tex_) {
            lut3d_bank_.take_dirty(lut_dirty_scratch_);
            for (uint32_t slot : lut_dirty_scratch_) {
                const uint32_t* w = lut3d_bank_.slot_words(slot);
                if (!w) continue;
                D3D11_BOX box{ 0u, slot * GP_LUT3D_SLOT_ROWS, 0u, GP_LUT3D_ATLAS_W, (slot + 1u) * GP_LUT3D_SLOT_ROWS, 1u };
                ctx_->UpdateSubresource(lut3d_tex_.get(), 0u, &box, w, GP_LUT3D_ATLAS_W * sizeof(uint32_t), 0u);
                ++lut_uploads_;
            }
            lut_dirty_scratch_.clear();
        }
    }

    static void release_dyn_buf(GpuBuf& buf, ID3D11ShaderResourceView*& srv, uint32_t& cap) noexcept {
        if (srv) { srv->Release(); srv = nullptr; }
        buf.reset();
        cap = 0u;
    }

    bool ensure_dyn_sbuf(
        GpuBuf& buf, ID3D11ShaderResourceView*& srv, uint32_t& cap,
        uint32_t elem_size, uint32_t need_count, const void* data
    ) noexcept {
        if (need_count == 0u) return true;
        if (need_count > cap || !buf || !srv) {
            release_dyn_buf(buf, srv, cap);
            uint32_t new_cap = std::max<uint32_t>(64u, need_count);
            // Round up to next power of 2 to avoid churn
            new_cap--; new_cap |= new_cap >> 1; new_cap |= new_cap >> 2;
            new_cap |= new_cap >> 4; new_cap |= new_cap >> 8; new_cap |= new_cap >> 16; new_cap++;
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth           = new_cap * elem_size;
            bd.Usage               = D3D11_USAGE_DYNAMIC;
            bd.BindFlags           = D3D11_BIND_SHADER_RESOURCE;
            bd.CPUAccessFlags      = D3D11_CPU_ACCESS_WRITE;
            bd.MiscFlags           = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = elem_size;
            if (!buf.create(dev_, bd, nullptr, ledger_, VramCat::Buffer)) {
                note_d3d_hr(buf.last_hr());
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format               = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension        = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement  = 0u;
            sd.Buffer.NumElements   = new_cap;
            const HRESULT hr_srv = dev_->CreateShaderResourceView(buf.get(), &sd, &srv);
            if (FAILED(hr_srv) || !srv) {
                note_d3d_hr(hr_srv);
                buf.reset();
                return false;
            }
            cap = new_cap;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        const HRESULT hr_m = ctx_->Map(buf.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m);
        if (FAILED(hr_m) || !m.pData) {
            if (SUCCEEDED(hr_m)) ctx_->Unmap(buf.get(), 0u);
            note_d3d_hr(hr_m);
            return false;
        }
        std::memcpy(m.pData, data, static_cast<size_t>(need_count) * elem_size);
        ctx_->Unmap(buf.get(), 0u);
        return true;
    }

    void release_frame_texture() noexcept {
        for (uint32_t m = 0u; m < kMaxFrameMips; ++m) {
            if (frame_mip_srvs_[m]) { frame_mip_srvs_[m]->Release(); frame_mip_srvs_[m] = nullptr; }
            if (frame_mip_uavs_[m]) { frame_mip_uavs_[m]->Release(); frame_mip_uavs_[m] = nullptr; }
        }
        frame_mip_count_ = 0u;
        if (frame_uav_) { frame_uav_->Release(); frame_uav_ = nullptr; }
        if (frame_srv_) { frame_srv_->Release(); frame_srv_ = nullptr; }
        frame_tex_.reset();
        frame_w_ = 0; frame_h_ = 0;
        fw_ = FrameWindow{};
        mips_valid_win_ = ViewWindow{};
        pool_.set_frame_window(fw_);
    }

    void init_edge_mip_cs() noexcept {
        if (!dev_ || cs_edge_mip_) return;
        // Precompiled build-time SM 5.0 DXBC (gp_shaders_dxbc.hpp): zero runtime d3dcompiler_47.dll load!
        (void)dev_->CreateComputeShader(dxbc::kEdgeMipCS, sizeof(dxbc::kEdgeMipCS), nullptr, &cs_edge_mip_);
    }

    // Edge-clamped mipmap generation over [valid_x0..valid_x1) x [valid_y0..valid_y1) inside frame_tex_
    // so (0,0,0,0) padding beyond canvas_w_lod / canvas_h_lod or partial FrameWindow never bleeds into
    // mips 1..N during zoom-out or rotation. Falls back to GenerateMips if the CS is unavailable.
    bool generate_frame_mips(const ViewWindow& win) noexcept {
        if (!ctx_ || !frame_srv_) return false;
        if (!cs_edge_mip_ || !edge_mip_cb_ || frame_mip_count_ <= 1u || frame_w_ <= 0 || frame_h_ <= 0) {
            ctx_->GenerateMips(frame_srv_);
            return true;
        }
        const int32_t ox = fw_.org_px_x();
        const int32_t oy = fw_.org_px_y();
        int32_t vx0 = std::clamp<int32_t>(static_cast<int32_t>(win.t0.x) * kTileSize - ox, 0, frame_w_ - 1);
        int32_t vy0 = std::clamp<int32_t>(static_cast<int32_t>(win.t0.y) * kTileSize - oy, 0, frame_h_ - 1);
        int32_t vx1 = std::clamp<int32_t>(
            std::min<int32_t>(win.canvas_w_lod, static_cast<int32_t>(win.t1.x) * kTileSize) - ox,
            vx0 + 1, frame_w_);
        int32_t vy1 = std::clamp<int32_t>(
            std::min<int32_t>(win.canvas_h_lod, static_cast<int32_t>(win.t1.y) * kTileSize) - oy,
            vy0 + 1, frame_h_);

        struct EdgeMipCB {
            int32_t  vx0, vy0, vx1, vy1;
            uint32_t dst_w, dst_h, p0, p1;
        };
        ID3D11Buffer* cb = edge_mip_cb_.get();
        ID3D11ShaderResourceView*  null_srv = nullptr;
        ID3D11UnorderedAccessView* null_uav = nullptr;

        ctx_->CSSetShader(cs_edge_mip_, nullptr, 0u);
        ctx_->CSSetConstantBuffers(0u, 1u, &cb);
        bool all_mips_ok = true;
        for (uint32_t m = 1u; m < frame_mip_count_; ++m) {
            if (!frame_mip_srvs_[m - 1u] || !frame_mip_uavs_[m]) {
                all_mips_ok = false;
                break;
            }
            const uint32_t dw = static_cast<uint32_t>(std::max<int32_t>(1, frame_w_ >> m));
            const uint32_t dh = static_cast<uint32_t>(std::max<int32_t>(1, frame_h_ >> m));
            D3D11_MAPPED_SUBRESOURCE map{};
            const HRESULT hr_cb = ctx_->Map(cb, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &map);
            if (FAILED(hr_cb) || !map.pData) {
                if (SUCCEEDED(hr_cb)) ctx_->Unmap(cb, 0u);
                note_d3d_hr(hr_cb);
                all_mips_ok = false;
                break;
            }
            EdgeMipCB data{ vx0, vy0, vx1, vy1, dw, dh, 0u, 0u };
            std::memcpy(map.pData, &data, sizeof(data));
            ctx_->Unmap(cb, 0u);
            ctx_->CSSetShaderResources(0u, 1u, &frame_mip_srvs_[m - 1u]);
            ctx_->CSSetUnorderedAccessViews(0u, 1u, &frame_mip_uavs_[m], nullptr);
            ctx_->Dispatch((dw + 7u) / 8u, (dh + 7u) / 8u, 1u);
            ctx_->CSSetShaderResources(0u, 1u, &null_srv);
            ctx_->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);

            const int32_t nvx0 = vx0 >> 1;
            const int32_t nvy0 = vy0 >> 1;
            vx1 = std::max<int32_t>(nvx0 + 1, (vx1 + 1) >> 1);
            vy1 = std::max<int32_t>(nvy0 + 1, (vy1 + 1) >> 1);
            vx0 = nvx0;
            vy0 = nvy0;
        }
        ctx_->CSSetShader(nullptr, nullptr, 0u);
        return all_mips_ok;
    }

    // Allocation for `win`'s grid: min(reserved capacity, canvas at this LOD) snapped to 1024 px. It only
    // grows (a deeper zoom-in may need more), never shrinks, and never changes on pan (I-WINDOW).
    bool ensure_frame_alloc(const ViewWindow& win) noexcept {
        const int32_t want_w = std::min<int32_t>(caps_.cap_w, std::max<int32_t>(kWindowSnapPx, snap_up_i32(win.canvas_w_lod, kWindowSnapPx)));
        const int32_t want_h = std::min<int32_t>(caps_.cap_h, std::max<int32_t>(kWindowSnapPx, snap_up_i32(win.canvas_h_lod, kWindowSnapPx)));
        if (frame_tex_ && frame_srv_ && frame_uav_ && frame_w_ >= want_w && frame_h_ >= want_h) return true;
        const int32_t w = std::max<int32_t>(want_w, frame_w_);
        const int32_t h = std::max<int32_t>(want_h, frame_h_);
        const bool had = static_cast<bool>(frame_tex_);
        release_frame_texture();

        D3D11_TEXTURE2D_DESC td{};
        td.Width          = static_cast<UINT>(w);
        td.Height         = static_cast<UINT>(h);
        td.MipLevels      = 0u; // full mip chain for crisp zoomed-out hardware trilinear!
        td.ArraySize      = 1u;
        td.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1u;
        td.Usage          = D3D11_USAGE_DEFAULT;
        td.BindFlags      = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
        td.MiscFlags      = D3D11_RESOURCE_MISC_GENERATE_MIPS;
        if (!frame_tex_.create(dev_, td, nullptr, ledger_, VramCat::Frame)) return false;

        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                    = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0u;
        sd.Texture2D.MipLevels       = static_cast<UINT>(-1);
        if (FAILED(dev_->CreateShaderResourceView(frame_tex_.get(), &sd, &frame_srv_)) || !frame_srv_) {
            release_frame_texture();
            return false;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format             = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D.MipSlice = 0u;
        if (FAILED(dev_->CreateUnorderedAccessView(frame_tex_.get(), &ud, &frame_uav_)) || !frame_uav_) {
            release_frame_texture();
            return false;
        }
        frame_w_ = w;
        frame_h_ = h;
        D3D11_TEXTURE2D_DESC actual_td{};
        frame_tex_.get()->GetDesc(&actual_td);
        frame_mip_count_ = std::min<uint32_t>(kMaxFrameMips, std::max<uint32_t>(1u, actual_td.MipLevels));
        for (uint32_t m = 0u; m < frame_mip_count_; ++m) {
            D3D11_SHADER_RESOURCE_VIEW_DESC msd{};
            msd.Format                    = DXGI_FORMAT_R8G8B8A8_UNORM;
            msd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
            msd.Texture2D.MostDetailedMip = m;
            msd.Texture2D.MipLevels       = 1u;
            (void)dev_->CreateShaderResourceView(frame_tex_.get(), &msd, &frame_mip_srvs_[m]);
            D3D11_UNORDERED_ACCESS_VIEW_DESC mud{};
            mud.Format             = DXGI_FORMAT_R8G8B8A8_UNORM;
            mud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
            mud.Texture2D.MipSlice = m;
            (void)dev_->CreateUnorderedAccessView(frame_tex_.get(), &mud, &frame_mip_uavs_[m]);
        }
        if (had) ++window_reallocs_;
        pool_.invalidate_frame_keys();
        return true;
    }

    // Places the FrameWindow for `win` on the existing allocation. Crossing a snap boundary moves the
    // origin on the SAME texture (no reallocation, no overlapping self-copy): the slots are cleared,
    // the window-relative frame keys invalidated, and TileVmCS recomposites the visible tiles.
    bool ensure_frame_window(const ViewWindow& win) noexcept {
        if (win.empty() || win.canvas_w_lod <= 0 || win.canvas_h_lod <= 0) return false;
        if (!ensure_frame_alloc(win)) return false;
        FrameWindow nfw{};
        bool origin_changed = false;
        if (!place_frame_window(win, frame_w_ / kTileSize, frame_h_ / kTileSize, fw_, nfw, origin_changed)) {
            ++window_refusals_; // visible area + apron exceeds the reserved capacity: Stock for this frame
            return false;
        }
        if (origin_changed) {
            if (fw_.valid()) ++window_shifts_;
            mips_valid_win_ = ViewWindow{};
            const float zero[4] = { 0.f, 0.f, 0.f, 0.f };
            ctx_->ClearUnorderedAccessViewFloat(frame_uav_, zero);
        }
        fw_ = nfw;
        pool_.set_frame_window(fw_);
        return true;
    }

public:
    // Staging-batch upload knobs (UI thread). Off -> every tile goes through UpdateSubresource (the reference path).
    static constexpr uint32_t kStreamBatch      = 128u; // tiles per fork-join batch (was 32: ~4x fewer worker barriers)
    static constexpr uint32_t kStageTilesPerTex = 64u;  // 2048 x 2048 R32_UINT staging texture = 8 x 8 tiles (16 MB)
    static constexpr uint32_t kStageRing        = 2u;   // 2 x 64 = one full batch
    static constexpr uint32_t kStageMinTiles    = 5u;   // <= 4 color tiles: plain UpdateSubresource
    void     set_staging_uploads(bool on) noexcept { staging_on_ = on; if (!on) release_staging(); }
    bool     staging_uploads() const noexcept { return staging_on_; }
    void     set_hash_skip(bool on) noexcept { hash_skip_on_ = on; }
    uint64_t staged_tiles() const noexcept { return staged_tiles_; }
    uint64_t staged_batches() const noexcept { return staged_batches_; }
    uint64_t staged_fallbacks() const noexcept { return staged_fallbacks_; }
    uint64_t hash_skips() const noexcept { return pool_.hash_skips(); }
    uint64_t staging_bytes() const noexcept { return ledger_.live(VramCat::Staging); }

    // 64-bit content hash of one packed 256 x 256 BGRA tile (two independent multiply-mix lanes folded). Never 0.
    static uint64_t tile_content_hash(const uint32_t* px, uint32_t stride_px) noexcept {
        uint64_t a = 0x9E3779B97F4A7C15ULL, b = 0xC2B2AE3D27D4EB4FULL;
        for (uint32_t y = 0u; y < 256u; ++y) {
            const uint32_t* row = px + static_cast<size_t>(y) * stride_px;
            for (uint32_t x = 0u; x < 256u; x += 4u) {
                uint64_t w0 = 0ULL, w1 = 0ULL;
                std::memcpy(&w0, row + x, 8u);
                std::memcpy(&w1, row + x + 2u, 8u);
                a = (a ^ w0) * 0xFF51AFD7ED558CCDULL; a ^= a >> 29;
                b = (b ^ w1) * 0xC4CEB9FE1A85EC53ULL; b ^= b >> 32;
            }
            a ^= static_cast<uint64_t>(y) * 0x94D049BB133111EBULL;
        }
        uint64_t h = a ^ (b * 0xBF58476D1CE4E5B9ULL) ^ (b >> 31);
        h ^= h >> 33; h *= 0xFF51AFD7ED558CCDULL; h ^= h >> 33;
        return h ? h : 1ULL;
    }

    // D3D11 GPU timestamps of the engine's work per frame: a ring of 4 (disjoint, start, end) sets, read back only with
    // D3D11_ASYNC_GETDATA_DONOTFLUSH (never waits; a set that is not ready yet is skipped).
    uint32_t gpu_us_last() const noexcept { return gpu_us_last_; }
    uint32_t gpu_us_avg() const noexcept { return gpu_us_avg_; }
    uint64_t gpu_query_frames() const noexcept { return gpu_query_frames_; }
    uint64_t gpu_query_skips() const noexcept { return gpu_query_skips_; }
    void gpu_timer_begin() noexcept {
        if (!dev_ || !ctx_) return;
        if (ts_open_) gpu_timer_end(/*valid=*/false);
        poll_gpu_timers();
        TsSet& t = ts_[ts_head_];
        if (t.issued) { ++gpu_query_skips_; t.issued = false; } // 4 frames old and still not ready: dropped, never waited on
        if (!t.dj || !t.t0 || !t.t1) {
            D3D11_QUERY_DESC qd{};
            qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
            if (!t.dj && FAILED(dev_->CreateQuery(&qd, &t.dj))) return;
            qd.Query = D3D11_QUERY_TIMESTAMP;
            if (!t.t0 && FAILED(dev_->CreateQuery(&qd, &t.t0))) return;
            if (!t.t1 && FAILED(dev_->CreateQuery(&qd, &t.t1))) return;
        }
        ctx_->Begin(t.dj);
        ctx_->End(t.t0);
        ts_open_ = true;
    }
    void gpu_timer_end(bool valid = true) noexcept {
        if (!ts_open_ || !ctx_) return;
        TsSet& t = ts_[ts_head_];
        ctx_->End(t.t1);
        ctx_->End(t.dj);
        t.issued = true;
        t.valid  = valid;
        t.serial = ++ts_serial_;
        ts_open_ = false;
        ts_head_ = (ts_head_ + 1u) % kTsRing;
    }
    // Reads every issued set, oldest first, without flushing or waiting.
    void poll_gpu_timers() noexcept {
        if (!ctx_) return;
        for (uint32_t k = 0u; k < kTsRing; ++k) {
            TsSet* oldest = nullptr;
            for (TsSet& t : ts_) {
                if (t.issued && (!oldest || t.serial < oldest->serial)) oldest = &t;
            }
            if (!oldest) return;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            if (ctx_->GetData(oldest->dj, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
            UINT64 a = 0ULL, b = 0ULL;
            if (ctx_->GetData(oldest->t0, &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
                ctx_->GetData(oldest->t1, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                return;
            }
            oldest->issued = false;
            if (!oldest->valid || dj.Disjoint || dj.Frequency == 0ULL || b < a) { ++gpu_query_skips_; continue; }
            const uint64_t us = ((b - a) * 1000000ULL) / dj.Frequency;
            gpu_us_last_ = static_cast<uint32_t>(std::min<uint64_t>(us, 0xFFFFFFFFULL));
            gpu_us_avg_  = (gpu_query_frames_ == 0ULL) ? gpu_us_last_ : static_cast<uint32_t>((static_cast<uint64_t>(gpu_us_avg_) * 7ULL + gpu_us_last_) / 8ULL);
            ++gpu_query_frames_;
        }
    }

private:
    struct TsSet {
        ID3D11Query* dj = nullptr;
        ID3D11Query* t0 = nullptr;
        ID3D11Query* t1 = nullptr;
        bool         issued = false;
        bool         valid  = false;
        uint64_t     serial = 0ULL;
    };
    static constexpr uint32_t kTsRing = 4u;
    void release_gpu_timers() noexcept {
        for (TsSet& t : ts_) {
            if (t.dj) { t.dj->Release(); }
            if (t.t0) { t.t0->Release(); }
            if (t.t1) { t.t1->Release(); }
            t = TsSet{};
        }
        ts_open_ = false;
        ts_head_ = 0u;
    }

    struct StageTex {
        GpuTex                   tex{};
        D3D11_MAPPED_SUBRESOURCE m{};
        bool                     mapped = false;
    };
    void release_staging() noexcept {
        for (StageTex& st : stage_) {
            if (st.mapped && ctx_ && st.tex) ctx_->Unmap(st.tex.get(), 0u);
            st.mapped = false;
            st.m = D3D11_MAPPED_SUBRESOURCE{};
            st.tex.reset();
        }
    }
    // Maps the first `count` ring textures for CPU writes (created on first use via gp_vram.hpp's GpuTex). CPU read
    // access keeps the memory cacheable so the workers' fact analysis / content hash never read write-combined pages.
    // false -> nothing is left mapped (caller uses UpdateSubresource).
    bool map_staging(uint32_t count) noexcept {
        if (!dev_ || !ctx_ || count == 0u || count > kStageRing) return false;
        for (uint32_t i = 0u; i < count; ++i) {
            StageTex& st = stage_[i];
            if (!st.tex) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width            = 2048u;
                td.Height           = 2048u;
                td.MipLevels        = 1u;
                td.ArraySize        = 1u;
                td.Format           = DXGI_FORMAT_R32_UINT;
                td.SampleDesc.Count = 1u;
                td.Usage            = D3D11_USAGE_STAGING;
                td.CPUAccessFlags   = D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ;
                if (!st.tex.create(dev_, td, nullptr, ledger_, VramCat::Staging)) {
                    note_d3d_hr(st.tex.last_hr());
                    unmap_staging();
                    return false;
                }
            }
            HRESULT hr = ctx_->Map(st.tex.get(), 0u, D3D11_MAP_WRITE, D3D11_MAP_FLAG_DO_NOT_WAIT, &st.m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
                // The previous batch's copies out of this texture are still queued: wait for them (bounded by one
                // 16 MB PCIe copy) rather than paying 64 CPU UpdateSubresource memcpys on this thread.
                ctx_->Flush();
                hr = ctx_->Map(st.tex.get(), 0u, D3D11_MAP_WRITE, 0u, &st.m);
            }
            if (FAILED(hr) || !st.m.pData || st.m.RowPitch < 2048u * 4u) {
                if (SUCCEEDED(hr)) ctx_->Unmap(st.tex.get(), 0u);
                note_d3d_hr(hr);
                st.m = D3D11_MAPPED_SUBRESOURCE{};
                unmap_staging();
                return false;
            }
            st.mapped = true;
        }
        return true;
    }
    void unmap_staging() noexcept {
        for (StageTex& st : stage_) {
            if (st.mapped && ctx_ && st.tex) ctx_->Unmap(st.tex.get(), 0u);
            st.mapped = false;
        }
    }
    // Staging slot s (0 .. kStageRing * kStageTilesPerTex - 1) -> mapped pointer + stride (px), texture, texel origin.
    uint32_t* stage_ptr(uint32_t s, uint32_t& stride_px) const noexcept {
        const StageTex& st = stage_[s / kStageTilesPerTex];
        const uint32_t k = s % kStageTilesPerTex;
        stride_px = st.m.RowPitch / 4u;
        return reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(st.m.pData) +
               static_cast<size_t>((k / 8u) * 256u) * st.m.RowPitch) + (k % 8u) * 256u;
    }
    ID3D11Texture2D* stage_tex(uint32_t s) const noexcept { return stage_[s / kStageTilesPerTex].tex.get(); }
    static uint32_t stage_x(uint32_t s) noexcept { return ((s % kStageTilesPerTex) % 8u) * 256u; }
    static uint32_t stage_y(uint32_t s) noexcept { return ((s % kStageTilesPerTex) / 8u) * 256u; }

    template <typename ParallelForFn>
    void stream_wants_parallel(
        const std::vector<StreamWant>& wants,
        const SurfaceTable&            surfaces,
        TileDataSource&                src,
        uint32_t                       deadline_ms,
        ParallelForFn&&                parallel_for_fn,
        uint32_t&                      out_uploaded,
        uint32_t&                      out_deferred,
        bool*                          out_pool_exhausted = nullptr,
        uint32_t*                      out_read_failures = nullptr
    ) noexcept {
        out_uploaded = 0u;
        out_deferred = 0u;
        if (out_pool_exhausted) *out_pool_exhausted = false;
        if (out_read_failures) *out_read_failures = 0u;
        // High-resolution QPC timer (never 15.625ms GetTickCount64 ticks that falsely abort a strip after 1 batch!).
        static const int64_t s_qpc_freq = []() noexcept {
            LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        auto now_qpc = []() noexcept -> int64_t {
            LARGE_INTEGER q{}; QueryPerformanceCounter(&q); return q.QuadPart;
        };
        const int64_t  t_start_qpc = now_qpc();
        const uint64_t deadline_us = static_cast<uint64_t>(deadline_ms) * 1000ULL;

        // Fork-join batches of kStreamBatch tiles (deadline checked between batches). Color tiles are packed by the
        // workers straight into mapped D3D11 staging memory and reach the arenas through GPU-side
        // CopySubresourceRegion; masks and tiny batches use the CPU scratch + UpdateSubresource reference path.
        static constexpr size_t kBatch = kStreamBatch;
        if (bres_.size() < kBatch) bres_.resize(kBatch);

        size_t pos = 0u;
        while (pos < wants.size()) {
            if (deadline_us > 0ULL && pos > 0u) {
                const int64_t dq = now_qpc() - t_start_qpc;
                const uint64_t el_us = (dq > 0) ? static_cast<uint64_t>((dq * 1000000LL) / s_qpc_freq) : 0ULL;
                if (el_us >= deadline_us) {
                    out_deferred += static_cast<uint32_t>(wants.size() - pos);
                    break;
                }
            }
            const size_t n = std::min<size_t>(kBatch, wants.size() - pos);

            // Classify on the UI thread: color tiles get consecutive staging / scratch slots.
            uint32_t n_color = 0u, n_mask = 0u;
            for (size_t bi = 0u; bi < n; ++bi) {
                BatchResLite& r = bres_[bi];
                r = BatchResLite{};
                const SurfaceDesc* sd = surfaces.get(wants[pos + bi].sid);
                r.is_mask = sd && sd->is_mask;
                r.slot    = r.is_mask ? n_mask++ : n_color++;
            }
            const bool staged = staging_on_ && n_color >= kStageMinTiles &&
                                map_staging((n_color + kStageTilesPerTex - 1u) / kStageTilesPerTex);
            if (staging_on_ && n_color >= kStageMinTiles) {
                if (staged) ++staged_batches_; else ++staged_fallbacks_;
            }
            if (!staged && pack_color_scratch_.size() < static_cast<size_t>(n_color) * 65536u) {
                pack_color_scratch_.resize(static_cast<size_t>(n_color) * 65536u);
            }
            if (pack_mask_scratch_.size() < static_cast<size_t>(n_mask) * 65536u) {
                pack_mask_scratch_.resize(static_cast<size_t>(n_mask) * 65536u);
            }
            const bool want_hash = hash_skip_on_;

            // Parallel pack + box-downsample (+ content hash of lazy tiles) on worker threads (zero D3D calls!)
            parallel_for_fn(n, [&](size_t bi) {
                BatchResLite& r = bres_[bi];
                const StreamWant& w = wants[pos + bi];
                const SurfaceDesc* sd = surfaces.get(w.sid);
                if (!sd) return;
                if (r.is_mask) {
                    uint8_t* dst = pack_mask_scratch_.data() + static_cast<size_t>(r.slot) * 65536u;
                    r.ok = src.read_mask_tile(*sd, w.lod, w.tile, dst, 256u, r.mmeta);
                    return;
                }
                uint32_t* dst = nullptr;
                uint32_t stride = 256u;
                if (staged) {
                    dst = stage_ptr(r.slot, stride);
                    r.staged = true;
                } else {
                    dst = pack_color_scratch_.data() + static_cast<size_t>(r.slot) * 65536u;
                }
                r.ok = src.read_color_tile(*sd, w.lod, w.tile, dst, stride, r.cmeta);
                if (r.ok && want_hash && sd->is_lazy() && !r.cmeta.uniform && !r.cmeta.all_empty) {
                    r.px_hash = tile_content_hash(dst, stride);
                }
            });
            if (staged) unmap_staging();

            // UI thread commits packed tiles into VRAM arenas (GPU copy from staging, or UpdateSubresource)
            bool exhausted = false;
            for (size_t bi = 0u; bi < n; ++bi) {
                const BatchResLite& r = bres_[bi];
                if (!r.ok) {
                    ++out_deferred;
                    if (out_read_failures) ++(*out_read_failures);
                    continue;
                }
                const StreamWant& w = wants[pos + bi];
                const SurfaceDesc* sd = surfaces.get(w.sid);
                if (!sd) continue;
                bool ok = false;
                if (r.is_mask) {
                    ok = pool_.commit_mask_tile(*sd, w.lod, w.tile, r.mmeta, pack_mask_scratch_.data() + static_cast<size_t>(r.slot) * 65536u);
                } else if (r.staged) {
                    ok = pool_.commit_color_tile_staged(*sd, w.lod, w.tile, r.cmeta, stage_tex(r.slot), stage_x(r.slot), stage_y(r.slot), r.px_hash);
                    if (ok && !r.cmeta.uniform && !r.cmeta.all_empty) ++staged_tiles_;
                } else {
                    ok = pool_.commit_color_tile(*sd, w.lod, w.tile, r.cmeta, pack_color_scratch_.data() + static_cast<size_t>(r.slot) * 65536u, r.px_hash);
                }
                if (ok) {
                    ++out_uploaded;
                } else {
                    ++out_deferred;
                    exhausted = true;
                }
            }
            pos += n;
            if (exhausted) {
                if (out_pool_exhausted) *out_pool_exhausted = true;
                if (pos < wants.size()) {
                    out_deferred += static_cast<uint32_t>(wants.size() - pos);
                }
                break;
            }
        }
    }

    // Every job carries a page table over its whole source grid, so many large transformed layers can ask for hundreds
    // of MB here. Past this cap, or when the allocation fails, the frame is refused and the CPU draws it.
    static constexpr size_t kMaxResamplePageEntries = size_t{ 32u } << 20; // 2 tables x 4 bytes = 256 MB

    template <typename ParallelForFn>
    void build_resamples_cpu(
        const std::vector<PlannedResample>& jobs,
        const SurfaceTable&                 surfaces,
        ParallelForFn&&                     parallel_for_fn
    ) noexcept {
        rtable_failed_ = false;
        if (jobs.empty()) return;
        const size_t n = jobs.size();
        size_t total_pt = 0u;
        try {
            rjobs_cpu_.resize(n);
            pt_bases_cpu_.resize(n);
        } catch (...) {
            rtable_failed_ = true;
            return;
        }
        for (size_t i = 0u; i < n; ++i) {
            pt_bases_cpu_[i] = static_cast<uint32_t>(total_pt);
            const SurfaceDesc* sd = surfaces.get(jobs[i].src_sid);
            if (sd && jobs[i].src_tiles_x > 0 && jobs[i].src_tiles_y > 0) {
                total_pt += static_cast<size_t>(jobs[i].src_tiles_x) * static_cast<size_t>(jobs[i].src_tiles_y);
            }
        }
        if (total_pt > kMaxResamplePageEntries) {
            rtable_failed_ = true;
            return;
        }
        try {
            pt_cpu_.assign(std::max<size_t>(1u, total_pt), 0u);
            pt_solid_cpu_.assign(pt_cpu_.size(), 0u);
        } catch (...) {
            rtable_failed_ = true;
            return;
        }

        auto build_one = [&](size_t i) {
            const auto& pr = jobs[i];
            ResampleJobGpu jg{};
            const SurfaceDesc* sd = surfaces.get(pr.src_sid);
            if (!sd) {
                rjobs_cpu_[i] = jg;
                return;
            }
            const uint32_t pt_base = pt_bases_cpu_[i];
            for (int32_t ty = pr.src_ty0; ty <= pr.src_ty1; ++ty) {
                for (int32_t tx = pr.src_tx0; tx <= pr.src_tx1; ++tx) {
                    if (tx < 0 || ty < 0 || tx >= pr.src_tiles_x || ty >= pr.src_tiles_y) continue;
                    TilePageFacts f = pool_.resolve_color(pr.src_sid, pr.src_lod, TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) });
                    if (f.shift == 0u) {
                        const size_t e = pt_base + static_cast<size_t>(ty * pr.src_tiles_x + tx);
                        // I-SOLID-PAL: per-entry colour; the palette index is assigned in the sequential pass.
                        if (f.ref.kind() == PageKind::Solid) {
                            pt_cpu_[e]       = PageRef::solid().bits;
                            pt_solid_cpu_[e] = f.solid_bgra;
                        } else {
                            pt_cpu_[e] = f.ref.bits;
                        }
                    }
                }
            }
            jg.dst_page_ref    = pr.dst_memo.bits;
            jg.page_table_base = pt_base;
            jg.src_w           = pr.src_w;
            jg.src_h           = pr.src_h;
            jg.src_tiles_x     = pr.src_tiles_x;
            jg.src_tiles_y     = pr.src_tiles_y;
            fill_resample_job_xform(pr, jg); // flags + inv_m0..inv_m7 (PR 4: projective jobs carry inv_m6/inv_m7)
            rjobs_cpu_[i]      = jg;
        };

        if (n >= 16u) {
            parallel_for_fn(n, build_one);
        } else {
            for (size_t i = 0u; i < n; ++i) build_one(i);
        }

        // I-SOLID-PAL: sequential dedup of every Solid page-table entry into the resample palette (t6), so a
        // footprint spanning differently coloured uniform tiles samples each tile's own colour.
        rpal_cpu_.clear();
        rpal_lookup_.clear();
        rpal_overflow_ = false;
        for (size_t e = 0u; e < pt_cpu_.size(); ++e) {
            if (PageRef{ pt_cpu_[e] }.kind() != PageKind::Solid) continue;
            const uint32_t bgra = pt_solid_cpu_[e];
            auto it = rpal_lookup_.find(bgra);
            if (it == rpal_lookup_.end()) {
                if (rpal_cpu_.size() >= kMaxSolidPalette) { rpal_overflow_ = true; break; }
                try {
                    it = rpal_lookup_.emplace(bgra, static_cast<uint32_t>(rpal_cpu_.size())).first;
                    rpal_cpu_.push_back(bgra);
                } catch (...) {
                    rpal_overflow_ = true;
                    break;
                }
            }
            pt_cpu_[e] = PageRef::solid(it->second).bits;
        }
    }

    // Uploads a solid palette (>= 1 entry so the SRV always exists).
    bool upload_solid_palette(GpuBuf& buf, ID3D11ShaderResourceView*& srv, uint32_t& cap,
                              const std::vector<uint32_t>& pal) noexcept {
        static const uint32_t kZero = 0u;
        return pal.empty()
            ? ensure_dyn_sbuf(buf, srv, cap, sizeof(uint32_t), 1u, &kZero)
            : ensure_dyn_sbuf(buf, srv, cap, sizeof(uint32_t), static_cast<uint32_t>(pal.size()), pal.data());
    }

    bool submit_resamples_gpu() noexcept {
        if (rtable_failed_) return false;
        if (rjobs_cpu_.empty()) return true;
        if (rpal_overflow_) { ++solid_palette_overflows_; return false; } // never alias two colours
        ID3D11UnorderedAccessView* memo_uav = pool_.memo_uav();
        if (!memo_uav) return false;
        if (!ensure_dyn_sbuf(rjobs_buf_, rjobs_srv_, rjobs_cap_, sizeof(ResampleJobGpu), static_cast<uint32_t>(rjobs_cpu_.size()), rjobs_cpu_.data())) return false;
        if (!ensure_dyn_sbuf(pt_buf_, pt_srv_, pt_cap_, sizeof(uint32_t), static_cast<uint32_t>(pt_cpu_.size()), pt_cpu_.data())) return false;
        if (!upload_solid_palette(rpal_buf_, rpal_srv_, rpal_cap_, rpal_cpu_)) return false;

        ID3D11ShaderResourceView* srvs[7] = {
            rjobs_srv_, pt_srv_,
            pool_.src_srv(0u), pool_.src_srv(1u), pool_.src_srv(2u), pool_.src_srv(3u),
            rpal_srv_
        };
        ctx_->CSSetShader(cs_resample_, nullptr, 0u);
        ctx_->CSSetShaderResources(0u, 7u, srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &memo_uav, nullptr);
        ctx_->Dispatch(16u, 16u, static_cast<UINT>(rjobs_cpu_.size()));

        ID3D11ShaderResourceView* null_srvs[7]{};
        ID3D11UnorderedAccessView* null_uav = nullptr;
        ctx_->CSSetShaderResources(0u, 7u, null_srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        return true;
    }

    template <typename ParallelForFn>
    bool dispatch_resamples(
        const std::vector<PlannedResample>& jobs,
        const SurfaceTable&                 surfaces,
        ParallelForFn&&                     parallel_for_fn
    ) noexcept {
        if (jobs.empty()) return true;
        build_resamples_cpu(jobs, surfaces, parallel_for_fn);
        return submit_resamples_gpu();
    }

    bool dispatch_tile_vm(const FramePlan& plan, const ViewWindow& win, bool premul_output) noexcept {
        if (plan.programs.empty() || plan.ops.empty()) return true;
        ID3D11UnorderedAccessView* memo_uav = pool_.memo_uav();
        if (!memo_uav || !frame_uav_) return false;

        hdrs_cpu_.clear();
        try {
            hdrs_cpu_.reserve(plan.programs.size());
            for (const auto& p : plan.programs) {
                TileHdr h{};
                h.op_begin = p.op_begin;
                h.op_count = p.op_count;
                // I-WINDOW: window-relative destination (tx - win.t0.x, ty - win.t0.y) in pixels.
                const int32_t rx = (static_cast<int32_t>(p.tile.x) - fw_.t0.x) * kTileSize;
                const int32_t ry = (static_cast<int32_t>(p.tile.y) - fw_.t0.y) * kTileSize;
                if (rx < 0 || ry < 0 || rx >= frame_w_ || ry >= frame_h_) return false;
                h.dst_xy   = (static_cast<uint32_t>(rx) & 0xFFFFu)
                           | ((static_cast<uint32_t>(ry) & 0xFFFFu) << 16);
                h.flags    = premul_output ? 1u : 0u;
                hdrs_cpu_.push_back(h);
            }
        } catch (...) {
            return false;
        }

        if (!ensure_dyn_sbuf(hdr_buf_, hdr_srv_, hdr_cap_, sizeof(TileHdr), static_cast<uint32_t>(hdrs_cpu_.size()), hdrs_cpu_.data())) return false;
        if (!ensure_dyn_sbuf(ops_buf_, ops_srv_, ops_cap_, sizeof(TileOp), static_cast<uint32_t>(plan.ops.size()), plan.ops.data())) return false;
        if (!upload_solid_palette(tpal_buf_, tpal_srv_, tpal_cap_, plan.solid_palette)) return false; // I-SOLID-PAL (t9)

        // Update FrameCB
        D3D11_MAPPED_SUBRESOURCE cb_m{};
        const HRESULT hr_cb = ctx_->Map(frame_cb_.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &cb_m);
        if (FAILED(hr_cb) || !cb_m.pData) {
            if (SUCCEEDED(hr_cb)) ctx_->Unmap(frame_cb_.get(), 0u);
            note_d3d_hr(hr_cb);
            return false;
        }
        {
            // Store bound = window-relative part of the canvas (never writes past the canvas edge).
            (void)win;
            uint32_t cbd[4] = { static_cast<uint32_t>(fw_.limit_w()), static_cast<uint32_t>(fw_.limit_h()), 0u, 0u };
            std::memcpy(cb_m.pData, cbd, sizeof(cbd));
            ctx_->Unmap(frame_cb_.get(), 0u);
        }

        sync_lut_gpu(); // PR 2A: rows of newly baked LutBank slots (t7); PR 2B: 3D slots (t8)
        ID3D11ShaderResourceView* srvs[10] = {
            hdr_srv_, ops_srv_,
            pool_.src_srv(0u), pool_.src_srv(1u), pool_.src_srv(2u), pool_.src_srv(3u),
            pool_.mask_srv(), lut_srv_, lut3d_srv_, tpal_srv_
        };
        ID3D11UnorderedAccessView* uavs[2] = { memo_uav, frame_uav_ };

        ID3D11Buffer* cb = frame_cb_.get();
        ctx_->CSSetShader(cs_tile_vm_, nullptr, 0u);
        ctx_->CSSetConstantBuffers(0u, 1u, &cb);
        ctx_->CSSetShaderResources(0u, 10u, srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
        ctx_->Dispatch(16u, 16u, static_cast<UINT>(hdrs_cpu_.size()));

        // CRITICAL: Unbind ALL SRVs & UAVs immediately so D3D11FlipPresenter never hits SRV/UAV hazard!
        ID3D11ShaderResourceView* null_srvs[10]{};
        ID3D11UnorderedAccessView* null_uavs[2]{};
        ctx_->CSSetShaderResources(0u, 10u, null_srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
        ctx_->CSSetShader(nullptr, nullptr, 0u);
        return true;
    }

    ID3D11Device*        dev_     = nullptr;
    ID3D11DeviceContext* ctx_     = nullptr;
    uint64_t             dev_gen_ = 0ULL;
    bool                 device_lost_ = false;
    HRESULT              last_device_lost_hr_ = S_OK;
    bool                 ready_   = false;
    uint64_t             frame_no_ = 0ULL;

    // Declared first so it outlives every GpuTex / GpuBuf member that releases into it.
    VramLedger           ledger_{};
    EngineVramConfig     vcfg_{};
    FrameWindowCaps      caps_{};
    VramPlanStatus       last_plan_status_ = VramPlanStatus::Ok;
    uint64_t             budget_refusals_  = 0ULL;

    ID3D11ComputeShader* cs_tile_vm_  = nullptr;
    ID3D11ComputeShader* cs_resample_ = nullptr;
    ID3D11ComputeShader* cs_edge_mip_ = nullptr;
    GpuBuf               frame_cb_{};
    GpuBuf               edge_mip_cb_{};

    // PR 2A: LutBank atlas (256 x LutBank::kSlots R32_UINT, VramCat::Lut) + its CPU-side slot store.
    GpuTex                    lut_tex_{};
    ID3D11ShaderResourceView* lut_srv_     = nullptr;
    LutBank                   lut_bank_{};
    std::vector<uint32_t>     lut_dirty_scratch_;
    uint64_t                  lut_uploads_ = 0ULL;
    // PR 2B: 3D LUT atlas (GP_LUT3D_ATLAS_W x slots * GP_LUT3D_SLOT_ROWS R32_UINT) + proof LUT (one slot).
    GpuTex                    lut3d_tex_{};
    ID3D11ShaderResourceView* lut3d_srv_     = nullptr;
    Lut3DBank                 lut3d_bank_{};
    GpuTex                    proof_tex_{};
    ID3D11ShaderResourceView* proof_srv_     = nullptr;
    uint64_t                  proof_key_     = 0ULL;
    uint32_t                  proof_n_       = 0u;
    uint64_t                  proof_uploads_ = 0ULL;

    GpuBuf                    hdr_buf_{};
    ID3D11ShaderResourceView* hdr_srv_   = nullptr;
    uint32_t                  hdr_cap_   = 0u;

    GpuBuf                    ops_buf_{};
    ID3D11ShaderResourceView* ops_srv_   = nullptr;
    uint32_t                  ops_cap_   = 0u;

    GpuBuf                    rjobs_buf_{};
    ID3D11ShaderResourceView* rjobs_srv_ = nullptr;
    uint32_t                  rjobs_cap_ = 0u;

    GpuBuf                    pt_buf_{};
    ID3D11ShaderResourceView* pt_srv_    = nullptr;
    uint32_t                  pt_cap_    = 0u;

    // I-SOLID-PAL: ResampleCS palette (t6, rpal_*) and TileVmCS palette (t9, tpal_* = FramePlan::solid_palette).
    GpuBuf                    rpal_buf_{};
    ID3D11ShaderResourceView* rpal_srv_  = nullptr;
    uint32_t                  rpal_cap_  = 0u;
    GpuBuf                    tpal_buf_{};
    ID3D11ShaderResourceView* tpal_srv_  = nullptr;
    uint32_t                  tpal_cap_  = 0u;

    // Fixed-capacity FrameWindow (I-WINDOW): allocation <= caps_, origin fw_.t0 at the composite LOD.
    static constexpr uint32_t  kMaxFrameMips = 15u;
    GpuTex                     frame_tex_{};
    ID3D11ShaderResourceView*  frame_srv_ = nullptr;
    ID3D11UnorderedAccessView* frame_uav_ = nullptr;
    ID3D11ShaderResourceView*  frame_mip_srvs_[kMaxFrameMips]{};
    ID3D11UnorderedAccessView* frame_mip_uavs_[kMaxFrameMips]{};
    uint32_t                   frame_mip_count_ = 0u;
    int32_t                    frame_w_   = 0;
    int32_t                    frame_h_   = 0;
    FrameWindow                fw_{};
    ViewWindow                 mips_valid_win_{};
    uint64_t                   window_shifts_         = 0ULL;
    uint64_t                   window_reallocs_       = 0ULL;
    uint64_t                   window_refusals_       = 0ULL;
    uint64_t                   pool_exhausted_frames_ = 0ULL;
    uint64_t                   memo_exhausted_frames_ = 0ULL;

    PagePool       pool_;
    MemoHistory    history_;
    FramePlan      plan_;
    CompileScratch compile_scratch_;

    uint64_t                    hint_doc_id_    = 0ULL;
    Lod                         hint_lod_{ 0u };
    int32_t                     hint_win_rows_  = 0;
    uint32_t                    hint_y_strips_  = 1u;
    uint32_t                    hint_probe_cnt_ = 0u;
    uint32_t                    memo_need_acc_  = 0u; // M4: this frame's memo demand, summed over sub-windows
    uint32_t                    memo_need_last_ = 0u; // M4: last finished frame's demand (strip hint input)

    std::vector<TileHdr>        hdrs_cpu_;
    std::vector<ResampleJobGpu> rjobs_cpu_;
    std::vector<uint32_t>       pt_bases_cpu_;
    std::vector<uint32_t>       pt_cpu_;
    std::vector<uint32_t>       pt_solid_cpu_;  // BGRA of Solid pt_cpu_ entries (parallel to pt_cpu_)
    std::vector<uint32_t>       rpal_cpu_;      // I-SOLID-PAL: resample palette (dedup of pt_solid_cpu_)
    std::unordered_map<uint32_t, uint32_t> rpal_lookup_;
    bool                        rpal_overflow_ = false;
    bool                      rtable_failed_ = false; // build_resamples_cpu() could not build its page tables
    uint64_t                    solid_palette_overflows_ = 0ULL;
    std::vector<uint32_t>       pack_color_scratch_;
    std::vector<uint8_t>        pack_mask_scratch_;
    struct BatchResLite {
        bool         ok        = false;
        bool         is_mask   = false;
        bool         staged    = false;
        uint32_t     slot      = 0u;   // staging slot (staged) or scratch index
        uint64_t     px_hash   = 0ULL;
        TileReadMeta cmeta{};
        MaskReadMeta mmeta{};
    };
    std::vector<BatchResLite>   bres_;
    StageTex                    stage_[kStageRing]{};
    bool                        staging_on_   = true;
    bool                        hash_skip_on_ = true;
    uint64_t                    staged_tiles_     = 0ULL;
    uint64_t                    staged_batches_   = 0ULL;
    uint64_t                    staged_fallbacks_ = 0ULL;
    TsSet                       ts_[kTsRing]{};
    uint32_t                    ts_head_   = 0u;
    bool                        ts_open_   = false;
    uint64_t                    ts_serial_ = 0ULL;
    uint32_t                    gpu_us_last_ = 0u;
    uint32_t                    gpu_us_avg_  = 0u;
    uint64_t                    gpu_query_frames_ = 0ULL;
    uint64_t                    gpu_query_skips_  = 0ULL;
};

} // namespace csp_turbo::gp
