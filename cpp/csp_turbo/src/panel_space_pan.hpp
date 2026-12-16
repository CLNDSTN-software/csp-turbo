#pragma once

// ============================================================================
// Hold Space to Scroll for CSP-Turbo panels (PanelSpacePan)
// ============================================================================
// Hold Space over any scrollable CSP-Turbo panel or popup, press the left button
// (mouse, Windows Ink or Wintab pen) and drag: the content follows the hand, like
// CSP's own Hand tool on the canvas.
//
// Design rules:
//   * Static-only helper. No window class, no hook, no timer, no subclassing and no
//     heap: each integrated WndProc calls wants() + pre_wndproc() before its switch.
//   * All per-window state lives in an HWND-keyed side table, so no frozen-ABI
//     struct (TurboFeaturesPanel, TurboConfig, TurboStats, HotReloadHostContext)
//     gains a member.
//   * Space key messages are never swallowed at PreTranslate level; CSP keeps
//     seeing them exactly as over any native palette.
//   * Plain Space only. Ctrl / Shift / Alt / Win + Space stay CSP zoom / rotate.
//   * A Space hold that started while typing in a text box or while recording a
//     shortcut is "tainted" and never becomes a pan.
//   * Cursors are built once per DLL generation and destroyed in shutdown().
// All mutable state is UI-thread only; the three atomics are read from the
// SetCursor IAT hook and the PreTranslate detour.

#include "csp_theme.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>

namespace csp_turbo {

// One scrollable region of a panel, built on the caller's stack for the current message.
struct PanRegion {
    RECT  viewport{};                 // client px; a press inside starts a pan. Excludes scrollbar strip + pinned chrome.
    int*  pos_y     = nullptr;        // scroll variable (px, or rows when quantum_y > 1). nullptr = axis absent.
    int   max_y     = 0;              // same unit as *pos_y. 0 = not scrollable.
    int*  pos_x     = nullptr;
    int   max_x     = 0;
    int   quantum_y = 1;              // px per unit of *pos_y (22 for row-indexed dropdown popups)
    int   quantum_x = 1;
    // Optional custom setter (the panel's own scroll_to). Receives units of *pos. Default: write + InvalidateRect.
    void (*apply)(void* ctx, HWND hwnd, int x, int y) noexcept = nullptr;
};

struct PanHost {
    const PanRegion* regions    = nullptr;
    int              count      = 0;
    bool             suppressed = false;  // caller's editing / capture / recording flags, already evaluated
    uint32_t         flags      = 0;      // PanelSpacePan::kRequireOwnFocus
    void*            ctx        = nullptr;  // passed to apply / on_begin / on_end
    void (*on_begin)(void* ctx, HWND hwnd, int region) noexcept = nullptr;  // close dropdowns, hide previews
    void (*on_end)(void* ctx, HWND hwnd, int region) noexcept   = nullptr;
};

// Pure pan math + drag record. No Win32 calls. Unit-testable on its own.
struct PanelSpacePanState {
    bool  dragging      = false;
    int   region        = -1;
    POINT anchor_pt{};                // client px at press, or at the last clamp re-anchor
    int   anchor_x      = 0;          // scroll position in px at the anchor
    int   anchor_y      = 0;
    bool  hover_armed   = false;      // open hand currently shown
    bool  hover_cleared = false;      // one-shot WM_MOUSELEAVE already sent for this arm

    // Natural hand-pan: dragging up (cur < anchor) increases scroll.
    static constexpr int target_px(int anchor_scroll_px, int anchor_px, int cur_px, int max_px) noexcept {
        const int want = anchor_scroll_px + (anchor_px - cur_px);
        return want < 0 ? 0 : (want > max_px ? max_px : want);
    }
    // px -> units, rounded to the nearest row for quantized surfaces.
    static constexpr int to_units(int px, int quantum) noexcept {
        return quantum <= 1 ? px : (px + quantum / 2) / quantum;
    }

    void begin(int region_idx, POINT pt, int pos_x_px, int pos_y_px) noexcept {
        dragging  = true;
        region    = region_idx;
        anchor_pt = pt;
        anchor_x  = pos_x_px;
        anchor_y  = pos_y_px;
    }

    // Returns the new {x, y} in px. Re-anchors on a clamped axis so a reversal moves content at once.
    POINT update(POINT cur, int max_x_px, int max_y_px) noexcept {
        const int wx = anchor_x + (anchor_pt.x - cur.x);
        const int wy = anchor_y + (anchor_pt.y - cur.y);            // drag up -> scroll grows
        const int nx = std::clamp(wx, 0, std::max(0, max_x_px));
        const int ny = std::clamp(wy, 0, std::max(0, max_y_px));
        if (nx != wx) { anchor_pt.x = cur.x; anchor_x = nx; }       // re-anchor on the clamped axis only
        if (ny != wy) { anchor_pt.y = cur.y; anchor_y = ny; }
        return POINT{ nx, ny };
    }

