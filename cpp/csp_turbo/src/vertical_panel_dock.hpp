#pragma once

// ============================================================================
// CSP-Turbo Feature: Side-by-Side Panel Docking (Vertical Divider Splits)
// ============================================================================
// Enables docking Clip Studio Paint panels side by side with a native
// draggable vertical divider inside any palette dock column.
//
// Architecture (CSP 5.2.1.0, Option A — Native Nested Horizontal PWDock):
//   Stock CSP's PWDock (vtable RVA 0x4CD9940, sizeof 0x290) already implements
//   full horizontal (orient=1) and vertical (orient=2) layout, DPI-scaled
//   vertical divider painting in Dark/Light themes, IDC_SIZEWE resize cursor,
//   min/max-clamped drag resizing, collapsed-icon aggregation, and workspace
//   serialization. Stock PWBooth::OnDropView only proposes center tab-merge
//   (marker_type=8) and parent column PWDock(orient=2)::OnDropView only checks
//   top/bottom edges (marker_type=6/7).
//
//   This engine extends palette drag-and-drop cleanly via 3 surgical hooks
//   (zero collision with DragHandler @ 0x1E88D80):
//     1. PWBooth::OnDropView     (RVA 0x1CAC4D0, 16B prologue):
//        Detects Left/Right vertical-split drop zones inside any docked
//        PWBooth (excluding tab bar & top/bottom stacking margins), emitting
//        CSP's native red vertical insert bar (marker_type=2 Left / 4 Right)
//        sized via GetInsertMarkerHalfThick (RVA 0x1E7E010).
//     2. PWBooth::ExecuteDrop    (RVA 0x1CA2010, 21B prologue):
//        Handles both docked and floating drops (both whole PWBooth and single
//        tab detach+wrap). Wraps target + dropped panels inside a native
//        horizontal PWDock(orient=1, flags=0x000B: resizable|accept_drops|
//        auto_hide_when_children_hidden) inserted BEFORE reparenting target so
//        the parent column never drops to 0 slots; or inserts directly into an
//        existing horizontal split row for 3+ side-by-side panels.
//     3. PWDock::OnChildRemoved  (RVA 0x1C7A2E0, 19B prologue):
//        When a side-by-side split row drops to 1 remaining pane (after a
//        panel is dragged away or closed), cleanly promotes the remaining pane
//        back into the parent column at full width and lets CSP's native
//        empty-dock teardown remove the temporary horizontal PWDock wrapper.
//     4. Vertical Divider Drag-to-Resize (PreTranslateMessage + Cursor Override):
//        Stock CSP disables horizontal hit-test insets on orient==1 PWDocks
//        whenever "Fix Width of Palette Dock" (g_5F8BA20 == 1) is enabled, and
//        child PWBooths report SDockSlot::minW = 168px (summing to 336px, which
//        leaves 0px drag slack inside standard ~236-240px palette columns).
//        This engine intercepts mouse/Windows-Ink/Wintab drag events directly
//        along the live vertical divider seam between adjacent side-by-side
//        panes, keeps IDC_SIZEWE locked via resolve_overlay_desired_cursor,
//        clamps pane widths safely (>= 64px hard floor), updates child rects +
//        SDockSlot::minW/curW + PWView::Invalidate in real time, and persists
//        the dragged ratios to SplitRegistry / csp_turbo_panel_splits.ini.
//
// Safety invariants:
//   - Every live CSP memory access is guarded by __try/__except leaf helpers
//     with strict pointer alignment, canonical range, vtable, and vector-bound
//     checks.
//   - All pure geometry, hit-testing, layout-clamping, lifecycle, persistence,
//     and synthetic struct-validation primitives are decoupled for exhaustive
//     /W4 /WX unit testing without a live CSP process.
//   - Hot-reload and unload safe (zero leaked handles, zero dangling state).
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "csp_theme.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace csp_turbo {
namespace vpanel {

// ============================================================================
// 1. Verified CSP 5.2.1.0 RVAs, Prologues, and Struct Layout Offsets
// ============================================================================
namespace rva {
// Hook targets (all 0-RIP-relative, 0-branch instruction-boundary prologues)
inline constexpr uint64_t kHookBoothOnDropView      = 0x1CAC4D0ULL; // 16 bytes
inline constexpr uint64_t kHookBoothExecuteDrop     = 0x1CA2010ULL; // 21 bytes
inline constexpr uint64_t kHookDockOnChildRemoved   = 0x1C7A2E0ULL; // 19 bytes

// Vtables (verified against binary + live CSP 5.2.1.0 memory)
inline constexpr uint64_t kVtablePWDock             = 0x4CD9940ULL;
inline constexpr uint64_t kVtablePWDockContainer    = 0x4CDA7D0ULL;
inline constexpr uint64_t kVtablePWBooth            = 0x4CDB378ULL;
inline constexpr uint64_t kVtablePWSash             = 0x4CD0EC0ULL;
inline constexpr uint64_t kVtablePWView             = 0x4CC59B0ULL;

// Globals & lookup tables (verified against binary + live CSP 5.2.1.0 memory)
inline constexpr uint64_t kGlobalDropViewSymAnchor  = 0x5F8B2A0ULL;
inline constexpr uint64_t kGlobalAppContextPtr      = 0x5F860D0ULL;
inline constexpr uint64_t kGlobalFixDockWidth       = 0x5F8BA20ULL; // int32_t: "Fix Width of Palette Dock"
inline constexpr uint64_t kGlobalTouchDragLock      = 0x5F7F810ULL; // int32_t: touch-mode separator drag lock
inline constexpr uint64_t kTableDockMgrPrimes       = 0x4B55CA0ULL;

// Verified native CSP helper functions
inline constexpr uint64_t kHelperEventGetId         = 0x0713770ULL;
inline constexpr uint64_t kHelperSymIdGet           = 0x1A097A0ULL;
inline constexpr uint64_t kHelperSharedPtrDtor      = 0x018DB70ULL;
inline constexpr uint64_t kHelperDetachedTabDtor    = 0x02B4350ULL;
inline constexpr uint64_t kHelperDpiPairCtor        = 0x2180C00ULL;
inline constexpr uint64_t kHelperSLengthGetPx       = 0x1B45810ULL; // int32_t(const void* slength)
inline constexpr uint64_t kHelperSLengthSetPx       = 0x1A8A170ULL; // void(void* slength, int32_t px)

inline constexpr uint64_t kHelperViewGetLocalRect   = 0x19EBAC0ULL;
inline constexpr uint64_t kHelperViewInvalidate     = 0x19EE0C0ULL; // void(void* view)
inline constexpr uint64_t kHelperViewGetDpiInfo     = 0x19EEF50ULL;
inline constexpr uint64_t kHelperViewSetDpiInfo     = 0x19F8720ULL;
inline constexpr uint64_t kHelperViewGetRectParent  = 0x19EF490ULL;
inline constexpr uint64_t kHelperViewGetRootView    = 0x19F1330ULL; // BoostSp*(void* view, BoostSp* out)
inline constexpr uint64_t kHelperViewGetSharedSelf  = 0x19F15D0ULL;
inline constexpr uint64_t kHelperViewIsTreeVisible  = 0x19F3EE0ULL; // int32_t(void* view)
inline constexpr uint64_t kHelperViewConvertToWin   = 0x19F5010ULL; // void(void* view, RectI* out, const RectI* in)
inline constexpr uint64_t kHelperViewRemoveParent   = 0x19F6BD0ULL;
inline constexpr uint64_t kHelperViewSetAutoResize  = 0x0E56710ULL;
inline constexpr uint64_t kHelperWindowClampScreen  = 0x1A196A0ULL;

inline constexpr uint64_t kHelperDockCreate         = 0x1C76C90ULL;
inline constexpr uint64_t kHelperDockSetOrientation = 0x1C75B60ULL;
inline constexpr uint64_t kHelperDockSetFlags       = 0x1C75B80ULL;
inline constexpr uint64_t kHelperDockSet28C         = 0x0717060ULL;
inline constexpr uint64_t kHelperDockAppend         = 0x1C6ECA0ULL;
inline constexpr uint64_t kHelperDockInsertBefore   = 0x1C72890ULL;
inline constexpr uint64_t kHelperDockSyncSizes      = 0x1C75BA0ULL;
inline constexpr uint64_t kHelperDockOnHitInsetChg  = 0x1C7BB40ULL; // void(void* dock)
inline constexpr uint64_t kHelperDockUpdateIcons    = 0x1C7C090ULL;
inline constexpr uint64_t kHelperDockUpdateMinMax   = 0x1C7CB40ULL;
inline constexpr uint64_t kHelperDockLayout         = 0x1C7C1E0ULL;
inline constexpr uint64_t kHelperDockUnpackQuery    = 0x1C71D40ULL;
inline constexpr uint64_t kHelperDockPackResult     = 0x1C7B030ULL;
inline constexpr uint64_t kHelperMarkerHalfThick    = 0x1E7E010ULL;

inline constexpr uint64_t kHelperBoothPreDetach     = 0x1CA2CB0ULL;
inline constexpr uint64_t kHelperBoothFindTabIndex  = 0x1CA2D60ULL;
inline constexpr uint64_t kHelperBoothDetachTab     = 0x1CA8170ULL;
inline constexpr uint64_t kHelperBoothWrapInBooth   = 0x1CA95F0ULL;
inline constexpr uint64_t kHelperBoothGetContentRc  = 0x1CA4160ULL;
inline constexpr uint64_t kHelperBoothGetTabBarRc   = 0x1CA3E00ULL;

inline constexpr uint64_t kHelperDockIsPalAttached  = 0x1CA7D60ULL;
inline constexpr uint64_t kHelperDockCreateFloating = 0x1C50AC0ULL;
} // namespace rva

// Exact verified prologues for CSP 5.2.1.0
inline constexpr uint8_t kPrologueBoothOnDropView[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x18, // mov [rsp+18h], rbx
    0x55,                         // push rbp
    0x56,                         // push rsi
    0x57,                         // push rdi
    0x41, 0x54,                   // push r12
    0x41, 0x55,                   // push r13
    0x41, 0x56,                   // push r14
    0x41, 0x57                    // push r15
};

inline constexpr uint8_t kPrologueBoothExecuteDrop[21] = {
    0x40, 0x55,                                     // push rbp
    0x53,                                           // push rbx
    0x56,                                           // push rsi
    0x57,                                           // push rdi
    0x41, 0x54,                                     // push r12
    0x41, 0x55,                                     // push r13
    0x41, 0x56,                                     // push r14
    0x41, 0x57,                                     // push r15
    0x48, 0x8D, 0xAC, 0x24, 0xF8, 0xFE, 0xFF, 0xFF  // lea rbp, [rsp-108h]
};

inline constexpr uint8_t kPrologueDockOnChildRemoved[19] = {
    0x48, 0x89, 0x54, 0x24, 0x10, // mov [rsp+10h], rdx
    0x53,                         // push rbx
    0x55,                         // push rbp
    0x56,                         // push rsi
    0x57,                         // push rdi
    0x41, 0x54,                   // push r12
    0x41, 0x56,                   // push r14
    0x41, 0x57,                   // push r15
    0x48, 0x83, 0xEC, 0x60        // sub rsp, 60h
};

// Verified struct field offsets (CSP 5.2.1.0)
namespace off {
// PWView
inline constexpr size_t kViewVtable              = 0x00;
inline constexpr size_t kViewSelfWeakPx          = 0x18;
inline constexpr size_t kViewSelfWeakCtrl        = 0x20;
inline constexpr size_t kViewParentWeakPx        = 0x28;
inline constexpr size_t kViewParentWeakCtrl      = 0x30;
inline constexpr size_t kViewChildrenHead        = 0x38;
inline constexpr size_t kViewChildrenSize        = 0x40;
inline constexpr size_t kViewRect                = 0xB0; // int32_t[4] {l, t, r, b}
inline constexpr size_t kViewVisible             = 0xCC; // int32_t (0/1)

// PWView vtable byte offsets
inline constexpr size_t kViewVslotSetRect        = 0x40; // slot 8:  void(this, const int32_t[4])
inline constexpr size_t kViewVslotSetVisible     = 0x60; // slot 12: void(this, int32_t)
inline constexpr size_t kViewVslotSetEnabled     = 0x68; // slot 13: void(this, int32_t)
inline constexpr size_t kViewVslotRectToScreen   = 0xC8; // slot 25: void(this, int32_t out[4], const int32_t in[4])
inline constexpr size_t kViewVslotPtFromScreen   = 0xD0; // slot 26: void(this, int32_t out[2], const int32_t in[2])

// PWDock (extends PWView, sizeof == 0x290)
inline constexpr size_t kDockSize                = 0x290;
inline constexpr size_t kDockSlotsBegin          = 0x240;
inline constexpr size_t kDockSlotsEnd            = 0x248;
inline constexpr size_t kDockSlotsCap            = 0x250;
inline constexpr size_t kDockOrientation         = 0x258; // int32_t: 1=Horizontal, 2=Vertical
inline constexpr size_t kDockFlags               = 0x25C; // uint32_t
inline constexpr size_t kDockActiveSepIdx        = 0x268; // int32_t (-1 idle)
inline constexpr size_t kDockDragSnapBegin       = 0x270;
inline constexpr size_t kDockFlag28C             = 0x28C; // int32_t (1 on every live CSP PWDock)

// URApplication -> DockWindowManager palette registry (verified live in CSP 5.2.1.0)
inline constexpr size_t kUrAppDockMgr            = 0x528;
inline constexpr size_t kDockMgrCount            = 0x08;  // size_t
inline constexpr size_t kDockMgrPrimeIdx         = 0x20;  // size_t (< 29)
inline constexpr size_t kDockMgrBuckets          = 0x30;  // void**
inline constexpr size_t kDockMgrNodeNext         = 0x00;  // void*
inline constexpr size_t kDockMgrNodeKey          = 0x08;  // PWString (0x30 bytes)
inline constexpr size_t kDockMgrNodeEntry        = 0x38;  // SPaletteEntry (starts with BoostSp view)

// SDockSlot (element of PWDock slots vector, sizeof == 0xB8)
inline constexpr size_t kSlotSize                = 0xB8;
inline constexpr size_t kSlotViewPx              = 0x00;
inline constexpr size_t kSlotViewCtrl            = 0x08;
inline constexpr size_t kSlotPrefW               = 0x10;
inline constexpr size_t kSlotPrefH               = 0x20;
inline constexpr size_t kSlotMinW                = 0x30;
inline constexpr size_t kSlotMinH                = 0x40;
inline constexpr size_t kSlotMaxW                = 0x50;
inline constexpr size_t kSlotMaxH                = 0x60;
inline constexpr size_t kSlotPolicyH             = 0x70;
inline constexpr size_t kSlotPolicyV             = 0x74;
inline constexpr size_t kSlotCurW                = 0x88;
inline constexpr size_t kSlotCurH                = 0x98;

// PWBooth (extends PWView)
inline constexpr size_t kBoothTabsBegin          = 0x240;
inline constexpr size_t kBoothTabsEnd            = 0x248;
inline constexpr size_t kBoothTabBarPx           = 0x268;
inline constexpr size_t kBoothTabBarCtrl         = 0x270;
inline constexpr size_t kBoothFlags              = 0x2A8;
inline constexpr size_t kBoothTabEntrySize       = 0x158;

// Boost sp_counted_base
inline constexpr size_t kSpCtrlVtable            = 0x00;
inline constexpr size_t kSpCtrlUses              = 0x08;
inline constexpr size_t kSpCtrlWeaks             = 0x0C;

// Root view (PWSash) -> PWWindow -> OSWindow -> HWND chain (verified live on CSP 5.2.1.0)
inline constexpr size_t kRootViewWindowPx        = 0x240;
inline constexpr size_t kRootViewWindowCtrl      = 0x248;
inline constexpr size_t kPwWindowValidFlag       = 0x18;
inline constexpr size_t kPwWindowOsWindowPtr     = 0x20;
inline constexpr size_t kOsWindowHwnd            = 0xD0;
} // namespace off

// Native PWDock orientation values
enum class DockOrient : int32_t {
    Horizontal = 1, // Side-by-side left-to-right with vertical divider(s)
    Vertical   = 2  // Stacked top-to-bottom with horizontal divider(s)
};

// Native PWDock flag bits
namespace dock_flags {
inline constexpr uint32_t kResizableDividers     = 0x0001u;
inline constexpr uint32_t kAcceptsBoothDrops     = 0x0002u;
inline constexpr uint32_t kAutoHideWhenAllHidden = 0x0008u;
inline constexpr uint32_t kMainShellMask         = 0x01F0u; // Shell-root flags (0x8F/0x109/0x1A3) never set on palette split docks
inline constexpr uint32_t kKeepAliveWhenEmpty    = 0x0800u;
inline constexpr uint32_t kNestedHorizontalSplit =
    kResizableDividers | kAcceptsBoothDrops | kAutoHideWhenAllHidden; // 0x000B
} // namespace dock_flags

// Native SDockDropViewResult::marker_type values
enum class DropMarkerType : int32_t {
    None            = 1,
    LeftVertical    = 2,
    MiddleVertical  = 3,
    RightVertical   = 4,
    HorizontalBar   = 6,
    BottomHorizBar  = 7,
    CenterOutline   = 8
};

// Native SDockDropViewResult::drop_action_kind values
enum class DropActionKind : int32_t {
    TabMerge        = 1,
    InsertIntoDock  = 2,
    InsertContainer = 3,
    WrapEdgeLeft    = 4,
    WrapEdgeTop     = 5,
    WrapEdgeRight   = 6,
    WrapEdgeBottom  = 7,
    BottomDock      = 8,
    FloatWindow     = 9
};

// Binary-exact ABI structs matching CSP 5.2.1.0
struct BoostSp {
    void* px   = nullptr;
    void* ctrl = nullptr;
};
static_assert(sizeof(BoostSp) == 16, "BoostSp must be 16 bytes");

struct RectI {
    int32_t left   = 0;
    int32_t top    = 0;
    int32_t right  = 0;
    int32_t bottom = 0;

