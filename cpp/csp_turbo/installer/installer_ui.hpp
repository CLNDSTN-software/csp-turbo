#pragma once
// CSP-Turbo 1-Click Installer — Native HiDPI GDI+ GUI & Headless Offscreen Preview Renderer
// Zero raw Win32 MessageBox/DialogBox calls; dark graphite palette matching Clip Studio Paint.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shobjidl.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "installer_core.hpp"

namespace csp_installer {

enum class UiPhase {
    Ready,
    Busy,
    DoneInstall,
    DoneUninstall,
    Error
};

enum class ControlId {
    None = 0,
    BrowseBtn,
    OptionCheck,
    SecondaryBtn,
    PrimaryBtn
};

struct UiState {
    CspInstallInfo info;
    UiPhase        phase = UiPhase::Ready;
    bool           uninstall_mode_hint = false; // launched from Windows Installed Apps "Uninstall"
    bool           clear_disabled = true;
    bool           remove_user_data = false;

    int            progress_pct = 0;
    std::wstring   progress_text;
    std::wstring   error_title;
    std::wstring   error_detail;
    std::wstring   done_headline;
    std::wstring   done_subline;

    ControlId      hovered = ControlId::None;
    ControlId      pressed = ControlId::None;
    ControlId      focused = ControlId::None;
    bool           keyboard_nav = false;
};

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    bool contains(float px, float py) const {
        return w > 0 && h > 0 && px >= x && px < (x + w) && py >= y && py < (y + h);
    }
};

struct LayoutMetrics {
    static constexpr float kLogicalW = 540.0f;
    static constexpr float kLogicalH = 432.0f;

    RectF browse_btn;
    RectF option_check;
    RectF secondary_btn;
    RectF primary_btn;

    bool  show_option_check = false;
    bool  option_is_disabled_clear = false;
    bool  show_secondary_btn = false;
    bool  secondary_is_destructive = false;
    bool  primary_enabled = false;
    bool  primary_is_destructive = false;
    bool  primary_shows_shield = false;

    std::wstring secondary_label;
    std::wstring primary_label;
};

// ---------------------------------------------------------------------------
// Palette (quiet studio graphite matching Clip Studio Paint dark theme)
// ---------------------------------------------------------------------------
namespace theme {
    inline Gdiplus::Color c(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
        return Gdiplus::Color(a, r, g, b);
    }
    inline Gdiplus::Color bg_window()       { return c(0x23, 0x23, 0x26); }
    inline Gdiplus::Color bg_footer()       { return c(0x1D, 0x1D, 0x20); }
    inline Gdiplus::Color bg_card()         { return c(0x2B, 0x2B, 0x30); }
    inline Gdiplus::Color bg_field()        { return c(0x21, 0x21, 0x25); }
    inline Gdiplus::Color bg_info()         { return c(0x27, 0x27, 0x2C); }
    inline Gdiplus::Color border_subtle()   { return c(0x39, 0x39, 0x42); }
    inline Gdiplus::Color border_card()     { return c(0x3E, 0x3E, 0x47); }
    inline Gdiplus::Color border_footer()   { return c(0x32, 0x32, 0x3A); }

    inline Gdiplus::Color text_primary()    { return c(0xEF, 0xEF, 0xF3); }
    inline Gdiplus::Color text_secondary()  { return c(0xA6, 0xA6, 0xB0); }
    inline Gdiplus::Color text_muted()      { return c(0x8A, 0x8A, 0x95); }

    inline Gdiplus::Color accent()          { return c(0x5E, 0x86, 0xC0); }
    inline Gdiplus::Color accent_text()     { return c(0x88, 0xB2, 0xEA); }
    inline Gdiplus::Color accent_hover()    { return c(0xAC, 0xCE, 0xFA); }

    inline Gdiplus::Color dot_green()       { return c(0x4E, 0xAE, 0x73); }
    inline Gdiplus::Color dot_amber()       { return c(0xD9, 0xA1, 0x4D); }
    inline Gdiplus::Color dot_red()         { return c(0xD9, 0x5E, 0x5E); }
    inline Gdiplus::Color dot_muted()       { return c(0x6C, 0x6C, 0x76); }

    inline Gdiplus::Color green_bg()        { return c(0x20, 0x30, 0x26); }
    inline Gdiplus::Color green_border()    { return c(0x34, 0x5A, 0x43); }
    inline Gdiplus::Color green_text()      { return c(0x8B, 0xD4, 0xA4); }

    inline Gdiplus::Color amber_bg()        { return c(0x32, 0x2A, 0x1F); }
    inline Gdiplus::Color amber_border()    { return c(0x61, 0x4D, 0x2C); }
    inline Gdiplus::Color amber_text()      { return c(0xE8, 0xBE, 0x72); }

    inline Gdiplus::Color red_bg()          { return c(0x34, 0x22, 0x25); }
    inline Gdiplus::Color red_border()      { return c(0x6B, 0x38, 0x3E); }
    inline Gdiplus::Color red_text()        { return c(0xEB, 0x98, 0x9B); }

    inline Gdiplus::Color blue_pill_bg()    { return c(0x22, 0x2D, 0x3D); }
    inline Gdiplus::Color blue_pill_bdr()   { return c(0x3B, 0x54, 0x76); }

    inline Gdiplus::Color cta_bg()          { return c(0xEF, 0xEF, 0xF3); }
    inline Gdiplus::Color cta_hover()       { return c(0xFF, 0xFF, 0xFF); }
    inline Gdiplus::Color cta_press()       { return c(0xD6, 0xD6, 0xDE); }
    inline Gdiplus::Color cta_text()        { return c(0x18, 0x18, 0x1C); }
    inline Gdiplus::Color cta_disabled_bg() { return c(0x33, 0x33, 0x3B); }
    inline Gdiplus::Color cta_disabled_fg() { return c(0x74, 0x74, 0x80); }

    inline Gdiplus::Color btn_sec_bg()      { return c(0x2A, 0x2A, 0x30); }
    inline Gdiplus::Color btn_sec_hover()   { return c(0x33, 0x33, 0x3B); }
    inline Gdiplus::Color btn_sec_border()  { return c(0x45, 0x45, 0x50); }
    inline Gdiplus::Color btn_danger_bg()   { return c(0xB8, 0x45, 0x4B); }
    inline Gdiplus::Color btn_danger_hov()  { return c(0xCC, 0x52, 0x58); }
}

// ---------------------------------------------------------------------------
// Layout Solver (shared by live hit-testing and painting)
// ---------------------------------------------------------------------------