    void end() noexcept { dragging = false; region = -1; }
};

// Test seam input for PanelSpacePan (keys, focus, cursor and hit window). Namespace scope so its
// default member initializers are usable inside PanelSpacePan's inline static members.
struct PanelSpacePanTestInput {
    bool  use = false;
    bool  space = false, ctrl = false, shift = false, alt = false, win = false, lbutton = false;
    bool  focus_use  = false; HWND focus      = nullptr;   // GetFocus() replacement
    bool  cursor_use = false; POINT cursor{};               // client point replacing GetCursorPos + ScreenToClient
    bool  point_use  = false; HWND point_hwnd = nullptr;    // WindowFromPoint() replacement
};

// One registered panel window in PanelSpacePan's HWND-keyed side table.
struct PanelSpacePanSlot {
    HWND               hwnd    = nullptr;
    PanelSpacePanState st{};
    int*               drag_py = nullptr;   // region identity for the active drag (by pointer, not index)
    int*               drag_px = nullptr;
    bool               eat_up  = false;     // swallow the LMB up that follows a pan press ended early
};

class PanelSpacePan {
public:
    static constexpr uint32_t kRequireOwnFocus = 1u;   // arm only when GetFocus() == hwnd (modal-hosted page)
    static constexpr int      kMaxSlots        = 24;   // 10 surfaces today

    // ---- WndProc side -------------------------------------------------------------------
    // Cheap gate. Call first in every integrated WndProc. Registers the HWND on mouse traffic,
    // forgets it on WM_NCDESTROY, and returns true only when pre_wndproc could act
    // (Space latched down, or this HWND is armed / mid-pan) AND msg is one the helper handles.
    static bool wants(HWND hwnd, UINT msg) noexcept;

    // Returns true when the message is consumed; the WndProc then returns `out` at once.
    static bool pre_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                            const PanHost& host, LRESULT& out) noexcept;

    // For a child EDIT's subclass proc: lets a Space-press on an unfocused child pan the parent.
    // Maps the point and forwards to the parent; the parent's own gate decides. Returns true if consumed.
    static bool child_forward(HWND child, HWND parent, UINT msg, WPARAM wp, LPARAM lp, LRESULT& out) noexcept;

    // ---- dllmain side (enhancement only) -------------------------------------------------
    // Call once per UI-thread message after the Space key state is settled. `space_raw` is the unmasked
    // state, `key_reserved` is true while another feature consumes keys (hotkey capture).
    // Returns true when Space must be hidden from canvas-navigation consumers for this message.
    static bool on_ui_msg(const MSG* msg, bool space_raw, bool key_reserved) noexcept;
    static bool lmb_owned_by_panel() noexcept { return s_lmb_owned_.load(std::memory_order_relaxed); }
    static bool drag_active() noexcept        { return s_drag_hwnd_.load(std::memory_order_relaxed) != nullptr; }
    // Closed hand while dragging, open hand while armed over a panel, else nullptr. One relaxed load.
    static HCURSOR cursor_override() noexcept { return s_override_cur_.load(std::memory_order_relaxed); }

    // ---- lifetime ------------------------------------------------------------------------
    static void forget(HWND hwnd) noexcept;   // WM_NCDESTROY (also done inside wants())
    static void shutdown() noexcept;          // generation teardown: release capture, restore arrow, destroy cursors

    // ---- activation guard (public for tests) --------------------------------------------
    // True when plain Space (no Ctrl/Shift/Alt/Win, not tainted, not focused on an EDIT box) is held.
    static bool plain_space_held(HWND hwnd, bool suppressed = false) noexcept;

    // Space down, no Ctrl/Shift/Alt/Win, hold not tainted, host not suppressed, focus not a text input
    // (and == hwnd under kRequireOwnFocus), point inside a region whose max > 0. Returns region or -1.
    static int can_space_pan(HWND hwnd, POINT client_pt, const PanHost& host) noexcept;

    // ---- cursors -------------------------------------------------------------------------
    static HCURSOR open_cur() noexcept;
    static HCURSOR closed_cur() noexcept;
    // Builds one hand cursor (16x16 glyph scaled by an integer factor, centred in a canvas x canvas
    // cursor, hotspot at the glyph centre). Caller owns the handle. Public for tests.
    static HCURSOR build_hand_cursor(bool closed, int scale, int canvas, POINT* hotspot_out = nullptr) noexcept;
    static const char* const* glyph_rows(bool closed) noexcept;

    // ---- test seams ----------------------------------------------------------------------
    using TestInput = PanelSpacePanTestInput;
    static void test_set_input(const TestInput& in) noexcept { s_test_ = in; }
    static void test_reset() noexcept;                      // clears slots, latches, test input (not cursors)
    static int  test_slot_count() noexcept;
    static bool test_is_dragging(HWND hwnd) noexcept;
    static bool test_is_armed(HWND hwnd) noexcept;
    static bool test_is_tainted() noexcept { return s_tainted_; }
    static bool test_cursors_owned() noexcept { return s_cur_owned_; }
    static const PanelSpacePanState* test_state(HWND hwnd) noexcept;

private:
    using Slot = PanelSpacePanSlot;
    static inline Slot                 s_slots_[kMaxSlots]{};
    static inline int                  s_last_hit_      = 0;       // O(1) repeat lookups
    static inline bool                 s_space_latched_ = false;   // fed by on_ui_msg
    static inline bool                 s_feed_seen_     = false;   // false -> fall back to GetKeyState
    static inline bool                 s_tainted_       = false;   // this Space hold belongs to typing / capture
    static inline bool                 s_sending_leave_ = false;   // our own synthetic WM_MOUSELEAVE is in flight
    static inline bool                 s_forwarding_    = false;   // child_forward is relaying a message
    static inline bool                 s_forward_acted_ = false;
    static inline bool                 s_self_space_    = false;   // Space edge seen by a focused panel while unfed
    static inline std::atomic<bool>    s_lmb_owned_{false};
    static inline std::atomic<HWND>    s_drag_hwnd_{nullptr};
    static inline std::atomic<HCURSOR> s_override_cur_{nullptr};
    static inline HCURSOR              s_cur_open_   = nullptr;    // CreateIconIndirect, owned
    static inline HCURSOR              s_cur_closed_ = nullptr;
    static inline bool                 s_cur_owned_  = false;      // false when falling back to IDC_SIZEALL
    static inline bool                 s_cur_tried_  = false;
    static inline TestInput            s_test_{};

