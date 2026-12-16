#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"
#include "turbo_renderer.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// Shared helper: Exact bit-exact AVX2 conversion of GDI 32bpp BGRA DIB pixels
// (white background 0xFF, black text 0x00) into CSP's inverted alpha byte:
//   alpha = ~(uint8_t)((0x1D2F * B + 0x9646 * G + 0x4C8B * R) >> 16)
// Matches CLIPStudioPaint.exe 0x141B6A0A0..0x141B6A0D9 bit-for-bit!
// ============================================================================
inline void rgb32_to_inv_alpha_row_scalar(const uint8_t* src_bgra, uint8_t* dst, int32_t width, int32_t dst_bpp) {
    for (int32_t x = 0; x < width; ++x) {
        const uint32_t b = src_bgra[x * 4 + 0];
        const uint32_t g = src_bgra[x * 4 + 1];
        const uint32_t r = src_bgra[x * 4 + 2];
        const uint32_t lum = (b * 0x1D2Fu + g * 0x9646u + r * 0x4C8Bu) >> 16;
        dst[x * dst_bpp] = static_cast<uint8_t>(~lum);
    }
}

inline void rgb32_to_inv_alpha_row_avx2(const uint8_t* src_bgra, uint8_t* dst, int32_t width, int32_t dst_bpp) {
    int32_t x = 0;
    if (dst_bpp == 1 && width >= 8) {
        const __m256i mask_ff = _mm256_set1_epi32(0xFF);
        const __m256i wb      = _mm256_set1_epi32(0x1D2F);
        const __m256i wg      = _mm256_set1_epi32(0x9646);
        const __m256i wr      = _mm256_set1_epi32(0x4C8B);
        const __m256i ones    = _mm256_set1_epi32(0xFF);
        const __m128i pack4   = _mm_setr_epi8(0, 4, 8, 12, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1);

        for (; x + 8 <= width; x += 8) {
            const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src_bgra + x * 4));
            const __m256i b  = _mm256_and_si256(px, mask_ff);
            const __m256i g  = _mm256_and_si256(_mm256_srli_epi32(px, 8), mask_ff);
            const __m256i r  = _mm256_and_si256(_mm256_srli_epi32(px, 16), mask_ff);

            __m256i lum = _mm256_mullo_epi32(b, wb);
            lum = _mm256_add_epi32(lum, _mm256_mullo_epi32(g, wg));
            lum = _mm256_add_epi32(lum, _mm256_mullo_epi32(r, wr));
            const __m256i inv = _mm256_xor_si256(_mm256_srli_epi32(lum, 16), ones);

            const __m128i lo = _mm_shuffle_epi8(_mm256_castsi256_si128(inv), pack4);
            const __m128i hi = _mm_shuffle_epi8(_mm256_extracti128_si256(inv, 1), pack4);
            const uint32_t v0 = static_cast<uint32_t>(_mm_cvtsi128_si32(lo));
            const uint32_t v1 = static_cast<uint32_t>(_mm_cvtsi128_si32(hi));
            std::memcpy(dst + x,     &v0, 4);
            std::memcpy(dst + x + 4, &v1, 4);
        }
    }
    if (x < width) {
        rgb32_to_inv_alpha_row_scalar(src_bgra + x * 4, dst + x * dst_bpp, width - x, dst_bpp);
    }
}

// ============================================================================
// ENGINE 9: RTDynamicCast Vtable Cache for 0x1411444E0
// Eliminates ~20% of timeline-scrub UI CPU spent doing 6-8 atomic shared_ptr
// refcounts + VCRUNTIME140!__RTDynamicCast per item on every frame change!
// ============================================================================
struct BoostSharedPtr {
    void*    ptr;
    uint8_t* ctrl;
};

struct StdVecSharedPtr {
    BoostSharedPtr* begin;
    BoostSharedPtr* end;
    BoostSharedPtr* cap;
};

using RTDynamicCastFn   = void*(__cdecl*)(void* inptr, long vfdelta, void* src_type, void* dst_type, int is_ref);
using GetItemIdFn       = int32_t(__fastcall*)(void* derived_obj);
using NotifyItemMatchFn = void(__fastcall*)(BoostSharedPtr* sp_by_val_ptr);
using NotifyLoopFn      = void(__fastcall*)(void* self, int32_t target_id);

// Thread-local O(1) ID index for RTDynamicCastVtableCache (v3.4.0 Engine 9v2)
// Eliminates 132.7M+ linear scans during Copy/Paste/Undo (3.6M calls on the same outer_vec!)
// Trivially default-constructible PODs zeroed via memset in DynCastIdIndex/DynCastMultiCache ctors
// so MSVC does not emit 458K AST initializer nodes on every compile!
struct DynCastIdBucket {
    uint32_t gen;
    int32_t  id;
    uint8_t  count; // 0 = empty, 1..4 = inline matches, 0xFF = overflow (>4 matches -> linear scan)
    uint8_t  pad[3];
    uint16_t gi[4];
    uint16_t ii[4];
    void*    ptr[4];
};

struct DynCastGroupSig {
    void*           group_ptr;
    BoostSharedPtr* begin;
    BoostSharedPtr* end;
};

struct DynCastIdIndex {
    static constexpr size_t   kCap        = 4096; // power of 2 (handles up to 2048 indexed items @ <=50% load)
    static constexpr size_t   kMaxGroups  = 128;
    static constexpr uint32_t kMaxIndexed = 2048;

    void*            self;
    StdVecSharedPtr* outer_vec;
    ptrdiff_t        outer_count;
    uint32_t         cur_gen;
    uint32_t         total_items;
    uint64_t         last_use;
    DynCastGroupSig  groups[kMaxGroups];
    bool             valid;
    bool             too_large; // Memoize >kMaxIndexed snapshot so we never re-scan 2048 items to fail again!
    DynCastIdBucket  buckets[kCap];

    DynCastIdIndex() noexcept {
        std::memset(this, 0, sizeof(*this));
        cur_gen = 1;
    }

    static inline size_t hash_id(int32_t id) noexcept {
        uint64_t h = static_cast<uint64_t>(static_cast<uint32_t>(id)) * 11400714819323198485ULL;
        return static_cast<size_t>(h >> (64 - 12));
    }

    inline void clear_fast() noexcept {
        if (++cur_gen == 0) {
            cur_gen = 1;
            std::memset(buckets, 0, sizeof(buckets));
        }
    }

    bool matches_snapshot(void* s, StdVecSharedPtr* ov, ptrdiff_t oc) const noexcept {
        if ((!valid && !too_large) || self != s || outer_vec != ov || outer_count != oc) return false;
        if (oc < 0 || static_cast<size_t>(oc) > kMaxGroups) return false;
        for (ptrdiff_t gi = 0; gi < oc; ++gi) {
            void* gp = ov->begin[gi].ptr;
            if (gp != groups[gi].group_ptr) return false;
            if (gp) {
                const auto* iv = reinterpret_cast<const StdVecSharedPtr*>(gp);
                if (iv->begin != groups[gi].begin || iv->end != groups[gi].end) return false;
            }
        }
        return true;
    }

    bool insert(int32_t id, uint16_t gi, uint16_t ii, void* ptr) noexcept {
        if (id == 0) return true;
        const size_t h0 = hash_id(id);
        for (size_t p = 0; p < 32; ++p) {
            DynCastIdBucket& b = buckets[(h0 + p) & (kCap - 1u)];
            if (b.gen != cur_gen) {
                b.gen   = cur_gen;
                b.id    = id;
                b.count = 1;
                b.gi[0] = gi;
                b.ii[0] = ii;
                b.ptr[0] = ptr;
                return true;
            }
            if (b.id == id) {
                if (b.count == 0xFF) return true;
                if (b.count < 4) {
                    const uint8_t idx = b.count++;
                    b.gi[idx] = gi;
                    b.ii[idx] = ii;
                    b.ptr[idx] = ptr;
                } else {
                    b.count = 0xFF;
                }
                return true;
            }
        }
        return false; // table too crowded -> disable index
    }

    const DynCastIdBucket* find(int32_t id) const noexcept {
        const size_t h0 = hash_id(id);
        for (size_t p = 0; p < 32; ++p) {
            const DynCastIdBucket& b = buckets[(h0 + p) & (kCap - 1u)];
            if (b.gen != cur_gen) return nullptr;
            if (b.id == id) return &b;
        }
        return nullptr;
    }
};

struct DynCastMultiCache {
    static constexpr size_t kSlots = 16; // v3.7.29: covers all CSP UI panels (Canvas/Layer/Timeline/Nav/ToolProp/SubTool/CmdBar) with 0 LRU thrash!
    DynCastIdIndex slots[kSlots];
    uint64_t       clock = 0;

    DynCastIdIndex& acquire(void* self) noexcept {
        const uint64_t tick = ++clock;
        size_t lru = 0;
        uint64_t best_age = UINT64_MAX;
        for (size_t i = 0; i < kSlots; ++i) {
            if (slots[i].self == self) {
                slots[i].last_use = tick;
                return slots[i];
            }
            if (slots[i].last_use < best_age) {
                best_age = slots[i].last_use;
                lru = i;
            }
        }
        slots[lru].last_use = tick;
        return slots[lru];
    }
};

class RTDynamicCastVtableCache {
public:
    void init(uint8_t* /*exe_base*/) {
        fn_dyn_cast_   = g_sym_table.helper_fn<RTDynamicCastFn>("CRT::RTDynamicCast");
        fn_get_id_     = g_sym_table.helper_fn<GetItemIdFn>("NotifyItem::GetId");
        fn_notify_one_ = g_sym_table.helper_fn<NotifyItemMatchFn>("NotifyItem::NotifyOne");
        src_rtti_      = g_sym_table.global_ptr<void>("RTTI::NotifySrcType");
        dst_rtti_      = g_sym_table.global_ptr<void>("RTTI::NotifyDstType");
    }

    static inline void sp_addref(uint8_t* ctrl) {
        if (ctrl) _InterlockedIncrement(reinterpret_cast<volatile long*>(ctrl + 8));
    }

    static inline void sp_release(uint8_t* ctrl) {
        if (!ctrl) return;
        if (_InterlockedDecrement(reinterpret_cast<volatile long*>(ctrl + 8)) == 0) {
            using VFn = void(__fastcall*)(void*);
            void** vt = *reinterpret_cast<void***>(ctrl);
            reinterpret_cast<VFn>(vt[1])(ctrl); // dispose
            if (_InterlockedDecrement(reinterpret_cast<volatile long*>(ctrl + 12)) == 0) {
                reinterpret_cast<VFn>(vt[2])(ctrl); // destroy
            }
        }
    }

    // Inline fast path for 0x141E27B60 -> 0x141B40E70 (avoids call + refcount on 99.9% of items!)
    inline int32_t fast_get_id(void* derived) const noexcept {
        const auto* p = reinterpret_cast<const uint8_t*>(derived) + 0x2A0;
        if (*reinterpret_cast<void* const*>(p + 0x08) == nullptr ||
            *reinterpret_cast<const int32_t*>(p + 0x18) == 0) {
            return *reinterpret_cast<const int32_t*>(p + 0x1C);
        }
        return fn_get_id_(derived);
    }

