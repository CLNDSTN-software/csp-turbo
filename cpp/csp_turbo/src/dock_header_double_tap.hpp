#pragma once

// ============================================================================
// CSP-Turbo Feature: Double-Tap Header Bar to Collapse Dock (experimental)
// ============================================================================
// Double-tapping (mouse, Wintab pen, or Windows Ink) a docked palette area's
// header bar toggles its collapse state through the same code path Clip Studio
// Paint runs when its own collapse chevron button is clicked. Double-tapping the
// collapsed bar expands it again.
//
// Verified against CLIPStudioPaint.exe 5.2.1.0 (read-only disassembly + read-only
// live memory snapshot of a running session):
//
//   Side dock columns (left / right): PWDockContainer (vtable 0x4CDA7D0)
//     +0x258 BoostSp<PWDockDragBar> (vtable 0x4CF40E8): the 20 px header strip at
//            the top of the column. State at PWDockDragBar+0x278 (1 = expanded,
//            2 = icon strip, 3 = collapsed 14 px bar), mirrored by container+0x2A0.
//     +0x268 BoostSp<PWDockTabBar> (vtable 0x4CDA388): the vertical icon strip below
//            the drag bar in state 2. +0x270..+0x278 holds BoostSp<PWDockTab> (vtable
//            0x4CD9F40); empty space below the last icon has no stock left double-click
//            action and routes double-taps through the owning PWDockDragBar.
//       PWDockDragBar+0x240 chevron button -> 0x1E85510 -> 0x1E83460:
//            state = (state == 3) ? 1 : 3, refresh, notify container (event 0x5F95520).
//       PWDockDragBar+0x250 icon button    -> 0x1E85590 -> 0x1E834C0:
//            2 -> 1, 1 -> 2 (no-op in 3), refresh, notify container.
//       PWDockDragBar+0x260 alt icon btn   -> 0x1E85610 (inline, same 1 <-> 2).
//       PWDockContainer notify handler 0x1C8E6D0 applies the state synchronously
//            (0x1C947F0 -> relayout 0x1C94490 -> 0x1C94AB0 -> notify parent).
//
//   Bottom docks (and bottom Side-by-Side split rows): PWBooth (vtable 0x4CDB378,
//     booth flags +0x2A8 & 0x4) +0x258 BoostSp<PWBoothDragBar> (vtable 0x4CF4998):
//            a 20 px vertical strip on the left edge of the palette. State at
//            PWBoothDragBar+0x270, mirrored by PWBooth+0x334.
//       PWBoothDragBar button handler 0x1E8BFA0 (child-button "clicked" event 0x5F7FBA0):
//            +0x240 button: state = (state == 3) ? 1 : 3
//            +0x250 button: 2 -> 1, 1 -> 2 (clears +0x274 when +0x27C), no-op in 3
//            +0x260 button: 2 -> 1, 1 -> 2 (sets +0x274 when +0x27C), no-op in 3
//            each: SetState 0x1E8B510 (+0x270, icons 0x1E8CA40/0x1E8C630/0x1E8CBC0),
//            then PWView notify 0x19F80A0(dragbar, SymId(0x5F95618)).
//       PWBooth::OnCreate 0x1CA8410 binds that event to 0x1CAC1F0, which calls
//            PWBooth::SetCollapseState 0x1CA7340(booth, dragbar+0x270).
//
//   Side-docked booths (flags 0x3) and floating / Command Bar booths (flags & 0x40)
//   keep their PWBoothDragBar hidden (1x1 rect): they have no per-booth header, so
//   they are never candidates. PWBoothHandyBar (vtable 0x4CF4DE8, PWBooth+0x278 and
//   +0x288) is a grip-icon view with no input handlers and is not the header.
//
//   Stock double-click: PWBoothDragBar (0x1E8BB70), PWDockDragBar (0x1E84BD0) and
//   PWBoothTabBar (0x1CBAAD0) all treat both left-press event ids (0x5F80278 /
//   0x5F802A0) identically as "press"; none has a double-click action. A press then
//   a drag past CSP's threshold starts the native dock drag (0x5F95640 / 0x5F95548),
//   which this feature never intercepts: Tap 1 passes straight through to CSP and a
//   Tap 1 that moves more than 8 px is cancelled.
//
// Safety:
//   - Pure detector / hit-test / decision logic is free of CSP memory and unit tested.
//   - Every live CSP read and native call runs inside __try/__except leaf helpers.
//   - All native call targets are verified byte-for-byte at init; any mismatch keeps
//     the feature fully stock (pass-through) for the session.
//   - Only the second tap of a recognised double tap is consumed (plus its own
//     synthetic duplicates), so CSP never sees a stray press after the layout moves.
// ============================================================================

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "vertical_panel_dock.hpp"
#include "crash_shield.hpp"

namespace csp_turbo {
namespace dock_dbltap {

using vpanel::BoostSp;
using vpanel::RectI;

// ----------------------------------------------------------------------------
// 1. Verified CSP 5.2.1.0 RVAs and offsets
// ----------------------------------------------------------------------------
namespace rva {
inline constexpr uint64_t kVtablePWBoothDragBar      = 0x4CF4998ULL;
inline constexpr uint64_t kVtablePWBoothTabBar       = 0x4CDBC88ULL;
inline constexpr uint64_t kVtablePWBoothTab          = 0x4CDB840ULL;
inline constexpr uint64_t kVtablePWDockDragBar       = 0x4CF40E8ULL;
inline constexpr uint64_t kVtablePWDockTabBar        = 0x4CDA388ULL;
inline constexpr uint64_t kVtablePWDockTab           = 0x4CD9F40ULL;
inline constexpr uint64_t kVtablePWDock              = vpanel::rva::kVtablePWDock;          // 0x4CD9940
inline constexpr uint64_t kVtablePWDockContainer     = vpanel::rva::kVtablePWDockContainer; // 0x4CDA7D0
inline constexpr uint64_t kVtablePWBooth             = vpanel::rva::kVtablePWBooth;         // 0x4CDB378
inline constexpr uint64_t kFnDockDragBarToggleCollapse = 0x1E83460ULL; // void(PWDockDragBar*): +0x240 chevron body
inline constexpr uint64_t kFnDockDragBarToggleIconize  = 0x1E834C0ULL; // void(PWDockDragBar*): +0x250 icon body
inline constexpr uint64_t kFnBoothDragBarSetState      = 0x1E8B510ULL; // void(PWBoothDragBar*, int32_t state)
inline constexpr uint64_t kFnBoothDragBarRefreshIcons  = 0x1E8C630ULL; // void(PWBoothDragBar*)
inline constexpr uint64_t kFnViewNotify                = 0x19F80A0ULL; // void(PWView*, int32_t sym_id)
inline constexpr uint64_t kSymBoothDragBarCollapse     = 0x5F95618ULL; // event symbol anchor (SymIdGet)
} // namespace rva

namespace off {
inline constexpr size_t kOwnerHeaderSp          = 0x258; // PWBooth / PWDockContainer -> BoostSp<header drag bar>
inline constexpr size_t kContainerTabBarSp      = 0x268; // PWDockContainer -> BoostSp<PWDockTabBar> (state-2 vertical icon strip)
inline constexpr size_t kDockTabBarTabsBegin    = 0x270; // PWDockTabBar -> BoostSp<PWDockTab>* begin
inline constexpr size_t kDockTabBarTabsEnd      = 0x278; // PWDockTabBar -> BoostSp<PWDockTab>* end
inline constexpr size_t kBoothTabBarSp          = 0x268; // PWBooth -> BoostSp<PWBoothTabBar> (horizontal top strip)
inline constexpr size_t kTabBarMenuBtnSp        = 0x248; // PWBoothTabBar -> BoostSp<PWMenuButton> left menu button
inline constexpr size_t kTabBarOverflowBtnSp    = 0x278; // PWBoothTabBar -> BoostSp<PWMenuButton> right overflow button
inline constexpr size_t kTabBarTabsBegin        = 0x288; // PWBoothTabBar -> BoostSp<PWBoothTab>* begin
inline constexpr size_t kTabBarTabsEnd          = 0x290; // PWBoothTabBar -> BoostSp<PWBoothTab>* end
inline constexpr size_t kHeaderButton0          = 0x240; // BoostSp<PWPushButton> collapse chevron (1 <-> 3)
inline constexpr size_t kHeaderButtonStride     = 0x10;  // +0x250 icon (1 <-> 2), +0x260 alt icon (1 <-> 2)
inline constexpr size_t kBoothDragBarState      = 0x270; // int32_t 1/2/3
inline constexpr size_t kBoothDragBarAltDir     = 0x274; // int32_t icon direction flag
inline constexpr size_t kBoothDragBarAltEnabled = 0x27C; // int32_t alt-button mode
inline constexpr size_t kDockDragBarState       = 0x278; // int32_t 1/2/3
} // namespace off

// Exact prologues of every native function this feature calls (verified at init).
inline constexpr uint8_t kPrologueDockToggleCollapse[14] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xB8, 0x01, 0x00, 0x00, 0x00 };
inline constexpr uint8_t kPrologueDockToggleIconize[12] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x81, 0x78, 0x02, 0x00, 0x00 };
inline constexpr uint8_t kPrologueBoothSetState[15] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x39, 0x91, 0x70, 0x02, 0x00, 0x00 };
inline constexpr uint8_t kPrologueBoothRefreshIcons[15] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x48, 0x89, 0x70, 0x18, 0x48, 0x89, 0x78, 0x20 };
inline constexpr uint8_t kPrologueViewNotify[14] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x55, 0x56, 0x57, 0x48, 0x83, 0xEC, 0x70, 0x8B, 0xFA };

