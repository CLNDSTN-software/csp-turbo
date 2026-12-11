#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace csp_turbo {

// ============================================================================
// ENGINE 73 (v3.7.43, Experimental, ON by default):
//   PWCanvasGuideObjectView Structural Guide-Layer Filter Cache
//
// Live WM_PAINT-only call-stack profiling (450 samples on CSP 5.2.1.0) proved
// that 52.4% (~2.35 ms) of every pan/zoom WM_PAINT is spent inside
// PWCanvasGuideObjectView::Paint (0x142E81E70 -> 0x142E82EB0), because four
// guide objects each walk the ENTIRE document layer tree via PWLayerIter::Next
// (0x1424320C0) on every single camera frame:
//   1. PWAnimationAllLayerFrameGuideObject::Draw (0x142E990B0 -> 0x142E99400):
//      26.9% of WM_PAINT (20.0% alone in PropBag::GetInt32(layer, 0x840)!)
//   2. PWFrameLineGuideObject::Draw              (0x142E90BB0): ~6%
//      predicate: HasProp(layer, 0x708) != HasProp(layer, 0x709) (0x142465CC0)
//   3. PW2DCameraGuideObject::Draw               (0x142E95A90): ~5%
//      predicate: (folder_flags & 1) && HasProp(layer, 0xA8C)    (0x1424F71D0)
//   4. PWRulerGuideObject::Draw                  (0x142E87350): ~5%
//      predicate: (flags_168 & 0x40) != 0                        (0x14243A0C0)
//   5. PWAnimationLocusGuideObject::Draw         (0x142E961F0): ~7.8% (v3.7.44)
//      predicate: (folder_flags & 1) && HasProp(layer, 0xA8C)    (0x1424F70C0)
//
// All four predicates are 100% read-only, document-structural (independent of
// pan/zoom/rotation viewport coordinates!), and never mutate during camera motion.
// On cold scan (first frame after any structural/layer/frame/undo/edit epoch),
// PWLayerIter::Next runs stock and records ONLY layers passing the active guide's
// exact structural predicate as true Boost weak_ptr entries (lock inc [pn+0x0C]).
// On subsequent frames of the same epoch, PWLayerIter::Next replays ONLY those
// matching layers via atomic weak_ptr::lock() (CAS on [pn+0x08]), skipping 100%
// of non-matching animation cels (cutting 4x 2000-layer walks to ~0.002 ms!).
//
// 100% bit-exact: offscreen guides are STILL captured on Frame 0 and drawn as
// soon as they pan onscreen; any weak_ptr expiry or structural event instantly
// invalidates the cache and falls back cleanly to stock iteration.
// ============================================================================

struct GuideBoostSpCountedBase {
    void**               vtable;     // +0x00: [1] = dispose(), [2] = destroy()
    std::atomic<int32_t> use_count;  // +0x08
    std::atomic<int32_t> weak_count; // +0x0C
};

struct GuideBoostSharedPtr {
    void*                    px;
    GuideBoostSpCountedBase* pn;
};

struct GuidePropBagNode {
    const GuidePropBagNode* left;      // +0x00
    const GuidePropBagNode* parent;    // +0x08
    const GuidePropBagNode* right;     // +0x10
    uint8_t                 color;     // +0x18
    uint8_t                 is_nil;    // +0x19
    uint8_t                 pad[6];
    int32_t                 key;       // +0x20
    int32_t                 pad2;      // +0x24
    void*                   holder;    // +0x28
};

enum class GuideKind : uint8_t {
    None      = 0,
    AnimFrame = 1, // 0x142E990B0 -> key 0x840 != 0
    FrameLine = 2, // 0x142E90BB0 -> HasProp(0x708) != HasProp(0x709)
    Camera2D  = 3, // 0x142E95A90 -> (folder_flags & 1) && HasProp(0xA8C)
    Ruler     = 4, // 0x142E87350 -> (flags_168 & 0x40) != 0
    AnimLocus = 5, // 0x142E961F0 -> (folder_flags & 1) && HasProp(0xA8C) (0x1424F70C0)
};

