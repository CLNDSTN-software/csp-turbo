#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"
#include "csp_theme.hpp"
#include "smart_fill.hpp"
#include "smart_fill_interactive.hpp"
#include "turbo_sounds.hpp"
#include "ui_turbo_engines.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <vector>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 3 (v3.8.0): Smart Fill v6 + Retro-Active Unfill
//
// Verified against CLIPStudioPaint.exe 5.2.1.0 (SHA-256 7bc7853a...):
//   Hooks:
//     1. PWFloodFill::Execute    @ RVA 0x278D080 (15B RIP-free)
//     2. PWFillTool::CommitFill  @ RVA 0x319A820 (18B RIP-free, vtable[+0xD8])
//   Capabilities:
//     - Tiled anti-aliased Smart Fill v6 engine (`runSmartFillTiled`)
//       with session `knownInks` MRU ring (Path C over opaque Paper!).
//     - Interactive Retro-Active Unfill session (leak dam & let-through):
//       * Quiet rings at escaping bottleneck gaps (<= 8 px) + blocked-pinch pins
//       * Click leak ring or Shift+drag to place virtual dam & retroactively unfill
//       * Shift+click far side of a dam to flip fill while keeping the dam
//       * Click pinch pin or Ctrl+drag across a line to Let Through (open)
//       * Ctrl+Z steps back last dam/opening first, then native fill undo
//       * Atomic native UndoCount(1) + CommitFill(phase=3) keeps 1 clean Undo step!
// ============================================================================

struct PWRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

using FloodFillExecuteFn = BoostSharedPtr*(__fastcall*)(
    void*           self,
    BoostSharedPtr* out_sp,
    uint64_t        seed_packed,
    PWRect*         out_dirty_rect
);

// Verified exact layout of CommitFillParams passed to PWFillTool::CommitFill (0x14319A820)
struct alignas(16) CspFillCommitParams {
    BoostSharedPtr tool_variant;    // +0x00
    BoostSharedPtr canvas_view;     // +0x10
    BoostSharedPtr canvas_model;    // +0x20
    BoostSharedPtr extra_30;        // +0x30
    BoostSharedPtr mask_offscreen;  // +0x40
    PWRect         dirty_rect;      // +0x50
    double         seed_pt[2];      // +0x60
    int32_t        commit_phase;    // +0x70 (1=MouseDown, 2=Drag, 3=MouseUp finalize undo)
    int32_t        pad_74;          // +0x74
    uint64_t       pad_78;          // +0x78
    BoostSharedPtr extra_80;        // +0x80
    BoostSharedPtr undo_cmd_sp;     // +0x90 (created via PWUndoCmd::Create @ 0x1C06F50)
    BoostSharedPtr extra_a0;        // +0xA0
    BoostSharedPtr extra_b0;        // +0xB0
};
static_assert(sizeof(CspFillCommitParams) == 0xC0, "CspFillCommitParams must match CSP 0xC0 layout");

using FillCommitFn = void(__fastcall*)(void* fill_tool, CspFillCommitParams* params);

inline bool smart_fill_should_use_behind(uint32_t cfg_mode, uint8_t seed_alpha) noexcept {
    // When clicking transparent space (seed_alpha == 0) in Auto/Below/SameTransparent mode,
    // compositing with CSP's native Behind (mode 29 = Destination-Over) and full `cov`
    // is mathematically bit-exact with BOTH:
    //   - Same-layer transparent lineart: out_pm = ink_pm + (1 - a_ink) * cov * fill_pm (0% over solid lines, 0 halo!)
    //   - Separate empty color layer below lineart: dst_a == 0 -> identical to Normal with full `cov` under-fill!
    // For opaque seeds (seed_alpha > 0, e.g. re-coloring a filled flat or opaque Paper), stay Normal + unmix mask.
    return (seed_alpha == 0u) && (cfg_mode != 3u);
}

// CSP DrawingColorManager::active_slot ([mgr + 0x08], verified 5.2.1.0 @ 0x141D1DAE0 / 0x141D1D4C0):
//   -1 = Transparent (triggers CSP native Erase blend mode 27 in PWFillTool::CommitFill)
//    0 = Main drawing color
//    1 = Secondary (Sub) drawing color
static constexpr int32_t kSmartFillColorSlotNone        = -2;
static constexpr int32_t kSmartFillColorSlotTransparent = -1;
static constexpr int32_t kSmartFillColorSlotMain        =  0;
static constexpr int32_t kSmartFillColorSlotSecondary   =  1;

inline int32_t smart_fill_quick_unfill_target_slot(
    bool     live_enabled,
    bool     cfg_enabled,
    bool     exp_quick_unfill,
    uint32_t unfill_mode,
    bool     ctrl_down,
    bool     shift_down,
    bool     alt_down,
    bool     space_down
) noexcept {
    if (!live_enabled || !cfg_enabled || !exp_quick_unfill) return kSmartFillColorSlotNone;
    if (!ctrl_down || !shift_down || alt_down || space_down) return kSmartFillColorSlotNone;
    return (unfill_mode == 1u) ? kSmartFillColorSlotSecondary : kSmartFillColorSlotTransparent;
}

inline bool smart_fill_should_suggest_gaps(
    bool     live_enabled,
    bool     cfg_enabled,
    bool     feature_smart_fill,
    bool     exp_retro_unfill,
    uint32_t gap_suggestions
) noexcept {
    return live_enabled && cfg_enabled && feature_smart_fill &&
           exp_retro_unfill && (gap_suggestions != 0u);
}

class ScopedCspColorSlotOverride {
public:
    ScopedCspColorSlotOverride(int32_t* slot_ptr, int32_t target_slot) noexcept {
        if (!slot_ptr ||
            (target_slot != kSmartFillColorSlotTransparent && target_slot != kSmartFillColorSlotSecondary)) {
            return;
        }
        apply_seh(slot_ptr, target_slot);
    }

    ~ScopedCspColorSlotOverride() noexcept {
        restore_seh();
    }

    ScopedCspColorSlotOverride(const ScopedCspColorSlotOverride&) = delete;
    ScopedCspColorSlotOverride& operator=(const ScopedCspColorSlotOverride&) = delete;