    static Slot* find(HWND hwnd) noexcept;
    static Slot* touch(HWND hwnd) noexcept;                  // find or claim a free slot; evicts dead slots when full
    static bool  owns(HWND hwnd) noexcept;                   // registered, or a direct child of a registered panel
    static bool  key_down(int vk) noexcept;                  // test seam, else GetKeyState
    static HWND  focus_now() noexcept;                       // test seam, else GetFocus
    static bool  space_down() noexcept;                      // latched when fed, else key_down(VK_SPACE)
    static POINT cursor_client(HWND hwnd) noexcept;          // test seam, else GetCursorPos + ScreenToClient
    static HWND  window_at(POINT screen_pt) noexcept;        // test seam, else WindowFromPoint
    static bool  any_button_down() noexcept;
    static void  begin_drag(Slot&, HWND, int region, POINT pt, const PanHost&) noexcept;
    static void  end_drag(Slot&, HWND, const PanHost*, bool release_capture) noexcept;
    static void  apply(HWND, const PanRegion&, const PanHost&, int x_px, int y_px) noexcept;
    static void  arm(Slot&, HWND) noexcept;
    static void  disarm(Slot&, HWND, bool post_move) noexcept;
    static void  clear_hover_once(Slot&, HWND) noexcept;
    static void  refresh_at(POINT screen_pt, HWND only_for = nullptr) noexcept;  // epoch bump + synthetic WM_SETCURSOR
    static void  refresh_cursor(HWND hwnd) noexcept;
    static void  ensure_cursors() noexcept;
    static int   region_of(const Slot&, const PanHost&) noexcept;
};

// ============================================================================
// Implementation
// ============================================================================

inline const char* const* PanelSpacePan::glyph_rows(bool closed) noexcept {
    // '#' = black outline, '.' = white fill, ' ' = transparent. 16 x 16.
    static const char* const kOpen[16] = {
        "       ##       ",
        "   ## #..###    ",
        "  #..##..#..#   ",
        "  #..##..#..# # ",
        "   #..#..#..##.#",
        "   #..#..#..#..#",
        " ## #........#.#",
        "#..##..........#",
        "#...#.........# ",
        " #............# ",
        "  #...........# ",
        "  #..........#  ",
        "   #.........#  ",
        "    #.......#   ",
        "     #......#   ",
        "     ########   ",
    };
    static const char* const kClosed[16] = {
        "                ",
        "                ",
        "                ",
        "   ## ## ##     ",
        "  #..#..#..###  ",
        "  #..#..#..#..# ",
        " ###..........# ",
        "#..#..........# ",
        "#.............# ",
        " #............# ",
        "  #...........# ",
        "  #..........#  ",
        "   #.........#  ",
        "    #.......#   ",
        "     #......#   ",
        "     ########   ",
    };
    return closed ? kClosed : kOpen;
}

