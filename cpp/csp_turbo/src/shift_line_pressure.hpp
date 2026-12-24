#pragma once
// ============================================================================
// CSP-Turbo: Shift-Line Pen Pressure Engine (CSP 5.2.1.0)
//
// Reverse-engineered pipeline in CLIPStudioPaint.exe 5.2.1.0 (ImageBase 0x140000000):
//   1. PWBrushTool::MouseDown  (RVA 0x3003650, rdx = MouseEvent*)
//      PWBrushTool::MouseDrag  (RVA 0x3006730, rdx = MouseEvent*)
//      PWBrushTool::MouseUp    (RVA 0x3007DC0, rdx = MouseEvent*)
//      MouseEvent layout (verified in disassembly):
//        +0x00 : void*    tool_ctx
//        +0x10 : void*    canvas_view
//        +0x20 : void*    canvas_model   (unique per document)
//        +0x80 : double   canvas_x
//        +0x88 : double   canvas_y
//        +0xA0 : double   pressure       (post-global-curve stylus pressure [0..1])
//        +0xB8 : int32_t  device_type    (1=Mouse, 2=Pen tip, 3=Eraser, 4=Touch)
//        +0xC0 : int32_t  is_preview     (0=real input, nonzero=predictive/preview)
//        +0xD0 : int64_t  timestamp_ms
//   2. PWCanvasModel::SetPrevPts (RVA 0x2AB6B30) / GetPrevPts (RVA 0x2A81D60)
//      Stores 32-byte Planeswalker::SBrushStraightLineOrigin {x, y, tilt, azimuth}
//      with NO pressure field.
//   3. PWBrushToolStroke::DrawStraightLine (RVA 0x326A270, sole caller 0x30056D9)
//      Creates a type-0x2010 PWVectorStroke, appends nodeA (Point A) and nodeB
//      (Point B), explicitly overwrites BOTH ptA.pressure (0x326A34A) and
//      ptB.pressure (0x326A3E1) with 1.0 (0x144B54E40), calls SetPoint (0x2410300)
//      which writes float pressure to [node + 0x44], then calls:
//   4. PWVectorStroke::FinishPoints (RVA 0x2412A90)
//      Finalizes per-node pressure-scaled bounding boxes (NodeFinalizeBBox 0x240FB30),
//      after which DrawStraightLine renders the stroke via RenderStroke (0x26AFD20).
//      BOTH RenderSegmentRaster (0x240F080) and RenderSegmentVector (0x240D850)
//      natively interpolate nodeA->pressure -> nodeB->pressure linearly across every
//      stamp: P(t) = (1 - t) * P_A + t * P_B, honoring full brush dynamics, vector
//      layers, symmetry rulers, and undo history.
//
// Design:
//   - Passively tracks raw settled stylus pressure from MouseDown/MouseDrag/MouseUp
//     per canvas_model (16-entry LRU) with a pen-lift tail filter so trailing lift-off
//     packets (0.00 / falling ramp / ADC bounce) never zero out Point A's pressure.
//   - On Shift + Stylus MouseDown (normal brush mode with PrevPts and modifier 0x64
//     active), defers PWBrushTool::MouseDown while sampling incoming stylus packets
//     to capture the real peak pressure ramp at Point B (avoiding the ~0.01-0.05
//     initial nib-contact packet). Stationary presses commit on MouseUp with the
//     anchor coordinates and peak pressure (replaying modifier 0x64 via ToolCtx::
//     IsModifierActive even if Shift was already released); Shift+Click-and-Drag
//     commits as soon as the cursor moves >= 8 DPI-scaled screen px from anchor,
//     then seamlessly forwards freehand MouseDrag packets.
//   - On DrawStraightLine (enabled + stylus input), resolves (P_A, P_B), clamps BOTH
//     endpoints to the live configured [min_pressure, max_pressure] bounds (default
//     [0.01, 1.00]; inverted bounds auto-normalized), carries the clamped painted P_B
//     for C0 vertex continuity on chained Shift+Clicks, and arms an atomic TID-scoped
//     gate (zero static PE TLS).
//   - On FinishPoints (fast-path single atomic load when disarmed), validates the
//     2-node 0x2010 stroke under SEH, injects float P_A and P_B at [node+0x44],
//     disarms immediately, and lets CSP compute exact pressure-scaled bboxes and
//     render the interpolated straight line natively.
//   - Mouse / Touch inputs (device_type != 2 && != 3) and toggle-OFF take a pure
//     passthrough preserving stock 1.0 -> 1.0 behavior (never invisible lines).
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "brush_stroke_guard.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <new>
#include <utility>

namespace csp_turbo {

// Verified CSP 5.2.1.0 struct offsets (CLIPStudioPaint.exe SHA-256 7bc7853a...)
struct ShiftLineCspOffsets {
    // MouseEvent (rdx in PWBrushTool::MouseDown / MouseDrag / MouseUp)
    static constexpr size_t kEvToolCtx     = 0x00; // void*
    static constexpr size_t kEvCanvasView  = 0x10; // void*
    static constexpr size_t kEvCanvasModel = 0x20; // void*
    static constexpr size_t kEvCanvasX     = 0x80; // double
    static constexpr size_t kEvCanvasY     = 0x88; // double
    static constexpr size_t kEvPressure    = 0xA0; // double
    static constexpr size_t kEvTiltA       = 0xA8; // int32_t
    static constexpr size_t kEvTiltB       = 0xAC; // int32_t
    static constexpr size_t kEvRotation    = 0xB0; // int32_t
    static constexpr size_t kEvDeviceType  = 0xB8; // int32_t (1=Mouse, 2=Pen, 3=Eraser, 4=Touch)
    static constexpr size_t kEvIsPreview   = 0xC0; // int32_t (0=real, nonzero=preview)
    static constexpr size_t kEvTimestampMs = 0xD0; // int64_t

    // PWBrushTool / ToolContext / PWCanvasModel / PWInputStabilizer (verified in 5.2.1.0 disassembly)
    static constexpr size_t  kToolRubberBandPtr              = 0x60;  // PWRubberBandDraw* (straight-line preview)
    static constexpr size_t  kToolShowingStraightLinePreview = 0x150; // int32_t (1 while guide shown)
    static constexpr size_t  kToolInStrokeFinish             = 0x158; // int32_t (1 during MouseUp finish)
    static constexpr size_t  kToolCurveMode                  = 0x268; // int32_t (Hold-to-Shape state: 0=idle, 1=post-stroke armed, 2..3=pending cleanup, 4..5=handle edit early-return)
    static constexpr size_t  kToolCurveActiveFlag            = 0x278; // int32_t (1 on active brushes; checked with mode 4..5 at 0x326B4E0)
    static constexpr size_t  kMgrToolSlot70                  = 0x70;  // void* (PWToolManager current/base tool)
    static constexpr size_t  kMgrToolSlot80                  = 0x80;  // void* (PWToolManager secondary tool)
    static constexpr size_t  kMgrUseSlot80                   = 0x1C0; // int32_t
    static constexpr size_t  kMgrToolSlot348                 = 0x348; // void* (PWToolManager override tool)
    static constexpr size_t  kMgrUseSlot348                  = 0x358; // int32_t
    static constexpr size_t  kToolCtxModVecBeg               = 0x130; // const int32_t* (ToolCtx::IsModifierActive 0x2B0CCF0)
    static constexpr size_t  kToolCtxModVecEnd      = 0x138; // const int32_t*
    static constexpr size_t  kCanvasModelPrevPtsPtr = 0x2D8; // const void* -> { beg, end } (GetPrevPts 0x2A81D60)
    static constexpr size_t  kPrevPtStride          = 0x20;  // sizeof(SBrushStraightLineOrigin)
    static constexpr int32_t kModIdStraightLine     = 0x64;  // Shift straight-line logical modifier ID
    static constexpr size_t  kStabOutIsFlush        = 0x24;  // int32_t (out_smoothed+0x24 set by 0x1A9F780: 0=live, 1=PenUp flush)
    // SBrushStraightLineOrigin {x, y, ...} doubles. PWBrushTool::MouseDown adds the SAME int offsets
    // tool+0x120/+0x124 to both PrevPts[i] (0x3005685) and ev+0x80/+0x88 (0x2FF2DC5) before calling
    // DrawStraightLine, so PrevPts[0].xy is Point A in MouseEvent canvas space (offsets cancel).
    static constexpr size_t  kPrevPtX               = 0x00;  // double
    static constexpr size_t  kPrevPtY               = 0x08;  // double

    // PWModifierKeyTable modifier_mask bits (verified 0x142B15102..0x142B151B6).
    static constexpr uint32_t kModMaskShift          = 0x01u;
    static constexpr uint32_t kModMaskCtrl           = 0x02u;
    static constexpr uint32_t kModMaskAlt            = 0x04u;

    // StrokeParams (rdx in PWBrushToolStroke::DrawStraightLine, RVA 0x326A270)
    static constexpr size_t kParamsPointBX        = 0x50; // double
    static constexpr size_t kParamsPointBY        = 0x58; // double
    static constexpr size_t kParamsPointBPressure = 0x60; // double

    // PWVectorStroke (rcx in PWVectorStroke::FinishPoints, RVA 0x2412A90)
    static constexpr size_t   kStrokeTypeFlags       = 0x20; // uint32_t (0x2011 for straight-line)
    static constexpr size_t   kStrokeHead            = 0x30; // PWStrokeNode*
    static constexpr size_t   kStrokeTail            = 0x38; // PWStrokeNode*
    static constexpr size_t   kStrokeNodeCount       = 0x40; // uint32_t (2 for straight-line)
    static constexpr uint32_t kStrokeStraightMask    = 0x2010u;