// ----------------------------------------------------------------------------
// 2. Tunables (stylus-friendly double tap)
// ----------------------------------------------------------------------------
inline constexpr uint64_t kTapWindowMs   = 400ULL;  // press-to-press window
inline constexpr int32_t  kTapRadiusPx   = 24;      // max distance between the two presses
inline constexpr uint64_t kDebounceMs    = 45ULL;   // duplicate (synthetic / bounce) press absorber
inline constexpr int32_t  kDragCancelPx  = 8;       // Tap 1 moving further than this is a drag, not a tap
inline constexpr int32_t  kButtonPadPx   = 2;       // chevron button exclusion padding
inline constexpr uint64_t kSwallowMaxMs  = 1500ULL; // hard cap on post-fire duplicate swallowing
inline constexpr uint64_t kCacheTtlMs    = 250ULL;  // header geometry cache lifetime
inline constexpr size_t   kMaxCandidates = 48u;
inline constexpr int32_t  kMinHeaderPx   = 10;      // degenerate bars (e.g. an empty 5 px column) are ignored
inline constexpr int      kButtonSlots   = 3;

// ----------------------------------------------------------------------------
// 3. Pure decision model (no CSP memory)
// ----------------------------------------------------------------------------
enum class HeaderKind : uint8_t {
    None        = 0,
    DockColumn  = 1, // PWDockDragBar at the top of a left / right dock column
    BoothBar    = 2, // PWBoothDragBar vertical left strip on a bottom-docked palette
    BoothTabBar = 3, // PWBoothTabBar horizontal top header strip on a bottom-docked palette (e.g. Timeline)
    DockTabBar  = 4, // PWDockTabBar empty vertical strip below icons on a semi-collapsed side column
};

// Target state when double-tapping an expanded (state 1) dock header.
enum class CollapseTarget : uint8_t {
    Full          = 0, // collapse to thin bar (state 3), falling back to state 2 if no collapse chevron
    SemiCollapsed = 1, // collapse to icon strip (state 2), falling back to state 3 if no iconize button
};

// Button slot whose stock click the double tap reproduces.
enum class HeaderButton : uint8_t {
    None       = 0,
    Collapse   = 1, // +0x240: 1 <-> 3 (collapse to the thin bar)
    Iconize    = 2, // +0x250: 1 <-> 2 (icon strip)
    IconizeAlt = 3, // +0x260: 1 <-> 2 (alternate icon button)
};

struct HeaderToggle {
    HeaderButton button    = HeaderButton::None;
    int32_t      new_state = 0;
    constexpr bool valid() const noexcept { return button != HeaderButton::None && new_state >= 1 && new_state <= 3; }
};

// Picks the visible chevron CSP itself would use for this state and configured collapse target.
// State 1 collapses to state 3 (Full) or state 2 (SemiCollapsed), falling back to whichever
// collapse button is visible. States 2 and 3 always expand back to state 1. No visible matching
// button => not collapsible here => no action (100% pass-through).
constexpr HeaderToggle resolve_header_toggle(
    HeaderKind kind, int32_t state, bool vis_collapse, bool vis_iconize, bool vis_iconize_alt,
    CollapseTarget target = CollapseTarget::Full) noexcept {
    if (kind == HeaderKind::None) return {};
    // The PWDockDragBar alt button has no standalone body to call; only PWBoothDragBar supports it.
    const bool alt_ok = vis_iconize_alt && (kind == HeaderKind::BoothBar || kind == HeaderKind::BoothTabBar);
    switch (state) {
    case 1:
        if (target == CollapseTarget::SemiCollapsed) {
            if (vis_iconize)  return { HeaderButton::Iconize, 2 };
            if (alt_ok)       return { HeaderButton::IconizeAlt, 2 };
            if (vis_collapse) return { HeaderButton::Collapse, 3 };
            return {};
        }
        if (vis_collapse) return { HeaderButton::Collapse, 3 };
        if (vis_iconize)  return { HeaderButton::Iconize, 2 };
        if (alt_ok)       return { HeaderButton::IconizeAlt, 2 };
        return {};
    case 3:
        if (vis_collapse) return { HeaderButton::Collapse, 1 };
        return {};
    case 2:
        if (vis_iconize)  return { HeaderButton::Iconize, 1 };
        if (alt_ok)       return { HeaderButton::IconizeAlt, 1 };
        if (vis_collapse) return { HeaderButton::Collapse, 3 };
        return {};
    default:
        return {};
    }
}

// Reconciles a mid-pair state change (e.g. CSP's touch-expanded hitbox toggling the dock on
// Tap 1 release) so Tap 2 still reaches the state intended at Tap 1 instead of double-flipping.
constexpr HeaderToggle reconcile_header_toggle(
    HeaderKind kind, int32_t live_state, int32_t desired_state,
    bool vis_collapse, bool vis_iconize, bool vis_iconize_alt) noexcept {
    if (kind == HeaderKind::None || live_state < 1 || live_state > 3 || desired_state < 1 || desired_state > 3) {
        return {};
    }
    if (live_state == desired_state) return { HeaderButton::None, desired_state };
    const bool alt_ok = vis_iconize_alt && (kind == HeaderKind::BoothBar || kind == HeaderKind::BoothTabBar);
    if (desired_state == 1) {
        if (live_state == 3 && vis_collapse) return { HeaderButton::Collapse, 1 };
        if (live_state == 2) {
            if (vis_iconize) return { HeaderButton::Iconize, 1 };
            if (alt_ok)      return { HeaderButton::IconizeAlt, 1 };
        }
        return {};
    }
    if (desired_state == 3) {
        if ((live_state == 1 || live_state == 2) && vis_collapse) return { HeaderButton::Collapse, 3 };
        return {};
    }
    // desired_state == 2
    if (live_state == 1) {
        if (vis_iconize) return { HeaderButton::Iconize, 2 };
        if (alt_ok)      return { HeaderButton::IconizeAlt, 2 };
    }
    return {};
}

// Screen-space snapshot of one header bar (trivially copyable; filled by the live
// enumerator or by tests).
struct HeaderCandidate {
    uint64_t   id         = 0;              // header view address (identity across taps)
    uint64_t   action_bar = 0;              // toggle target view (0 => use id; TabBar => owning DragBar)
    HeaderKind kind       = HeaderKind::None;
    int32_t    state      = 0;              // 1 expanded, 2 icon strip, 3 collapsed bar
    RectI      bar{};                       // header screen rect
    RectI      btn[kButtonSlots]{};         // chevron button screen rects
    bool       btn_vis[kButtonSlots]{};     // chevron button visible flags
    uint64_t   host_root  = 0;              // root HWND of the window hosting the header (0 = unknown)

    constexpr HeaderToggle toggle(CollapseTarget target = CollapseTarget::Full) const noexcept {
        return resolve_header_toggle(kind, state, btn_vis[0], btn_vis[1], btn_vis[2], target);
    }
};

enum class HeaderHit : uint8_t { Miss = 0, Bar = 1, Button = 2 };

constexpr HeaderHit classify_header_point(const HeaderCandidate& c, int32_t x, int32_t y) noexcept {
    if (c.kind == HeaderKind::None || c.bar.empty() || !c.bar.contains(x, y)) return HeaderHit::Miss;
    // In semi-collapsed mode (state 2), both chevrons sit inside a compact 40-44 px bar;
    // PWPushButton hit-testing is exact to [l, r) x [t, b), so omitting extra padding preserves
    // the full non-button gap without ever overlapping a direct chevron click.
    const int32_t pad = (c.state == 2) ? 0 : kButtonPadPx;
    for (int i = 0; i < kButtonSlots; ++i) {
        if (!c.btn_vis[i] || c.btn[i].empty()) continue;
        const RectI p{ c.btn[i].left - pad, c.btn[i].top - pad,
                       c.btn[i].right + pad, c.btn[i].bottom + pad };
        if (p.contains(x, y)) return HeaderHit::Button;
    }
    return HeaderHit::Bar;
}

struct HeaderLookup {
    int32_t   index = -1;
    HeaderHit hit   = HeaderHit::Miss;
};

inline HeaderLookup find_header_at(const HeaderCandidate* cands, size_t n, int32_t x, int32_t y) noexcept {
    HeaderLookup r{};
    if (!cands) return r;
    for (size_t i = 0; i < n; ++i) {
        const HeaderHit h = classify_header_point(cands[i], x, y);
        if (h != HeaderHit::Miss) {
            r.index = static_cast<int32_t>(i);
            r.hit   = h;
            return r;
        }
    }
    return r;
}

// A collapsed side column's thin strip replaces its header rect only when it is a plausible
// strip: same left/right edges as the header (within 2 px), no wider than 64 px (up to 300%+ DPI), and taller.
constexpr bool expand_collapsed_strip(const RectI& header, const RectI& strip) noexcept {
    if (strip.empty() || header.empty()) return false;
    const int32_t dl = strip.left - header.left;
    const int32_t dr = strip.right - header.right;
    return dl >= -2 && dl <= 2 && dr >= -2 && dr <= 2 && strip.width() <= 64 &&
           strip.top <= header.top && strip.bottom > header.bottom;
}

// A collapsed bottom dock (state 3) shrinks to a thin horizontal strip whose left
// PWBoothDragBar (~20 px) is covered by its chevron button: expand the hit rect to the
// whole horizontal strip so double-tapping anywhere along it expands the dock back.
constexpr bool expand_collapsed_bottom_strip(const RectI& header, const RectI& strip) noexcept {
    if (strip.empty() || header.empty()) return false;
    const int32_t dt = strip.top - header.top;
    const int32_t db = strip.bottom - header.bottom;
    return dt >= -6 && dt <= 6 && db >= -6 && db <= 6 && strip.height() <= 64 &&
           strip.left <= header.left + 2 && strip.right > header.right;
}