inline LayoutMetrics compute_layout(const UiState& st) {
    LayoutMetrics m;
    const bool busy = (st.phase == UiPhase::Busy);
    const bool done_install = (st.phase == UiPhase::DoneInstall);
    const bool done_uninstall = (st.phase == UiPhase::DoneUninstall);
    const bool is_done = done_install || done_uninstall;
    const bool has_disabled = st.info.disabled_flag_plugin || st.info.disabled_flag_local;

    // Browse button inside target card header (top-right)
    if (!busy && !is_done) {
        m.browse_btn = { 430.0f, 94.0f, 70.0f, 24.0f };
    }

    // Middle option checkbox
    if (!busy && !is_done) {
        if (has_disabled && !st.uninstall_mode_hint) {
            m.show_option_check = true;
            m.option_is_disabled_clear = true;
            m.option_check = { 24.0f, 316.0f, 440.0f, 26.0f };
        } else if (st.info.plugin_installed) {
            m.show_option_check = true;
            m.option_is_disabled_clear = false;
            m.option_check = { 24.0f, 316.0f, 476.0f, 26.0f };
        }
    }

    // Footer buttons (y = 378..414, h = 36)
    const float btn_y = 378.0f;
    const float btn_h = 36.0f;
    const std::wstring ver_w = utf8_to_wide(kPayloadVersion);

    if (busy) {
        m.primary_label = L"Working...";
        m.primary_enabled = false;
        m.primary_btn = { 516.0f - 156.0f, btn_y, 156.0f, btn_h };
        return m;
    }

    if (done_install) {
        m.show_secondary_btn = true;
        m.secondary_label = L"Close";
        m.secondary_btn = { 24.0f, btn_y, 92.0f, btn_h };

        m.primary_label = L"Launch Clip Studio Paint";
        m.primary_enabled = st.info.exe_exists;
        m.primary_btn = { 516.0f - 208.0f, btn_y, 208.0f, btn_h };
        return m;
    }

    if (done_uninstall) {
        m.primary_label = L"Close";
        m.primary_enabled = true;
        m.primary_btn = { 516.0f - 116.0f, btn_y, 116.0f, btn_h };
        return m;
    }

    // Ready or Error state
    const bool can_modify = st.info.exe_exists && !st.info.csp_running;

    if (st.uninstall_mode_hint && st.info.plugin_installed) {
        // Launched from Windows Installed Apps "Uninstall": make Uninstall the 1-click primary CTA
        m.show_secondary_btn = true;
        m.secondary_label = L"Reinstall";
        m.secondary_is_destructive = false;
        m.secondary_btn = { 24.0f, btn_y, 108.0f, btn_h };

        m.primary_label = L"Uninstall CSP-Turbo";
        m.primary_enabled = can_modify;
        m.primary_is_destructive = true;
        m.primary_shows_shield = st.info.needs_elevation;
        m.primary_btn = { 516.0f - 196.0f, btn_y, 196.0f, btn_h };
    } else {
        if (st.info.plugin_installed) {
            m.show_secondary_btn = true;
            m.secondary_label = L"Uninstall";
            m.secondary_is_destructive = true;
            m.secondary_btn = { 24.0f, btn_y, 104.0f, btn_h };
        }

        if (!st.info.plugin_installed) {
            m.primary_label = L"Install CSP-Turbo";
        } else if (!st.info.plugin_matches_payload) {
            m.primary_label = L"Update to v" + ver_w;
        } else {
            m.primary_label = L"Reinstall";
        }
        m.primary_enabled = can_modify;
        m.primary_shows_shield = st.info.needs_elevation;
        float pw = (!st.info.plugin_installed || !st.info.plugin_matches_payload) ? 192.0f : 148.0f;
        if (m.primary_shows_shield) pw += 18.0f;
        m.primary_btn = { 516.0f - pw, btn_y, pw, btn_h };
    }

    return m;
}

// ---------------------------------------------------------------------------
// GDI+ Vector Geometry Primitives
// ---------------------------------------------------------------------------

inline void add_rounded_rect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    float d = (std::min)(r * 2.0f, (std::min)(w, h));
    if (d <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

inline void fill_round_rect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Color& col) {
    Gdiplus::GraphicsPath path;
    add_rounded_rect(path, x, y, w, h, r);
    Gdiplus::SolidBrush br(col);
    g.FillPath(&br, &path);
}

inline void stroke_round_rect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Color& col, float width = 1.0f) {
    Gdiplus::GraphicsPath path;
    add_rounded_rect(path, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, r);
    Gdiplus::Pen pen(col, width);
    g.DrawPath(&pen, &path);
}

// Flat studio emblem matching the .ico (chamfered graphite tile + angled blade chevrons)
inline void draw_emblem(Gdiplus::Graphics& g, float x, float y, float sz) {
    fill_round_rect(g, x, y, sz, sz, sz * 0.22f, theme::c(0x30, 0x30, 0x37));
    stroke_round_rect(g, x, y, sz, sz, sz * 0.22f, theme::c(0x4C, 0x4C, 0x56), 1.0f);

    // Primary angled chevron (crisp off-white)
    Gdiplus::PointF main_blade[6] = {
        { x + sz * 0.26f, y + sz * 0.24f },
        { x + sz * 0.44f, y + sz * 0.24f },
        { x + sz * 0.66f, y + sz * 0.50f },
        { x + sz * 0.44f, y + sz * 0.76f },
        { x + sz * 0.26f, y + sz * 0.76f },
        { x + sz * 0.48f, y + sz * 0.50f }
    };
    Gdiplus::SolidBrush white_br(theme::text_primary());
    g.FillPolygon(&white_br, main_blade, 6);

    // Secondary steel-blue forward speed accent chevron
    Gdiplus::PointF accent_blade[6] = {
        { x + sz * 0.54f, y + sz * 0.30f },
        { x + sz * 0.67f, y + sz * 0.30f },
        { x + sz * 0.83f, y + sz * 0.50f },
        { x + sz * 0.67f, y + sz * 0.70f },
        { x + sz * 0.54f, y + sz * 0.70f },
        { x + sz * 0.70f, y + sz * 0.50f }
    };
    Gdiplus::SolidBrush acc_br(theme::accent());
    g.FillPolygon(&acc_br, accent_blade, 6);
}

inline void draw_check_circle_icon(Gdiplus::Graphics& g, float x, float y, float sz, const Gdiplus::Color& col) {
    Gdiplus::Pen pen(col, 1.6f);
    pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapFlat);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawEllipse(&pen, x + 1.0f, y + 1.0f, sz - 2.0f, sz - 2.0f);
    Gdiplus::PointF pts[3] = {
        { x + sz * 0.28f, y + sz * 0.52f },
        { x + sz * 0.44f, y + sz * 0.68f },
        { x + sz * 0.73f, y + sz * 0.36f }
    };
    g.DrawLines(&pen, pts, 3);
}

inline void draw_alert_circle_icon(Gdiplus::Graphics& g, float x, float y, float sz, const Gdiplus::Color& col) {
    Gdiplus::Pen pen(col, 1.6f);
    pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapFlat);
    g.DrawEllipse(&pen, x + 1.0f, y + 1.0f, sz - 2.0f, sz - 2.0f);
    g.DrawLine(&pen, x + sz * 0.50f, y + sz * 0.28f, x + sz * 0.50f, y + sz * 0.55f);
    Gdiplus::SolidBrush dot_br(col);
    g.FillEllipse(&dot_br, x + sz * 0.50f - 1.1f, y + sz * 0.68f - 1.1f, 2.2f, 2.2f);
}