    // Fast path for 0x1411444E0(self, target_id). Returns false if fallback needed.
    bool run_fast(void* self, int32_t target_id, TurboStats& stats, bool track) {
        if (!self || target_id == 0 || !fn_dyn_cast_ || !fn_get_id_ || !fn_notify_one_ || !src_rtti_ || !dst_rtti_) return false; // let original handle edge cases / uninit

        auto* outer_vec = *reinterpret_cast<StdVecSharedPtr**>(reinterpret_cast<uint8_t*>(self) + 0x250);
        if (!outer_vec || !outer_vec->begin || outer_vec->end <= outer_vec->begin) return true;

        const ptrdiff_t outer_count = outer_vec->end - outer_vec->begin;

        // v3.5.52 Engine 9v3: 4-slot LRU O(1) hash index + incremental append + too_large memoization!
        // Eliminates A/B panel thrashing and O(N^2) rebuild-on-append during large folder paste!
        static thread_local std::unique_ptr<DynCastMultiCache> t_cache_ptr;
        if (outer_count > 0 && static_cast<size_t>(outer_count) <= DynCastIdIndex::kMaxGroups) {
            if (!t_cache_ptr) t_cache_ptr = std::make_unique<DynCastMultiCache>();
            DynCastIdIndex& t_idx = t_cache_ptr->acquire(self);
            if (!t_idx.matches_snapshot(self, outer_vec, outer_count)) {
                if (!try_incremental_update(t_idx, self, outer_vec, outer_count)) {
                    rebuild_index(t_idx, self, outer_vec, outer_count);
                }
            }
            if (t_idx.valid) {
                const DynCastIdBucket* b = t_idx.find(target_id);
                if (!b) {
                    // O(1) negative hit! (Most calls to 0x1411444E0 match 0 items!)
                    if (track) {
                        stats.dyn_cast_fast_loops.fetch_add(1, std::memory_order_relaxed);
                    }
                    return true;
                }
                if (b->count != 0xFF) {
                    // Verify cached item pointers & live IDs before firing (catches any in-place mutation!)
                    bool ok = true;
                    for (uint8_t k = 0; k < b->count; ++k) {
                        const uint16_t gi = b->gi[k];
                        const uint16_t ii = b->ii[k];
                        if (gi >= static_cast<uint16_t>(outer_count)) { ok = false; break; }
                        void* gp = outer_vec->begin[gi].ptr;
                        if (!gp) { ok = false; break; }
                        auto* iv = reinterpret_cast<StdVecSharedPtr*>(gp);
                        if (!iv->begin || ii >= static_cast<uint16_t>(iv->end - iv->begin)) { ok = false; break; }
                        void* ip = iv->begin[ii].ptr;
                        if (ip != b->ptr[k] || !ip) { ok = false; break; }
                        void* vt = *reinterpret_cast<void**>(ip);
                        intptr_t delta = 0;
                        if (!lookup_or_probe_vtable(vt, ip, delta)) { ok = false; break; }
                        if (fast_get_id(reinterpret_cast<uint8_t*>(ip) + delta) != target_id) { ok = false; break; }
                    }
                    if (ok) {
                        for (uint8_t k = 0; k < b->count; ++k) {
                            // Re-read outer_vec in case a prior callback mutated it
                            outer_vec = *reinterpret_cast<StdVecSharedPtr**>(reinterpret_cast<uint8_t*>(self) + 0x250);
                            if (!outer_vec || b->gi[k] >= (outer_vec->end - outer_vec->begin)) break;
                            BoostSharedPtr group = outer_vec->begin[b->gi[k]];
                            if (!group.ptr) continue;
                            auto* iv = reinterpret_cast<StdVecSharedPtr*>(group.ptr);
                            if (!iv->begin || b->ii[k] >= (iv->end - iv->begin)) continue;
                            BoostSharedPtr item = iv->begin[b->ii[k]];
                            if (!item.ptr) continue;
                            sp_addref(group.ctrl);
                            BoostSharedPtr copy = item;
                            sp_addref(copy.ctrl);
                            fn_notify_one_(&copy);
                            sp_release(group.ctrl);
                        }
                        if (track) {
                            stats.dyn_cast_fast_loops.fetch_add(1, std::memory_order_relaxed);
                            stats.dyn_cast_items_scanned.fetch_add(b->count, std::memory_order_relaxed);
                        }
                        return true;
                    }
                    // In-place mutation detected -> invalidate index & fall through to full scan
                    t_idx.valid = false;
                    t_idx.too_large = false;
                }
            }
        }

        uint64_t items_checked = 0;

        for (ptrdiff_t gi = 0; gi < outer_count; ++gi) {
            // Re-read outer_vec each iteration just like original 0x141144530
            outer_vec = *reinterpret_cast<StdVecSharedPtr**>(reinterpret_cast<uint8_t*>(self) + 0x250);
            if (!outer_vec || gi >= (outer_vec->end - outer_vec->begin)) break;

            BoostSharedPtr group = outer_vec->begin[gi];
            if (!group.ptr) continue;

            // Keep outer group alive across inner loop ONLY if we actually fire a match
            auto* inner_vec = reinterpret_cast<StdVecSharedPtr*>(group.ptr);
            const ptrdiff_t inner_count = (inner_vec->begin && inner_vec->end > inner_vec->begin)
                                              ? (inner_vec->end - inner_vec->begin)
                                              : 0;
            if (inner_count <= 0) continue;

            bool group_pinned = false;
            for (ptrdiff_t ii = 0; ii < inner_count; ++ii) {
                if (ii >= (inner_vec->end - inner_vec->begin)) break;
                BoostSharedPtr item = inner_vec->begin[ii];
                if (!item.ptr) continue;
                ++items_checked;

                void* vt = *reinterpret_cast<void**>(item.ptr);
                intptr_t delta = 0;
                if (!lookup_or_probe_vtable(vt, item.ptr, delta)) continue;

                void* derived = reinterpret_cast<uint8_t*>(item.ptr) + delta;
                const int32_t id = fast_get_id(derived);
                if (id == target_id) {
                    if (!group_pinned) {
                        sp_addref(group.ctrl);
                        group_pinned = true;
                    }
                    BoostSharedPtr copy = item;
                    sp_addref(copy.ctrl);
                    fn_notify_one_(&copy); // callee takes ownership and releases copy.ctrl!
                }
            }
            if (group_pinned) {
                sp_release(group.ctrl);
            }
        }

        if (track) {
            stats.dyn_cast_fast_loops.fetch_add(1, std::memory_order_relaxed);
            stats.dyn_cast_items_scanned.fetch_add(items_checked, std::memory_order_relaxed);
        }
        return true;
    }

private:
    // O(1) incremental append path: when existing groups stayed intact or grew at the end,
    // insert only the newly appended elements instead of rebuilding the entire index!
    bool try_incremental_update(DynCastIdIndex& idx, void* self, StdVecSharedPtr* outer_vec, ptrdiff_t outer_count) {
        if (!idx.valid || idx.self != self || idx.outer_vec != outer_vec) return false;
        if (outer_count < idx.outer_count || static_cast<size_t>(outer_count) > DynCastIdIndex::kMaxGroups) return false;

        for (ptrdiff_t gi = 0; gi < idx.outer_count; ++gi) {
            void* gp = outer_vec->begin[gi].ptr;
            if (gp != idx.groups[gi].group_ptr) return false;
            if (gp) {
                const auto* iv = reinterpret_cast<const StdVecSharedPtr*>(gp);
                if (iv->begin != idx.groups[gi].begin || iv->end < idx.groups[gi].end) return false;
            }
        }

        for (ptrdiff_t gi = 0; gi < idx.outer_count; ++gi) {
            void* gp = idx.groups[gi].group_ptr;
            if (!gp) continue;
            auto* iv = reinterpret_cast<StdVecSharedPtr*>(gp);
            if (iv->end == idx.groups[gi].end) continue;
            const ptrdiff_t old_ic = (idx.groups[gi].begin && idx.groups[gi].end > idx.groups[gi].begin)
                                         ? (idx.groups[gi].end - idx.groups[gi].begin)
                                         : 0;
            const ptrdiff_t new_ic = (iv->begin && iv->end > iv->begin) ? (iv->end - iv->begin) : 0;
            if (new_ic > 65535) return false;
            for (ptrdiff_t ii = old_ic; ii < new_ic; ++ii) {
                if (++idx.total_items > DynCastIdIndex::kMaxIndexed) return false;
                void* ip = iv->begin[ii].ptr;
                if (!ip) continue;
                void* vt = *reinterpret_cast<void**>(ip);
                intptr_t delta = 0;
                if (!lookup_or_probe_vtable(vt, ip, delta)) continue;
                const int32_t id = fast_get_id(reinterpret_cast<uint8_t*>(ip) + delta);
                if (!idx.insert(id, static_cast<uint16_t>(gi), static_cast<uint16_t>(ii), ip)) {
                    return false;
                }
            }
            idx.groups[gi].end = iv->end;
        }

        for (ptrdiff_t gi = idx.outer_count; gi < outer_count; ++gi) {
            void* gp = outer_vec->begin[gi].ptr;
            idx.groups[gi].group_ptr = gp;
            if (!gp) {
                idx.groups[gi].begin = nullptr;
                idx.groups[gi].end   = nullptr;
                continue;
            }
            auto* iv = reinterpret_cast<StdVecSharedPtr*>(gp);
            idx.groups[gi].begin = iv->begin;
            idx.groups[gi].end   = iv->end;
            const ptrdiff_t ic = (iv->begin && iv->end > iv->begin) ? (iv->end - iv->begin) : 0;
            if (ic > 65535) return false;
            for (ptrdiff_t ii = 0; ii < ic; ++ii) {
                if (++idx.total_items > DynCastIdIndex::kMaxIndexed) return false;
                void* ip = iv->begin[ii].ptr;
                if (!ip) continue;
                void* vt = *reinterpret_cast<void**>(ip);
                intptr_t delta = 0;
                if (!lookup_or_probe_vtable(vt, ip, delta)) continue;
                const int32_t id = fast_get_id(reinterpret_cast<uint8_t*>(ip) + delta);
                if (!idx.insert(id, static_cast<uint16_t>(gi), static_cast<uint16_t>(ii), ip)) {
                    return false;
                }
            }
        }
        idx.outer_count = outer_count;
        return true;
    }

    void rebuild_index(DynCastIdIndex& idx, void* self, StdVecSharedPtr* outer_vec, ptrdiff_t outer_count) {
        idx.valid = false;
        idx.too_large = false;
        idx.self = self;
        idx.outer_vec = outer_vec;
        idx.outer_count = outer_count;
        idx.total_items = 0;
        idx.clear_fast(); // O(1) generation bump instead of memset!

        // Record full group snapshot first so too_large memoization matches subsequent calls!
        for (ptrdiff_t gi = 0; gi < outer_count; ++gi) {
            void* gp = outer_vec->begin[gi].ptr;
            idx.groups[gi].group_ptr = gp;
            if (!gp) {
                idx.groups[gi].begin = nullptr;
                idx.groups[gi].end   = nullptr;
            } else {
                auto* iv = reinterpret_cast<StdVecSharedPtr*>(gp);
                idx.groups[gi].begin = iv->begin;
                idx.groups[gi].end   = iv->end;
            }
        }

        uint32_t total_items = 0;
        for (ptrdiff_t gi = 0; gi < outer_count; ++gi) {
            void* gp = idx.groups[gi].group_ptr;
            if (!gp) continue;
            auto* iv = reinterpret_cast<StdVecSharedPtr*>(gp);
            const ptrdiff_t ic = (iv->begin && iv->end > iv->begin) ? (iv->end - iv->begin) : 0;
            if (ic > 65535) { idx.too_large = true; return; }
            for (ptrdiff_t ii = 0; ii < ic; ++ii) {
                if (++total_items > DynCastIdIndex::kMaxIndexed) { idx.too_large = true; return; }
                void* ip = iv->begin[ii].ptr;
                if (!ip) continue;
                void* vt = *reinterpret_cast<void**>(ip);
                intptr_t delta = 0;
                if (!lookup_or_probe_vtable(vt, ip, delta)) continue;
                const int32_t id = fast_get_id(reinterpret_cast<uint8_t*>(ip) + delta);
                if (!idx.insert(id, static_cast<uint16_t>(gi), static_cast<uint16_t>(ii), ip)) {
                    idx.too_large = true;
                    return;
                }
            }
        }
        idx.total_items = total_items;
        idx.valid = true;
    }
    struct Entry {
        void*    vtable     = nullptr;
        intptr_t delta      = 0;
        uint8_t  is_derived = 0;
    };

    static constexpr size_t kTableSize = 512; // power of 2
    Entry table_[kTableSize]{};

    RTDynamicCastFn   fn_dyn_cast_   = nullptr;
    GetItemIdFn       fn_get_id_     = nullptr;
    NotifyItemMatchFn fn_notify_one_ = nullptr;
    void*             src_rtti_      = nullptr;
    void*             dst_rtti_      = nullptr;

    inline bool lookup_or_probe_vtable(void* vt, void* obj, intptr_t& out_delta) {
        const size_t h0 = (reinterpret_cast<uintptr_t>(vt) * 11400714819323198485ULL) >> (64 - 9);
        for (size_t probe = 0; probe < 16; ++probe) {
            Entry& e = table_[(h0 + probe) & (kTableSize - 1)];
            if (e.vtable == vt) {
                out_delta = e.delta;
                return e.is_derived != 0;
            }
            if (e.vtable == nullptr) {
                void* res = fn_dyn_cast_(obj, 0, src_rtti_, dst_rtti_, 0);
                e.vtable = vt;
                if (res) {
                    e.is_derived = 1;
                    e.delta = reinterpret_cast<intptr_t>(res) - reinterpret_cast<intptr_t>(obj);
                } else {
                    e.is_derived = 0;
                    e.delta = 0;
                }
                out_delta = e.delta;
                return e.is_derived != 0;
            }
        }
        // Fallback if table saturated (>512 distinct vtables)
        void* res = fn_dyn_cast_(obj, 0, src_rtti_, dst_rtti_, 0);
        if (!res) return false;
        out_delta = reinterpret_cast<intptr_t>(res) - reinterpret_cast<intptr_t>(obj);
        return true;
    }
};

// Normalize LOGFONTW so uninitialized stack garbage bytes past lfFaceName's null
// terminator never break hash/memcmp cache equality!
inline void normalize_logfont(LOGFONTW& lf) {
    size_t len = 0;
    while (len < LF_FACESIZE && lf.lfFaceName[len] != L'\0') ++len;
    if (len < LF_FACESIZE) {
        std::memset(&lf.lfFaceName[len], 0, (LF_FACESIZE - len) * sizeof(wchar_t));
    }
}

// ============================================================================
// ENGINE 11v2: Fast Thread-Local HFONT -> LOGFONTW Cache (250ms TTL)
// Eliminates 285,000+ NtGdiExtGetObjectW kernel syscalls per Copy/Paste/Undo!
// ============================================================================
inline bool cached_get_logfontw(HFONT hFont, LOGFONTW& out_lf) noexcept {
    if (!hFont) return false;
    struct Slot {
        HFONT    hf = nullptr;
        uint64_t expires_ms = 0;
        LOGFONTW lf{};
    };
    static constexpr size_t kSlots = 64;
    static thread_local std::unique_ptr<Slot[]> t_slots_ptr;
    if (!t_slots_ptr) {
        t_slots_ptr.reset(new (std::nothrow) Slot[kSlots]{});
        if (!t_slots_ptr) {
            LOGFONTW lf{};
            if (GetObjectW(hFont, sizeof(LOGFONTW), &lf) <= 0) return false;
            normalize_logfont(lf);
            out_lf = lf;
            return true;
        }
    }
    Slot* const t_slots = t_slots_ptr.get();
    const uint64_t now = GetTickCount64();
    const size_t idx = (reinterpret_cast<uintptr_t>(hFont) * 11400714819323198485ULL) >> (64 - 6);
    Slot& s = t_slots[idx];
    if (s.hf == hFont && s.expires_ms > now) {
        out_lf = s.lf;
        return true;
    }
    LOGFONTW lf{};
    if (GetObjectW(hFont, sizeof(LOGFONTW), &lf) <= 0) return false;
    normalize_logfont(lf);
    s.hf = hFont;
    s.expires_ms = now + 250ULL;
    s.lf = lf;
    out_lf = lf;
    return true;
}

// Appends " [Turbo <version>]" to CSP's custom-drawn title bar string in BOTH Engine 11b
// (MeasureText) and Engine 11 (DrawText) so the centered custom caption measures
// accurately and never clips, regardless of Windows/Windhawk OS title bar styling!
inline bool maybe_tag_custom_title_bar(
    const wchar_t* wstr,
    int32_t        str_len,
    wchar_t*       out_buf,
    int32_t        out_cap,
    int32_t&       out_len,
    const char*    version_str = nullptr
) noexcept {
    if (!wstr || str_len < 17 || !out_buf) return false;
    static constexpr wchar_t kSuffixEx[]   = L"CLIP STUDIO PAINT EX";
    static constexpr wchar_t kSuffixPro[]  = L"CLIP STUDIO PAINT PRO";
    static constexpr wchar_t kSuffixBase[] = L"CLIP STUDIO PAINT";

    auto ends_with = [](const wchar_t* s, int32_t slen, const wchar_t* suf, int32_t suflen) -> bool {
        if (slen < suflen) return false;
        return std::memcmp(s + (slen - suflen), suf, static_cast<size_t>(suflen) * sizeof(wchar_t)) == 0;
    };

    const bool matched =
        ends_with(wstr, str_len, kSuffixEx, 20) ||
        ends_with(wstr, str_len, kSuffixPro, 21) ||
        ends_with(wstr, str_len, kSuffixBase, 17);
    if (!matched) return false;

    const char* ver = (version_str && version_str[0]) ? version_str : "1.0.0";
    wchar_t tag_buf[64]{};
    static constexpr wchar_t kPrefix[] = L" [Turbo ";
    int32_t tag_len = 8;
    std::memcpy(tag_buf, kPrefix, static_cast<size_t>(tag_len) * sizeof(wchar_t));
    for (int32_t i = 0; ver[i] != '\0' && tag_len < 60; ++i) {
        tag_buf[tag_len++] = static_cast<wchar_t>(static_cast<unsigned char>(ver[i]));
    }
    tag_buf[tag_len++] = L']';
    tag_buf[tag_len]   = L'\0';

    if (str_len + tag_len >= out_cap) return false;

    std::memcpy(out_buf, wstr, static_cast<size_t>(str_len) * sizeof(wchar_t));
    std::memcpy(out_buf + str_len, tag_buf, static_cast<size_t>(tag_len + 1) * sizeof(wchar_t));
    out_len = str_len + tag_len;
    return true;
}

// ============================================================================
// ENGINE 11: GDI UI Text Persistent Scratch DC + Grow-Only DIBSection +
//            2048-Entry LRU Glyph-String Alpha Cache (0x141B69C59)
// Fixed in v2.3: renders ONCE into full req_w x req_h scratch DIB, normalizes
// LOGFONTW padding, caches regardless of tile_count/tile size (0% -> ~95% hits!).
// ============================================================================
using GDITextRenderFn = void(__fastcall*)(void* font, void* dst_offscreen, void* pw_str, const int32_t* size_xy, int32_t flags);