// Computes the double-tap hit strip on a bottom palette's horizontal PWBoothTabBar:
// - Always excludes the left menu button (+0x248) and any visible right overflow button (+0x278).
// - Requires at least 1 visible tab (fail-closed if tab enumeration fails).
// - For multi-tab palettes (tab_n >= 2) or compact mode (state != 1), excludes every visible tab
//   so switching tabs or opening compact tab popups never collapses the dock.
// - For single-tab expanded bottom palettes (such as Timeline), both the single title tab and all
//   empty horizontal bar space to its right respond to double-tap.
constexpr RectI compute_tabbar_hit_strip(
    const RectI& tabbar, int32_t state,
    const RectI& menu_btn, bool menu_vis,
    const RectI& overflow_btn, bool overflow_vis,
    const RectI* tabs, size_t tab_n) noexcept {
    if (tabbar.empty() || tab_n == 0 || !tabs || tabbar.height() < kMinHeaderPx) return {};
    int32_t left  = tabbar.left;
    int32_t right = tabbar.right;
    if (menu_vis && !menu_btn.empty() && menu_btn.right > left) {
        const int32_t m_r = menu_btn.right + kButtonPadPx;
        if (m_r > left) left = m_r;
    }
    if (tab_n >= 2 || state != 1) {
        for (size_t i = 0; i < tab_n; ++i) {
            if (tabs[i].empty()) continue;
            const int32_t t_r = tabs[i].right + kButtonPadPx;
            if (t_r > left) left = t_r;
        }
    }
    if (overflow_vis && !overflow_btn.empty() && overflow_btn.left < right) {
        const int32_t o_l = overflow_btn.left - kButtonPadPx;
        if (o_l < right) right = o_l;
    }
    if (right - left < kMinHeaderPx) return {};
    return RectI{ left, tabbar.top, right, tabbar.bottom };
}

// Computes the empty vertical double-tap strip below all visible PWDockTab icons on a
// semi-collapsed (state 2) side column's PWDockTabBar. Fails closed if tab_n == 0 so
// icons are never mistakenly covered, and imposes no width cap (safe at all DPI scales).
constexpr RectI compute_dock_tabbar_hit_strip(
    const RectI& tabbar, const RectI* tabs, size_t tab_n) noexcept {
    if (tabbar.empty() || tab_n == 0 || !tabs ||
        tabbar.width() < kMinHeaderPx || tabbar.height() < kMinHeaderPx) {
        return {};
    }
    int32_t top = tabbar.top;
    for (size_t i = 0; i < tab_n; ++i) {
        if (tabs[i].empty()) continue;
        const int32_t t_b = tabs[i].bottom + kButtonPadPx;
        if (t_b > top) top = t_b;
    }
    if (tabbar.bottom - top < kMinHeaderPx) return {};
    return RectI{ tabbar.left, top, tabbar.right, tabbar.bottom };
}

constexpr int64_t dist_sq(int32_t ax, int32_t ay, int32_t bx, int32_t by) noexcept {
    const int64_t dx = static_cast<int64_t>(ax) - bx;
    const int64_t dy = static_cast<int64_t>(ay) - by;
    return dx * dx + dy * dy;
}

// Self-contained double-tap detector (press-to-press timing, radius, debounce, drag cancel).
class DoubleTapDetector {
public:
    enum class DownResult : uint8_t {
        Ignored  = 0, // press outside any eligible header: pending tap cleared
        FirstTap = 1, // armed: waiting for the second tap on the same header
        Fire     = 2, // valid double tap: toggle now
        Bounce   = 3, // duplicate press inside the debounce window: ignored
    };

    DownResult on_down(int32_t x, int32_t y, uint64_t t_ms, uint64_t target) noexcept {
        if (last_down_t_ != 0ULL && t_ms >= last_down_t_ && (t_ms - last_down_t_) < kDebounceMs &&
            dist_sq(x, y, last_down_x_, last_down_y_) <= int64_t{kTapRadiusPx} * kTapRadiusPx) {
            return DownResult::Bounce;
        }
        last_down_t_ = t_ms;
        last_down_x_ = x;
        last_down_y_ = y;
        press_x_       = x;
        press_y_       = y;
        press_dragged_ = false;

        if (target == 0ULL) {
            pressed_ = false;
            clear_tap1();
            return DownResult::Ignored;
        }
        if (has_tap1_ && tap1_target_ == target && t_ms >= tap1_t_ && (t_ms - tap1_t_) <= kTapWindowMs &&
            dist_sq(x, y, tap1_x_, tap1_y_) <= int64_t{kTapRadiusPx} * kTapRadiusPx) {
            pressed_ = false;
            clear_tap1(); // a third tap starts a fresh pair: never re-toggles
            return DownResult::Fire;
        }
        pressed_     = true;
        has_tap1_    = true;
        tap1_target_ = target;
        tap1_t_      = t_ms;
        tap1_x_      = x;
        tap1_y_      = y;
        return DownResult::FirstTap;
    }

    void on_move(int32_t x, int32_t y) noexcept {
        if (!pressed_ || press_dragged_) return;
        if (dist_sq(x, y, press_x_, press_y_) > int64_t{kDragCancelPx} * kDragCancelPx) {
            press_dragged_ = true; // dragging the header (undock / move): never a tap
            clear_tap1();
        }
    }

    void on_up(int32_t x, int32_t y) noexcept {
        if (!pressed_) return;
        on_move(x, y);
        pressed_ = false;
    }

    void reset() noexcept { *this = DoubleTapDetector{}; }

    bool pressed() const noexcept { return pressed_; }
    bool has_pending_tap() const noexcept { return has_tap1_; }
    bool armed() const noexcept { return pressed_ || has_tap1_; }
    uint64_t pending_target() const noexcept { return has_tap1_ ? tap1_target_ : 0ULL; }

    // True iff a Down at (x, y, t_ms) for `target` would complete the pending double tap
    // (past bounce debounce, inside tap window and tap radius).
    bool would_fire(int32_t x, int32_t y, uint64_t t_ms, uint64_t target) const noexcept {
        if (target == 0ULL || !has_tap1_ || tap1_target_ != target) return false;
        if (t_ms < tap1_t_ || (t_ms - tap1_t_) > kTapWindowMs) return false;
        if (last_down_t_ != 0ULL && t_ms >= last_down_t_ && (t_ms - last_down_t_) < kDebounceMs &&
            dist_sq(x, y, last_down_x_, last_down_y_) <= int64_t{ kTapRadiusPx } * kTapRadiusPx) {
            return false;
        }
        return dist_sq(x, y, tap1_x_, tap1_y_) <= int64_t{ kTapRadiusPx } * kTapRadiusPx;
    }

private:
    void clear_tap1() noexcept {
        has_tap1_    = false;
        tap1_target_ = 0ULL;
        tap1_t_      = 0ULL;
    }

    bool     has_tap1_      = false;
    uint64_t tap1_target_   = 0ULL;
    uint64_t tap1_t_        = 0ULL;
    int32_t  tap1_x_        = 0;
    int32_t  tap1_y_        = 0;
    bool     pressed_       = false;
    bool     press_dragged_ = false;
    int32_t  press_x_       = 0;
    int32_t  press_y_       = 0;
    uint64_t last_down_t_   = 0ULL;
    int32_t  last_down_x_   = 0;
    int32_t  last_down_y_   = 0;
};

enum class InputKind : uint8_t { Down = 0, Move = 1, Up = 2, Cancel = 3 };

struct CoreDecision {
    bool         consume      = false; // swallow this message (never reaches CSP)
    bool         fire         = false; // caller must run the native toggle now (or record noop_success)
    bool         noop_success = false; // CSP already reached desired state on Tap 1 (consume Tap 2 without re-toggling)
    int32_t      cand_index   = -1;
    HeaderToggle toggle{};
};