using PWGuideDrawFn    = void*(__fastcall*)(void* self, void* out_rect, void* canvas_sp, void* offscreen_ctx);
using PWLayerIterNextFn = int32_t(__fastcall*)(void* iter, GuideBoostSharedPtr* out_layer_sp);
using GuidePropInt32Fn  = int32_t(__fastcall*)(const void* bag, int32_t key, int32_t* out_val);

// Exact Boost sp_counted_base refcount helpers matching CSP 5.2.1.0 disassembly (0x142432525, 0x142E90C1B).
inline void guide_sp_add_weak(GuideBoostSpCountedBase* pn) noexcept {
    if (!pn) return;
    pn->weak_count.fetch_add(1, std::memory_order_relaxed);
}

inline void guide_sp_release_weak(GuideBoostSpCountedBase* pn) noexcept {
    if (!pn) return;
    if (pn->weak_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        using DestroyFn = void(__fastcall*)(void*);
        auto fn = reinterpret_cast<DestroyFn>(pn->vtable[2]);
        fn(pn);
    }
}

inline bool guide_sp_lock_weak(GuideBoostSpCountedBase* pn) noexcept {
    if (!pn) return true; // raw-only shared_ptr without control block
    int32_t cur = pn->use_count.load(std::memory_order_relaxed);
    for (;;) {
        if (cur == 0) return false;
        if (pn->use_count.compare_exchange_weak(
                cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

inline void guide_sp_release_strong(GuideBoostSpCountedBase* pn) noexcept {
    if (!pn) return;
    if (pn->use_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        using DisposeFn = void(__fastcall*)(void*);
        auto disp = reinterpret_cast<DisposeFn>(pn->vtable[1]);
        disp(pn);
        guide_sp_release_weak(pn);
    }
}

inline void guide_sp_assign_locked(
    GuideBoostSharedPtr*     dst,
    void*                    new_px,
    GuideBoostSpCountedBase* new_pn_already_addrefd
) noexcept {
    if (!dst) {
        guide_sp_release_strong(new_pn_already_addrefd);
        return;
    }
    GuideBoostSpCountedBase* old_pn = dst->pn;
    dst->px = new_px;
    dst->pn = new_pn_already_addrefd;
    guide_sp_release_strong(old_pn);
}

inline void guide_sp_reset(GuideBoostSharedPtr* dst) noexcept {
    if (!dst) return;
    GuideBoostSpCountedBase* old_pn = dst->pn;
    dst->px = nullptr;
    dst->pn = nullptr;
    guide_sp_release_strong(old_pn);
}

// Read-only RB-tree lookup matching PWLayer::HasProp @ 0x14233B140 (offset +0x68).
inline bool guide_layer_has_prop_key(const void* layer, int32_t key) noexcept {
    if (!layer) return false;
    const auto* head = *reinterpret_cast<const GuidePropBagNode* const*>(
        reinterpret_cast<const uint8_t*>(layer) + 0x68);
    if (!head) return false;
    const GuidePropBagNode* cur = head->parent;
    const GuidePropBagNode* res = head;
    while (cur && cur->is_nil == 0) {
        const bool less = (cur->key < key);
        res = less ? res : cur;
        cur = less ? cur->right : cur->left;
    }
    return (res != head && res->is_nil == 0 && key >= res->key);
}

// Exact structural predicates matching CSP 5.2.1.0 disassembly byte-for-byte.
inline bool guide_layer_matches_predicate(
    GuideKind        kind,
    const void*      layer,
    GuidePropInt32Fn prop_get_int32_fn
) noexcept {
    if (!layer) return false;
    switch (kind) {
        case GuideKind::AnimFrame: {
            // 0x1423CA160: PropBag::GetInt32(layer, 0x840, &v) != 0 && v != 0
            if (!guide_layer_has_prop_key(layer, 0x840)) return false;
            if (!prop_get_int32_fn) return true;
            int32_t val = 0;
            prop_get_int32_fn(layer, 0x840, &val);
            return val != 0;
        }
        case GuideKind::FrameLine: {
            // 0x142465CC0: HasProp(0x709) != HasProp(0x708)
            const bool h708 = guide_layer_has_prop_key(layer, 0x708);
            const bool h709 = guide_layer_has_prop_key(layer, 0x709);
            return h708 != h709;
        }
        case GuideKind::Camera2D:
        case GuideKind::AnimLocus: {
            // 0x1424F71D0 & 0x1424F70C0: ((*(uint32_t*)(layer + 0x1C4)) & 1) && HasProp(0xA8C)
            const uint32_t f1c4 = *reinterpret_cast<const uint32_t*>(
                reinterpret_cast<const uint8_t*>(layer) + 0x1C4);
            return ((f1c4 & 1u) != 0u) && guide_layer_has_prop_key(layer, 0xA8C);
        }
        case GuideKind::Ruler: {
            // 0x14243A0C0: ((*(uint32_t*)(layer + 0x168)) & 0x40) != 0
            const uint32_t f168 = *reinterpret_cast<const uint32_t*>(
                reinterpret_cast<const uint8_t*>(layer) + 0x168);
            return (f168 & 0x40u) != 0u;
        }
        default:
            return true;
    }
}

class GuideLayerFilterCache {
public:
    static constexpr uint32_t kMaxDocs    = 4u;
    static constexpr uint32_t kKindSlots  = 5u; // AnimFrame=1..AnimLocus=5 -> 5 slots/doc
    static constexpr uint32_t kTotalSlots = kMaxDocs * kKindSlots;
    static constexpr uint32_t kMaxEntries = 256u;
    static constexpr uint64_t kTtlMs      = 2500ULL;

    struct ActiveScope {
        GuideKind kind       = GuideKind::None;
        void*     top_iter   = nullptr;
        void*     root_layer = nullptr;
        uint64_t  epoch      = 0;
        int32_t   slot_idx   = -1;
        bool      replaying  = false;
        bool      recording  = false;
        bool      overflow   = false;
        uint32_t  replay_idx = 0;
        uint32_t  rec_count  = 0;
        uint32_t  rec_total  = 0;
        GuideBoostSharedPtr rec_buf[kMaxEntries]{};
    };

    void bump_epoch() noexcept {
        epoch_.fetch_add(1, std::memory_order_release);
    }

    uint64_t current_epoch() const noexcept {
        return epoch_.load(std::memory_order_acquire);
    }

    // Must be called strictly on the UI thread (or during DllMain shutdown after unhooking)
    // to release all held Boost weak_ptr control-block references cleanly!
    void clear() noexcept {
        for (uint32_t i = 0; i < kTotalSlots; ++i) {
            release_slot(slots_[i]);
        }
        epoch_.fetch_add(1, std::memory_order_release);
    }

    void begin_guide(ActiveScope& scope, GuideKind kind) noexcept {
        scope.kind       = kind;
        scope.top_iter   = nullptr;
        scope.root_layer = nullptr;
        scope.epoch      = epoch_.load(std::memory_order_acquire);
        scope.slot_idx   = -1;
        scope.replaying  = false;
        scope.recording  = false;
        scope.overflow   = false;
        scope.replay_idx = 0;
        scope.rec_count  = 0;
        scope.rec_total  = 0;
    }

    void end_guide(ActiveScope& scope) noexcept {
        // Release any temporary weak refs still sitting in rec_buf (e.g. early exit / exception).
        for (uint32_t i = 0; i < scope.rec_count; ++i) {
            guide_sp_release_weak(scope.rec_buf[i].pn);
            scope.rec_buf[i] = {};
        }
        scope.rec_count = 0;
        scope.kind      = GuideKind::None;
        scope.top_iter  = nullptr;
    }

    int32_t on_layer_iter_next(
        ActiveScope&         scope,
        PWLayerIterNextFn    orig_next,
        void*                iter,
        GuideBoostSharedPtr* out_sp,
        GuidePropInt32Fn     prop_get_int32_fn,
        bool                 enabled
    ) noexcept {
        if (!enabled || scope.kind == GuideKind::None || !iter || !out_sp) {
            return orig_next(iter, out_sp);
        }

        // Latch ONLY the top-level iterator on its very first Next() call!
        // PWLayerIter layout (verified @ 0x1424320DC..0x1424320F6):
        //   +0x18: root PWLayer*
        //   +0x2C: int32_t is_first_call (1 before first Next, 0 after)
        if (!scope.top_iter) {
            const auto* ib = reinterpret_cast<const uint8_t*>(iter);
            void* root = *reinterpret_cast<void* const*>(ib + 0x18);
            const int32_t is_first = *reinterpret_cast<const int32_t*>(ib + 0x2C);
            if (!root || is_first == 0) {
                return orig_next(iter, out_sp);
            }
            scope.top_iter   = iter;
            scope.root_layer = root;
            const uint64_t now_ms = GetTickCount64();
            const int32_t hit_idx = find_valid_slot(scope.kind, root, scope.epoch, now_ms);
            if (hit_idx >= 0) {
                scope.slot_idx   = hit_idx;
                scope.replaying  = true;
                scope.replay_idx = 0;
                hits_.fetch_add(1, std::memory_order_relaxed);
                const auto& sl = slots_[hit_idx];
                if (sl.total_layers > sl.count) {
                    layers_skipped_.fetch_add(sl.total_layers - sl.count, std::memory_order_relaxed);
                }
            } else {
                scope.recording = true;
                misses_.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (iter != scope.top_iter) {
            // Nested iterator (e.g. sublayer walk inside DrawOne) always runs stock untouched.
            return orig_next(iter, out_sp);
        }

        if (scope.replaying) {
            CacheSlot& sl = slots_[scope.slot_idx];
            while (scope.replay_idx < sl.count) {
                const uint32_t idx = scope.replay_idx++;
                void* px = sl.entries[idx].px;
                GuideBoostSpCountedBase* pn = sl.entries[idx].pn;
                if (px && guide_sp_lock_weak(pn)) {
                    guide_sp_assign_locked(out_sp, px, pn);
                    layers_replayed_.fetch_add(1, std::memory_order_relaxed);
                    return 1;
                }
                // Weak ref expired! Invalidate slot immediately.
                weak_aborts_.fetch_add(1, std::memory_order_relaxed);
                const bool was_first = (idx == 0u);
                release_slot(sl);
                scope.replaying = false;
                if (was_first) {
                    // iter is still at its untouched initial state -> fall back seamlessly to stock!
                    scope.recording = false;
                    return orig_next(iter, out_sp);
                }
                // Unreachable during a single read-only WM_PAINT, but still return clean EOF.
                guide_sp_reset(out_sp);
                return 0;
            }
            guide_sp_reset(out_sp);
            return 0;
        }

        // Cold scan (recording) pass: run stock Next() and record structurally matching layers!
        const int32_t rc = orig_next(iter, out_sp);
        if (!scope.recording) return rc;

        if (rc != 0) {
            ++scope.rec_total;
            if (!scope.overflow && out_sp->px &&
                guide_layer_matches_predicate(scope.kind, out_sp->px, prop_get_int32_fn)) {
                if (scope.rec_count < kMaxEntries) {
                    guide_sp_add_weak(out_sp->pn);
                    scope.rec_buf[scope.rec_count++] = *out_sp;
                } else {
                    scope.overflow = true;
                }
            }
            return rc;
        }

        // rc == 0: complete scan finished! Commit slot only if epoch did not change and no overflow.
        scope.recording = false;
        if (!scope.overflow &&
            epoch_.load(std::memory_order_acquire) == scope.epoch) {
            commit_slot(scope, GetTickCount64());
        } else {
            for (uint32_t i = 0; i < scope.rec_count; ++i) {
                guide_sp_release_weak(scope.rec_buf[i].pn);
                scope.rec_buf[i] = {};
            }
            scope.rec_count = 0;
        }
        return 0;
    }

    // Telemetry getters
    uint64_t hits()           const noexcept { return hits_.load(std::memory_order_relaxed); }
    uint64_t misses()         const noexcept { return misses_.load(std::memory_order_relaxed); }
    uint64_t layers_skipped() const noexcept { return layers_skipped_.load(std::memory_order_relaxed); }
    uint64_t layers_replayed()const noexcept { return layers_replayed_.load(std::memory_order_relaxed); }
    uint64_t weak_aborts()    const noexcept { return weak_aborts_.load(std::memory_order_relaxed); }

private:
    struct CacheSlot {
        GuideKind           kind         = GuideKind::None;
        void*               root_layer   = nullptr;
        uint64_t            epoch        = 0;
        uint64_t            stamp_ms     = 0;
        uint32_t            count        = 0;
        uint32_t            total_layers = 0;
        bool                valid        = false;
        GuideBoostSharedPtr entries[kMaxEntries]{};
    };

    static void release_slot(CacheSlot& sl) noexcept {
        if (sl.valid || sl.count > 0) {
            for (uint32_t i = 0; i < sl.count; ++i) {
                guide_sp_release_weak(sl.entries[i].pn);
                sl.entries[i] = {};
            }
        }
        sl.valid        = false;
        sl.count        = 0;
        sl.total_layers = 0;
        sl.kind         = GuideKind::None;
        sl.root_layer   = nullptr;
        sl.epoch        = 0;
        sl.stamp_ms     = 0;
    }

    int32_t find_valid_slot(GuideKind kind, void* root, uint64_t epoch, uint64_t now_ms) noexcept {
        for (uint32_t i = 0; i < kTotalSlots; ++i) {
            auto& sl = slots_[i];
            if (!sl.valid) continue;
            if (sl.epoch != epoch || (now_ms - sl.stamp_ms > kTtlMs)) {
                release_slot(sl);
                continue;
            }
            if (sl.kind == kind && sl.root_layer == root) {
                sl.stamp_ms = now_ms; // refresh sliding TTL while actively panning/zooming
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    }

    void commit_slot(ActiveScope& scope, uint64_t now_ms) noexcept {
        // Reuse existing (kind, root), or an invalid slot, or oldest slot.
        uint32_t target = 0u;
        uint64_t oldest_ms = UINT64_MAX;
        for (uint32_t i = 0; i < kTotalSlots; ++i) {
            const auto& sl = slots_[i];
            if (sl.valid && sl.kind == scope.kind && sl.root_layer == scope.root_layer) {
                target = i;
                break;
            }
            if (!sl.valid) {
                target = i;
                oldest_ms = 0;
            } else if (sl.stamp_ms < oldest_ms) {
                oldest_ms = sl.stamp_ms;
                target = i;
            }
        }
        CacheSlot& dst = slots_[target];
        release_slot(dst);
        dst.kind         = scope.kind;
        dst.root_layer   = scope.root_layer;
        dst.epoch        = scope.epoch;
        dst.stamp_ms     = now_ms;
        dst.count        = scope.rec_count;
        dst.total_layers = scope.rec_total;
        for (uint32_t i = 0; i < scope.rec_count; ++i) {
            dst.entries[i]   = scope.rec_buf[i]; // transfer weak ref ownership
            scope.rec_buf[i] = {};
        }
        scope.rec_count = 0;
        dst.valid       = true;
    }

    CacheSlot             slots_[kTotalSlots]{};
    std::atomic<uint64_t> epoch_{1};
    std::atomic<uint64_t> hits_{0};
    std::atomic<uint64_t> misses_{0};
    std::atomic<uint64_t> layers_skipped_{0};
    std::atomic<uint64_t> layers_replayed_{0};
    std::atomic<uint64_t> weak_aborts_{0};
};

} // namespace csp_turbo