class GDITextTurboCache {
public:
    void init(uint8_t* exe_base) {
        // CSP 5.2.1.0 verified GDI Text Cache RVAs + zero-RVA inline PWString/Offscreen/TileAccessor getters
        fn_str_len_     = +[](void* s) -> int32_t {
            if (!s) return 0;
            return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(s) + 0x18);
        };
        fn_str_data_    = +[](void* s) -> const wchar_t* {
            if (!s) return L"";
            const auto* p = reinterpret_cast<const uint8_t*>(s);
            const auto* heap = *reinterpret_cast<const wchar_t* const*>(p + 0x08);
            return heap ? heap : reinterpret_cast<const wchar_t*>(p + 0x20);
        };
        fn_conv_flags_  = g_sym_table.helper_fn<IntIntFn>("GDIText::ConvertFlags");
        fn_resize_      = g_sym_table.helper_fn<ResizeFn>("PWOffscreen::Resize");
        fn_off_w_       = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x60); };
        fn_off_h_       = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x64); };
        fn_lock_ctor_   = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_   = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_all_    = g_sym_table.helper_fn<Int2Fn>("TileAcc::LockAll");
        fn_lock_seek_   = g_sym_table.helper_fn<Void3IntFn>("TileAcc::Seek");
        fn_iter_ctor_   = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorAll");
        fn_iter_next_   = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
        fn_alpha_ptr_   = +[](void* a) -> uint8_t* { return *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58); };
        fn_alpha_str_   = +[](void* a) -> int32_t  { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0xA0); };
        fn_alpha_bpp_   = +[](void* a) -> int32_t  { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x9C); };
    }

    // Returns true if handled via persistent GDI scratch + LRU cache; false -> fallback to stock!
    bool render_fast(
        void* font,
        void* dst_offscreen,
        void* pw_str,
        const int32_t* size_xy,
        int32_t flags,
        TurboStats& stats,
        bool track,
        bool tag_title = false,
        const char* version_str = nullptr
    ) {
        if (!font || !dst_offscreen || !pw_str || !size_xy) return false;
        HFONT hFont = *reinterpret_cast<HFONT*>(font);
        if (!hFont) return true; // exact match to 0x141B69C98

        int32_t str_len = fn_str_len_(pw_str);
        if (str_len <= 0) return true; // exact match to 0x141B69CAA

        const int32_t req_w = size_xy[0];
        const int32_t req_h = size_xy[1];
        if (req_w <= 0 || req_h <= 0 || req_w > 2048 || req_h > 512) {
            return false; // rare oversized text -> stock path
        }

        LOGFONTW lf{};
        const bool have_lf = cached_get_logfontw(hFont, lf);
        const bool is_vert = have_lf && (lf.lfEscapement == 2700);
        const uint32_t dt_flags = static_cast<uint32_t>(fn_conv_flags_(flags)) | 0x20u;
        const wchar_t* wstr = fn_str_data_(pw_str);
        if (!wstr) return false;

        wchar_t tagged_buf[320];
        if (tag_title) {
            int32_t new_len = 0;
            if (maybe_tag_custom_title_bar(wstr, str_len, tagged_buf, 320, new_len, version_str)) {
                wstr    = tagged_buf;
                str_len = new_len;
            }
        }

        // Resize destination offscreen exactly like CSP (0x141B69D96)
        fn_resize_(dst_offscreen, req_w, req_h, 1);
        const int32_t w = fn_off_w_(dst_offscreen);
        const int32_t h = fn_off_h_(dst_offscreen);
        if (w <= 0 || h <= 0 || w > 4096 || h > 1024) return false;

        // v2.4 FIX: CSP's PWOffscreen pads tile height/width up (e.g. 256px!), so checking
        // padded (w <= 1024 && h <= 128) rejected 100% of labels (41,830 uncacheable!).
        // DrawTextW ONLY draws inside [0..req_w, 0..req_h); everything outside is white -> 0 alpha!
        // Key, render, and cache ONLY the exact req_w x req_h bounds (15-30x less work + ~95% hits!).
        const int32_t ren_w = (req_w < w) ? req_w : w;
        const int32_t ren_h = (req_h < h) ? req_h : h;

        const bool cacheable = have_lf && (ren_w <= 2048) && (ren_h <= 128) && (str_len <= 256);
        uint64_t key_hash = 0;
        if (cacheable) {
            key_hash = compute_key_hash(lf, req_w, req_h, ren_w, ren_h, dt_flags, wstr, str_len);
            if (try_blit_from_cache(key_hash, lf, req_w, req_h, ren_w, ren_h, w, h, dt_flags, wstr, str_len, dst_offscreen)) {
                if (track) stats.gdi_text_cache_hits.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        } else if (track) {
            stats.gdi_text_uncacheable.fetch_add(1, std::memory_order_relaxed);
            const uint64_t packed_wh =
                (static_cast<uint64_t>(req_w & 0xFFFF)) |
                (static_cast<uint64_t>(req_h & 0xFFFF) << 16) |
                (static_cast<uint64_t>(w & 0xFFFF) << 32) |
                (static_cast<uint64_t>(h & 0xFFFF) << 48);
            stats.gdi_text_last_uncacheable_wh.store(packed_wh, std::memory_order_relaxed);
        }

        // Cache miss -> render ONCE into thread-local persistent memDC + grow-only DIBSection!
        ScratchSurface& sc = tls_scratch();
        if (!sc.ensure(ren_w, ren_h)) return false;

        HGDIOBJ old_font = SelectObject(sc.hdc, hFont);
        if (!old_font) return false;

        // Clear ONLY [0..ren_h) x [0..ren_w) to 0xFF (white) in memory (zero FillRect syscall!)
        const size_t clear_row_bytes = static_cast<size_t>(ren_w) * 4u;
        for (int32_t r = 0; r < ren_h; ++r) {
            std::memset(sc.bits + static_cast<size_t>(r) * sc.pitch, 0xFF, clear_row_bytes);
        }

        int draw_ok = 0;
        if (is_vert) {
            draw_ok = TextOutW(sc.hdc, req_w, 0, wstr, str_len);
        } else {
            RECT rc{ 0, 0, req_w, req_h };
            draw_ok = DrawTextW(sc.hdc, wstr, str_len, &rc, dt_flags);
        }
        if (draw_ok) {
            GdiFlush();
        }
        SelectObject(sc.hdc, old_font);

        if (!draw_ok) {
            if (track) stats.gdi_text_cache_misses.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        // Convert rendered 32bpp DIB to contiguous ren_w*ren_h inverse-alpha ONCE via AVX2!
        std::vector<uint8_t> alpha_buf(static_cast<size_t>(ren_w) * static_cast<size_t>(ren_h));
        for (int32_t r = 0; r < ren_h; ++r) {
            const uint8_t* srow = sc.bits + static_cast<size_t>(r) * sc.pitch;
            uint8_t* arow = alpha_buf.data() + static_cast<size_t>(r) * static_cast<size_t>(ren_w);
            rgb32_to_inv_alpha_row_avx2(srow, arow, ren_w, 1);
        }

        // Blit ren_w x ren_h into dst_offscreen (zeroing any padded tile pixels past ren_w/ren_h!)
        blit_alpha_to_offscreen(alpha_buf.data(), ren_w, ren_h, w, h, dst_offscreen);

        if (cacheable) {
            store_in_cache(key_hash, lf, req_w, req_h, ren_w, ren_h, dt_flags, wstr, str_len, std::move(alpha_buf));
        }

        if (track) stats.gdi_text_cache_misses.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

private:
    using Int1Fn     = int32_t(__fastcall*)(void*);
    using Int2Fn     = int32_t(__fastcall*)(void*, int32_t);
    using IntIntFn   = int32_t(__fastcall*)(int32_t);
    using WStr1Fn    = const wchar_t*(__fastcall*)(void*);
    using Ptr1Fn     = uint8_t*(__fastcall*)(void*);
    using Void1Fn    = void(__fastcall*)(void*);
    using Void3IntFn = void(__fastcall*)(void*, int32_t, int32_t);
    using ResizeFn   = void(__fastcall*)(void*, int32_t, int32_t, int32_t);
    using LockCtorFn = void(__fastcall*)(void*, void*);
    using IterCtorFn = void(__fastcall*)(void*, void*, int32_t);
    using IterNextFn = int32_t(__fastcall*)(void*, int32_t*);

    struct ScratchSurface {
        HDC      hdc     = nullptr;
        HBITMAP  hbmp    = nullptr;
        HGDIOBJ  old_bmp = nullptr;
        uint8_t* bits    = nullptr;
        int32_t  cap_w   = 0;
        int32_t  cap_h   = 0;
        size_t   pitch   = 0;

        ~ScratchSurface() { release(); }

        void release() {
            if (hdc && old_bmp) { SelectObject(hdc, old_bmp); old_bmp = nullptr; }
            if (hbmp) { DeleteObject(hbmp); hbmp = nullptr; }
            if (hdc)  { DeleteDC(hdc); hdc = nullptr; }
            bits = nullptr; cap_w = 0; cap_h = 0; pitch = 0;
        }

        bool ensure(int32_t need_w, int32_t need_h) {
            if (!hdc) {
                HDC screen = GetDC(nullptr);
                if (!screen) return false;
                hdc = CreateCompatibleDC(screen);
                ReleaseDC(nullptr, screen);
                if (!hdc) return false;
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, RGB(0, 0, 0));
                SetBkColor(hdc, RGB(255, 255, 255));
            }
            if (hbmp && need_w <= cap_w && need_h <= cap_h) return true;

            const int32_t new_w = (need_w > cap_w) ? ((need_w < 512) ? 512 : ((need_w + 63) & ~63)) : cap_w;
            const int32_t new_h = (need_h > cap_h) ? ((need_h < 64)  ? 64  : ((need_h + 31) & ~31)) : cap_h;

            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth       = new_w;
            bmi.bmiHeader.biHeight      = -new_h; // top-down DIB!
            bmi.bmiHeader.biPlanes      = 1;
            bmi.bmiHeader.biBitCount    = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            void* raw_bits = nullptr;
            HBITMAP nb = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &raw_bits, nullptr, 0);
            if (!nb || !raw_bits) {
                if (nb) DeleteObject(nb);
                return false;
            }
            if (old_bmp) SelectObject(hdc, old_bmp);
            if (hbmp) DeleteObject(hbmp);
            hbmp    = nb;
            old_bmp = SelectObject(hdc, hbmp);
            bits    = reinterpret_cast<uint8_t*>(raw_bits);
            cap_w   = new_w;
            cap_h   = new_h;
            pitch   = static_cast<size_t>(new_w) * 4u;
            return true;
        }
    };

    static ScratchSurface& tls_scratch() {
        thread_local ScratchSurface sc;
        return sc;
    }

    struct CacheEntry {
        uint64_t hash     = 0;
        uint64_t seq      = 0;
        int32_t  req_w    = 0;
        int32_t  req_h    = 0;
        int32_t  w        = 0;
        int32_t  h        = 0;
        uint32_t dt_flags = 0;
        LOGFONTW lf{};
        std::wstring text;
        std::vector<uint8_t> alpha;
    };

    static constexpr size_t kMaxCacheEntries = 2048;
    std::mutex mtx_;
    std::unordered_map<uint64_t, CacheEntry> cache_;
    uint64_t seq_ = 0;

    static uint64_t fnv1a_bytes(uint64_t h, const void* data, size_t len) {
        const auto* p = reinterpret_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    }

    static uint64_t compute_key_hash(const LOGFONTW& lf, int32_t req_w, int32_t req_h, int32_t w, int32_t h,
                                     uint32_t dt_flags, const wchar_t* wstr, int32_t str_len) {
        uint64_t hv = 14695981039346656037ULL;
        hv = fnv1a_bytes(hv, &lf, sizeof(LOGFONTW));
        hv = fnv1a_bytes(hv, &req_w, sizeof(req_w));
        hv = fnv1a_bytes(hv, &req_h, sizeof(req_h));
        hv = fnv1a_bytes(hv, &w, sizeof(w));
        hv = fnv1a_bytes(hv, &h, sizeof(h));
        hv = fnv1a_bytes(hv, &dt_flags, sizeof(dt_flags));
        hv = fnv1a_bytes(hv, wstr, static_cast<size_t>(str_len) * sizeof(wchar_t));
        return hv;
    }

    void blit_alpha_to_offscreen(
        const uint8_t* alpha_src, int32_t ren_w, int32_t ren_h,
        int32_t off_w, int32_t off_h, void* dst_offscreen
    ) {
        alignas(16) uint8_t lock_buf[0x180]{};
        alignas(16) uint8_t iter_buf[0x80]{};
        fn_lock_ctor_(lock_buf, dst_offscreen);
        if (fn_lock_all_(lock_buf, 1)) {
            fn_iter_ctor_(iter_buf, lock_buf, 1);
            int32_t tile_rc[4]{};
            while (fn_iter_next_(iter_buf, tile_rc)) {
                const int32_t tx0 = tile_rc[0], ty0 = tile_rc[1];
                int32_t tw = tile_rc[2] - tx0;
                int32_t th = tile_rc[3] - ty0;
                if (tw <= 0 || th <= 0 || tx0 < 0 || ty0 < 0 || tx0 >= off_w || ty0 >= off_h) continue;
                if (tx0 + tw > off_w) tw = off_w - tx0;
                if (ty0 + th > off_h) th = off_h - ty0;
                const bool full_alpha_tile = ((tx0 & 255) == 0 && (ty0 & 255) == 0);
                {
                    ScopedSkipSlabZero skip_zero(65536u, full_alpha_tile);
                    fn_lock_seek_(lock_buf, tx0, ty0);
                    if (fn_alpha_bpp_(lock_buf) != 1) {
                        ScopedSkipSlabZero::restore_zero_if_skipped();
                    }
                }
                uint8_t* dst_ptr = fn_alpha_ptr_(lock_buf);
                const int32_t dst_stride = fn_alpha_str_(lock_buf);
                const int32_t dst_bpp    = fn_alpha_bpp_(lock_buf);

                const int32_t copy_w = (tx0 < ren_w) ? ((tx0 + tw <= ren_w) ? tw : (ren_w - tx0)) : 0;
                const int32_t copy_h = (ty0 < ren_h) ? ((ty0 + th <= ren_h) ? th : (ren_h - ty0)) : 0;

                for (int32_t r = 0; r < copy_h; ++r) {
                    uint8_t* drow = dst_ptr + static_cast<size_t>(r) * dst_stride;
                    if (copy_w > 0) {
                        const uint8_t* srow = alpha_src + static_cast<size_t>(ty0 + r) * static_cast<size_t>(ren_w) + tx0;
                        if (dst_bpp == 1) {
                            std::memcpy(drow, srow, static_cast<size_t>(copy_w));
                        } else {
                            for (int32_t c = 0; c < copy_w; ++c) drow[c * dst_bpp] = srow[c];
                        }
                    }
                    if (copy_w < tw) {
                        if (dst_bpp == 1) {
                            std::memset(drow + copy_w, 0, static_cast<size_t>(tw - copy_w));
                        } else {
                            for (int32_t c = copy_w; c < tw; ++c) drow[c * dst_bpp] = 0;
                        }
                    }
                }
                for (int32_t r = copy_h; r < th; ++r) {
                    uint8_t* drow = dst_ptr + static_cast<size_t>(r) * dst_stride;
                    if (dst_bpp == 1) {
                        std::memset(drow, 0, static_cast<size_t>(tw));
                    } else {
                        for (int32_t c = 0; c < tw; ++c) drow[c * dst_bpp] = 0;
                    }
                }
            }
        }
        fn_lock_dtor_(lock_buf);
    }

    bool try_blit_from_cache(uint64_t key_hash, const LOGFONTW& lf, int32_t req_w, int32_t req_h,
                             int32_t ren_w, int32_t ren_h, int32_t off_w, int32_t off_h,
                             uint32_t dt_flags, const wchar_t* wstr, int32_t str_len,
                             void* dst_offscreen) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = cache_.find(key_hash);
        if (it == cache_.end()) return false;
        CacheEntry& e = it->second;
        if (e.req_w != req_w || e.req_h != req_h || e.w != ren_w || e.h != ren_h || e.dt_flags != dt_flags ||
            e.text.size() != static_cast<size_t>(str_len) ||
            std::memcmp(&e.lf, &lf, sizeof(LOGFONTW)) != 0 ||
            std::memcmp(e.text.data(), wstr, static_cast<size_t>(str_len) * sizeof(wchar_t)) != 0) {
            return false;
        }
        e.seq = ++seq_;
        blit_alpha_to_offscreen(e.alpha.data(), ren_w, ren_h, off_w, off_h, dst_offscreen);
        return true;
    }

    void store_in_cache(uint64_t key_hash, const LOGFONTW& lf, int32_t req_w, int32_t req_h,
                        int32_t w, int32_t h, uint32_t dt_flags, const wchar_t* wstr, int32_t str_len,
                        std::vector<uint8_t>&& alpha) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (cache_.size() >= kMaxCacheEntries) {
            auto oldest = cache_.begin();
            for (auto it = cache_.begin(); it != cache_.end(); ++it) {
                if (it->second.seq < oldest->second.seq) oldest = it;
            }
            cache_.erase(oldest);
        }
        CacheEntry e{};
        e.hash     = key_hash;
        e.seq      = ++seq_;
        e.req_w    = req_w;
        e.req_h    = req_h;
        e.w        = w;
        e.h        = h;
        e.dt_flags = dt_flags;
        e.lf       = lf;
        e.text.assign(wstr, static_cast<size_t>(str_len));
        e.alpha    = std::move(alpha);
        cache_[key_hash] = std::move(e);
    }

    Int1Fn     fn_str_len_    = nullptr;
    WStr1Fn    fn_str_data_   = nullptr;
    IntIntFn   fn_conv_flags_ = nullptr;
    ResizeFn   fn_resize_     = nullptr;
    Int1Fn     fn_off_w_      = nullptr;
    Int1Fn     fn_off_h_      = nullptr;
    LockCtorFn fn_lock_ctor_  = nullptr;
    Void1Fn    fn_lock_dtor_  = nullptr;
    Int2Fn     fn_lock_all_   = nullptr;
    Void3IntFn fn_lock_seek_  = nullptr;
    IterCtorFn fn_iter_ctor_  = nullptr;
    IterNextFn fn_iter_next_  = nullptr;
    Ptr1Fn     fn_alpha_ptr_  = nullptr;
    Int1Fn     fn_alpha_str_  = nullptr;
    Int1Fn     fn_alpha_bpp_  = nullptr;
};