// Detector + candidate hit-testing + post-fire duplicate swallowing (pure, unit tested).
class DoubleTapHeaderCore {
public:
    CoreDecision on_input(InputKind kind, int32_t x, int32_t y, uint64_t t_ms,
                          const HeaderCandidate* cands, size_t n, bool enabled,
                          CollapseTarget collapse_target = CollapseTarget::Full) noexcept {
        CoreDecision d{};
        if (!enabled) {
            reset();
            return d;
        }
        if (kind == InputKind::Cancel) {
            det_.reset();
            swallow_            = false;
            tap1_start_state_   = 0;
            tap1_desired_state_ = 0;
            return d;
        }
        if (swallow_) {
            if (t_ms < swallow_start_t_ || (t_ms - swallow_start_t_) > kSwallowMaxMs) {
                swallow_ = false;
            } else if (kind == InputKind::Down) {
                if (will_swallow_down(x, y, t_ms)) {
                    swallowed_.fetch_add(1, std::memory_order_relaxed);
                    d.consume = true;
                    return d;
                }
                swallow_ = false;
            } else if (kind == InputKind::Up) {
                det_.on_up(x, y);
                if (!swallow_up_seen_) {
                    swallow_up_seen_ = true;
                    swallow_up_t_    = t_ms;
                    swallow_up_x_    = x;
                    swallow_up_y_    = y;
                    swallowed_.fetch_add(1, std::memory_order_relaxed);
                    d.consume = true;
                    return d;
                }
                if (t_ms >= swallow_up_t_ && (t_ms - swallow_up_t_) < kDebounceMs) {
                    swallowed_.fetch_add(1, std::memory_order_relaxed);
                    d.consume = true;
                    return d;
                }
                swallow_ = false;
            } else {
                return d; // moves pass through
            }
        }

        switch (kind) {
        case InputKind::Down: {
            HeaderLookup lk = find_header_at(cands, n, x, y);
            // On a compact semi-collapsed bar (state 2), both chevrons leave only an 11-18 px
            // middle gap. Once Tap 1 has cleanly armed on the bar (never on a button), allow a
            // slight Tap 2 drift onto a chevron of the same header to complete the double tap.
            if (lk.index >= 0 && lk.hit == HeaderHit::Button &&
                (cands[lk.index].state == 2 || tap1_start_state_ == 2) &&
                det_.would_fire(x, y, t_ms, cands[lk.index].id)) {
                lk.hit = HeaderHit::Bar;
            }
            uint64_t target = 0ULL;
            HeaderToggle tg{};
            if (lk.index >= 0 && lk.hit == HeaderHit::Bar) {
                tg = cands[lk.index].toggle(collapse_target);
                const bool mid_pair_reached =
                    tap1_start_state_ != 0 &&
                    cands[lk.index].state == tap1_desired_state_ &&
                    det_.would_fire(x, y, t_ms, cands[lk.index].id);
                if (tg.valid() || mid_pair_reached) target = cands[lk.index].id;
            }
            if (lk.hit == HeaderHit::Button) button_rejects_.fetch_add(1, std::memory_order_relaxed);
            const DoubleTapDetector::DownResult r = det_.on_down(x, y, t_ms, target);
            if (r == DoubleTapDetector::DownResult::Ignored) {
                tap1_start_state_   = 0;
                tap1_desired_state_ = 0;
            } else if (r == DoubleTapDetector::DownResult::FirstTap) {
                tap1_start_state_   = cands[lk.index].state;
                tap1_desired_state_ = tg.new_state;
                first_taps_.fetch_add(1, std::memory_order_relaxed);
            } else if (r == DoubleTapDetector::DownResult::Bounce) {
                bounces_.fetch_add(1, std::memory_order_relaxed);
            } else if (r == DoubleTapDetector::DownResult::Fire) {
                const HeaderCandidate& hit_c = cands[lk.index];
                if (tap1_start_state_ != 0 && hit_c.state != tap1_start_state_) {
                    if (hit_c.state == tap1_desired_state_) {
                        d.fire         = true;
                        d.consume      = true;
                        d.noop_success = true;
                        d.cand_index   = lk.index;
                        d.toggle       = HeaderToggle{ HeaderButton::None, tap1_desired_state_ };
                        last_fire_x_   = x;
                        last_fire_y_   = y;
                    } else {
                        const HeaderToggle rec = reconcile_header_toggle(
                            hit_c.kind, hit_c.state, tap1_desired_state_,
                            hit_c.btn_vis[0], hit_c.btn_vis[1], hit_c.btn_vis[2]);
                        if (rec.valid()) {
                            d.fire       = true;
                            d.consume    = true;
                            d.cand_index = lk.index;
                            d.toggle     = rec;
                            last_fire_x_ = x;
                            last_fire_y_ = y;
                        }
                    }
                } else if (tg.valid()) {
                    d.fire       = true;
                    d.consume    = true;
                    d.cand_index = lk.index;
                    d.toggle     = tg;
                    last_fire_x_ = x;
                    last_fire_y_ = y;
                }
                tap1_start_state_   = 0;
                tap1_desired_state_ = 0;
            }
            return d;
        }
        case InputKind::Move:
            det_.on_move(x, y);
            return d;
        case InputKind::Up:
            det_.on_up(x, y);
            return d;
        default:
            return d;
        }
    }

    // Caller reports whether the native toggle ran; success starts duplicate swallowing.
    void on_fire_result(bool success, uint64_t t_ms) noexcept {
        fires_.fetch_add(1, std::memory_order_relaxed);
        if (success) {
            swallow_         = true;
            swallow_start_t_ = t_ms;
            swallow_x_       = last_fire_x_;
            swallow_y_       = last_fire_y_;
            swallow_up_seen_ = false;
            swallow_up_t_    = 0ULL;
            swallow_up_x_    = 0;
            swallow_up_y_    = 0;
            toggles_.fetch_add(1, std::memory_order_relaxed);
        } else {
            fire_failures_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void reset() noexcept {
        det_.reset();
        swallow_            = false;
        swallow_up_seen_    = false;
        swallow_start_t_    = 0ULL;
        swallow_up_t_       = 0ULL;
        swallow_x_          = 0;
        swallow_y_          = 0;
        swallow_up_x_       = 0;
        swallow_up_y_       = 0;
        tap1_start_state_   = 0;
        tap1_desired_state_ = 0;
    }

    // Exact predicate shared by the engine wrapper and on_input() so the wrapper never skips
    // refreshing post-toggle header rectangles on a press that on_input() will process.
    bool will_swallow_down(int32_t x, int32_t y, uint64_t t_ms) const noexcept {
        if (!swallow_) return false;
        if (t_ms < swallow_start_t_ || (t_ms - swallow_start_t_) > kSwallowMaxMs) return false;
        const int64_t r2 = int64_t{ kTapRadiusPx } * kTapRadiusPx;
        const bool near_fire = dist_sq(x, y, swallow_x_, swallow_y_) <= r2;
        if (!swallow_up_seen_) {
            return near_fire && (t_ms - swallow_start_t_) < kDebounceMs;
        }
        const bool near_up = dist_sq(x, y, swallow_up_x_, swallow_up_y_) <= r2;
        return (near_fire || near_up) && t_ms >= swallow_up_t_ && (t_ms - swallow_up_t_) < kDebounceMs;
    }

    // Capped Wintab lift-packet swallow gate (prevents indefinite consumption if Tap 2 Up is lost).
    bool will_swallow_wintab_move(uint64_t t_ms) const noexcept {
        return swallow_ && !swallow_up_seen_ &&
               t_ms >= swallow_start_t_ && (t_ms - swallow_start_t_) <= kSwallowMaxMs;
    }

    bool armed() const noexcept { return det_.armed() || swallow_; }
    bool swallowing() const noexcept { return swallow_; }
    bool swallow_up_seen() const noexcept { return swallow_up_seen_; }
    const DoubleTapDetector& detector() const noexcept { return det_; }

    uint64_t first_taps() const noexcept     { return first_taps_.load(std::memory_order_relaxed); }
    uint64_t fires() const noexcept          { return fires_.load(std::memory_order_relaxed); }
    uint64_t toggles() const noexcept        { return toggles_.load(std::memory_order_relaxed); }
    uint64_t fire_failures() const noexcept  { return fire_failures_.load(std::memory_order_relaxed); }
    uint64_t bounces() const noexcept        { return bounces_.load(std::memory_order_relaxed); }
    uint64_t swallowed() const noexcept      { return swallowed_.load(std::memory_order_relaxed); }
    uint64_t button_rejects() const noexcept { return button_rejects_.load(std::memory_order_relaxed); }

private:
    DoubleTapDetector det_{};
    bool     swallow_         = false;
    bool     swallow_up_seen_ = false;
    uint64_t swallow_start_t_ = 0ULL;
    uint64_t swallow_up_t_    = 0ULL;
    int32_t  last_fire_x_     = 0;
    int32_t  last_fire_y_     = 0;
    int32_t  swallow_x_       = 0;
    int32_t  swallow_y_       = 0;
    int32_t  swallow_up_x_       = 0;
    int32_t  swallow_up_y_       = 0;
    int32_t  tap1_start_state_   = 0;
    int32_t  tap1_desired_state_ = 0;
    std::atomic<uint64_t> first_taps_{ 0 };
    std::atomic<uint64_t> fires_{ 0 };
    std::atomic<uint64_t> toggles_{ 0 };
    std::atomic<uint64_t> fire_failures_{ 0 };
    std::atomic<uint64_t> bounces_{ 0 };
    std::atomic<uint64_t> swallowed_{ 0 };
    std::atomic<uint64_t> button_rejects_{ 0 };
};

// Pure helper expressing when the live wrapper must refresh header candidates for a Down press.
inline bool should_refresh_candidates_on_down(
    const DoubleTapHeaderCore& core, InputKind kind, int32_t x, int32_t y, uint64_t now, bool is_child_hwnd) noexcept {
    return kind == InputKind::Down && !is_child_hwnd && !core.will_swallow_down(x, y, now);
}

// Maps a Win32 / Wintab / Windows Ink message onto the core's input kinds.
// Returns false for messages the feature ignores entirely.
inline bool classify_input_msg(UINT m, WPARAM wp, InputKind& out_kind) noexcept {
    switch (m) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case 0x0246u: /* WM_POINTERDOWN */
        out_kind = InputKind::Down;
        return true;
    case WM_LBUTTONUP:
    case WM_NCLBUTTONUP:
    case 0x0247u: /* WM_POINTERUP */
        out_kind = InputKind::Up;
        return true;
    case WM_MOUSEMOVE:
    case 0x0245u: /* WM_POINTERUPDATE */
    case 0x7FF0u: /* WT_PACKET */
        out_kind = InputKind::Move;
        return true;
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_NCLBUTTONDOWN:
    case WM_CANCELMODE:
        out_kind = InputKind::Cancel;
        return true;
    case WM_ACTIVATEAPP:
        if (wp == 0) {
            out_kind = InputKind::Cancel;
            return true;
        }
        return false;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE) {
            out_kind = InputKind::Cancel;
            return true;
        }
        return false;
    default:
        return false;
    }
}