    bool    active() const noexcept { return applied_; }
    int32_t prev_slot() const noexcept { return prev_slot_; }

private:
    void apply_seh(int32_t* slot_ptr, int32_t target_slot) noexcept {
        __try {
            const int32_t cur = *slot_ptr;
            if (cur >= kSmartFillColorSlotTransparent && cur <= kSmartFillColorSlotSecondary) {
                slot_ptr_  = slot_ptr;
                prev_slot_ = cur;
                *slot_ptr  = target_slot;
                applied_   = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            slot_ptr_ = nullptr;
            applied_  = false;
        }
    }

    void restore_seh() noexcept {
        if (!applied_ || !slot_ptr_) return;
        __try {
            *slot_ptr_ = prev_slot_;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        applied_  = false;
        slot_ptr_ = nullptr;
    }

    int32_t* slot_ptr_  = nullptr;
    int32_t  prev_slot_ = kSmartFillColorSlotMain;
    bool     applied_   = false;
};

inline void choose_smart_fill_modes(
    uint32_t cfg_mode,
    bool     is_multi,
    uint8_t  seed_alpha,
    sf::fill::smart::SmartFillMode& out_solve_mode,
    sf::fill::smart::SmartFillMode& out_mask_mode,
    bool     single_transparent_layer = false
) noexcept {
    sf::fill::smart::SmartFillMode solver_for_alpha = sf::fill::smart::SmartFillMode::SameTransparent;
    if (seed_alpha == 255) {
        // On a single transparent layer (abpp == 1), opaque shapes/lines are bordered by
        // transparent (0,0,0,0) pixels and semi-transparent AA edges -> use SameTransparent
        // (Path B), NEVER alpha-blind SameOpaque!
        solver_for_alpha = single_transparent_layer
            ? sf::fill::smart::SmartFillMode::SameTransparent
            : sf::fill::smart::SmartFillMode::SameOpaque;
    } else if (seed_alpha > 0) {
        solver_for_alpha = sf::fill::smart::SmartFillMode::SameTransparent;
    } else {
        solver_for_alpha = is_multi ? sf::fill::smart::SmartFillMode::Below
                                    : sf::fill::smart::SmartFillMode::SameTransparent;
    }

    if (cfg_mode == 1) {
        out_solve_mode = (seed_alpha == 0) ? sf::fill::smart::SmartFillMode::Below : solver_for_alpha;
        out_mask_mode  = sf::fill::smart::SmartFillMode::Below;
    } else if (cfg_mode == 2) {
        out_solve_mode = (seed_alpha == 255 && !single_transparent_layer)
            ? sf::fill::smart::SmartFillMode::SameOpaque
            : sf::fill::smart::SmartFillMode::SameTransparent;
        out_mask_mode  = (seed_alpha == 0) ? sf::fill::smart::SmartFillMode::Below
                                           : sf::fill::smart::SmartFillMode::SameTransparent;
    } else if (cfg_mode == 3) {
        out_solve_mode = sf::fill::smart::SmartFillMode::SameOpaque;
        out_mask_mode  = sf::fill::smart::SmartFillMode::SameOpaque;
    } else {
        // Auto mode: for transparent seeds (seed_alpha == 0), solve with `Below` (zero halo,
        // skips unused refineSameTransparentMix, 100% bit-exact h8 & cov) paired with native
        // Behind (mode 29) during CommitFill -> exact for BOTH same-layer & below-layer fills!
        out_solve_mode = (seed_alpha == 0) ? sf::fill::smart::SmartFillMode::Below : solver_for_alpha;
        if (seed_alpha == 0) {
            out_mask_mode = sf::fill::smart::SmartFillMode::Below;
        } else if (is_multi) {
            out_mask_mode = sf::fill::smart::SmartFillMode::Below;
        } else {
            out_mask_mode = (seed_alpha == 255 && !single_transparent_layer)
                ? sf::fill::smart::SmartFillMode::SameOpaque
                : sf::fill::smart::SmartFillMode::SameTransparent;
        }
    }
}

struct SmartFillLastExecDiag {
    uint32_t flags            = 0u;
    int32_t  has_single_layer = 0;
    int32_t  ref_ox           = 0;
    int32_t  ref_oy           = 0;
    int32_t  ref_w            = 0;
    int32_t  ref_h            = 0;
    int32_t  rbpp             = -1;
    int32_t  abpp             = -1;
    uint32_t seed_rgba        = 0u;
    uint32_t rendered_tiles   = 0u;
    int32_t  used_behind      = 0;
};

// Pure helper: computes ref_off-local tile-aligned rect coordinates [rx0..rx1, ry0..ry1]
// to render before locking ref_off (matches PWFloodFill::PrepareTile @ 0x1427934C2..0x1427935AA).
inline bool smart_fill_clip_ref_local_rect(
    const PWRect& bounds,
    int32_t ref_ox, int32_t ref_oy, int32_t ref_w, int32_t ref_h,
    int32_t cx0, int32_t cy0, int32_t cx1, int32_t cy1,
    PWRect& out_ref_local
) noexcept {
    const int32_t c_x0 = std::max(bounds.left, cx0);
    const int32_t c_y0 = std::max(bounds.top,  cy0);
    const int32_t c_x1 = std::min(bounds.right,  cx1);
    const int32_t c_y1 = std::min(bounds.bottom, cy1);
    const int32_t rx0  = std::max<int32_t>(0, c_x0 - ref_ox);
    const int32_t ry0  = std::max<int32_t>(0, c_y0 - ref_oy);
    const int32_t rx1  = std::min<int32_t>(ref_w, c_x1 - ref_ox);
    const int32_t ry1  = std::min<int32_t>(ref_h, c_y1 - ref_oy);
    if (rx0 >= rx1 || ry0 >= ry1) return false;
    out_ref_local = PWRect{ rx0, ry0, rx1, ry1 };
    return true;
}

// Pure helper: true only for full aligned 256x256 (or right/bottom edge) tiles,
// preventing 33x33 seed probes aligned at (16 mod 256) from poisoning snapshot tiles!
inline bool smart_fill_is_full_snapshot_tile(
    int32_t tx, int32_t ty, int32_t tileW, int32_t tileH,
    int32_t fullW, int32_t fullH
) noexcept {
    return ((tx & 255) == 0) && ((ty & 255) == 0) &&
           (tileW == 256 || (tx + tileW == fullW && tileW > 0)) &&
           (tileH == 256 || (ty + tileH == fullH && tileH > 0));
}

// Pure testable drag-to-fill seed match helper (mirrors stock PWFloodFill::PrepareTile
// @ 0x1427935C4..0x14279376C latching [ff+0x170..0x180] on MouseDown so MouseDrag skips
// crossing lineart / AA fringes and fills ONLY pockets matching the original MouseDown seed!).
inline bool smart_fill_drag_seed_matches_latched(
    sf::fill::smart::Rgba8 cur_px,
    sf::fill::smart::Rgba8 latched_px,
    int32_t                tol_255 = 0
) noexcept {
    const int32_t eff_tol = std::clamp(tol_255, 0, 255);
    if (latched_px.a == 0u) {
        // Transparent drag-to-fill: strictly require unpainted transparent pixels (a == 0)
        // so dragging across solid or soft/AA lineart never fills lines or leaks outside.
        return cur_px.a == 0u;
    }
    if (latched_px.a == 255u) {
        const int32_t min_opq_a = std::max<int32_t>(240, 255 - eff_tol);
        if (static_cast<int32_t>(cur_px.a) < min_opq_a) return false;
    }
    const int32_t a_tol = std::max<int32_t>(eff_tol, 8);
    const int32_t c_tol = std::max<int32_t>(eff_tol, 4);
    if (std::abs(static_cast<int32_t>(cur_px.a) - static_cast<int32_t>(latched_px.a)) > a_tol) return false;
    if (std::abs(static_cast<int32_t>(cur_px.r) - static_cast<int32_t>(latched_px.r)) > c_tol) return false;
    if (std::abs(static_cast<int32_t>(cur_px.g) - static_cast<int32_t>(latched_px.g)) > c_tol) return false;
    if (std::abs(static_cast<int32_t>(cur_px.b) - static_cast<int32_t>(latched_px.b)) > c_tol) return false;
    return true;
}

// Exact Porter-Duff alpha union for merging multi-pocket drag-to-fill masks:
// identical to sequentially painting pocket 1 then pocket 2 with the same fill color.
inline uint8_t smart_fill_union_alpha_u8(uint8_t a1, uint8_t a2) noexcept {
    if (a1 == 0u) return a2;
    if (a2 == 0u) return a1;
    if (a1 == 255u || a2 == 255u) return 255u;
    return static_cast<uint8_t>(a1 + ((static_cast<uint32_t>(255u - a1) * static_cast<uint32_t>(a2) + 127u) / 255u));
}

struct SmartFillHostCallbacks {
    void (*show_hud_fn)(const wchar_t* msg, uint64_t duration_ms) = nullptr;
    void (*invalidate_canvas_fn)() = nullptr;
    void (*suppress_redo_capture_fn)(bool suppress) = nullptr;
    void (*notify_cursor_changed_fn)() = nullptr;
    FillCommitFn orig_commit_fill = nullptr;
};

// Telemetry for the last free-draw (Shift+drag) gap dam commit attempt (live check / bug reports).
struct SmartFillFreehandCommit {
    uint32_t raw_pts     = 0u;     // captured points before simplification
    uint32_t pts         = 0u;     // polyline points after simplification
    double   arc_len     = 0.0;    // canvas px
    uint32_t cells       = 0u;
    uint32_t seal_added  = 0u;     // rasterizer Pass C additions (expected 0)
    uint32_t flank_added = 0u;
    uint64_t raster_us   = 0ULL;   // last rasterization time
    int32_t  sigma       = 0;      // final far side: +1 left of travel, -1 right
    bool     flipped     = false;  // dry-run self-check flipped the vote
    uint64_t prev        = 0ULL;   // filled pixels before the dam (current traces)
    uint64_t new_filled  = 0ULL;   // filled pixels with the dam (dry run)
    uint64_t lost        = 0ULL;   // dam cells that were filled before
    int64_t  sealed      = 0;      // prev - new_filled - lost
    bool     accepted    = false;
};

class CspSmartFillBridge {
public:
    void init(uint8_t* exe_base) noexcept {
        exe_base_               = exe_base;
        drawing_color_mgr_rva_  = exe_base ? g_sym_table.global_rva("DrawingColorManager") : 0ULL;
        test_color_slot_ptr_    = nullptr;
        test_use_mock_keys_     = false;
        test_skip_undo_check_   = false;
        stroke_quick_unfill_latched_ = false;
        stroke_quick_unfill_slot_    = kSmartFillColorSlotNone;
        gap_suggestions_enabled_.store(true, std::memory_order_release);
        drag_cap_.reset();
        last_freehand_   = SmartFillFreehandCommit{};
        refill_attempts_ = 0ULL;
        fn_render_ref_rect_        = g_sym_table.helper_fn<RenderRefRectFn>("PWFloodFill::RenderRefRect");
        fn_layer_is_editing_mask_  = g_sym_table.helper_fn<LayerIsEditingMaskFn>("PWLayer::IsEditingMask");
        fn_layer_ensure_rendered_  = g_sym_table.helper_fn<LayerEnsureRenderedFn>("PWLayer::EnsureRendered");
        fn_off_tile_idx_           = g_sym_table.helper_fn<OffTileIdxFn>("PWOffscreen::GetTileIdx");
        fn_off_tile_rect_    = g_sym_table.helper_fn<OffTileRectFn>("PWOffscreen::GetTileRect");
        fn_off_create_sp_    = g_sym_table.helper_fn<OffCreateSpFn>("PWOffscreen::Create");
        fn_off_init_alpha_   = g_sym_table.helper_fn<OffInitAlphaFn>("PWOffscreen::Resize");
        fn_off_clip_sel_     = g_sym_table.helper_fn<OffClipSelFn>("PWOffscreen::ClipSelection");
        fn_lock_ctor_        = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_        = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_rect_        = g_sym_table.helper_fn<LockRectFn>("TileAcc::LockRect");
        fn_lock_seek_        = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_          = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        fn_alpha_ptr_        = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetAlphaPtr");
        fn_rgb_stride_       = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbStride");
        fn_alpha_stride_     = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaStride");
        fn_rgb_bpp_          = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbBpp");
        fn_alpha_bpp_        = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaBpp");
        fn_iter_ctor_        = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorAll");
        fn_iter_next_        = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
        fn_off_w_            = g_sym_table.helper_fn<Int1Fn>("PWOffscreen::GetW");
        fn_off_h_            = g_sym_table.helper_fn<Int1Fn>("PWOffscreen::GetH");
        fn_undo_get_stack_   = g_sym_table.helper_fn<UndoGetStackFn>("PWUndoModel::GetStack");
        fn_undo_count_       = g_sym_table.helper_fn<UndoCountFn>("PWUndoModel::UndoCount");
        fn_undo_cmd_create_  = g_sym_table.helper_fn<UndoCmdCreateFn>("PWUndoCmd::Create");
    }

    void set_host_callbacks(const SmartFillHostCallbacks& cbs) noexcept {
        host_cbs_ = cbs;
    }

    bool ready() const noexcept {
        return fn_render_ref_rect_ && fn_off_tile_idx_ && fn_off_tile_rect_ &&
               fn_off_create_sp_ && fn_off_init_alpha_ && fn_off_clip_sel_ &&
               fn_lock_ctor_ && fn_lock_dtor_ && fn_lock_rect_ && fn_lock_seek_ &&
               fn_rgb_ptr_ && fn_alpha_ptr_ && fn_rgb_stride_ && fn_alpha_stride_ &&
               fn_rgb_bpp_ && fn_alpha_bpp_ && fn_iter_ctor_ && fn_iter_next_ &&
               fn_off_w_ && fn_off_h_;
    }

    bool retro_ready() const noexcept {
        return ready() && fn_undo_get_stack_ && fn_undo_count_ &&
               fn_undo_cmd_create_ && host_cbs_.orig_commit_fill != nullptr;
    }

    bool has_active_session() const noexcept {
        return session_active_.load(std::memory_order_acquire);
    }

    bool is_interacting() const noexcept {
        return has_active_session() && (pin_drag_.active || drag_active_);
    }

    bool last_exec_was_drag_skip() const noexcept {
        return last_exec_drag_skip_;
    }

    HCURSOR desired_cursor_for_client_point(double cl_x, double cl_y) const noexcept {
        if (!has_active_session() || !active_ || !viewport_xf_.valid) return nullptr;
        if (pin_drag_.active) {
            return LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)); // IDC_HAND
        }
        if (drag_active_) {
            return LoadCursorW(nullptr, MAKEINTRESOURCEW(32515)); // IDC_CROSS
        }
        const int32_t ix = static_cast<int32_t>(std::lround(cl_x));
        const int32_t iy = static_cast<int32_t>(std::lround(cl_y));
        if (!viewport_xf_.point_in_canvas_clip(ix, iy)) return nullptr;
        const bool allow_sugg = gap_suggestions_enabled_.load(std::memory_order_acquire);
        const SmartFillPinHit hit = hit_test_pins(cl_x, cl_y, 16.0, allow_sugg);
        if (hit.kind != SmartFillPinHitKind::None) {
            return LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)); // IDC_HAND
        }
        return nullptr;
    }

    HCURSOR desired_cursor_for_hwnd(HWND hwnd, const POINT* screen_pt) const noexcept {
        if (!has_active_session() || !active_ || !viewport_xf_.valid) return nullptr;
        if (pin_drag_.active) {
            return LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)); // IDC_HAND
        }
        if (drag_active_) {
            return LoadCursorW(nullptr, MAKEINTRESOURCEW(32515)); // IDC_CROSS
        }
        if (!screen_pt) return nullptr;
        if (((GetKeyState(VK_SPACE) & 0x8000) != 0) || ((GetKeyState(VK_MENU) & 0x8000) != 0)) {
            return nullptr;
        }
        if (last_canvas_hwnd_ && hwnd && hwnd != last_canvas_hwnd_) return nullptr;
        HWND target = (hwnd && IsWindow(hwnd)) ? hwnd : last_canvas_hwnd_;
        if (!target || !IsWindow(target)) return nullptr;
        POINT cl = *screen_pt;
        if (!ScreenToClient(target, &cl)) return nullptr;
        return desired_cursor_for_client_point(static_cast<double>(cl.x), static_cast<double>(cl.y));
    }

    // Queried from PWOffscreen::CompositeRect during PWFillTool::CommitFill to upgrade
    // Normal (0) -> CSP native Behind (29 = Destination-Over) on transparent-seed fills!
    // Thread-ID gated so background render threads can never be corrupted.
    bool should_use_behind_blend() const noexcept {
        const DWORD tid = commit_use_behind_tid_.load(std::memory_order_acquire);
        return tid != 0u && tid == GetCurrentThreadId();
    }

    void record_known_ink(uint8_t r, uint8_t g, uint8_t b) noexcept {
        known_inks_.record_color(r, g, b);
    }

    void update_viewport_transform(const CanvasViewportTransform& xf) noexcept {
        viewport_xf_ = xf;
    }

    const CanvasViewportTransform& viewport_transform() const noexcept {
        return viewport_xf_;
    }

    // Returns true if handled via Smart Fill v6; false -> caller invokes stock PWFloodFill::Execute!
    bool try_execute(
        void*                 self,
        BoostSharedPtr*       out_sp,
        uint64_t              seed_packed,
        PWRect*               out_dirty_rect,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        TurboStats&           stats,
        bool                  track
    ) {
        // Always reset per-execute flags BEFORE any early fallback return!
        last_exec_use_behind_ = false;
        last_exec_drag_skip_  = false;
        if (!self || !out_sp || !out_dirty_rect || !ready()) {
            batch_mixed_behind_ = true;
            ++batch_exec_count_;
            if (pending_) {
                pending_->incompatible_multi = true;
                ++pending_->execute_count;
            }
            return false;
        }
        const bool ok = try_execute_seh(self, out_sp, seed_packed, out_dirty_rect, cfg, ext, stats, track);
        if (!ok) {
            last_exec_use_behind_ = false;
            last_exec_drag_skip_  = false;
            batch_mixed_behind_   = true;
            ++batch_exec_count_;
            if (pending_) {
                pending_->incompatible_multi = true;
                ++pending_->execute_count;
            }
            if (track) {
                stats.smart_fill_fallbacks.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return ok;
    }

    // Headless test hooks (cleared automatically by init(nullptr))
    void set_test_quick_unfill_bindings(int32_t* slot_ptr, bool use_mock_keys,
                                        bool ctrl, bool shift, bool alt, bool space) noexcept {
        test_color_slot_ptr_ = slot_ptr;
        test_use_mock_keys_  = use_mock_keys;
        test_ctrl_           = ctrl;
        test_shift_          = shift;
        test_alt_            = alt;
        test_space_          = space;
    }

    void set_test_session_pins(
        const CanvasViewportTransform& xf,
        std::vector<SmartFillLeakPin>  leaks,
        std::vector<SmartFillPinchPin> pinches = {}
    ) {
        commit_and_clear_session(false);
        viewport_xf_ = xf;
        auto s = std::make_unique<LiveSession>();
        s->leak_pins  = std::move(leaks);
        s->pinch_pins = std::move(pinches);
        active_ = std::move(s);
        test_skip_undo_check_ = true;
        session_active_.store(true, std::memory_order_release);
    }

    size_t active_leak_pin_count() const noexcept {
        return active_ ? active_->leak_pins.size() : 0u;
    }

    size_t active_pinch_pin_count() const noexcept {
        return active_ ? active_->pinch_pins.size() : 0u;
    }

    bool gap_suggestions_enabled() const noexcept {
        return gap_suggestions_enabled_.load(std::memory_order_acquire);
    }

    SmartFillPinHit test_hit_test_pins(
        double wx, double wy, double radius_px, bool allow_gap_suggestions
    ) const noexcept {
        return hit_test_pins(wx, wy, radius_px, allow_gap_suggestions);
    }

    bool has_pending_session() const noexcept {
        return pending_ != nullptr;
    }

    void set_test_active_and_pending_for_phase1() {
        if (!active_) {
            active_ = std::make_unique<LiveSession>();
            session_active_.store(true, std::memory_order_release);
        }
        pending_ = std::make_unique<LiveSession>();
        pending_->pockets.push_back(SmartFillDragPocket{});
        pending_->execute_count = 1u;
    }

    // Headless test helpers for multi-pocket drag-to-fill gap suggestions & retro-unfill
    void test_begin_pending_session(
        PWRect bounds,
        sf::fill::smart::SmartFillOptions opts,
        sf::fill::smart::SmartFillMode out_mode,
        std::unique_ptr<CachedSnapshotTileSource> snap,
        int32_t max_gap_px = 120
    ) {
        if (pending_) {
            release_session_handles(*pending_);
            pending_.reset();
        }
        auto s = std::make_unique<LiveSession>();
        s->bounds     = bounds;
        s->canvas_w   = bounds.right - bounds.left;
        s->canvas_h   = bounds.bottom - bounds.top;
        s->opts       = opts;
        s->out_mode   = out_mode;
        s->max_gap_px = max_gap_px;
        s->snapshot   = std::move(snap);
        pending_      = std::move(s);
    }

    void test_append_pending_pocket(
        int32_t sx, int32_t sy, sf::fill::smart::SmartFillTrace tr, bool mark_incompatible = false
    ) {
        if (!pending_) return;
        ++pending_->execute_count;
        if (mark_incompatible) {
            pending_->incompatible_multi = true;
            return;
        }
        if (pending_->pockets.empty()) {
            pending_->seed_x = sx;
            pending_->seed_y = sy;
        }
        const uint64_t tpx = (tr.width > 0 && tr.height > 0)
            ? static_cast<uint64_t>(tr.width) * static_cast<uint64_t>(tr.height)
            : 0ULL;
        pending_->total_trace_pixels += tpx;
        pending_->pockets.push_back(SmartFillDragPocket{ sx, sy, std::move(tr), 0ULL, false });
    }

    bool test_activate_pending_sync(const TurboConfigExt& ext) {
        if (!pending_ || pending_->incompatible_multi || pending_->pockets.empty() ||
            pending_->execute_count != pending_->pockets.size()) {
            if (pending_) {
                release_session_handles(*pending_);
                pending_.reset();
            }
            return false;
        }
        const bool allow_sugg = (ext.smart_fill_gap_suggestions != 0u);
        gap_suggestions_enabled_.store(allow_sugg, std::memory_order_release);
        cancel_async_analysis();
        if (active_) {
            release_session_handles(*active_);
            active_.reset();
        }
        active_ = std::move(pending_);
        test_skip_undo_check_ = true;
        session_active_.store(true, std::memory_order_release);
        SmartFillAnalysisResult merged = analyze_pockets_batch(
            active_->pockets, active_->bounds.left, active_->bounds.top,
            active_->ops, active_->opts.gap, active_->max_gap_px, allow_sugg
        );
        active_->filled_pixels      = merged.filled_pixels;
        active_->last_border_leaked = merged.border_leaked;
        if (allow_sugg) {
            active_->leak_pins  = std::move(merged.leak_pins);
            active_->pinch_pins = std::move(merged.pinch_pins);
        } else {
            active_->leak_pins.clear();
            active_->pinch_pins.clear();
        }
        return true;
    }

    bool test_refill_active_offline(const TurboConfigExt& ext, uint64_t& out_merged_nonzero_px) {
        out_merged_nonzero_px = 0ULL;
        if (!active_ || !active_->snapshot || active_->pockets.empty()) return false;
        const bool allow_sugg = (ext.smart_fill_gap_suggestions != 0u);
        gap_suggestions_enabled_.store(allow_sugg, std::memory_order_release);
        CspTileSink merged_sink(active_->out_mode, active_->binarize_aa);
        std::vector<SmartFillDragPocket> next_pockets;
        SmartFillAnalysisResult analysis{};
        if (!run_multi_pocket_refill_on_snapshot(allow_sugg, merged_sink, next_pockets, analysis)) {
            return false;
        }
        for (const auto& t : merged_sink.tiles) {
            if (t.all_opaque) {
                out_merged_nonzero_px += static_cast<uint64_t>(t.w) * static_cast<uint64_t>(t.h);
            } else {
                for (uint8_t a : t.alpha) {
                    if (a != 0u) ++out_merged_nonzero_px;
                }
            }
        }
        active_->pockets            = std::move(next_pockets);
        active_->filled_pixels      = analysis.filled_pixels;
        active_->last_border_leaked = analysis.border_leaked;
        if (allow_sugg) {
            active_->leak_pins  = std::move(analysis.leak_pins);
            active_->pinch_pins = std::move(analysis.pinch_pins);
        } else {
            active_->leak_pins.clear();
            active_->pinch_pins.clear();
        }
        return true;
    }

    bool test_apply_dam_on_leak_pin_offline(size_t pin_idx, const TurboConfigExt& ext, uint64_t& out_merged_nonzero_px) {
        if (!active_ || pin_idx >= active_->leak_pins.size()) return false;
        push_session_history();
        const SmartFillLeakPin pin = active_->leak_pins[pin_idx];
        const size_t pidx = (pin.pocket_idx < active_->pockets.size()) ? pin.pocket_idx : 0u;
        const uint64_t prev_pk_filled = (pidx < active_->pockets.size()) ? active_->pockets[pidx].filled_pixels : active_->filled_pixels;
        SmartFillVirtualOp op{};
        op.kind  = SmartFillOpKind::Dam;
        op.ax    = pin.ax; op.ay = pin.ay;
        op.bx    = pin.bx; op.by = pin.by;
        op.pin_x = pin.center_x();
        op.pin_y = pin.center_y();
        op.dir_x = pin.dir_x; op.dir_y = pin.dir_y;
        op.cells = pin.dam_cells;
        const size_t op_idx = active_->ops.size();
        active_->ops.push_back(std::move(op));
        if (!test_refill_active_offline(ext, out_merged_nonzero_px)) return false;
        if (should_upgrade_dam_to_disc_cells(op_idx, pin, pidx, prev_pk_filled)) {
            active_->ops[op_idx].cells         = pin.disc_cells;
            active_->ops[op_idx].upgraded_seal = true;
            return test_refill_active_offline(ext, out_merged_nonzero_px);
        }
        return true;
    }

    bool test_undo_op_offline(const TurboConfigExt& ext, uint64_t& out_merged_nonzero_px) {
        if (!active_ || active_->hist.empty()) return false;
        const SmartFillHistSnap snap = std::move(active_->hist.back());
        active_->hist.pop_back();
        restore_session_history(snap);
        return test_refill_active_offline(ext, out_merged_nonzero_px);
    }

    size_t test_active_pocket_count() const noexcept {
        return active_ ? active_->pockets.size() : 0u;
    }

    uint64_t test_active_pocket_filled(size_t idx) const noexcept {
        return (active_ && idx < active_->pockets.size()) ? active_->pockets[idx].filled_pixels : 0ULL;
    }

    bool test_active_border_leaked() const noexcept {
        return active_ && active_->last_border_leaked;
    }

    const std::vector<SmartFillLeakPin>* test_active_leak_pins() const noexcept {
        return active_ ? &active_->leak_pins : nullptr;
    }

    std::vector<SmartFillLeakPin>* test_active_leak_pins_mut() noexcept {
        return active_ ? &active_->leak_pins : nullptr;
    }

    // Headless test helper: verifies per-commit Behind batching across drag-to-fill phases 1->2->3
    void test_record_batch_exec(bool use_behind, bool is_drag_skip = false) noexcept {
        if (is_drag_skip) {
            last_exec_drag_skip_ = true;
            return;
        }
        last_exec_drag_skip_  = false;
        last_exec_use_behind_ = use_behind;
        if (batch_exec_count_ == 0u) {
            batch_behind_first_ = use_behind;
            batch_mixed_behind_ = false;
        } else if (use_behind != batch_behind_first_) {
            batch_mixed_behind_ = true;
        }
        ++batch_exec_count_;
    }

    bool test_consume_commit_behind(int32_t phase) noexcept {
        const bool use_behind = (batch_exec_count_ > 0u) && batch_behind_first_ && !batch_mixed_behind_;
        batch_exec_count_     = 0u;
        batch_behind_first_   = false;
        batch_mixed_behind_   = false;
        last_exec_use_behind_ = false;
        (void)phase;
        return use_behind;
    }

    bool test_pin_drag_active() const noexcept {
        return pin_drag_.active;
    }

    uint64_t quick_unfill_commits() const noexcept {
        return quick_unfill_commits_.load(std::memory_order_relaxed);
    }

    // Free-draw gap dam telemetry (UI thread writer; read for the live check and bug reports)
    const SmartFillFreehandCommit& last_freehand_commit() const noexcept { return last_freehand_; }
    uint64_t freehand_commits() const noexcept { return freehand_commits_.load(std::memory_order_relaxed); }

    // Headless test hooks for the free-draw gap dam
    bool test_apply_manual_dam_polyline(std::vector<SmartFillDamPt> pts, const TurboConfig& cfg, const TurboConfigExt& ext) {
        const size_t before = active_ ? active_->ops.size() : 0u;
        const uint32_t raw_cnt = static_cast<uint32_t>(pts.size());
        apply_manual_dam_polyline(std::move(pts), raw_cnt, cfg, ext);
        return active_ != nullptr && active_->ops.size() > before;
    }
    int test_resolve_polyline_side(const std::vector<SmartFillDamPt>& pts) const noexcept {
        return resolve_manual_polyline_dam_side(pts);
    }
    void test_build_polyline_dam_op(SmartFillVirtualOp& op, int side_sign) const {
        if (active_) build_polyline_dam_op(op, side_sign, active_->bounds);
    }
    std::pair<uint32_t, uint32_t> test_polyline_side_reach(const SmartFillVirtualOp& op) const {
        std::vector<const sf::fill::smart::SmartFillTrace*> trs;
        if (active_) for (const auto& pk : active_->pockets) trs.push_back(&pk.trace);
        const SideReach rc = polyline_side_reach(op, trs);
        return { rc.near_reached, rc.far_reached };
    }
    void test_try_far_side_flip(int32_t x, int32_t y, const TurboConfig& cfg, const TurboConfigExt& ext) {
        try_far_side_flip(x, y, cfg, ext);
    }
    const std::vector<SmartFillVirtualOp>* test_active_ops() const noexcept { return active_ ? &active_->ops : nullptr; }
    std::vector<SmartFillVirtualOp>* test_active_ops_mut() noexcept { return active_ ? &active_->ops : nullptr; }
    size_t test_active_hist_size() const noexcept { return active_ ? active_->hist.size() : 0u; }
    const SmartFillHistSnap* test_active_hist_back() const noexcept {
        return (active_ && !active_->hist.empty()) ? &active_->hist.back() : nullptr;
    }
    uint64_t test_refill_calls() const noexcept { return refill_attempts_; }
    uint64_t test_count_session_reached() const noexcept { return count_session_reached(); }
    bool   test_drag_active() const noexcept { return drag_active_; }
    bool   test_drag_capture_enabled() const noexcept { return drag_cap_.enabled; }
    size_t test_drag_capture_points() const noexcept { return drag_cap_.pts.size(); }
    void   test_set_viewport(const CanvasViewportTransform& xf) noexcept { viewport_xf_ = xf; }
    void   test_clear_active_session_only() noexcept { clear_active_session_only(false); }

    const SmartFillLastExecDiag& last_exec_diag() const noexcept {
        return last_exec_diag_;
    }

    // Called from PWFillTool::CommitFill detour (UI thread) right around orig_commit_fill!
    void on_commit_fill_detour(
        void*                 fill_tool,
        CspFillCommitParams*  params,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        bool                  live_enabled = true
    ) {
        if (!host_cbs_.orig_commit_fill) return;
        if (in_retro_recommit_) {
            host_cbs_.orig_commit_fill(fill_tool, params);
            return;
        }
        ScopedBusyOp fill_busy(BusyOpBit::FloodFill);
        const int32_t phase = params ? params->commit_phase : 0;
        if ((phase == 1 || phase == 2) && has_active_session()) {
            // Clear only the previous active session so `pending_` just created by PWFloodFill::Execute
            // for this new stroke survives (fixes Wintab stylus follow-up fills losing gap suggestions!).
            clear_active_session_only(true);
        }

        // Latch Ctrl+Shift Quick Unfill on stroke start (phase 1 or single-shot phase 0) so
        // releasing keys a split second before MouseUp stays consistent across phases 1/2/3.
        if (phase == 1 || phase == 0 || !stroke_quick_unfill_latched_) {
            const bool ctrl  = test_use_mock_keys_ ? test_ctrl_  : ((GetKeyState(VK_CONTROL) & 0x8000) != 0);
            const bool shift = test_use_mock_keys_ ? test_shift_ : ((GetKeyState(VK_SHIFT)   & 0x8000) != 0);
            const bool alt   = test_use_mock_keys_ ? test_alt_   : ((GetKeyState(VK_MENU)    & 0x8000) != 0);
            const bool space = test_use_mock_keys_ ? test_space_ : ((GetKeyState(VK_SPACE)   & 0x8000) != 0);
            stroke_quick_unfill_slot_ = smart_fill_quick_unfill_target_slot(
                live_enabled, cfg.enabled, ext.exp_smart_fill_quick_unfill,
                ext.smart_fill_unfill_mode, ctrl, shift, alt, space
            );
            stroke_quick_unfill_latched_ = (phase == 1 || phase == 2);
        }

        const bool force_no_behind = (stroke_quick_unfill_slot_ == kSmartFillColorSlotTransparent);
        const bool use_behind = live_enabled && cfg.enabled && cfg.feature_smart_fill &&
                                (batch_exec_count_ > 0u) && batch_behind_first_ &&
                                !batch_mixed_behind_ && !force_no_behind;
        commit_use_behind_tid_.store(use_behind ? GetCurrentThreadId() : 0u, std::memory_order_release);
        {
            ScopedCspColorSlotOverride color_guard(
                (stroke_quick_unfill_slot_ != kSmartFillColorSlotNone) ? resolve_drawing_color_slot_ptr_seh() : nullptr,
                stroke_quick_unfill_slot_
            );
            if (color_guard.active() && (phase == 1 || phase == 0)) {
                quick_unfill_commits_.fetch_add(1, std::memory_order_relaxed);
            }
            host_cbs_.orig_commit_fill(fill_tool, params);
        }
        commit_use_behind_tid_.store(0u, std::memory_order_release);

        // Reset per-commit batch flags after EVERY CommitFill (phase 1, 2, 3, or 0) so
        // subsequent drag-to-fill pockets keep consistent Behind (mode 29) blending!
        batch_exec_count_     = 0u;
        batch_behind_first_   = false;
        batch_mixed_behind_   = false;
        last_exec_use_behind_ = false;

        const int32_t committed_unfill_slot = stroke_quick_unfill_slot_;
        if (phase == 3 || phase == 0) {
            stroke_quick_unfill_latched_ = false;
            stroke_quick_unfill_slot_    = kSmartFillColorSlotNone;
        }

        if (!live_enabled || !cfg.enabled || !cfg.feature_smart_fill || !ext.exp_smart_fill_retro_unfill || !retro_ready()) {
            if (pending_) {
                release_session_handles(*pending_);
                pending_.reset();
            }
            return;
        }
        if (phase == 3 && fill_tool && params && pending_ &&
            !pending_->incompatible_multi && !pending_->pockets.empty() &&
            pending_->execute_count == pending_->pockets.size()) {
            pending_->quick_unfill_slot = committed_unfill_slot;
            if (committed_unfill_slot == kSmartFillColorSlotTransparent) {
                pending_->use_behind = false;
            }
            activate_pending_session(fill_tool, params, cfg, ext);
        } else if ((phase == 3 || phase == 0) && pending_) {
            release_session_handles(*pending_);
            pending_.reset();
        }
    }

    void clear_active_session_only(bool invalidate = true) noexcept {
        cancel_async_analysis();
        const bool had_cursor_ovr = drag_active_ || pin_drag_.active || (hovered_.kind != SmartFillPinHitKind::None);
        drag_active_     = false;
        drag_cap_.reset();
        wt_lbtn_was_down_ = false;
        pin_drag_.reset();
        hovered_         = SmartFillPinHit{};
        if (had_cursor_ovr) notify_cursor_changed();
        if (!session_active_.exchange(false, std::memory_order_acq_rel) && !active_) {
            return;
        }
        if (active_) {
            release_session_handles(*active_);
            active_.reset();
        }
        if (invalidate && host_cbs_.invalidate_canvas_fn) {
            host_cbs_.invalidate_canvas_fn();
        }
    }

    void clear_gap_suggestions(bool invalidate = true) noexcept {
        cancel_async_analysis();
        bool had_visual = false;
        bool had_cursor_ovr = false;
        if (pin_drag_.active &&
            (pin_drag_.mode == SmartFillPinHitKind::LeakPin ||
             pin_drag_.mode == SmartFillPinHitKind::PinchPin)) {
            pin_drag_.reset();
            had_visual = true;
            had_cursor_ovr = true;
        }
        if (hovered_.kind == SmartFillPinHitKind::LeakPin ||
            hovered_.kind == SmartFillPinHitKind::PinchPin) {
            hovered_ = SmartFillPinHit{};
            had_visual = true;
            had_cursor_ovr = true;
        }
        if (had_cursor_ovr) notify_cursor_changed();
        if (active_) {
            if (!active_->leak_pins.empty() || !active_->pinch_pins.empty()) {
                active_->leak_pins.clear();
                active_->pinch_pins.clear();
                had_visual = true;
            }
        }
        if (invalidate && had_visual && host_cbs_.invalidate_canvas_fn) {
            host_cbs_.invalidate_canvas_fn();
        }
    }

    void on_settings_changed(bool retro_enabled, bool gap_suggestions_enabled) noexcept {
        gap_suggestions_enabled_.store(gap_suggestions_enabled, std::memory_order_release);
        if (!retro_enabled) {
            commit_and_clear_session(true);
        } else if (!gap_suggestions_enabled) {
            clear_gap_suggestions(true);
        }
    }

    void commit_and_clear_session(bool invalidate = true) noexcept {
        cancel_async_analysis();
        const bool had_cursor_ovr = drag_active_ || pin_drag_.active || (hovered_.kind != SmartFillPinHitKind::None);
        drag_active_     = false;
        drag_cap_.reset();
        wt_lbtn_was_down_ = false;
        pin_drag_.reset();
        hovered_         = SmartFillPinHit{};
        if (had_cursor_ovr) notify_cursor_changed();
        if (pending_) {
            release_session_handles(*pending_);
            pending_.reset();
        }
        if (!session_active_.exchange(false, std::memory_order_acq_rel) && !active_) {
            return;
        }
        if (active_) {
            release_session_handles(*active_);
            active_.reset();
        }
        if (invalidate && host_cbs_.invalidate_canvas_fn) {
            host_cbs_.invalidate_canvas_fn();
        }
    }

    // Paint native quiet rings, closed dams, pinch markers & live drag preview inside ScreenBlitOffscreenToHDC
    bool needs_overlay() const noexcept {
        if (!has_active_session() || !active_) return false;
        if (drag_active_ || pin_drag_.active || !active_->ops.empty()) return true;
        if (!gap_suggestions_enabled_.load(std::memory_order_acquire)) return false;
        return async_work_ != nullptr || !active_->leak_pins.empty() || !active_->pinch_pins.empty();
    }

    void draw_overlay(HDC hdc, HWND hwnd) noexcept {
        if (hwnd) last_canvas_hwnd_ = hwnd;
        poll_async_analysis();
        if (!has_active_session() || !active_ || !viewport_xf_.valid) return;
        const bool allow_sugg = gap_suggestions_enabled_.load(std::memory_order_acquire);
        if (!allow_sugg && active_->ops.empty() && !drag_active_ && !pin_drag_.active) return;
        const bool show_pinches = allow_sugg &&
                                  ((GetKeyState(VK_CONTROL) & 0x8000) != 0) &&
                                  ((GetKeyState(VK_SHIFT)   & 0x8000) == 0);
        const uint64_t now_ms = GetTickCount64();
        if (now_ms - last_theme_query_ms_ >= 500ULL || last_theme_query_ms_ == 0ULL) {
            last_theme_query_ms_ = now_ms;
            const CspThemePalette pal = query_csp_theme(exe_base_);
            overlay_theme_.tooltip_bg     = pal.header_bg;
            overlay_theme_.tooltip_border = pal.ctrl_border;
            overlay_theme_.tooltip_text   = pal.text;
            overlay_theme_.accent         = pal.accent;
            overlay_theme_.is_dark        = pal.is_dark;
        }
        static const std::vector<SmartFillLeakPin>  kEmptyLeaks;
        static const std::vector<SmartFillPinchPin> kEmptyPinches;
        draw_smart_fill_overlay_gdi(
            hdc,
            viewport_xf_,
            allow_sugg ? active_->leak_pins : kEmptyLeaks,
            allow_sugg ? active_->pinch_pins : kEmptyPinches,
            active_->ops,
            hovered_,
            drag_active_,
            drag_kind_,
            drag_ax_, drag_ay_,
            drag_bx_, drag_by_,
            active_->anim_start_ms,
            now_ms,
            show_pinches,
            pin_drag_.active ? &pin_drag_ : nullptr,
            &overlay_theme_,
            (drag_active_ && drag_cap_.enabled) ? &drag_cap_.pts : nullptr
        );
    }

    // UI-thread PreTranslateMessage interceptor (returns true if message was consumed by live Smart Fill session)
    bool handle_pretranslate_msg(
        const MSG*            msg,
        HWND                  canvas_hwnd,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext
    ) noexcept {
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::SmartFill)) {
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::SmartFill, "smart_fill_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, canvas_hwnd, cfg, ext);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(
        const MSG*            msg,
        HWND                  canvas_hwnd,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext
    ) {
        poll_async_analysis();
        if (!msg || !has_active_session() || !active_) return false;
        if (!cfg.enabled || !cfg.feature_smart_fill || !ext.exp_smart_fill_retro_unfill) {
            commit_and_clear_session(true);
            return false;
        }
        const bool allow_sugg = (ext.smart_fill_gap_suggestions != 0u);
        gap_suggestions_enabled_.store(allow_sugg, std::memory_order_release);
        if (!allow_sugg &&
            (!active_->leak_pins.empty() || !active_->pinch_pins.empty() ||
             hovered_.kind == SmartFillPinHitKind::LeakPin ||
             hovered_.kind == SmartFillPinHitKind::PinchPin ||
             (pin_drag_.active && (pin_drag_.mode == SmartFillPinHitKind::LeakPin ||
                                   pin_drag_.mode == SmartFillPinHitKind::PinchPin)))) {
            clear_gap_suggestions(true);
        }

        // Verify undo stack hasn't diverged externally (e.g. Edit -> Undo menu or another tool edit)
        if (!undo_cursor_matches_session()) {
            commit_and_clear_session(true);
            return false;
        }

        if (canvas_hwnd) last_canvas_hwnd_ = canvas_hwnd;
        const uint64_t now_ms = GetTickCount64();
        const UINT m = msg->message;

        if (m == WM_SETCURSOR && (pin_drag_.active || drag_active_ || hovered_.kind != SmartFillPinHitKind::None)) {
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(drag_active_ ? 32515 : 32649)));
            return true;
        }

        if (m == WM_CANCELMODE || m == WM_CAPTURECHANGED || m == 0x024Cu /*WM_POINTERCAPTURECHANGED*/ || m == WM_RBUTTONDOWN) {
            if (pin_drag_.active) {
                pin_drag_.reset();
                hovered_ = SmartFillPinHit{};
                notify_cursor_changed();
                invalidate_canvas();
                return (m == WM_RBUTTONDOWN);
            }
            if (drag_active_) {
                reset_manual_drag();
                notify_cursor_changed();
                invalidate_canvas();
                return (m == WM_RBUTTONDOWN);
            }
        }

        // Keyboard: Esc cancels active pin-drag first (else commits & clears session);
        // Ctrl+Z steps back last virtual dam/open first; Ctrl press/release toggles Let-Through pinch rings.
        if (m == WM_KEYUP || m == WM_SYSKEYUP) {
            if (msg->wParam == VK_CONTROL && allow_sugg && !active_->pinch_pins.empty()) {
                if (hovered_.kind == SmartFillPinHitKind::PinchPin) hovered_ = SmartFillPinHit{};
                invalidate_canvas();
            }
            return false;
        }
        if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
            const bool is_rep = (msg->lParam & (1LL << 30)) != 0;
            if (msg->wParam == VK_CONTROL && !is_rep && allow_sugg && !active_->pinch_pins.empty()) {
                invalidate_canvas();
                return false;
            }
            if (msg->wParam == VK_ESCAPE) {
                if (pin_drag_.active) {
                    pin_drag_.reset();
                    hovered_ = SmartFillPinHit{};
                    invalidate_canvas();
                    return true;
                }
                if (drag_active_) {
                    reset_manual_drag();
                    invalidate_canvas();
                    return true;
                }
                commit_and_clear_session(true);
                return true;
            }
            if (msg->wParam == VK_RETURN) {
                if (pin_drag_.active) {
                    commit_pin_drag_select(cfg, ext);
                    return true;
                }
                commit_and_clear_session(true);
                return false;
            }
            const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
            const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
            if (!is_rep && ctrl && !shift && !alt && msg->wParam == 'Z') {
                pin_drag_.reset();
                if (!active_->hist.empty()) {
                    const SmartFillHistSnap snap = std::move(active_->hist.back());
                    active_->hist.pop_back();
                    restore_session_history(snap);
                    if (apply_session_refill(cfg, ext)) {
                        show_hud(L"Smart Fill: Undid last dam / opening adjustment", 1400ULL);
                        if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOff);
                    }
                    return true;
                }
                // No more interactive edits -> end session and let CSP's native Ctrl+Z undo the fill!
                commit_and_clear_session(true);
                return false;
            }
            return false;
        }

        if (!viewport_xf_.valid || !canvas_hwnd || !IsWindow(canvas_hwnd)) return false;

        const bool is_ptr_down = (m == 0x0246u /*WM_POINTERDOWN*/);
        const bool is_ptr_move = (m == 0x0245u /*WM_POINTERUPDATE*/);
        const bool is_ptr_up   = (m == 0x0247u /*WM_POINTERUP*/);
        const bool is_wintab   = (m == 0x7FF0u /*WT_PACKET*/);
        const bool is_down_msg = (m == WM_LBUTTONDOWN || is_ptr_down);
        const bool is_up_msg   = (m == WM_LBUTTONUP || m == WM_NCLBUTTONUP || is_ptr_up);
        const bool is_move_msg = (m == WM_MOUSEMOVE || is_ptr_move);
        if (!is_down_msg && !is_up_msg && !is_move_msg && !is_wintab) return false;

        // Deduplicate Windows-synthesized mouse messages triggered right after WM_POINTERDOWN/UP
        constexpr uintptr_t kPenSigMask = 0xFFFFFF00u;
        constexpr uintptr_t kPenSigVal  = 0xFF515700u;
        const bool is_pen_synth_mouse =
            (m == WM_LBUTTONDOWN || m == WM_LBUTTONUP || m == WM_MOUSEMOVE) &&
            ((static_cast<uintptr_t>(GetMessageExtraInfo()) & kPenSigMask) == kPenSigVal);
        if (m == WM_LBUTTONDOWN && (is_pen_synth_mouse || (last_pointer_down_ms_ != 0ULL && now_ms - last_pointer_down_ms_ < 120ULL))) {
            if (pin_drag_.active || drag_active_ || (last_pointer_down_ms_ != 0ULL && now_ms - last_pointer_down_ms_ < 120ULL)) {
                return true;
            }
        }
        if ((m == WM_LBUTTONUP || m == WM_NCLBUTTONUP) &&
            (last_pointer_up_ms_ != 0ULL && now_ms - last_pointer_up_ms_ < 120ULL)) {
            return true;
        }

        // Convert screen pointer coordinates to main-window client coords
        POINT cl = msg->pt;
        if (is_wintab) {
            GetCursorPos(&cl);
        } else if (is_ptr_down || is_ptr_move || is_ptr_up) {
            cl.x = static_cast<LONG>(static_cast<int16_t>(LOWORD(msg->lParam)));
            cl.y = static_cast<LONG>(static_cast<int16_t>(HIWORD(msg->lParam)));
        }
        ScreenToClient(canvas_hwnd, &cl);
        const double cl_x = static_cast<double>(cl.x);
        const double cl_y = static_cast<double>(cl.y);
        const bool in_canvas = viewport_xf_.point_in_canvas_clip(cl.x, cl.y);
        const bool show_pinches = allow_sugg &&
                                  ((GetKeyState(VK_CONTROL) & 0x8000) != 0) &&
                                  ((GetKeyState(VK_SHIFT)   & 0x8000) == 0);

        auto sweep_pin_drag = [&](double wx, double wy, bool force_inv = false) {
            static const std::vector<SmartFillLeakPin>  kEmptyLeaks;
            static const std::vector<SmartFillPinchPin> kEmptyPinches;
            const size_t prev_trail = pin_drag_.trail_canvas.size();
            const double prev_x     = pin_drag_.last_wx;
            const double prev_y     = pin_drag_.last_wy;
            const size_t added = smart_fill_sweep_pins_along_segment(
                pin_drag_, viewport_xf_,
                allow_sugg ? active_->leak_pins : kEmptyLeaks,
                allow_sugg ? active_->pinch_pins : kEmptyPinches,
                active_->ops,
                show_pinches, wx, wy, 17.0
            );
            const bool moved_visibly = (pin_drag_.trail_canvas.size() != prev_trail) ||
                                       (std::hypot(wx - prev_x, wy - prev_y) >= 2.0);
            if (force_inv || added > 0u || (moved_visibly && (now_ms - last_drag_inv_ms_) >= 16ULL)) {
                last_drag_inv_ms_ = now_ms;
                invalidate_canvas();
            }
        };

        // Wintab stylus handler (0x7FF0 WT_PACKET): supports drag-selecting across gap buttons
        // ONLY when the pen touched down directly ON a pin — never hijacks CSP drag-to-fill!
        if (is_wintab) {
            const bool lbtn_dn     = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            const bool fresh_press = lbtn_dn && !wt_lbtn_was_down_;
            wt_lbtn_was_down_      = lbtn_dn;
            const bool space = (GetKeyState(VK_SPACE)   & 0x8000) != 0;
            const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
            if (!space && !alt && in_canvas) {
                if (pin_drag_.active) {
                    if (pin_drag_.started_by_wt && !lbtn_dn) {
                        commit_pin_drag_select(cfg, ext);
                    } else {
                        sweep_pin_drag(cl_x, cl_y);
                    }
                    return true;
                }
                if (drag_active_) {
                    double cx = 0.0, cy = 0.0;
                    if (viewport_xf_.client_to_canvas(cl_x, cl_y, cx, cy)) {
                        drag_bx_ = cx;
                        drag_by_ = cy;
                        const bool app = drag_cap_.add(SmartFillFreehandCapture::Src::Wintab, cl_x, cl_y, cx, cy, now_ms);
                        if (app || (now_ms - last_drag_inv_ms_) >= 16ULL) {
                            last_drag_inv_ms_ = now_ms;
                            invalidate_canvas();
                        }
                    }
                    return true;
                }
                if (now_ms < suppress_pen_until_ms_) {
                    return true;
                }
                // Pen already held down from outside a pin -> never hijack CSP drag-to-fill!
                if (lbtn_dn && !fresh_press) {
                    return false;
                }
                const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
                const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                if (ext.exp_smart_fill_quick_unfill && ctrl && shift) {
                    return false; // Let Ctrl+Shift Quick Unfill stylus taps pass through to PWFillTool
                }
                if (shift || ctrl) {
                    return true;
                }
                const SmartFillPinHit ph = hit_test_pins(cl_x, cl_y, 16.0, allow_sugg);
                if (ph.kind != SmartFillPinHitKind::None) {
                    if (fresh_press) {
                        pin_drag_.begin(ph, cl_x, cl_y, viewport_xf_, true);
                        hovered_ = ph;
                        notify_cursor_changed();
                        SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
                        last_drag_inv_ms_ = now_ms;
                        invalidate_canvas();
                    } else if (!lbtn_dn && (ph.kind != hovered_.kind || ph.index != hovered_.index)) {
                        const bool was_hov = (hovered_.kind != SmartFillPinHitKind::None);
                        hovered_ = ph;
                        if (!was_hov) {
                            notify_cursor_changed();
                            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
                        }
                        invalidate_canvas();
                    }
                    return true;
                }
                if (!lbtn_dn && hovered_.kind != SmartFillPinHitKind::None) {
                    hovered_ = SmartFillPinHit{};
                    notify_cursor_changed();
                    invalidate_canvas();
                }
            }
            return false;
        }

        // Move handler (WM_MOUSEMOVE + Windows Ink 0x0245 WM_POINTERUPDATE)
        if (is_move_msg) {
            if (pin_drag_.active) {
                const bool still_down = is_ptr_move
                    ? ((msg->wParam & 0x00040000u) != 0u /*POINTER_MESSAGE_FLAG_INCONTACT*/)
                    : (((msg->wParam & MK_LBUTTON) != 0) || ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0));
                if (!still_down) {
                    commit_pin_drag_select(cfg, ext);
                    return true;
                }
                sweep_pin_drag(cl_x, cl_y);
                return true;
            }
            if (drag_active_) {
                double cx = 0.0, cy = 0.0;
                if (viewport_xf_.client_to_canvas(cl_x, cl_y, cx, cy)) {
                    drag_bx_ = cx;
                    drag_by_ = cy;
                    const bool app = drag_cap_.add(is_ptr_move ? SmartFillFreehandCapture::Src::Pointer
                                                               : SmartFillFreehandCapture::Src::Mouse,
                                                   cl_x, cl_y, cx, cy, now_ms);
                    if (app || (now_ms - last_drag_inv_ms_) >= 16ULL) {
                        last_drag_inv_ms_ = now_ms;
                        invalidate_canvas();
                    }
                }
                return true;
            }
            const bool space = (GetKeyState(VK_SPACE)   & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
            const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
            const bool held_down = is_ptr_move
                ? ((msg->wParam & 0x00040000u) != 0u)
                : ((msg->wParam & MK_LBUTTON) != 0);
            // Never hijack an already-held drag (CSP drag-to-fill, Space+pan, palette drag)
            // or modifier-override move into gap buttons!
            if (!in_canvas || held_down || space || alt || (ext.exp_smart_fill_quick_unfill && ctrl && shift)) {
                if (hovered_.kind != SmartFillPinHitKind::None) {
                    hovered_ = SmartFillPinHit{};
                    notify_cursor_changed();
                    invalidate_canvas();
                }
                return false;
            }
            const SmartFillPinHit nh = hit_test_pins(cl_x, cl_y, 16.0, allow_sugg);
            if (nh.kind != hovered_.kind || nh.index != hovered_.index) {
                const bool was_hov = (hovered_.kind != SmartFillPinHitKind::None);
                const bool now_hov = (nh.kind != SmartFillPinHitKind::None);
                hovered_ = nh;
                if (was_hov != now_hov) {
                    notify_cursor_changed();
                    if (now_hov) {
                        SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
                    }
                }
                invalidate_canvas();
            }
            // Consume hover moves strictly over a pin so CSP does not run cursor-preview repaints
            // or fight our hand cursor beneath the button (zero mouse & button flicker!).
            return (nh.kind != SmartFillPinHitKind::None);
        }

        // Press-down handler (WM_LBUTTONDOWN + Windows Ink 0x0246 WM_POINTERDOWN)
        if (is_down_msg) {
            if (!in_canvas) return false;
            const bool space = key_down(VK_SPACE);
            if (space) return false; // Never hijack Space+Drag canvas pan!
            const bool shift = key_down(VK_SHIFT);
            const bool ctrl  = key_down(VK_CONTROL);
            const bool alt   = key_down(VK_MENU);
            if (alt) return false; // Let CSP Eyedropper / Alt work normally
            if (ext.exp_smart_fill_quick_unfill && ctrl && shift) {
                // Ctrl+Shift+Click starts a fresh Quick Unfill immediately instead of a virtual Dam/Open
                commit_and_clear_session(true);
                return false;
            }

            // 1. Direct press on any visible gap / dam / pinch button -> start click-or-drag multi-gap selection!
            const SmartFillPinHit hit = hit_test_pins(cl_x, cl_y, 16.0, allow_sugg);
            if (hit.kind != SmartFillPinHitKind::None &&
                ((!shift && !ctrl) || (ctrl && !shift && hit.kind == SmartFillPinHitKind::PinchPin))) {
                if (is_ptr_down) last_pointer_down_ms_ = now_ms;
                suppress_pen_until_ms_ = now_ms + 260ULL;
                pin_drag_.begin(hit, cl_x, cl_y, viewport_xf_, false);
                hovered_ = hit;
                notify_cursor_changed();
                SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
                last_drag_inv_ms_ = now_ms;
                invalidate_canvas();
                return true;
            }

            // 2. Shift+drag (virtual dam / Close Off) or Ctrl+drag (virtual opening / Let Through)
            if (shift || ctrl) {
                double cx = 0.0, cy = 0.0;
                if (viewport_xf_.client_to_canvas(cl_x, cl_y, cx, cy)) {
                    if (is_ptr_down) last_pointer_down_ms_ = now_ms;
                    drag_active_     = true;
                    drag_kind_       = shift ? SmartFillOpKind::Dam : SmartFillOpKind::Open;
                    drag_start_wx_   = cl_x;
                    drag_start_wy_   = cl_y;
                    drag_ax_ = drag_bx_ = cx;
                    drag_ay_ = drag_by_ = cy;
                    // Free-draw applies to Shift+drag dams only; Ctrl+drag openings stay straight.
                    drag_cap_.begin(shift && ext.smart_fill_freehand_dam != 0,
                                    is_ptr_down ? SmartFillFreehandCapture::Src::Pointer
                                                : SmartFillFreehandCapture::Src::Mouse,
                                    cl_x, cl_y, cx, cy, now_ms);
                    notify_cursor_changed();
                    last_drag_inv_ms_ = now_ms;
                    invalidate_canvas();
                    return true;
                }
            }

            // 3. Plain click outside pins -> commit & end session, pass click to CSP for a fresh fill!
            commit_and_clear_session(true);
            return false;
        }

        // Release handler (WM_LBUTTONUP + WM_NCLBUTTONUP + Windows Ink 0x0247 WM_POINTERUP)
        if (is_up_msg) {
            if (is_ptr_up) last_pointer_up_ms_ = now_ms;
            suppress_pen_until_ms_ = 0ULL;
            wt_lbtn_was_down_ = false;
            if (pin_drag_.active) {
                sweep_pin_drag(cl_x, cl_y, true);
                commit_pin_drag_select(cfg, ext);
                return true;
            }
            if (!drag_active_) return false;
            drag_active_ = false;
            notify_cursor_changed();
            double cx = drag_bx_, cy = drag_by_;
            viewport_xf_.client_to_canvas(cl_x, cl_y, cx, cy);
            drag_bx_ = cx;
            drag_by_ = cy;
            drag_cap_.finish(cl_x, cl_y, cx, cy);
            // Mode latched at press; unticking the setting mid-drag forces the straight dam.
            const bool freehand = drag_cap_.enabled && drag_kind_ == SmartFillOpKind::Dam &&
                                  ext.smart_fill_freehand_dam != 0;
            const double end_dist = std::hypot(cl_x - drag_start_wx_, cl_y - drag_start_wy_);
            // A loop that returns to its start is not a click: free-draw uses the max excursion.
            const double screen_dist = freehand ? drag_cap_.max_excursion_px : end_dist;
            std::vector<SmartFillDamPt> fh_pts = std::move(drag_cap_.pts);
            drag_cap_.reset();
            if (screen_dist < 4.5) {
                // Short Shift+click: either hit a pin or attempt Far-Side Flip across an existing dam!
                const SmartFillPinHit hit = hit_test_pins(cl_x, cl_y, 16.0, allow_sugg);
                if (hit.kind != SmartFillPinHitKind::None) {
                    handle_pin_click(hit, cfg, ext);
                } else if (drag_kind_ == SmartFillOpKind::Dam) {
                    try_far_side_flip(static_cast<int32_t>(std::floor(cx)), static_cast<int32_t>(std::floor(cy)), cfg, ext);
                } else {
                    invalidate_canvas();
                }
            } else if (freehand) {
                const uint32_t raw_cnt = static_cast<uint32_t>(fh_pts.size());
                if (smart_fill_finalize_dam_polyline(fh_pts, view_scale_at(cx, cy))) {
                    apply_manual_dam_polyline(std::move(fh_pts), raw_cnt, cfg, ext);
                } else if (end_dist >= 4.5) {
                    // Straight within tolerance: the classic straight dam, exactly as before.
                    apply_manual_swipe(drag_kind_, drag_ax_, drag_ay_, drag_bx_, drag_by_, cfg, ext);
                } else {
                    invalidate_canvas();
                }
            } else {
                apply_manual_swipe(drag_kind_, drag_ax_, drag_ay_, drag_bx_, drag_by_, cfg, ext);
            }
            return true;
        }

        return false;
    }