    constexpr int32_t width()  const noexcept { return right - left; }
    constexpr int32_t height() const noexcept { return bottom - top; }
    constexpr bool    empty()  const noexcept { return right <= left || bottom <= top; }
    constexpr bool contains(int32_t x, int32_t y) const noexcept {
        return x >= left && x < right && y >= top && y < bottom;
    }
    constexpr bool operator==(const RectI& o) const noexcept {
        return left == o.left && top == o.top && right == o.right && bottom == o.bottom;
    }
};
static_assert(sizeof(RectI) == 16, "RectI must match CSP int32_t[4]");

struct SDropViewQuery {
    int32_t pt_x           = 0; // +0x00 (target view local X)
    int32_t pt_y           = 0; // +0x04 (target view local Y)
    BoostSp dragged_view{};     // +0x08 (owned shared_ptr; must release via SharedPtr::Dtor)
    int32_t drag_kind_flag = 0; // +0x18 (0 = normal palette/tab drag)
    int32_t extra_a        = 0; // +0x1C
    int32_t extra_b        = 0; // +0x20
    int32_t tab_only_flag  = 0; // +0x24
    int32_t extra_c        = 0; // +0x28
};
static_assert(offsetof(SDropViewQuery, dragged_view) == 0x08, "SDropViewQuery.dragged_view offset");
static_assert(offsetof(SDropViewQuery, drag_kind_flag) == 0x18, "SDropViewQuery.drag_kind_flag offset");
static_assert(offsetof(SDropViewQuery, tab_only_flag) == 0x24, "SDropViewQuery.tab_only_flag offset");

struct SDockDropViewResult {
    BoostSp dock_container_view{}; // +0x00
    BoostSp target_container{};    // +0x10
    BoostSp insert_before_view{};  // +0x20
    int32_t marker_type      = 1;  // +0x30
    RectI   marker_rect{};         // +0x34 (screen coordinates)
    int32_t drop_pos[2]{0, 0};     // +0x44
    int32_t drop_action_kind = 0;  // +0x4C
};
static_assert(sizeof(SDockDropViewResult) == 0x50, "SDockDropViewResult must be 0x50 bytes");
static_assert(offsetof(SDockDropViewResult, target_container) == 0x10, "target_container offset");
static_assert(offsetof(SDockDropViewResult, insert_before_view) == 0x20, "insert_before_view offset");
static_assert(offsetof(SDockDropViewResult, marker_type) == 0x30, "marker_type offset");
static_assert(offsetof(SDockDropViewResult, marker_rect) == 0x34, "marker_rect offset");
static_assert(offsetof(SDockDropViewResult, drop_action_kind) == 0x4C, "drop_action_kind offset");

// Safety caps
inline constexpr uint32_t kMaxDockSlotsValid     = 64u;
inline constexpr uint32_t kMaxBoothTabsValid     = 64u;
inline constexpr uint32_t kMaxSplitPanesPerRow   = 4u;
inline constexpr uint32_t kDefaultMinPaneWidthPx = 120u;
inline constexpr uint32_t kMinAllowedMinWidthPx  = 64u;
inline constexpr uint32_t kMaxAllowedMinWidthPx  = 400u;

// ============================================================================
// 2. Native CSP Theme Metrics & Visual Styling
// ============================================================================
struct VerticalDockThemeMetrics {
    COLORREF drop_bar_fill    = RGB(0xE0, 0x3A, 0x3A); // Matches CSP native red dock bar
    COLORREF drop_bar_border  = RGB(0xFF, 0x62, 0x62);
    COLORREF divider_fill     = RGB(0x36, 0x36, 0x36); // Matches CSP palette dock separator
    COLORREF divider_border   = RGB(0x64, 0x64, 0x64);
    COLORREF divider_hover    = RGB(0x5E, 0x76, 0xA0); // CSP accent hover cue
    COLORREF divider_active   = RGB(0x6E, 0x87, 0xB4);
    int32_t  divider_px       = 4;                     // DPI-scaled vertical splitter thickness
    int32_t  marker_half_px   = 8;                     // DPI-scaled red drop bar half-thickness (16px bar @ 100%)
    bool     is_dark          = true;
    LPCTSTR  resize_cursor_id = IDC_SIZEWE;
};

inline int32_t scale_px_dpi(int32_t base_px, float dpi_scale) noexcept {
    const float clamped = std::clamp(dpi_scale, 0.5f, 4.0f);
    const int32_t out = static_cast<int32_t>(std::lround(static_cast<double>(base_px) * static_cast<double>(clamped)));
    return std::max<int32_t>(1, out);
}

inline VerticalDockThemeMetrics build_theme_metrics(const CspThemePalette& pal, float dpi_scale = 1.0f) noexcept {
    VerticalDockThemeMetrics m{};
    m.is_dark          = pal.is_dark;
    m.drop_bar_fill    = pal.is_dark ? RGB(0xE0, 0x3A, 0x3A) : RGB(0xD8, 0x2C, 0x2C);
    m.drop_bar_border  = pal.is_dark ? RGB(0xFF, 0x66, 0x66) : RGB(0xB8, 0x1E, 0x1E);
    m.divider_fill     = pal.header_bg;
    m.divider_border   = pal.group_border;
    m.divider_hover    = pal.accent;
    m.divider_active   = pal.accent_hover;
    m.divider_px       = scale_px_dpi(4, dpi_scale);
    m.marker_half_px   = scale_px_dpi(8, dpi_scale);
    m.resize_cursor_id = IDC_SIZEWE;
    return m;
}

// ============================================================================
// 3. Pure Drop-Zone Hit-Testing (Left/Right Vertical Split vs Top/Bottom/Center)
// ============================================================================
enum class DropZoneKind : uint8_t {
    None          = 0,
    LeftSplit     = 1,
    RightSplit    = 2,
    TopEdge       = 3,
    BottomEdge    = 4,
    CenterTab     = 5,
    TabBarReorder = 6
};

enum class SplitSide : uint8_t {
    Left  = 0,
    Right = 1
};

struct DropZoneConfig {
    float    side_edge_ratio       = 0.24f; // Inner left/right trigger fraction of panel width
    int32_t  side_edge_min_px      = 20;    // Base @ 100% DPI
    int32_t  side_edge_max_px      = 68;    // Base @ 100% DPI
    float    vert_edge_ratio       = 0.14f; // Top/bottom band preserved for vertical stacking
    int32_t  vert_edge_min_px      = 14;    // Base @ 100% DPI
    int32_t  vert_edge_max_px      = 36;    // Base @ 100% DPI
    int32_t  min_pane_width_px     = static_cast<int32_t>(kDefaultMinPaneWidthPx); // Base @ 100% DPI
    int32_t  divider_px            = 4;     // Base @ 100% DPI
    int32_t  marker_half_thick_px  = 8;     // Base @ 100% DPI (matches 0x1E7E010)
    uint32_t max_panes_per_row     = kMaxSplitPanesPerRow;
};

struct DropZoneHit {
    DropZoneKind   zone        = DropZoneKind::None;
    DropMarkerType marker_type = DropMarkerType::None;
    RectI          marker_rect{};  // In same coordinate space as target_rect
    bool           blocked_by_min_width = false;
    bool           blocked_by_max_panes = false;
};

// Computes CSP's exact native vertical/horizontal drop bar rect (mirrors PWDock @ 0x1C6F1D0)
inline RectI compute_native_marker_rect(
    const RectI& target_rect,
    DropMarkerType marker_type,
    int32_t half_thick_px
) noexcept {
    const int32_t h = std::max<int32_t>(2, half_thick_px);
    const int32_t full_bar = h * 2;
    const int32_t w = target_rect.width();
    const int32_t ht = target_rect.height();
    if (w <= 0 || ht <= 0) return {};

    switch (marker_type) {
        case DropMarkerType::LeftVertical: {
            const int32_t bar_w = std::min(full_bar, w);
            return { target_rect.left, target_rect.top, target_rect.left + bar_w, target_rect.bottom };
        }
        case DropMarkerType::RightVertical: {
            const int32_t bar_w = std::min(full_bar, w);
            return { target_rect.right - bar_w, target_rect.top, target_rect.right, target_rect.bottom };
        }
        case DropMarkerType::MiddleVertical: {
            const int32_t cx = target_rect.left + w / 2;
            return { cx - h, target_rect.top, cx + h, target_rect.bottom };
        }
        case DropMarkerType::HorizontalBar: {
            const int32_t bar_h = std::min(full_bar, ht);
            return { target_rect.left, target_rect.top, target_rect.right, target_rect.top + bar_h };
        }
        case DropMarkerType::BottomHorizBar: {
            const int32_t bar_h = std::min(full_bar, ht);
            return { target_rect.left, target_rect.bottom - bar_h, target_rect.right, target_rect.bottom };
        }
        case DropMarkerType::CenterOutline:
            return target_rect;
        case DropMarkerType::None:
        default:
            return {};
    }
}

// Pure drop-zone hit-tester.
// - target_rect: full panel rect (local or screen; cursor must use the same space).
// - tab_bar_rect: panel's tab strip rect (empty if hidden/none).
// - existing_panes_in_row: 1 if target panel is alone in its row, or N if already side-by-side.
// - allow_container_expand: true when host dock column can widen via UpdateMinMaxSize
//   (live CSP PWDockContainer), false when testing strict fixed-width container gating.
inline DropZoneHit hit_test_panel_drop_zone(
    const RectI& target_rect,
    const RectI& tab_bar_rect,
    int32_t cursor_x,
    int32_t cursor_y,
    const DropZoneConfig& cfg,
    float dpi_scale = 1.0f,
    uint32_t existing_panes_in_row = 1u,
    bool allow_container_expand = false,
    int32_t override_marker_half_px = 0
) noexcept {
    DropZoneHit hit{};
    if (target_rect.empty() || !target_rect.contains(cursor_x, cursor_y)) {
        return hit;
    }

    // 1. Preserve native tab-bar reordering when hovering inside the tab strip.
    if (!tab_bar_rect.empty() && tab_bar_rect.contains(cursor_x, cursor_y)) {
        hit.zone        = DropZoneKind::TabBarReorder;
        hit.marker_type = DropMarkerType::None;
        return hit;
    }

    const int32_t w = target_rect.width();
    const int32_t h = target_rect.height();
    const int32_t half_thick = (override_marker_half_px > 0)
        ? override_marker_half_px
        : scale_px_dpi(cfg.marker_half_thick_px, dpi_scale);

    // 2. Preserve top/bottom stacking bands so vertical column docking remains effortless.
    const int32_t v_min = scale_px_dpi(cfg.vert_edge_min_px, dpi_scale);
    const int32_t v_max = scale_px_dpi(cfg.vert_edge_max_px, dpi_scale);
    int32_t v_band = std::clamp(
        static_cast<int32_t>(std::lround(static_cast<double>(h) * static_cast<double>(cfg.vert_edge_ratio))),
        v_min, v_max);
    // Never let top+bottom bands swallow more than 40% of a very short panel.
    v_band = std::min(v_band, std::max<int32_t>(0, h / 5));

    const int32_t body_top = (!tab_bar_rect.empty() && tab_bar_rect.top <= target_rect.top + 4 &&
                              tab_bar_rect.bottom > target_rect.top && tab_bar_rect.bottom < target_rect.bottom)
        ? tab_bar_rect.bottom
        : target_rect.top;

    if (cursor_y < body_top + v_band) {
        hit.zone        = DropZoneKind::TopEdge;
        hit.marker_type = DropMarkerType::HorizontalBar;
        hit.marker_rect = compute_native_marker_rect(target_rect, DropMarkerType::HorizontalBar, half_thick);
        return hit;
    }
    if (cursor_y >= target_rect.bottom - v_band) {
        hit.zone        = DropZoneKind::BottomEdge;
        hit.marker_type = DropMarkerType::BottomHorizBar;
        hit.marker_rect = compute_native_marker_rect(target_rect, DropMarkerType::BottomHorizBar, half_thick);
        return hit;
    }

    // 3. Check Left / Right vertical split zones inside the panel's body band.
    const int32_t s_min = scale_px_dpi(cfg.side_edge_min_px, dpi_scale);
    const int32_t s_max = scale_px_dpi(cfg.side_edge_max_px, dpi_scale);
    int32_t side_w = std::clamp(
        static_cast<int32_t>(std::lround(static_cast<double>(w) * static_cast<double>(cfg.side_edge_ratio))),
        s_min, s_max);
    // Keep at least 34% center strip for easy tab-merge drops.
    side_w = std::min(side_w, std::max<int32_t>(1, (w * 33) / 100));

    const bool in_left  = (cursor_x <  target_rect.left  + side_w);
    const bool in_right = (cursor_x >= target_rect.right - side_w);

    if (in_left || in_right) {
        const uint32_t panes_now = std::max<uint32_t>(1u, existing_panes_in_row);
        if (panes_now >= cfg.max_panes_per_row) {
            hit.zone                 = DropZoneKind::CenterTab;
            hit.marker_type          = DropMarkerType::CenterOutline;
            hit.marker_rect          = target_rect;
            hit.blocked_by_max_panes = true;
            return hit;
        }

        const int32_t min_pane = scale_px_dpi(cfg.min_pane_width_px, dpi_scale);
        const int32_t div_px   = scale_px_dpi(cfg.divider_px, dpi_scale);
        // Fixed-width container requires space for both panes + divider; expandable CSP
        // dock column requires at least one readable pane width to avoid accidental splits
        // on collapsed icon strips (<= 48px wide).
        const int32_t req_w = allow_container_expand
            ? std::max<int32_t>(min_pane, scale_px_dpi(96, dpi_scale))
            : (min_pane * 2 + div_px);

        if (w < req_w) {
            hit.zone                 = DropZoneKind::CenterTab;
            hit.marker_type          = DropMarkerType::CenterOutline;
            hit.marker_rect          = target_rect;
            hit.blocked_by_min_width = true;
            return hit;
        }

        hit.zone        = in_left ? DropZoneKind::LeftSplit : DropZoneKind::RightSplit;
        hit.marker_type = in_left ? DropMarkerType::LeftVertical : DropMarkerType::RightVertical;
        hit.marker_rect = compute_native_marker_rect(target_rect, hit.marker_type, half_thick);
        return hit;
    }

    // 4. Center zone -> stock CSP tab merge.
    hit.zone        = DropZoneKind::CenterTab;
    hit.marker_type = DropMarkerType::CenterOutline;
    hit.marker_rect = target_rect;
    return hit;
}

// ============================================================================
// 4. Pure Horizontal Split-Ratio Layout & Divider Drag Solver
// ============================================================================
struct SplitPaneSpec {
    uint64_t pane_id = 0;
    int32_t  min_w   = static_cast<int32_t>(kDefaultMinPaneWidthPx);
    int32_t  max_w   = 10000;
    float    ratio   = 0.5f; // Desired share of available content width (excluding dividers)
    bool     visible = true;
};

struct SplitLayoutResult {
    std::vector<RectI>   pane_rects;     // Same length as input panes (empty rect if hidden)
    std::vector<RectI>   divider_rects;  // Length = max(0, visible_count - 1)
    std::vector<size_t>  visible_indices;// Indices into input panes for each visible slot
    int32_t              total_min_w = 0;
    bool                 all_hidden  = false;
};

inline void normalize_pane_ratios(std::vector<SplitPaneSpec>& panes) noexcept {
    double sum = 0.0;
    size_t vis_count = 0;
    for (auto& p : panes) {
        if (!p.visible) continue;
        if (!(p.ratio > 0.0f) || !std::isfinite(p.ratio)) p.ratio = 1.0f;
        sum += static_cast<double>(p.ratio);
        ++vis_count;
    }
    if (vis_count == 0) return;
    if (sum <= 1e-6) {
        const float eq = 1.0f / static_cast<float>(vis_count);
        for (auto& p : panes) {
            if (p.visible) p.ratio = eq;
        }
        return;
    }
    for (auto& p : panes) {
        if (p.visible) {
            p.ratio = static_cast<float>(static_cast<double>(p.ratio) / sum);
        }
    }
}

// Computes exact side-by-side pane rects and vertical divider rects with strict
// min/max clamping so no visible pane collapses to 0 px or clips unreadable controls.
inline SplitLayoutResult compute_horizontal_split_layout(
    const RectI& container_rect,
    const std::vector<SplitPaneSpec>& panes,
    int32_t divider_px
) {
    SplitLayoutResult out{};
    out.pane_rects.resize(panes.size());
    const int32_t div_w = std::max<int32_t>(0, divider_px);

    for (size_t i = 0; i < panes.size(); ++i) {
        if (panes[i].visible) {
            out.visible_indices.push_back(i);
        }
    }

    const size_t n = out.visible_indices.size();
    if (n == 0 || container_rect.empty()) {
        out.all_hidden = (n == 0);
        return out;
    }

    const int32_t total_div_w = static_cast<int32_t>(n > 1 ? (n - 1) : 0) * div_w;
    const int32_t avail_w     = std::max<int32_t>(0, container_rect.width() - total_div_w);

    std::vector<int32_t> mins(n, 0);
    std::vector<int32_t> maxs(n, 10000);
    std::vector<double>  weights(n, 1.0);
    int64_t sum_min = 0;
    double  sum_w   = 0.0;

    for (size_t k = 0; k < n; ++k) {
        const auto& p = panes[out.visible_indices[k]];
        mins[k]    = std::max<int32_t>(1, p.min_w);
        maxs[k]    = std::max<int32_t>(mins[k], p.max_w);
        weights[k] = (p.ratio > 0.0f && std::isfinite(p.ratio)) ? static_cast<double>(p.ratio) : 1.0;
        sum_min   += mins[k];
        sum_w     += weights[k];
    }
    out.total_min_w = static_cast<int32_t>(std::min<int64_t>(sum_min + total_div_w, INT32_MAX));

    std::vector<int32_t> widths(n, 0);

    if (avail_w <= 0) {
        // Degenerate container: all widths 0
    } else if (sum_min >= avail_w) {
        // Container narrower than combined minimums: scale minimums proportionally
        // while keeping every visible pane >= 1 px when possible.
        int32_t used = 0;
        for (size_t k = 0; k < n; ++k) {
            if (k + 1 == n) {
                widths[k] = std::max<int32_t>(0, avail_w - used);
            } else {
                const double frac = static_cast<double>(mins[k]) / static_cast<double>(sum_min);
                int32_t w = static_cast<int32_t>(std::floor(frac * static_cast<double>(avail_w)));
                if (w < 1 && avail_w - used >= static_cast<int32_t>(n - k)) w = 1;
                widths[k] = w;
                used += w;
            }
        }
    } else {
        // Iterative water-filling clamped to [mins[k], maxs[k]]
        std::vector<bool> fixed(n, false);
        std::vector<double> fwidths(n, 0.0);
        int32_t remaining = avail_w;

        for (size_t iter = 0; iter < n + 1; ++iter) {
            double rem_weight = 0.0;
            size_t free_count = 0;
            for (size_t k = 0; k < n; ++k) {
                if (!fixed[k]) {
                    rem_weight += weights[k];
                    ++free_count;
                }
            }
            if (free_count == 0) break;

            bool any_clamped = false;
            for (size_t k = 0; k < n; ++k) {
                if (fixed[k]) continue;
                const double share = (rem_weight > 1e-9)
                    ? (weights[k] / rem_weight)
                    : (1.0 / static_cast<double>(free_count));
                const double target = static_cast<double>(remaining) * share;
                if (target < static_cast<double>(mins[k])) {
                    fwidths[k] = static_cast<double>(mins[k]);
                    fixed[k]   = true;
                    remaining -= mins[k];
                    any_clamped = true;
                } else if (target > static_cast<double>(maxs[k])) {
                    fwidths[k] = static_cast<double>(maxs[k]);
                    fixed[k]   = true;
                    remaining -= maxs[k];
                    any_clamped = true;
                } else {
                    fwidths[k] = target;
                }
            }
            if (!any_clamped) break;
        }

        int32_t assigned = 0;
        for (size_t k = 0; k < n; ++k) {
            widths[k] = std::clamp(static_cast<int32_t>(std::lround(fwidths[k])), mins[k], maxs[k]);
            assigned += widths[k];
        }

        // Distribute rounding residual (+/- 1..N px) to non-saturated panes
        int32_t diff = avail_w - assigned;
        for (int32_t step = 0; diff != 0 && step < static_cast<int32_t>(n) * 4; ++step) {
            const size_t k = static_cast<size_t>(step) % n;
            if (diff > 0 && widths[k] < maxs[k]) {
                ++widths[k];
                --diff;
            } else if (diff < 0 && widths[k] > mins[k]) {
                --widths[k];
                ++diff;
            }
        }
    }

    int32_t x = container_rect.left;
    for (size_t k = 0; k < n; ++k) {
        const size_t idx = out.visible_indices[k];
        out.pane_rects[idx] = { x, container_rect.top, x + widths[k], container_rect.bottom };
        x += widths[k];
        if (k + 1 < n) {
            out.divider_rects.push_back({ x, container_rect.top, x + div_w, container_rect.bottom });
            x += div_w;
        }
    }
    return out;
}

// Applies a user horizontal divider drag by delta_x pixels between visible pane
// divider_idx and divider_idx + 1, strictly clamping against both panes' min/max
// widths and updating normalized ratios in-place. Returns actual applied delta_x.
inline int32_t apply_divider_drag(
    std::vector<SplitPaneSpec>& panes,
    size_t divider_idx,
    int32_t delta_x,
    int32_t container_width,
    int32_t divider_px
) {
    const RectI box{ 0, 0, container_width, 100 };
    const SplitLayoutResult cur = compute_horizontal_split_layout(box, panes, divider_px);
    if (cur.visible_indices.size() < 2 || divider_idx + 1 >= cur.visible_indices.size()) {
        return 0;
    }

    const size_t left_idx  = cur.visible_indices[divider_idx];
    const size_t right_idx = cur.visible_indices[divider_idx + 1];
    const int32_t left_w   = cur.pane_rects[left_idx].width();
    const int32_t right_w  = cur.pane_rects[right_idx].width();
    const int32_t pair_sum = left_w + right_w;

    const int32_t l_min = std::max<int32_t>(1, panes[left_idx].min_w);
    const int32_t l_max = std::max<int32_t>(l_min, panes[left_idx].max_w);
    const int32_t r_min = std::max<int32_t>(1, panes[right_idx].min_w);
    const int32_t r_max = std::max<int32_t>(r_min, panes[right_idx].max_w);

    // Clamp desired new_left_w against BOTH left bounds and right bounds.
    const int32_t min_allowed_left = std::max<int32_t>(l_min, pair_sum - r_max);
    const int32_t max_allowed_left = std::min<int32_t>(l_max, pair_sum - r_min);
    if (min_allowed_left > max_allowed_left) {
        return 0;
    }

    const int32_t new_left_w  = std::clamp(left_w + delta_x, min_allowed_left, max_allowed_left);
    const int32_t new_right_w = pair_sum - new_left_w;
    const int32_t actual_dx   = new_left_w - left_w;

    const int32_t total_div_w = static_cast<int32_t>(cur.visible_indices.size() - 1) * std::max<int32_t>(0, divider_px);
    const int32_t avail_w     = std::max<int32_t>(1, container_width - total_div_w);

    for (size_t k = 0; k < cur.visible_indices.size(); ++k) {
        const size_t idx = cur.visible_indices[k];
        int32_t w = cur.pane_rects[idx].width();
        if (idx == left_idx)       w = new_left_w;
        else if (idx == right_idx) w = new_right_w;
        panes[idx].ratio = static_cast<float>(static_cast<double>(std::max<int32_t>(1, w)) / static_cast<double>(avail_w));
    }
    normalize_pane_ratios(panes);
    return actual_dx;
}

// ============================================================================
// 4b. Pure Vertical Divider Hit-Test, Min-Width Floor & Drag Session Solver
// ============================================================================
// Decoupled pure logic shared by live drag-to-resize and exhaustive unit tests:
//   - compute_effective_drag_min_width: enforces a strict >= 64px hard floor
//     whenever pair_width >= 128px (so neither side-by-side panel such as Tool
//     Settings can ever be crushed to 0 px), honors configured_min_w when the
//     row has >= 16px drag slack, and smoothly relaxes down toward 64px inside
//     tight columns (e.g. 236px columns when default min_w=120px) so dragging
//     is never deadlocked at 0px travel.
//   - hit_test_vertical_divider: locates the nearest vertical seam between two
//     adjacent visible panes inside a horizontal split row within +/-half_hit_px.
//   - VerticalDividerDragSession: deterministic stateful drag controller with
//     bidirectional min/max clamping, Escape/right-click revert support, and
//     normalized ratio export for SplitRegistry / INI persistence.

inline constexpr int32_t kDefaultDividerHalfHitPx = 5;  // 10px grab strip @ 100% DPI (mouse + stylus)
inline constexpr int32_t kMinDividerHalfHitPx     = 2;
inline constexpr int32_t kMaxDividerHalfHitPx     = 16;

inline int32_t compute_effective_drag_min_width(
    int32_t pair_width,
    int32_t configured_min_w,
    int32_t hard_floor_px = static_cast<int32_t>(kMinAllowedMinWidthPx)
) noexcept {
    if (pair_width <= 1) return 1;
    const int32_t floor_px = std::clamp<int32_t>(hard_floor_px, 32, 128);
    const int32_t cfg_min  = std::clamp<int32_t>(
        configured_min_w,
        floor_px,
        static_cast<int32_t>(kMaxAllowedMinWidthPx));
    if (pair_width < floor_px * 2) {
        // Ultra-narrow edge case (< 128px for a pair): keep at least 32px (capped at pair_width / 2)
        // so neither pane can ever collapse to 0 px.
        return std::max<int32_t>(1, std::min<int32_t>(pair_width / 2, std::max<int32_t>(32, pair_width / 3)));
    }
    const int32_t max_min_for_slack = std::max<int32_t>(floor_px, (pair_width - 16) / 2);
    return std::min<int32_t>(cfg_min, max_min_for_slack);
}

struct VerticalDividerHit {
    bool     hit           = false;
    uint64_t split_dock_id = 0;
    size_t   divider_index = 0; // Seam between visible pane [divider_index] and [divider_index + 1]
    int32_t  seam_x        = 0;
    RectI    grab_rect{};       // Full hit-testable strip in the same coordinate space as dock_rect
};

inline VerticalDividerHit hit_test_vertical_divider(
    const RectI& dock_rect,
    const std::vector<RectI>& visible_pane_rects,
    int32_t pt_x,
    int32_t pt_y,
    int32_t half_hit_px = kDefaultDividerHalfHitPx,
    uint64_t split_dock_id = 0
) noexcept {
    VerticalDividerHit best{};
    if (dock_rect.empty() || visible_pane_rects.size() < 2u) {
        return best;
    }
    if (pt_y < dock_rect.top || pt_y >= dock_rect.bottom) {
        return best;
    }

    const int32_t hh = std::clamp<int32_t>(half_hit_px, kMinDividerHalfHitPx, kMaxDividerHalfHitPx);
    int32_t best_dist = INT32_MAX;

    for (size_t i = 0; i + 1u < visible_pane_rects.size(); ++i) {
        const RectI& lrc = visible_pane_rects[i];
        const RectI& rrc = visible_pane_rects[i + 1u];
        if (lrc.empty() || rrc.empty()) continue;

        // Edge-to-edge CSP panes have lrc.right == rrc.left; midpoint handles any explicit gap too.
        const int32_t seam_x = (lrc.right + rrc.left) / 2;
        const int32_t dist   = std::abs(pt_x - seam_x);
        if (dist <= hh && dist < best_dist) {
            best_dist          = dist;
            best.hit           = true;
            best.split_dock_id = split_dock_id;
            best.divider_index = i;
            best.seam_x        = seam_x;
            best.grab_rect     = RectI{ seam_x - hh, dock_rect.top, seam_x + hh + 1, dock_rect.bottom };
        }
    }
    return best;
}

inline LPCTSTR resolve_divider_cursor_id(bool hovered, bool dragging) noexcept {
    return (hovered || dragging) ? IDC_SIZEWE : nullptr;
}

inline COLORREF resolve_divider_theme_color(
    const VerticalDockThemeMetrics& theme,
    bool hovered,
    bool dragging
) noexcept {
    if (dragging) return theme.divider_active;
    if (hovered)  return theme.divider_hover;
    return theme.divider_fill;
}

class VerticalDividerDragSession {
public:
    bool begin(
        uint64_t split_dock_id,
        size_t divider_index,
        int32_t start_x,
        const std::vector<uint64_t>& pane_ids,
        const std::vector<int32_t>& initial_widths,
        int32_t configured_min_w,
        const std::vector<int32_t>& max_widths = {}
    ) {
        reset();
        if (split_dock_id == 0 || pane_ids.size() < 2u || pane_ids.size() != initial_widths.size()) {
            return false;
        }
        if (divider_index + 1u >= pane_ids.size()) {
            return false;
        }

        int64_t total_w = 0;
        for (int32_t w : initial_widths) {
            if (w <= 0) return false;
            total_w += w;
        }
        if (total_w <= 1 || total_w > INT32_MAX) return false;

        const int32_t pair_sum = initial_widths[divider_index] + initial_widths[divider_index + 1u];
        if (pair_sum < 2) return false;

        const int32_t eff_min = compute_effective_drag_min_width(pair_sum, configured_min_w);

        pane_ids_        = pane_ids;
        initial_widths_  = initial_widths;
        current_widths_  = initial_widths;
        min_widths_.assign(pane_ids.size(), eff_min);
        max_widths_.resize(pane_ids.size(), 10000);
        for (size_t i = 0; i < pane_ids.size(); ++i) {
            const int32_t raw_max = (i < max_widths.size() && max_widths[i] > 0) ? max_widths[i] : 10000;
            max_widths_[i] = std::max<int32_t>(min_widths_[i], raw_max);
        }

        split_dock_id_   = split_dock_id;
        divider_index_   = divider_index;
        start_x_         = start_x;
        container_width_ = static_cast<int32_t>(total_w);
        effective_min_w_ = eff_min;
        moved_           = false;
        active_          = true;
        return true;
    }

    // Updates current_widths_ for cursor position cur_x. Returns true iff pane widths
    // changed relative to the previous step (eliminating redundant relayout churn).
    bool update(int32_t cur_x, std::vector<int32_t>& out_widths, int32_t* out_actual_dx = nullptr) {
        if (!active_ || divider_index_ + 1u >= current_widths_.size()) {
            out_widths.clear();
            if (out_actual_dx) *out_actual_dx = 0;
            return false;
        }

        const size_t  li       = divider_index_;
        const size_t  ri       = divider_index_ + 1u;
        const int32_t init_l   = initial_widths_[li];
        const int32_t pair_sum = initial_widths_[li] + initial_widths_[ri];
        const int32_t raw_dx   = cur_x - start_x_;

        const int32_t min_allowed_l = std::max<int32_t>(min_widths_[li], pair_sum - max_widths_[ri]);
        const int32_t max_allowed_l = std::min<int32_t>(max_widths_[li], pair_sum - min_widths_[ri]);

        int32_t new_l = init_l;
        if (min_allowed_l <= max_allowed_l) {
            new_l = std::clamp<int32_t>(init_l + raw_dx, min_allowed_l, max_allowed_l);
        }
        const int32_t new_r = pair_sum - new_l;
        const bool changed  = (new_l != current_widths_[li]) || (new_r != current_widths_[ri]);

        current_widths_[li] = new_l;
        current_widths_[ri] = new_r;
        if (new_l != init_l) {
            moved_ = true;
        }

        out_widths = current_widths_;
        if (out_actual_dx) {
            *out_actual_dx = new_l - init_l;
        }
        return changed;
    }

    std::vector<float> current_ratios() const {
        std::vector<float> ratios;
        if (current_widths_.empty()) return ratios;
        ratios.resize(current_widths_.size(), 0.0f);
        double sum = 0.0;
        for (int32_t w : current_widths_) {
            sum += static_cast<double>(std::max<int32_t>(1, w));
        }
        if (sum <= 1e-6) {
            const float eq = 1.0f / static_cast<float>(current_widths_.size());
            std::fill(ratios.begin(), ratios.end(), eq);
            return ratios;
        }
        for (size_t i = 0; i < current_widths_.size(); ++i) {
            ratios[i] = static_cast<float>(static_cast<double>(std::max<int32_t>(1, current_widths_[i])) / sum);
        }
        return ratios;
    }

    void reset() noexcept {
        active_          = false;
        moved_           = false;
        split_dock_id_   = 0;
        divider_index_   = 0;
        start_x_         = 0;
        container_width_ = 0;
        effective_min_w_ = static_cast<int32_t>(kMinAllowedMinWidthPx);
        pane_ids_.clear();
        initial_widths_.clear();
        current_widths_.clear();
        min_widths_.clear();
        max_widths_.clear();
    }