inline void draw_shield_icon(Gdiplus::Graphics& g, float x, float y, float sz, const Gdiplus::Color& col, bool filled_check = false) {
    Gdiplus::GraphicsPath p;
    p.StartFigure();
    p.AddLine(x + sz * 0.50f, y + sz * 0.08f, x + sz * 0.86f, y + sz * 0.22f);
    p.AddLine(x + sz * 0.86f, y + sz * 0.22f, x + sz * 0.86f, y + sz * 0.52f);
    p.AddBezier(x + sz * 0.86f, y + sz * 0.52f, x + sz * 0.84f, y + sz * 0.76f,
                x + sz * 0.64f, y + sz * 0.88f, x + sz * 0.50f, y + sz * 0.94f);
    p.AddBezier(x + sz * 0.50f, y + sz * 0.94f, x + sz * 0.36f, y + sz * 0.88f,
                x + sz * 0.16f, y + sz * 0.76f, x + sz * 0.14f, y + sz * 0.52f);
    p.AddLine(x + sz * 0.14f, y + sz * 0.52f, x + sz * 0.14f, y + sz * 0.22f);
    p.CloseFigure();

    Gdiplus::Pen pen(col, 1.45f);
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawPath(&pen, &p);

    if (filled_check) {
        pen.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapFlat);
        Gdiplus::PointF pts[3] = {
            { x + sz * 0.33f, y + sz * 0.52f },
            { x + sz * 0.46f, y + sz * 0.65f },
            { x + sz * 0.69f, y + sz * 0.38f }
        };
        g.DrawLines(&pen, pts, 3);
    } else {
        // Classic subtle UAC quad inside shield outline
        Gdiplus::SolidBrush br(col);
        g.FillRectangle(&br, x + sz * 0.50f, y + sz * 0.28f, sz * 0.22f, sz * 0.22f);
        g.FillRectangle(&br, x + sz * 0.28f, y + sz * 0.50f, sz * 0.22f, sz * 0.22f);
    }
}

inline std::wstring compact_path_middle(const std::wstring& path, size_t max_chars) {
    if (path.size() <= max_chars || max_chars < 16) return path;
    size_t keep_head = max_chars / 3;
    size_t keep_tail = max_chars - keep_head - 3;
    return path.substr(0, keep_head) + L"..." + path.substr(path.size() - keep_tail);
}

// ---------------------------------------------------------------------------
// Unified Paint Routine (used by both live WM_PAINT and headless --render-preview)
// ---------------------------------------------------------------------------