inline HCURSOR PanelSpacePan::build_hand_cursor(bool closed, int scale, int canvas, POINT* hotspot_out) noexcept {
    scale  = std::clamp(scale, 1, 8);
    canvas = std::clamp(canvas, 16 * scale, 256);
    const int glyph = 16 * scale;
    const int off   = (canvas - glyph) / 2;
    const char* const* rows = glyph_rows(closed);

    BITMAPV5HEADER bi{};
    bi.bV5Size        = sizeof(bi);
    bi.bV5Width       = canvas;
    bi.bV5Height      = -canvas;            // top-down
    bi.bV5Planes      = 1;
    bi.bV5BitCount    = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask     = 0x00FF0000u;
    bi.bV5GreenMask   = 0x0000FF00u;
    bi.bV5BlueMask    = 0x000000FFu;
    bi.bV5AlphaMask   = 0xFF000000u;
    void* bits = nullptr;
    HDC sdc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(sdc, reinterpret_cast<const BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    if (sdc) ReleaseDC(nullptr, sdc);
    if (!color || !bits) {
        if (color) DeleteObject(color);
        return nullptr;
    }
    auto* px = static_cast<uint32_t*>(bits);
    std::memset(px, 0, static_cast<size_t>(canvas) * static_cast<size_t>(canvas) * sizeof(uint32_t));
    for (int gy = 0; gy < 16; ++gy) {
        const char* row = rows[gy];
        for (int gx = 0; gx < 16 && row[gx]; ++gx) {
            const char c = row[gx];
            if (c != '#' && c != '.') continue;
            const uint32_t v = (c == '#') ? 0xFF000000u : 0xFFFFFFFFu;   // premultiplied, fully opaque
            for (int sy = 0; sy < scale; ++sy) {
                uint32_t* line = px + static_cast<size_t>(off + gy * scale + sy) * static_cast<size_t>(canvas);
                for (int sx = 0; sx < scale; ++sx) line[off + gx * scale + sx] = v;
            }
        }
    }
    // Monochrome AND mask, all zero: the alpha channel decides visibility.
    static uint8_t s_mask_zero[256 * 256 / 8]{};
    HBITMAP mask = CreateBitmap(canvas, canvas, 1, 1, s_mask_zero);
    if (!mask) { DeleteObject(color); return nullptr; }
    const POINT hot{ off + glyph / 2, off + glyph / 2 };
    ICONINFO ii{};
    ii.fIcon    = FALSE;
    ii.xHotspot = static_cast<DWORD>(hot.x);
    ii.yHotspot = static_cast<DWORD>(hot.y);
    ii.hbmMask  = mask;
    ii.hbmColor = color;
    HCURSOR cur = reinterpret_cast<HCURSOR>(CreateIconIndirect(&ii));
    DeleteObject(mask);
    DeleteObject(color);
    if (cur && hotspot_out) *hotspot_out = hot;
    return cur;
}

inline void PanelSpacePan::ensure_cursors() noexcept {
    if (s_cur_tried_) return;
    s_cur_tried_ = true;
    const int sys = std::max(16, GetSystemMetrics(SM_CXCURSOR));
    const int scale = std::max(1, sys / 32);
    HCURSOR o = build_hand_cursor(false, scale, sys);
    HCURSOR c = build_hand_cursor(true, scale, sys);
    if (o && c) {
        s_cur_open_   = o;
        s_cur_closed_ = c;
        s_cur_owned_  = true;
        return;
    }
    if (o) DestroyCursor(o);
    if (c) DestroyCursor(c);
    HCURSOR all = LoadCursorW(nullptr, MAKEINTRESOURCEW(32646) /* IDC_SIZEALL */);
    s_cur_open_   = all;
    s_cur_closed_ = all;
    s_cur_owned_  = false;
}

inline HCURSOR PanelSpacePan::open_cur() noexcept   { ensure_cursors(); return s_cur_open_; }
inline HCURSOR PanelSpacePan::closed_cur() noexcept { ensure_cursors(); return s_cur_closed_; }

inline PanelSpacePan::Slot* PanelSpacePan::find(HWND hwnd) noexcept {
    if (!hwnd) return nullptr;
    if (s_slots_[s_last_hit_].hwnd == hwnd) return &s_slots_[s_last_hit_];
    for (int i = 0; i < kMaxSlots; ++i) {
        if (s_slots_[i].hwnd == hwnd) { s_last_hit_ = i; return &s_slots_[i]; }
    }
    return nullptr;
}

inline PanelSpacePan::Slot* PanelSpacePan::touch(HWND hwnd) noexcept {
    if (!hwnd) return nullptr;
    if (Slot* s = find(hwnd)) return s;
    int free_idx = -1;
    for (int i = 0; i < kMaxSlots; ++i) {
        if (!s_slots_[i].hwnd) { free_idx = i; break; }
    }
    if (free_idx < 0) {
        // Table full: evict slots whose window is gone (a recycled HWND value never inherits state).
        for (int i = 0; i < kMaxSlots; ++i) {
            if (!IsWindow(s_slots_[i].hwnd)) {
                if (s_drag_hwnd_.load(std::memory_order_relaxed) == s_slots_[i].hwnd) {
                    s_drag_hwnd_.store(nullptr, std::memory_order_relaxed);
                    s_override_cur_.store(nullptr, std::memory_order_relaxed);
                }
                s_slots_[i] = Slot{};
                if (free_idx < 0) free_idx = i;
            }
        }
    }
    if (free_idx < 0) return nullptr;
    s_slots_[free_idx] = Slot{};
    s_slots_[free_idx].hwnd = hwnd;
    s_last_hit_ = free_idx;
    return &s_slots_[free_idx];
}

inline bool PanelSpacePan::owns(HWND hwnd) noexcept {
    if (!hwnd) return false;
    if (find(hwnd)) return true;
    const HWND parent = GetParent(hwnd);
    return parent && find(parent) != nullptr;
}

inline bool PanelSpacePan::key_down(int vk) noexcept {
    if (s_test_.use) {
        switch (vk) {
            case VK_SPACE:   return s_test_.space;
            case VK_CONTROL: return s_test_.ctrl;
            case VK_SHIFT:   return s_test_.shift;
            case VK_MENU:    return s_test_.alt;
            case VK_LWIN:
            case VK_RWIN:    return s_test_.win;
            case VK_LBUTTON: return s_test_.lbutton;
            default:         return false;
        }
    }
    return (GetKeyState(vk) & 0x8000) != 0;
}

inline HWND PanelSpacePan::focus_now() noexcept {
    if (s_test_.use && s_test_.focus_use) return s_test_.focus;
    return GetFocus();
}

inline bool PanelSpacePan::space_down() noexcept {
    if (s_test_.use) return s_test_.space;
    if (s_feed_seen_) return s_space_latched_;
    return (GetKeyState(VK_SPACE) & 0x8000) != 0;
}

inline POINT PanelSpacePan::cursor_client(HWND hwnd) noexcept {
    if (s_test_.use && s_test_.cursor_use) return s_test_.cursor;
    POINT pt{};
    GetCursorPos(&pt);
    ScreenToClient(hwnd, &pt);
    return pt;
}

inline HWND PanelSpacePan::window_at(POINT screen_pt) noexcept {
    if (s_test_.use && s_test_.point_use) return s_test_.point_hwnd;
    return WindowFromPoint(screen_pt);
}

inline bool PanelSpacePan::any_button_down() noexcept {
    if (s_test_.use) return s_test_.lbutton;
    return key_down(VK_LBUTTON) || key_down(VK_RBUTTON) || key_down(VK_MBUTTON);
}

inline bool PanelSpacePan::plain_space_held(HWND hwnd, bool suppressed) noexcept {
    if (!hwnd || suppressed || s_tainted_) return false;
    if (!key_down(VK_SPACE)) return false;
    if (key_down(VK_CONTROL) || key_down(VK_MENU) || key_down(VK_SHIFT) ||
        key_down(VK_LWIN) || key_down(VK_RWIN)) return false;
    const HWND f = focus_now();
    if (f && f != hwnd && is_win32_text_edit_class(f)) return false;
    return true;
}

inline int PanelSpacePan::can_space_pan(HWND hwnd, POINT pt, const PanHost& host) noexcept {
    if (!plain_space_held(hwnd, host.suppressed))               return -1;
    const HWND f = focus_now();
    if ((host.flags & kRequireOwnFocus) && f != hwnd)           return -1;
    if (!host.regions)                                          return -1;
    for (int i = 0; i < host.count; ++i) {
        const PanRegion& r = host.regions[i];
        if (!PtInRect(&r.viewport, pt)) continue;
        const bool can_y = r.pos_y && r.max_y > 0;
        const bool can_x = r.pos_x && r.max_x > 0;
        return (can_y || can_x) ? i : -1;                                    // max_scroll == 0 -> no-op
    }
    return -1;
}

inline int PanelSpacePan::region_of(const Slot& s, const PanHost& host) noexcept {
    if (!host.regions) return -1;
    for (int i = 0; i < host.count; ++i) {
        if (host.regions[i].pos_y == s.drag_py && host.regions[i].pos_x == s.drag_px) return i;
    }
    return -1;
}

inline void PanelSpacePan::apply(HWND hwnd, const PanRegion& r, const PanHost& host, int x_px, int y_px) noexcept {
    const int qx = std::max(1, r.quantum_x);
    const int qy = std::max(1, r.quantum_y);
    const int ux = r.pos_x ? std::clamp(PanelSpacePanState::to_units(x_px, qx), 0, std::max(0, r.max_x)) : 0;
    const int uy = r.pos_y ? std::clamp(PanelSpacePanState::to_units(y_px, qy), 0, std::max(0, r.max_y)) : 0;
    const bool chx = r.pos_x && *r.pos_x != ux;
    const bool chy = r.pos_y && *r.pos_y != uy;
    if (!chx && !chy) return;
    if (r.apply) {
        r.apply(host.ctx, hwnd, r.pos_x ? ux : 0, r.pos_y ? uy : 0);
        return;
    }
    if (chx) *r.pos_x = ux;
    if (chy) *r.pos_y = uy;
    InvalidateRect(hwnd, nullptr, FALSE);
}

inline void PanelSpacePan::arm(Slot& s, HWND) noexcept {
    s.st.hover_armed = true;
    s_override_cur_.store(open_cur(), std::memory_order_relaxed);
}

inline void PanelSpacePan::disarm(Slot& s, HWND hwnd, bool post_move) noexcept {
    const bool was = s.st.hover_armed;
    s.st.hover_armed   = false;
    s.st.hover_cleared = false;
    if (!s.st.dragging) {
        const HCURSOR cur = s_override_cur_.load(std::memory_order_relaxed);
        if (cur && cur == s_cur_open_) s_override_cur_.store(nullptr, std::memory_order_relaxed);
    }
    if (was) {
        notify_csp_cursor_changed();
        if (post_move && hwnd && IsWindow(hwnd)) {
            // Bring hover highlight back without the user moving the mouse.
            const POINT pt = cursor_client(hwnd);
            PostMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(static_cast<int16_t>(pt.x), static_cast<int16_t>(pt.y)));
        }
    }
}