    bool                        active()              const noexcept { return active_; }
    bool                        moved()               const noexcept { return moved_; }
    uint64_t                    split_dock_id()       const noexcept { return split_dock_id_; }
    size_t                      divider_index()       const noexcept { return divider_index_; }
    int32_t                     start_x()             const noexcept { return start_x_; }
    int32_t                     container_width()     const noexcept { return container_width_; }
    int32_t                     effective_min_width() const noexcept { return effective_min_w_; }
    const std::vector<uint64_t>& pane_ids()           const noexcept { return pane_ids_; }
    const std::vector<int32_t>& initial_widths()      const noexcept { return initial_widths_; }
    const std::vector<int32_t>& current_widths()      const noexcept { return current_widths_; }

private:
    bool                  active_          = false;
    bool                  moved_           = false;
    uint64_t              split_dock_id_   = 0;
    size_t                divider_index_   = 0;
    int32_t               start_x_         = 0;
    int32_t               container_width_ = 0;
    int32_t               effective_min_w_ = static_cast<int32_t>(kMinAllowedMinWidthPx);
    std::vector<uint64_t> pane_ids_;
    std::vector<int32_t>  initial_widths_;
    std::vector<int32_t>  current_widths_;
    std::vector<int32_t>  min_widths_;
    std::vector<int32_t>  max_widths_;
};

// ============================================================================
// 5. Split Lifecycle Registry & Workspace Persistence
// ============================================================================
enum class RemoveOutcome : uint8_t {
    NotFound          = 0,
    StillSplit        = 1, // >= 2 panes remain in the horizontal split row
    CollapsedToSingle = 2, // Exactly 1 pane remains -> promote back to parent column!
    Emptied           = 3  // 0 panes remain -> delete split group
};

struct RemoveResult {
    RemoveOutcome outcome           = RemoveOutcome::NotFound;
    uint64_t      remaining_pane_id = 0;
    uint64_t      parent_dock_id    = 0;
};

struct SplitGroup {
    uint64_t                    split_dock_id  = 0;
    uint64_t                    parent_dock_id = 0;
    std::string                 row_key;        // Optional stable persistence key (e.g. "col0_row1")
    std::vector<SplitPaneSpec>  panes;
    bool                        strip_collapsed = false;
};

class SplitRegistry {
public:
    bool create_split(
        uint64_t split_dock_id,
        uint64_t parent_dock_id,
        uint64_t left_pane_id,
        uint64_t right_pane_id,
        int32_t min_pane_w = static_cast<int32_t>(kDefaultMinPaneWidthPx),
        const std::string& row_key = {}
    ) {
        if (split_dock_id == 0 || left_pane_id == 0 || right_pane_id == 0 || left_pane_id == right_pane_id) {
            return false;
        }
        if (find_group_index(split_dock_id) != kNpos) {
            return false;
        }
        SplitGroup g{};
        g.split_dock_id  = split_dock_id;
        g.parent_dock_id = parent_dock_id;
        g.row_key        = row_key;

        SplitPaneSpec a{};
        a.pane_id = left_pane_id;
        a.min_w   = min_pane_w;
        a.ratio   = 0.5f;

        SplitPaneSpec b{};
        b.pane_id = right_pane_id;
        b.min_w   = min_pane_w;
        b.ratio   = 0.5f;

        g.panes.push_back(a);
        g.panes.push_back(b);
        groups_.push_back(std::move(g));
        return true;
    }

    bool insert_pane_into_split(
        uint64_t split_dock_id,
        uint64_t anchor_pane_id,
        uint64_t new_pane_id,
        SplitSide side,
        int32_t min_pane_w = static_cast<int32_t>(kDefaultMinPaneWidthPx)
    ) {
        const size_t gi = find_group_index(split_dock_id);
        if (gi == kNpos || new_pane_id == 0) return false;
        auto& g = groups_[gi];

        // If the pane is already in this same split row, reorder it cleanly around anchor.
        for (size_t i = 0; i < g.panes.size(); ++i) {
            if (g.panes[i].pane_id == new_pane_id) {
                if (new_pane_id == anchor_pane_id) return false;
                SplitPaneSpec moving = g.panes[i];
                g.panes.erase(g.panes.begin() + static_cast<ptrdiff_t>(i));
                size_t pos = g.panes.size();
                for (size_t j = 0; j < g.panes.size(); ++j) {
                    if (g.panes[j].pane_id == anchor_pane_id) {
                        pos = (side == SplitSide::Left) ? j : (j + 1);
                        break;
                    }
                }
                g.panes.insert(g.panes.begin() + static_cast<ptrdiff_t>(pos), moving);
                normalize_pane_ratios(g.panes);
                return true;
            }
        }

        if (g.panes.size() >= kMaxSplitPanesPerRow) return false;

        size_t pos = g.panes.size();
        for (size_t i = 0; i < g.panes.size(); ++i) {
            if (g.panes[i].pane_id == anchor_pane_id) {
                pos = (side == SplitSide::Left) ? i : (i + 1);
                break;
            }
        }
        SplitPaneSpec np{};
        np.pane_id = new_pane_id;
        np.min_w   = min_pane_w;
        np.ratio   = 1.0f / static_cast<float>(g.panes.size() + 1);
        g.panes.insert(g.panes.begin() + static_cast<ptrdiff_t>(pos), np);
        normalize_pane_ratios(g.panes);
        return true;
    }

    RemoveResult remove_pane(uint64_t split_dock_id, uint64_t pane_id) {
        RemoveResult res{};
        const size_t gi = find_group_index(split_dock_id);
        if (gi == kNpos) return res;

        auto& g = groups_[gi];
        res.parent_dock_id = g.parent_dock_id;

        bool erased = false;
        for (auto it = g.panes.begin(); it != g.panes.end(); ++it) {
            if (it->pane_id == pane_id) {
                g.panes.erase(it);
                erased = true;
                break;
            }
        }
        if (!erased) return res;

        if (g.panes.empty()) {
            groups_.erase(groups_.begin() + static_cast<ptrdiff_t>(gi));
            res.outcome = RemoveOutcome::Emptied;
            return res;
        }
        if (g.panes.size() == 1) {
            res.remaining_pane_id = g.panes[0].pane_id;
            groups_.erase(groups_.begin() + static_cast<ptrdiff_t>(gi));
            res.outcome = RemoveOutcome::CollapsedToSingle;
            return res;
        }

        normalize_pane_ratios(g.panes);
        res.outcome = RemoveOutcome::StillSplit;
        return res;
    }

    bool erase_group(uint64_t split_dock_id) {
        const size_t gi = find_group_index(split_dock_id);
        if (gi == kNpos) return false;
        groups_.erase(groups_.begin() + static_cast<ptrdiff_t>(gi));
        return true;
    }

    bool set_strip_collapsed(uint64_t split_dock_id, bool collapsed) {
        const size_t gi = find_group_index(split_dock_id);
        if (gi == kNpos) return false;
        groups_[gi].strip_collapsed = collapsed;
        for (auto& p : groups_[gi].panes) {
            p.visible = !collapsed;
        }
        return true;
    }

    bool update_pane_ratios(
        uint64_t split_dock_id,
        const std::vector<uint64_t>& pane_ids,
        const std::vector<int32_t>& widths
    ) {
        const size_t gi = find_group_index(split_dock_id);
        if (gi == kNpos || pane_ids.size() < 2u || pane_ids.size() != widths.size()) {
            return false;
        }
        auto& g = groups_[gi];
        double sum_w = 0.0;
        size_t matched = 0;
        for (size_t i = 0; i < pane_ids.size(); ++i) {
            if (widths[i] <= 0) continue;
            for (const auto& p : g.panes) {
                if (p.pane_id == pane_ids[i]) {
                    sum_w += static_cast<double>(widths[i]);
                    ++matched;
                    break;
                }
            }
        }
        if (matched < 2u || sum_w <= 1e-6) return false;

        for (size_t i = 0; i < pane_ids.size(); ++i) {
            if (widths[i] <= 0) continue;
            for (auto& p : g.panes) {
                if (p.pane_id == pane_ids[i]) {
                    p.ratio = static_cast<float>(static_cast<double>(widths[i]) / sum_w);
                    break;
                }
            }
        }
        normalize_pane_ratios(g.panes);
        return true;
    }

    bool is_tracked(uint64_t split_dock_id) const noexcept {
        return find_group_index(split_dock_id) != kNpos;
    }

    const SplitGroup* find(uint64_t split_dock_id) const noexcept {
        const size_t gi = find_group_index(split_dock_id);
        return (gi == kNpos) ? nullptr : &groups_[gi];
    }

    SplitGroup* find_mut(uint64_t split_dock_id) noexcept {
        const size_t gi = find_group_index(split_dock_id);
        return (gi == kNpos) ? nullptr : &groups_[gi];
    }

    const std::vector<SplitGroup>& groups() const noexcept { return groups_; }
    size_t size() const noexcept { return groups_.size(); }
    void clear() noexcept { groups_.clear(); }

private:
    static constexpr size_t kNpos = static_cast<size_t>(-1);

    size_t find_group_index(uint64_t split_dock_id) const noexcept {
        for (size_t i = 0; i < groups_.size(); ++i) {
            if (groups_[i].split_dock_id == split_dock_id) return i;
        }
        return kNpos;
    }

    std::vector<SplitGroup> groups_;
};

// Deterministic INI persistence for side-by-side splits across restarts
struct PersistedSplitEntry {
    std::string              row_key;
    std::vector<std::string> pane_keys;
    std::vector<float>       ratios;
};

inline std::string sanitize_ini_token(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
            (u >= '0' && u <= '9') || u == '_' || u == '-' || u == '.') {
            out.push_back(c);
        }
    }
    if (out.size() > 64) out.resize(64);
    return out;
}

inline std::string serialize_splits_ini(const std::vector<PersistedSplitEntry>& entries) {
    std::ostringstream oss;
    oss << "; CSP-Turbo Side-by-Side Panel Splits\n";
    oss << "[vertical_panel_splits]\n";
    oss << "version=1\n";

    size_t valid_count = 0;
    for (const auto& e : entries) {
        if (e.pane_keys.size() < 2 || e.pane_keys.size() > kMaxSplitPanesPerRow) continue;
        if (e.pane_keys.size() != e.ratios.size()) continue;
        const std::string rk = sanitize_ini_token(e.row_key);
        if (rk.empty()) continue;

        double sum = 0.0;
        for (float r : e.ratios) {
            if (r > 0.0f && std::isfinite(r)) sum += static_cast<double>(r);
        }
        if (sum <= 1e-6) continue;

        oss << "split_" << valid_count << "=" << rk << "|";
        for (size_t i = 0; i < e.pane_keys.size(); ++i) {
            const std::string pk = sanitize_ini_token(e.pane_keys[i]);
            if (pk.empty()) continue;
            const double norm = (e.ratios[i] > 0.0f && std::isfinite(e.ratios[i]))
                ? (static_cast<double>(e.ratios[i]) / sum)
                : (1.0 / static_cast<double>(e.pane_keys.size()));
            char rbuf[32]{};
            std::snprintf(rbuf, sizeof(rbuf), "%.4f", norm);
            if (i > 0) oss << ",";
            oss << pk << ":" << rbuf;
        }
        oss << "\n";
        ++valid_count;
    }
    oss << "count=" << valid_count << "\n";
    return oss.str();
}

inline std::vector<PersistedSplitEntry> deserialize_splits_ini(const std::string& text) {
    std::vector<PersistedSplitEntry> out;
    std::istringstream iss(text);
    std::string line;
    bool in_section = false;

    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        size_t pos = 0;
        while (pos < line.size() && (line[pos] == ' ' || line[pos] == '\t')) ++pos;
        if (pos >= line.size() || line[pos] == ';' || line[pos] == '#') continue;

        if (line[pos] == '[') {
            in_section = (line.substr(pos) == "[vertical_panel_splits]");
            continue;
        }
        if (!in_section) continue;

        const size_t eq = line.find('=', pos);
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(pos, eq - pos);
        const std::string val = line.substr(eq + 1);

        if (key.rfind("split_", 0) != 0) continue;
        if (out.size() >= 64) break; // Bound malformed/huge inputs

        const size_t bar = val.find('|');
        if (bar == std::string::npos || bar == 0 || bar + 1 >= val.size()) continue;

        PersistedSplitEntry entry{};
        entry.row_key = sanitize_ini_token(val.substr(0, bar));
        if (entry.row_key.empty()) continue;

        const std::string body = val.substr(bar + 1);
        size_t start = 0;
        bool bad = false;
        while (start < body.size()) {
            size_t comma = body.find(',', start);
            if (comma == std::string::npos) comma = body.size();
            const std::string item = body.substr(start, comma - start);
            const size_t colon = item.find(':');
            if (colon == std::string::npos || colon == 0 || colon + 1 >= item.size()) {
                bad = true;
                break;
            }
            const std::string pk = sanitize_ini_token(item.substr(0, colon));
            const std::string rs = item.substr(colon + 1);
            char* endp = nullptr;
            const float ratio = std::strtof(rs.c_str(), &endp);
            if (pk.empty() || endp == rs.c_str() || !std::isfinite(ratio) || ratio <= 0.0f || ratio > 10.0f) {
                bad = true;
                break;
            }
            entry.pane_keys.push_back(pk);
            entry.ratios.push_back(ratio);
            if (entry.pane_keys.size() > kMaxSplitPanesPerRow) {
                bad = true;
                break;
            }
            start = (comma < body.size()) ? (comma + 1) : body.size();
        }

        if (bad || entry.pane_keys.size() < 2) continue;

        double sum = 0.0;
        for (float r : entry.ratios) sum += static_cast<double>(r);
        if (sum <= 1e-6) continue;
        for (float& r : entry.ratios) {
            r = static_cast<float>(static_cast<double>(r) / sum);
        }
        out.push_back(std::move(entry));
    }
    return out;
}

// ============================================================================
// 5b. Pure Deferred-Reconciliation State Machine & Self-Healing Classifiers
// ============================================================================
// Decoupled pure logic for exhaustive unit testing without a live CSP process:
//   - DeferredSplitReconciler: prevents synchronous split collapse from
//     removing split_dock out of parent_dock while stock PWBooth::ExecuteDrop
//     still holds drop_result.insert_before_view == split_dock (which would
//     cause PWDock::InsertBefore_impl @ 0x1C750D0 to silently discard and
//     destroy the dragged panel, orphaning e.g. Tool Settings).
//   - is_nested_split_dock_structure: structurally recognizes nested horizontal
//     split rows even after hot-reload (registry clear) or Stock Mode toggle,
//     while strictly rejecting CSP's main-window root horizontal shell PWDock.
//   - classify_palette_health / classify_split_dock_health: self-healing
//     detectors for orphaned palettes (dead parent weak_ptr) and zero-width /
//     hidden / 1-pane-stranded split rows.

struct DeferredSplitItem {
    uint64_t dock_id         = 0;
    uint64_t removed_pane_id = 0;
};

class DeferredSplitReconciler {
public:
    void push_scope() noexcept { ++depth_; }

    // Decrements scope depth. Returns true when exiting the outermost scope
    // and queued split docks should now be drained & reconciled.
    bool pop_scope() noexcept {
        if (depth_ > 0) --depth_;
        return depth_ == 0 && !pending_.empty();
    }

    uint32_t depth() const noexcept { return depth_; }
    bool     is_deferred() const noexcept { return depth_ > 0; }
    size_t   pending_count() const noexcept { return pending_.size(); }

    // Returns true if the caller may reconcile immediately (not inside a drop
    // or tree mutation). Returns false if deferred into the pending queue.
    bool record_or_should_run_now(uint64_t dock_id, uint64_t removed_pane_id) {
        if (dock_id == 0) return false;
        if (depth_ == 0) return true;
        for (auto& it : pending_) {
            if (it.dock_id == dock_id) {
                if (removed_pane_id != 0) it.removed_pane_id = removed_pane_id;
                return false;
            }
        }
        if (pending_.size() < 64) {
            pending_.push_back({ dock_id, removed_pane_id });
        }
        return false;
    }

    std::vector<DeferredSplitItem> drain() {
        std::vector<DeferredSplitItem> out;
        out.swap(pending_);
        return out;
    }

    void clear() noexcept {
        depth_ = 0;
        pending_.clear();
    }

private:
    uint32_t                       depth_ = 0;
    std::vector<DeferredSplitItem> pending_;
};

// Pure structural predicate identifying a palette-column vertical-divider split
// row (nested horizontal PWDock inside a vertical column PWDock owned by a
// PWDockContainer). Strictly rejects CSP's main-window shell horizontal PWDock
// (flags=0x8F, parent PWDock flags=0x109, grandparent PWView) and floating
// window PWDocks (parent PWView).
inline constexpr bool is_nested_split_dock_structure(
    DockOrient dock_orient,
    uint32_t   dock_flags,
    bool       parent_is_pwdock,
    DockOrient parent_orient,
    uint32_t   parent_flags,
    bool       grandparent_is_dock_container
) noexcept {
    if (dock_orient != DockOrient::Horizontal) return false;
    if ((dock_flags & dock_flags::kMainShellMask) != 0u) return false;
    if (!parent_is_pwdock || parent_orient != DockOrient::Vertical) return false;
    if ((parent_flags & dock_flags::kMainShellMask) != 0u) return false;
    return grandparent_is_dock_container;
}

enum class PaletteHealthAction : uint8_t {
    Healthy               = 0,
    IgnoreUnattachedStock = 1, // e.g. palettekindeditbar: parent_px == nullptr && parent_ctrl == nullptr
    RecoverOrphaned       = 2  // Dead parent (parent_px != nullptr && uses <= 0) OR watched view detached
};

inline constexpr PaletteHealthAction classify_palette_health(
    bool    has_parent_px,
    bool    has_parent_ctrl,
    int32_t parent_uses,
    bool    is_watched_after_drop = false
) noexcept {
    if (has_parent_px) {
        if (has_parent_ctrl && parent_uses > 0) {
            return PaletteHealthAction::Healthy;
        }
        // Non-null parent pointer with expired control block (uses == 0):
        // enclosing PWModalModeView / PWBooth was destroyed while still owning
        // this palette view (exact failure signature of orphaned Tool Settings).
        return PaletteHealthAction::RecoverOrphaned;
    }
    if (is_watched_after_drop) {
        return PaletteHealthAction::RecoverOrphaned;
    }
    return PaletteHealthAction::IgnoreUnattachedStock;
}

enum class SplitDockHealthAction : uint8_t {
    Healthy                  = 0,
    RemoveEmpty              = 1,
    CollapseSinglePane       = 2,
    RepairVisibility         = 3,
    RepairDegenerateGeometry = 4
};

inline SplitDockHealthAction classify_split_dock_health(
    uint32_t slot_count,
    bool     dock_visible,
    const RectI& dock_rect,
    const std::vector<RectI>& visible_child_rects
) noexcept {
    if (slot_count == 0u) return SplitDockHealthAction::RemoveEmpty;
    if (slot_count == 1u) return SplitDockHealthAction::CollapseSinglePane;
    const size_t vis_n = visible_child_rects.size();
    if (!dock_visible && vis_n > 0u) return SplitDockHealthAction::RepairVisibility;
    if (vis_n == 0u) return SplitDockHealthAction::Healthy;
    if (dock_rect.empty()) return SplitDockHealthAction::RepairDegenerateGeometry;

    const int32_t row_w = dock_rect.width();
    const bool expect_min_readable = (row_w >= static_cast<int32_t>(vis_n) * 24);
    for (const auto& rc : visible_child_rects) {
        if (rc.empty()) return SplitDockHealthAction::RepairDegenerateGeometry;
        if (expect_min_readable && rc.width() < 16) {
            return SplitDockHealthAction::RepairDegenerateGeometry;
        }
    }
    return SplitDockHealthAction::Healthy;
}

