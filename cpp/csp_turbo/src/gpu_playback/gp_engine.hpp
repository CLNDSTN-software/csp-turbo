#pragma once

#include "gp_core.hpp"
#include "gp_shaders_dxbc.hpp"

#include <atomic>
#include <chrono>
#include <d3d11.h>
#include <dxgi.h>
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
};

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

    struct ColorSlot {
        PageRef      ref = PageRef::transparent();
        PageKey      key{};
        TileIdentity id{};
        uint64_t     id_hash     = 0ULL;
        uint64_t     last_frame  = 0ULL;
        uint32_t     solid_bgra  = 0u;
        bool         occupied    = false;
        bool         all_opaque  = false;
        bool         is_uniform  = false;
        bool         is_empty    = false;
    };

    struct MaskSlot {
        PageRef      ref = PageRef::transparent();
        PageKey      key{};
        TileIdentity id{};
        uint64_t     id_hash    = 0ULL;
        uint64_t     last_frame = 0ULL;
        uint8_t      uniform_a  = 0u;
        bool         occupied   = false;
        bool         is_uniform = false;
    };

    struct MemoSlot {
        PageRef    ref = PageRef::transparent();
        ContentKey key{};
        uint64_t   last_frame = 0ULL;
        bool       occupied   = false;
        bool       committed  = false;
    };

    void bind_device(ID3D11Device* dev, ID3D11DeviceContext* ctx, uint64_t vram_budget_bytes) noexcept {
        dev_ = dev;
        ctx_ = ctx;
        budget_bytes_ = std::clamp<uint64_t>(vram_budget_bytes, 64ULL << 20, 8192ULL << 20);
        // Reserve ~25% of budget for memo arena (capped 32..512 MB = up to 2048 slots) and ~5% for masks
        const uint64_t memo_cap = std::clamp<uint64_t>(budget_bytes_ / 4ULL, 32ULL << 20, 512ULL << 20);
        memo_max_slices_ = static_cast<uint32_t>(std::max<uint64_t>(2ULL, memo_cap / kColorSliceBytes));
        const uint64_t mask_cap = std::clamp<uint64_t>(budget_bytes_ / 16ULL, 8ULL << 20, 64ULL << 20);
        mask_max_slices_ = static_cast<uint32_t>(std::max<uint64_t>(2ULL, mask_cap / kMaskSliceBytes));
        // Remaining budget goes to source color arenas (4 arenas: 4, 16, 32, rest slices)
        const uint64_t src_cap = (budget_bytes_ > memo_cap + mask_cap + (32ULL << 20))
            ? (budget_bytes_ - memo_cap - mask_cap) : (64ULL << 20);
        src_max_slices_total_ = static_cast<uint32_t>(std::max<uint64_t>(4ULL, src_cap / kColorSliceBytes));
    }

    void begin_frame(const SurfaceTable* surfaces, const TileDataSource* src, uint64_t frame_no) noexcept {
        cur_surfaces_ = surfaces;
        cur_src_      = src;
        cur_frame_    = frame_no;
    }

    void set_frame_grid(int32_t tiles_x, int32_t tiles_y, Lod lod) {
        if (frame_tx_ != tiles_x || frame_ty_ != tiles_y || frame_lod_ != lod) {
            frame_tx_  = tiles_x;
            frame_ty_  = tiles_y;
            frame_lod_ = lod;
            frame_keys_.assign(static_cast<size_t>(std::max<int32_t>(0, tiles_x * tiles_y)), ContentKey{});
        }
    }

    void invalidate_frame_keys() noexcept {
        std::fill(frame_keys_.begin(), frame_keys_.end(), ContentKey{});
    }

    void record_frame_tile_key(TileXY tile, ContentKey key) noexcept {
        if (tile.x >= 0 && tile.y >= 0 && tile.x < frame_tx_ && tile.y < frame_ty_) {
            frame_keys_[static_cast<size_t>(tile.y) * static_cast<size_t>(frame_tx_) + static_cast<size_t>(tile.x)] = key;
        }
    }

    bool frame_tile_matches(TileXY tile, Lod lod, ContentKey root_key) const noexcept override {
        if (lod != frame_lod_ || root_key.empty()) return false;
        if (tile.x < 0 || tile.y < 0 || tile.x >= frame_tx_ || tile.y >= frame_ty_) return false;
        return frame_keys_[static_cast<size_t>(tile.y) * static_cast<size_t>(frame_tx_) + static_cast<size_t>(tile.x)] == root_key;
    }

    static uint64_t hash_identity(const TileIdentity& id) noexcept {
        uint64_t h = reinterpret_cast<uintptr_t>(id.te) ^ (id.tb_ptr * 0x9E3779B97F4A7C15ULL);
        h ^= (id.tb_ctrl * 0xBF58476D1CE4E5B9ULL) ^ (id.epoch * 0x94D049BB133111EBULL) ^ id.format_sig;
        h ^= (h >> 33); h *= 0xFF51AFD7ED558CCDULL; h ^= (h >> 33);
        return h ? h : 1ULL;
    }

    // Check if (sid, lod, tile) is resident and valid against live TileIdentity!
    TilePageFacts resolve_color(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept override {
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
        return out;
    }

    TilePageFacts resolve_mask(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept override {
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
        auto it = mask_map_.find(pk);
        if (it != mask_map_.end()) {
            MaskSlot& ms = mask_slots_[it->second];
            if (ms.occupied && ms.id == live_id) {
                ms.last_frame  = cur_frame_;
                out.ref        = ms.is_uniform ? PageRef::solid_mask(ms.uniform_a) : ms.ref;
                out.pixel_hash = ms.id_hash;
                return out;
            }
        }
        out.missing_want = true;
        out.ref          = PageRef::solid_mask(sd->def_fill);
        out.pixel_hash   = 0x4D41534B00000000ULL ^ sd->def_fill;
        return out;
    }

    PageRef find_memo(ContentKey key) const noexcept override {
        if (key.empty()) return PageRef::transparent();
        auto it = memo_map_.find(key);
        if (it == memo_map_.end()) return PageRef::transparent();
        MemoSlot& ms = memo_slots_[it->second];
        if (!ms.occupied || !ms.committed || ms.key != key) return PageRef::transparent();
        ms.last_frame = cur_frame_;
        return ms.ref;
    }

    PageRef reserve_memo(ContentKey key) noexcept override {
        if (key.empty()) return PageRef::transparent();
        if (!ensure_memo_arena()) return PageRef::transparent();
        auto it = memo_map_.find(key);
        if (it != memo_map_.end()) {
            MemoSlot& ms = memo_slots_[it->second];
            ms.last_frame = cur_frame_;
            return ms.ref;
        }
        // Find free or LRU slot (never evict a page used in THIS frame!)
        uint32_t chosen = UINT32_MAX;
        if (memo_free_next_ < memo_slots_.size()) {
            chosen = memo_free_next_++;
        } else {
            const uint32_t n = static_cast<uint32_t>(memo_slots_.size());
            for (uint32_t tries = 0u; tries < n; ++tries) {
                const uint32_t idx = (memo_clock_ + tries) % n;
                if (!memo_slots_[idx].occupied || memo_slots_[idx].last_frame < cur_frame_) {
                    chosen = idx;
                    memo_clock_ = (idx + 1u) % n;
                    break;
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
        ms.occupied   = true;
        ms.committed  = false;
        ms.key        = key;
        ms.last_frame = cur_frame_;
        memo_map_[key] = chosen;
        pending_memo_slots_.push_back(chosen);
        return ms.ref;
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
            } else {
                memo_map_.erase(ms.key);
                ms.occupied   = false;
                ms.committed  = false;
                ms.last_frame = 0ULL;
                if (stats_.memo_pages_resident > 0u) --stats_.memo_pages_resident;
            }
        }
        pending_memo_slots_.clear();
    }

    // Upload one packed 256x256 color tile (or store as zero-VRAM uniform/empty record!)
    bool commit_color_tile(
        const SurfaceDesc& sd, Lod lod, TileXY tile,
        const TileReadMeta& meta, const uint32_t* bgra_256x256
    ) noexcept {
        const PageKey pk{ sd.stable_key, lod.k, 0u, tile.x, tile.y };
        const uint64_t idh = hash_identity(meta.id);

        // Zero-VRAM fast path for uniform or completely empty tiles!
        if (meta.all_empty || meta.uniform) {
            // Release any old VRAM slot held by this key first
            auto it_old = color_map_.find(pk);
            if (it_old != color_map_.end()) {
                color_slots_[it_old->second].occupied = false;
                color_map_.erase(it_old);
                if (stats_.color_pages_resident > 0u) --stats_.color_pages_resident;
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
        } else {
            slot_idx = alloc_color_slot();
            if (slot_idx == UINT32_MAX) return false;
        }

        ColorSlot& cs = color_slots_[slot_idx];
        const uint32_t arena = cs.ref.arena();
        const uint32_t slice = cs.ref.slice();
        const uint32_t sx    = cs.ref.slot_x();
        const uint32_t sy    = cs.ref.slot_y();
        if (arena >= kMaxSrcArenas || !src_tex_[arena] || !ctx_) return false;

        D3D11_BOX box{};
        box.left   = sx * 256u;
        box.top    = sy * 256u;
        box.front  = 0u;
        box.right  = box.left + 256u;
        box.bottom = box.top + 256u;
        box.back   = 1u;
        const UINT subres = D3D11CalcSubresource(0u, slice, 1u);
        ctx_->UpdateSubresource(src_tex_[arena], subres, &box, bgra_256x256, 256u * 4u, 0u);

        if (!cs.occupied) {
            ++stats_.color_pages_resident;
        } else if (cs.key != pk) {
            color_map_.erase(cs.key);
        }
        cs.occupied     = true;
        cs.key          = pk;
        cs.id           = meta.id;
        cs.id_hash      = idh;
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
                if (!mask_slots_[idx].occupied || mask_slots_[idx].last_frame < cur_frame_) {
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
            ctx_->UpdateSubresource(mask_tex_, subres, &box, a8_256x256, 256u, 0u);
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

    PoolStats stats() const noexcept { return stats_; }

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
            if (src_tex_[i]) { src_tex_[i]->Release(); src_tex_[i] = nullptr; }
            src_arena_slices_[i] = 0u;
        }
        if (mask_srv_) { mask_srv_->Release(); mask_srv_ = nullptr; }
        if (mask_tex_) { mask_tex_->Release(); mask_tex_ = nullptr; }
        if (memo_uav_) { memo_uav_->Release(); memo_uav_ = nullptr; }
        if (memo_tex_) { memo_tex_->Release(); memo_tex_ = nullptr; }
        color_slots_.clear();
        color_map_.clear();
        uniform_map_.clear();
        color_free_next_ = 0u;
        color_clock_     = 0u;
        mask_slots_.clear();
        mask_map_.clear();
        mask_free_next_  = 0u;
        mask_clock_      = 0u;
        memo_slots_.clear();
        memo_map_.clear();
        pending_memo_slots_.clear();
        memo_free_next_  = 0u;
        memo_clock_      = 0u;
        frame_keys_.clear();
        frame_tx_ = 0; frame_ty_ = 0;
        stats_ = PoolStats{};
    }

private:
    struct UniformEntry {
        TileIdentity id{};
        uint64_t     id_hash      = 0ULL;
        uint32_t     uniform_bgra = 0u;
        bool         all_empty    = false;
        bool         all_opaque   = false;
    };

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
        const PageKey pk{ sd.stable_key, lod.k, 0u, tile.x, tile.y };
        // Check zero-VRAM uniform cache first
        auto itu = uniform_map_.find(pk);
        if (itu != uniform_map_.end() && itu->second.id == live_id) {
            const auto& ue = itu->second;
            out.ref        = ue.all_empty ? PageRef::transparent() : PageRef::solid();
            out.solid_bgra = ue.uniform_bgra;
            out.is_uniform = true;
            out.is_opaque  = ue.all_opaque;
            out.pixel_hash = ue.id_hash;
            return true;
        }
        // Check VRAM color atlas
        auto it = color_map_.find(pk);
        if (it != color_map_.end()) {
            ColorSlot& cs = color_slots_[it->second];
            if (cs.occupied && cs.id == live_id) {
                cs.last_frame  = cur_frame_;
                out.ref        = cs.ref;
                out.is_opaque  = cs.all_opaque;
                out.pixel_hash = cs.id_hash;
                return true;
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

        ID3D11Texture2D* tex = nullptr;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &tex)) || !tex) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Texture2DArray.MipLevels = 1u;
        sd.Texture2DArray.ArraySize = want_slices;
        ID3D11ShaderResourceView* srv = nullptr;
        if (FAILED(dev_->CreateShaderResourceView(tex, &sd, &srv)) || !srv) {
            tex->Release();
            return false;
        }
        src_tex_[next_arena]          = tex;
        src_srv_[next_arena]          = srv;
        src_arena_slices_[next_arena] = want_slices;
        stats_.vram_bytes_allocated  += static_cast<uint64_t>(want_slices) * kColorSliceBytes;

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
        return true;
    }

    uint32_t alloc_color_slot() noexcept {
        if (color_free_next_ < color_slots_.size()) {
            return color_free_next_++;
        }
        if (grow_src_arena() && color_free_next_ < color_slots_.size()) {
            return color_free_next_++;
        }
        // Budget reached -> Clock-LRU eviction (never evict a page touched in the current frame!)
        const uint32_t n = static_cast<uint32_t>(color_slots_.size());
        if (n == 0u) return UINT32_MAX;
        for (uint32_t tries = 0u; tries < n; ++tries) {
            const uint32_t idx = (color_clock_ + tries) % n;
            if (!color_slots_[idx].occupied || color_slots_[idx].last_frame < cur_frame_) {
                color_clock_ = (idx + 1u) % n;
                if (color_slots_[idx].occupied) {
                    ++stats_.color_pages_evicted;
                }
                return idx;
            }
        }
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
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &mask_tex_)) || !mask_tex_) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8_UINT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Texture2DArray.MipLevels = 1u;
        sd.Texture2DArray.ArraySize = mask_max_slices_;
        if (FAILED(dev_->CreateShaderResourceView(mask_tex_, &sd, &mask_srv_)) || !mask_srv_) {
            mask_tex_->Release(); mask_tex_ = nullptr;
            return false;
        }
        stats_.vram_bytes_allocated += static_cast<uint64_t>(mask_max_slices_) * kMaskSliceBytes;
        mask_slots_.clear();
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
        return true;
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
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &memo_tex_)) || !memo_tex_) return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
        ud.Texture2DArray.ArraySize = memo_max_slices_;
        if (FAILED(dev_->CreateUnorderedAccessView(memo_tex_, &ud, &memo_uav_)) || !memo_uav_) {
            memo_tex_->Release(); memo_tex_ = nullptr;
            return false;
        }
        stats_.vram_bytes_allocated += static_cast<uint64_t>(memo_max_slices_) * kColorSliceBytes;
        memo_slots_.clear();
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
        return true;
    }

    ID3D11Device*        dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    uint64_t             budget_bytes_         = 1024ULL << 20;
    uint32_t             src_max_slices_total_ = 48u;
    uint32_t             memo_max_slices_      = 12u;
    uint32_t             mask_max_slices_      = 4u;

    const SurfaceTable*   cur_surfaces_ = nullptr;
    const TileDataSource* cur_src_      = nullptr;
    uint64_t              cur_frame_    = 1ULL;

    ID3D11Texture2D*          src_tex_[kMaxSrcArenas]{};
    ID3D11ShaderResourceView* src_srv_[kMaxSrcArenas]{};
    uint32_t                  src_arena_slices_[kMaxSrcArenas]{};
    mutable std::vector<ColorSlot>                 color_slots_;
    std::unordered_map<PageKey, uint32_t, PageKeyHash> color_map_;
    std::unordered_map<PageKey, UniformEntry, PageKeyHash> uniform_map_;
    uint32_t                  color_free_next_ = 0u;
    uint32_t                  color_clock_     = 0u;

    ID3D11Texture2D*          mask_tex_ = nullptr;
    ID3D11ShaderResourceView* mask_srv_ = nullptr;
    mutable std::vector<MaskSlot>                  mask_slots_;
    std::unordered_map<PageKey, uint32_t, PageKeyHash> mask_map_;
    uint32_t                  mask_free_next_ = 0u;
    uint32_t                  mask_clock_     = 0u;

    ID3D11Texture2D*           memo_tex_ = nullptr;
    ID3D11UnorderedAccessView* memo_uav_ = nullptr;
    mutable std::vector<MemoSlot>                        memo_slots_;
    std::unordered_map<ContentKey, uint32_t, ContentKeyHash> memo_map_;
    std::vector<uint32_t>                                pending_memo_slots_;
    std::vector<uint32_t>                                written_memo_refs_scratch_;
    uint32_t                   memo_free_next_ = 0u;
    uint32_t                   memo_clock_     = 0u;

    int32_t                 frame_tx_  = 0;
    int32_t                 frame_ty_  = 0;
    Lod                     frame_lod_{ 0u };
    std::vector<ContentKey> frame_keys_;

    PoolStats               stats_{};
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
    int32_t                   w          = 0;
    int32_t                   h          = 0;
    Lod                       lod{ 0u };
    bool                      exact      = true;
    FrameRenderStats          stats{};
};