private:
    struct StagedTile {
        int32_t tx = 0;
        int32_t ty = 0;
        int32_t w  = 0;
        int32_t h  = 0;
        bool    all_opaque = false;
        std::vector<uint8_t> alpha;
    };

    struct SmartFillDragPocket {
        int32_t                         seed_x = 0;
        int32_t                         seed_y = 0;
        sf::fill::smart::SmartFillTrace trace{};
        uint64_t                        filled_pixels = 0ULL;
        bool                            border_leaked = false;
    };

    struct LiveSession {
        static constexpr size_t   kMaxDragPockets     = 64u;
        static constexpr uint64_t kMaxDragTracePixels = 33554432ULL; // 32M px across pocket traces

        // Fill geometry & options
        PWRect  bounds{};
        int32_t canvas_w = 0;
        int32_t canvas_h = 0;
        int32_t seed_x   = 0;
        int32_t seed_y   = 0;
        bool    is_multi = false;
        BoostSharedPtr sel_off_sp{};
        int32_t sel_ox   = 0;
        int32_t sel_oy   = 0;
        sf::fill::smart::SmartFillOptions opts{};
        sf::fill::smart::Rgb8             known_inks_buf[SmartFillKnownInkRing::kCap]{};
        size_t                             known_inks_cnt = 0u;
        sf::fill::smart::SmartFillMode    out_mode = sf::fill::smart::SmartFillMode::SameTransparent;
        bool                               use_behind = false;
        bool                               binarize_aa = false;
        int32_t                            max_gap_px = 120;
        int32_t                            quick_unfill_slot = kSmartFillColorSlotNone;
        uint64_t                           session_gen = 0ULL;

        // Cached snapshot tiles for <5ms offline re-runs (pre-stroke union across all drag pockets)
        std::unique_ptr<CachedSnapshotTileSource> snapshot;

        // Per-pocket seeds & traces (1 pocket for single-click fill, >=1 pockets for drag-to-fill)
        std::vector<SmartFillDragPocket> pockets;
        uint64_t                         total_trace_pixels = 0ULL;
        bool                             incompatible_multi = false;

        // Current detected pins & interactive edits
        std::vector<SmartFillLeakPin>    leak_pins;
        std::vector<SmartFillPinchPin>   pinch_pins;
        std::vector<SmartFillVirtualOp>  ops;
        std::vector<SmartFillHistSnap>   hist;
        uint64_t                         filled_pixels = 0ULL;
        bool                             last_border_leaked = false;
        uint64_t                         anim_start_ms = 0ULL;
        uint32_t                         execute_count = 0u;

        // CSP commit & undo handles (ref-counted while active!)
        void*          fill_tool = nullptr;
        BoostSharedPtr tool_variant{};
        BoostSharedPtr canvas_view{};
        BoostSharedPtr canvas_model{};
        void*          committed_undo_cursor = nullptr;
    };

    struct AsyncAnalysisJob {
        CspSmartFillBridge*              owner = nullptr;
        uint64_t                         gen = 0ULL;
        std::vector<SmartFillDragPocket> pockets;
        int32_t                          bounds_x = 0;
        int32_t                          bounds_y = 0;
        int32_t                          gap_hint = 0;
        int32_t                          max_gap_px = 120;
        bool                             detect_gaps = true;
        SmartFillAnalysisResult          result{};
        bool                             done = false;
    };

    static bool is_point_reached_in_trace(
        const sf::fill::smart::SmartFillTrace& tr,
        int32_t bounds_x,
        int32_t bounds_y,
        int32_t cx,
        int32_t cy
    ) noexcept {
        const int32_t lx = cx - (bounds_x + tr.originX);
        const int32_t ly = cy - (bounds_y + tr.originY);
        if (lx < 0 || ly < 0 || lx >= tr.width || ly >= tr.height) return false;
        const size_t idx = static_cast<size_t>(ly) * static_cast<size_t>(tr.width) + static_cast<size_t>(lx);
        return idx < tr.bfsDist.size() && tr.bfsDist[idx] != sf::fill::smart::SmartFillTrace::kUnreached;
    }

    static SmartFillAnalysisResult analyze_pockets_batch(
        std::vector<SmartFillDragPocket>& pockets,
        int32_t bounds_x,
        int32_t bounds_y,
        const std::vector<SmartFillVirtualOp>& active_ops,
        int32_t gap_hint,
        int32_t max_gap_px,
        bool detect_gaps
    ) {
        std::vector<SmartFillAnalysisResult> parts(pockets.size());
        for (size_t i = 0; i < pockets.size(); ++i) {
            auto& pk = pockets[i];
            if (pk.trace.width <= 0 || pk.trace.height <= 0) {
                pk.filled_pixels = 0ULL;
                pk.border_leaked = false;
                continue;
            }
            const std::vector<int8_t> lab0_snap = pk.trace.deferredLab0;
            if (pk.trace.hasDeferred) {
                sf::fill::smart::finishDeferredTrace(pk.trace);
            }
            if (detect_gaps) {
                parts[i] = analyze_smart_fill_bottlenecks(
                    pk.trace, bounds_x, bounds_y, active_ops, true, 0, 64,
                    gap_hint, pk.seed_x, pk.seed_y,
                    lab0_snap.empty() ? nullptr : lab0_snap.data(), lab0_snap.size(),
                    max_gap_px
                );
            } else {
                compute_trace_fill_summary(pk.trace, parts[i].filled_pixels, parts[i].border_leaked);
            }
            pk.filled_pixels = parts[i].filled_pixels;
            pk.border_leaked = parts[i].border_leaked;
        }
        return merge_smart_fill_analysis_results(parts);
    }

    void push_session_history() {
        if (!active_) return;
        SmartFillHistSnap snap{};
        snap.ops    = active_->ops;
        snap.seed_x = active_->seed_x;
        snap.seed_y = active_->seed_y;
        snap.pocket_seeds.reserve(active_->pockets.size());
        for (const auto& pk : active_->pockets) {
            snap.pocket_seeds.push_back(SmartFillPixelCoord{ pk.seed_x, pk.seed_y });
        }
        active_->hist.push_back(std::move(snap));
        if (active_->hist.size() > 32u) active_->hist.erase(active_->hist.begin());
    }

    void restore_session_history(const SmartFillHistSnap& snap) {
        if (!active_) return;
        active_->ops    = snap.ops;
        active_->seed_x = snap.seed_x;
        active_->seed_y = snap.seed_y;
        const size_t n = std::min(snap.pocket_seeds.size(), active_->pockets.size());
        for (size_t i = 0; i < n; ++i) {
            active_->pockets[i].seed_x = snap.pocket_seeds[i].x;
            active_->pockets[i].seed_y = snap.pocket_seeds[i].y;
        }
        if (!active_->pockets.empty()) {
            active_->seed_x = active_->pockets[0].seed_x;
            active_->seed_y = active_->pockets[0].seed_y;
        }
    }

    static void compute_trace_fill_summary(
        const sf::fill::smart::SmartFillTrace& tr,
        uint64_t& out_filled,
        bool&     out_border
    ) noexcept {
        out_filled = 0ULL;
        out_border = false;
        const int32_t w = tr.width;
        const int32_t h = tr.height;
        if (w <= 0 || h <= 0) return;
        const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
        if (tr.bfsDist.size() < n) return;
        constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
        const uint32_t* d = tr.bfsDist.data();
        for (int32_t y = 0; y < h; ++y) {
            const size_t ro = static_cast<size_t>(y) * static_cast<size_t>(w);
            const bool y_edge = (y == 0 || y == h - 1);
            for (int32_t x = 0; x < w; ++x) {
                if (d[ro + static_cast<size_t>(x)] != kUn) {
                    ++out_filled;
                    if (y_edge || x == 0 || x == w - 1) out_border = true;
                }
            }
        }
    }

    static void sp_addref(const BoostSharedPtr& sp) noexcept {
        if (sp.ctrl) {
            _InterlockedIncrement(reinterpret_cast<volatile long*>(sp.ctrl + 8));
        }
    }

    static void sp_release(BoostSharedPtr& sp) noexcept {
        uint8_t* ctrl = sp.ctrl;
        sp.ptr  = nullptr;
        sp.ctrl = nullptr;
        if (!ctrl) return;
        __try {
            const long prev_use = _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 8), -1);
            if (prev_use == 1) {
                void** vt = *reinterpret_cast<void***>(ctrl);
                using VFn = void(__fastcall*)(void*);
                reinterpret_cast<VFn>(vt[1])(ctrl); // dispose()
                const long prev_weak = _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 12), -1);
                if (prev_weak == 1) {
                    reinterpret_cast<VFn>(vt[2])(ctrl); // destroy()
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static void release_session_handles(LiveSession& s) noexcept {
        sp_release(s.sel_off_sp);
        sp_release(s.tool_variant);
        sp_release(s.canvas_view);
        sp_release(s.canvas_model);
        s.fill_tool = nullptr;
        s.committed_undo_cursor = nullptr;
    }

    void cancel_async_analysis() noexcept {
        if (async_work_) {
            WaitForThreadpoolWorkCallbacks(async_work_, TRUE);
            CloseThreadpoolWork(async_work_);
            async_work_ = nullptr;
        }
        std::lock_guard<std::mutex> lk(async_mtx_);
        async_job_.reset();
        async_pending_.store(false, std::memory_order_release);
    }

    void poll_async_analysis() noexcept {
        if (async_pending_.load(std::memory_order_acquire) || !async_work_) {
            return;
        }
        WaitForThreadpoolWorkCallbacks(async_work_, FALSE);
        CloseThreadpoolWork(async_work_);
        async_work_ = nullptr;
        std::unique_ptr<AsyncAnalysisJob> done_job;
        {
            std::lock_guard<std::mutex> lk(async_mtx_);
            done_job = std::move(async_job_);
        }
        if (!done_job || !done_job->done || !active_ || active_->session_gen != done_job->gen) {
            return;
        }
        const bool allow_sugg = done_job->detect_gaps &&
                                gap_suggestions_enabled_.load(std::memory_order_acquire);
        const auto& res_a = done_job->result;
        if (allow_sugg) {
            if (const char* bp = paths::smart_fill_bench_u8(); bp && bp[0]) {
                FILE* f = nullptr;
                if (fopen_s(&f, bp, "a") == 0 && f) {
                    std::fprintf(f, "t=%llu [SMART-GAP] seed=(%d,%d) pockets=%zu pins=%zu pinch=%zu thresh=%u phase=%u border=%d sealed=%d specks=%u max_gap=%d w=[",
                        static_cast<unsigned long long>(GetTickCount64()),
                        active_->seed_x, active_->seed_y,
                        done_job->pockets.size(),
                        res_a.leak_pins.size(), res_a.pinch_pins.size(),
                        static_cast<unsigned>(res_a.chosen_thresh), static_cast<unsigned>(res_a.phase_used),
                        res_a.border_leaked ? 1 : 0, res_a.border_sealed ? 1 : 0,
                        static_cast<unsigned>(res_a.specks_sanitized), active_->max_gap_px);
                    for (size_t i = 0; i < res_a.leak_pins.size() && i < 8u; ++i) {
                        std::fprintf(f, "%s%d@(%d,%d)", i ? "," : "",
                                     res_a.leak_pins[i].width_px,
                                     res_a.leak_pins[i].x,
                                     res_a.leak_pins[i].y);
                    }
                    std::fprintf(f, "]\n");
                    std::fclose(f);
                }
            }
        }
        active_->pockets            = std::move(done_job->pockets);
        active_->filled_pixels      = done_job->result.filled_pixels;
        active_->last_border_leaked = done_job->result.border_leaked;
        if (allow_sugg) {
            active_->leak_pins  = std::move(done_job->result.leak_pins);
            active_->pinch_pins = std::move(done_job->result.pinch_pins);
        } else {
            active_->leak_pins.clear();
            active_->pinch_pins.clear();
        }
        if (allow_sugg && !active_->leak_pins.empty()) {
            wchar_t msg[160]{};
            if (active_->leak_pins.size() == 1u) {
                std::swprintf(msg, 160,
                    L"Smart Fill: %d px gap detected \u2014 click ring or Shift+drag to close off & unfill",
                    active_->leak_pins[0].width_px);
            } else {
                std::swprintf(msg, 160,
                    L"Smart Fill: %zu gaps detected \u2014 click or drag across rings to close off & unfill",
                    active_->leak_pins.size());
            }
            show_hud(msg, 2800ULL);
            invalidate_canvas();
        } else if (allow_sugg && !active_->pinch_pins.empty()) {
            invalidate_canvas();
        }
    }

    void ensure_async_analysis_ready() noexcept {
        if (async_work_) {
            WaitForThreadpoolWorkCallbacks(async_work_, FALSE);
            async_pending_.store(false, std::memory_order_release);
            poll_async_analysis();
        }
    }

    void* read_undo_cursor_seh(void* canvas_model) const noexcept {
        if (!canvas_model || !fn_undo_get_stack_) return nullptr;
        void* cur = nullptr;
        BoostSharedPtr sp_stack{ nullptr, nullptr };
        __try {
            fn_undo_get_stack_(canvas_model, &sp_stack);
            if (sp_stack.ptr) {
                cur = *reinterpret_cast<void* const*>(
                    reinterpret_cast<const uint8_t*>(sp_stack.ptr) + 0x20
                );
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            cur = nullptr;
        }
        sp_release(sp_stack);
        return cur;
    }

    bool undo_cursor_matches_session() const noexcept {
        if (test_skip_undo_check_) return active_ != nullptr;
        if (!active_ || !active_->canvas_model.ptr || !active_->committed_undo_cursor) return false;
        return read_undo_cursor_seh(active_->canvas_model.ptr) == active_->committed_undo_cursor;
    }

    void show_hud(const wchar_t* msg, uint64_t ms = 1800ULL) const noexcept {
        if (host_cbs_.show_hud_fn && msg) host_cbs_.show_hud_fn(msg, ms);
    }

    void invalidate_canvas() const noexcept {
        if (host_cbs_.invalidate_canvas_fn) host_cbs_.invalidate_canvas_fn();
    }

    void notify_cursor_changed() const noexcept {
        if (host_cbs_.notify_cursor_changed_fn) host_cbs_.notify_cursor_changed_fn();
    }

    class CspTileSource final : public sf::fill::smart::SmartTileSource {
    public:
        CspTileSource(
            const CspSmartFillBridge* bridge,
            void*    flood_fill,
            void*    ref_off,
            int32_t  ref_ox,
            int32_t  ref_oy,
            bool     is_multi_layer,
            void*    vec_off,
            void*    single_layer,
            uint8_t* single_layer_ctrl,
            void*    sel_off,
            int32_t  sel_ox,
            int32_t  sel_oy,
            PWRect   bounds,
            CachedSnapshotTileSource* recorder = nullptr
        ) noexcept
            : b_(bridge), ff_(flood_fill), ref_off_(ref_off), ref_ox_(ref_ox), ref_oy_(ref_oy),
              is_multi_(is_multi_layer), vec_off_(vec_off),
              single_layer_(single_layer), single_layer_ctrl_(single_layer_ctrl),
              sel_off_(sel_off), sel_ox_(sel_ox), sel_oy_(sel_oy),
              bounds_(bounds), recorder_(recorder) {
            ref_w_ = b_->fn_off_w_(ref_off_);
            ref_h_ = b_->fn_off_h_(ref_off_);
            if (sel_off_) {
                sel_w_ = b_->fn_off_w_(sel_off_);
                sel_h_ = b_->fn_off_h_(sel_off_);
            }
        }

        std::int32_t width() const noexcept override { return bounds_.right - bounds_.left; }
        std::int32_t height() const noexcept override { return bounds_.bottom - bounds_.top; }

        int32_t  ref_w() const noexcept { return ref_w_; }
        int32_t  ref_h() const noexcept { return ref_h_; }
        int32_t  last_probe_rbpp() const noexcept { return last_rbpp_; }
        int32_t  last_probe_abpp() const noexcept { return last_abpp_; }
        uint32_t rendered_tiles_count() const noexcept { return rendered_tiles_; }
        void     set_recorder(CachedSnapshotTileSource* recorder) noexcept { recorder_ = recorder; }

        sf::Result<sf::fill::smart::ImageRgba8> readInputTile(
            std::int32_t tx, std::int32_t ty, std::int32_t tileW, std::int32_t tileH
        ) override {
            sf::fill::smart::ImageRgba8 img;
            img.width  = tileW;
            img.height = tileH;
            img.pixels.assign(static_cast<size_t>(tileW) * static_cast<size_t>(tileH), sf::fill::smart::Rgba8{0, 0, 0, 0});

            const int32_t cx0 = bounds_.left + tx;
            const int32_t cy0 = bounds_.top  + ty;
            const int32_t cx1 = cx0 + tileW;
            const int32_t cy1 = cy0 + tileH;

            // Mirror stock PWFloodFill::PrepareTile (0x1427934C2..0x1427935AA):
            // Render multi-layer / vector refs via RenderRefRect AND lazily render single-layer
            // Vector/Tone/Frame/Text/Mask tiles via PWLayer::EnsureRendered before locking!
            ensure_ref_tiles_rendered(cx0, cy0, cx1, cy1);

            bool any_nonzero = false;
            int32_t rx0 = cx0 - ref_ox_;
            int32_t ry0 = cy0 - ref_oy_;
            int32_t rx1 = cx1 - ref_ox_;
            int32_t ry1 = cy1 - ref_oy_;
            if (rx0 < 0) rx0 = 0;
            if (ry0 < 0) ry0 = 0;
            if (rx1 > ref_w_) rx1 = ref_w_;
            if (ry1 > ref_h_) ry1 = ref_h_;
            if (rx0 < rx1 && ry0 < ry1) {
                const int32_t lock_rc[4] = { rx0, ry0, rx1, ry1 };
                alignas(16) uint8_t lock_buf[0x180]{};
                alignas(16) uint8_t iter_buf[0x80]{};
                b_->fn_lock_ctor_(lock_buf, ref_off_);
                if (b_->fn_lock_rect_(lock_buf, 0, lock_rc)) {
                    // Query offscreen channel depths immediately after LockRect (matches 0x1427E66F0)
                    // so empty/unallocated seed tiles still expose rbpp/abpp for alpha-only fallback!
                    last_rbpp_ = b_->fn_rgb_bpp_(lock_buf);
                    last_abpp_ = b_->fn_alpha_bpp_(lock_buf);
                    b_->fn_iter_ctor_(iter_buf, lock_buf, 0);
                    int32_t sub[4]{};
                    while (b_->fn_iter_next_(iter_buf, sub)) {
                        int32_t sx0 = std::max(sub[0], rx0);
                        int32_t sy0 = std::max(sub[1], ry0);
                        int32_t sx1 = std::min(sub[2], rx1);
                        int32_t sy1 = std::min(sub[3], ry1);
                        const int32_t sw = sx1 - sx0;
                        const int32_t sh = sy1 - sy0;
                        if (sw <= 0 || sh <= 0) continue;

                        if (!b_->fn_lock_seek_(lock_buf, sx0, sy0)) continue;
                        const uint8_t* rptr = b_->fn_rgb_ptr_(lock_buf);
                        const uint8_t* aptr = b_->fn_alpha_ptr_(lock_buf);
                        const int32_t  rstr = b_->fn_rgb_stride_(lock_buf);
                        const int32_t  astr = b_->fn_alpha_stride_(lock_buf);
                        const int32_t  rbpp = b_->fn_rgb_bpp_(lock_buf);
                        const int32_t  abpp = b_->fn_alpha_bpp_(lock_buf);
                        last_rbpp_ = rbpp;
                        last_abpp_ = abpp;

                        const int32_t ox = (sx0 + ref_ox_) - cx0;
                        const int32_t oy = (sy0 + ref_oy_) - cy0;

#if defined(__AVX2__)
                        const __m256i shuf_bgrx_to_rgb0 = _mm256_setr_epi8(
                            2, 1, 0, -1, 6, 5, 4, -1, 10, 9, 8, -1, 14, 13, 12, -1,
                            2, 1, 0, -1, 6, 5, 4, -1, 10, 9, 8, -1, 14, 13, 12, -1);
                        const __m256i v_alpha_ff = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
                        const __m256i v_zero = _mm256_setzero_si256();
#endif
                        for (int32_t row = 0; row < sh; ++row) {
                            auto* dst = img.pixels.data() + static_cast<size_t>(oy + row) * static_cast<size_t>(tileW) + static_cast<size_t>(ox);
                            const uint8_t* sr = rptr ? (rptr + static_cast<ptrdiff_t>(row) * rstr) : nullptr;
                            const uint8_t* sa = aptr ? (aptr + static_cast<ptrdiff_t>(row) * astr) : nullptr;
                            if (abpp == 1 && sa && rbpp == 4 && sr) {
                                int32_t col = 0;
#if defined(__AVX2__)
                                for (; col + 32 <= sw; col += 32) {
                                    const __m256i va32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sa + col));
                                    if (_mm256_testz_si256(va32, va32)) {
                                        continue; // 32 transparent pixels skipped without reading RGB!
                                    }
                                    any_nonzero = true;
                                    for (int32_t g = 0; g < 32; g += 8) {
                                        const uint64_t a8 = *reinterpret_cast<const uint64_t*>(sa + col + g);
                                        if (a8 == 0ULL) continue;
                                        const __m128i a_lo = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa + col + g));
                                        const __m256i a32 = _mm256_cvtepu8_epi32(a_lo);
                                        const __m256i nz = _mm256_cmpgt_epi32(a32, v_zero);
                                        const __m256i rgb_raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sr + static_cast<size_t>(col + g) * 4u));
                                        const __m256i rgb0 = _mm256_shuffle_epi8(rgb_raw, shuf_bgrx_to_rgb0);
                                        const __m256i rgba = _mm256_and_si256(_mm256_or_si256(rgb0, _mm256_slli_epi32(a32, 24)), nz);
                                        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + col + g), rgba);
                                    }
                                }
#endif
                                for (; col < sw; ++col) {
                                    const uint8_t a = sa[col];
                                    if (a != 0) {
                                        any_nonzero = true;
                                        const uint8_t* p = sr + static_cast<size_t>(col) * 4u;
                                        dst[col] = sf::fill::smart::Rgba8{p[2], p[1], p[0], a};
                                    }
                                }
                            } else if (abpp == 0 && rbpp == 4 && sr) {
                                any_nonzero = true;
                                int32_t col = 0;
#if defined(__AVX2__)
                                for (; col + 8 <= sw; col += 8) {
                                    const __m256i rgb_raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sr + static_cast<size_t>(col) * 4u));
                                    const __m256i rgba = _mm256_or_si256(_mm256_shuffle_epi8(rgb_raw, shuf_bgrx_to_rgb0), v_alpha_ff);
                                    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + col), rgba);
                                }