inline void PanelSpacePan::clear_hover_once(Slot& s, HWND hwnd) noexcept {
    if (s.st.hover_cleared || !hwnd || !IsWindow(hwnd)) return;
    s.st.hover_cleared = true;
    // Clears the panel's hover highlight / hides History's preview through its own WM_MOUSELEAVE code.
    const bool prev = s_sending_leave_;
    s_sending_leave_ = true;
    SendMessageW(hwnd, WM_MOUSELEAVE, 0, 0);
    s_sending_leave_ = prev;
}

inline void PanelSpacePan::begin_drag(Slot& s, HWND hwnd, int region, POINT pt, const PanHost& host) noexcept {
    if (!host.regions || region < 0 || region >= host.count) return;
    const PanRegion& r = host.regions[region];
    if (host.on_begin) host.on_begin(host.ctx, hwnd, region);
    s.drag_py = r.pos_y;
    s.drag_px = r.pos_x;
    s.eat_up  = true;
    const int px = r.pos_x ? *r.pos_x * std::max(1, r.quantum_x) : 0;
    const int py = r.pos_y ? *r.pos_y * std::max(1, r.quantum_y) : 0;
    s.st.begin(region, pt, px, py);
    s.st.hover_armed   = false;
    s.st.hover_cleared = true;
    s_drag_hwnd_.store(hwnd, std::memory_order_relaxed);
    const HCURSOR closed = closed_cur();
    s_override_cur_.store(closed, std::memory_order_relaxed);
    SetCapture(hwnd);
    if (closed) SetCursor(closed);
    notify_csp_cursor_changed();
}

