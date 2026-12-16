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
//        Honors CSP's "Fix width / Fix height of palette dock" exactly like stock
//        PWDock separators: while Fix width is on, every horizontal-row seam
//        (pane widths) is inert (no hover, no resize cursor, no drag); while Fix
//        height is on, every vertical-column seam is. Read live from CSP's globals,
//        so toggling the menu item applies and releases immediately.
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

#include <unordered_map>
#include <unordered_set>

#include "csp_theme.hpp"
#include "vpanel_workspace_codec.hpp"
#include "crash_shield.hpp"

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
// "Window -> Palette Dock -> Fix width / Fix height of palette dock" are two process-wide
// int32_t globals (NOT per-dock PWDock+0x25C bits). Verified CSP 5.2.1.0:
//   setter  0x1C76850 bool(int32 fix_w /*ecx*/, int32 fix_h /*edx*/) stores both, returns changed
//           (called from the menu command 0x1CF3CD0, which then relayouts every dock).
//   PWDock hit-inset rebuild 0x1C7BB40 / layout 0x1C7C1E0 give separators a grab inset only when
//           (PWDock+0x25C & 1) && orient(+0x258)==1 && fix_w==0   (0x1C7BCF6 / 0x1C7C504)
//           (PWDock+0x25C & 1) && orient(+0x258)==2 && fix_h==0   (0x1C7BEE9 / 0x1C7C912)
//   separator-drag thunks 0x1C73A60/0x1C73A70/0x1C74AE0/0x1C74AF0 early-out when fix_w != 0,
//           0x1C746D0/0x1C74BC0 early-out when fix_h != 0.
inline constexpr uint64_t kGlobalFixDockWidth       = 0x5F8BA20ULL; // int32_t: "Fix Width of Palette Dock"
inline constexpr uint64_t kGlobalFixDockHeight      = 0x5F8BA24ULL; // int32_t: "Fix Height of Palette Dock"
inline constexpr uint64_t kHelperSetFixDockSize     = 0x1C76850ULL; // int32_t(int32_t fix_w, int32_t fix_h)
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
inline constexpr uint64_t kHelperBoothSetFlags      = 0x1CA7770ULL; // void(PWBooth*, uint32_t flags)
inline constexpr uint64_t kBoothSetCollapseState    = 0x1CA7340ULL; // Hook: void(PWBooth*, int32_t state)

inline constexpr uint64_t kHelperDockIsPalAttached  = 0x1CA7D60ULL;
inline constexpr uint64_t kHelperDockCreateFloating = 0x1C50AC0ULL;
inline constexpr uint64_t kHelperBoothUpdateMinMax  = 0x1CB19E0ULL; // void(PWBooth*, int32_t update_cur)
inline constexpr uint64_t kHelperBoothLayout        = 0x1CB1F10ULL; // void(PWBooth*)

// Verified PWData helpers (CSP 5.2.1.0, used for stock-safe workspace load/save)
inline constexpr uint64_t kHelperPwDataCtor         = 0x218C7A0ULL; // void(PWData*)
inline constexpr uint64_t kHelperPwDataDtor         = 0x218C7D0ULL; // void(PWData*)
inline constexpr uint64_t kHelperPwDataClear        = 0x218CB40ULL; // void(PWData*)
inline constexpr uint64_t kHelperPwDataAppend       = 0x218C920ULL; // void(PWData*, const void*, int32_t)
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