// ============================================================================
// ENGINE 12: Redundant ShowWindow Guard + WindowFromPoint 2ms Spatial Cache
// ============================================================================
using ShowWindowInnerFn = void(__fastcall*)(void* pw_win, int32_t visible);
using ShowWindowTailFn  = void(__fastcall*)(void* pw_win);
using WinFromPtFn       = void*(__fastcall*)(const int32_t* pt);

// Set while inside CSP's floating-window/palette drag handler (0x141E71DE0) so
// WindowFromPoint can reuse results within 4px / 8ms during fast drags while
// staying 100% pixel-exact (0px) for drawing, clicking, and hovering.
inline thread_local bool g_in_palette_drag = false;

struct WinPointMicroCache {
    std::atomic<uint64_t> layout_gen{1};
    int64_t               ttl_ticks = 0;

    void init() {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        // v3.7.2: 16 ms exact-pixel TTL (1 frame at 60Hz; invalidated immediately on MoveWindow/ShowWindow!)
        ttl_ticks = (f.QuadPart > 0) ? (f.QuadPart / 62LL) : 160000LL;
    }

    void invalidate() {
        layout_gen.fetch_add(1, std::memory_order_relaxed);
    }

    void* lookup_or_call(const int32_t* pt, WinFromPtFn orig, TurboStats& stats, bool track) {
        if (!pt) return orig(pt);
        thread_local int32_t  last_x   = 0x7FFFFFFF;
        thread_local int32_t  last_y   = 0x7FFFFFFF;
        thread_local int64_t  last_qpc = 0;
        thread_local uint64_t last_gen = 0;
        thread_local void*    last_res = nullptr;

        const uint64_t gen = layout_gen.load(std::memory_order_relaxed);
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        const int32_t dx = pt[0] - last_x;
        const int32_t dy = pt[1] - last_y;
        const bool hit = g_in_palette_drag
            ? (dx >= -12 && dx <= 12 && dy >= -12 && dy <= 12 && gen == last_gen && (now.QuadPart - last_qpc) <= (ttl_ticks * 8LL))
            : (dx == 0 && dy == 0 && gen == last_gen && (now.QuadPart - last_qpc) <= ttl_ticks);

        if (hit) {
            if (track) stats.win_from_pt_hits.fetch_add(1, std::memory_order_relaxed);
            return last_res;
        }
        void* res = orig(pt);
        last_x   = pt[0];
        last_y   = pt[1];
        last_qpc = now.QuadPart;
        last_gen = gen;
        last_res = res;
        if (track) stats.win_from_pt_misses.fetch_add(1, std::memory_order_relaxed);
        return res;
    }
};

// ============================================================================
// ENGINE 52 (v3.5.12): MonitorInfo + DPI 500ms Cache (0x141B61450)
//
// Stock 0x141B61450 is called on EVERY WM_MOUSEMOVE during window/palette drag
// (once per monitor via EnumDisplayMonitors + twice via MonitorFromRect), and
// literally executes:
//   LoadLibraryA("Shcore.dll") -> GetProcAddress("GetDpiForMonitor")
//   (which triggers apphelp!SE_GetProcAddressForCaller -> RtlCaptureStackBackTrace
//    -> ZwQueryVirtualMemory!) -> GetDpiForMonitor() -> FreeLibrary(hShcore)
// on EVERY SINGLE PIXEL of mouse movement!
//
// Caching (HMONITOR -> { uint8_t info[0x58]; int32_t is_primary; }) for 500ms
// in a 16-slot thread-local table eliminates 100% of Shcore.dll load/unload
// storms while immediately picking up any monitor/DPI change within 500ms.
// ============================================================================
using GetMonInfoDpiFn = void(__fastcall*)(void* out_info_58h, int32_t* out_is_primary, HMONITOR hmon);

class MonitorInfoDpiCache {
public:
    static constexpr size_t   kSlots = 16u;
    static constexpr uint64_t kTtlMs = 500ULL;

    static void lookup_or_call(
        GetMonInfoDpiFn orig,
        void*           out_info_58h,
        int32_t*        out_is_primary,
        HMONITOR        hmon,
        TurboStats&     stats,
        bool            track
    ) {
        if (!out_info_58h || !hmon) {
            orig(out_info_58h, out_is_primary, hmon);
            return;
        }
        struct Slot {
            HMONITOR hmon       = nullptr;
            uint64_t expires_ms = 0;
            int32_t  is_primary = 0;
            uint8_t  info[0x58]{};
        };
        thread_local Slot   t_slots[kSlots]{};
        thread_local size_t t_next = 0;

        const uint64_t now = GetTickCount64();
        for (size_t i = 0; i < kSlots; ++i) {
            if (t_slots[i].hmon == hmon && t_slots[i].expires_ms > now) {
                std::memcpy(out_info_58h, t_slots[i].info, 0x58u);
                if (out_is_primary) *out_is_primary = t_slots[i].is_primary;
                if (track) stats.mon_dpi_cache_hits.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }

        int32_t primary_tmp = 0;
        int32_t* p_primary  = out_is_primary ? out_is_primary : &primary_tmp;
        orig(out_info_58h, p_primary, hmon);

        Slot* dst = nullptr;
        for (size_t i = 0; i < kSlots; ++i) {
            if (t_slots[i].hmon == hmon) {
                dst = &t_slots[i];
                break;
            }
        }
        if (!dst) {
            dst = &t_slots[t_next & (kSlots - 1u)];
            ++t_next;
        }
        dst->hmon       = hmon;
        dst->expires_ms = now + kTtlMs;
        dst->is_primary = *p_primary;
        std::memcpy(dst->info, out_info_58h, 0x58u);
        if (track) stats.mon_dpi_cache_misses.fetch_add(1, std::memory_order_relaxed);
    }
};

// ============================================================================
// ENGINE 53 (v3.5.12): High-Polling-Rate Window/Palette Drag Coalescer (0x141E71DE0)
//
// On 500-1000Hz mice/styluses, CSP's DragHandler (0x141E71DE0) takes ~6-10ms per
// WM_MOUSEMOVE, causing a multi-frame backlog of stale WM_MOUSEMOVE messages in
// the Win32 message queue -> visible window drag lag behind the cursor!
//
// When a newer WM_MOUSEMOVE is ALREADY queued (and no mouse-button-up or capture
// change is queued) AND < 6ms (~165Hz) has elapsed since the last executed drag
// step, skip the stale intermediate pixel so the dragged window snaps straight
// to the live cursor position at full display refresh rate with zero backlog!
// ============================================================================
using DragHandlerFn = void(__fastcall*)(void* drag_mgr, const int32_t* pt_xy, uint32_t mod_flags, int32_t flag);

class PaletteDragCoalescer {
public:
    static constexpr UINT_PTR kSettleTimerId = 0x53D2u;

    void init() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        qpc_freq_ = (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        // v3.7.29: Auto-match native monitor refresh rate (e.g. 165 Hz -> 4ms min / 8ms max / 6ms settle;
        // 60 Hz -> 8ms min / 16ms max / 10ms settle) so fast palette/window drags stay glass-smooth at
        // native display FPS instead of hard-capping at 36-83 FPS (12-28ms)!
        uint32_t hz = 60u;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency >= 60u && dm.dmDisplayFrequency <= 480u) {
            hz = dm.dmDisplayFrequency;
        }
        const int64_t frame_ms = std::max<int64_t>(2LL, static_cast<int64_t>((1000u + hz / 2u) / hz));
        const int64_t min_ms   = std::clamp<int64_t>(frame_ms - 2LL, 2LL, 8LL);
        const int64_t max_ms   = std::clamp<int64_t>(frame_ms + 2LL, 6LL, 16LL);
        settle_ms_          = static_cast<UINT>(std::clamp<int64_t>(frame_ms, 4LL, 10LL));
        min_interval_ticks_ = (qpc_freq_ * min_ms) / 1000LL;
        max_interval_ticks_ = (qpc_freq_ * max_ms) / 1000LL;
    }

    uint32_t min_interval_ms() const noexcept {
        return (qpc_freq_ > 0) ? static_cast<uint32_t>((min_interval_ticks_ * 1000LL + qpc_freq_ / 2LL) / qpc_freq_) : 0u;
    }

    uint32_t max_interval_ms() const noexcept {
        return (qpc_freq_ > 0) ? static_cast<uint32_t>((max_interval_ticks_ * 1000LL + qpc_freq_ / 2LL) / qpc_freq_) : 0u;
    }

    void shutdown(bool process_terminating) noexcept {
        if (process_terminating) {
            settle_hwnd_  = nullptr;
            settle_armed_ = false;
            return;
        }
        if (settle_hwnd_) {
            if (IsWindow(settle_hwnd_)) {
                if (settle_armed_) KillTimer(settle_hwnd_, kSettleTimerId);
                DestroyWindow(settle_hwnd_);
            }
            settle_hwnd_  = nullptr;
            settle_armed_ = false;
            settle_cap_   = nullptr;
        }
        if (settle_atom_ != 0) {
            UnregisterClassW(reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(settle_atom_)), nullptr);
            settle_atom_ = 0;
        }
    }

    void on_drag_move(
        DragHandlerFn  orig,
        void*          drag_mgr,
        const int32_t* pt_xy,
        uint32_t       mod_flags,
        int32_t        flag,
        TurboStats&    stats,
        bool           track
    ) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);

        const int64_t gap_ticks = (last_done_qpc_ != 0 && now.QuadPart > last_done_qpc_)
                                    ? (now.QuadPart - last_done_qpc_) : 0LL;

        // Adaptive cooldown measured from AFTER the previous SetWindowPos completed:
        // stays locked to native display refresh (e.g. 165 Hz) while absorbing 1000 Hz floods!
        int64_t pace_ticks = min_interval_ticks_;
        const int64_t adapt_ticks = last_dur_qpc_;
        if (adapt_ticks > pace_ticks) {
            pace_ticks = std::min(adapt_ticks, max_interval_ticks_);
        }

        // Strict unconditional cooldown (ZERO Win32 queue/cursor syscalls on skipped moves!):
        // Arms a single 18 ms settle timer so if the user stops moving mid-cooldown, the final
        // resting pixel ALWAYS lands with 0px error!
        if (last_done_qpc_ != 0 &&
            mod_flags == last_mod_ && flag == last_flg_ &&
            gap_ticks < pace_ticks) {
            if (track) stats.drag_events_coalesced.fetch_add(1, std::memory_order_relaxed);
            arm_settle_timer_if_needed();
            log_drag_diag(1, pt_xy, nullptr, false, nullptr, mod_flags, flag, gap_ticks, last_dur_qpc_);
            return;
        }

        int32_t live_pt[2]{};
        const int32_t* use_pt = pt_xy;
        POINT live{};
        const bool got_cursor = (GetCursorPos(&live) != 0);
        const bool lbtn_down  = (GetAsyncKeyState(VK_LBUTTON) < 0);
        HWND       cap        = GetCapture();
        const bool can_snap   = pt_xy && got_cursor && (lbtn_down || cap != nullptr);

        if (can_snap) {
            // Already at exact live hardware cursor pixel -> skip redundant SetWindowPos!
            if (last_done_qpc_ != 0 &&
                live.x == last_exec_x_ && live.y == last_exec_y_ &&
                mod_flags == last_mod_ && flag == last_flg_) {
                if (track) stats.drag_events_coalesced.fetch_add(1, std::memory_order_relaxed);
                log_drag_diag(2, pt_xy, &live, lbtn_down, cap, mod_flags, flag, gap_ticks, last_dur_qpc_);
                return;
            }
            live_pt[0] = live.x;
            live_pt[1] = live.y;
            use_pt     = live_pt;
        }

        cancel_settle_timer();
        last_mod_ = mod_flags;
        last_flg_ = flag;
        if (use_pt) {
            last_exec_x_ = use_pt[0];
            last_exec_y_ = use_pt[1];
        }

        const bool prev_drag = g_in_palette_drag;
        g_in_palette_drag = true;
        orig(drag_mgr, use_pt, mod_flags, flag);
        g_in_palette_drag = prev_drag;

        LARGE_INTEGER done{};
        QueryPerformanceCounter(&done);
        last_done_qpc_ = done.QuadPart;
        last_dur_qpc_  = (done.QuadPart > now.QuadPart) ? (done.QuadPart - now.QuadPart) : 0LL;

        log_drag_diag(0, pt_xy, got_cursor ? &live : nullptr, lbtn_down, cap, mod_flags, flag, gap_ticks, last_dur_qpc_);
    }

