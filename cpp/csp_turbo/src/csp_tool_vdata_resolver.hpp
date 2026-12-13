#pragma once
// ============================================================================
// CSP-Turbo: PWToolVariant -> PWToolBase Classification & Modifier Rewriting
//
// Verified CSP 5.2.1.0 ABI (CLIPStudioPaint.exe SHA-256 7bc7853a...):
//   - PWToolVariant (vtable 0x4D4EE08, total sizeof == 0x68):
//       +0x30 : PWToolVariantNode* (weak_ptr raw pointer)
//       +0x38 : sp_counted_base*   (weak_ptr control block; +0x08 = int32_t use_count)
//       [node + 0xC0] : int32_t tool_id (PWToolVariant::GetToolId 0x2AF58B0 -> 0x0E957E0)
//   - PWToolManager:
//       +0x30 : std::map<int32_t, boost::shared_ptr<PWToolBase>>::_Myhead sentinel
//               node layout (MSVC x64 _Tree_node):
//                 +0x00 : left*
//                 +0x08 : parent* (on sentinel head, points to root)
//                 +0x10 : right*
//                 +0x19 : uint8_t is_nil
//                 +0x20 : int32_t key (tool_id)
//                 +0x28 : PWToolBase* val.px (vtable at *val.px)
//       +0xB8 : PWModifierKeyTable* (verified against `table` passed to modifier hooks)
//   - Verified tool classes & vtables (5.2.1.0):
//       Brush family (executes PWBrushTool::MouseDown 0x3003650):
//         PWBrushTool         (0x4D624D8, tool_ids 0x0A/0x0B/0x0C)
//         PWCopyStampTool     (0x4D6C9F8, tool_id  0x0D)
//         PWBrushTrackingTool (0x4D5B510, tool_id  0x2F)
//       Fill family (executes PWFillTool::CommitFill 0x319A820):
//         PWFillTool          (0x4D6F268, tool_id  0x32)
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace csp_turbo {

struct CspToolVariantAbi {
    static constexpr size_t kVariantSize      = 0x68u;
    static constexpr size_t kVariantNodePtr   = 0x30u; // PWToolVariantNode*
    static constexpr size_t kVariantWeakCtrl  = 0x38u; // sp_counted_base*
    static constexpr size_t kCtrlUseCount     = 0x08u; // int32_t
    static constexpr size_t kNodeToolId       = 0xC0u; // int32_t

    static constexpr size_t kMgrToolMapHead   = 0x30u; // _Tree_node* sentinel
    static constexpr size_t kMgrModKeyTable   = 0xB8u; // PWModifierKeyTable*

    static constexpr size_t kTreeLeft         = 0x00u;
    static constexpr size_t kTreeParentOrRoot = 0x08u;
    static constexpr size_t kTreeRight        = 0x10u;
    static constexpr size_t kTreeIsNil        = 0x19u;
    static constexpr size_t kTreeKey          = 0x20u; // int32_t
    static constexpr size_t kTreeToolPtr      = 0x28u; // PWToolBase*
    static constexpr size_t kMaxTreeDepth     = 64u;
};

struct ToolVtableSet {
    uintptr_t brush_vt       = 0u;
    uintptr_t copy_stamp_vt  = 0u;
    uintptr_t brush_track_vt = 0u;
    uintptr_t fill_vt        = 0u;
};

enum ToolKindFlags : uint8_t {
    kToolKindNone  = 0u,
    kToolKindBrush = 1u << 0,
    kToolKindFill  = 1u << 1,
    kToolKindKnown = 1u << 7,
};

struct ToolModifierRewritePolicy {
    bool     live_and_turbo_on         = false; // g_live_enabled && g_cfg.enabled (false in Stock Mode)
    bool     smart_fill_quick_unfill   = false; // Ctrl+Shift (0x03) on PWFillTool -> 0x00
    bool     smart_fill_active_session = false; // Exact Shift (0x01) or Ctrl (0x02) on PWFillTool -> 0x00 while session open
    bool     shift_line_enabled        = false; // Shift-Line engine enabled
    bool     shift_line_angle_snap     = false; // Shift-Line angle snap enabled
    uint32_t shift_line_snap_mod       = 0u;    // 0 = Ctrl (0x02), 1 = Alt (0x04)
};

enum class ToolModifierRewriteKind : uint8_t {
    None = 0,
    FillQuickUnfill,
    FillActiveSession,
    BrushAngleSnap,
};

inline uint32_t compute_tool_modifier_mask_rewrite(
    uint8_t                          kind_flags,
    uint32_t                         modifier_mask,
    const ToolModifierRewritePolicy& pol,
    ToolModifierRewriteKind*         out_kind = nullptr
) noexcept {
    if (out_kind) *out_kind = ToolModifierRewriteKind::None;
    if (!pol.live_and_turbo_on) return modifier_mask;

    if ((kind_flags & kToolKindFill) != 0u) {
        if (pol.smart_fill_quick_unfill && modifier_mask == 0x03u) {
            if (out_kind) *out_kind = ToolModifierRewriteKind::FillQuickUnfill;
            return 0u;
        }
        if (pol.smart_fill_active_session && (modifier_mask == 0x01u || modifier_mask == 0x02u)) {
            if (out_kind) *out_kind = ToolModifierRewriteKind::FillActiveSession;
            return 0u;
        }
    }

    if ((kind_flags & kToolKindBrush) != 0u) {
        if (pol.shift_line_enabled && pol.shift_line_angle_snap) {
            const uint32_t snap_bit = (pol.shift_line_snap_mod == 1u) ? 0x04u : 0x02u;
            if (modifier_mask == (0x01u | snap_bit)) {
                if (out_kind) *out_kind = ToolModifierRewriteKind::BrushAngleSnap;
                return 0x01u;
            }
        }
    }

    return modifier_mask;
}

class CspToolVdataResolver {
public:
    static constexpr size_t kKindCacheSize = 256u;

    CspToolVdataResolver() noexcept { clear_cache(); }

    void clear_cache() noexcept {
        cached_mgr_.store(nullptr, std::memory_order_release);
        for (size_t i = 0; i < kKindCacheSize; ++i) {
            kind_lut_[i].store(0u, std::memory_order_relaxed);
        }
    }

    static bool is_valid_user_ptr(const void* p) noexcept {
        return reinterpret_cast<uintptr_t>(p) >= 0x10000u;
    }

    // Reads [vdata+0x30/+0x38] weak_ptr -> [node+0xC0] tool_id without ever reading past +0x40
    // (safe on exact 0x68-byte PWToolVariant allocations flush against a guard page).
    static bool read_variant_tool_id_seh(const void* vdata_ptr, int32_t& out_kind) noexcept {
        out_kind = -1;
        if (!is_valid_user_ptr(vdata_ptr)) return false;
        __try {
            const auto* vd   = static_cast<const uint8_t*>(vdata_ptr);
            const auto* ctrl = *reinterpret_cast<const uint8_t* const*>(vd + CspToolVariantAbi::kVariantWeakCtrl);
            if (!is_valid_user_ptr(ctrl)) return false;
            const int32_t use_count = *reinterpret_cast<const int32_t*>(ctrl + CspToolVariantAbi::kCtrlUseCount);
            if (use_count <= 0) return false;
            const auto* node = *reinterpret_cast<const uint8_t* const*>(vd + CspToolVariantAbi::kVariantNodePtr);
            if (!is_valid_user_ptr(node)) return false;
            out_kind = *reinterpret_cast<const int32_t*>(node + CspToolVariantAbi::kNodeToolId);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_kind = -1;
            return false;
        }
    }

    static bool verify_mgr_owns_table_seh(const void* mgr, const void* table) noexcept {
        if (!is_valid_user_ptr(mgr)) return false;
        if (table == nullptr) return true;
        __try {
            const auto* m = static_cast<const uint8_t*>(mgr);
            return *reinterpret_cast<void* const*>(m + CspToolVariantAbi::kMgrModKeyTable) == table;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Read-only RB-tree walk over [mgr+0x30] std::map<int32_t, shared_ptr<PWToolBase>>.
    // Zero refcount writes, zero heap allocations, bounded depth <= 64 under SEH.
    static bool lookup_tool_vtable_in_mgr_seh(
        const void* mgr,
        const void* table,
        int32_t     kind,
        uintptr_t&  out_vt
    ) noexcept {
        out_vt = 0u;
        if (!is_valid_user_ptr(mgr)) return false;
        __try {
            const auto* m = static_cast<const uint8_t*>(mgr);
            if (table != nullptr &&
                *reinterpret_cast<void* const*>(m + CspToolVariantAbi::kMgrModKeyTable) != table) {
                return false;
            }
            const auto* head = *reinterpret_cast<const uint8_t* const*>(m + CspToolVariantAbi::kMgrToolMapHead);
            if (!is_valid_user_ptr(head)) return false;
            const auto* x  = *reinterpret_cast<const uint8_t* const*>(head + CspToolVariantAbi::kTreeParentOrRoot);
            const auto* lb = head;
            for (size_t step = 0u; step < CspToolVariantAbi::kMaxTreeDepth; ++step) {
                if (!is_valid_user_ptr(x)) return false;
                if (*(x + CspToolVariantAbi::kTreeIsNil) != 0u) break;
                const int32_t k = *reinterpret_cast<const int32_t*>(x + CspToolVariantAbi::kTreeKey);
                if (k < kind) {
                    x = *reinterpret_cast<const uint8_t* const*>(x + CspToolVariantAbi::kTreeRight);
                } else {
                    lb = x;
                    x  = *reinterpret_cast<const uint8_t* const*>(x + CspToolVariantAbi::kTreeLeft);
                }
            }
            if (lb == head || !is_valid_user_ptr(lb)) return false;
            if (*(lb + CspToolVariantAbi::kTreeIsNil) != 0u) return false;
            if (*reinterpret_cast<const int32_t*>(lb + CspToolVariantAbi::kTreeKey) != kind) return false;
            const auto* tool = *reinterpret_cast<const uint8_t* const*>(lb + CspToolVariantAbi::kTreeToolPtr);
            if (!is_valid_user_ptr(tool)) return false;
            out_vt = *reinterpret_cast<const uintptr_t*>(tool);
            return out_vt != 0u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_vt = 0u;
            return false;
        }
    }

    static uint8_t classify_vtable(uintptr_t vt, const ToolVtableSet& vts) noexcept {
        if (vt == 0u) return kToolKindNone;
        uint8_t flags = kToolKindNone;
        if ((vts.brush_vt != 0u && vt == vts.brush_vt) ||
            (vts.copy_stamp_vt != 0u && vt == vts.copy_stamp_vt) ||
            (vts.brush_track_vt != 0u && vt == vts.brush_track_vt)) {
            flags |= kToolKindBrush;
        }
        if (vts.fill_vt != 0u && vt == vts.fill_vt) {
            flags |= kToolKindFill;
        }
        return flags;
    }

    uint8_t classify(
        const void*          mgr,
        const void*          table,
        const void*          vdata_ptr,
        const ToolVtableSet& vts
    ) noexcept {
        int32_t kind = -1;
        if (!read_variant_tool_id_seh(vdata_ptr, kind)) {
            cls_misses_.fetch_add(1u, std::memory_order_relaxed);
            return kToolKindNone;
        }
        last_kind_.store(kind, std::memory_order_relaxed);

        if (!verify_mgr_owns_table_seh(mgr, table)) {
            cls_misses_.fetch_add(1u, std::memory_order_relaxed);
            return kToolKindNone;
        }

        const bool cacheable = (kind >= 0 && static_cast<size_t>(kind) < kKindCacheSize);
        if (cacheable && cached_mgr_.load(std::memory_order_acquire) == mgr) {
            const uint8_t cached = kind_lut_[static_cast<size_t>(kind)].load(std::memory_order_acquire);
            if ((cached & kToolKindKnown) != 0u) {
                return static_cast<uint8_t>(cached & (kToolKindBrush | kToolKindFill));
            }
        }

        uintptr_t vt = 0u;
        if (!lookup_tool_vtable_in_mgr_seh(mgr, table, kind, vt)) {
            cls_misses_.fetch_add(1u, std::memory_order_relaxed);
            return kToolKindNone;
        }

        const uint8_t flags = classify_vtable(vt, vts);
        if (cacheable) {
            const void* prev_mgr = cached_mgr_.load(std::memory_order_acquire);
            if (prev_mgr != mgr) {
                for (size_t i = 0; i < kKindCacheSize; ++i) {
                    kind_lut_[i].store(0u, std::memory_order_relaxed);
                }
                cached_mgr_.store(mgr, std::memory_order_release);
            }
            kind_lut_[static_cast<size_t>(kind)].store(
                static_cast<uint8_t>(kToolKindKnown | flags), std::memory_order_release);
        }
        return flags;
    }

    uint64_t cls_misses() const noexcept { return cls_misses_.load(std::memory_order_relaxed); }
    int32_t  last_kind()  const noexcept { return last_kind_.load(std::memory_order_relaxed); }

    void reset_stats() noexcept {
        cls_misses_.store(0u, std::memory_order_relaxed);
        last_kind_.store(-1, std::memory_order_relaxed);
    }

private:
    std::atomic<const void*> cached_mgr_{nullptr};
    std::atomic<uint8_t>     kind_lut_[kKindCacheSize]{};
    std::atomic<uint64_t>    cls_misses_{0u};
    std::atomic<int32_t>     last_kind_{-1};
};

} // namespace csp_turbo