inline constexpr uint8_t kPrologueBoothSetCollapseState[19] = {
    0x4C, 0x8B, 0xDC,                               // mov r11, rsp
    0x55,                                           // push rbp
    0x53,                                           // push rbx
    0x56,                                           // push rsi
    0x41, 0x56,                                     // push r14
    0x49, 0x8D, 0x6B, 0xA1,                         // lea rbp, [r11-5Fh]
    0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00        // sub rsp, 88h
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

// PWData / PWString SSO layout (verified CSP 5.2.1.0 @ 0x218C7A0 / 0x21823D0)
inline constexpr size_t kPwDataHeapBuf           = 0x08;  // uint8_t* (nullptr => inline_buf @ +0x20)
inline constexpr size_t kPwDataSize              = 0x18;  // int32_t byte length
inline constexpr size_t kPwDataInlineBuf         = 0x20;  // uint8_t[8]
inline constexpr size_t kPwStrHeapBuf            = 0x08;  // wchar_t* (nullptr => inline_buf @ +0x20)
inline constexpr size_t kPwStrLen                = 0x18;  // int32_t char count
inline constexpr size_t kPwStrInlineBuf          = 0x20;  // wchar_t[8]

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
inline constexpr size_t kBoothHoldState          = 0x334; // int32_t: 1=expanded, 2=tab-strip, 3=14px collapsed bar
inline constexpr size_t kBoothNormalWidth        = 0x338; // SLength (16B): SSize.width saved before collapse (SSize::SetPx @ 0x1B45840)
inline constexpr size_t kBoothNormalHeight       = 0x348; // SLength (16B): SSize.height saved before collapse (SSize::GetHeightPx @ 0x1B45790)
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

// Pure helper: resolves stock collapsed height for a bottom-docked horizontal split from
// CenterVertShell's computed slot minH / prefH (populated by PWBooth::UpdateMinMax -> PWDock::UpdateMinMax),
// NEVER from post-Layout leaf rects (which PWDock::Layout re-stretches to the old row height before
// PWBooth::SetCollapseState returns). Also returns fix_max_h > 0 if a nested V-in-H bottom split would
// otherwise produce an inverted minH > maxH slot constraint.
inline constexpr int32_t resolve_bottom_collapsed_height(
    int32_t  new_state,
    int32_t  slot_min_h,
    int32_t  slot_pref_h,
    int32_t  slot_max_h,
    int32_t& out_fix_max_h
) noexcept {
    out_fix_max_h = 0;
    const int32_t fallback = (new_state == 3) ? 16 : 28;
    int32_t h = (slot_min_h > 0) ? slot_min_h : ((slot_pref_h > 0) ? slot_pref_h : fallback);
    if (h < 12) h = 12;
    if (h > 240) h = 240;
    if (slot_max_h > 0 && slot_max_h < h) {
        out_fix_max_h = h;
    }
    return h;
}

// Native PWDock orientation values
enum class DockOrient : int32_t {
    Horizontal = 1, // Side-by-side left-to-right with vertical divider(s)
    Vertical   = 2  // Stacked top-to-bottom with horizontal divider(s)
};

// Pure helper: selects the minimum allowed height floor inside sync_split_children_to_ratios_seh.
// Expanded splits keep a 64 px safety floor; collapsed bottom-docked horizontal splits keep their
// exact stock collapsed height (down to 12 px) so workspace restore never inflates them to 64 px.
inline constexpr int32_t compute_split_ratio_height_floor(
    DockOrient orient,
    bool       bottom_rooted,
    bool       bottom_collapsed,
    int32_t    cur_h
) noexcept {
    const int32_t floor_h = (orient == DockOrient::Horizontal && bottom_rooted && bottom_collapsed) ? 12 : 64;
    return (cur_h > floor_h) ? cur_h : floor_h;
}

// Native PWDock flag bits
namespace dock_flags {
inline constexpr uint32_t kResizableDividers          = 0x0001u;
inline constexpr uint32_t kAcceptsBoothDrops          = 0x0002u;
inline constexpr uint32_t kAutoHideWhenAllHidden      = 0x0008u;
inline constexpr uint32_t kMainShellMask              = 0x01F0u; // Legacy constant kept for reference; use is_main_shell_dock_flags()
inline constexpr uint32_t kBottomCollapsibleBoothHost = 0x0100u; // Checked by PWBooth::OnDockAttached (0x1CAAB4D) to keep PWBoothDragBar chevron
inline constexpr uint32_t kKeepAliveWhenEmpty         = 0x0800u;
inline constexpr uint32_t kNestedHorizontalSplit      =
    kResizableDividers | kAcceptsBoothDrops | kAutoHideWhenAllHidden; // 0x000B
inline constexpr uint32_t kNestedSplit                = kNestedHorizontalSplit; // Used for side H and V nested splits
inline constexpr uint32_t kNestedBottomSplit          =
    kNestedSplit | kBottomCollapsibleBoothHost; // 0x010B: bottom-hosted splits keep bit 0x100 so collapse chevron stays live
inline constexpr uint32_t kBottomHostRequiredMask     =
    kResizableDividers | kAcceptsBoothDrops; // 0x0003: present on CenterVertShell (0x1A3), absent on OuterVertShell (0x109) & CommandBar/Floating (0x8)

// Main window shells: OuterHorizShell (0x008F), CenterVertShell (0x01A3), OuterVertShell (0x0109).
// Explicitly excludes managed splits kNestedSplit (0x000B) AND kNestedBottomSplit (0x010B).
inline constexpr bool is_main_shell_dock_flags(uint32_t flags) noexcept {
    return ((flags & 0x00F0u) != 0u) || (flags == 0x0109u);
}
} // namespace dock_flags

// Native PWBooth flag bits (+0x2A8, verified live in CSP 5.2.1.0)
namespace booth_flags {
inline constexpr uint32_t kDockedSideMask     = 0x0003u; // Side palette docked booth (0x03)
inline constexpr uint32_t kDockedBottomBit    = 0x0004u; // Bottom/center docked booth (0x07, e.g. Timeline)
inline constexpr uint32_t kFixedOrFloatingBit = 0x0040u; // Floating window (0xC0) & Command Bar (0x140)
} // namespace booth_flags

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
inline constexpr uint32_t kMaxDockSlotsValid      = 64u;
inline constexpr uint32_t kMaxBoothTabsValid      = 64u;
inline constexpr uint32_t kMaxSplitPanesPerRow    = 8u;
inline constexpr uint32_t kMaxNestingDepth        = 6u;
inline constexpr uint32_t kDefaultMinPaneWidthPx  = 120u;
inline constexpr uint32_t kMinAllowedMinWidthPx   = 64u;
inline constexpr uint32_t kMaxAllowedMinWidthPx   = 400u;
inline constexpr uint32_t kDefaultMinPaneHeightPx = 80u;
inline constexpr uint32_t kMinAllowedMinHeightPx  = 48u;
inline constexpr uint32_t kMaxAllowedMinHeightPx  = 360u;

// ============================================================================
// 2. Native CSP Theme Metrics & Visual Styling
// ============================================================================
struct VerticalDockThemeMetrics {
    COLORREF drop_bar_fill      = RGB(0xE0, 0x3A, 0x3A); // Matches CSP native red dock bar
    COLORREF drop_bar_border    = RGB(0xFF, 0x62, 0x62);
    COLORREF divider_fill       = RGB(0x36, 0x36, 0x36); // Matches CSP palette dock separator
    COLORREF divider_border     = RGB(0x64, 0x64, 0x64);
    COLORREF divider_hover      = RGB(0x5E, 0x76, 0xA0); // CSP accent hover cue
    COLORREF divider_active     = RGB(0x6E, 0x87, 0xB4);
    int32_t  divider_px         = 4;                     // DPI-scaled splitter thickness
    int32_t  marker_half_px     = 8;                     // DPI-scaled red drop bar half-thickness (16px bar @ 100%)
    bool     is_dark            = true;
    LPCTSTR  resize_cursor_id   = IDC_SIZEWE;
    LPCTSTR  resize_cursor_v_id = IDC_SIZENS;
};

inline int32_t scale_px_dpi(int32_t base_px, float dpi_scale) noexcept {
    const float clamped = std::clamp(dpi_scale, 0.5f, 4.0f);
    const int32_t out = static_cast<int32_t>(std::lround(static_cast<double>(base_px) * static_cast<double>(clamped)));
    return std::max<int32_t>(1, out);
}

inline VerticalDockThemeMetrics build_theme_metrics(const CspThemePalette& pal, float dpi_scale = 1.0f) noexcept {
    VerticalDockThemeMetrics m{};
    m.is_dark            = pal.is_dark;
    m.drop_bar_fill      = pal.is_dark ? RGB(0xE0, 0x3A, 0x3A) : RGB(0xD8, 0x2C, 0x2C);
    m.drop_bar_border    = pal.is_dark ? RGB(0xFF, 0x66, 0x66) : RGB(0xB8, 0x1E, 0x1E);
    m.divider_fill       = pal.header_bg;
    m.divider_border     = pal.group_border;
    m.divider_hover      = pal.accent;
    m.divider_active     = pal.accent_hover;
    m.divider_px         = scale_px_dpi(4, dpi_scale);
    m.marker_half_px     = scale_px_dpi(8, dpi_scale);
    m.resize_cursor_id   = IDC_SIZEWE;
    m.resize_cursor_v_id = IDC_SIZENS;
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

enum class SplitEdge : uint8_t {
    Left   = 0,
    Right  = 1,
    Top    = 2,
    Bottom = 3
};

inline constexpr DockOrient split_edge_orient(SplitEdge e) noexcept {
    return (e == SplitEdge::Top || e == SplitEdge::Bottom)
        ? DockOrient::Vertical
        : DockOrient::Horizontal;
}

inline constexpr bool split_edge_is_before(SplitEdge e) noexcept {
    return (e == SplitEdge::Left || e == SplitEdge::Top);
}

inline constexpr SplitEdge split_edge_from_side(SplitSide s) noexcept {
    return (s == SplitSide::Left) ? SplitEdge::Left : SplitEdge::Right;
}

struct DropZoneConfig {
    float    side_edge_ratio          = 0.24f; // Inner left/right trigger fraction of panel width
    int32_t  side_edge_min_px         = 20;    // Base @ 100% DPI
    int32_t  side_edge_max_px         = 120;   // Base @ 100% DPI (generous for wide bottom panels like Timeline)
    float    vert_edge_ratio          = 0.14f; // Top/bottom band for vertical stacking / sub-splitting
    int32_t  vert_edge_min_px         = 14;    // Base @ 100% DPI
    int32_t  vert_edge_max_px         = 44;    // Base @ 100% DPI
    int32_t  min_pane_width_px        = static_cast<int32_t>(kDefaultMinPaneWidthPx);  // Base @ 100% DPI
    int32_t  divider_px               = 4;     // Base @ 100% DPI
    int32_t  marker_half_thick_px     = 8;     // Base @ 100% DPI (matches 0x1E7E010)
    uint32_t max_panes_per_row        = kMaxSplitPanesPerRow;
    int32_t  min_pane_height_px       = static_cast<int32_t>(kDefaultMinPaneHeightPx); // Base @ 100% DPI
    bool     allow_vertical_sub_split = false; // Gate Top/Bottom sub-splits inside an already-split horizontal row
    uint32_t existing_panes_in_col    = 1u;    // Existing vertical panes in enclosing vertical sub-split (if any)
    int32_t  outer_side_rim_px        = 0;     // Outer left/right rim reserved for parent horizontal dock when nested
    int32_t  outer_vert_rim_px        = 0;     // Outer top/bottom rim reserved for parent vertical dock when nested
};

struct DropZoneHit {
    DropZoneKind   zone                  = DropZoneKind::None;
    DropMarkerType marker_type           = DropMarkerType::None;
    RectI          marker_rect{};  // In same coordinate space as target_rect
    bool           blocked_by_min_width  = false;
    bool           blocked_by_max_panes  = false;
    bool           blocked_by_min_height = false;
    bool           passthrough_to_parent = false; // Outer perpendicular rim reserved for enclosing dock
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

    // 2. Top/bottom stacking & nested vertical sub-split bands.
    const int32_t v_min = scale_px_dpi(cfg.vert_edge_min_px, dpi_scale);
    const int32_t v_max = scale_px_dpi(cfg.vert_edge_max_px, dpi_scale);
    int32_t v_band = std::clamp(
        static_cast<int32_t>(std::lround(static_cast<double>(h) * static_cast<double>(cfg.vert_edge_ratio))),
        v_min, v_max);
    // Never let top+bottom bands swallow more than 40% of a very short panel.
    v_band = std::min(v_band, std::max<int32_t>(0, h / 5));

    const bool has_top_tab_bar = (!tab_bar_rect.empty() && tab_bar_rect.top <= target_rect.top + 4 &&
                                  tab_bar_rect.bottom > target_rect.top && tab_bar_rect.bottom < target_rect.bottom);
    const int32_t body_top = has_top_tab_bar ? tab_bar_rect.bottom : target_rect.top;
    const int32_t outer_v_rim = (cfg.outer_vert_rim_px > 0)
        ? std::min<int32_t>(cfg.outer_vert_rim_px, std::max<int32_t>(0, v_band / 2))
        : 0;

    // When nested inside a horizontal row, preserve the very bottom outer rim (and top rim
    // if no tab bar sits above it) so the enclosing vertical column can still accept full-width drops.
    if (outer_v_rim > 0) {
        if ((!has_top_tab_bar && cursor_y < target_rect.top + outer_v_rim) ||
            (cursor_y >= target_rect.bottom - outer_v_rim)) {
            hit.zone                  = DropZoneKind::None;
            hit.marker_type           = DropMarkerType::None;
            hit.passthrough_to_parent = true;
            return hit;
        }
    }

    const int32_t top_inner_start = has_top_tab_bar ? body_top : (target_rect.top + outer_v_rim);
    const int32_t bot_inner_end   = target_rect.bottom - outer_v_rim;
    const bool    in_top_edge     = (cursor_y <  top_inner_start + v_band);
    const bool    in_bot_edge     = (cursor_y >= bot_inner_end   - v_band);

    if (in_top_edge || in_bot_edge) {
        if (cfg.allow_vertical_sub_split) {
            const uint32_t col_panes_now = std::max<uint32_t>(1u, cfg.existing_panes_in_col);
            if (col_panes_now >= cfg.max_panes_per_row) {
                hit.zone                 = DropZoneKind::CenterTab;
                hit.marker_type          = DropMarkerType::CenterOutline;
                hit.marker_rect          = target_rect;
                hit.blocked_by_max_panes = true;
                return hit;
            }
            const int32_t min_h  = scale_px_dpi(cfg.min_pane_height_px, dpi_scale);
            const int32_t div_px = scale_px_dpi(cfg.divider_px, dpi_scale);
            const int32_t req_h  = allow_container_expand
                ? scale_px_dpi(static_cast<int32_t>(kMinAllowedMinHeightPx), dpi_scale)
                : (min_h * 2 + div_px);
            if (h < req_h) {
                hit.zone                  = DropZoneKind::CenterTab;
                hit.marker_type           = DropMarkerType::CenterOutline;
                hit.marker_rect           = target_rect;
                hit.blocked_by_min_height = true;
                return hit;
            }
        }
        hit.zone        = in_top_edge ? DropZoneKind::TopEdge : DropZoneKind::BottomEdge;
        hit.marker_type = in_top_edge ? DropMarkerType::HorizontalBar : DropMarkerType::BottomHorizBar;
        hit.marker_rect = compute_native_marker_rect(target_rect, hit.marker_type, half_thick);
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

    const int32_t outer_s_rim = (cfg.outer_side_rim_px > 0)
        ? std::min<int32_t>(cfg.outer_side_rim_px, std::max<int32_t>(0, side_w / 3))
        : 0;
    if (outer_s_rim > 0 &&
        (cursor_x < target_rect.left + outer_s_rim || cursor_x >= target_rect.right - outer_s_rim)) {
        hit.zone                  = DropZoneKind::None;
        hit.marker_type           = DropMarkerType::None;
        hit.passthrough_to_parent = true;
        return hit;
    }

    const bool in_left  = (cursor_x <  target_rect.left  + outer_s_rim + side_w);
    const bool in_right = (cursor_x >= target_rect.right - outer_s_rim - side_w);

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
        // dock column requires only the 64px hard readability floor so already-divided
        // panes (e.g. 118px halves of a 236px column when min_pane=120px) can be divided
        // further while still rejecting collapsed icon strips (<= 48px wide).
        const int32_t req_w = allow_container_expand
            ? scale_px_dpi(static_cast<int32_t>(kMinAllowedMinWidthPx), dpi_scale)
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

// Computes exact pane rects and divider rects along either Horizontal (left-to-right)
// or Vertical (top-to-bottom) axis with strict min/max clamping so no visible pane
// collapses to 0 px or clips unreadable controls.
inline SplitLayoutResult compute_split_layout(
    const RectI& container_rect,
    const std::vector<SplitPaneSpec>& panes,
    DockOrient orient,
    int32_t divider_px
) {
    SplitLayoutResult out{};
    out.pane_rects.resize(panes.size());
    const int32_t div_sz = std::max<int32_t>(0, divider_px);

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

    const bool is_horiz = (orient == DockOrient::Horizontal);
    const int32_t total_extent = is_horiz ? container_rect.width() : container_rect.height();
    const int32_t total_div_sz = static_cast<int32_t>(n > 1 ? (n - 1) : 0) * div_sz;
    const int32_t avail_sz     = std::max<int32_t>(0, total_extent - total_div_sz);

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
    out.total_min_w = static_cast<int32_t>(std::min<int64_t>(sum_min + total_div_sz, INT32_MAX));

    std::vector<int32_t> sizes(n, 0);

    if (avail_sz <= 0) {
        // Degenerate container: all sizes 0
    } else if (sum_min >= avail_sz) {
        // Container smaller than combined minimums: scale minimums proportionally
        // while keeping every visible pane >= 1 px when possible.
        int32_t used = 0;
        for (size_t k = 0; k < n; ++k) {
            if (k + 1 == n) {
                sizes[k] = std::max<int32_t>(0, avail_sz - used);
            } else {
                const double frac = static_cast<double>(mins[k]) / static_cast<double>(sum_min);
                int32_t s = static_cast<int32_t>(std::floor(frac * static_cast<double>(avail_sz)));
                if (s < 1 && avail_sz - used >= static_cast<int32_t>(n - k)) s = 1;
                sizes[k] = s;
                used += s;
            }
        }
    } else {
        // Iterative water-filling clamped to [mins[k], maxs[k]]
        std::vector<bool> fixed(n, false);
        std::vector<double> fsizes(n, 0.0);
        int32_t remaining = avail_sz;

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
                    fsizes[k] = static_cast<double>(mins[k]);
                    fixed[k]  = true;
                    remaining -= mins[k];
                    any_clamped = true;
                } else if (target > static_cast<double>(maxs[k])) {
                    fsizes[k] = static_cast<double>(maxs[k]);
                    fixed[k]  = true;
                    remaining -= maxs[k];
                    any_clamped = true;
                } else {
                    fsizes[k] = target;
                }
            }
            if (!any_clamped) break;
        }

        int32_t assigned = 0;
        for (size_t k = 0; k < n; ++k) {
            sizes[k] = std::clamp(static_cast<int32_t>(std::lround(fsizes[k])), mins[k], maxs[k]);
            assigned += sizes[k];
        }

        // Distribute rounding residual (+/- 1..N px) to non-saturated panes
        int32_t diff = avail_sz - assigned;
        for (int32_t step = 0; diff != 0 && step < static_cast<int32_t>(n) * 4; ++step) {
            const size_t k = static_cast<size_t>(step) % n;
            if (diff > 0 && sizes[k] < maxs[k]) {
                ++sizes[k];
                --diff;
            } else if (diff < 0 && sizes[k] > mins[k]) {
                --sizes[k];
                ++diff;
            }
        }
    }

    int32_t pos = is_horiz ? container_rect.left : container_rect.top;
    for (size_t k = 0; k < n; ++k) {
        const size_t idx = out.visible_indices[k];
        if (is_horiz) {
            out.pane_rects[idx] = { pos, container_rect.top, pos + sizes[k], container_rect.bottom };
            pos += sizes[k];
            if (k + 1 < n) {
                out.divider_rects.push_back({ pos, container_rect.top, pos + div_sz, container_rect.bottom });
                pos += div_sz;
            }
        } else {
            out.pane_rects[idx] = { container_rect.left, pos, container_rect.right, pos + sizes[k] };
            pos += sizes[k];
            if (k + 1 < n) {
                out.divider_rects.push_back({ container_rect.left, pos, container_rect.right, pos + div_sz });
                pos += div_sz;
            }
        }
    }
    return out;
}

inline SplitLayoutResult compute_horizontal_split_layout(
    const RectI& container_rect,
    const std::vector<SplitPaneSpec>& panes,
    int32_t divider_px
) {
    return compute_split_layout(container_rect, panes, DockOrient::Horizontal, divider_px);
}

// Applies a user divider drag by delta_px along orient (Horizontal X or Vertical Y)
// between visible pane divider_idx and divider_idx + 1, clamping strictly against both
// panes' min/max extents and updating normalized ratios in-place. Returns actual delta_px.
inline int32_t apply_split_divider_drag(
    std::vector<SplitPaneSpec>& panes,
    size_t divider_idx,
    int32_t delta_px,
    int32_t container_extent,
    DockOrient orient,
    int32_t divider_px
) {
    const bool is_horiz = (orient == DockOrient::Horizontal);
    const RectI box = is_horiz
        ? RectI{ 0, 0, container_extent, 100 }
        : RectI{ 0, 0, 100, container_extent };
    const SplitLayoutResult cur = compute_split_layout(box, panes, orient, divider_px);
    if (cur.visible_indices.size() < 2 || divider_idx + 1 >= cur.visible_indices.size()) {
        return 0;
    }

    const size_t first_idx  = cur.visible_indices[divider_idx];
    const size_t second_idx = cur.visible_indices[divider_idx + 1];
    const int32_t first_sz  = is_horiz ? cur.pane_rects[first_idx].width()  : cur.pane_rects[first_idx].height();
    const int32_t second_sz = is_horiz ? cur.pane_rects[second_idx].width() : cur.pane_rects[second_idx].height();
    const int32_t pair_sum  = first_sz + second_sz;

    const int32_t f_min = std::max<int32_t>(1, panes[first_idx].min_w);
    const int32_t f_max = std::max<int32_t>(f_min, panes[first_idx].max_w);
    const int32_t s_min = std::max<int32_t>(1, panes[second_idx].min_w);
    const int32_t s_max = std::max<int32_t>(s_min, panes[second_idx].max_w);

    const int32_t min_allowed_f = std::max<int32_t>(f_min, pair_sum - s_max);
    const int32_t max_allowed_f = std::min<int32_t>(f_max, pair_sum - s_min);
    if (min_allowed_f > max_allowed_f) {
        return 0;
    }

    const int32_t new_first_sz  = std::clamp(first_sz + delta_px, min_allowed_f, max_allowed_f);
    const int32_t new_second_sz = pair_sum - new_first_sz;
    const int32_t actual_delta  = new_first_sz - first_sz;

    const int32_t total_div_sz = static_cast<int32_t>(cur.visible_indices.size() - 1) * std::max<int32_t>(0, divider_px);
    const int32_t avail_sz     = std::max<int32_t>(1, container_extent - total_div_sz);

    for (size_t k = 0; k < cur.visible_indices.size(); ++k) {
        const size_t idx = cur.visible_indices[k];
        int32_t sz = is_horiz ? cur.pane_rects[idx].width() : cur.pane_rects[idx].height();
        if (idx == first_idx)       sz = new_first_sz;
        else if (idx == second_idx) sz = new_second_sz;
        panes[idx].ratio = static_cast<float>(static_cast<double>(std::max<int32_t>(1, sz)) / static_cast<double>(avail_sz));
    }
    normalize_pane_ratios(panes);
    return actual_delta;
}

inline int32_t apply_divider_drag(
    std::vector<SplitPaneSpec>& panes,
    size_t divider_idx,
    int32_t delta_x,
    int32_t container_width,
    int32_t divider_px
) {
    return apply_split_divider_drag(panes, divider_idx, delta_x, container_width, DockOrient::Horizontal, divider_px);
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

inline int32_t compute_effective_drag_min_extent(
    int32_t pair_extent,
    int32_t configured_min,
    DockOrient orient
) noexcept {
    const int32_t hard_floor = (orient == DockOrient::Vertical)
        ? static_cast<int32_t>(kMinAllowedMinHeightPx)
        : static_cast<int32_t>(kMinAllowedMinWidthPx);
    return compute_effective_drag_min_width(pair_extent, configured_min, hard_floor);
}

struct VerticalDividerHit {
    bool       hit           = false;
    uint64_t   split_dock_id = 0;
    size_t     divider_index = 0; // Seam between visible pane [divider_index] and [divider_index + 1]
    int32_t    seam_x        = 0; // Vertical seam X (when orient == Horizontal)
    RectI      grab_rect{};       // Full hit-testable strip in the same coordinate space as dock_rect
    DockOrient orient        = DockOrient::Horizontal;
    int32_t    seam_y        = 0; // Horizontal seam Y (when orient == Vertical)
    int32_t    perp_dist     = 0; // Perpendicular pixel distance from cursor to exact seam center
};

inline VerticalDividerHit hit_test_split_divider(
    const RectI& dock_rect,
    const std::vector<RectI>& visible_pane_rects,
    DockOrient orient,
    int32_t pt_x,
    int32_t pt_y,
    int32_t half_hit_px = kDefaultDividerHalfHitPx,
    uint64_t split_dock_id = 0
) noexcept {
    VerticalDividerHit best{};
    if (dock_rect.empty() || visible_pane_rects.size() < 2u) {
        return best;
    }

    const bool is_horiz = (orient == DockOrient::Horizontal);
    if (is_horiz) {
        if (pt_y < dock_rect.top || pt_y >= dock_rect.bottom) return best;
    } else {
        if (pt_x < dock_rect.left || pt_x >= dock_rect.right) return best;
    }

    const int32_t hh = std::clamp<int32_t>(half_hit_px, kMinDividerHalfHitPx, kMaxDividerHalfHitPx);
    int32_t best_dist = INT32_MAX;

    for (size_t i = 0; i + 1u < visible_pane_rects.size(); ++i) {
        const RectI& a_rc = visible_pane_rects[i];
        const RectI& b_rc = visible_pane_rects[i + 1u];
        if (a_rc.empty() || b_rc.empty()) continue;

        if (is_horiz) {
            const int32_t seam_x = (a_rc.right + b_rc.left) / 2;
            const int32_t dist   = std::abs(pt_x - seam_x);
            if (dist <= hh && dist < best_dist) {
                best_dist          = dist;
                best.hit           = true;
                best.split_dock_id = split_dock_id;
                best.divider_index = i;
                best.seam_x        = seam_x;
                best.seam_y        = (dock_rect.top + dock_rect.bottom) / 2;
                best.orient        = DockOrient::Horizontal;
                best.perp_dist     = dist;
                best.grab_rect     = RectI{ seam_x - hh, dock_rect.top, seam_x + hh + 1, dock_rect.bottom };
            }
        } else {
            const int32_t seam_y = (a_rc.bottom + b_rc.top) / 2;
            const int32_t dist   = std::abs(pt_y - seam_y);
            if (dist <= hh && dist < best_dist) {
                best_dist          = dist;
                best.hit           = true;
                best.split_dock_id = split_dock_id;
                best.divider_index = i;
                best.seam_x        = (dock_rect.left + dock_rect.right) / 2;
                best.seam_y        = seam_y;
                best.orient        = DockOrient::Vertical;
                best.perp_dist     = dist;
                best.grab_rect     = RectI{ dock_rect.left, seam_y - hh, dock_rect.right, seam_y + hh + 1 };
            }
        }
    }
    return best;
}

inline VerticalDividerHit hit_test_vertical_divider(
    const RectI& dock_rect,
    const std::vector<RectI>& visible_pane_rects,
    int32_t pt_x,
    int32_t pt_y,
    int32_t half_hit_px = kDefaultDividerHalfHitPx,
    uint64_t split_dock_id = 0
) noexcept {
    return hit_test_split_divider(
        dock_rect, visible_pane_rects, DockOrient::Horizontal, pt_x, pt_y, half_hit_px, split_dock_id);
}

inline LPCTSTR resolve_divider_cursor_id(bool hovered, bool dragging, DockOrient orient) noexcept {
    if (!hovered && !dragging) return nullptr;
    return (orient == DockOrient::Vertical) ? IDC_SIZENS : IDC_SIZEWE;
}

inline LPCTSTR resolve_divider_cursor_id(bool hovered, bool dragging) noexcept {
    return resolve_divider_cursor_id(hovered, dragging, DockOrient::Horizontal);
}

// CSP's native "Fix width / Fix height of palette dock" lock state (see rva::kGlobalFixDockWidth).
struct PaletteDockLockState {
    bool fix_width  = false;
    bool fix_height = false;
};

// Decodes the raw CSP globals exactly like 0x1C7BCF6 / 0x1C7BEE9 (`cmp dword ptr [g], 0`).
inline PaletteDockLockState decode_palette_dock_lock(int32_t raw_fix_w, int32_t raw_fix_h) noexcept {
    PaletteDockLockState s{};
    s.fix_width  = (raw_fix_w != 0);
    s.fix_height = (raw_fix_h != 0);
    return s;
}

// Mirrors stock PWDock: a horizontal row (orient 1, vertical seam) resizes widths and is frozen by
// Fix width; a vertical column (orient 2, horizontal seam) resizes heights and is frozen by Fix height.
inline bool is_split_divider_locked(DockOrient orient, const PaletteDockLockState& lock) noexcept {
    return (orient == DockOrient::Vertical) ? lock.fix_height : lock.fix_width;
}

// A locked seam is not a grab target at all: no hover highlight, no resize cursor, no drag.
inline VerticalDividerHit gate_divider_hit_by_lock(
    const VerticalDividerHit& hit,
    const PaletteDockLockState& lock
) noexcept {
    if (!hit.hit || !is_split_divider_locked(hit.orient, lock)) return hit;
    VerticalDividerHit none{};
    none.split_dock_id = hit.split_dock_id;
    none.orient        = hit.orient;
    return none;
}

inline LPCTSTR resolve_divider_cursor_id(
    bool hovered,
    bool dragging,
    DockOrient orient,
    const PaletteDockLockState& lock
) noexcept {
    if (is_split_divider_locked(orient, lock)) return nullptr;
    return resolve_divider_cursor_id(hovered, dragging, orient);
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
        int32_t start_pos,
        const std::vector<uint64_t>& pane_ids,
        const std::vector<int32_t>& initial_extents,
        int32_t configured_min_extent,
        const std::vector<int32_t>& max_extents = {},
        DockOrient orient = DockOrient::Horizontal
    ) {
        reset();
        if (split_dock_id == 0 || pane_ids.size() < 2u || pane_ids.size() != initial_extents.size()) {
            return false;
        }
        if (divider_index + 1u >= pane_ids.size()) {
            return false;
        }

        int64_t total_sz = 0;
        for (int32_t w : initial_extents) {
            if (w <= 0) return false;
            total_sz += w;
        }
        if (total_sz <= 1 || total_sz > INT32_MAX) return false;

        const int32_t pair_sum = initial_extents[divider_index] + initial_extents[divider_index + 1u];
        if (pair_sum < 2) return false;

        const int32_t eff_min = compute_effective_drag_min_extent(pair_sum, configured_min_extent, orient);

        pane_ids_        = pane_ids;
        initial_widths_  = initial_extents;
        current_widths_  = initial_extents;
        min_widths_.assign(pane_ids.size(), eff_min);
        max_widths_.resize(pane_ids.size(), 10000);
        for (size_t i = 0; i < pane_ids.size(); ++i) {
            const int32_t raw_max = (i < max_extents.size() && max_extents[i] > 0) ? max_extents[i] : 10000;
            max_widths_[i] = std::max<int32_t>(min_widths_[i], raw_max);
        }

        split_dock_id_   = split_dock_id;
        divider_index_   = divider_index;
        orient_          = orient;
        start_x_         = start_pos;
        container_width_ = static_cast<int32_t>(total_sz);
        effective_min_w_ = eff_min;
        moved_           = false;
        active_          = true;
        return true;
    }

    // Updates current_widths_ for cursor position cur_pos (X for Horizontal, Y for Vertical).
    // Returns true iff pane sizes changed relative to the previous step.
    bool update(int32_t cur_pos, std::vector<int32_t>& out_widths, int32_t* out_actual_dx = nullptr) {
        if (!active_ || divider_index_ + 1u >= current_widths_.size()) {
            out_widths.clear();
            if (out_actual_dx) *out_actual_dx = 0;
            return false;
        }

        const size_t  li       = divider_index_;
        const size_t  ri       = divider_index_ + 1u;
        const int32_t init_l   = initial_widths_[li];
        const int32_t pair_sum = initial_widths_[li] + initial_widths_[ri];
        const int32_t raw_dx   = cur_pos - start_x_;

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
        orient_          = DockOrient::Horizontal;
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
    DockOrient                  orient()              const noexcept { return orient_; }
    int32_t                     start_x()             const noexcept { return start_x_; }
    int32_t                     start_pos()           const noexcept { return start_x_; }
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
    DockOrient            orient_          = DockOrient::Horizontal;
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

enum class SplitHostKind : uint8_t {
    SideColumn  = 0, // Inside a side PWDockContainer vertical column
    BottomDock  = 1, // Inside CSP's center/bottom vertical dock (flags=0x1A3)
    NestedSplit = 2  // Nested inside another managed SplitGroup
};

struct SplitGroup {
    uint64_t                    split_dock_id   = 0;
    uint64_t                    parent_dock_id  = 0;
    std::string                 row_key;        // Optional stable persistence key (e.g. "col0_row1")
    std::vector<SplitPaneSpec>  panes;
    bool                        strip_collapsed = false;
    DockOrient                  orient          = DockOrient::Horizontal;
    SplitHostKind               host_kind       = SplitHostKind::SideColumn;
};

struct NestedPaneRect {
    uint64_t pane_id = 0;
    RectI    rect{};
    uint32_t depth   = 0;
};

struct NestedDividerRect {
    uint64_t   split_dock_id = 0;
    size_t     divider_index = 0;
    DockOrient orient        = DockOrient::Horizontal;
    RectI      dock_rect{};
    RectI      divider_rect{};
    int32_t    seam_pos      = 0;
    uint32_t   depth         = 0;
};

struct NestedLayoutResult {
    std::vector<NestedPaneRect>    leaf_panes;
    std::vector<NestedDividerRect> dividers;
};

class SplitRegistry {
public:
    bool create_split(
        uint64_t split_dock_id,
        uint64_t parent_dock_id,
        uint64_t left_pane_id,
        uint64_t right_pane_id,
        int32_t min_pane_w = static_cast<int32_t>(kDefaultMinPaneWidthPx),
        const std::string& row_key = {},
        DockOrient orient = DockOrient::Horizontal,
        SplitHostKind host_kind = SplitHostKind::SideColumn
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
        g.orient         = orient;
        g.host_kind      = host_kind;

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

    // Divides an existing pane inside parent_split_dock_id into a nested child split group
    // (e.g. vertically sub-dividing one column of a horizontal row, or horizontally
    // sub-dividing one cell of a nested vertical sub-column). Preserves the parent slot's
    // exact ratio and enforces kMaxNestingDepth.
    bool subdivide_pane(
        uint64_t parent_split_dock_id,
        uint64_t target_pane_id,
        uint64_t child_split_dock_id,
        uint64_t new_pane_id,
        SplitEdge edge,
        int32_t min_pane_extent = static_cast<int32_t>(kDefaultMinPaneWidthPx),
        const std::string& child_row_key = {}
    ) {
        if (parent_split_dock_id == 0 || target_pane_id == 0 ||
            child_split_dock_id == 0 || new_pane_id == 0 ||
            target_pane_id == new_pane_id || child_split_dock_id == parent_split_dock_id) {
            return false;
        }
        if (find_group_index(child_split_dock_id) != kNpos) {
            return false;
        }
        const size_t pgi = find_group_index(parent_split_dock_id);
        if (pgi == kNpos) return false;
        if (depth_of(parent_split_dock_id) >= kMaxNestingDepth) {
            return false;
        }

        size_t slot_idx = kNpos;
        for (size_t i = 0; i < groups_[pgi].panes.size(); ++i) {
            if (groups_[pgi].panes[i].pane_id == target_pane_id) {
                slot_idx = i;
                break;
            }
        }
        if (slot_idx == kNpos) return false;

        const uint64_t first_id  = split_edge_is_before(edge) ? new_pane_id    : target_pane_id;
        const uint64_t second_id = split_edge_is_before(edge) ? target_pane_id : new_pane_id;
        const DockOrient child_orient = split_edge_orient(edge);

        // Replace target_pane_id with child_split_dock_id in the parent slot, keeping its ratio intact.
        groups_[pgi].panes[slot_idx].pane_id = child_split_dock_id;

        if (!create_split(child_split_dock_id, parent_split_dock_id, first_id, second_id,
                          min_pane_extent, child_row_key, child_orient, SplitHostKind::NestedSplit)) {
            groups_[pgi].panes[slot_idx].pane_id = target_pane_id;
            return false;
        }
        return true;
    }

    bool insert_pane_into_split_edge(
        uint64_t split_dock_id,
        uint64_t anchor_pane_id,
        uint64_t new_pane_id,
        SplitEdge edge,
        int32_t min_pane_extent = static_cast<int32_t>(kDefaultMinPaneWidthPx)
    ) {
        const SplitSide side = split_edge_is_before(edge) ? SplitSide::Left : SplitSide::Right;
        return insert_pane_into_split(split_dock_id, anchor_pane_id, new_pane_id, side, min_pane_extent);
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

    // Removes pane_id from split_dock_id and cleanly cascades nested collapse &
    // same-orientation flattening upward through enclosing SplitGroups.
    RemoveResult remove_pane_cascading(uint64_t split_dock_id, uint64_t pane_id) {
        SplitHostKind collapsed_host_kind = SplitHostKind::SideColumn;
        if (const auto* g0 = find(split_dock_id)) {
            collapsed_host_kind = g0->host_kind;
        }
        RemoveResult cur = remove_pane(split_dock_id, pane_id);
        uint64_t child_id = split_dock_id;

        for (uint32_t hop = 0; hop < kMaxNestingDepth + 2u; ++hop) {
            if (cur.outcome == RemoveOutcome::NotFound || cur.outcome == RemoveOutcome::StillSplit) {
                break;
            }
            const uint64_t parent_id = cur.parent_dock_id;
            const size_t pgi = find_group_index(parent_id);

            if (cur.outcome == RemoveOutcome::CollapsedToSingle) {
                const uint64_t rem_id = cur.remaining_pane_id;
                if (pgi == kNpos) {
                    // Promoted back to top-level host column/bottom dock; if rem_id itself
                    // is a nested split group, preserve the top-level host_kind (SideColumn or BottomDock).
                    if (auto* rem_grp = find_mut(rem_id)) {
                        rem_grp->parent_dock_id = parent_id;
                        if (rem_grp->host_kind == SplitHostKind::NestedSplit) {
                            rem_grp->host_kind = (collapsed_host_kind == SplitHostKind::BottomDock)
                                ? SplitHostKind::BottomDock
                                : SplitHostKind::SideColumn;
                        }
                    }
                    break;
                }

                // Replace child_id inside parent SplitGroup with rem_id (or flatten if
                // rem_id is a nested SplitGroup with the SAME orientation as parent!).
                auto& pg = groups_[pgi];
                size_t pos = kNpos;
                for (size_t i = 0; i < pg.panes.size(); ++i) {
                    if (pg.panes[i].pane_id == child_id) {
                        pos = i;
                        break;
                    }
                }
                if (pos == kNpos) break;

                const size_t rgi = find_group_index(rem_id);
                if (rgi != kNpos && groups_[rgi].orient == pg.orient &&
                    pg.panes.size() - 1u + groups_[rgi].panes.size() <= kMaxSplitPanesPerRow) {
                    // Flatten same-orientation child split directly into parent!
                    const float slot_ratio = pg.panes[pos].ratio;
                    std::vector<SplitPaneSpec> promoted = groups_[rgi].panes;
                    normalize_pane_ratios(promoted);
                    for (auto& sp : promoted) {
                        sp.ratio *= slot_ratio;
                        if (auto* sub = find_mut(sp.pane_id)) {
                            sub->parent_dock_id = parent_id;
                        }
                    }
                    pg.panes.erase(pg.panes.begin() + static_cast<ptrdiff_t>(pos));
                    pg.panes.insert(pg.panes.begin() + static_cast<ptrdiff_t>(pos), promoted.begin(), promoted.end());
                    normalize_pane_ratios(pg.panes);
                    erase_group(rem_id);
                } else {
                    pg.panes[pos].pane_id = rem_id;
                    if (auto* rem_grp = find_mut(rem_id)) {
                        rem_grp->parent_dock_id = parent_id;
                    }
                }
                break;
            }

            if (cur.outcome == RemoveOutcome::Emptied) {
                if (pgi == kNpos) break;
                collapsed_host_kind = groups_[pgi].host_kind;
                cur = remove_pane(parent_id, child_id);
                child_id = parent_id;
            }
        }
        return cur;
    }

    uint32_t depth_of(uint64_t split_dock_id) const noexcept {
        uint32_t d = 0;
        uint64_t cur = split_dock_id;
        for (uint32_t hop = 0; hop < kMaxNestingDepth + 4u; ++hop) {
            const auto* g = find(cur);
            if (!g) break;
            ++d;
            if (g->parent_dock_id == 0 || g->parent_dock_id == cur) break;
            cur = g->parent_dock_id;
        }
        return d;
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
            // Propagate strip collapse cleanly to any nested child split groups.
            if (find_group_index(p.pane_id) != kNpos) {
                set_strip_collapsed(p.pane_id, collapsed);
            }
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

// Recursively solves a multi-level nested SplitRegistry subtree into leaf pane rects
// and every interior divider rect (Horizontal & Vertical).
inline void compute_nested_split_layout_rec(
    const SplitRegistry& reg,
    uint64_t split_dock_id,
    const RectI& container_rect,
    int32_t divider_px,
    uint32_t depth,
    NestedLayoutResult& out
) {
    if (depth > kMaxNestingDepth + 1u || container_rect.empty()) return;
    const SplitGroup* g = reg.find(split_dock_id);
    if (!g) return;

    const SplitLayoutResult lr = compute_split_layout(container_rect, g->panes, g->orient, divider_px);
    for (size_t di = 0; di < lr.divider_rects.size(); ++di) {
        const RectI& drc = lr.divider_rects[di];
        NestedDividerRect nd{};
        nd.split_dock_id = split_dock_id;
        nd.divider_index = di;
        nd.orient        = g->orient;
        nd.dock_rect     = container_rect;
        nd.divider_rect  = drc;
        nd.seam_pos      = (g->orient == DockOrient::Horizontal)
            ? ((drc.left + drc.right) / 2)
            : ((drc.top + drc.bottom) / 2);
        nd.depth         = depth;
        out.dividers.push_back(nd);
    }

    for (size_t k = 0; k < lr.visible_indices.size(); ++k) {
        const size_t idx = lr.visible_indices[k];
        const uint64_t pid = g->panes[idx].pane_id;
        const RectI& rc = lr.pane_rects[idx];
        if (reg.is_tracked(pid)) {
            compute_nested_split_layout_rec(reg, pid, rc, divider_px, depth + 1u, out);
        } else {
            out.leaf_panes.push_back({ pid, rc, depth });
        }
    }
}

inline NestedLayoutResult compute_nested_split_layout(
    const SplitRegistry& reg,
    uint64_t root_split_dock_id,
    const RectI& container_rect,
    int32_t divider_px = 4
) {
    NestedLayoutResult out{};
    compute_nested_split_layout_rec(reg, root_split_dock_id, container_rect, divider_px, 1u, out);
    return out;
}

// Hit-tests all dividers in a nested layout, picking the closest seam and preferring
// the deepest nested split on exact distance ties.
inline VerticalDividerHit hit_test_nested_dividers(
    const NestedLayoutResult& layout,
    int32_t pt_x,
    int32_t pt_y,
    int32_t half_hit_px = kDefaultDividerHalfHitPx
) noexcept {
    VerticalDividerHit best{};
    int32_t  best_dist  = INT32_MAX;
    uint32_t best_depth = 0;
    const int32_t hh = std::clamp<int32_t>(half_hit_px, kMinDividerHalfHitPx, kMaxDividerHalfHitPx);

    for (const auto& d : layout.dividers) {
        if (d.dock_rect.empty()) continue;
        const bool is_horiz = (d.orient == DockOrient::Horizontal);
        if (is_horiz) {
            if (pt_y < d.dock_rect.top || pt_y >= d.dock_rect.bottom) continue;
        } else {
            if (pt_x < d.dock_rect.left || pt_x >= d.dock_rect.right) continue;
        }
        const int32_t dist = is_horiz ? std::abs(pt_x - d.seam_pos) : std::abs(pt_y - d.seam_pos);
        if (dist > hh) continue;
        if (!best.hit || dist < best_dist || (dist == best_dist && d.depth > best_depth)) {
            best_dist          = dist;
            best_depth         = d.depth;
            best.hit           = true;
            best.split_dock_id = d.split_dock_id;
            best.divider_index = d.divider_index;
            best.orient        = d.orient;
            best.perp_dist     = dist;
            if (is_horiz) {
                best.seam_x    = d.seam_pos;
                best.seam_y    = (d.dock_rect.top + d.dock_rect.bottom) / 2;
                best.grab_rect = RectI{ d.seam_pos - hh, d.dock_rect.top, d.seam_pos + hh + 1, d.dock_rect.bottom };
            } else {
                best.seam_x    = (d.dock_rect.left + d.dock_rect.right) / 2;
                best.seam_y    = d.seam_pos;
                best.grab_rect = RectI{ d.dock_rect.left, d.seam_pos - hh, d.dock_rect.right, d.seam_pos + hh + 1 };
            }
        }
    }
    return best;
}

// Deterministic INI persistence for flat & multi-level nested splits across restarts
struct PersistedSplitEntry {
    std::string              row_key;
    std::vector<std::string> pane_keys;
    std::vector<float>       ratios;
    DockOrient               orient          = DockOrient::Horizontal;
    std::string              parent_key;
    SplitHostKind            host_kind       = SplitHostKind::SideColumn;
    int32_t                  outer_extent_px = 0; // Optional saved outer row height (px) in V host
};

inline std::string sanitize_ini_token(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
            (u >= '0' && u <= '9') || u == '_' || u == '-' || u == '.' || u == '+') {
            out.push_back(c);
        }
    }
    if (out.size() > 256) out.resize(256);
    return out;
}

inline const char* split_host_kind_token(SplitHostKind k) noexcept {
    switch (k) {
        case SplitHostKind::BottomDock:  return "bottom";
        case SplitHostKind::NestedSplit: return "nested";
        case SplitHostKind::SideColumn:
        default:                         return "side";
    }
}

inline SplitHostKind parse_split_host_kind(const std::string& tok) noexcept {
    if (tok == "bottom") return SplitHostKind::BottomDock;
    if (tok == "nested") return SplitHostKind::NestedSplit;
    return SplitHostKind::SideColumn;
}

inline std::string serialize_splits_ini(const std::vector<PersistedSplitEntry>& entries) {
    std::ostringstream oss;
    oss << "; CSP-Turbo Panel Splits\n";
    oss << "[vertical_panel_splits]\n";
    oss << "version=3\n";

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
        size_t emitted = 0;
        for (size_t i = 0; i < e.pane_keys.size(); ++i) {
            const std::string pk = sanitize_ini_token(e.pane_keys[i]);
            if (pk.empty()) continue;
            const double norm = (e.ratios[i] > 0.0f && std::isfinite(e.ratios[i]))
                ? (static_cast<double>(e.ratios[i]) / sum)
                : (1.0 / static_cast<double>(e.pane_keys.size()));
            char rbuf[32]{};
            std::snprintf(rbuf, sizeof(rbuf), "%.4f", norm);
            if (emitted > 0) oss << ",";
            oss << pk << ":" << rbuf;
            ++emitted;
        }
        const std::string pkey = sanitize_ini_token(e.parent_key);
        if (e.orient != DockOrient::Horizontal || e.host_kind != SplitHostKind::SideColumn ||
            !pkey.empty() || e.outer_extent_px > 0) {
            oss << "|" << ((e.orient == DockOrient::Vertical) ? "V" : "H")
                << "|" << split_host_kind_token(e.host_kind)
                << "|" << pkey;
            if (e.outer_extent_px > 0) {
                oss << "|" << e.outer_extent_px;
            }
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
        if (out.size() >= 128) break; // Bound malformed/huge inputs

        // Split val on '|' into: [0]=row_key, [1]=panes, optional [2]=H|V, [3]=host_kind, [4]=parent_key
        std::vector<std::string> fields;
        size_t fstart = 0;
        while (fstart <= val.size()) {
            size_t fbar = val.find('|', fstart);
            if (fbar == std::string::npos) {
                fields.push_back(val.substr(fstart));
                break;
            }
            fields.push_back(val.substr(fstart, fbar - fstart));
            fstart = fbar + 1;
            if (fields.size() >= 6) break;
        }
        if (fields.size() < 2 || fields[0].empty() || fields[1].empty()) continue;

        PersistedSplitEntry entry{};
        entry.row_key = sanitize_ini_token(fields[0]);
        if (entry.row_key.empty()) continue;

        if (fields.size() >= 3 && !fields[2].empty()) {
            entry.orient = (fields[2] == "V" || fields[2] == "v")
                ? DockOrient::Vertical
                : DockOrient::Horizontal;
        }
        if (fields.size() >= 4 && !fields[3].empty()) {
            entry.host_kind = parse_split_host_kind(sanitize_ini_token(fields[3]));
        }
        if (fields.size() >= 5 && !fields[4].empty()) {
            entry.parent_key = sanitize_ini_token(fields[4]);
        }
        if (fields.size() >= 6 && !fields[5].empty()) {
            char* ep = nullptr;
            const long v = std::strtol(fields[5].c_str(), &ep, 10);
            if (ep != fields[5].c_str() && v > 0 && v <= 16384) {
                entry.outer_extent_px = static_cast<int32_t>(v);
            }
        }

        const std::string& body = fields[1];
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

// Exports an entire (possibly multi-level nested) SplitRegistry into deterministic
// PersistedSplitEntry records linking child groups via parent_key and split_dock keys.
inline std::vector<PersistedSplitEntry> export_registry_to_persisted(const SplitRegistry& reg) {
    std::vector<PersistedSplitEntry> entries;
    const auto& gs = reg.groups();
    std::vector<std::string> keys(gs.size());
    for (size_t i = 0; i < gs.size(); ++i) {
        keys[i] = gs[i].row_key.empty() ? ("split_" + std::to_string(i)) : sanitize_ini_token(gs[i].row_key);
    }

    auto find_key_for_dock = [&](uint64_t id) -> std::string {
        for (size_t i = 0; i < gs.size(); ++i) {
            if (gs[i].split_dock_id == id) return keys[i];
        }
        return {};
    };

    for (size_t i = 0; i < gs.size(); ++i) {
        const auto& g = gs[i];
        if (g.panes.size() < 2) continue;
        PersistedSplitEntry e{};
        e.row_key    = keys[i];
        e.orient     = g.orient;
        e.host_kind  = g.host_kind;
        e.parent_key = find_key_for_dock(g.parent_dock_id);
        for (const auto& p : g.panes) {
            const std::string sub_k = find_key_for_dock(p.pane_id);
            if (!sub_k.empty()) {
                e.pane_keys.push_back("splitref_" + sub_k);
            } else {
                char buf[32]{};
                std::snprintf(buf, sizeof(buf), "pane_%llx", static_cast<unsigned long long>(p.pane_id));
                e.pane_keys.emplace_back(buf);
            }
            e.ratios.push_back(p.ratio);
        }
        entries.push_back(std::move(e));
    }
    return entries;
}

// Reconstructs a SplitRegistry from PersistedSplitEntry records (mapping row_key ->
// synthetic/stable split_dock_ids and pane_keys -> pane_ids) for round-trip restore.
inline bool import_persisted_to_registry(
    const std::vector<PersistedSplitEntry>& entries,
    SplitRegistry& out_reg,
    int32_t default_min_w = static_cast<int32_t>(kDefaultMinPaneWidthPx)
) {
    out_reg.clear();
    if (entries.empty()) return true;

    auto key_id = [](const std::string& s, uint64_t salt) noexcept -> uint64_t {
        uint64_t h = 0xCBF29CE484222325ULL ^ salt;
        for (unsigned char c : s) {
            h ^= static_cast<uint64_t>(c);
            h *= 0x100000001B3ULL;
        }
        return (h == 0) ? (salt | 1ULL) : h;
    };

    auto parse_pane_id = [&](const std::string& pk) -> uint64_t {
        if (pk.rfind("splitref_", 0) == 0) {
            return key_id(pk.substr(9), 0x5171000000000000ULL);
        }
        if (pk.rfind("pane_", 0) == 0 && pk.size() > 5) {
            char* endp = nullptr;
            const unsigned long long v = std::strtoull(pk.c_str() + 5, &endp, 16);
            if (endp != pk.c_str() + 5 && *endp == '\0' && v != 0ULL) {
                return static_cast<uint64_t>(v);
            }
        }
        return key_id(pk, 0x9A3E000000000000ULL);
    };

    bool any_ok = false;
    for (const auto& e : entries) {
        if (e.pane_keys.size() < 2 || e.pane_keys.size() != e.ratios.size()) continue;
        const uint64_t sid = key_id(e.row_key, 0x5171000000000000ULL);
        const uint64_t pid = e.parent_key.empty()
            ? ((e.host_kind == SplitHostKind::BottomDock) ? 0xB0770001ULL : 0x51DE0001ULL)
            : key_id(e.parent_key, 0x5171000000000000ULL);
        const uint64_t p0 = parse_pane_id(e.pane_keys[0]);
        const uint64_t p1 = parse_pane_id(e.pane_keys[1]);
        if (!out_reg.create_split(sid, pid, p0, p1, default_min_w, e.row_key, e.orient, e.host_kind)) {
            continue;
        }
        uint64_t prev = p1;
        for (size_t i = 2; i < e.pane_keys.size(); ++i) {
            const uint64_t pi = parse_pane_id(e.pane_keys[i]);
            if (out_reg.insert_pane_into_split(sid, prev, pi, SplitSide::Right, default_min_w)) {
                prev = pi;
            }
        }
        if (auto* g = out_reg.find_mut(sid)) {
            if (g->panes.size() == e.ratios.size()) {
                for (size_t i = 0; i < g->panes.size(); ++i) {
                    g->panes[i].ratio = e.ratios[i];
                }
                normalize_pane_ratios(g->panes);
            }
        }
        any_ok = true;
    }
    return any_ok;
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
// window PWDocks (parent PWView). Preserved verbatim for backward compatibility.
inline constexpr bool is_nested_split_dock_structure(
    DockOrient dock_orient,
    uint32_t   dock_flags,
    bool       parent_is_pwdock,
    DockOrient parent_orient,
    uint32_t   parent_flags,
    bool       grandparent_is_dock_container
) noexcept {
    if (dock_orient != DockOrient::Horizontal) return false;
    if (dock_flags::is_main_shell_dock_flags(dock_flags)) return false;
    if (!parent_is_pwdock || parent_orient != DockOrient::Vertical) return false;
    if (dock_flags::is_main_shell_dock_flags(parent_flags)) return false;
    return grandparent_is_dock_container;
}

// Generalized multi-level & bottom-dock chain classifiers:
// Recognizes BOTH side palette columns (Vertical 0x0003 inside PWDockContainer)
// AND CSP's center/bottom vertical dock (Vertical 0x01A3 inside outer shell Horizontal 0x008F),
// plus arbitrary nested Horizontal/Vertical split PWDocks (flags 0x000B, depth <= kMaxNestingDepth),
// while strictly excluding main-window shell docks (0x8F/0x109/0x1A3), Command Bar (0x0008/bflags=0x140),
// floating palette windows (0x0008/bflags=0xC0), and unattached/orphan docks.
struct DockChainNode {
    DockOrient orient            = DockOrient::Vertical;
    uint32_t   flags             = 0u;
    bool       is_pwdock         = false;
    bool       is_dock_container = false;
};

struct NestedSplitClassification {
    bool          is_managed_split = false;
    SplitHostKind root_host_kind   = SplitHostKind::SideColumn;
    uint32_t      nesting_depth    = 0u;
};

inline constexpr bool is_side_column_host_node(
    const DockChainNode& dock,
    const DockChainNode& parent
) noexcept {
    return dock.is_pwdock &&
           dock.orient == DockOrient::Vertical &&
           !dock_flags::is_main_shell_dock_flags(dock.flags) &&
           (dock.flags & dock_flags::kAcceptsBoothDrops) != 0u &&
           parent.is_dock_container;
}

inline constexpr bool is_bottom_dock_host_node(
    const DockChainNode& dock,
    const DockChainNode& parent
) noexcept {
    return dock.is_pwdock &&
           dock.orient == DockOrient::Vertical &&
           dock_flags::is_main_shell_dock_flags(dock.flags) &&
           (dock.flags & dock_flags::kBottomHostRequiredMask) == dock_flags::kBottomHostRequiredMask &&
           parent.is_pwdock &&
           parent.orient == DockOrient::Horizontal &&
           dock_flags::is_main_shell_dock_flags(parent.flags);
}

inline constexpr bool is_managed_split_node_flags(const DockChainNode& node) noexcept {
    return node.is_pwdock &&
           !dock_flags::is_main_shell_dock_flags(node.flags) &&
           (node.flags & dock_flags::kBottomHostRequiredMask) == dock_flags::kBottomHostRequiredMask;
}

// chain[0] = candidate split PWDock, chain[1] = parent, chain[2] = grandparent, ...
inline constexpr NestedSplitClassification classify_nested_split_chain(
    const DockChainNode* chain,
    size_t len
) noexcept {
    NestedSplitClassification out{};
    if (!chain || len < 3u) return out;
    if (!is_managed_split_node_flags(chain[0])) return out;

    const size_t max_i = (len > static_cast<size_t>(kMaxNestingDepth + 2u))
        ? static_cast<size_t>(kMaxNestingDepth + 2u)
        : len;

    for (size_t i = 1u; i + 1u < max_i; ++i) {
        if (is_side_column_host_node(chain[i], chain[i + 1u])) {
            out.is_managed_split = true;
            out.root_host_kind   = (i == 1u) ? SplitHostKind::SideColumn : SplitHostKind::NestedSplit;
            out.nesting_depth    = static_cast<uint32_t>(i);
            return out;
        }
        if (is_bottom_dock_host_node(chain[i], chain[i + 1u])) {
            out.is_managed_split = true;
            out.root_host_kind   = (i == 1u) ? SplitHostKind::BottomDock : SplitHostKind::NestedSplit;
            out.nesting_depth    = static_cast<uint32_t>(i);
            return out;
        }
        if (!is_managed_split_node_flags(chain[i])) {
            return {};
        }
    }
    return out;
}

struct BoothSplitHostInfo {
    bool          eligible               = false;
    bool          parent_is_nested_split = false;
    DockOrient    parent_orient          = DockOrient::Vertical;
    SplitHostKind host_kind              = SplitHostKind::SideColumn;
    uint32_t      nesting_depth          = 0u;
};

// Evaluates whether a target PWBooth (with booth_flags) whose direct parent dock chain
// starts at parent_chain[0] can be split horizontally and/or vertically.
inline constexpr BoothSplitHostInfo classify_booth_split_host(
    uint32_t booth_flags,
    const DockChainNode* parent_chain,
    size_t len
) noexcept {
    BoothSplitHostInfo info{};
    if (!parent_chain || len < 2u || !parent_chain[0].is_pwdock) return info;

    const NestedSplitClassification nc = classify_nested_split_chain(parent_chain, len);
    if (nc.is_managed_split) {
        info.eligible               = true;
        info.parent_is_nested_split = true;
        info.parent_orient          = parent_chain[0].orient;
        info.host_kind              = SplitHostKind::NestedSplit;
        info.nesting_depth          = nc.nesting_depth;
        return info;
    }

    // Strictly reject floating windows (0xC0) & Command Bar (0x140) on top-level hosts.
    if ((booth_flags & booth_flags::kFixedOrFloatingBit) != 0u) {
        return info;
    }

    if (is_side_column_host_node(parent_chain[0], parent_chain[1])) {
        info.eligible               = true;
        info.parent_is_nested_split = false;
        info.parent_orient          = DockOrient::Vertical;
        info.host_kind              = SplitHostKind::SideColumn;
        info.nesting_depth          = 0u;
        return info;
    }

    if (is_bottom_dock_host_node(parent_chain[0], parent_chain[1])) {
        info.eligible               = true;
        info.parent_is_nested_split = false;
        info.parent_orient          = DockOrient::Vertical;
        info.host_kind              = SplitHostKind::BottomDock;
        info.nesting_depth          = 0u;
        return info;
    }

    return info;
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
    const std::vector<RectI>& visible_child_rects,
    DockOrient orient = DockOrient::Horizontal
) noexcept {
    if (slot_count == 0u) return SplitDockHealthAction::RemoveEmpty;
    if (slot_count == 1u) return SplitDockHealthAction::CollapseSinglePane;
    const size_t vis_n = visible_child_rects.size();
    if (!dock_visible && vis_n > 0u) return SplitDockHealthAction::RepairVisibility;
    if (vis_n == 0u) return SplitDockHealthAction::Healthy;
    if (dock_rect.empty()) return SplitDockHealthAction::RepairDegenerateGeometry;

    const bool is_horiz = (orient == DockOrient::Horizontal);
    const int32_t row_ext = is_horiz ? dock_rect.width() : dock_rect.height();
    const bool expect_min_readable = (row_ext >= static_cast<int32_t>(vis_n) * 24);
    for (const auto& rc : visible_child_rects) {
        if (rc.empty()) return SplitDockHealthAction::RepairDegenerateGeometry;
        const int32_t child_ext = is_horiz ? rc.width() : rc.height();
        if (expect_min_readable && child_ext < 16) {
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

inline bool read_booth_flags_seh(
    const void* booth,
    uintptr_t vtable_pwbooth,
    uint32_t& out_flags
) noexcept {
    out_flags = 0;
    if (!validate_pwbooth_seh(booth, vtable_pwbooth)) return false;
    __try {
        const auto* b = reinterpret_cast<const uint8_t*>(booth);
        out_flags = *reinterpret_cast<const uint32_t*>(b + off::kBoothFlags);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_flags = 0;
        return false;
    }
}

inline size_t read_dock_ancestor_chain_seh(
    const void* start_dock,
    uintptr_t vtable_pwdock,
    uintptr_t vtable_dock_container,
    DockChainNode* out_chain,
    size_t max_nodes
) noexcept {
    if (!start_dock || !out_chain || max_nodes == 0u || !vtable_pwdock || !vtable_dock_container) {
        return 0u;
    }
    size_t count = 0u;
    const void* cur = start_dock;

    while (cur && count < max_nodes) {
        DockChainNode node{};
        DockOrient o = DockOrient::Vertical;
        uint32_t   f = 0, s = 0;
        if (read_pwdock_info_seh(cur, vtable_pwdock, o, f, s)) {
            node.is_pwdock = true;
            node.orient    = o;
            node.flags     = f;
        } else if (validate_pwview_seh(cur, vtable_dock_container)) {
            node.is_dock_container = true;
        }
        out_chain[count++] = node;
        if (node.is_dock_container || !node.is_pwdock) {
            break;
        }

        BoostSp p_weak{};
        int32_t p_uses = 0;
        if (!read_pwview_parent_weak_seh(cur, p_weak) || !p_weak.px ||
            !read_sp_uses_seh(p_weak.ctrl, p_uses) || p_uses <= 0) {
            break;
        }
        if (p_weak.px == cur) break; // Cycle guard
        cur = p_weak.px;
    }
    return count;
}

inline NestedSplitClassification classify_nested_split_dock_seh(
    const void* dock,
    uintptr_t vtable_pwdock,
    uintptr_t vtable_dock_container
) noexcept {
    DockChainNode chain[kMaxNestingDepth + 4u]{};
    const size_t n = read_dock_ancestor_chain_seh(
        dock, vtable_pwdock, vtable_dock_container, chain, kMaxNestingDepth + 4u);
    return classify_nested_split_chain(chain, n);
}

inline bool is_nested_split_dock_seh(
    const void* dock,
    uintptr_t vtable_pwdock,
    uintptr_t vtable_dock_container
) noexcept {
    return classify_nested_split_dock_seh(dock, vtable_pwdock, vtable_dock_container).is_managed_split;
}

inline BoothSplitHostInfo classify_booth_host_seh(
    const void* booth,
    uintptr_t vtable_pwbooth,
    uintptr_t vtable_pwdock,
    uintptr_t vtable_dock_container,
    void*& out_parent_dock
) noexcept {
    out_parent_dock = nullptr;
    uint32_t bflags = 0u;
    if (!read_booth_flags_seh(booth, vtable_pwbooth, bflags)) {
        return {};
    }
    BoostSp p_weak{};
    int32_t p_uses = 0;
    if (!read_pwview_parent_weak_seh(booth, p_weak) || !p_weak.px ||
        !read_sp_uses_seh(p_weak.ctrl, p_uses) || p_uses <= 0) {
        return {};
    }
    DockChainNode chain[kMaxNestingDepth + 4u]{};
    const size_t n = read_dock_ancestor_chain_seh(
        p_weak.px, vtable_pwdock, vtable_dock_container, chain, kMaxNestingDepth + 4u);
    BoothSplitHostInfo info = classify_booth_split_host(bflags, chain, n);
    if (info.eligible) {
        out_parent_dock = p_weak.px;
    }
    return info;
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
    uint64_t blobs_sanitized_load    = 0;
    uint64_t blobs_sanitized_save    = 0;
    uint64_t splits_restored         = 0;
    uint64_t splits_flattened_off    = 0;
    uint64_t splits_dropped_save     = 0;
    uint64_t divider_lock_blocks     = 0; // Seam hover/press/drag refused by Fix width/height of palette dock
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
    using FnBoothSetCollapse    = void(__fastcall*)(void* booth_this, int32_t new_state);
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
            loaded_persisted_.clear();
        }
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            cached_splits_.clear();
            cached_union_screen_rc_ = {};
        }
        cur_sizewe_            = LoadCursorW(nullptr, MAKEINTRESOURCEW(32644) /* IDC_SIZEWE */);
        cur_sizens_            = LoadCursorW(nullptr, MAKEINTRESOURCEW(32645) /* IDC_SIZENS */);
        last_geom_refresh_ms_  = 0;
        last_empty_probe_ms_   = 0;
        enabled_latch_.store(false, std::memory_order_release);
        has_live_splits_.store(false, std::memory_order_release);
        geom_dirty_.store(csp_base != 0, std::memory_order_release);
        needs_startup_heal_.store(csp_base != 0, std::memory_order_release);
        load_persisted_splits_best_effort();
        initialized_.store(csp_base != 0, std::memory_order_release);
    }

    void shutdown() noexcept {
        initialized_.store(false, std::memory_order_release);
        needs_startup_heal_.store(false, std::memory_order_release);
        enabled_latch_.store(false, std::memory_order_release);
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
            loaded_persisted_.clear();
            post_restore_resync_entries_.clear();
            bottom_expanded_h_.clear();
            post_restore_resync_pending_.store(false, std::memory_order_release);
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

    uint32_t min_pane_width() const noexcept {
        return min_pane_width_.load(std::memory_order_relaxed);
    }

    void set_min_pane_height(uint32_t min_h_px) noexcept {
        const uint32_t clamped = std::clamp(min_h_px, kMinAllowedMinHeightPx, kMaxAllowedMinHeightPx);
        min_pane_height_.store(clamped, std::memory_order_relaxed);
    }

    uint32_t min_pane_height() const noexcept {
        return min_pane_height_.load(std::memory_order_relaxed);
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
        s.blobs_sanitized_load    = st_blobs_sanitized_load_.load(std::memory_order_relaxed);
        s.blobs_sanitized_save    = st_blobs_sanitized_save_.load(std::memory_order_relaxed);
        s.splits_restored         = st_splits_restored_.load(std::memory_order_relaxed);
        s.splits_flattened_off    = st_splits_flattened_off_.load(std::memory_order_relaxed);
        s.splits_dropped_save     = st_splits_dropped_save_.load(std::memory_order_relaxed);
        s.divider_lock_blocks     = st_divider_lock_blocks_.load(std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mu_);
            s.active_split_rows = static_cast<uint64_t>(registry_.size());
        }
        return s;
    }

    void on_settings_changed(bool enabled) noexcept {
        const bool prev_enabled = enabled_latch_.exchange(enabled, std::memory_order_acq_rel);
        if (!enabled) {
            clear_pending();
            abort_active_drag_and_hover(true /* revert in-progress drag widths */);
            if (prev_enabled && initialized_.load(std::memory_order_acquire) && base_) {
                // Issue #115: Snapshot live splits by stable palettekind* keys and cleanly
                // flatten live nested PWDocks back into stock parent columns so Stock Mode
                // and subsequent saves/exits are 100% stock-CSP-valid.
                std::vector<PersistedSplitEntry> snap = snapshot_live_splits_stable();
                if (!snap.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        saved_splits_before_disable_ = snap;
                    }
                    persist_splits_locked_best_effort();
                }
                flatten_all_live_splits_seh();
            }
            {
                std::lock_guard<std::mutex> glk(geom_mu_);
                cached_splits_.clear();
                cached_union_screen_rc_ = {};
            }
            has_live_splits_.store(false, std::memory_order_release);
        } else {
            if (!prev_enabled && initialized_.load(std::memory_order_acquire) && base_) {
                std::vector<PersistedSplitEntry> to_restore;
                bool from_persisted = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    to_restore = saved_splits_before_disable_;
                    if (to_restore.empty() && !loaded_persisted_.empty()) {
                        to_restore = loaded_persisted_;
                        from_persisted = true;
                    }
                }
                if (!to_restore.empty()) {
                    bool allow_restore = true;
                    if (from_persisted) {
                        // Only reconstruct from disk fallback when no live splits already exist in CSP
                        // (prevents double-wrapping on normal Turbo-ON hot-reloads while recovering
                        // splits after a hot-reload or restart that happened in Stock Mode).
                        if (has_any_live_split_docks_seh()) {
                            allow_restore = false;
                        }
                    }
                    if (allow_restore) {
                        reconstruct_persisted_splits_seh(to_restore);
                    }
                    std::lock_guard<std::mutex> lk(mu_);
                    saved_splits_before_disable_.clear();
                }
            }
            geom_dirty_.store(true, std::memory_order_release);
        }
    }

    bool is_enabled() const noexcept {
        return enabled_latch_.load(std::memory_order_acquire);
    }

    bool has_visible_overlay_state() const noexcept {
        return divider_dragging_.load(std::memory_order_acquire) ||
               hover_active_.load(std::memory_order_acquire);
    }

    std::vector<PersistedSplitEntry> loaded_persisted_splits() const {
        std::lock_guard<std::mutex> lk(mu_);
        return loaded_persisted_;
    }

    // Headless test helpers verifying Stock-Mode backup/restore fallback across hot-reloads.
    std::vector<PersistedSplitEntry> test_resolve_disabled_backup_splits() const {
        std::lock_guard<std::mutex> lk(mu_);
        return !saved_splits_before_disable_.empty() ? saved_splits_before_disable_ : loaded_persisted_;
    }

    std::vector<PersistedSplitEntry> test_resolve_enable_restore_splits(bool has_live_splits) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (!saved_splits_before_disable_.empty()) return saved_splits_before_disable_;
        if (!has_live_splits && !loaded_persisted_.empty()) return loaded_persisted_;
        return {};
    }

    void test_persist_splits_best_effort() noexcept {
        persist_splits_locked_best_effort();
    }

    bool has_pending_split() const noexcept {
        std::lock_guard<std::mutex> lk(mu_);
        return pending_.active;
    }

    bool is_dragging_divider() const noexcept {
        return divider_dragging_.load(std::memory_order_acquire);
    }

    // Live CSP "Fix width / Fix height of palette dock" state. Read straight from CSP's globals on
    // every query (no caching), so toggling the menu item locks/unlocks sub-divided seams immediately.
    PaletteDockLockState palette_dock_lock_state() const noexcept {
        const uint32_t ovr = lock_override_for_test_.load(std::memory_order_acquire);
        if ((ovr & 0x80000000u) != 0u) {
            return decode_palette_dock_lock(static_cast<int32_t>(ovr & 1u), static_cast<int32_t>((ovr >> 1) & 1u));
        }
        const uintptr_t b = base_;
        if (!b) return {};
        int32_t raw_w = 0;
        int32_t raw_h = 0;
        if (!seh::read_i32_seh(reinterpret_cast<const void*>(b + rva::kGlobalFixDockWidth), raw_w)) raw_w = 0;
        if (!seh::read_i32_seh(reinterpret_cast<const void*>(b + rva::kGlobalFixDockHeight), raw_h)) raw_h = 0;
        return decode_palette_dock_lock(raw_w, raw_h);
    }

    bool is_divider_orient_locked(DockOrient orient) const noexcept {
        return is_split_divider_locked(orient, palette_dock_lock_state());
    }

    void set_palette_dock_lock_for_test(bool fix_width, bool fix_height) noexcept {
        lock_override_for_test_.store(0x80000000u | (fix_width ? 1u : 0u) | (fix_height ? 2u : 0u),
                                      std::memory_order_release);
    }

    void clear_palette_dock_lock_for_test() noexcept {
        lock_override_for_test_.store(0u, std::memory_order_release);
    }

    // Queried by BOTH iat_SetClassLongPtrW(GCLP_HCURSOR) and iat_SetCursor via
    // resolve_overlay_desired_cursor() so CSP never stomps IDC_SIZEWE / IDC_SIZENS
    // back to IDC_ARROW while hovering or dragging any horizontal or vertical split divider.
    HCURSOR desired_cursor_for_hwnd(HWND hwnd, const POINT* opt_spt = nullptr) const noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !enabled_latch_.load(std::memory_order_acquire)) {
            return nullptr;
        }

        if (divider_dragging_.load(std::memory_order_acquire)) {
            HWND dh = drag_host_hwnd_.load(std::memory_order_acquire);
            if (dh && (!hwnd || hwnd == dh || IsChild(dh, hwnd))) {
                const DockOrient d_ori = static_cast<DockOrient>(drag_orient_.load(std::memory_order_acquire));
                if (is_divider_orient_locked(d_ori)) return nullptr;
                return get_cursor_for_orient(d_ori);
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

        HWND       best_host  = nullptr;
        DockOrient best_ori   = DockOrient::Horizontal;
        int32_t    best_dist  = INT32_MAX;
        uint32_t   best_depth = 0u;
        const PaletteDockLockState lock = palette_dock_lock_state();
        {
            std::lock_guard<std::mutex> glk(geom_mu_);
            if (!cached_union_screen_rc_.contains(spt.x, spt.y)) {
                return nullptr;
            }
            for (const auto& g : cached_splits_) {
                if (!g.host_hwnd || g.pane_count < 2u) continue;
                // Fix width/height of palette dock: locked seams show CSP's normal cursor, never a resize one.
                if (is_split_divider_locked(g.orient, lock)) continue;
                if (hwnd && hwnd != g.host_hwnd && !IsChild(g.host_hwnd, hwnd)) continue;
                if (!g.dock_screen_rc.contains(spt.x, spt.y)) continue;
                const int32_t hh = std::clamp<int32_t>(g.half_hit_px, kMinDividerHalfHitPx, kMaxDividerHalfHitPx);
                const bool is_horiz = (g.orient == DockOrient::Horizontal);
                for (uint32_t i = 0; i + 1u < g.pane_count; ++i) {
                    const RectI& a_rc = g.pane_screen_rcs[i];
                    const RectI& b_rc = g.pane_screen_rcs[i + 1u];
                    if (a_rc.empty() || b_rc.empty()) continue;
                    const int32_t seam = is_horiz ? ((a_rc.right + b_rc.left) / 2)
                                                  : ((a_rc.bottom + b_rc.top) / 2);
                    const int32_t dist = is_horiz ? std::abs(spt.x - seam)
                                                  : std::abs(spt.y - seam);
                    if (dist <= hh &&
                        (!best_host || dist < best_dist || (dist == best_dist && g.depth > best_depth))) {
                        best_dist  = dist;
                        best_depth = g.depth;
                        best_host  = g.host_hwnd;
                        best_ori   = g.orient;
                    }
                }
            }
        }

        if (best_host && is_cursor_on_host(best_host, spt)) {
            return get_cursor_for_orient(best_ori);
        }
        return nullptr;
    }

    // Native mouse, Windows Ink (WM_POINTER*), and Wintab (WT_PACKET) hover & drag
    // handler for both horizontal-split (vertical seam) and vertical-split (horizontal seam)
    // dividers (invoked from detour_pretranslate_msg).
    bool handle_pretranslate_msg(MSG* msg, bool enabled) noexcept {
        if (!msg || !enabled || !enabled_latch_.load(std::memory_order_acquire) ||
            !initialized_.load(std::memory_order_acquire) || !base_ ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::DocksLayout)) {
            if (divider_dragging_.load(std::memory_order_relaxed) ||
                hover_active_.load(std::memory_order_relaxed)) {
                abort_active_drag_and_hover(false);
            }
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::DocksLayout, "vpanel_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, enabled);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(MSG* msg, bool enabled) noexcept {

        const UINT m = msg->message;

        // 1. Active divider drag takes strict priority until release/cancel.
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
                // Fix width/height switched on while a seam drag was live: put the widths back.
                if (is_divider_orient_locked(drag_session_.orient())) {
                    st_divider_lock_blocks_.fetch_add(1, std::memory_order_relaxed);
                    finish_divider_drag_ui_thread(true /* cancel & revert */);
                    return false;
                }
                POINT spt{};
                if (!GetCursorPos(&spt)) spt = msg->pt;
                const int32_t drag_coord = (drag_session_.orient() == DockOrient::Vertical) ? spt.y : spt.x;
                update_divider_drag_ui_thread(drag_coord);
                if (HCURSOR cur = get_cursor_for_orient(drag_session_.orient())) {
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
            m == WM_DISPLAYCHANGE || m == 0x02E0u /*WM_DPICHANGED*/ ||
            m == WM_LBUTTONUP || m == 0x0247u /*WM_POINTERUP*/) {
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
        } else {
            // One-shot deferred post-window-layout ratio resync after ApplyWorkspace: if the main window
            // settled/maximized after ApplyWorkspace, re-apply saved ratios top-down so narrow panes
            // like Tool (palettekindtool) keep their exact saved width & layout mode.
            if (post_restore_resync_pending_.load(std::memory_order_acquire) &&
                post_restore_resync_stamp_ms_ > 0ULL &&
                (now_ms - post_restore_resync_stamp_ms_) >= 350ULL) {
                post_restore_resync_pending_.store(false, std::memory_order_release);
                run_post_restore_resync_seh();
            }
            if (is_down || geom_dirty_.load(std::memory_order_acquire) ||
                (now_ms - last_geom_refresh_ms_) >= 2500ULL) {
                refresh_live_split_geometries_ui_thread(false);
                if (!has_live_splits_.load(std::memory_order_acquire)) {
                    if (hover_active_.load(std::memory_order_relaxed)) {
                        clear_divider_hover_ui_thread();
                    }
                    return false;
                }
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
                hover_hit_.orient != hit.orient ||
                hover_hit_.seam_x != hit.seam_x ||
                hover_hit_.seam_y != hit.seam_y ||
                hover_host_ != hit_geom.host_hwnd;

            if (entered_or_changed) {
                if (hover_active_.load(std::memory_order_relaxed)) {
                    invalidate_divider_strip(hover_host_, hover_strip_client_rc_);
                }
                hover_hit_  = hit;
                hover_host_ = hit_geom.host_hwnd;
                const int32_t seam_screen = (hit.orient == DockOrient::Vertical) ? hit.seam_y : hit.seam_x;
                hover_strip_client_rc_ = compute_divider_client_strip(hit_geom, seam_screen);
                publish_hover_overlay_atomics(hit_geom.host_hwnd, hit.orient, hover_strip_client_rc_);
                hover_active_.store(true, std::memory_order_release);

                st_divider_hover_hits_.fetch_add(1, std::memory_order_relaxed);
                invalidate_divider_strip(hover_host_, hover_strip_client_rc_);
            }

            if (HCURSOR cur = get_cursor_for_orient(hit.orient)) {
                apply_hover_cursor(is_wintab_pkt ? hit_geom.host_hwnd : msg->hwnd, cur);
                if (GetCursor() != cur) SetCursor(cur);
            }
            return true;
        }

        if (is_down) {
            const int32_t start_coord = (hit.orient == DockOrient::Vertical) ? spt.y : spt.x;
            return begin_divider_drag_ui_thread(hit_geom, hit, start_coord);
        }
        return false;
    }

    // Optional native-themed hover/active seam highlight (vertical or horizontal; 0 cost at rest!).
    bool needs_overlay_in_rect(HWND blit_hwnd, const RECT* blit_rc, bool enabled) const noexcept {
        if (!enabled || !blit_hwnd || !initialized_.load(std::memory_order_acquire) ||
            !enabled_latch_.load(std::memory_order_acquire)) {
            return false;
        }
        const bool active = divider_dragging_.load(std::memory_order_acquire) ||
                            hover_active_.load(std::memory_order_acquire);
        if (!active) return false;
        HWND h = hover_host_hwnd_.load(std::memory_order_acquire);
        if (blit_hwnd != h) return false;
        if (is_divider_orient_locked(static_cast<DockOrient>(hover_orient_.load(std::memory_order_relaxed)))) {
            return false;
        }
        const int32_t l = hover_client_left_.load(std::memory_order_relaxed);
        const int32_t t = hover_client_top_.load(std::memory_order_relaxed);
        const int32_t r = hover_client_right_.load(std::memory_order_relaxed);
        const int32_t b = hover_client_bottom_.load(std::memory_order_relaxed);
        if (r <= l || b <= t) return false;
        if (!blit_rc) return true;
        return blit_rc->left < r && blit_rc->right > l &&
               blit_rc->top  < b && blit_rc->bottom > t;
    }

    void draw_divider_overlay(HDC hdc, HWND blit_hwnd, const RECT* blit_rc, bool enabled) const noexcept {
        if (!hdc || !needs_overlay_in_rect(blit_hwnd, blit_rc, enabled)) return;
        const bool is_drag    = divider_dragging_.load(std::memory_order_acquire);
        const DockOrient ori  = static_cast<DockOrient>(hover_orient_.load(std::memory_order_relaxed));
        const int32_t l       = hover_client_left_.load(std::memory_order_relaxed);
        const int32_t t       = hover_client_top_.load(std::memory_order_relaxed);
        const int32_t r       = hover_client_right_.load(std::memory_order_relaxed);
        const int32_t b       = hover_client_bottom_.load(std::memory_order_relaxed);
        if (r <= l || b <= t) return;

        const VerticalDockThemeMetrics tm = build_theme_metrics(
            query_csp_theme(reinterpret_cast<const uint8_t*>(base_)), 1.0f);
        const COLORREF col = resolve_divider_theme_color(tm, true, is_drag);
        RECT bar{};
        if (ori == DockOrient::Vertical) {
            const int32_t cy = (t + b) / 2;
            bar = { l, cy - 1, r, cy + (is_drag ? 2 : 1) };
        } else {
            const int32_t cx = (l + r) / 2;
            bar = { cx - 1, t, cx + (is_drag ? 2 : 1), b };
        }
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
        if (!enabled || !enabled_latch_.load(std::memory_order_acquire) ||
            !initialized_.load(std::memory_order_acquire) || !booth_this || !drop_evt ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::DocksLayout)) {
            if (!enabled) clear_pending();
            return orig_fn(booth_this, drop_evt);
        }

        // Fast-path event ID filter (zero overhead for non-drop events).
        if (!is_drop_view_event_seh(drop_evt)) {
            return orig_fn(booth_this, drop_evt);
        }

        ScopedBusyOp busy(BusyOpBit::WorkspaceApply);
        try {
            return on_booth_drop_view_impl(orig_fn, booth_this, drop_evt, enabled);
        } catch (...) {
            clear_pending();
            return orig_fn(booth_this, drop_evt);
        }
    }

    int32_t on_booth_drop_view_impl(
        FnBoothOnDropView orig_fn,
        void* booth_this,
        void* drop_evt,
        bool enabled
    ) {

        st_hittest_calls_.fetch_add(1, std::memory_order_relaxed);

        // Classify target booth & its parent dock chain: accepts side columns
        // (PWDockContainer -> Vertical PWDock), bottom/center vertical dock
        // (OuterHorizShell -> CenterVertShell 0x1A3 -> docked PWBooth), AND any
        // managed nested Horizontal or Vertical split dock (depth <= kMaxNestingDepth).
        // Strictly excludes main-window shell docks, Command Bar (0x140), and floating windows (0xC0).
        void* parent_dock_px = nullptr;
        const BoothSplitHostInfo host = seh::classify_booth_host_seh(
            booth_this, vtable_pwbooth_, vtable_pwdock_, vtable_dock_container_, parent_dock_px);
        if (!host.eligible || !parent_dock_px) {
            return orig_fn(booth_this, drop_evt);
        }

        DockOrient parent_orient = host.parent_orient;
        uint32_t   parent_flags  = 0;
        uint32_t   parent_slots  = 0;
        if (!seh::read_pwdock_info_seh(parent_dock_px, vtable_pwdock_, parent_orient, parent_flags, parent_slots)) {
            return orig_fn(booth_this, drop_evt);
        }

        // Determine which axes this booth may split along:
        //   - Top-level SideColumn or BottomDock (Vertical host): Left/Right creates a Horizontal split.
        //   - Managed Horizontal split: Left/Right inserts into the row (up to kMaxSplitPanesPerRow);
        //     Top/Bottom creates a nested Vertical sub-split (up to kMaxNestingDepth).
        //   - Managed Vertical nested sub-split: Top/Bottom inserts into the sub-column;
        //     Left/Right creates a nested Horizontal sub-split (up to kMaxNestingDepth).
        const bool allow_lr = (host.parent_is_nested_split && parent_orient == DockOrient::Horizontal)
            ? (parent_slots < kMaxSplitPanesPerRow)
            : (host.nesting_depth < kMaxNestingDepth);
        const bool allow_tb = host.parent_is_nested_split &&
            ((parent_orient == DockOrient::Vertical)
                ? (parent_slots < kMaxSplitPanesPerRow)
                : (host.nesting_depth < kMaxNestingDepth));

        HitTestEvalOut eval{};
        DropZoneConfig dz_cfg{};
        dz_cfg.min_pane_width_px        = static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
        dz_cfg.min_pane_height_px       = static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed));
        dz_cfg.allow_vertical_sub_split = allow_tb;
        dz_cfg.existing_panes_in_col    = (host.parent_is_nested_split && parent_orient == DockOrient::Vertical)
            ? std::max<uint32_t>(1u, parent_slots) : 1u;

        const uint32_t existing_in_row = (host.parent_is_nested_split && parent_orient == DockOrient::Horizontal)
            ? std::max<uint32_t>(1u, parent_slots) : 1u;
        const bool handled = eval_and_pack_drop_view_seh(
            booth_this, drop_evt, dz_cfg, existing_in_row,
            allow_lr, allow_tb, host.parent_is_nested_split, parent_orient, eval);

        if (handled) {
            SplitEdge edge = SplitEdge::Left;
            bool is_split_hit = false;
            switch (eval.hit.zone) {
                case DropZoneKind::LeftSplit:  edge = SplitEdge::Left;   is_split_hit = true; break;
                case DropZoneKind::RightSplit: edge = SplitEdge::Right;  is_split_hit = true; break;
                case DropZoneKind::TopEdge:    edge = SplitEdge::Top;    is_split_hit = allow_tb; break;
                case DropZoneKind::BottomEdge: edge = SplitEdge::Bottom; is_split_hit = allow_tb; break;
                default: break;
            }
            if (is_split_hit) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    pending_.active       = true;
                    pending_.target_booth = booth_this;
                    pending_.parent_dock  = parent_dock_px;
                    pending_.dragged_view = eval.dragged_view_px;
                    pending_.edge         = edge;
                    pending_.side         = split_edge_is_before(edge) ? SplitSide::Left : SplitSide::Right;
                    pending_.host_kind    = host.host_kind;
                    pending_.marker_type  = eval.hit.marker_type;
                    pending_.tick_ms      = GetTickCount64();
                }
                st_hittest_lr_hits_.fetch_add(1, std::memory_order_relaxed);
                return 1;
            }
        }

        // Cursor moved out of split strip -> clear stale pending split for this booth.
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (pending_.active && pending_.target_booth == booth_this) {
                pending_ = {};
            }
        }
        // On the reserved outer perpendicular rim of a nested split pane, return 0 so the
        // enclosing parent PWDock's edge check (0x1C70920) can still accept full-span inserts.
        if (eval.hit.passthrough_to_parent) {
            return 0;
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
        //   (2) collapse any pre-existing split row/sub-column left with 1 pane cleanly,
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

        if (!enabled || !enabled_latch_.load(std::memory_order_acquire)) {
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

        // Read drop result fields under SEH to match our pending split (L/R/T/B).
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
            const bool is_valid_split_marker =
                (res_marker == static_cast<int32_t>(DropMarkerType::LeftVertical) ||
                 res_marker == static_cast<int32_t>(DropMarkerType::RightVertical) ||
                 res_marker == static_cast<int32_t>(DropMarkerType::HorizontalBar) ||
                 res_marker == static_cast<int32_t>(DropMarkerType::BottomHorizBar));
            if (pending_.active &&
                res_kind == static_cast<int32_t>(DropActionKind::TabMerge) &&
                is_valid_split_marker &&
                res_marker == static_cast<int32_t>(pending_.marker_type) &&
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
            // PWDock::OnChildRemoved fired mid-drop NEVER removes split_dock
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

        // Execute native PWDock (Horizontal OR nested Vertical) split creation or append
        // inside SEH with deferred-reconciliation guard.
        SplitExecOutcome exec{};
        const DockOrient split_orient = split_edge_orient(matched.edge);
        const int32_t min_ext = (split_orient == DockOrient::Vertical)
            ? static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed))
            : static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
        bool ok = false;
        {
            ScopedDeferredReconcile defer_guard(this);
            ok = execute_panel_split_seh(
                source_booth, dragged_view_byval, matched.target_booth, matched.edge, min_ext, exec);

            if (!ok && !exec.consumed_dragged_sp) {
                orig_fn(source_booth, dragged_view_byval, drag_rect, drop_result_raw);
            }
        }

        if (!ok) {
            if (source_was_in_split && dragged_px_watch) {
                run_self_heal_pass(dragged_px_watch);
            }
            return;
        }

        // Update registry (supporting both flat inserts and recursive nested subdivisions).
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (exec.parent_dock_id != 0 && matched.host_kind == SplitHostKind::SideColumn) {
                last_parent_dock_id_ = exec.parent_dock_id;
            }
            if (exec.created_new_split) {
                if (registry_.is_tracked(exec.parent_dock_id)) {
                    registry_.subdivide_pane(
                        exec.parent_dock_id, exec.target_booth_id,
                        exec.split_dock_id, exec.dropped_booth_id,
                        matched.edge, min_ext);
                } else {
                    const uint64_t first_id  = split_edge_is_before(matched.edge) ? exec.dropped_booth_id : exec.target_booth_id;
                    const uint64_t second_id = split_edge_is_before(matched.edge) ? exec.target_booth_id  : exec.dropped_booth_id;
                    registry_.create_split(
                        exec.split_dock_id, exec.parent_dock_id,
                        first_id, second_id, min_ext, {}, split_orient, matched.host_kind);
                }
            } else {
                registry_.insert_pane_into_split_edge(
                    exec.split_dock_id, exec.target_booth_id, exec.dropped_booth_id, matched.edge, min_ext);
            }
        }
        if (exec.created_new_split) {
            st_splits_created_.fetch_add(1, std::memory_order_relaxed);
        } else {
            st_splits_appended_.fetch_add(1, std::memory_order_relaxed);
        }

        // Verify source split (if different and not already drained) and guard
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

        if (!initialized_.load(std::memory_order_acquire) || !dock_this ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::DocksLayout)) {
            return;
        }
        ScopedBusyOp busy(BusyOpBit::WorkspaceApply);
        try {
            if (reconstructing_splits_.load(std::memory_order_acquire)) {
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
        } catch (...) {}
    }

    // Hook #171: PWBooth::SetCollapseState (0x1CA7340).
    // Stock CSP cannot collapse a horizontal nested PWDock inside CenterVertShell because
    // SetCollapseState only shrinks the single PWBooth (never the enclosing split dock), leaving
    // CenterVertShell::SyncSlotCurrentSizes reading the old row height and stretching the booth back.
    // Synchronize all leaf booths inside the bottom-hosted root split dock and resize the row + slot!
    void on_booth_set_collapse_state(
        FnBoothSetCollapse orig_fn,
        void* booth,
        int32_t new_state,
        bool enabled
    ) noexcept {
        if (!orig_fn) return;
        static thread_local bool tl_in_group_collapse = false;
        if (tl_in_group_collapse || !enabled || !booth ||
            !initialized_.load(std::memory_order_acquire) || !base_ ||
            reconstructing_splits_.load(std::memory_order_acquire)) {
            orig_fn(booth, new_state);
            return;
        }

        BoostSp root_split_sp{};
        BoostSp center_shell_sp{};
        if (!find_bottom_root_split_for_booth_seh(booth, root_split_sp, center_shell_sp)) {
            orig_fn(booth, new_state);
            return;
        }

        tl_in_group_collapse = true;
        sync_bottom_split_group_collapse_seh(orig_fn, booth, new_state, root_split_sp.px, center_shell_sp.px);
        tl_in_group_collapse = false;

        release_sp_seh(root_split_sp);
        release_sp_seh(center_shell_sp);
    }

    // Issue #115: Load-side workspace sanitizer (called inside detour_apply_workspace
    // BEFORE g_orig_apply_workspace). If the incoming PWData dockplacement blob contains
    // legacy nested PWDocks, flattens it to 100% stock-CSP-valid PWBooth+dockplaces
    // lists so stock CSP never resets the workspace, and stashes the extracted split
    // topology (keyed by stable palettekind* tenants) for restoration right after
    // ApplyWorkspace completes.
    bool prepare_workspace_load_blob(
        const void* pwdata_ptr,
        std::vector<uint8_t>& out_clean_bytes,
        uint32_t& out_extracted_splits
    ) noexcept {
        out_clean_bytes.clear();
        out_extracted_splits = 0u;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_legacy_restore_splits_.clear();
        }
        if (!pwdata_ptr) return false;

        std::vector<uint8_t> raw;
        if (!read_pwdata_bytes(pwdata_ptr, raw) || raw.empty()) {
            return false;
        }

        std::vector<vpanel_codec::ExtractedSplitSpec> extracted;
        std::string embedded_ini;
        bool modified = false;
        if (!vpanel_codec::sanitize_and_extract_dockplacement_blob(
                raw.data(), raw.size(), out_clean_bytes, extracted, modified, &embedded_ini)) {
            out_clean_bytes.clear();
            return false;
        }

        // Prefer exact per-workspace embedded INI v3 metadata if present; otherwise use
        // extracted legacy nested-PWDock split specs (converting old .spws files cleanly).
        std::vector<PersistedSplitEntry> to_restore;
        if (!embedded_ini.empty()) {
            to_restore = deserialize_splits_ini(embedded_ini);
        } else if (!extracted.empty()) {
            to_restore.reserve(extracted.size());
            for (const auto& s : extracted) {
                PersistedSplitEntry pe{};
                pe.row_key    = s.row_key;
                pe.pane_keys  = s.pane_keys;
                pe.ratios     = s.ratios;
                pe.orient     = (s.orient == vpanel_codec::ExtractedOrient::Vertical)
                    ? DockOrient::Vertical : DockOrient::Horizontal;
                pe.parent_key = s.parent_key;
                pe.host_kind  = (s.host_kind == vpanel_codec::ExtractedHostKind::BottomDock)
                    ? SplitHostKind::BottomDock
                    : ((s.host_kind == vpanel_codec::ExtractedHostKind::NestedSplit)
                        ? SplitHostKind::NestedSplit
                        : SplitHostKind::SideColumn);
                pe.outer_extent_px = s.outer_extent_px;
                to_restore.push_back(std::move(pe));
            }
        }

        out_extracted_splits = static_cast<uint32_t>(to_restore.size());
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_legacy_restore_splits_ = std::move(to_restore);
        }
        if (!modified || out_clean_bytes.empty()) {
            out_clean_bytes.clear();
            return false;
        }
        st_blobs_sanitized_load_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Invokes g_orig_apply_workspace with a temporary CSP-allocated PWData containing
    // `clean_bytes` (zero CRT heap mismatch; uses CSP's own PWData::Ctor/Append/Dtor).
    using FnApplyWorkspaceRaw = uint64_t(__fastcall*)(void* ur_app, void* pwdata, int32_t a3, void* a4);
    bool call_apply_workspace_with_sanitized_bytes(
        FnApplyWorkspaceRaw orig_fn,
        void* ur_app,
        const std::vector<uint8_t>& clean_bytes,
        int32_t a3,
        void* a4,
        uint64_t& out_ret
    ) noexcept {
        if (!orig_fn || !base_ || clean_bytes.empty() || clean_bytes.size() > 32u * 1024u * 1024u) {
            return false;
        }
        return call_apply_workspace_with_temp_pwdata_seh(
            orig_fn, ur_app, clean_bytes.data(), static_cast<int32_t>(clean_bytes.size()), a3, a4, out_ret);
    }

    // Issue #115: Save-side workspace sanitizer (called inside detour_save_dock_placement_blob
    // right AFTER g_orig_save_dock_placement_blob). Persists live splits with stable
    // palettekind* keys to csp_turbo_panel_splits.ini (version=3) AND flattens any nested
    // PWDocks out of the serialized PWData blob so Placement\dock and .spws files on disk
    // are always 100% stock-CSP-valid.
    bool on_after_save_dock_placement_blob(void* out_pwdata) noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !base_ || !out_pwdata) {
            return false;
        }
        std::string embedded_ini;
        if (enabled_latch_.load(std::memory_order_acquire)) {
            const auto stable_entries = snapshot_live_splits_stable();
            if (!stable_entries.empty()) {
                embedded_ini = serialize_splits_ini(stable_entries);
            }
            persist_splits_locked_best_effort();
        } else {
            // Preserve the user's splits across Stock Mode / disabled saves and exits (including
            // after a hot-reload or CSP restart while disabled, when saved_splits_before_disable_
            // is empty and the persisted INI copy in loaded_persisted_ is the authoritative backup).
            std::vector<PersistedSplitEntry> saved_copy;
            {
                std::lock_guard<std::mutex> lk(mu_);
                saved_copy = !saved_splits_before_disable_.empty()
                    ? saved_splits_before_disable_
                    : loaded_persisted_;
            }
            if (!saved_copy.empty()) {
                embedded_ini = serialize_splits_ini(saved_copy);
            }
        }

        std::vector<uint8_t> raw;
        if (!read_pwdata_bytes(out_pwdata, raw) || raw.empty()) {
            return false;
        }

        std::vector<uint8_t> clean_bytes;
        bool modified = false;
        if (!vpanel_codec::sanitize_and_stamp_dockplacement_blob(
                raw.data(), raw.size(), embedded_ini, clean_bytes, modified) ||
            !modified || clean_bytes.empty() || clean_bytes.size() > 32u * 1024u * 1024u) {
            return false;
        }

        if (replace_pwdata_bytes_seh(out_pwdata, clean_bytes.data(), static_cast<int32_t>(clean_bytes.size()))) {
            st_blobs_sanitized_save_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // Called on UI thread after URApp::ApplyWorkspace to drop stale pointers
    // from destroyed layouts, restore persisted/legacy splits, and heal orphans.
    void on_workspace_applied() noexcept {
        ScopedBusyOp busy(BusyOpBit::WorkspaceApply);
        try {
            on_workspace_applied_impl();
        } catch (...) {}
    }

    void on_workspace_applied_impl() {
        abort_active_drag_and_hover(false);
        std::vector<PersistedSplitEntry> ws_splits;
        {
            std::lock_guard<std::mutex> lk(mu_);
            pending_ = {};
            last_parent_dock_id_ = 0;
            registry_.clear();
            ws_splits.swap(pending_legacy_restore_splits_);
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
            if (enabled_latch_.load(std::memory_order_acquire)) {
                if (!ws_splits.empty()) {
                    const uint32_t restored = reconstruct_persisted_splits_seh(ws_splits);
                    if (restored > 0u) {
                        persist_splits_locked_best_effort();
                    }
                }
            } else if (!ws_splits.empty()) {
                // Loaded a workspace while Stock Mode / docking is off: stash its splits so
                // re-enabling or saving while disabled does not discard them.
                std::lock_guard<std::mutex> lk(mu_);
                saved_splits_before_disable_ = std::move(ws_splits);
            }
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
        SplitEdge      edge         = SplitEdge::Left;
        SplitHostKind  host_kind    = SplitHostKind::SideColumn;
        DropMarkerType marker_type  = DropMarkerType::None;
        uint64_t       tick_ms      = 0;
    };

    struct HitTestEvalOut {
        DropZoneHit hit{};
        void*       dragged_view_px = nullptr;
    };

    struct SplitExecOutcome {
        bool          consumed_dragged_sp = false;
        bool          created_new_split   = false;
        DockOrient    split_orient        = DockOrient::Horizontal;
        uint64_t      split_dock_id       = 0;
        uint64_t      parent_dock_id      = 0;
        uint64_t      target_booth_id     = 0;
        uint64_t      dropped_booth_id    = 0;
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
        void*    split_docks[64]{};
        uint32_t split_dock_count = 0;
        void*    best_col_dock    = nullptr;
        int32_t  best_col_x       = 0x7FFFFFFF;
    };

    struct LiveSplitGeometry {
        void*      split_dock    = nullptr;
        uint64_t   split_dock_id = 0;
        HWND       host_hwnd     = nullptr;
        DockOrient orient        = DockOrient::Horizontal;
        uint32_t   depth         = 1u;
        RectI      dock_screen_rc{};
        RectI      dock_client_rc{};
        int32_t    half_hit_px   = kDefaultDividerHalfHitPx;
        uint32_t   pane_count    = 0;
        uint64_t   pane_ids[kMaxSplitPanesPerRow]{};
        RectI      pane_screen_rcs[kMaxSplitPanesPerRow]{};
        bool       pane_has_left_dragbar[kMaxSplitPanesPerRow]{};
    };

    HCURSOR get_sizewe_cursor() const noexcept {
        HCURSOR c = cur_sizewe_;
        return c ? c : LoadCursorW(nullptr, MAKEINTRESOURCEW(32644) /* IDC_SIZEWE */);
    }

    HCURSOR get_sizens_cursor() const noexcept {
        HCURSOR c = cur_sizens_;
        return c ? c : LoadCursorW(nullptr, MAKEINTRESOURCEW(32645) /* IDC_SIZENS */);
    }

    HCURSOR get_cursor_for_orient(DockOrient orient) const noexcept {
        return (orient == DockOrient::Vertical) ? get_sizens_cursor() : get_sizewe_cursor();
    }

    static bool is_cursor_on_host(HWND host, POINT screen_pt) noexcept {
        if (!host || !IsWindow(host) || !IsWindowVisible(host) || !IsWindowEnabled(host) || IsIconic(host)) {
            return false;
        }
        HWND top = WindowFromPoint(screen_pt);
        return (top != nullptr) && (top == host || IsChild(host, top));
    }

    static RectI compute_divider_client_strip(const LiveSplitGeometry& geom, int32_t seam_screen_pos) noexcept {
        if (geom.orient == DockOrient::Vertical) {
            const int32_t cy = geom.dock_client_rc.top + (seam_screen_pos - geom.dock_screen_rc.top);
            return RectI{ geom.dock_client_rc.left, cy - 4, geom.dock_client_rc.right, cy + 5 };
        }
        const int32_t cx = geom.dock_client_rc.left + (seam_screen_pos - geom.dock_screen_rc.left);
        return RectI{ cx - 4, geom.dock_client_rc.top, cx + 5, geom.dock_client_rc.bottom };
    }

    void publish_hover_overlay_atomics(HWND host, DockOrient orient, const RectI& strip) noexcept {
        hover_host_hwnd_.store(host, std::memory_order_release);
        hover_orient_.store(static_cast<int32_t>(orient), std::memory_order_relaxed);
        hover_client_left_.store(strip.left, std::memory_order_relaxed);
        hover_client_top_.store(strip.top, std::memory_order_relaxed);
        hover_client_right_.store(strip.right, std::memory_order_relaxed);
        hover_client_bottom_.store(strip.bottom, std::memory_order_relaxed);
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
        publish_hover_overlay_atomics(nullptr, DockOrient::Horizontal, {});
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
                drag_orient_.store(static_cast<int32_t>(DockOrient::Horizontal), std::memory_order_release);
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
                dock_flags::is_main_shell_dock_flags(flags) ||
                slots < 2u) {
                return false;
            }
            const NestedSplitClassification nc = seh::classify_nested_split_dock_seh(
                split_dock, vtable_pwdock_, vtable_dock_container_);
            if (!nc.is_managed_split) {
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
            out.orient         = orient;
            out.depth          = nc.nesting_depth;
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
                out.pane_ids[out.pane_count]              = reinterpret_cast<uint64_t>(c.px);
                out.pane_screen_rcs[out.pane_count]       = c_screen;
                bool has_dragbar = false;
                if (nc.root_host_kind == SplitHostKind::BottomDock && orient == DockOrient::Horizontal &&
                    vtable_pwbooth_ && seh::validate_pwview_seh(c.px, vtable_pwbooth_)) {
                    const uint32_t bf = *reinterpret_cast<const uint32_t*>(
                        reinterpret_cast<const uint8_t*>(c.px) + off::kBoothFlags);
                    has_dragbar = (bf & booth_flags::kDockedBottomBit) != 0u;
                }
                out.pane_has_left_dragbar[out.pane_count] = has_dragbar;
                ++out.pane_count;
            }
            return out.pane_count >= 2u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_seh(root_sp);
            out = {};
            return false;
        }
    }

    // Relaxes child SDockSlot::minW (+0x30 for Horizontal splits) or minH (+0x40 for
    // Vertical nested splits) down to <= max_allowed_min_px so neither CSP's native
    // LayoutSolver nor our divider drag handler deadlocks inside narrow/nested splits.
    bool relax_split_dock_min_sizes_seh(
        void* split_dock,
        int32_t max_allowed_min_px,
        uint32_t rec_depth = 0u
    ) const noexcept {
        if (!base_ || !split_dock || !vtable_pwdock_ || max_allowed_min_px < 16 || rec_depth > kMaxNestingDepth) {
            return false;
        }
        __try {
            using FnSLengthGetPx = int32_t(__fastcall*)(const void*);
            using FnSLengthSetPx = void(__fastcall*)(void*, int32_t);

            DockOrient orient = DockOrient::Vertical;
            uint32_t   flags  = 0;
            uint32_t   slots  = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, orient, flags, slots) ||
                dock_flags::is_main_shell_dock_flags(flags) ||
                slots < 2u) {
                return false;
            }

            const auto* db = reinterpret_cast<const uint8_t*>(split_dock);
            const uintptr_t beg = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsBegin);
            const uintptr_t end = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsEnd);
            if (!seh::is_plausible_ptr(reinterpret_cast<const void*>(beg)) || end < beg) {
                return false;
            }

            const size_t min_off = (orient == DockOrient::Vertical) ? off::kSlotMinH : off::kSlotMinW;
            auto fn_get = fn_at<FnSLengthGetPx>(rva::kHelperSLengthGetPx);
            auto fn_set = fn_at<FnSLengthSetPx>(rva::kHelperSLengthSetPx);

            for (uint32_t i = 0; i < slots; ++i) {
                const uintptr_t slot_addr = beg + static_cast<size_t>(i) * off::kSlotSize;
                if (slot_addr + off::kSlotSize > end) break;
                void* min_len = reinterpret_cast<void*>(slot_addr + min_off);
                if (fn_get(min_len) > max_allowed_min_px) {
                    fn_set(min_len, max_allowed_min_px);
                }
                void* child_px = *reinterpret_cast<void* const*>(slot_addr + off::kSlotViewPx);
                if (child_px && seh::validate_pwdock_seh(child_px, vtable_pwdock_)) {
                    relax_split_dock_min_sizes_seh(child_px, max_allowed_min_px, rec_depth + 1u);
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void layout_nested_child_docks_seh(void* view, uint32_t rec_depth = 0u) const noexcept {
        if (!base_ || !view || !vtable_pwdock_ || rec_depth > kMaxNestingDepth) return;
        __try {
            DockOrient o = DockOrient::Vertical;
            uint32_t   f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(view, vtable_pwdock_, o, f, slots) ||
                dock_flags::is_main_shell_dock_flags(f)) {
                return;
            }
            using FnDockVoid = void(__fastcall*)(void*);
            fn_at<FnDockVoid>(rva::kHelperDockLayout)(view);
            for (uint32_t i = 0; i < slots && i < kMaxSplitPanesPerRow; ++i) {
                BoostSp c{};
                if (seh::read_pwdock_slot_sp_seh(view, vtable_pwdock_, i, c) && c.px) {
                    if (seh::validate_pwdock_seh(c.px, vtable_pwdock_)) {
                        layout_nested_child_docks_seh(c.px, rec_depth + 1u);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    // Applies exact pane widths (Horizontal split) or heights (Vertical nested split) live:
    //   1. Sets each visible child rect via PWView::SetRect (vtable+0x40),
    //   2. Recursively reflows any nested child PWDock inside the resized slots,
    //   3. Relaxes SDockSlot::minW/minH <= eff_min_px via SLength::SetPx,
    //   4. Syncs SDockSlot::curW/curH via PWDock::SyncSlotCurrentSizes,
    //   5. On final_commit, refreshes child hit-insets via PWDock::OnHitInsetChanged,
    //   6. Invalidates split_dock + host HWND.
    bool apply_split_sizes_live_seh(
        void* split_dock,
        HWND host_hwnd,
        DockOrient expected_orient,
        const uint64_t* pane_ids,
        const int32_t* target_sizes,
        uint32_t pane_count,
        int32_t eff_min_px,
        bool final_commit,
        RectI* out_dock_screen,
        RectI* out_dock_client,
        RectI* out_pane_screens
    ) noexcept {
        if (!base_ || !split_dock || !pane_ids || !target_sizes ||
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
                orient != expected_orient ||
                dock_flags::is_main_shell_dock_flags(flags) ||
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

            const bool is_horiz = (orient == DockOrient::Horizontal);
            const int32_t dock_ext = is_horiz ? dock_local.width() : dock_local.height();
            int32_t applied[kMaxSplitPanesPerRow]{};
            int32_t used = 0;
            for (uint32_t k = 0; k < pane_count; ++k) {
                if (k + 1u == pane_count) {
                    applied[k] = std::max<int32_t>(1, dock_ext - used);
                } else {
                    const int32_t max_here = std::max<int32_t>(1, dock_ext - used - static_cast<int32_t>(pane_count - 1u - k));
                    applied[k] = std::clamp<int32_t>(target_sizes[k], 1, max_here);
                    used += applied[k];
                }
            }

            const auto* db = reinterpret_cast<const uint8_t*>(split_dock);
            const uintptr_t slots_beg = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsBegin);
            const uintptr_t slots_end = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsEnd);
            auto fn_get_px = fn_at<FnSLengthGetPx>(rva::kHelperSLengthGetPx);
            auto fn_set_px = fn_at<FnSLengthSetPx>(rva::kHelperSLengthSetPx);
            const size_t min_off = is_horiz ? off::kSlotMinW : off::kSlotMinH;

            int32_t pos = is_horiz ? dock_local.left : dock_local.top;
            for (uint32_t k = 0; k < pane_count; ++k) {
                const RectI rc = is_horiz
                    ? RectI{ pos, dock_local.top, pos + applied[k], dock_local.bottom }
                    : RectI{ dock_local.left, pos, dock_local.right, pos + applied[k] };
                void** cvt = *reinterpret_cast<void***>(vis_views[k]);
                reinterpret_cast<FnSetRect>(cvt[off::kViewVslotSetRect / sizeof(void*)])(vis_views[k], &rc);
                pos += applied[k];

                if (seh::validate_pwdock_seh(vis_views[k], vtable_pwdock_)) {
                    layout_nested_child_docks_seh(vis_views[k], 1u);
                }

                if (eff_min_px >= 16 && seh::is_plausible_ptr(reinterpret_cast<const void*>(slots_beg))) {
                    const uintptr_t slot_addr = slots_beg + static_cast<size_t>(vis_slot_indices[k]) * off::kSlotSize;
                    if (slot_addr + off::kSlotSize <= slots_end) {
                        void* min_len = reinterpret_cast<void*>(slot_addr + min_off);
                        if (fn_get_px(min_len) > eff_min_px) {
                            fn_set_px(min_len, eff_min_px);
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
                if (enabled_latch_.load(std::memory_order_acquire)) {
                    DockOrient sd_o = DockOrient::Vertical;
                    uint32_t   sd_f = 0u, sd_slots = 0u;
                    if (seh::read_pwdock_info_seh(snap.split_docks[i], vtable_pwdock_, sd_o, sd_f, sd_slots) &&
                        (sd_f & dock_flags::kBottomCollapsibleBoothHost) == 0u) {
                        const bool is_bottom_managed =
                            is_dock_rooted_in_bottom_shell_seh(snap.split_docks[i]);
                        if (is_bottom_managed) {
                            upgrade_bottom_split_collapse_flags_seh(snap.split_docks[i], sd_f);
                        }
                    }
                }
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

        bool     found      = false;
        int32_t  best_dist  = INT32_MAX;
        uint32_t best_depth = 0u;
        const PaletteDockLockState lock = palette_dock_lock_state();
        bool     lock_refused = false;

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
            const VerticalDividerHit raw_h = hit_test_split_divider(
                g.dock_screen_rc, pane_rcs, g.orient, screen_pt.x, screen_pt.y, g.half_hit_px, g.split_dock_id);
            // Fix width/height of palette dock: a locked seam is inert, exactly like CSP's own
            // separators (0x1C7BCF6 / 0x1C7BEE9), so CSP keeps the click and shows its normal cursor.
            const VerticalDividerHit h = gate_divider_hit_by_lock(raw_h, lock);
            if (raw_h.hit && !h.hit) lock_refused = true;
            if (h.hit && is_cursor_on_host(g.host_hwnd, screen_pt)) {
                // Do not steal clicks on the right pane's left-edge PWBoothDragBar collapse chevron!
                if (g.orient == DockOrient::Horizontal &&
                    h.divider_index + 1u < g.pane_count &&
                    g.pane_has_left_dragbar[h.divider_index + 1u] &&
                    screen_pt.x > h.seam_x + 1) {
                    continue;
                }
                if (!found || h.perp_dist < best_dist || (h.perp_dist == best_dist && g.depth > best_depth)) {
                    found      = true;
                    best_dist  = h.perp_dist;
                    best_depth = g.depth;
                    out_geom   = g;
                    out_hit    = h;
                }
            }
        }
        if (!found && lock_refused) {
            st_divider_lock_blocks_.fetch_add(1, std::memory_order_relaxed);
        }
        return found;
    }

    bool begin_divider_drag_ui_thread(
        const LiveSplitGeometry& geom,
        const VerticalDividerHit& hit,
        int32_t start_screen_pos
    ) noexcept {
        if (!geom.split_dock || !geom.host_hwnd || !IsWindow(geom.host_hwnd) || geom.pane_count < 2u) {
            return false;
        }
        if (is_divider_orient_locked(geom.orient)) {
            st_divider_lock_blocks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        BoostSp pinned_sp{};
        if (!get_shared_self_seh(geom.split_dock, pinned_sp)) {
            return false;
        }

        const bool is_horiz = (geom.orient == DockOrient::Horizontal);
        std::vector<uint64_t> pane_ids;
        std::vector<int32_t>  init_sizes;
        pane_ids.reserve(geom.pane_count);
        init_sizes.reserve(geom.pane_count);
        for (uint32_t k = 0; k < geom.pane_count; ++k) {
            pane_ids.push_back(geom.pane_ids[k]);
            const int32_t ext = is_horiz ? geom.pane_screen_rcs[k].width() : geom.pane_screen_rcs[k].height();
            init_sizes.push_back(std::max<int32_t>(1, ext));
        }

        const int32_t cfg_min = is_horiz
            ? static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed))
            : static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed));
        if (!drag_session_.begin(geom.split_dock_id, hit.divider_index, start_screen_pos,
                                 pane_ids, init_sizes, cfg_min, {}, geom.orient)) {
            release_sp_seh(pinned_sp);
            return false;
        }

        drag_dock_sp_  = pinned_sp;
        drag_host_     = geom.host_hwnd;
        drag_geom_     = geom;
        drag_captured_ = true;
        divider_dragging_.store(true, std::memory_order_release);
        drag_host_hwnd_.store(geom.host_hwnd, std::memory_order_release);
        drag_orient_.store(static_cast<int32_t>(geom.orient), std::memory_order_release);

        hover_hit_  = hit;
        hover_host_ = geom.host_hwnd;
        const int32_t seam_pos = is_horiz ? hit.seam_x : hit.seam_y;
        hover_strip_client_rc_ = compute_divider_client_strip(geom, seam_pos);
        publish_hover_overlay_atomics(geom.host_hwnd, geom.orient, hover_strip_client_rc_);
        hover_active_.store(true, std::memory_order_release);

        SetCapture(geom.host_hwnd);
        if (HCURSOR cur = get_cursor_for_orient(geom.orient)) {
            apply_hover_cursor(geom.host_hwnd, cur);
            if (GetCursor() != cur) SetCursor(cur);
        }
        invalidate_divider_strip(geom.host_hwnd, hover_strip_client_rc_);
        st_divider_drags_started_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void update_divider_drag_ui_thread(int32_t cur_screen_pos) noexcept {
        if (!drag_session_.active() || !drag_dock_sp_.px) return;
        std::vector<int32_t> new_sizes;
        int32_t actual_delta = 0;
        if (!drag_session_.update(cur_screen_pos, new_sizes, &actual_delta)) {
            return;
        }
        (void)actual_delta;

        RectI new_dock_screen{};
        RectI new_dock_client{};
        RectI new_pane_screens[kMaxSplitPanesPerRow]{};
        const uint32_t count = static_cast<uint32_t>(std::min<size_t>(new_sizes.size(), kMaxSplitPanesPerRow));
        const DockOrient ori = drag_session_.orient();

        if (!apply_split_sizes_live_seh(
                drag_dock_sp_.px,
                drag_host_,
                ori,
                drag_session_.pane_ids().data(),
                new_sizes.data(),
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
            const int32_t new_seam = (ori == DockOrient::Vertical)
                ? ((drag_geom_.pane_screen_rcs[di].bottom + drag_geom_.pane_screen_rcs[di + 1u].top) / 2)
                : ((drag_geom_.pane_screen_rcs[di].right  + drag_geom_.pane_screen_rcs[di + 1u].left) / 2);
            if (ori == DockOrient::Vertical) hover_hit_.seam_y = new_seam;
            else                             hover_hit_.seam_x = new_seam;
            hover_strip_client_rc_ = compute_divider_client_strip(drag_geom_, new_seam);
            publish_hover_overlay_atomics(drag_host_, ori, hover_strip_client_rc_);
            invalidate_divider_strip(drag_host_, prev_strip);
            invalidate_divider_strip(drag_host_, hover_strip_client_rc_);
        }

        // Keep cached_splits_ live during drag so desired_cursor_for_hwnd tracks seam smoothly.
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
        const DockOrient            ori       = drag_session_.orient();
        const bool                  moved     = drag_session_.moved();
        const int32_t               eff_min   = drag_session_.effective_min_width();
        const std::vector<uint64_t> pane_ids  = drag_session_.pane_ids();
        const std::vector<int32_t>  final_sz  = cancel_revert
            ? drag_session_.initial_widths()
            : drag_session_.current_widths();
        HWND host = drag_host_;

        if (drag_dock_sp_.px && base_ && pane_ids.size() >= 2u && pane_ids.size() == final_sz.size()) {
            const uint32_t count = static_cast<uint32_t>(std::min<size_t>(pane_ids.size(), kMaxSplitPanesPerRow));
            apply_split_sizes_live_seh(
                drag_dock_sp_.px,
                host,
                ori,
                pane_ids.data(),
                final_sz.data(),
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
        drag_orient_.store(static_cast<int32_t>(DockOrient::Horizontal), std::memory_order_release);

        clear_divider_hover_ui_thread();

        if (cancel_revert) {
            st_divider_drags_canceled_.fetch_add(1, std::memory_order_relaxed);
        } else {
            st_divider_drags_completed_.fetch_add(1, std::memory_order_relaxed);
            if (moved && sid != 0 && pane_ids.size() >= 2u && pane_ids.size() == final_sz.size()) {
                bool updated = false;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!registry_.is_tracked(sid)) {
                        const int32_t mw = (ori == DockOrient::Vertical)
                            ? static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed))
                            : static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
                        registry_.create_split(sid, last_parent_dock_id_, pane_ids[0], pane_ids[1], mw, {}, ori);
                        for (size_t pi = 2; pi < pane_ids.size(); ++pi) {
                            registry_.insert_pane_into_split(sid, pane_ids[pi - 1], pane_ids[pi], SplitSide::Right, mw);
                        }
                    }
                    updated = registry_.update_pane_ratios(sid, pane_ids, final_sz);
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

    void relayout_ancestor_docks_seh(void* start_dock) const noexcept {
        if (!base_ || !start_dock || !vtable_pwdock_) return;
        BoostSp cur_sp{};
        if (!get_shared_self_seh(start_dock, cur_sp)) return;

        using FnDockVoid     = void(__fastcall*)(void*);
        using FnDockUpdateMM = void(__fastcall*)(void*, int32_t);
        auto fn_icons  = fn_at<FnDockVoid>(rva::kHelperDockUpdateIcons);
        auto fn_minmax = fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax);
        auto fn_layout = fn_at<FnDockVoid>(rva::kHelperDockLayout);

        for (uint32_t hop = 0; hop < kMaxNestingDepth + 3u && cur_sp.px; ++hop) {
            DockOrient o = DockOrient::Vertical;
            uint32_t   f = 0, s = 0;
            if (!seh::read_pwdock_info_seh(cur_sp.px, vtable_pwdock_, o, f, s)) {
                break;
            }
            // Stop before outer shell horizontal/vertical window frames; still lay out
            // nested split docks, side palette columns, and CenterVertShell (0x1A3).
            if (dock_flags::is_main_shell_dock_flags(f) &&
                (o != DockOrient::Vertical ||
                 (f & dock_flags::kBottomHostRequiredMask) != dock_flags::kBottomHostRequiredMask)) {
                break;
            }
            __try {
                fn_icons(cur_sp.px);
                fn_minmax(cur_sp.px, 0);
                fn_layout(cur_sp.px);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                break;
            }

            // Once we have laid out a top-level host (SideColumn or CenterVertShell), stop walking up.
            if (dock_flags::is_main_shell_dock_flags(f)) {
                break;
            }
            BoostSp pw{};
            BoostSp next_sp{};
            if (!seh::read_pwview_parent_weak_seh(cur_sp.px, pw) ||
                !seh::lock_weak_ptr_seh(pw, next_sp)) {
                break;
            }
            if (next_sp.px == cur_sp.px) {
                release_sp_seh(next_sp);
                break;
            }
            release_sp_seh(cur_sp);
            cur_sp = next_sp;
        }
        release_sp_seh(cur_sp);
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

        // Defense-in-depth: NEVER collapse any main-shell dock (0x8F/0x109/0x1A3)
        // or floating/command-bar dock (0x0008). Both Horizontal and Vertical managed
        // nested splits (flags 0x000B / 0x010B) are eligible.
        if (dock_flags::is_main_shell_dock_flags(flags) ||
            (flags & dock_flags::kBottomHostRequiredMask) != dock_flags::kBottomHostRequiredMask) {
            std::lock_guard<std::mutex> lk(mu_);
            registry_.erase_group(dock_id);
            return;
        }

        if (slots == 0) {
            void* parent_px = nullptr;
            BoostSp pw{};
            if (seh::read_pwview_parent_weak_seh(dock_this, pw)) {
                parent_px = pw.px;
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (removed_px) {
                    registry_.remove_pane_cascading(dock_id, reinterpret_cast<uint64_t>(removed_px));
                }
                registry_.erase_group(dock_id);
            }
            remove_view_from_parent_seh(dock_this);
            st_splits_emptied_.fetch_add(1, std::memory_order_relaxed);
            if (parent_px && is_tracked_or_structural_split_dock(parent_px)) {
                queue_deferred_reconcile(parent_px, dock_this);
            }
            persist_splits_locked_best_effort();
            return;
        }

        if (slots == 1) {
            uint64_t promoted_child_id  = 0;
            uint64_t flattened_child_id = 0;
            uint64_t parent_dock_id     = 0;
            bool collapsed = false;
            {
                ScopedDeferredReconcile   defer_guard(this);
                ScopedCollapsingDockGuard col_guard(deferred_state(), dock_this);
                collapsed = collapse_single_pane_split_seh(
                    dock_this, promoted_child_id, flattened_child_id, parent_dock_id);
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (removed_px) {
                    registry_.remove_pane_cascading(dock_id, reinterpret_cast<uint64_t>(removed_px));
                } else if (collapsed && parent_dock_id != 0 && promoted_child_id != 0) {
                    if (auto* pg = registry_.find_mut(parent_dock_id)) {
                        for (auto& p : pg->panes) {
                            if (p.pane_id == dock_id) {
                                p.pane_id = promoted_child_id;
                                break;
                            }
                        }
                    }
                    if (auto* cg = registry_.find_mut(promoted_child_id)) {
                        cg->parent_dock_id = parent_dock_id;
                    }
                }
                registry_.erase_group(dock_id);
                if (flattened_child_id != 0) {
                    registry_.erase_group(flattened_child_id);
                }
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
        const DropZoneConfig& base_dz_cfg,
        uint32_t existing_in_row,
        bool allow_lr,
        bool allow_tb,
        bool parent_is_nested_split,
        DockOrient parent_orient,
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

            if (query.drag_kind_flag != 0 || query.tab_only_flag != 0 || !query.dragged_view.px) {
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

            // When nested inside an already-divided split dock, reserve the outer half_w rim
            // on the perpendicular axis so the enclosing dock can still accept full-span inserts,
            // while the inner band unambiguously sub-divides ONLY the target pane.
            DropZoneConfig dz_cfg = base_dz_cfg;
            if (parent_is_nested_split && parent_orient == DockOrient::Horizontal && allow_tb) {
                dz_cfg.outer_vert_rim_px = half_w;
            } else if (parent_is_nested_split && parent_orient == DockOrient::Vertical && allow_lr) {
                dz_cfg.outer_side_rim_px = half_w;
            }

            out_eval.hit = hit_test_panel_drop_zone(
                booth_local, tab_bar_local,
                query.pt_x, query.pt_y,
                dz_cfg, dpi_scale,
                existing_in_row,
                true /* allow_container_expand */,
                half_w);

            const bool is_lr_hit = (out_eval.hit.zone == DropZoneKind::LeftSplit ||
                                    out_eval.hit.zone == DropZoneKind::RightSplit) && allow_lr;
            const bool is_tb_hit = (out_eval.hit.zone == DropZoneKind::TopEdge ||
                                    out_eval.hit.zone == DropZoneKind::BottomEdge) && allow_tb;
            if (!is_lr_hit && !is_tb_hit) {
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

    bool execute_panel_split_seh(
        void* source_booth,
        BoostSp* dragged_view_byval,
        void* target_booth,
        SplitEdge edge,
        int32_t min_pane_ext,
        SplitExecOutcome& out
    ) noexcept {
        BoostSp source_sp{};
        BoostSp target_sp{};
        BoostSp parent_dock_sp{};
        BoostSp grand_dock_sp{};
        BoostSp dropped_booth_sp{};
        BoostSp split_dock_sp{};
        bool    detached_new_booth = false;

        const DockOrient desired_orient = split_edge_orient(edge);
        const bool       insert_before  = split_edge_is_before(edge);
        out.split_orient = desired_orient;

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

            const bool parent_is_managed_split = is_tracked_or_structural_split_dock(parent_dock_sp.px);
            const bool insert_into_existing_parent = parent_is_managed_split && (parent_orient == desired_orient);

            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(target_booth, &target_sp);
            if (!target_sp.px) {
                release_sp_seh(parent_dock_sp);
                release_sp_seh(source_sp);
                return false;
            }

            // Read source DPI & target rect BEFORE detaching any tab.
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

            if (!insert_into_existing_parent) {
                // Case B pre-allocation: create & configure native Horizontal or nested Vertical
                // PWDock(flags=0x000B) BEFORE touching source_booth or detaching any tab!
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
                    split_dock_sp.px, static_cast<int32_t>(desired_orient));
                const bool bottom_rooted = is_dock_rooted_in_bottom_shell_seh(parent_dock_sp.px);
                fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags)(
                    split_dock_sp.px,
                    bottom_rooted ? dock_flags::kNestedBottomSplit : dock_flags::kNestedSplit);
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
            auto fn_sync    = fn_at<FnDockVoid>(rva::kHelperDockSyncSizes);

            if (insert_into_existing_parent) {
                // Case A: Insert directly into an existing same-axis managed split PWDock (H or V).
                out.created_new_split = false;
                out.split_dock_id     = reinterpret_cast<uint64_t>(parent_dock_sp.px);
                BoostSp grand_weak{};
                if (seh::read_pwview_parent_weak_seh(parent_dock_sp.px, grand_weak)) {
                    out.parent_dock_id = reinterpret_cast<uint64_t>(grand_weak.px);
                    seh::lock_weak_ptr_seh(grand_weak, grand_dock_sp);
                }

                // Re-read current slot count AFTER single-tab detach (same-split reorder may
                // have emptied source_booth and shrunk parent_dock_sp's slot array by 1!).
                DockOrient cur_o = desired_orient;
                uint32_t   cur_f = 0;
                uint32_t   cur_slots = parent_slots;
                seh::read_pwdock_info_seh(parent_dock_sp.px, vtable_pwdock_, cur_o, cur_f, cur_slots);

                if (insert_before) {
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
                    const int32_t axis_ext = !cur_row_rc.empty()
                        ? ((desired_orient == DockOrient::Vertical) ? cur_row_rc.height() : cur_row_rc.width())
                        : (min_pane_ext * 2);
                    const int32_t eff_min = compute_effective_drag_min_extent(axis_ext, min_pane_ext, desired_orient);
                    relax_split_dock_min_sizes_seh(parent_dock_sp.px, eff_min);
                }
                relayout_ancestor_docks_seh(parent_dock_sp.px);
            } else {
                // Case B: Insert pre-allocated split_dock (H or V) into parent_dock BEFORE
                // reparenting target_booth so parent_dock NEVER drops to 0 slots.
                {
                    BoostSp a{}, b{}, c{};
                    seh::add_ref_strong_seh(parent_dock_sp, a);
                    seh::add_ref_strong_seh(target_sp, b);
                    seh::add_ref_strong_seh(split_dock_sp, c);
                    fn_insert(&a, &b, &c);
                }

                // Append the two booths in Left-to-Right (or Top-to-Bottom) order into split_dock.
                const BoostSp& first_sp  = insert_before ? dropped_booth_sp : target_sp;
                const BoostSp& second_sp = insert_before ? target_sp        : dropped_booth_sp;

                // Seed equal 50/50 strictly-positive extents before sync.
                const int32_t row_w = row_rc.empty() ? (min_pane_ext * 2 + 4) : std::max<int32_t>(68, row_rc.width());
                const int32_t row_h = row_rc.empty() ? 240                    : std::max<int32_t>(64, row_rc.height());
                RectI pane_rc{};
                if (desired_orient == DockOrient::Vertical) {
                    const int32_t half_h = std::max<int32_t>(32, (row_h - 4) / 2);
                    pane_rc = { 0, 0, row_w, half_h };
                } else {
                    const int32_t half_w = std::max<int32_t>(32, (row_w - 4) / 2);
                    pane_rc = { 0, 0, half_w, row_h };
                }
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
                    const int32_t axis_ext = (desired_orient == DockOrient::Vertical) ? row_h : row_w;
                    const int32_t eff_min = compute_effective_drag_min_extent(axis_ext, min_pane_ext, desired_orient);
                    relax_split_dock_min_sizes_seh(split_dock_sp.px, eff_min);
                }
                relayout_ancestor_docks_seh(split_dock_sp.px);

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

    bool collapse_single_pane_split_seh(
        void* split_dock,
        uint64_t& out_promoted_child_id,
        uint64_t& out_flattened_child_id,
        uint64_t& out_parent_dock_id
    ) noexcept {
        out_promoted_child_id  = 0;
        out_flattened_child_id = 0;
        out_parent_dock_id     = 0;
        BoostSp  dock_self_sp{};
        BoostSp  parent_dock_sp{};
        BoostSp  rem_child_sp{};
        uint32_t orig_flags         = 0;
        bool     keep_alive_set     = false;
        bool     collapsing_swapped = false;
        void*    prev_collapsing    = nullptr;

        __try {
            using FnGetShared     = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnDockSetFlags  = void(__fastcall*)(void*, uint32_t);
            using FnDockInsert    = void(__fastcall*)(BoostSp*, BoostSp*, BoostSp*);
            using FnRemoveParent  = void(__fastcall*)(void*);
            using FnGetRectParent = void(__fastcall*)(void*, RectI*);
            using FnSetRect       = void(__fastcall*)(void*, const RectI*);

            DockOrient so = DockOrient::Vertical;
            uint32_t   ss = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, so, orig_flags, ss) ||
                ss != 1u ||
                dock_flags::is_main_shell_dock_flags(orig_flags) ||
                (orig_flags & dock_flags::kBottomHostRequiredMask) != dock_flags::kBottomHostRequiredMask) {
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
            if (!seh::read_pwdock_info_seh(parent_dock_sp.px, vtable_pwdock_, po, pf, ps)) {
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
            // PWDock::InsertBefore(parent_dock, split_dock, rem_child).
            auto fn_set_flags = fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags);
            auto fn_insert    = fn_at<FnDockInsert>(rva::kHelperDockInsertBefore);
            auto fn_rem_par   = fn_at<FnRemoveParent>(rva::kHelperViewRemoveParent);

            fn_set_flags(split_dock, orig_flags | dock_flags::kKeepAliveWhenEmpty);
            keep_alive_set = true;

            {
                BoostSp a{}, b{}, c{};
                seh::add_ref_strong_seh(parent_dock_sp, a);
                seh::add_ref_strong_seh(dock_self_sp, b);
                seh::add_ref_strong_seh(rem_child_sp, c);
                fn_insert(&a, &b, &c);
            }

            // Now rem_child is safely in parent_dock_sp's slot array; clear 0x0800 and
            // explicitly remove the empty split_dock wrapper from parent_dock_sp.
            fn_set_flags(split_dock, orig_flags & ~dock_flags::kKeepAliveWhenEmpty);
            keep_alive_set = false;
            fn_rem_par(split_dock);

            out_promoted_child_id = reinterpret_cast<uint64_t>(rem_child_sp.px);
            out_parent_dock_id    = reinterpret_cast<uint64_t>(parent_dock_sp.px);

            // If rem_child_sp is itself a managed nested split PWDock with the SAME orientation
            // as a non-shell parent_dock_sp (e.g. SubCol(V) promoted back into SideCol(V)),
            // flatten its children directly into parent_dock_sp so no redundant wrapper remains.
            if (!dock_flags::is_main_shell_dock_flags(pf)) {
                DockOrient ro = DockOrient::Horizontal;
                uint32_t   rf = 0, rs = 0;
                if (seh::read_pwdock_info_seh(rem_child_sp.px, vtable_pwdock_, ro, rf, rs) &&
                    ro == po &&
                    !dock_flags::is_main_shell_dock_flags(rf) &&
                    (rf & dock_flags::kBottomHostRequiredMask) == dock_flags::kBottomHostRequiredMask &&
                    rs >= 1u && rs <= kMaxSplitPanesPerRow) {
                    BoostSp sub_children[kMaxSplitPanesPerRow]{};
                    uint32_t sub_n = 0;
                    for (uint32_t si = 0; si < rs && sub_n < kMaxSplitPanesPerRow; ++si) {
                        BoostSp cb{};
                        if (seh::read_pwdock_slot_sp_seh(rem_child_sp.px, vtable_pwdock_, si, cb) &&
                            seh::add_ref_strong_seh(cb, sub_children[sub_n])) {
                            ++sub_n;
                        }
                    }
                    if (sub_n == rs && sub_n > 0u) {
                        prev_collapsing = deferred_state().collapsing_dock;
                        deferred_state().collapsing_dock = rem_child_sp.px;
                        collapsing_swapped = true;
                        fn_set_flags(rem_child_sp.px, rf | dock_flags::kKeepAliveWhenEmpty);
                        for (uint32_t si = 0; si < sub_n; ++si) {
                            BoostSp a{}, b{}, c{};
                            seh::add_ref_strong_seh(parent_dock_sp, a);
                            seh::add_ref_strong_seh(rem_child_sp, b);
                            seh::add_ref_strong_seh(sub_children[si], c);
                            fn_insert(&a, &b, &c);
                        }
                        fn_set_flags(rem_child_sp.px, rf & ~dock_flags::kKeepAliveWhenEmpty);
                        fn_rem_par(rem_child_sp.px);
                        deferred_state().collapsing_dock = prev_collapsing;
                        collapsing_swapped = false;
                        out_flattened_child_id = reinterpret_cast<uint64_t>(rem_child_sp.px);
                    }
                    for (uint32_t si = 0; si < sub_n; ++si) {
                        release_sp_seh(sub_children[si]);
                    }
                }
            }

            relayout_ancestor_docks_seh(parent_dock_sp.px);

            release_sp_seh(dock_self_sp);
            release_sp_seh(parent_dock_sp);
            release_sp_seh(rem_child_sp);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (collapsing_swapped) {
                deferred_state().collapsing_dock = prev_collapsing;
            }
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

    bool has_any_live_split_docks_seh() const noexcept {
        SelfHealSnapshot hs{};
        return collect_palette_health_seh(nullptr, 0ULL, hs) && hs.split_dock_count > 0u;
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
                                // (both Horizontal and Vertical, in side columns and bottom dock)
                                // and the best visible vertical docked palette column.
                                void* cur = p_weak.px;
                                for (int hop = 0; hop < 20 && cur; ++hop) {
                                    DockOrient o = DockOrient::Vertical;
                                    uint32_t   f = 0, s = 0;
                                    if (seh::read_pwdock_info_seh(cur, vtable_pwdock_, o, f, s)) {
                                        if (seh::is_nested_split_dock_seh(cur, vtable_pwdock_, vtable_dock_container_)) {
                                            bool dup = false;
                                            for (uint32_t k = 0; k < out_snap.split_dock_count; ++k) {
                                                if (out_snap.split_docks[k] == cur) { dup = true; break; }
                                            }
                                            if (!dup && out_snap.split_dock_count < 64u) {
                                                out_snap.split_docks[out_snap.split_dock_count++] = cur;
                                            }
                                        } else if (o == DockOrient::Vertical && !dock_flags::is_main_shell_dock_flags(f)) {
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
                dock_flags::is_main_shell_dock_flags(f) || slots < 2u) {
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
                    RectI pane_rc{};
                    if (o == DockOrient::Vertical) {
                        const int32_t pane_h = std::max<int32_t>(32, (row_h - div_total) / static_cast<int32_t>(vis_count));
                        pane_rc = { 0, 0, std::max<int32_t>(64, row_w), pane_h };
                    } else {
                        const int32_t pane_w = std::max<int32_t>(32, (row_w - div_total) / static_cast<int32_t>(vis_count));
                        pane_rc = { 0, 0, pane_w, std::max<int32_t>(64, row_h) };
                    }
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

            relayout_ancestor_docks_seh(split_dock);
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
                std::vector<int32_t>  vis_pane_extents;
                std::vector<uint64_t> pane_ids;
                const bool is_horiz = (o == DockOrient::Horizontal);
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
                            vis_pane_extents.push_back(std::max<int32_t>(1, is_horiz ? crc.width() : crc.height()));
                        }
                    }
                }

                const SplitDockHealthAction act = classify_split_dock_health(
                    slots, vis != 0, drc, vis_child_rcs, o);
                const NestedSplitClassification heal_nc = seh::classify_nested_split_dock_seh(
                    sd_sp.px, vtable_pwdock_, vtable_dock_container_);
                const bool is_bottom_rooted = is_dock_rooted_in_bottom_shell_seh(sd_sp.px);
                const bool is_bottom_collapsed =
                    (is_bottom_rooted && is_bottom_split_collapsed_seh(sd_sp.px));

                // Live upgrade: ensure any existing bottom-hosted managed split (e.g. from prior hot-reload gen)
                // carries kBottomCollapsibleBoothHost (0x0100) and its leaf booths keep PWBoothDragBar (0x04).
                if (is_bottom_rooted && (f & dock_flags::kBottomCollapsibleBoothHost) == 0u) {
                    upgrade_bottom_split_collapse_flags_seh(sd_sp.px, f);
                }

                // Live self-heal: if a collapsed bottom split was previously inflated (e.g. clamped to 120px or 64px
                // by an older generation before stock minH sizing landed), re-sync it cleanly to stock collapsed height.
                if (is_bottom_collapsed && o == DockOrient::Horizontal &&
                    heal_nc.is_managed_split && heal_nc.nesting_depth == 1u &&
                    drc.height() > 44) {
                    BoostSp b_leaves[16]{};
                    uint32_t b_leaf_n = 0u;
                    collect_leaf_booths_seh(sd_sp.px, b_leaves, b_leaf_n, 16u);
                    if (b_leaf_n > 0u && b_leaves[0].px) {
                        BoostSp root_bottom_sp{};
                        BoostSp center_shell_sp{};
                        if (find_bottom_root_split_for_booth_seh(b_leaves[0].px, root_bottom_sp, center_shell_sp) &&
                            root_bottom_sp.px == sd_sp.px && center_shell_sp.px) {
                            int32_t slot_min_h = 0;
                            if (read_child_slot_dim_at_off_seh(center_shell_sp.px, root_bottom_sp.px, off::kSlotMinH, slot_min_h) &&
                                slot_min_h >= 12 && drc.height() > slot_min_h + 4) {
                                int32_t hs = 0;
                                for (uint32_t bi = 0; bi < b_leaf_n; ++bi) {
                                    if (!b_leaves[bi].px) continue;
                                    int32_t cand_hs = 1;
                                    if (read_booth_hold_state_seh(b_leaves[bi].px, cand_hs) && (cand_hs == 2 || cand_hs == 3)) {
                                        hs = cand_hs;
                                        break;
                                    }
                                }
                                if (hs == 2 || hs == 3) {
                                    sync_bottom_split_group_collapse_seh(
                                        fn_at<FnBoothSetCollapse>(rva::kBoothSetCollapseState),
                                        b_leaves[0].px, hs, root_bottom_sp.px, center_shell_sp.px);
                                    ++healed_total;
                                }
                            }
                        }
                        release_sp_seh(root_bottom_sp);
                        release_sp_seh(center_shell_sp);
                    }
                    for (uint32_t bi = 0; bi < b_leaf_n; ++bi) release_sp_seh(b_leaves[bi]);
                }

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
                           (act == SplitDockHealthAction::RepairDegenerateGeometry && !is_bottom_collapsed)) {
                    ScopedDeferredReconcile defer_guard(this);
                    if (repair_split_dock_seh(sd_sp.px, act)) {
                        st_degenerate_heals_.fetch_add(1, std::memory_order_relaxed);
                        ++healed_total;
                    }
                }

                // Re-hydrate registry_ after hot-reload if this split dock is still live (>= 2 panes),
                // preserving live dragged widths/heights, orientation, and host_kind.
                if (slots >= 2u && pane_ids.size() >= 2u) {
                    const uint64_t sd_id = reinterpret_cast<uint64_t>(sd_sp.px);
                    const NestedSplitClassification nc = seh::classify_nested_split_dock_seh(
                        sd_sp.px, vtable_pwdock_, vtable_dock_container_);
                    std::lock_guard<std::mutex> lk(mu_);
                    if (!registry_.is_tracked(sd_id)) {
                        BoostSp pw{};
                        const uint64_t pid = seh::read_pwview_parent_weak_seh(sd_sp.px, pw)
                            ? reinterpret_cast<uint64_t>(pw.px) : 0ULL;
                        const int32_t me = is_horiz
                            ? static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed))
                            : static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed));
                        registry_.create_split(sd_id, pid, pane_ids[0], pane_ids[1], me, {}, o, nc.root_host_kind);
                        for (size_t pi = 2; pi < pane_ids.size(); ++pi) {
                            registry_.insert_pane_into_split(sd_id, pane_ids[pi - 1], pane_ids[pi], SplitSide::Right, me);
                        }
                        if (vis_pane_ids.size() >= 2u) {
                            registry_.update_pane_ratios(sd_id, vis_pane_ids, vis_pane_extents);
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

    void load_persisted_splits_best_effort() noexcept {
        std::wstring path;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ini_path_.empty()) return;
            path = ini_path_;
        }
        HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER sz{};
        std::string text;
        if (GetFileSizeEx(hf, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 1024LL * 1024LL) {
            text.resize(static_cast<size_t>(sz.QuadPart));
            DWORD rd = 0;
            if (!ReadFile(hf, text.data(), static_cast<DWORD>(text.size()), &rd, nullptr) || rd != text.size()) {
                text.clear();
            }
        }
        CloseHandle(hf);
        if (text.empty()) return;

        std::vector<PersistedSplitEntry> parsed = deserialize_splits_ini(text);
        std::lock_guard<std::mutex> lk(mu_);
        loaded_persisted_.swap(parsed);
    }

    // ========================================================================
    // Issue #115: PWData SEH Helpers, Stable PaletteKind Mapping, Bottom-Up
    // Split Reconstructor & Stock-Mode Live Split Flattener
    // ========================================================================
    struct LivePaletteBoothItem {
        void* booth = nullptr;
        char  kind[96]{};
    };

    struct LivePaletteBoothMapSnap {
        LivePaletteBoothItem items[256]{};
        uint32_t             count = 0;
    };

    static bool read_pwdata_span_seh(const void* pwdata, const uint8_t*& out_ptr, uint32_t& out_size) noexcept {
        out_ptr  = nullptr;
        out_size = 0u;
        if (!seh::is_plausible_ptr(pwdata)) return false;
        __try {
            const auto* b = reinterpret_cast<const uint8_t*>(pwdata);
            const int32_t sz = *reinterpret_cast<const int32_t*>(b + off::kPwDataSize);
            if (sz <= 0 || sz > 32 * 1024 * 1024) return false;
            const uint8_t* heap = *reinterpret_cast<const uint8_t* const*>(b + off::kPwDataHeapBuf);
            const uint8_t* src  = heap ? heap : (b + off::kPwDataInlineBuf);
            if (heap && !seh::is_plausible_ptr(heap)) return false;
            out_ptr  = src;
            out_size = static_cast<uint32_t>(sz);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_ptr  = nullptr;
            out_size = 0u;
            return false;
        }
    }

    static bool copy_bytes_seh(uint8_t* dst, const uint8_t* src, size_t len) noexcept {
        if (!dst || !src || len == 0u) return false;
        __try {
            std::memcpy(dst, src, len);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_pwdata_bytes(const void* pwdata, std::vector<uint8_t>& out) noexcept {
        out.clear();
        const uint8_t* ptr = nullptr;
        uint32_t       sz  = 0u;
        if (!read_pwdata_span_seh(pwdata, ptr, sz) || !ptr || sz == 0u) {
            return false;
        }
        out.resize(sz);
        if (!copy_bytes_seh(out.data(), ptr, sz)) {
            out.clear();
            return false;
        }
        return true;
    }

    bool call_apply_workspace_with_temp_pwdata_seh(
        FnApplyWorkspaceRaw orig_fn,
        void* ur_app,
        const uint8_t* data,
        int32_t len,
        int32_t a3,
        void* a4,
        uint64_t& out_ret
    ) noexcept {
        using FnPwDataCtor   = void(__fastcall*)(void*);
        using FnPwDataDtor   = void(__fastcall*)(void*);
        using FnPwDataAppend = void(__fastcall*)(void*, const void*, int32_t);

        alignas(16) uint8_t tmp_pwdata[0x40]{};
        bool constructed = false;
        __try {
            fn_at<FnPwDataCtor>(rva::kHelperPwDataCtor)(tmp_pwdata);
            constructed = true;
            fn_at<FnPwDataAppend>(rva::kHelperPwDataAppend)(tmp_pwdata, data, len);
            out_ret = orig_fn(ur_app, tmp_pwdata, a3, a4);
            fn_at<FnPwDataDtor>(rva::kHelperPwDataDtor)(tmp_pwdata);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (constructed) {
                __try {
                    fn_at<FnPwDataDtor>(rva::kHelperPwDataDtor)(tmp_pwdata);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    bool replace_pwdata_bytes_seh(void* pwdata, const uint8_t* data, int32_t len) noexcept {
        if (!pwdata || !data || len <= 0 || !base_) return false;
        using FnPwDataClear  = void(__fastcall*)(void*);
        using FnPwDataAppend = void(__fastcall*)(void*, const void*, int32_t);
        __try {
            fn_at<FnPwDataClear>(rva::kHelperPwDataClear)(pwdata);
            fn_at<FnPwDataAppend>(rva::kHelperPwDataAppend)(pwdata, data, len);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    static bool read_pwstr_ascii_lower_seh(const uint8_t* pwstr, char* dst, size_t cap) noexcept {
        if (!dst || cap < 2u || !seh::is_plausible_ptr(pwstr)) return false;
        dst[0] = '\0';
        __try {
            const int32_t len = *reinterpret_cast<const int32_t*>(pwstr + off::kPwStrLen);
            if (len <= 0 || len > 128) return false;
            const wchar_t* heap = *reinterpret_cast<const wchar_t* const*>(pwstr + off::kPwStrHeapBuf);
            const wchar_t* src  = heap ? heap : reinterpret_cast<const wchar_t*>(pwstr + off::kPwStrInlineBuf);
            if (heap && !seh::is_plausible_ptr(heap)) return false;
            size_t out_n = 0u;
            const size_t lim = std::min<size_t>(static_cast<size_t>(len), cap - 1u);
            for (size_t i = 0; i < lim; ++i) {
                const wchar_t wc = src[i];
                if (wc >= L'A' && wc <= L'Z') {
                    dst[out_n++] = static_cast<char>(wc - L'A' + 'a');
                } else if ((wc >= L'a' && wc <= L'z') || (wc >= L'0' && wc <= L'9') ||
                           wc == L'_' || wc == L'-' || wc == L'.') {
                    dst[out_n++] = static_cast<char>(wc);
                }
            }
            dst[out_n] = '\0';
            return out_n > 0u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            dst[0] = '\0';
            return false;
        }
    }

    bool collect_live_palette_booths_seh(LivePaletteBoothMapSnap& out_snap) const noexcept {
        out_snap = {};
        if (!base_ || !vtable_pwbooth_) return false;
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

            uint32_t visited = 0;
            for (uint32_t bi = 0; bi < bcount && visited < 512 && out_snap.count < 256u; ++bi) {
                const void* node = buckets[bi];
                uint32_t chain = 0;
                while (node && chain < 64 && visited < 512 && out_snap.count < 256u) {
                    if (!seh::is_plausible_ptr(node)) break;
                    ++chain;
                    ++visited;
                    const auto* nb = reinterpret_cast<const uint8_t*>(node);
                    const void* next_node = *reinterpret_cast<void* const*>(nb + off::kDockMgrNodeNext);
                    const BoostSp view_sp = *reinterpret_cast<const BoostSp*>(nb + off::kDockMgrNodeEntry);

                    int32_t view_uses = 0;
                    if (view_sp.px && seh::is_plausible_ptr(view_sp.px) &&
                        seh::read_sp_uses_seh(view_sp.ctrl, view_uses) && view_uses > 0) {
                        char kbuf[96]{};
                        if (read_pwstr_ascii_lower_seh(nb + off::kDockMgrNodeKey, kbuf, sizeof(kbuf))) {
                            // Walk up parent chain to find the enclosing PWBooth (usually 1-3 hops).
                            void* cur = view_sp.px;
                            void* found_booth = nullptr;
                            for (int hop = 0; hop < 8 && cur; ++hop) {
                                if (seh::validate_pwbooth_seh(cur, vtable_pwbooth_)) {
                                    found_booth = cur;
                                    break;
                                }
                                BoostSp up{};
                                int32_t up_uses = 0;
                                if (!seh::read_pwview_parent_weak_seh(cur, up) || !up.px ||
                                    !seh::read_sp_uses_seh(up.ctrl, up_uses) || up_uses <= 0 || up.px == cur) {
                                    break;
                                }
                                cur = up.px;
                            }
                            if (found_booth) {
                                auto& dst = out_snap.items[out_snap.count++];
                                dst.booth = found_booth;
                                std::memcpy(dst.kind, kbuf, sizeof(kbuf));
                            }
                        }
                    }
                    node = next_node;
                }
            }
            return out_snap.count > 0u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    struct LiveSplitNodeSnap {
        void*       dock_px         = nullptr;
        void*       parent_px       = nullptr;
        DockOrient  orient          = DockOrient::Horizontal;
        SplitHostKind host_kind     = SplitHostKind::SideColumn;
        int32_t     outer_extent_px = 0;
        uint32_t    child_count     = 0;
        void*       children[kMaxSplitPanesPerRow]{};
        int32_t     child_extents[kMaxSplitPanesPerRow]{};
    };

    bool read_slot_dim_at_off_seh(const void* dock_px, uint32_t slot_idx, size_t dim_off, int32_t& out_px) const noexcept {
        out_px = 0;
        if (!base_ || !dock_px || !vtable_pwdock_) return false;
        __try {
            DockOrient o = DockOrient::Vertical;
            uint32_t f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(dock_px, vtable_pwdock_, o, f, slots) || slot_idx >= slots) {
                return false;
            }
            const auto* db = reinterpret_cast<const uint8_t*>(dock_px);
            const uintptr_t sb = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsBegin);
            const uintptr_t se = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsEnd);
            const uintptr_t addr = sb + static_cast<size_t>(slot_idx) * off::kSlotSize;
            if (!seh::is_plausible_ptr(reinterpret_cast<const void*>(sb)) || addr + off::kSlotSize > se) {
                return false;
            }
            using FnSLengthGetPx = int32_t(__fastcall*)(const void*);
            out_px = fn_at<FnSLengthGetPx>(rva::kHelperSLengthGetPx)(reinterpret_cast<const void*>(addr + dim_off));
            return out_px > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_px = 0;
            return false;
        }
    }

    bool write_slot_dim_at_off_seh(void* dock_px, uint32_t slot_idx, size_t dim_off, int32_t px) const noexcept {
        if (!base_ || !dock_px || !vtable_pwdock_ || px <= 0) return false;
        __try {
            DockOrient o = DockOrient::Vertical;
            uint32_t f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(dock_px, vtable_pwdock_, o, f, slots) || slot_idx >= slots) {
                return false;
            }
            const auto* db = reinterpret_cast<const uint8_t*>(dock_px);
            const uintptr_t sb = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsBegin);
            const uintptr_t se = *reinterpret_cast<const uintptr_t*>(db + off::kDockSlotsEnd);
            const uintptr_t addr = sb + static_cast<size_t>(slot_idx) * off::kSlotSize;
            if (!seh::is_plausible_ptr(reinterpret_cast<const void*>(sb)) || addr + off::kSlotSize > se) {
                return false;
            }
            using FnSLengthSetPx = void(__fastcall*)(void*, int32_t);
            fn_at<FnSLengthSetPx>(rva::kHelperSLengthSetPx)(reinterpret_cast<void*>(addr + dim_off), px);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_slot_cur_dim_seh(const void* dock_px, uint32_t slot_idx, bool want_height, int32_t& out_px) const noexcept {
        return read_slot_dim_at_off_seh(dock_px, slot_idx, want_height ? off::kSlotCurH : off::kSlotCurW, out_px);
    }

    bool write_slot_cur_dim_seh(void* dock_px, uint32_t slot_idx, bool write_height, int32_t px) const noexcept {
        return write_slot_dim_at_off_seh(dock_px, slot_idx, write_height ? off::kSlotCurH : off::kSlotCurW, px);
    }

    bool read_child_slot_dim_at_off_seh(const void* parent_dock, const void* child_px, size_t dim_off, int32_t& out_px) const noexcept {
        out_px = 0;
        if (!parent_dock || !child_px) return false;
        DockOrient o = DockOrient::Vertical;
        uint32_t f = 0, slots = 0;
        if (!seh::read_pwdock_info_seh(parent_dock, vtable_pwdock_, o, f, slots)) return false;
        for (uint32_t i = 0; i < slots && i < kMaxDockSlotsValid; ++i) {
            BoostSp c{};
            if (seh::read_pwdock_slot_sp_seh(parent_dock, vtable_pwdock_, i, c) && c.px == child_px) {
                return read_slot_dim_at_off_seh(parent_dock, i, dim_off, out_px);
            }
        }
        return false;
    }

    bool write_child_slot_dim_at_off_seh(void* parent_dock, const void* child_px, size_t dim_off, int32_t px) const noexcept {
        if (!parent_dock || !child_px || px <= 0) return false;
        DockOrient o = DockOrient::Vertical;
        uint32_t f = 0, slots = 0;
        if (!seh::read_pwdock_info_seh(parent_dock, vtable_pwdock_, o, f, slots)) return false;
        for (uint32_t i = 0; i < slots && i < kMaxDockSlotsValid; ++i) {
            BoostSp c{};
            if (seh::read_pwdock_slot_sp_seh(parent_dock, vtable_pwdock_, i, c) && c.px == child_px) {
                return write_slot_dim_at_off_seh(parent_dock, i, dim_off, px);
            }
        }
        return false;
    }

    bool read_child_slot_cur_dim_seh(const void* parent_dock, const void* child_px, bool want_height, int32_t& out_px) const noexcept {
        return read_child_slot_dim_at_off_seh(parent_dock, child_px, want_height ? off::kSlotCurH : off::kSlotCurW, out_px);
    }

    bool write_child_slot_cur_dim_seh(void* parent_dock, const void* child_px, bool write_height, int32_t px) const noexcept {
        return write_child_slot_dim_at_off_seh(parent_dock, child_px, write_height ? off::kSlotCurH : off::kSlotCurW, px);
    }

    bool read_booth_normal_dim_seh(const void* booth_px, bool want_height, int32_t& out_px) const noexcept {
        out_px = 0;
        if (!base_ || !booth_px) return false;
        __try {
            using FnSLengthGetPx = int32_t(__fastcall*)(const void*);
            const size_t dim_off = want_height ? off::kBoothNormalHeight : off::kBoothNormalWidth;
            out_px = fn_at<FnSLengthGetPx>(rva::kHelperSLengthGetPx)(
                reinterpret_cast<const uint8_t*>(booth_px) + dim_off);
            return out_px > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_px = 0;
            return false;
        }
    }

    bool write_booth_normal_dim_seh(void* booth_px, bool write_height, int32_t px) const noexcept {
        if (!base_ || !booth_px || px <= 0) return false;
        __try {
            using FnSLengthSetPx = void(__fastcall*)(void*, int32_t);
            const size_t dim_off = write_height ? off::kBoothNormalHeight : off::kBoothNormalWidth;
            fn_at<FnSLengthSetPx>(rva::kHelperSLengthSetPx)(
                reinterpret_cast<uint8_t*>(booth_px) + dim_off, px);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_booth_hold_state_seh(const void* booth_px, int32_t& out_hs) const noexcept {
        out_hs = 1;
        if (!booth_px) return false;
        __try {
            out_hs = *reinterpret_cast<const int32_t*>(
                reinterpret_cast<const uint8_t*>(booth_px) + off::kBoothHoldState);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_hs = 1;
            return false;
        }
    }

    void update_nested_docks_minmax_bottom_up_seh(void* dock_px, uint32_t depth = 0u) const noexcept {
        if (!base_ || !dock_px || !vtable_pwdock_ || depth >= 8u) return;
        __try {
            using FnDockUpdateMM = void(__fastcall*)(void*, int32_t);
            DockOrient o = DockOrient::Horizontal;
            uint32_t f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(dock_px, vtable_pwdock_, o, f, slots)) return;
            for (uint32_t i = 0; i < slots && i < kMaxDockSlotsValid; ++i) {
                BoostSp c{};
                if (seh::read_pwdock_slot_sp_seh(dock_px, vtable_pwdock_, i, c) && c.px &&
                    seh::validate_pwdock_seh(c.px, vtable_pwdock_)) {
                    update_nested_docks_minmax_bottom_up_seh(c.px, depth + 1u);
                }
            }
            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(dock_px, 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool inspect_live_split_node_seh(void* split_dock, LiveSplitNodeSnap& out) const noexcept {
        out = {};
        if (!base_ || !split_dock || !vtable_pwdock_) return false;
        __try {
            using FnGetRectParent = void(__fastcall*)(void*, RectI*);
            DockOrient o = DockOrient::Horizontal;
            uint32_t f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, o, f, slots) ||
                slots < 2u || slots > kMaxSplitPanesPerRow) {
                return false;
            }
            const auto nc = seh::classify_nested_split_dock_seh(split_dock, vtable_pwdock_, vtable_dock_container_);
            if (!nc.is_managed_split) return false;

            BoostSp p_weak{};
            int32_t p_uses = 0;
            void* parent_px = nullptr;
            if (seh::read_pwview_parent_weak_seh(split_dock, p_weak) && p_weak.px &&
                seh::read_sp_uses_seh(p_weak.ctrl, p_uses) && p_uses > 0) {
                parent_px = p_weak.px;
            }

            out.dock_px   = split_dock;
            out.parent_px = parent_px;
            out.orient    = o;
            out.host_kind = nc.root_host_kind;

            // Read live outer height (for top-level splits inside a Vertical host dock).
            // If a bottom-hosted split is currently collapsed (14-28 px bar), preserve its saved expanded
            // height rather than clobbering outer_extent_px with the collapsed bar height!
            if (nc.root_host_kind != SplitHostKind::NestedSplit && parent_px) {
                int32_t saved_exp_h = 0;
                if (nc.root_host_kind == SplitHostKind::BottomDock && is_bottom_split_collapsed_seh(split_dock)) {
                    saved_exp_h = lookup_bottom_expanded_height_seh(split_dock);
                }
                if (saved_exp_h >= 64) {
                    out.outer_extent_px = saved_exp_h;
                } else {
                    int32_t vis = 0;
                    RectI sd_rc{};
                    if (seh::read_pwview_visible_seh(split_dock, vis) && vis == 1) {
                        fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(split_dock, &sd_rc);
                        if (sd_rc.height() > 0) out.outer_extent_px = sd_rc.height();
                    }
                    if (out.outer_extent_px <= 0) {
                        int32_t cur_h = 0;
                        if (read_child_slot_cur_dim_seh(parent_px, split_dock, true /* height */, cur_h)) {
                            out.outer_extent_px = cur_h;
                        }
                    }
                }
            }

            const bool want_h = (o == DockOrient::Vertical);
            for (uint32_t si = 0; si < slots && out.child_count < kMaxSplitPanesPerRow; ++si) {
                BoostSp c{};
                if (!seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, si, c) || !c.px) continue;
                int32_t ext = 0;
                int32_t cv  = 0;
                if (seh::read_pwview_visible_seh(c.px, cv) && cv == 1) {
                    RectI crc{};
                    fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(c.px, &crc);
                    ext = want_h ? crc.height() : crc.width();
                }
                if (ext <= 0) {
                    read_slot_cur_dim_seh(split_dock, si, want_h, ext);
                }
                if (ext <= 0) {
                    RectI crc{};
                    if (seh::read_pwview_rect_seh(c.px, crc)) {
                        ext = want_h ? crc.height() : crc.width();
                    }
                }
                out.children[out.child_count]      = c.px;
                out.child_extents[out.child_count] = std::max<int32_t>(1, ext);
                ++out.child_count;
            }
            return out.child_count >= 2u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = {};
            return false;
        }
    }

    // Issue #115: Always read live split topology, slot order, live widths/heights,
    // and live outer row heights directly from CSP's live PWDock hierarchy (never
    // relying on stale creation-time registry_ ratios or missing post-reload splits).
    std::vector<PersistedSplitEntry> snapshot_live_splits_stable() noexcept {
        std::vector<LiveSplitNodeSnap> live_nodes;
        if (base_) {
            SelfHealSnapshot hsnap{};
            if (collect_palette_health_seh(nullptr, 0ULL, hsnap)) {
                live_nodes.reserve(hsnap.split_dock_count);
                for (uint32_t i = 0; i < hsnap.split_dock_count; ++i) {
                    LiveSplitNodeSnap ns{};
                    if (inspect_live_split_node_seh(hsnap.split_docks[i], ns)) {
                        live_nodes.push_back(ns);
                    }
                }
            }
        }

        // Fallback to registry_ only when running headless (unit tests).
        if (!base_) {
            std::lock_guard<std::mutex> lk(mu_);
            return export_registry_to_persisted(registry_);
        }
        if (live_nodes.empty()) return {};

        // Sync fresh live topology & ratios back into registry_ so registry_ stays accurate.
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (const auto& ns : live_nodes) {
                const uint64_t sid = reinterpret_cast<uint64_t>(ns.dock_px);
                const uint64_t pid = reinterpret_cast<uint64_t>(ns.parent_px);
                std::vector<uint64_t> pids;
                std::vector<int32_t>  exts;
                pids.reserve(ns.child_count);
                exts.reserve(ns.child_count);
                for (uint32_t ci = 0; ci < ns.child_count; ++ci) {
                    pids.push_back(reinterpret_cast<uint64_t>(ns.children[ci]));
                    exts.push_back(ns.child_extents[ci]);
                }
                if (!registry_.is_tracked(sid)) {
                    const int32_t me = (ns.orient == DockOrient::Vertical)
                        ? static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed))
                        : static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
                    if (registry_.create_split(sid, pid, pids[0], pids[1], me, {}, ns.orient, ns.host_kind)) {
                        for (size_t ci = 2u; ci < pids.size(); ++ci) {
                            registry_.insert_pane_into_split(sid, pids[ci - 1u], pids[ci], SplitSide::Right, me);
                        }
                    }
                }
                if (auto* g = registry_.find_mut(sid)) {
                    g->parent_dock_id = pid;
                    g->orient         = ns.orient;
                    g->host_kind      = ns.host_kind;
                }
                registry_.update_pane_ratios(sid, pids, exts);
            }
        }

        std::unordered_map<uint64_t, std::vector<std::string>> booth_kinds;
        {
            LivePaletteBoothMapSnap snap{};
            if (collect_live_palette_booths_seh(snap)) {
                for (uint32_t i = 0; i < snap.count; ++i) {
                    booth_kinds[reinterpret_cast<uint64_t>(snap.items[i].booth)].emplace_back(snap.items[i].kind);
                }
            }
        }

        // Assign collision-free row keys (preserving existing registry row_key when unique).
        std::vector<std::string> row_keys(live_nodes.size());
        std::unordered_set<std::string> used_keys;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (size_t i = 0; i < live_nodes.size(); ++i) {
                const uint64_t sid = reinterpret_cast<uint64_t>(live_nodes[i].dock_px);
                std::string candidate;
                if (const auto* g = registry_.find(sid); g && !g->row_key.empty()) {
                    candidate = sanitize_ini_token(g->row_key);
                }
                if (candidate.empty() || !used_keys.insert(candidate).second) {
                    for (uint32_t k = 0; k < 1024u; ++k) {
                        candidate = "split_" + std::to_string(k);
                        if (used_keys.insert(candidate).second) break;
                    }
                }
                row_keys[i] = candidate;
            }
        }

        auto find_row_key = [&](const void* dock_px) -> std::string {
            if (!dock_px) return {};
            for (size_t i = 0; i < live_nodes.size(); ++i) {
                if (live_nodes[i].dock_px == dock_px) return row_keys[i];
            }
            return {};
        };

        std::vector<PersistedSplitEntry> out;
        out.reserve(live_nodes.size());
        for (size_t i = 0; i < live_nodes.size(); ++i) {
            const auto& ns = live_nodes[i];
            PersistedSplitEntry e{};
            e.row_key         = row_keys[i];
            e.orient          = ns.orient;
            e.host_kind       = ns.host_kind;
            e.parent_key      = find_row_key(ns.parent_px);
            e.outer_extent_px = ns.outer_extent_px;

            double sum = 0.0;
            for (uint32_t ci = 0; ci < ns.child_count; ++ci) {
                sum += static_cast<double>(std::max<int32_t>(1, ns.child_extents[ci]));
            }
            if (sum <= 1e-6) sum = static_cast<double>(ns.child_count);

            bool all_stable = true;
            for (uint32_t ci = 0; ci < ns.child_count; ++ci) {
                const std::string sub_k = find_row_key(ns.children[ci]);
                if (!sub_k.empty()) {
                    e.pane_keys.push_back("splitref_" + sub_k);
                } else {
                    const uint64_t bid = reinterpret_cast<uint64_t>(ns.children[ci]);
                    auto it = booth_kinds.find(bid);
                    std::string stable = (it != booth_kinds.end())
                        ? vpanel_codec::make_stable_booth_key(it->second)
                        : std::string{};
                    if (stable.empty()) {
                        all_stable = false;
                        break;
                    }
                    e.pane_keys.push_back(std::move(stable));
                }
                e.ratios.push_back(static_cast<float>(static_cast<double>(std::max<int32_t>(1, ns.child_extents[ci])) / sum));
            }
            if (all_stable && e.pane_keys.size() >= 2u) {
                out.push_back(std::move(e));
            } else {
                st_splits_dropped_save_.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return out;
    }

    bool unwrap_split_dock_into_parent_seh(void* split_dock) noexcept {
        BoostSp  dock_self_sp{};
        BoostSp  parent_dock_sp{};
        BoostSp  children[kMaxSplitPanesPerRow]{};
        uint32_t child_n            = 0;
        uint32_t orig_flags         = 0;
        bool     keep_alive_set     = false;
        bool     collapsing_swapped = false;
        void*    prev_collapsing    = nullptr;

        __try {
            using FnGetShared    = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnDockSetFlags = void(__fastcall*)(void*, uint32_t);
            using FnDockInsert   = void(__fastcall*)(BoostSp*, BoostSp*, BoostSp*);
            using FnRemoveParent = void(__fastcall*)(void*);

            DockOrient so = DockOrient::Vertical;
            uint32_t   ss = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, so, orig_flags, ss) ||
                dock_flags::is_main_shell_dock_flags(orig_flags) ||
                !seh::is_nested_split_dock_seh(split_dock, vtable_pwdock_, vtable_dock_container_)) {
                return false;
            }
            if (ss == 0u || ss > kMaxSplitPanesPerRow) return false;

            BoostSp parent_weak{};
            if (!seh::read_pwview_parent_weak_seh(split_dock, parent_weak) ||
                !seh::lock_weak_ptr_seh(parent_weak, parent_dock_sp)) {
                return false;
            }
            if (!seh::validate_pwdock_seh(parent_dock_sp.px, vtable_pwdock_)) {
                release_sp_seh(parent_dock_sp);
                return false;
            }

            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(split_dock, &dock_self_sp);
            if (!dock_self_sp.px) {
                release_sp_seh(parent_dock_sp);
                return false;
            }

            for (uint32_t i = 0; i < ss && child_n < kMaxSplitPanesPerRow; ++i) {
                BoostSp cb{};
                if (seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, i, cb) &&
                    seh::add_ref_strong_seh(cb, children[child_n])) {
                    ++child_n;
                }
            }
            if (child_n != ss || child_n == 0u) {
                for (uint32_t i = 0; i < child_n; ++i) release_sp_seh(children[i]);
                release_sp_seh(dock_self_sp);
                release_sp_seh(parent_dock_sp);
                return false;
            }

            auto fn_set_flags = fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags);
            auto fn_insert    = fn_at<FnDockInsert>(rva::kHelperDockInsertBefore);
            auto fn_rem_par   = fn_at<FnRemoveParent>(rva::kHelperViewRemoveParent);

            prev_collapsing = deferred_state().collapsing_dock;
            deferred_state().collapsing_dock = split_dock;
            collapsing_swapped = true;

            fn_set_flags(split_dock, orig_flags | dock_flags::kKeepAliveWhenEmpty);
            keep_alive_set = true;

            for (uint32_t i = 0; i < child_n; ++i) {
                BoostSp a{}, b{}, c{};
                if (seh::add_ref_strong_seh(parent_dock_sp, a) &&
                    seh::add_ref_strong_seh(dock_self_sp, b) &&
                    seh::add_ref_strong_seh(children[i], c)) {
                    fn_insert(&a, &b, &c);
                } else {
                    release_sp_seh(a);
                    release_sp_seh(b);
                    release_sp_seh(c);
                }
            }

            fn_set_flags(split_dock, orig_flags & ~dock_flags::kKeepAliveWhenEmpty);
            keep_alive_set = false;
            fn_rem_par(split_dock);

            deferred_state().collapsing_dock = prev_collapsing;
            collapsing_swapped = false;

            relayout_ancestor_docks_seh(parent_dock_sp.px);

            for (uint32_t i = 0; i < child_n; ++i) release_sp_seh(children[i]);
            release_sp_seh(dock_self_sp);
            release_sp_seh(parent_dock_sp);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            if (collapsing_swapped) {
                deferred_state().collapsing_dock = prev_collapsing;
            }
            if (keep_alive_set && dock_self_sp.px) {
                __try {
                    using FnDockSetFlags = void(__fastcall*)(void*, uint32_t);
                    fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags)(dock_self_sp.px, orig_flags);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
            for (uint32_t i = 0; i < child_n; ++i) release_sp_seh(children[i]);
            release_sp_seh(dock_self_sp);
            release_sp_seh(parent_dock_sp);
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    uint32_t flatten_all_live_splits_seh() noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !base_) return 0u;
        reconstructing_splits_.store(true, std::memory_order_release);
        ScopedDeferredReconcile defer_guard(this);

        uint32_t total_unwrapped = 0u;
        for (uint32_t pass = 0; pass < 32u; ++pass) {
            SelfHealSnapshot snap{};
            if (!collect_palette_health_seh(nullptr, 0ULL, snap) || snap.split_dock_count == 0u) {
                break;
            }
            // Pick a deepest split (highest nesting_depth) so children unwrap cleanly before parents.
            void*    best_sd    = nullptr;
            uint32_t best_depth = 0u;
            for (uint32_t i = 0; i < snap.split_dock_count; ++i) {
                const auto nc = seh::classify_nested_split_dock_seh(
                    snap.split_docks[i], vtable_pwdock_, vtable_dock_container_);
                if (nc.is_managed_split && nc.nesting_depth >= best_depth) {
                    best_depth = nc.nesting_depth;
                    best_sd    = snap.split_docks[i];
                }
            }
            if (!best_sd || !unwrap_split_dock_into_parent_seh(best_sd)) {
                break;
            }
            ++total_unwrapped;
            st_splits_flattened_off_.fetch_add(1, std::memory_order_relaxed);
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            registry_.clear();
        }
        reconstructing_splits_.store(false, std::memory_order_release);
        return total_unwrapped;
    }

    bool sync_split_children_to_ratios_seh(
        void* split_dock,
        DockOrient orient,
        const float* ratios,
        uint32_t ratio_count,
        int32_t min_pane_ext
    ) noexcept {
        if (!base_ || !split_dock || !ratios || ratio_count < 2u || ratio_count > kMaxSplitPanesPerRow) {
            return false;
        }
        __try {
            using FnGetRect      = void(__fastcall*)(void*, RectI*);
            using FnSetRect      = void(__fastcall*)(void*, const RectI*);
            using FnDockVoid     = void(__fastcall*)(void*);
            using FnDockUpdateMM = void(__fastcall*)(void*, int32_t);

            DockOrient o = DockOrient::Horizontal;
            uint32_t f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(split_dock, vtable_pwdock_, o, f, slots) ||
                slots < 2u || slots > kMaxSplitPanesPerRow) {
                return false;
            }
            RectI drc{};
            fn_at<FnGetRect>(rva::kHelperViewGetLocalRect)(split_dock, &drc);
            if (drc.empty()) {
                seh::read_pwview_rect_seh(split_dock, drc);
            }
            const int32_t rw = std::max<int32_t>(64, drc.width());
            const bool bottom_rooted = (orient == DockOrient::Horizontal) &&
                is_dock_rooted_in_bottom_shell_seh(split_dock);
            const bool bottom_collapsed = bottom_rooted && is_bottom_split_collapsed_seh(split_dock);
            const int32_t rh = compute_split_ratio_height_floor(
                orient, bottom_rooted, bottom_collapsed, drc.height());
            const bool is_vert = (orient == DockOrient::Vertical);
            const int32_t axis_ext = is_vert ? rh : rw;
            const int32_t eff_min  = compute_effective_drag_min_extent(axis_ext, min_pane_ext, orient);
            relax_split_dock_min_sizes_seh(split_dock, eff_min);

            const uint32_t n = std::min<uint32_t>(slots, ratio_count);
            const int32_t div_total = static_cast<int32_t>(n - 1u) * 4;
            const int32_t avail = std::max<int32_t>(static_cast<int32_t>(n) * 16, axis_ext - div_total);
            double rsum = 0.0;
            for (uint32_t i = 0; i < n; ++i) {
                if (ratios[i] > 0.0f && std::isfinite(ratios[i])) rsum += static_cast<double>(ratios[i]);
            }
            if (rsum <= 1e-6) rsum = static_cast<double>(n);

            int32_t pos = 0;
            int32_t used = 0;
            for (uint32_t i = 0; i < n; ++i) {
                BoostSp c{};
                if (!seh::read_pwdock_slot_sp_seh(split_dock, vtable_pwdock_, i, c) || !c.px) continue;
                const double nr = (ratios[i] > 0.0f && std::isfinite(ratios[i]))
                    ? (static_cast<double>(ratios[i]) / rsum)
                    : (1.0 / static_cast<double>(n));
                int32_t ext = (i + 1u == n)
                    ? std::max<int32_t>(16, avail - used)
                    : std::max<int32_t>(16, static_cast<int32_t>(std::lround(nr * static_cast<double>(avail))));
                used += ext;
                const RectI crc = is_vert
                    ? RectI{ 0, pos, rw, pos + ext }
                    : RectI{ pos, 0, pos + ext, rh };
                pos += ext + 4;

                void** cvt = *reinterpret_cast<void***>(c.px);
                reinterpret_cast<FnSetRect>(cvt[off::kViewVslotSetRect / sizeof(void*)])(c.px, &crc);
                write_slot_cur_dim_seh(split_dock, i, is_vert, ext);
                write_slot_cur_dim_seh(split_dock, i, !is_vert, is_vert ? rw : rh);
            }

            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(split_dock, 0);
            fn_at<FnDockVoid>(rva::kHelperDockLayout)(split_dock);
            fn_at<FnDockVoid>(rva::kHelperDockSyncSizes)(split_dock);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool create_split_from_live_children_seh(
        void* parent_dock_px,
        const BoostSp* children,
        const float* ratios,
        uint32_t child_count,
        DockOrient orient,
        int32_t min_pane_ext,
        int32_t saved_outer_extent_px,
        BoostSp& out_split_sp
    ) noexcept {
        out_split_sp = {};
        if (!parent_dock_px || !children || !ratios || child_count < 2u || child_count > kMaxSplitPanesPerRow) {
            return false;
        }
        BoostSp parent_sp{};
        BoostSp split_sp{};
        __try {
            using FnGetShared     = BoostSp*(__fastcall*)(void*, BoostSp*);
            using FnDockCreate    = BoostSp*(__fastcall*)(BoostSp*);
            using FnDockSetOrient = void(__fastcall*)(void*, int32_t);
            using FnDockSetFlags  = void(__fastcall*)(void*, uint32_t);
            using FnDockSet28C    = void(__fastcall*)(void*, int32_t);
            using FnSetAutoResize = void(__fastcall*)(void*, int32_t);
            using FnSetDpi        = void(__fastcall*)(void*, const void*);
            using FnDockInsert    = void(__fastcall*)(BoostSp*, BoostSp*, BoostSp*);
            using FnDockAppend    = void(__fastcall*)(BoostSp*, BoostSp*);
            using FnDockVoid      = void(__fastcall*)(void*);
            using FnDockUpdateMM  = void(__fastcall*)(void*, int32_t);
            using FnGetRectParent = void(__fastcall*)(void*, RectI*);
            using FnSetRect       = void(__fastcall*)(void*, const RectI*);
            using FnSetBool       = void(__fastcall*)(void*, int32_t);

            if (!seh::validate_pwdock_seh(parent_dock_px, vtable_pwdock_)) return false;
            fn_at<FnGetShared>(rva::kHelperViewGetSharedSelf)(parent_dock_px, &parent_sp);
            if (!parent_sp.px) return false;

            // Preserve pre-reparent visibility AND PWBooth holdstate/SSize normalsize/flags of every child
            // (PWDock::InsertAt forces visible=1 and PWBooth::OnDockEvent resets holdstate=1 if 0x100 absent).
            int32_t  child_vis[kMaxSplitPanesPerRow]{};
            int32_t  child_hold[kMaxSplitPanesPerRow]{};
            int32_t  child_normal_w[kMaxSplitPanesPerRow]{};
            int32_t  child_normal_h[kMaxSplitPanesPerRow]{};
            bool     child_is_booth[kMaxSplitPanesPerRow]{};
            bool     any_child_visible = false;
            bool     all_booths_collapsed = true;
            int32_t  collapsed_hold_state = 1;
            uint32_t booth_child_count = 0u;
            int32_t  sum_child_h = 0;
            int32_t  max_child_w = 0;
            for (uint32_t i = 0; i < child_count; ++i) {
                int32_t cv = 1;
                if (seh::read_pwview_visible_seh(children[i].px, cv)) {
                    child_vis[i] = (cv != 0) ? 1 : 0;
                } else {
                    child_vis[i] = 1;
                }
                if (child_vis[i] != 0) any_child_visible = true;

                child_hold[i] = 1;
                child_normal_w[i] = 0;
                child_normal_h[i] = 0;
                if (vtable_pwbooth_ && seh::validate_pwview_seh(children[i].px, vtable_pwbooth_)) {
                    child_is_booth[i] = true;
                    ++booth_child_count;
                    const auto* bp = reinterpret_cast<const uint8_t*>(children[i].px);
                    child_hold[i] = *reinterpret_cast<const int32_t*>(bp + off::kBoothHoldState);
                    read_booth_normal_dim_seh(children[i].px, false, child_normal_w[i]);
                    read_booth_normal_dim_seh(children[i].px, true,  child_normal_h[i]);
                    if (child_hold[i] == 2 || child_hold[i] == 3) {
                        collapsed_hold_state = child_hold[i];
                    } else {
                        all_booths_collapsed = false;
                    }
                } else if (seh::validate_pwdock_seh(children[i].px, vtable_pwdock_)) {
                    BoostSp sub_leaves[16]{};
                    uint32_t sub_n = 0u;
                    collect_leaf_booths_seh(children[i].px, sub_leaves, sub_n, 16u);
                    if (sub_n == 0u) {
                        all_booths_collapsed = false;
                    } else {
                        booth_child_count += sub_n;
                        for (uint32_t si = 0; si < sub_n; ++si) {
                            int32_t shs = 1;
                            if (sub_leaves[si].px && read_booth_hold_state_seh(sub_leaves[si].px, shs) &&
                                (shs == 2 || shs == 3)) {
                                collapsed_hold_state = shs;
                            } else {
                                all_booths_collapsed = false;
                            }
                            release_sp_seh(sub_leaves[si]);
                        }
                    }
                } else {
                    all_booths_collapsed = false;
                }

                int32_t ch = 0, cw = 0;
                RectI crc{};
                fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(children[i].px, &crc);
                if (!crc.empty()) {
                    ch = crc.height();
                    cw = crc.width();
                }
                if (ch <= 0) read_child_slot_cur_dim_seh(parent_sp.px, children[i].px, true, ch);
                if (cw <= 0) read_child_slot_cur_dim_seh(parent_sp.px, children[i].px, false, cw);
                if (ch > 0) sum_child_h += ch;
                if (cw > max_child_w) max_child_w = cw;
            }
            if (booth_child_count == 0u) all_booths_collapsed = false;

            fn_at<FnDockCreate>(rva::kHelperDockCreate)(&split_sp);
            if (!split_sp.px) {
                release_sp_seh(parent_sp);
                return false;
            }

            void** svtbl = *reinterpret_cast<void***>(split_sp.px);
            auto fn_set_rect    = reinterpret_cast<FnSetRect>(svtbl[off::kViewVslotSetRect / sizeof(void*)]);
            auto fn_set_visible = reinterpret_cast<FnSetBool>(svtbl[off::kViewVslotSetVisible / sizeof(void*)]);
            auto fn_set_enabled = reinterpret_cast<FnSetBool>(svtbl[off::kViewVslotSetEnabled / sizeof(void*)]);

            const bool bottom_rooted = is_dock_rooted_in_bottom_shell_seh(parent_sp.px);
            fn_at<FnDockSetOrient>(rva::kHelperDockSetOrientation)(split_sp.px, static_cast<int32_t>(orient));
            fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags)(
                split_sp.px,
                bottom_rooted ? dock_flags::kNestedBottomSplit : dock_flags::kNestedSplit);
            fn_at<FnDockSet28C>(rva::kHelperDockSet28C)(split_sp.px, 1);
            fn_at<FnSetAutoResize>(rva::kHelperViewSetAutoResize)(split_sp.px, 0x0F);

            SDpiInfo parent_dpi{};
            init_and_read_dpi_seh(parent_sp.px, parent_dpi);
            fn_at<FnSetDpi>(rva::kHelperViewSetDpiInfo)(split_sp.px, &parent_dpi);

            RectI par_rc{};
            seh::read_pwview_rect_seh(parent_sp.px, par_rc);

            const int32_t row_w = !par_rc.empty() ? std::max<int32_t>(128, par_rc.width())
                : (max_child_w > 0 ? std::max<int32_t>(128, max_child_w) : 240);
            // Issue #115 #3a: Use saved outer row height if available; otherwise SUM all children's
            // heights (never first_rc.height() alone, which halved vertical nested splits!).
            int32_t row_h = 0;
            if (saved_outer_extent_px > 0) {
                row_h = std::max<int32_t>(64, saved_outer_extent_px);
            } else if (sum_child_h > 0) {
                const int32_t vdiv = (orient == DockOrient::Vertical) ? static_cast<int32_t>(child_count - 1u) * 4 : 0;
                row_h = std::max<int32_t>(64, sum_child_h + vdiv);
            } else {
                row_h = !par_rc.empty() ? std::max<int32_t>(120, par_rc.height() / 2) : 240;
            }
            const RectI split_rc{ 0, 0, row_w, row_h };

            fn_set_enabled(split_sp.px, 1);
            fn_set_visible(split_sp.px, any_child_visible ? 1 : 0);
            fn_set_rect(split_sp.px, &split_rc);

            // Insert split_sp before children[0] in parent_sp BEFORE moving children out,
            // so parent_sp NEVER drops to 0 slots.
            {
                BoostSp a{}, b{}, c{};
                seh::add_ref_strong_seh(parent_sp, a);
                seh::add_ref_strong_seh(children[0], b);
                seh::add_ref_strong_seh(split_sp, c);
                fn_at<FnDockInsert>(rva::kHelperDockInsertBefore)(&a, &b, &c);
            }
            // Restore split_sp's own visibility after InsertBefore (InsertAt forces 1) and
            // stamp its exact outer slot size in parent_sp.
            fn_set_visible(split_sp.px, any_child_visible ? 1 : 0);
            write_child_slot_cur_dim_seh(parent_sp.px, split_sp.px, true /* height */, row_h);
            write_child_slot_cur_dim_seh(parent_sp.px, split_sp.px, false /* width */, row_w);

            const int32_t div_total = static_cast<int32_t>(child_count - 1u) * 4;
            const int32_t avail_axis = std::max<int32_t>(
                static_cast<int32_t>(child_count) * 16,
                ((orient == DockOrient::Vertical) ? row_h : row_w) - div_total);

            for (uint32_t i = 0; i < child_count; ++i) {
                const float r = (ratios[i] > 0.0f && std::isfinite(ratios[i]))
                    ? ratios[i]
                    : (1.0f / static_cast<float>(child_count));
                const int32_t ext = std::max<int32_t>(16, static_cast<int32_t>(std::lround(r * static_cast<float>(avail_axis))));
                const RectI crc = (orient == DockOrient::Vertical)
                    ? RectI{ 0, 0, row_w, ext }
                    : RectI{ 0, 0, ext, row_h };
                void** cvt = *reinterpret_cast<void***>(children[i].px);
                reinterpret_cast<FnSetRect>(cvt[off::kViewVslotSetRect / sizeof(void*)])(children[i].px, &crc);

                BoostSp a{}, b{};
                seh::add_ref_strong_seh(split_sp, a);
                seh::add_ref_strong_seh(children[i], b);
                fn_at<FnDockAppend>(rva::kHelperDockAppend)(&a, &b);

                // Restore child's pre-reparent visibility (counteracting InsertAt @ 0x1C73108)
                // and preserve saved PWBooth SSize normalWidth (+0x338) & normalHeight (+0x348).
                reinterpret_cast<FnSetBool>(cvt[off::kViewVslotSetVisible / sizeof(void*)])(children[i].px, child_vis[i]);
                if (child_is_booth[i]) {
                    if (child_normal_w[i] > 0) write_booth_normal_dim_seh(children[i].px, false, child_normal_w[i]);
                    if (child_normal_h[i] > 0) write_booth_normal_dim_seh(children[i].px, true,  child_normal_h[i]);
                }
            }

            // Issue #115 #3b: Relax minW/minH FIRST, then apply exact ratio rects + slot curW/curH,
            // then run UpdateMinMax + Layout + SyncSlotCurrentSizes!
            const int32_t axis_ext = (orient == DockOrient::Vertical) ? row_h : row_w;
            const int32_t eff_min = compute_effective_drag_min_extent(axis_ext, min_pane_ext, orient);
            relax_split_dock_min_sizes_seh(split_sp.px, eff_min);
            sync_split_children_to_ratios_seh(split_sp.px, orient, ratios, child_count, min_pane_ext);

            // Re-stamp split_sp's exact outer row height in parent_sp before ancestor relayout.
            write_child_slot_cur_dim_seh(parent_sp.px, split_sp.px, true /* height */, row_h);
            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(parent_sp.px, 0);
            relayout_ancestor_docks_seh(split_sp.px);

            // If this bottom-dock split was saved collapsed (holdstate 2/3), remember its expanded height
            // and re-apply group collapse cleanly after layout.
            if (bottom_rooted) {
                record_bottom_expanded_height(reinterpret_cast<uint64_t>(split_sp.px), row_h);
                if (all_booths_collapsed && (collapsed_hold_state == 2 || collapsed_hold_state == 3)) {
                    sync_bottom_split_group_collapse_seh(
                        fn_at<FnBoothSetCollapse>(rva::kBoothSetCollapseState),
                        children[0].px, collapsed_hold_state, split_sp.px, parent_sp.px);
                }
            }

            out_split_sp = split_sp;
            split_sp = {};
            release_sp_seh(parent_sp);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_seh(split_sp);
            release_sp_seh(parent_sp);
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    uint32_t reconstruct_persisted_splits_seh(const std::vector<PersistedSplitEntry>& entries) noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !base_ || entries.empty()) {
            return 0u;
        }

        // Filter strictly to stable entries (pk_* and splitref_*); ignore stale v2 pointer IDs.
        std::vector<const PersistedSplitEntry*> stable;
        stable.reserve(entries.size());
        for (const auto& e : entries) {
            if (e.row_key.empty() || e.pane_keys.size() < 2u || e.pane_keys.size() != e.ratios.size()) continue;
            bool ok = true;
            for (const auto& pk : e.pane_keys) {
                if (!vpanel_codec::is_stable_pane_key(pk)) { ok = false; break; }
            }
            if (ok) stable.push_back(&e);
        }
        if (stable.empty()) return 0u;

        // Build live palettekind -> PWBooth* map from CSP's DockWindowManager.
        LivePaletteBoothMapSnap snap{};
        if (!collect_live_palette_booths_seh(snap)) return 0u;
        std::unordered_map<std::string, void*> kind_to_booth;
        for (uint32_t i = 0; i < snap.count; ++i) {
            kind_to_booth[snap.items[i].kind] = snap.items[i].booth;
        }

        // Topological bottom-up order: create child splitrefs before their parent split.
        std::unordered_map<std::string, size_t> by_key;
        for (size_t i = 0; i < stable.size(); ++i) {
            by_key[stable[i]->row_key] = i;
        }
        std::vector<size_t> order;
        std::vector<uint8_t> state(stable.size(), 0u); // 0=unvisited, 1=visiting, 2=done
        auto dfs = [&](auto&& self, size_t idx, uint32_t depth) -> void {
            if (idx >= stable.size() || state[idx] != 0u || depth > kMaxNestingDepth + 2u) return;
            state[idx] = 1u;
            for (const auto& pk : stable[idx]->pane_keys) {
                if (pk.rfind("splitref_", 0) == 0) {
                    auto it = by_key.find(pk.substr(9));
                    if (it != by_key.end()) self(self, it->second, depth + 1u);
                }
            }
            state[idx] = 2u;
            order.push_back(idx);
        };
        for (size_t i = 0; i < stable.size(); ++i) {
            if (state[i] == 0u) dfs(dfs, i, 0u);
        }

        reconstructing_splits_.store(true, std::memory_order_release);
        ScopedDeferredReconcile defer_guard(this);

        std::unordered_map<std::string, BoostSp> built_nodes;
        uint32_t restored_count = 0u;

        for (size_t oi : order) {
            const PersistedSplitEntry& e = *stable[oi];
            BoostSp  child_sps[kMaxSplitPanesPerRow]{};
            float    child_ratios[kMaxSplitPanesPerRow]{};
            uint32_t child_n = 0u;
            void*    common_parent = nullptr;
            bool     parent_ok = true;

            for (size_t pi = 0; pi < e.pane_keys.size() && child_n < kMaxSplitPanesPerRow; ++pi) {
                const std::string& pk = e.pane_keys[pi];
                BoostSp cand{};
                if (pk.rfind("splitref_", 0) == 0) {
                    auto it = built_nodes.find(pk.substr(9));
                    if (it == built_nodes.end() || !it->second.px) continue;
                    if (!seh::add_ref_strong_seh(it->second, cand)) continue;
                } else {
                    const auto kinds = vpanel_codec::split_stable_booth_key_kinds(pk);
                    void* found_booth = nullptr;
                    for (const auto& k : kinds) {
                        auto it = kind_to_booth.find(k);
                        if (it != kind_to_booth.end() && it->second) {
                            found_booth = it->second;
                            break;
                        }
                    }
                    if (!found_booth) continue;
                    // Reject floating / command-bar booths; accept docked side & bottom booths.
                    uint32_t bflags = 0u;
                    if (!seh::read_booth_flags_seh(found_booth, vtable_pwbooth_, bflags)) continue;
                    if ((bflags & 0x00C0u) != 0u || (bflags & 0x0140u) == 0x0140u) continue;
                    if (!get_shared_self_seh(found_booth, cand)) continue;
                }

                // Deduplicate identical live pointers (e.g. if two tabs merged into one booth).
                bool dup = false;
                for (uint32_t k = 0; k < child_n; ++k) {
                    if (child_sps[k].px == cand.px) { dup = true; break; }
                }
                if (dup) {
                    release_sp_seh(cand);
                    continue;
                }

                // Every child in a split must share the same live parent PWDock.
                BoostSp p_weak{};
                int32_t p_uses = 0;
                if (!seh::read_pwview_parent_weak_seh(cand.px, p_weak) || !p_weak.px ||
                    !seh::read_sp_uses_seh(p_weak.ctrl, p_uses) || p_uses <= 0 ||
                    !seh::validate_pwdock_seh(p_weak.px, vtable_pwdock_)) {
                    release_sp_seh(cand);
                    continue;
                }
                if (!common_parent) {
                    common_parent = p_weak.px;
                } else if (common_parent != p_weak.px) {
                    release_sp_seh(cand);
                    parent_ok = false;
                    break;
                }

                child_sps[child_n]    = cand;
                child_ratios[child_n] = e.ratios[pi];
                ++child_n;
            }

            if (parent_ok && common_parent && child_n >= 2u) {
                const int32_t min_ext = (e.orient == DockOrient::Vertical)
                    ? static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed))
                    : static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
                BoostSp created_sp{};
                if (create_split_from_live_children_seh(
                        common_parent, child_sps, child_ratios, child_n, e.orient, min_ext, e.outer_extent_px, created_sp) &&
                    created_sp.px) {
                    const uint64_t sid = reinterpret_cast<uint64_t>(created_sp.px);
                    const uint64_t pid = reinterpret_cast<uint64_t>(common_parent);
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        if (registry_.create_split(
                                sid, pid,
                                reinterpret_cast<uint64_t>(child_sps[0].px),
                                reinterpret_cast<uint64_t>(child_sps[1].px),
                                min_ext, e.row_key, e.orient, e.host_kind)) {
                            for (uint32_t ci = 2u; ci < child_n; ++ci) {
                                registry_.insert_pane_into_split(
                                    sid,
                                    reinterpret_cast<uint64_t>(child_sps[ci - 1u].px),
                                    reinterpret_cast<uint64_t>(child_sps[ci].px),
                                    SplitSide::Right, min_ext);
                            }
                            if (auto* g = registry_.find_mut(sid)) {
                                if (g->panes.size() == child_n) {
                                    for (uint32_t ci = 0; ci < child_n; ++ci) {
                                        g->panes[ci].ratio = child_ratios[ci];
                                    }
                                    normalize_pane_ratios(g->panes);
                                }
                            }
                            // Update any adopted nested child SplitGroup so its parent_dock_id
                            // and host_kind accurately link back to this newly created parent split.
                            for (uint32_t ci = 0; ci < child_n; ++ci) {
                                const uint64_t cid = reinterpret_cast<uint64_t>(child_sps[ci].px);
                                if (auto* cg = registry_.find_mut(cid)) {
                                    cg->parent_dock_id = sid;
                                    cg->host_kind      = SplitHostKind::NestedSplit;
                                }
                            }
                        }
                    }
                    built_nodes[e.row_key] = created_sp;
                    ++restored_count;
                    st_splits_restored_.fetch_add(1, std::memory_order_relaxed);
                }
            }

            for (uint32_t k = 0; k < child_n; ++k) {
                release_sp_seh(child_sps[k]);
            }
        }

        // Issue #115 #3c: Top-down ratio + layout sync pass (roots -> nested children)
        // so adopted child splits (e.g. Vertical split_0 inside Horizontal split_2) are
        // laid out and slot-synced at their final bounds instead of keeping stale pre-adoption rects!
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const PersistedSplitEntry& e = *stable[*it];
            auto bit = built_nodes.find(e.row_key);
            if (bit == built_nodes.end() || !bit->second.px) continue;

            // Unwrap any orphaned NestedSplit whose parent failed to restore and whose
            // orientation matches its live parent dock (preventing V-inside-V leftovers).
            if (e.host_kind == SplitHostKind::NestedSplit) {
                BoostSp pw{};
                int32_t pu = 0;
                DockOrient po = DockOrient::Horizontal;
                uint32_t pf = 0, ps = 0;
                if (seh::read_pwview_parent_weak_seh(bit->second.px, pw) && pw.px &&
                    seh::read_sp_uses_seh(pw.ctrl, pu) && pu > 0 &&
                    seh::read_pwdock_info_seh(pw.px, vtable_pwdock_, po, pf, ps) &&
                    !seh::is_nested_split_dock_seh(pw.px, vtable_pwdock_, vtable_dock_container_) &&
                    po == e.orient) {
                    unwrap_split_dock_into_parent_seh(bit->second.px);
                    std::lock_guard<std::mutex> lk(mu_);
                    registry_.erase_group(reinterpret_cast<uint64_t>(bit->second.px));
                    continue;
                }
            }

            const int32_t min_ext = (e.orient == DockOrient::Vertical)
                ? static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed))
                : static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
            sync_split_children_to_ratios_seh(
                bit->second.px, e.orient, e.ratios.data(),
                static_cast<uint32_t>(std::min<size_t>(e.ratios.size(), kMaxSplitPanesPerRow)),
                min_ext);

            // If this restored bottom root split is collapsed, re-apply stock collapsed height after the
            // top-down ratio sync pass so CenterVertShell's slot curH matches CSP's exact collapsed bar height.
            if (e.host_kind == SplitHostKind::BottomDock && is_bottom_split_collapsed_seh(bit->second.px)) {
                BoostSp leaves[16]{};
                uint32_t leaf_n = 0u;
                collect_leaf_booths_seh(bit->second.px, leaves, leaf_n, 16u);
                if (leaf_n > 0u && leaves[0].px) {
                    BoostSp root_split_sp{};
                    BoostSp center_shell_sp{};
                    if (find_bottom_root_split_for_booth_seh(leaves[0].px, root_split_sp, center_shell_sp) &&
                        root_split_sp.px == bit->second.px && center_shell_sp.px) {
                        int32_t hs = 0;
                        for (uint32_t li = 0; li < leaf_n; ++li) {
                            int32_t chs = 1;
                            if (leaves[li].px && read_booth_hold_state_seh(leaves[li].px, chs) && (chs == 2 || chs == 3)) {
                                hs = chs;
                                break;
                            }
                        }
                        if (hs == 2 || hs == 3) {
                            sync_bottom_split_group_collapse_seh(
                                fn_at<FnBoothSetCollapse>(rva::kBoothSetCollapseState),
                                leaves[0].px, hs, root_split_sp.px, center_shell_sp.px);
                        }
                    }
                    release_sp_seh(root_split_sp);
                    release_sp_seh(center_shell_sp);
                }
                for (uint32_t li = 0; li < leaf_n; ++li) release_sp_seh(leaves[li]);
            }
        }

        for (auto& kv : built_nodes) {
            release_sp_seh(kv.second);
        }
        reconstructing_splits_.store(false, std::memory_order_release);
        if (restored_count > 0u) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                post_restore_resync_entries_ = entries;
            }
            post_restore_resync_stamp_ms_ = GetTickCount64();
            post_restore_resync_pending_.store(true, std::memory_order_release);
            geom_dirty_.store(true, std::memory_order_release);
            refresh_live_split_geometries_ui_thread(true);
        }
        return restored_count;
    }

    // ---- Bottom-Dock Collapse & Post-Restore Resync Helpers ----
    bool is_dock_rooted_in_bottom_shell_seh(void* dock_px) const noexcept {
        if (!dock_px || !vtable_pwdock_) return false;
        __try {
            void* cur = dock_px;
            for (int hop = 0; hop < 16 && cur; ++hop) {
                DockOrient o = DockOrient::Horizontal;
                uint32_t f = 0, s = 0;
                if (!seh::read_pwdock_info_seh(cur, vtable_pwdock_, o, f, s)) break;
                BoostSp pw{};
                int32_t pu = 0;
                if (!seh::read_pwview_parent_weak_seh(cur, pw) || !pw.px ||
                    !seh::read_sp_uses_seh(pw.ctrl, pu) || pu <= 0) {
                    break;
                }
                DockChainNode n_cur{ o, f, true, false };
                DockChainNode n_par{};
                if (seh::read_pwdock_info_seh(pw.px, vtable_pwdock_, n_par.orient, n_par.flags, s)) {
                    n_par.is_pwdock = true;
                } else if (vtable_dock_container_ && seh::validate_pwview_seh(pw.px, vtable_dock_container_)) {
                    n_par.is_dock_container = true;
                }
                if (is_bottom_dock_host_node(n_cur, n_par)) return true;
                if (is_side_column_host_node(n_cur, n_par)) return false;
                cur = pw.px;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool find_bottom_root_split_for_booth_seh(
        void* booth,
        BoostSp& out_root_split,
        BoostSp& out_center_shell
    ) const noexcept {
        out_root_split   = {};
        out_center_shell = {};
        if (!base_ || !booth || !vtable_pwdock_) return false;
        __try {
            void* cur = booth;
            void* top_split_px = nullptr;
            void* center_px    = nullptr;
            for (int hop = 0; hop < 16 && cur; ++hop) {
                BoostSp pw{};
                int32_t pu = 0;
                if (!seh::read_pwview_parent_weak_seh(cur, pw) || !pw.px ||
                    !seh::read_sp_uses_seh(pw.ctrl, pu) || pu <= 0) {
                    break;
                }
                const auto nc = seh::classify_nested_split_dock_seh(pw.px, vtable_pwdock_, vtable_dock_container_);
                if (nc.is_managed_split && nc.root_host_kind == SplitHostKind::BottomDock) {
                    top_split_px = pw.px;
                    // Check if pw.px's direct parent is CenterVertShell
                    BoostSp gpw{};
                    int32_t gpu = 0;
                    if (seh::read_pwview_parent_weak_seh(pw.px, gpw) && gpw.px &&
                        seh::read_sp_uses_seh(gpw.ctrl, gpu) && gpu > 0) {
                        DockChainNode n_par{}, n_gp{};
                        uint32_t s = 0;
                        if (seh::read_pwdock_info_seh(gpw.px, vtable_pwdock_, n_par.orient, n_par.flags, s)) {
                            n_par.is_pwdock = true;
                            BoostSp ggpw{};
                            int32_t ggpu = 0;
                            if (seh::read_pwview_parent_weak_seh(gpw.px, ggpw) && ggpw.px &&
                                seh::read_sp_uses_seh(ggpw.ctrl, ggpu) && ggpu > 0 &&
                                seh::read_pwdock_info_seh(ggpw.px, vtable_pwdock_, n_gp.orient, n_gp.flags, s)) {
                                n_gp.is_pwdock = true;
                                if (is_bottom_dock_host_node(n_par, n_gp)) {
                                    center_px = gpw.px;
                                    break;
                                }
                            }
                        }
                    }
                }
                cur = pw.px;
            }
            if (!top_split_px || !center_px) return false;
            if (!get_shared_self_seh(top_split_px, out_root_split)) return false;
            if (!get_shared_self_seh(center_px, out_center_shell)) {
                release_sp_seh(out_root_split);
                return false;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_seh(out_root_split);
            release_sp_seh(out_center_shell);
            return false;
        }
    }

    void record_bottom_expanded_height(uint64_t split_id, int32_t h) noexcept {
        if (split_id == 0ULL || h < 64) return;
        std::lock_guard<std::mutex> lk(mu_);
        bottom_expanded_h_[split_id] = h;
    }

    int32_t get_bottom_expanded_height(uint64_t split_id) const noexcept {
        if (split_id == 0ULL) return 0;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = bottom_expanded_h_.find(split_id);
        return (it != bottom_expanded_h_.end()) ? it->second : 0;
    }

    void collect_leaf_booths_seh(
        void* dock_px,
        BoostSp* out_booths,
        uint32_t& io_count,
        uint32_t max_count = 16u,
        uint32_t depth = 0u
    ) const noexcept {
        if (!base_ || !dock_px || !out_booths || !vtable_pwdock_ ||
            depth > kMaxNestingDepth + 2u || io_count >= max_count) return;
        __try {
            DockOrient o = DockOrient::Horizontal;
            uint32_t f = 0, slots = 0;
            if (!seh::read_pwdock_info_seh(dock_px, vtable_pwdock_, o, f, slots)) return;
            for (uint32_t i = 0; i < slots && io_count < max_count; ++i) {
                BoostSp c{};
                if (!seh::read_pwdock_slot_sp_seh(dock_px, vtable_pwdock_, i, c) || !c.px) continue;
                if (vtable_pwbooth_ && seh::validate_pwview_seh(c.px, vtable_pwbooth_)) {
                    BoostSp strong{};
                    if (seh::add_ref_strong_seh(c, strong)) {
                        out_booths[io_count++] = strong;
                    }
                } else if (seh::validate_pwdock_seh(c.px, vtable_pwdock_)) {
                    collect_leaf_booths_seh(c.px, out_booths, io_count, max_count, depth + 1u);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool is_bottom_split_collapsed_seh(void* split_dock) const noexcept {
        if (!base_ || !split_dock || !vtable_pwbooth_) return false;
        BoostSp leaves[16]{};
        uint32_t leaf_n = 0u;
        collect_leaf_booths_seh(split_dock, leaves, leaf_n, 16u);
        bool any_collapsed = false;
        __try {
            for (uint32_t i = 0; i < leaf_n; ++i) {
                if (!leaves[i].px) continue;
                const int32_t hs = *reinterpret_cast<const int32_t*>(
                    reinterpret_cast<const uint8_t*>(leaves[i].px) + off::kBoothHoldState);
                if (hs == 2 || hs == 3) {
                    any_collapsed = true;
                    break;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        for (uint32_t i = 0; i < leaf_n; ++i) release_sp_seh(leaves[i]);
        return any_collapsed;
    }

    int32_t lookup_bottom_expanded_height_seh(void* split_dock) const noexcept {
        if (!split_dock) return 0;
        const int32_t cached = get_bottom_expanded_height(reinterpret_cast<uint64_t>(split_dock));
        if (cached >= 64) return cached;
        BoostSp leaves[16]{};
        uint32_t leaf_n = 0u;
        collect_leaf_booths_seh(split_dock, leaves, leaf_n, 16u);
        int32_t best_h = 0;
        __try {
            for (uint32_t i = 0; i < leaf_n; ++i) {
                if (!leaves[i].px) continue;
                int32_t nh = 0;
                if (read_booth_normal_dim_seh(leaves[i].px, true /* height */, nh) && nh > best_h) {
                    best_h = nh;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        for (uint32_t i = 0; i < leaf_n; ++i) release_sp_seh(leaves[i]);
        return best_h;
    }

    void upgrade_bottom_split_collapse_flags_seh(void* split_dock, uint32_t cur_flags) const noexcept {
        if (!base_ || !split_dock || !vtable_pwdock_) return;
        BoostSp leaves[16]{};
        uint32_t leaf_n = 0u;
        __try {
            using FnDockSetFlags  = void(__fastcall*)(void*, uint32_t);
            using FnBoothSetFlags = void(__fastcall*)(void*, uint32_t);
            using FnDockVoid      = void(__fastcall*)(void*);

            fn_at<FnDockSetFlags>(rva::kHelperDockSetFlags)(
                split_dock, cur_flags | dock_flags::kBottomCollapsibleBoothHost);
            collect_leaf_booths_seh(split_dock, leaves, leaf_n, 16u);
            auto fn_bflags = fn_at<FnBoothSetFlags>(rva::kHelperBoothSetFlags);
            for (uint32_t i = 0; i < leaf_n; ++i) {
                if (!leaves[i].px) continue;
                const uint32_t bf = *reinterpret_cast<const uint32_t*>(
                    reinterpret_cast<const uint8_t*>(leaves[i].px) + off::kBoothFlags);
                if ((bf & booth_flags::kDockedBottomBit) == 0u) {
                    fn_bflags(leaves[i].px, bf | booth_flags::kDockedBottomBit);
                }
            }
            fn_at<FnDockVoid>(rva::kHelperDockLayout)(split_dock);
            fn_at<FnDockVoid>(rva::kHelperViewInvalidate)(split_dock);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        for (uint32_t i = 0; i < leaf_n; ++i) release_sp_seh(leaves[i]);
    }

    void sync_bottom_split_group_collapse_seh(
        FnBoothSetCollapse orig_fn,
        void* trigger_booth,
        int32_t new_state,
        void* root_split,
        void* center_shell
    ) noexcept {
        if (!orig_fn || !base_ || !root_split || !center_shell) return;
        BoostSp leaves[16]{};
        uint32_t leaf_n = 0u;
        collect_leaf_booths_seh(root_split, leaves, leaf_n, 16u);
        if (leaf_n == 0u) {
            orig_fn(trigger_booth, new_state);
            return;
        }
        const uint64_t root_id = reinterpret_cast<uint64_t>(root_split);
        const int32_t  cached_exp_h = get_bottom_expanded_height(root_id);
        int32_t        recorded_exp_h = 0;
        __try {
            using FnGetRectParent = void(__fastcall*)(void*, RectI*);
            using FnGetLocalRect  = void(__fastcall*)(void*, RectI*);
            using FnSetRect       = void(__fastcall*)(void*, const RectI*);
            using FnDockUpdateMM  = void(__fastcall*)(void*, int32_t);
            using FnDockVoid      = void(__fastcall*)(void*);

            int32_t prev_state = 1;
            if (trigger_booth) {
                prev_state = *reinterpret_cast<const int32_t*>(
                    reinterpret_cast<const uint8_t*>(trigger_booth) + off::kBoothHoldState);
            }

            // Record expanded height before collapsing from expanded (state 1 -> 2/3)
            if (prev_state == 1 && (new_state == 2 || new_state == 3)) {
                RectI rrc{};
                fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(root_split, &rrc);
                int32_t cur_h = rrc.height();
                if (cur_h < 64) {
                    read_child_slot_cur_dim_seh(center_shell, root_split, true /* height */, cur_h);
                }
                if (cur_h >= 64) {
                    recorded_exp_h = cur_h;
                }
            }

            // Collapse/expand every leaf booth in the bottom split group in lockstep so
            // PWDock::UpdateMinMax sees uniform policyV and never hits inverted minH > maxH.
            // Note: PWBooth::SetCollapseState early-returns when hold_state == new_state (e.g. restore),
            // so refresh UpdateMinMax + Layout explicitly on already-matching leaves.
            auto sync_leaf = [&](void* leaf_px) noexcept {
                if (!leaf_px) return;
                int32_t cur_hs = 1;
                read_booth_hold_state_seh(leaf_px, cur_hs);
                if (cur_hs != new_state) {
                    orig_fn(leaf_px, new_state);
                } else {
                    fn_at<FnDockUpdateMM>(rva::kHelperBoothUpdateMinMax)(leaf_px, 0);
                    fn_at<FnDockVoid>(rva::kHelperBoothLayout)(leaf_px);
                }
            };
            if (trigger_booth) {
                sync_leaf(trigger_booth);
            }
            for (uint32_t i = 0; i < leaf_n; ++i) {
                if (leaves[i].px && leaves[i].px != trigger_booth) {
                    sync_leaf(leaves[i].px);
                }
            }

            // Propagate PWBooth collapsed/expanded minH/prefH/maxH bottom-up into CenterVertShell's slot
            // for root_split BEFORE reading target_h (PWDock::Layout inside orig_fn stretches leaf rects
            // back to root_split's old row height, so GetLocalRect(leaf) must NEVER be used for collapse!).
            update_nested_docks_minmax_bottom_up_seh(root_split, 0u);

            int32_t target_h = 0;
            int32_t fix_max_h = 0;
            if (new_state == 2 || new_state == 3) {
                int32_t slot_min_h = 0, slot_pref_h = 0, slot_max_h = 0;
                read_child_slot_dim_at_off_seh(center_shell, root_split, off::kSlotMinH,  slot_min_h);
                read_child_slot_dim_at_off_seh(center_shell, root_split, off::kSlotPrefH, slot_pref_h);
                read_child_slot_dim_at_off_seh(center_shell, root_split, off::kSlotMaxH,  slot_max_h);
                target_h = resolve_bottom_collapsed_height(new_state, slot_min_h, slot_pref_h, slot_max_h, fix_max_h);
            } else {
                if (cached_exp_h >= 64) {
                    target_h = cached_exp_h;
                } else {
                    for (uint32_t i = 0; i < leaf_n; ++i) {
                        if (!leaves[i].px) continue;
                        int32_t nh = 0;
                        if (read_booth_normal_dim_seh(leaves[i].px, true /* height */, nh) && nh > target_h) {
                            target_h = nh;
                        }
                    }
                    if (target_h < 64) {
                        for (uint32_t i = 0; i < leaf_n; ++i) {
                            if (!leaves[i].px) continue;
                            RectI lrc{};
                            fn_at<FnGetLocalRect>(rva::kHelperViewGetLocalRect)(leaves[i].px, &lrc);
                            if (lrc.height() > target_h) target_h = lrc.height();
                        }
                    }
                    target_h = std::max<int32_t>(64, target_h > 0 ? target_h : 240);
                }
            }

            // Resize root_split + stamp CenterVertShell's slot curH + re-layout CenterVertShell & children!
            RectI rrc{};
            fn_at<FnGetRectParent>(rva::kHelperViewGetRectParent)(root_split, &rrc);
            if (rrc.empty()) seh::read_pwview_rect_seh(root_split, rrc);
            const RectI new_rrc{ rrc.left, rrc.top, std::max<int32_t>(rrc.left + 64, rrc.right), rrc.top + target_h };
            void** rvt = *reinterpret_cast<void***>(root_split);
            reinterpret_cast<FnSetRect>(rvt[off::kViewVslotSetRect / sizeof(void*)])(root_split, &new_rrc);

            write_child_slot_cur_dim_seh(center_shell, root_split, true /* height */, target_h);
            if (fix_max_h > 0) {
                write_child_slot_dim_at_off_seh(center_shell, root_split, off::kSlotMaxH, fix_max_h);
            }
            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(root_split, 0);
            if (fix_max_h > 0) {
                write_child_slot_dim_at_off_seh(center_shell, root_split, off::kSlotMaxH, fix_max_h);
            }
            fn_at<FnDockUpdateMM>(rva::kHelperDockUpdateMinMax)(center_shell, 0);
            fn_at<FnDockVoid>(rva::kHelperDockLayout)(center_shell);
            layout_nested_child_docks_seh(root_split, 0u);
            if (new_state == 2 || new_state == 3) {
                for (uint32_t i = 0; i < leaf_n; ++i) {
                    if (leaves[i].px) fn_at<FnDockVoid>(rva::kHelperBoothLayout)(leaves[i].px);
                }
            }
            fn_at<FnDockVoid>(rva::kHelperViewInvalidate)(center_shell);
            geom_dirty_.store(true, std::memory_order_release);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st_seh_guards_.fetch_add(1, std::memory_order_relaxed);
        }
        if (recorded_exp_h >= 64) {
            record_bottom_expanded_height(root_id, recorded_exp_h);
        }
        for (uint32_t i = 0; i < leaf_n; ++i) release_sp_seh(leaves[i]);
    }

    void run_post_restore_resync_seh() noexcept {
        if (!initialized_.load(std::memory_order_acquire) || !base_) return;
        std::vector<PersistedSplitEntry> entries;
        {
            std::lock_guard<std::mutex> lk(mu_);
            entries.swap(post_restore_resync_entries_);
        }
        if (entries.empty()) return;

        SelfHealSnapshot snap{};
        if (!collect_palette_health_seh(nullptr, 0ULL, snap) || snap.split_dock_count == 0u) return;

        // Re-apply saved ratios top-down onto matching live splits so startup window-size settling
        // (e.g. main window maximizing after ApplyWorkspace) preserves exact narrow-pane ratios.
        std::unordered_map<uint64_t, std::vector<std::string>> booth_kinds;
        {
            LivePaletteBoothMapSnap bsnap{};
            if (collect_live_palette_booths_seh(bsnap)) {
                for (uint32_t i = 0; i < bsnap.count; ++i) {
                    booth_kinds[reinterpret_cast<uint64_t>(bsnap.items[i].booth)].emplace_back(bsnap.items[i].kind);
                }
            }
        }

        for (uint32_t i = 0; i < snap.split_dock_count; ++i) {
            void* sd = snap.split_docks[i];
            LiveSplitNodeSnap info{};
            if (!inspect_live_split_node_seh(sd, info) || info.child_count < 2u) continue;
            if (info.host_kind == SplitHostKind::BottomDock && is_bottom_split_collapsed_seh(sd)) continue;

            for (const auto& e : entries) {
                if (e.orient != info.orient || e.pane_keys.size() != info.child_count ||
                    e.ratios.size() != info.child_count) continue;
                bool matched = true;
                for (uint32_t ci = 0; ci < info.child_count; ++ci) {
                    if (e.pane_keys[ci].rfind("pk_", 0) == 0) {
                        auto it = booth_kinds.find(reinterpret_cast<uint64_t>(info.children[ci]));
                        const std::string stable = (it != booth_kinds.end())
                            ? vpanel_codec::make_stable_booth_key(it->second)
                            : std::string{};
                        if (stable.empty() || stable != e.pane_keys[ci]) {
                            matched = false;
                            break;
                        }
                    } else if (e.pane_keys[ci].rfind("splitref_", 0) == 0) {
                        if (!seh::validate_pwdock_seh(info.children[ci], vtable_pwdock_)) {
                            matched = false;
                            break;
                        }
                    }
                }
                if (matched) {
                    const int32_t min_ext = (e.orient == DockOrient::Vertical)
                        ? static_cast<int32_t>(min_pane_height_.load(std::memory_order_relaxed))
                        : static_cast<int32_t>(min_pane_width_.load(std::memory_order_relaxed));
                    sync_split_children_to_ratios_seh(sd, e.orient, e.ratios.data(), info.child_count, min_ext);
                    break;
                }
            }
        }
        geom_dirty_.store(true, std::memory_order_release);
    }

    void persist_splits_locked_best_effort() noexcept {
        std::wstring path;
        std::vector<PersistedSplitEntry> entries;
        if (base_) {
            entries = snapshot_live_splits_stable();
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ini_path_.empty()) return;
            path = ini_path_;
            if (!base_) {
                entries = export_registry_to_persisted(registry_);
            }
            // Never overwrite a non-empty on-disk split backup with an empty snapshot while disabled.
            if (!enabled_latch_.load(std::memory_order_acquire) && entries.empty() && !loaded_persisted_.empty()) {
                return;
            }
            loaded_persisted_ = entries;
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
    std::atomic<bool>     enabled_latch_{false};
    std::atomic<bool>     needs_startup_heal_{false};
    std::atomic<uint32_t> min_pane_width_{kDefaultMinPaneWidthPx};
    std::atomic<uint32_t> min_pane_height_{kDefaultMinPaneHeightPx};

    uintptr_t             base_                  = 0;
    uintptr_t             vtable_pwdock_         = 0;
    uintptr_t             vtable_dock_container_ = 0;
    uintptr_t             vtable_pwbooth_        = 0;
    uintptr_t             vtable_pwsash_         = 0;
    int32_t               drop_view_evt_id_      = 0;

    mutable std::mutex               mu_;
    PendingSplit                     pending_{};
    uint64_t                         last_parent_dock_id_   = 0;
    SplitRegistry                    registry_;
    std::wstring                     ini_path_;
    std::vector<PersistedSplitEntry> loaded_persisted_;
    std::vector<PersistedSplitEntry> pending_legacy_restore_splits_;
    std::vector<PersistedSplitEntry> saved_splits_before_disable_;
    std::vector<PersistedSplitEntry> post_restore_resync_entries_;
    std::unordered_map<uint64_t, int32_t> bottom_expanded_h_;
    std::atomic<bool>                post_restore_resync_pending_{false};
    uint64_t                         post_restore_resync_stamp_ms_ = 0ULL;
    std::atomic<bool>                reconstructing_splits_{false};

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
    std::atomic<int32_t>       drag_orient_{static_cast<int32_t>(DockOrient::Horizontal)};

    VerticalDividerHit         hover_hit_{};
    HWND                       hover_host_            = nullptr;
    RectI                      hover_strip_client_rc_{};
    std::atomic<bool>          hover_active_{false};
    std::atomic<HWND>          hover_host_hwnd_{nullptr};
    std::atomic<int32_t>       hover_orient_{static_cast<int32_t>(DockOrient::Horizontal)};
    std::atomic<int32_t>       hover_client_left_{0};
    std::atomic<int32_t>       hover_client_top_{0};
    std::atomic<int32_t>       hover_client_right_{0};
    std::atomic<int32_t>       hover_client_bottom_{0};

    HCURSOR                    cur_sizewe_             = nullptr;
    HCURSOR                    cur_sizens_             = nullptr;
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
    mutable std::atomic<uint64_t> st_divider_lock_blocks_{0};
    // Test-only override of CSP's Fix width/height globals: bit31 = override active,
    // bit0 = fix width, bit1 = fix height. 0 => read the live CSP globals.
    std::atomic<uint32_t> lock_override_for_test_{0u};
    std::atomic<uint64_t> st_blobs_sanitized_load_{0};
    std::atomic<uint64_t> st_blobs_sanitized_save_{0};
    std::atomic<uint64_t> st_splits_restored_{0};
    std::atomic<uint64_t> st_splits_flattened_off_{0};
    std::atomic<uint64_t> st_splits_dropped_save_{0};
};

} // namespace vpanel

using VerticalPanelDockEngine = vpanel::VerticalPanelDockEngine;
using VerticalPanelDockStats  = vpanel::VerticalPanelDockStats;

} // namespace csp_turbo