private:
    static LRESULT CALLBACK settle_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
        try {
            return settle_wndproc_impl(hwnd, msg, wParam, lParam);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    static LRESULT settle_wndproc_impl(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_TIMER && wParam == kSettleTimerId) {
            auto* self = reinterpret_cast<PaletteDragCoalescer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            KillTimer(hwnd, kSettleTimerId);
            if (self) {
                self->settle_armed_ = false;
                HWND cap = GetCapture();
                if (cap && cap == self->settle_cap_ && IsWindow(cap)) {
                    POINT live{};
                    if (GetCursorPos(&live) && (live.x != self->last_exec_x_ || live.y != self->last_exec_y_)) {
                        POINT cli = live;
                        ScreenToClient(cap, &cli);
                        const WPARAM wp = (GetAsyncKeyState(VK_LBUTTON) < 0) ? MK_LBUTTON : 0u;
                        PostMessageW(cap, WM_MOUSEMOVE, wp, MAKELPARAM(cli.x, cli.y));
                    }
                }
            }
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    void ensure_settle_hwnd() noexcept {
        if (settle_hwnd_ && IsWindow(settle_hwnd_)) return;
        wchar_t cls[64]{};
        std::swprintf(cls, 64, L"CSPTurboDragSettle_%p", this);
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = &settle_wndproc;
        wc.lpszClassName = cls;
        settle_atom_ = RegisterClassExW(&wc);
        if (settle_atom_ != 0) {
            settle_hwnd_ = CreateWindowExW(
                0, reinterpret_cast<LPCWSTR>(static_cast<uintptr_t>(settle_atom_)),
                L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr
            );
            if (settle_hwnd_) {
                SetWindowLongPtrW(settle_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            }
        }
    }

    void arm_settle_timer_if_needed() noexcept {
        if (settle_armed_) return;
        HWND cap = GetCapture();
        if (!cap) return;
        ensure_settle_hwnd();
        if (settle_hwnd_) {
            settle_cap_ = cap;
            if (SetTimer(settle_hwnd_, kSettleTimerId, settle_ms_, nullptr) != 0) {
                settle_armed_ = true;
            }
        }
    }

    void cancel_settle_timer() noexcept {
        if (settle_armed_ && settle_hwnd_) {
            KillTimer(settle_hwnd_, kSettleTimerId);
            settle_armed_ = false;
        }
    }

    void log_drag_diag(
        int, const int32_t*, const POINT*, bool, HWND, uint32_t, int32_t, int64_t, int64_t
    ) const noexcept {
        // v3.7.29: Removed synchronous UI-thread _wfopen_s disk I/O during live drags!
    }

    int64_t  qpc_freq_           = 10000000LL;
    int64_t  min_interval_ticks_ = 40000LL;
    int64_t  max_interval_ticks_ = 80000LL;
    UINT     settle_ms_          = 6u;
    int64_t  last_done_qpc_      = 0;
    int64_t  last_dur_qpc_       = 0;
    int32_t  last_exec_x_        = 0x7FFFFFFF;
    int32_t  last_exec_y_        = 0x7FFFFFFF;
    uint32_t last_mod_           = 0xFFFFFFFFu;
    int32_t  last_flg_           = -1;
    ATOM     settle_atom_        = 0;
    HWND     settle_hwnd_        = nullptr;
    HWND     settle_cap_         = nullptr;
    bool     settle_armed_       = false;
    mutable int diag_count_      = 0;
};

// ============================================================================
// ENGINE 54 (v3.5.12 / v3.5.14): Fast Pure-Translation MoveWindow IAT Hook (USER32!MoveWindow)
//
// CSP's PWWindow::MoveWindow (0x141B4FE10) unconditionally calls USER32!MoveWindow
// with bRepaint=TRUE even when purely translating a top-level floating window on
// Windows DWM, triggering synchronous WM_WINDOWPOSCHANGING + WM_NCPAINT +
// uxtheme / custom-titlebar redraws (~70% of drag time!).
//
// When width & height are unchanged:
//   - Top-level no-op (exact same X, Y, W, H): return TRUE immediately.
//   - Pure translation during palette drag (top-level HWND on DWM): dispatch
//     SetWindowPos(..., SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
//     SWP_NOOWNERZORDER | SWP_NOSENDCHANGING | SWP_DEFERERASE | SWP_NOREDRAW)!
//   - Other pure translations: SetWindowPos(..., SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE).
// ============================================================================
using MoveWindowFn = BOOL(WINAPI*)(HWND hWnd, int X, int Y, int nWidth, int nHeight, BOOL bRepaint);

inline BOOL fast_move_window_iat(
    MoveWindowFn orig,
    HWND         hWnd,
    int          X,
    int          Y,
    int          nWidth,
    int          nHeight,
    BOOL         bRepaint,
    TurboStats&  stats,
    bool         track
) noexcept {
    if (hWnd && nWidth > 0 && nHeight > 0) {
        RECT rc{};
        if (GetWindowRect(hWnd, &rc)) {
            const int cur_w = rc.right - rc.left;
            const int cur_h = rc.bottom - rc.top;
            if (cur_w == nWidth && cur_h == nHeight) {
                const LONG_PTR style = GetWindowLongPtrW(hWnd, GWL_STYLE);
                const bool is_top_level = ((style & WS_CHILD) == 0);
                if (is_top_level && rc.left == X && rc.top == Y) {
                    if (track) stats.move_win_noop_skips.fetch_add(1, std::memory_order_relaxed);
                    return TRUE;
                }
                UINT swp_flags = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE |
                                 (bRepaint ? 0u : static_cast<UINT>(SWP_NOREDRAW));
                bool need_offscreen_repaint = false;
                if (is_top_level) {
                    const RECT new_rc{ X, Y, X + cur_w, Y + cur_h };
                    HMONITOR hm_old = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
                    HMONITOR hm_new = MonitorFromRect(&new_rc, MONITOR_DEFAULTTONEAREST);
                    auto inside_mon = [](const RECT& r, HMONITOR hm) noexcept -> bool {
                        if (!hm) return false;
                        MONITORINFO mi{ sizeof(mi) };
                        if (!GetMonitorInfoW(hm, &mi)) return false;
                        return r.left >= mi.rcMonitor.left && r.top >= mi.rcMonitor.top &&
                               r.right <= mi.rcMonitor.right && r.bottom <= mi.rcMonitor.bottom;
                    };
                    const bool old_inside = inside_mon(rc, hm_old);
                    const bool new_inside = inside_mon(new_rc, hm_new);
                    const bool same_mon_and_onscreen = old_inside && new_inside && (hm_old == hm_new);
                    const bool is_dragging = (g_in_palette_drag || (GetAsyncKeyState(VK_LBUTTON) < 0));
                    if (is_dragging) {
                        // Avoid synchronous WM_WINDOWPOSCHANGING / WM_ERASEBKGND / owner-zorder stalls during drag.
                        swp_flags |= SWP_NOOWNERZORDER | SWP_NOSENDCHANGING | SWP_DEFERERASE;
                    }
                    if (same_mon_and_onscreen && is_dragging) {
                        // On Windows DWM, top-level pure translation fully inside one monitor moves the
                        // GPU composition surface without synchronous WM_NCPAINT stalls!
                        swp_flags |= SWP_NOREDRAW;
                    } else if (!same_mon_and_onscreen) {
                        // Window is partially off-screen or crossing monitors: NEVER suppress redraw,
                        // otherwise newly exposed off-screen regions fail to repaint!
                        swp_flags &= ~static_cast<UINT>(SWP_NOREDRAW);
                        need_offscreen_repaint = (bRepaint != FALSE);
                    }
                }
                if (track) stats.move_win_fast_swp.fetch_add(1, std::memory_order_relaxed);
                const BOOL ok = ::SetWindowPos(hWnd, nullptr, X, Y, 0, 0, swp_flags);
                if (ok && need_offscreen_repaint) {
                    // Async coalesced invalidation (no RDW_FRAME / RDW_UPDATENOW synchronous stall during drag!)
                    RedrawWindow(hWnd, nullptr, nullptr,
                                 RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
                }
                return ok;
            }
        }
    }
    return orig(hWnd, X, Y, nWidth, nHeight, bRepaint);
}

// ============================================================================
// ENGINE 55 (v3.5.14): EnumDisplayMonitors 500ms Cache (USER32!EnumDisplayMonitors IAT)
//
// DragHandler (0x141E71DE0) calls BOTH 0x1419F6AD0 and 0x141E70CA0 -> 0x141A18340
// -> USER32!EnumDisplayMonitors on EVERY drag pixel (~10% of drag CPU in
// NtUserEnumDisplayMonitors!). Caching the monitor list for 500ms eliminates
// 100% of kernel display enumeration syscalls during window/palette drags!
// ============================================================================
using EnumDisplayMonitorsFn = BOOL(WINAPI*)(HDC hdc, LPCRECT lprcClip, MONITORENUMPROC lpfnEnum, LPARAM dwData);

inline BOOL fast_enum_display_monitors_iat(
    EnumDisplayMonitorsFn orig,
    HDC                   hdc,
    LPCRECT               lprcClip,
    MONITORENUMPROC       lpfnEnum,
    LPARAM                dwData
) noexcept {
    if (hdc != nullptr || lprcClip != nullptr || lpfnEnum == nullptr) {
        return orig(hdc, lprcClip, lpfnEnum, dwData);
    }
    struct MonItem {
        HMONITOR hmon;
        RECT     rc;
    };
    struct MonCache {
        uint64_t expires_ms = 0;
        size_t   count      = 0;
        MonItem  items[16]{};
    };
    thread_local MonCache t_cache{};

    const uint64_t now = GetTickCount64();
    if (t_cache.expires_ms <= now || t_cache.count == 0) {
        t_cache.count = 0;
        const MONITORENUMPROC collector = [](HMONITOR hm, HDC, LPRECT lprc, LPARAM param) -> BOOL {
            auto* c = reinterpret_cast<MonCache*>(param);
            if (c->count < 16u && hm) {
                c->items[c->count].hmon = hm;
                c->items[c->count].rc   = lprc ? *lprc : RECT{};
                ++c->count;
            }
            return TRUE;
        };
        if (!orig(nullptr, nullptr, collector, reinterpret_cast<LPARAM>(&t_cache)) || t_cache.count == 0) {
            t_cache.expires_ms = 0;
            return orig(hdc, lprcClip, lpfnEnum, dwData);
        }
        t_cache.expires_ms = now + 500ULL;
    }

    for (size_t i = 0; i < t_cache.count; ++i) {
        RECT r = t_cache.items[i].rc;
        if (!lpfnEnum(t_cache.items[i].hmon, nullptr, &r, dwData)) {
            break;
        }
    }
    return TRUE;
}

// ============================================================================
// ENGINE 11b: Persistent GDI memDC + 2048-Entry LRU Text Measure Cache (0x141B6A1F0)
// Eliminates GetDC/CreateCompatibleDC/ReleaseDC/SelectObject/GetTextExtentPoint32W/
// DrawTextW(DT_CALCRECT)/DeleteDC storm during BOTH tool switching & timeline scrub!
// ============================================================================
using GDITextMeasureFn = uint64_t(__fastcall*)(void* font, void* pw_str, int32_t flags);

class GDITextMeasureCache {
public:
    void init(uint8_t* exe_base) {
        // CSP 5.2.1.0 verified GDI Measure Cache RVAs + zero-RVA inline PWString getters
        fn_str_len_    = +[](void* s) -> int32_t {
            if (!s) return 0;
            return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(s) + 0x18);
        };
        fn_str_data_   = +[](void* s) -> const wchar_t* {
            if (!s) return L"";
            const auto* p = reinterpret_cast<const uint8_t*>(s);
            const auto* heap = *reinterpret_cast<const wchar_t* const*>(p + 0x08);
            return heap ? heap : reinterpret_cast<const wchar_t*>(p + 0x20);
        };
        fn_conv_flags_ = g_sym_table.helper_fn<IntIntFn>("GDIText::ConvertFlags");
    }

    // Returns true if handled via persistent memDC + cache (writing *out_packed_wh);
    // returns false to fall back cleanly to stock 0x141B6A1F0.
    bool measure_fast(
        void* font,
        void* pw_str,
        int32_t flags,
        uint64_t* out_packed_wh,
        TurboStats& stats,
        bool track,
        bool tag_title = false,
        const char* version_str = nullptr
    ) {
        if (!font || !pw_str) {
            *out_packed_wh = 0;
            return true;
        }
        HFONT hFont = *reinterpret_cast<HFONT*>(font);
        if (!hFont) {
            *out_packed_wh = 0;
            return true;
        }
        int32_t str_len = fn_str_len_(pw_str);
        if (str_len <= 0) {
            *out_packed_wh = 0;
            return true;
        }
        const wchar_t* wstr = fn_str_data_(pw_str);
        if (!wstr) return false;

        wchar_t tagged_buf[320];
        if (tag_title) {
            int32_t new_len = 0;
            if (maybe_tag_custom_title_bar(wstr, str_len, tagged_buf, 320, new_len, version_str)) {
                wstr    = tagged_buf;
                str_len = new_len;
            }
        }

        LOGFONTW lf{};
        const bool have_lf = cached_get_logfontw(hFont, lf);
        const bool is_vert = have_lf && (lf.lfEscapement == 2700);

        const bool cacheable = have_lf && (str_len <= 256);
        uint64_t key_hash = 0;
        if (cacheable) {
            key_hash = compute_key_hash(lf, flags, wstr, str_len);
            if (try_lookup(key_hash, lf, flags, wstr, str_len, out_packed_wh)) {
                if (track) stats.gdi_measure_hits.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }

        MeasureDC& mdc = tls_dc();
        if (!mdc.ensure()) return false;

        HGDIOBJ old_font = SelectObject(mdc.hdc, hFont);
        if (!old_font) return false;

        uint32_t out_w = 0, out_h = 0;
        if ((flags & 0x18) == 0) {
            SIZE sz{};
            if (GetTextExtentPoint32W(mdc.hdc, wstr, str_len, &sz)) {
                if (is_vert) {
                    out_w = static_cast<uint32_t>(sz.cy);
                    out_h = static_cast<uint32_t>(sz.cx);
                } else {
                    out_w = static_cast<uint32_t>(sz.cx);
                    out_h = static_cast<uint32_t>(sz.cy);
                }
            }
        } else {
            const uint32_t dt = static_cast<uint32_t>(fn_conv_flags_(flags)) | DT_CALCRECT;
            RECT rc{ 0, 0, 0, 0 };
            if (DrawTextW(mdc.hdc, wstr, str_len, &rc, dt)) {
                out_w = static_cast<uint32_t>(rc.right - rc.left);
                out_h = static_cast<uint32_t>(rc.bottom - rc.top);
            }
        }
        SelectObject(mdc.hdc, old_font);

        const uint64_t packed = static_cast<uint64_t>(out_w) | (static_cast<uint64_t>(out_h) << 32);
        *out_packed_wh = packed;

        if (cacheable) {
            store(key_hash, lf, flags, wstr, str_len, packed);
        }
        if (track) stats.gdi_measure_misses.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

private:
    using Int1Fn   = int32_t(__fastcall*)(void*);
    using IntIntFn = int32_t(__fastcall*)(int32_t);
    using WStr1Fn  = const wchar_t*(__fastcall*)(void*);

    struct MeasureDC {
        HDC hdc = nullptr;
        ~MeasureDC() {
            if (hdc) { DeleteDC(hdc); hdc = nullptr; }
        }
        bool ensure() {
            if (hdc) return true;
            HDC screen = GetDC(nullptr);
            if (!screen) return false;
            hdc = CreateCompatibleDC(screen);
            ReleaseDC(nullptr, screen);
            return hdc != nullptr;
        }
    };

    static MeasureDC& tls_dc() {
        thread_local MeasureDC mdc;
        return mdc;
    }

    struct Entry {
        uint64_t seq      = 0;
        int32_t  flags    = 0;
        uint64_t packed   = 0;
        LOGFONTW lf{};
        std::wstring text;
    };

    static constexpr size_t kMaxEntries = 2048;
    std::mutex mtx_;
    std::unordered_map<uint64_t, Entry> cache_;
    uint64_t seq_ = 0;

    static uint64_t fnv1a(uint64_t h, const void* data, size_t len) {
        const auto* p = reinterpret_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    }

    static uint64_t compute_key_hash(const LOGFONTW& lf, int32_t flags, const wchar_t* wstr, int32_t len) {
        uint64_t hv = 14695981039346656037ULL;
        hv = fnv1a(hv, &lf, sizeof(LOGFONTW));
        hv = fnv1a(hv, &flags, sizeof(flags));
        hv = fnv1a(hv, wstr, static_cast<size_t>(len) * sizeof(wchar_t));
        return hv;
    }

    bool try_lookup(uint64_t key_hash, const LOGFONTW& lf, int32_t flags, const wchar_t* wstr, int32_t len, uint64_t* out) {
        std::lock_guard<std::mutex> lk(mtx_);
        auto it = cache_.find(key_hash);
        if (it == cache_.end()) return false;
        Entry& e = it->second;
        if (e.flags != flags || e.text.size() != static_cast<size_t>(len) ||
            std::memcmp(&e.lf, &lf, sizeof(LOGFONTW)) != 0 ||
            std::memcmp(e.text.data(), wstr, static_cast<size_t>(len) * sizeof(wchar_t)) != 0) {
            return false;
        }
        e.seq = ++seq_;
        *out = e.packed;
        return true;
    }

    void store(uint64_t key_hash, const LOGFONTW& lf, int32_t flags, const wchar_t* wstr, int32_t len, uint64_t packed) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (cache_.size() >= kMaxEntries) {
            auto oldest = cache_.begin();
            for (auto it = cache_.begin(); it != cache_.end(); ++it) {
                if (it->second.seq < oldest->second.seq) oldest = it;
            }
            cache_.erase(oldest);
        }
        Entry e{};
        e.seq    = ++seq_;
        e.flags  = flags;
        e.packed = packed;
        e.lf     = lf;
        e.text.assign(wstr, static_cast<size_t>(len));
        cache_[key_hash] = std::move(e);
    }

    Int1Fn   fn_str_len_    = nullptr;
    WStr1Fn  fn_str_data_   = nullptr;
    IntIntFn fn_conv_flags_ = nullptr;
};

// ============================================================================
// ENGINE 13: Zero-Atomic Pointer-Only IsDescendantLayer DFS (0x1422A1100)
// Stock 0x1422A1100 passes boost::shared_ptr<PWLayer> BY VALUE on every
// recursive node visit -> 2 LOCK XADD bus locks per layer node (10% of scrub!).
// Exact Win64 ABI: callee destroys target_sp (releases target_sp->ctrl ONCE).
// ============================================================================
using IsDescendantLayerFn = int32_t(__fastcall*)(void* node, BoostSharedPtr* target_sp);

inline bool fast_is_descendant_dfs(const void* node, const void* target_ptr, uint64_t& visited, int depth = 0) {
    if (!node || depth >= 128) return false;
    // Dynamic PWLayer children vector from CspSymbolTable
    const auto* base = reinterpret_cast<const uint8_t*>(node);
    const auto* beg  = *reinterpret_cast<BoostSharedPtr* const*>(base + g_csp_structs.pwlayer_children_beg);
    const auto* end  = *reinterpret_cast<BoostSharedPtr* const*>(base + g_csp_structs.pwlayer_children_end);
    if (!beg || end <= beg) return false;

    const ptrdiff_t count = end - beg;
    for (ptrdiff_t i = 0; i < count; ++i) {
        const void* child = beg[i].ptr;
        ++visited;
        if (child == target_ptr) return true;
        if (child && fast_is_descendant_dfs(child, target_ptr, visited, depth + 1)) {
            return true;
        }
    }
    return false;
}

inline int32_t fast_is_descendant_layer(
    void* node,
    BoostSharedPtr* target_sp,
    TurboStats& stats,
    bool track
) {
    const void* target_ptr = target_sp ? target_sp->ptr : nullptr;
    uint64_t visited = 0;
    bool found = false;
    bool used_parent_walk = false;

    if (node != nullptr && target_ptr != nullptr && node != target_ptr) {
        // Dynamic PWLayer parent weak_ptr from CspSymbolTable
        const void* cur = target_ptr;
        int hops = 0;
        for (; hops < 128 && cur; ++hops) {
            const auto* cb = reinterpret_cast<const uint8_t*>(cur);
            const auto* rep = *reinterpret_cast<const uint8_t* const*>(cb + g_csp_structs.pwlayer_parent_ctrl);
            if (!rep || *reinterpret_cast<const int32_t*>(rep + 8) <= 0) {
                break;
            }
            const void* parent = *reinterpret_cast<void* const*>(cb + g_csp_structs.pwlayer_parent_px);
            if (!parent) break;
            ++visited;
            if (parent == node) {
                found = true;
                used_parent_walk = true;
                break;
            }
            cur = parent;
        }

        if (!found) {
            if (hops > 0 && hops < 128) {
                // Walked cleanly up >=1 live parent links all the way to the tree root
                // without encountering `node` -> guaranteed NOT a descendant!
                used_parent_walk = true;
            } else {
                // Detached node or unlinked test node -> exact zero-atomic DFS fallback
                found = fast_is_descendant_dfs(node, target_ptr, visited, 0);
            }
        }
    } else if (node != nullptr && target_ptr == nullptr) {
        // Preserve exact stock behavior if target_ptr is null (rare: checks if any child ptr is null)
        found = fast_is_descendant_dfs(node, target_ptr, visited, 0);
    }

    // Callee-owned by-value shared_ptr release (exact match to 0x1422A1196..0x1422A1256)
    if (target_sp && target_sp->ctrl) {
        RTDynamicCastVtableCache::sp_release(target_sp->ctrl);
    }

    if (track) {
        stats.descendant_fast_calls.fetch_add(1, std::memory_order_relaxed);
        stats.descendant_nodes_visited.fetch_add(visited, std::memory_order_relaxed);
        if (used_parent_walk) {
            stats.descendant_parent_walks.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return found ? 1 : 0;
}

// ============================================================================
// ENGINE 19: Burst-Coalescing InvalidateRect Guard (0x141B4EBB5)
//
// During Undo & Copy/Paste, CSP rebuilds thousands of layer/timeline rows and
// calls PWWindow::InvalidateRect (0x141B4EBB0) thousands of times on the SAME
// HWND before returning to the message loop (~15% of 25s Copy/Paste & 13s Undo
// freezes!).
//
// Coalesces redundant sub-rect invalidations per HWND within a short 8ms/epoch
// window; after 4 calls to the same HWND in one burst, issues ONE full-client
// InvalidateRect(hwnd, nullptr, FALSE) and skips all remaining redundant calls
// in 3 ns (zero missed repaints; resets immediately on paint or after 8 ms!).
// ============================================================================
using InvalidateRectInnerFn = void(__fastcall*)(void* pw_win, const int32_t* rect);

class InvalidateRectCoalescer {
public:
    void bump_paint_epoch() noexcept {
        paint_epoch_.fetch_add(1, std::memory_order_release);
    }

    // v3.7.2 Per-HWND paint epoch bump (stored in static side-table so sizeof(InvalidateRectCoalescer)
    // remains 100% Gen-0 ABI identical!). Prevents a paint on HWND A from thrashing HWND B's coalescing!
    void bump_paint_epoch_for(HWND hwnd) noexcept {
        if (!hwnd) {
            bump_paint_epoch();
            return;
        }
        auto& tbl = hwnd_epoch_table();
        const size_t h = hash_hwnd(hwnd);
        tbl[h].fetch_add(1, std::memory_order_release);
    }

    const std::atomic<uint64_t>* paint_epoch_ptr() const noexcept {
        return &paint_epoch_;
    }

    // Returns true if handled (either skipped or called ::InvalidateRect directly).
    bool invalidate_fast(
        void*       pw_win,
        const int32_t* rect,
        uint32_t    burst_threshold,
        uint32_t    window_ms,
        TurboStats& stats,
        bool        track
    ) noexcept {
        if (!pw_win || !rect) return true;
        HWND hwnd = *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(pw_win) + 0xD0);
        if (!hwnd) return true;

        const int32_t x0 = rect[0], y0 = rect[1], x1 = rect[2], y1 = rect[3];
        if (x0 >= x1 || y0 >= y1) return true;

        struct SubRect { int32_t x0, y0, x1, y1; };
        struct Slot {
            HWND     hwnd              = nullptr;
            SubRect  rects[8]{};
            uint8_t  rect_count        = 0;
            uint8_t  rect_next         = 0;
            uint64_t stamp_us          = 0;
            uint64_t burst_stamp_us    = 0;
            uint64_t epoch             = 0;
            uint64_t size_check_us     = 0;
            uint32_t burst_calls       = 0;
            bool     full_dirty        = false;
            bool     is_large_canvas   = false;
        };
        static constexpr size_t kSlots = 16;
        static thread_local std::unique_ptr<Slot[]> slots_ptr;
        if (!slots_ptr) {
            slots_ptr.reset(new (std::nothrow) Slot[kSlots]{});
            if (!slots_ptr) return false;
        }
        Slot* const slots = slots_ptr.get();
        thread_local size_t next_evict = 0;

        // v3.7.40 Engine 19v2: Retain all invalidated rects in rects[0..7] across the ENTIRE
        // current paint epoch (match->epoch == epoch, up to 30ms safety cap!) — because Win32's
        // update region for hwnd STILL holds every rect already passed to ::InvalidateRect until
        // WM_PAINT bumps the epoch! Also pins the largest rect in rects[0] so small ruler/cursor
        // invalidates never evict a full-canvas rect. Eliminates ~80% of NtUserInvalidateRect
        // kernel lock storms (311 samples = 8.6% UI thread!) with ZERO visual staleness!
        static int64_t s_qpc_freq = []() noexcept {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            return (f.QuadPart > 0) ? f.QuadPart : 10000000LL;
        }();
        LARGE_INTEGER now_li{};
        QueryPerformanceCounter(&now_li);
        const uint64_t now_us = static_cast<uint64_t>((now_li.QuadPart * 1000000LL) / s_qpc_freq);
        const uint64_t eff_window_us = static_cast<uint64_t>(window_ms < 1u ? window_ms : 1u) * 1000ULL;
        const uint64_t epoch  = paint_epoch_.load(std::memory_order_relaxed) +
                                hwnd_epoch_table()[hash_hwnd(hwnd)].load(std::memory_order_relaxed);

        Slot* match = nullptr;
        for (size_t i = 0; i < kSlots; ++i) {
            if (slots[i].hwnd == hwnd) {
                match = &slots[i];
                break;
            }
        }

        if (match && match->epoch == epoch) {
            // Once upgraded to full-client dirty in the current paint epoch (before WM_PAINT runs!),
            // keep skipping redundant per-row InvalidateRect syscalls (3ms = 333Hz ceiling, never caps 165Hz!).
            if (match->full_dirty && (now_us - match->stamp_us) < 3000ULL) {
                if (track) stats.invalidate_skipped.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            if ((now_us - match->stamp_us) < 30000ULL) {
                // Skip if contained inside ANY already-invalidated rect in this same paint epoch!
                for (uint8_t ri = 0; ri < match->rect_count; ++ri) {
                    const SubRect& sr = match->rects[ri];
                    if (x0 >= sr.x0 && y0 >= sr.y0 && x1 <= sr.x1 && y1 <= sr.y1) {
                        if (track) stats.invalidate_skipped.fetch_add(1, std::memory_order_relaxed);
                        return true;
                    }
                }
                // Pin the largest rect in rects[0] so full-viewport invalidates are never evicted by
                // ruler/scrollbar/cursor sub-rects during the same paint epoch!
                const int64_t new_area = static_cast<int64_t>(x1 - x0) * static_cast<int64_t>(y1 - y0);
                const int64_t r0_area  = (match->rect_count > 0u)
                    ? static_cast<int64_t>(match->rects[0].x1 - match->rects[0].x0) *
                      static_cast<int64_t>(match->rects[0].y1 - match->rects[0].y0)
                    : -1LL;
                if (new_area > r0_area) {
                    if (match->rect_count < 8u) {
                        match->rects[match->rect_count++] = match->rects[0];
                    } else {
                        const uint8_t ev = static_cast<uint8_t>(1u + (match->rect_next % 7u));
                        ++match->rect_next;
                        match->rects[ev] = match->rects[0];
                    }
                    match->rects[0] = SubRect{ x0, y0, x1, y1 };
                } else if (match->rect_count < 8u) {
                    match->rects[match->rect_count++] = SubRect{ x0, y0, x1, y1 };
                } else {
                    const uint8_t ev = static_cast<uint8_t>(1u + (match->rect_next % 7u));
                    ++match->rect_next;
                    match->rects[ev] = SubRect{ x0, y0, x1, y1 };
                }

                if ((now_us - match->burst_stamp_us) < eff_window_us) {
                    ++match->burst_calls;
                } else {
                    match->burst_stamp_us = now_us;
                    match->burst_calls    = 1u;
                }

                // v3.7.27: NEVER upgrade large canvas / main-frame windows to nullptr full-client
                // dirty! Rapid Wintab brush dabs + overlays easily hit 32 invalidates/4ms; upgrading
                // turns a 64x64 brush dab into a full 3413x1920 26 MB repaint (~160x more pixels!).
                // Keep full-dirty burst coalescing strictly for smaller list/palette windows where
                // Copy/Paste/Undo row-storm freezes occur!
                if (!match->is_large_canvas && match->burst_calls >= burst_threshold) {
                    match->full_dirty = true;
                    match->stamp_us   = now_us;
                    ::InvalidateRect(hwnd, nullptr, FALSE);
                    if (track) stats.invalidate_called.fetch_add(1, std::memory_order_relaxed);
                    return true;
                }
                RECT r{ x0, y0, x1, y1 };
                ::InvalidateRect(hwnd, &r, FALSE);
                if (track) stats.invalidate_called.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }

        const bool same_hwnd = (match != nullptr && match->hwnd == hwnd);
        if (!match) {
            match = &slots[next_evict & (kSlots - 1u)];
            ++next_evict;
        }
        match->hwnd           = hwnd;
        match->rects[0]       = SubRect{ x0, y0, x1, y1 };
        match->rect_count     = 1;
        match->rect_next      = 0;
        match->stamp_us       = now_us;
        match->burst_stamp_us = now_us;
        match->epoch          = epoch;
        match->burst_calls    = 1;
        match->full_dirty     = false;
        // Cache GetClientRect result per HWND for 500ms (eliminates redundant kernel queries!)
        if (!same_hwnd || (now_us - match->size_check_us) >= 500000ULL) {
            RECT cli{};
            match->is_large_canvas = (GetClientRect(hwnd, &cli) &&
                                      (cli.right - cli.left) >= 600 && (cli.bottom - cli.top) >= 400);
            match->size_check_us = now_us;
        }

        RECT r{ x0, y0, x1, y1 };
        ::InvalidateRect(hwnd, &r, FALSE);
        if (track) stats.invalidate_called.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

private:
    static constexpr size_t kHwndEpochBuckets = 64u;
    static inline size_t hash_hwnd(HWND h) noexcept {
        const uintptr_t v = reinterpret_cast<uintptr_t>(h);
        return static_cast<size_t>(((v >> 4) ^ (v >> 11) ^ (v >> 18)) & (kHwndEpochBuckets - 1u));
    }
    static inline std::atomic<uint64_t>(&hwnd_epoch_table())[kHwndEpochBuckets] {
        static std::atomic<uint64_t> tbl[kHwndEpochBuckets]{};
        return tbl;
    }

    std::atomic<uint64_t> paint_epoch_{1};
};

// ============================================================================
// ENGINE 20: COMCTL32 Tooltip O(N^2) Storm Guard (0x141B42650)
//
// During Copy/Paste and Undo on animation files, CSP calls TooltipAdd
// (0x141B42650) thousands of times for scrolling layer/timeline rows, sending
// TTM_ADDTOOLW (with TTF_SUBCLASS -> SetWindowSubclass + GetPropW) +
// TTM_SETMAXTIPWIDTH + TTM_DELTOOLW over COMCTL32's flat O(N) array -> O(N^2)
// (~45-55% of BOTH the 25-second Copy/Paste freeze and 13-second Undo freeze!).
//
// Reads [win + 0x1A8] (exact std::map::size() of registered tooltips on `win`).
// Small toolbars/palettes (<= tooltip_max_per_window) keep 100% normal hover
// tooltips; giant scrolling lists or rapid rebuild bursts (> tooltip_burst_limit
// per 100ms) cleanly return 0 (exact same return value CSP uses when tooltips
// are disabled), preventing both TTM_ADDTOOLW and future TTM_DELTOOLW storms!
// ============================================================================
using TooltipAddFn = uint64_t(__fastcall*)(void* pw_win, const int32_t* rect);

class TooltipStormGuard {
public:
    static bool should_suppress(
        void*       pw_win,
        uint32_t    max_per_window,
        uint32_t    burst_limit_100ms,
        uint64_t    now_ms
    ) noexcept {
        if (!pw_win) return false;
        if (max_per_window == 0) return true;

        // Verified at 0x141B427FA: [win + 0x1A0] is std::map, [win + 0x1A8] is map._Mysize!
        const uint64_t cur_count = *reinterpret_cast<const uint64_t*>(
            reinterpret_cast<const uint8_t*>(pw_win) + 0x1A8
        );
        if (cur_count >= static_cast<uint64_t>(max_per_window)) {
            return true;
        }

        if (burst_limit_100ms > 0) {
            thread_local uint64_t win_start_ms = 0;
            thread_local uint32_t win_adds     = 0;
            if (now_ms - win_start_ms >= 100ULL) {
                win_start_ms = now_ms;
                win_adds     = 1;
            } else if (++win_adds > burst_limit_100ms) {
                return true;
            }
        }
        return false;
    }
};

// ============================================================================
// ENGINE 36 (v3.4.1): Tool Property UI Rebuild Burst Coalescer
//
// Profile 220021 proved that ~75% of the remaining Copy/Paste/Undo freeze
// (228 inclusive samples = ~3.5s!) is CSP's event broadcaster (0x141AF6460 ->
// 0x141A20ED0 -> 0x141195070) synchronously calling:
//   - UpdateToolPropertyView     (0x1411C8100, 15B prologue)
//   - RebuildToolOptionControls  (0x1411A92E0, 15B prologue)
// dozens/hundreds of times in a tight burst during a single Copy/Paste/Undo,
// tearing down and recreating every PWToolOptionControl widget on every event!
//
// Coalescing design:
//   - First call runs IMMEDIATELY (0ms latency for normal tool/layer clicks!).
//   - Any 2nd+ call arriving on the UI thread within 25ms takes ownership of
//     the callee-owned BoostSharedPtr (deduplicating by ptr and OR-ing flags)
//     and posts a single WM_APP+0x56 deferred flush to our UI message window.
//   - When Copy/Paste/Undo returns to the UI message loop (~1ms later), the
//     final coalesced rebuild executes ONCE -> 100% accurate Tool Property UI
//     with ~50-100x fewer synchronous widget rebuilds!
// ============================================================================
using UpdateToolPropViewFn  = void(__fastcall*)(BoostSharedPtr* view_sp_byval);
using RebuildToolOptCtrlsFn = void(__fastcall*)(BoostSharedPtr* container_sp_byval, int32_t a2, int32_t a3, int32_t a4, int32_t a5);

class ToolPropertyRebuildCoalescer {
public:
    // Must remain distinct from kMsgFeaturesPanelAction (0x55), kMsgHotReload (0x56),
    // SmoothViewportEngine::kMsgSmoothTick (0x57), and kMsgEmptyEyeRecheck (0x7A).
    static constexpr UINT     kMsgFlushToolOptRebuild = WM_APP + 0x58u;
    static constexpr uint64_t kBurstWindowMs          = 25ULL;
    static constexpr size_t   kMaxPending             = 8u;

    void on_update_view(
        UpdateToolPropViewFn orig,
        BoostSharedPtr*      view_sp,
        HWND                 msg_hwnd,
        DWORD                ui_tid,
        bool                 enabled,
        TurboStats&          stats,
        bool                 track
    ) {
        if (!enabled || !view_sp || !view_sp->ptr || !msg_hwnd ||
            (ui_tid != 0 && GetCurrentThreadId() != ui_tid) || in_flush_) {
            ++in_update_view_;
            orig(view_sp);
            --in_update_view_;
            return;
        }

        const uint64_t now = GetTickCount64();
        if (last_exec_ms_ == 0 || (now - last_exec_ms_) >= kBurstWindowMs) {
            last_exec_ms_ = now;
            if (track) stats.toolopt_rebuild_immediate.fetch_add(1, std::memory_order_relaxed);
            ++in_update_view_;
            orig(view_sp);
            --in_update_view_;
            return;
        }

        // Burst repeat within 25ms -> coalesce onto single deferred UI-loop flush!
        bool merged = false;
        for (size_t i = 0; i < pending_view_count_; ++i) {
            if (pending_views_[i].ptr == view_sp->ptr) {
                RTDynamicCastVtableCache::sp_release(view_sp->ctrl);
                view_sp->ptr  = nullptr;
                view_sp->ctrl = nullptr;
                merged = true;
                break;
            }
        }
        if (!merged) {
            if (pending_view_count_ >= kMaxPending) {
                // Rare >8 distinct views -> execute immediately rather than dropping
                ++in_update_view_;
                orig(view_sp);
                --in_update_view_;
                return;
            }
            pending_views_[pending_view_count_++] = *view_sp;
            view_sp->ptr  = nullptr;
            view_sp->ctrl = nullptr;
        }

        last_exec_ms_ = now;
        if (track) stats.toolopt_rebuild_coalesced.fetch_add(1, std::memory_order_relaxed);
        schedule_flush(msg_hwnd);
    }

    void on_rebuild_opts(
        RebuildToolOptCtrlsFn orig,
        BoostSharedPtr*       sp,
        int32_t               a2,
        int32_t               a3,
        int32_t               a4,
        int32_t               a5,
        HWND                  msg_hwnd,
        DWORD                 ui_tid,
        bool                  enabled,
        TurboStats&           stats,
        bool                  track
    ) {
        if (!enabled || !sp || !sp->ptr || !msg_hwnd ||
            (ui_tid != 0 && GetCurrentThreadId() != ui_tid) || in_flush_ || in_update_view_ > 0) {
            orig(sp, a2, a3, a4, a5);
            return;
        }

        const uint64_t now = GetTickCount64();
        if (last_exec_ms_ == 0 || (now - last_exec_ms_) >= kBurstWindowMs) {
            last_exec_ms_ = now;
            if (track) stats.toolopt_rebuild_immediate.fetch_add(1, std::memory_order_relaxed);
            orig(sp, a2, a3, a4, a5);
            return;
        }

        bool merged = false;
        for (size_t i = 0; i < pending_opt_count_; ++i) {
            if (pending_opts_[i].sp.ptr == sp->ptr) {
                pending_opts_[i].a2 |= a2;
                pending_opts_[i].a3 |= a3;
                pending_opts_[i].a4 |= a4;
                pending_opts_[i].a5 |= a5;
                RTDynamicCastVtableCache::sp_release(sp->ctrl);
                sp->ptr  = nullptr;
                sp->ctrl = nullptr;
                merged = true;
                break;
            }
        }
        if (!merged) {
            if (pending_opt_count_ >= kMaxPending) {
                orig(sp, a2, a3, a4, a5);
                return;
            }
            pending_opts_[pending_opt_count_++] = PendingOpt{ *sp, a2, a3, a4, a5 };
            sp->ptr  = nullptr;
            sp->ctrl = nullptr;
        }

        last_exec_ms_ = now;
        if (track) stats.toolopt_rebuild_coalesced.fetch_add(1, std::memory_order_relaxed);
        schedule_flush(msg_hwnd);
    }

    void flush_on_ui_thread(
        UpdateToolPropViewFn  orig_view,
        RebuildToolOptCtrlsFn orig_opt,
        TurboStats&           stats,
        bool                  track
    ) {
        flush_posted_ = false;
        if (in_flush_) return;
        in_flush_ = true;

        BoostSharedPtr views[kMaxPending]{};
        const size_t nv = pending_view_count_;
        for (size_t i = 0; i < nv; ++i) views[i] = pending_views_[i];
        pending_view_count_ = 0;

        PendingOpt opts[kMaxPending]{};
        const size_t no = pending_opt_count_;
        for (size_t i = 0; i < no; ++i) opts[i] = pending_opts_[i];
        pending_opt_count_ = 0;

        for (size_t i = 0; i < nv; ++i) {
            if (views[i].ptr && orig_view) {
                ++in_update_view_;
                orig_view(&views[i]);
                --in_update_view_;
                if (track) stats.toolopt_rebuild_flushed.fetch_add(1, std::memory_order_relaxed);
            } else if (views[i].ctrl) {
                RTDynamicCastVtableCache::sp_release(views[i].ctrl);
            }
        }
        for (size_t i = 0; i < no; ++i) {
            if (opts[i].sp.ptr && orig_opt) {
                orig_opt(&opts[i].sp, opts[i].a2, opts[i].a3, opts[i].a4, opts[i].a5);
                if (track) stats.toolopt_rebuild_flushed.fetch_add(1, std::memory_order_relaxed);
            } else if (opts[i].sp.ctrl) {
                RTDynamicCastVtableCache::sp_release(opts[i].sp.ctrl);
            }
        }

        last_exec_ms_ = GetTickCount64();
        in_flush_ = false;
    }

    void shutdown(bool process_terminating) noexcept {
        if (!process_terminating) {
            for (size_t i = 0; i < pending_view_count_; ++i) {
                if (pending_views_[i].ctrl) RTDynamicCastVtableCache::sp_release(pending_views_[i].ctrl);
            }
            for (size_t i = 0; i < pending_opt_count_; ++i) {
                if (pending_opts_[i].sp.ctrl) RTDynamicCastVtableCache::sp_release(pending_opts_[i].sp.ctrl);
            }
        }
        pending_view_count_ = 0;
        pending_opt_count_  = 0;
        flush_posted_       = false;
    }

    size_t pending_view_count() const noexcept { return pending_view_count_; }
    size_t pending_opt_count()  const noexcept { return pending_opt_count_; }
    bool   has_pending()        const noexcept { return pending_view_count_ > 0u || pending_opt_count_ > 0u; }

private:
    struct PendingOpt {
        BoostSharedPtr sp{};
        int32_t        a2 = 0;
        int32_t        a3 = 0;
        int32_t        a4 = 0;
        int32_t        a5 = 0;
    };

    void schedule_flush(HWND msg_hwnd) noexcept {
        if (!flush_posted_ && msg_hwnd) {
            flush_posted_ = true;
            PostMessageW(msg_hwnd, kMsgFlushToolOptRebuild, 0, 0);
        }
    }

    BoostSharedPtr pending_views_[kMaxPending]{};
    size_t         pending_view_count_ = 0;
    PendingOpt     pending_opts_[kMaxPending]{};
    size_t         pending_opt_count_  = 0;
    uint64_t       last_exec_ms_       = 0;
    int            in_update_view_     = 0;
    bool           in_flush_           = false;
    bool           flush_posted_       = false;
};

// ============================================================================
// WM_TIMER Anti-Starvation & Exact UndoDelayInterval Pacer (v3.7.56)
//
// In Win32 GetMessageW(), WM_TIMER (0x0113) has the lowest priority — even lower
// than WM_PAINT, WM_MOUSEMOVE, and posted Wintab WT_PACKET (0x7FF0) messages.
// During continuous stylus hover/drawing (250-300Hz WT_PACKET) combined with
// Engine 69v5 synchronous post-dispatch UpdateWindow(), the thread queue stays
// non-empty, starving CSP's main-window WM_TIMER (wParam=1, driving PWTimer::OnTick
// @ 0x141A45110) by 50-350ms+. That starves PWUndoModel's UndoDelayInterval timer
// (event_id 0x100014AE @ [PWUndoModel+0xA0], delay at +0xB8), causing strokes drawn
// farther apart than the user's Preferences -> Performance -> Undo delay (e.g. 230ms)
// to stay unfinalized ([action+0x40] == 0) and merge into a single Undo entry!
//
// Two-tier defense (pure UI thread, zero lock contention):
//   1. General WM_TIMER anti-starvation: whenever >= 8ms elapses without a natural
//      WM_TIMER on CSP's main canvas HWND while higher-priority messages are flowing,
//      pump one queued WM_TIMER via PeekMessageW(..., WM_TIMER, WM_TIMER, PM_REMOVE).
//   2. Exact UndoDelayInterval deadline enforcement: track [PWUndoModel+0xA0] start/stop
//      and [PWUndoModel+0xB8] delay_ms; once now_us >= start_us + delay_us + 2ms slack,
//      pump WM_TIMER immediately (and fall back to a rate-limited SendMessageW(hwnd,
//      WM_TIMER, 1, 0) if Windows' 15.6ms SetTimer quantum hasn't flagged WM_TIMER yet,
//      capped to 4 attempts per arm so it can never loop).
// ============================================================================
class WmTimerStarvationGuard {
public:
    enum class PumpAction : uint8_t {
        None       = 0,
        PeekOnly   = 1, // Periodic anti-starvation PeekMessageW(WM_TIMER)
        UrgentUndo = 2, // UndoDelayInterval expired: PeekMessageW(WM_TIMER), fallback SendMessageW(WM_TIMER, 1, 0)
    };

    static constexpr uint64_t kStarvationUs      = 8000ULL;   // 8ms max gap before peeking WM_TIMER
    static constexpr uint64_t kUndoSlackUs       = 2000ULL;   // +2ms slack so CSP's timeGetTime() >= start + delay
    static constexpr uint64_t kUrgentRetryGapUs  = 8000ULL;   // min 8ms between fallback SendMessageW attempts
    static constexpr uint64_t kStaleArmMaxOverUs = 250000ULL; // auto-disarm orphaned arms 250ms past deadline
    static constexpr uint32_t kMaxFallbackSends  = 4u;        // hard cap per arm so it can never spin
    static constexpr uint32_t kMaxE69DrainSkips  = 64u;       // drain full queued WT_PACKET/MOUSEMOVE burst (never starve queue -> 0 lag!)

    void register_undo_timer(void* timer_ptr) noexcept {
        if (timer_ptr) {
            undo_timer_ptr_.store(timer_ptr, std::memory_order_release);
        }
    }

    void* undo_timer_ptr() const noexcept {
        return undo_timer_ptr_.load(std::memory_order_acquire);
    }

    void arm_undo_deadline(uint64_t now_us, int64_t delay_ms) noexcept {
        if (delay_ms < 0) delay_ms = 0;
        if (delay_ms > 60000LL) delay_ms = 60000LL;
        const uint64_t dur_us = static_cast<uint64_t>(delay_ms) * 1000ULL;
        undo_start_us_.store(now_us, std::memory_order_relaxed);
        undo_deadline_us_.store(now_us + dur_us + kUndoSlackUs, std::memory_order_release);
        undo_armed_.store(true, std::memory_order_release);
        urgent_send_attempts_ = 0u;
        last_urgent_send_us_  = 0ULL;
        arms_total_.fetch_add(1, std::memory_order_relaxed);
    }

    void disarm_undo_deadline() noexcept {
        if (undo_armed_.exchange(false, std::memory_order_acq_rel)) {
            disarms_total_.fetch_add(1, std::memory_order_relaxed);
        }
        undo_deadline_us_.store(0ULL, std::memory_order_release);
        urgent_send_attempts_ = 0u;
        last_urgent_send_us_  = 0ULL;
    }

    void note_timer_dispatched(uint64_t now_us) noexcept {
        last_timer_dispatch_us_ = now_us;
    }

    bool is_undo_armed() const noexcept {
        return undo_armed_.load(std::memory_order_acquire);
    }

    bool is_undo_deadline_due(uint64_t now_us) const noexcept {
        if (!undo_armed_.load(std::memory_order_acquire)) return false;
        const uint64_t dl = undo_deadline_us_.load(std::memory_order_acquire);
        if (dl == 0ULL || now_us < dl) return false;
        if (urgent_send_attempts_ >= kMaxFallbackSends || (now_us - dl) >= kStaleArmMaxOverUs) {
            return false;
        }
        return true;
    }

    // True ONLY when an urgent undo pump is immediately actionable on the next PreTranslateMessage
    // (never blocks Engine 69 during the 8ms retry cooldown or after fallback attempts are exhausted!).
    bool needs_immediate_undo_pump(uint64_t now_us) const noexcept {
        if (!is_undo_deadline_due(now_us)) return false;
        if (last_urgent_send_us_ != 0ULL && now_us > last_urgent_send_us_ &&
            (now_us - last_urgent_send_us_) < kUrgentRetryGapUs) {
            return false;
        }
        return true;
    }

    // Engine 69v5 input-queue stability guard (v3.7.61):
    // On a 60Hz-paced DWM flip queue (~16.67ms Present1), 250Hz Wintab WT_PACKET arrives
    // faster than UpdateWindow can paint (4+ packets per frame). We MUST drain all already-
    // queued WT_PACKET / WM_MOUSEMOVE packets (up to 64, ~0.05ms each) before blocking in
    // UpdateWindow, regardless of since_start_us, or the Wintab queue diverges into seconds
    // of delayed slow-motion drawing after pen lift!
    static bool e69_should_drain_skip(uint32_t drain_skips) noexcept {
        return drain_skips < kMaxE69DrainSkips;
    }

    // Engine 69v6 brush-latency guard (v3.7.64):
    // Live telemetry proved forcing synchronous UpdateWindow() during active brush strokes,
    // idle hover, or WM_TIMER (0x0113) caused 8.87ms avg flush stalls and 65-80ms E69P freeze
    // spikes while fighting native WM_PAINT coalescing. Restrict E69 post-dispatch pacing
    // strictly to active canvas pan/zoom/rotate drags (Space+LMB, MMB, or SmoothViewport).
    static bool e69_should_pace_message(bool active_pan_zoom, uint32_t msg_id) noexcept {
        if (!active_pan_zoom) return false;
        if (msg_id == WM_TIMER || msg_id == WM_PAINT || msg_id == WM_NCPAINT ||
            msg_id == WM_ERASEBKGND || msg_id == WM_QUIT || msg_id == WM_CLOSE ||
            msg_id == WM_DESTROY || msg_id == WM_NCDESTROY ||
            (msg_id >= WM_KEYFIRST && msg_id <= WM_KEYLAST)) {
            return false;
        }
        return true;
    }

    PumpAction decide_pump(uint64_t now_us, uint32_t cur_msg) noexcept {
        if (cur_msg == WM_TIMER || cur_msg == WM_QUIT || cur_msg == WM_CLOSE ||
            cur_msg == WM_DESTROY || cur_msg == WM_NCDESTROY) {
            return PumpAction::None;
        }
        if (undo_armed_.load(std::memory_order_acquire)) {
            const uint64_t dl = undo_deadline_us_.load(std::memory_order_acquire);
            if (dl != 0ULL && now_us >= dl) {
                if (urgent_send_attempts_ >= kMaxFallbackSends || (now_us - dl) >= kStaleArmMaxOverUs) {
                    disarm_undo_deadline();
                } else {
                    return PumpAction::UrgentUndo;
                }
            }
        }
        if (last_timer_dispatch_us_ == 0ULL) {
            last_timer_dispatch_us_ = now_us;
            return PumpAction::None;
        }
        if (now_us > last_timer_dispatch_us_ && (now_us - last_timer_dispatch_us_) >= kStarvationUs) {
            last_timer_dispatch_us_ = now_us;
            return PumpAction::PeekOnly;
        }
        return PumpAction::None;
    }

    bool allow_urgent_fallback_send(uint64_t now_us) noexcept {
        if (!undo_armed_.load(std::memory_order_acquire)) return false;
        if (urgent_send_attempts_ >= kMaxFallbackSends) {
            disarm_undo_deadline();
            return false;
        }
        if (last_urgent_send_us_ != 0ULL && now_us > last_urgent_send_us_ &&
            (now_us - last_urgent_send_us_) < kUrgentRetryGapUs) {
            return false;
        }
        ++urgent_send_attempts_;
        last_urgent_send_us_ = now_us;
        return true;
    }

    // Keyboard anti-starvation (v3.7.59):
    // In Win32 GetMessageW(), posted messages (Wintab WT_PACKET 0x7FF0, CSP 0x8002, 0x0060)
    // have HIGHER priority than hardware keyboard messages (WM_KEYDOWN/WM_KEYUP in QS_KEY).
    // During 250-300Hz stylus hover + Engine 69 UpdateWindow, WT_PACKET can starve WM_KEYUP
    // for 80-188ms, pushing a 110ms tool tap past CSP's 200ms temporary-tool-switch threshold
    // so releasing the key reverts to the previous tool!
    // Promoting WM_KEYFIRST..WM_KEYLAST (strict FIFO within QS_KEY) ahead of posted Wintab/VSync
    // messages, WM_MOUSEMOVE, and WM_TIMER eliminates key starvation without reordering keys.
    static bool should_pump_keyboard_before(uint32_t cur_msg) noexcept {
        return cur_msg == 0x7FF0u /*WT_PACKET*/ ||
               cur_msg == 0x8002u /*CSP_VSYNC*/ ||
               cur_msg == 0x0060u ||
               cur_msg == WM_MOUSEMOVE ||
               cur_msg == WM_TIMER;
    }

    // v3.7.63: Win32 PeekMessageW(..., nullptr, min, max, PM_REMOVE) NEVER filters out WM_QUIT (0x0012)!
    // If WM_QUIT is dequeued by a filtered pump (keyboard promotion or WM_PAINT flush) and dispatched
    // instead of re-posted, CSP's main GetMessageW loop never exits and hangs forever as a windowless
    // background zombie process blocking all new Clip Studio Paint launches.
    // Always re-post WM_QUIT immediately and stop pumping!
    static bool peek_msg_remove_preserve_quit(
        MSG* out_msg,
        HWND hwnd,
        UINT msg_min,
        UINT msg_max
    ) noexcept {
        if (!out_msg) return false;
        if (!PeekMessageW(out_msg, hwnd, msg_min, msg_max, PM_REMOVE)) return false;
        if (out_msg->message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(out_msg->wParam));
            return false;
        }
        return true;
    }

    static bool peek_msg_present_ignore_quit(
        HWND hwnd,
        UINT msg_min,
        UINT msg_max
    ) noexcept {
        MSG pk{};
        if (!PeekMessageW(&pk, hwnd, msg_min, msg_max, PM_NOREMOVE)) return false;
        return pk.message != WM_QUIT;
    }

    void note_key_promoted() noexcept {
        keys_promoted_.fetch_add(1, std::memory_order_relaxed);
    }

    void note_peek_dispatched() noexcept {
        peek_dispatched_.fetch_add(1, std::memory_order_relaxed);
    }
    void note_urgent_send_dispatched() noexcept {
        urgent_sends_.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t keys_promoted_count()   const noexcept { return keys_promoted_.load(std::memory_order_relaxed); }
    uint64_t peek_dispatched_count() const noexcept { return peek_dispatched_.load(std::memory_order_relaxed); }
    uint64_t urgent_send_count()     const noexcept { return urgent_sends_.load(std::memory_order_relaxed); }
    uint64_t arms_count()            const noexcept { return arms_total_.load(std::memory_order_relaxed); }
    uint64_t disarms_count()         const noexcept { return disarms_total_.load(std::memory_order_relaxed); }

    void reset() noexcept {
        undo_timer_ptr_.store(nullptr, std::memory_order_release);
        undo_armed_.store(false, std::memory_order_release);
        undo_start_us_.store(0ULL, std::memory_order_relaxed);
        undo_deadline_us_.store(0ULL, std::memory_order_release);
        last_timer_dispatch_us_ = 0ULL;
        last_urgent_send_us_    = 0ULL;
        urgent_send_attempts_   = 0u;
    }

private:
    std::atomic<void*>    undo_timer_ptr_{nullptr};
    std::atomic<bool>     undo_armed_{false};
    std::atomic<uint64_t> undo_start_us_{0ULL};
    std::atomic<uint64_t> undo_deadline_us_{0ULL};
    uint64_t              last_timer_dispatch_us_ = 0ULL;
    uint64_t              last_urgent_send_us_    = 0ULL;
    uint32_t              urgent_send_attempts_   = 0u;
    std::atomic<uint64_t> keys_promoted_{0ULL};
    std::atomic<uint64_t> peek_dispatched_{0ULL};
    std::atomic<uint64_t> urgent_sends_{0ULL};
    std::atomic<uint64_t> arms_total_{0ULL};
    std::atomic<uint64_t> disarms_total_{0ULL};
};

// ============================================================================
// Pure In-Memory PCM16 Sine Chime Builder (v3.7.60):
// Replaces kernel32!Beep() (which routes through Windows System Sounds / Beep.sys
// and gets muted or clipped on USB DACs when duration is 30ms) with
// a clean, raised-cosine-enveloped 44.1kHz 16-bit mono WAV playable through the
// process's own WASAPI audio stream via winmm!PlaySoundW(SND_MEMORY | SND_SYNC).
// ============================================================================
inline std::vector<uint8_t> build_pcm16_sine_wav(
    uint32_t freq_hz,
    uint32_t duration_ms,
    uint32_t sample_rate = 44100u,
    int16_t  amplitude   = 7200
) noexcept {
    if (freq_hz < 120u)  freq_hz = 120u;
    if (freq_hz > 6000u) freq_hz = 6000u;
    if (duration_ms < 60u)  duration_ms = 60u;
    if (duration_ms > 400u) duration_ms = 400u;
    if (sample_rate < 8000u) sample_rate = 44100u;

    const uint32_t lead_samples = (sample_rate * 12u) / 1000u; // 12ms USB DAC wake lead-in
    const uint32_t tone_samples = (sample_rate * duration_ms) / 1000u;
    const uint32_t tail_samples = (sample_rate * 10u) / 1000u;
    const uint32_t total_samples = lead_samples + tone_samples + tail_samples;
    const uint32_t data_bytes    = total_samples * 2u;
    const uint32_t riff_size     = 36u + data_bytes;

    std::vector<uint8_t> wav(44u + data_bytes, 0u);
    auto put_u16 = [&](size_t off, uint16_t v) noexcept {
        wav[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    };
    auto put_u32 = [&](size_t off, uint32_t v) noexcept {
        wav[off + 0] = static_cast<uint8_t>(v & 0xFFu);
        wav[off + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        wav[off + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        wav[off + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };

    std::memcpy(wav.data() + 0,  "RIFF", 4);
    put_u32(4, riff_size);
    std::memcpy(wav.data() + 8,  "WAVE", 4);
    std::memcpy(wav.data() + 12, "fmt ", 4);
    put_u32(16, 16u);
    put_u16(20, 1u); // WAVE_FORMAT_PCM
    put_u16(22, 1u); // mono
    put_u32(24, sample_rate);
    put_u32(28, sample_rate * 2u);
    put_u16(32, 2u);
    put_u16(34, 16u);
    std::memcpy(wav.data() + 36, "data", 4);
    put_u32(40, data_bytes);

    const uint32_t fade_samples = std::min<uint32_t>((sample_rate * 6u) / 1000u, tone_samples / 3u);
    constexpr double kTwoPi = 6.28318530717958647692;
    constexpr double kPi    = 3.14159265358979323846;
    const double step = kTwoPi * static_cast<double>(freq_hz) / static_cast<double>(sample_rate);

    for (uint32_t i = 0; i < tone_samples; ++i) {
        double env = 1.0;
        if (fade_samples > 0u) {
            if (i < fade_samples) {
                env = 0.5 * (1.0 - std::cos(kPi * static_cast<double>(i) / static_cast<double>(fade_samples)));
            } else if (i + fade_samples >= tone_samples) {
                const uint32_t rem = tone_samples - 1u - i;
                env = 0.5 * (1.0 - std::cos(kPi * static_cast<double>(rem) / static_cast<double>(fade_samples)));
            }
        }
        const double s = std::sin(step * static_cast<double>(i)) * static_cast<double>(amplitude) * env;
        const int16_t pcm = static_cast<int16_t>(std::max<double>(-32767.0, std::min<double>(32767.0, s)));
        put_u16(44u + static_cast<size_t>(lead_samples + i) * 2u, static_cast<uint16_t>(pcm));
    }
    return wav;
}

// ============================================================================
// UI-Thread Freeze Spike Forensic Ring (v3.7.60):
// Captures EVERY UI-thread DispatchMessageW or UpdateWindow stall >= 50ms up to
// 60,000ms (removing v3738_slow_dispatch's 150ms ceiling!) with exact wall vs CPU
// breakdown and zero UI-thread disk I/O (flushed asynchronously on bg stats thread).
// ============================================================================
struct FreezeSpikeEntry {
    uint64_t tick_ms  = 0ULL;
    uint32_t msg_id   = 0u;
    uint32_t wall_us  = 0u;
    uint32_t cpu_us   = 0u;
    uint8_t  phase    = 0u; // 1=DispatchMessageW, 2=E69_UpdateWindow
    uintptr_t wparam  = 0u;
    uintptr_t hwnd    = 0u;
};

class FreezeSpikeRing {
public:
    static constexpr uint32_t kCap            = 32u;
    static constexpr uint64_t kThresholdUs    = 50000ULL;    // >= 50ms
    static constexpr uint64_t kMaxCaptureUs   = 60000000ULL; // up to 60s

    static constexpr uint8_t kPhaseDisp      = 1u; // E69v5 post-dispatch DispatchMessageW
    static constexpr uint8_t kPhaseE69Flush  = 2u; // E69v5 post-dispatch flush
    static constexpr uint8_t kPhasePretrans  = 3u; // g_orig_pretranslate_msg (shortcuts, Ctrl+Z, etc.)
    static constexpr uint8_t kPhasePumpGap   = 4u; // inter-message DispatchMessageW stall (queued msg age >= 50ms or busy CPU)
    static constexpr uint8_t kPhaseUndoHook  = 5u; // detour_undo_notify_batch post-hook

    static constexpr const char* phase_name(uint8_t phase) noexcept {
        switch (phase) {
            case kPhaseE69Flush: return "E69P";
            case kPhasePretrans: return "PRETR";
            case kPhasePumpGap:  return "PUMP";
            case kPhaseUndoHook: return "UNDO";
            case kPhaseDisp:
            default:             return "DISP";
        }
    }

    // Distinguishes a real UI-thread freeze during DispatchMessageW from a normal idle sleep
    // inside GetMessageW: idle sleep has incoming_msg_age_ms ~ 0 and cpu_us ~ 0, whereas a
    // blocked UI thread leaves queued input/timer messages aging >= 50ms or burns >= 50ms CPU.
    static constexpr bool should_record_pump_gap(
        uint64_t gap_us,
        uint32_t incoming_msg_age_ms,
        uint64_t cpu_us
    ) noexcept {
        if (gap_us < kThresholdUs || gap_us > kMaxCaptureUs) return false;
        return (incoming_msg_age_ms >= 50u && incoming_msg_age_ms <= 600000u) ||
               (cpu_us >= kThresholdUs);
    }

    // v1.0.3 Bug Reports & Logs: optional mirror of every stored spike (set by the dllmain glue; called after the
    // lock is released). Per-generation static, cleared on generation deactivate.
    static inline void (*s_spike_sink)(const FreezeSpikeEntry&) noexcept = nullptr;
    // Slack around a completed modal pause (OS save dialog): a spike overlapping [begin - slack, end + slack] is the
    // dialog's own modal loop, not a CSP freeze.
    static constexpr uint64_t kModalSlackMs = 250ULL;

    void record(
        uint64_t  tick_ms,
        uint32_t  msg_id,
        uintptr_t wparam,
        uintptr_t hwnd,
        uint64_t  wall_us,
        uint64_t  cpu_us,
        uint8_t   phase
    ) noexcept {
        if (wall_us < kThresholdUs || wall_us > kMaxCaptureUs) return;
        const uint32_t w32 = static_cast<uint32_t>(std::min<uint64_t>(wall_us, 0xFFFFFFFFULL));
        const uint32_t c32 = static_cast<uint32_t>(std::min<uint64_t>(cpu_us, wall_us));
        const uint64_t wall_ms = wall_us / 1000ULL;
        const uint64_t span_begin = (tick_ms > wall_ms) ? tick_ms - wall_ms : 0ULL;
        AcquireSRWLockExclusive(&lock_);
        const bool overlaps_last_pause =
            last_modal_end_ms_ != 0ULL &&
            span_begin <= last_modal_end_ms_ + kModalSlackMs &&
            tick_ms + kModalSlackMs >= last_modal_begin_ms_;
        if (modal_active_ || overlaps_last_pause) {
            ++suppressed_modal_;
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
        const FreezeSpikeEntry e{ tick_ms, msg_id, w32, c32, phase, wparam, hwnd };
        entries_[head_] = e;
        head_ = (head_ + 1u) % kCap;
        if (count_ < kCap) ++count_;
        ++total_;
        if (w32 > max_wall_us_) max_wall_us_ = w32;
        ReleaseSRWLockExclusive(&lock_);
        if (auto sink = s_spike_sink) sink(e);
    }

    void begin_modal_pause(uint64_t tick_ms) noexcept {
        AcquireSRWLockExclusive(&lock_);
        modal_active_   = true;
        modal_begin_ms_ = tick_ms;
        ReleaseSRWLockExclusive(&lock_);
    }

    void end_modal_pause(uint64_t tick_ms) noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (modal_active_) {
            last_modal_begin_ms_ = modal_begin_ms_;
            last_modal_end_ms_   = (tick_ms != 0ULL) ? tick_ms : 1ULL;
        }
        modal_active_ = false;
        ReleaseSRWLockExclusive(&lock_);
    }

    uint64_t suppressed_modal() const noexcept {
        AcquireSRWLockShared(&lock_);
        const uint64_t v = suppressed_modal_;
        ReleaseSRWLockShared(&lock_);
        return v;
    }

    uint32_t snapshot(
        FreezeSpikeEntry* out,
        uint32_t          max_out,
        uint64_t&         out_total,
        uint32_t&         out_max_wall_us
    ) const noexcept {
        AcquireSRWLockShared(&lock_);
        out_total       = total_;
        out_max_wall_us = max_wall_us_;
        const uint32_t avail = count_;
        const uint32_t n = (avail < max_out) ? avail : max_out;
        const uint32_t start = (head_ + kCap - n) % kCap;
        for (uint32_t i = 0; i < n; ++i) {
            out[i] = entries_[(start + i) % kCap];
        }
        ReleaseSRWLockShared(&lock_);
        return n;
    }

    void reset() noexcept {
        AcquireSRWLockExclusive(&lock_);
        head_ = 0u;
        count_ = 0u;
        total_ = 0ULL;
        max_wall_us_ = 0u;
        ReleaseSRWLockExclusive(&lock_);
    }

private:
    mutable SRWLOCK  lock_        = SRWLOCK_INIT;
    FreezeSpikeEntry entries_[kCap]{};
    uint32_t         head_        = 0u;
    uint32_t         count_       = 0u;
    uint64_t         total_       = 0ULL;
    uint32_t         max_wall_us_ = 0u;
    bool             modal_active_        = false;
    uint64_t         modal_begin_ms_      = 0ULL;
    uint64_t         last_modal_begin_ms_ = 0ULL;
    uint64_t         last_modal_end_ms_   = 0ULL;
    uint64_t         suppressed_modal_    = 0ULL;
};

} // namespace csp_turbo