inline void paint_installer_ui(Gdiplus::Graphics& g, const UiState& st, float scale) {
    g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    g.ScaleTransform(scale, scale);

    const float W = LayoutMetrics::kLogicalW;
    const float H = LayoutMetrics::kLogicalH;
    const LayoutMetrics m = compute_layout(st);

    // Fonts (pixel-sized in logical coordinate space)
    Gdiplus::FontFamily ff_ui(L"Segoe UI");
    Gdiplus::FontFamily ff_mono(L"Consolas");
    Gdiplus::Font f_title(&ff_ui, 17.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font f_sub(&ff_ui, 12.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font f_label(&ff_ui, 12.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font f_body(&ff_ui, 12.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font f_body_b(&ff_ui, 12.5f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font f_small(&ff_ui, 11.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font f_btn(&ff_ui, 13.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font f_btn_sec(&ff_ui, 12.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::Font f_mono(&ff_mono, 11.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

    Gdiplus::StringFormat sf_left;
    sf_left.SetAlignment(Gdiplus::StringAlignmentNear);
    sf_left.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sf_left.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    sf_left.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    Gdiplus::StringFormat sf_center;
    sf_center.SetAlignment(Gdiplus::StringAlignmentCenter);
    sf_center.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sf_center.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    Gdiplus::StringFormat sf_right;
    sf_right.SetAlignment(Gdiplus::StringAlignmentFar);
    sf_right.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sf_right.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    // 1. Background canvas
    g.Clear(theme::bg_window());

    // 2. Header (y = 20..68)
    draw_emblem(g, 24.0f, 24.0f, 38.0f);
    {
        Gdiplus::SolidBrush br_pri(theme::text_primary());
        Gdiplus::SolidBrush br_mut(theme::text_secondary());
        g.DrawString(L"CSP-Turbo Setup", -1, &f_title, Gdiplus::RectF(74.0f, 22.0f, 280.0f, 22.0f), &sf_left, &br_pri);
        std::wstring sub = L"Version " + utf8_to_wide(kPayloadVersion) + L"  \x00B7  Windows x64 plugin";
        g.DrawString(sub.c_str(), -1, &f_sub, Gdiplus::RectF(74.0f, 44.0f, 300.0f, 18.0f), &sf_left, &br_mut);
    }

    // Quiet status pill on header right (only when installed / disabled)
    if (st.info.plugin_installed) {
        std::wstring pill_txt;
        Gdiplus::Color p_bg, p_bdr, p_fg;
        if (st.info.disabled_flag_plugin || st.info.disabled_flag_local) {
            pill_txt = L"Disabled";
            p_bg = theme::amber_bg(); p_bdr = theme::amber_border(); p_fg = theme::amber_text();
        } else if (st.info.plugin_matches_payload) {
            pill_txt = L"Installed";
            p_bg = theme::green_bg(); p_bdr = theme::green_border(); p_fg = theme::green_text();
        } else {
            pill_txt = L"Update available";
            p_bg = theme::blue_pill_bg(); p_bdr = theme::blue_pill_bdr(); p_fg = theme::accent_text();
        }
        Gdiplus::RectF bounds;
        g.MeasureString(pill_txt.c_str(), -1, &f_small, Gdiplus::PointF(0, 0), &bounds);
        float pw = std::ceil(bounds.Width) + 20.0f;
        float px = W - 24.0f - pw;
        float py = 31.0f;
        fill_round_rect(g, px, py, pw, 24.0f, 12.0f, p_bg);
        stroke_round_rect(g, px, py, pw, 24.0f, 12.0f, p_bdr, 1.0f);
        Gdiplus::SolidBrush p_br(p_fg);
        g.DrawString(pill_txt.c_str(), -1, &f_small, Gdiplus::RectF(px, py, pw, 24.0f), &sf_center, &p_br);
    }

    // 3. Target Card (y = 84..234, x = 24, w = 492)
    fill_round_rect(g, 24.0f, 84.0f, 492.0f, 150.0f, 8.0f, theme::bg_card());
    stroke_round_rect(g, 24.0f, 84.0f, 492.0f, 150.0f, 8.0f, theme::border_card(), 1.0f);

    {
        Gdiplus::SolidBrush br_lbl(theme::text_secondary());
        g.DrawString(L"Clip Studio Paint folder", -1, &f_label, Gdiplus::RectF(40.0f, 96.0f, 260.0f, 20.0f), &sf_left, &br_lbl);
    }

    // Browse button
    if (m.browse_btn.w > 0) {
        bool hov = (st.hovered == ControlId::BrowseBtn);
        bool prs = (st.pressed == ControlId::BrowseBtn);
        if (hov || prs) {
            fill_round_rect(g, m.browse_btn.x, m.browse_btn.y, m.browse_btn.w, m.browse_btn.h, 5.0f,
                            prs ? theme::c(0x3B, 0x3B, 0x46) : theme::c(0x34, 0x34, 0x3E));
        }
        if (st.keyboard_nav && st.focused == ControlId::BrowseBtn) {
            stroke_round_rect(g, m.browse_btn.x, m.browse_btn.y, m.browse_btn.w, m.browse_btn.h, 5.0f, theme::accent_text(), 1.5f);
        }
        Gdiplus::SolidBrush br_lnk(hov ? theme::accent_hover() : theme::accent_text());
        g.DrawString(L"Browse...", -1, &f_sub,
                     Gdiplus::RectF(m.browse_btn.x, m.browse_btn.y, m.browse_btn.w, m.browse_btn.h),
                     &sf_center, &br_lnk);
    }

    // Path display field (y = 122..152)
    fill_round_rect(g, 40.0f, 122.0f, 460.0f, 30.0f, 5.0f, theme::bg_field());
    stroke_round_rect(g, 40.0f, 122.0f, 460.0f, 30.0f, 5.0f, theme::border_subtle(), 1.0f);
    {
        std::wstring path_show = st.info.install_dir.empty()
            ? L"No Clip Studio Paint folder selected — click Browse..."
            : compact_path_middle(st.info.install_dir, 60);
        Gdiplus::SolidBrush br_p(st.info.install_dir.empty() ? theme::text_muted() : theme::c(0xDF, 0xDF, 0xE6));
        g.DrawString(path_show.c_str(), -1, &f_mono, Gdiplus::RectF(50.0f, 122.0f, 440.0f, 30.0f), &sf_left, &br_p);
    }

    // Hairline divider inside card
    {
        Gdiplus::Pen p_div(theme::border_subtle(), 1.0f);
        g.DrawLine(&p_div, 40.0f, 166.5f, 500.0f, 166.5f);
    }

    // Status row 1: Host binary (y = 178)
    {
        Gdiplus::Color dot_col;
        std::wstring line;
        Gdiplus::Color txt_col;
        if (!st.info.exe_exists) {
            dot_col = theme::dot_red();
            txt_col = theme::red_text();
            line = L"CLIPStudioPaint.exe not found in this folder";
        } else if (st.info.exe_verified_compatible) {
            dot_col = theme::dot_green();
            txt_col = theme::text_primary();
            std::wstring v = st.info.exe_version.empty() ? utf8_to_wide(kExpectedCspVersion) : st.info.exe_version;
            line = L"Clip Studio Paint " + v + L"  \x00B7  Verified compatible";
        } else {
            dot_col = theme::dot_amber();
            txt_col = theme::amber_text();
            std::wstring v = st.info.exe_version.empty() ? L"Unknown version" : st.info.exe_version;
            line = L"Clip Studio Paint " + v + L"  \x00B7  Starts in safe stock passthrough";
        }
        Gdiplus::SolidBrush d_br(dot_col);
        g.FillEllipse(&d_br, 41.0f, 183.0f, 8.0f, 8.0f);
        Gdiplus::SolidBrush t_br(txt_col);
        g.DrawString(line.c_str(), -1, &f_body, Gdiplus::RectF(58.0f, 176.0f, 442.0f, 22.0f), &sf_left, &t_br);
    }

    // Status row 2: Plugin state (y = 204)
    {
        Gdiplus::Color dot_col;
        std::wstring line;
        Gdiplus::Color txt_col = theme::text_secondary();
        std::wstring ver_new = utf8_to_wide(kPayloadVersion);
        if (!st.info.plugin_installed) {
            dot_col = theme::dot_muted();
            line = L"CSP-Turbo is not installed in PlugIn\\PAINT yet";
        } else if (st.info.plugin_matches_payload) {
            dot_col = theme::dot_green();
            txt_col = theme::text_primary();
            line = L"CSP-Turbo v" + ver_new + L" is installed and up to date";
        } else {
            dot_col = theme::accent();
            txt_col = theme::text_primary();
            std::wstring old_v = st.info.plugin_version.empty() ? L"custom build" : (L"v" + st.info.plugin_version);
            line = L"Installed " + old_v + L"  \x2192  ready to update to v" + ver_new;
        }
        if (st.info.disabled_flag_plugin || st.info.disabled_flag_local) {
            line += L"  (DISABLED flag active)";
        }
        Gdiplus::SolidBrush d_br(dot_col);
        g.FillEllipse(&d_br, 41.0f, 209.0f, 8.0f, 8.0f);
        Gdiplus::SolidBrush t_br(txt_col);
        g.DrawString(line.c_str(), -1, &f_body, Gdiplus::RectF(58.0f, 202.0f, 442.0f, 22.0f), &sf_left, &t_br);
    }

    // 4. Contextual Banner Slot (y = 248..306, h = 58)
    const float by = 248.0f, bh = 58.0f;
    if (st.phase == UiPhase::Busy) {
        fill_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::bg_card());
        stroke_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::border_card(), 1.0f);
        Gdiplus::SolidBrush br_t(theme::text_primary());
        Gdiplus::SolidBrush br_p(theme::text_secondary());
        std::wstring msg = st.progress_text.empty() ? L"Installing CSP-Turbo..." : st.progress_text;
        g.DrawString(msg.c_str(), -1, &f_body, Gdiplus::RectF(40.0f, by + 10.0f, 400.0f, 20.0f), &sf_left, &br_t);
        wchar_t pct_buf[16];
        swprintf_s(pct_buf, L"%d%%", (std::clamp)(st.progress_pct, 0, 100));
        g.DrawString(pct_buf, -1, &f_sub, Gdiplus::RectF(440.0f, by + 10.0f, 60.0f, 20.0f), &sf_right, &br_p);

        // Flat 5px progress track
        fill_round_rect(g, 40.0f, by + 38.0f, 460.0f, 6.0f, 3.0f, theme::c(0x3A, 0x3A, 0x44));
        float fw = 460.0f * (static_cast<float>((std::clamp)(st.progress_pct, 4, 100)) / 100.0f);
        fill_round_rect(g, 40.0f, by + 38.0f, fw, 6.0f, 3.0f, theme::accent());
    } else if (st.phase == UiPhase::DoneInstall) {
        fill_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::green_bg());
        stroke_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::green_border(), 1.0f);
        draw_check_circle_icon(g, 40.0f, by + 20.0f, 18.0f, theme::dot_green());
        Gdiplus::SolidBrush br1(theme::c(0xEA, 0xF7, 0xEE));
        Gdiplus::SolidBrush br2(theme::c(0xA4, 0xCC, 0xB2));
        std::wstring h1 = st.done_headline.empty() ? (L"CSP-Turbo v" + utf8_to_wide(kPayloadVersion) + L" is installed.") : st.done_headline;
        std::wstring h2 = st.done_subline.empty() ? L"Press Ctrl+Alt+T in Clip Studio Paint for settings, or Ctrl+Alt+Home for Stock Mode." : st.done_subline;
        g.DrawString(h1.c_str(), -1, &f_body_b, Gdiplus::RectF(68.0f, by + 10.0f, 434.0f, 20.0f), &sf_left, &br1);
        g.DrawString(h2.c_str(), -1, &f_small, Gdiplus::RectF(68.0f, by + 31.0f, 434.0f, 18.0f), &sf_left, &br2);
    } else if (st.phase == UiPhase::DoneUninstall) {
        fill_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::bg_card());
        stroke_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::border_card(), 1.0f);
        draw_check_circle_icon(g, 40.0f, by + 20.0f, 18.0f, theme::accent_text());
        Gdiplus::SolidBrush br1(theme::text_primary());
        Gdiplus::SolidBrush br2(theme::text_secondary());
        std::wstring h1 = st.done_headline.empty() ? L"CSP-Turbo has been uninstalled." : st.done_headline;
        std::wstring h2 = st.done_subline.empty() ? L"Clip Studio Paint is back to stock with zero leftover plugin files." : st.done_subline;
        g.DrawString(h1.c_str(), -1, &f_body_b, Gdiplus::RectF(68.0f, by + 10.0f, 434.0f, 20.0f), &sf_left, &br1);
        g.DrawString(h2.c_str(), -1, &f_small, Gdiplus::RectF(68.0f, by + 31.0f, 434.0f, 18.0f), &sf_left, &br2);
    } else if (st.phase == UiPhase::Error) {
        fill_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::red_bg());
        stroke_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::red_border(), 1.0f);
        draw_alert_circle_icon(g, 40.0f, by + 20.0f, 18.0f, theme::dot_red());
        Gdiplus::SolidBrush br1(theme::c(0xFA, 0xDF, 0xDF));
        Gdiplus::SolidBrush br2(theme::red_text());
        g.DrawString(st.error_title.c_str(), -1, &f_body_b, Gdiplus::RectF(68.0f, by + 10.0f, 434.0f, 20.0f), &sf_left, &br1);
        g.DrawString(st.error_detail.c_str(), -1, &f_small, Gdiplus::RectF(68.0f, by + 31.0f, 434.0f, 18.0f), &sf_left, &br2);
    } else if (st.info.csp_running) {
        fill_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::amber_bg());
        stroke_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::amber_border(), 1.0f);
        draw_alert_circle_icon(g, 40.0f, by + 20.0f, 18.0f, theme::dot_amber());
        Gdiplus::SolidBrush br1(theme::c(0xFA, 0xEB, 0xCF));
        Gdiplus::SolidBrush br2(theme::amber_text());
        g.DrawString(L"Clip Studio Paint is currently open.", -1, &f_body_b, Gdiplus::RectF(68.0f, by + 10.0f, 434.0f, 20.0f), &sf_left, &br1);
        g.DrawString(L"Close it to continue. Setup detects automatically once it closes.", -1, &f_small, Gdiplus::RectF(68.0f, by + 31.0f, 434.0f, 18.0f), &sf_left, &br2);
    } else {
        fill_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::bg_info());
        stroke_round_rect(g, 24.0f, by, 492.0f, bh, 8.0f, theme::border_subtle(), 1.0f);
        draw_shield_icon(g, 40.0f, by + 20.0f, 18.0f, theme::accent_text(), true);
        Gdiplus::SolidBrush br1(theme::c(0xE2, 0xE2, 0xE8));
        Gdiplus::SolidBrush br2(theme::text_secondary());
        g.DrawString(L"Single reversible plugin DLL  \x00B7  SHA-256 verified", -1, &f_body_b, Gdiplus::RectF(68.0f, by + 10.0f, 434.0f, 20.0f), &sf_left, &br1);
        g.DrawString(L"Installs into PlugIn\\PAINT and never modifies CLIPStudioPaint.exe on disk.", -1, &f_small, Gdiplus::RectF(68.0f, by + 31.0f, 434.0f, 18.0f), &sf_left, &br2);
    }

    // 5. Options / Hint Row (y = 316..344)
    if (m.show_option_check) {
        const bool checked = m.option_is_disabled_clear ? st.clear_disabled : st.remove_user_data;
        const bool hov = (st.hovered == ControlId::OptionCheck);
        const float cx = m.option_check.x;
        const float cy = m.option_check.y + 5.0f;

        fill_round_rect(g, cx, cy, 16.0f, 16.0f, 4.0f, checked ? theme::accent() : theme::bg_field());
        stroke_round_rect(g, cx, cy, 16.0f, 16.0f, 4.0f,
                          checked ? theme::accent() : (hov ? theme::accent_text() : theme::c(0x56, 0x56, 0x62)), 1.0f);
        if (checked) {
            Gdiplus::Pen cp(theme::c(0xFF, 0xFF, 0xFF), 1.8f);
            cp.SetLineCap(Gdiplus::LineCapRound, Gdiplus::LineCapRound, Gdiplus::DashCapFlat);
            cp.SetLineJoin(Gdiplus::LineJoinRound);
            Gdiplus::PointF pts[3] = { { cx + 3.6f, cy + 8.3f }, { cx + 6.7f, cy + 11.4f }, { cx + 12.4f, cy + 4.8f } };
            g.DrawLines(&cp, pts, 3);
        }
        if (st.keyboard_nav && st.focused == ControlId::OptionCheck) {
            stroke_round_rect(g, cx - 3.0f, cy - 3.0f, 22.0f, 22.0f, 6.0f, theme::accent_text(), 1.5f);
        }
        Gdiplus::SolidBrush br_chk(hov ? theme::text_primary() : theme::text_secondary());
        const wchar_t* chk_lbl = m.option_is_disabled_clear
            ? L"Remove DISABLED flag so CSP-Turbo loads on next launch"
            : L"Also remove settings, Actions+, and Time-Travel backups on uninstall";
        g.DrawString(chk_lbl, -1, &f_sub, Gdiplus::RectF(cx + 24.0f, m.option_check.y, 468.0f, 26.0f), &sf_left, &br_chk);
    } else if (st.phase == UiPhase::DoneInstall) {
        Gdiplus::SolidBrush br_h(theme::text_muted());
        g.DrawString(L"You can uninstall anytime from Windows Installed Apps or by running this setup again.",
                     -1, &f_small, Gdiplus::RectF(24.0f, 318.0f, 492.0f, 22.0f), &sf_left, &br_h);
    } else if (st.phase == UiPhase::Ready && !st.info.plugin_installed) {
        Gdiplus::SolidBrush br_h(theme::text_muted());
        g.DrawString(L"Settings, Actions+, and backups are saved in %LOCALAPPDATA%\\CSP-Turbo\\.",
                     -1, &f_small, Gdiplus::RectF(24.0f, 318.0f, 492.0f, 22.0f), &sf_left, &br_h);
    }

    // 6. Footer Action Bar (y = 362..432)
    {
        Gdiplus::SolidBrush f_br(theme::bg_footer());
        g.FillRectangle(&f_br, 0.0f, 362.0f, W, H - 362.0f);
        Gdiplus::Pen f_pen(theme::border_footer(), 1.0f);
        g.DrawLine(&f_pen, 0.0f, 362.5f, W, 362.5f);
    }

    // Left footer slot: Secondary button OR quiet offline note
    if (m.show_secondary_btn) {
        bool enabled = (st.phase == UiPhase::DoneInstall) || (st.info.exe_exists && !st.info.csp_running);
        bool hov = enabled && (st.hovered == ControlId::SecondaryBtn);
        bool prs = enabled && (st.pressed == ControlId::SecondaryBtn);
        Gdiplus::Color s_bg = theme::btn_sec_bg();
        Gdiplus::Color s_bdr = theme::btn_sec_border();
        Gdiplus::Color s_fg = enabled ? theme::c(0xDF, 0xDF, 0xE6) : theme::cta_disabled_fg();
        if (hov || prs) {
            if (m.secondary_is_destructive) {
                s_bg = prs ? theme::c(0x46, 0x26, 0x2A) : theme::c(0x3A, 0x24, 0x27);
                s_bdr = theme::c(0x82, 0x44, 0x4A);
                s_fg = theme::c(0xF5, 0xB8, 0xBC);
            } else {
                s_bg = prs ? theme::c(0x3B, 0x3B, 0x45) : theme::btn_sec_hover();
                s_bdr = theme::c(0x58, 0x58, 0x65);
                s_fg = theme::text_primary();
            }
        }
        fill_round_rect(g, m.secondary_btn.x, m.secondary_btn.y, m.secondary_btn.w, m.secondary_btn.h, 6.0f, s_bg);
        stroke_round_rect(g, m.secondary_btn.x, m.secondary_btn.y, m.secondary_btn.w, m.secondary_btn.h, 6.0f, s_bdr, 1.0f);
        if (st.keyboard_nav && st.focused == ControlId::SecondaryBtn) {
            stroke_round_rect(g, m.secondary_btn.x - 2.0f, m.secondary_btn.y - 2.0f, m.secondary_btn.w + 4.0f, m.secondary_btn.h + 4.0f, 8.0f, theme::accent_text(), 1.5f);
        }
        Gdiplus::SolidBrush fg_br(s_fg);
        g.DrawString(m.secondary_label.c_str(), -1, &f_btn_sec,
                     Gdiplus::RectF(m.secondary_btn.x, m.secondary_btn.y, m.secondary_btn.w, m.secondary_btn.h),
                     &sf_center, &fg_br);
    } else {
        Gdiplus::SolidBrush br_m(theme::text_muted());
        g.DrawString(L"MIT License  \x00B7  Offline  \x00B7  Zero telemetry", -1, &f_small,
                     Gdiplus::RectF(24.0f, 384.0f, 260.0f, 24.0f), &sf_left, &br_m);
    }

    // Right footer slot: Primary CTA
    {
        bool hov = m.primary_enabled && (st.hovered == ControlId::PrimaryBtn);
        bool prs = m.primary_enabled && (st.pressed == ControlId::PrimaryBtn);
        Gdiplus::Color bg, fg, bdr;
        if (!m.primary_enabled) {
            bg = theme::cta_disabled_bg();
            fg = theme::cta_disabled_fg();
            bdr = theme::c(0x43, 0x43, 0x4D);
        } else if (m.primary_is_destructive) {
            bg = prs ? theme::c(0x9E, 0x39, 0x3F) : (hov ? theme::btn_danger_hov() : theme::btn_danger_bg());
            fg = theme::c(0xFF, 0xFF, 0xFF);
            bdr = bg;
        } else {
            bg = prs ? theme::cta_press() : (hov ? theme::cta_hover() : theme::cta_bg());
            fg = theme::cta_text();
            bdr = bg;
        }
        fill_round_rect(g, m.primary_btn.x, m.primary_btn.y, m.primary_btn.w, m.primary_btn.h, 6.0f, bg);
        if (!m.primary_enabled) {
            stroke_round_rect(g, m.primary_btn.x, m.primary_btn.y, m.primary_btn.w, m.primary_btn.h, 6.0f, bdr, 1.0f);
        }
        if (st.keyboard_nav && st.focused == ControlId::PrimaryBtn) {
            stroke_round_rect(g, m.primary_btn.x - 2.0f, m.primary_btn.y - 2.0f, m.primary_btn.w + 4.0f, m.primary_btn.h + 4.0f, 8.0f, theme::accent_text(), 1.5f);
        }

        Gdiplus::SolidBrush fg_br(fg);
        if (m.primary_shows_shield) {
            const Gdiplus::StringFormat* sf_typo = Gdiplus::StringFormat::GenericTypographic();
            Gdiplus::RectF tb;
            g.MeasureString(m.primary_label.c_str(), -1, &f_btn, Gdiplus::PointF(0, 0), sf_typo, &tb);
            float content_w = 14.0f + 7.0f + tb.Width;
            float sx = m.primary_btn.x + (m.primary_btn.w - content_w) * 0.5f;
            draw_shield_icon(g, sx, m.primary_btn.y + 11.0f, 14.0f, fg, false);
            g.DrawString(m.primary_label.c_str(), -1, &f_btn,
                         Gdiplus::RectF(sx + 21.0f, m.primary_btn.y, tb.Width + 10.0f, m.primary_btn.h),
                         &sf_left, &fg_br);
        } else {
            g.DrawString(m.primary_label.c_str(), -1, &f_btn,
                         Gdiplus::RectF(m.primary_btn.x, m.primary_btn.y, m.primary_btn.w, m.primary_btn.h),
                         &sf_center, &fg_br);
        }
    }
}