inline void PanelSpacePan::end_drag(Slot& s, HWND hwnd, const PanHost* host, bool release_capture) noexcept {
    if (!s.st.dragging) return;
    const int region = s.st.region;
    s.st.end();
    s.drag_py = nullptr;
    s.drag_px = nullptr;
    s.st.hover_armed   = false;
    s.st.hover_cleared = false;
    if (s_drag_hwnd_.load(std::memory_order_relaxed) == hwnd) s_drag_hwnd_.store(nullptr, std::memory_order_relaxed);
    s_override_cur_.store(nullptr, std::memory_order_relaxed);
    if (release_capture && GetCapture() == hwnd) ReleaseCapture();
    if (host && host->on_end) host->on_end(host->ctx, hwnd, region);
    notify_csp_cursor_changed();
}

inline void PanelSpacePan::refresh_at(POINT screen_pt, HWND only_for) noexcept {
    HWND h = window_at(screen_pt);
    if (!h) return;
    HWND panel = find(h) ? h : nullptr;
    if (!panel) {
        const HWND parent = GetParent(h);
        if (parent && find(parent)) panel = parent;
    }
    if (!panel || (only_for && panel != only_for) || !IsWindow(h)) return;
    notify_csp_cursor_changed();
    // Send to the window under the point: a child EDIT forwards to its panel while Space is held,
    // or shows its own I-beam once Space is released.
    SendMessageW(h, WM_SETCURSOR, reinterpret_cast<WPARAM>(h), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

inline void PanelSpacePan::refresh_cursor(HWND hwnd) noexcept {
    POINT pt{};
    if (s_test_.use && s_test_.cursor_use) {
        pt = s_test_.cursor;
        ClientToScreen(hwnd, &pt);
    } else {
        GetCursorPos(&pt);
    }
    refresh_at(pt, hwnd);
}

inline bool PanelSpacePan::wants(HWND hwnd, UINT msg) noexcept {
    if (msg == WM_NCDESTROY) { forget(hwnd); return false; }
    switch (msg) {
        case WM_SETCURSOR: case WM_MOUSEMOVE:
            touch(hwnd);                       // keeps the registry current for on_ui_msg / owns()
            [[fallthrough]];
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEWHEEL:  case WM_CONTEXTMENU: case WM_MOUSELEAVE:
        case WM_CAPTURECHANGED: case WM_CANCELMODE: case WM_KILLFOCUS:
        case WM_SHOWWINDOW: case WM_ENABLE:
        case WM_CHAR:
            break;
        case WM_KEYDOWN: case WM_KEYUP:
            return true;                       // rare; lets a focused panel see Space edges PreTranslate missed
        default:
            return false;
    }
    if (s_forwarding_) return true;
    if (s_drag_hwnd_.load(std::memory_order_relaxed) == hwnd) return true;
    const Slot* s = find(hwnd);
    if (s && (s->st.hover_armed || s->st.dragging || s->eat_up)) return true;
    return space_down();                       // latched bool: no syscall once dllmain feeds it
}

inline bool PanelSpacePan::pre_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                       const PanHost& host, LRESULT& out) noexcept {
    // A relayed child message is handled here only; nested sends made while handling it are normal traffic.
    const bool fwd = s_forwarding_;
    s_forwarding_ = false;
    Slot* sp = touch(hwnd);
    if (!sp) {
        if (fwd) { out = 0; return true; }
        return false;
    }
    Slot& s = *sp;
    PanelSpacePanState& S = s.st;
    bool consumed = false;

    switch (msg) {
        case WM_SETCURSOR: {
            if (reinterpret_cast<HWND>(wp) != hwnd || LOWORD(lp) != HTCLIENT) {
                if (S.hover_armed && !S.dragging) disarm(s, hwnd, false);
                break;
            }
            if (S.dragging) {
                handle_csp_hosted_setcursor(hwnd, wp, lp, out, closed_cur());
                out = TRUE;
                consumed = true;
                break;
            }
            const int region = (!any_button_down() && GetCapture() == nullptr)
                                   ? can_space_pan(hwnd, cursor_client(hwnd), host) : -1;
            if (region >= 0) {
                arm(s, hwnd);
                handle_csp_hosted_setcursor(hwnd, wp, lp, out, open_cur());
                out = TRUE;
                consumed = true;
                if (fwd) s_forward_acted_ = true;
                clear_hover_once(s, hwnd);
                break;
            }
            if (S.hover_armed) disarm(s, hwnd, true);
            break;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: {
            if (S.dragging) { out = 0; consumed = true; break; }
            s.eat_up = false;
            const POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            const int region = can_space_pan(hwnd, pt, host);
            if (region < 0) break;
            begin_drag(s, hwnd, region, pt, host);
            if (fwd) s_forward_acted_ = true;
            out = 0;
            consumed = true;
            break;
        }
        case WM_MOUSEMOVE: {
            if (S.dragging) {
                out = 0;
                consumed = true;
                if (!(wp & MK_LBUTTON)) { end_drag(s, hwnd, &host, true); s.eat_up = false; break; }  // missed button-up
                const int ri = region_of(s, host);
                if (ri < 0 || !host.regions || ri >= host.count) { end_drag(s, hwnd, &host, true); break; } // region vanished
                const PanRegion& r = host.regions[ri];
                const POINT cur{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                const int mx = r.pos_x ? std::max(0, r.max_x) * std::max(1, r.quantum_x) : 0;
                const int my = r.pos_y ? std::max(0, r.max_y) * std::max(1, r.quantum_y) : 0;
                const POINT p = S.update(cur, mx, my);
                apply(hwnd, r, host, p.x, p.y);
                break;
            }
            if (!(wp & MK_LBUTTON)) s.eat_up = false;
            if (S.hover_armed) {
                const POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                const bool btn = (wp & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)) != 0;
                const int region = (!btn && GetCapture() == nullptr) ? can_space_pan(hwnd, pt, host) : -1;
                if (region < 0) { disarm(s, hwnd, false); break; }
                clear_hover_once(s, hwnd);
                if (fwd) s_forward_acted_ = true;
                out = 0;
                consumed = true;
            }
            break;
        }
        case WM_LBUTTONUP: {
            if (S.dragging) {
                end_drag(s, hwnd, &host, true);
                s.eat_up = false;
                refresh_cursor(hwnd);
                out = 0;
                consumed = true;
            } else if (s.eat_up) {
                s.eat_up = false;                // the press was a pan press: never a click / pick
                out = 0;
                consumed = true;
            }
            break;
        }
        case WM_CAPTURECHANGED:
            if (S.dragging && reinterpret_cast<HWND>(lp) != hwnd) end_drag(s, hwnd, &host, false);
            break;
        case WM_CANCELMODE:
        case WM_KILLFOCUS:
            if (S.dragging) end_drag(s, hwnd, &host, true);
            break;
        case WM_SHOWWINDOW:
        case WM_ENABLE:
            if (S.dragging && wp == FALSE) end_drag(s, hwnd, &host, true);
            break;
        case WM_MOUSELEAVE:
            if (S.dragging) { out = 0; consumed = true; break; }
            if (S.hover_armed && !s_sending_leave_) disarm(s, hwnd, false);
            break;
        case WM_MOUSEWHEEL:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_CONTEXTMENU:
            if (S.dragging) { out = 0; consumed = true; }   // a wheel step mid-pan would break the anchor
            break;
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR: {
            const bool is_space = (msg == WM_CHAR) ? (wp == L' ') : (wp == VK_SPACE);
            if (!is_space) break;
            if (msg != WM_CHAR) {
                // A Space edge PreTranslate did not report (for example inside CSP's modal Preferences loop):
                // update the latch here and re-evaluate the hand at once.
                const bool down    = (msg == WM_KEYDOWN);
                const bool latched = s_feed_seen_ ? s_space_latched_ : s_self_space_;
                if (down != latched) {
                    if (s_feed_seen_) s_space_latched_ = down; else s_self_space_ = down;
                    if (!down) s_tainted_ = false;
                    if (!S.dragging) refresh_cursor(hwnd);
                }
            }
            if ((S.hover_armed || S.dragging) && focus_now() == hwnd) { out = 0; consumed = true; }
            break;
        }
        default:
            break;
    }

    if (!consumed && fwd) {
        // A relayed child message never reaches the panel's own code: the child handles it itself.
        out = 0;
        return true;
    }
    return consumed;
}

inline bool PanelSpacePan::child_forward(HWND child, HWND parent, UINT msg, WPARAM wp, LPARAM lp, LRESULT& out) noexcept {
    if (!child || !parent || s_forwarding_ || !IsWindow(child) || !IsWindow(parent)) return false;
    if (msg != WM_LBUTTONDOWN && msg != WM_LBUTTONDBLCLK && msg != WM_SETCURSOR && msg != WM_MOUSEMOVE) return false;
    if (!space_down()) return false;
    if (s_drag_hwnd_.load(std::memory_order_relaxed) != nullptr) return false;
    WPARAM fwp = wp;
    LPARAM flp = lp;
    if (msg == WM_SETCURSOR) {
        if (reinterpret_cast<HWND>(wp) != child || LOWORD(lp) != HTCLIENT) return false;
        fwp = reinterpret_cast<WPARAM>(parent);
    } else {
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        MapWindowPoints(child, parent, &pt, 1);
        flp = MAKELPARAM(static_cast<int16_t>(pt.x), static_cast<int16_t>(pt.y));
    }
    s_forwarding_    = true;
    s_forward_acted_ = false;
    const LRESULT r = SendMessageW(parent, msg, fwp, flp);
    s_forwarding_ = false;
    if (!s_forward_acted_) return false;
    s_forward_acted_ = false;
    out = (msg == WM_SETCURSOR) ? TRUE : r;
    return true;
}

inline bool PanelSpacePan::on_ui_msg(const MSG* msg, bool space_raw, bool key_reserved) noexcept {
    if (!msg) return false;
    s_feed_seen_ = true;
    const bool was = s_space_latched_;
    s_space_latched_ = space_raw;
    const UINT m = msg->message;
    const bool key_msg = (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_KEYUP || m == WM_SYSKEYUP || m == WM_CHAR);

    if (space_raw && !was) {
        s_tainted_ = key_reserved || (key_msg && is_win32_text_edit_class(msg->hwnd));
        refresh_at(msg->pt);
    } else if (!space_raw && was) {
        s_tainted_ = false;
        if (!drag_active()) s_override_cur_.store(nullptr, std::memory_order_relaxed);
        refresh_at(msg->pt);
    }

    switch (m) {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case 0x0246u /*WM_POINTERDOWN*/:
            s_lmb_owned_.store(owns(msg->hwnd), std::memory_order_relaxed);
            break;
        case WM_LBUTTONUP:
        case WM_NCLBUTTONUP:
        case 0x0247u /*WM_POINTERUP*/:
        case WM_CANCELMODE:
            s_lmb_owned_.store(false, std::memory_order_relaxed);
            break;
        case WM_CAPTURECHANGED:
            if (!drag_active()) s_lmb_owned_.store(false, std::memory_order_relaxed);
            break;
        case WM_MOUSEMOVE:
        case WM_NCMOUSEMOVE:
            // Second line of defence behind WM_MOUSELEAVE: the hand never follows the cursor off a panel.
            if (!drag_active() && s_override_cur_.load(std::memory_order_relaxed) != nullptr && !find(msg->hwnd)) {
                s_override_cur_.store(nullptr, std::memory_order_relaxed);
            }
            break;
        case WM_KILLFOCUS:
            s_tainted_ = false;
            if (!drag_active()) s_override_cur_.store(nullptr, std::memory_order_relaxed);
            break;
        case WM_ACTIVATEAPP:
            if (msg->wParam == 0) {
                s_tainted_ = false;
                if (!drag_active()) s_override_cur_.store(nullptr, std::memory_order_relaxed);
            }
            break;
        default:
            break;
    }
    return s_lmb_owned_.load(std::memory_order_relaxed) || drag_active();
}

inline void PanelSpacePan::forget(HWND hwnd) noexcept {
    if (!hwnd) return;
    for (int i = 0; i < kMaxSlots; ++i) {
        Slot& s = s_slots_[i];
        if (s.hwnd != hwnd) continue;
        if (s.st.dragging || s_drag_hwnd_.load(std::memory_order_relaxed) == hwnd) {
            if (GetCapture() == hwnd) ReleaseCapture();
            s_override_cur_.store(nullptr, std::memory_order_relaxed);
        } else if (s.st.hover_armed) {
            const HCURSOR cur = s_override_cur_.load(std::memory_order_relaxed);
            if (cur && cur == s_cur_open_) s_override_cur_.store(nullptr, std::memory_order_relaxed);
        }
        s = Slot{};
    }
    if (s_drag_hwnd_.load(std::memory_order_relaxed) == hwnd) s_drag_hwnd_.store(nullptr, std::memory_order_relaxed);
}

inline void PanelSpacePan::shutdown() noexcept {
    for (int i = 0; i < kMaxSlots; ++i) {
        Slot& s = s_slots_[i];
        if (s.hwnd && s.st.dragging && GetCapture() == s.hwnd) ReleaseCapture();
        s = Slot{};
    }
    s_drag_hwnd_.store(nullptr, std::memory_order_relaxed);
    s_override_cur_.store(nullptr, std::memory_order_relaxed);
    s_lmb_owned_.store(false, std::memory_order_relaxed);
    s_tainted_ = false;
    s_forwarding_ = false;
    s_forward_acted_ = false;
    if (s_cur_open_ || s_cur_closed_) {
        const HCURSOR now = GetCursor();
        if (now && (now == s_cur_open_ || now == s_cur_closed_)) {
            SetCursor(csp_arrow_cursor());
            notify_csp_cursor_changed();
        }
    }
    if (s_cur_owned_) {
        if (s_cur_open_)   DestroyCursor(s_cur_open_);
        if (s_cur_closed_) DestroyCursor(s_cur_closed_);
    }
    s_cur_open_   = nullptr;
    s_cur_closed_ = nullptr;
    s_cur_owned_  = false;
    s_cur_tried_  = false;
}

inline void PanelSpacePan::test_reset() noexcept {
    for (int i = 0; i < kMaxSlots; ++i) s_slots_[i] = Slot{};
    s_last_hit_      = 0;
    s_space_latched_ = false;
    s_feed_seen_     = false;
    s_tainted_       = false;
    s_sending_leave_ = false;
    s_forwarding_    = false;
    s_forward_acted_ = false;
    s_self_space_    = false;
    s_lmb_owned_.store(false, std::memory_order_relaxed);
    s_drag_hwnd_.store(nullptr, std::memory_order_relaxed);
    s_override_cur_.store(nullptr, std::memory_order_relaxed);
    s_test_ = TestInput{};
}

inline int PanelSpacePan::test_slot_count() noexcept {
    int n = 0;
    for (int i = 0; i < kMaxSlots; ++i) n += s_slots_[i].hwnd ? 1 : 0;
    return n;
}

inline bool PanelSpacePan::test_is_dragging(HWND hwnd) noexcept {
    const Slot* s = find(hwnd);
    return s && s->st.dragging;
}

inline bool PanelSpacePan::test_is_armed(HWND hwnd) noexcept {
    const Slot* s = find(hwnd);
    return s && s->st.hover_armed;
}

inline const PanelSpacePanState* PanelSpacePan::test_state(HWND hwnd) noexcept {
    const Slot* s = find(hwnd);
    return s ? &s->st : nullptr;
}

} // namespace csp_turbo