#endif
                                for (; col < sw; ++col) {
                                    const uint8_t* p = sr + static_cast<size_t>(col) * 4u;
                                    dst[col] = sf::fill::smart::Rgba8{p[2], p[1], p[0], 255u};
                                }
                            } else if (abpp == 1 && sa && rbpp == 1 && sr) {
                                for (int32_t col = 0; col < sw; ++col) {
                                    const uint8_t a = sa[col];
                                    if (a != 0) {
                                        any_nonzero = true;
                                        const uint8_t g = sr[col];
                                        dst[col] = sf::fill::smart::Rgba8{g, g, g, a};
                                    }
                                }
                            } else {
                                for (int32_t col = 0; col < sw; ++col) {
                                    const uint8_t a = (abpp == 1 && sa) ? sa[col] : (abpp == 0 ? 255u : 0u);
                                    if (a != 0) {
                                        any_nonzero = true;
                                        if (rbpp == 1 && sr) {
                                            const uint8_t g = sr[col];
                                            dst[col] = sf::fill::smart::Rgba8{g, g, g, a};
                                        } else {
                                            dst[col] = sf::fill::smart::Rgba8{0, 0, 0, a};
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                b_->fn_lock_dtor_(lock_buf);
            }

            // Record full 256x256 (or edge) tiles into snapshot cache; never record 33x33 seed probes!
            if (recorder_ &&
                smart_fill_is_full_snapshot_tile(tx, ty, tileW, tileH, width(), height()) &&
                !recorder_->has_input_tile(tx, ty)) {
                if (!any_nonzero) {
                    recorder_->put_empty_input_tile(tx, ty);
                } else if (recorder_->cached_tile_count() < 512u) {
                    recorder_->put_input_tile(tx, ty, img);
                } else {
                    recorder_->mark_truncated();
                }
            }
            return img;
        }

        sf::Result<std::optional<std::vector<std::uint8_t>>> readBoundTile(
            std::int32_t tx, std::int32_t ty, std::int32_t tileW, std::int32_t tileH
        ) override {
            if (!sel_off_) return std::optional<std::vector<std::uint8_t>>{std::nullopt};

            std::vector<uint8_t> cov(static_cast<size_t>(tileW) * static_cast<size_t>(tileH), 0u);
            const int32_t cx0 = bounds_.left + tx;
            const int32_t cy0 = bounds_.top  + ty;
            int32_t rx0 = std::max(0, cx0 - sel_ox_);
            int32_t ry0 = std::max(0, cy0 - sel_oy_);
            int32_t rx1 = std::min(sel_w_, cx0 + tileW - sel_ox_);
            int32_t ry1 = std::min(sel_h_, cy0 + tileH - sel_oy_);
            if (rx0 < rx1 && ry0 < ry1) {
                const int32_t lock_rc[4] = { rx0, ry0, rx1, ry1 };
                alignas(16) uint8_t lock_buf[0x180]{};
                alignas(16) uint8_t iter_buf[0x80]{};
                b_->fn_lock_ctor_(lock_buf, sel_off_);
                if (b_->fn_lock_rect_(lock_buf, 0, lock_rc)) {
                    b_->fn_iter_ctor_(iter_buf, lock_buf, 0);
                    int32_t sub[4]{};
                    while (b_->fn_iter_next_(iter_buf, sub)) {
                        int32_t sx0 = std::max(sub[0], rx0);
                        int32_t sy0 = std::max(sub[1], ry0);
                        int32_t sx1 = std::min(sub[2], rx1);
                        int32_t sy1 = std::min(sub[3], ry1);
                        const int32_t sw = sx1 - sx0;
                        const int32_t sh = sy1 - sy0;
                        if (sw <= 0 || sh <= 0) continue;

                        if (!b_->fn_lock_seek_(lock_buf, sx0, sy0)) continue;
                        const uint8_t* aptr = b_->fn_alpha_ptr_(lock_buf);
                        const int32_t  astr = b_->fn_alpha_stride_(lock_buf);
                        if (!aptr) continue;

                        const int32_t ox = (sx0 + sel_ox_) - cx0;
                        const int32_t oy = (sy0 + sel_oy_) - cy0;
                        for (int32_t row = 0; row < sh; ++row) {
                            std::memcpy(
                                cov.data() + static_cast<size_t>(oy + row) * static_cast<size_t>(tileW) + static_cast<size_t>(ox),
                                aptr + static_cast<ptrdiff_t>(row) * astr,
                                static_cast<size_t>(sw)
                            );
                        }
                    }
                }
                b_->fn_lock_dtor_(lock_buf);
            }
            if (recorder_ &&
                smart_fill_is_full_snapshot_tile(tx, ty, tileW, tileH, width(), height())) {
                recorder_->put_bound_tile(tx, ty, cov);
            }
            return std::optional<std::vector<std::uint8_t>>{std::move(cov)};
        }

    private:
        void render_one_ref_tile(const PWRect& trc) const {
            if (is_multi_ || vec_off_ != nullptr) {
                if (b_->fn_render_ref_rect_) {
                    b_->fn_render_ref_rect_(ff_, &trc);
                    ++rendered_tiles_;
                }
            } else if (single_layer_ != nullptr &&
                       b_->fn_layer_is_editing_mask_ != nullptr &&
                       b_->fn_layer_ensure_rendered_ != nullptr) {
                const int32_t is_mask = b_->fn_layer_is_editing_mask_(single_layer_);
                BoostSharedPtr sp{ single_layer_, single_layer_ctrl_ };
                sp_addref(sp);
                // Verified at 0x1425A8260..0x1425A82F5: callee releases `sp` before returning!
                b_->fn_layer_ensure_rendered_(&sp, &trc, 0, is_mask);
                ++rendered_tiles_;
            }
        }

        void ensure_ref_tiles_rendered(int32_t cx0, int32_t cy0, int32_t cx1, int32_t cy1) const {
            const bool need_multi  = (is_multi_ || vec_off_ != nullptr) && (b_->fn_render_ref_rect_ != nullptr);
            const bool need_single = !need_multi && (single_layer_ != nullptr) &&
                                     (b_->fn_layer_is_editing_mask_ != nullptr) &&
                                     (b_->fn_layer_ensure_rendered_ != nullptr);
            if ((!need_multi && !need_single) || !b_->fn_off_tile_idx_ || !b_->fn_off_tile_rect_) return;

            PWRect ref_rc{};
            if (!smart_fill_clip_ref_local_rect(bounds_, ref_ox_, ref_oy_, ref_w_, ref_h_,
                                                cx0, cy0, cx1, cy1, ref_rc)) {
                return;
            }

            auto* ff_bytes = reinterpret_cast<uint8_t*>(ff_);
            auto* fl_beg = *reinterpret_cast<uint32_t**>(ff_bytes + 0x70);
            auto* fl_end = *reinterpret_cast<uint32_t**>(ff_bytes + 0x78);
            const ptrdiff_t fl_cnt = (fl_beg && fl_end > fl_beg) ? (fl_end - fl_beg) : 0;

            for (int32_t rty = ref_rc.top & ~255; rty < ref_rc.bottom; rty += 256) {
                for (int32_t rtx = ref_rc.left & ~255; rtx < ref_rc.right; rtx += 256) {
                    const int32_t tidx = b_->fn_off_tile_idx_(ref_off_, rtx, rty);
                    if (tidx >= 0 && tidx < fl_cnt) {
                        if ((fl_beg[tidx] & 1u) != 0u) continue;
                        PWRect trc{};
                        b_->fn_off_tile_rect_(ref_off_, &trc, tidx);
                        render_one_ref_tile(trc);
                        fl_beg[tidx] |= 1u;
                    } else {
                        PWRect trc{ rtx, rty, std::min(rtx + 256, ref_w_), std::min(rty + 256, ref_h_) };
                        render_one_ref_tile(trc);
                    }
                }
            }
        }

        const CspSmartFillBridge* b_;
        void*    ff_;
        void*    ref_off_;
        int32_t  ref_ox_, ref_oy_;
        int32_t  ref_w_ = 0, ref_h_ = 0;
        bool     is_multi_;
        void*    vec_off_;
        void*    single_layer_;
        uint8_t* single_layer_ctrl_;
        void*    sel_off_;
        int32_t  sel_ox_, sel_oy_;
        int32_t  sel_w_ = 0, sel_h_ = 0;
        PWRect   bounds_;
        CachedSnapshotTileSource* recorder_;
        mutable int32_t  last_rbpp_      = -1;
        mutable int32_t  last_abpp_      = -1;
        mutable uint32_t rendered_tiles_ = 0u;
    };

    class CspTileSink final : public sf::fill::smart::SmartTileSink {
    public:
        explicit CspTileSink(sf::fill::smart::SmartFillMode mode, bool binarize_aa = false) noexcept
            : mode_(mode), binarize_aa_(binarize_aa) {}

        [[nodiscard]] bool wantsComposite() const noexcept override { return false; }

        std::vector<StagedTile> tiles;
        int32_t min_x = 0x7FFFFFFF, min_y = 0x7FFFFFFF;
        int32_t max_x = -0x7FFFFFFF, max_y = -0x7FFFFFFF;

        sf::Result<void> writeTile(
            std::int32_t tx, std::int32_t ty,
            const sf::fill::smart::ImageRgba8& pixels,
            std::span<const double> wF,
            std::span<const double> aInkF,
            std::span<const double> cov
        ) override {
            const int32_t w = pixels.width;
            const int32_t h = pixels.height;
            const size_t n = static_cast<size_t>(w) * static_cast<size_t>(h);
            if (w <= 0 || h <= 0) return {};

            StagedTile st;
            st.tx = tx;
            st.ty = ty;
            st.w  = w;
            st.h  = h;
            if (mode_ == sf::fill::smart::SmartFillMode::Below && cov.size() == n) {
                const double* cp = cov.data();
                // Zero-alloc O(1) check for solid all-1.0 interior tiles!
                if (cp[0] >= 1.0 && cp[n >> 1] >= 1.0 && cp[n - 1] >= 1.0) {
                    bool all_one = true;
                    size_t i = 0;
#if defined(__AVX2__)
                    const __m256d v1 = _mm256_set1_pd(1.0);
                    for (; i + 4 <= n; i += 4) {
                        const __m256d v = _mm256_loadu_pd(cp + i);
                        if (_mm256_movemask_pd(_mm256_cmp_pd(v, v1, _CMP_GE_OQ)) != 0xF) {
                            all_one = false;
                            break;
                        }
                    }
#endif
                    if (all_one) {
                        for (; i < n; ++i) {
                            if (cp[i] < 1.0) { all_one = false; break; }
                        }
                    }
                    if (all_one) {
                        st.all_opaque = true;
                        if (tx < min_x)     min_x = tx;
                        if (ty < min_y)     min_y = ty;
                        if (tx + w > max_x) max_x = tx + w;
                        if (ty + h > max_y) max_y = ty + h;
                        tiles.push_back(std::move(st));
                        return {};
                    }
                }
                // Fast AVX2 double -> uint8 conversion + single-pass tight bbox!
                st.alpha.resize(n);
                uint8_t* dst = st.alpha.data();
                bool any = false;
                int32_t t_min_x = w, t_max_x = -1, t_min_y = h, t_max_y = -1;
#if defined(__AVX2__)
                const __m256d v0 = _mm256_setzero_pd();
                const __m256d v1 = _mm256_set1_pd(1.0);
                const __m256d v255 = _mm256_set1_pd(255.0);
#endif
                for (int32_t y = 0; y < h; ++y) {
                    const double* cRow = cp + static_cast<size_t>(y) * static_cast<size_t>(w);
                    uint8_t* dRow = dst + static_cast<size_t>(y) * static_cast<size_t>(w);
                    int32_t row_min_x = w;
                    int32_t row_max_x = -1;
                    int32_t x = 0;
#if defined(__AVX2__)
                    for (; x + 4 <= w; x += 4) {
                        const __m256d vc = _mm256_min_pd(_mm256_max_pd(_mm256_loadu_pd(cRow + x), v0), v1);
                        const __m256d vs = _mm256_round_pd(_mm256_mul_pd(vc, v255),
                                                           _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
                        const __m128i vi = _mm256_cvtpd_epi32(vs);
                        alignas(16) int32_t tmp[4];
                        _mm_store_si128(reinterpret_cast<__m128i*>(tmp), vi);
                        for (int32_t k = 0; k < 4; ++k) {
                            uint8_t a = static_cast<uint8_t>(tmp[k]);
                            if (binarize_aa_) a = (a >= 128u) ? 255u : 0u;
                            dRow[x + k] = a;
                            if (a != 0u) {
                                if (x + k < row_min_x) row_min_x = x + k;
                                row_max_x = x + k;
                            }
                        }
                    }
#endif
                    for (; x < w; ++x) {
                        const double c = std::clamp(cRow[x], 0.0, 1.0);
                        uint8_t a = static_cast<uint8_t>(sf::fill::smart::roundEven(c * 255.0));
                        if (binarize_aa_) a = (a >= 128u) ? 255u : 0u;
                        dRow[x] = a;
                        if (a != 0u) {
                            if (x < row_min_x) row_min_x = x;
                            row_max_x = x;
                        }
                    }
                    if (row_max_x >= 0) {
                        any = true;
                        if (row_min_x < t_min_x) t_min_x = row_min_x;
                        if (row_max_x > t_max_x) t_max_x = row_max_x;
                        if (y < t_min_y) t_min_y = y;
                        t_max_y = y;
                    }
                }
                if (any) {
                    if (tx + t_min_x < min_x)     min_x = tx + t_min_x;
                    if (ty + t_min_y < min_y)     min_y = ty + t_min_y;
                    if (tx + t_max_x + 1 > max_x) max_x = tx + t_max_x + 1;
                    if (ty + t_max_y + 1 > max_y) max_y = ty + t_max_y + 1;
                    tiles.push_back(std::move(st));
                }
                return {};
            } else if (wF.size() == n && aInkF.size() == n && cov.size() == n) {
                // O(1) zero-alloc fast path for pure interior solid tiles (wF==1, aInkF==0, cov==1)
                if (cov[0] >= 1.0 && wF[0] >= 1.0 && aInkF[0] <= 0.0 &&
                    cov[n >> 1] >= 1.0 && wF[n >> 1] >= 1.0 && aInkF[n >> 1] <= 0.0 &&
                    cov[n - 1] >= 1.0 && wF[n - 1] >= 1.0 && aInkF[n - 1] <= 0.0) {
                    bool all_solid = true;
                    for (size_t i = 0; i < n; ++i) {
                        if (cov[i] < 1.0 || wF[i] < 1.0 || aInkF[i] > 0.0) {
                            all_solid = false;
                            break;
                        }
                    }
                    if (all_solid) {
                        st.all_opaque = true;
                        if (tx < min_x)     min_x = tx;
                        if (ty < min_y)     min_y = ty;
                        if (tx + w > max_x) max_x = tx + w;
                        if (ty + h > max_y) max_y = ty + h;
                        tiles.push_back(std::move(st));
                        return {};
                    }
                }
                st.alpha = sf::fill::smart::computeLockAlphaAmounts(wF, aInkF, cov, mode_, 1.0);
            } else {
                st.alpha.resize(n, 0u);
                for (size_t i = 0; i < n && i < pixels.pixels.size(); ++i) st.alpha[i] = pixels.pixels[i].a;
            }
            if (binarize_aa_) {
                for (uint8_t& a : st.alpha) a = (a >= 128u) ? 255u : 0u;
            }

            bool any = false;
            int32_t t_min_x = w, t_max_x = -1, t_min_y = h, t_max_y = -1;
            const uint8_t* ap = st.alpha.data();
            for (int32_t y = 0; y < h; ++y) {
                const uint8_t* row = ap + static_cast<size_t>(y) * static_cast<size_t>(w);
                int32_t x = 0;
                while (x + 8 <= w) {
                    uint64_t v8 = 0;
                    std::memcpy(&v8, row + x, 8);
                    if (v8 == 0) { x += 8; continue; }
                    for (int32_t k = 0; k < 8; ++k, ++x) {
                        if (row[x] != 0) {
                            any = true;
                            if (x < t_min_x) t_min_x = x;
                            if (x > t_max_x) t_max_x = x;
                            if (y < t_min_y) t_min_y = y;
                            if (y > t_max_y) t_max_y = y;
                        }
                    }
                }
                for (; x < w; ++x) {
                    if (row[x] != 0) {
                        any = true;
                        if (x < t_min_x) t_min_x = x;
                        if (x > t_max_x) t_max_x = x;
                        if (y < t_min_y) t_min_y = y;
                        if (y > t_max_y) t_max_y = y;
                    }
                }
            }
            if (any) {
                if (tx + t_min_x < min_x)     min_x = tx + t_min_x;
                if (ty + t_min_y < min_y)     min_y = ty + t_min_y;
                if (tx + t_max_x + 1 > max_x) max_x = tx + t_max_x + 1;
                if (ty + t_max_y + 1 > max_y) max_y = ty + t_max_y + 1;
                tiles.push_back(std::move(st));
            }
            return {};
        }

        void discard() override {
            tiles.clear();
            min_x = min_y = 0x7FFFFFFF;
            max_x = max_y = -0x7FFFFFFF;
        }

        // Union another pocket's staged tiles into this sink (exact Porter-Duff alpha union
        // on overlapping tiles so multi-pocket drag-to-fill commits into one seamless mask).
        void merge_from(const CspTileSink& other) {
            if (other.tiles.empty() || other.min_x >= other.max_x || other.min_y >= other.max_y) return;
            if (tiles.empty()) {
                tiles = other.tiles;
                min_x = other.min_x; min_y = other.min_y;
                max_x = other.max_x; max_y = other.max_y;
                return;
            }
            if (other.min_x < min_x) min_x = other.min_x;
            if (other.min_y < min_y) min_y = other.min_y;
            if (other.max_x > max_x) max_x = other.max_x;
            if (other.max_y > max_y) max_y = other.max_y;

            std::unordered_map<uint64_t, size_t> index_by_key;
            index_by_key.reserve(tiles.size() * 2u);
            auto tile_key = [](int32_t tx, int32_t ty) noexcept -> uint64_t {
                return (static_cast<uint64_t>(static_cast<uint32_t>(ty)) << 32) |
                       static_cast<uint64_t>(static_cast<uint32_t>(tx));
            };
            for (size_t i = 0; i < tiles.size(); ++i) {
                index_by_key[tile_key(tiles[i].tx, tiles[i].ty)] = i;
            }
            for (const auto& src : other.tiles) {
                auto it = index_by_key.find(tile_key(src.tx, src.ty));
                if (it == index_by_key.end()) {
                    index_by_key[tile_key(src.tx, src.ty)] = tiles.size();
                    tiles.push_back(src);
                    continue;
                }
                auto& dst = tiles[it->second];
                if (dst.all_opaque) continue;
                if (src.all_opaque) {
                    dst.all_opaque = true;
                    dst.alpha.clear();
                    continue;
                }
                const size_t n = std::min(dst.alpha.size(), src.alpha.size());
                bool all_ff = (n == static_cast<size_t>(dst.w) * static_cast<size_t>(dst.h)) && (n > 0u);
                for (size_t i = 0; i < n; ++i) {
                    const uint8_t a = smart_fill_union_alpha_u8(dst.alpha[i], src.alpha[i]);
                    dst.alpha[i] = a;
                    if (a != 255u) all_ff = false;
                }
                if (all_ff) {
                    dst.all_opaque = true;
                    dst.alpha.clear();
                }
            }
        }

    private:
        sf::fill::smart::SmartFillMode mode_;
        bool binarize_aa_ = false;
    };

    bool build_csp_alpha_offscreen(
        const CspTileSink& sink,
        const PWRect&      bounds,
        int32_t            canvas_w,
        int32_t            canvas_h,
        void*              sel_off,
        int32_t            sel_ox,
        int32_t            sel_oy,
        BoostSharedPtr*    out_sp,
        PWRect*            out_dirty_rect
    ) const {
        if (sink.tiles.empty() || sink.min_x >= sink.max_x || sink.min_y >= sink.max_y) {
            out_sp->ptr  = nullptr;
            out_sp->ctrl = nullptr;
            *out_dirty_rect = PWRect{ 0, 0, 0, 0 };
            return true;
        }

        const PWRect dirty{
            bounds.left + sink.min_x,
            bounds.top  + sink.min_y,
            bounds.left + sink.max_x,
            bounds.top  + sink.max_y
        };

        fn_off_create_sp_(out_sp);
        if (!out_sp->ptr) return false;
        fn_off_init_alpha_(out_sp->ptr, canvas_w, canvas_h, 1);

        // O(1) tile grid lookup by (tx >> 8, ty >> 8) — true O(M + N)!
        const int32_t bw = std::max<int32_t>(1, bounds.right - bounds.left);
        const int32_t bh = std::max<int32_t>(1, bounds.bottom - bounds.top);
        const int32_t gw = (bw + 255) >> 8;
        const int32_t gh = (bh + 255) >> 8;
        std::vector<int32_t> grid(static_cast<size_t>(gw) * static_cast<size_t>(gh), -1);
        for (size_t ti = 0; ti < sink.tiles.size(); ++ti) {
            const int32_t gx = sink.tiles[ti].tx >> 8;
            const int32_t gy = sink.tiles[ti].ty >> 8;
            if (gx >= 0 && gx < gw && gy >= 0 && gy < gh) {
                grid[static_cast<size_t>(gy) * static_cast<size_t>(gw) + static_cast<size_t>(gx)] = static_cast<int32_t>(ti);
            }
        }

        alignas(16) uint8_t dlock[0x180]{};
        alignas(16) uint8_t diter[0x80]{};
        fn_lock_ctor_(dlock, out_sp->ptr);
        const int32_t drc[4] = { dirty.left, dirty.top, dirty.right, dirty.bottom };
        if (fn_lock_rect_(dlock, 1, drc)) {
            fn_iter_ctor_(diter, dlock, 1);
            int32_t sub[4]{};
            while (fn_iter_next_(diter, sub)) {
                const int32_t gx0 = std::max<int32_t>(0, (sub[0] - bounds.left) >> 8);
                const int32_t gy0 = std::max<int32_t>(0, (sub[1] - bounds.top)  >> 8);
                const int32_t gx1 = std::min<int32_t>(gw - 1, (sub[2] - 1 - bounds.left) >> 8);
                const int32_t gy1 = std::min<int32_t>(gh - 1, (sub[3] - 1 - bounds.top)  >> 8);
                for (int32_t gy = gy0; gy <= gy1; ++gy) {
                    for (int32_t gx = gx0; gx <= gx1; ++gx) {
                        const int32_t idx = grid[static_cast<size_t>(gy) * static_cast<size_t>(gw) + static_cast<size_t>(gx)];
                        if (idx < 0) continue;
                        const auto& t = sink.tiles[static_cast<size_t>(idx)];
                        const int32_t tcx0 = bounds.left + t.tx;
                        const int32_t tcy0 = bounds.top  + t.ty;
                        const int32_t tcx1 = tcx0 + t.w;
                        const int32_t tcy1 = tcy0 + t.h;
                        const int32_t sx0 = std::max(sub[0], tcx0);
                        const int32_t sy0 = std::max(sub[1], tcy0);
                        const int32_t sx1 = std::min(sub[2], tcx1);
                        const int32_t sy1 = std::min(sub[3], tcy1);
                        const int32_t sw = sx1 - sx0;
                        const int32_t sh = sy1 - sy0;
                        if (sw <= 0 || sh <= 0) continue;

                        if (!fn_lock_seek_(dlock, sx0, sy0)) continue;
                        uint8_t* aptr = fn_alpha_ptr_(dlock);
                        const int32_t astr = fn_alpha_stride_(dlock);
                        if (!aptr) continue;

                        if (t.all_opaque) {
                            for (int32_t row = 0; row < sh; ++row) {
                                std::memset(aptr + static_cast<ptrdiff_t>(row) * astr, 255, static_cast<size_t>(sw));
                            }
                        } else {
                            const int32_t lx = sx0 - tcx0;
                            const int32_t ly = sy0 - tcy0;
                            for (int32_t row = 0; row < sh; ++row) {
                                std::memcpy(
                                    aptr + static_cast<ptrdiff_t>(row) * astr,
                                    t.alpha.data() + static_cast<size_t>(ly + row) * static_cast<size_t>(t.w) + static_cast<size_t>(lx),
                                    static_cast<size_t>(sw)
                                );
                            }
                        }
                    }
                }
            }
        }
        fn_lock_dtor_(dlock);

        if (sel_off && fn_off_clip_sel_) {
            fn_off_clip_sel_(out_sp->ptr, sel_off, sel_ox, sel_oy);
        }

        *out_dirty_rect = dirty;
        return true;
    }

    SmartFillPinHit hit_test_pins(double wx, double wy, double radius_px, bool allow_gap_suggestions) const noexcept {
        if (!active_ || !viewport_xf_.valid) return SmartFillPinHit{};
        static const std::vector<SmartFillLeakPin>  kEmptyLeaks;
        static const std::vector<SmartFillPinchPin> kEmptyPinches;
        const bool show_pinches = allow_gap_suggestions && ((GetKeyState(VK_CONTROL) & 0x8000) != 0);
        return smart_fill_hit_test_pins_pure(
            viewport_xf_,
            allow_gap_suggestions ? active_->leak_pins : kEmptyLeaks,
            allow_gap_suggestions ? active_->pinch_pins : kEmptyPinches,
            active_->ops,
            show_pinches, wx, wy, radius_px
        );
    }

    void activate_pending_session(
        void* fill_tool, const CspFillCommitParams* params,
        const TurboConfig& cfg, const TurboConfigExt& ext
    ) {
        if (!pending_ || !fill_tool || !params || !params->canvas_model.ptr) {
            if (pending_) {
                release_session_handles(*pending_);
                pending_.reset();
            }
            return;
        }
        void* cur = read_undo_cursor_seh(params->canvas_model.ptr);
        if (!cur) {
            release_session_handles(*pending_);
            pending_.reset();
            return;
        }
        const bool allow_sugg = (ext.smart_fill_gap_suggestions != 0u);
        gap_suggestions_enabled_.store(allow_sugg, std::memory_order_release);
        cancel_async_analysis();
        if (active_) {
            release_session_handles(*active_);
            active_.reset();
        }
        active_ = std::move(pending_);
        active_->fill_tool             = fill_tool;
        active_->tool_variant          = params->tool_variant;
        active_->canvas_view           = params->canvas_view;
        active_->canvas_model          = params->canvas_model;
        active_->committed_undo_cursor = cur;
        active_->anim_start_ms         = GetTickCount64();
        active_->session_gen           = ++async_gen_;
        sp_addref(active_->tool_variant);
        sp_addref(active_->canvas_view);
        sp_addref(active_->canvas_model);
        session_active_.store(true, std::memory_order_release);

        bool any_deferred = false;
        for (const auto& pk : active_->pockets) {
            if (pk.trace.hasDeferred) { any_deferred = true; break; }
        }
        if (any_deferred) {
            auto job = std::make_unique<AsyncAnalysisJob>();
            job->owner       = this;
            job->gen         = active_->session_gen;
            job->pockets     = std::move(active_->pockets);
            job->bounds_x    = active_->bounds.left;
            job->bounds_y    = active_->bounds.top;
            job->gap_hint    = active_->opts.gap;
            job->max_gap_px  = active_->max_gap_px;
            job->detect_gaps = allow_sugg;
            {
                std::lock_guard<std::mutex> lk(async_mtx_);
                async_job_ = std::move(job);
            }
            async_pending_.store(true, std::memory_order_release);
            async_work_ = CreateThreadpoolWork(
                [](PTP_CALLBACK_INSTANCE, PVOID ctx, PTP_WORK) {
                    auto* b = static_cast<CspSmartFillBridge*>(ctx);
                    AsyncAnalysisJob* j = nullptr;
                    {
                        std::lock_guard<std::mutex> lk(b->async_mtx_);
                        j = b->async_job_.get();
                    }
                    bool ran_gap_detect = false;
                    if (j) {
                        const bool do_gaps = j->detect_gaps && b->gap_suggestions_enabled_.load(std::memory_order_acquire);
                        ran_gap_detect = do_gaps;
                        try {
                            j->result = analyze_pockets_batch(
                                j->pockets, j->bounds_x, j->bounds_y, {},
                                j->gap_hint, j->max_gap_px, do_gaps
                            );
                        } catch (...) {
                            j->result = {};
                        }
                        {
                            std::lock_guard<std::mutex> lk(b->async_mtx_);
                            j->done = true;
                        }
                    }
                    b->async_pending_.store(false, std::memory_order_release);
                    if (ran_gap_detect) {
                        b->invalidate_canvas();
                    }
                },
                this, nullptr);
            if (async_work_) {
                SubmitThreadpoolWork(async_work_);
            } else {
                // Synchronous fallback if threadpool work creation ever fails
                const bool do_gaps = async_job_->detect_gaps && gap_suggestions_enabled_.load(std::memory_order_acquire);
                async_job_->result = analyze_pockets_batch(
                    async_job_->pockets, async_job_->bounds_x, async_job_->bounds_y, {},
                    async_job_->gap_hint, async_job_->max_gap_px, do_gaps
                );
                async_job_->done = true;
                async_pending_.store(false, std::memory_order_release);
                active_->pockets            = std::move(async_job_->pockets);
                active_->leak_pins          = std::move(async_job_->result.leak_pins);
                active_->pinch_pins         = std::move(async_job_->result.pinch_pins);
                active_->filled_pixels      = async_job_->result.filled_pixels;
                active_->last_border_leaked = async_job_->result.border_leaked;
                async_job_.reset();
            }
        }
        (void)cfg;
    }

    void commit_pin_drag_select(const TurboConfig& cfg, const TurboConfigExt& ext) {
        if (!pin_drag_.active) return;
        const SmartFillPinHitKind mode = pin_drag_.mode;
        std::vector<size_t> selected = std::move(pin_drag_.selected);
        pin_drag_.reset();
        hovered_ = SmartFillPinHit{};
        notify_cursor_changed();
        if (!active_ || selected.empty()) {
            invalidate_canvas();
            return;
        }
        if (selected.size() == 1u) {
            SmartFillPinHit single{};
            single.kind  = mode;
            single.index = selected[0];
            handle_pin_click(single, cfg, ext);
            return;
        }

        push_session_history();

        if (mode == SmartFillPinHitKind::LeakPin) {
            std::vector<uint64_t> prev_pk_filled;
            std::vector<bool>     prev_pk_border;
            prev_pk_filled.reserve(active_->pockets.size());
            prev_pk_border.reserve(active_->pockets.size());
            for (const auto& pk : active_->pockets) {
                prev_pk_filled.push_back(pk.filled_pixels);
                prev_pk_border.push_back(pk.border_leaked);
            }
            struct PlacedDam {
                SmartFillLeakPin pin;
                size_t           op_idx = 0u;
            };
            std::vector<PlacedDam> placed;
            placed.reserve(selected.size());
            for (size_t idx : selected) {
                if (idx >= active_->leak_pins.size()) continue;
                const SmartFillLeakPin pin = active_->leak_pins[idx];
                SmartFillVirtualOp op{};
                op.kind  = SmartFillOpKind::Dam;
                op.ax    = pin.ax; op.ay = pin.ay;
                op.bx    = pin.bx; op.by = pin.by;
                op.pin_x = pin.center_x();
                op.pin_y = pin.center_y();
                op.dir_x = pin.dir_x; op.dir_y = pin.dir_y;
                op.cells = pin.dam_cells;
                const size_t op_idx = active_->ops.size();
                active_->ops.push_back(std::move(op));
                placed.push_back(PlacedDam{ pin, op_idx });
            }
            if (!placed.empty() && apply_session_refill(cfg, ext)) {
                bool upgraded_any = false;
                for (const auto& pd : placed) {
                    if (pd.op_idx >= active_->ops.size() || pd.pin.disc_cells.empty()) continue;
                    const size_t pidx = (pd.pin.pocket_idx < active_->pockets.size()) ? pd.pin.pocket_idx : 0u;
                    const uint64_t prev_f = (pidx < prev_pk_filled.size()) ? prev_pk_filled[pidx] : 0ULL;
                    if (should_upgrade_dam_to_disc_cells(pd.op_idx, pd.pin, pidx, prev_f)) {
                        active_->ops[pd.op_idx].cells         = pd.pin.disc_cells;
                        active_->ops[pd.op_idx].upgraded_seal = true;
                        upgraded_any = true;
                    }
                }
                if (upgraded_any) {
                    apply_session_refill(cfg, ext);
                }
                // If click landed inside the gap throat so the dam sealed the room AWAY from that
                // pocket's seed (leaving the huge border-leaking exterior filled), flip ONLY that pocket's seed!
                bool flipped_any = false;
                for (const auto& pd : placed) {
                    if (!pd.pin.has_room_seed) continue;
                    const size_t pidx = (pd.pin.pocket_idx < active_->pockets.size()) ? pd.pin.pocket_idx : 0u;
                    if (pidx >= prev_pk_border.size() || pidx >= active_->pockets.size()) continue;
                    if (!prev_pk_border[pidx]) continue;
                    const auto& pk = active_->pockets[pidx];
                    if (!(pk.border_leaked || pk.filled_pixels * 2ULL > prev_pk_filled[pidx])) continue;
                    uint64_t room_filled = 0ULL;
                    if (preview_filled_count(active_->ops, pd.pin.room_seed_x, pd.pin.room_seed_y, room_filled) &&
                        room_filled > 0ULL && room_filled * 2ULL < pk.filled_pixels) {
                        active_->pockets[pidx].seed_x = pd.pin.room_seed_x;
                        active_->pockets[pidx].seed_y = pd.pin.room_seed_y;
                        if (pidx == 0u) {
                            active_->seed_x = pd.pin.room_seed_x;
                            active_->seed_y = pd.pin.room_seed_y;
                        }
                        flipped_any = true;
                    }
                }
                if (flipped_any) {
                    apply_session_refill(cfg, ext);
                }
                wchar_t msg[144]{};
                if (active_->leak_pins.empty()) {
                    std::swprintf(msg, 144, L"Closed off %zu gaps \u2014 leaked paint pulled back cleanly", placed.size());
                } else {
                    std::swprintf(msg, 144, L"Closed off %zu gaps \u2014 %zu gap%ls still open",
                                  placed.size(), active_->leak_pins.size(), active_->leak_pins.size() == 1u ? L"" : L"s");
                }
                show_hud(msg, 1900ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::Activate);
            } else {
                invalidate_canvas();
            }
        } else if (mode == SmartFillPinHitKind::ClosedDam || mode == SmartFillPinHitKind::OpenedPinch) {
            std::sort(selected.begin(), selected.end(), std::greater<size_t>());
            size_t removed = 0u;
            for (size_t idx : selected) {
                if (idx < active_->ops.size()) {
                    active_->ops.erase(active_->ops.begin() + static_cast<ptrdiff_t>(idx));
                    ++removed;
                }
            }
            if (removed > 0u && apply_session_refill(cfg, ext)) {
                wchar_t msg[128]{};
                if (mode == SmartFillPinHitKind::ClosedDam) {
                    std::swprintf(msg, 128, L"Removed %zu dams \u2014 gaps reopened", removed);
                } else {
                    std::swprintf(msg, 128, L"Blocked %zu openings again", removed);
                }
                show_hud(msg, 1500ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOff);
            } else {
                invalidate_canvas();
            }
        } else if (mode == SmartFillPinHitKind::PinchPin) {
            size_t opened = 0u;
            for (size_t idx : selected) {
                if (idx >= active_->pinch_pins.size()) continue;
                const SmartFillPinchPin p = active_->pinch_pins[idx];
                const double ax = static_cast<double>(p.ax) + 0.5 - p.dir_x;
                const double ay = static_cast<double>(p.ay) + 0.5 - p.dir_y;
                const double bx = static_cast<double>(p.bx) + 0.5 + p.dir_x;
                const double by = static_cast<double>(p.by) + 0.5 + p.dir_y;
                SmartFillVirtualOp op{};
                op.kind  = SmartFillOpKind::Open;
                op.ax    = ax; op.ay = ay; op.bx = bx; op.by = by;
                op.pin_x = p.x + 0.5; op.pin_y = p.y + 0.5;
                op.dir_x = p.dir_x; op.dir_y = p.dir_y;
                op.cells = smart_fill_line_cells(ax, ay, bx, by, 1.35,
                                                 active_->bounds.left, active_->bounds.top,
                                                 active_->bounds.right, active_->bounds.bottom);
                active_->ops.push_back(std::move(op));
                ++opened;
            }
            if (opened > 0u && apply_session_refill(cfg, ext)) {
                wchar_t msg[128]{};
                std::swprintf(msg, 128, L"Let through %zu pinches \u2014 paint flowed past", opened);
                show_hud(msg, 1600ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOn);
            } else {
                invalidate_canvas();
            }
        } else {
            invalidate_canvas();
        }
    }

    void handle_pin_click(const SmartFillPinHit& hit, const TurboConfig& cfg, const TurboConfigExt& ext) {
        if (!active_) return;
        push_session_history();

        if (hit.kind == SmartFillPinHitKind::LeakPin && hit.index < active_->leak_pins.size()) {
            const SmartFillLeakPin pin = active_->leak_pins[hit.index];
            const size_t pidx = (pin.pocket_idx < active_->pockets.size()) ? pin.pocket_idx : 0u;
            const uint64_t prev_pk_filled = (pidx < active_->pockets.size()) ? active_->pockets[pidx].filled_pixels : active_->filled_pixels;
            const bool     was_pk_border  = (pidx < active_->pockets.size()) ? active_->pockets[pidx].border_leaked : active_->last_border_leaked;
            SmartFillVirtualOp op{};
            op.kind  = SmartFillOpKind::Dam;
            op.ax    = pin.ax; op.ay = pin.ay;
            op.bx    = pin.bx; op.by = pin.by;
            op.pin_x = pin.center_x();
            op.pin_y = pin.center_y();
            op.dir_x = pin.dir_x; op.dir_y = pin.dir_y;
            op.cells = pin.dam_cells;
            active_->ops.push_back(op);
            // Re-run; if thin line cut didn't seal a diagonal/wide/soft-wall gap, widen cleanly to disc_cells!
            if (apply_session_refill(cfg, ext)) {
                const size_t op_idx = active_->ops.size() - 1u;
                if (should_upgrade_dam_to_disc_cells(op_idx, pin, pidx, prev_pk_filled)) {
                    active_->ops[op_idx].cells         = pin.disc_cells;
                    active_->ops[op_idx].upgraded_seal = true;
                    apply_session_refill(cfg, ext);
                }
                // Guard against throat-side seed inversion: flip ONLY the owning pocket's seed into room_seed!
                const uint64_t cur_pk_filled = (pidx < active_->pockets.size()) ? active_->pockets[pidx].filled_pixels : active_->filled_pixels;
                const bool     cur_pk_border = (pidx < active_->pockets.size()) ? active_->pockets[pidx].border_leaked : active_->last_border_leaked;
                if (was_pk_border && pin.has_room_seed &&
                    (cur_pk_border || cur_pk_filled * 2ULL > prev_pk_filled)) {
                    uint64_t room_filled = 0ULL;
                    if (preview_filled_count(active_->ops, pin.room_seed_x, pin.room_seed_y, room_filled) &&
                        room_filled > 0ULL && room_filled * 2ULL < cur_pk_filled) {
                        if (pidx < active_->pockets.size()) {
                            active_->pockets[pidx].seed_x = pin.room_seed_x;
                            active_->pockets[pidx].seed_y = pin.room_seed_y;
                        }
                        if (pidx == 0u) {
                            active_->seed_x = pin.room_seed_x;
                            active_->seed_y = pin.room_seed_y;
                        }
                        apply_session_refill(cfg, ext);
                    }
                }
                wchar_t msg[128]{};
                if (active_->leak_pins.empty()) {
                    std::swprintf(msg, 128, L"Closed off \u2014 leaked paint pulled back cleanly");
                } else {
                    std::swprintf(msg, 128, L"Closed off \u2014 %zu gap%ls still open",
                                  active_->leak_pins.size(), active_->leak_pins.size() == 1u ? L"" : L"s");
                }
                show_hud(msg, 1800ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::Activate);
            }
        } else if (hit.kind == SmartFillPinHitKind::ClosedDam && hit.index < active_->ops.size()) {
            active_->ops.erase(active_->ops.begin() + static_cast<ptrdiff_t>(hit.index));
            if (apply_session_refill(cfg, ext)) {
                show_hud(L"Dam removed \u2014 gap reopened", 1400ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOff);
            }
        } else if (hit.kind == SmartFillPinHitKind::PinchPin && hit.index < active_->pinch_pins.size()) {
            const SmartFillPinchPin p = active_->pinch_pins[hit.index];
            const double ax = static_cast<double>(p.ax) + 0.5 - p.dir_x;
            const double ay = static_cast<double>(p.ay) + 0.5 - p.dir_y;
            const double bx = static_cast<double>(p.bx) + 0.5 + p.dir_x;
            const double by = static_cast<double>(p.by) + 0.5 + p.dir_y;
            SmartFillVirtualOp op{};
            op.kind  = SmartFillOpKind::Open;
            op.ax    = ax; op.ay = ay; op.bx = bx; op.by = by;
            op.pin_x = p.x + 0.5; op.pin_y = p.y + 0.5;
            op.dir_x = p.dir_x; op.dir_y = p.dir_y;
            op.cells = smart_fill_line_cells(ax, ay, bx, by, 1.35,
                                             active_->bounds.left, active_->bounds.top,
                                             active_->bounds.right, active_->bounds.bottom);
            active_->ops.push_back(std::move(op));
            if (apply_session_refill(cfg, ext)) {
                show_hud(L"Let through \u2014 paint flowed past pinch", 1600ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOn);
            }
        } else if (hit.kind == SmartFillPinHitKind::OpenedPinch && hit.index < active_->ops.size()) {
            active_->ops.erase(active_->ops.begin() + static_cast<ptrdiff_t>(hit.index));
            if (apply_session_refill(cfg, ext)) {
                show_hud(L"Blocked again \u2014 paint pulled back out of pocket", 1400ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOff);
            }
        }
        hovered_ = SmartFillPinHit{};
    }

    void resolve_manual_dam_outward_normal(
        double ax, double ay, double bx, double by,
        double& out_nx, double& out_ny
    ) const noexcept {
        const double dx  = bx - ax;
        const double dy  = by - ay;
        const double len = std::hypot(dx, dy);
        if (len < 1e-6) {
            out_nx = 0.0;
            out_ny = 1.0;
            return;
        }
        double nx = -dy / len;
        double ny =  dx / len;
        if (!active_) {
            out_nx = nx;
            out_ny = ny;
            return;
        }
        constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
        auto sample_trace_min_dist = [&](double sx, double sy) noexcept -> uint32_t {
            uint32_t best = kUn;
            const int32_t px = static_cast<int32_t>(std::floor(sx));
            const int32_t py = static_cast<int32_t>(std::floor(sy));
            for (const auto& pk : active_->pockets) {
                const auto& tr = pk.trace;
                if (tr.width <= 0 || tr.height <= 0 || tr.bfsDist.empty()) continue;
                const int32_t lx = px - (active_->bounds.left + tr.originX);
                const int32_t ly = py - (active_->bounds.top  + tr.originY);
                if (lx < 0 || ly < 0 || lx >= tr.width || ly >= tr.height) continue;
                const uint32_t d = tr.bfsDist[static_cast<size_t>(ly) * static_cast<size_t>(tr.width) + static_cast<size_t>(lx)];
                if (d < best) best = d;
            }
            return best;
        };

        uint32_t min_pos = kUn;
        uint32_t min_neg = kUn;
        static constexpr double kTs[3] = { 0.35, 0.50, 0.65 };
        static constexpr double kSs[3] = { 2.0, 4.0, 6.0 };
        for (double t : kTs) {
            const double mx = ax + dx * t;
            const double my = ay + dy * t;
            for (double s : kSs) {
                const uint32_t dp = sample_trace_min_dist(mx + nx * s, my + ny * s);
                const uint32_t dn = sample_trace_min_dist(mx - nx * s, my - ny * s);
                if (dp < min_pos) min_pos = dp;
                if (dn < min_neg) min_neg = dn;
            }
        }
        if (min_pos != min_neg) {
            // Smaller BFS distance = upstream/near (filled) side; point normal away from it into far side!
            if (min_pos < min_neg) {
                nx = -nx;
                ny = -ny;
            }
        } else {
            // Tie / trace-free fallback: point normal away from nearest pocket seed
            const double mid_x = 0.5 * (ax + bx);
            const double mid_y = 0.5 * (ay + by);
            int32_t ref_sx = active_->seed_x;
            int32_t ref_sy = active_->seed_y;
            double best_d2 = 1e30;
            for (const auto& pk : active_->pockets) {
                const double sdx = static_cast<double>(pk.seed_x) - mid_x;
                const double sdy = static_cast<double>(pk.seed_y) - mid_y;
                if (sdx * sdx + sdy * sdy < best_d2) {
                    best_d2 = sdx * sdx + sdy * sdy;
                    ref_sx  = pk.seed_x;
                    ref_sy  = pk.seed_y;
                }
            }
            if ((static_cast<double>(ref_sx) + 0.5 - mid_x) * nx +
                (static_cast<double>(ref_sy) + 0.5 - mid_y) * ny > 0.0) {
                nx = -nx;
                ny = -ny;
            }
        }
        out_nx = nx;
        out_ny = ny;
    }

    static void reorient_dam_op_for_normal(
        SmartFillVirtualOp& op, double nx, double ny, const PWRect& bounds
    ) {
        if (op.kind != SmartFillOpKind::Dam) return;
        if (!op.polyline.empty()) {
            // Free-draw dam: the side is a sign against the left normal at the pin (geometry never rewritten).
            double px = 0.0, py = 0.0, ux = 1.0, uy = 0.0;
            const double S = smart_fill_polyline_length(op.polyline.data(), op.polyline.size());
            smart_fill_polyline_at(op.polyline.data(), op.polyline.size(), 0.5 * S, px, py, ux, uy);
            const double dot = nx * (-uy) + ny * ux;
            build_polyline_dam_op(op, dot > 0.0 ? +1 : (dot < 0.0 ? -1 : -static_cast<int>(op.side_sign)), bounds);
            return;
        }
        op.dir_x = nx;
        op.dir_y = ny;
        const double depth   = op.upgraded_seal ? 4.5 : 2.6;
        const double end_ext = op.upgraded_seal ? 3.5 : 1.0;
        op.cells = smart_fill_centerline_dam_cells(
            op.ax, op.ay, op.bx, op.by, nx, ny,
            depth, end_ext, bounds.left, bounds.top, bounds.right, bounds.bottom
        );
    }

    void apply_manual_swipe(
        SmartFillOpKind kind, double ax, double ay, double bx, double by,
        const TurboConfig& cfg, const TurboConfigExt& ext
    ) {
        ensure_async_analysis_ready();
        if (!active_) return;
        const uint64_t prev_filled = active_->filled_pixels;
        SmartFillVirtualOp op{};
        op.kind  = kind;
        op.ax    = ax; op.ay = ay; op.bx = bx; op.by = by;
        op.pin_x = 0.5 * (ax + bx);
        op.pin_y = 0.5 * (ay + by);
        if (kind == SmartFillOpKind::Dam) {
            double nx = 0.0, ny = 1.0;
            resolve_manual_dam_outward_normal(ax, ay, bx, by, nx, ny);
            op.dir_x = nx;
            op.dir_y = ny;
            op.cells = smart_fill_centerline_dam_cells(
                ax, ay, bx, by, nx, ny, 2.6, 0.5,
                active_->bounds.left, active_->bounds.top,
                active_->bounds.right, active_->bounds.bottom
            );
        } else {
            const double len = std::hypot(bx - ax, by - ay);
            op.dir_x = (len > 1e-6) ? ((bx - ax) / len) : 1.0;
            op.dir_y = (len > 1e-6) ? ((by - ay) / len) : 0.0;
            op.cells = smart_fill_line_cells(ax, ay, bx, by, 1.7,
                                             active_->bounds.left, active_->bounds.top,
                                             active_->bounds.right, active_->bounds.bottom);
        }
        if (op.cells.empty()) {
            invalidate_canvas();
            return;
        }
        const size_t op_cell_cnt = op.cells.size();
        push_session_history();
        active_->ops.push_back(std::move(op));

        // Dry-run check first so a no-op drag NEVER touches CSP Undo!
        uint64_t new_filled = 0ULL;
        if (!preview_session_filled_count(active_->ops, new_filled)) {
            active_->ops.pop_back();
            active_->hist.pop_back();
            invalidate_canvas();
            return;
        }
        const bool worked = (kind == SmartFillOpKind::Dam)
            ? (prev_filled > new_filled + op_cell_cnt)
            : (new_filled > prev_filled + op_cell_cnt);
        if (!worked) {
            active_->ops.pop_back();
            active_->hist.pop_back();
            show_hud(kind == SmartFillOpKind::Dam
                         ? L"Dam sealed nothing \u2014 Shift+drag from line to line across the gap"
                         : L"No empty space behind that line \u2014 Ctrl+drag across a line to let through",
                     1800ULL);
            if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::HotReloadFail);
            invalidate_canvas();
            return;
        }

        if (apply_session_refill(cfg, ext)) {
            if (kind == SmartFillOpKind::Dam) {
                show_hud(active_->leak_pins.empty()
                             ? L"Closed off \u2014 paint pulled back to the dam"
                             : L"Closed off \u2014 additional gap(s) still open",
                         1700ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::Activate);
            } else {
                show_hud(L"Let through \u2014 paint flowed across the barrier", 1700ULL);
                if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::TempLoopOn);
            }
        }
    }

    // ---- Free-draw gap dam (Shift+drag follows the stroke) ----
    static constexpr int64_t kFreehandMinSealedPx = 16;

    struct SideReach {
        uint32_t near_reached = 0u;
        uint32_t far_reached  = 0u;
    };

    void reset_manual_drag() noexcept {
        drag_active_ = false;
        drag_cap_.reset();
    }

    bool key_down(int vk) const noexcept {
        if (test_use_mock_keys_) {
            if (vk == VK_CONTROL) return test_ctrl_;
            if (vk == VK_SHIFT)   return test_shift_;
            if (vk == VK_MENU)    return test_alt_;
            if (vk == VK_SPACE)   return test_space_;
        }
        return (GetKeyState(vk) & 0x8000) != 0;
    }

    // Client px per canvas px around (cx, cy); 1.0 on failure.
    double view_scale_at(double cx, double cy) const noexcept {
        double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
        if (!viewport_xf_.canvas_to_client(cx, cy, x0, y0) ||
            !viewport_xf_.canvas_to_client(cx + 1.0, cy, x1, y1)) return 1.0;
        const double z = std::hypot(x1 - x0, y1 - y0);
        return (std::isfinite(z) && z > 1e-6) ? z : 1.0;
    }

    // Min BFS distance at a canvas point across the current pocket traces (kUnreached when none).
    uint32_t trace_min_dist_at(double sx, double sy) const noexcept {
        uint32_t best = sf::fill::smart::SmartFillTrace::kUnreached;
        if (!active_ || !std::isfinite(sx) || !std::isfinite(sy)) return best;
        const int32_t px = static_cast<int32_t>(std::floor(sx));
        const int32_t py = static_cast<int32_t>(std::floor(sy));
        for (const auto& pk : active_->pockets) {
            const auto& tr = pk.trace;
            if (tr.width <= 0 || tr.height <= 0 || tr.bfsDist.empty()) continue;
            const int32_t lx = px - (active_->bounds.left + tr.originX);
            const int32_t ly = py - (active_->bounds.top  + tr.originY);
            if (lx < 0 || ly < 0 || lx >= tr.width || ly >= tr.height) continue;
            const size_t idx = static_cast<size_t>(ly) * static_cast<size_t>(tr.width) + static_cast<size_t>(lx);
            if (idx < tr.bfsDist.size() && tr.bfsDist[idx] < best) best = tr.bfsDist[idx];
        }
        return best;
    }

    static int polyline_sample_count(double arc_len) noexcept {
        return std::clamp<int>(static_cast<int>(std::lround(arc_len / 12.0)), 5, 33);
    }

    // Far side (+1 left of travel / -1 right) by a paired BFS vote along the whole arc.
    int resolve_manual_polyline_dam_side(const std::vector<SmartFillDamPt>& pts) const noexcept {
        const size_t n = pts.size();
        const double S = smart_fill_polyline_length(pts.data(), n);
        if (!active_ || n < 2u || !(S > 1e-6)) return +1;
        constexpr uint32_t kUn = sf::fill::smart::SmartFillTrace::kUnreached;
        const int K = polyline_sample_count(S);
        int votes = 0;
        uint32_t min_l = kUn, min_r = kUn;
        static constexpr double kSs[3] = { 2.0, 4.0, 6.0 };
        for (int j = 0; j < K; ++j) {
            const double s = S * (0.1 + 0.8 * (static_cast<double>(j) + 0.5) / static_cast<double>(K));
            double x = 0.0, y = 0.0, ux = 1.0, uy = 0.0;
            smart_fill_polyline_at(pts.data(), n, s, x, y, ux, uy);
            const double mx = -uy, my = ux;
            uint32_t L = kUn, R = kUn;
            for (double st : kSs) {
                for (int side : { +1, -1 }) {
                    const double qx = x + static_cast<double>(side) * mx * st;
                    const double qy = y + static_cast<double>(side) * my * st;
                    const SmartFillPolySide sd = smart_fill_polyline_side(pts.data(), n, qx, qy);
                    if (sd.sign != side || sd.dist < 0.6 * st) continue;   // landed beyond another arm
                    const uint32_t d = trace_min_dist_at(qx, qy);
                    if (side > 0) L = std::min(L, d); else R = std::min(R, d);
                }
            }
            min_l = std::min(min_l, L);
            min_r = std::min(min_r, R);
            if (L < R) --votes;        // left is upstream (near) -> far = right
            else if (R < L) ++votes;   // right is upstream -> far = left
        }
        if (votes > 0) return +1;
        if (votes < 0) return -1;
        if (min_l < min_r) return -1;
        if (min_r < min_l) return +1;
        // Tie / trace-free fallback: the nearest pocket seed to the pin is on the near side.
        double px = 0.0, py = 0.0, ux = 1.0, uy = 0.0;
        smart_fill_polyline_at(pts.data(), n, 0.5 * S, px, py, ux, uy);
        int32_t ref_sx = active_->seed_x;
        int32_t ref_sy = active_->seed_y;
        double best_d2 = 1e300;
        for (const auto& pk : active_->pockets) {
            const double dx = static_cast<double>(pk.seed_x) - px;
            const double dy = static_cast<double>(pk.seed_y) - py;
            if (dx * dx + dy * dy < best_d2) {
                best_d2 = dx * dx + dy * dy;
                ref_sx = pk.seed_x;
                ref_sy = pk.seed_y;
            }
        }
        const SmartFillPolySide sd = smart_fill_polyline_side(pts.data(), n,
            static_cast<double>(ref_sx) + 0.5, static_cast<double>(ref_sy) + 0.5);
        return (sd.sign > 0) ? -1 : +1;
    }

    // Sets side_sign, ends, pin (half arc length), dir (outward normal at the pin) and cells from op.polyline.
    static void build_polyline_dam_op(SmartFillVirtualOp& op, int side_sign, const PWRect& bounds,
                                      SmartFillPolyDamStats* stats = nullptr, uint64_t* raster_us = nullptr) {
        if (op.polyline.size() < 2u) {
            op.cells.clear();
            return;
        }
        const int sg = (side_sign < 0) ? -1 : +1;
        op.side_sign = static_cast<int8_t>(sg);
        op.ax = op.polyline.front().x; op.ay = op.polyline.front().y;
        op.bx = op.polyline.back().x;  op.by = op.polyline.back().y;
        const double S = smart_fill_polyline_length(op.polyline.data(), op.polyline.size());
        double px = 0.0, py = 0.0, ux = 1.0, uy = 0.0;
        smart_fill_polyline_at(op.polyline.data(), op.polyline.size(), 0.5 * S, px, py, ux, uy);
        op.pin_x = px;
        op.pin_y = py;
        op.dir_x = static_cast<double>(sg) * -uy;
        op.dir_y = static_cast<double>(sg) *  ux;
        const double depth   = op.upgraded_seal ? 4.5 : 2.6;
        const double end_ext = op.upgraded_seal ? 3.5 : 1.0;
        LARGE_INTEGER qf{}, q0{}, q1{};
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        op.cells = smart_fill_centerline_polyline_dam_cells(
            op.polyline.data(), op.polyline.size(), sg, depth, end_ext,
            bounds.left, bounds.top, bounds.right, bounds.bottom, stats);
        QueryPerformanceCounter(&q1);
        if (raster_us && qf.QuadPart > 0) {
            *raster_us = static_cast<uint64_t>((q1.QuadPart - q0.QuadPart) * 1000000LL / qf.QuadPart);
        }
    }

    // Dry-run self-check on the preview traces: K arc samples, near probes at 2.5 / 4.0 px on the
    // -side_sign side, far probes at depth + 1.5 / depth + 3.5 on the +side_sign side. A sample counts once
    // per side when any valid probe is reached.
    SideReach polyline_side_reach(const SmartFillVirtualOp& op,
                                  const std::vector<const sf::fill::smart::SmartFillTrace*>& traces) const noexcept {
        SideReach rc{};
        if (!active_ || op.polyline.size() < 2u || op.side_sign == 0) return rc;
        const SmartFillDamPt* P = op.polyline.data();
        const size_t n = op.polyline.size();
        const double S = smart_fill_polyline_length(P, n);
        if (!(S > 1e-6)) return rc;
        const int K = polyline_sample_count(S);
        const double depth = op.upgraded_seal ? 4.5 : 2.6;
        const double near_s[2] = { 2.5, 4.0 };
        const double far_s[2]  = { depth + 1.5, depth + 3.5 };
        const int far_lr = (op.side_sign > 0) ? +1 : -1;
        auto reached = [&](double qx, double qy) noexcept {
            const int32_t ix = static_cast<int32_t>(std::floor(qx));
            const int32_t iy = static_cast<int32_t>(std::floor(qy));
            for (const auto* tr : traces) {
                if (tr && is_point_reached_in_trace(*tr, active_->bounds.left, active_->bounds.top, ix, iy)) return true;
            }
            return false;
        };
        for (int j = 0; j < K; ++j) {
            const double s = S * (0.1 + 0.8 * (static_cast<double>(j) + 0.5) / static_cast<double>(K));
            double x = 0.0, y = 0.0, ux = 1.0, uy = 0.0;
            smart_fill_polyline_at(P, n, s, x, y, ux, uy);
            const double mx = -uy, my = ux;
            auto probe_side = [&](int lr, const double* steps) noexcept {
                for (int k = 0; k < 2; ++k) {
                    const double st = steps[k];
                    const double qx = x + static_cast<double>(lr) * mx * st;
                    const double qy = y + static_cast<double>(lr) * my * st;
                    const SmartFillPolySide sd = smart_fill_polyline_side(P, n, qx, qy);
                    if (sd.sign != lr || sd.dist < 0.6 * st) continue;
                    if (reached(qx, qy)) return true;
                }
                return false;
            };
            if (probe_side(-far_lr, near_s)) ++rc.near_reached;
            if (probe_side(+far_lr, far_s))  ++rc.far_reached;
        }
        return rc;
    }

    // Filled pixels in the current pocket traces (same counting rule as preview_session_filled_count).
    uint64_t count_session_reached() const noexcept {
        if (!active_) return 0ULL;
        uint64_t total = 0ULL;
        std::vector<const sf::fill::smart::SmartFillTrace*> done;
        for (const auto& pk : active_->pockets) {
            bool already = false;
            for (const auto* prev : done) {
                if (is_point_reached_in_trace(*prev, active_->bounds.left, active_->bounds.top, pk.seed_x, pk.seed_y)) {
                    already = true;
                    break;
                }
            }
            if (already || pk.trace.bfsDist.empty()) continue;
            for (uint32_t d : pk.trace.bfsDist) {
                if (d != sf::fill::smart::SmartFillTrace::kUnreached) ++total;
            }
            done.push_back(&pk.trace);
        }
        return total;
    }

    // Dam cells that are filled in any current pocket trace (exact footprint on previously filled pixels).
    uint64_t count_op_cells_reached(const SmartFillVirtualOp& op) const noexcept {
        if (!active_) return 0ULL;
        uint64_t n = 0ULL;
        for (const auto& c : op.cells) {
            for (const auto& pk : active_->pockets) {
                if (is_point_reached_in_trace(pk.trace, active_->bounds.left, active_->bounds.top, c.x, c.y)) {
                    ++n;
                    break;
                }
            }
        }
        return n;
    }

    // Builds, orients and dry-runs a free-draw dam. True = accepted and pushed (session history pushed too);
    // false = nothing changed (CSP Undo is never touched by a rejected or wrongly oriented stroke).
    bool prepare_manual_dam_polyline(std::vector<SmartFillDamPt> pts, uint32_t raw_pts, const TurboConfigExt& ext) {
        ensure_async_analysis_ready();
        SmartFillFreehandCommit tel{};
        tel.raw_pts = raw_pts;
        tel.pts     = static_cast<uint32_t>(pts.size());
        tel.arc_len = smart_fill_polyline_length(pts.data(), pts.size());
        if (!active_ || pts.size() < 3u) {
            last_freehand_ = tel;
            invalidate_canvas();
            return false;
        }
        SmartFillVirtualOp op{};
        op.kind     = SmartFillOpKind::Dam;
        op.polyline = std::move(pts);
        const int sigma = resolve_manual_polyline_dam_side(op.polyline);
        SmartFillPolyDamStats rs{};
        uint64_t rus = 0ULL;
        build_polyline_dam_op(op, sigma, active_->bounds, &rs, &rus);
        tel.sigma = sigma;
        if (op.cells.empty()) {
            last_freehand_ = tel;
            invalidate_canvas();
            return false;
        }
        const uint64_t prev = count_session_reached();
        push_session_history();
        active_->ops.push_back(std::move(op));
        auto rollback = [&]() {
            active_->ops.pop_back();
            if (!active_->hist.empty()) active_->hist.pop_back();
            invalidate_canvas();
        };

        std::vector<sf::fill::smart::SmartFillTrace> traces;
        uint64_t new_filled = 0ULL;
        if (!preview_session_filled_count(active_->ops, new_filled, &traces)) {
            rollback();
            last_freehand_ = tel;
            return false;
        }
        {
            std::vector<const sf::fill::smart::SmartFillTrace*> trs;
            trs.reserve(traces.size());
            for (const auto& t : traces) trs.push_back(&t);
            const SideReach rc = polyline_side_reach(active_->ops.back(), trs);
            if (rc.far_reached > rc.near_reached) {
                // The vote was wrong: flip before anything touches CSP Undo.
                build_polyline_dam_op(active_->ops.back(), -sigma, active_->bounds, &rs, &rus);
                tel.flipped = true;
                tel.sigma   = -sigma;
                traces.clear();
                if (!preview_session_filled_count(active_->ops, new_filled, &traces)) {
                    rollback();
                    last_freehand_ = tel;
                    return false;
                }
            }
        }
        const uint64_t lost   = count_op_cells_reached(active_->ops.back());
        const int64_t  sealed = static_cast<int64_t>(prev) - static_cast<int64_t>(new_filled) - static_cast<int64_t>(lost);
        tel.cells       = rs.cells;
        tel.seal_added  = rs.seal_added;
        tel.flank_added = rs.flank_added;
        tel.raster_us   = rus;
        tel.prev        = prev;
        tel.new_filled  = new_filled;
        tel.lost        = lost;
        tel.sealed      = sealed;
        if (sealed < std::max<int64_t>(kFreehandMinSealedPx, static_cast<int64_t>(lost / 8ULL))) {
            rollback();
            last_freehand_ = tel;
            show_hud(L"Dam sealed nothing \u2014 Shift+drag from line to line across the gap", 1800ULL);
            if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::HotReloadFail);
            return false;
        }
        tel.accepted   = true;
        last_freehand_ = tel;
        freehand_commits_.fetch_add(1ULL, std::memory_order_relaxed);
        return true;
    }

    void apply_manual_dam_polyline(std::vector<SmartFillDamPt> pts, uint32_t raw_pts,
                                   const TurboConfig& cfg, const TurboConfigExt& ext) {
        if (!prepare_manual_dam_polyline(std::move(pts), raw_pts, ext)) return;
        if (apply_session_refill(cfg, ext)) {
            show_hud(active_ && active_->leak_pins.empty()
                         ? L"Closed off \u2014 paint pulled back to the dam"
                         : L"Closed off \u2014 additional gap(s) still open",
                     1700ULL);
            if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::Activate);
        }
    }

    void try_far_side_flip(int32_t click_x, int32_t click_y, const TurboConfig& cfg, const TurboConfigExt& ext) {
        ensure_async_analysis_ready();
        if (!active_) return;
        bool has_dam = false;
        for (const auto& op : active_->ops) {
            if (op.kind == SmartFillOpKind::Dam) { has_dam = true; break; }
        }
        if (!has_dam) {
            invalidate_canvas();
            return;
        }
        if (click_x < active_->bounds.left || click_x >= active_->bounds.right ||
            click_y < active_->bounds.top  || click_y >= active_->bounds.bottom) {
            invalidate_canvas();
            return;
        }
        // Only flip if the clicked pixel is currently UNFILLED across all pockets (on the far side of a dam)
        for (const auto& pk : active_->pockets) {
            if (is_point_reached_in_trace(pk.trace, active_->bounds.left, active_->bounds.top, click_x, click_y)) {
                invalidate_canvas();
                return;
            }
        }
        // Pick the pocket closest to the nearest dam so multi-pocket drag sessions keep other pockets intact
        size_t flip_idx = 0u;
        if (active_->pockets.size() > 1u) {
            double best_dam_d2 = 1e30;
            double dam_x = static_cast<double>(click_x);
            double dam_y = static_cast<double>(click_y);
            for (const auto& op : active_->ops) {
                if (op.kind != SmartFillOpKind::Dam) continue;
                const double dx = op.pin_x - static_cast<double>(click_x);
                const double dy = op.pin_y - static_cast<double>(click_y);
                if (dx * dx + dy * dy < best_dam_d2) {
                    best_dam_d2 = dx * dx + dy * dy;
                    dam_x = op.pin_x;
                    dam_y = op.pin_y;
                }
            }
            double best_pk_d2 = 1e30;
            for (size_t i = 0; i < active_->pockets.size(); ++i) {
                const double dx = static_cast<double>(active_->pockets[i].seed_x) - dam_x;
                const double dy = static_cast<double>(active_->pockets[i].seed_y) - dam_y;
                if (dx * dx + dy * dy < best_pk_d2) {
                    best_pk_d2 = dx * dx + dy * dy;
                    flip_idx = i;
                }
            }
        }
        push_session_history();
        if (flip_idx < active_->pockets.size()) {
            active_->pockets[flip_idx].seed_x = click_x;
            active_->pockets[flip_idx].seed_y = click_y;
        }
        if (flip_idx == 0u) {
            active_->seed_x = click_x;
            active_->seed_y = click_y;
        }
        // Flip one-sided dam normal(s) facing the newly clicked side so Far-Side Flip
        // ALSO stops paint along the exact center of the dam line!
        for (auto& op : active_->ops) {
            if (op.kind != SmartFillOpKind::Dam) continue;
            if (!op.polyline.empty()) {
                // Nearest-feature side of the click (a single normal is wrong inside a U or C).
                const SmartFillPolySide sd = smart_fill_polyline_side(op.polyline.data(), op.polyline.size(),
                    static_cast<double>(click_x) + 0.5, static_cast<double>(click_y) + 0.5);
                if (sd.sign * static_cast<int>(op.side_sign) > 0) {
                    reorient_dam_op_for_normal(op, -op.dir_x, -op.dir_y, active_->bounds);
                }
                continue;
            }
            const double side = (static_cast<double>(click_x) + 0.5 - op.pin_x) * op.dir_x +
                                (static_cast<double>(click_y) + 0.5 - op.pin_y) * op.dir_y;
            if (side > 0.0) {
                reorient_dam_op_for_normal(op, -op.dir_x, -op.dir_y, active_->bounds);
            }
        }
        if (apply_session_refill(cfg, ext)) {
            // Post-check for U-shape / curved chambers where geometric dot product disagreed with BFS flow:
            // if the +dir (blocked) side actually got filled while -dir is empty, flip that dam and re-apply once!
            bool reoriented_any = false;
            if (flip_idx < active_->pockets.size()) {
                const auto& tr = active_->pockets[flip_idx].trace;
                for (auto& op : active_->ops) {
                    if (op.kind != SmartFillOpKind::Dam) continue;
                    if (!op.polyline.empty()) {
                        const std::vector<const sf::fill::smart::SmartFillTrace*> one{ &tr };
                        const SideReach rc = polyline_side_reach(op, one);
                        if (rc.far_reached > rc.near_reached) {
                            reorient_dam_op_for_normal(op, -op.dir_x, -op.dir_y, active_->bounds);
                            reoriented_any = true;
                        }
                        continue;
                    }
                    bool pos_reached = false;
                    bool neg_reached = false;
                    for (double s : { 3.5, 5.5 }) {
                        if (is_point_reached_in_trace(tr, active_->bounds.left, active_->bounds.top,
                                static_cast<int32_t>(std::floor(op.pin_x + op.dir_x * s)),
                                static_cast<int32_t>(std::floor(op.pin_y + op.dir_y * s)))) {
                            pos_reached = true;
                        }
                        if (is_point_reached_in_trace(tr, active_->bounds.left, active_->bounds.top,
                                static_cast<int32_t>(std::floor(op.pin_x - op.dir_x * s)),
                                static_cast<int32_t>(std::floor(op.pin_y - op.dir_y * s)))) {
                            neg_reached = true;
                        }
                    }
                    if (pos_reached && !neg_reached) {
                        reorient_dam_op_for_normal(op, -op.dir_x, -op.dir_y, active_->bounds);
                        reoriented_any = true;
                    }
                }
            }
            if (reoriented_any) {
                apply_session_refill(cfg, ext);
            }
            show_hud(L"Moved fill to this side \u2014 dam stays in place", 1600ULL);
            if (ext.tool_sounds_enabled) play_turbo_sound_async(TurboSoundId::Refresh);
        }
    }

    bool should_upgrade_dam_to_disc_cells(
        size_t op_idx,
        const SmartFillLeakPin& pin,
        size_t pidx,
        uint64_t prev_pk_filled
    ) const {
        if (!active_ || op_idx >= active_->ops.size() || pin.disc_cells.empty()) return false;
        const double near_tol = std::max(6.0, 0.5 * static_cast<double>(pin.width_px) + 3.0);
        for (const auto& q : active_->leak_pins) {
            if (std::hypot(q.center_x() - pin.center_x(), q.center_y() - pin.center_y()) <= near_tol) {
                return true;
            }
        }
        // Even when near_dam (radius 7) suppresses emitting a replacement pin at a 1-2 px wall-tip
        // pinhole, check offline whether widening to disc_cells seals a real chamber/leak!
        if (pidx >= active_->pockets.size()) return false;
        const auto& pk = active_->pockets[pidx];
        const uint64_t op_cells = static_cast<uint64_t>(active_->ops[op_idx].cells.size());
        if (pk.filled_pixels + op_cells + 64ULL < prev_pk_filled) {
            return false; // Thin dam already cut off a real chamber/leak
        }
        std::vector<SmartFillVirtualOp> trial_ops = active_->ops;
        trial_ops[op_idx].cells = pin.disc_cells;
        uint64_t disc_filled = 0ULL;
        if (!preview_filled_count(trial_ops, pk.seed_x, pk.seed_y, disc_filled)) {
            return false;
        }
        const uint64_t disc_cells = static_cast<uint64_t>(pin.disc_cells.size());
        return (disc_filled + disc_cells + 128ULL) < pk.filled_pixels;
    }

    bool preview_filled_count(
        const std::vector<SmartFillVirtualOp>& ops,
        int32_t seed_x,
        int32_t seed_y,
        uint64_t& out_count
    ) const {
        if (!active_ || !active_->snapshot) return false;
        active_->snapshot->overrides().rebuild_from_ops(ops, active_->bounds.left, active_->bounds.top);
        CspTileSink sink(active_->out_mode);
        sf::fill::smart::SmartFillTrace tr{};
        sf::fill::smart::SmartFillOptions opts = active_->opts;
        opts.knownInks = std::span<const sf::fill::smart::Rgb8>(active_->known_inks_buf, active_->known_inks_cnt);
        const auto res = sf::fill::smart::runSmartFillTiled(
            *active_->snapshot, sink,
            seed_x - active_->bounds.left, seed_y - active_->bounds.top,
            opts, nullptr, &tr, nullptr
        );
        if (!res.ok()) return false;
        uint64_t cnt = 0ULL;
        for (uint32_t d : tr.bfsDist) {
            if (d != sf::fill::smart::SmartFillTrace::kUnreached) ++cnt;
        }
        out_count = cnt;
        return true;
    }

    bool preview_session_filled_count(
        const std::vector<SmartFillVirtualOp>& ops,
        uint64_t& out_count,
        std::vector<sf::fill::smart::SmartFillTrace>* out_traces = nullptr
    ) const {
        if (!active_ || !active_->snapshot || active_->pockets.empty()) return false;
        active_->snapshot->overrides().rebuild_from_ops(ops, active_->bounds.left, active_->bounds.top);
        sf::fill::smart::SmartFillOptions opts = active_->opts;
        opts.knownInks = std::span<const sf::fill::smart::Rgb8>(active_->known_inks_buf, active_->known_inks_cnt);
        std::vector<sf::fill::smart::SmartFillTrace> done_traces;
        done_traces.reserve(active_->pockets.size());
        uint64_t total = 0ULL;
        for (const auto& pk : active_->pockets) {
            bool already = false;
            for (const auto& prev_tr : done_traces) {
                if (is_point_reached_in_trace(prev_tr, active_->bounds.left, active_->bounds.top, pk.seed_x, pk.seed_y)) {
                    already = true;
                    break;
                }
            }
            if (already) continue;
            CspTileSink sink(active_->out_mode);
            sf::fill::smart::SmartFillTrace tr{};
            const auto res = sf::fill::smart::runSmartFillTiled(
                *active_->snapshot, sink,
                pk.seed_x - active_->bounds.left, pk.seed_y - active_->bounds.top,
                opts, nullptr, &tr, nullptr
            );
            if (!res.ok()) return false;
            for (uint32_t d : tr.bfsDist) {
                if (d != sf::fill::smart::SmartFillTrace::kUnreached) ++total;
            }
            done_traces.push_back(std::move(tr));
        }
        out_count = total;
        if (out_traces) *out_traces = std::move(done_traces);
        return true;
    }

    bool run_multi_pocket_refill_on_snapshot(
        bool allow_sugg,
        CspTileSink& out_merged_sink,
        std::vector<SmartFillDragPocket>& out_pockets,
        SmartFillAnalysisResult& out_analysis
    ) {
        if (!active_ || !active_->snapshot || active_->pockets.empty()) return false;
        active_->snapshot->overrides().rebuild_from_ops(active_->ops, active_->bounds.left, active_->bounds.top);
        sf::fill::smart::SmartFillOptions opts = active_->opts;
        opts.knownInks = std::span<const sf::fill::smart::Rgb8>(active_->known_inks_buf, active_->known_inks_cnt);

        out_pockets.clear();
        out_pockets.reserve(active_->pockets.size());
        std::vector<SmartFillAnalysisResult> parts(active_->pockets.size());

        for (size_t i = 0; i < active_->pockets.size(); ++i) {
            const auto& src_pk = active_->pockets[i];
            SmartFillDragPocket npk{};
            npk.seed_x = src_pk.seed_x;
            npk.seed_y = src_pk.seed_y;

            bool covered_by_earlier = false;
            for (size_t j = 0; j < out_pockets.size(); ++j) {
                if (is_point_reached_in_trace(out_pockets[j].trace, active_->bounds.left, active_->bounds.top,
                                              src_pk.seed_x, src_pk.seed_y)) {
                    covered_by_earlier = true;
                    break;
                }
            }
            if (covered_by_earlier) {
                out_pockets.push_back(std::move(npk));
                continue;
            }

            CspTileSink p_sink(active_->out_mode, active_->binarize_aa);
            sf::fill::smart::SmartFillTrace tr{};
            tr.deferBfs = true;
            const auto res = sf::fill::smart::runSmartFillTiled(
                *active_->snapshot, p_sink,
                src_pk.seed_x - active_->bounds.left, src_pk.seed_y - active_->bounds.top,
                opts, nullptr, &tr, nullptr
            );
            if (!res.ok()) return false;
            out_merged_sink.merge_from(p_sink);

            const std::vector<int8_t> lab0_snap = tr.deferredLab0;
            if (tr.hasDeferred) sf::fill::smart::finishDeferredTrace(tr);
            if (allow_sugg) {
                parts[i] = analyze_smart_fill_bottlenecks(
                    tr, active_->bounds.left, active_->bounds.top, active_->ops, true, 0, 64,
                    active_->opts.gap, src_pk.seed_x, src_pk.seed_y,
                    lab0_snap.empty() ? nullptr : lab0_snap.data(), lab0_snap.size(),
                    active_->max_gap_px
                );
            } else {
                compute_trace_fill_summary(tr, parts[i].filled_pixels, parts[i].border_leaked);
            }
            npk.trace         = std::move(tr);
            npk.filled_pixels = parts[i].filled_pixels;
            npk.border_leaked = parts[i].border_leaked;
            out_pockets.push_back(std::move(npk));
        }

        out_analysis = merge_smart_fill_analysis_results(parts);
        return true;
    }

    bool apply_session_refill(const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::SmartFill)) return false;
        ScopedBusyOp fill_busy(BusyOpBit::FloodFill);
        bool ok = false;
        (void)crash_shield_call(ShieldEngine::SmartFill, "smart_fill_refill", [&]() {
            ok = apply_session_refill_impl(cfg, ext);
        });
        return ok;
    }

    bool apply_session_refill_impl(const TurboConfig& /*cfg*/, const TurboConfigExt& ext) {
        ++refill_attempts_;
        if (!active_ || !active_->snapshot || active_->pockets.empty() || !retro_ready()) return false;
        if (!undo_cursor_matches_session()) {
            commit_and_clear_session(true);
            return false;
        }
        const bool allow_sugg = (ext.smart_fill_gap_suggestions != 0u);
        gap_suggestions_enabled_.store(allow_sugg, std::memory_order_release);

        // 1. Re-run Smart Fill v6 across all pockets on cached snapshot + virtual dams/openings
        CspTileSink merged_sink(active_->out_mode, active_->binarize_aa);
        std::vector<SmartFillDragPocket> next_pockets;
        SmartFillAnalysisResult analysis{};
        if (!run_multi_pocket_refill_on_snapshot(allow_sugg, merged_sink, next_pockets, analysis)) {
            return false;
        }

        // 2. Build fresh native CSP 8-bit alpha PWOffscreen from merged multi-pocket sink
        BoostSharedPtr new_mask{ nullptr, nullptr };
        PWRect new_dirty{ 0, 0, 0, 0 };
        if (!build_csp_alpha_offscreen(
                merged_sink, active_->bounds, active_->canvas_w, active_->canvas_h,
                active_->sel_off_sp.ptr, active_->sel_ox, active_->sel_oy,
                &new_mask, &new_dirty)) {
            return false;
        }
        if (new_dirty.right <= new_dirty.left || new_dirty.bottom <= new_dirty.top) {
            sp_release(new_mask);
            return false;
        }

        // 3. Atomic native Undo(1) + CommitFill(phase=3) with RedoRecovery capture suppressed!
        const uint64_t prev_filled = active_->filled_pixels;
        LARGE_INTEGER rt0{}, rt1{}, rfreq{};
        QueryPerformanceCounter(&rt0);
        const bool committed = apply_atomic_csp_swap_seh(new_mask, new_dirty);
        QueryPerformanceCounter(&rt1);
        QueryPerformanceFrequency(&rfreq);
        sp_release(new_mask);
        if (const char* bp = paths::smart_fill_bench_u8(); bp && bp[0]) {
            FILE* f = nullptr;
            if (fopen_s(&f, bp, "a") == 0 && f) {
                const double swap_ms = (rfreq.QuadPart > 0)
                    ? static_cast<double>(rt1.QuadPart - rt0.QuadPart) * 1000.0 / static_cast<double>(rfreq.QuadPart)
                    : 0.0;
                std::fprintf(f, "t=%llu [SMART-REFILL] pockets=%zu ops=%zu filled=%llu->%llu dirty=%dx%d pins=%zu ok=%d swap_ms=%.2f",
                    static_cast<unsigned long long>(GetTickCount64()),
                    next_pockets.size(),
                    active_->ops.size(),
                    static_cast<unsigned long long>(prev_filled),
                    static_cast<unsigned long long>(analysis.filled_pixels),
                    new_dirty.right - new_dirty.left,
                    new_dirty.bottom - new_dirty.top,
                    analysis.leak_pins.size(),
                    committed ? 1 : 0,
                    swap_ms);
                if (!active_->ops.empty()) {
                    const auto& lop = active_->ops.back();
                    std::fprintf(f, " op=(%.0f,%.0f):%zu", lop.pin_x, lop.pin_y, lop.cells.size());
                }
                std::fprintf(f, " pks=[");
                for (size_t i = 0; i < next_pockets.size() && i < 6u; ++i) {
                    std::fprintf(f, "%s%llu:%d@(%d,%d)", i ? "," : "",
                                 static_cast<unsigned long long>(next_pockets[i].filled_pixels),
                                 next_pockets[i].border_leaked ? 1 : 0,
                                 next_pockets[i].seed_x, next_pockets[i].seed_y);
                }
                std::fprintf(f, "] w=[");
                for (size_t i = 0; i < analysis.leak_pins.size() && i < 6u; ++i) {
                    std::fprintf(f, "%s%d@(%d,%d)#%u", i ? "," : "",
                                 analysis.leak_pins[i].width_px,
                                 analysis.leak_pins[i].x, analysis.leak_pins[i].y,
                                 static_cast<unsigned>(analysis.leak_pins[i].pocket_idx));
                }
                std::fprintf(f, "]\n");
                std::fclose(f);
            }
        }
        if (!committed) return false;

        active_->pockets               = std::move(next_pockets);
        if (allow_sugg) {
            active_->leak_pins  = std::move(analysis.leak_pins);
            active_->pinch_pins = std::move(analysis.pinch_pins);
            if (!active_->leak_pins.empty()) {
                active_->anim_start_ms = GetTickCount64();
            }
        } else {
            active_->leak_pins.clear();
            active_->pinch_pins.clear();
        }
        active_->filled_pixels         = analysis.filled_pixels;
        active_->last_border_leaked    = analysis.border_leaked;
        active_->committed_undo_cursor = read_undo_cursor_seh(active_->canvas_model.ptr);
        invalidate_canvas();
        return true;
    }

    bool apply_atomic_csp_swap_seh(const BoostSharedPtr& new_mask, const PWRect& new_dirty) noexcept {
        if (!active_ || !active_->canvas_model.ptr || !host_cbs_.orig_commit_fill) {
            return false;
        }
        bool ok = false;
        int32_t* color_slot_ptr = (active_->quick_unfill_slot != kSmartFillColorSlotNone)
            ? resolve_drawing_color_slot_ptr_seh() : nullptr;
        bool     color_overridden = false;
        int32_t  prev_color_slot  = kSmartFillColorSlotMain;
        if (host_cbs_.suppress_redo_capture_fn) host_cbs_.suppress_redo_capture_fn(true);
        in_retro_recommit_ = true;
        __try {
            // Undo exactly 1 step (our live fill) -> restores exact pre-fill layer pixels bit-for-bit!
            fn_undo_count_(active_->canvas_model.ptr, 1);

            // Disassembly of PWFillTool::CommitFill (0x14319A820..0x14319AC99) verified that
            // CommitFill ONLY uses [rcx + 0x90..0x9F] as a 16-byte PWRect accumulator.
            // Passing a zeroed stack-local buffer eliminates any raw fill_tool lifetime risk!
            alignas(16) uint8_t local_ft[0x100]{};

            // Allocate a fresh native undo command container (0x141C06F50(out_sp, 0))
            BoostSharedPtr undo_cmd{ nullptr, nullptr };
            fn_undo_cmd_create_(&undo_cmd, 0);

            CspFillCommitParams params{};
            params.tool_variant   = active_->tool_variant;
            params.canvas_view    = active_->canvas_view;
            params.canvas_model   = active_->canvas_model;
            params.mask_offscreen = new_mask;
            params.dirty_rect     = new_dirty;
            params.seed_pt[0]     = static_cast<double>(active_->seed_x);
            params.seed_pt[1]     = static_cast<double>(active_->seed_y);
            params.commit_phase   = 3;
            params.undo_cmd_sp    = undo_cmd;

            sp_addref(params.tool_variant);
            sp_addref(params.canvas_view);
            sp_addref(params.canvas_model);
            sp_addref(params.mask_offscreen);
            sp_addref(params.undo_cmd_sp);

            // CommitFill paints new_mask onto the active layer AND pushes 1 clean Undo step!
            const bool use_behind_replay = active_->use_behind &&
                                           (active_->quick_unfill_slot != kSmartFillColorSlotTransparent);
            commit_use_behind_tid_.store(use_behind_replay ? GetCurrentThreadId() : 0u, std::memory_order_release);
            if (color_slot_ptr &&
                (active_->quick_unfill_slot == kSmartFillColorSlotTransparent ||
                 active_->quick_unfill_slot == kSmartFillColorSlotSecondary)) {
                const int32_t cur = *color_slot_ptr;
                if (cur >= kSmartFillColorSlotTransparent && cur <= kSmartFillColorSlotSecondary) {
                    prev_color_slot  = cur;
                    *color_slot_ptr  = active_->quick_unfill_slot;
                    color_overridden = true;
                }
            }
            host_cbs_.orig_commit_fill(local_ft, &params);
            if (color_overridden && color_slot_ptr) {
                *color_slot_ptr  = prev_color_slot;
                color_overridden = false;
            }
            commit_use_behind_tid_.store(0u, std::memory_order_release);

            sp_release(params.tool_variant);
            sp_release(params.canvas_view);
            sp_release(params.canvas_model);
            sp_release(params.mask_offscreen);
            sp_release(params.undo_cmd_sp);
            sp_release(undo_cmd);
            ok = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        if (color_overridden && color_slot_ptr) {
            restore_color_slot_seh(color_slot_ptr, prev_color_slot);
        }
        commit_use_behind_tid_.store(0u, std::memory_order_release);
        in_retro_recommit_ = false;
        if (host_cbs_.suppress_redo_capture_fn) host_cbs_.suppress_redo_capture_fn(false);
        return ok;
    }

    bool try_execute_impl(
        void*                 self,
        BoostSharedPtr*       out_sp,
        uint64_t              seed_packed,
        PWRect*               out_dirty_rect,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        TurboStats&           stats,
        bool                  track
    ) {
        auto* ff = reinterpret_cast<uint8_t*>(self);
        const uint32_t flags       = *reinterpret_cast<const uint32_t*>(ff + 0x98);
        const uint32_t target_mode = *reinterpret_cast<const uint32_t*>(ff + 0x9C);
        const int32_t  is_mono_bin = *reinterpret_cast<const int32_t*>(ff + 0x108);
        const int32_t  bpc         = *reinterpret_cast<const int32_t*>(ff + 0x150);
        const int32_t  canvas_w    = *reinterpret_cast<const int32_t*>(ff + 0x148);
        const int32_t  canvas_h    = *reinterpret_cast<const int32_t*>(ff + 0x14C);
        const PWRect   bounds      = *reinterpret_cast<const PWRect*>(ff + 0x138);
        void*          vec_off     = *reinterpret_cast<void**>(ff + 0xE8);

        // Only handle standard 8-bit contiguous Paint Bucket fills; cleanly delegate unsupported
        // native CSP modes (non-contiguous 0x2, Enclose&Fill target_mode!=0, stop-color list 0x40000,
        // vector path 0x10/0x100000, monochrome binary ref) directly to stock PWFloodFill::Execute!
        if ((flags & 0x2u) != 0u || target_mode != 0u || is_mono_bin != 0 ||
            bpc != 1 || canvas_w <= 0 || canvas_h <= 0) {
            return false;
        }
        if ((flags & 0x40000u) != 0u) return false;
        if (vec_off != nullptr || (flags & 0x100000u) != 0u) return false;
        if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return false;

        void* ref_off = *reinterpret_cast<void**>(ff + 0xC0);
        if (!ref_off) return false;
        const int32_t ref_ox = *reinterpret_cast<const int32_t*>(ff + 0xD0);
        const int32_t ref_oy = *reinterpret_cast<const int32_t*>(ff + 0xD4);
        const bool is_multi  = (*reinterpret_cast<void**>(ff + 0xD8) != nullptr);
        void*    single_layer      = *reinterpret_cast<void**>(ff + 0xF8);
        uint8_t* single_layer_ctrl = *reinterpret_cast<uint8_t**>(ff + 0x100);

        const BoostSharedPtr sel_sp_raw{
            *reinterpret_cast<void**>(ff + 0x110),
            *reinterpret_cast<uint8_t**>(ff + 0x118)
        };
        void* sel_off = sel_sp_raw.ptr;
        const int32_t sel_ox = *reinterpret_cast<const int32_t*>(ff + 0x120);
        const int32_t sel_oy = *reinterpret_cast<const int32_t*>(ff + 0x124);

        const int32_t seed_x = static_cast<int32_t>(seed_packed & 0xFFFFFFFFu);
        const int32_t seed_y = static_cast<int32_t>(seed_packed >> 32);

        if (seed_x < bounds.left || seed_x >= bounds.right || seed_y < bounds.top || seed_y >= bounds.bottom) {
            out_sp->ptr  = nullptr;
            out_sp->ctrl = nullptr;
            *out_dirty_rect = PWRect{0, 0, 0, 0};
            *reinterpret_cast<int32_t*>(ff + 0x1F4) = 0;
            return true;
        }

        auto* seed_latched_ptr = reinterpret_cast<int32_t*>(ff + 0x180);
        const bool is_drag_cont = (*seed_latched_ptr != 0);
        // If a brand-new PWFloodFill stroke begins after an aborted stroke that never reached phase=3,
        // release the stale pending_ cleanly while preserving live drag continuations & symmetry batches.
        if (!is_drag_cont && batch_exec_count_ == 0u && pending_) {
            release_session_handles(*pending_);
            pending_.reset();
        }

        CspTileSource src(this, self, ref_off, ref_ox, ref_oy, is_multi, vec_off,
                          single_layer, single_layer_ctrl, sel_off, sel_ox, sel_oy, bounds, nullptr);
        const int32_t local_sx = seed_x - bounds.left;
        const int32_t local_sy = seed_y - bounds.top;

        sf::fill::smart::Rgba8 seed_px{0, 0, 0, 0};
        sf::fill::smart::Rgba8 resolved_seed_px{0, 0, 0, 0};
        // Pass validated session knownInks (Path C over opaque Paper -> up to 28x cleaner on thin lines!)
        sf::fill::smart::Rgb8 ki_buf[SmartFillKnownInkRing::kCap]{};
        const size_t ki_cnt = known_inks_.copy_to(ki_buf);
        const auto ki_span = std::span<const sf::fill::smart::Rgb8>(ki_buf, ki_cnt);
        if (is_drag_cont) {
            // Drag-to-fill continuation (MouseDrag / MouseUp): mirror stock PWFloodFill::PrepareTile
            // (0x1427935C4..0x14279376C) by testing the raw cursor pixel against the MouseDown
            // latched seed color in [ff+0x170..0x17C]. Non-matching pixels (lineart / AA fringes /
            // other colors) return a clean nullptr no-op so dragging skips lines and fills only
            // matching pockets!
            auto probe1 = src.readInputTile(local_sx, local_sy, 1, 1);
            if (src.last_probe_rbpp() == 0 && src.last_probe_abpp() == 1) {
                return false;
            }
            if (probe1.ok() && !probe1.value().pixels.empty()) {
                seed_px = probe1.value().at(0, 0);
            }
            const sf::fill::smart::Rgba8 latched_px{
                static_cast<uint8_t>(std::clamp(*reinterpret_cast<const int32_t*>(ff + 0x170), 0, 255)),
                static_cast<uint8_t>(std::clamp(*reinterpret_cast<const int32_t*>(ff + 0x174), 0, 255)),
                static_cast<uint8_t>(std::clamp(*reinterpret_cast<const int32_t*>(ff + 0x178), 0, 255)),
                static_cast<uint8_t>(std::clamp(*reinterpret_cast<const int32_t*>(ff + 0x17C), 0, 255))
            };
            const int32_t tol_255 = cfg.smart_fill_use_csp_sliders
                ? static_cast<int32_t>(*reinterpret_cast<const uint32_t*>(ff + 0x168))
                : 0;
            if (!smart_fill_drag_seed_matches_latched(seed_px, latched_px, tol_255)) {
                out_sp->ptr  = nullptr;
                out_sp->ctrl = nullptr;
                *out_dirty_rect = PWRect{0, 0, 0, 0};
                *reinterpret_cast<int32_t*>(ff + 0x1F4) = 0;
                last_exec_drag_skip_ = true;
                return true;
            }
            resolved_seed_px = latched_px;
        } else {
            const int32_t sw_w = src.width();
            const int32_t sw_h = src.height();
            const int32_t sw_x0 = std::max<int32_t>(0, local_sx - 16);
            const int32_t sw_y0 = std::max<int32_t>(0, local_sy - 16);
            const int32_t sw_x1 = std::min<int32_t>(sw_w, local_sx + 17);
            const int32_t sw_y1 = std::min<int32_t>(sw_h, local_sy + 17);
            auto probe = src.readInputTile(sw_x0, sw_y0, sw_x1 - sw_x0, sw_y1 - sw_y0);
            if (probe.ok() && !probe.value().pixels.empty()) {
                seed_px = probe.value().at(local_sx - sw_x0, local_sy - sw_y0);
                const bool single_transparent = (!is_multi && src.last_probe_abpp() == 1);
                sf::fill::smart::SmartFillMode prelim_solve = sf::fill::smart::SmartFillMode::SameTransparent;
                sf::fill::smart::SmartFillMode prelim_out   = sf::fill::smart::SmartFillMode::SameTransparent;
                choose_smart_fill_modes(cfg.smart_fill_mode, is_multi, seed_px.a, prelim_solve, prelim_out, single_transparent);
                resolved_seed_px = sf::fill::smart::resolveSeedPx(
                    sf::fill::smart::viewOf(probe.value()),
                    local_sx - sw_x0, local_sy - sw_y0,
                    prelim_solve, ki_span
                );
            }
            // Pure alpha-only Layer Mask / Selection offscreen (rbpp == 0, abpp == 1) -> stock CSP!
            if (src.last_probe_rbpp() == 0 && src.last_probe_abpp() == 1) {
                return false;
            }
            // Latch MouseDown seed RGBA into CSP's native PWFloodFill fields [ff+0x170..0x180]
            // so both Smart Fill and any stock CSP drag branch share the exact same drag target!
            *reinterpret_cast<int32_t*>(ff + 0x170) = static_cast<int32_t>(resolved_seed_px.r);
            *reinterpret_cast<int32_t*>(ff + 0x174) = static_cast<int32_t>(resolved_seed_px.g);
            *reinterpret_cast<int32_t*>(ff + 0x178) = static_cast<int32_t>(resolved_seed_px.b);
            *reinterpret_cast<int32_t*>(ff + 0x17C) = static_cast<int32_t>(resolved_seed_px.a);
            *seed_latched_ptr = 1;
        }

        const bool single_transparent = (!is_multi && src.last_probe_abpp() == 1);
        sf::fill::smart::SmartFillOptions opts;
        sf::fill::smart::SmartFillMode out_mode = sf::fill::smart::SmartFillMode::SameTransparent;
        choose_smart_fill_modes(cfg.smart_fill_mode, is_multi, resolved_seed_px.a, opts.mode, out_mode, single_transparent);

        opts.fillColor = sf::fill::smart::Rgb8{255, 255, 255};
        opts.erase     = false;
        opts.opacity   = 1.0;
        opts.knownInks = ki_span;

        if (cfg.smart_fill_use_csp_sliders) {
            const uint32_t tol_scaled = *reinterpret_cast<const uint32_t*>(ff + 0x168);
            opts.tolerance = std::clamp(static_cast<int32_t>((tol_scaled * 1000u + 127u) / 255u), 0, 1000);
            const int32_t area_scale = *reinterpret_cast<const int32_t*>(ff + 0x16C);
            opts.scale = std::clamp(area_scale, -64, 64);
            if ((flags & 0x10000u) != 0u)      opts.scaleMode = sf::RegionScale::ToLine;
            else if ((flags & 0x20000u) != 0u) opts.scaleMode = sf::RegionScale::Round;
            else                               opts.scaleMode = sf::RegionScale::Square;
        } else {
            opts.tolerance = 0;
            opts.scale     = 0;
            opts.scaleMode = sf::RegionScale::Square;
        }

        const int32_t close_gap = *reinterpret_cast<const int32_t*>(ff + 0x164);
        if (cfg.smart_fill_gap > 0) {
            opts.gap = static_cast<int32_t>(cfg.smart_fill_gap);
        } else if (close_gap > 0) {
            // Native CSP enables Close Gap whenever m_closeGapPx > 0 (flags & 0x400 is "Fill narrow area" only!)
            opts.gap = std::clamp(close_gap, 0, 20);
        } else {
            opts.gap = 0;
        }

        if (track) {
            const uint32_t packed_seed = static_cast<uint32_t>(seed_px.r)
                                       | (static_cast<uint32_t>(seed_px.g) << 8)
                                       | (static_cast<uint32_t>(seed_px.b) << 16)
                                       | (static_cast<uint32_t>(seed_px.a) << 24);
            const uint32_t packed_mode = (static_cast<uint32_t>(opts.mode) & 0xFFu)
                                       | ((static_cast<uint32_t>(out_mode) & 0xFFu) << 8)
                                       | ((is_multi ? 1u : 0u) << 16)
                                       | ((static_cast<uint32_t>(opts.gap) & 0xFFu) << 24);
            stats.smart_fill_last_seed.store(packed_seed, std::memory_order_relaxed);
            stats.smart_fill_last_mode.store(packed_mode, std::memory_order_relaxed);
        }

        // In Pure Smart Fill mode (smart_fill_use_csp_sliders == 0), always preserve
        // sub-pixel AA, super-soft brush feathering, and Behind (29) blend even if the
        // user left CSP's legacy Anti-aliasing checkbox off on their Fill subtool.
        const bool binarize_aa = cfg.smart_fill_use_csp_sliders && ((flags & 0x40u) == 0u);
        const bool use_behind  = !binarize_aa && smart_fill_should_use_behind(cfg.smart_fill_mode, resolved_seed_px.a);

        // Decide retro-unfill snapshot recording AFTER drag-skip & seed checks so skipped lineart
        // pixels allocate zero memory, while every real drag-to-fill pocket shares the pre-stroke snapshot!
        const bool can_retro = ext.exp_smart_fill_retro_unfill && retro_ready();
        std::unique_ptr<CachedSnapshotTileSource> snap;
        bool create_pending    = false;
        bool append_to_pending = false;
        if (can_retro) {
            if (!pending_) {
                snap = std::make_unique<CachedSnapshotTileSource>();
                snap->reset(bounds.right - bounds.left, bounds.bottom - bounds.top, sel_off != nullptr);
                src.set_recorder(snap.get());
                create_pending = true;
            } else {
                const bool compat = !pending_->incompatible_multi &&
                                    pending_->snapshot && !pending_->snapshot->truncated() &&
                                    pending_->bounds.left   == bounds.left &&
                                    pending_->bounds.top    == bounds.top &&
                                    pending_->bounds.right  == bounds.right &&
                                    pending_->bounds.bottom == bounds.bottom &&
                                    pending_->canvas_w      == canvas_w &&
                                    pending_->canvas_h      == canvas_h &&
                                    pending_->is_multi      == is_multi &&
                                    pending_->sel_off_sp.ptr == sel_off &&
                                    pending_->sel_ox        == sel_ox &&
                                    pending_->sel_oy        == sel_oy &&
                                    pending_->out_mode      == out_mode &&
                                    pending_->use_behind    == use_behind &&
                                    pending_->binarize_aa   == binarize_aa &&
                                    pending_->opts.mode     == opts.mode &&
                                    pending_->opts.gap      == opts.gap &&
                                    pending_->pockets.size() < LiveSession::kMaxDragPockets;
                if (compat) {
                    src.set_recorder(pending_->snapshot.get());
                    append_to_pending = true;
                } else {
                    pending_->incompatible_multi = true;
                }
            }
        }
        const bool want_retro = create_pending || append_to_pending;

        CspTileSink sink(out_mode, binarize_aa);
        sf::fill::smart::SmartFillTrace  sf_trace{};
        sf_trace.deferBfs = true; // 0.00 ms click/drag-to-paint trace overhead; finished async after CommitFill!
        sf::fill::smart::SmartFillCounts sf_counts{};

        const auto res = sf::fill::smart::runSmartFillTiled(
            src, sink, local_sx, local_sy, opts, nullptr, want_retro ? &sf_trace : nullptr, &sf_counts
        );
        if (!res.ok()) {
            return false;
        }

        if (!build_csp_alpha_offscreen(sink, bounds, canvas_w, canvas_h, sel_off, sel_ox, sel_oy, out_sp, out_dirty_rect)) {
            return false;
        }
        // Mirror stock Execute writeback to [ff + 0x128] (m_outAlphaOffscreen)
        {
            auto* ff_out_sp = reinterpret_cast<BoostSharedPtr*>(ff + 0x128);
            BoostSharedPtr prev_out = *ff_out_sp;
            *ff_out_sp = *out_sp;
            sp_addref(*ff_out_sp);
            sp_release(prev_out);
        }
        *reinterpret_cast<int32_t*>(ff + 0x1F4) = 0; // m_canceled = 0
        last_exec_use_behind_ = use_behind;
        if (out_sp->ptr != nullptr) {
            if (batch_exec_count_ == 0u) {
                batch_behind_first_ = use_behind;
                batch_mixed_behind_ = false;
            } else if (use_behind != batch_behind_first_) {
                batch_mixed_behind_ = true;
            }
            ++batch_exec_count_;
        }
        last_exec_diag_.flags            = flags;
        last_exec_diag_.has_single_layer = (single_layer != nullptr) ? 1 : 0;
        last_exec_diag_.ref_ox           = ref_ox;
        last_exec_diag_.ref_oy           = ref_oy;
        last_exec_diag_.ref_w            = src.ref_w();
        last_exec_diag_.ref_h            = src.ref_h();
        last_exec_diag_.rbpp             = src.last_probe_rbpp();
        last_exec_diag_.abpp             = src.last_probe_abpp();
        last_exec_diag_.seed_rgba        = static_cast<uint32_t>(seed_px.r)
                                         | (static_cast<uint32_t>(seed_px.g) << 8)
                                         | (static_cast<uint32_t>(seed_px.b) << 16)
                                         | (static_cast<uint32_t>(seed_px.a) << 24);
        last_exec_diag_.rendered_tiles   = src.rendered_tiles_count();
        last_exec_diag_.used_behind      = use_behind ? 1 : 0;

        if (out_sp->ptr != nullptr) {
            const uint64_t trace_px = (sf_trace.width > 0 && sf_trace.height > 0)
                ? static_cast<uint64_t>(sf_trace.width) * static_cast<uint64_t>(sf_trace.height)
                : 0ULL;
            if (create_pending && snap && !snap->truncated() && trace_px <= LiveSession::kMaxDragTracePixels) {
                auto s = std::make_unique<LiveSession>();
                s->bounds             = bounds;
                s->canvas_w           = canvas_w;
                s->canvas_h           = canvas_h;
                s->seed_x             = seed_x;
                s->seed_y             = seed_y;
                s->is_multi           = is_multi;
                s->sel_off_sp         = sel_sp_raw;
                sp_addref(s->sel_off_sp);
                s->sel_ox             = sel_ox;
                s->sel_oy             = sel_oy;
                s->opts               = opts;
                std::memcpy(s->known_inks_buf, ki_buf, sizeof(ki_buf));
                s->known_inks_cnt     = ki_cnt;
                s->out_mode           = out_mode;
                s->use_behind         = use_behind;
                s->binarize_aa        = binarize_aa;
                s->max_gap_px         = static_cast<int32_t>(std::clamp<uint32_t>(
                    ext.smart_fill_max_gap_px == 0u ? 120u : ext.smart_fill_max_gap_px, 16u, 512u));
                s->snapshot           = std::move(snap);
                s->total_trace_pixels = trace_px;
                s->pockets.push_back(SmartFillDragPocket{ seed_x, seed_y, std::move(sf_trace), 0ULL, false });
                s->execute_count      = 1u;
                pending_              = std::move(s);
            } else if (pending_) {
                ++pending_->execute_count;
                if (append_to_pending && pending_->snapshot && !pending_->snapshot->truncated() &&
                    (pending_->total_trace_pixels + trace_px) <= LiveSession::kMaxDragTracePixels) {
                    pending_->total_trace_pixels += trace_px;
                    pending_->pockets.push_back(SmartFillDragPocket{ seed_x, seed_y, std::move(sf_trace), 0ULL, false });
                } else {
                    pending_->incompatible_multi = true;
                }
            }
        }

        if (track) {
            stats.smart_fill_calls.fetch_add(1, std::memory_order_relaxed);
            stats.smart_fill_tiles.fetch_add(sink.tiles.size(), std::memory_order_relaxed);
        }
        return true;
    }

    bool try_execute_seh(
        void*                 self,
        BoostSharedPtr*       out_sp,
        uint64_t              seed_packed,
        PWRect*               out_dirty_rect,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        TurboStats&           stats,
        bool                  track
    ) {
        __try {
            return try_execute_impl(self, out_sp, seed_packed, out_dirty_rect, cfg, ext, stats, track);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    using Void1Fn               = void(__fastcall*)(void*);
    using Int1Fn                = int32_t(__fastcall*)(void*);
    using Ptr1Fn                = uint8_t*(__fastcall*)(void*);
    using RenderRefRectFn       = void(__fastcall*)(void*, const PWRect*);
    using LayerIsEditingMaskFn  = int32_t(__fastcall*)(void*);
    using LayerEnsureRenderedFn = void(__fastcall*)(BoostSharedPtr*, const PWRect*, int32_t, int32_t);
    using OffTileIdxFn          = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using OffTileRectFn         = void(__fastcall*)(void*, PWRect*, int32_t);
    using OffCreateSpFn         = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*);
    using OffInitAlphaFn        = void(__fastcall*)(void*, int32_t, int32_t, int32_t);
    using OffClipSelFn          = void(__fastcall*)(void*, void*, int32_t, int32_t);
    using LockCtorFn            = void(__fastcall*)(void*, void*);
    using LockRectFn            = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using LockSeekFn            = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using IterCtorFn            = void(__fastcall*)(void*, void*, int32_t);
    using IterNextFn            = int32_t(__fastcall*)(void*, int32_t*);
    using UndoGetStackFn        = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
    using UndoCountFn           = void(__fastcall*)(void*, int32_t);
    using UndoCmdCreateFn       = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, int32_t);

    RenderRefRectFn       fn_render_ref_rect_       = nullptr;
    LayerIsEditingMaskFn  fn_layer_is_editing_mask_ = nullptr;
    LayerEnsureRenderedFn fn_layer_ensure_rendered_ = nullptr;
    OffTileIdxFn          fn_off_tile_idx_          = nullptr;
    OffTileRectFn   fn_off_tile_rect_   = nullptr;
    OffCreateSpFn   fn_off_create_sp_   = nullptr;
    OffInitAlphaFn  fn_off_init_alpha_  = nullptr;
    OffClipSelFn    fn_off_clip_sel_    = nullptr;
    LockCtorFn      fn_lock_ctor_       = nullptr;
    Void1Fn         fn_lock_dtor_       = nullptr;
    LockRectFn      fn_lock_rect_       = nullptr;
    LockSeekFn      fn_lock_seek_       = nullptr;
    Ptr1Fn          fn_rgb_ptr_         = nullptr;
    Ptr1Fn          fn_alpha_ptr_       = nullptr;
    Int1Fn          fn_rgb_stride_      = nullptr;
    Int1Fn          fn_alpha_stride_    = nullptr;
    Int1Fn          fn_rgb_bpp_         = nullptr;
    Int1Fn          fn_alpha_bpp_       = nullptr;
    IterCtorFn      fn_iter_ctor_       = nullptr;
    IterNextFn      fn_iter_next_       = nullptr;
    Int1Fn          fn_off_w_           = nullptr;
    Int1Fn          fn_off_h_           = nullptr;
    UndoGetStackFn  fn_undo_get_stack_  = nullptr;
    UndoCountFn     fn_undo_count_      = nullptr;
    UndoCmdCreateFn fn_undo_cmd_create_ = nullptr;

    SmartFillHostCallbacks     host_cbs_{};
    SmartFillKnownInkRing      known_inks_{};
    CanvasViewportTransform    viewport_xf_{};
    std::atomic<bool>          gap_suggestions_enabled_{ true };
    std::atomic<bool>          session_active_{ false };
    std::unique_ptr<LiveSession> pending_;
    std::unique_ptr<LiveSession> active_;
    std::mutex                 async_mtx_;
    PTP_WORK                   async_work_ = nullptr;
    uint64_t                   async_gen_  = 0ULL;
    std::atomic<bool>          async_pending_{ false };
    std::unique_ptr<AsyncAnalysisJob> async_job_;
    bool                       in_retro_recommit_ = false;
    bool                       last_exec_use_behind_ = false;
    bool                       last_exec_drag_skip_ = false;
    uint32_t                   batch_exec_count_ = 0u;
    bool                       batch_behind_first_ = false;
    bool                       batch_mixed_behind_ = false;
    bool                       wt_lbtn_was_down_ = false;
    mutable HWND               last_canvas_hwnd_ = nullptr;
    uint64_t                   last_drag_inv_ms_ = 0ULL;
    SmartFillLastExecDiag      last_exec_diag_{};
    std::atomic<DWORD>         commit_use_behind_tid_{ 0u };
    SmartFillPinHit            hovered_{};
    SmartFillPinDragSelect     pin_drag_{};
    static void restore_color_slot_seh(int32_t* slot_ptr, int32_t prev_slot) noexcept {
        if (!slot_ptr) return;
        __try {
            *slot_ptr = prev_slot;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    int32_t* resolve_drawing_color_slot_ptr_seh() const noexcept {
        if (test_color_slot_ptr_) return test_color_slot_ptr_;
        if (!exe_base_ || drawing_color_mgr_rva_ == 0ULL) return nullptr;
        __try {
            void* mgr = *reinterpret_cast<void* const*>(exe_base_ + drawing_color_mgr_rva_);
            if (!mgr) return nullptr;
            return reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(mgr) + 0x08);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    SmartFillOverlayTheme      overlay_theme_{};
    uint8_t*                   exe_base_ = nullptr;
    uint64_t                   drawing_color_mgr_rva_ = 0ULL;
    int32_t*                   test_color_slot_ptr_   = nullptr;
    bool                       test_use_mock_keys_    = false;
    bool                       test_skip_undo_check_  = false;
    bool                       test_ctrl_             = false;
    bool                       test_shift_            = false;
    bool                       test_alt_              = false;
    bool                       test_space_            = false;
    bool                       stroke_quick_unfill_latched_ = false;
    int32_t                    stroke_quick_unfill_slot_    = kSmartFillColorSlotNone;
    std::atomic<uint64_t>      quick_unfill_commits_{ 0ULL };
    uint64_t                   last_theme_query_ms_   = 0ULL;
    uint64_t                   last_pointer_down_ms_  = 0ULL;
    uint64_t                   last_pointer_up_ms_    = 0ULL;
    bool                       drag_active_   = false;
    SmartFillOpKind            drag_kind_     = SmartFillOpKind::Dam;
    double                     drag_start_wx_ = 0.0;
    double                     drag_start_wy_ = 0.0;
    double                     drag_ax_ = 0.0, drag_ay_ = 0.0;
    double                     drag_bx_ = 0.0, drag_by_ = 0.0;
    SmartFillFreehandCapture   drag_cap_{};                 // free-draw point capture for the active Shift+drag
    SmartFillFreehandCommit    last_freehand_{};            // telemetry: last free-draw dam commit attempt
    std::atomic<uint64_t>      freehand_commits_{ 0ULL };
    uint64_t                   refill_attempts_ = 0ULL;     // apply_session_refill entries (tests / telemetry)
    uint64_t                   last_anim_inv_ms_      = 0ULL;
    uint64_t                   suppress_pen_until_ms_ = 0ULL;
};

} // namespace csp_turbo