// ---------------------------------------------------------------------------
// Headless Offscreen PNG Preview Renderer (zero visible window!)
// ---------------------------------------------------------------------------

inline bool get_png_encoder_clsid(CLSID& out_clsid) {
    UINT num = 0, size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return false;
    std::vector<uint8_t> buf(size);
    auto* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    if (Gdiplus::GetImageEncoders(num, size, info) != Gdiplus::Ok) return false;
    for (UINT i = 0; i < num; ++i) {
        if (info[i].MimeType && wcscmp(info[i].MimeType, L"image/png") == 0) {
            out_clsid = info[i].Clsid;
            return true;
        }
    }
    return false;
}

inline bool render_state_to_png(const UiState& st, const std::wstring& out_png_path, float dpi = 144.0f) {
    float scale = dpi / 96.0f;
    int px_w = static_cast<int>(std::round(LayoutMetrics::kLogicalW * scale));
    int px_h = static_cast<int>(std::round(LayoutMetrics::kLogicalH * scale));
    Gdiplus::Bitmap bmp(px_w, px_h, PixelFormat32bppARGB);
    Gdiplus::Graphics g(&bmp);
    paint_installer_ui(g, st, scale);

    CLSID png_clsid{};
    if (!get_png_encoder_clsid(png_clsid)) return false;
    return bmp.Save(out_png_path.c_str(), &png_clsid, nullptr) == Gdiplus::Ok;
}