// ============================================================================
// 6. SEH-Guarded CSP Struct Validators & Low-Level Pointer Helpers (Leaf POD)
// ============================================================================
namespace seh {

inline bool is_plausible_ptr(const void* p) noexcept {
    const uintptr_t a = reinterpret_cast<uintptr_t>(p);
    return a >= 0x10000ULL && a < 0x00007FFFFFFFFFFFULL && ((a & 0x7ULL) == 0ULL);
}

inline bool read_u64_seh(const void* addr, uint64_t& out) noexcept {
    if (!is_plausible_ptr(addr)) return false;
    __try {
        out = *reinterpret_cast<const uint64_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_i32_seh(const void* addr, int32_t& out) noexcept {
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    if (a < 0x10000ULL || a >= 0x00007FFFFFFFFFFFULL || ((a & 0x3ULL) != 0ULL)) return false;
    __try {
        out = *reinterpret_cast<const int32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool validate_pwview_seh(const void* view, uintptr_t expected_vtable = 0) noexcept {
    if (!is_plausible_ptr(view)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(view);
        const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(b + off::kViewVtable);
        if (vt < 0x10000ULL || vt >= 0x00007FFFFFFFFFFFULL || ((vt & 0x7ULL) != 0ULL)) return false;
        if (expected_vtable != 0 && vt != expected_vtable) return false;

        // Verify vtable memory is readable and self-weak pointer (if populated) matches view
        const uintptr_t first_fn = *reinterpret_cast<const uintptr_t*>(vt);
        if (first_fn < 0x10000ULL) return false;

        const void* self_px = *reinterpret_cast<void* const*>(b + off::kViewSelfWeakPx);
        if (self_px != nullptr && self_px != view) return false;

        const int32_t vis = *reinterpret_cast<const int32_t*>(b + off::kViewVisible);
        if (vis != 0 && vis != 1) return false;

        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool validate_pwdock_seh(const void* dock, uintptr_t vtable_pwdock) noexcept {
    if (!validate_pwview_seh(dock, vtable_pwdock)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(dock);
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsBegin);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsEnd);
        const uintptr_t cap = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsCap);
        if (end < beg || cap < end) return false;
        const size_t bytes = static_cast<size_t>(end - beg);
        if ((bytes % off::kSlotSize) != 0) return false;
        if ((bytes / off::kSlotSize) > kMaxDockSlotsValid) return false;

        const int32_t orient = *reinterpret_cast<const int32_t*>(b + off::kDockOrientation);
        if (orient != static_cast<int32_t>(DockOrient::Horizontal) &&
            orient != static_cast<int32_t>(DockOrient::Vertical)) {
            return false;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool validate_pwbooth_seh(const void* booth, uintptr_t vtable_pwbooth) noexcept {
    if (!validate_pwview_seh(booth, vtable_pwbooth)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(booth);
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(b + off::kBoothTabsBegin);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(b + off::kBoothTabsEnd);
        if (end < beg) return false;
        const size_t bytes = static_cast<size_t>(end - beg);
        if ((bytes % off::kBoothTabEntrySize) != 0) return false;
        if ((bytes / off::kBoothTabEntrySize) > kMaxBoothTabsValid) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_pwdock_info_seh(
    const void* dock,
    uintptr_t vtable_pwdock,
    DockOrient& out_orient,
    uint32_t& out_flags,
    uint32_t& out_slot_count
) noexcept {
    if (!validate_pwdock_seh(dock, vtable_pwdock)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(dock);
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsBegin);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsEnd);
        out_orient     = static_cast<DockOrient>(*reinterpret_cast<const int32_t*>(b + off::kDockOrientation));
        out_flags      = *reinterpret_cast<const uint32_t*>(b + off::kDockFlags);
        out_slot_count = static_cast<uint32_t>((end - beg) / off::kSlotSize);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

inline bool read_pwdock_slot_sp_seh(
    const void* dock,
    uintptr_t vtable_pwdock,
    uint32_t slot_idx,
    BoostSp& out_sp_borrow
) noexcept {
    out_sp_borrow = {};
    if (!validate_pwdock_seh(dock, vtable_pwdock)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(dock);
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsBegin);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(b + off::kDockSlotsEnd);
        const uint32_t count = static_cast<uint32_t>((end - beg) / off::kSlotSize);
        if (slot_idx >= count || !is_plausible_ptr(reinterpret_cast<const void*>(beg))) return false;
        const auto* slot = reinterpret_cast<const uint8_t*>(beg + static_cast<size_t>(slot_idx) * off::kSlotSize);
        out_sp_borrow.px   = *reinterpret_cast<void* const*>(slot + off::kSlotViewPx);
        out_sp_borrow.ctrl = *reinterpret_cast<void* const*>(slot + off::kSlotViewCtrl);
        return out_sp_borrow.px != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_sp_borrow = {};
        return false;
    }
}

inline bool read_booth_tabs_summary_seh(
    const void* booth,
    uintptr_t vtable_pwbooth,
    uint32_t& out_tab_count,
    void*& out_first_tab_view
) noexcept {
    out_tab_count      = 0;
    out_first_tab_view = nullptr;
    if (!validate_pwbooth_seh(booth, vtable_pwbooth)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(booth);
        const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(b + off::kBoothTabsBegin);
        const uintptr_t end = *reinterpret_cast<const uintptr_t*>(b + off::kBoothTabsEnd);
        out_tab_count = static_cast<uint32_t>((end - beg) / off::kBoothTabEntrySize);
        if (out_tab_count > 0 && is_plausible_ptr(reinterpret_cast<const void*>(beg))) {
            out_first_tab_view = *reinterpret_cast<void* const*>(beg);
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_tab_count      = 0;
        out_first_tab_view = nullptr;
        return false;
    }
}

inline bool read_pwview_parent_weak_raw_seh(const void* view, BoostSp& out_weak) noexcept {
    out_weak = {};
    if (!is_plausible_ptr(view)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(view);
        out_weak.px   = *reinterpret_cast<void* const*>(b + off::kViewParentWeakPx);
        out_weak.ctrl = *reinterpret_cast<void* const*>(b + off::kViewParentWeakCtrl);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_weak = {};
        return false;
    }
}

inline bool read_pwview_parent_weak_seh(const void* view, BoostSp& out_weak) noexcept {
    return read_pwview_parent_weak_raw_seh(view, out_weak) && out_weak.px != nullptr;
}

inline bool read_pwview_visible_seh(const void* view, int32_t& out_vis) noexcept {
    out_vis = 0;
    if (!is_plausible_ptr(view)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(view);
        const int32_t v = *reinterpret_cast<const int32_t*>(b + off::kViewVisible);
        if (v != 0 && v != 1) return false;
        out_vis = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_vis = 0;
        return false;
    }
}

inline bool read_sp_uses_seh(const void* ctrl, int32_t& out_uses) noexcept {
    out_uses = 0;
    if (!is_plausible_ptr(ctrl)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(ctrl);
        out_uses = *reinterpret_cast<const int32_t*>(b + off::kSpCtrlUses);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_uses = 0;
        return false;
    }
}

inline bool is_nested_split_dock_seh(
    const void* dock,
    uintptr_t vtable_pwdock,
    uintptr_t vtable_dock_container
) noexcept {
    if (!vtable_pwdock || !vtable_dock_container) return false;
    DockOrient orient = DockOrient::Vertical;
    uint32_t   flags  = 0;
    uint32_t   slots  = 0;
    if (!read_pwdock_info_seh(dock, vtable_pwdock, orient, flags, slots)) return false;
    if (orient != DockOrient::Horizontal || (flags & dock_flags::kMainShellMask) != 0u) return false;

    BoostSp p_weak{};
    if (!read_pwview_parent_weak_seh(dock, p_weak) || !p_weak.px) return false;
    int32_t p_uses = 0;
    if (!read_sp_uses_seh(p_weak.ctrl, p_uses) || p_uses <= 0) return false;

    DockOrient p_orient = DockOrient::Horizontal;
    uint32_t   p_flags  = 0;
    uint32_t   p_slots  = 0;
    const bool parent_is_pwdock = read_pwdock_info_seh(p_weak.px, vtable_pwdock, p_orient, p_flags, p_slots);
    if (!parent_is_pwdock) return false;

    BoostSp gp_weak{};
    bool gp_is_container = false;
    if (read_pwview_parent_weak_seh(p_weak.px, gp_weak) && gp_weak.px) {
        int32_t gp_uses = 0;
        if (read_sp_uses_seh(gp_weak.ctrl, gp_uses) && gp_uses > 0) {
            gp_is_container = validate_pwview_seh(gp_weak.px, vtable_dock_container);
        }
    }

    return is_nested_split_dock_structure(
        orient, flags, parent_is_pwdock, p_orient, p_flags, gp_is_container);
}

inline bool read_pwview_rect_seh(const void* view, RectI& out_rect) noexcept {
    out_rect = {};
    if (!is_plausible_ptr(view)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(view);
        out_rect = *reinterpret_cast<const RectI*>(b + off::kViewRect);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_rect = {};
        return false;
    }
}

// Atomically locks a Boost weak_ptr (add_ref_lock) inside SEH.
// Returns true and outputs an owning BoostSp (uses incremented by 1) iff live.
inline bool lock_weak_ptr_seh(const BoostSp& weak_in, BoostSp& out_strong) noexcept {
    out_strong = {};
    if (!is_plausible_ptr(weak_in.px) || !is_plausible_ptr(weak_in.ctrl)) return false;
    __try {
        auto* uses_ptr = reinterpret_cast<volatile LONG*>(
            reinterpret_cast<uint8_t*>(weak_in.ctrl) + off::kSpCtrlUses);
        for (int tries = 0; tries < 64; ++tries) {
            const LONG cur = *uses_ptr;
            if (cur <= 0) return false;
            if (InterlockedCompareExchange(uses_ptr, cur + 1, cur) == cur) {
                out_strong = weak_in;
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_strong = {};
        return false;
    }
}

// Increments strong use count on an already-live BoostSp (for by-value ABI copies).
inline bool add_ref_strong_seh(const BoostSp& sp, BoostSp& out_copy) noexcept {
    out_copy = sp;
    if (!sp.ctrl) return sp.px != nullptr;
    if (!is_plausible_ptr(sp.ctrl)) {
        out_copy = {};
        return false;
    }
    __try {
        auto* uses_ptr = reinterpret_cast<volatile LONG*>(
            reinterpret_cast<uint8_t*>(sp.ctrl) + off::kSpCtrlUses);
        if (*uses_ptr <= 0) {
            out_copy = {};
            return false;
        }
        InterlockedIncrement(uses_ptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_copy = {};
        return false;
    }
}

} // namespace seh

// ============================================================================
// 7. Telemetry Counters
// ============================================================================
struct VerticalPanelDockStats {
    uint64_t hittest_calls           = 0;
    uint64_t hittest_lr_hits         = 0;
    uint64_t splits_created          = 0;
    uint64_t splits_appended         = 0;
    uint64_t splits_collapsed        = 0;
    uint64_t splits_emptied          = 0;
    uint64_t active_split_rows       = 0;
    uint64_t seh_guards_tripped      = 0;
    uint64_t persistence_saves       = 0;
    uint64_t deferred_reconciles     = 0;
    uint64_t palettes_recovered      = 0;
    uint64_t degenerate_heals        = 0;
    uint64_t divider_hover_hits      = 0;
    uint64_t divider_drags_started   = 0;
    uint64_t divider_drags_completed = 0;
    uint64_t divider_drags_canceled  = 0;
};

// ============================================================================
// 8. Live CSP 5.2.1.0 Vertical Panel Docking Engine
// ============================================================================
class VerticalPanelDockEngine {
public:
    using FnBoothOnDropView     = int32_t(__fastcall*)(void* booth_this, void* drop_evt);
    using FnBoothExecuteDrop    = void(__fastcall*)(void* source_booth, BoostSp* dragged_view_byval,
                                                    const int32_t* drag_rect, const void* drop_result);
    using FnDockOnChildRemoved  = void(__fastcall*)(void* dock_this, BoostSp* removed_child_byval);
    using RawSetClassLongFn     = ULONG_PTR(WINAPI*)(HWND, int, LONG_PTR);

    void bind_raw_set_class_long_ptr(RawSetClassLongFn fn) noexcept {
        fn_raw_set_class_long_ = fn;
    }

    void init(uintptr_t csp_base, const wchar_t* data_dir = nullptr) noexcept {
        abort_active_drag_and_hover(false);
        {
            std::lock_guard<std::mutex> lk(mu_);
            base_                  = csp_base;
            vtable_pwdock_         = csp_base ? (csp_base + rva::kVtablePWDock) : 0;
            vtable_dock_container_ = csp_base ? (csp_base + rva::kVtablePWDockContainer) : 0;
            vtable_pwbooth_        = csp_base ? (csp_base + rva::kVtablePWBooth) : 0;
            vtable_pwsash_         = csp_base ? (csp_base + rva::kVtablePWSash) : 0;
            drop_view_evt_id_      = 0;
            pending_               = {};
            last_parent_dock_id_   = 0;
            registry_.clear();

            if (data_dir && data_dir[0]) {
                ini_path_ = std::wstring(data_dir);
                if (!ini_path_.empty() && ini_path_.back() != L'\\' && ini_path_.back() != L'/') {
                    ini_path_.push_back(L'\\');
                }
                ini_path_ += L"csp_turbo_panel_splits.ini";
            } else {
                ini_path_.clear();
            }
        }
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            cached_splits_.clear();
            cached_union_screen_rc_ = {};
        }
        cur_sizewe_            = LoadCursorW(nullptr, MAKEINTRESOURCEW(32644) /* IDC_SIZEWE */);
        last_geom_refresh_ms_  = 0;
        last_empty_probe_ms_   = 0;
        has_live_splits_.store(false, std::memory_order_release);
        geom_dirty_.store(csp_base != 0, std::memory_order_release);
        needs_startup_heal_.store(csp_base != 0, std::memory_order_release);
        initialized_.store(csp_base != 0, std::memory_order_release);
    }

    void shutdown() noexcept {
        initialized_.store(false, std::memory_order_release);
        needs_startup_heal_.store(false, std::memory_order_release);
        // Release active drag strong ref & Win32 capture BEFORE clearing base_!
        abort_active_drag_and_hover(false);
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            cached_splits_.clear();
            cached_union_screen_rc_ = {};
        }
        has_live_splits_.store(false, std::memory_order_release);
        geom_dirty_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_               = {};
            last_parent_dock_id_   = 0;
            registry_.clear();
            base_                  = 0;
            vtable_pwdock_         = 0;
            vtable_dock_container_ = 0;
            vtable_pwbooth_        = 0;
            vtable_pwsash_         = 0;
            drop_view_evt_id_      = 0;
        }
    }

    void set_min_pane_width(uint32_t min_w_px) noexcept {
        const uint32_t clamped = std::clamp(min_w_px, kMinAllowedMinWidthPx, kMaxAllowedMinWidthPx);
        min_pane_width_.store(clamped, std::memory_order_relaxed);
    }

    VerticalPanelDockStats stats() const noexcept {
        VerticalPanelDockStats s{};
        s.hittest_calls           = st_hittest_calls_.load(std::memory_order_relaxed);
        s.hittest_lr_hits         = st_hittest_lr_hits_.load(std::memory_order_relaxed);
        s.splits_created          = st_splits_created_.load(std::memory_order_relaxed);
        s.splits_appended         = st_splits_appended_.load(std::memory_order_relaxed);
        s.splits_collapsed        = st_splits_collapsed_.load(std::memory_order_relaxed);
        s.splits_emptied          = st_splits_emptied_.load(std::memory_order_relaxed);
        s.seh_guards_tripped      = st_seh_guards_.load(std::memory_order_relaxed);
        s.persistence_saves       = st_persist_saves_.load(std::memory_order_relaxed);
        s.deferred_reconciles     = st_deferred_reconciles_.load(std::memory_order_relaxed);
        s.palettes_recovered      = st_palettes_recovered_.load(std::memory_order_relaxed);
        s.degenerate_heals        = st_degenerate_heals_.load(std::memory_order_relaxed);
        s.divider_hover_hits      = st_divider_hover_hits_.load(std::memory_order_relaxed);
        s.divider_drags_started   = st_divider_drags_started_.load(std::memory_order_relaxed);
        s.divider_drags_completed = st_divider_drags_completed_.load(std::memory_order_relaxed);
        s.divider_drags_canceled  = st_divider_drags_canceled_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mu_);
            s.active_split_rows = static_cast<uint64_t>(registry_.size());
        }
        return s;
    }

    void on_settings_changed(bool enabled) noexcept {
        if (!enabled) {
            clear_pending();
            abort_active_drag_and_hover(false);
        } else {
            geom_dirty_.store(true, std::memory_order_release);
        }
    }

    bool has_pending_split() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return pending_.active;
    }

    bool is_dragging_divider() const noexcept {
        return divider_dragging_.load(std::memory_order_acquire);
    }

    // Queried by BOTH iat_SetClassLongPtrW(GCLP_HCURSOR) and iat_SetCursor via
    // resolve_overlay_desired_cursor() so CSP never stomps IDC_SIZEWE back to IDC_ARROW
    // while hovering or dragging a side-by-side vertical divider.
    HCURSOR desired_cursor_for_hwnd(HWND hwnd, const POINT* opt_spt = nullptr) const noexcept {
        if (!initialized_.load(std::memory_order_acquire)) return nullptr;
        HCURSOR cur = get_sizewe_cursor();
        if (!cur) return nullptr;

        if (divider_dragging_.load(std::memory_order_acquire)) {
            HWND dh = drag_host_hwnd_.load(std::memory_order_acquire);
            if (dh && (!hwnd || hwnd == dh || IsChild(dh, hwnd))) {
                return cur;
            }
        }
        if (!has_live_splits_.load(std::memory_order_acquire)) {
            return nullptr;
        }

        POINT spt{};
        if (opt_spt) {
            spt = *opt_spt;
        } else if (!GetCursorPos(&spt)) {
            return nullptr;
        }

        HWND hit_host = nullptr;
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            if (!cached_union_screen_rc_.contains(spt.x, spt.y)) {
                return nullptr;
            }
            for (const auto& g : cached_splits_) {
                if (!g.host_hwnd || g.pane_count < 2u) continue;
                if (hwnd && hwnd != g.host_hwnd && !IsChild(g.host_hwnd, hwnd)) continue;
                if (!g.dock_screen_rc.contains(spt.x, spt.y)) continue;
                const int32_t hh = std::clamp<int32_t>(g.half_hit_px, kMinDividerHalfHitPx, kMaxDividerHalfHitPx);
                for (uint32_t i = 0; i + 1u < g.pane_count; ++i) {
                    const RectI& lrc = g.pane_screen_rcs[i];
                    const RectI& rrc = g.pane_screen_rcs[i + 1u];
                    if (lrc.empty() || rrc.empty()) continue;
                    const int32_t seam_x = (lrc.right + rrc.left) / 2;
                    if (std::abs(spt.x - seam_x) <= hh) {
                        hit_host = g.host_hwnd;
                        break;
                    }
                }
                if (hit_host) break;
            }
        }

        if (hit_host && is_cursor_on_host(hit_host, spt)) {
            return cur;
        }
        return nullptr;
    }

    // Native mouse, Windows Ink (WM_POINTER*), and Wintab (WT_PACKET) hover & drag
    // handler for side-by-side vertical dividers (invoked from detour_pretranslate_msg).
    bool handle_pretranslate_msg(MSG* msg, bool enabled) noexcept {
        if (!msg || !enabled || !initialized_.load(std::memory_order_acquire) || !base_) {
            if (divider_dragging_.load(std::memory_order_relaxed) ||
                hover_active_.load(std::memory_order_relaxed)) {
                abort_active_drag_and_hover(false);
            }
            return false;
        }

        const UINT m = msg->message;

        // 1. Active vertical divider drag takes strict priority until release/cancel.
        if (drag_session_.active()) {
            if (!drag_dock_sp_.px || !drag_host_ || !IsWindow(drag_host_) || !IsWindowVisible(drag_host_)) {
                finish_divider_drag_ui_thread(false);
                return false;
            }
            if (m == WM_MOUSEMOVE || m == 0x0245u /*WM_POINTERUPDATE*/ || m == 0x7FF0u /*WT_PACKET*/) {
                if (m == WM_MOUSEMOVE && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                    finish_divider_drag_ui_thread(false);
                    return false;
                }
                POINT spt{};
                if (!GetCursorPos(&spt)) spt = msg->pt;
                update_divider_drag_ui_thread(spt.x);
                if (HCURSOR cur = get_sizewe_cursor()) {
                    apply_hover_cursor(drag_host_, cur);
                    if (GetCursor() != cur) SetCursor(cur);
                }
                return true;
            }
            if (m == WM_LBUTTONUP || m == WM_NCLBUTTONUP || m == 0x0247u /*WM_POINTERUP*/ ||
                m == WM_CAPTURECHANGED || m == WM_CANCELMODE ||
                (m == WM_ACTIVATEAPP && msg->wParam == 0) || m == WM_KILLFOCUS) {
                finish_divider_drag_ui_thread(false);
                return (m == WM_LBUTTONUP || m == WM_NCLBUTTONUP || m == 0x0247u);
            }
            if (m == WM_RBUTTONDOWN || ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && msg->wParam == VK_ESCAPE)) {
                finish_divider_drag_ui_thread(true /* cancel & revert */);
                return true;
            }
            return false;
        }

        // 2. Track window/layout transitions so cached screen rects never go stale.
        if (m == WM_SIZE || m == WM_MOVE || m == WM_WINDOWPOSCHANGED || m == WM_EXITSIZEMOVE ||
            m == WM_DISPLAYCHANGE || m == 0x02E0u /*WM_DPICHANGED*/) {
            geom_dirty_.store(true, std::memory_order_release);
            return false;
        }
        if (m == WM_MOUSELEAVE) {
            if (hover_active_.load(std::memory_order_relaxed)) {
                clear_divider_hover_ui_thread();
            }
            return false;
        }

        const bool is_wintab_pkt = (m == 0x7FF0u /*WT_PACKET*/);
        const bool is_move       = (m == WM_MOUSEMOVE || m == 0x0245u /*WM_POINTERUPDATE*/ || is_wintab_pkt);
        const bool is_down       = (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == 0x0246u /*WM_POINTERDOWN*/);
        if (!is_move && !is_down) {
            return false;
        }
        // Zero overhead while panning, zooming, or dragging another CSP control.
        if (m == WM_MOUSEMOVE && (msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) != 0) {
            return false;
        }

        // 3. Lazy one-time bootstrap & throttled geometry refresh (0 cost when no splits exist).
        const uint64_t now_ms = GetTickCount64();
        if (!has_live_splits_.load(std::memory_order_acquire)) {
            if (geom_dirty_.load(std::memory_order_acquire) || last_empty_probe_ms_ == 0ULL) {
                if (last_empty_probe_ms_ == 0ULL || (now_ms - last_empty_probe_ms_) >= 250ULL) {
                    last_empty_probe_ms_ = now_ms;
                    refresh_live_split_geometries_ui_thread(true);
                }
            }
            if (!has_live_splits_.load(std::memory_order_acquire)) {
                if (hover_active_.load(std::memory_order_relaxed)) {
                    clear_divider_hover_ui_thread();
                }
                return false;
            }
        } else if (geom_dirty_.load(std::memory_order_acquire) ||
                   (now_ms - last_geom_refresh_ms_) >= 350ULL) {
            refresh_live_split_geometries_ui_thread(false);
            if (!has_live_splits_.load(std::memory_order_acquire)) {
                if (hover_active_.load(std::memory_order_relaxed)) {
                    clear_divider_hover_ui_thread();
                }
                return false;
            }
        }

        // 4. 0-syscall screen-space union reject (filters out >99.9% of canvas mouse/stylus moves).
        const bool have_msg_pt = (msg->pt.x != 0 || msg->pt.y != 0);
        if (have_msg_pt && !is_down) {
            RectI u{};
            {
                std::lock_guard<std::mutex> glk(geom_mu_);
                u = cached_union_screen_rc_;
            }
            if (!u.contains(msg->pt.x, msg->pt.y)) {
                if (hover_active_.load(std::memory_order_relaxed)) {
                    clear_divider_hover_ui_thread();
                }
                return false;
            }
        }

        POINT spt{};
        if (!GetCursorPos(&spt)) spt = msg->pt;

        // Always refresh live rects right on click/pen-down so drag starts from exact CSP geometry.
        if (is_down) {
            RectI u{};
            {
                std::lock_guard<std::mutex> glk(geom_mu_);
                u = cached_union_screen_rc_;
            }
            const RectI wide_u{ u.left - 80, u.top - 80, u.right + 80, u.bottom + 80 };
            if (!wide_u.contains(spt.x, spt.y)) {
                return false;
            }
            refresh_live_split_geometries_ui_thread(true);
        }

        LiveSplitGeometry  hit_geom{};
        VerticalDividerHit hit{};
        if (!find_live_divider_hit(msg->hwnd, is_wintab_pkt, spt, hit_geom, hit)) {
            if (hover_active_.load(std::memory_order_relaxed)) {
                clear_divider_hover_ui_thread();
            }
            return false;
        }

        if (is_move) {
            const bool entered_or_changed =
                !hover_active_.load(std::memory_order_relaxed) ||
                hover_hit_.split_dock_id != hit.split_dock_id ||
                hover_hit_.divider_index != hit.divider_index ||
                hover_hit_.seam_x != hit.seam_x ||
                hover_host_ != hit_geom.host_hwnd;

            if (entered_or_changed) {
                if (hover_active_.load(std::memory_order_relaxed)) {
                    invalidate_divider_strip(hover_host_, hover_strip_client_rc_);
                }
                hover_hit_  = hit;
                hover_host_ = hit_geom.host_hwnd;
                hover_strip_client_rc_ = compute_divider_client_strip(hit_geom, hit.seam_x);

                hover_host_hwnd_.store(hit_geom.host_hwnd, std::memory_order_release);
                hover_seam_client_x_.store(
                    (hover_strip_client_rc_.left + hover_strip_client_rc_.right) / 2,
                    std::memory_order_relaxed);
                hover_client_top_.store(hover_strip_client_rc_.top, std::memory_order_relaxed);
                hover_client_bottom_.store(hover_strip_client_rc_.bottom, std::memory_order_relaxed);
                hover_active_.store(true, std::memory_order_release);

                st_divider_hover_hits_.fetch_add(1, std::memory_order_relaxed);
                invalidate_divider_strip(hover_host_, hover_strip_client_rc_);
            }

            if (HCURSOR cur = get_sizewe_cursor()) {
                apply_hover_cursor(is_wintab_pkt ? hit_geom.host_hwnd : msg->hwnd, cur);
                if (GetCursor() != cur) SetCursor(cur);
            }
            return true;
        }

        if (is_down) {
            return begin_divider_drag_ui_thread(hit_geom, hit, spt.x);
        }
        return false;
    }

    // Optional native-themed hover/active vertical seam highlight (0 cost at rest!).
    bool needs_overlay_in_rect(HWND blit_hwnd, const RECT* blit_rc, bool enabled) const noexcept {
        if (!enabled || !blit_hwnd || !initialized_.load(std::memory_order_acquire)) return false;
        const bool active = divider_dragging_.load(std::memory_order_acquire) ||
                            hover_active_.load(std::memory_order_acquire);
        if (!active) return false;
        HWND h = hover_host_hwnd_.load(std::memory_order_acquire);
        if (blit_hwnd != h) return false;
        const int32_t sx = hover_seam_client_x_.load(std::memory_order_relaxed);
        const int32_t t  = hover_client_top_.load(std::memory_order_relaxed);
        const int32_t b  = hover_client_bottom_.load(std::memory_order_relaxed);
        if (b <= t) return false;
        if (!blit_rc) return true;
        return blit_rc->left <= (sx + 3) && blit_rc->right >= (sx - 3) &&
               blit_rc->top < b && blit_rc->bottom > t;
    }

    void draw_divider_overlay(HDC hdc, HWND blit_hwnd, const RECT* blit_rc, bool enabled) const noexcept {
        if (!hdc || !needs_overlay_in_rect(blit_hwnd, blit_rc, enabled)) return;
        const bool is_drag = divider_dragging_.load(std::memory_order_acquire);
        const int32_t sx   = hover_seam_client_x_.load(std::memory_order_relaxed);
        const int32_t top  = hover_client_top_.load(std::memory_order_relaxed);
        const int32_t bot  = hover_client_bottom_.load(std::memory_order_relaxed);
        if (bot <= top) return;

        const VerticalDockThemeMetrics tm = build_theme_metrics(
            query_csp_theme(reinterpret_cast<const uint8_t*>(base_)), 1.0f);
        const COLORREF col = resolve_divider_theme_color(tm, true, is_drag);
        RECT bar{ sx - 1, top, sx + (is_drag ? 2 : 1), bot };
        HBRUSH br = CreateSolidBrush(col);
        if (br) {
            FillRect(hdc, &bar, br);
            DeleteObject(br);
        }
    }

    // UI-thread-only self-healing recovery pass:
    //   1. Rescues any registered CSP palette whose parent_weak is dead (uses == 0,
    //      e.g. Tool Settings / palettekindtooloption orphaned by a split collapse)
    //      back into a visible native docked column (or on-screen floating window).
    //   2. Collapses any 1-pane-stranded nested horizontal split PWDock and
    //      repairs any hidden or zero/negative-width split panes, also re-syncing
    //      registry_ after hot-reload.
    uint32_t recover_orphaned_palettes_ui_thread() noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !base_) return 0u;
        needs_startup_heal_.store(false, std::memory_order_release);
        return run_self_heal_pass(nullptr);
    }

    // ------------------------------------------------------------------------
    // Hook 1: PWBooth::OnDropView (RVA 0x1CAC4D0)
    // ------------------------------------------------------------------------
    int32_t on_booth_drop_view(
        FnBoothOnDropView orig_fn,
        void* booth_this,
        void* drop_evt,
        bool enabled
    ) noexcept {
        if (!enabled || !initialized_.load(std::memory_order_acquire) || !booth_this || !drop_evt) {
            if (!enabled) clear_pending();
            return orig_fn(booth_this, drop_evt);
        }

        // Fast-path event ID filter (zero overhead for non-drop events).
        if (!is_drop_view_event_seh(drop_evt)) {
            return orig_fn(booth_this, drop_evt);
        }

        st_hittest_calls_.fetch_add(1, std::memory_order_relaxed);

        // Target must be a valid docked PWBooth whose direct parent is a valid PWDock.
        if (!seh::validate_pwbooth_seh(booth_this, vtable_pwbooth_)) {
            return orig_fn(booth_this, drop_evt);
        }

        BoostSp parent_weak{};
        if (!seh::read_pwview_parent_weak_seh(booth_this, parent_weak) || !parent_weak.px) {
            return orig_fn(booth_this, drop_evt);
        }

        DockOrient parent_orient = DockOrient::Vertical;
        uint32_t   parent_flags  = 0;
        uint32_t   parent_slots  = 0;
        if (!seh::read_pwdock_info_seh(parent_weak.px, vtable_pwdock_, parent_orient, parent_flags, parent_slots)) {
            return orig_fn(booth_this, drop_evt);
        }

        // Only operate inside vertical palette dock columns (inside PWDockContainer)
        // OR nested horizontal split rows (tracked OR structurally detected after
        // hot-reload). Strictly excludes CSP's main-window shell docks and floating docks.
        bool parent_is_nested_split = false;
        if (parent_orient == DockOrient::Horizontal) {
            parent_is_nested_split = is_tracked_or_structural_split_dock(parent_weak.px);
            if (!parent_is_nested_split) {
                return orig_fn(booth_this, drop_evt);
            }
        } else {
            if ((parent_flags & dock_flags::kMainShellMask) != 0u) {
                return orig_fn(booth_this, drop_evt);
            }
            BoostSp gp_weak{};
            int32_t gp_uses = 0;
            if (!seh::read_pwview_parent_weak_seh(parent_weak.px, gp_weak) ||
                !seh::read_sp_uses_seh(gp_weak.ctrl, gp_uses) || gp_uses <= 0 ||
                !seh::validate_pwview_seh(gp_weak.px, vtable_dock_container_)) {
                return orig_fn(booth_this, drop_evt);
            }
        }

        // Unpack CSP's drop query and evaluate our Left/Right split zone inside SEH.
        HitTestEvalOut eval{};
        DropZoneConfig dz_cfg{};
        dz_cfg.min_pane_width_px = static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));

        const uint32_t existing_in_row = parent_is_nested_split ? std::max<uint32_t>(1u, parent_slots) : 1u;
        const bool handled = eval_and_pack_drop_view_seh(
            booth_this, drop_evt, dz_cfg, existing_in_row, eval);