    // PWStrokeNode (allocated by PWVectorStroke::AppendNode, RVA 0x24110A0)
    static constexpr size_t kNodeX        = 0x08; // double
    static constexpr size_t kNodeY        = 0x10; // double
    static constexpr size_t kNodeNext     = 0x28; // PWStrokeNode*
    static constexpr size_t kNodePrev     = 0x30; // PWStrokeNode*
    static constexpr size_t kNodePressure = 0x44; // float
};

enum class ShiftLineDeviceType : int32_t {
    Unknown = 0,
    Mouse   = 1,
    Pen     = 2,
    Eraser  = 3,
    Touch   = 4,
};

struct ShiftLineMouseSample {
    const void* canvas_model = nullptr;
    double      x            = 0.0;
    double      y            = 0.0;
    double      pressure     = 1.0;
    int32_t     device_type  = 0;
    int32_t     is_preview   = 0;
    int64_t     timestamp_ms = 0;
};

struct ShiftLineMouseEventPatch {
    double  x            = 0.0;
    double  y            = 0.0;
    double  pressure     = 1.0;
    int32_t tilt_a       = 0;
    int32_t tilt_b       = 0;
    int32_t rotation     = 0;
    int32_t device_type  = 0;
    int32_t is_preview   = 0;
    int64_t timestamp_ms = 0;
};

struct ShiftLineMouseEventFull {
    void*                    tool_ctx     = nullptr;
    void*                    canvas_view  = nullptr;
    const void*              canvas_model = nullptr;
    ShiftLineMouseEventPatch patch{};
};

struct ShiftLineDeferredCommit {
    bool                     should_commit      = false;
    bool                     is_drag_commit     = false;
    bool                     angle_snapped      = false; // anchor_patch.x/y moved to the snapped Point B
    double                   unsnapped_x        = 0.0;   // raw pen-down Point B (before angle snap)
    double                   unsnapped_y        = 0.0;
    void*                    tool_ctx           = nullptr;
    const void*              canvas_model       = nullptr;
    double                   raw_peak_pressure  = 1.0;
    double                   clamped_b_pressure = 1.0;
    ShiftLineMouseEventPatch anchor_patch{};
};

struct ShiftLinePressureConfig {
    bool     enabled          = true;
    uint32_t min_pressure_pct = 1u;   // 1..100 -> 0.01..1.00
    uint32_t max_pressure_pct = 100u; // 1..100 -> 0.01..1.00
    // Angle snap while holding the snap modifier (engine default OFF; TurboConfigExt default ON).
    bool     angle_snap       = false;
    uint32_t snap_mod         = 0u;   // 0 = Ctrl, 1 = Alt
    uint32_t snap_deg_x10     = 150u; // tenths of a degree, clamped 10..900 (1.0..90.0 deg)
};

enum class ShiftLinePrevPtQuery : uint8_t {
    Unchecked = 0, // Caller did not probe CSP PrevPts (e.g. headless synthetic unit tests)
    Absent    = 1, // Live CSP confirmed PrevPts[0] is empty/absent
    Present   = 2, // Live CSP returned finite PrevPts[0].{x, y}
};

struct ShiftLinePressureStats {
    uint64_t shift_lines_enhanced  = 0;
    uint64_t points_modulated      = 0;
    uint64_t mouse_fallbacks       = 0;
    uint64_t lift_tail_filtered    = 0;
    uint64_t bypass_disabled       = 0;
    uint64_t finish_rejected       = 0;
    uint64_t bounds_clamped        = 0;
    uint64_t deferred_commits      = 0;
    uint64_t deferred_drag_commits = 0;
    uint64_t deferred_cancels      = 0;
    uint64_t deferred_peak_samples = 0;
    uint64_t angle_snaps           = 0;
    uint64_t preview_snaps         = 0;
    uint64_t preview_key_refreshes = 0;
    uint64_t undo_restores         = 0;
    uint64_t coord_fallbacks       = 0;
    uint32_t non_deferred_rej_mask = 0;
    int32_t  last_rej_tool_mode    = 0;
    int32_t  last_rej_tool_flag    = 0;
    double   last_p_start          = 1.0;
    double   last_p_end            = 1.0;
    uint64_t guard_drags           = 0; // drags / ups stopped because no stroke was begun
    uint64_t guard_ups             = 0;
    uint64_t swallowed_drags       = 0; // drags / ups of a held-back press that ended without a stroke
    uint64_t swallowed_ups         = 0;
    uint64_t lost_presses[static_cast<size_t>(LostPressCause::Count)]{};
    LostPressCause last_lost_cause = LostPressCause::None;
    bool     stroke_check_on       = false;
};

// ============================================================================
// Pure SEH-guarded POD accessors for live CSP pointers (no C++ unwind objects)
// ============================================================================
namespace detail {

inline bool read_csp_mouse_event_seh(const void* ev, ShiftLineMouseSample* out) noexcept {
    if (!ev || !out) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(ev);
        out->canvas_model = *reinterpret_cast<void* const*>(base + ShiftLineCspOffsets::kEvCanvasModel);
        out->x            = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvCanvasX);
        out->y            = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvCanvasY);
        out->pressure     = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvPressure);
        out->device_type  = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvDeviceType);
        out->is_preview   = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvIsPreview);
        out->timestamp_ms = *reinterpret_cast<const int64_t*>(base + ShiftLineCspOffsets::kEvTimestampMs);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_csp_mouse_event_full_seh(const void* ev, ShiftLineMouseEventFull* out) noexcept {
    if (!ev || !out) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(ev);
        out->tool_ctx           = *reinterpret_cast<void* const*>(base + ShiftLineCspOffsets::kEvToolCtx);
        out->canvas_view        = *reinterpret_cast<void* const*>(base + ShiftLineCspOffsets::kEvCanvasView);
        out->canvas_model       = *reinterpret_cast<void* const*>(base + ShiftLineCspOffsets::kEvCanvasModel);
        out->patch.x            = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvCanvasX);
        out->patch.y            = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvCanvasY);
        out->patch.pressure     = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvPressure);
        out->patch.tilt_a       = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvTiltA);
        out->patch.tilt_b       = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvTiltB);
        out->patch.rotation     = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvRotation);
        out->patch.device_type  = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvDeviceType);
        out->patch.is_preview   = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kEvIsPreview);
        out->patch.timestamp_ms = *reinterpret_cast<const int64_t*>(base + ShiftLineCspOffsets::kEvTimestampMs);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool patch_csp_mouse_event_seh(void* ev, const ShiftLineMouseEventPatch& patch, bool patch_timestamp) noexcept {
    if (!ev) return false;
    __try {
        auto* base = static_cast<uint8_t*>(ev);
        *reinterpret_cast<double*>(base + ShiftLineCspOffsets::kEvCanvasX)    = patch.x;
        *reinterpret_cast<double*>(base + ShiftLineCspOffsets::kEvCanvasY)    = patch.y;
        *reinterpret_cast<double*>(base + ShiftLineCspOffsets::kEvPressure)   = patch.pressure;
        *reinterpret_cast<int32_t*>(base + ShiftLineCspOffsets::kEvTiltA)     = patch.tilt_a;
        *reinterpret_cast<int32_t*>(base + ShiftLineCspOffsets::kEvTiltB)     = patch.tilt_b;
        *reinterpret_cast<int32_t*>(base + ShiftLineCspOffsets::kEvRotation)  = patch.rotation;
        *reinterpret_cast<int32_t*>(base + ShiftLineCspOffsets::kEvDeviceType) = patch.device_type;
        *reinterpret_cast<int32_t*>(base + ShiftLineCspOffsets::kEvIsPreview) = patch.is_preview;
        if (patch_timestamp) {
            *reinterpret_cast<int64_t*>(base + ShiftLineCspOffsets::kEvTimestampMs) = patch.timestamp_ms;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_csp_mouse_event_xy_seh(const void* ev, double* out_x, double* out_y) noexcept {
    if (!ev || !out_x || !out_y) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(ev);
        *out_x = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvCanvasX);
        *out_y = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kEvCanvasY);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool write_csp_mouse_event_xy_seh(void* ev, double x, double y) noexcept {
    if (!ev) return false;
    __try {
        auto* base = static_cast<uint8_t*>(ev);
        *reinterpret_cast<double*>(base + ShiftLineCspOffsets::kEvCanvasX) = x;
        *reinterpret_cast<double*>(base + ShiftLineCspOffsets::kEvCanvasY) = y;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool is_csp_brush_preview_visible_seh(const void* brush_tool) noexcept {
    if (!brush_tool) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(brush_tool);
        const void*   rb   = *reinterpret_cast<void* const*>(base + ShiftLineCspOffsets::kToolRubberBandPtr);
        const int32_t show = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kToolShowingStraightLinePreview);
        const int32_t busy = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kToolInStrokeFinish);
        return rb != nullptr && show != 0 && busy == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool resolve_csp_active_tool_from_mgr_seh(
    const void* tool_mgr,
    void**      out_tool,
    uintptr_t*  out_vtable
) noexcept {
    if (out_tool) *out_tool = nullptr;
    if (out_vtable) *out_vtable = 0u;
    if (!tool_mgr || !out_tool || !out_vtable) return false;
    __try {
        const auto* m = static_cast<const uint8_t*>(tool_mgr);
        void* tool = nullptr;
        if (*reinterpret_cast<const int32_t*>(m + ShiftLineCspOffsets::kMgrUseSlot348) != 0) {
            tool = *reinterpret_cast<void* const*>(m + ShiftLineCspOffsets::kMgrToolSlot348);
        } else if (*reinterpret_cast<const int32_t*>(m + ShiftLineCspOffsets::kMgrUseSlot80) != 0) {
            tool = *reinterpret_cast<void* const*>(m + ShiftLineCspOffsets::kMgrToolSlot80);
        } else {
            tool = *reinterpret_cast<void* const*>(m + ShiftLineCspOffsets::kMgrToolSlot70);
        }
        if (reinterpret_cast<uintptr_t>(tool) < 0x10000u) return false;
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(tool);
        if (vt == 0u) return false;
        *out_tool   = tool;
        *out_vtable = vt;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool is_csp_brush_mode_plain_seh(
    const void* brush_tool,
    int32_t*    out_mode = nullptr,
    int32_t*    out_flag = nullptr
) noexcept {
    if (!brush_tool) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(brush_tool);
        const int32_t mode = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kToolCurveMode);
        const int32_t flag = *reinterpret_cast<const int32_t*>(base + ShiftLineCspOffsets::kToolCurveActiveFlag);
        if (out_mode) *out_mode = mode;
        if (out_flag) *out_flag = flag;
        // Exact complement of CSP's early-return check 0x326B4E0 (flag != 0 && (mode == 4 || mode == 5))
        // at PWBrushTool::MouseDown (0x300374C). Normal brushes leave mode==1, flag==1 after every
        // completed stroke (set by 0x326B240 in MouseDown, preserved by MouseUp), and modes 1..3
        // merely run 0x2FF4960 cleanup before falling straight through to Shift-Line (0x300553E).
        return (flag == 0) || (mode != 4 && mode != 5);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_int32_seh(const int32_t* ptr, int32_t* out_val) noexcept {
    if (!ptr || !out_val) return false;
    __try {
        *out_val = *ptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_int32_offset_seh(const void* base_ptr, size_t offset, int32_t* out_val) noexcept {
    if (!base_ptr || !out_val) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(base_ptr);
        *out_val = *reinterpret_cast<const int32_t*>(base + offset);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool is_csp_shift_line_modifier_active_seh(const void* tool_ctx) noexcept {
    if (!tool_ctx) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(tool_ctx);
        const auto beg = *reinterpret_cast<const uintptr_t*>(base + ShiftLineCspOffsets::kToolCtxModVecBeg);
        const auto end = *reinterpret_cast<const uintptr_t*>(base + ShiftLineCspOffsets::kToolCtxModVecEnd);
        if (beg == 0u || end <= beg) return false;
        const size_t bytes = end - beg;
        if ((bytes & 3u) != 0u) return false;
        const size_t count = bytes >> 2u;
        if (count == 0u || count > 256u) return false;
        const auto* mods = reinterpret_cast<const int32_t*>(beg);
        for (size_t i = 0; i < count; ++i) {
            if (mods[i] == ShiftLineCspOffsets::kModIdStraightLine) return true;
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool has_csp_prev_pts_seh(const void* canvas_model) noexcept {
    if (!canvas_model) return false;
    __try {
        const auto* cm_base = static_cast<const uint8_t*>(canvas_model);
        const auto* vec = *reinterpret_cast<const uint8_t* const*>(cm_base + ShiftLineCspOffsets::kCanvasModelPrevPtsPtr);
        if (!vec) return false;
        const auto beg = *reinterpret_cast<const uintptr_t*>(vec + 0x00);
        const auto end = *reinterpret_cast<const uintptr_t*>(vec + 0x08);
        if (beg == 0u || end <= beg) return false;
        const size_t bytes = end - beg;
        return bytes >= ShiftLineCspOffsets::kPrevPtStride && bytes <= (1024u * ShiftLineCspOffsets::kPrevPtStride);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Reads PrevPts[0].{x,y} (Point A, MouseEvent canvas space). Returns false if absent/non-finite.
inline bool read_csp_prev_pt0_seh(const void* canvas_model, double* out_x, double* out_y) noexcept {
    if (!canvas_model || !out_x || !out_y) return false;
    __try {
        const auto* cm_base = static_cast<const uint8_t*>(canvas_model);
        const auto* vec = *reinterpret_cast<const uint8_t* const*>(cm_base + ShiftLineCspOffsets::kCanvasModelPrevPtsPtr);
        if (!vec || reinterpret_cast<uintptr_t>(vec) < 0x10000u) return false;
        const auto beg = *reinterpret_cast<const uintptr_t*>(vec + 0x00);
        const auto end = *reinterpret_cast<const uintptr_t*>(vec + 0x08);
        if (beg < 0x10000u || end <= beg) return false;
        const size_t bytes = end - beg;
        if (bytes < ShiftLineCspOffsets::kPrevPtStride ||
            bytes > (1024u * ShiftLineCspOffsets::kPrevPtStride) ||
            (bytes % ShiftLineCspOffsets::kPrevPtStride) != 0u) {
            return false;
        }
        const auto* pt = reinterpret_cast<const uint8_t*>(beg);
        const double x = *reinterpret_cast<const double*>(pt + ShiftLineCspOffsets::kPrevPtX);
        const double y = *reinterpret_cast<const double*>(pt + ShiftLineCspOffsets::kPrevPtY);
        if (!std::isfinite(x) || !std::isfinite(y)) return false;
        *out_x = x;
        *out_y = y;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Distinguishes Present (valid PrevPts[0]), genuinely Absent (valid empty PrevPts vector), and
// Unchecked (null/fault/synthetic dummy canvas_model pointer in headless unit tests).
inline ShiftLinePrevPtQuery query_csp_prev_pt0_seh(const void* canvas_model, double* out_x, double* out_y) noexcept {
    if (out_x) *out_x = 0.0;
    if (out_y) *out_y = 0.0;
    if (!canvas_model) return ShiftLinePrevPtQuery::Unchecked;
    __try {
        const auto* cm_base = static_cast<const uint8_t*>(canvas_model);
        const auto* vec = *reinterpret_cast<const uint8_t* const*>(cm_base + ShiftLineCspOffsets::kCanvasModelPrevPtsPtr);
        if (!vec || reinterpret_cast<uintptr_t>(vec) < 0x10000u) return ShiftLinePrevPtQuery::Unchecked;
        const auto beg = *reinterpret_cast<const uintptr_t*>(vec + 0x00);
        const auto end = *reinterpret_cast<const uintptr_t*>(vec + 0x08);
        if (beg == end && (beg == 0u || beg >= 0x10000u)) {
            return ShiftLinePrevPtQuery::Absent;
        }
        if (beg < 0x10000u || end <= beg) return ShiftLinePrevPtQuery::Unchecked;
        const size_t bytes = end - beg;
        if (bytes < ShiftLineCspOffsets::kPrevPtStride ||
            bytes > (1024u * ShiftLineCspOffsets::kPrevPtStride) ||
            (bytes % ShiftLineCspOffsets::kPrevPtStride) != 0u) {
            return ShiftLinePrevPtQuery::Unchecked;
        }
        const auto* pt = reinterpret_cast<const uint8_t*>(beg);
        const double x = *reinterpret_cast<const double*>(pt + ShiftLineCspOffsets::kPrevPtX);
        const double y = *reinterpret_cast<const double*>(pt + ShiftLineCspOffsets::kPrevPtY);
        if (!std::isfinite(x) || !std::isfinite(y)) return ShiftLinePrevPtQuery::Unchecked;
        if (out_x) *out_x = x;
        if (out_y) *out_y = y;
        return ShiftLinePrevPtQuery::Present;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return ShiftLinePrevPtQuery::Unchecked;
    }
}

inline void write_out_handled_seh(void* out_handled_ptr, int32_t value) noexcept {
    if (!out_handled_ptr) return;
    __try {
        *static_cast<int32_t*>(out_handled_ptr) = value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

inline bool read_csp_params_pressure_seh(const void* params, double* out_pressure) noexcept {
    if (!params || !out_pressure) return false;
    __try {
        const auto* base = static_cast<const uint8_t*>(params);
        *out_pressure = *reinterpret_cast<const double*>(base + ShiftLineCspOffsets::kParamsPointBPressure);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool patch_csp_stroke_nodes_seh(void* stroke, float p_start, float p_end) noexcept {
    if (!stroke) return false;
    __try {
        auto* sbase = static_cast<uint8_t*>(stroke);
        const uint32_t type_flags = *reinterpret_cast<const uint32_t*>(sbase + ShiftLineCspOffsets::kStrokeTypeFlags);
        if ((type_flags & ShiftLineCspOffsets::kStrokeStraightMask) != ShiftLineCspOffsets::kStrokeStraightMask) {
            return false;
        }
        const uint32_t node_count = *reinterpret_cast<const uint32_t*>(sbase + ShiftLineCspOffsets::kStrokeNodeCount);
        if (node_count != 2u) {
            return false;
        }
        auto* head = *reinterpret_cast<uint8_t**>(sbase + ShiftLineCspOffsets::kStrokeHead);
        auto* tail = *reinterpret_cast<uint8_t**>(sbase + ShiftLineCspOffsets::kStrokeTail);
        if (!head || !tail || head == tail) {
            return false;
        }
        auto* head_next = *reinterpret_cast<uint8_t**>(head + ShiftLineCspOffsets::kNodeNext);
        auto* tail_prev = *reinterpret_cast<uint8_t**>(tail + ShiftLineCspOffsets::kNodePrev);
        if (head_next != tail || tail_prev != head) {
            return false;
        }
        *reinterpret_cast<float*>(head + ShiftLineCspOffsets::kNodePressure) = p_start;
        *reinterpret_cast<float*>(tail + ShiftLineCspOffsets::kNodePressure) = p_end;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace detail

// ============================================================================
// ShiftLinePressureEngine
//
// Zero static PE TLS. Lock-free fast path on FinishPoints. Lightweight SRWLOCK
// around stroke/canvas tracking (never held across any CSP original call).
// ============================================================================
class ShiftLinePressureEngine {
public:
    static constexpr double   kMinStylusPressure     = 0.01;
    static constexpr double   kMaxStylusPressure     = 1.0;
    static constexpr uint32_t kMinPressurePct        = 1u;
    static constexpr uint32_t kMaxPressurePct        = 100u;
    static constexpr double  kTapDistThresholdPx         = 3.0;
    static constexpr double  kDeferredDragCommitScreenPx = 24.0;
    static constexpr double  kNearZeroPressure           = 0.015;
    static constexpr double  kLiftDropRatio         = 0.75;
    static constexpr double  kBounceDropRatio       = 0.50;
    static constexpr double  kBounceRestoreRatio    = 0.70;
    static constexpr double  kMonotonicEps          = 0.005;
    static constexpr int64_t kRecentWindowMs        = 80;
    static constexpr int64_t kLiftTailWindowMs      = 60;
    static constexpr int64_t kBounceMaxPlateauMs    = 20;
    static constexpr size_t  kMaxRingSamples        = 32;
    static constexpr size_t  kMaxRecentSamples      = 12;
    static constexpr size_t  kFallbackWindowSamples = 8;
    static constexpr size_t  kCanvasSlots           = 16;
    static constexpr size_t  kOriginHistoryCap      = 256;
    static constexpr double  kOriginCoordEps        = 1e-4;

    using DrawStraightLineFn        = void*   (__fastcall*)(void* stroke_tool, void* params, void* prev_pt, void* dirty_rect);
    using FinishPointsFn            = void    (__fastcall*)(void* stroke, void* out_bbox);
    using IsModifierActiveFn        = int32_t (__fastcall*)(void* tool_ctx, int32_t mod_id);
    using UpdateStraightLinePreviewFn = void  (__fastcall*)(void* brush_tool, void* mouse_event);
    using KeyDownQueryFn            = bool (*)(int vk) noexcept;

    static constexpr uint32_t kSnapModCtrl     = 0u;
    static constexpr uint32_t kSnapModAlt      = 1u;
    static constexpr uint32_t kMinSnapDegX10   = 10u;  // 1.0 deg
    static constexpr uint32_t kMaxSnapDegX10   = 900u; // 90.0 deg
    static constexpr double   kSnapMinRadius   = 1e-6;

    enum class DeferredDragAction : uint8_t {
        NotDeferred = 0,
        Swallow,
        CommitAndForward,
        CancelledSwallow, // the press ended without a stroke: swallow until the pen is lifted
    };

    enum class DeferredUpAction : uint8_t {
        NotDeferred = 0,
        CommitAndFinish,
        CancelledSwallow,
    };

    struct ScopedReplayShiftGate {
        ShiftLinePressureEngine* eng = nullptr;
        explicit ScopedReplayShiftGate(ShiftLinePressureEngine* e, void* tool_ctx) noexcept : eng(e) {
            if (eng) eng->arm_replay_shift_gate(tool_ctx);
        }
        ~ScopedReplayShiftGate() noexcept {
            if (eng) eng->disarm_replay_shift_gate();
        }
        ScopedReplayShiftGate(const ScopedReplayShiftGate&) = delete;
        ScopedReplayShiftGate& operator=(const ScopedReplayShiftGate&) = delete;
    };

    struct ScopedMouseEventPatch {
        void*                    ev         = nullptr;
        ShiftLineMouseEventPatch saved{};
        bool                     active     = false;
        bool                     patched_ts = false;

        ScopedMouseEventPatch(void* mouse_event, const ShiftLineMouseEventPatch& patch, bool patch_timestamp) noexcept
            : ev(mouse_event), patched_ts(patch_timestamp) {
            ShiftLineMouseEventFull cur{};
            if (ev && detail::read_csp_mouse_event_full_seh(ev, &cur)) {
                saved  = cur.patch;
                active = detail::patch_csp_mouse_event_seh(ev, patch, patch_timestamp);
            }
        }
        void restore_now() noexcept {
            if (active && ev) {
                (void)detail::patch_csp_mouse_event_seh(ev, saved, patched_ts);
                active = false;
            }
        }
        ~ScopedMouseEventPatch() noexcept {
            restore_now();
        }
        ScopedMouseEventPatch(const ScopedMouseEventPatch&) = delete;
        ScopedMouseEventPatch& operator=(const ScopedMouseEventPatch&) = delete;
    };

    struct ScopedMouseEventXYPatch {
        void*  ev      = nullptr;
        double saved_x = 0.0;
        double saved_y = 0.0;
        bool   active  = false;

        ScopedMouseEventXYPatch(void* mouse_event, double x, double y) noexcept : ev(mouse_event) {
            if (ev && detail::read_csp_mouse_event_xy_seh(ev, &saved_x, &saved_y)) {
                active = detail::write_csp_mouse_event_xy_seh(ev, x, y);
            }
        }
        ~ScopedMouseEventXYPatch() noexcept {
            if (active && ev) {
                (void)detail::write_csp_mouse_event_xy_seh(ev, saved_x, saved_y);
            }
        }
        ScopedMouseEventXYPatch(const ScopedMouseEventXYPatch&) = delete;
        ScopedMouseEventXYPatch& operator=(const ScopedMouseEventXYPatch&) = delete;
    };

    struct ScopedPreviewRefreshGuard {
        ShiftLinePressureEngine* eng = nullptr;
        explicit ScopedPreviewRefreshGuard(ShiftLinePressureEngine* e) noexcept : eng(e) {
            if (eng) {
                eng->preview_refresh_tid_.store(GetCurrentThreadId(), std::memory_order_release);
                eng->preview_key_refreshes_.fetch_add(1u, std::memory_order_relaxed);
            }
        }
        ~ScopedPreviewRefreshGuard() noexcept {
            if (eng) eng->preview_refresh_tid_.store(0u, std::memory_order_release);
        }
        ScopedPreviewRefreshGuard(const ScopedPreviewRefreshGuard&) = delete;
        ScopedPreviewRefreshGuard& operator=(const ScopedPreviewRefreshGuard&) = delete;
    };

    ShiftLinePressureEngine() noexcept = default;

    // Exact linear interpolation formula used natively by CSP's
    // RenderSegmentRaster (0x240F080) and RenderSegmentVector (0x240D850).
    static double evaluate_linear_pressure(double p_start, double p_end, double t) noexcept {
        const double tc = std::clamp(t, 0.0, 1.0);
        return (1.0 - tc) * p_start + tc * p_end;
    }

    static void sample_linear_ramp(double p_start, double p_end, double* out, size_t count) noexcept {
        if (!out || count == 0u) return;
        if (count == 1u) {
            out[0] = p_end;
            return;
        }
        const double inv = 1.0 / static_cast<double>(count - 1u);
        for (size_t i = 0; i < count; ++i) {
            out[i] = evaluate_linear_pressure(p_start, p_end, static_cast<double>(i) * inv);
        }
    }

    static constexpr bool is_stylus_device(int32_t device_type) noexcept {
        return device_type == static_cast<int32_t>(ShiftLineDeviceType::Pen) ||
               device_type == static_cast<int32_t>(ShiftLineDeviceType::Eraser);
    }

    static double sanitize_stylus_pressure(double raw) noexcept {
        if (!std::isfinite(raw) || raw <= 0.0) return 0.0;
        return std::clamp(raw, kMinStylusPressure, kMaxStylusPressure);
    }

    static double pct_to_pressure(uint32_t pct) noexcept {
        const uint32_t clamped = std::clamp(pct, kMinPressurePct, kMaxPressurePct);
        return static_cast<double>(clamped) * 0.01;
    }

    static void normalize_pressure_bounds(double min_pressure, double max_pressure,
                                          double& out_lo, double& out_hi) noexcept {
        double lo = std::isfinite(min_pressure)
                        ? std::clamp(min_pressure, kMinStylusPressure, kMaxStylusPressure)
                        : kMinStylusPressure;
        double hi = std::isfinite(max_pressure)
                        ? std::clamp(max_pressure, kMinStylusPressure, kMaxStylusPressure)
                        : kMaxStylusPressure;
        if (lo > hi) {
            std::swap(lo, hi);
        }
        out_lo = lo;
        out_hi = hi;
    }

    static double clamp_stylus_pressure_to_bounds(double pressure,
                                                  double min_pressure,
                                                  double max_pressure) noexcept {
        double lo = kMinStylusPressure;
        double hi = kMaxStylusPressure;
        normalize_pressure_bounds(min_pressure, max_pressure, lo, hi);
        if (!std::isfinite(pressure) || pressure <= 0.0) return lo;
        return std::clamp(pressure, lo, hi);
    }

    // ------------------------------------------------------------------------
    // Angle snap (hold Ctrl/Alt while placing a Shift-Line Point B)
    // ------------------------------------------------------------------------
    static constexpr uint32_t clamp_snap_deg_x10(uint32_t deg_x10) noexcept {
        return deg_x10 < kMinSnapDegX10 ? kMinSnapDegX10 : (deg_x10 > kMaxSnapDegX10 ? kMaxSnapDegX10 : deg_x10);
    }

    static constexpr uint32_t snap_mod_mask_bit(uint32_t snap_mod) noexcept {
        return snap_mod == kSnapModAlt ? ShiftLineCspOffsets::kModMaskAlt : ShiftLineCspOffsets::kModMaskCtrl;
    }

    static constexpr int snap_mod_vk(uint32_t snap_mod) noexcept {
        return snap_mod == kSnapModAlt ? VK_MENU : VK_CONTROL;
    }

    // Rotates (bx, by) about (ax, ay) onto the nearest multiple of deg_x10/10 degrees, preserving
    // the exact A->B distance. Cardinal directions use exact unit vectors (no 6e-17 cos residue).
    // Zero-length (r < 1e-6) collapses to (ax, ay). Returns false (out = b) on non-finite input.
    static bool snap_point_to_angle(double ax, double ay, double bx, double by, uint32_t deg_x10,
                                    double& out_x, double& out_y) noexcept {
        out_x = bx;
        out_y = by;
        if (!std::isfinite(ax) || !std::isfinite(ay) || !std::isfinite(bx) || !std::isfinite(by)) {
            return false;
        }
        const double dx = bx - ax;
        const double dy = by - ay;
        const double r  = std::hypot(dx, dy);
        if (!(r >= kSnapMinRadius)) {
            out_x = ax;
            out_y = ay;
            return true;
        }
        constexpr double kPi = 3.14159265358979323846;
        const int64_t inc       = static_cast<int64_t>(clamp_snap_deg_x10(deg_x10));
        const double  theta_x10 = std::atan2(dy, dx) * (1800.0 / kPi); // tenths of a degree, [-1800, 1800]
        const int64_t k         = static_cast<int64_t>(std::llround(theta_x10 / static_cast<double>(inc)));
        const int64_t snapped   = ((k * inc) % 3600 + 3600) % 3600;    // [0, 3600)
        double ux = 1.0, uy = 0.0;
        switch (snapped) {
            case 0:    ux =  1.0; uy =  0.0; break;
            case 900:  ux =  0.0; uy =  1.0; break;
            case 1800: ux = -1.0; uy =  0.0; break;
            case 2700: ux =  0.0; uy = -1.0; break;
            default: {
                const double rad = static_cast<double>(snapped) * (kPi / 1800.0);
                ux = std::cos(rad);
                uy = std::sin(rad);
                break;
            }
        }
        out_x = ax + r * ux;
        out_y = ay + r * uy;
        return true;
    }

    // CSP resolves temporary tools (Ctrl = Object, Ctrl+Shift = Select Layer, Alt = Eyedropper)
    // in PWModifierKeyTable from modifier_mask, NOT via ToolCtx::IsModifierActive (the brush tool
    // only ever queries logical ids 0x64 and 0x1 there). While Shift-Line angle snap is enabled,
    // the exact Shift+<snap key> combo on a PWBrushTool is rewritten to plain Shift so CSP keeps
    // the brush in straight-line mode; the engine reads the physical snap key itself.
    static uint32_t rewrite_snap_modifier_mask(uint32_t modifier_mask, bool is_brush_tool,
                                               const ShiftLinePressureConfig& cfg) noexcept {
        if (!cfg.enabled || !cfg.angle_snap || !is_brush_tool) return modifier_mask;
        const uint32_t combo = ShiftLineCspOffsets::kModMaskShift | snap_mod_mask_bit(cfg.snap_mod);
        return (modifier_mask == combo) ? ShiftLineCspOffsets::kModMaskShift : modifier_mask;
    }

    static bool default_key_down(int vk) noexcept {
        return (static_cast<uint16_t>(GetAsyncKeyState(vk)) & 0x8000u) != 0u;
    }

    // Test hook: nullptr restores the live GetAsyncKeyState query.
    void set_key_query_for_test(KeyDownQueryFn fn) noexcept {
        key_query_.store(fn ? fn : &ShiftLinePressureEngine::default_key_down, std::memory_order_release);
    }

    bool is_snap_key_down(const ShiftLinePressureConfig& cfg) const noexcept {
        const KeyDownQueryFn fn = key_query_.load(std::memory_order_acquire);
        return fn ? fn(snap_mod_vk(cfg.snap_mod)) : false;
    }

    // Immediate (non-deferred) Shift-Line angle snap for Mouse clicks (device_type == 1) and any
    // non-deferred brush MouseDown where Shift straight-line and PrevPts[0] are active.
    bool try_prepare_immediate_angle_snap(
        void*                          brush_tool,
        const void*                    mouse_event,
        const ShiftLinePressureConfig& cfg,
        ShiftLineMouseEventPatch*      out_patch
    ) noexcept {
        if (!out_patch || !cfg.enabled || !cfg.angle_snap || !brush_tool || !mouse_event) {
            return false;
        }
        if (!is_snap_key_down(cfg)) {
            return false;
        }
        ShiftLineMouseEventFull full{};
        if (!detail::read_csp_mouse_event_full_seh(mouse_event, &full)) {
            return false;
        }
        if (full.patch.is_preview != 0 || !full.tool_ctx || !full.canvas_model) {
            return false;
        }
        if (!std::isfinite(full.patch.x) || !std::isfinite(full.patch.y)) {
            return false;
        }
        if (!detail::is_csp_brush_mode_plain_seh(brush_tool)) {
            return false;
        }
        if (!detail::is_csp_shift_line_modifier_active_seh(full.tool_ctx)) {
            return false;
        }
        double ax = 0.0, ay = 0.0;
        if (!detail::read_csp_prev_pt0_seh(full.canvas_model, &ax, &ay)) {
            return false;
        }
        double sx = full.patch.x, sy = full.patch.y;
        if (!snap_point_to_angle(ax, ay, full.patch.x, full.patch.y, cfg.snap_deg_x10, sx, sy)) {
            return false;
        }
        *out_patch   = full.patch;
        out_patch->x = sx;
        out_patch->y = sy;
        angle_snaps_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    bool try_get_deferred_anchor_for(const void* brush_tool, const void* canvas_model,
                                     double* out_x, double* out_y) noexcept {
        if (!deferred_active_.load(std::memory_order_acquire)) return false;
        bool found = false;
        AcquireSRWLockShared(&lock_);
        if (deferred_.active &&
            (!brush_tool || deferred_.tool_self == brush_tool) &&
            (!canvas_model || deferred_.canvas_model == canvas_model)) {
            if (out_x) *out_x = deferred_.anchor_patch.x;
            if (out_y) *out_y = deferred_.anchor_patch.y;
            found = true;
        }
        ReleaseSRWLockShared(&lock_);
        return found;
    }

    // Issue #107: PWBrushTool::UpdateStraightLinePreview (0x2FF8820) detour.
    // Snaps [ev+0x80/+0x88] about PrevPts[0] in unoffset canvas space (matching commit math
    // byte-for-byte) and restores [ev+0x80/+0x88] unconditionally on exit so CSP's cached raw
    // cursor never drifts. Off / Stock Mode = pure passthrough.
    void detour_csp_update_straight_line_preview(
        UpdateStraightLinePreviewFn    orig,
        void*                          brush_tool,
        void*                          mouse_event,
        const ShiftLinePressureConfig& cfg
    ) noexcept {
        if (!orig) return;
        if (!cfg.enabled || !cfg.angle_snap) {
            last_preview_snapped_.store(false, std::memory_order_release);
            orig(brush_tool, mouse_event);
            return;
        }

        ShiftLineMouseSample s{};
        if (!detail::read_csp_mouse_event_seh(mouse_event, &s) ||
            s.is_preview != 0 || !s.canvas_model ||
            !std::isfinite(s.x) || !std::isfinite(s.y)) {
            last_preview_snapped_.store(false, std::memory_order_release);
            orig(brush_tool, mouse_event);
            return;
        }

        double base_x = s.x;
        double base_y = s.y;
        const bool using_deferred = try_get_deferred_anchor_for(brush_tool, s.canvas_model, &base_x, &base_y);
        const uint32_t deg = clamp_snap_deg_x10(cfg.snap_deg_x10);
        if (is_snap_key_down(cfg)) {
            double ax = 0.0, ay = 0.0;
            if (detail::read_csp_prev_pt0_seh(s.canvas_model, &ax, &ay)) {
                double sx = base_x, sy = base_y;
                if (snap_point_to_angle(ax, ay, base_x, base_y, deg, sx, sy)) {
                    ScopedMouseEventXYPatch xy_guard(mouse_event, sx, sy);
                    last_preview_snapped_.store(true, std::memory_order_release);
                    last_preview_deg_x10_.store(deg, std::memory_order_release);
                    preview_snaps_.fetch_add(1u, std::memory_order_relaxed);
                    orig(brush_tool, mouse_event);
                    return;
                }
            }
        }

        last_preview_snapped_.store(false, std::memory_order_release);
        if (using_deferred) {
            ScopedMouseEventXYPatch xy_guard(mouse_event, base_x, base_y);
            orig(brush_tool, mouse_event);
            return;
        }
        orig(brush_tool, mouse_event);
    }

    // Issue #107: Stationary-cursor snap-key edge check invoked post-call from
    // PWToolManager::UpdateCursor (0x2B1C510). Fast-path is a single relaxed atomic compare.
    bool should_refresh_preview_on_cursor_update(
        void*                          tool_mgr,
        const void*                    mouse_event,
        void*                          active_tool,
        const ShiftLinePressureConfig& cfg
    ) noexcept {
        const bool     want_snap   = cfg.enabled && cfg.angle_snap && is_snap_key_down(cfg);
        const uint32_t want_deg    = clamp_snap_deg_x10(cfg.snap_deg_x10);
        const bool     was_snapped = last_preview_snapped_.load(std::memory_order_acquire);
        const uint32_t was_deg     = last_preview_deg_x10_.load(std::memory_order_relaxed);
        if (want_snap == was_snapped && (!want_snap || want_deg == was_deg)) {
            return false;
        }
        if (preview_refresh_tid_.load(std::memory_order_acquire) == GetCurrentThreadId()) {
            return false;
        }
        if (!tool_mgr || !mouse_event || !active_tool) return false;
        if (!detail::is_csp_brush_preview_visible_seh(active_tool)) return false;

        ShiftLineMouseEventFull full{};
        if (!detail::read_csp_mouse_event_full_seh(mouse_event, &full)) return false;
        if (full.tool_ctx != tool_mgr || !full.canvas_view || !full.canvas_model ||
            full.patch.is_preview != 0 || !std::isfinite(full.patch.x) || !std::isfinite(full.patch.y)) {
            return false;
        }
        if (!detail::is_csp_shift_line_modifier_active_seh(tool_mgr) &&
            !try_get_deferred_anchor_for(active_tool, full.canvas_model, nullptr, nullptr)) {
            return false;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Raw-value event tracking API (used by both CSP wrappers and unit tests)
    // ------------------------------------------------------------------------
    void on_mouse_down(
        const ShiftLineMouseSample& sample,
        ShiftLinePrevPtQuery        prev_pt_query = ShiftLinePrevPtQuery::Unchecked,
        double                      prev_pt_x     = 0.0,
        double                      prev_pt_y     = 0.0
    ) noexcept {
        if (sample.is_preview != 0) return;

        last_preview_snapped_.store(false, std::memory_order_release);
        bool coord_fb = false;
        AcquireSRWLockExclusive(&lock_);
        pending_commit_ = PendingCommit{};

        OriginState pre_origin{};
        if (sample.canvas_model) {
            if (CanvasSlot* slot = find_canvas_slot_mut_locked(sample.canvas_model)) {
                if (prev_pt_query == ShiftLinePrevPtQuery::Absent) {
                    slot->has_prev    = false;
                    slot->has_prev_xy = false;
                } else if (prev_pt_query == ShiftLinePrevPtQuery::Present &&
                           std::isfinite(prev_pt_x) && std::isfinite(prev_pt_y)) {
                    if (slot->has_prev && (!slot->has_prev_xy || coords_match(prev_pt_x, prev_pt_y, slot->prev_x, slot->prev_y))) {
                        slot->has_prev_xy = true;
                        slot->prev_x      = prev_pt_x;
                        slot->prev_y      = prev_pt_y;
                        pre_origin        = snapshot_slot_origin_locked(*slot);
                    } else if (const CoordOriginEntry* ce = find_coord_origin_locked(*slot, prev_pt_x, prev_pt_y)) {
                        OriginState synced{};
                        synced.valid     = true;
                        synced.has_xy    = true;
                        synced.is_stylus = ce->is_stylus;
                        synced.x         = prev_pt_x;
                        synced.y         = prev_pt_y;
                        synced.pressure  = ce->pressure;
                        apply_origin_to_slot_locked(*slot, synced);
                        pre_origin = synced;
                        coord_fb   = true;
                    } else {
                        slot->has_prev    = false;
                        slot->has_prev_xy = false;
                    }
                } else {
                    pre_origin = snapshot_slot_origin_locked(*slot);
                }
            }
        }

        active_stroke_                       = ActiveStroke{};
        active_stroke_.active                = true;
        active_stroke_.canvas_model          = sample.canvas_model;
        active_stroke_.device_type           = sample.device_type;
        active_stroke_.is_stylus             = is_stylus_device(sample.device_type);
        active_stroke_.down_pressure_raw     = std::isfinite(sample.pressure) ? sample.pressure : 0.0;
        active_stroke_.down_pressure_clamped = active_stroke_.is_stylus
                                                   ? sanitize_stylus_pressure(sample.pressure)
                                                   : 1.0;
        active_stroke_.peak_pressure         = active_stroke_.down_pressure_clamped;
        active_stroke_.last_x                = sample.x;
        active_stroke_.last_y                = sample.y;
        active_stroke_.has_last_xy           = std::isfinite(sample.x) && std::isfinite(sample.y);
        active_stroke_.pre_origin            = pre_origin;
        active_stroke_.has_live_pre_xy       = (prev_pt_query == ShiftLinePrevPtQuery::Present &&
                                                std::isfinite(prev_pt_x) && std::isfinite(prev_pt_y));
        active_stroke_.live_pre_x            = prev_pt_x;
        active_stroke_.live_pre_y            = prev_pt_y;
        push_sample_locked(active_stroke_.is_stylus ? std::clamp(active_stroke_.down_pressure_raw, 0.0, 1.0) : 1.0,
                           sample.timestamp_ms);
        ReleaseSRWLockExclusive(&lock_);

        if (coord_fb) {
            coord_fallbacks_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void on_mouse_down_end() noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (active_stroke_.active && active_stroke_.shift_line_triggered && active_stroke_.canvas_model) {
            // Proactively store Point B's settled pressure right after MouseDown's
            // symmetry loop completes, so chained Shift+Clicks always have C0 vertex
            // continuity even if a MouseUp is ever dropped or reordered.
            store_canvas_prev_locked(
                active_stroke_.canvas_model,
                active_stroke_.shift_end_pressure,
                active_stroke_.shift_end_is_stylus
            );
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void on_mouse_drag(const ShiftLineMouseSample& sample) noexcept {
        if (sample.is_preview != 0) return;

        AcquireSRWLockExclusive(&lock_);
        if (!active_stroke_.active) {
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
        if (sample.canvas_model && active_stroke_.canvas_model &&
            sample.canvas_model != active_stroke_.canvas_model) {
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
        if (std::isfinite(sample.x) && std::isfinite(sample.y)) {
            if (active_stroke_.has_last_xy) {
                const double dx = sample.x - active_stroke_.last_x;
                const double dy = sample.y - active_stroke_.last_y;
                active_stroke_.total_dist_px += std::hypot(dx, dy);
            }
            active_stroke_.last_x      = sample.x;
            active_stroke_.last_y      = sample.y;
            active_stroke_.has_last_xy = true;
        }
        if (is_stylus_device(sample.device_type)) {
            active_stroke_.is_stylus   = true;
            active_stroke_.device_type = sample.device_type;
        }
        const double raw_p = std::isfinite(sample.pressure) ? std::clamp(sample.pressure, 0.0, 1.0) : 0.0;
        const double sample_p = active_stroke_.is_stylus ? raw_p : 1.0;
        if (active_stroke_.is_stylus && sample_p > active_stroke_.peak_pressure) {
            active_stroke_.peak_pressure = sample_p;
        }
        push_sample_locked(sample_p, sample.timestamp_ms);
        ReleaseSRWLockExclusive(&lock_);
    }

    void on_mouse_up(const ShiftLineMouseSample& sample) noexcept {
        if (sample.is_preview != 0) return;

        bool filtered_tail = false;
        AcquireSRWLockExclusive(&lock_);
        if (active_stroke_.active) {
            const void* canvas = active_stroke_.canvas_model ? active_stroke_.canvas_model : sample.canvas_model;
            if (std::isfinite(sample.x) && std::isfinite(sample.y) && active_stroke_.has_last_xy) {
                const double dx = sample.x - active_stroke_.last_x;
                const double dy = sample.y - active_stroke_.last_y;
                active_stroke_.total_dist_px += std::hypot(dx, dy);
                active_stroke_.last_x = sample.x;
                active_stroke_.last_y = sample.y;
            }

            double settled = 1.0;
            bool   settled_stylus = false;
            if (active_stroke_.is_stylus) {
                const double raw_up = std::isfinite(sample.pressure) ? std::clamp(sample.pressure, 0.0, 1.0) : 0.0;
                if (raw_up > active_stroke_.peak_pressure) {
                    active_stroke_.peak_pressure = raw_up;
                }
                push_sample_locked(raw_up, sample.timestamp_ms);

                if (active_stroke_.shift_line_triggered && active_stroke_.total_dist_px < kTapDistThresholdPx) {
                    // Stationary Shift+Click: carry exact painted Point B pressure for C0 vertex continuity.
                    settled = active_stroke_.shift_end_pressure;
                } else if (!active_stroke_.shift_line_triggered && active_stroke_.total_dist_px < kTapDistThresholdPx) {
                    // Stationary non-Shift stylus tap at Point A: match the rendered dot's peak pressure.
                    settled = (active_stroke_.peak_pressure > 0.0)
                                  ? std::clamp(active_stroke_.peak_pressure, kMinStylusPressure, kMaxStylusPressure)
                                  : 1.0;
                    if (raw_up <= kNearZeroPressure && settled > kNearZeroPressure) {
                        filtered_tail = true;
                    }
                } else {
                    // Freehand stroke (or Shift+Click followed by freehand drag): apply pen-lift tail filter.
                    settled = compute_settled_end_pressure_locked(filtered_tail);
                }
                settled_stylus = true;
                if (canvas) {
                    store_canvas_prev_locked(canvas, settled, true);
                }
            } else {
                // Mouse / Touch stroke: record 1.0 stock weight.
                settled        = 1.0;
                settled_stylus = false;
                if (canvas) {
                    store_canvas_prev_locked(canvas, 1.0, false);
                }
            }

            pending_commit_                 = PendingCommit{};
            pending_commit_.active          = (canvas != nullptr);
            pending_commit_.canvas_model    = canvas;
            pending_commit_.pre_origin      = active_stroke_.pre_origin;
            pending_commit_.settled_p       = settled;
            pending_commit_.settled_stylus  = settled_stylus;
            pending_commit_.has_live_pre_xy = active_stroke_.has_live_pre_xy;
            pending_commit_.live_pre_x      = active_stroke_.live_pre_x;
            pending_commit_.live_pre_y      = active_stroke_.live_pre_y;
            active_stroke_.active = false;
        }
        ReleaseSRWLockExclusive(&lock_);

        if (filtered_tail) {
            lift_tail_filtered_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Called from detour_undo_notify_single (inside PWBrushTool::MouseUp -> FinishStroke,
    // BEFORE SetPrevPts updates PrevPts[0]). CSP 5.2.1.0 verified merged polarity:
    //   merged == 0 -> merged into existing top PWDoCommand (UndoDelayInterval)
    //   merged != 0 -> pushed as a new PWDoCommand on the undo stack
    void on_undo_notify_single(
        const void* canvas_model,
        int32_t     op_type,
        int32_t     merged,
        const void* action_ptr
    ) noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (op_type == 0) {
            if (canvas_model) {
                if (CanvasSlot* slot = find_canvas_slot_mut_locked(canvas_model)) {
                    if (slot->history) {
                        for (auto& e : slot->history->action_ring) e = ActionOriginEntry{};
                        slot->history->action_head = 0u;
                    }
                }
            }
            pending_commit_.action_ptr    = nullptr;
            pending_commit_.action_is_new = false;
        } else if (op_type == 1 || op_type == 2) {
            if (pending_commit_.active &&
                (!canvas_model || !pending_commit_.canvas_model || pending_commit_.canvas_model == canvas_model)) {
                pending_commit_.action_ptr    = action_ptr;
                pending_commit_.action_is_new = (merged != 0);
            } else if (action_ptr != nullptr && merged != 0 && canvas_model != nullptr) {
                // Brand-new non-brush command pushed: evict any stale entry reusing this PWDoCommand*.
                if (CanvasSlot* slot = find_canvas_slot_mut_locked(canvas_model)) {
                    if (slot->history) {
                        for (auto& e : slot->history->action_ring) {
                            if (e.action_ptr == action_ptr) e = ActionOriginEntry{};
                        }
                    }
                }
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    // Called immediately AFTER g_orig_brush_mouse_up returns (when both NotifySingle and
    // PWCanvasModel::SetPrevPts have completed). Links the committed PWDoCommand* and
    // finalized PrevPts[0] coordinate with the pre/post origin pressures, or reverts if
    // the stroke was a locked/hidden-layer no-op.
    void on_mouse_up_post(
        const void*          canvas_model,
        ShiftLinePrevPtQuery post_pt_query = ShiftLinePrevPtQuery::Unchecked,
        double               post_pt_x     = 0.0,
        double               post_pt_y     = 0.0
    ) noexcept {
        AcquireSRWLockExclusive(&lock_);
        if (!pending_commit_.active) {
            ReleaseSRWLockExclusive(&lock_);
            return;
        }
        const PendingCommit pc = pending_commit_;
        pending_commit_ = PendingCommit{};

        const void* cm = pc.canvas_model ? pc.canvas_model : canvas_model;
        if (cm) {
            const bool post_has_xy = (post_pt_query == ShiftLinePrevPtQuery::Present &&
                                      std::isfinite(post_pt_x) && std::isfinite(post_pt_y));
            const bool post_unchanged =
                (post_pt_query == ShiftLinePrevPtQuery::Absent) ||
                (post_has_xy && pc.has_live_pre_xy &&
                 coords_match(post_pt_x, post_pt_y, pc.live_pre_x, pc.live_pre_y));

            if (pc.action_ptr == nullptr && post_pt_query != ShiftLinePrevPtQuery::Unchecked && post_unchanged) {
                // Locked / hidden / cancelled layer no-op: restore pre-stroke origin cleanly.
                if (CanvasSlot* slot = find_canvas_slot_mut_locked(cm)) {
                    apply_origin_to_slot_locked(*slot, pc.pre_origin);
                }
                ReleaseSRWLockExclusive(&lock_);
                return;
            }

            CanvasSlot* slot = get_or_alloc_canvas_slot_locked(cm);
            if (slot) {
                OriginState post_origin{};
                post_origin.valid     = true;
                post_origin.has_xy    = post_has_xy;
                post_origin.is_stylus = pc.settled_stylus;
                post_origin.x         = post_has_xy ? post_pt_x : 0.0;
                post_origin.y         = post_has_xy ? post_pt_y : 0.0;
                post_origin.pressure  = std::isfinite(pc.settled_p)
                                            ? std::clamp(pc.settled_p, kMinStylusPressure, kMaxStylusPressure)
                                            : 1.0;

                apply_origin_to_slot_locked(*slot, post_origin);
                if (CanvasOriginHistory* h = ensure_history_locked(*slot)) {
                    if (post_origin.has_xy) {
                        record_coord_origin_locked(*slot, *h, post_origin.x, post_origin.y,
                                                   post_origin.pressure, post_origin.is_stylus);
                    }
                    if (pc.action_ptr != nullptr) {
                        record_action_origin_locked(*slot, *h, pc.action_ptr, pc.action_is_new,
                                                    pc.pre_origin, post_origin);
                    }
                }
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    // Called from detour_undo_notify_batch AFTER CSP's PWBrushOriginDoCommand::Undo/Redo
    // has already restored [PWCanvasModel + 0x2D8] (PrevPts[0]).
    //   op_type == 3 -> Undo (Ctrl+Z)
    //   op_type == 4 -> Redo (Ctrl+Y)
    void on_undo_notify_batch(
        const void*          canvas_model,
        int32_t              op_type,
        const void* const*   action_ptrs,
        size_t               action_count,
        ShiftLinePrevPtQuery live_pt_query = ShiftLinePrevPtQuery::Unchecked,
        double               live_pt_x     = 0.0,
        double               live_pt_y     = 0.0
    ) noexcept {
        if (!canvas_model || (op_type != 3 && op_type != 4)) return;

        bool did_restore = false;
        bool did_coord   = false;
        AcquireSRWLockExclusive(&lock_);
        CanvasSlot* slot = find_canvas_slot_mut_locked(canvas_model);
        if (slot) {
            const bool live_has_xy = (live_pt_query == ShiftLinePrevPtQuery::Present &&
                                      std::isfinite(live_pt_x) && std::isfinite(live_pt_y));

            // Scan backwards: vec_actions[N-1] is the final command executed in the batch.
            const ActionOriginEntry* matched = nullptr;
            if (action_ptrs && action_count > 0u && slot->history) {
                for (size_t i = action_count; i > 0u; --i) {
                    const void* ptr = action_ptrs[i - 1u];
                    if (!ptr) continue;
                    if (const ActionOriginEntry* e = find_action_origin_locked(*slot, ptr)) {
                        matched = e;
                        break;
                    }
                }
            }

            if (matched != nullptr) {
                const OriginState target = (op_type == 3) ? matched->before : matched->after;
                if (live_pt_query == ShiftLinePrevPtQuery::Absent) {
                    slot->has_prev    = false;
                    slot->has_prev_xy = false;
                    did_restore       = true;
                } else if (live_has_xy) {
                    if (target.valid && (!target.has_xy || coords_match(live_pt_x, live_pt_y, target.x, target.y))) {
                        OriginState applied = target;
                        applied.has_xy = true;
                        applied.x      = live_pt_x;
                        applied.y      = live_pt_y;
                        apply_origin_to_slot_locked(*slot, applied);
                        did_restore = true;
                    } else if (const CoordOriginEntry* ce = find_coord_origin_locked(*slot, live_pt_x, live_pt_y)) {
                        OriginState applied{};
                        applied.valid     = true;
                        applied.has_xy    = true;
                        applied.is_stylus = ce->is_stylus;
                        applied.x         = live_pt_x;
                        applied.y         = live_pt_y;
                        applied.pressure  = ce->pressure;
                        apply_origin_to_slot_locked(*slot, applied);
                        did_restore = true;
                        did_coord   = true;
                    } else {
                        slot->has_prev    = false;
                        slot->has_prev_xy = false;
                        did_restore       = true;
                    }
                } else {
                    // Unchecked (synthetic headless test without live PrevPts)
                    apply_origin_to_slot_locked(*slot, target);
                    did_restore = true;
                }
            } else {
                // No action match (non-brush undo, Redo Recovery splice, or >256 evicted history).
                if (live_pt_query == ShiftLinePrevPtQuery::Absent) {
                    slot->has_prev    = false;
                    slot->has_prev_xy = false;
                    did_restore       = true;
                } else if (live_has_xy) {
                    // If PrevPts[0] didn't move (e.g. non-brush undo like layer visibility), keep slot intact!
                    if (!(slot->has_prev && slot->has_prev_xy &&
                          coords_match(live_pt_x, live_pt_y, slot->prev_x, slot->prev_y))) {
                        if (const CoordOriginEntry* ce = find_coord_origin_locked(*slot, live_pt_x, live_pt_y)) {
                            OriginState applied{};
                            applied.valid     = true;
                            applied.has_xy    = true;
                            applied.is_stylus = ce->is_stylus;
                            applied.x         = live_pt_x;
                            applied.y         = live_pt_y;
                            applied.pressure  = ce->pressure;
                            apply_origin_to_slot_locked(*slot, applied);
                            did_restore = true;
                            did_coord   = true;
                        } else {
                            slot->has_prev    = false;
                            slot->has_prev_xy = false;
                        }
                    }
                }
            }
        }
        ReleaseSRWLockExclusive(&lock_);

        if (did_restore) undo_restores_.fetch_add(1, std::memory_order_relaxed);
        if (did_coord)   coord_fallbacks_.fetch_add(1, std::memory_order_relaxed);
    }

    void on_canvas_model_destroyed(const void* canvas_model) noexcept {
        if (!canvas_model) return;
        AcquireSRWLockExclusive(&lock_);
        if (active_stroke_.active && active_stroke_.canvas_model == canvas_model) {
            active_stroke_.active = false;
        }
        if (pending_commit_.active && pending_commit_.canvas_model == canvas_model) {
            pending_commit_ = PendingCommit{};
        }
        if (deferred_.active && deferred_.canvas_model == canvas_model) {
            deferred_ = DeferredShiftPress{};
            lose_press(LostPressCause::CanvasClosed, /*swallow=*/true);
            deferred_active_.store(false, std::memory_order_release);
        }
        for (auto& slot : canvas_slots_) {
            if (slot.canvas_model == canvas_model) {
                slot = CanvasSlot{};
            }
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void abort_active_stroke() noexcept {
        AcquireSRWLockExclusive(&lock_);
        active_stroke_.active = false;
        pending_commit_       = PendingCommit{};
        ReleaseSRWLockExclusive(&lock_);
    }

    // ------------------------------------------------------------------------
    // Deferred Shift+Stylus MouseDown capture (captures real Point B pressure ramp)
    // ------------------------------------------------------------------------
    bool has_deferred() const noexcept {
        return deferred_active_.load(std::memory_order_acquire);
    }

    // Strictly during a deferred Shift+Stylus Point B press, bypass PWInputStabilizer::PushPoint's
    // 10ms packet throttle and Stabilization pressure averaging (0x1B7EE30) for live MOVE packets
    // (ev_type == 1, pressure > 0, arg6_stab_flag == 0, enable_throttle != 0, out_smoothed+0x24 == 0).
    // Never bypasses DOWN (2), UP (3), zero-pressure PenUp transitions (0x1B7E820), or stabilizer
    // drain/flush loops (0x1B7FAA3 / 0x1B801BF / 0x1B80655 / 0x1B7FFE2).
    bool should_bypass_stabilizer_for_deferred_move(
        const int32_t* inout_ev_type,
        double         pressure,
        int32_t        arg6_stab_flag,
        int32_t        enable_throttle,
        const void*    out_smoothed,
        bool           enabled
    ) const noexcept {
        if (!enabled || !deferred_active_.load(std::memory_order_acquire)) {
            return false;
        }
        if (arg6_stab_flag != 0 || enable_throttle == 0) {
            return false;
        }
        if (!inout_ev_type || !std::isfinite(pressure) || pressure <= 0.0) {
            return false;
        }
        int32_t ev_type = 0;
        if (!detail::read_int32_seh(inout_ev_type, &ev_type) || ev_type != 1) {
            return false;
        }
        if (out_smoothed) {
            int32_t is_flush = 0;
            if (!detail::read_int32_offset_seh(
                    out_smoothed, ShiftLineCspOffsets::kStabOutIsFlush, &is_flush) ||
                is_flush != 0) {
                return false;
            }
        }
        return true;
    }

    // Drops the held-back press. The pen may still be down and captured, so its drags and its MouseUp are
    // swallowed from here on. Nothing held back: nothing changes.
    bool cancel_deferred(LostPressCause cause = LostPressCause::SettingsChanged) noexcept {
        if (!deferred_active_.load(std::memory_order_acquire)) {
            return false;
        }
        bool was_active = false;
        AcquireSRWLockExclusive(&lock_);
        if (deferred_.active) {
            deferred_  = DeferredShiftPress{};
            was_active = true;
            lose_press(cause, /*swallow=*/true);
        }
        deferred_active_.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        if (was_active) {
            deferred_cancels_.fetch_add(1, std::memory_order_relaxed);
        }
        return was_active;
    }

    // Returns true iff this MouseDown should be deferred (caller writes *out_handled = 1
    // and skips g_orig_brush_mouse_down until MouseUp or drag-threshold commit).
    bool try_begin_deferred_shift_down(
        void*       brush_tool,
        const void* mouse_event,
        double      screen_x,
        double      screen_y,
        bool        enabled
    ) noexcept {
        // Any stale deferred press from a lost MouseUp (e.g. Alt+Tab) is discarded first.
        if (deferred_active_.load(std::memory_order_acquire)) {
            cancel_deferred(LostPressCause::NoMouseUp);
        }
        swallow_until_up_.store(0u, std::memory_order_release); // a new press starts clean
        auto note_rej = [&](uint32_t bit) noexcept -> bool {
            last_down_defer_rej_.store(bit, std::memory_order_relaxed);
            return false;
        };
        if (!enabled || !brush_tool || !mouse_event) {
            return note_rej(0x01u);
        }

        ShiftLineMouseEventFull full{};
        if (!detail::read_csp_mouse_event_full_seh(mouse_event, &full)) {
            return note_rej(0x02u);
        }
        if (!full.tool_ctx || !full.canvas_view || !full.canvas_model) {
            return note_rej(0x02u);
        }
        if (full.patch.is_preview != 0) {
            return note_rej(0x04u);
        }
        if (!is_stylus_device(full.patch.device_type)) {
            return note_rej(0x08u);
        }
        if (!std::isfinite(full.patch.x) || !std::isfinite(full.patch.y)) {
            return note_rej(0x10u);
        }
        int32_t tmode = 0, tflag = 0;
        if (!detail::is_csp_brush_mode_plain_seh(brush_tool, &tmode, &tflag)) {
            last_rej_tool_mode_.store(tmode, std::memory_order_relaxed);
            last_rej_tool_flag_.store(tflag, std::memory_order_relaxed);
            return note_rej(0x20u);
        }
        if (!detail::is_csp_shift_line_modifier_active_seh(full.tool_ctx)) {
            return note_rej(0x40u);
        }
        if (!detail::has_csp_prev_pts_seh(full.canvas_model)) {
            return note_rej(0x80u);
        }

        const double raw_p = std::isfinite(full.patch.pressure)
                                 ? std::clamp(full.patch.pressure, 0.0, 1.0)
                                 : 0.0;
        double ax = 0.0, ay = 0.0;
        const bool has_a = detail::read_csp_prev_pt0_seh(full.canvas_model, &ax, &ay);

        last_down_defer_rej_.store(0u, std::memory_order_relaxed);
        AcquireSRWLockExclusive(&lock_);
        deferred_                 = DeferredShiftPress{};
        deferred_.active          = true;
        deferred_.tool_self       = brush_tool;
        deferred_.tool_ctx        = full.tool_ctx;
        deferred_.canvas_model    = full.canvas_model;
        deferred_.anchor_patch    = full.patch;
        deferred_.peak_pressure   = raw_p;
        deferred_.peak_tilt_a     = full.patch.tilt_a;
        deferred_.peak_tilt_b     = full.patch.tilt_b;
        deferred_.peak_rotation   = full.patch.rotation;
        deferred_.anchor_screen_x = screen_x;
        deferred_.anchor_screen_y = screen_y;
        deferred_.has_point_a     = has_a;
        deferred_.point_a_x       = ax;
        deferred_.point_a_y       = ay;
        deferred_active_.store(true, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        last_held_ms_.store(GetTickCount64(), std::memory_order_relaxed);
        return true;
    }

    DeferredDragAction on_csp_deferred_drag(
        void*                          brush_tool,
        const void*                    mouse_event,
        double                         screen_x,
        double                         screen_y,
        double                         drag_threshold_px,
        const ShiftLinePressureConfig& cfg,
        ShiftLineDeferredCommit*       out_commit
    ) noexcept {
        if (out_commit) *out_commit = ShiftLineDeferredCommit{};
        if (!deferred_active_.load(std::memory_order_acquire)) {
            return DeferredDragAction::NotDeferred;
        }
        if (!cfg.enabled) {
            cancel_deferred();
            return DeferredDragAction::CancelledSwallow;
        }

        ShiftLineMouseEventFull full{};
        if (!detail::read_csp_mouse_event_full_seh(mouse_event, &full)) {
            return DeferredDragAction::Swallow;
        }
        if (full.patch.is_preview != 0) {
            return DeferredDragAction::Swallow;
        }

        bool cancelled_mismatch = false;
        bool committed          = false;
        bool sampled_pkt        = false;
        ShiftLineDeferredCommit commit{};

        AcquireSRWLockExclusive(&lock_);
        if (!deferred_.active) {
            ReleaseSRWLockExclusive(&lock_);
            return DeferredDragAction::NotDeferred;
        }
        if (deferred_.tool_self != brush_tool ||
            (full.canvas_model && deferred_.canvas_model != full.canvas_model)) {
            lose_press(deferred_.tool_self != brush_tool ? LostPressCause::OtherTool : LostPressCause::OtherCanvas,
                       /*swallow=*/true);
            deferred_ = DeferredShiftPress{};
            deferred_active_.store(false, std::memory_order_release);
            cancelled_mismatch = true;
        } else {
            sampled_pkt = true;
            const double raw_p = std::isfinite(full.patch.pressure)
                                     ? std::clamp(full.patch.pressure, 0.0, 1.0)
                                     : 0.0;
            if (raw_p > deferred_.peak_pressure) {
                deferred_.peak_pressure = raw_p;
                deferred_.peak_tilt_a   = full.patch.tilt_a;
                deferred_.peak_tilt_b   = full.patch.tilt_b;
                deferred_.peak_rotation = full.patch.rotation;
            }

            const double thresh = (std::isfinite(drag_threshold_px) && drag_threshold_px > 0.0)
                                      ? drag_threshold_px
                                      : kDeferredDragCommitScreenPx;
            const double dist = (std::isfinite(screen_x) && std::isfinite(screen_y) &&
                                 std::isfinite(deferred_.anchor_screen_x) &&
                                 std::isfinite(deferred_.anchor_screen_y))
                                    ? std::hypot(screen_x - deferred_.anchor_screen_x,
                                                 screen_y - deferred_.anchor_screen_y)
                                    : 0.0;

            if (dist >= thresh) {
                commit = build_deferred_commit_locked(cfg, /*is_drag_commit=*/true);
                deferred_ = DeferredShiftPress{};
                deferred_active_.store(false, std::memory_order_release);
                committed = true;
            }
        }
        ReleaseSRWLockExclusive(&lock_);

        if (sampled_pkt) {
            deferred_peak_samples_.fetch_add(1, std::memory_order_relaxed);
        }

        if (cancelled_mismatch) {
            deferred_cancels_.fetch_add(1, std::memory_order_relaxed);
            return DeferredDragAction::CancelledSwallow;
        }
        if (committed) {
            deferred_drag_commits_.fetch_add(1, std::memory_order_relaxed);
            if (commit.angle_snapped) angle_snaps_.fetch_add(1, std::memory_order_relaxed);
            if (out_commit) *out_commit = commit;
            return DeferredDragAction::CommitAndForward;
        }
        return DeferredDragAction::Swallow;
    }

    DeferredUpAction on_csp_deferred_up(
        void*                          brush_tool,
        const void*                    mouse_event,
        const ShiftLinePressureConfig& cfg,
        ShiftLineDeferredCommit*       out_commit
    ) noexcept {
        if (out_commit) *out_commit = ShiftLineDeferredCommit{};
        if (!deferred_active_.load(std::memory_order_acquire)) {
            return DeferredUpAction::NotDeferred;
        }
        if (!cfg.enabled) {
            cancel_deferred();
            swallow_until_up_.store(0u, std::memory_order_release); // this is the MouseUp
            return DeferredUpAction::CancelledSwallow;
        }

        ShiftLineMouseEventFull full{};
        const bool have_ev = detail::read_csp_mouse_event_full_seh(mouse_event, &full);

        bool mismatched = false;
        bool committed  = false;
        ShiftLineDeferredCommit commit{};

        AcquireSRWLockExclusive(&lock_);
        if (!deferred_.active) {
            ReleaseSRWLockExclusive(&lock_);
            return DeferredUpAction::NotDeferred;
        }
        if (deferred_.tool_self != brush_tool ||
            (have_ev && full.canvas_model && deferred_.canvas_model != full.canvas_model)) {
            lose_press(deferred_.tool_self != brush_tool ? LostPressCause::OtherTool : LostPressCause::OtherCanvas,
                       /*swallow=*/false); // this is the MouseUp
            deferred_ = DeferredShiftPress{};
            deferred_active_.store(false, std::memory_order_release);
            mismatched = true;
        } else {
            if (have_ev && full.patch.is_preview == 0) {
                const double raw_up = std::isfinite(full.patch.pressure)
                                          ? std::clamp(full.patch.pressure, 0.0, 1.0)
                                          : 0.0;
                if (raw_up > deferred_.peak_pressure) {
                    deferred_.peak_pressure = raw_up;
                    deferred_.peak_tilt_a   = full.patch.tilt_a;
                    deferred_.peak_tilt_b   = full.patch.tilt_b;
                    deferred_.peak_rotation = full.patch.rotation;
                }
            }
            commit = build_deferred_commit_locked(cfg, /*is_drag_commit=*/false);
            deferred_ = DeferredShiftPress{};
            deferred_active_.store(false, std::memory_order_release);
            committed = true;
        }
        ReleaseSRWLockExclusive(&lock_);

        if (mismatched) {
            deferred_cancels_.fetch_add(1, std::memory_order_relaxed);
            return DeferredUpAction::CancelledSwallow;
        }
        if (committed) {
            deferred_commits_.fetch_add(1, std::memory_order_relaxed);
            if (commit.angle_snapped) angle_snaps_.fetch_add(1, std::memory_order_relaxed);
            if (out_commit) *out_commit = commit;
            return DeferredUpAction::CommitAndFinish;
        }
        return DeferredUpAction::NotDeferred;
    }

    // ------------------------------------------------------------------------
    // Brush packets without a stroke. A held-back Shift press makes Clip Studio capture the pen before any
    // stroke has begun. When such a press ends without a stroke, its drags and its MouseUp must not reach
    // Clip Studio (they would work on a null stroke), and MouseUp has to give the capture back.
    // ------------------------------------------------------------------------
    using GuardLogFn = void (*)(const char* line) noexcept;

    // Both 0 turns the stroke check off (another Clip Studio version). `attach_ms`: when this DLL took over.
    void set_stroke_pool(uintptr_t pool_ptr, uintptr_t predicted_ptr, uint64_t attach_ms) noexcept {
        attach_ms_.store(attach_ms, std::memory_order_relaxed);
        predicted_pool_ptr_.store(predicted_ptr, std::memory_order_relaxed);
        stroke_pool_ptr_.store(pool_ptr, std::memory_order_release);
    }
    void set_guard_log_fn(GuardLogFn fn) noexcept { guard_log_fn_.store(fn, std::memory_order_release); }

    bool swallowing_until_up() const noexcept { return swallow_until_up_.load(std::memory_order_acquire) != 0u; }

    // What Clip Studio's MouseDown answered (its out_handled), for the log.
    void note_mouse_down_result(const void* out_handled) noexcept {
        int32_t handled = -1;
        (void)detail::read_int32_seh(static_cast<const int32_t*>(out_handled), &handled);
        last_down_handled_.store(handled, std::memory_order_relaxed);
        last_down_ms_.store(GetTickCount64(), std::memory_order_relaxed);
    }

    // Decides about one MouseDrag. True: the caller returns 0 and does not call Clip Studio. The packet has no
    // output argument, so nothing is written to it.
    //   replay(commit) -> int32_t   runs the held-back MouseDown and returns its out_handled
    //   cleanup()                   puts the caller's own "a stroke is running" state back
    template <class Replay, class Cleanup>
    bool route_brush_drag(
        void*                          brush_tool,
        void*                          mouse_event,
        double                         screen_x,
        double                         screen_y,
        double                         drag_threshold_px,
        const ShiftLinePressureConfig& cfg,
        Replay&&                       replay,
        Cleanup&&                      cleanup
    ) noexcept {
        if (has_deferred()) {
            ShiftLineDeferredCommit commit{};
            const auto act = on_csp_deferred_drag(
                brush_tool, mouse_event, screen_x, screen_y, drag_threshold_px, cfg, &commit);
            if (act == DeferredDragAction::Swallow) return true;
            if (act == DeferredDragAction::CommitAndForward) {
                int32_t handled = 0;
                {
                    ScopedMouseEventPatch ev_patch(mouse_event, commit.anchor_patch, /*patch_timestamp=*/true);
                    handled = replay(commit);
                }
                if (handled == 0) {
                    // Clip Studio refused the press, but it still holds the capture from the held-back one.
                    lose_press(LostPressCause::ReplayFailed, /*swallow=*/true);
                    abort_active_stroke();
                    cleanup();
                }
                // Otherwise the original event is back in place and this drag goes on to Clip Studio.
            }
        }
        if (swallowing_until_up()) {
            swallowed_drags_.fetch_add(1, std::memory_order_relaxed);
            log_guard("swallow_drag");
            return true;
        }
        const BrushStrokeCheck chk = check_stroke(BrushPacket::Drag, brush_tool, mouse_event);
        if (!chk.missing) return false;
        guard_drags_.fetch_add(1, std::memory_order_relaxed);
        log_guard("guard_drag");
        if (!chk.predicted) { // a predicted packet says nothing about the real stroke, so that one stays as it is
            abort_active_stroke();
            cleanup();
        }
        return true;
    }

    enum class UpRoute : uint8_t {
        Forward = 0, // call Clip Studio's MouseUp
        Swallowed,   // no stroke: nothing to finish, the capture has been given back
        Finished,    // the held-back press was replayed and finish() has run MouseUp
    };

    //   finish(commit)   runs Clip Studio's MouseUp for the replayed press
    template <class Replay, class Finish, class Cleanup>
    UpRoute route_brush_up(
        void*                          brush_tool,
        void*                          mouse_event,
        void*                          out_end_capture,
        const ShiftLinePressureConfig& cfg,
        Replay&&                       replay,
        Finish&&                       finish,
        Cleanup&&                      cleanup
    ) {
        auto swallow = [&]() noexcept {
            swallow_until_up_.store(0u, std::memory_order_release);
            abort_active_stroke();
            cleanup();
            // r8 is the tool dispatcher's out_end_capture (0x2B19576): 1 releases the pen capture.
            detail::write_out_handled_seh(out_end_capture, 1);
            return UpRoute::Swallowed;
        };
        if (has_deferred()) {
            ShiftLineDeferredCommit commit{};
            const auto act = on_csp_deferred_up(brush_tool, mouse_event, cfg, &commit);
            if (act == DeferredUpAction::CancelledSwallow) {
                swallowed_ups_.fetch_add(1, std::memory_order_relaxed);
                log_guard("swallow_up");
                return swallow();
            }
            if (act == DeferredUpAction::CommitAndFinish) {
                ScopedMouseEventPatch ev_patch(mouse_event, commit.anchor_patch, /*patch_timestamp=*/true);
                const int32_t handled = replay(commit);
                if (handled == 0 || check_stroke(BrushPacket::Up, brush_tool, mouse_event).missing) {
                    lose_press(LostPressCause::ReplayFailed, /*swallow=*/false);
                    swallowed_ups_.fetch_add(1, std::memory_order_relaxed);
                    log_guard("swallow_up");
                    ev_patch.restore_now();
                    return swallow();
                }
                // Keep Point B coordinates/clamped pressure pinned while restoring real monotonic up timestamp
                // so MouseUp finishes cleanly at the anchor point without a nib-slip tail.
                ShiftLineMouseEventPatch up_patch = commit.anchor_patch;
                up_patch.timestamp_ms = ev_patch.saved.timestamp_ms;
                (void)detail::patch_csp_mouse_event_seh(mouse_event, up_patch, /*patch_timestamp=*/true);

                ShiftLineMouseSample up_sample{};
                up_sample.canvas_model = commit.canvas_model;
                up_sample.x            = commit.anchor_patch.x;
                up_sample.y            = commit.anchor_patch.y;
                up_sample.pressure     = 0.0;
                up_sample.device_type  = commit.anchor_patch.device_type;
                up_sample.is_preview   = 0;
                up_sample.timestamp_ms = ev_patch.saved.timestamp_ms;
                on_mouse_up(up_sample);
                finish(commit);
                return UpRoute::Finished;
            }
        }
        if (swallowing_until_up()) {
            swallowed_ups_.fetch_add(1, std::memory_order_relaxed);
            log_guard("swallow_up");
            return swallow();
        }
        if (check_stroke(BrushPacket::Up, brush_tool, mouse_event).missing) {
            guard_ups_.fetch_add(1, std::memory_order_relaxed);
            log_guard("guard_up");
            return swallow();
        }
        return UpRoute::Forward;
    }

    // One line about the last brush packet. Only atomics and snprintf: also called while Clip Studio crashes.
    void format_guard_line(char* buf, size_t cap, const char* acted) const noexcept {
        if (!buf || cap == 0u) return;
        const uint64_t now = GetTickCount64();
        auto age = [now](uint64_t t) noexcept -> long long { // -1 = never
            return t == 0ull ? -1ll : static_cast<long long>(now >= t ? now - t : 0ull);
        };
        const uint64_t c = last_check_.load(std::memory_order_relaxed);
        const uint32_t packet = static_cast<uint32_t>(c & 0xFu);
        std::snprintf(
            buf, cap,
            "brush_guard: %s cause=%s last(%s age=%lldms mode=%u filter=%u predicted=%u pool=%s begun=%u/%u) "
            "down(handled=%d age=%lldms) held_age=%lldms attached=%lldms n(drag=%llu up=%llu sw=%llu/%llu) check=%s",
            acted ? acted : "-",
            lost_press_cause_name(static_cast<LostPressCause>(last_lost_cause_.load(std::memory_order_relaxed))),
            packet == 1u ? "drag" : (packet == 2u ? "up" : "-"),
            age(last_check_ms_.load(std::memory_order_relaxed)),
            static_cast<unsigned>((c >> 8) & 0xFFu),
            static_cast<unsigned>((c >> 4) & 1u),
            static_cast<unsigned>((c >> 5) & 1u),
            ((c >> 6) & 1u) != 0u ? "read" : "unknown",
            static_cast<unsigned>((c >> 16) & 0xFFFFu),
            static_cast<unsigned>((c >> 32) & 0xFFFFu),
            last_down_handled_.load(std::memory_order_relaxed),
            age(last_down_ms_.load(std::memory_order_relaxed)),
            age(last_held_ms_.load(std::memory_order_relaxed)),
            age(attach_ms_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(guard_drags_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(guard_ups_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(swallowed_drags_.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(swallowed_ups_.load(std::memory_order_relaxed)),
            stroke_pool_ptr_.load(std::memory_order_relaxed) != 0u ? "on" : "off");
    }

    // TID-scoped Shift modifier replay gate for ToolCtx::IsModifierActive (0x2B0CCF0)
    void arm_replay_shift_gate(void* tool_ctx) noexcept {
        replay_shift_tool_ctx_.store(tool_ctx, std::memory_order_relaxed);
        replay_shift_tid_.store(GetCurrentThreadId(), std::memory_order_relaxed);
        replay_shift_armed_.store(true, std::memory_order_release);
    }

    void disarm_replay_shift_gate() noexcept {
        replay_shift_armed_.store(false, std::memory_order_release);
        replay_shift_tid_.store(0u, std::memory_order_relaxed);
        replay_shift_tool_ctx_.store(nullptr, std::memory_order_relaxed);
    }

    int32_t detour_csp_is_modifier_active(
        IsModifierActiveFn orig,
        void*              tool_ctx,
        int32_t            mod_id
    ) noexcept {
        if (mod_id == ShiftLineCspOffsets::kModIdStraightLine &&
            replay_shift_armed_.load(std::memory_order_acquire) &&
            replay_shift_tid_.load(std::memory_order_relaxed) == GetCurrentThreadId()) {
            const void* expected = replay_shift_tool_ctx_.load(std::memory_order_relaxed);
            if (!expected || expected == tool_ctx) {
                return 1;
            }
        }
        return orig ? orig(tool_ctx, mod_id) : 0;
    }

    // ------------------------------------------------------------------------
    // Straight-line arming & FinishPoints modulation (raw + CSP pointer API)
    // ------------------------------------------------------------------------
    struct ArmResult {
        bool   armed   = false;
        float  p_start = 1.0f;
        float  p_end   = 1.0f;
    };

    ArmResult arm_for_straight_line(
        bool   enabled,
        double params_point_b_pressure,
        double min_pressure = kMinStylusPressure,
        double max_pressure = kMaxStylusPressure
    ) noexcept {
        ArmResult res{};
        if (!enabled) {
            bypass_disabled_.fetch_add(1, std::memory_order_relaxed);
            return res;
        }

        double   p_start           = 1.0;
        double   p_end             = 1.0;
        bool     do_arm            = false;
        bool     mouse_fb          = false;
        uint64_t clamped_endpoints = 0u;

        AcquireSRWLockExclusive(&lock_);
        const bool is_stylus = active_stroke_.active ? active_stroke_.is_stylus : false;
        if (!is_stylus) {
            // Mouse / Touch / unknown input: preserve stock 1.0 -> 1.0 (never invisible).
            mouse_fb = true;
            if (active_stroke_.active) {
                active_stroke_.shift_line_triggered = true;
                active_stroke_.shift_end_pressure   = 1.0;
                active_stroke_.shift_end_is_stylus  = false;
            }
        } else {
            double lo = kMinStylusPressure;
            double hi = kMaxStylusPressure;
            normalize_pressure_bounds(min_pressure, max_pressure, lo, hi);

            // Look up previous endpoint pressure for this canvas (stored raw for freehand/tap
            // strokes so live min/max adjustments immediately take effect on the next Shift+Click).
            double prev_p   = 1.0;
            bool   has_prev = false;
            if (active_stroke_.canvas_model) {
                if (const CanvasSlot* slot = find_canvas_slot_locked(active_stroke_.canvas_model)) {
                    if (slot->has_prev) {
                        prev_p   = slot->prev_pressure;
                        has_prev = true;
                    }
                }
            }

            // Resolve Point B pressure: prefer raw MouseDown ev->pressure (immune to Starting fade),
            // falling back to StrokeParams+0x60 -> prev_p -> 1.0 if hardware emitted 0.0 on contact.
            double resolved_b = active_stroke_.down_pressure_clamped;
            if (resolved_b <= 0.0) {
                resolved_b = sanitize_stylus_pressure(params_point_b_pressure);
            }
            if (resolved_b <= 0.0) {
                resolved_b = has_prev ? std::clamp(prev_p, kMinStylusPressure, kMaxStylusPressure) : 1.0;
            }

            // First Shift+Click after DLL attach/reload with no prior stroke recorded: match P_B.
            const double resolved_a = has_prev
                                          ? std::clamp(prev_p, kMinStylusPressure, kMaxStylusPressure)
                                          : resolved_b;

            // Clamp both endpoints to the live [lo, hi] pressure bounds.
            const double clamped_a = std::clamp(resolved_a, lo, hi);
            const double clamped_b = std::clamp(resolved_b, lo, hi);
            if (clamped_a != resolved_a) ++clamped_endpoints;
            if (clamped_b != resolved_b) ++clamped_endpoints;

            p_start = clamped_a;
            p_end   = clamped_b;
            do_arm  = true;

            active_stroke_.shift_line_triggered = true;
            // Carry clamped painted P_B for exact C0 vertex continuity on chained Shift+Clicks.
            active_stroke_.shift_end_pressure   = clamped_b;
            active_stroke_.shift_end_is_stylus  = true;
        }
        ReleaseSRWLockExclusive(&lock_);

        if (mouse_fb) {
            mouse_fallbacks_.fetch_add(1, std::memory_order_relaxed);
            return res;
        }
        if (clamped_endpoints > 0u) {
            bounds_clamped_.fetch_add(clamped_endpoints, std::memory_order_relaxed);
        }
        if (do_arm) {
            if (!replay_shift_armed_.load(std::memory_order_acquire)) {
                const uint32_t rej = last_down_defer_rej_.load(std::memory_order_relaxed);
                if (rej != 0u) {
                    non_deferred_rej_mask_.fetch_or(rej, std::memory_order_relaxed);
                }
            }
            res.armed   = true;
            res.p_start = static_cast<float>(p_start);
            res.p_end   = static_cast<float>(p_end);
            armed_p_start_.store(res.p_start, std::memory_order_relaxed);
            armed_p_end_.store(res.p_end, std::memory_order_relaxed);
            armed_tid_.store(GetCurrentThreadId(), std::memory_order_relaxed);
            armed_.store(true, std::memory_order_release);
        }
        return res;
    }

    ArmResult arm_for_straight_line(
        const ShiftLinePressureConfig& cfg,
        double                         params_point_b_pressure
    ) noexcept {
        return arm_for_straight_line(
            cfg.enabled,
            params_point_b_pressure,
            pct_to_pressure(cfg.min_pressure_pct),
            pct_to_pressure(cfg.max_pressure_pct)
        );
    }

    void disarm_straight_line() noexcept {
        armed_.store(false, std::memory_order_release);
        armed_tid_.store(0u, std::memory_order_relaxed);
    }

    // Fast-path check + node pressure injection called from PWVectorStroke::FinishPoints detour.
    // Returns true if nodes were modulated.
    bool try_modulate_csp_stroke(void* stroke) noexcept {
        if (!armed_.load(std::memory_order_acquire)) {
            return false;
        }
        if (armed_tid_.load(std::memory_order_relaxed) != GetCurrentThreadId()) {
            return false;
        }
        const float ps = armed_p_start_.load(std::memory_order_relaxed);
        const float pe = armed_p_end_.load(std::memory_order_relaxed);

        // Consume the gate immediately so only the target straight-line stroke is touched.
        armed_.store(false, std::memory_order_release);
        armed_tid_.store(0u, std::memory_order_relaxed);

        if (!detail::patch_csp_stroke_nodes_seh(stroke, ps, pe)) {
            finish_rejected_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        shift_lines_enhanced_.fetch_add(1, std::memory_order_relaxed);
        points_modulated_.fetch_add(2, std::memory_order_relaxed);
        last_p_start_milli_.store(
            static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(static_cast<double>(ps) * 1000.0)), 0, 1000)),
            std::memory_order_relaxed);
        last_p_end_milli_.store(
            static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(static_cast<double>(pe) * 1000.0)), 0, 1000)),
            std::memory_order_relaxed);
        return true;
    }

    // ------------------------------------------------------------------------
    // Safe CSP ABI wrappers (called directly from dllmain.cpp detours)
    // ------------------------------------------------------------------------
    void on_csp_mouse_down(const void* mouse_event) noexcept {
        ShiftLineMouseSample s{};
        if (detail::read_csp_mouse_event_seh(mouse_event, &s)) {
            double px = 0.0, py = 0.0;
            const ShiftLinePrevPtQuery pq = detail::query_csp_prev_pt0_seh(s.canvas_model, &px, &py);
            on_mouse_down(s, pq, px, py);
        }
    }

    void on_csp_mouse_down_end() noexcept {
        on_mouse_down_end();
    }

    void on_csp_mouse_drag(const void* mouse_event) noexcept {
        ShiftLineMouseSample s{};
        if (detail::read_csp_mouse_event_seh(mouse_event, &s)) {
            on_mouse_drag(s);
        }
    }

    void on_csp_mouse_up(const void* mouse_event, const void** out_canvas_model = nullptr) noexcept {
        if (out_canvas_model) *out_canvas_model = nullptr;
        ShiftLineMouseSample s{};
        if (detail::read_csp_mouse_event_seh(mouse_event, &s)) {
            if (out_canvas_model) *out_canvas_model = s.canvas_model;
            on_mouse_up(s);
        }
    }

    void on_csp_mouse_up_post(const void* canvas_model) noexcept {
        double px = 0.0, py = 0.0;
        const ShiftLinePrevPtQuery pq = detail::query_csp_prev_pt0_seh(canvas_model, &px, &py);
        on_mouse_up_post(canvas_model, pq, px, py);
    }

    void on_csp_undo_notify_batch(
        const void*        canvas_model,
        int32_t            op_type,
        const void* const* action_ptrs,
        size_t             action_count
    ) noexcept {
        if (!canvas_model || (op_type != 3 && op_type != 4)) return;
        double px = 0.0, py = 0.0;
        const ShiftLinePrevPtQuery pq = detail::query_csp_prev_pt0_seh(canvas_model, &px, &py);
        on_undo_notify_batch(canvas_model, op_type, action_ptrs, action_count, pq, px, py);
    }

    void* detour_csp_draw_straight_line(
        DrawStraightLineFn orig,
        void*              stroke_tool,
        void*              params,
        void*              prev_pt,
        void*              dirty_rect,
        bool               enabled,
        double             min_pressure = kMinStylusPressure,
        double             max_pressure = kMaxStylusPressure
    ) noexcept {
        if (!orig) return nullptr;
        if (!enabled) {
            bypass_disabled_.fetch_add(1, std::memory_order_relaxed);
            return orig(stroke_tool, params, prev_pt, dirty_rect);
        }

        double params_p = 0.0;
        (void)detail::read_csp_params_pressure_seh(params, &params_p);
        const ArmResult arm = arm_for_straight_line(true, params_p, min_pressure, max_pressure);

        struct ScopedDisarm {
            ShiftLinePressureEngine* self;
            bool                     was_armed;
            ~ScopedDisarm() noexcept {
                if (was_armed) self->disarm_straight_line();
            }
        } guard{ this, arm.armed };

        return orig(stroke_tool, params, prev_pt, dirty_rect);
    }

    void* detour_csp_draw_straight_line(
        DrawStraightLineFn             orig,
        void*                          stroke_tool,
        void*                          params,
        void*                          prev_pt,
        void*                          dirty_rect,
        const ShiftLinePressureConfig& cfg
    ) noexcept {
        return detour_csp_draw_straight_line(
            orig, stroke_tool, params, prev_pt, dirty_rect,
            cfg.enabled,
            pct_to_pressure(cfg.min_pressure_pct),
            pct_to_pressure(cfg.max_pressure_pct)
        );
    }

    void detour_csp_finish_points(
        FinishPointsFn orig,
        void*          stroke,
        void*          out_bbox
    ) noexcept {
        if (armed_.load(std::memory_order_acquire)) {
            (void)try_modulate_csp_stroke(stroke);
        }
        if (!stroke) return; // Clip Studio reads the stroke without a check: an ended one would crash here
        if (orig) {
            orig(stroke, out_bbox);
        }
    }

    // ------------------------------------------------------------------------
    // Inspection, Telemetry & Reset (lock-free stats; test helpers)
    // ------------------------------------------------------------------------
    ShiftLinePressureStats stats() const noexcept {
        ShiftLinePressureStats s{};
        s.shift_lines_enhanced = shift_lines_enhanced_.load(std::memory_order_relaxed);
        s.points_modulated     = points_modulated_.load(std::memory_order_relaxed);
        s.mouse_fallbacks      = mouse_fallbacks_.load(std::memory_order_relaxed);
        s.lift_tail_filtered   = lift_tail_filtered_.load(std::memory_order_relaxed);
        s.bypass_disabled      = bypass_disabled_.load(std::memory_order_relaxed);
        s.finish_rejected      = finish_rejected_.load(std::memory_order_relaxed);
        s.bounds_clamped        = bounds_clamped_.load(std::memory_order_relaxed);
        s.deferred_commits      = deferred_commits_.load(std::memory_order_relaxed);
        s.deferred_drag_commits = deferred_drag_commits_.load(std::memory_order_relaxed);
        s.deferred_cancels      = deferred_cancels_.load(std::memory_order_relaxed);
        s.deferred_peak_samples = deferred_peak_samples_.load(std::memory_order_relaxed);
        s.angle_snaps           = angle_snaps_.load(std::memory_order_relaxed);
        s.preview_snaps         = preview_snaps_.load(std::memory_order_relaxed);
        s.preview_key_refreshes = preview_key_refreshes_.load(std::memory_order_relaxed);
        s.undo_restores         = undo_restores_.load(std::memory_order_relaxed);
        s.coord_fallbacks       = coord_fallbacks_.load(std::memory_order_relaxed);
        s.non_deferred_rej_mask = non_deferred_rej_mask_.load(std::memory_order_relaxed);
        s.last_rej_tool_mode    = last_rej_tool_mode_.load(std::memory_order_relaxed);
        s.last_rej_tool_flag    = last_rej_tool_flag_.load(std::memory_order_relaxed);
        s.last_p_start          = static_cast<double>(last_p_start_milli_.load(std::memory_order_relaxed)) * 0.001;
        s.last_p_end            = static_cast<double>(last_p_end_milli_.load(std::memory_order_relaxed)) * 0.001;
        s.guard_drags           = guard_drags_.load(std::memory_order_relaxed);
        s.guard_ups             = guard_ups_.load(std::memory_order_relaxed);
        s.swallowed_drags       = swallowed_drags_.load(std::memory_order_relaxed);
        s.swallowed_ups         = swallowed_ups_.load(std::memory_order_relaxed);
        for (size_t i = 0; i < static_cast<size_t>(LostPressCause::Count); ++i) {
            s.lost_presses[i] = lost_presses_[i].load(std::memory_order_relaxed);
        }
        s.last_lost_cause       = static_cast<LostPressCause>(last_lost_cause_.load(std::memory_order_relaxed));
        s.stroke_check_on       = stroke_pool_ptr_.load(std::memory_order_relaxed) != 0u;
        return s;
    }

    bool query_canvas_prev_pressure(const void* canvas_model, double& out_pressure, bool& out_is_stylus) noexcept {
        if (!canvas_model) return false;
        AcquireSRWLockShared(&lock_);
        const CanvasSlot* slot = find_canvas_slot_locked(canvas_model);
        const bool found = (slot != nullptr && slot->has_prev);
        if (found) {
            out_pressure  = slot->prev_pressure;
            out_is_stylus = slot->prev_is_stylus;
        }
        ReleaseSRWLockShared(&lock_);
        return found;
    }

    void reset_all() noexcept {
        disarm_straight_line();
        disarm_replay_shift_gate();
        AcquireSRWLockExclusive(&lock_);
        active_stroke_  = ActiveStroke{};
        pending_commit_ = PendingCommit{};
        deferred_       = DeferredShiftPress{};
        deferred_active_.store(false, std::memory_order_release);
        for (auto& slot : canvas_slots_) slot = CanvasSlot{};
        lru_tick_ = 0u;
        ReleaseSRWLockExclusive(&lock_);

        shift_lines_enhanced_.store(0u, std::memory_order_relaxed);
        points_modulated_.store(0u, std::memory_order_relaxed);
        mouse_fallbacks_.store(0u, std::memory_order_relaxed);
        lift_tail_filtered_.store(0u, std::memory_order_relaxed);
        bypass_disabled_.store(0u, std::memory_order_relaxed);
        finish_rejected_.store(0u, std::memory_order_relaxed);
        bounds_clamped_.store(0u, std::memory_order_relaxed);
        deferred_commits_.store(0u, std::memory_order_relaxed);
        deferred_drag_commits_.store(0u, std::memory_order_relaxed);
        deferred_cancels_.store(0u, std::memory_order_relaxed);
        deferred_peak_samples_.store(0u, std::memory_order_relaxed);
        angle_snaps_.store(0u, std::memory_order_relaxed);
        preview_snaps_.store(0u, std::memory_order_relaxed);
        preview_key_refreshes_.store(0u, std::memory_order_relaxed);
        last_preview_snapped_.store(false, std::memory_order_release);
        last_preview_deg_x10_.store(150u, std::memory_order_relaxed);
        preview_refresh_tid_.store(0u, std::memory_order_release);
        undo_restores_.store(0u, std::memory_order_relaxed);
        coord_fallbacks_.store(0u, std::memory_order_relaxed);
        last_down_defer_rej_.store(0u, std::memory_order_relaxed);
        non_deferred_rej_mask_.store(0u, std::memory_order_relaxed);
        last_rej_tool_mode_.store(0, std::memory_order_relaxed);
        last_rej_tool_flag_.store(0, std::memory_order_relaxed);
        last_p_start_milli_.store(1000u, std::memory_order_relaxed);
        last_p_end_milli_.store(1000u, std::memory_order_relaxed);

        swallow_until_up_.store(0u, std::memory_order_release);
        last_lost_cause_.store(0u, std::memory_order_relaxed);
        for (auto& n : lost_presses_) n.store(0u, std::memory_order_relaxed);
        guard_drags_.store(0u, std::memory_order_relaxed);
        guard_ups_.store(0u, std::memory_order_relaxed);
        swallowed_drags_.store(0u, std::memory_order_relaxed);
        swallowed_ups_.store(0u, std::memory_order_relaxed);
        last_guard_log_ms_.store(0u, std::memory_order_relaxed);
    }

private:
    // A held-back press is over and no stroke was begun for it.
    void lose_press(LostPressCause cause, bool swallow) noexcept {
        last_lost_cause_.store(static_cast<uint32_t>(cause), std::memory_order_relaxed);
        const size_t i = static_cast<size_t>(cause);
        if (i < static_cast<size_t>(LostPressCause::Count)) lost_presses_[i].fetch_add(1, std::memory_order_relaxed);
        if (swallow) swallow_until_up_.store(1u, std::memory_order_release);
    }

    BrushStrokeCheck check_stroke(BrushPacket packet, const void* tool, const void* ev) noexcept {
        const BrushStrokeCheck r = detail::check_brush_stroke_seh(
            packet, tool, ev,
            stroke_pool_ptr_.load(std::memory_order_acquire),
            predicted_pool_ptr_.load(std::memory_order_relaxed));
        // Remembered for every packet: if this one crashes, the crash trace shows what the check saw.
        last_check_.store(
            static_cast<uint64_t>(packet) |
            (static_cast<uint64_t>(r.has_filter) << 4) | (static_cast<uint64_t>(r.predicted) << 5) |
            (static_cast<uint64_t>(r.known) << 6) |
            (static_cast<uint64_t>(static_cast<uint32_t>(r.shape_mode) & 0xFFu) << 8) |
            (static_cast<uint64_t>(r.begun & 0xFFFFu) << 16) | (static_cast<uint64_t>(r.entries & 0xFFFFu) << 32),
            std::memory_order_relaxed);
        last_check_ms_.store(GetTickCount64(), std::memory_order_relaxed);
        return r;
    }

    // At most one line per second: a drag sends hundreds of packets.
    void log_guard(const char* acted) noexcept {
        const GuardLogFn fn = guard_log_fn_.load(std::memory_order_acquire);
        if (!fn) return;
        const uint64_t now = GetTickCount64();
        const uint64_t prev = last_guard_log_ms_.load(std::memory_order_relaxed);
        if (prev != 0ull && now - prev < 1000ull) return;
        last_guard_log_ms_.store(now, std::memory_order_relaxed);
        char line[512]{};
        format_guard_line(line, sizeof(line), acted);
        fn(line);
    }

    struct SamplePoint {
        double  pressure     = 0.0;
        int64_t timestamp_ms = 0;
    };

    struct OriginState {
        bool   valid     = false;
        bool   has_xy    = false;
        bool   is_stylus = false;
        double x         = 0.0;
        double y         = 0.0;
        double pressure  = 1.0;
    };

    struct ActionOriginEntry {
        const void* action_ptr = nullptr;
        OriginState before{};
        OriginState after{};
        uint64_t    seq        = 0;
    };

    struct CoordOriginEntry {
        double   x         = 0.0;
        double   y         = 0.0;
        double   pressure  = 1.0;
        bool     is_stylus = false;
        uint64_t seq       = 0;
    };

    struct CanvasOriginHistory {
        size_t            action_head = 0;
        ActionOriginEntry action_ring[kOriginHistoryCap]{};
        size_t            coord_head  = 0;
        CoordOriginEntry  coord_ring[kOriginHistoryCap]{};
    };

    struct PendingCommit {
        bool        active          = false;
        const void* canvas_model    = nullptr;
        OriginState pre_origin{};
        double      settled_p       = 1.0;
        bool        settled_stylus  = false;
        bool        has_live_pre_xy = false;
        double      live_pre_x      = 0.0;
        double      live_pre_y      = 0.0;
        const void* action_ptr      = nullptr;
        bool        action_is_new   = false;
    };

    struct ActiveStroke {
        bool        active                = false;
        const void* canvas_model          = nullptr;
        int32_t     device_type           = 0;
        bool        is_stylus             = false;
        bool        has_last_xy           = false;
        bool        shift_line_triggered  = false;
        bool        shift_end_is_stylus   = false;
        bool        has_live_pre_xy       = false;
        double      down_pressure_raw     = 0.0;
        double      down_pressure_clamped = 1.0;
        double      peak_pressure         = 0.0;
        double      shift_end_pressure    = 1.0;
        double      last_x                = 0.0;
        double      last_y                = 0.0;
        double      live_pre_x            = 0.0;
        double      live_pre_y            = 0.0;
        double      total_dist_px         = 0.0;
        OriginState pre_origin{};
        size_t      ring_head             = 0;
        size_t      ring_count            = 0;
        SamplePoint ring[kMaxRingSamples]{};
    };

    struct DeferredShiftPress {
        bool                     active          = false;
        void*                    tool_self       = nullptr;
        void*                    tool_ctx        = nullptr;
        const void*              canvas_model    = nullptr;
        ShiftLineMouseEventPatch anchor_patch{};
        double                   peak_pressure   = 0.0;
        int32_t                  peak_tilt_a     = 0;
        int32_t                  peak_tilt_b     = 0;
        int32_t                  peak_rotation   = 0;
        double                   anchor_screen_x = 0.0;
        double                   anchor_screen_y = 0.0;
        bool                     has_point_a     = false; // PrevPts[0] captured at pen-down
        double                   point_a_x       = 0.0;
        double                   point_a_y       = 0.0;
    };

    struct CanvasSlot {
        const void*                          canvas_model   = nullptr;
        double                               prev_pressure  = 1.0;
        bool                                 prev_is_stylus = false;
        bool                                 has_prev       = false;
        bool                                 has_prev_xy    = false;
        double                               prev_x         = 0.0;
        double                               prev_y         = 0.0;
        uint64_t                             last_used_tick = 0;
        uint64_t                             history_seq    = 0;
        std::unique_ptr<CanvasOriginHistory> history;
    };

    static bool coords_match(double ax, double ay, double bx, double by) noexcept {
        return std::fabs(ax - bx) <= kOriginCoordEps && std::fabs(ay - by) <= kOriginCoordEps;
    }

    static OriginState snapshot_slot_origin_locked(const CanvasSlot& slot) noexcept {
        OriginState s{};
        s.valid     = slot.has_prev;
        s.has_xy    = slot.has_prev_xy;
        s.is_stylus = slot.prev_is_stylus;
        s.x         = slot.prev_x;
        s.y         = slot.prev_y;
        s.pressure  = slot.prev_pressure;
        return s;
    }

    static void apply_origin_to_slot_locked(CanvasSlot& slot, const OriginState& st) noexcept {
        if (!st.valid) {
            slot.has_prev    = false;
            slot.has_prev_xy = false;
            return;
        }
        slot.has_prev       = true;
        slot.prev_pressure  = std::isfinite(st.pressure)
                                  ? std::clamp(st.pressure, kMinStylusPressure, kMaxStylusPressure)
                                  : 1.0;
        slot.prev_is_stylus = st.is_stylus;
        slot.has_prev_xy    = st.has_xy && std::isfinite(st.x) && std::isfinite(st.y);
        slot.prev_x         = slot.has_prev_xy ? st.x : 0.0;
        slot.prev_y         = slot.has_prev_xy ? st.y : 0.0;
    }

    static CanvasOriginHistory* ensure_history_locked(CanvasSlot& slot) noexcept {
        if (!slot.history) {
            slot.history.reset(new (std::nothrow) CanvasOriginHistory{});
        }
        return slot.history.get();
    }

    static const ActionOriginEntry* find_action_origin_locked(const CanvasSlot& slot, const void* action_ptr) noexcept {
        if (!action_ptr || !slot.history) return nullptr;
        const ActionOriginEntry* best = nullptr;
        for (const auto& e : slot.history->action_ring) {
            if (e.action_ptr == action_ptr && (!best || e.seq > best->seq)) {
                best = &e;
            }
        }
        return best;
    }

    static const CoordOriginEntry* find_coord_origin_locked(const CanvasSlot& slot, double x, double y) noexcept {
        if (!slot.history || !std::isfinite(x) || !std::isfinite(y)) return nullptr;
        const CoordOriginEntry* best = nullptr;
        for (const auto& e : slot.history->coord_ring) {
            if (e.seq != 0u && coords_match(e.x, e.y, x, y) && (!best || e.seq > best->seq)) {
                best = &e;
            }
        }
        return best;
    }

    static void record_coord_origin_locked(
        CanvasSlot&          slot,
        CanvasOriginHistory& h,
        double               x,
        double               y,
        double               pressure,
        bool                 is_stylus
    ) noexcept {
        if (!std::isfinite(x) || !std::isfinite(y)) return;
        const uint64_t seq = ++slot.history_seq;
        // Overwrite exact matching coordinate entry in place to avoid filling ring on repeated taps.
        for (auto& e : h.coord_ring) {
            if (e.seq != 0u && coords_match(e.x, e.y, x, y)) {
                e.x         = x;
                e.y         = y;
                e.pressure  = pressure;
                e.is_stylus = is_stylus;
                e.seq       = seq;
                return;
            }
        }
        h.coord_ring[h.coord_head] = CoordOriginEntry{ x, y, pressure, is_stylus, seq };
        h.coord_head = (h.coord_head + 1u) % kOriginHistoryCap;
    }

    static void record_action_origin_locked(
        CanvasSlot&          slot,
        CanvasOriginHistory& h,
        const void*          action_ptr,
        bool                 is_new_action,
        const OriginState&   pre_origin,
        const OriginState&   post_origin
    ) noexcept {
        if (!action_ptr) return;
        const uint64_t seq = ++slot.history_seq;
        ActionOriginEntry* existing = nullptr;
        for (auto& e : h.action_ring) {
            if (e.action_ptr == action_ptr && (!existing || e.seq > existing->seq)) {
                existing = &e;
            }
        }
        if (existing != nullptr) {
            if (is_new_action) {
                // Heap address reused for a brand-new undo command: replace before & after.
                existing->before = pre_origin;
            }
            // Merged under UndoDelayInterval (!is_new_action): keep original before, advance after!
            existing->after = post_origin;
            existing->seq   = seq;
            return;
        }
        h.action_ring[h.action_head] = ActionOriginEntry{ action_ptr, pre_origin, post_origin, seq };
        h.action_head = (h.action_head + 1u) % kOriginHistoryCap;
    }

    ShiftLineDeferredCommit build_deferred_commit_locked(
        const ShiftLinePressureConfig& cfg,
        bool                           is_drag_commit
    ) const noexcept {
        double lo = kMinStylusPressure;
        double hi = kMaxStylusPressure;
        normalize_pressure_bounds(pct_to_pressure(cfg.min_pressure_pct),
                                  pct_to_pressure(cfg.max_pressure_pct), lo, hi);

        double raw_b = sanitize_stylus_pressure(deferred_.peak_pressure);
        if (raw_b <= 0.0) {
            if (const CanvasSlot* slot = find_canvas_slot_locked(deferred_.canvas_model)) {
                raw_b = slot->has_prev ? std::clamp(slot->prev_pressure, kMinStylusPressure, kMaxStylusPressure) : 1.0;
            } else {
                raw_b = 1.0;
            }
        }
        const double clamped_b = std::clamp(raw_b, lo, hi);

        ShiftLineDeferredCommit out{};
        out.should_commit           = true;
        out.is_drag_commit          = is_drag_commit;
        out.tool_ctx                = deferred_.tool_ctx;
        out.canvas_model            = deferred_.canvas_model;
        out.raw_peak_pressure       = raw_b;
        out.clamped_b_pressure      = clamped_b;
        out.anchor_patch            = deferred_.anchor_patch;
        out.anchor_patch.pressure   = clamped_b;
        out.anchor_patch.tilt_a     = deferred_.peak_tilt_a;
        out.anchor_patch.tilt_b     = deferred_.peak_tilt_b;
        out.anchor_patch.rotation   = deferred_.peak_rotation;
        out.anchor_patch.is_preview = 0;
        out.unsnapped_x             = deferred_.anchor_patch.x;
        out.unsnapped_y             = deferred_.anchor_patch.y;
        // Snap key is sampled at commit time: releasing it before pen-up commits the raw Point B.
        if (cfg.enabled && cfg.angle_snap && deferred_.has_point_a && is_snap_key_down(cfg)) {
            double sx = out.anchor_patch.x, sy = out.anchor_patch.y;
            if (snap_point_to_angle(deferred_.point_a_x, deferred_.point_a_y,
                                    deferred_.anchor_patch.x, deferred_.anchor_patch.y,
                                    cfg.snap_deg_x10, sx, sy)) {
                out.anchor_patch.x = sx;
                out.anchor_patch.y = sy;
                out.angle_snapped  = true;
            }
        }
        return out;
    }

    void push_sample_locked(double pressure, int64_t timestamp_ms) noexcept {
        if (timestamp_ms <= 0 && active_stroke_.ring_count > 0u) {
            const size_t prev_slot = (active_stroke_.ring_head + kMaxRingSamples - 1u) % kMaxRingSamples;
            if (active_stroke_.ring[prev_slot].timestamp_ms > 0) {
                timestamp_ms = active_stroke_.ring[prev_slot].timestamp_ms;
            }
        }
        active_stroke_.ring[active_stroke_.ring_head] = SamplePoint{ pressure, timestamp_ms };
        active_stroke_.ring_head = (active_stroke_.ring_head + 1u) % kMaxRingSamples;
        if (active_stroke_.ring_count < kMaxRingSamples) {
            ++active_stroke_.ring_count;
        }
    }

    SamplePoint get_ring_sample_locked(size_t logical_idx) const noexcept {
        const size_t start = (active_stroke_.ring_head + kMaxRingSamples - active_stroke_.ring_count) % kMaxRingSamples;
        return active_stroke_.ring[(start + logical_idx) % kMaxRingSamples];
    }

    // Pen-lift tail filter for freehand stroke endpoints:
    //   1. Extracts the recent end window (last 80ms up to 12 samples, or last 8 samples
    //      if timestamps are unavailable/constant).
    //   2. Strips trailing near-zero lift-off packets (<= 0.015, or <= 0.03 when < 15% peak).
    //   3. Walks back across a monotonically falling lift-off tail within 60ms while below
    //      75% of the recent window peak.
    //   4. Noisy-bounce guard: if a 1-2 packet ADC jitter spike interrupted the falling ramp
    //      within <= 20ms at < 50% of window peak, recovers the last sample >= 70% of peak.
    double compute_settled_end_pressure_locked(bool& out_filtered) const noexcept {
        out_filtered = false;
        const size_t n = active_stroke_.ring_count;
        if (n == 0u) {
            return (active_stroke_.peak_pressure > 0.0)
                       ? std::clamp(active_stroke_.peak_pressure, kMinStylusPressure, kMaxStylusPressure)
                       : 1.0;
        }

        SamplePoint seq[kMaxRingSamples]{};
        for (size_t i = 0; i < n; ++i) {
            seq[i] = get_ring_sample_locked(i);
        }

        const int64_t t_end = seq[n - 1u].timestamp_ms;
        const bool has_valid_time = (t_end > 0) && (seq[n - 1u].timestamp_ms > seq[0].timestamp_ms);

        size_t win_start = n - 1u;
        if (has_valid_time) {
            const size_t min_start = (n > kMaxRecentSamples) ? (n - kMaxRecentSamples) : 0u;
            while (win_start > min_start) {
                const int64_t dt = t_end - seq[win_start - 1u].timestamp_ms;
                if (dt > kRecentWindowMs) break;
                --win_start;
            }
        } else {
            win_start = (n > kFallbackWindowSamples) ? (n - kFallbackWindowSamples) : 0u;
        }

        double window_peak = 0.0;
        for (size_t i = win_start; i < n; ++i) {
            if (seq[i].pressure > window_peak) window_peak = seq[i].pressure;
        }
        if (window_peak <= 0.0) {
            return (active_stroke_.peak_pressure > 0.0)
                       ? std::clamp(active_stroke_.peak_pressure, kMinStylusPressure, kMaxStylusPressure)
                       : 1.0;
        }

        size_t idx = n - 1u;

        // Step 1: Strip trailing near-zero lift-off packets.
        while (idx > win_start) {
            const double p = seq[idx].pressure;
            const bool is_zero_tail = (p <= kNearZeroPressure) ||
                                      (p <= 0.03 && p < 0.15 * window_peak);
            if (!is_zero_tail) break;
            --idx;
            out_filtered = true;
        }

        const size_t idx_after_zero = idx;

        // Step 2: Strip monotonically falling lift-off ramp inside the lift window.
        size_t steps_back = 0u;
        while (idx > win_start) {
            const bool in_lift_window = has_valid_time
                                            ? ((t_end - seq[idx].timestamp_ms) <= kLiftTailWindowMs)
                                            : (steps_back < 6u);
            if (!in_lift_window) break;
            if (seq[idx].pressure >= kLiftDropRatio * window_peak) break;
            if (seq[idx - 1u].pressure <= seq[idx].pressure + kMonotonicEps) break;
            --idx;
            ++steps_back;
            out_filtered = true;
        }

        // Step 3: Noisy-bounce guard — only if we stopped deeply below window_peak (< 50%)
        // on a very brief low-pressure tail (<= 2 low samples or <= 20ms plateau), never on
        // an intentional settled light taper!
        if (seq[idx].pressure < kBounceDropRatio * window_peak) {
            size_t low_run_count = 0u;
            size_t low_run_first = idx;
            for (size_t j = idx_after_zero + 1u; j > win_start; --j) {
                const size_t k = j - 1u;
                if (seq[k].pressure < kBounceDropRatio * window_peak) {
                    ++low_run_count;
                    low_run_first = k;
                } else {
                    break;
                }
            }
            const int64_t low_span_ms = has_valid_time
                                            ? (seq[idx_after_zero].timestamp_ms - seq[low_run_first].timestamp_ms)
                                            : 0;
            const bool short_bounce = (low_run_count <= 2u) ||
                                      (has_valid_time && low_span_ms <= kBounceMaxPlateauMs && low_run_count <= 3u);
            if (short_bounce) {
                for (size_t j = idx; j > win_start; --j) {
                    const size_t k = j - 1u;
                    const bool within_window = has_valid_time
                                                   ? ((t_end - seq[k].timestamp_ms) <= kLiftTailWindowMs)
                                                   : ((idx - k) <= 6u);
                    if (!within_window) break;
                    if (seq[k].pressure >= kBounceRestoreRatio * window_peak) {
                        idx = k;
                        out_filtered = true;
                        break;
                    }
                }
            }
        }

        const double chosen = seq[idx].pressure;
        if (chosen <= 0.0) {
            out_filtered = true;
            return std::clamp(window_peak, kMinStylusPressure, kMaxStylusPressure);
        }
        return std::clamp(chosen, kMinStylusPressure, kMaxStylusPressure);
    }

    const CanvasSlot* find_canvas_slot_locked(const void* canvas_model) const noexcept {
        for (const auto& slot : canvas_slots_) {
            if (slot.canvas_model == canvas_model) return &slot;
        }
        return nullptr;
    }

    CanvasSlot* find_canvas_slot_mut_locked(const void* canvas_model) noexcept {
        for (auto& slot : canvas_slots_) {
            if (slot.canvas_model == canvas_model) return &slot;
        }
        return nullptr;
    }

    CanvasSlot* get_or_alloc_canvas_slot_locked(const void* canvas_model) noexcept {
        if (!canvas_model) return nullptr;
        ++lru_tick_;
        size_t victim = 0u;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < kCanvasSlots; ++i) {
            if (canvas_slots_[i].canvas_model == canvas_model) {
                canvas_slots_[i].last_used_tick = lru_tick_;
                return &canvas_slots_[i];
            }
            if (canvas_slots_[i].canvas_model == nullptr) {
                victim = i;
                oldest = 0u;
            } else if (canvas_slots_[i].last_used_tick < oldest) {
                oldest = canvas_slots_[i].last_used_tick;
                victim = i;
            }
        }
        canvas_slots_[victim]                = CanvasSlot{};
        canvas_slots_[victim].canvas_model   = canvas_model;
        canvas_slots_[victim].last_used_tick = lru_tick_;
        return &canvas_slots_[victim];
    }

    void store_canvas_prev_locked(const void* canvas_model, double pressure, bool is_stylus) noexcept {
        CanvasSlot* slot = get_or_alloc_canvas_slot_locked(canvas_model);
        if (!slot) return;
        const double clamped = std::isfinite(pressure)
                                   ? std::clamp(pressure, kMinStylusPressure, kMaxStylusPressure)
                                   : 1.0;
        slot->prev_pressure  = clamped;
        slot->prev_is_stylus = is_stylus;
        slot->has_prev       = true;
        slot->has_prev_xy    = false;
    }

    SRWLOCK            lock_ = SRWLOCK_INIT;
    ActiveStroke       active_stroke_{};
    PendingCommit      pending_commit_{};
    DeferredShiftPress deferred_{};
    CanvasSlot         canvas_slots_[kCanvasSlots]{};
    uint64_t           lru_tick_ = 0;

    // Atomic fast-path state for deferred Shift+Stylus capture & modifier replay
    std::atomic<bool>     deferred_active_{false};
    std::atomic<bool>     replay_shift_armed_{false};
    std::atomic<uint32_t> replay_shift_tid_{0u};
    std::atomic<void*>    replay_shift_tool_ctx_{nullptr};

    // Brush packets without a stroke (route_brush_drag / route_brush_up)
    std::atomic<uint32_t>   swallow_until_up_{0u};
    std::atomic<uintptr_t>  stroke_pool_ptr_{0u};      // 0 = stroke check off
    std::atomic<uintptr_t>  predicted_pool_ptr_{0u};
    std::atomic<GuardLogFn> guard_log_fn_{nullptr};
    std::atomic<uint64_t>   last_guard_log_ms_{0u};
    std::atomic<uint32_t>   last_lost_cause_{0u};      // LostPressCause
    std::atomic<uint64_t>   lost_presses_[static_cast<size_t>(LostPressCause::Count)]{};
    std::atomic<uint64_t>   guard_drags_{0u};
    std::atomic<uint64_t>   guard_ups_{0u};
    std::atomic<uint64_t>   swallowed_drags_{0u};
    std::atomic<uint64_t>   swallowed_ups_{0u};
    std::atomic<uint64_t>   last_check_{0u};           // packed BrushStrokeCheck, see check_stroke
    std::atomic<uint64_t>   last_check_ms_{0u};
    std::atomic<int32_t>    last_down_handled_{-1};
    std::atomic<uint64_t>   last_down_ms_{0u};
    std::atomic<uint64_t>   last_held_ms_{0u};
    std::atomic<uint64_t>   attach_ms_{0u};

    // Atomic TID-scoped arming gate (zero static PE TLS)
    std::atomic<bool>     armed_{false};
    std::atomic<uint32_t> armed_tid_{0u};
    std::atomic<float>    armed_p_start_{1.0f};
    std::atomic<float>    armed_p_end_{1.0f};

    // Lock-free telemetry counters
    std::atomic<uint64_t> shift_lines_enhanced_{0u};
    std::atomic<uint64_t> points_modulated_{0u};
    std::atomic<uint64_t> mouse_fallbacks_{0u};
    std::atomic<uint64_t> lift_tail_filtered_{0u};
    std::atomic<uint64_t> bypass_disabled_{0u};
    std::atomic<uint64_t> finish_rejected_{0u};
    std::atomic<uint64_t> bounds_clamped_{0u};
    std::atomic<uint64_t> deferred_commits_{0u};
    std::atomic<uint64_t> deferred_drag_commits_{0u};
    std::atomic<uint64_t> deferred_cancels_{0u};
    std::atomic<uint64_t> deferred_peak_samples_{0u};
    std::atomic<uint64_t> angle_snaps_{0u};
    std::atomic<uint64_t> preview_snaps_{0u};
    std::atomic<uint64_t> preview_key_refreshes_{0u};
    std::atomic<bool>     last_preview_snapped_{false};
    std::atomic<uint32_t> last_preview_deg_x10_{150u};
    std::atomic<uint32_t> preview_refresh_tid_{0u};
    std::atomic<uint64_t> undo_restores_{0u};
    std::atomic<uint64_t> coord_fallbacks_{0u};
    std::atomic<KeyDownQueryFn> key_query_{&ShiftLinePressureEngine::default_key_down};
    std::atomic<uint32_t> last_down_defer_rej_{0u};
    std::atomic<uint32_t> non_deferred_rej_mask_{0u};
    std::atomic<int32_t>  last_rej_tool_mode_{0};
    std::atomic<int32_t>  last_rej_tool_flag_{0};
    std::atomic<uint32_t> last_p_start_milli_{1000u};
    std::atomic<uint32_t> last_p_end_milli_{1000u};
};

inline ShiftLinePressureEngine& shift_line_pressure_engine() noexcept {
    static ShiftLinePressureEngine s_engine;
    return s_engine;
}

} // namespace csp_turbo