// ---------------------------------------------------------------------------
// Modern Windows Folder Picker (IFileOpenDialog, zero legacy SHBrowseForFolder)
// ---------------------------------------------------------------------------

inline bool pick_csp_folder_dialog(HWND owner, const std::wstring& initial_dir, std::wstring& out_dir) {
    IFileOpenDialog* dlg = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg));
    if (FAILED(hr) || !dlg) return false;

    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
    }
    dlg->SetTitle(L"Select Clip Studio Paint installation folder");
    dlg->SetOkButtonLabel(L"Select Folder");

    if (!initial_dir.empty() && is_directory(initial_dir)) {
        IShellItem* init_item = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(initial_dir.c_str(), nullptr, IID_PPV_ARGS(&init_item))) && init_item) {
            dlg->SetFolder(init_item);
            init_item->Release();
        }
    }

    bool picked = false;
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                out_dir = trim_trailing_slashes(psz);
                CoTaskMemFree(psz);
                picked = true;
            }
            item->Release();
        }
    }
    dlg->Release();
    return picked;
}

// ---------------------------------------------------------------------------
// Live Native Win32 Setup Window
// ---------------------------------------------------------------------------

class InstallerWindow {
public:
    static constexpr UINT kMsgProgress = WM_APP + 101;
    static constexpr UINT kMsgOpDone   = WM_APP + 102;
    static constexpr UINT_PTR kPollTimerId = 1;

    InstallerWindow(HINSTANCE hInst, const std::wstring& initial_target, bool uninstall_ui)
        : hinst_(hInst) {
        st_.uninstall_mode_hint = uninstall_ui;
        std::wstring target = trim_trailing_slashes(initial_target);
        if (target.empty()) {
            auto found = detect_csp_install_dirs();
            if (!found.empty()) target = found.front();
        }
        st_.info = inspect_csp_target(target);
    }

    ~InstallerWindow() {
        if (worker_.joinable()) worker_.join();
        if (!class_name_.empty()) {
            UnregisterClassW(class_name_.c_str(), hinst_);
        }
    }