        if (handled && (eval.hit.zone == DropZoneKind::LeftSplit || eval.hit.zone == DropZoneKind::RightSplit)) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                pending_.active       = true;
                pending_.target_booth = booth_this;
                pending_.parent_dock  = parent_weak.px;
                pending_.dragged_view = eval.dragged_view_px;
                pending_.side         = (eval.hit.zone == DropZoneKind::LeftSplit) ? SplitSide::Left : SplitSide::Right;
                pending_.marker_type  = eval.hit.marker_type;
                pending_.tick_ms      = GetTickCount64();
            }
            st_hittest_lr_hits_.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }

        // Cursor moved out of Left/Right split strip -> clear stale pending split for this booth.
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pending_.active && pending_.target_booth == booth_this) {
                pending_ = {};
            }
        }
        return orig_fn(booth_this, drop_evt);
    }

    // ------------------------------------------------------------------------
    // Hook 2: PWBooth::ExecuteDrop (RVA 0x1CA2010)
    // ------------------------------------------------------------------------
    void on_booth_execute_drop(
        FnBoothExecuteDrop orig_fn,
        void* source_booth,
        BoostSp* dragged_view_byval,
        const int32_t* drag_rect,
        const void* drop_result_raw,
        bool enabled
    ) noexcept {
        if (!initialized_.load(std::memory_order_acquire) ||
            !source_booth || !dragged_view_byval || !drop_result_raw) {
            clear_pending();
            orig_fn(source_booth, dragged_view_byval, drag_rect, drop_result_raw);
            return;
        }

        // Capture dragged view raw pointer and source_booth's old parent dock
        // BEFORE any mutation (even in Stock Mode!) so we can:
        //   (1) defer any split collapse until AFTER orig_fn finishes inserting
        //       the dragged view (fixes Tool Settings orphan bug when dropping
        //       onto insert_before_view == split_dock or tab-merging in-row!),
        //   (2) collapse any pre-existing split row left with 1 pane cleanly,
        //   (3) verify & self-heal dragged_view if anything ever orphaned it.
        void* dragged_px_watch   = nullptr;
        void* source_old_parent  = nullptr;
        bool  source_was_in_split = false;
        {
            uint64_t tmp = 0;
            if (seh::read_u64_seh(dragged_view_byval, tmp)) {
                dragged_px_watch = reinterpret_cast<void*>(static_cast<uintptr_t>(tmp));
            }
            BoostSp src_parent_weak{};
            if (seh::read_pwview_parent_weak_seh(source_booth, src_parent_weak) && src_parent_weak.px) {
                source_old_parent   = src_parent_weak.px;
                source_was_in_split = is_tracked_or_structural_split_dock(source_old_parent);
            }
        }

        if (!enabled) {
            clear_pending();
            {
                ScopedDeferredReconcile defer_guard(this);
                orig_fn(source_booth, dragged_view_byval, drag_rect, drop_result_raw);
            }
            if (source_was_in_split && dragged_px_watch) {
                run_self_heal_pass(dragged_px_watch);
            }
            return;
        }

        // Read drop result fields under SEH to match our pending vertical split.
        void*   res_target_px = nullptr;
        int32_t res_marker    = 0;
        int32_t res_kind      = 0;
        void*   dragged_px    = nullptr;
        if (!read_drop_result_header_seh(drop_result_raw, dragged_view_byval,
                                         res_target_px, res_marker, res_kind, dragged_px)) {
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            clear_pending();
            {
                ScopedDeferredReconcile defer_guard(this);
                orig_fn(source_booth, dragged_view_byval, drag_rect, drop_result_raw);
            }
            if (source_was_in_split && dragged_px_watch) {
                run_self_heal_pass(dragged_px_watch);
            }
            return;
        }

        PendingSplit matched{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            const uint64_t now = GetTickCount64();
            if (pending_.active &&
                res_kind == static_cast<int32_t>(DropActionKind::TabMerge) &&
                (res_marker == static_cast<int32_t>(DropMarkerType::LeftVertical) ||
                 res_marker == static_cast<int32_t>(DropMarkerType::RightVertical)) &&
                pending_.target_booth == res_target_px &&
                pending_.dragged_view == dragged_px &&
                (now - pending_.tick_ms) <= 5000ULL) {
                matched  = pending_;
                pending_ = {};
            } else {
                pending_ = {};
            }
        }

        if (!matched.active) {
            // CRITICAL ROOT-CAUSE FIX:
            // Wrap stock PWBooth::ExecuteDrop in ScopedDeferredReconcile so any
            // PWDock::OnChildRemoved fired mid-drop (e.g. during DetachTab +
            // WrapInBooth before PWDock::InsertBefore) NEVER removes split_dock
            // while drop_result.insert_before_view still references it.
            {
                ScopedDeferredReconcile defer_guard(this);
                orig_fn(source_booth, dragged_view_byval, drag_rect, drop_result_raw);
            }
            if (source_was_in_split || needs_startup_heal_.exchange(false, std::memory_order_acq_rel)) {
                run_self_heal_pass(dragged_px_watch);
            }
            return;
        }

        // Execute native PWDock(orient=1) split creation or append inside SEH with
        // deferred-reconciliation guard so transient 1-slot states during same-row
        // reorder or tab detach never collapse mid-mutation.
        SplitExecOutcome exec{};
        const int32_t min_w = static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
        bool ok = false;
        {
            ScopedDeferredReconcile defer_guard(this);
            ok = execute_vertical_split_seh(
                source_booth, dragged_view_byval, matched.target_booth, matched.side, min_w, exec);

            if (!ok && !exec.consumed_dragged_sp) {
                // We did not consume dragged_view_byval yet; fall back to stock drop
                // STILL inside defer_guard so split_dock stays intact during orig_fn!
                orig_fn(source_booth, dragged_view_byval, drag_rect, drop_result_raw);
            }
        }

        if (!ok) {
            if (source_was_in_split && dragged_px_watch) {
                run_self_heal_pass(dragged_px_watch);
            }
            return;
        }

        // Update registry and remember last parent column outside SEH.
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (exec.parent_dock_id != 0) {
                last_parent_dock_id_ = exec.parent_dock_id;
            }
            if (exec.created_new_split) {
                const uint64_t left_id  = (matched.side == SplitSide::Left) ? exec.dropped_booth_id : exec.target_booth_id;
                const uint64_t right_id = (matched.side == SplitSide::Left) ? exec.target_booth_id  : exec.dropped_booth_id;
                registry_.create_split(exec.split_dock_id, exec.parent_dock_id, left_id, right_id, min_w);
            } else {
                registry_.insert_pane_into_split(
                    exec.split_dock_id, exec.target_booth_id, exec.dropped_booth_id, matched.side, min_w);
            }
        }
        if (exec.created_new_split) {
            st_splits_created_.fetch_add(1, std::memory_order_relaxed);
        } else {
            st_splits_appended_.fetch_add(1, std::memory_order_relaxed);
        }

        // Verify source split row (if different and not already drained) and guard
        // against any orphaned dragged palette.
        if (source_old_parent && reinterpret_cast<uint64_t>(source_old_parent) != exec.split_dock_id) {
            reconcile_split_after_removal(source_old_parent, source_booth);
        }
        if (dragged_px_watch || needs_startup_heal_.exchange(false, std::memory_order_acq_rel)) {
            run_self_heal_pass(dragged_px_watch);
        } else {
            refresh_live_split_geometries_ui_thread(true);
        }
        persist_splits_locked_best_effort();
    }

    // ------------------------------------------------------------------------
    // Hook 3: PWDock::OnChildRemoved (RVA 0x1C7A2E0)
    // ------------------------------------------------------------------------
    void on_dock_child_removed(
        FnDockOnChildRemoved orig_fn,
        void* dock_this,
        BoostSp* removed_child_byval,
        bool enabled
    ) noexcept {
        (void)enabled; // Always maintain/collapse existing nested splits even in Stock Mode!

        void* removed_px = nullptr;
        if (removed_child_byval) {
            uint64_t tmp = 0;
            if (seh::read_u64_seh(removed_child_byval, tmp)) {
                removed_px = reinterpret_cast<void*>(static_cast<uintptr_t>(tmp));
            }
        }

        // Always let CSP erase the slot first (consumes removed_child_byval).
        orig_fn(dock_this, removed_child_byval);

        if (!initialized_.load(std::memory_order_acquire) || !dock_this) {
            return;
        }

        auto& st = deferred_state();
        if (dock_this == st.collapsing_dock) {
            return;
        }

        if (!is_tracked_or_structural_split_dock(dock_this)) {
            return;
        }

        if (st.depth > 0) {
            // Defer collapse until ExecuteDrop / active tree mutation completes!
            // Pin dock_this with a strong BoostSp so it cannot dangle before drain.
            queue_deferred_reconcile(dock_this, removed_px);
            return;
        }

        reconcile_split_after_removal(dock_this, removed_px);
    }

    // Called on UI thread after URApp::ApplyWorkspace to drop stale pointers
    // from destroyed layouts and automatically heal any orphaned palettes.
    void on_workspace_applied() noexcept {
        abort_active_drag_and_hover(false);
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_ = {};
            last_parent_dock_id_ = 0;
            registry_.clear();
        }
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            cached_splits_.clear();
            cached_union_screen_rc_ = {};
        }
        has_live_splits_.store(false, std::memory_order_release);
        geom_dirty_.store(true, std::memory_order_release);
        if (initialized_.load(std::memory_order_acquire) && base_) {
            needs_startup_heal_.store(false, std::memory_order_release);
            run_self_heal_pass(nullptr);
        }
    }