class GpuPlaybackEngine {
public:
    bool init(ID3D11Device* dev, ID3D11DeviceContext* ctx, uint64_t dev_gen, uint64_t vram_budget_bytes) noexcept {
        if (!dev || !ctx) return false;
        if (ready_ && dev_ == dev && dev_gen_ == dev_gen) return true;
        release_all();
        dev_     = dev;
        ctx_     = ctx;
        dev_gen_ = dev_gen;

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
        if (FAILED(dev_->CreateBuffer(&cbd, nullptr, &frame_cb_)) || !frame_cb_) {
            release_all();
            return false;
        }
        pool_.bind_device(dev_, ctx_, vram_budget_bytes);
        ready_ = true;
        return true;
    }

    bool     is_ready()   const noexcept { return ready_; }
    uint64_t device_gen() const noexcept { return dev_gen_; }
    PoolStats pool_stats() const noexcept { return pool_.stats(); }
    PagePool& debug_pool() noexcept { return pool_; }
    const FramePlan& debug_plan() const noexcept { return plan_; }

    void invalidate_frame_cache() noexcept {
        pool_.invalidate_frame_keys();
    }

    template <typename ParallelForFn>
    FrameResult render(
        const FrameScene&     scene,
        const SurfaceTable&   surfaces,
        const ViewWindow&     win,
        TileDataSource&       src,
        uint32_t              upload_deadline_ms,
        const CompileOptions& opt,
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
        if (!ensure_frame_texture(win.canvas_w_lod, win.canvas_h_lod)) return res;

        ++frame_no_;
        const int32_t ftx = (win.canvas_w_lod + kTileSize - 1) / kTileSize;
        const int32_t fty = (win.canvas_h_lod + kTileSize - 1) / kTileSize;
        pool_.set_frame_grid(ftx, fty, win.lod);
        pool_.begin_frame(&surfaces, &src, frame_no_);

        // 1. Initial pure compile -> discovers missing visible tiles (wants)
        compile_frame(scene, surfaces, win, pool_, history_, opt, plan_);
        const int64_t t_after_plan1 = now_qpc();

        // 2. Parallel fork-join streaming of missing visible tiles up to upload_deadline_ms!
        uint32_t uploaded_cnt = 0u;
        uint32_t deferred_cnt = 0u;
        if (!plan_.wants.empty()) {
            stream_wants_parallel(
                plan_.wants, surfaces, src, upload_deadline_ms,
                parallel_for_fn, uploaded_cnt, deferred_cnt
            );
            // Re-compile with freshly uploaded tiles (and newly learned opaque/uniform bits!)
            // Roll back any uncommitted Pass-1 memo reservations first so Pass 2 never sees ghost pages!
            if (uploaded_cnt > 0u) {
                pool_.rollback_pending_memos();
                compile_frame(scene, surfaces, win, pool_, history_, opt, plan_);
            }
        }
        const int64_t t_after_upload = now_qpc();

        // 3 & 4. Dispatch Pass A (affine resamples) + Pass B (per-tile VM).
        // Fast path: whole viewport fits in memo pool -> ONE single Pass A + ONE single Pass B!
        // Fallback path: extreme multi-keyframe frame (>memo_slots_ resamples, e.g. 16..500 full-screen
        // affine layers) -> automatically sub-batch by tile row (or single tile) so memo slots recycle
        // between finished strips and ZERO layers are ever dropped!
        uint32_t tot_disp = 0u, tot_skip = 0u, tot_resamp = 0u, tot_ops = 0u;
        uint32_t tot_pre_hits = 0u, tot_fld_hits = 0u, tot_occ = 0u;
        bool all_exact = true;

        auto execute_current_plan = [&](bool& out_ok) noexcept {
            out_ok = false;
            if (!plan_.resamples.empty()) {
                if (!dispatch_resamples(plan_.resamples, surfaces)) {
                    pool_.rollback_pending_memos();
                    return;
                }
            }
            if (!plan_.programs.empty()) {
                if (!dispatch_tile_vm(plan_, win, opt.premul_output)) {
                    pool_.rollback_pending_memos();
                    return;
                }
                for (const auto& prog : plan_.programs) {
                    if (prog.exact) {
                        pool_.record_frame_tile_key(prog.tile, prog.root_key);
                    }
                }
            }
            pool_.commit_dispatched_memos(plan_);
            tot_disp     += static_cast<uint32_t>(plan_.programs.size());
            tot_skip     += plan_.tiles_skipped_root_hit;
            tot_resamp   += static_cast<uint32_t>(plan_.resamples.size());
            tot_ops      += static_cast<uint32_t>(plan_.ops.size());
            tot_pre_hits += plan_.tiles_prefix_memo_hit;
            tot_fld_hits += plan_.tiles_folder_memo_hit;
            tot_occ      += plan_.tiles_occluded_ops;
            if (!plan_.all_exact) all_exact = false;
            out_ok = true;
        };

        if (!plan_.memo_exhausted) {
            bool ok = false;
            execute_current_plan(ok);
            if (!ok) return res;
        } else {
            pool_.rollback_pending_memos();
            for (int32_t ty = win.t0.y; ty < win.t1.y; ++ty) {
                ViewWindow row_win = win;
                row_win.t0.y = static_cast<int16_t>(ty);
                row_win.t1.y = static_cast<int16_t>(ty + 1);
                ++frame_no_;
                pool_.begin_frame(&surfaces, &src, frame_no_);
                compile_frame(scene, surfaces, row_win, pool_, history_, opt, plan_);
                if (!plan_.memo_exhausted) {
                    bool ok = false;
                    execute_current_plan(ok);
                    if (!ok) return res;
                } else {
                    pool_.rollback_pending_memos();
                    for (int32_t tx = win.t0.x; tx < win.t1.x; ++tx) {
                        ViewWindow tile_win = row_win;
                        tile_win.t0.x = static_cast<int16_t>(tx);
                        tile_win.t1.x = static_cast<int16_t>(tx + 1);
                        ++frame_no_;
                        pool_.begin_frame(&surfaces, &src, frame_no_);
                        compile_frame(scene, surfaces, tile_win, pool_, history_, opt, plan_);
                        if (plan_.memo_exhausted) {
                            pool_.rollback_pending_memos();
                            return res;
                        }
                        bool ok = false;
                        execute_current_plan(ok);
                        if (!ok) return res;
                    }
                }
            }
        }
        if (tot_disp > 0u && generate_mips && frame_srv_) {
            ctx_->GenerateMips(frame_srv_);
        }
        const int64_t t_after_disp = now_qpc();

        res.ok                   = true;
        res.canvas_srv           = frame_srv_;
        res.w                    = frame_w_;
        res.h                    = frame_h_;
        res.lod                  = win.lod;
        res.exact                = all_exact;
        res.stats.plan_us        = to_us(t_after_plan1 - t0);
        res.stats.upload_us      = to_us(t_after_upload - t_after_plan1);
        res.stats.dispatch_us    = to_us(t_after_disp - t_after_upload);
        res.stats.tiles_dispatched = tot_disp;
        res.stats.tiles_skipped    = tot_skip;
        res.stats.tiles_uploaded   = uploaded_cnt;
        res.stats.tiles_deferred   = deferred_cnt;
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
    bool readback_frame_bgra(std::vector<uint32_t>& out_bgra, int32_t& out_w, int32_t& out_h) noexcept {
        if (!dev_ || !ctx_ || !frame_tex_ || frame_w_ <= 0 || frame_h_ <= 0) return false;
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width          = static_cast<UINT>(frame_w_);
        sd.Height         = static_cast<UINT>(frame_h_);
        sd.MipLevels      = 1u;
        sd.ArraySize      = 1u;
        sd.Format         = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1u;
        sd.Usage          = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* stage = nullptr;
        if (FAILED(dev_->CreateTexture2D(&sd, nullptr, &stage)) || !stage) return false;

        D3D11_BOX box{ 0u, 0u, 0u, static_cast<UINT>(frame_w_), static_cast<UINT>(frame_h_), 1u };
        ctx_->CopySubresourceRegion(stage, 0u, 0u, 0u, 0u, frame_tex_, 0u, &box);

        D3D11_MAPPED_SUBRESOURCE m{};
        bool ok = false;
        if (SUCCEEDED(ctx_->Map(stage, 0u, D3D11_MAP_READ, 0u, &m)) && m.pData) {
            out_w = frame_w_;
            out_h = frame_h_;
            out_bgra.resize(static_cast<size_t>(frame_w_) * static_cast<size_t>(frame_h_));
            for (int32_t y = 0; y < frame_h_; ++y) {
                const auto* srow = reinterpret_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
                uint32_t*   drow = out_bgra.data() + static_cast<size_t>(y) * static_cast<size_t>(frame_w_);
                for (int32_t x = 0; x < frame_w_; ++x) {
                    const uint32_t r = srow[x * 4 + 0];
                    const uint32_t g = srow[x * 4 + 1];
                    const uint32_t b = srow[x * 4 + 2];
                    const uint32_t a = srow[x * 4 + 3];
                    drow[x] = b | (g << 8) | (r << 16) | (a << 24);
                }
            }
            ctx_->Unmap(stage, 0u);
            ok = true;
        }
        stage->Release();
        return ok;
    }

    void release_all() noexcept {
        pool_.release_all();
        history_ = MemoHistory{};
        if (cs_tile_vm_)  { cs_tile_vm_->Release();  cs_tile_vm_  = nullptr; }
        if (cs_resample_) { cs_resample_->Release(); cs_resample_ = nullptr; }
        if (frame_cb_)    { frame_cb_->Release();    frame_cb_    = nullptr; }
        release_dyn_buf(hdr_buf_, hdr_srv_, hdr_cap_);
        release_dyn_buf(ops_buf_, ops_srv_, ops_cap_);
        release_dyn_buf(rjobs_buf_, rjobs_srv_, rjobs_cap_);
        release_dyn_buf(pt_buf_, pt_srv_, pt_cap_);
        release_frame_texture();
        plan_ = FramePlan{};
        hdrs_cpu_.clear();           hdrs_cpu_.shrink_to_fit();
        rjobs_cpu_.clear();          rjobs_cpu_.shrink_to_fit();
        pt_cpu_.clear();             pt_cpu_.shrink_to_fit();
        pack_color_scratch_.clear(); pack_color_scratch_.shrink_to_fit();
        pack_mask_scratch_.clear();  pack_mask_scratch_.shrink_to_fit();
        dev_     = nullptr;
        ctx_     = nullptr;
        dev_gen_ = 0ULL;
        ready_   = false;
    }

private:
    static void release_dyn_buf(ID3D11Buffer*& buf, ID3D11ShaderResourceView*& srv, uint32_t& cap) noexcept {
        if (srv) { srv->Release(); srv = nullptr; }
        if (buf) { buf->Release(); buf = nullptr; }
        cap = 0u;
    }

    bool ensure_dyn_sbuf(
        ID3D11Buffer*& buf, ID3D11ShaderResourceView*& srv, uint32_t& cap,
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
            if (FAILED(dev_->CreateBuffer(&bd, nullptr, &buf)) || !buf) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format               = DXGI_FORMAT_UNKNOWN;
            sd.ViewDimension        = D3D11_SRV_DIMENSION_BUFFER;
            sd.Buffer.FirstElement  = 0u;
            sd.Buffer.NumElements   = new_cap;
            if (FAILED(dev_->CreateShaderResourceView(buf, &sd, &srv)) || !srv) {
                buf->Release(); buf = nullptr;
                return false;
            }
            cap = new_cap;
        }
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx_->Map(buf, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &m)) || !m.pData) return false;
        std::memcpy(m.pData, data, static_cast<size_t>(need_count) * elem_size);
        ctx_->Unmap(buf, 0u);
        return true;
    }

    void release_frame_texture() noexcept {
        if (frame_uav_) { frame_uav_->Release(); frame_uav_ = nullptr; }
        if (frame_srv_) { frame_srv_->Release(); frame_srv_ = nullptr; }
        if (frame_tex_) { frame_tex_->Release(); frame_tex_ = nullptr; }
        frame_w_ = 0; frame_h_ = 0;
    }

    bool ensure_frame_texture(int32_t w, int32_t h) noexcept {
        if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
        if (frame_tex_ && frame_srv_ && frame_uav_ && frame_w_ == w && frame_h_ == h) return true;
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
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &frame_tex_)) || !frame_tex_) return false;

        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format                    = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension             = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0u;
        sd.Texture2D.MipLevels       = static_cast<UINT>(-1);
        if (FAILED(dev_->CreateShaderResourceView(frame_tex_, &sd, &frame_srv_)) || !frame_srv_) {
            release_frame_texture();
            return false;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format             = DXGI_FORMAT_R8G8B8A8_UNORM;
        ud.ViewDimension      = D3D11_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D.MipSlice = 0u;
        if (FAILED(dev_->CreateUnorderedAccessView(frame_tex_, &ud, &frame_uav_)) || !frame_uav_) {
            release_frame_texture();
            return false;
        }
        frame_w_ = w;
        frame_h_ = h;
        pool_.invalidate_frame_keys();
        return true;
    }

    template <typename ParallelForFn>
    void stream_wants_parallel(
        const std::vector<StreamWant>& wants,
        const SurfaceTable&            surfaces,
        TileDataSource&                src,
        uint32_t                       deadline_ms,
        ParallelForFn&&                parallel_for_fn,
        uint32_t&                      out_uploaded,
        uint32_t&                      out_deferred
    ) noexcept {
        out_uploaded = 0u;
        out_deferred = 0u;
        const uint64_t t_start_ms = GetTickCount64();

        // Process in fork-join batches of 32 tiles so we check deadline tightly between batches!
        static constexpr size_t kBatch = 32u;
        if (pack_color_scratch_.size() < kBatch * 65536u) {
            pack_color_scratch_.resize(kBatch * 65536u);
        }
        if (pack_mask_scratch_.size() < kBatch * 65536u) {
            pack_mask_scratch_.resize(kBatch * 65536u);
        }

        struct BatchRes {
            bool         ok      = false;
            bool         is_mask = false;
            TileReadMeta cmeta{};
            MaskReadMeta mmeta{};
        };
        std::array<BatchRes, kBatch> bres{};

        size_t pos = 0u;
        while (pos < wants.size()) {
            if (deadline_ms > 0u && pos > 0u && (GetTickCount64() - t_start_ms) >= deadline_ms) {
                out_deferred = static_cast<uint32_t>(wants.size() - pos);
                break;
            }
            const size_t n = std::min<size_t>(kBatch, wants.size() - pos);

            // Parallel pack + box-downsample on worker threads (zero D3D calls!)
            parallel_for_fn(n, [&](size_t bi) {
                bres[bi] = BatchRes{};
                const StreamWant& w = wants[pos + bi];
                const SurfaceDesc* sd = surfaces.get(w.sid);
                if (!sd) return;
                bres[bi].is_mask = sd->is_mask;
                if (sd->is_mask) {
                    uint8_t* dst = pack_mask_scratch_.data() + bi * 65536u;
                    bres[bi].ok = src.read_mask_tile(*sd, w.lod, w.tile, dst, 256u, bres[bi].mmeta);
                } else {
                    uint32_t* dst = pack_color_scratch_.data() + bi * 65536u;
                    bres[bi].ok = src.read_color_tile(*sd, w.lod, w.tile, dst, 256u, bres[bi].cmeta);
                }
            });

            // UI thread commits packed tiles into VRAM arenas via UpdateSubresource
            for (size_t bi = 0u; bi < n; ++bi) {
                if (!bres[bi].ok) continue;
                const StreamWant& w = wants[pos + bi];
                const SurfaceDesc* sd = surfaces.get(w.sid);
                if (!sd) continue;
                bool ok = false;
                if (bres[bi].is_mask) {
                    ok = pool_.commit_mask_tile(*sd, w.lod, w.tile, bres[bi].mmeta, pack_mask_scratch_.data() + bi * 65536u);
                } else {
                    ok = pool_.commit_color_tile(*sd, w.lod, w.tile, bres[bi].cmeta, pack_color_scratch_.data() + bi * 65536u);
                }
                if (ok) ++out_uploaded;
            }
            pos += n;
        }
    }

    bool dispatch_resamples(const std::vector<PlannedResample>& jobs, const SurfaceTable& surfaces) noexcept {
        if (jobs.empty()) return true;
        ID3D11UnorderedAccessView* memo_uav = pool_.memo_uav();
        if (!memo_uav) return false;

        rjobs_cpu_.clear();
        pt_cpu_.clear();
        rjobs_cpu_.reserve(jobs.size());

        for (const auto& pr : jobs) {
            const SurfaceDesc* sd = surfaces.get(pr.src_sid);
            if (!sd) continue;
            const uint32_t pt_base = static_cast<uint32_t>(pt_cpu_.size());
            const int32_t  total_t = pr.src_tiles_x * pr.src_tiles_y;
            pt_cpu_.resize(pt_cpu_.size() + static_cast<size_t>(total_t), 0u);
            uint32_t solid_bgra = 0u;
            for (int32_t ty = pr.src_ty0; ty <= pr.src_ty1; ++ty) {
                for (int32_t tx = pr.src_tx0; tx <= pr.src_tx1; ++tx) {
                    if (tx < 0 || ty < 0 || tx >= pr.src_tiles_x || ty >= pr.src_tiles_y) continue;
                    TilePageFacts f = pool_.resolve_color(pr.src_sid, pr.src_lod, TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) });
                    // Only exact-LOD resident pages go into the bicubic page table (shift==0)
                    if (f.shift == 0u) {
                        pt_cpu_[pt_base + static_cast<size_t>(ty * pr.src_tiles_x + tx)] = f.ref.bits;
                        if (f.ref.kind() == PageKind::Solid) solid_bgra = f.solid_bgra;
                    }
                }
            }

            ResampleJobGpu jg{};
            jg.dst_page_ref    = pr.dst_memo.bits;
            jg.page_table_base = pt_base;
            jg.src_w           = pr.src_w;
            jg.src_h           = pr.src_h;
            jg.src_tiles_x     = pr.src_tiles_x;
            jg.src_tiles_y     = pr.src_tiles_y;
            jg.src_solid_bgra  = solid_bgra;
            jg.flags           = pr.use_nearest ? 1u : 0u;
            jg.inv_m0          = static_cast<float>(pr.inv_local.a);
            jg.inv_m1          = static_cast<float>(pr.inv_local.b);
            jg.inv_m2          = static_cast<float>(pr.inv_local.tx);
            jg.inv_m3          = static_cast<float>(pr.inv_local.c);
            jg.inv_m4          = static_cast<float>(pr.inv_local.d);
            jg.inv_m5          = static_cast<float>(pr.inv_local.ty);
            rjobs_cpu_.push_back(jg);
        }
        if (rjobs_cpu_.empty()) return true;
        if (pt_cpu_.empty()) pt_cpu_.push_back(0u);

        if (!ensure_dyn_sbuf(rjobs_buf_, rjobs_srv_, rjobs_cap_, sizeof(ResampleJobGpu), static_cast<uint32_t>(rjobs_cpu_.size()), rjobs_cpu_.data())) return false;
        if (!ensure_dyn_sbuf(pt_buf_, pt_srv_, pt_cap_, sizeof(uint32_t), static_cast<uint32_t>(pt_cpu_.size()), pt_cpu_.data())) return false;

        ID3D11ShaderResourceView* srvs[6] = {
            rjobs_srv_, pt_srv_,
            pool_.src_srv(0u), pool_.src_srv(1u), pool_.src_srv(2u), pool_.src_srv(3u)
        };
        ctx_->CSSetShader(cs_resample_, nullptr, 0u);
        ctx_->CSSetShaderResources(0u, 6u, srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &memo_uav, nullptr);
        ctx_->Dispatch(16u, 16u, static_cast<UINT>(rjobs_cpu_.size()));

        // Unbind cleanly before Tile VM pass
        ID3D11ShaderResourceView* null_srvs[6]{};
        ID3D11UnorderedAccessView* null_uav = nullptr;
        ctx_->CSSetShaderResources(0u, 6u, null_srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 1u, &null_uav, nullptr);
        return true;
    }

    bool dispatch_tile_vm(const FramePlan& plan, const ViewWindow& win, bool premul_output) noexcept {
        if (plan.programs.empty() || plan.ops.empty()) return true;
        ID3D11UnorderedAccessView* memo_uav = pool_.memo_uav();
        if (!memo_uav || !frame_uav_) return false;

        hdrs_cpu_.clear();
        hdrs_cpu_.reserve(plan.programs.size());
        for (const auto& p : plan.programs) {
            TileHdr h{};
            h.op_begin = p.op_begin;
            h.op_count = p.op_count;
            h.dst_xy   = (static_cast<uint32_t>(p.tile.x * kTileSize) & 0xFFFFu)
                       | ((static_cast<uint32_t>(p.tile.y * kTileSize) & 0xFFFFu) << 16);
            h.flags    = premul_output ? 1u : 0u;
            hdrs_cpu_.push_back(h);
        }

        if (!ensure_dyn_sbuf(hdr_buf_, hdr_srv_, hdr_cap_, sizeof(TileHdr), static_cast<uint32_t>(hdrs_cpu_.size()), hdrs_cpu_.data())) return false;
        if (!ensure_dyn_sbuf(ops_buf_, ops_srv_, ops_cap_, sizeof(TileOp), static_cast<uint32_t>(plan.ops.size()), plan.ops.data())) return false;

        // Update FrameCB
        D3D11_MAPPED_SUBRESOURCE cb_m{};
        if (SUCCEEDED(ctx_->Map(frame_cb_, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &cb_m)) && cb_m.pData) {
            uint32_t cbd[4] = { static_cast<uint32_t>(win.canvas_w_lod), static_cast<uint32_t>(win.canvas_h_lod), 0u, 0u };
            std::memcpy(cb_m.pData, cbd, sizeof(cbd));
            ctx_->Unmap(frame_cb_, 0u);
        }

        ID3D11ShaderResourceView* srvs[7] = {
            hdr_srv_, ops_srv_,
            pool_.src_srv(0u), pool_.src_srv(1u), pool_.src_srv(2u), pool_.src_srv(3u),
            pool_.mask_srv()
        };
        ID3D11UnorderedAccessView* uavs[2] = { memo_uav, frame_uav_ };

        ctx_->CSSetShader(cs_tile_vm_, nullptr, 0u);
        ctx_->CSSetConstantBuffers(0u, 1u, &frame_cb_);
        ctx_->CSSetShaderResources(0u, 7u, srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
        ctx_->Dispatch(16u, 16u, static_cast<UINT>(hdrs_cpu_.size()));

        // CRITICAL: Unbind ALL SRVs & UAVs immediately so D3D11FlipPresenter never hits SRV/UAV hazard!
        ID3D11ShaderResourceView* null_srvs[7]{};
        ID3D11UnorderedAccessView* null_uavs[2]{};
        ctx_->CSSetShaderResources(0u, 7u, null_srvs);
        ctx_->CSSetUnorderedAccessViews(0u, 2u, null_uavs, nullptr);
        ctx_->CSSetShader(nullptr, nullptr, 0u);
        return true;
    }

    ID3D11Device*        dev_     = nullptr;
    ID3D11DeviceContext* ctx_     = nullptr;
    uint64_t             dev_gen_ = 0ULL;
    bool                 ready_   = false;
    uint64_t             frame_no_ = 0ULL;

    ID3D11ComputeShader* cs_tile_vm_  = nullptr;
    ID3D11ComputeShader* cs_resample_ = nullptr;
    ID3D11Buffer*        frame_cb_    = nullptr;

    ID3D11Buffer*             hdr_buf_   = nullptr;
    ID3D11ShaderResourceView* hdr_srv_   = nullptr;
    uint32_t                  hdr_cap_   = 0u;

    ID3D11Buffer*             ops_buf_   = nullptr;
    ID3D11ShaderResourceView* ops_srv_   = nullptr;
    uint32_t                  ops_cap_   = 0u;

    ID3D11Buffer*             rjobs_buf_ = nullptr;
    ID3D11ShaderResourceView* rjobs_srv_ = nullptr;
    uint32_t                  rjobs_cap_ = 0u;

    ID3D11Buffer*             pt_buf_    = nullptr;
    ID3D11ShaderResourceView* pt_srv_    = nullptr;
    uint32_t                  pt_cap_    = 0u;

    ID3D11Texture2D*           frame_tex_ = nullptr;
    ID3D11ShaderResourceView*  frame_srv_ = nullptr;
    ID3D11UnorderedAccessView* frame_uav_ = nullptr;
    int32_t                    frame_w_   = 0;
    int32_t                    frame_h_   = 0;

    PagePool    pool_;
    MemoHistory history_;
    FramePlan   plan_;

    std::vector<TileHdr>        hdrs_cpu_;
    std::vector<ResampleJobGpu> rjobs_cpu_;
    std::vector<uint32_t>       pt_cpu_;
    std::vector<uint32_t>       pack_color_scratch_;
    std::vector<uint8_t>        pack_mask_scratch_;
};

} // namespace csp_turbo::gp