    int run(int nCmdShow) {
        // Unique per-instance window class name (never a static literal)
        wchar_t cls_buf[96];
        swprintf_s(cls_buf, L"CSP_Turbo_Setup_Wnd_%llX",
                   static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this) ^ GetCurrentProcessId()));
        class_name_ = cls_buf;

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &InstallerWindow::wnd_proc_thunk;
        wc.hInstance = hinst_;
        wc.hIcon = LoadIconW(hinst_, MAKEINTRESOURCEW(kResIdAppIcon));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = class_name_.c_str();
        if (!RegisterClassExW(&wc)) return 1;

        dpi_ = query_system_dpi();
        RECT win_rc = compute_window_rect_for_dpi(dpi_);
        int win_w = win_rc.right - win_rc.left;
        int win_h = win_rc.bottom - win_rc.top;

        // Center cleanly on primary work area
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        int x = work.left + ((work.right - work.left) - win_w) / 2;
        int y = work.top + ((work.bottom - work.top) - win_h) / 2;

        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        hwnd_ = CreateWindowExW(
            0, class_name_.c_str(), L"CSP-Turbo Setup", style,
            x, y, win_w, win_h, nullptr, nullptr, hinst_, this);
        if (!hwnd_) return 1;

        apply_dark_titlebar(hwnd_);

        // Re-check actual monitor DPI now that HWND exists
        UINT actual_dpi = query_window_dpi(hwnd_);
        if (actual_dpi != dpi_) {
            dpi_ = actual_dpi;
            RECT r2 = compute_window_rect_for_dpi(dpi_);
            int w2 = r2.right - r2.left;
            int h2 = r2.bottom - r2.top;
            int nx = work.left + ((work.right - work.left) - w2) / 2;
            int ny = work.top + ((work.bottom - work.top) - h2) / 2;
            SetWindowPos(hwnd_, nullptr, nx, ny, w2, h2, SWP_NOZORDER | SWP_NOACTIVATE);
        }

        ShowWindow(hwnd_, nCmdShow);
        UpdateWindow(hwnd_);
        SetTimer(hwnd_, kPollTimerId, 750, nullptr);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