private:
    struct PendingSplit {
        bool           active       = false;
        void*          target_booth = nullptr;
        void*          parent_dock  = nullptr;
        void*          dragged_view = nullptr;
        SplitSide      side         = SplitSide::Left;
        DropMarkerType marker_type  = DropMarkerType::None;
        uint64_t       tick_ms      = 0;
    };

    struct HitTestEvalOut {
        DropZoneHit hit{};
        void*       dragged_view_px = nullptr;
    };

    struct SplitExecOutcome {
        bool     consumed_dragged_sp = false;
        bool     created_new_split   = false;
        uint64_t split_dock_id       = 0;
        uint64_t parent_dock_id      = 0;
        uint64_t target_booth_id     = 0;
        uint64_t dropped_booth_id    = 0;
    };

    struct SDpiInfo {
        uint64_t raw[4]{0, 0, 0, 0}; // 32 bytes (2 x 16-byte SLength initialized by 0x2180C00)
    };

    struct SDetachedTabBuf {
        alignas(16) uint8_t raw[0x160]{}; // Safe headroom for detached tab struct (dtor @ 0x2B4350)
    };

    struct PendingDockReconcile {
        BoostSp dock_sp{};     // Owned strong ref (via GetSharedSelf); released on drain
        void*   removed_px = nullptr;
    };

    struct DeferredReconcileState {
        uint32_t                          depth = 0;
        void*                             collapsing_dock = nullptr;
        std::vector<PendingDockReconcile> queue;
    };

    static DeferredReconcileState& deferred_state() noexcept {
        static thread_local DeferredReconcileState t_state{};
        return t_state;
    }

    struct ScopedDeferredReconcile {
        VerticalPanelDockEngine* engine = nullptr;
        DeferredReconcileState&  state;

        explicit ScopedDeferredReconcile(VerticalPanelDockEngine* eng) noexcept
            : engine(eng), state(deferred_state()) {
            ++state.depth;
        }
        ~ScopedDeferredReconcile() noexcept {
            if (state.depth > 0) --state.depth;
            if (state.depth == 0 && engine && !state.queue.empty()) {
                engine->drain_deferred_reconciles();
            }
        }
    };

    struct ScopedCollapsingDockGuard {
        DeferredReconcileState& state;
        void*                   prev = nullptr;
        ScopedCollapsingDockGuard(DeferredReconcileState& s, void* d) noexcept
            : state(s), prev(s.collapsing_dock) {
            state.collapsing_dock = d;
        }
        ~ScopedCollapsingDockGuard() noexcept {
            state.collapsing_dock = prev;
        }
    };

    struct SelfHealSnapshot {
        void*    orphan_entries[16]{};
        uint32_t orphan_count     = 0;
        void*    split_docks[32]{};
        uint32_t split_dock_count = 0;
        void*    best_col_dock    = nullptr;
        int32_t  best_col_x       = 0x7FFFFFFF;
    };

    struct LiveSplitGeometry {
        void*    split_dock    = nullptr;
        uint64_t split_dock_id = 0;
        HWND     host_hwnd     = nullptr;
        RectI    dock_screen_rc{};
        RectI    dock_client_rc{};
        int32_t  half_hit_px   = kDefaultDividerHalfHitPx;
        uint32_t pane_count    = 0;
        uint64_t pane_ids[kMaxSplitPanesPerRow]{};
        RectI    pane_screen_rcs[kMaxSplitPanesPerRow]{};
    };

    HCURSOR get_sizewe_cursor() const noexcept {
        HCURSOR c = cur_sizewe_;
        return c ? c : LoadCursorW(nullptr, MAKEINTRESOURCEW(32644) /* IDC_SIZEWE */);
    }

    static bool is_cursor_on_host(HWND host, POINT screen_pt) noexcept {
        if (!host || !IsWindow(host) || !IsWindowVisible(host) || !IsWindowEnabled(host) || IsIconic(host)) {
            return false;
        }
        HWND top = WindowFromPoint(screen_pt);
        return (top != nullptr) && (top == host || IsChild(host, top));
    }

    static RectI compute_divider_client_strip(const LiveSplitGeometry& geom, int32_t seam_screen_x) noexcept {
        const int32_t cx = geom.dock_client_rc.left + (seam_screen_x - geom.dock_screen_rc.left);
        return RectI{ cx - 4, geom.dock_client_rc.top, cx + 5, geom.dock_client_rc.bottom };
    }

    static void invalidate_divider_strip(HWND host, const RectI& client_strip) noexcept {
        if (!host || !IsWindow(host) || client_strip.empty()) return;
        RECT r{ client_strip.left, client_strip.top, client_strip.right, client_strip.bottom };
        InvalidateRect(host, &r, FALSE);
    }

    void apply_hover_cursor(HWND target, HCURSOR want) noexcept {
        if (!target || !want || !IsWindow(target)) return;
        if (cursor_override_hwnd_ == target && active_override_cursor_ == want) return;
        if (cursor_override_hwnd_ && cursor_override_hwnd_ != target) {
            restore_hover_cursor();
        }
        auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
        if (!cursor_override_hwnd_) {
            saved_class_cursor_   = reinterpret_cast<HCURSOR>(GetClassLongPtrW(target, GCLP_HCURSOR));
            cursor_override_hwnd_ = target;
        }
        set_cls(target, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(want));
        active_override_cursor_ = want;
        notify_csp_cursor_changed();
    }

    void restore_hover_cursor() noexcept {
        if (!cursor_override_hwnd_) return;
        HWND    h    = cursor_override_hwnd_;
        HCURSOR orig = saved_class_cursor_;
        cursor_override_hwnd_   = nullptr;
        saved_class_cursor_     = nullptr;
        active_override_cursor_ = nullptr;
        if (IsWindow(h)) {
            auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
            set_cls(h, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(orig));
            notify_csp_cursor_changed();
            if (orig && GetCursor() != orig) SetCursor(orig);
        }
    }

    void clear_divider_hover_ui_thread() noexcept {
        const bool was_hover = hover_active_.exchange(false, std::memory_order_acq_rel);
        HWND  old_host  = hover_host_;
        RectI old_strip = hover_strip_client_rc_;
        hover_hit_             = {};
        hover_host_            = nullptr;
        hover_strip_client_rc_ = {};
        hover_host_hwnd_.store(nullptr, std::memory_order_release);
        hover_seam_client_x_.store(0, std::memory_order_relaxed);
        hover_client_top_.store(0, std::memory_order_relaxed);
        hover_client_bottom_.store(0, std::memory_order_relaxed);
        if (!drag_session_.active()) {
            restore_hover_cursor();
        }
        if (was_hover && old_host && !old_strip.empty()) {
            invalidate_divider_strip(old_host, old_strip);
        }
    }

    void abort_active_drag_and_hover(bool revert_widths) noexcept {
        if (drag_session_.active() || drag_dock_sp_.px || drag_captured_) {
            if (revert_widths && drag_session_.active() && drag_dock_sp_.px && base_) {
                finish_divider_drag_ui_thread(true);
            } else {
                if (drag_captured_ && drag_host_ && GetCapture() == drag_host_) {
                    ReleaseCapture();
                }
                if (drag_dock_sp_.px || drag_dock_sp_.ctrl) {
                    if (base_) release_sp_seh(drag_dock_sp_);
                    else drag_dock_sp_ = {};
                }
                drag_session_.reset();
                drag_host_     = nullptr;
                drag_captured_ = false;
                drag_geom_     = {};
                divider_dragging_.store(false, std::memory_order_release);
                drag_host_hwnd_.store(nullptr, std::memory_order_release);
            }
        }
        clear_divider_hover_ui_thread();
        restore_hover_cursor();
    }

    bool query_live_split_geom_seh(void* split_dock, LiveSplitGeometry& out) const noexcept {
        out = {};
        if (!base_ || !split_dock || !vtable_pwdock_) return false;
        BoostSp root_sp{};
        __try {
            using FnIsTreeVis   = int32_t(__fastcall*)(void*);
            using FnGetRootView = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnGetRect     = void(__fastcall*)(void*, RectI*);
            using FnConvToWin   = void(__fastcall*)(void*, RectI*, const RectI*);
            using FnToScreen    = void(__fastcall*)(void*, RectI*, const RectI*);
            using FnHalfThick   = uint64_t(__fastcall*)(void*);

            DockOrient orient = DockOrient::Vertical;
            uint32_t   flags  = 0;
            uint32_t   slots  = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, orient, flags, slots) ||
                orient != DockOrient::Horizontal ||
                (flags & dock_flags::kMainShellMask) != 0u ||
                slots < 2u) {
                return false;
            }
            if (fn_at<FnIsTreeVis>(rva::kHelperViewIsTreeVisible)(split_dock) == 0) {
                return false;
            }

            fn_at<FnGetRootView>(rva::kHelperViewGetRootView)(split_dock, &root_sp);
            HWND host = nullptr;
            if (root_sp.px && seh::is_plausible_ptr(root_sp.px)) {
                const auto* rv = reinterpret_cast<const uint8_t*>(root_sp.px);
                const uintptr_t rvt = *reinterpret_cast<const uintptr_t*>(rv + off::kViewVtable);
                if (!vtable_pwsash_ || rvt == vtable_pwsash_) {
                    const auto* pw_win  = *reinterpret_cast<const uint8_t* const*>(rv + off::kRootViewWindowPx);
                    const auto* pw_ctrl = *reinterpret_cast<const uint8_t* const*>(rv + off::kRootViewWindowCtrl);
                    if (seh::is_plausible_ptr(pw_win) && seh::is_plausible_ptr(pw_ctrl) &&
                        *reinterpret_cast<const int32_t*>(pw_ctrl + off::kSpCtrlUses) > 0 &&
                        *reinterpret_cast<const int32_t*>(pw_win + off::kPwWindowValidFlag) != 0) {
                        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + off::kPwWindowOsWindowPtr);
                        if (seh::is_plausible_ptr(os_win)) {
                            host = *reinterpret_cast<HWND const*>(os_win + off::kOsWindowHwnd);
                        }
                    }
                }
            }
            release_sp_seh(root_sp);

            if (!host || !IsWindow(host) || !IsWindowVisible(host) || IsIconic(host)) {
                return false;
            }

            RectI dock_local{};
            RectI dock_win{};
            RectI dock_screen{};
            fn_at<FnGetRect>(rva::kHelperViewGetLocalRect)(split_dock, &dock_local);
            if (dock_local.empty()) return false;

            fn_at<FnConvToWin>(rva::kHelperViewConvertToWin)(split_dock, &dock_win, &dock_local);
            RECT hcr{};
            GetClientRect(host, &hcr);
            RECT dwr{ dock_win.left, dock_win.top, dock_win.right, dock_win.bottom };
            RECT inter{};
            if (!IntersectRect(&inter, &dwr, &hcr) ||
                (inter.right - inter.left) < 8 || (inter.bottom - inter.top) < 8) {
                return false;
            }

            void** dvt = *reinterpret_cast<void***>(split_dock);
            reinterpret_cast<FnToScreen>(dvt[off::kViewVslotRectToScreen / sizeof(void*)])(
                split_dock, &dock_screen, &dock_local);
            if (dock_screen.empty() || dock_screen.width() < 24 || dock_screen.height() < 24) {
                return false;
            }

            SDpiInfo dpi{};
            init_and_read_dpi_seh(split_dock, dpi);
            const uint64_t packed_half = fn_at<FnHalfThick>(rva::kHelperMarkerHalfThick)(&dpi);
            const int32_t  half_w      = std::clamp<int32_t>(static_cast<int32_t>(packed_half & 0xFFFFFFFFULL), 4, 48);
            const float    dpi_scale   = std::clamp(static_cast<float>(half_w) / 8.0f, 1.0f, 4.0f);

            out.split_dock     = split_dock;
            out.split_dock_id  = reinterpret_cast<uint64_t>(split_dock);
            out.host_hwnd      = host;
            out.dock_screen_rc = dock_screen;
            out.dock_client_rc = dock_win;
            out.half_hit_px    = std::clamp<int32_t>(
                scale_px_dpi(kDefaultDividerHalfHitPx, dpi_scale),
                kMinDividerHalfHitPx,
                kMaxDividerHalfHitPx);
            out.pane_count     = 0;

            for (uint32_t si = 0; si < slots && out.pane_count < kMaxSplitPanesPerRow; ++si) {
                BoostSp c{};
                int32_t cv = 0;
                if (!seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, si, c)) continue;
                if (!seh::read_pwview_visible_seh(c.px, cv) || cv != 1) continue;
                RectI c_local{};
                RectI c_screen{};
                fn_at<FnGetRect>(rva::kHelperViewGetLocalRect)(c.px, &c_local);
                if (c_local.empty()) continue;
                void** cvt = *reinterpret_cast<void***>(c.px);
                reinterpret_cast<FnToScreen>(cvt[off::kViewVslotRectToScreen / sizeof(void*)])(
                    c.px, &c_screen, &c_local);
                if (c_screen.empty()) continue;
                out.pane_ids[out.pane_count]        = reinterpret_cast<uint64_t>(c.px);
                out.pane_screen_rcs[out.pane_count] = c_screen;
                ++out.pane_count;
            }
            return out.pane_count >= 2u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_seh(root_sp);
            out = {};
            return false;
        }
    }

    // Relaxes child PWBooth SDockSlot::minW (+0x30, stock 168px) down to <= max_allowed_min_w
    // on a nested horizontal split PWDock so neither CSP's native LayoutSolver nor our divider
    // drag handler is deadlocked inside ~236-336px palette dock columns.
    bool relax_split_dock_min_widths_seh(void* split_dock, int32_t max_allowed_min_w) const noexcept {
        if (!base_ || !split_dock || !vtable_pwdock_ || max_allowed_min_w < 16) return false;
        __try {
            using FnSLengthGetPx = int32_t(__fastcall*)(const void*);
            using FnSLengthSetPx = void(__fastcall*)(void*, int32_t);

            DockOrient orient = DockOrient::Vertical;
            uint32_t   flags  = 0;
            uint32_t   slots  = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, orient, flags, slots) ||
                orient != DockOrient::Horizontal ||
                (flags & dock_flags::kMainShellMask) != 0u ||
                slots < 2u) {
                return false;
            }

            const auto* db = reinterpret_cast<const uint8_t*>(split_dock);
            const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsBegin);
            const uintptr_t end = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsEnd);
            if (!seh::is_plausible_ptr(reinterpret_cast<const void*>(beg)) || end < beg) {
                return false;
            }

            auto fn_get = fn_at<FnSLengthGetPx>(rva::kHelperSLengthGetPx);
            auto fn_set = fn_at<FnSLengthSetPx>(rva::kHelperSLengthSetPx);

            for (uint32_t i = 0; i < slots; ++i) {
                const uintptr_t slot_addr = beg + static_cast<size_t>(i) * off::kSlotSize;
                if (slot_addr + off::kSlotSize > end) break;
                void* min_w_len = reinterpret_cast<void*>(slot_addr + off::kSlotMinW);
                const int32_t cur_min = fn_get(min_w_len);
                if (cur_min > max_allowed_min_w) {
                    fn_set(min_w_len, max_allowed_min_w);
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Applies exact side-by-side pane widths live to a nested horizontal split PWDock:
    //   1. Sets each visible child PWBooth rect via PWView::SetRect (vtable+0x40),
    //   2. Relaxes SDockSlot::minW (+0x30) <= eff_min_w via SLength::SetPx (0x1A8A170),
    //   3. Syncs SDockSlot::curW (+0x88) via PWDock::SyncSlotCurrentSizes (0x1C75BA0) so
    //      sum(slot.curW) == dock_width and future PWDock::Layout preserves exact widths,
    //   4. On final_commit, refreshes child hit-insets via PWDock::OnHitInsetChanged (0x1C7BB40),
    //   5. Invalidates split_dock via PWView::Invalidate (0x19EE0C0) + host HWND InvalidateRect.
    bool apply_split_widths_live_seh(
        void* split_dock,
        HWND host_hwnd,
        const uint64_t* pane_ids,
        const int32_t* target_widths,
        uint32_t pane_count,
        int32_t eff_min_w,
        bool final_commit,
        RectI* out_dock_screen,
        RectI* out_dock_client,
        RectI* out_pane_screens
    ) noexcept {
        if (!base_ || !split_dock || !pane_ids || !target_widths ||
            pane_count < 2u || pane_count > kMaxSplitPanesPerRow) {
            return false;
        }
        __try {
            using FnGetRect      = void(__fastcall*)(void*, RectI*);
            using FnSetRect      = void(__fastcall*)(void*, const RectI*);
            using FnConvToWin    = void(__fastcall*)(void*, RectI*, const RectI*);
            using FnToScreen     = void(__fastcall*)(void*, RectI*, const RectI*);
            using FnDockVoid     = void(__fastcall*)(void*);
            using FnSLengthGetPx = int32_t(__fastcall*)(const void*);
            using FnSLengthSetPx = void(__fastcall*)(void*, int32_t);

            DockOrient orient = DockOrient::Vertical;
            uint32_t   flags  = 0;
            uint32_t   slots  = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, orient, flags, slots) ||
                orient != DockOrient::Horizontal ||
                (flags & dock_flags::kMainShellMask) != 0u ||
                slots < pane_count) {
                return false;
            }

            RectI dock_local{};
            fn_at<FnGetRect>(rva::kHelperViewGetLocalRect)(split_dock, &dock_local);
            if (dock_local.empty()) return false;

            uint32_t vis_slot_indices[kMaxSplitPanesPerRow]{};
            void*    vis_views[kMaxSplitPanesPerRow]{};
            uint32_t vis_count = 0;

            for (uint32_t si = 0; si < slots; ++si) {
                BoostSp c{};
                int32_t cv = 0;
                if (!seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, si, c)) continue;
                if (!seh::read_pwview_visible_seh(c.px, cv) || cv != 1) continue;
                if (vis_count >= kMaxSplitPanesPerRow) return false;
                vis_slot_indices[vis_count] = si;
                vis_views[vis_count]        = c.px;
                ++vis_count;
            }
            if (vis_count != pane_count) return false;
            for (uint32_t k = 0; k < pane_count; ++k) {
                if (reinterpret_cast<uint64_t>(vis_views[k]) != pane_ids[k]) {
                    return false;
                }
            }

            const int32_t dock_w = dock_local.width();
            int32_t applied_w[kMaxSplitPanesPerRow]{};
            int32_t used_w = 0;
            for (uint32_t k = 0; k < pane_count; ++k) {
                if (k + 1u == pane_count) {
                    applied_w[k] = std::max<int32_t>(1, dock_w - used_w);
                } else {
                    const int32_t max_here = std::max<int32_t>(1, dock_w - used_w - static_cast<int32_t>(pane_count - 1u - k));
                    applied_w[k] = std::clamp<int32_t>(target_widths[k], 1, max_here);
                    used_w += applied_w[k];
                }
            }

            const auto* db = reinterpret_cast<const uint8_t*>(split_dock);
            const uintptr_t slots_beg = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsBegin);
            const uintptr_t slots_end = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsEnd);
            auto fn_get_px = fn_at<FnSLengthGetPx>(rva::kHelperSLengthGetPx);
            auto fn_set_px = fn_at<FnSLengthSetPx>(rva::kHelperSLengthSetPx);

            int32_t x = dock_local.left;
            for (uint32_t k = 0; k < pane_count; ++k) {
                const RectI rc{ x, dock_local.top, x + applied_w[k], dock_local.bottom };
                void** cvt = *reinterpret_cast<void***>(vis_views[k]);
                reinterpret_cast<FnSetRect>(cvt[off::kViewVslotSetRect / sizeof(void*)])(vis_views[k], &rc);
                x += applied_w[k];

                if (eff_min_w >= 16 && seh::is_plausible_ptr(reinterpret_cast<const void*>(slots_beg))) {
                    const uintptr_t slot_addr = slots_beg + static_cast<size_t>(vis_slot_indices[k]) * off::kSlotSize;
                    if (slot_addr + off::kSlotSize <= slots_end) {
                        void* min_w_len = reinterpret_cast<void*>(slot_addr + off::kSlotMinW);
                        if (fn_get_px(min_w_len) > eff_min_w) {
                            fn_set_px(min_w_len, eff_min_w);
                        }
                    }
                }
            }

            fn_at<FnDockVoid>(rva::kHelperDockSyncSizes)(split_dock);
            if (final_commit) {
                fn_at<FnDockVoid>(rva::kHelperDockOnHitInsetChg)(split_dock);
            }
            fn_at<FnDockVoid>(rva::kHelperViewInvalidate)(split_dock);

            RectI dock_win{};
            fn_at<FnConvToWin>(rva::kHelperViewConvertToWin)(split_dock, &dock_win, &dock_local);
            if (out_dock_client) *out_dock_client = dock_win;

            if (out_dock_screen) {
                void** dvt = *reinterpret_cast<void***>(split_dock);
                reinterpret_cast<FnToScreen>(dvt[off::kViewVslotRectToScreen / sizeof(void*)])(
                    split_dock, out_dock_screen, &dock_local);
            }
            if (out_pane_screens) {
                for (uint32_t k = 0; k < pane_count; ++k) {
                    RectI cl{};
                    fn_at<FnGetRect>(rva::kHelperViewGetLocalRect)(vis_views[k], &cl);
                    void** cvt = *reinterpret_cast<void***>(vis_views[k]);
                    reinterpret_cast<FnToScreen>(cvt[off::kViewVslotRectToScreen / sizeof(void*)])(
                        vis_views[k], &out_pane_screens[k], &cl);
                }
            }

            if (host_hwnd && IsWindow(host_hwnd) && !dock_win.empty()) {
                RECT inv{ dock_win.left - 2, dock_win.top - 2, dock_win.right + 2, dock_win.bottom + 2 };
                InvalidateRect(host_hwnd, &inv, FALSE);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    void refresh_live_split_geometries_ui_thread(bool force) noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !base_) {
            has_live_splits_.store(false, std::memory_order_release);
            return;
        }
        const uint64_t now_ms = GetTickCount64();
        if (!force && !geom_dirty_.load(std::memory_order_acquire) &&
            (now_ms - last_geom_refresh_ms_) < 200ULL) {
            return;
        }
        last_geom_refresh_ms_ = now_ms;
        geom_dirty_.store(false, std::memory_order_release);

        uint64_t preferred_col_id = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            preferred_col_id = last_parent_dock_id_;
        }

        SelfHealSnapshot snap{};
        std::vector<LiveSplitGeometry> fresh;
        RectI union_rc{};
        bool  have_union = false;

        if (collect_palette_health_seh(nullptr, preferred_col_id, snap)) {
            fresh.reserve(snap.split_dock_count);
            for (uint32_t i = 0; i < snap.split_dock_count; ++i) {
                LiveSplitGeometry g{};
                if (query_live_split_geom_seh(snap.split_docks[i], g)) {
                    if (!have_union) {
                        union_rc   = g.dock_screen_rc;
                        have_union = true;
                    } else {
                        union_rc.left   = std::min(union_rc.left,   g.dock_screen_rc.left);
                        union_rc.top    = std::min(union_rc.top,    g.dock_screen_rc.top);
                        union_rc.right  = std::max(union_rc.right,  g.dock_screen_rc.right);
                        union_rc.bottom = std::max(union_rc.bottom, g.dock_screen_rc.bottom);
                    }
                    fresh.push_back(g);
                }
            }
        }

        if (have_union) {
            union_rc.left   -= 48;
            union_rc.top    -= 48;
            union_rc.right  += 48;
            union_rc.bottom += 48;
        }

        const bool any_live = !fresh.empty();
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            cached_splits_.swap(fresh);
            cached_union_screen_rc_ = have_union ? union_rc : RectI{};
        }
        has_live_splits_.store(any_live, std::memory_order_release);
    }

    bool find_live_divider_hit(
        HWND msg_hwnd,
        bool is_wintab_pkt,
        POINT screen_pt,
        LiveSplitGeometry& out_geom,
        VerticalDividerHit& out_hit
    ) const noexcept {
        out_geom = {};
        out_hit  = {};
        std::vector<LiveSplitGeometry> snapshot;
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            if (!cached_union_screen_rc_.contains(screen_pt.x, screen_pt.y)) {
                return false;
            }
            snapshot = cached_splits_;
        }

        for (const auto& g : snapshot) {
            if (!g.host_hwnd || g.pane_count < 2u) continue;
            if (!is_wintab_pkt && msg_hwnd &&
                msg_hwnd != g.host_hwnd && !IsChild(g.host_hwnd, msg_hwnd)) {
                continue;
            }
            if (!g.dock_screen_rc.contains(screen_pt.x, screen_pt.y)) continue;

            std::vector<RectI> pane_rcs;
            pane_rcs.reserve(g.pane_count);
            for (uint32_t k = 0; k < g.pane_count; ++k) {
                pane_rcs.push_back(g.pane_screen_rcs[k]);
            }
            const VerticalDividerHit h = hit_test_vertical_divider(
                g.dock_screen_rc, pane_rcs, screen_pt.x, screen_pt.y, g.half_hit_px, g.split_dock_id);
            if (h.hit && is_cursor_on_host(g.host_hwnd, screen_pt)) {
                out_geom = g;
                out_hit  = h;
                return true;
            }
        }
        return false;
    }

    bool begin_divider_drag_ui_thread(
        const LiveSplitGeometry& geom,
        const VerticalDividerHit& hit,
        int32_t start_screen_x
    ) noexcept {
        if (!geom.split_dock || !geom.host_hwnd || !IsWindow(geom.host_hwnd) || geom.pane_count < 2u) {
            return false;
        }
        BoostSp pinned_sp{};
        if (!get_shared_self_seh(geom.split_dock, pinned_sp)) {
            return false;
        }

        std::vector<uint64_t> pane_ids;
        std::vector<int32_t>  init_widths;
        pane_ids.reserve(geom.pane_count);
        init_widths.reserve(geom.pane_count);
        for (uint32_t k = 0; k < geom.pane_count; ++k) {
            pane_ids.push_back(geom.pane_ids[k]);
            init_widths.push_back(std::max<int32_t>(1, geom.pane_screen_rcs[k].width()));
        }

        const int32_t cfg_min_w = static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
        if (!drag_session_.begin(geom.split_dock_id, hit.divider_index, start_screen_x,
                                 pane_ids, init_widths, cfg_min_w)) {
            release_sp_seh(pinned_sp);
            return false;
        }

        drag_dock_sp_  = pinned_sp;
        drag_host_     = geom.host_hwnd;
        drag_geom_     = geom;
        drag_captured_ = true;
        divider_dragging_.store(true, std::memory_order_release);
        drag_host_hwnd_.store(geom.host_hwnd, std::memory_order_release);

        hover_hit_             = hit;
        hover_host_            = geom.host_hwnd;
        hover_strip_client_rc_ = compute_divider_client_strip(geom, hit.seam_x);
        hover_host_hwnd_.store(geom.host_hwnd, std::memory_order_release);
        hover_seam_client_x_.store(
            (hover_strip_client_rc_.left + hover_strip_client_rc_.right) / 2,
            std::memory_order_relaxed);
        hover_client_top_.store(hover_strip_client_rc_.top, std::memory_order_relaxed);
        hover_client_bottom_.store(hover_strip_client_rc_.bottom, std::memory_order_relaxed);
        hover_active_.store(true, std::memory_order_release);

        SetCapture(geom.host_hwnd);
        if (HCURSOR cur = get_sizewe_cursor()) {
            apply_hover_cursor(geom.host_hwnd, cur);
            if (GetCursor() != cur) SetCursor(cur);
        }
        invalidate_divider_strip(geom.host_hwnd, hover_strip_client_rc_);
        st_divider_drags_started_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void update_divider_drag_ui_thread(int32_t cur_screen_x) noexcept {
        if (!drag_session_.active() || !drag_dock_sp_.px) return;
        std::vector<int32_t> new_widths;
        int32_t actual_dx = 0;
        if (!drag_session_.update(cur_screen_x, new_widths, &actual_dx)) {
            return;
        }
        (void)actual_dx;

        RectI new_dock_screen{};
        RectI new_dock_client{};
        RectI new_pane_screens[kMaxSplitPanesPerRow]{};
        const uint32_t count = static_cast<uint32_t>(std::min<size_t>(new_widths.size(), kMaxSplitPanesPerRow));

        if (!apply_split_widths_live_seh(
                drag_dock_sp_.px,
                drag_host_,
                drag_session_.pane_ids().data(),
                new_widths.data(),
                count,
                drag_session_.effective_min_width(),
                false /* final_commit */,
                &new_dock_screen,
                &new_dock_client,
                new_pane_screens)) {
            return;
        }

        const RectI prev_strip = hover_strip_client_rc_;
        if (!new_dock_screen.empty()) drag_geom_.dock_screen_rc = new_dock_screen;
        if (!new_dock_client.empty()) drag_geom_.dock_client_rc = new_dock_client;
        drag_geom_.pane_count = count;
        for (uint32_t k = 0; k < count; ++k) {
            if (!new_pane_screens[k].empty()) {
                drag_geom_.pane_screen_rcs[k] = new_pane_screens[k];
            }
        }

        const size_t di = drag_session_.divider_index();
        if (di + 1u < static_cast<size_t>(count)) {
            const int32_t new_seam_x = (drag_geom_.pane_screen_rcs[di].right +
                                        drag_geom_.pane_screen_rcs[di + 1u].left) / 2;
            hover_hit_.seam_x      = new_seam_x;
            hover_strip_client_rc_ = compute_divider_client_strip(drag_geom_, new_seam_x);
            hover_seam_client_x_.store(
                (hover_strip_client_rc_.left + hover_strip_client_rc_.right) / 2,
                std::memory_order_relaxed);
            hover_client_top_.store(hover_strip_client_rc_.top, std::memory_order_relaxed);
            hover_client_bottom_.store(hover_strip_client_rc_.bottom, std::memory_order_relaxed);
            invalidate_divider_strip(drag_host_, prev_strip);
            invalidate_divider_strip(drag_host_, hover_strip_client_rc_);
        }

        // Keep cached_splits_ live during drag so desired_cursor_for_hwnd tracks seam X smoothly.
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            for (auto& g : cached_splits_) {
                if (g.split_dock_id == drag_geom_.split_dock_id) {
                    g = drag_geom_;
                    break;
                }
            }
        }
    }

    void finish_divider_drag_ui_thread(bool cancel_revert) noexcept {
        const uint64_t              sid       = drag_session_.split_dock_id();
        const bool                  moved     = drag_session_.moved();
        const int32_t               eff_min   = drag_session_.effective_min_width();
        const std::vector<uint64_t> pane_ids  = drag_session_.pane_ids();
        const std::vector<int32_t>  final_w   = cancel_revert
            ? drag_session_.initial_widths()
            : drag_session_.current_widths();
        HWND host = drag_host_;

        if (drag_dock_sp_.px && base_ && pane_ids.size() >= 2u && pane_ids.size() == final_w.size()) {
            const uint32_t count = static_cast<uint32_t>(std::min<size_t>(pane_ids.size(), kMaxSplitPanesPerRow));
            apply_split_widths_live_seh(
                drag_dock_sp_.px,
                host,
                pane_ids.data(),
                final_w.data(),
                count,
                eff_min,
                true /* final_commit: refresh CSP hit-insets */,
                nullptr,
                nullptr,
                nullptr);
        }

        if (drag_captured_ && host && GetCapture() == host) {
            ReleaseCapture();
        }
        if (drag_dock_sp_.px || drag_dock_sp_.ctrl) {
            if (base_) release_sp_seh(drag_dock_sp_);
            else drag_dock_sp_ = {};
        }

        drag_session_.reset();
        drag_host_     = nullptr;
        drag_captured_ = false;
        drag_geom_     = {};
        divider_dragging_.store(false, std::memory_order_release);
        drag_host_hwnd_.store(nullptr, std::memory_order_release);

        clear_divider_hover_ui_thread();

        if (cancel_revert) {
            st_divider_drags_canceled_.fetch_add(1, std::memory_order_relaxed);
        } else {
            st_divider_drags_completed_.fetch_add(1, std::memory_order_relaxed);
            if (moved && sid != 0 && pane_ids.size() >= 2u && pane_ids.size() == final_w.size()) {
                bool updated = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!registry_.is_tracked(sid)) {
                        const int32_t mw = static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
                        registry_.create_split(sid, last_parent_dock_id_, pane_ids[0], pane_ids[1], mw);
                        for (size_t pi = 2; pi < pane_ids.size(); ++pi) {
                            registry_.insert_pane_into_split(sid, pane_ids[pi - 1], pane_ids[pi], SplitSide::Right, mw);
                        }
                    }
                    updated = registry_.update_pane_ratios(sid, pane_ids, final_w);
                }
                if (updated) {
                    persist_splits_locked_best_effort();
                }
            }
        }

        geom_dirty_.store(true, std::memory_order_release);
        refresh_live_split_geometries_ui_thread(true);
    }

    bool is_tracked_or_structural_split_dock(void* dock) const noexcept {
        if (!dock) return false;
        const uint64_t dock_id = reinterpret_cast<uint64_t>(dock);
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (registry_.is_tracked(dock_id)) return true;
        }
        return seh::is_nested_split_dock_seh(dock, vtable_pwdock_, vtable_dock_container_);
    }

    bool get_shared_self_seh(void* view, BoostSp& out_sp) const noexcept {
        out_sp = {};
        if (!seh::is_plausible_ptr(view)) return false;
        __try {
            using FnGetShared = BoostSp*(__fastcall*)(void*, BoostSp*);
            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(view, &out_sp);
            return out_sp.px != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = {};
            return false;
        }
    }

    bool remove_view_from_parent_seh(void* view) const noexcept {
        if (!seh::is_plausible_ptr(view)) return false;
        __try {
            using FnRemoveParent = void(__fastcall*)(void*);
            fn_at<FnRemoveParent>(rva::kHelperViewRemoveParent)(view);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void queue_deferred_reconcile(void* dock_this, void* removed_px) noexcept {
        auto& st = deferred_state();
        for (auto& it : st.queue) {
            if (it.dock_sp.px == dock_this) {
                if (removed_px) it.removed_px = removed_px;
                return;
            }
        }
        if (st.queue.size() >= 64) return;
        BoostSp dock_sp{};
        if (!get_shared_self_seh(dock_this, dock_sp)) {
            return;
        }
        st.queue.push_back(PendingDockReconcile{ dock_sp, removed_px });
        st_deferred_reconciles_.fetch_add(1, std::memory_order_relaxed);
    }

    void drain_deferred_reconciles() noexcept {
        auto& st = deferred_state();
        for (int pass = 0; pass < 16 && !st.queue.empty(); ++pass) {
            std::vector<PendingDockReconcile> batch;
            batch.swap(st.queue);
            for (auto& item : batch) {
                if (item.dock_sp.px) {
                    reconcile_split_after_removal(item.dock_sp.px, item.removed_px);
                }
                release_sp_seh(item.dock_sp);
            }
        }
        if (!st.queue.empty()) {
            for (auto& item : st.queue) {
                release_sp_seh(item.dock_sp);
            }
            st.queue.clear();
        }
    }

    void reconcile_split_after_removal(void* dock_this, void* removed_px) noexcept {
        if (!dock_this) return;
        const uint64_t dock_id = reinterpret_cast<uint64_t>(dock_this);
        if (drag_session_.active() && drag_session_.split_dock_id() == dock_id) {
            abort_active_drag_and_hover(false);
        }
        geom_dirty_.store(true, std::memory_order_release);
        bool tracked = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            tracked = registry_.is_tracked(dock_id);
        }
        const bool structural = tracked
            ? true
            : seh::is_nested_split_dock_seh(dock_this, vtable_pwdock_, vtable_dock_container_);
        if (!tracked && !structural) return;

        DockOrient orient = DockOrient::Horizontal;
        uint32_t   flags  = 0;
        uint32_t   slots  = 0;
        if (!seh::read_pwdock_info_seh(dock_this, vtable_pwdock_, orient, flags, slots)) {
            std::lock_guard<std::mutex> lk(mu_);
            registry_.erase_group(dock_id);
            return;
        }

        // Defense-in-depth: never collapse a vertical dock or a main shell dock.
        if (orient != DockOrient::Horizontal || (flags & dock_flags::kMainShellMask) != 0u) {
            std::lock_guard<std::mutex> lk(mu_);
            registry_.erase_group(dock_id);
            return;
        }

        if (slots == 0) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                registry_.erase_group(dock_id);
            }
            st_splits_emptied_.fetch_add(1, std::memory_order_relaxed);
            persist_splits_locked_best_effort();
            return;
        }

        if (slots == 1) {
            // Unregister BEFORE promoting so the inner OnChildRemoved sees 0 slots cleanly.
            {
                std::lock_guard<std::mutex> lk(mu_);
                registry_.erase_group(dock_id);
            }
            bool collapsed = false;
            {
                ScopedDeferredReconcile   defer_guard(this);
                ScopedCollapsingDockGuard col_guard(deferred_state(), dock_this);
                collapsed = collapse_single_pane_split_seh(dock_this);
            }
            if (collapsed) {
                st_splits_collapsed_.fetch_add(1, std::memory_order_relaxed);
            } else {
                st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            }
            persist_splits_locked_best_effort();
            return;
        }

        // >= 2 panes still remain: keep tracking, remove the departed pane from registry.
        if (tracked && removed_px) {
            std::lock_guard<std::mutex> lk(mu_);
            registry_.remove_pane(dock_id, reinterpret_cast<uint64_t>(removed_px));
        }
        persist_splits_locked_best_effort();
    }

    void clear_pending() noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        pending_ = {};
    }

    template <typename Fn>
    Fn fn_at(uint64_t fn_rva) const noexcept {
        return reinterpret_cast<Fn>(base_ + fn_rva);
    }

    void release_sp_seh(BoostSp& sp) const noexcept {
        if (!sp.ctrl && !sp.px) return;
        __try {
            using FnDtor = void(__fastcall*)(BoostSp*);
            fn_at<FnDtor>(rva::kHelperSharedPtrDtor)(&sp);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // Swallow fault on teardown
        }
        sp = {};
    }

    bool is_drop_view_event_seh(void* drop_evt) noexcept {
        __try {
            using FnGetEvtId = int32_t(__fastcall*)(void*);
            using FnSymGet   = int32_t(__fastcall*)(void*);
            int32_t expected = drop_view_evt_id_;
            if (expected == 0) {
                expected = fn_at<FnSymGet>(rva::kHelperSymIdGet)(
                    reinterpret_cast<void*>(base_ + rva::kGlobalDropViewSymAnchor));
                drop_view_evt_id_ = expected;
            }
            if (expected == 0) return false;
            return fn_at<FnGetEvtId>(rva::kHelperEventGetId)(drop_evt) == expected;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    bool read_drop_result_header_seh(
        const void* drop_result_raw,
        const BoostSp* dragged_view_byval,
        void*& out_target_px,
        int32_t& out_marker,
        int32_t& out_kind,
        void*& out_dragged_px
    ) const noexcept {
        __try {
            const auto* r = reinterpret_cast<const SDockDropViewResult*>(drop_result_raw);
            out_target_px  = r->target_container.px;
            out_marker     = r->marker_type;
            out_kind       = r->drop_action_kind;
            out_dragged_px = dragged_view_byval->px;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void init_and_read_dpi_seh(void* view, SDpiInfo& out_dpi) const noexcept {
        __try {
            using FnPairCtor = void(__fastcall*)(void*);
            using FnGetDpi   = void(__fastcall*)(void*, void*);
            auto pair_ctor = fn_at<FnPairCtor>(rva::kHelperDpiPairCtor);
            pair_ctor(&out_dpi.raw[0]);
            pair_ctor(&out_dpi.raw[2]);
            fn_at<FnGetDpi>(rva::kHelperViewGetDpiInfo)(view, &out_dpi);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_dpi = {};
        }
    }

    bool eval_and_pack_drop_view_seh(
        void* booth_this,
        void* drop_evt,
        const DropZoneConfig& dz_cfg,
        uint32_t existing_in_row,
        HitTestEvalOut& out_eval
    ) noexcept {
        SDropViewQuery query{};
        bool unpacked = false;

        __try {
            using FnUnpack      = int32_t(__fastcall*)(SDropViewQuery*, void*);
            using FnGetRect     = void(__fastcall*)(void*, RectI*);
            using FnHalfThick   = uint64_t(__fastcall*)(void*);
            using FnGetShared   = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnPackResult  = void(__fastcall*)(void*, const SDockDropViewResult*);
            using FnToScreen    = void(__fastcall*)(void*, RectI*, const RectI*);

            if (!fn_at<FnUnpack>(rva::kHelperDockUnpackQuery)(&query, drop_evt)) {
                return false;
            }
            unpacked = true;
            out_eval.dragged_view_px = query.dragged_view.px;

            if (query.drag_kind_flag != 0 || !query.dragged_view.px) {
                release_sp_seh(query.dragged_view);
                return false;
            }

            // Exclude self-drop (whole booth onto itself or sole tab onto its own booth).
            if (query.dragged_view.px == booth_this) {
                release_sp_seh(query.dragged_view);
                return false;
            }
            uint32_t tab_count = 0;
            void* first_tab_view = nullptr;
            if (seh::read_booth_tabs_summary_seh(booth_this, vtable_pwbooth_, tab_count, first_tab_view)) {
                if (tab_count <= 1u && first_tab_view == query.dragged_view.px) {
                    release_sp_seh(query.dragged_view);
                    return false;
                }
            }

            RectI booth_local{};
            RectI tab_bar_local{};
            fn_at<FnGetRect>(rva::kHelperViewGetLocalRect)(booth_this, &booth_local);
            fn_at<FnGetRect>(rva::kHelperBoothGetTabBarRc)(booth_this, &tab_bar_local);

            SDpiInfo dpi{};
            init_and_read_dpi_seh(booth_this, dpi);
            const uint64_t packed_half = fn_at<FnHalfThick>(rva::kHelperMarkerHalfThick)(&dpi);
            const int32_t half_w = std::clamp<int32_t>(static_cast<int32_t>(packed_half & 0xFFFFFFFFULL), 4, 48);
            const float dpi_scale = std::clamp(static_cast<float>(half_w) / 8.0f, 1.0f, 4.0f);

            out_eval.hit = hit_test_panel_drop_zone(
                booth_local, tab_bar_local,
                query.pt_x, query.pt_y,
                dz_cfg, dpi_scale,
                existing_in_row,
                true /* allow_container_expand */,
                half_w);

            if (out_eval.hit.zone != DropZoneKind::LeftSplit &&
                out_eval.hit.zone != DropZoneKind::RightSplit) {
                release_sp_seh(query.dragged_view);
                return false;
            }

            // Convert full booth rect to screen coordinates using PWView::ConvertRectToScreen (+0xC8).
            void** vtbl = *reinterpret_cast<void***>(booth_this);
            auto fn_to_screen = reinterpret_cast<FnToScreen>(
                vtbl[off::kViewVslotRectToScreen / sizeof(void*)]);
            RectI booth_screen{};
            fn_to_screen(booth_this, &booth_screen, &booth_local);

            SDockDropViewResult res{};
            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(booth_this, &res.target_container);
            res.marker_type      = static_cast<int32_t>(out_eval.hit.marker_type);
            res.marker_rect      = compute_native_marker_rect(booth_screen, out_eval.hit.marker_type, half_w);
            res.drop_action_kind = static_cast<int32_t>(DropActionKind::TabMerge);

            fn_at<FnPackResult>(rva::kHelperDockPackResult)(drop_evt, &res);

            release_sp_seh(res.target_container);
            release_sp_seh(query.dragged_view);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (unpacked) release_sp_seh(query.dragged_view);
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    // Best-effort SEH rescue: if a tab was detached & wrapped into dropped_booth_sp
    // but a subsequent step failed, append it back into dock_sp so the palette is
    // NEVER destroyed or orphaned.
    void rescue_booth_into_dock_seh(const BoostSp& dock_sp, const BoostSp& booth_sp) const noexcept {
        if (!dock_sp.px || !booth_sp.px) return;
        __try {
            BoostSp p_weak{};
            int32_t p_uses = 0;
            if (seh::read_pwview_parent_weak_seh(booth_sp.px, p_weak) &&
                seh::read_sp_uses_seh(p_weak.ctrl, p_uses) && p_uses > 0) {
                return; // Already attached to a live parent
            }
            using FnDockAppend   = void(__fastcall*)(BoostSp*, BoostSp*);
            using FnDockVoid     = void(__fastcall*)(void*);
            using FnDockUpdateMM = void(__fastcall*)(void*, int32_t);
            BoostSp a{}, b{};
            if (seh::add_ref_strong_seh(dock_sp, a) && seh::add_ref_strong_seh(booth_sp, b)) {
                fn_at<FnDockAppend>(rva::kHelperDockAppend)(&a, &b);
                fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons)(dock_sp.px);
                fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(dock_sp.px, 0);
                fn_at<FnDockVoid>(rva::kHelperDockLayout)(dock_sp.px);
            } else {
                release_sp_seh(a);
                release_sp_seh(b);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // Best effort only
        }
    }

    bool execute_vertical_split_seh(
        void* source_booth,
        BoostSp* dragged_view_byval,
        void* target_booth,
        SplitSide side,
        int32_t min_pane_w,
        SplitExecOutcome& out
    ) noexcept {
        BoostSp source_sp{};
        BoostSp target_sp{};
        BoostSp parent_dock_sp{};
        BoostSp grand_dock_sp{};
        BoostSp dropped_booth_sp{};
        BoostSp split_dock_sp{};
        bool    detached_new_booth = false;

        __try {
            using FnGetShared      = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnPreDetach      = void(__fastcall*)(BoostSp*);
            using FnFindTab        = int32_t(__fastcall*)(void*, int32_t*, BoostSp*);
            using FnDetachTab      = void(__fastcall*)(void*, void*, const void*);
            using FnWrapInBooth    = BoostSp*(__fastcall*)(BoostSp*, void*, int32_t, int32_t);
            using FnDetachedDtor   = void(__fastcall*)(void*);
            using FnSetDpi         = void(__fastcall*)(void*, const void*);
            using FnSetAutoResize  = void(__fastcall*)(void*, int32_t);
            using FnDockCreate     = BoostSp*(__fastcall*)(BoostSp*);
            using FnDockSetOrient  = void(__fastcall*)(void*, int32_t);
            using FnDockSetFlags   = void(__fastcall*)(void*, uint32_t);
            using FnDockSet28C     = void(__fastcall*)(void*, int32_t);
            using FnDockInsert     = void(__fastcall*)(BoostSp*, BoostSp*, BoostSp*);
            using FnDockAppend     = void(__fastcall*)(BoostSp*, BoostSp*);
            using FnDockVoid       = void(__fastcall*)(void*);
            using FnDockUpdateMM   = void(__fastcall*)(void*, int32_t);
            using FnGetRectParent  = void(__fastcall*)(void*, RectI*);
            using FnSetRect        = void(__fastcall*)(void*, const RectI*);
            using FnSetBool        = void(__fastcall*)(void*, int32_t);

            if (!seh::validate_pwbooth_seh(target_booth, vtable_pwbooth_) ||
                !seh::validate_pwbooth_seh(source_booth, vtable_pwbooth_)) {
                return false;
            }

            // Pin source_booth before any mutation (matches stock ExecuteDrop @ 0x1CA23CC)
            // so reading DPI or finishing single-tab detach cannot UAF if source_booth empties.
            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(source_booth, &source_sp);
            if (!source_sp.px) {
                return false;
            }

            BoostSp parent_weak{};
            if (!seh::read_pwview_parent_weak_seh(target_booth, parent_weak) ||
                !seh::lock_weak_ptr_seh(parent_weak, parent_dock_sp)) {
                release_sp_seh(source_sp);
                return false;
            }

            DockOrient parent_orient = DockOrient::Vertical;
            uint32_t   parent_flags  = 0;
            uint32_t   parent_slots  = 0;
            if (!seh::read_pwdock_info_seh(parent_dock_sp.px, vtable_pwdock_,
                                           parent_orient, parent_flags, parent_slots)) {
                release_sp_seh(parent_dock_sp);
                release_sp_seh(source_sp);
                return false;
            }

            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(target_booth, &target_sp);
            if (!target_sp.px) {
                release_sp_seh(parent_dock_sp);
                release_sp_seh(source_sp);
                return false;
            }

            // Read source DPI & target row rect BEFORE detaching any tab.
            SDpiInfo src_dpi{};
            init_and_read_dpi_seh(source_booth, src_dpi);

            RectI row_rc{};
            fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(target_booth, &row_rc);
            if (row_rc.empty()) {
                seh::read_pwview_rect_seh(parent_dock_sp.px, row_rc);
            }

            // Pre-validate single-tab index AND pre-allocate split_dock (Case B) BEFORE
            // calling DetachTab/WrapInBooth, so any failure falls back to stock drop cleanly
            // with zero risk of orphaning the dragged palette!
            const bool is_whole_booth = (dragged_view_byval->px == source_booth);
            uintptr_t  tab_ptr        = 0;
            if (!is_whole_booth) {
                BoostSp find_arg{};
                if (!seh::add_ref_strong_seh(*dragged_view_byval, find_arg)) {
                    release_sp_seh(target_sp);
                    release_sp_seh(parent_dock_sp);
                    release_sp_seh(source_sp);
                    return false;
                }
                int32_t tab_idx = -1;
                const int32_t found = fn_at<FnFindTab>(rva::kHelperBoothFindTabIndex)(
                    source_booth, &tab_idx, &find_arg);
                if (!found || tab_idx < 0) {
                    release_sp_seh(target_sp);
                    release_sp_seh(parent_dock_sp);
                    release_sp_seh(source_sp);
                    return false;
                }

                const auto* sb = reinterpret_cast<const uint8_t*>(source_booth);
                const uintptr_t tabs_beg = *reinterpret_cast<const uintptr_t*>(sb + off::kBoothTabsBegin);
                const uintptr_t tabs_end = *reinterpret_cast<const uintptr_t*>(sb + off::kBoothTabsEnd);
                tab_ptr = tabs_beg + static_cast<size_t>(tab_idx) * off::kBoothTabEntrySize;
                if (tab_ptr + off::kBoothTabEntrySize > tabs_end) {
                    release_sp_seh(target_sp);
                    release_sp_seh(parent_dock_sp);
                    release_sp_seh(source_sp);
                    return false;
                }
            } else if (source_booth == target_booth) {
                release_sp_seh(target_sp);
                release_sp_seh(parent_dock_sp);
                release_sp_seh(source_sp);
                return false;
            }

            if (parent_orient != DockOrient::Horizontal) {
                // Case B pre-allocation: create & configure native horizontal PWDock BEFORE
                // touching source_booth or detaching any tab!
                fn_at<FnDockCreate>(rva::kHelperDockCreate)(&split_dock_sp);
                if (!split_dock_sp.px) {
                    release_sp_seh(target_sp);
                    release_sp_seh(parent_dock_sp);
                    release_sp_seh(source_sp);
                    return false;
                }

                void** svtbl = *reinterpret_cast<void***>(split_dock_sp.px);
                auto fn_set_rect    = reinterpret_cast<FnSetRect>(svtbl[off::kViewVslotSetRect / sizeof(void*)]);
                auto fn_set_visible = reinterpret_cast<FnSetBool>(svtbl[off::kViewVslotSetVisible / sizeof(void*)]);
                auto fn_set_enabled = reinterpret_cast<FnSetBool>(svtbl[off::kViewVslotSetEnabled / sizeof(void*)]);

                fn_at<FnDockSetOrient>(rva::kHelperDockSetOrientation)(
                    split_dock_sp.px, static_cast<int32_t>(DockOrient::Horizontal));
                fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags)(
                    split_dock_sp.px, dock_flags::kNestedHorizontalSplit);
                fn_at<FnDockSet28C>(rva::kHelperDockSet28C)(split_dock_sp.px, 1);
                fn_at<FnSetAutoResize>(rva::kHelperViewSetAutoResize)(split_dock_sp.px, 0x0F);

                SDpiInfo parent_dpi{};
                init_and_read_dpi_seh(parent_dock_sp.px, parent_dpi);
                fn_at<FnSetDpi>(rva::kHelperViewSetDpiInfo)(split_dock_sp.px, &parent_dpi);

                fn_set_enabled(split_dock_sp.px, 1);
                fn_set_visible(split_dock_sp.px, 1);
                if (!row_rc.empty()) {
                    fn_set_rect(split_dock_sp.px, &row_rc);
                }
            }

            // 1. Obtain dropped_booth_sp (whole-booth drag OR single-tab detach+wrap).
            if (is_whole_booth) {
                if (!seh::add_ref_strong_seh(*dragged_view_byval, dropped_booth_sp)) {
                    release_sp_seh(split_dock_sp);
                    release_sp_seh(target_sp);
                    release_sp_seh(parent_dock_sp);
                    release_sp_seh(source_sp);
                    return false;
                }
            } else {
                // Match stock PWBooth::ExecuteDrop @ 0x1CA2408: dispatch pre-detach notify.
                BoostSp notify_arg{};
                if (seh::add_ref_strong_seh(*dragged_view_byval, notify_arg)) {
                    fn_at<FnPreDetach>(rva::kHelperBoothPreDetach)(&notify_arg);
                }

                // Re-verify tab_ptr bounds after pre-detach notification.
                const auto* sb = reinterpret_cast<const uint8_t*>(source_booth);
                const uintptr_t tabs_beg = *reinterpret_cast<const uintptr_t*>(sb + off::kBoothTabsBegin);
                const uintptr_t tabs_end = *reinterpret_cast<const uintptr_t*>(sb + off::kBoothTabsEnd);
                if (tab_ptr < tabs_beg || tab_ptr + off::kBoothTabEntrySize > tabs_end) {
                    release_sp_seh(split_dock_sp);
                    release_sp_seh(target_sp);
                    release_sp_seh(parent_dock_sp);
                    release_sp_seh(source_sp);
                    return false;
                }

                SDetachedTabBuf detached{};
                fn_at<FnDetachTab>(rva::kHelperBoothDetachTab)(
                    source_booth, &detached, reinterpret_cast<const void*>(tab_ptr));
                out.consumed_dragged_sp = true;
                detached_new_booth      = true;

                fn_at<FnWrapInBooth>(rva::kHelperBoothWrapInBooth)(
                    &dropped_booth_sp, &detached, 0, 0);

                if (dropped_booth_sp.px) {
                    fn_at<FnSetDpi>(rva::kHelperViewSetDpiInfo)(dropped_booth_sp.px, &src_dpi);
                }
                fn_at<FnDetachedDtor>(rva::kHelperDetachedTabDtor)(&detached);
            }

            if (!dropped_booth_sp.px || dropped_booth_sp.px == target_booth) {
                if (detached_new_booth && dropped_booth_sp.px) {
                    rescue_booth_into_dock_seh(parent_dock_sp, dropped_booth_sp);
                }
                release_sp_seh(split_dock_sp);
                release_sp_seh(dropped_booth_sp);
                release_sp_seh(target_sp);
                release_sp_seh(parent_dock_sp);
                release_sp_seh(source_sp);
                if (out.consumed_dragged_sp) {
                    release_sp_seh(*dragged_view_byval);
                }
                return false;
            }

            // Past this point we own and will release dragged_view_byval.
            out.consumed_dragged_sp = true;
            out.target_booth_id     = reinterpret_cast<uint64_t>(target_booth);
            out.dropped_booth_id    = reinterpret_cast<uint64_t>(dropped_booth_sp.px);

            // Ensure both booths are enabled and visible before insertion.
            {
                void** dvt = *reinterpret_cast<void***>(dropped_booth_sp.px);
                void** tvt = *reinterpret_cast<void***>(target_sp.px);
                reinterpret_cast<FnSetBool>(dvt[off::kViewVslotSetEnabled / sizeof(void*)])(dropped_booth_sp.px, 1);
                reinterpret_cast<FnSetBool>(dvt[off::kViewVslotSetVisible / sizeof(void*)])(dropped_booth_sp.px, 1);
                reinterpret_cast<FnSetBool>(tvt[off::kViewVslotSetVisible / sizeof(void*)])(target_sp.px, 1);
            }

            auto fn_insert  = fn_at<FnDockInsert>(rva::kHelperDockInsertBefore);
            auto fn_append  = fn_at<FnDockAppend>(rva::kHelperDockAppend);
            auto fn_icons   = fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons);
            auto fn_minmax  = fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax);
            auto fn_layout  = fn_at<FnDockVoid>(rva::kHelperDockLayout);
            auto fn_sync    = fn_at<FnDockVoid>(rva::kHelperDockSyncSizes);

            if (parent_orient == DockOrient::Horizontal) {
                // Case A: Insert directly into an existing side-by-side horizontal PWDock.
                out.created_new_split = false;
                out.split_dock_id     = reinterpret_cast<uint64_t>(parent_dock_sp.px);
                BoostSp grand_weak{};
                if (seh::read_pwview_parent_weak_seh(parent_dock_sp.px, grand_weak)) {
                    out.parent_dock_id = reinterpret_cast<uint64_t>(grand_weak.px);
                    seh::lock_weak_ptr_seh(grand_weak, grand_dock_sp);
                }

                // Re-read current slot count AFTER single-tab detach (same-row reorder may
                // have emptied source_booth and shrunk parent_dock_sp's slot array by 1!).
                DockOrient cur_o = DockOrient::Horizontal;
                uint32_t   cur_f = 0;
                uint32_t   cur_slots = parent_slots;
                seh::read_pwdock_info_seh(parent_dock_sp.px, vtable_pwdock_, cur_o, cur_f, cur_slots);

                if (side == SplitSide::Left) {
                    BoostSp a{}, b{}, c{};
                    seh::add_ref_strong_seh(parent_dock_sp, a);
                    seh::add_ref_strong_seh(target_sp, b);
                    seh::add_ref_strong_seh(dropped_booth_sp, c);
                    fn_insert(&a, &b, &c);
                } else {
                    // Find slot immediately after target_booth; skip self; insert before it or append.
                    BoostSp next_borrow{};
                    bool has_next = false;
                    for (uint32_t i = 0; i < cur_slots; ++i) {
                        BoostSp cur{};
                        if (seh::read_pwdock_slot_sp_seh(parent_dock_sp.px, vtable_pwdock_, i, cur) &&
                            cur.px == target_booth) {
                            for (uint32_t j = i + 1u; j < cur_slots; ++j) {
                                BoostSp cand{};
                                if (seh::read_pwdock_slot_sp_seh(parent_dock_sp.px, vtable_pwdock_, j, cand) &&
                                    cand.px != dropped_booth_sp.px) {
                                    next_borrow = cand;
                                    has_next    = true;
                                    break;
                                }
                            }
                            break;
                        }
                    }
                    if (has_next) {
                        BoostSp a{}, b{}, c{};
                        seh::add_ref_strong_seh(parent_dock_sp, a);
                        seh::add_ref_strong_seh(next_borrow, b);
                        seh::add_ref_strong_seh(dropped_booth_sp, c);
                        fn_insert(&a, &b, &c);
                    } else {
                        BoostSp a{}, c{};
                        seh::add_ref_strong_seh(parent_dock_sp, a);
                        seh::add_ref_strong_seh(dropped_booth_sp, c);
                        fn_append(&a, &c);
                    }
                }

                fn_sync(parent_dock_sp.px);
                {
                    RectI cur_row_rc{};
                    seh::read_pwview_rect_seh(parent_dock_sp.px, cur_row_rc);
                    const int32_t eff_min = compute_effective_drag_min_width(
                        !cur_row_rc.empty() ? cur_row_rc.width() : (min_pane_w * 2),
                        min_pane_w);
                    relax_split_dock_min_widths_seh(parent_dock_sp.px, eff_min);
                }
                fn_icons(parent_dock_sp.px);
                fn_minmax(parent_dock_sp.px, 0);
                fn_layout(parent_dock_sp.px);
                if (grand_dock_sp.px && seh::validate_pwdock_seh(grand_dock_sp.px, vtable_pwdock_)) {
                    fn_icons(grand_dock_sp.px);
                    fn_minmax(grand_dock_sp.px, 0);
                    fn_layout(grand_dock_sp.px);
                }
            } else {
                // Case B: Insert pre-allocated horizontal split_dock into vertical parent_dock
                // BEFORE reparenting target_booth so parent_dock NEVER drops to 0 slots.
                {
                    BoostSp a{}, b{}, c{};
                    seh::add_ref_strong_seh(parent_dock_sp, a);
                    seh::add_ref_strong_seh(target_sp, b);
                    seh::add_ref_strong_seh(split_dock_sp, c);
                    fn_insert(&a, &b, &c);
                }

                // Append the two booths in Left-to-Right order into split_dock.
                const BoostSp& first_sp  = (side == SplitSide::Left) ? dropped_booth_sp : target_sp;
                const BoostSp& second_sp = (side == SplitSide::Left) ? target_sp        : dropped_booth_sp;

                // Seed equal 50/50 strictly-positive widths before sync.
                const int32_t row_w  = row_rc.empty() ? (min_pane_w * 2 + 4) : std::max<int32_t>(68, row_rc.width());
                const int32_t row_h  = row_rc.empty() ? 240                  : std::max<int32_t>(64, row_rc.height());
                const int32_t half_w = std::max<int32_t>(min_pane_w, std::max<int32_t>(32, (row_w - 4) / 2));
                const RectI   pane_rc{ 0, 0, half_w, row_h };
                {
                    void** fvt = *reinterpret_cast<void***>(first_sp.px);
                    void** svt = *reinterpret_cast<void***>(second_sp.px);
                    reinterpret_cast<FnSetRect>(fvt[off::kViewVslotSetRect / sizeof(void*)])(first_sp.px, &pane_rc);
                    reinterpret_cast<FnSetRect>(svt[off::kViewVslotSetRect / sizeof(void*)])(second_sp.px, &pane_rc);
                }

                {
                    BoostSp a{}, b{};
                    seh::add_ref_strong_seh(split_dock_sp, a);
                    seh::add_ref_strong_seh(first_sp, b);
                    fn_append(&a, &b);
                }
                {
                    BoostSp a{}, b{};
                    seh::add_ref_strong_seh(split_dock_sp, a);
                    seh::add_ref_strong_seh(second_sp, b);
                    fn_append(&a, &b);
                }

                fn_sync(split_dock_sp.px);
                {
                    const int32_t eff_min = compute_effective_drag_min_width(row_w, min_pane_w);
                    relax_split_dock_min_widths_seh(split_dock_sp.px, eff_min);
                }
                fn_icons(split_dock_sp.px);
                fn_minmax(split_dock_sp.px, 0);
                fn_layout(split_dock_sp.px);

                fn_icons(parent_dock_sp.px);
                fn_minmax(parent_dock_sp.px, 0);
                fn_layout(parent_dock_sp.px);

                out.created_new_split = true;
                out.split_dock_id     = reinterpret_cast<uint64_t>(split_dock_sp.px);
                out.parent_dock_id    = reinterpret_cast<uint64_t>(parent_dock_sp.px);
            }

            release_sp_seh(split_dock_sp);
            release_sp_seh(dropped_booth_sp);
            release_sp_seh(grand_dock_sp);
            release_sp_seh(target_sp);
            release_sp_seh(parent_dock_sp);
            release_sp_seh(source_sp);
            release_sp_seh(*dragged_view_byval);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (detached_new_booth && dropped_booth_sp.px) {
                const BoostSp& rescue_dock = grand_dock_sp.px ? grand_dock_sp : parent_dock_sp;
                rescue_booth_into_dock_seh(rescue_dock, dropped_booth_sp);
            }
            release_sp_seh(split_dock_sp);
            release_sp_seh(dropped_booth_sp);
            release_sp_seh(grand_dock_sp);
            release_sp_seh(target_sp);
            release_sp_seh(parent_dock_sp);
            release_sp_seh(source_sp);
            if (out.consumed_dragged_sp) {
                release_sp_seh(*dragged_view_byval);
            }
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    bool collapse_single_pane_split_seh(void* split_dock) noexcept {
        BoostSp  dock_self_sp{};
        BoostSp  parent_dock_sp{};
        BoostSp  rem_child_sp{};
        uint32_t orig_flags     = 0;
        bool     keep_alive_set = false;

        __try {
            using FnGetShared     = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnDockSetFlags  = void(__fastcall*)(void*, uint32_t);
            using FnDockInsert    = void(__fastcall*)(BoostSp*, BoostSp*, BoostSp*);
            using FnDockVoid      = void(__fastcall*)(void*);
            using FnDockUpdateMM  = void(__fastcall*)(void*, int32_t);
            using FnRemoveParent  = void(__fastcall*)(void*);
            using FnGetRectParent = void(__fastcall*)(void*, RectI*);
            using FnSetRect       = void(__fastcall*)(void*, const RectI*);

            DockOrient so = DockOrient::Vertical;
            uint32_t   ss = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, so, orig_flags, ss) ||
                so != DockOrient::Horizontal || ss != 1u ||
                (orig_flags & dock_flags::kMainShellMask) != 0u) {
                return false;
            }

            BoostSp rem_borrow{};
            if (!seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, 0, rem_borrow) ||
                !seh::add_ref_strong_seh(rem_borrow, rem_child_sp)) {
                return false;
            }

            BoostSp parent_weak{};
            if (!seh::read_pwview_parent_weak_seh(split_dock, parent_weak) ||
                !seh::lock_weak_ptr_seh(parent_weak, parent_dock_sp)) {
                release_sp_seh(rem_child_sp);
                return false;
            }

            DockOrient po = DockOrient::Horizontal;
            uint32_t   pf = 0, ps = 0;
            if (!seh::read_pwdock_info_seh(parent_dock_sp.px, vtable_pwdock_, po, pf, ps) ||
                po != DockOrient::Vertical) {
                release_sp_seh(parent_dock_sp);
                release_sp_seh(rem_child_sp);
                return false;
            }

            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(split_dock, &dock_self_sp);
            if (!dock_self_sp.px) {
                release_sp_seh(parent_dock_sp);
                release_sp_seh(rem_child_sp);
                return false;
            }

            RectI full_rc{};
            fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(split_dock, &full_rc);
            if (full_rc.empty()) {
                RectI prc{};
                if (seh::read_pwview_rect_seh(parent_dock_sp.px, prc) && !prc.empty()) {
                    full_rc = { 0, 0, std::max<int32_t>(120, prc.width()), std::max<int32_t>(120, prc.height() / 3) };
                }
            }
            if (!full_rc.empty()) {
                void** rvt = *reinterpret_cast<void***>(rem_child_sp.px);
                reinterpret_cast<FnSetRect>(rvt[off::kViewVslotSetRect / sizeof(void*)])(rem_child_sp.px, &full_rc);
            }

            // CRITICAL (verified against PWDock::InsertAt @ 0x1C729C0 & OnChildRemoved @ 0x1C7A4AA):
            // Temporarily set kKeepAliveWhenEmpty (0x0800) on split_dock BEFORE calling
            // PWDock::InsertBefore(parent_dock, split_dock, rem_child). Otherwise, reparenting
            // rem_child drops split_dock to 0 slots mid-InsertAt -> split_dock removes itself
            // from parent_dock -> if split_dock was parent_dock's sole slot, parent_dock hits
            // 0 slots and self-destructs right inside InsertAt, orphaning rem_child!
            auto fn_set_flags = fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags);
            fn_set_flags(split_dock, orig_flags | dock_flags::kKeepAliveWhenEmpty);
            keep_alive_set = true;

            {
                BoostSp a{}, b{}, c{};
                seh::add_ref_strong_seh(parent_dock_sp, a);
                seh::add_ref_strong_seh(dock_self_sp, b);
                seh::add_ref_strong_seh(rem_child_sp, c);
                fn_at<FnDockInsert>(rva::kHelperDockInsertBefore)(&a, &b, &c);
            }

            // Now rem_child is safely in parent_dock_sp's slot array; clear 0x0800 and
            // explicitly remove the empty split_dock wrapper from parent_dock_sp.
            fn_set_flags(split_dock, orig_flags & ~dock_flags::kKeepAliveWhenEmpty);
            keep_alive_set = false;
            fn_at<FnRemoveParent>(rva::kHelperViewRemoveParent)(split_dock);

            fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons)(parent_dock_sp.px);
            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(parent_dock_sp.px, 0);
            fn_at<FnDockVoid>(rva::kHelperDockLayout)(parent_dock_sp.px);

            release_sp_seh(dock_self_sp);
            release_sp_seh(parent_dock_sp);
            release_sp_seh(rem_child_sp);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (keep_alive_set && dock_self_sp.px) {
                __try {
                    using FnDockSetFlags = void(__fastcall*)(void*, uint32_t);
                    fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags)(dock_self_sp.px, orig_flags);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
            release_sp_seh(dock_self_sp);
            release_sp_seh(parent_dock_sp);
            release_sp_seh(rem_child_sp);
            return false;
        }
    }

    // ------------------------------------------------------------------------
    // Self-Healing Recovery Guard (UI thread only; strictly SEH-safe POD leaves)
    // ------------------------------------------------------------------------
    bool collect_palette_health_seh(
        void* watched_view_px,
        uint64_t preferred_col_id,
        SelfHealSnapshot& out_snap
    ) const noexcept {
        out_snap = {};
        if (!base_ || !vtable_pwdock_ || !vtable_dock_container_) return false;
        __try {
            const void* app_ctx = *reinterpret_cast<void* const*>(base_ + rva::kGlobalAppContextPtr);
            if (!seh::is_plausible_ptr(app_ctx)) return false;
            const void* ur_app = *reinterpret_cast<void* const*>(app_ctx);
            if (!seh::is_plausible_ptr(ur_app)) return false;

            const auto* dock_mgr = reinterpret_cast<const uint8_t*>(ur_app) + off::kUrAppDockMgr;
            const uint64_t count = *reinterpret_cast<const uint64_t*>(dock_mgr + off::kDockMgrCount);
            const uint64_t bidx  = *reinterpret_cast<const uint64_t*>(dock_mgr + off::kDockMgrPrimeIdx);
            const void* const* buckets = *reinterpret_cast<void* const* const*>(dock_mgr + off::kDockMgrBuckets);
            if (count == 0 || count > 512 || bidx >= 29 || !seh::is_plausible_ptr(buckets)) {
                return false;
            }
            const uint32_t bcount = *reinterpret_cast<const uint32_t*>(
                base_ + rva::kTableDockMgrPrimes + bidx * 8u);
            if (bcount == 0 || bcount > 4096) return false;

            uint32_t visited_total = 0;
            bool     found_preferred_col = false;

            for (uint32_t bi = 0; bi < bcount && visited_total < 512; ++bi) {
                const void* node = buckets[bi];
                uint32_t chain = 0;
                while (node && chain < 64 && visited_total < 512) {
                    if (!seh::is_plausible_ptr(node)) break;
                    ++chain;
                    ++visited_total;

                    const auto* nb = reinterpret_cast<const uint8_t*>(node);
                    const void* next_node = *reinterpret_cast<void* const*>(nb + off::kDockMgrNodeNext);
                    void* entry_ptr = const_cast<uint8_t*>(nb + off::kDockMgrNodeEntry);
                    const BoostSp view_sp = *reinterpret_cast<const BoostSp*>(entry_ptr);

                    int32_t view_uses = 0;
                    if (view_sp.px && seh::is_plausible_ptr(view_sp.px) &&
                        seh::read_sp_uses_seh(view_sp.ctrl, view_uses) && view_uses > 0) {
                        BoostSp p_weak{};
                        if (seh::read_pwview_parent_weak_raw_seh(view_sp.px, p_weak)) {
                            int32_t p_uses = 0;
                            const bool has_p_ctrl = (p_weak.ctrl != nullptr) &&
                                                    seh::read_sp_uses_seh(p_weak.ctrl, p_uses);
                            const bool is_watched = (watched_view_px != nullptr && view_sp.px == watched_view_px);
                            const PaletteHealthAction act = classify_palette_health(
                                p_weak.px != nullptr, has_p_ctrl, p_uses, is_watched);

                            if (act == PaletteHealthAction::RecoverOrphaned) {
                                if (out_snap.orphan_count < 16u) {
                                    out_snap.orphan_entries[out_snap.orphan_count++] = entry_ptr;
                                }
                            } else if (act == PaletteHealthAction::Healthy) {
                                // Walk up live parent chain to discover live nested split docks
                                // and the best visible vertical docked palette column.
                                void* cur = p_weak.px;
                                for (int hop = 0; hop < 12 && cur; ++hop) {
                                    DockOrient o = DockOrient::Vertical;
                                    uint32_t   f = 0, s = 0;
                                    if (seh::read_pwdock_info_seh(cur, vtable_pwdock_, o, f, s)) {
                                        if (o == DockOrient::Horizontal &&
                                            seh::is_nested_split_dock_seh(cur, vtable_pwdock_, vtable_dock_container_)) {
                                            bool dup = false;
                                            for (uint32_t k = 0; k < out_snap.split_dock_count; ++k) {
                                                if (out_snap.split_docks[k] == cur) { dup = true; break; }
                                            }
                                            if (!dup && out_snap.split_dock_count < 32u) {
                                                out_snap.split_docks[out_snap.split_dock_count++] = cur;
                                            }
                                        } else if (o == DockOrient::Vertical && (f & dock_flags::kMainShellMask) == 0u) {
                                            // Check if this is a visible, non-collapsed vertical palette column
                                            // hosted inside a visible PWDockContainer.
                                            int32_t col_vis = 0;
                                            RectI   col_rc{};
                                            BoostSp cp_weak{};
                                            int32_t cp_uses = 0;
                                            if (seh::read_pwview_visible_seh(cur, col_vis) && col_vis == 1 &&
                                                seh::read_pwview_rect_seh(cur, col_rc) &&
                                                col_rc.width() >= 80 && col_rc.height() >= 80 &&
                                                seh::read_pwview_parent_weak_seh(cur, cp_weak) &&
                                                seh::read_sp_uses_seh(cp_weak.ctrl, cp_uses) && cp_uses > 0 &&
                                                seh::validate_pwview_seh(cp_weak.px, vtable_dock_container_)) {
                                                int32_t cont_vis = 0;
                                                RectI   cont_rc{};
                                                if (seh::read_pwview_visible_seh(cp_weak.px, cont_vis) && cont_vis == 1 &&
                                                    seh::read_pwview_rect_seh(cp_weak.px, cont_rc) &&
                                                    cont_rc.width() >= 80 && cont_rc.height() >= 80) {
                                                    const uint64_t cur_id = reinterpret_cast<uint64_t>(cur);
                                                    if (preferred_col_id != 0 && cur_id == preferred_col_id) {
                                                        out_snap.best_col_dock = cur;
                                                        out_snap.best_col_x    = cont_rc.left;
                                                        found_preferred_col    = true;
                                                    } else if (!found_preferred_col && cont_rc.left < out_snap.best_col_x) {
                                                        out_snap.best_col_dock = cur;
                                                        out_snap.best_col_x    = cont_rc.left;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    BoostSp up_weak{};
                                    int32_t up_uses = 0;
                                    if (!seh::read_pwview_parent_weak_seh(cur, up_weak) ||
                                        !seh::read_sp_uses_seh(up_weak.ctrl, up_uses) || up_uses <= 0) {
                                        break;
                                    }
                                    cur = up_weak.px;
                                }
                            }
                        }
                    }
                    node = next_node;
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool repair_split_dock_seh(void* split_dock, SplitDockHealthAction action) const noexcept {
        BoostSp parent_dock_sp{};
        __try {
            using FnSetBool      = void(__fastcall*)(void*, int32_t);
            using FnSetRect      = void(__fastcall*)(void*, const RectI*);
            using FnDockVoid     = void(__fastcall*)(void*);
            using FnDockUpdateMM = void(__fastcall*)(void*, int32_t);

            DockOrient o = DockOrient::Vertical;
            uint32_t   f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, o, f, slots) ||
                o != DockOrient::Horizontal || slots < 2u) {
                return false;
            }

            BoostSp p_weak{};
            if (seh::read_pwview_parent_weak_seh(split_dock, p_weak)) {
                seh::lock_weak_ptr_seh(p_weak, parent_dock_sp);
            }

            void** svt = *reinterpret_cast<void***>(split_dock);
            if (action == SplitDockHealthAction::RepairVisibility) {
                reinterpret_cast<FnSetBool>(svt[off::kViewVslotSetVisible / sizeof(void*)])(split_dock, 1);
            }

            if (action == SplitDockHealthAction::RepairDegenerateGeometry) {
                RectI drc{};
                seh::read_pwview_rect_seh(split_dock, drc);
                RectI prc{};
                if (parent_dock_sp.px) seh::read_pwview_rect_seh(parent_dock_sp.px, prc);

                const int32_t row_w = !drc.empty() ? drc.width()
                    : (!prc.empty() ? std::max<int32_t>(120, prc.width()) : 240);
                const int32_t row_h = !drc.empty() ? drc.height()
                    : (!prc.empty() ? std::max<int32_t>(120, prc.height() / 3) : 240);

                if (drc.empty()) {
                    const RectI fixed_drc{ 0, 0, row_w, row_h };
                    reinterpret_cast<FnSetRect>(svt[off::kViewVslotSetRect / sizeof(void*)])(split_dock, &fixed_drc);
                }

                uint32_t vis_count = 0;
                for (uint32_t i = 0; i < slots; ++i) {
                    BoostSp c{};
                    int32_t cv = 0;
                    if (seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, i, c) &&
                        seh::read_pwview_visible_seh(c.px, cv) && cv == 1) {
                        ++vis_count;
                    }
                }
                if (vis_count > 0) {
                    const int32_t div_total = static_cast<int32_t>(vis_count - 1u) * 4;
                    const int32_t pane_w = std::max<int32_t>(32, (row_w - div_total) / static_cast<int32_t>(vis_count));
                    const RectI   pane_rc{ 0, 0, pane_w, std::max<int32_t>(64, row_h) };
                    for (uint32_t i = 0; i < slots; ++i) {
                        BoostSp c{};
                        int32_t cv = 0;
                        if (seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, i, c) &&
                            seh::read_pwview_visible_seh(c.px, cv) && cv == 1) {
                            void** cvt = *reinterpret_cast<void***>(c.px);
                            reinterpret_cast<FnSetRect>(cvt[off::kViewVslotSetRect / sizeof(void*)])(c.px, &pane_rc);
                        }
                    }
                }
                fn_at<FnDockVoid>(rva::kHelperDockSyncSizes)(split_dock);
            }

            fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons)(split_dock);
            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(split_dock, 0);
            fn_at<FnDockVoid>(rva::kHelperDockLayout)(split_dock);
            if (parent_dock_sp.px && seh::validate_pwdock_seh(parent_dock_sp.px, vtable_pwdock_)) {
                fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons)(parent_dock_sp.px);
                fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(parent_dock_sp.px, 0);
                fn_at<FnDockVoid>(rva::kHelperDockLayout)(parent_dock_sp.px);
            }
            release_sp_seh(parent_dock_sp);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_seh(parent_dock_sp);
            return false;
        }
    }

    bool recover_orphaned_palette_entry_seh(
        void* entry_ptr,
        void* best_col_dock,
        void* watched_view_px
    ) const noexcept {
        BoostSp col_sp{};
        BoostSp booth_sp{};
        BoostSp float_win_sp{};

        __try {
            if (!seh::is_plausible_ptr(entry_ptr)) return false;
            const BoostSp view_sp = *reinterpret_cast<const BoostSp*>(entry_ptr);
            int32_t view_uses = 0;
            if (!view_sp.px || !seh::is_plausible_ptr(view_sp.px) ||
                !seh::read_sp_uses_seh(view_sp.ctrl, view_uses) || view_uses <= 0) {
                return false;
            }

            // Re-verify still orphaned right before mutating.
            BoostSp p_weak{};
            if (!seh::read_pwview_parent_weak_raw_seh(view_sp.px, p_weak)) return false;
            int32_t p_uses = 0;
            const bool has_p_ctrl = (p_weak.ctrl != nullptr) && seh::read_sp_uses_seh(p_weak.ctrl, p_uses);
            const bool is_watched = (watched_view_px != nullptr && view_sp.px == watched_view_px);
            if (classify_palette_health(p_weak.px != nullptr, has_p_ctrl, p_uses, is_watched) !=
                PaletteHealthAction::RecoverOrphaned) {
                return false;
            }

            // Double-check CSP's own IsPaletteAttached(byval BoostSp*) returns 0.
            using FnIsAttached = int32_t(__fastcall*)(BoostSp*);
            BoostSp attach_arg{};
            if (!seh::add_ref_strong_seh(view_sp, attach_arg)) return false;
            if (fn_at<FnIsAttached>(rva::kHelperDockIsPalAttached)(&attach_arg) != 0) {
                return false;
            }

            using FnGetShared      = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnWrapInBooth    = BoostSp*(__fastcall*)(BoostSp*, void*, int32_t, int32_t);
            using FnSetDpi         = void(__fastcall*)(void*, const void*);
            using FnSetRect        = void(__fastcall*)(void*, const RectI*);
            using FnSetBool        = void(__fastcall*)(void*, int32_t);
            using FnDockAppend     = void(__fastcall*)(BoostSp*, BoostSp*);
            using FnDockVoid       = void(__fastcall*)(void*);
            using FnDockUpdateMM   = void(__fastcall*)(void*, int32_t);
            using FnCreateFloating = BoostSp*(__fastcall*)(BoostSp*, const void*, const int32_t*);
            using FnClampScreen    = void(__fastcall*)(void*);

            // Preferred path: wrap SPaletteEntry into a native docked PWBooth (flags=0x3)
            // and append cleanly into the live visible vertical dock column.
            if (best_col_dock && seh::validate_pwdock_seh(best_col_dock, vtable_pwdock_)) {
                fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(best_col_dock, &col_sp);
                if (col_sp.px) {
                    fn_at<FnWrapInBooth>(rva::kHelperBoothWrapInBooth)(&booth_sp, entry_ptr, 0, 0);
                    if (booth_sp.px) {
                        SDpiInfo col_dpi{};
                        init_and_read_dpi_seh(col_sp.px, col_dpi);
                        fn_at<FnSetDpi>(rva::kHelperViewSetDpiInfo)(booth_sp.px, &col_dpi);

                        void** vvt = *reinterpret_cast<void***>(view_sp.px);
                        void** bvt = *reinterpret_cast<void***>(booth_sp.px);
                        reinterpret_cast<FnSetBool>(vvt[off::kViewVslotSetVisible / sizeof(void*)])(view_sp.px, 1);
                        reinterpret_cast<FnSetBool>(bvt[off::kViewVslotSetEnabled / sizeof(void*)])(booth_sp.px, 1);
                        reinterpret_cast<FnSetBool>(bvt[off::kViewVslotSetVisible / sizeof(void*)])(booth_sp.px, 1);

                        RectI col_rc{};
                        RectI view_rc{};
                        seh::read_pwview_rect_seh(col_sp.px, col_rc);
                        seh::read_pwview_rect_seh(view_sp.px, view_rc);
                        const int32_t target_w = std::max<int32_t>(160, col_rc.width());
                        const int32_t max_h    = std::max<int32_t>(220, col_rc.height() / 3);
                        const int32_t raw_h    = (view_rc.height() > 0) ? view_rc.height() : 320;
                        const int32_t target_h = std::clamp<int32_t>(raw_h, 180, max_h);
                        const RectI   booth_rc{ 0, 0, target_w, target_h };
                        reinterpret_cast<FnSetRect>(bvt[off::kViewVslotSetRect / sizeof(void*)])(booth_sp.px, &booth_rc);

                        BoostSp a{}, b{};
                        if (seh::add_ref_strong_seh(col_sp, a) && seh::add_ref_strong_seh(booth_sp, b)) {
                            fn_at<FnDockAppend>(rva::kHelperDockAppend)(&a, &b);
                            fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons)(col_sp.px);
                            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(col_sp.px, 0);
                            fn_at<FnDockVoid>(rva::kHelperDockLayout)(col_sp.px);
                        } else {
                            release_sp_seh(a);
                            release_sp_seh(b);
                        }

                        // Release our local booth_sp & col_sp refs FIRST, then verify view_sp
                        // STILL has a live parent (proving col_sp retained real ownership of
                        // booth_sp -> PWModalModeView -> view_sp; if not, fall through to float).
                        release_sp_seh(booth_sp);
                        release_sp_seh(col_sp);

                        BoostSp after_p{};
                        int32_t after_uses = 0;
                        if (seh::read_pwview_parent_weak_seh(view_sp.px, after_p) &&
                            seh::read_sp_uses_seh(after_p.ctrl, after_uses) && after_uses > 0) {
                            return true;
                        }
                    } else {
                        release_sp_seh(col_sp);
                    }
                }
            }

            // Fallback path (e.g. Tab-hidden workspace with no visible docked column):
            // Create a native floating palette window via DockWindowManager::CreateFloating
            // and clamp it onto visible screen bounds.
            const int32_t safe_pt[2]{ 120, 120 };
            fn_at<FnCreateFloating>(rva::kHelperDockCreateFloating)(&float_win_sp, entry_ptr, safe_pt);
            if (float_win_sp.px) {
                fn_at<FnClampScreen>(rva::kHelperWindowClampScreen)(float_win_sp.px);
                void** vvt = *reinterpret_cast<void***>(view_sp.px);
                reinterpret_cast<FnSetBool>(vvt[off::kViewVslotSetVisible / sizeof(void*)])(view_sp.px, 1);
                release_sp_seh(float_win_sp);
                return true;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_seh(float_win_sp);
            release_sp_seh(booth_sp);
            release_sp_seh(col_sp);
            return false;
        }
    }

    uint32_t run_self_heal_pass(void* watched_view_px) noexcept {
        static thread_local bool t_in_self_heal = false;
        if (t_in_self_heal) return 0u;
        t_in_self_heal = true;

        uint32_t healed_total = 0u;
        uint64_t preferred_col_id = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            preferred_col_id = last_parent_dock_id_;
        }

        SelfHealSnapshot snap{};
        if (!collect_palette_health_seh(watched_view_px, preferred_col_id, snap)) {
            t_in_self_heal = false;
            return 0u;
        }

        // Step 1: Heal any stranded 1-pane, empty, hidden, or zero-width split docks,
        // and re-hydrate registry_ for live nested split rows after hot-reload.
        for (uint32_t i = 0; i < snap.split_dock_count; ++i) {
            BoostSp sd_sp{};
            if (!get_shared_self_seh(snap.split_docks[i], sd_sp)) continue;

            DockOrient o = DockOrient::Vertical;
            uint32_t   f = 0, slots = 0;
            int32_t    vis = 0;
            RectI      drc{};
            if (seh::read_pwdock_info_seh(sd_sp.px, vtable_pwdock_, o, f, slots) &&
                seh::read_pwview_visible_seh(sd_sp.px, vis) &&
                seh::read_pwview_rect_seh(sd_sp.px, drc)) {

                std::vector<RectI>    vis_child_rcs;
                std::vector<uint64_t> vis_pane_ids;
                std::vector<int32_t>  vis_pane_widths;
                std::vector<uint64_t> pane_ids;
                for (uint32_t si = 0; si < slots; ++si) {
                    BoostSp c{};
                    if (seh::read_pwdock_slot_sp_seh(sd_sp.px, vtable_pwdock_, si, c)) {
                        pane_ids.push_back(reinterpret_cast<uint64_t>(c.px));
                        int32_t cv = 0;
                        RectI   crc{};
                        if (seh::read_pwview_visible_seh(c.px, cv) && cv == 1 &&
                            seh::read_pwview_rect_seh(c.px, crc)) {
                            vis_child_rcs.push_back(crc);
                            vis_pane_ids.push_back(reinterpret_cast<uint64_t>(c.px));
                            vis_pane_widths.push_back(std::max<int32_t>(1, crc.width()));
                        }
                    }
                }

                const SplitDockHealthAction act = classify_split_dock_health(
                    slots, vis != 0, drc, vis_child_rcs);

                if (act == SplitDockHealthAction::CollapseSinglePane) {
                    reconcile_split_after_removal(sd_sp.px, nullptr);
                    st_degenerate_heals_.fetch_add(1, std::memory_order_relaxed);
                    ++healed_total;
                } else if (act == SplitDockHealthAction::RemoveEmpty) {
                    remove_view_from_parent_seh(sd_sp.px);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        registry_.erase_group(reinterpret_cast<uint64_t>(sd_sp.px));
                    }
                    st_degenerate_heals_.fetch_add(1, std::memory_order_relaxed);
                    ++healed_total;
                } else if (act == SplitDockHealthAction::RepairVisibility ||
                           act == SplitDockHealthAction::RepairDegenerateGeometry) {
                    ScopedDeferredReconcile defer_guard(this);
                    if (repair_split_dock_seh(sd_sp.px, act)) {
                        st_degenerate_heals_.fetch_add(1, std::memory_order_relaxed);
                        ++healed_total;
                    }
                }

                // Re-hydrate registry_ after hot-reload if this split row is still live (>= 2 panes),
                // preserving live dragged widths/ratios instead of resetting to 50/50.
                if (slots >= 2u && pane_ids.size() >= 2u) {
                    const uint64_t sd_id = reinterpret_cast<uint64_t>(sd_sp.px);
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!registry_.is_tracked(sd_id)) {
                        BoostSp pw{};
                        const uint64_t pid = seh::read_pwview_parent_weak_seh(sd_sp.px, pw)
                            ? reinterpret_cast<uint64_t>(pw.px) : 0ULL;
                        const int32_t mw = static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
                        registry_.create_split(sd_id, pid, pane_ids[0], pane_ids[1], mw);
                        for (size_t pi = 2; pi < pane_ids.size(); ++pi) {
                            registry_.insert_pane_into_split(sd_id, pane_ids[pi - 1], pane_ids[pi], SplitSide::Right, mw);
                        }
                        if (vis_pane_ids.size() >= 2u) {
                            registry_.update_pane_ratios(sd_id, vis_pane_ids, vis_pane_widths);
                        }
                    }
                }
            }
            release_sp_seh(sd_sp);
        }

        // Step 2: Recover every orphaned registered palette (e.g. Tool Settings).
        for (uint32_t i = 0; i < snap.orphan_count; ++i) {
            bool recovered = false;
            {
                ScopedDeferredReconcile defer_guard(this);
                recovered = recover_orphaned_palette_entry_seh(
                    snap.orphan_entries[i], snap.best_col_dock, watched_view_px);
            }
            if (recovered) {
                st_palettes_recovered_.fetch_add(1, std::memory_order_relaxed);
                ++healed_total;
            }
        }

        geom_dirty_.store(true, std::memory_order_release);
        refresh_live_split_geometries_ui_thread(true);
        t_in_self_heal = false;
        return healed_total;
    }

    void persist_splits_locked_best_effort() noexcept {
        std::wstring path;
        std::vector<PersistedSplitEntry> entries;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ini_path_.empty()) return;
            path = ini_path_;
            size_t idx = 0;
            for (const auto& g : registry_.groups()) {
                if (g.panes.size() < 2) continue;
                PersistedSplitEntry e{};
                e.row_key = g.row_key.empty() ? ("row_" + std::to_string(idx)) : g.row_key;
                for (size_t i = 0; i < g.panes.size(); ++i) {
                    char buf[32]{};
                    std::snprintf(buf, sizeof(buf), "pane_%llx",
                                  static_cast<unsigned long long>(g.panes[i].pane_id));
                    e.pane_keys.emplace_back(buf);
                    e.ratios.push_back(g.panes[i].ratio);
                }
                entries.push_back(std::move(e));
                ++idx;
            }
        }

        const std::string data = serialize_splits_ini(entries);
        const std::wstring tmp_path = path + L".tmp";
        HANDLE hf = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        const BOOL ok = WriteFile(hf, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
        CloseHandle(hf);
        if (ok && written == static_cast<DWORD>(data.size())) {
            if (MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                st_persist_saves_.fetch_add(1, std::memory_order_relaxed);
            } else {
                DeleteFileW(tmp_path.c_str());
            }
        } else {
            DeleteFileW(tmp_path.c_str());
        }
    }

    std::atomic<bool>     initialized_{false};
    std::atomic<bool>     needs_startup_heal_{false};
    std::atomic<uint32_t> min_pane_width_{kDefaultMinPaneWidthPx};

    uintptr_t             base_                  = 0;
    uintptr_t             vtable_pwdock_         = 0;
    uintptr_t             vtable_dock_container_ = 0;
    uintptr_t             vtable_pwbooth_        = 0;
    uintptr_t             vtable_pwsash_         = 0;
    int32_t               drop_view_evt_id_      = 0;

    mutable std::mutex    mu_;
    PendingSplit          pending_{};
    uint64_t              last_parent_dock_id_   = 0;
    SplitRegistry         registry_;
    std::wstring          ini_path_;

    mutable std::mutex             geom_mu_;
    std::vector<LiveSplitGeometry> cached_splits_;
    RectI                          cached_union_screen_rc_{};
    std::atomic<bool>              has_live_splits_{false};
    std::atomic<bool>              geom_dirty_{false};

    // UI-thread divider hover & drag state (atomics mirrored for lock-free cursor/paint reads)
    VerticalDividerDragSession drag_session_;
    BoostSp                    drag_dock_sp_{};
    HWND                       drag_host_             = nullptr;
    bool                       drag_captured_         = false;
    LiveSplitGeometry          drag_geom_{};
    std::atomic<bool>          divider_dragging_{false};
    std::atomic<HWND>          drag_host_hwnd_{nullptr};

    VerticalDividerHit         hover_hit_{};
    HWND                       hover_host_            = nullptr;
    RectI                      hover_strip_client_rc_{};
    std::atomic<bool>          hover_active_{false};
    std::atomic<HWND>          hover_host_hwnd_{nullptr};
    std::atomic<int32_t>       hover_seam_client_x_{0};
    std::atomic<int32_t>       hover_client_top_{0};
    std::atomic<int32_t>       hover_client_bottom_{0};

    HCURSOR                    cur_sizewe_             = nullptr;
    HWND                       cursor_override_hwnd_   = nullptr;
    HCURSOR                    saved_class_cursor_     = nullptr;
    HCURSOR                    active_override_cursor_ = nullptr;
    RawSetClassLongFn          fn_raw_set_class_long_  = nullptr;
    uint64_t                   last_geom_refresh_ms_   = 0;
    uint64_t                   last_empty_probe_ms_    = 0;

    std::atomic<uint64_t> st_hittest_calls_{0};
    std::atomic<uint64_t> st_hittest_lr_hits_{0};
    std::atomic<uint64_t> st_splits_created_{0};
    std::atomic<uint64_t> st_splits_appended_{0};
    std::atomic<uint64_t> st_splits_collapsed_{0};
    std::atomic<uint64_t> st_splits_emptied_{0};
    std::atomic<uint64_t> st_seh_guards_{0};
    std::atomic<uint64_t> st_persist_saves_{0};
    std::atomic<uint64_t> st_deferred_reconciles_{0};
    std::atomic<uint64_t> st_palettes_recovered_{0};
    std::atomic<uint64_t> st_degenerate_heals_{0};
    std::atomic<uint64_t> st_divider_hover_hits_{0};
    std::atomic<uint64_t> st_divider_drags_started_{0};
    std::atomic<uint64_t> st_divider_drags_completed_{0};
    std::atomic<uint64_t> st_divider_drags_canceled_{0};
};

} // namespace vpanel

using VerticalPanelDockEngine = vpanel::VerticalPanelDockEngine;
using VerticalPanelDockStats  = vpanel::VerticalPanelDockStats;

} // namespace csp_turbo
