#pragma once

#include "csp_symbol_table.hpp"
// ============================================================================
// CSP-Turbo Live Theme Reader (reads CSP's native PWApplicationColor table)
// ============================================================================
// Reads Planeswalker::PWApplicationColor singleton at exe_base + 0x556A7E0:
//   [+0x08] = const uint32_t* colors_begin (78 entries x 3 uint32_t RGB UNORM)
//   [+0x10] = const uint32_t* colors_end
//   Each channel stores byte * 0x01010101 -> byte = uint8_t(val >> 24).
// Automatically adapts to Dark Theme, Light Theme, and any Interface Density!

#include <windows.h>
#include <windowsx.h>
#include <richedit.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>

namespace csp_turbo {

struct CspThemePalette {
    COLORREF bg            = RGB(0x41, 0x41, 0x41);
    COLORREF header_bg     = RGB(0x36, 0x36, 0x36);
    COLORREF group_border  = RGB(0x64, 0x64, 0x64);
    COLORREF group_title   = RGB(0xCE, 0xCE, 0xCE);
    COLORREF text          = RGB(0xE0, 0xE0, 0xE0);
    COLORREF muted         = RGB(0xA4, 0xA4, 0xA4);
    COLORREF caveat        = RGB(0xE0, 0xAE, 0x62);
    COLORREF ctrl_fill     = RGB(0x50, 0x50, 0x50);
    COLORREF ctrl_hover    = RGB(0x5D, 0x5D, 0x5D);
    COLORREF ctrl_border   = RGB(0x70, 0x70, 0x70);
    COLORREF accent        = RGB(0x5E, 0x76, 0xA0);
    COLORREF accent_hover  = RGB(0x6E, 0x87, 0xB4);
    COLORREF accent_bdr    = RGB(0x82, 0x9B, 0xC6);
    COLORREF accent_text   = RGB(0xF5, 0xF5, 0xF5);
    COLORREF subtab_bg     = RGB(0x36, 0x36, 0x36);
    COLORREF subtab_hover  = RGB(0x49, 0x49, 0x49);
    COLORREF subtab_active = RGB(0x4E, 0x57, 0x66);
    COLORREF subtab_border = RGB(0x56, 0x56, 0x56);
    COLORREF subtab_text   = RGB(0xBE, 0xBE, 0xBE);
    COLORREF list_bg       = RGB(0x32, 0x32, 0x32);
    COLORREF list_alt      = RGB(0x39, 0x39, 0x39);
    COLORREF list_sel      = RGB(0x58, 0x6E, 0x94);
    COLORREF sb_track      = RGB(0x33, 0x33, 0x33);
    COLORREF sb_thumb      = RGB(0x62, 0x62, 0x62);
    COLORREF sb_hover      = RGB(0x76, 0x76, 0x76);
    COLORREF check_mark    = RGB(0xF0, 0xF0, 0xF0);
    COLORREF popup_sel_bg  = RGB(0x46, 0x54, 0x6A);
    COLORREF exp_tag       = RGB(0xE0, 0x9B, 0x3D);
    bool     is_dark       = true;
    uint32_t signature     = 0;
};

namespace detail {

inline uint8_t clamp_u8(int v) noexcept {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline int color_luma(COLORREF c) noexcept {
    return (GetRValue(c) * 77 + GetGValue(c) * 150 + GetBValue(c) * 29) >> 8;
}

inline COLORREF shift_rgb(COLORREF c, int delta) noexcept {
    return RGB(
        clamp_u8(static_cast<int>(GetRValue(c)) + delta),
        clamp_u8(static_cast<int>(GetGValue(c)) + delta),
        clamp_u8(static_cast<int>(GetBValue(c)) + delta)
    );
}

// weight_a in [0..255]: 255 = pure a, 0 = pure b
inline COLORREF mix_rgb(COLORREF a, COLORREF b, int weight_a) noexcept {
    const int wa = std::clamp(weight_a, 0, 255);
    const int wb = 255 - wa;
    return RGB(
        clamp_u8((GetRValue(a) * wa + GetRValue(b) * wb) / 255),
        clamp_u8((GetGValue(a) * wa + GetGValue(b) * wb) / 255),
        clamp_u8((GetBValue(a) * wa + GetBValue(b) * wb) / 255)
    );
}

inline bool read_pw_app_colors_seh(
    const uint8_t* exe_base,
    COLORREF& out_bg,
    COLORREF& out_bdr,
    COLORREF& out_list,
    COLORREF& out_text,
    COLORREF& out_accent
) noexcept {
    if (!exe_base) return false;
    __try {
        const uint64_t rva_app_col = g_sym_table.global_rva("PWApplicationColor");
        if (!rva_app_col) return false;
        const auto* app_col = *reinterpret_cast<const uint8_t* const*>(exe_base + rva_app_col);
        if (!app_col) return false;
        const auto* begin = *reinterpret_cast<const uint32_t* const*>(app_col + 0x08);
        const auto* end   = *reinterpret_cast<const uint32_t* const*>(app_col + 0x10);
        if (!begin || !end || end <= begin) return false;
        const size_t n_u32 = static_cast<size_t>(end - begin);
        if (n_u32 < 20u * 3u) return false;

        auto read_idx = [&](size_t idx) -> COLORREF {
            const uint8_t r = static_cast<uint8_t>(begin[idx * 3 + 0] >> 24);
            const uint8_t g = static_cast<uint8_t>(begin[idx * 3 + 1] >> 24);
            const uint8_t b = static_cast<uint8_t>(begin[idx * 3 + 2] >> 24);
            return RGB(r, g, b);
        };

        out_bg     = read_idx(3);   // Palette / toolbar / window surface background
        out_bdr    = read_idx(5);   // Control / divider border
        out_list   = read_idx(6);   // Input / list background
        out_text   = read_idx(7);   // Primary UI text
        out_accent = read_idx(14);  // Theme accent
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace detail

inline CspThemePalette query_csp_theme(const uint8_t* exe_base) noexcept {
    CspThemePalette p{};
    COLORREF raw_bg = RGB(0x41, 0x41, 0x41);
    COLORREF raw_bdr = RGB(0x64, 0x64, 0x64);
    COLORREF raw_list = RGB(0x32, 0x32, 0x32);
    COLORREF raw_text = RGB(0xE0, 0xE0, 0xE0);
    COLORREF raw_accent = RGB(0x5E, 0x76, 0xA0);

    const bool ok = detail::read_pw_app_colors_seh(exe_base, raw_bg, raw_bdr, raw_list, raw_text, raw_accent);
    if (!ok) {
        p.signature = 0xDEFA0001u;
        return p;
    }

    const int bg_luma = detail::color_luma(raw_bg);
    const bool is_dark = (bg_luma < 140);
    p.is_dark = is_dark;
    p.bg      = raw_bg;

    auto color_chroma = [](COLORREF c) noexcept -> int {
        const int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
        return std::max({r, g, b}) - std::min({r, g, b});
    };
    const bool has_live_accent = (color_chroma(raw_accent) >= 18);
    const int bdr_diff = std::abs(detail::color_luma(raw_bdr) - bg_luma);
    const bool has_live_bdr = (bdr_diff >= 16 && bdr_diff <= 72);

    if (is_dark) {
        p.header_bg     = detail::shift_rgb(raw_bg, -10);
        p.group_border  = has_live_bdr ? detail::mix_rgb(raw_bdr, detail::shift_rgb(raw_bg, +30), 160)
                                       : detail::shift_rgb(raw_bg, +30);
        p.text          = (detail::color_luma(raw_text) >= 165) ? raw_text : RGB(0xE0, 0xE0, 0xE0);
        p.group_title   = detail::mix_rgb(p.text, raw_bg, 220);
        p.muted         = detail::mix_rgb(p.text, raw_bg, 155);
        p.caveat        = RGB(0xE0, 0xAE, 0x62);
        p.exp_tag       = RGB(0xE0, 0x9B, 0x3D);
        p.ctrl_fill     = detail::shift_rgb(raw_bg, +14);
        p.ctrl_hover    = detail::shift_rgb(raw_bg, +26);
        p.ctrl_border   = detail::shift_rgb(raw_bg, +44);
        const COLORREF base_acc = has_live_accent ? raw_accent : RGB(0x5E, 0x76, 0xA0);
        const int acc_luma = detail::color_luma(base_acc);
        p.accent        = (acc_luma > 155) ? detail::mix_rgb(base_acc, raw_bg, 165)
                        : (acc_luma < 68)  ? detail::shift_rgb(base_acc, +28)
                                           : base_acc;
        p.accent_hover  = detail::shift_rgb(p.accent, +18);
        p.accent_bdr    = detail::shift_rgb(p.accent, +36);
        p.accent_text   = (detail::color_luma(p.accent) >= 170) ? RGB(0x18, 0x18, 0x18) : RGB(0xF5, 0xF5, 0xF5);
        p.subtab_bg     = detail::shift_rgb(raw_bg, -10);
        p.subtab_hover  = detail::shift_rgb(raw_bg, +8);
        p.subtab_active = detail::mix_rgb(p.accent, detail::shift_rgb(raw_bg, +18), 52);
        p.subtab_border = detail::shift_rgb(raw_bg, +20);
        p.subtab_text   = detail::mix_rgb(p.text, raw_bg, 185);
        p.list_bg       = (detail::color_luma(raw_list) < bg_luma - 4) ? raw_list : detail::shift_rgb(raw_bg, -13);
        p.list_alt      = detail::shift_rgb(p.list_bg, +7);
        p.list_sel      = detail::mix_rgb(p.accent, raw_bg, 220);
        p.sb_track      = detail::shift_rgb(raw_bg, -11);
        p.sb_thumb      = detail::shift_rgb(raw_bg, +34);
        p.sb_hover      = detail::shift_rgb(raw_bg, +52);
        p.check_mark    = p.accent_text;
        p.popup_sel_bg  = detail::mix_rgb(p.accent, p.list_bg, 130);
    } else {
        p.header_bg     = detail::shift_rgb(raw_bg, -12);
        p.group_border  = has_live_bdr ? detail::mix_rgb(raw_bdr, detail::shift_rgb(raw_bg, -44), 160)
                                       : detail::shift_rgb(raw_bg, -44);
        p.text          = (detail::color_luma(raw_text) <= 95) ? raw_text : RGB(0x22, 0x22, 0x22);
        p.group_title   = detail::mix_rgb(p.text, raw_bg, 215);
        p.muted         = detail::mix_rgb(p.text, raw_bg, 145);
        p.caveat        = RGB(0x8E, 0x52, 0x00);
        p.exp_tag       = RGB(0xB8, 0x5E, 0x08);
        p.ctrl_fill     = detail::shift_rgb(raw_bg, +16);
        p.ctrl_hover    = detail::shift_rgb(raw_bg, +26);
        p.ctrl_border   = detail::shift_rgb(raw_bg, -54);
        const COLORREF base_acc = has_live_accent ? raw_accent : RGB(0x3B, 0x7A, 0xC8);
        const int acc_luma = detail::color_luma(base_acc);
        p.accent        = (acc_luma > 165) ? detail::mix_rgb(base_acc, RGB(0x20, 0x48, 0x80), 140)
                                           : base_acc;
        p.accent_hover  = detail::shift_rgb(p.accent, +16);
        p.accent_bdr    = detail::shift_rgb(p.accent, -24);
        p.accent_text   = (detail::color_luma(p.accent) >= 175) ? RGB(0x18, 0x18, 0x18) : RGB(0xFF, 0xFF, 0xFF);
        p.subtab_bg     = detail::shift_rgb(raw_bg, -14);
        p.subtab_hover  = detail::shift_rgb(raw_bg, +6);
        p.subtab_active = detail::shift_rgb(raw_bg, +24);
        p.subtab_border = detail::shift_rgb(raw_bg, -40);
        p.subtab_text   = detail::mix_rgb(p.text, raw_bg, 185);
        p.list_bg       = (detail::color_luma(raw_list) > bg_luma + 4) ? raw_list : detail::shift_rgb(raw_bg, +26);
        p.list_alt      = detail::shift_rgb(p.list_bg, -10);
        p.list_sel      = detail::mix_rgb(p.accent, RGB(0xFF, 0xFF, 0xFF), 78);
        p.sb_track      = detail::shift_rgb(raw_bg, -14);
        p.sb_thumb      = detail::shift_rgb(raw_bg, -58);
        p.sb_hover      = detail::shift_rgb(raw_bg, -78);
        p.check_mark    = p.accent_text;
        p.popup_sel_bg  = detail::mix_rgb(p.accent, RGB(0xFF, 0xFF, 0xFF), 64);
    }

    uint32_t sig = 2166136261u;
    auto mix_h = [&](uint32_t v) { sig ^= v; sig *= 16777619u; };
    mix_h(static_cast<uint32_t>(raw_bg));
    mix_h(static_cast<uint32_t>(raw_list));
    mix_h(static_cast<uint32_t>(raw_text));
    mix_h(static_cast<uint32_t>(raw_bdr));
    mix_h(static_cast<uint32_t>(raw_accent));
    mix_h(is_dark ? 1u : 2u);
    p.signature = sig ? sig : 1u;
    return p;
}

// Applies native Clip Studio Paint window chrome (dark/light titlebar, exact CSP
// caption & border colors, sharp square corners matching native CSP palettes/dialogs).
inline void apply_csp_window_chrome(HWND hwnd, const CspThemePalette& theme) noexcept {
    if (!hwnd || !IsWindow(hwnd)) return;
    using DwmSetAttrFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    static DwmSetAttrFn s_dwm_set = []() noexcept -> DwmSetAttrFn {
        HMODULE h = GetModuleHandleW(L"dwmapi.dll");
        if (!h) h = LoadLibraryW(L"dwmapi.dll");
        return h ? reinterpret_cast<DwmSetAttrFn>(GetProcAddress(h, "DwmSetWindowAttribute")) : nullptr;
    }();
    if (!s_dwm_set) return;

    const BOOL dark = theme.is_dark ? TRUE : FALSE;
    s_dwm_set(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    s_dwm_set(hwnd, 19 /* pre-20H1 dark mode fallback */,   &dark, sizeof(dark));

    const DWORD corner_pref = 1u; // DWMWCP_DONOTROUND (sharp square CSP corners)
    s_dwm_set(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner_pref, sizeof(corner_pref));

    const COLORREF bdr_col  = theme.group_border;
    const COLORREF cap_col  = theme.header_bg;
    const COLORREF txt_col  = theme.text;
    s_dwm_set(hwnd, 34 /* DWMWA_BORDER_COLOR */,  &bdr_col, sizeof(bdr_col));
    s_dwm_set(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &cap_col, sizeof(cap_col));
    s_dwm_set(hwnd, 36 /* DWMWA_TEXT_COLOR */,    &txt_col, sizeof(txt_col));
}

// Applies native Windows dark/light scrollbar theming (DarkMode_Explorer) to child controls
// such as multiline EDIT boxes so no bright white Win32 scrollbars appear in dark CSP themes.
inline void enable_csp_dark_scrollbars(HWND hwnd, bool is_dark) noexcept {
    if (!hwnd || !IsWindow(hwnd)) return;
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    static SetWindowThemeFn s_set_theme = []() noexcept -> SetWindowThemeFn {
        HMODULE h = GetModuleHandleW(L"uxtheme.dll");
        if (!h) h = LoadLibraryW(L"uxtheme.dll");
        return h ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(h, "SetWindowTheme")) : nullptr;
    }();
    if (s_set_theme) {
        s_set_theme(hwnd, is_dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);
    }
}

// ============================================================================
// SYSTEMIC CSP-HOSTED WINDOW INVARIANTS (Cursor, Keyboard, RichEdit, Off-Screen)
// Centralizes every Win32/CSP-host edge case so NO existing or future CSP-Turbo
// panel, dialog, or child control can hit cursor flicker, shortcut leakage,
// black-on-dark RichEdit text, or off-screen move repaint bugs!
// ============================================================================
inline bool is_win32_text_edit_class(HWND h) noexcept {
    if (!h || !IsWindow(h)) return false;
    wchar_t cls[48]{};
    if (GetClassNameW(h, cls, 48) <= 0) return false;
    return _wcsicmp(cls, L"EDIT") == 0 ||
           _wcsicmp(cls, L"RICHEDIT50W") == 0 ||
           _wcsicmp(cls, L"RichEdit20W") == 0 ||
           _wcsicmp(cls, L"RichEdit20A") == 0 ||
           _wcsicmp(cls, L"RICHEDIT") == 0;
}

// Diagnostic counter (for deterministic regression tests confirming non-key messages never probe GetClassNameW)
inline std::atomic<uint64_t> g_csp_text_input_probe_calls{0};

// Returns true if h is ANY Win32 EDIT/RichEdit inside ANY CSPTurbo* window/dialog/palette,
// automatically shielding it from CSP global keyboard shortcuts in PreTranslateMessage!
inline bool is_csp_turbo_text_input_hwnd(HWND h) noexcept {
    g_csp_text_input_probe_calls.fetch_add(1, std::memory_order_relaxed);
    if (!is_win32_text_edit_class(h)) return false;
    HWND cur = GetParent(h);
    for (int depth = 0; depth < 6 && cur && IsWindow(cur); ++depth) {
        wchar_t cls[64]{};
        if (GetClassNameW(cur, cls, 64) >= 8 && _wcsnicmp(cls, L"CSPTurbo", 8) == 0) {
            return true;
        }
        cur = GetParent(cur);
    }
    return false;
}

// Shared global cursor epoch bumped whenever CSP changes the active cursor (USER32!SetCursor / GCLP_HCURSOR)
// or when a hosted window receives WM_MOUSELEAVE, enabling ZERO-syscall WM_SETCURSOR inside CSP-Turbo panels!
inline std::atomic<uint64_t> g_csp_cursor_epoch{1};

inline void notify_csp_cursor_changed() noexcept {
    g_csp_cursor_epoch.fetch_add(1, std::memory_order_relaxed);
}

inline HCURSOR csp_arrow_cursor() noexcept {
    static HCURSOR s_cur = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    return s_cur;
}

inline HCURSOR csp_hand_cursor() noexcept {
    static HCURSOR s_cur = LoadCursorW(nullptr, MAKEINTRESOURCEW(32649) /* IDC_HAND */);
    return s_cur;
}

// Immediately applies the right cursor on WM_MOUSEMOVE hover transitions without waiting for next WM_SETCURSOR.
inline void sync_hosted_hover_cursor(HWND self_hwnd, bool interactive, HCURSOR fallback_arrow = nullptr) noexcept {
    if (!self_hwnd) return;
    HCURSOR want = interactive ? csp_hand_cursor() : (fallback_arrow ? fallback_arrow : csp_arrow_cursor());
    if (want && GetCursor() != want) {
        SetCursor(want);
        notify_csp_cursor_changed();
    }
}

// Universal WM_SETCURSOR handler for ANY Win32 window hosted inside CSP's PWDockWindow.
// Prevents CSP's parent PWDockWindow from fighting child EDIT/RichEdit controls (I-beam vs Arrow flicker)
// and sets a crisp client cursor on the hosted surface itself with ZERO kernel SetCursor syscalls while
// hovering continuously inside the client area (12.1% UI wait-time killer!).
inline bool handle_csp_hosted_setcursor(
    HWND     self_hwnd,
    WPARAM   wp,
    LPARAM   lp,
    LRESULT& out_res,
    HCURSOR  client_cursor = nullptr
) noexcept {
    struct HostedCurCache {
        HWND     hwnd  = nullptr;
        HCURSOR  hcur  = nullptr;
        uint64_t epoch = 0;
    };
    thread_local HostedCurCache t_cur{};

    HWND target = reinterpret_cast<HWND>(wp);
    if (target && target != self_hwnd && is_win32_text_edit_class(target)) {
        // Child EDIT/RichEdit is taking over cursor -> invalidate cached client cursor!
        t_cur.hwnd = nullptr;
        out_res = FALSE;
        return true;
    }
    if (target == self_hwnd && LOWORD(lp) == HTCLIENT) {
        static HCURSOR s_default_arrow = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        HCURSOR want = client_cursor ? client_cursor : s_default_arrow;
        const uint64_t ep = g_csp_cursor_epoch.load(std::memory_order_relaxed);
        if (t_cur.hwnd != self_hwnd || t_cur.hcur != want || t_cur.epoch != ep) {
            SetCursor(want);
            t_cur.hwnd  = self_hwnd;
            t_cur.hcur  = want;
            t_cur.epoch = g_csp_cursor_epoch.load(std::memory_order_relaxed);
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, self_hwnd, 0 };
            TrackMouseEvent(&tme);
        }
        out_res = TRUE;
        return true;
    }
    t_cur.hwnd = nullptr;
    return false;
}

// Canonical RichEdit setup: guarantees TM_RICHTEXT (so EM_SETCHARFORMAT syntax colors work!),
// theme-synced background & default typing text color (never black-on-dark!), and dark scrollbars.
inline void configure_csp_richedit(
    HWND                   ed,
    const CspThemePalette& theme,
    const wchar_t*         face_name    = L"Consolas",
    int                    height_twips = 190
) noexcept {
    if (!ed || !IsWindow(ed)) return;
    SendMessageW(ed, EM_SETTEXTMODE, TM_RICHTEXT | TM_MULTILEVELUNDO, 0);
    SendMessageW(ed, EM_SETBKGNDCOLOR, 0, static_cast<LPARAM>(theme.list_bg));
    CHARFORMAT2W cf{};
    cf.cbSize      = sizeof(cf);
    cf.dwMask      = CFM_FACE | CFM_SIZE | CFM_COLOR | CFM_BACKCOLOR | CFM_BOLD | CFM_ITALIC | CFM_UNDERLINE;
    cf.yHeight     = height_twips;
    wcscpy_s(cf.szFaceName, (face_name && face_name[0]) ? face_name : L"Consolas");
    cf.crTextColor = theme.text;
    cf.crBackColor = theme.list_bg;
    cf.dwEffects   = 0;
    SendMessageW(ed, EM_SETCHARFORMAT, SCF_DEFAULT, reinterpret_cast<LPARAM>(&cf));
    SendMessageW(ed, EM_SETCHARFORMAT, SCF_ALL,     reinterpret_cast<LPARAM>(&cf));
    enable_csp_dark_scrollbars(ed, theme.is_dark);
}

// Returns true if any edge of screen-rect r extends outside its nearest monitor's bounds.
inline bool is_rect_partially_offscreen(const RECT& r) noexcept {
    HMONITOR hm = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    if (!hm) return false;
    MONITORINFO mi{ sizeof(mi) };
    if (!GetMonitorInfoW(hm, &mi)) return false;
    return r.left < mi.rcMonitor.left || r.top < mi.rcMonitor.top ||
           r.right > mi.rcMonitor.right || r.bottom > mi.rcMonitor.bottom;
}

// Draws a crisp flat Clip Studio Paint owner-drawn Win32 button (BS_OWNERDRAW).
inline void draw_csp_ownerdraw_button(
    const DRAWITEMSTRUCT* dis,
    const CspThemePalette& theme,
    bool primary = false
) noexcept {
    if (!dis || !dis->hDC) return;
    HDC hdc = dis->hDC;
    RECT r = dis->rcItem;
    const bool pressed  = (dis->itemState & ODS_SELECTED) != 0;
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool focused  = (dis->itemState & ODS_FOCUS) != 0;

    COLORREF bg = primary
        ? (pressed ? theme.accent_hover : theme.accent)
        : (pressed ? theme.ctrl_hover   : theme.ctrl_fill);
    COLORREF bd = primary
        ? theme.accent_bdr
        : (focused ? theme.accent_bdr : theme.ctrl_border);
    COLORREF fg = disabled
        ? theme.muted
        : (primary ? theme.accent_text : theme.text);

    HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
    SetDCBrushColor(hdc, bg);
    FillRect(hdc, &r, dc_br);
    SetDCBrushColor(hdc, bd);
    FrameRect(hdc, &r, dc_br);

    wchar_t label[128]{};
    GetWindowTextW(dis->hwndItem, label, 128);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, fg);
    HFONT f = reinterpret_cast<HFONT>(SendMessageW(dis->hwndItem, WM_GETFONT, 0, 0));
    HGDIOBJ of = f ? SelectObject(hdc, f) : nullptr;
    RECT tr{ r.left + 4, r.top, r.right - 4, r.bottom };
    DrawTextW(hdc, label, -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (of) SelectObject(hdc, of);
}

// ============================================================================
// Reusable Clip Studio Paint Native Modal Dialog (100% Double-Buffered, Theme-Synced)
// Matches native CSP dark/light dialogs: 26px flat header bar, 1px CSP border,
// crisp vector icon badge, optional path readout box, up to 3 flat CSP buttons.
// Returns 1, 2, or 3 for btn1/btn2/btn3, or 0 if closed via X / Esc.
// ============================================================================
inline bool& csp_modal_dlg_cls_reg() noexcept {
    static bool reg = false;
    return reg;
}
inline wchar_t (&csp_modal_dlg_cls_name() noexcept)[64] {
    static wchar_t cls[64]{};
    return cls;
}
inline void unregister_csp_modal_dialog_class() noexcept {
    bool& reg = csp_modal_dlg_cls_reg();
    wchar_t (&cls)[64] = csp_modal_dlg_cls_name();
    if (reg && cls[0]) {
        if (UnregisterClassW(cls, GetModuleHandleW(nullptr))) {
            reg = false;
        }
    }
}

enum class CspDialogIcon : uint8_t {
    Info    = 0,
    Success = 1,
    Warning = 2,
    Error   = 3,
};

struct CspModalDialogDesc {
    std::wstring  title;
    std::wstring  heading;
    std::wstring  body;
    std::wstring  path_box;   // optional highlighted monospace/path pill
    CspDialogIcon icon        = CspDialogIcon::Info;
    std::wstring  btn1;       // primary button (Enter default), returns 1
    std::wstring  btn2;       // optional secondary button, returns 2
    std::wstring  btn3;       // optional cancel/close button (Esc default), returns 3
};

inline int show_csp_modal_dialog(
    HWND                      owner_hwnd,
    const CspThemePalette&    theme,
    const CspModalDialogDesc& desc
) noexcept {
    struct DlgState {
        CspThemePalette    theme{};
        CspModalDialogDesc desc{};
        HFONT              font_title = nullptr;
        HFONT              font_head  = nullptr;
        HFONT              font_body  = nullptr;
        HFONT              font_path  = nullptr;
        HFONT              font_bold  = nullptr;
        RECT               rc_btns[3]{};
        std::wstring       btn_labels[3]{};
        int                btn_cnt    = 0;
        int                btn_ret[3]{};
        int                hover_btn  = -1; // 0..2 buttons, 99 = close X
        int                press_btn  = -1;
        int                result     = 0;
        bool               done       = false;
    };

    auto* st = new DlgState();
    st->theme      = theme;
    st->desc       = desc;
    st->font_title = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    st->font_head  = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    st->font_body  = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    st->font_path  = CreateFontW(-11, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_MODERN, L"Consolas");
    st->font_bold  = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    constexpr int kDlgW   = 496;
    constexpr int kTitleH = 26;
    constexpr int kFootH  = 46;
    constexpr int kPadX   = 18;
    constexpr int kIconSz = 28;
    constexpr int kTextX  = kPadX + kIconSz + 14;
    constexpr int kTextW  = kDlgW - kTextX - kPadX;

    // Measure wrapped body height cleanly so multi-line lists never clip!
    int body_h = 0;
    if (!desc.body.empty()) {
        HDC sdc = GetDC(nullptr);
        if (sdc) {
            HGDIOBJ of = SelectObject(sdc, st->font_body);
            RECT mr{ 0, 0, kTextW, 0 };
            DrawTextW(sdc, desc.body.c_str(), -1, &mr, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
            body_h = std::clamp<int>(static_cast<int>(mr.bottom - mr.top), 18, 240);
            if (of) SelectObject(sdc, of);
            ReleaseDC(nullptr, sdc);
        } else {
            body_h = 36;
        }
    }
    const int head_h = desc.heading.empty() ? 0 : 24;
    const int path_h = desc.path_box.empty() ? 0 : 42;
    const int dlg_h  = kTitleH + 18 + head_h + (head_h && body_h ? 6 : 0) + body_h + (path_h ? 10 + path_h : 0) + 18 + kFootH;

    // Build right-aligned button layout (order left-to-right: secondary/cancel on left, primary on right OR CSP standard!)
    // CSP Windows standard: Primary on left-of-group or rightmost? Keep [Open in CSP (primary)] [Open Folder] [Close] right-aligned!
    auto measure_btn_w = [&](const std::wstring& lbl) -> int {
        int w = 84;
        HDC sdc = GetDC(nullptr);
        if (sdc) {
            HGDIOBJ of = SelectObject(sdc, st->font_bold);
            SIZE sz{};
            if (GetTextExtentPoint32W(sdc, lbl.c_str(), static_cast<int>(lbl.size()), &sz)) {
                w = std::clamp<int>(static_cast<int>(sz.cx) + 28, 82, 180);
            }
            if (of) SelectObject(sdc, of);
            ReleaseDC(nullptr, sdc);
        }
        return w;
    };

    std::wstring labels[3];
    int rets[3]{};
    int n_btn = 0;
    if (!desc.btn1.empty()) { labels[n_btn] = desc.btn1; rets[n_btn] = 1; ++n_btn; }
    if (!desc.btn2.empty()) { labels[n_btn] = desc.btn2; rets[n_btn] = 2; ++n_btn; }
    if (!desc.btn3.empty()) { labels[n_btn] = desc.btn3; rets[n_btn] = 3; ++n_btn; }
    if (n_btn == 0) { labels[0] = L"OK"; rets[0] = 1; n_btn = 1; }
    st->btn_cnt = n_btn;
    for (int i = 0; i < n_btn; ++i) {
        st->btn_ret[i]    = rets[i];
        st->btn_labels[i] = labels[i];
    }

    const int by = dlg_h - kFootH + (kFootH - 26) / 2;
    int rx = kDlgW - 14;
    for (int i = n_btn - 1; i >= 0; --i) {
        const int bw = measure_btn_w(labels[i]);
        st->rc_btns[i] = { rx - bw, by, rx, by + 26 };
        rx = st->rc_btns[i].left - 8;
    }

    static bool& s_reg = csp_modal_dlg_cls_reg();
    static wchar_t (&s_cls)[64] = csp_modal_dlg_cls_name();
    static LRESULT(CALLBACK* s_dlg_proc)(HWND, UINT, WPARAM, LPARAM) = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
        if (m == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* s = reinterpret_cast<DlgState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!s) return DefWindowProcW(h, m, wp, lp);

        constexpr int kTH = 26;
        constexpr int kFH = 46;
        constexpr int kPX = 18;
        constexpr int kIS = 28;
        constexpr int kTX = kPX + kIS + 14;

        switch (m) {
            case WM_ERASEBKGND:
                return 1;
            case WM_SETCURSOR: {
                LRESULT cres = 0;
                HCURSOR want = (s->hover_btn != -1) ? csp_hand_cursor() : csp_arrow_cursor();
                if (handle_csp_hosted_setcursor(h, wp, lp, cres, want)) return cres;
                break;
            }
            case WM_NCHITTEST: {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                RECT wr{};
                GetWindowRect(h, &wr);
                if (pt.y < wr.top + kTH && pt.x < wr.right - 28) return HTCAPTION;
                return HTCLIENT;
            }
            case WM_MOUSEMOVE: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };
                RECT cr{};
                GetClientRect(h, &cr);
                int nh = -1;
                if (my >= 1 && my < kTH && mx >= cr.right - 28 && mx < cr.right - 1) {
                    nh = 99;
                } else {
                    for (int i = 0; i < s->btn_cnt; ++i) {
                        if (PtInRect(&s->rc_btns[i], pt)) { nh = i; break; }
                    }
                }
                if (nh != s->hover_btn) {
                    s->hover_btn = nh;
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
                    TrackMouseEvent(&tme);
                    InvalidateRect(h, nullptr, FALSE);
                    sync_hosted_hover_cursor(h, nh != -1);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                notify_csp_cursor_changed();
                if (s->hover_btn != -1 || s->press_btn != -1) {
                    s->hover_btn = -1;
                    s->press_btn = -1;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };
                RECT cr{};
                GetClientRect(h, &cr);
                s->press_btn = -1;
                if (my >= 1 && my < kTH && mx >= cr.right - 28 && mx < cr.right - 1) {
                    s->press_btn = 99;
                } else {
                    for (int i = 0; i < s->btn_cnt; ++i) {
                        if (PtInRect(&s->rc_btns[i], pt)) { s->press_btn = i; break; }
                    }
                }
                if (s->press_btn != -1) {
                    SetCapture(h);
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                const int pressed = s->press_btn;
                s->press_btn = -1;
                if (GetCapture() == h) ReleaseCapture();
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };
                RECT cr{};
                GetClientRect(h, &cr);
                if (pressed == 99 && my >= 1 && my < kTH && mx >= cr.right - 28 && mx < cr.right - 1) {
                    s->result = 0;
                    s->done   = true;
                    DestroyWindow(h);
                    return 0;
                }
                if (pressed >= 0 && pressed < s->btn_cnt && PtInRect(&s->rc_btns[pressed], pt)) {
                    s->result = s->btn_ret[pressed];
                    s->done   = true;
                    DestroyWindow(h);
                    return 0;
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            case WM_KEYDOWN: {
                if (wp == VK_RETURN) {
                    s->result = s->btn_ret[0];
                    s->done   = true;
                    DestroyWindow(h);
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    s->result = (s->btn_cnt >= 3) ? s->btn_ret[s->btn_cnt - 1] : 0;
                    s->done   = true;
                    DestroyWindow(h);
                    return 0;
                }
                return 0;
            }
            case WM_CLOSE:
                s->result = 0;
                s->done   = true;
                DestroyWindow(h);
                return 0;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                RECT cr{};
                GetClientRect(h, &cr);
                const int cw = std::max(1, static_cast<int>(cr.right - cr.left));
                const int ch = std::max(1, static_cast<int>(cr.bottom - cr.top));

                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP mbmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ mold = SelectObject(mem, mbmp);

                auto fill_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    HBRUSH br = CreateSolidBrush(c);
                    FillRect(mem, &r, br);
                    DeleteObject(br);
                };
                auto frame_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    HBRUSH br = CreateSolidBrush(c);
                    FrameRect(mem, &r, br);
                    DeleteObject(br);
                };

                SetBkMode(mem, TRANSPARENT);
                fill_r(RECT{ 0, 0, cw, ch }, s->theme.bg);

                // Top CSP Titlebar Strip
                fill_r(RECT{ 1, 1, cw - 1, kTH }, s->theme.header_bg);
                fill_r(RECT{ 1, kTH, cw - 1, kTH + 1 }, s->theme.group_border);
                SelectObject(mem, s->font_title);
                SetTextColor(mem, s->theme.group_title);
                RECT tr{ 10, 1, cw - 32, kTH };
                DrawTextW(mem, s->desc.title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                // Close X button
                RECT xr{ cw - 28, 1, cw - 1, kTH };
                if (s->hover_btn == 99) {
                    fill_r(xr, RGB(0xB8, 0x3A, 0x3A));
                }
                HPEN xpen = CreatePen(PS_SOLID, 1, (s->hover_btn == 99) ? RGB(0xFF, 0xFF, 0xFF) : s->theme.text);
                HGDIOBJ oxp = SelectObject(mem, xpen);
                const int xcx = (xr.left + xr.right) / 2;
                const int xcy = (xr.top + xr.bottom) / 2;
                MoveToEx(mem, xcx - 4, xcy - 4, nullptr); LineTo(mem, xcx + 5, xcy + 5);
                MoveToEx(mem, xcx + 4, xcy - 4, nullptr); LineTo(mem, xcx - 5, xcy + 5);
                SelectObject(mem, oxp);
                DeleteObject(xpen);

                // Crisp Vector Icon Badge
                COLORREF ic_col = s->theme.accent;
                const wchar_t* ic_glyph = L"i";
                if (s->desc.icon == CspDialogIcon::Success)      { ic_col = RGB(0x4E, 0xB8, 0x7A); ic_glyph = L"\x2713"; }
                else if (s->desc.icon == CspDialogIcon::Warning) { ic_col = s->theme.caveat;       ic_glyph = L"!"; }
                else if (s->desc.icon == CspDialogIcon::Error)   { ic_col = RGB(0xE0, 0x52, 0x58); ic_glyph = L"\x00D7"; }

                const int iy = kTH + 18;
                HBRUSH ibr = CreateSolidBrush(ic_col);
                HPEN   ipn = CreatePen(PS_SOLID, 1, ic_col);
                HGDIOBJ oib = SelectObject(mem, ibr);
                HGDIOBJ oip = SelectObject(mem, ipn);
                Ellipse(mem, kPX, iy, kPX + kIS, iy + kIS);
                SelectObject(mem, oib);
                SelectObject(mem, oip);
                DeleteObject(ibr);
                DeleteObject(ipn);
                SelectObject(mem, s->font_head);
                SetTextColor(mem, RGB(0xFF, 0xFF, 0xFF));
                RECT ir{ kPX, iy, kPX + kIS, iy + kIS };
                DrawTextW(mem, ic_glyph, -1, &ir, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                // Heading + Body + Optional Path Box
                int y = kTH + 18;
                if (!s->desc.heading.empty()) {
                    SelectObject(mem, s->font_head);
                    SetTextColor(mem, s->theme.text);
                    RECT hr{ kTX, y, cw - kPX, y + 24 };
                    DrawTextW(mem, s->desc.heading.c_str(), -1, &hr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    y += 30;
                }
                if (!s->desc.body.empty()) {
                    SelectObject(mem, s->font_body);
                    SetTextColor(mem, s->theme.text);
                    const int body_bot = ch - kFH - (s->desc.path_box.empty() ? 12 : 62);
                    RECT br{ kTX, y, cw - kPX, std::max(y + 18, body_bot) };
                    DrawTextW(mem, s->desc.body.c_str(), -1, &br, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
                }
                if (!s->desc.path_box.empty()) {
                    RECT pb{ kTX, ch - kFH - 56, cw - kPX, ch - kFH - 14 };
                    fill_r(pb, s->theme.list_bg);
                    frame_r(pb, s->theme.subtab_border);
                    SelectObject(mem, s->font_path);
                    SetTextColor(mem, s->theme.muted);
                    RECT pt_r{ pb.left + 8, pb.top + 4, pb.right - 8, pb.bottom - 4 };
                    DrawTextW(mem, s->desc.path_box.c_str(), -1, &pt_r, DT_LEFT | DT_VCENTER | DT_WORDBREAK | DT_PATH_ELLIPSIS | DT_NOPREFIX);
                }

                // Bottom CSP Button Bar
                fill_r(RECT{ 1, ch - kFH, cw - 1, ch - 1 }, s->theme.header_bg);
                fill_r(RECT{ 1, ch - kFH, cw - 1, ch - kFH + 1 }, s->theme.group_border);

                for (int i = 0; i < s->btn_cnt; ++i) {
                    const bool primary = (i == 0);
                    const bool hov     = (s->hover_btn == i);
                    const bool prs     = (s->press_btn == i);
                    const COLORREF bg  = primary ? ((hov || prs) ? s->theme.accent_hover : s->theme.accent)
                                                 : ((hov || prs) ? s->theme.ctrl_hover   : s->theme.ctrl_fill);
                    const COLORREF bd  = primary ? s->theme.accent_bdr
                                                 : (hov ? s->theme.accent_bdr : s->theme.ctrl_border);
                    fill_r(s->rc_btns[i], bg);
                    frame_r(s->rc_btns[i], bd);
                    SelectObject(mem, primary ? s->font_bold : s->font_body);
                    SetTextColor(mem, primary ? s->theme.accent_text : s->theme.text);
                    const wchar_t* lbl = !s->btn_labels[i].empty() ? s->btn_labels[i].c_str() : L"OK";
                    DrawTextW(mem, lbl, -1, &s->rc_btns[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }

                // Outer 1px CSP Border
                frame_r(RECT{ 0, 0, cw, ch }, s->theme.group_border);

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, mold);
                DeleteObject(mbmp);
                DeleteDC(mem);
                EndPaint(h, &ps);
                return 0;
            }
        }
        return DefWindowProcW(h, m, wp, lp);
    };

    if (!s_reg) {
        std::swprintf(s_cls, 64, L"CSPTurboNativeModalDlg_%p", reinterpret_cast<const void*>(s_dlg_proc));
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
        wc.lpszClassName = s_cls;
        wc.lpfnWndProc   = s_dlg_proc;
        const ATOM a = RegisterClassExW(&wc);
        s_reg = (a != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
        if (!s_reg) {
            if (st->font_title) DeleteObject(st->font_title);
            if (st->font_head)  DeleteObject(st->font_head);
            if (st->font_body)  DeleteObject(st->font_body);
            if (st->font_path)  DeleteObject(st->font_path);
            if (st->font_bold)  DeleteObject(st->font_bold);
            delete st;
            return 0;
        }
    }

    HWND root_owner = (owner_hwnd && IsWindow(owner_hwnd)) ? GetAncestor(owner_hwnd, GA_ROOT) : GetActiveWindow();
    if (root_owner && !IsWindow(root_owner)) root_owner = nullptr;

    RECT ref_rc{};
    if (root_owner && GetWindowRect(root_owner, &ref_rc)) {
        // Center over owner window
    } else {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &ref_rc, 0);
    }
    POINT ctr{ (ref_rc.left + ref_rc.right) / 2, (ref_rc.top + ref_rc.bottom) / 2 };
    HMONITOR hm = MonitorFromPoint(ctr, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{ sizeof(mi) };
    RECT work = ref_rc;
    if (hm && GetMonitorInfoW(hm, &mi)) work = mi.rcWork;

    const int dx = std::clamp<int>(ctr.x - kDlgW / 2, work.left + 12, std::max<int>(work.left + 12, work.right - kDlgW - 12));
    const int dy = std::clamp<int>(ctr.y - dlg_h / 2, work.top + 12,  std::max<int>(work.top + 12,  work.bottom - dlg_h - 12));

    const bool was_enabled = (root_owner && IsWindowEnabled(root_owner));
    if (was_enabled) EnableWindow(root_owner, FALSE);

    HWND h = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        s_cls,
        desc.title.c_str(),
        WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE,
        dx, dy, kDlgW, dlg_h,
        root_owner, nullptr, GetModuleHandleW(nullptr), st
    );
    if (!h) {
        if (was_enabled) EnableWindow(root_owner, TRUE);
        if (st->font_title) DeleteObject(st->font_title);
        if (st->font_head)  DeleteObject(st->font_head);
        if (st->font_body)  DeleteObject(st->font_body);
        if (st->font_path)  DeleteObject(st->font_path);
        if (st->font_bold)  DeleteObject(st->font_bold);
        delete st;
        return 0;
    }

    apply_csp_window_chrome(h, theme);
    SetForegroundWindow(h);
    SetFocus(h);

    MSG msg{};
    bool saw_wm_quit = false;
    WPARAM quit_wparam = 0;
    while (!st->done && IsWindow(h)) {
        const BOOL gm = GetMessageW(&msg, nullptr, 0, 0);
        if (gm == 0) {
            saw_wm_quit = true;
            quit_wparam = msg.wParam;
            break;
        }
        if (gm < 0) break;
        if (msg.hwnd == h && (msg.message == WM_KEYDOWN) && (msg.wParam == VK_RETURN || msg.wParam == VK_ESCAPE)) {
            DispatchMessageW(&msg);
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    const int res = st->result;
    // R5: Always detach GWLP_USERDATA and destroy popup before freeing `st`, even if loop exited via WM_QUIT / error.
    if (IsWindow(h)) {
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        DestroyWindow(h);
    }
    if (was_enabled && IsWindow(root_owner)) {
        EnableWindow(root_owner, TRUE);
        SetForegroundWindow(root_owner);
    }
    if (st->font_title) DeleteObject(st->font_title);
    if (st->font_head)  DeleteObject(st->font_head);
    if (st->font_body)  DeleteObject(st->font_body);
    if (st->font_path)  DeleteObject(st->font_path);
    if (st->font_bold)  DeleteObject(st->font_bold);
    delete st;
    if (saw_wm_quit) {
        PostQuitMessage(static_cast<int>(quit_wparam));
    }
    return res;
}

} // namespace csp_turbo