private:
    HINSTANCE   hinst_ = nullptr;
    HWND        hwnd_ = nullptr;
    std::wstring class_name_;
    UINT        dpi_ = 96;
    UiState     st_;
    std::thread worker_;
    bool        tracking_mouse_ = false;
    bool        last_op_was_install_ = true;

    struct ProgressPayload {
        int          pct = 0;
        std::wstring text;
    };

    static UINT query_system_dpi() {
        using GetDpiForSystemFn = UINT(WINAPI*)();
        if (auto fn = reinterpret_cast<GetDpiForSystemFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForSystem"))) {
            UINT d = fn();
            if (d >= 96) return d;
        }
        HDC dc = GetDC(nullptr);
        UINT d = dc ? static_cast<UINT>(GetDeviceCaps(dc, LOGPIXELSX)) : 96u;
        if (dc) ReleaseDC(nullptr, dc);
        return d >= 96 ? d : 96u;
    }

    static UINT query_window_dpi(HWND hwnd) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        if (auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"))) {
            UINT d = fn(hwnd);
            if (d >= 96) return d;
        }
        return query_system_dpi();
    }

    static RECT compute_window_rect_for_dpi(UINT dpi) {
        float scale = static_cast<float>(dpi) / 96.0f;
        RECT rc{ 0, 0,
                 static_cast<LONG>(std::round(LayoutMetrics::kLogicalW * scale)),
                 static_cast<LONG>(std::round(LayoutMetrics::kLogicalH * scale)) };
        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
        if (auto fn = reinterpret_cast<AdjustWindowRectExForDpiFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "AdjustWindowRectExForDpi"))) {
            fn(&rc, style, FALSE, 0, dpi);
        } else {
            AdjustWindowRectEx(&rc, style, FALSE, 0);
        }
        return rc;
    }

    static void apply_dark_titlebar(HWND hwnd) {
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
        DwmSetWindowAttribute(hwnd, 19 /* legacy dark mode attr */, &dark, sizeof(dark));
        COLORREF caption_col = RGB(0x23, 0x23, 0x26);
        DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR */, &caption_col, sizeof(caption_col));
        COLORREF text_col = RGB(0xEF, 0xEF, 0xF3);
        DwmSetWindowAttribute(hwnd, 36 /* DWMWA_TEXT_COLOR */, &text_col, sizeof(text_col));
    }

    float scale() const { return static_cast<float>(dpi_) / 96.0f; }

    ControlId hit_test(float lx, float ly) const {
        LayoutMetrics m = compute_layout(st_);
        if (m.browse_btn.contains(lx, ly)) return ControlId::BrowseBtn;
        if (m.show_option_check && m.option_check.contains(lx, ly)) return ControlId::OptionCheck;
        if (m.show_secondary_btn && m.secondary_btn.contains(lx, ly)) {
            bool enabled = (st_.phase == UiPhase::DoneInstall) || (st_.info.exe_exists && !st_.info.csp_running);
            if (enabled) return ControlId::SecondaryBtn;
        }
        if (m.primary_enabled && m.primary_btn.contains(lx, ly)) return ControlId::PrimaryBtn;
        return ControlId::None;
    }

    std::vector<ControlId> focusable_controls() const {
        LayoutMetrics m = compute_layout(st_);
        std::vector<ControlId> out;
        if (m.browse_btn.w > 0) out.push_back(ControlId::BrowseBtn);
        if (m.show_option_check) out.push_back(ControlId::OptionCheck);
        if (m.show_secondary_btn) {
            bool enabled = (st_.phase == UiPhase::DoneInstall) || (st_.info.exe_exists && !st_.info.csp_running);
            if (enabled) out.push_back(ControlId::SecondaryBtn);
        }
        if (m.primary_enabled) out.push_back(ControlId::PrimaryBtn);
        return out;
    }

    void refresh_target_state() {
        if (st_.phase == UiPhase::Busy) return;
        bool prev_running = st_.info.csp_running;
        bool prev_inst = st_.info.plugin_installed;
        st_.info = inspect_csp_target(st_.info.install_dir);
        if (prev_running != st_.info.csp_running || prev_inst != st_.info.plugin_installed) {
            InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }

    void start_operation(bool is_install) {
        if (st_.phase == UiPhase::Busy) return;
        if (worker_.joinable()) worker_.join();

        // Compute layout BEFORE switching to UiPhase::Busy (compute_layout skips checkboxes while Busy!).
        const LayoutMetrics m = compute_layout(st_);
        const bool allow_remove_data = (!is_install && m.show_option_check && !m.option_is_disabled_clear && st_.remove_user_data);

        last_op_was_install_ = is_install;
        st_.phase = UiPhase::Busy;
        st_.progress_pct = 5;
        st_.progress_text = is_install ? L"Preparing installation..." : L"Preparing uninstall...";
        st_.hovered = ControlId::None;
        st_.pressed = ControlId::None;
        InvalidateRect(hwnd_, nullptr, FALSE);

        InstallOptions opt;
        opt.target_dir = st_.info.install_dir;
        opt.clear_disabled = st_.clear_disabled;
        opt.remove_user_data = allow_remove_data;
        opt.register_uninstaller = true;
        bool need_uac = st_.info.needs_elevation;
        HWND hwnd = hwnd_;
        HINSTANCE hinst = hinst_;

        worker_ = std::thread([hwnd, hinst, opt, is_install, need_uac]() {
            auto cb = [hwnd](int pct, const std::wstring& txt) {
                auto* p = new ProgressPayload{ pct, txt };
                if (!PostMessageW(hwnd, kMsgProgress, 0, reinterpret_cast<LPARAM>(p))) {
                    delete p;
                }
            };
            OperationResult res;
            if (need_uac && !is_process_elevated()) {
                res = run_elevated_operation(is_install, opt, hwnd, cb);
            } else if (is_install) {
                res = install_payload(hinst, opt, cb);
            } else {
                res = uninstall_payload(opt, cb);
            }
            auto* heap_res = new OperationResult(std::move(res));
            if (!PostMessageW(hwnd, kMsgOpDone, is_install ? 1 : 0, reinterpret_cast<LPARAM>(heap_res))) {
                delete heap_res;
            }
        });
    }

    void activate_control(ControlId cid) {
        if (st_.phase == UiPhase::Busy) return;
        LayoutMetrics m = compute_layout(st_);

        switch (cid) {
        case ControlId::BrowseBtn: {
            std::wstring picked;
            if (pick_csp_folder_dialog(hwnd_, st_.info.install_dir, picked)) {
                st_.info = inspect_csp_target(picked);
                st_.remove_user_data = false;
                if (st_.phase == UiPhase::Error) st_.phase = UiPhase::Ready;
                InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }
        case ControlId::OptionCheck: {
            if (m.option_is_disabled_clear) st_.clear_disabled = !st_.clear_disabled;
            else st_.remove_user_data = !st_.remove_user_data;
            InvalidateRect(hwnd_, nullptr, FALSE);
            break;
        }
        case ControlId::SecondaryBtn: {
            if (st_.phase == UiPhase::DoneInstall) {
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            } else if (m.secondary_is_destructive) {
                start_operation(false);
            } else {
                start_operation(true);
            }
            break;
        }
        case ControlId::PrimaryBtn: {
            if (st_.phase == UiPhase::DoneInstall) {
                if (st_.info.exe_exists) {
                    ShellExecuteW(hwnd_, L"open", st_.info.exe_path.c_str(), nullptr, st_.info.install_dir.c_str(), SW_SHOWNORMAL);
                }
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            } else if (st_.phase == UiPhase::DoneUninstall) {
                PostMessageW(hwnd_, WM_CLOSE, 0, 0);
            } else if (m.primary_is_destructive) {
                start_operation(false);
            } else {
                start_operation(true);
            }
            break;
        }
        default:
            break;
        }
    }

    static LRESULT CALLBACK wnd_proc_thunk(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        InstallerWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = reinterpret_cast<InstallerWindow*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->hwnd_ = hwnd;
        } else {
            self = reinterpret_cast<InstallerWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->wnd_proc(hwnd, msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
            int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

            HDC mem_dc = CreateCompatibleDC(hdc);
            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = w;
            bmi.bmiHeader.biHeight = -h; // top-down DIB
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            HGDIOBJ old_bmp = SelectObject(mem_dc, dib);

            {
                Gdiplus::Graphics g(mem_dc);
                paint_installer_ui(g, st_, scale());
            }

            BitBlt(hdc, 0, 0, w, h, mem_dc, 0, 0, SRCCOPY);
            SelectObject(mem_dc, old_bmp);
            DeleteObject(dib);
            DeleteDC(mem_dc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_DPICHANGED: {
            dpi_ = HIWORD(wp);
            if (auto* suggested = reinterpret_cast<const RECT*>(lp)) {
                RECT adj = compute_window_rect_for_dpi(dpi_);
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             adj.right - adj.left, adj.bottom - adj.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_TIMER:
            if (wp == kPollTimerId) refresh_target_state();
            return 0;

        case WM_MOUSEMOVE: {
            if (!tracking_mouse_) {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                tracking_mouse_ = true;
            }
            float lx = static_cast<float>(GET_X_LPARAM(lp)) / scale();
            float ly = static_cast<float>(GET_Y_LPARAM(lp)) / scale();
            ControlId hov = hit_test(lx, ly);
            if (hov != st_.hovered) {
                st_.hovered = hov;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            tracking_mouse_ = false;
            if (st_.hovered != ControlId::None) {
                st_.hovered = ControlId::None;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, st_.hovered != ControlId::None ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            st_.keyboard_nav = false;
            float lx = static_cast<float>(GET_X_LPARAM(lp)) / scale();
            float ly = static_cast<float>(GET_Y_LPARAM(lp)) / scale();
            ControlId hit = hit_test(lx, ly);
            if (hit != ControlId::None) {
                st_.pressed = hit;
                st_.focused = hit;
                SetCapture(hwnd);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (GetCapture() == hwnd) ReleaseCapture();
            float lx = static_cast<float>(GET_X_LPARAM(lp)) / scale();
            float ly = static_cast<float>(GET_Y_LPARAM(lp)) / scale();
            ControlId hit = hit_test(lx, ly);
            ControlId was_pressed = st_.pressed;
            st_.pressed = ControlId::None;
            InvalidateRect(hwnd, nullptr, FALSE);
            if (was_pressed != ControlId::None && hit == was_pressed) {
                activate_control(was_pressed);
            }
            return 0;
        }

        case WM_KEYDOWN: {
            if (wp == VK_ESCAPE) {
                if (st_.phase != UiPhase::Busy) PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            }
            if (wp == VK_TAB) {
                auto ctrls = focusable_controls();
                if (!ctrls.empty()) {
                    st_.keyboard_nav = true;
                    bool back = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    auto it = std::find(ctrls.begin(), ctrls.end(), st_.focused);
                    if (it == ctrls.end()) {
                        st_.focused = back ? ctrls.back() : ctrls.front();
                    } else {
                        size_t idx = static_cast<size_t>(it - ctrls.begin());
                        idx = back ? (idx == 0 ? ctrls.size() - 1 : idx - 1) : ((idx + 1) % ctrls.size());
                        st_.focused = ctrls[idx];
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (wp == VK_RETURN) {
                ControlId target = (st_.keyboard_nav && st_.focused != ControlId::None) ? st_.focused : ControlId::PrimaryBtn;
                LayoutMetrics m = compute_layout(st_);
                if (target != ControlId::PrimaryBtn || m.primary_enabled) {
                    activate_control(target);
                }
                return 0;
            }
            if (wp == VK_SPACE && st_.focused != ControlId::None) {
                activate_control(st_.focused);
                return 0;
            }
            return 0;
        }

        case kMsgProgress: {
            std::unique_ptr<ProgressPayload> p(reinterpret_cast<ProgressPayload*>(lp));
            if (p && st_.phase == UiPhase::Busy) {
                st_.progress_pct = p->pct;
                st_.progress_text = p->text;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        case kMsgOpDone: {
            std::unique_ptr<OperationResult> r(reinterpret_cast<OperationResult*>(lp));
            bool was_install = (wp != 0);
            if (worker_.joinable()) worker_.join();
            st_.info = inspect_csp_target(st_.info.install_dir);
            if (r && r->ok) {
                st_.phase = was_install ? UiPhase::DoneInstall : UiPhase::DoneUninstall;
                st_.uninstall_mode_hint = false;
                if (was_install) {
                    st_.done_headline = L"CSP-Turbo v" + utf8_to_wide(kPayloadVersion) + L" is installed.";
                    st_.done_subline = L"Open Window \x2192 CSP Turbo (Ctrl+Alt+T) or toggle Stock Mode (Ctrl+Alt+Home).";
                } else {
                    st_.done_headline = L"CSP-Turbo has been uninstalled.";
                    st_.done_subline = st_.remove_user_data
                        ? L"Removed PlugIn\\PAINT\\CSP-Turbo.dll and local CSP-Turbo user data."
                        : L"Removed PlugIn\\PAINT\\CSP-Turbo.dll. Settings and backups were kept.";
                }
            } else if (r && r->cancelled) {
                st_.phase = UiPhase::Ready;
            } else {
                st_.phase = UiPhase::Error;
                st_.error_title = (r && !r->error_title.empty()) ? r->error_title : L"Operation failed";
                st_.error_detail = (r && !r->error_detail.empty()) ? r->error_detail : L"An unexpected error occurred.";
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_CLOSE:
            if (st_.phase == UiPhase::Busy) return 0; // wait until atomic file op completes
            KillTimer(hwnd, kPollTimerId);
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
};

} // namespace csp_installer