// Docked CSP headers are windowless PWViews drawn directly inside CSP's top-level frame
// (WS_CHILD == 0), while canvas child viewports and docked Turbo panels are WS_CHILD HWNDs.
// Skipping WS_CHILD keeps canvas strokes zero-cost without blocking main-frame dock headers.
inline bool should_skip_hwnd_for_headers(HWND hwnd) noexcept {
    if (!hwnd) return false;
    return (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0;
}

// Extracts physical screen coordinates for mouse, Windows Ink (WM_POINTER*), and Wintab messages.
inline POINT extract_msg_screen_point(const MSG* msg, InputKind kind) noexcept {
    POINT pt = msg->pt;
    const UINT m = msg->message;
    if (m == 0x0246u || m == 0x0247u || m == 0x0245u) {
        const POINT lp{ static_cast<int16_t>(LOWORD(msg->lParam)),
                        static_cast<int16_t>(HIWORD(msg->lParam)) };
        if (lp.x != 0 || lp.y != 0) return lp;
    }
    if (kind == InputKind::Move && m == 0x7FF0u) {
        POINT cp{};
        if (GetCursorPos(&cp)) pt = cp; // WT_PACKET carries no screen point
    } else if (pt.x == 0 && pt.y == 0) {
        POINT cp{};
        if (GetCursorPos(&cp)) pt = cp;
    }
    return pt;
}

// ----------------------------------------------------------------------------
// 4. Live engine (CSP memory + native calls, UI thread only)
// ----------------------------------------------------------------------------
struct DockHeaderDoubleTapStats {
    uint64_t first_taps     = 0;
    uint64_t fires          = 0;
    uint64_t toggles        = 0;
    uint64_t fire_failures  = 0;
    uint64_t bounces        = 0;
    uint64_t swallowed      = 0;
    uint64_t button_rejects = 0;
    uint64_t rebuilds       = 0;
    uint64_t candidates        = 0;
    uint64_t tabbar_candidates = 0;
    uint64_t tabbar_fires      = 0;
    uint64_t seh_faults        = 0;
    uint64_t to_collapsed   = 0;
    uint64_t to_expanded    = 0;
    uint64_t to_icons       = 0;
    bool     verified       = false;
    bool     enabled        = false;
};

class DockHeaderDoubleTapEngine {
public:
    void init(uintptr_t base) noexcept {
        base_ = base;
        verified_ = base_ != 0 && verify_targets_seh();
        cand_n_ = 0;
        cand_n_stat_.store(0, std::memory_order_relaxed);
        tabbar_cand_n_.store(0, std::memory_order_relaxed);
        cache_t_ = 0ULL;
        core_.reset();
    }

    void on_settings_changed(bool enabled, CollapseTarget target = CollapseTarget::Full) noexcept {
        const bool was = enabled_.exchange(enabled, std::memory_order_acq_rel);
        const uint8_t tgt_u8 = static_cast<uint8_t>(target);
        const uint8_t prev_tgt = collapse_target_.exchange(tgt_u8, std::memory_order_acq_rel);
        if (!enabled || was != enabled || prev_tgt != tgt_u8) {
            core_.reset(); // Stock Mode / OFF / target change: drop any pending tap, never mutate CSP
            cand_n_  = 0;
            cand_n_stat_.store(0, std::memory_order_relaxed);
            tabbar_cand_n_.store(0, std::memory_order_relaxed);
            cache_t_ = 0ULL;
        }
    }

    void shutdown() noexcept {
        enabled_.store(false, std::memory_order_release);
        collapse_target_.store(static_cast<uint8_t>(CollapseTarget::Full), std::memory_order_release);
        core_.reset();
        cand_n_  = 0;
        cand_n_stat_.store(0, std::memory_order_relaxed);
        tabbar_cand_n_.store(0, std::memory_order_relaxed);
        cache_t_ = 0ULL;
        base_    = 0;
        verified_ = false;
    }

    bool verified() const noexcept { return verified_; }

    // Called from CSP's PreTranslateMessage on the UI thread. Returns true when the
    // message is consumed (second tap of a double tap and its duplicates only).
    bool handle_pretranslate_msg(const MSG* msg, bool enabled, CollapseTarget target = CollapseTarget::Full) noexcept {
        if (!msg) return false;
        const bool live = enabled && enabled_.load(std::memory_order_acquire) && verified_ && base_ != 0 &&
                          !CrashShieldRegistry::get().is_tripped(ShieldEngine::DocksLayout);
        if (!live) {
            if (core_.armed()) core_.reset();
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::DocksLayout, "dock_dbltap_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, enabled, target);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(const MSG* msg, bool enabled, CollapseTarget target = CollapseTarget::Full) noexcept {
        if (!msg) return false;
        const bool live = enabled && enabled_.load(std::memory_order_acquire) && verified_ && base_ != 0;
        if (!live) {
            if (core_.armed()) core_.reset();
            return false;
        }
        collapse_target_.store(static_cast<uint8_t>(target), std::memory_order_relaxed);
        const UINT m = msg->message;
        if (m == WM_SIZE || m == WM_MOVE || m == WM_WINDOWPOSCHANGED || m == WM_EXITSIZEMOVE ||
            m == WM_DISPLAYCHANGE || m == 0x02E0u /*WM_DPICHANGED*/ ||
            ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && msg->wParam == VK_TAB)) {
            cache_t_ = 0ULL;
            return false;
        }
        InputKind kind = InputKind::Move;
        if (!classify_input_msg(m, msg->wParam, kind)) return false;
        // Consume Tap 2's in-flight Wintab packets while the pen is still lifting right after
        // collapse so they never leave a stray dab on the newly uncovered canvas underneath,
        // capped at kSwallowMaxMs in case Tap 2's release message is lost.
        if (kind == InputKind::Move && m == 0x7FF0u && core_.swallowing() && !core_.swallow_up_seen()) {
            if (core_.will_swallow_wintab_move(GetTickCount64())) return true;
        }
        // Zero work for moves unless Tap 1 is actively held (keeps canvas strokes untouched).
        if (kind == InputKind::Move && !core_.detector().pressed()) return false;

        const POINT pt = extract_msg_screen_point(msg, kind);
        const uint64_t now = GetTickCount64();
        const bool is_child_hwnd = should_skip_hwnd_for_headers(msg->hwnd);

        size_t usable_n = cand_n_;
        if (kind == InputKind::Down && !core_.will_swallow_down(pt.x, pt.y, now)) {
            if (is_child_hwnd) {
                usable_n = 0; // child canvas viewport / docked plugin HWND: never a CSP dock header
            } else {
                refresh_candidates_for_down(pt, now, target);
                usable_n = cand_n_;
                // A header covered by another top-level window (floating palette, dialog) is not hit.
                const HeaderLookup lk = find_header_at(cands_, cand_n_, pt.x, pt.y);
                if (lk.index >= 0) {
                    const HWND root = msg->hwnd ? GetAncestor(msg->hwnd, GA_ROOT) : nullptr;
                    const uint64_t host = cands_[lk.index].host_root;
                    if (host != 0ULL && (!root || reinterpret_cast<uint64_t>(root) != host)) usable_n = 0;
                    if (root && !IsWindowEnabled(root)) usable_n = 0; // modal dialog open
                }
            }
        }
        const CoreDecision d = core_.on_input(kind, pt.x, pt.y, now, cands_, usable_n, true, target);
        if (!d.fire) {
            // Invalidate geometry cache after non-child releases (e.g. stock chevron click / dock drag).
            if (kind == InputKind::Up && !is_child_hwnd) cache_t_ = 0ULL;
            return d.consume;
        }

        bool ok = false;
        if (d.noop_success) {
            ok = true;
        } else if (d.cand_index >= 0 && static_cast<size_t>(d.cand_index) < cand_n_ && d.toggle.valid()) {
            // CSP's own header may still hold capture from Tap 1; refuse only when another
            // window (modal drag loop, other app) owns the mouse.
            const HWND cap  = GetCapture();
            const HWND root = msg->hwnd ? GetAncestor(msg->hwnd, GA_ROOT) : nullptr;
            const bool cap_ok = !cap || (root && GetAncestor(cap, GA_ROOT) == root);
            if (cap_ok) ok = perform_toggle_seh(cands_[d.cand_index], d.toggle);
        }
        core_.on_fire_result(ok, now);
        if (ok) {
            if (d.cand_index >= 0 && static_cast<size_t>(d.cand_index) < cand_n_ &&
                (cands_[d.cand_index].kind == HeaderKind::BoothTabBar ||
                 cands_[d.cand_index].kind == HeaderKind::DockTabBar)) {
                tabbar_fires_.fetch_add(1, std::memory_order_relaxed);
            }
            if (d.toggle.new_state == 3)      to_collapsed_.fetch_add(1, std::memory_order_relaxed);
            else if (d.toggle.new_state == 2) to_icons_.fetch_add(1, std::memory_order_relaxed);
            else                              to_expanded_.fetch_add(1, std::memory_order_relaxed);
        }
        cache_t_ = 0ULL; // layout changed
        return ok;
    }

    DockHeaderDoubleTapStats stats() const noexcept {
        DockHeaderDoubleTapStats s{};
        s.first_taps        = core_.first_taps();
        s.fires             = core_.fires();
        s.toggles           = core_.toggles();
        s.fire_failures     = core_.fire_failures();
        s.bounces           = core_.bounces();
        s.swallowed         = core_.swallowed();
        s.button_rejects    = core_.button_rejects();
        s.rebuilds          = rebuilds_.load(std::memory_order_relaxed);
        s.candidates        = cand_n_stat_.load(std::memory_order_relaxed);
        s.tabbar_candidates = tabbar_cand_n_.load(std::memory_order_relaxed);
        s.tabbar_fires      = tabbar_fires_.load(std::memory_order_relaxed);
        s.seh_faults        = seh_faults_.load(std::memory_order_relaxed);
        s.to_collapsed   = to_collapsed_.load(std::memory_order_relaxed);
        s.to_expanded    = to_expanded_.load(std::memory_order_relaxed);
        s.to_icons       = to_icons_.load(std::memory_order_relaxed);
        s.verified       = verified_;
        s.enabled        = enabled_.load(std::memory_order_relaxed);
        return s;
    }

private:
    template <typename Fn>
    Fn fn_at(uint64_t fn_rva) const noexcept { return reinterpret_cast<Fn>(base_ + fn_rva); }

    bool prologue_matches_seh(uint64_t fn_rva, const uint8_t* expect, size_t n) const noexcept {
        __try {
            return std::memcmp(reinterpret_cast<const void*>(base_ + fn_rva), expect, n) == 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool verify_targets_seh() const noexcept {
        return prologue_matches_seh(rva::kFnDockDragBarToggleCollapse, kPrologueDockToggleCollapse, sizeof(kPrologueDockToggleCollapse)) &&
               prologue_matches_seh(rva::kFnDockDragBarToggleIconize,  kPrologueDockToggleIconize,  sizeof(kPrologueDockToggleIconize)) &&
               prologue_matches_seh(rva::kFnBoothDragBarSetState,      kPrologueBoothSetState,      sizeof(kPrologueBoothSetState)) &&
               prologue_matches_seh(rva::kFnBoothDragBarRefreshIcons,  kPrologueBoothRefreshIcons,  sizeof(kPrologueBoothRefreshIcons)) &&
               prologue_matches_seh(rva::kFnViewNotify,                kPrologueViewNotify,         sizeof(kPrologueViewNotify));
    }

    void refresh_candidates_for_down(POINT pt, uint64_t now, CollapseTarget target) noexcept {
        const bool stale = cache_t_ == 0ULL || now < cache_t_ || (now - cache_t_) >= kCacheTtlMs;
        // A press on a cached header always re-reads live geometry/state before deciding.
        const bool on_header = find_header_at(cands_, cand_n_, pt.x, pt.y).index >= 0;
        if (!stale && !on_header) return;
        size_t n = 0;
        if (!rebuild_candidates_seh(n, target)) {
            seh_faults_.fetch_add(1, std::memory_order_relaxed);
            n = 0;
        }
        cand_n_  = n;
        cand_n_stat_.store(n, std::memory_order_relaxed);
        size_t tb_n = 0;
        for (size_t i = 0; i < n; ++i) {
            if (cands_[i].kind == HeaderKind::BoothTabBar ||
                cands_[i].kind == HeaderKind::DockTabBar) {
                ++tb_n;
            }
        }
        tabbar_cand_n_.store(tb_n, std::memory_order_relaxed);
        cache_t_ = now;
        rebuilds_.fetch_add(1, std::memory_order_relaxed);
    }

    static bool vt_is(const void* obj, uintptr_t vt) noexcept {
        if (!vpanel::seh::is_plausible_ptr(obj)) return false;
        __try {
            return *reinterpret_cast<const uintptr_t*>(obj) == vt;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void* parent_of(const void* view) noexcept {
        if (!vpanel::seh::is_plausible_ptr(view)) return nullptr;
        __try {
            void* p = *reinterpret_cast<void* const*>(
                reinterpret_cast<const uint8_t*>(view) + vpanel::off::kViewParentWeakPx);
            return (p != view && vpanel::seh::is_plausible_ptr(p)) ? p : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    // Fills cands_[0..out_n) from CSP's palette registry plus main shell PWDock slots. SEH-guarded, POD only.
    bool rebuild_candidates_seh(size_t& out_n, CollapseTarget target) noexcept {
        out_n = 0;
        if (!base_) return false;
        const uintptr_t vt_booth     = base_ + rva::kVtablePWBooth;
        const uintptr_t vt_booth_bar = base_ + rva::kVtablePWBoothDragBar;
        const uintptr_t vt_dock      = base_ + rva::kVtablePWDock;
        const uintptr_t vt_container = base_ + rva::kVtablePWDockContainer;
        const uintptr_t vt_dock_bar  = base_ + rva::kVtablePWDockDragBar;
        __try {
            namespace voff = vpanel::off;
            namespace vrva = vpanel::rva;
            const void* app_ctx = *reinterpret_cast<void* const*>(base_ + vrva::kGlobalAppContextPtr);
            if (!vpanel::seh::is_plausible_ptr(app_ctx)) return true;
            const void* ur_app = *reinterpret_cast<void* const*>(app_ctx);
            if (!vpanel::seh::is_plausible_ptr(ur_app)) return true;
            const auto* dock_mgr = reinterpret_cast<const uint8_t*>(ur_app) + voff::kUrAppDockMgr;
            const uint64_t count = *reinterpret_cast<const uint64_t*>(dock_mgr + voff::kDockMgrCount);
            const uint64_t bidx  = *reinterpret_cast<const uint64_t*>(dock_mgr + voff::kDockMgrPrimeIdx);
            const void* const* buckets = *reinterpret_cast<void* const* const*>(dock_mgr + voff::kDockMgrBuckets);
            if (count == 0 || count > 512 || bidx >= 29 || !vpanel::seh::is_plausible_ptr(buckets)) return true;
            const uint32_t bcount = *reinterpret_cast<const uint32_t*>(base_ + vrva::kTableDockMgrPrimes + bidx * 8u);
            if (bcount == 0 || bcount > 4096) return true;

            void* top_dock = nullptr;
            uint32_t visited = 0;
            for (uint32_t bi = 0; bi < bcount && visited < 512u; ++bi) {
                const void* node = buckets[bi];
                uint32_t chain = 0;
                while (node && chain < 64u && visited < 512u) {
                    if (!vpanel::seh::is_plausible_ptr(node)) break;
                    ++chain;
                    ++visited;
                    const auto* nb = reinterpret_cast<const uint8_t*>(node);
                    const void* next_node = *reinterpret_cast<void* const*>(nb + voff::kDockMgrNodeNext);
                    const BoostSp view_sp = *reinterpret_cast<const BoostSp*>(nb + voff::kDockMgrNodeEntry);
                    int32_t uses = 0;
                    if (view_sp.px && vpanel::seh::read_sp_uses_seh(view_sp.ctrl, uses) && uses > 0) {
                        void* booth = nullptr;
                        void* cur = view_sp.px;
                        for (int hop = 0; hop < 8 && cur; ++hop) {
                            if (vt_is(cur, vt_booth)) { booth = cur; break; }
                            cur = parent_of(cur);
                        }
                        if (booth) {
                            const uint32_t bflags = *reinterpret_cast<const uint32_t*>(
                                reinterpret_cast<const uint8_t*>(booth) + voff::kBoothFlags);
                            const bool floating = (bflags & vpanel::booth_flags::kFixedOrFloatingBit) != 0u;
                            const bool docked = (bflags & (vpanel::booth_flags::kDockedSideMask |
                                                           vpanel::booth_flags::kDockedBottomBit)) != 0u;
                            if (!floating && docked) {
                                if ((bflags & vpanel::booth_flags::kDockedBottomBit) != 0u) {
                                    void* bar = *reinterpret_cast<void* const*>(
                                        reinterpret_cast<const uint8_t*>(booth) + off::kOwnerHeaderSp);
                                    if (vt_is(bar, vt_booth_bar)) {
                                        const size_t before = out_n;
                                        add_candidate_seh(bar, booth, HeaderKind::BoothBar, out_n);
                                        if (out_n > before) {
                                            const HeaderCandidate drag_copy = cands_[before];
                                            add_bottom_tabbar_candidate_seh(booth, bar, drag_copy, target, out_n);
                                        }
                                    }
                                }
                                void* up = parent_of(booth);
                                bool found_container = false;
                                for (int hop = 0; hop < 16 && up; ++hop) {
                                    if (!found_container && vt_is(up, vt_container)) {
                                        found_container = true;
                                        void* bar = *reinterpret_cast<void* const*>(
                                            reinterpret_cast<const uint8_t*>(up) + off::kOwnerHeaderSp);
                                        if (vt_is(bar, vt_dock_bar)) {
                                            const size_t before = out_n;
                                            add_candidate_seh(bar, up, HeaderKind::DockColumn, out_n);
                                            if (out_n > before) {
                                                const HeaderCandidate drag_copy = cands_[before];
                                                add_dock_tabbar_candidate_seh(up, bar, drag_copy, target, out_n);
                                            }
                                        }
                                    } else if (vt_is(up, vt_dock)) {
                                        top_dock = up;
                                    }
                                    up = parent_of(up);
                                }
                            }
                        }
                    }
                    node = next_node;
                }
            }

            // Walk down from the main shell PWDock so semi-collapsed (state 2) side columns whose
            // palettes are currently reparented into an open flyout popup are still registered.
            if (top_dock) {
                void* dock_q[32]{};
                size_t dq_head = 0, dq_tail = 0;
                dock_q[dq_tail++] = top_dock;
                while (dq_head < dq_tail) {
                    const auto* dk = reinterpret_cast<const uint8_t*>(dock_q[dq_head++]);
                    const uint8_t* sl_beg = *reinterpret_cast<const uint8_t* const*>(dk + voff::kDockSlotsBegin);
                    const uint8_t* sl_end = *reinterpret_cast<const uint8_t* const*>(dk + voff::kDockSlotsEnd);
                    if (!vpanel::seh::is_plausible_ptr(sl_beg) || !vpanel::seh::is_plausible_ptr(sl_end) || sl_end <= sl_beg) {
                        continue;
                    }
                    const ptrdiff_t bytes = sl_end - sl_beg;
                    if (bytes <= 0 || (bytes % static_cast<ptrdiff_t>(voff::kSlotSize)) != 0) continue;
                    const size_t slot_n = static_cast<size_t>(bytes) / voff::kSlotSize;
                    if (slot_n > 32u) continue;
                    for (size_t si = 0; si < slot_n; ++si) {
                        void* child = *reinterpret_cast<void* const*>(sl_beg + si * voff::kSlotSize + voff::kSlotViewPx);
                        if (!vpanel::seh::is_plausible_ptr(child)) continue;
                        if (vt_is(child, vt_dock)) {
                            bool seen = false;
                            for (size_t qi = 0; qi < dq_tail; ++qi) {
                                if (dock_q[qi] == child) { seen = true; break; }
                            }
                            if (!seen && dq_tail < 32u) dock_q[dq_tail++] = child;
                        } else if (vt_is(child, vt_container)) {
                            void* bar = *reinterpret_cast<void* const*>(
                                reinterpret_cast<const uint8_t*>(child) + off::kOwnerHeaderSp);
                            if (vt_is(bar, vt_dock_bar)) {
                                const size_t before = out_n;
                                add_candidate_seh(bar, child, HeaderKind::DockColumn, out_n);
                                if (out_n > before) {
                                    const HeaderCandidate drag_copy = cands_[before];
                                    add_dock_tabbar_candidate_seh(child, bar, drag_copy, target, out_n);
                                }
                            }
                        }
                    }
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool view_screen_rect_seh(void* view, RectI& out) const noexcept {
        out = {};
        __try {
            using FnGetRect  = void(__fastcall*)(void*, RectI*);
            using FnToScreen = void(__fastcall*)(void*, RectI*, const RectI*);
            RectI local{};
            fn_at<FnGetRect>(vpanel::rva::kHelperViewGetLocalRect)(view, &local);
            if (local.empty()) return false;
            void** vt = *reinterpret_cast<void***>(view);
            reinterpret_cast<FnToScreen>(vt[vpanel::off::kViewVslotRectToScreen / sizeof(void*)])(view, &out, &local);
            return !out.empty();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = {};
            return false;
        }
    }

    uint64_t host_root_of_seh(void* view) const noexcept {
        BoostSp root_sp{};
        uint64_t result = 0ULL;
        __try {
            using FnGetRootView = BoostSp*(__fastcall*)(void*, BoostSp*);
            fn_at<FnGetRootView>(vpanel::rva::kHelperViewGetRootView)(view, &root_sp);
            if (vpanel::seh::is_plausible_ptr(root_sp.px)) {
                const auto* rv = reinterpret_cast<const uint8_t*>(root_sp.px);
                const auto* pw_win = *reinterpret_cast<const uint8_t* const*>(rv + vpanel::off::kRootViewWindowPx);
                if (vpanel::seh::is_plausible_ptr(pw_win) &&
                    *reinterpret_cast<const int32_t*>(pw_win + vpanel::off::kPwWindowValidFlag) != 0) {
                    const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + vpanel::off::kPwWindowOsWindowPtr);
                    if (vpanel::seh::is_plausible_ptr(os_win)) {
                        const HWND h = *reinterpret_cast<HWND const*>(os_win + vpanel::off::kOsWindowHwnd);
                        if (h && IsWindow(h)) {
                            const HWND r = GetAncestor(h, GA_ROOT);
                            result = reinterpret_cast<uint64_t>(r ? r : h);
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            result = 0ULL;
        }
        if (root_sp.px || root_sp.ctrl) {
            __try {
                using FnDtor = void(__fastcall*)(BoostSp*);
                fn_at<FnDtor>(vpanel::rva::kHelperSharedPtrDtor)(&root_sp);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        return result;
    }

    // owner: PWDockContainer for DockColumn headers, PWBooth for bottom BoothBar strips.
    void add_candidate_seh(void* bar, void* owner, HeaderKind kind, size_t& io_n) noexcept {
        if (io_n >= kMaxCandidates) return;
        const uint64_t id = reinterpret_cast<uint64_t>(bar);
        for (size_t i = 0; i < io_n; ++i) {
            if (cands_[i].id == id) return;
        }
        __try {
            using FnIsTreeVis = int32_t(__fastcall*)(void*);
            const auto* b = reinterpret_cast<const uint8_t*>(bar);
            if (*reinterpret_cast<const int32_t*>(b + vpanel::off::kViewVisible) != 1) return;
            if (fn_at<FnIsTreeVis>(vpanel::rva::kHelperViewIsTreeVisible)(bar) == 0) return;
            const int32_t state = *reinterpret_cast<const int32_t*>(
                b + (kind == HeaderKind::DockColumn ? off::kDockDragBarState : off::kBoothDragBarState));
            if (state < 1 || state > 3) return;

            HeaderCandidate c{};
            c.id    = id;
            c.kind  = kind;
            c.state = state;
            if (!view_screen_rect_seh(bar, c.bar) || c.bar.width() < kMinHeaderPx || c.bar.height() < kMinHeaderPx) return;
            // A collapsed side column or collapsed bottom dock (state 3) shrinks to a thin strip
            // whose drag bar is covered by the chevron button: expand to the whole strip rect.
            RectI strip{};
            if (kind == HeaderKind::DockColumn && state == 3 && owner &&
                view_screen_rect_seh(owner, strip) && expand_collapsed_strip(c.bar, strip)) {
                c.bar = strip;
            } else if (kind == HeaderKind::BoothBar && state == 3 && owner &&
                       view_screen_rect_seh(owner, strip) && expand_collapsed_bottom_strip(c.bar, strip)) {
                c.bar = strip;
            }
            for (int i = 0; i < kButtonSlots; ++i) {
                void* btn = *reinterpret_cast<void* const*>(
                    b + off::kHeaderButton0 + static_cast<size_t>(i) * off::kHeaderButtonStride);
                if (!vpanel::seh::validate_pwview_seh(btn)) continue;
                int32_t vis = 0;
                if (!vpanel::seh::read_pwview_visible_seh(btn, vis) || vis != 1) continue;
                RectI r{};
                if (!view_screen_rect_seh(btn, r)) continue;
                c.btn[i]     = r;
                c.btn_vis[i] = true;
            }
            c.host_root = host_root_of_seh(bar);
            cands_[io_n++] = c;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            seh_faults_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Registers the horizontal PWBoothTabBar across the top of a bottom-docked palette
    // (state 1 expanded or state 2 compact), routing toggles through its owning PWBoothDragBar.
    void add_bottom_tabbar_candidate_seh(
        void* booth, void* drag_bar, const HeaderCandidate& drag_cand, CollapseTarget target, size_t& io_n) noexcept {
        if (io_n >= kMaxCandidates || !booth || !drag_bar) return;
        if (drag_cand.state != 1 && drag_cand.state != 2) return;
        if (!drag_cand.toggle(target).valid()) return;
        const uintptr_t vt_tabbar = base_ + rva::kVtablePWBoothTabBar;
        const uintptr_t vt_tab    = base_ + rva::kVtablePWBoothTab;
        __try {
            void* tab_bar = *reinterpret_cast<void* const*>(
                reinterpret_cast<const uint8_t*>(booth) + off::kBoothTabBarSp);
            if (!vt_is(tab_bar, vt_tabbar)) return;
            const uint64_t id = reinterpret_cast<uint64_t>(tab_bar);
            for (size_t i = 0; i < io_n; ++i) {
                if (cands_[i].id == id) return;
            }
            using FnIsTreeVis = int32_t(__fastcall*)(void*);
            const auto* tb = reinterpret_cast<const uint8_t*>(tab_bar);
            if (*reinterpret_cast<const int32_t*>(tb + vpanel::off::kViewVisible) != 1) return;
            if (fn_at<FnIsTreeVis>(vpanel::rva::kHelperViewIsTreeVisible)(tab_bar) == 0) return;

            RectI tb_rc{};
            if (!view_screen_rect_seh(tab_bar, tb_rc) || tb_rc.width() < kMinHeaderPx || tb_rc.height() < kMinHeaderPx) return;

            auto read_opt_btn = [&](size_t sp_off, RectI& out_r, bool& out_vis) noexcept {
                out_r = {};
                out_vis = false;
                void* btn = *reinterpret_cast<void* const*>(tb + sp_off);
                if (!vpanel::seh::validate_pwview_seh(btn)) return;
                int32_t vis = 0;
                if (!vpanel::seh::read_pwview_visible_seh(btn, vis) || vis != 1) return;
                if (view_screen_rect_seh(btn, out_r)) out_vis = true;
            };

            RectI menu_rc{}; bool menu_vis = false;
            RectI ovf_rc{};  bool ovf_vis  = false;
            read_opt_btn(off::kTabBarMenuBtnSp, menu_rc, menu_vis);
            read_opt_btn(off::kTabBarOverflowBtnSp, ovf_rc, ovf_vis);

            const auto* tabs_beg = *reinterpret_cast<const BoostSp* const*>(tb + off::kTabBarTabsBegin);
            const auto* tabs_end = *reinterpret_cast<const BoostSp* const*>(tb + off::kTabBarTabsEnd);
            if (!vpanel::seh::is_plausible_ptr(tabs_beg) || !vpanel::seh::is_plausible_ptr(tabs_end) || tabs_end <= tabs_beg) return;
            const ptrdiff_t raw_n = tabs_end - tabs_beg;
            if (raw_n <= 0 || raw_n > 64) return;

            RectI tab_rects[64]{};
            size_t tab_n = 0;
            for (ptrdiff_t i = 0; i < raw_n && tab_n < 64u; ++i) {
                void* t = tabs_beg[i].px;
                if (!vt_is(t, vt_tab)) continue;
                int32_t vis = 0;
                if (!vpanel::seh::read_pwview_visible_seh(t, vis) || vis != 1) continue;
                RectI tr{};
                if (view_screen_rect_seh(t, tr)) tab_rects[tab_n++] = tr;
            }
            const RectI hit_rc = compute_tabbar_hit_strip(
                tb_rc, drag_cand.state, menu_rc, menu_vis, ovf_rc, ovf_vis, tab_rects, tab_n);
            if (hit_rc.empty()) return;

            HeaderCandidate c{};
            c.id         = id;
            c.action_bar = reinterpret_cast<uint64_t>(drag_bar);
            c.kind       = HeaderKind::BoothTabBar;
            c.state      = drag_cand.state;
            c.bar        = hit_rc;
            for (int i = 0; i < kButtonSlots; ++i) c.btn_vis[i] = drag_cand.btn_vis[i];
            c.host_root  = drag_cand.host_root;
            cands_[io_n++] = c;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            seh_faults_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Registers the empty vertical strip below all visible PWDockTab icons on a semi-collapsed
    // (state 2) side dock column's PWDockTabBar, routing toggles through its owning PWDockDragBar.
    void add_dock_tabbar_candidate_seh(
        void* container, void* drag_bar, const HeaderCandidate& drag_cand, CollapseTarget target, size_t& io_n) noexcept {
        if (io_n >= kMaxCandidates || !container || !drag_bar) return;
        if (drag_cand.state != 2) return;
        if (!drag_cand.toggle(target).valid()) return;
        const uintptr_t vt_tabbar = base_ + rva::kVtablePWDockTabBar;
        const uintptr_t vt_tab    = base_ + rva::kVtablePWDockTab;
        __try {
            void* tab_bar = *reinterpret_cast<void* const*>(
                reinterpret_cast<const uint8_t*>(container) + off::kContainerTabBarSp);
            if (!vt_is(tab_bar, vt_tabbar)) return;
            const uint64_t id = reinterpret_cast<uint64_t>(tab_bar);
            for (size_t i = 0; i < io_n; ++i) {
                if (cands_[i].id == id) return;
            }
            using FnIsTreeVis = int32_t(__fastcall*)(void*);
            const auto* tb = reinterpret_cast<const uint8_t*>(tab_bar);
            if (*reinterpret_cast<const int32_t*>(tb + vpanel::off::kViewVisible) != 1) return;
            if (fn_at<FnIsTreeVis>(vpanel::rva::kHelperViewIsTreeVisible)(tab_bar) == 0) return;

            RectI tb_rc{};
            if (!view_screen_rect_seh(tab_bar, tb_rc) || tb_rc.width() < kMinHeaderPx || tb_rc.height() < kMinHeaderPx) return;

            const auto* tabs_beg = *reinterpret_cast<const BoostSp* const*>(tb + off::kDockTabBarTabsBegin);
            const auto* tabs_end = *reinterpret_cast<const BoostSp* const*>(tb + off::kDockTabBarTabsEnd);
            if (!vpanel::seh::is_plausible_ptr(tabs_beg) || !vpanel::seh::is_plausible_ptr(tabs_end) || tabs_end <= tabs_beg) return;
            const ptrdiff_t raw_n = tabs_end - tabs_beg;
            if (raw_n <= 0 || raw_n > 128) return;

            RectI tab_rects[128]{};
            size_t tab_n = 0;
            for (ptrdiff_t i = 0; i < raw_n && tab_n < 128u; ++i) {
                void* t = tabs_beg[i].px;
                if (!vt_is(t, vt_tab)) continue;
                int32_t vis = 0;
                if (!vpanel::seh::read_pwview_visible_seh(t, vis) || vis != 1) continue;
                RectI tr{};
                if (view_screen_rect_seh(t, tr)) tab_rects[tab_n++] = tr;
            }
            const RectI hit_rc = compute_dock_tabbar_hit_strip(tb_rc, tab_rects, tab_n);
            if (hit_rc.empty()) return;

            HeaderCandidate c{};
            c.id         = id;
            c.action_bar = reinterpret_cast<uint64_t>(drag_bar);
            c.kind       = HeaderKind::DockTabBar;
            c.state      = drag_cand.state;
            c.bar        = hit_rc;
            for (int i = 0; i < kButtonSlots; ++i) c.btn_vis[i] = drag_cand.btn_vis[i];
            c.host_root  = drag_cand.host_root;
            cands_[io_n++] = c;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            seh_faults_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // Reproduces the stock chevron click for the chosen button, then confirms the new state.
    bool perform_toggle_seh(const HeaderCandidate& c, HeaderToggle tg) noexcept {
        void* bar = reinterpret_cast<void*>(c.action_bar ? c.action_bar : c.id);
        __try {
            auto* b = reinterpret_cast<uint8_t*>(bar);
            if (c.kind == HeaderKind::DockColumn || c.kind == HeaderKind::DockTabBar) {
                if (!vt_is(bar, base_ + rva::kVtablePWDockDragBar)) return false;
                if (*reinterpret_cast<const int32_t*>(b + off::kDockDragBarState) != c.state) return false;
                using FnBody = void(__fastcall*)(void*);
                if (tg.button == HeaderButton::Collapse) {
                    fn_at<FnBody>(rva::kFnDockDragBarToggleCollapse)(bar);
                } else if (tg.button == HeaderButton::Iconize) {
                    fn_at<FnBody>(rva::kFnDockDragBarToggleIconize)(bar);
                } else {
                    return false;
                }
                return *reinterpret_cast<const int32_t*>(b + off::kDockDragBarState) == tg.new_state;
            }
            if (c.kind == HeaderKind::BoothBar || c.kind == HeaderKind::BoothTabBar) {
                if (!vt_is(bar, base_ + rva::kVtablePWBoothDragBar)) return false;
                auto* st_p = reinterpret_cast<int32_t*>(b + off::kBoothDragBarState);
                const int32_t st = *st_p;
                if (st != c.state) return false;
                using FnSetState = void(__fastcall*)(void*, int32_t);
                using FnRefresh  = void(__fastcall*)(void*);
                using FnNotify   = void(__fastcall*)(void*, int32_t);
                using FnSymGet   = int32_t(__fastcall*)(void*);
                auto* alt_dir = reinterpret_cast<int32_t*>(b + off::kBoothDragBarAltDir);
                const int32_t alt_en = *reinterpret_cast<const int32_t*>(b + off::kBoothDragBarAltEnabled);
                switch (tg.button) {
                case HeaderButton::Collapse:
                    fn_at<FnSetState>(rva::kFnBoothDragBarSetState)(bar, (st == 3) ? 1 : 3);
                    break;
                case HeaderButton::Iconize:
                    if (st == 2) {
                        fn_at<FnSetState>(rva::kFnBoothDragBarSetState)(bar, 1);
                    } else if (st == 1) {
                        fn_at<FnSetState>(rva::kFnBoothDragBarSetState)(bar, 2);
                        if (alt_en != 0 && *alt_dir != 0) {
                            *alt_dir = 0;
                            fn_at<FnRefresh>(rva::kFnBoothDragBarRefreshIcons)(bar);
                        }
                    } else {
                        return false;
                    }
                    break;
                case HeaderButton::IconizeAlt:
                    if (st == 2) {
                        fn_at<FnSetState>(rva::kFnBoothDragBarSetState)(bar, 1);
                    } else if (st == 1) {
                        fn_at<FnSetState>(rva::kFnBoothDragBarSetState)(bar, 2);
                        if (alt_en != 0 && *alt_dir == 0) {
                            *alt_dir = 1;
                            fn_at<FnRefresh>(rva::kFnBoothDragBarRefreshIcons)(bar);
                        }
                    } else {
                        return false;
                    }
                    break;
                default:
                    return false;
                }
                const int32_t sym = fn_at<FnSymGet>(vpanel::rva::kHelperSymIdGet)(
                    reinterpret_cast<void*>(base_ + rva::kSymBoothDragBarCollapse));
                fn_at<FnNotify>(rva::kFnViewNotify)(bar, sym);
                return *st_p == tg.new_state;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            seh_faults_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }

    uintptr_t             base_     = 0;
    bool                  verified_ = false;
    std::atomic<bool>     enabled_{ false };
    std::atomic<uint8_t>  collapse_target_{ static_cast<uint8_t>(CollapseTarget::Full) };
    DoubleTapHeaderCore  core_{};
    HeaderCandidate      cands_[kMaxCandidates]{};
    size_t               cand_n_   = 0;
    std::atomic<size_t>  cand_n_stat_{ 0 };
    uint64_t             cache_t_  = 0ULL;
    std::atomic<size_t>   tabbar_cand_n_{ 0 };
    std::atomic<uint64_t> tabbar_fires_{ 0 };
    std::atomic<uint64_t> rebuilds_{ 0 };
    std::atomic<uint64_t> seh_faults_{ 0 };
    std::atomic<uint64_t> to_collapsed_{ 0 };
    std::atomic<uint64_t> to_expanded_{ 0 };
    std::atomic<uint64_t> to_icons_{ 0 };
};

} // namespace dock_dbltap

using DockHeaderDoubleTapEngine = dock_dbltap::DockHeaderDoubleTapEngine;

} // namespace csp_turbo
