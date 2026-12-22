#pragma once

#include "csp_symbol_table.hpp"

#include "auto_tool_switch.hpp"
#include "config_and_stats.hpp"
#include "csp_theme.hpp"
#include "gpu_health.hpp"
#include "panel_space_pan.hpp"
#include "running_file_history.hpp"
#include "ui_turbo_engines.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <dwmapi.h>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>

#pragma comment(lib, "dwmapi.lib")

namespace csp_turbo {

// ============================================================================
// CUSTOM COLLAPSED DOCK ICON RASTERIZER (v3.5.1)
//
// Renders a crisp 4x4-supersampled monochrome vector "CSP Turbo" icon matching
// CSP's native collapsed dock icon style (flat light-gray #C8C8C8 thin-stroke
// line-art with clean outer margin, no dark halo) into CSP's native PWOffscreen
// format 0x21 (RGB+Alpha: 4-byte BGRX color plane + 1-byte straight Alpha plane).
// ============================================================================
inline void rasterize_csp_turbo_icon_rgba(
    uint8_t* rgb_plane,
    int32_t  rgb_stride,
    uint8_t* alpha_plane,
    int32_t  alpha_stride,
    int32_t  w,
    int32_t  h
) noexcept {
    if (!rgb_plane || !alpha_plane || w <= 0 || h <= 0) return;

    auto dist_seg = [](float px, float py, float ax, float ay, float bx, float by) noexcept -> float {
        const float abx = bx - ax;
        const float aby = by - ay;
        const float ab2 = abx * abx + aby * aby;
        float t = 0.0f;
        if (ab2 > 1e-6f) {
            t = ((px - ax) * abx + (py - ay) * aby) / ab2;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
        }
        const float dx = px - (ax + t * abx);
        const float dy = py - (ay + t * aby);
        return std::sqrt(dx * dx + dy * dy);
    };

    // Signed distance to a closed 2D simple polygon (negative inside, positive outside)
    auto sd_poly = [&](float px, float py, const float* vx, const float* vy, int n) noexcept -> float {
        float d2 = 1e9f;
        bool inside = false;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            const float ax = vx[j], ay = vy[j];
            const float bx = vx[i], by = vy[i];
            const float sd = dist_seg(px, py, ax, ay, bx, by);
            if (sd < d2) d2 = sd;
            const bool cond = ((ay > py) != (by > py)) &&
                              (px < (bx - ax) * (py - ay) / (by - ay + 1e-12f) + ax);
            if (cond) inside = !inside;
        }
        return inside ? -d2 : d2;
    };

    // Clean CSP-style flat monochrome icon silhouette:
    //   1. Sleek crisp lightning bolt centered inside the ring
    //   2. Thin open speed-gauge ring (matches CSP's ~1.5px stroke weight at 24px)
    //   3. Subtle short upper-right gauge tick
    static constexpr float kBoltX[6] = {  0.11f, -0.27f,  0.02f, -0.11f,  0.27f, -0.02f };
    static constexpr float kBoltY[6] = { -0.49f,  0.06f,  0.06f,  0.49f, -0.06f, -0.06f };

    auto glyph_sdf = [&](float nx, float ny) noexcept -> float {
        // 1. Crisp centered lightning bolt
        float d = sd_poly(nx, ny, kBoltX, kBoltY, 6);

        // 2. CSP-style crisp open tachometer ring (radius 0.72; >= 1.65px stroke even at 20px so edges stay bold & sharp)
        const float r = std::sqrt(nx * nx + ny * ny);
        const float ang = std::atan2(ny, nx); // [-pi, +pi], +pi/2 is straight down
        constexpr float kR     = 0.72f;
        const float kHalf      = std::max(0.072f, 0.85f * (2.0f / static_cast<float>(std::min(w, h))));
        constexpr float kGapLo = 0.92f;       // ~53 deg (lower-right)
        constexpr float kGapHi = 2.22159265f; // ~127 deg (lower-left)
        float d_arc = 1e9f;
        if (ang < kGapLo || ang > kGapHi) {
            d_arc = std::fabs(r - kR) - kHalf;
        } else {
            const float ex1 = kR * std::cos(kGapLo), ey1 = kR * std::sin(kGapLo);
            const float ex2 = kR * std::cos(kGapHi), ey2 = kR * std::sin(kGapHi);
            const float de1 = std::hypot(nx - ex1, ny - ey1) - kHalf;
            const float de2 = std::hypot(nx - ex2, ny - ey2) - kHalf;
            d_arc = (de1 < de2) ? de1 : de2;
        }
        if (d_arc < d) d = d_arc;

        // 3. Small crisp upper-right speed tick inside the gauge rim
        const float d_tick = dist_seg(nx, ny, 0.41f, -0.41f, 0.54f, -0.54f) - 0.048f;
        if (d_tick < d) d = d_tick;

        return d;
    };

    const float inv_w = 2.0f / static_cast<float>(w);
    const float inv_h = 2.0f / static_cast<float>(h);
    // CSP's dark-theme palette icon renderer applies color inversion (255 - C) to
    // monochrome PWIcons (verified: kIconLum=200 rendered as exact RGB(55,55,55)!).
    // Authoring at kIconLum=64 (#404040) produces crisp #BFBFBF (191) in Dark Mode
    // (matching CSP's native #B2B2B2..#B6B6B6 dock icons/text) AND crisp #404040 in Light Mode!
    constexpr uint8_t kIconLum = 64u;

    for (int32_t y = 0; y < h; ++y) {
        uint8_t* rgb_row = rgb_plane + static_cast<int64_t>(y) * rgb_stride;
        uint8_t* a_row   = alpha_plane + static_cast<int64_t>(y) * alpha_stride;
        for (int32_t x = 0; x < w; ++x) {
            float cov = 0.0f;
            // 4x4 stratified supersampling for sharp anti-aliased edges at 20px, 24px, 40px, 48px
            for (int sy = 0; sy < 4; ++sy) {
                const float ny = (static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f) * inv_h - 1.0f;
                for (int sx = 0; sx < 4; ++sx) {
                    const float nx = (static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f) * inv_w - 1.0f;
                    if (glyph_sdf(nx, ny) <= 0.0f) {
                        cov += 1.0f;
                    }
                }
            }
            cov *= (1.0f / 16.0f);
            const uint8_t a = static_cast<uint8_t>(std::clamp(static_cast<int>(cov * 255.0f + 0.5f), 0, 255));
            if (a == 0) {
                rgb_row[x * 4 + 0] = 0;
                rgb_row[x * 4 + 1] = 0;
                rgb_row[x * 4 + 2] = 0;
                rgb_row[x * 4 + 3] = 0xFF;
                a_row[x] = 0;
            } else {
                rgb_row[x * 4 + 0] = kIconLum;
                rgb_row[x * 4 + 1] = kIconLum;
                rgb_row[x * 4 + 2] = kIconLum;
                rgb_row[x * 4 + 3] = 0xFF;
                a_row[x] = a;
            }
        }
    }
}

// ============================================================================
// NATIVE CSP DOCKABLE TURBO FEATURES PANEL (v3.4.0)
//
// Registers a genuine Planeswalker::PWView palette ("palettekindcspturbo",
// titled "CSP Turbo") inside CSP's native PWDock system & Window menu:
//   - Appears natively under Window -> CSP Turbo (with live checkmark!)
//   - Docks, tabs, collapses to icon strip, floats, and saves inside CSP's
//     workspaces identically to Layer / Navigator / Information palettes!
//   - Embeds our crisp double-buffered live UI as a borderless WS_CHILD HWND
//     inside CSP's enclosing PWWindow (main window when docked, floating
//     PWDockWindow when undocked) with automatic reparenting on dock <-> float.
//   - Toggle anytime via Window -> CSP Turbo, Ctrl+Alt+T, or Preferences button.
//   - Graceful fallback to standalone popup if hot-loaded after startup.
// ============================================================================
class TurboFeaturesPanel {
public:
    using LiveApplyCallbackFn = void(*)(const TurboConfig& new_cfg, const std::vector<ToolAssignmentRule>& new_rules, bool rules_dirty);
    using TriggerHotReloadFn  = void(*)();
    using TriggerRedoRecFn    = void(*)(bool force_picker);
    using QueryRedoStatusFn   = void(*)(wchar_t* out_buf, size_t cap);
    using TriggerTempLoopFn   = void(*)();
    using QueryTempLoopStFn   = void(*)(wchar_t* out_buf, size_t cap);

    static void set_redo_recovery_hooks(TriggerRedoRecFn fn_recover, QueryRedoStatusFn fn_status) noexcept {
        s_on_redo_recover_ = fn_recover;
        s_on_redo_status_  = fn_status;
    }

    using OpenCmdBarMenuFn    = void(*)();
    using QueryCmdBarStatusFn = void(*)(wchar_t* out_buf, size_t cap);

    static void set_temp_loop_hooks(TriggerTempLoopFn fn_toggle, QueryTempLoopStFn fn_status) noexcept {
        s_on_temp_loop_toggle_ = fn_toggle;
        s_on_temp_loop_status_ = fn_status;
    }

    static void set_cmdbar_groups_hooks(OpenCmdBarMenuFn fn_open, QueryCmdBarStatusFn fn_status) noexcept {
        s_on_cmdbar_open_menu_ = fn_open;
        s_on_cmdbar_status_    = fn_status;
    }

    static void set_brush_size_lock_hooks(
        TriggerTempLoopFn fn_toggle,
        TriggerTempLoopFn fn_unlock_all,
        QueryTempLoopStFn fn_status
    ) noexcept {
        s_on_brush_lock_toggle_     = fn_toggle;
        s_on_brush_lock_unlock_all_ = fn_unlock_all;
        s_on_brush_lock_status_     = fn_status;
    }

    static void set_refresh_canvas_hook(TriggerTempLoopFn fn_refresh) noexcept {
        s_on_refresh_canvas_ = fn_refresh;
    }

    static void set_expanded_actions_hooks(
        TriggerTempLoopFn fn_open_studio,
        TriggerTempLoopFn fn_toggle_record,
        TriggerTempLoopFn fn_run_first,
        QueryTempLoopStFn fn_status
    ) noexcept {
        s_on_exp_actions_studio_ = fn_open_studio;
        s_on_exp_actions_record_ = fn_toggle_record;
        s_on_exp_actions_run_    = fn_run_first;
        s_on_exp_actions_status_ = fn_status;
    }

    static void set_expanded_actions_my_list_hook(TriggerTempLoopFn fn_open_my_list) noexcept {
        s_on_exp_actions_my_list_ = fn_open_my_list;
    }

    // v1.0.3 Bug Reports & Logs (static callbacks only: zero TurboFeaturesPanel instance members added)
    using TriggerBugLogSaveFn = void(*)(int window_idx);
    using QueryBugLogButtonFn = void(*)(wchar_t* out_label, size_t cap, bool* out_busy);

    static void set_bug_report_hooks(TriggerBugLogSaveFn fn_save, TriggerTempLoopFn fn_open_dir,
                                     QueryTempLoopStFn fn_status, QueryBugLogButtonFn fn_button) noexcept {
        s_on_bug_log_save_     = fn_save;
        s_on_bug_log_open_dir_ = fn_open_dir;
        s_on_bug_log_status_   = fn_status;
        s_on_bug_log_button_   = fn_button;
    }

    // ---- Bug Reports & Logs test hooks (non-virtual / static: 0 bytes of layout) ----
    struct BugLogTestLayout {
        bool section_present = false, section_open = false, experimental_tag = false, dev_section_present = false;
        bool dropdown_present = false, save_present = false, open_present = false, status_present = false, privacy_present = false;
        bool save_accent = false;
        int  gx = 0, gw = 0;
        RECT section{}, dropdown{}, save{}, open{}, status{}, privacy{};
        std::wstring save_label;
        int  section_index = -1;                 // order among General-tab section headers (0-based)
        std::vector<RECT> interactive;           // every interactive rect inside the Bug Reports & Logs section
    };
    BugLogTestLayout test_bug_log_layout(int panel_w, const TurboConfig* live_cfg) {
        BugLogTestLayout out{};
        live_cfg_ptr_ = live_cfg;
        if (live_cfg) cfg_ = *live_cfg;
        active_tab_ = 2;
        layout_controls(panel_w);
        out.gx = (panel_w < 240) ? 4 : 8;
        out.gw = std::max(120, panel_w - 14 - out.gx * 2);
        int sec_idx = 0;
        bool in_bug = false;
        for (const auto& wg : widgets_) {
            if (is_section_header(wg.id) && wg.kind == WKind::Button) {
                if (wg.id == kWSecGenDev) out.dev_section_present = true;
                in_bug = (wg.id == kWSecBugReport);
                if (in_bug) {
                    out.section_present  = true;
                    out.section          = wg.rc;
                    out.experimental_tag = wg.caveat;
                    out.section_index    = sec_idx;
                    out.section_open     = is_section_open(kWSecBugReport);
                }
                ++sec_idx;
                continue;
            }
            if (!in_bug) continue;
            if (wg.kind == WKind::GroupBox) { in_bug = false; continue; }
            if (wg.id == kWDdBugLogTimeframe) { out.dropdown_present = true; out.dropdown = wg.rc; }
            if (wg.id == kWBtnSaveBugLog)     { out.save_present = true; out.save = wg.rc; out.save_label = wg.text; out.save_accent = wg.accent; }
            if (wg.id == kWBtnOpenBugLogDir)  { out.open_present = true; out.open = wg.rc; }
            if (wg.id == kWLblBugLogStatus)   { out.status_present = true; out.status = wg.rc; }
            if (wg.kind == WKind::SubLabel && wg.text.rfind(L"Usernames,", 0) == 0) { out.privacy_present = true; out.privacy = wg.rc; }
            if (is_interactive_widget(&wg)) out.interactive.push_back(wg.rc);
        }
        return out;
    }
    // ---- Generic checkbox test hook (non-virtual: 0 bytes of layout) ----
    struct CheckboxTestInfo {
        bool present = false, experimental_tag = false, checked = false;
        int  section_id = 0;                     // WidgetId of the section header the checkbox sits under
        RECT rc{};
        std::wstring label;
    };
    CheckboxTestInfo test_checkbox_info(int panel_w, const TurboConfig* live_cfg, int tab, int widget_id) {
        CheckboxTestInfo out{};
        live_cfg_ptr_ = live_cfg;
        if (live_cfg) cfg_ = *live_cfg;
        active_tab_ = tab;
        layout_controls(panel_w);
        int cur_sec = 0;
        for (const auto& wg : widgets_) {
            if (is_section_header(wg.id) && wg.kind == WKind::Button) { cur_sec = static_cast<int>(wg.id); continue; }
            if (wg.kind != WKind::CheckBox || static_cast<int>(wg.id) != widget_id) continue;
            out.present          = true;
            out.experimental_tag = wg.caveat;
            out.section_id       = cur_sec;
            out.rc               = wg.rc;
            out.label            = wg.text;
        }
        out.checked = get_checkbox_value(static_cast<WidgetId>(widget_id));
        return out;
    }
    // ---- GPU / CPU switch test hooks (non-virtual: 0 bytes of layout) ----
    struct GpuSwitchTestInfo {
        bool present = false, gpu_selected = false, cpu_selected = false, experimental_tag = false, hittable = false;
        bool gpu_rows_visible = false;
        std::wstring status;
        RECT gpu{}, cpu{};
        int  first_section_y = 0;
    };
    GpuSwitchTestInfo test_gpu_switch(int panel_w, const TurboConfig* live_cfg) {
        GpuSwitchTestInfo out{};
        live_cfg_ptr_ = live_cfg;
        if (live_cfg) cfg_ = *live_cfg;
        active_tab_ = 1;
        layout_controls(panel_w);
        bool g = false, c = false;
        for (const auto& wg : widgets_) {
            if (wg.id == kWBtnDrawGpu)  { g = true; out.gpu = wg.rc; out.gpu_selected = wg.accent; }
            if (wg.id == kWBtnDrawCpu)  { c = true; out.cpu = wg.rc; out.cpu_selected = wg.accent; }
            if (wg.id == kWLblDrawWith) out.experimental_tag = wg.caveat;
            if (wg.id == kWLblGpuStatus) out.status = wg.text;
            if (wg.id == kWChkExpGpuPlayback || wg.id == kWChkExpGpuTimeline || wg.id == kWChkExpGpuBicubic) out.gpu_rows_visible = true;
            if (out.first_section_y == 0 && is_section_header(wg.id) && wg.kind == WKind::Button) out.first_section_y = wg.rc.top;
        }
        out.present = g && c;
        if (out.present) {
            const Widget* hg = hit_test((out.gpu.left + out.gpu.right) / 2, (out.gpu.top + out.gpu.bottom) / 2, panel_w, 2000);
            out.hittable = hg && hg->id == kWBtnDrawGpu;
            hg = hit_test((out.cpu.left + out.cpu.right) / 2, (out.cpu.top + out.cpu.bottom) / 2, panel_w, 2000);
            out.hittable = out.hittable && hg && hg->id == kWBtnDrawCpu;
        }
        return out;
    }
    void test_set_gpu_rendering(bool gpu) { set_gpu_rendering(gpu); }
    void test_paint_performance_tab(HDC dc, int w, int h, const TurboConfig* live_cfg) {
        (void)test_gpu_switch(w, live_cfg);
        paint_panel(dc, w, h);
    }
    static constexpr uint32_t test_perf_sections_mask() noexcept { return section_mask_bit(kWSecPerfPaint) | section_mask_bit(kWSecPerfPlay); }

    // ---- Tab layout test hook (non-virtual: 0 bytes of layout) ----
    struct TabRectInfo {
        RECT r0{}, r1{}, r2{};
        int  last_layout_w = -1;
        bool all_present   = false;
        bool all_hittable  = false;
    };
    TabRectInfo test_tab_layout(int panel_w, const TurboConfig* live_cfg) {
        live_cfg_ptr_ = live_cfg;
        if (live_cfg) cfg_ = *live_cfg;
        layout_controls(panel_w);
        TabRectInfo out{};
        out.last_layout_w = s_last_layout_w_;
        bool f0 = false, f1 = false, f2 = false;
        for (const auto& wg : widgets_) {
            if (wg.id == kWTabFeatures)     { out.r0 = wg.rc; f0 = true; }
            if (wg.id == kWTabSettings)     { out.r1 = wg.rc; f1 = true; }
            if (wg.id == kWTabExperimental) { out.r2 = wg.rc; f2 = true; }
        }
        out.all_present = f0 && f1 && f2;
        if (out.all_present && panel_w > 0) {
            const Widget* h0 = hit_test((out.r0.left + out.r0.right) / 2, 13, panel_w, 400);
            const Widget* h1 = hit_test((out.r1.left + out.r1.right) / 2, 13, panel_w, 400);
            const Widget* h2 = hit_test((out.r2.left + out.r2.right) / 2, 13, panel_w, 400);
            out.all_hittable = (h0 && h0->id == kWTabFeatures) &&
                               (h1 && h1->id == kWTabSettings) &&
                               (h2 && h2->id == kWTabExperimental);
        }
        return out;
    }
    static int test_last_layout_w() noexcept { return s_last_layout_w_; }
    static int test_scroll_top_y() noexcept  { return s_scroll_top_y_; }

    // Simulates a checkbox click exactly like WM_LBUTTONDOWN does (toggle_checkbox).
    void test_toggle_checkbox(int widget_id) { toggle_checkbox(static_cast<WidgetId>(widget_id)); }
    static constexpr int test_widget_id_disable_alt_menu() noexcept { return kWChkExpDisableAltMenu; }
    static constexpr int test_widget_id_smart_fill_freehand_dam() noexcept { return kWChkSmartFillFreehandDam; }
    static constexpr int test_section_id_smart_fill() noexcept { return kWSecSmartFill; }
    static constexpr int test_widget_id_last_bug_log() noexcept { return kWLblBugLogStatus; }
    static constexpr int test_section_id_gen_hotkeys() noexcept { return kWSecGenHotkeys; }
    // Simulates a click on the section header exactly like WM_LBUTTONDOWN does (XOR of the section bit).
    void test_bug_log_toggle_section() {
        if (auto* e = live_ext_mut()) e->panel_open_sections_mask ^= section_mask_bit(kWSecBugReport);
    }
    static constexpr uint32_t test_bug_log_section_bit() noexcept { return section_mask_bit(kWSecBugReport); }
    // Every pre-existing section keeps its bit; the new one takes bit 20 (read inverted).
    static constexpr bool test_section_bits_unchanged() noexcept {
        for (int id = kWSecSmartFill; id <= kWSecGenDev; ++id) {
            if (section_mask_bit(static_cast<WidgetId>(id)) != (1u << static_cast<uint32_t>(id - kWSecSmartFill))) return false;
            if (section_bit_means_closed(static_cast<WidgetId>(id))) return false;
        }
        return section_mask_bit(kWSecLayerPopup) == (1u << 13u) && section_mask_bit(kWSecCmdBarGroups) == (1u << 14u) &&
               section_mask_bit(kWSecShiftLinePressure) == (1u << 15u) && section_mask_bit(kWSecBrushSizeLock) == (1u << 16u) &&
               section_mask_bit(kWSecVerticalPanelDock) == (1u << 17u) && section_mask_bit(kWSecLayerEye) == (1u << 18u) &&
               section_mask_bit(kWSecHeaderDblTapCollapse) == (1u << 19u) && section_mask_bit(kWSecBugReport) == (1u << 20u) &&
               section_bit_means_closed(kWSecBugReport) && is_section_header(kWSecBugReport) &&
               static_cast<int>(kWSecBugReport) > static_cast<int>(kWChkExpGpuPlaybackCanon3d) &&
               static_cast<int>(kWLblBugLogStatus) == static_cast<int>(kWSecBugReport) + 4;
    }
    std::vector<std::wstring> test_bug_log_dropdown(int& sel) const { return get_dropdown_items(kWDdBugLogTimeframe, sel); }
    void test_bug_log_select(int idx) { set_dropdown_selection(kWDdBugLogTimeframe, idx); }
    static int  test_bug_log_window() noexcept { return s_bug_log_window_; }
    static void test_bug_log_reset_window() noexcept { s_bug_log_window_ = 1; }
    // which: 0 = Save log..., 1 = Open folder (same dispatch the WM_LBUTTONDOWN handler uses)
    static void test_bug_log_click(int which) { dispatch_bug_log_button(which == 0 ? kWBtnSaveBugLog : kWBtnOpenBugLogDir); }

    // Flush panel paint immediately AFTER CSP's host_hwnd finishes ScreenBlit (eliminates edge flicker!)
    void flush_pending_resize_paint(HWND blit_hwnd) noexcept {
        if (!s_pending_resize_paint_.load(std::memory_order_relaxed)) return;
        if (!blit_hwnd || !panel_hwnd_ || !IsWindow(panel_hwnd_)) return;
        if (last_native_host_ == blit_hwnd && s_pending_resize_paint_.exchange(false, std::memory_order_acq_rel)) {
            RedrawWindow(panel_hwnd_, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
        }
    }

    static bool is_capturing_hotkey() noexcept {
        return s_hotkey_capture_target_.load(std::memory_order_acquire) != 0;
    }

    // Intercept next keypress anywhere in CSP while user is recording a shortcut in the panel!
    static bool handle_hotkey_capture_msg(MSG* msg) noexcept {
        const int target = s_hotkey_capture_target_.load(std::memory_order_acquire);
        if (target == 0 || !msg) return false;
        if (msg->message != WM_KEYDOWN && msg->message != WM_SYSKEYDOWN) return false;
        const uint32_t vk = static_cast<uint32_t>(msg->wParam);
        // Ignore pure modifier presses until the user hits the actual key
        if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
            vk == VK_SHIFT   || vk == VK_LSHIFT   || vk == VK_RSHIFT   ||
            vk == VK_MENU    || vk == VK_LMENU    || vk == VK_RMENU    ||
            vk == VK_LWIN    || vk == VK_RWIN) {
            return true;
        }

        TurboFeaturesPanel* self = s_hotkey_capture_panel_.load(std::memory_order_acquire);
        auto finish_refresh = [&]() {
            s_hotkey_capture_target_.store(0, std::memory_order_release);
            if (self && self->panel_hwnd_ && IsWindow(self->panel_hwnd_)) {
                RECT cr{};
                if (GetClientRect(self->panel_hwnd_, &cr) && (cr.right - cr.left) > 0) {
                    const int cw = cr.right - cr.left;
                    const int ch = cr.bottom - cr.top;
                    self->last_wm_size_w_ = cw;
                    if (ch > 0) self->last_wm_size_h_ = ch;
                    self->layout_controls(cw);
                    if (ch > 0) {
                        self->scroll_y_ = std::clamp(self->scroll_y_, 0, std::max(0, self->content_h_ - ch));
                    }
                    self->reposition_edits();
                }
                InvalidateRect(self->panel_hwnd_, nullptr, FALSE);
            }
        };

        if (vk == VK_ESCAPE) {
            finish_refresh();
            return true;
        }

        const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
        const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;

        // Unmodified Backspace/Delete clears Temp Loop hotkey (or resets Redo/Refresh hotkey)
        if (!ctrl && !shift && !alt && (vk == VK_BACK || vk == VK_DELETE)) {
            if (self) {
                if (auto* e = self->live_ext_mut()) {
                    if (target == 1) wcsncpy_s(e->redo_recovery_hotkey, L"Ctrl+Shift+Alt+Z", _TRUNCATE);
                    else if (target == 2) e->temp_loop_hotkey[0] = L'\0';
                    else if (target == 3) e->refresh_canvas_hotkey[0] = L'\0';
                    else if (target == 4) e->turbo_toggle_hotkey[0] = L'\0';
                    else if (target == 5) e->cmdbar_group_next_hotkey[0] = L'\0';
                    else if (target == 6) e->cmdbar_group_menu_hotkey[0] = L'\0';
                    else if (target == 7) e->brush_size_lock_hotkey[0] = L'\0';
                    self->commit_live(false);
                }
            }
            finish_refresh();
            return true;
        }

        // Format valid key name matching parse_redo_hotkey()
        wchar_t key_name[24]{};
        if (vk >= 'A' && vk <= 'Z') {
            key_name[0] = static_cast<wchar_t>(vk);
        } else if (vk >= '0' && vk <= '9') {
            key_name[0] = static_cast<wchar_t>(vk);
        } else if (vk >= VK_F1 && vk <= VK_F24) {
            std::swprintf(key_name, 24, L"F%u", vk - VK_F1 + 1u);
        } else if (vk == VK_INSERT) {
            wcscpy_s(key_name, L"Insert");
        } else if (vk == VK_HOME) {
            wcscpy_s(key_name, L"Home");
        } else if (vk == VK_END) {
            wcscpy_s(key_name, L"End");
        } else if (vk == VK_PRIOR) {
            wcscpy_s(key_name, L"PgUp");
        } else if (vk == VK_NEXT) {
            wcscpy_s(key_name, L"PgDn");
        } else if (vk == VK_BACK) {
            wcscpy_s(key_name, L"Backspace");
        } else {
            return true; // unsupported key; keep listening until valid key or Esc
        }

        std::wstring combo;
        if (ctrl)  combo += L"Ctrl+";
        if (shift) combo += L"Shift+";
        if (alt)   combo += L"Alt+";
        combo += key_name;

        if (self) {
            if (auto* e = self->live_ext_mut()) {
                if (target == 1) {
                    wcsncpy_s(e->redo_recovery_hotkey, combo.c_str(), _TRUNCATE);
                } else if (target == 2) {
                    wcsncpy_s(e->temp_loop_hotkey, combo.c_str(), _TRUNCATE);
                } else if (target == 3) {
                    wcsncpy_s(e->refresh_canvas_hotkey, combo.c_str(), _TRUNCATE);
                } else if (target == 4) {
                    wcsncpy_s(e->turbo_toggle_hotkey, combo.c_str(), _TRUNCATE);
                } else if (target == 5) {
                    wcsncpy_s(e->cmdbar_group_next_hotkey, combo.c_str(), _TRUNCATE);
                } else if (target == 6) {
                    wcsncpy_s(e->cmdbar_group_menu_hotkey, combo.c_str(), _TRUNCATE);
                } else if (target == 7) {
                    wcsncpy_s(e->brush_size_lock_hotkey, combo.c_str(), _TRUNCATE);
                }
                self->commit_live(false);
            }
        }
        finish_refresh();
        return true;
    }

    void set_hot_reload_callback(TriggerHotReloadFn fn) noexcept { on_trigger_hot_reload_ = fn; }

    struct PWSize {
        int32_t w;
        int32_t h;
    };

    void init(
        uint8_t*                  exe_base,
        AutoToolSwitcher*         tool_switcher,
        RunningFileHistoryEngine* history_engine,
        LiveApplyCallbackFn       on_live_apply,
        const TurboConfig*        live_cfg_ptr = nullptr
    ) noexcept {
        exe_base_       = exe_base;
        tool_switcher_  = tool_switcher;
        history_engine_ = history_engine;
        on_live_apply_  = on_live_apply;
        live_cfg_ptr_   = live_cfg_ptr;
        s_instance_     = this;

        if (exe_base) {
            rebind_symbols_from_table();
        }
    }

    // Re-binds all CSP internal helper pointers from the active generation's CspSymbolTable.
    // Called from BOTH init() AND hot_upgrade_wndproc() so a live Hot-Reload fixes stale Gen-0 helpers!
    void rebind_symbols_from_table() noexcept {
        if (!exe_base_) return;
        // Resolved via CspSymbolTable + runtime MSVC RTTI (zero hardcoded per-version RVAs!)
        fn_pwstr_ctor_    = g_sym_table.helper_fn<PWStrCtorFn>("PWString::CtorAscii");
        fn_pwstr_dtor_    = g_sym_table.helper_fn<PWStrDtorFn>("PWString::Dtor");
        fn_sp_dtor_       = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
        fn_evtid_reg_     = g_sym_table.helper_fn<EvtIdRegFn>("EvtId::Register");
        fn_evtid_get_     = g_sym_table.helper_fn<EvtIdGetFn>("EvtId::Get");
        fn_reg_palette_   = g_sym_table.helper_fn<DockRegPaletteFn>("DockWindowManager::RegisterPalette");
        fn_reg_bubble_    = g_sym_table.helper_fn<DockRegBubbleFn>("DockWindowManager::RegBubble");
        fn_set_pal_vis_   = g_sym_table.helper_fn<DockSetPalVisFn>("DockWindowManager::SetPalVis");
        fn_cmd_dispatch_  = g_sym_table.helper_fn<CmdDispatchFn>("Cmd::Dispatch");
        fn_menu_get_      = g_sym_table.helper_fn<MenuGetFn>("PWMenuMgr::GetMenu");
        fn_menu_find_     = g_sym_table.helper_fn<MenuFindItemFn>("PWMenu::FindItem");
        fn_menu_find_evt_ = g_sym_table.helper_fn<MenuFindEvtFn>("PWMenu::FindItemByEventId");
        fn_menu_find_idx_ = g_sym_table.helper_fn<MenuFindIdxFn>("PWMenu::FindIdx");
        fn_item_submenu_  = g_sym_table.helper_fn<MenuItemSubMenuFn>("PWMenuItem::GetSubMenu");
        fn_item_create_   = g_sym_table.helper_fn<MenuItemCreateFn>("PWMenuItem::Create");
        fn_menu_add_item_ = g_sym_table.helper_fn<MenuAddItemFn>("PWMenu::AddItem");
        fn_set_menumgr_   = g_sym_table.helper_fn<SetMenuMgrFn>("PWApplication::SetMenuMgr");
        fn_view_create_   = g_sym_table.helper_fn<PWViewCreateFn>("PWView::Create");
        fn_view_get_win_  = g_sym_table.helper_fn<PWViewGetWinFn>("PWView::GetRootView");
        fn_view_loc_rect_ = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
        fn_view_conv_win_ = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");
        fn_view_is_vis_   = g_sym_table.helper_fn<PWViewIsVisFn>("PWView::IsTreeVisible");
        base_view_vtable_ = g_sym_table.vtable_ptr("PWView");

        // Native PWOffscreen + PWIcon creation ABIs for collapsed dock strip icon
        fn_off_create_    = g_sym_table.helper_fn<PWOffCreateFn>("PWOffscreen::Create");
        fn_off_init_      = g_sym_table.helper_fn<PWOffInitRgbaFn>("PWOffscreen::InitRgba");
        fn_mark_dirty_    = g_sym_table.helper_fn<PWOffMarkDirtyFn>("PWOffscreen::MarkAllDirty");
        fn_acc_ctor_      = g_sym_table.helper_fn<TileAccCtorFn>("TileAcc::Ctor");
        fn_acc_dtor_      = g_sym_table.helper_fn<TileAccDtorFn>("TileAcc::Dtor");
        fn_acc_lock_      = g_sym_table.helper_fn<TileAccLockFn>("TileAcc::LockRect");
        fn_acc_move_      = g_sym_table.helper_fn<TileAccMoveFn>("TileAcc::Seek");
        fn_acc_rgb_       = [](void* acc) -> uint8_t* { return *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(acc) + 0x60); };
        fn_acc_alpha_     = [](void* acc) -> uint8_t* { return *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(acc) + 0x58); };
        fn_acc_rstr_      = [](void* acc) -> int32_t  { return *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(acc) + 0x98); };
        fn_acc_astr_      = [](void* acc) -> int32_t  { return *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(acc) + 0xA0); };
        fn_icon_entry_    = g_sym_table.helper_fn<PWIconEntryCtorFn>("PWIconEntry::Ctor");
        fn_icon_create_   = g_sym_table.helper_fn<PWIconCreateFn>("PWIcon::Create");
    }

    bool is_native_registered() const noexcept { return native_registered_; }
    HWND panel_hwnd() const noexcept { return panel_hwnd_; }

    void sync_from_live_cfg() noexcept {
        if (!live_cfg_ptr_) return;
        // The GPU rows and the status line follow the state, which also changes without a click (automatic switch).
        static uint32_t s_gpu_ui_state = UINT32_MAX;
        const uint32_t gpu_ui_state = (gpu_rendering_allowed(live_ext()) ? 1u : 0u) | (live_ext().gpu_rendering != 0 ? 2u : 0u) |
                                      (static_cast<uint32_t>(GpuHealth::get().reason()) << 2);
        const bool changed = (cfg_.enabled != live_cfg_ptr_->enabled) || gpu_ui_state != s_gpu_ui_state;
        s_gpu_ui_state = gpu_ui_state;
        cfg_.enabled = live_cfg_ptr_->enabled;
        if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
            if (changed) {
                RECT cr{};
                if (GetClientRect(panel_hwnd_, &cr) && (cr.right - cr.left) > 0 && (cr.bottom - cr.top) > 0) {
                    const int cw = cr.right - cr.left;
                    const int ch = cr.bottom - cr.top;
                    last_wm_size_w_ = cw;
                    last_wm_size_h_ = ch;
                    layout_controls(cw);
                    scroll_y_ = std::clamp(scroll_y_, 0, std::max(0, content_h_ - ch));
                    reposition_edits();
                }
            }
            InvalidateRect(panel_hwnd_, nullptr, FALSE);
        }
    }

    // ABI-safe access to v3.5.28+ TurboConfigExt inside PaddedTurboConfig::abi_pad
    // (keeps TurboFeaturesPanel member offsets 100% bit-identical to Gen 0 forever!)
    TurboConfigExt* live_ext_mut() const noexcept {
        if (!live_cfg_ptr_) return nullptr;
        auto* p = turbo_config_ext_ptr(const_cast<TurboConfig*>(live_cfg_ptr_));
        if (p && p->magic == kTurboConfigExtMagic) return p;
        return nullptr;
    }
    const TurboConfigExt& live_ext() const noexcept {
        static const TurboConfigExt kDefaultExt{};
        if (auto* p = live_ext_mut()) return *p;
        return kDefaultExt;
    }
    uint32_t reg_diag_flags() const noexcept { return reg_diag_flags_; }
    // Test hook (non-virtual, 0 bytes of layout): true if the retired Loop Range "Toggle button" location dropdown still has items.
    bool test_exposes_temp_loop_btn_loc_dropdown() const {
        int sel = 0;
        return !get_dropdown_items(kWDdTempLoopBtnLocRetired_, sel).empty();
    }
    int32_t  window_menu_insert_idx() const noexcept { return win_menu_insert_idx_; }
    int32_t  window_menu_total_count() const noexcept { return win_menu_total_count_; }

    // Called from URApp_ApplyWorkspace (0x140317920) pre-hook on first startup!
    // Registers our native PWView palette in URApplication+0x528 and Window menu (0xD015C)
    // right before CSP restores workspace docks and creates native PWDockPaletteControllers.
    bool register_native_palette_before_workspace(void* ur_app, const TurboConfig& current_cfg) noexcept {
        if (native_registered_ || !ur_app || !exe_base_) return native_registered_;
        if (!fn_pwstr_ctor_ || !fn_pwstr_dtor_ || !fn_sp_dtor_ || !fn_evtid_reg_ ||
            !fn_evtid_get_ || !fn_reg_palette_ || !fn_view_create_ || !base_view_vtable_) {
            return false;
        }
        cfg_ = current_cfg;
        return register_native_palette_seh(ur_app);
    }

    // Called once right after the first URApp_ApplyWorkspace returns.
    void on_after_first_workspace_applied(const TurboConfig& current_cfg) noexcept {
        cfg_ = current_cfg;
        if (native_registered_ && current_cfg.features_panel_open_on_start &&
            fn_set_pal_vis_ && evt_show_id_ != 0) {
            __try {
                fn_set_pal_vis_(evt_show_id_, 1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (native_registered_ && native_view_ptr_) {
            sync_native_view_host(native_view_ptr_);
        }
    }

    // v3.5.17: Called from detour_show_window_inner when CSP shows host/main/floating windows
    // on startup! Fixes docked/floating CSP Turbo palette staying blank on launch until resized
    // or re-shown (during ApplyWorkspace, host_hwnd was still hidden so panel_hwnd_ wasn't created yet).
    void sync_if_native_ready() noexcept {
        if (!native_registered_ || shutting_down_ || !native_view_ptr_) return;
        if (panel_hwnd_ && IsWindow(panel_hwnd_) && IsWindowVisible(panel_hwnd_)) return;
        sync_native_view_host(native_view_ptr_);
    }

    template <typename Fn>
    static void invoke_u32_pod_seh(Fn fn, uint32_t a) noexcept {
        if (!fn) return;
        __try {
            fn(a);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    template <typename Fn>
    static void invoke_u32_i32_pod_seh(Fn fn, uint32_t a, int32_t b) noexcept {
        if (!fn) return;
        __try {
            fn(a, b);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void toggle(HWND owner_hwnd, const TurboConfig& current_cfg) noexcept {
        try {
            refresh_live_state(current_cfg);
            if (native_registered_ && fn_cmd_dispatch_ && evt_show_id_ != 0) {
                invoke_u32_pod_seh(fn_cmd_dispatch_, evt_show_id_);
                if (native_view_ptr_) sync_native_view_host(native_view_ptr_);
                return;
            }
            // Fallback standalone mode (if hot-loaded mid-session after startup)
            if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
                if (IsWindowVisible(panel_hwnd_)) {
                    close_dropdown_popup();
                    ShowWindow(panel_hwnd_, SW_HIDE);
                } else {
                    show(owner_hwnd, current_cfg);
                }
                return;
            }
            show(owner_hwnd, current_cfg);
        } catch (...) {}
    }

    void show(HWND owner_hwnd, const TurboConfig& current_cfg) noexcept {
        try {
            if (owner_hwnd && IsWindow(owner_hwnd)) {
                owner_hwnd_ = owner_hwnd;
            }
            refresh_live_state(current_cfg);
            if (native_registered_ && fn_set_pal_vis_ && evt_show_id_ != 0) {
                invoke_u32_i32_pod_seh(fn_set_pal_vis_, evt_show_id_, 1);
                if (native_view_ptr_) sync_native_view_host(native_view_ptr_);
                return;
            }
            dock_mode_ = static_cast<int>(std::min<uint32_t>(cfg_.features_panel_dock, 2u));

            if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) {
                create_panel_window();
            } else {
                sync_edits_from_cfg();
                RECT cr{};
                GetClientRect(panel_hwnd_, &cr);
                layout_controls(std::max(120, static_cast<int>(cr.right - cr.left)));
                reposition_edits();
            }
            if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
                apply_dock_geometry(true);
                ShowWindow(panel_hwnd_, SW_SHOWNOACTIVATE);
                SetWindowPos(panel_hwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                InvalidateRect(panel_hwnd_, nullptr, FALSE);
            }
        } catch (...) {}
    }

    void hide() noexcept {
        close_dropdown_popup();
        if (native_registered_ && fn_set_pal_vis_ && evt_show_id_ != 0) {
            __try {
                fn_set_pal_vis_(evt_show_id_, 0);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
            ShowWindow(panel_hwnd_, SW_HIDE);
        }
    }

    bool is_visible() const noexcept {
        return panel_hwnd_ && IsWindow(panel_hwnd_) && IsWindowVisible(panel_hwnd_);
    }

    // v3.5.16: Used by PreTranslateMessage (0x141B1F9A0) hook so typing in any Turbo panel
    // EDIT box never triggers CSP global shortcuts (B/E/P/Space/etc.)!
    bool is_child_edit_hwnd(HWND h) const noexcept {
        if (!h || !panel_hwnd_ || !IsWindow(panel_hwnd_)) return false;
        return (GetParent(h) == panel_hwnd_) && (GetDlgCtrlID(h) >= kEdtRuleNamePat && GetDlgCtrlID(h) <= kEdtRotDtapPx);
    }

    void return_focus_to_host() const noexcept {
        if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) return;
        HWND host = GetParent(panel_hwnd_);
        if (host && IsWindow(host)) {
            SetFocus(host);
        }
    }

    void upgrade_native_view_vtable_seh() noexcept {
        if (!native_registered_ || !native_view_ptr_ || !base_view_vtable_) return;
        __try {
            if (!s_custom_vtable_) {
                std::memcpy(s_custom_vtable_storage_, base_view_vtable_ - 1,
                            (1 + kPWViewVtableSlots) * sizeof(void*));
                s_custom_vtable_      = &s_custom_vtable_storage_[1];
                s_orig_view_dtor_     = reinterpret_cast<ViewDtorFn>(s_custom_vtable_[1]);
                s_orig_view_set_rect_ = reinterpret_cast<ViewSetRectFn>(s_custom_vtable_[8]);
                s_orig_view_on_draw_  = reinterpret_cast<ViewOnDrawFn>(s_custom_vtable_[42]);
                s_orig_view_on_vis_   = reinterpret_cast<ViewOnVisFn>(s_custom_vtable_[78]);
                s_custom_vtable_[1]   = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_dtor);
                s_custom_vtable_[8]   = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_set_rect);
                s_custom_vtable_[42]  = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_on_draw);
                s_custom_vtable_[78]  = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_on_vis);
            }
            *reinterpret_cast<void***>(native_view_ptr_) = s_custom_vtable_;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    // v3.5.14 / v3.5.42: Live hot-upgrade of BOTH the Gen 0 PWView vtable AND panel HWND WndProc!
    // Keeps TurboFeaturesPanel member layout 100% identical to Gen 0 (zero ABI change).
    void hot_upgrade_wndproc(
        const TurboConfig*  live_cfg,
        LiveApplyCallbackFn on_live_apply,
        TriggerHotReloadFn  on_trigger_hot_reload
    ) noexcept {
        s_instance_ = this;
        if (live_cfg) {
            live_cfg_ptr_ = live_cfg;
            cfg_          = *live_cfg;
        }
        if (on_live_apply)         on_live_apply_         = on_live_apply;
        if (on_trigger_hot_reload) on_trigger_hot_reload_ = on_trigger_hot_reload;
        // Refresh all helper function pointers from the new generation's CspSymbolTable!
        rebind_symbols_from_table();
        // Rebind native_view_ptr_'s PWView vtable to THIS generation so docking/undocking/resizing
        // never falls back to Gen 0's old layout, old theme, or old vfn_view_on_draw!
        upgrade_native_view_vtable_seh();
        if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) {
            sync_if_native_ready();
            if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) return;
        }

        close_dropdown_popup();
        // Clear CS_HREDRAW | CS_VREDRAW so resizing never flashes/erases before our atomic double-buffered BitBlt!
        const ULONG_PTR cls_style = GetClassLongPtrW(panel_hwnd_, GCL_STYLE);
        if ((cls_style & (CS_HREDRAW | CS_VREDRAW)) != 0) {
            SetClassLongPtrW(panel_hwnd_, GCL_STYLE, static_cast<LONG_PTR>(cls_style & ~(CS_HREDRAW | CS_VREDRAW)));
        }
        for (auto& c : edit_cache_) c = {};
        for (auto& c : s_edit_cache_tail_) c = {};
        refresh_theme_if_changed(true, false);
        sync_edits_from_cfg();

        RECT cr{};
        GetClientRect(panel_hwnd_, &cr);
        const int w = cr.right - cr.left;
        const int h = cr.bottom - cr.top;
        s_last_layout_w_ = -1;
        if (w > 0 && h > 0) {
            last_wm_size_w_ = w;
            last_wm_size_h_ = h;
            layout_controls(w);
            const int max_s = std::max(0, content_h_ - h);
            scroll_y_ = std::clamp(scroll_y_, 0, max_s);
            reposition_edits();
        }
        // Switch WndProc LAST after all layout/state prep succeeded cleanly!
        SetWindowLongPtrW(panel_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TurboFeaturesPanel::panel_wnd_proc));
        if (w > 0 && h > 0) {
            RedrawWindow(panel_hwnd_, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        }
    }

    // Returns true + exact client-relative rect of our visible docked panel when `target_hwnd`
    // is its direct parent, so ScreenBlit (0x141B443A0) can ExcludeClipRect ONLY our panel rect
    // WITHOUT ever modifying CSP main_hwnd's GWL_STYLE (adding WS_CLIPCHILDREN to main_hwnd
    // broke CSP's canvas pan/draw painting + triggered nvoglv64!).
    bool get_docked_clip_rect(HWND target_hwnd, RECT& out_rc) const noexcept {
        if (!target_hwnd || !panel_hwnd_ || !IsWindow(panel_hwnd_) || !IsWindowVisible(panel_hwnd_)) {
            return false;
        }
        if (GetParent(panel_hwnd_) != target_hwnd) return false;
        RECT wr{};
        if (!GetWindowRect(panel_hwnd_, &wr)) return false;
        POINT pts[2] = { { wr.left, wr.top }, { wr.right, wr.bottom } };
        MapWindowPoints(nullptr, target_hwnd, pts, 2);
        if (pts[1].x <= pts[0].x || pts[1].y <= pts[0].y) return false;
        out_rc = { pts[0].x, pts[0].y, pts[1].x, pts[1].y };
        return true;
    }

    void shutdown() noexcept {
        shutting_down_ = true;
        native_view_ptr_ = nullptr;
        close_dropdown_popup();
        if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
            KillTimer(panel_hwnd_, kDockTrackTimerId);
            DestroyWindow(panel_hwnd_);
        }
        panel_hwnd_ = nullptr;
        destroy_backbuffer();
        if (edit_brush_)    { DeleteObject(edit_brush_);    edit_brush_    = nullptr; }
        if (br_bg_)         { DeleteObject(br_bg_);         br_bg_         = nullptr; }
        if (br_ctrl_fill_)  { DeleteObject(br_ctrl_fill_);  br_ctrl_fill_  = nullptr; }
        if (br_ctrl_hover_) { DeleteObject(br_ctrl_hover_); br_ctrl_hover_ = nullptr; }
        if (br_accent_)     { DeleteObject(br_accent_);     br_accent_     = nullptr; }
        if (br_accent_hov_) { DeleteObject(br_accent_hov_); br_accent_hov_ = nullptr; }
        if (br_list_bg_)    { DeleteObject(br_list_bg_);    br_list_bg_    = nullptr; }
        if (br_list_alt_)   { DeleteObject(br_list_alt_);   br_list_alt_   = nullptr; }
        if (br_list_sel_)   { DeleteObject(br_list_sel_);   br_list_sel_   = nullptr; }
        if (br_sb_track_)   { DeleteObject(br_sb_track_);   br_sb_track_   = nullptr; }
        if (br_sb_thumb_)   { DeleteObject(br_sb_thumb_);   br_sb_thumb_   = nullptr; }
        if (br_sb_hover_)   { DeleteObject(br_sb_hover_);   br_sb_hover_   = nullptr; }
        if (pen_group_)     { DeleteObject(pen_group_);     pen_group_     = nullptr; }
        if (pen_ctrl_)      { DeleteObject(pen_ctrl_);      pen_ctrl_      = nullptr; }
        if (pen_accent_)    { DeleteObject(pen_accent_);    pen_accent_    = nullptr; }
        if (pen_check_)     { DeleteObject(pen_check_);     pen_check_     = nullptr; }
        if (pen_arrow_)     { DeleteObject(pen_arrow_);     pen_arrow_     = nullptr; }
        if (ui_font_)       { DeleteObject(ui_font_);       ui_font_       = nullptr; }
        if (sub_font_)      { DeleteObject(sub_font_);      sub_font_      = nullptr; }
    }

private:
    static constexpr UINT_PTR kDockTrackTimerId = 9401;
    static constexpr size_t   kPWViewVtableSlots = 118;

    using PWStrCtorFn       = void(__fastcall*)(void* pwstr, const char* utf8);
    using PWStrDtorFn       = void(__fastcall*)(void* pwstr);
    using SpDtorFn          = void(__fastcall*)(BoostSharedPtr* sp);
    using EvtIdRegFn        = void*(__fastcall*)(void* evtid, const char* guid, const char* name, int32_t kind);
    using EvtIdGetFn        = uint32_t(__fastcall*)(void* evtid);
    using DockRegPaletteFn  = void(__fastcall*)(
        void* dock_mgr,
        const void* pwstr_key,
        BoostSharedPtr* view_byval,
        const void* pwstr_title,
        BoostSharedPtr* icon_norm_byval,
        BoostSharedPtr* icon_small_byval,
        uint32_t evt_show_id,
        uint32_t zero_a,
        uint16_t shortcut_code,
        uint32_t evt_bubble_id,
        uint32_t zero_b,
        uint16_t zero_c,
        uint32_t flags,
        const PWSize* init_size,
        const PWSize* min_size,
        const PWSize* max_size,
        int32_t dock_pref1,
        int32_t dock_pref2
    );
    using DockRegBubbleFn   = void(__fastcall*)(const void* pwstr_key, uint32_t bubble_evt_id);
    using DockSetPalVisFn   = void(__fastcall*)(uint32_t show_evt_id, int32_t want_visible);
    using CmdDispatchFn     = void(__fastcall*)(uint32_t evt_id);
    using MenuGetFn         = BoostSharedPtr*(__fastcall*)(void* menu_mgr, BoostSharedPtr* out_sp, int32_t menu_id);
    using MenuFindItemFn    = BoostSharedPtr*(__fastcall*)(void* menu, BoostSharedPtr* out_sp, uint32_t item_id);
    using MenuFindEvtFn     = BoostSharedPtr*(__fastcall*)(void* menu, BoostSharedPtr* out_sp, uint32_t evt_id);
    using MenuFindIdxFn     = int32_t(__fastcall*)(void* menu, int32_t* out_idx, uint32_t item_id);
    using MenuItemSubMenuFn = BoostSharedPtr*(__fastcall*)(void* menu_item, BoostSharedPtr* out_sp);
    using MenuItemCreateFn  = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp, uint32_t item_id, const void* pwstr_title, uint32_t evt_id);
    using MenuAddItemFn     = void(__fastcall*)(void* menu, BoostSharedPtr* item_byval);
    using SetMenuMgrFn      = void(__fastcall*)(void* ur_app, BoostSharedPtr* menu_mgr_byval);
    using PWViewCreateFn    = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp);
    using PWViewGetWinFn    = BoostSharedPtr*(__fastcall*)(void* view, BoostSharedPtr* out_win_sp);
    using PWViewLocRectFn   = int32_t*(__fastcall*)(void* view, int32_t out_rect[4]);
    using PWViewConvWinFn   = int32_t*(__fastcall*)(void* view, int32_t out_rect[4], const int32_t in_rect[4]);
    using PWViewIsVisFn     = int32_t(__fastcall*)(const void* view);

    // Verified PWOffscreen + PWIcon ABIs (v3.5.0)
    struct PWIconEntry {
        BoostSharedPtr off_sp;
        int32_t        rect[4];
    };
    static_assert(sizeof(PWIconEntry) == 32, "PWIconEntry must be 32 bytes");
    struct PWIconEntryVec {
        PWIconEntry* begin;
        PWIconEntry* end;
        PWIconEntry* cap;
    };
    using PWOffCreateFn     = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp);
    using PWOffInitRgbaFn   = void(__fastcall*)(void* offscreen, int32_t w, int32_t h, int32_t bpc_bytes);
    using PWOffMarkDirtyFn  = void(__fastcall*)(void* offscreen);
    using TileAccCtorFn     = void*(__fastcall*)(void* acc_buf, void* offscreen);
    using TileAccDtorFn     = void(__fastcall*)(void* acc_buf);
    using TileAccLockFn     = int32_t(__fastcall*)(void* acc_buf, int32_t write_mode, const int32_t rect[4]);
    using TileAccMoveFn     = int32_t(__fastcall*)(void* acc_buf, int32_t x, int32_t y);
    using TileAccPtrFn      = uint8_t*(__fastcall*)(void* acc_buf);
    using TileAccIntFn      = int32_t(__fastcall*)(void* acc_buf);
    using PWIconEntryCtorFn = void*(__fastcall*)(PWIconEntry* out_entry, BoostSharedPtr* off_sp_byval);
    using PWIconCreateFn    = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_icon_sp, int32_t logical_w, int32_t logical_h, const PWIconEntryVec* vec);

    using ViewDtorFn        = void*(__fastcall*)(void* self, uint32_t flags);
    using ViewSetRectFn     = void(__fastcall*)(void* self, const void* rect);
    using ViewOnDrawFn      = void(__fastcall*)(void* self, void* ctx, const void* rect);
    using ViewOnVisFn       = void(__fastcall*)(void* self);

    static inline TurboFeaturesPanel* s_instance_ = nullptr;
    static inline alignas(8) uint8_t  s_evt_show_buf_[0x28]{};
    static inline alignas(8) uint8_t  s_evt_bubble_buf_[0x28]{};
    static inline void*               s_custom_vtable_storage_[1 + kPWViewVtableSlots]{};
    static inline void**              s_custom_vtable_ = nullptr;
    static inline ViewDtorFn          s_orig_view_dtor_     = nullptr;
    static inline ViewSetRectFn       s_orig_view_set_rect_ = nullptr;
    static inline ViewOnDrawFn        s_orig_view_on_draw_  = nullptr;
    static inline ViewOnVisFn         s_orig_view_on_vis_   = nullptr;

    static void* __fastcall vfn_view_dtor(void* self, uint32_t flags) {
        if (s_instance_ && s_instance_->native_view_ptr_ == self) {
            s_instance_->native_view_ptr_ = nullptr;
            s_instance_->close_dropdown_popup();
            if (s_instance_->panel_hwnd_ && IsWindow(s_instance_->panel_hwnd_)) {
                KillTimer(s_instance_->panel_hwnd_, kDockTrackTimerId);
                DestroyWindow(s_instance_->panel_hwnd_);
                s_instance_->panel_hwnd_ = nullptr;
            }
        }
        return s_orig_view_dtor_ ? s_orig_view_dtor_(self, flags) : self;
    }

    static void __fastcall vfn_view_set_rect(void* self, const void* rect) {
        if (s_orig_view_set_rect_) s_orig_view_set_rect_(self, rect);
        if (s_instance_ && !s_instance_->shutting_down_ && s_instance_->native_view_ptr_ == self) {
            s_instance_->sync_native_view_host(self);
        }
    }

    static void __fastcall vfn_view_on_draw(void* self, void* ctx, const void* rect) {
        if (s_orig_view_on_draw_) s_orig_view_on_draw_(self, ctx, rect);
        if (s_instance_ && !s_instance_->shutting_down_ && s_instance_->native_view_ptr_ == self) {
            // Fast path: once created, visible, and parented to the active dock host,
            // ScopedDockedPanelClip already protects our rect during ScreenBlit — avoid redundant
            // InvalidateRect spam on every host frame during drag/resize (eliminates frame flicker!).
            HWND ph = s_instance_->panel_hwnd_;
            if (ph && IsWindow(ph) && IsWindowVisible(ph) &&
                s_instance_->last_native_host_ && GetParent(ph) == s_instance_->last_native_host_) {
                // If host moved while/after being partially off-screen, force child repaint so newly exposed area updates!
                static bool s_was_offscreen = false;
                static RECT s_last_host_wr{};
                RECT hwr{};
                if (GetWindowRect(s_instance_->last_native_host_, &hwr)) {
                    const bool now_off = is_rect_partially_offscreen(hwr);
                    const bool moved   = (hwr.left != s_last_host_wr.left || hwr.top != s_last_host_wr.top ||
                                          hwr.right != s_last_host_wr.right || hwr.bottom != s_last_host_wr.bottom);
                    if ((s_was_offscreen || now_off) && moved) {
                        RedrawWindow(ph, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
                    }
                    s_was_offscreen = now_off;
                    s_last_host_wr  = hwr;
                }
                return;
            }
            s_instance_->sync_native_view_host(self);
        }
    }

    static void __fastcall vfn_view_on_vis(void* self) {
        if (s_orig_view_on_vis_) s_orig_view_on_vis_(self);
        if (s_instance_ && !s_instance_->shutting_down_ && s_instance_->native_view_ptr_ == self) {
            s_instance_->sync_native_view_host(self);
        }
    }

    // NOTE (v3.4.6): NEVER set WS_CLIPCHILDREN / WS_CLIPSIBLINGS on CSP's host_hwnd!
    // Verified in CLIPStudioPaint.exe (0x141B43651..0x141B436DB & 0x141B4445B..0x141B44673):
    // CSP intentionally omits WS_CLIPCHILDREN on main_hwnd and clips child controls manually
    // inside ScreenBlitOffscreenToHDC (0x141B443A0). Mutating main_hwnd's GWL_STYLE froze
    // canvas pan/draw updates even with [Turbo OFF]! Instead, detour_screen_blit excludes
    // ONLY our panel's exact rect via ExcludeClipRect (SaveDC/RestoreDC).

    void ensure_tools_loaded(bool force_refresh) {
        if (!tool_switcher_) return;
        if (tools_loaded_ && !force_refresh) return;
        avail_tools_ = tool_switcher_->enumerate_subtools();
        std::sort(avail_tools_.begin(), avail_tools_.end(), [](const SubToolEntry& a, const SubToolEntry& b) {
            return a.display_label < b.display_label;
        });
        tools_loaded_ = true;
        select_active_tool_index();
    }

    void refresh_live_state(const TurboConfig& current_cfg) {
        cfg_   = current_cfg;
        rules_ = tool_switcher_ ? tool_switcher_->get_rules() : std::vector<ToolAssignmentRule>{};
        if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
            sync_edits_from_cfg();
            InvalidateRect(panel_hwnd_, nullptr, FALSE);
        }
    }

    BoostSharedPtr build_turbo_offscreen_seh(int32_t w, int32_t h) const noexcept {
        BoostSharedPtr out_sp{ nullptr, nullptr };
        if (!fn_off_create_ || !fn_off_init_ || !fn_acc_ctor_ || !fn_acc_dtor_ ||
            !fn_acc_lock_ || !fn_acc_move_ || !fn_acc_rgb_ || !fn_acc_alpha_ ||
            !fn_acc_rstr_ || !fn_acc_astr_ || !fn_sp_dtor_) {
            return out_sp;
        }
        __try {
            fn_off_create_(&out_sp);
            if (!out_sp.ptr) return out_sp;

            fn_off_init_(out_sp.ptr, w, h, 1);

            alignas(16) uint8_t acc[0x180]{};
            fn_acc_ctor_(acc, out_sp.ptr);
            const int32_t rect[4] = { 0, 0, w, h };
            bool ok = false;
            if (fn_acc_lock_(acc, 1 /* write */, rect) != 0 && fn_acc_move_(acc, 0, 0) != 0) {
                uint8_t*      rgb   = fn_acc_rgb_(acc);
                uint8_t*      alpha = fn_acc_alpha_(acc);
                const int32_t rstr  = fn_acc_rstr_(acc);
                const int32_t astr  = fn_acc_astr_(acc);
                if (rgb && alpha && rstr >= w * 4 && astr >= w) {
                    rasterize_csp_turbo_icon_rgba(rgb, rstr, alpha, astr, w, h);
                    ok = true;
                }
            }
            fn_acc_dtor_(acc);
            if (ok && fn_mark_dirty_) {
                fn_mark_dirty_(out_sp.ptr);
            }
            if (!ok) {
                fn_sp_dtor_(&out_sp);
                out_sp = { nullptr, nullptr };
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = { nullptr, nullptr };
        }
        return out_sp;
    }

    BoostSharedPtr build_turbo_pwicon_seh(int32_t logical_w, int32_t logical_h) const noexcept {
        BoostSharedPtr icon_sp{ nullptr, nullptr };
        if (!fn_icon_entry_ || !fn_icon_create_ || !fn_sp_dtor_) return icon_sp;
        __try {
            BoostSharedPtr off1 = build_turbo_offscreen_seh(logical_w, logical_h);
            if (!off1.ptr) return icon_sp;
            BoostSharedPtr off2 = build_turbo_offscreen_seh(logical_w * 2, logical_h * 2);

            PWIconEntry entries[2]{};
            int32_t count = 0;
            // IconEntry::Ctor (0x141A23740) consumes the passed shared_ptr by value
            fn_icon_entry_(&entries[count++], &off1);
            if (off2.ptr) {
                fn_icon_entry_(&entries[count++], &off2);
            }

            PWIconEntryVec vec{ &entries[0], &entries[count], &entries[count] };
            fn_icon_create_(&icon_sp, logical_w, logical_h, &vec);

            for (int32_t i = 0; i < count; ++i) {
                fn_sp_dtor_(&entries[i].off_sp);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            icon_sp = { nullptr, nullptr };
        }
        return icon_sp;
    }

    bool register_native_palette_seh(void* ur_app) noexcept {
        __try {
            // 1. Register unique CSP command event IDs for Window -> CSP Turbo & popup bubble
            static constexpr char kCmdGuid[] = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
            fn_evtid_reg_(s_evt_show_buf_,   kCmdGuid, "windowshowcspturbopalette",   1);
            fn_evtid_reg_(s_evt_bubble_buf_, kCmdGuid, "windowbubblecspturbopalette", 1);
            evt_show_id_   = fn_evtid_get_(s_evt_show_buf_);
            evt_bubble_id_ = fn_evtid_get_(s_evt_bubble_buf_);
            if (evt_show_id_ == 0) return false;

            // 2. Construct a genuine Planeswalker::PWView via CSP's own PWView::Create (0x1419D1600)
            //    so sp_counted_impl_p<PWView>, enable_shared_from_this, and OnCreate are 100% authentic!
            BoostSharedPtr view_sp{};
            fn_view_create_(&view_sp);
            if (!view_sp.ptr) return false;

            // 3. Build a private copy of PWView's 118-slot vtable (+ RTTI CompleteObjectLocator at [-1])
            //    overriding ONLY 4 lifecycle slots (dtor, OnSetRect, OnDraw, OnVisibilityChanged).
            if (!s_custom_vtable_) {
                std::memcpy(s_custom_vtable_storage_, base_view_vtable_ - 1,
                            (1 + kPWViewVtableSlots) * sizeof(void*));
                s_custom_vtable_      = &s_custom_vtable_storage_[1];
                s_orig_view_dtor_     = reinterpret_cast<ViewDtorFn>(s_custom_vtable_[1]);
                s_orig_view_set_rect_ = reinterpret_cast<ViewSetRectFn>(s_custom_vtable_[8]);
                s_orig_view_on_draw_  = reinterpret_cast<ViewOnDrawFn>(s_custom_vtable_[42]);
                s_orig_view_on_vis_   = reinterpret_cast<ViewOnVisFn>(s_custom_vtable_[78]);
                s_custom_vtable_[1]   = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_dtor);
                s_custom_vtable_[8]   = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_set_rect);
                s_custom_vtable_[42]  = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_on_draw);
                s_custom_vtable_[78]  = reinterpret_cast<void*>(&TurboFeaturesPanel::vfn_view_on_vis);
            }
            *reinterpret_cast<void***>(view_sp.ptr) = s_custom_vtable_;
            native_view_ptr_ = view_sp.ptr;

            // 4. Register palette into URApplication+0x528 (DockWindowManager)
            alignas(16) uint8_t key_str[0x40]{};
            alignas(16) uint8_t title_str[0x40]{};
            fn_pwstr_ctor_(key_str,   "palettekindcspturbo");
            fn_pwstr_ctor_(title_str, "CSP Turbo");

            BoostSharedPtr view_arg = view_sp;
            RTDynamicCastVtableCache::sp_addref(view_arg.ctrl);
            BoostSharedPtr icon_norm  = build_turbo_pwicon_seh(24, 24);
            BoostSharedPtr icon_small = build_turbo_pwicon_seh(20, 20);
            const bool custom_icons_ok = (icon_norm.ptr != nullptr && icon_small.ptr != nullptr);
            const PWSize init_sz{ 380, 640 };
            const PWSize min_sz { 320, 260 };
            const PWSize max_sz { 0,   0   };

            fn_reg_palette_(
                reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_dock_mgr,
                key_str,
                &view_arg,
                title_str,
                &icon_norm,
                &icon_small,
                evt_show_id_,
                0u,
                0u,
                evt_bubble_id_,
                0u,
                0u,
                0u,
                &init_sz,
                &min_sz,
                &max_sz,
                2,
                3
            );

            if (fn_reg_bubble_ && evt_bubble_id_ != 0) {
                fn_reg_bubble_(key_str, evt_bubble_id_);
            }

            // 5. Add "CSP Turbo" menu entry to CSP's REAL top-level Window menu (main bar menu_id=3).
            //    v3.4.2 FIX: 0xD0511 was actually the "Window -> Canvas" submenu (3 items), NOT the top-level
            //    Window menu, AND CSP requires PWApplication::SetMenuMgr (0x141A88AC0) to rebuild the live
            //    Win32 HMENU bar! Find the exact top-level submenu containing "windowshowtoolpalette"
            //    via PWMenu::FindItemByEventId (0x141A3B4E0) — 100% language-proof!
            reg_diag_flags_ = custom_icons_ok ? (1u << 7) : 0u;
            win_menu_insert_idx_ = -1;
            win_menu_total_count_ = 0;
            void* menu_mgr = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_menu_mgr_ptr);
            if (menu_mgr) reg_diag_flags_ |= (1u << 0);
            if (menu_mgr && fn_menu_get_ && fn_menu_find_evt_ && fn_item_submenu_ &&
                fn_item_create_ && fn_menu_add_item_) {
                alignas(8) uint8_t evt_tool_buf[0x28]{};
                fn_evtid_reg_(evt_tool_buf, kCmdGuid, "windowshowtoolpalette", 1);
                const uint32_t evt_tool_id = fn_evtid_get_(evt_tool_buf);

                BoostSharedPtr main_menu{};
                fn_menu_get_(menu_mgr, &main_menu, 3);
                if (main_menu.ptr) {
                    reg_diag_flags_ |= (1u << 1);
                    BoostSharedPtr win_menu{};
                    void* tool_item_raw = nullptr;

                    // Scan top-level menu bar items (File, Edit, Animation, Layer, ..., Window, Help)
                    auto* top_beg = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(main_menu.ptr) + 0x08);
                    auto* top_end = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(main_menu.ptr) + 0x10);
                    const ptrdiff_t top_cnt = (top_beg && top_end > top_beg) ? (top_end - top_beg) : 0;
                    for (ptrdiff_t ti = 0; ti < top_cnt && ti < 32; ++ti) {
                        if (!top_beg[ti].ptr) continue;
                        BoostSharedPtr sub{};
                        fn_item_submenu_(top_beg[ti].ptr, &sub);
                        if (!sub.ptr) continue;
                        BoostSharedPtr probe{};
                        if (evt_tool_id != 0) {
                            fn_menu_find_evt_(sub.ptr, &probe, evt_tool_id);
                        }
                        if (probe.ptr) {
                            tool_item_raw = probe.ptr;
                            fn_sp_dtor_(&probe);
                            win_menu = sub; // take ownership of sub
                            reg_diag_flags_ |= (1u << 2);
                            break;
                        }
                        fn_sp_dtor_(&probe);
                        fn_sp_dtor_(&sub);
                    }

                    if (win_menu.ptr) {
                        reg_diag_flags_ |= (1u << 3);
                        BoostSharedPtr turbo_item{};
                        fn_item_create_(&turbo_item, 0u, title_str, evt_show_id_);
                        if (turbo_item.ptr) {
                            BoostSharedPtr item_arg = turbo_item;
                            RTDynamicCastVtableCache::sp_addref(item_arg.ctrl);
                            fn_menu_add_item_(win_menu.ptr, &item_arg); // CSP grows vector & consumes item_arg
                            reg_diag_flags_ |= (1u << 4);

                            // Move "CSP Turbo" directly before "Tool" (windowshowtoolpalette) in the
                            // top-level Window menu (one item higher), safely in the static palettes block!
                            auto* vec_beg = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(win_menu.ptr) + 0x08);
                            auto* vec_end = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(win_menu.ptr) + 0x10);
                            const ptrdiff_t count = (vec_beg && vec_end > vec_beg) ? (vec_end - vec_beg) : 0;
                            win_menu_total_count_ = static_cast<int32_t>(count);

                            ptrdiff_t target_idx = -1;
                            if (tool_item_raw && count > 1) {
                                for (ptrdiff_t k = 0; k < count - 1; ++k) {
                                    if (vec_beg[k].ptr == tool_item_raw) {
                                        target_idx = k;
                                        break;
                                    }
                                }
                            }
                            if (target_idx >= 0 && target_idx < count - 1) {
                                const BoostSharedPtr added = vec_beg[count - 1];
                                std::memmove(
                                    &vec_beg[target_idx + 1],
                                    &vec_beg[target_idx],
                                    static_cast<size_t>((count - 1) - target_idx) * sizeof(BoostSharedPtr)
                                );
                                vec_beg[target_idx] = added;
                                win_menu_insert_idx_ = static_cast<int32_t>(target_idx);
                                reg_diag_flags_ |= (1u << 5);
                            } else if (count > 0) {
                                win_menu_insert_idx_ = static_cast<int32_t>(count - 1);
                            }
                            fn_sp_dtor_(&turbo_item);

                            // Push updated PWMenu tree to CSP's live Win32 HMENU bar!
                            if (fn_set_menumgr_) {
                                BoostSharedPtr mm_copy{};
                                mm_copy.ptr  = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_menu_mgr_ptr);
                                mm_copy.ctrl = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_menu_mgr_ctrl);
                                if (mm_copy.ptr) {
                                    RTDynamicCastVtableCache::sp_addref(mm_copy.ctrl);
                                    fn_set_menumgr_(ur_app, &mm_copy); // callee consumes mm_copy
                                    reg_diag_flags_ |= (1u << 6);
                                }
                            }
                        }
                        fn_sp_dtor_(&win_menu);
                    }
                    fn_sp_dtor_(&main_menu);
                }
            }

            fn_pwstr_dtor_(title_str);
            fn_pwstr_dtor_(key_str);
            fn_sp_dtor_(&view_sp); // DockWindowManager now owns the reference

            native_registered_ = true;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            native_view_ptr_ = nullptr;
            return false;
        }
    }

    bool query_native_view_rect_seh(void* view, HWND& host_hwnd, int32_t win_rc[4], bool& visible) const noexcept {
        __try {
            visible = (fn_view_is_vis_(view) != 0);
            // Verified ABI (0x141B5B33D..0x141B5B37D, 0x141A105D3, 0x141B43BA8):
            //   1) PWView::GetRootView (0x1419CD130) returns shared_ptr<PWRootView>
            //   2) [PWRootView + 0x240 / +0x248] = weak_ptr<PWWindow> (check ctrl->use_count > 0!)
            //   3) [PWWindow + 0x18] = isCreated (!= 0), [PWWindow + 0x20] = PWOSWindow*
            //   4) [PWOSWindow + 0xD0] = Win32 HWND!
            BoostSharedPtr root_sp{};
            fn_view_get_win_(view, &root_sp);
            if (root_sp.ptr) {
                const auto* rv      = reinterpret_cast<const uint8_t*>(root_sp.ptr);
                const auto* pw_win  = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_px);
                const auto* pw_ctrl = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_ctrl);
                if (pw_win && pw_ctrl && *reinterpret_cast<const int32_t*>(pw_ctrl + 8) > 0) {
                    if (*reinterpret_cast<const int32_t*>(pw_win + 0x18) != 0) {
                        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + 0x20);
                        if (os_win) {
                            host_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
                        }
                    }
                }
            }
            if (root_sp.ptr || root_sp.ctrl) {
                fn_sp_dtor_(&root_sp);
            }
            if (visible && host_hwnd && IsWindow(host_hwnd)) {
                if (!IsWindowVisible(host_hwnd) || IsIconic(host_hwnd)) {
                    visible = false;
                } else {
                    int32_t loc_rc[4]{ 0, 0, 0, 0 };
                    fn_view_loc_rect_(view, loc_rc);
                    fn_view_conv_win_(view, win_rc, loc_rc);
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void sync_native_view_host(void* view) noexcept {
        if (!view || shutting_down_ || !fn_view_get_win_ || !fn_view_loc_rect_ ||
            !fn_view_conv_win_ || !fn_view_is_vis_ || !fn_sp_dtor_) {
            return;
        }
        HWND host_hwnd = nullptr;
        int32_t win_rc[4]{ 0, 0, 0, 0 };
        bool visible = false;
        if (!query_native_view_rect_seh(view, host_hwnd, win_rc, visible)) {
            return;
        }

        const int w = win_rc[2] - win_rc[0];
        const int h = win_rc[3] - win_rc[1];
        if (!visible || !host_hwnd || !IsWindow(host_hwnd) || w < 32 || h < 32) {
            if (panel_hwnd_ && IsWindow(panel_hwnd_) && IsWindowVisible(panel_hwnd_)) {
                close_dropdown_popup();
                ShowWindow(panel_hwnd_, SW_HIDE);
            }
            return;
        }

        if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) {
            if (live_cfg_ptr_) cfg_ = *live_cfg_ptr_;
            rules_ = tool_switcher_ ? tool_switcher_->get_rules() : std::vector<ToolAssignmentRule>{};
            // v3.4.3: Do NOT call enumerate_subtools() on first open! Loaded lazily on Tool dropdown click -> <2ms open!
            create_native_child_window(host_hwnd, win_rc[0], win_rc[1], w, h);
            last_native_host_ = host_hwnd;
            last_native_rc_   = { win_rc[0], win_rc[1], win_rc[2], win_rc[3] };
            return;
        }

        const bool host_changed = (GetParent(panel_hwnd_) != host_hwnd);
        if (host_changed) {
            close_dropdown_popup();
            SetParent(panel_hwnd_, host_hwnd);
            last_native_host_ = host_hwnd;
        }

        const bool was_vis = (IsWindowVisible(panel_hwnd_) != FALSE);
        const bool size_changed =
            (last_native_rc_.right - last_native_rc_.left) != w ||
            (last_native_rc_.bottom - last_native_rc_.top) != h;
        const bool pos_changed = host_changed ||
            last_native_rc_.left != win_rc[0] || last_native_rc_.top != win_rc[1];

        if (!was_vis || pos_changed || size_changed) {
            if (!was_vis && live_cfg_ptr_) {
                cfg_ = *live_cfg_ptr_;
                sync_edits_from_cfg();
            }
            const RECT prev_rc = last_native_rc_;
            last_native_rc_ = { win_rc[0], win_rc[1], win_rc[2], win_rc[3] };
            in_dock_move_ = true;
            // v3.4.5/v3.7.15: Pass SWP_NOREDRAW on live resize/reposition (never SWP_NOCOPYBITS) so
            // Win32 never flashes the host background before our atomic double-buffered WM_SIZE BitBlt!
            UINT swp_flags = SWP_NOACTIVATE;
            HWND z_after = nullptr;
            if (!was_vis || host_changed) {
                swp_flags |= SWP_SHOWWINDOW;
                z_after = HWND_TOP;
            } else {
                swp_flags |= SWP_NOZORDER | SWP_NOREDRAW;
            }
            if (!size_changed && !host_changed) swp_flags |= SWP_NOSIZE;
            if (!pos_changed && !host_changed)  swp_flags |= SWP_NOMOVE;
            SetWindowPos(panel_hwnd_, z_after, win_rc[0], win_rc[1], w, h, swp_flags);
            in_dock_move_ = false;
            if (was_vis && !host_changed) {
                if (win_rc[0] > prev_rc.left) {
                    RECT s{ prev_rc.left, prev_rc.top, std::min<LONG>(win_rc[0], prev_rc.right), prev_rc.bottom };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (win_rc[2] < prev_rc.right) {
                    RECT s{ std::max<LONG>(win_rc[2], prev_rc.left), prev_rc.top, prev_rc.right, prev_rc.bottom };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (win_rc[1] > prev_rc.top) {
                    RECT s{ prev_rc.left, prev_rc.top, prev_rc.right, std::min<LONG>(win_rc[1], prev_rc.bottom) };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (win_rc[3] < prev_rc.bottom) {
                    RECT s{ prev_rc.left, std::max<LONG>(win_rc[3], prev_rc.top), prev_rc.right, prev_rc.bottom };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if ((!size_changed && pos_changed) || (size_changed && w != s_last_layout_w_)) {
                    RedrawWindow(panel_hwnd_, nullptr, nullptr,
                                 RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                }
            } else if (!size_changed) {
                InvalidateRect(panel_hwnd_, nullptr, FALSE);
                UpdateWindow(panel_hwnd_);
            }
        }
    }

    void create_native_child_window(HWND host_hwnd, int x, int y, int w, int h) {
        ensure_fonts();
        ensure_panel_class_registered();
        panel_hwnd_ = CreateWindowExW(
            0,
            panel_class_name(),
            L"CSP Turbo",
            WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            x, y, std::max(100, w), std::max(100, h),
            host_hwnd, nullptr, GetModuleHandleW(nullptr), this
        );
        if (!panel_hwnd_) return;
        // Always bind the latest generation's WndProc even if CSPTurboFeaturesPanelV1 was registered in Gen 0!
        SetWindowLongPtrW(panel_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TurboFeaturesPanel::panel_wnd_proc));
        SetWindowLongPtrW(panel_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        create_child_edits();
        RECT cr{};
        GetClientRect(panel_hwnd_, &cr);
        const int cw = std::max(120, static_cast<int>(cr.right - cr.left));
        last_wm_size_w_ = cw;
        last_wm_size_h_ = static_cast<int>(cr.bottom - cr.top);
        layout_controls(cw);
        reposition_edits();
        // v3.5.17: Ensure Z-order + synchronous initial paint on CSP launch so the panel
        // displays immediately without requiring a resize or hide/show toggle!
        SetWindowPos(panel_hwnd_, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        RedrawWindow(panel_hwnd_, nullptr, nullptr,
                     RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        SetTimer(panel_hwnd_, kDockTrackTimerId, 400, nullptr);
    }

    // Dynamic CSP theme palette (lives in static inline s_theme_ to keep Gen-0 ABI 100% unchanged!)
    void rebuild_theme_gdi() noexcept {
        auto replace_br = [](HBRUSH& br, COLORREF col) {
            if (br) DeleteObject(br);
            br = CreateSolidBrush(col);
        };
        auto replace_pen = [](HPEN& pn, int width, COLORREF col) {
            if (pn) DeleteObject(pn);
            pn = CreatePen(PS_SOLID, width, col);
        };
        replace_br(edit_brush_,    s_theme_.list_bg);
        replace_br(br_bg_,         s_theme_.bg);
        replace_br(br_ctrl_fill_,  s_theme_.ctrl_fill);
        replace_br(br_ctrl_hover_, s_theme_.ctrl_hover);
        replace_br(br_accent_,     s_theme_.accent);
        replace_br(br_accent_hov_, s_theme_.accent_hover);
        replace_br(br_list_bg_,    s_theme_.list_bg);
        replace_br(br_list_alt_,   s_theme_.list_alt);
        replace_br(br_list_sel_,   s_theme_.list_sel);
        replace_br(br_sb_track_,   s_theme_.sb_track);
        replace_br(br_sb_thumb_,   s_theme_.sb_thumb);
        replace_br(br_sb_hover_,   s_theme_.sb_hover);
        replace_pen(pen_group_,    1, s_theme_.group_border);
        replace_pen(pen_ctrl_,     1, s_theme_.ctrl_border);
        replace_pen(pen_accent_,   1, s_theme_.accent_bdr);
        replace_pen(pen_check_,    2, s_theme_.check_mark);
        replace_pen(pen_arrow_,    1, s_theme_.text);
    }

    bool refresh_theme_if_changed(bool force = false, bool repaint = true) noexcept {
        const CspThemePalette nt = query_csp_theme(exe_base_);
        if (!force && s_theme_sig_ != 0 && nt.signature == s_theme_sig_) {
            return false;
        }
        s_theme_     = nt;
        s_theme_sig_ = nt.signature;
        rebuild_theme_gdi();
        if (panel_hwnd_ && IsWindow(panel_hwnd_)) {
            if (!native_registered_) {
                apply_csp_window_chrome(panel_hwnd_, s_theme_);
            }
            if (repaint) {
                RedrawWindow(panel_hwnd_, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            }
        }
        if (repaint && popup_hwnd_ && IsWindow(popup_hwnd_)) {
            InvalidateRect(popup_hwnd_, nullptr, FALSE);
        }
        return true;
    }

    enum WidgetId : int {
        kWNone = 0,
        // Top Tab Bar
        kWTabFeatures,
        kWTabSettings,
        kWTabExperimental,
        // Dock toolbar (fallback mode only)
        kWBtnDockLeft,
        kWBtnDockRight,
        kWBtnDockFloat,
        // Tab 0: Workflow Features
        // Auto-Switch Tool
        kWChkAutoTool,
        kWDdAutoMode,
        // Rules
        kWRuleList,
        kWDdRuleNameMode,
        kWDdRuleKind,
        kWDdRuleColor,
        kWDdRuleBlend,
        kWDdRuleToggle,
        kWDdRuleTool,
        kWBtnUseActive,
        kWBtnRuleAdd,
        kWBtnRuleUp,
        kWBtnRuleDown,
        kWBtnRuleDel,
        // Smart Fill
        kWChkSmartFill,
        kWDdSmartMode,
        kWChkSmartCspSliders,
        // Time-Travel Backup & Crash Recovery
        kWChkFileHistory,
        kWChkHistAtomicSave,
        kWChkHistCrashPrompt,
        kWChkHistReplaceAR,
        kWBtnOpenHistory,
        // Tab 1: Turbo Settings (Performance, Startup & .clip Loading, Indicators)
        kWChkMasterEnable,
        kWChkSmoothViewport,
        kWChkRotDragPivot,
        kWChkCompCache,
        kWChkDirectRen,
        kWChkViewportMt,
        kWChkSpinlock,
        kWChkNearestAvx2,
        kWChkSlabPool,
        kWChkPlayTimer,
        kWChkPlayVsync,
        kWChkDragTurbo,
        kWChkGl3DTurbo,
        kWChkMacro3D,
        kWChkFreezeKill,
        kWChkFastClipDb,
        kWChkFastInflate,
        kWChkAvx2Adler,
        kWChkSeqFileIo,
        kWChkStartupFontSkip,
        kWChkStartupPrefetch,
        kWChkOpenOnStart,
        kWChkTitleTag,
        kWChkHotkeyBeep,
        kWChkAutoHotReload,
        kWBtnHotReloadNow,
        // Tab 2: Experimental (tested here before promotion to main Settings with caveat!)
        kWChkExpBrushDrawTurbo,
        kWChkExpGlStateShadow,
        kWChkExpRender3DCache,
        kWChkExpFastClipSave,
        kWChkExpSwapFastZlib,
        kWChkExpBrushEngineAvx2,
        kWChkExpMipmapAvx2,
        kWChkExpTimelineUiTurbo,
        kWChkExpColorMathAvx2,
        kWChkExpTimelineCelCache,
        kWChkExpViewportBilinearScanline,
        kWChkExpViewport120FpsPacer,
        kWChkExpViewportAreaBoxScanline,
        kWChkExpViewportFastBlit,
        kWChkExpViewportD3D11Flip,
        kWChkExpGuideLayerCache,
        // v3.7.44 Grouped Experimental Engine Suites (17 individual toggles collapsed into 5 clean domain suites)
        kWChkExpViewportSuite,
        kWChkExpBrushColorSuite,
        kWChkExpTimelineUiSuite,
        kWChkExpSaveSwapSuite,
        kWChkExp3DSuite,
        kWChkScrubEnable,
        kWDdScrubMode,
        kWDdScrubKind,
        kWDdScrubModifier,
        kWDdScrubTrigger,
        kWDdScrubRelease,
        kWDdScrubEdge,
        kWBtnScrubPxMinus,
        kWBtnScrubPxPlus,
        kWChkScrubMods,
        kWChkScrubHud,
        kWChkScrubMute,
        kWChkScrubInvert,
        // Feature 8b: Playback Click Options (Experimental)
        kWDdPlayLmbAction,
        kWDdPlayRmbAction,
        kWDdPlayDeadzone,
        kWChkPlayLmbDragScrub,
        kWChkPlayAltResume,
        kWChkPlayClickHud,
        // Feature 9: Redo Recovery (Undo Tree, Experimental)
        kWChkRedoEnable,
        kWDdRedoAction,
        kWDdRedoMulti,
        kWBtnRedoHotkey,
        kWBtnRedoHotkeyReset,
        kWChkRedoHud,
        kWChkRedoBeep,
        kWBtnRedoRecoverNow,
        kWBtnRedoPickerNow,
        // Feature 10: Temporary Timeline Loop Points (Experimental)
        kWChkTempLoopEnable,
        kWDdTempLoopBtnLocRetired_,  // retired (Toggle button location dropdown removed); kept so later widget ids do not shift
        kWDdTempLoopInitMode,
        kWDdTempLoopSnap,
        kWDdTempLoopScrub,
        kWDdTempLoopRadius,
        kWChkTempLoopDragBand,
        kWBtnTempLoopHotkey,
        kWBtnTempLoopHotkeyReset,
        kWBtnTempLoopToggleNow,
        // Utility: Refresh Canvas Render & Master Turbo Toggle Hotkeys
        kWBtnRefreshCanvasHotkey,
        kWBtnRefreshCanvasReset,
        kWBtnRefreshCanvasNow,
        kWBtnTurboToggleHotkey,
        kWBtnTurboToggleReset,
        // Feature 11: Expanded Auto-Actions Studio (Experimental)
        kWChkExpActionsEnable,
        kWChkExpActionsToast,
        kWBtnExpActionsStudio,
        kWBtnExpActionsMyList,
        kWBtnExpActionsRecord,
        kWBtnExpActionsRunFirst,
        // Feature 12: Timeline Folder Ctrl/Alt Click (Experimental)
        kWChkTlFolderClick,
        kWChkExpTlLayerSelParity,
        // Feature 14: Smart Fill v6 + Interactive Retro-Active Unfill (Experimental)
        kWChkExpSmartFillRetroUnfill,
        // Per-feature Sub-Tab Bar
        kWSubTab0,
        kWSubTab1,
        kWSubTab2,
        kWSubTab3,
        kWSubTab4,
        kWSubTab5,
        // Scrollbar
        kWScrollBar,
        // v3.8.0 Streamlined Settings Panel (appended strictly after kWScrollBar — zero ABI impact)
        kWPinHintLabel,
        // 13 Folding Section Headers (contiguous, matching panel_open_sections_mask bits 0..12)
        kWSecSmartFill,
        kWSecUndoTree,
        kWSecAnimTimeline,
        kWSecActionsPlus,
        kWSecBackup,
        kWSecPerfView,
        kWSecPerfPaint,
        kWSecPerfPlay,
        kWSecPerfUi,
        kWSecPerfFiles,
        kWSecGenHotkeys,
        kWSecGenPanel,
        kWSecGenDev,
        // 6 "More options" / "Shortcuts" disclosure toggles (contiguous, bits 0..5 of s_more_open_mask_)
        kWMoreSmart,
        kWMoreUndo,
        kWMoreLoop,
        kWMoreScrub,
        kWMoreBackup,
        kWMorePaint,
        // 6 Streamlined Merged Checkboxes
        kWChkFastViewMerged,
        kWChkFastBlendMerged,
        kWChkFast3DMerged,
        kWChkFastClipLoadMerged,
        kWChkFastStartMerged,
        kWChkScrubNoteMerged,
        // 1 Streamlined Dropdown ("Scrubbing works: While playing / Any time")
        kWDdScrubWhen,
        // v3.8.1 Tool sound chimes toggle (appended strictly at end — zero ABI impact)
        kWChkToolSounds,
        // v3.8.2 Redo Recovery depth & children settings (appended strictly at end — zero ABI impact)
        kWDdRedoMaxSteps,
        kWDdRedoMaxChildren,
        kWDdRedoMaxBranches,
        kWLblRedoStatus,
        // v3.8.3 Layer Preview Popup (appended strictly at end — zero ABI impact)
        kWSecLayerPopup,
        kWChkExpLayerSelectPopup,
        kWDdLayerPopupPos,
        // v3.8.4 Command Bar Groups & Shift-Line Pressure (appended strictly at end — zero ABI impact)
        kWSecCmdBarGroups,
        kWChkExpCmdBarGroups,
        kWDdCmdBarPillPos,
        kWBtnCmdBarNextHotkey,
        kWBtnCmdBarNextHotkeyReset,
        kWBtnCmdBarMenuHotkey,
        kWBtnCmdBarMenuHotkeyReset,
        kWBtnCmdBarOpenMenu,
        kWLblCmdBarStatus,
        kWSecShiftLinePressure,
        kWChkExpShiftLinePressure,
        // v3.8.5 Brush Size Lock & Side-by-Side Panel Docking (appended strictly at end — zero ABI impact)
        kWSecBrushSizeLock,
        kWChkExpBrushSizeLock,
        kWBtnBrushLockHotkey,
        kWBtnBrushLockHotkeyReset,
        kWBtnBrushLockUnlockAll,
        kWLblBrushLockStatus,
        kWSecVerticalPanelDock,
        kWChkExpVerticalPanelDock,
        kWDdVerticalDockMinWidth,
        // v3.8.5 Layer Preview Popup cursor side & fade speed (appended strictly at end — zero ABI impact)
        kWDdLayerPopupCursorSide,
        kWDdLayerPopupFadeSpeed,
        // v3.8.5 Shift-Line Pressure min/max bounds (appended strictly at end — zero ABI impact)
        kWDdShiftLineMinPressure,
        kWDdShiftLineMaxPressure,
        // v1.0.1 Smart Fill interactive leak detection max gap size (appended strictly at end — zero ABI impact)
        kWDdSmartLeakMaxGap,
        // v1.0.1 Experimental (Performance): Bit-exact AVX2 Bicubic Resampler (appended strictly at end — zero ABI impact)
        kWChkExpBicubicAvx2,
        // v1.0.1 Experimental (Performance): Persistent-VRAM GPU Compute Offload for ResampleRect
        kWChkExpGpuBicubic,
        // v1.0.2 Experimental (Tools / Smart Fill): Ctrl+Shift Quick Unfill (appended strictly at end — zero ABI impact)
        kWChkExpSmartFillQuickUnfill,
        kWDdSmartQuickUnfillMode,
        // v1.0.2 (Tools / Smart Fill): Gap Fill Suggestions toggle (appended strictly at end — zero ABI impact)
        kWChkSmartFillGapSuggestions,
        // v1.0.3 Experimental (Performance / Animation playback): Full GPU Playback Renderer (appended strictly at end — zero ABI impact)
        kWChkExpGpuPlayback,
        // v1.0.3 Experimental (General / Layer palette): dim eye icon on empty layers (appended strictly at end — zero ABI impact)
        kWSecLayerEye,
        kWChkExpDimEmptyLayerEye,
        // v1.0.4 Experimental (Tools / Shift-Line Pressure): Angle snap while holding a modifier (appended strictly at end — zero ABI impact)
        kWChkExpShiftLineAngleSnap,
        kWDdShiftLineSnapMod,
        kWDdShiftLineSnapAngle,
        // v1.0.4 Experimental (Performance / Animation playback): GPU Timeline renderer, Engine 83
        // (control id appended strictly at end — no TurboFeaturesPanel member added, zero ABI impact)
        kWChkExpGpuTimeline,
        // v1.0.4 Experimental (Tools / Animation and Timeline): Remember timeline view between tabs
        kWChkExpTlViewMemory,
        // v1.0.4 Experimental (Performance / Animation playback): render details beside CSP's playback FPS box
        // (control id appended strictly at end — no TurboFeaturesPanel member added, zero ABI impact)
        kWChkExpFpsRenderDetails,
        // v1.0.3 Experimental (Performance / Canvas and viewport): Wider double-tap to reset rotation
        // (control id appended strictly at end — no TurboFeaturesPanel member added, zero ABI impact)
        kWChkExpRotDoubleTap,
        // v1.0.3 Experimental (General / Docks): double-tap a dock header bar to collapse or expand it
        // (ids appended strictly at end — no TurboFeaturesPanel member added, zero ABI impact)
        kWSecHeaderDblTapCollapse,
        kWChkExpDoubleTapHeaderCollapse,
        // v1.0.4 Experimental (Performance / Animation playback): Engine 82 pose-keyed 3D cache in GPU memory
        // (control id appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWChkExpGpuPlaybackPose3d,
        // v1.0.4 Experimental (Performance / Animation playback): Engine 82 canonical-space 3D cache
        // (control id appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWChkExpGpuPlaybackCanon3d,
        // v1.0.3 Experimental (General): Bug Reports & Logs
        // (ids appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWSecBugReport,
        kWDdBugLogTimeframe,
        kWBtnSaveBugLog,
        kWBtnOpenBugLogDir,
        kWLblBugLogStatus,
        // v1.0.4 Experimental (General / Hotkeys): Disable Alt Menu Activation
        // (control id appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWChkExpDisableAltMenu,
        // v1.0.4 Experimental (Tools / Smart Fill): free-draw gap dam lines
        // (control id appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWChkSmartFillFreehandDam,
        // v1.0.4 Experimental (General / Docks): double-tap collapse target (Full vs Semi-collapsed)
        // (control id appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWDdHeaderDblTapTarget,
        // v1.0.7 Experimental (Performance): GPU / CPU drawing switch
        // (ids appended strictly at end -- no TurboFeaturesPanel member added, zero ABI impact)
        kWLblDrawWith,
        kWBtnDrawGpu,
        kWBtnDrawCpu,
        kWLblGpuStatus,
    };

    enum EditId : int {
        kEdtRuleNamePat  = 9501,
        kEdtSmartGap     = 9502,
        kEdtHistDebounce = 9503,
        kEdtHistIdleSec  = 9504,
        kEdtHistBudgetMb = 9505,
        kEdtHistRetDays  = 9506,
        kEdtCompCacheMb  = 9507,
        kEdtSlabPoolMb   = 9508,
        kEdtPlayTimerMs  = 9509,
        kEdtSmoothSpeed  = 9510,
        kEdtRotDtapPx    = 9511, // v1.0.4: double-tap radius (px); keep last so is_child_edit_hwnd's range covers it
    };

    enum class WKind : uint8_t { GroupBox, CheckBox, DropDown, Button, Label, SubLabel, EditFrame, RuleList };

    struct Widget {
        WidgetId     id          = kWNone;
        WKind        kind        = WKind::Label;
        RECT         rc{};
        std::wstring text;
        int          edit_id     = 0;
        bool         right_align = false;
        bool         muted       = false;
        bool         accent      = false;
        bool         caveat      = false;
    };

    // Shift-Line angle snap steps in tenths of a degree (static constexpr: zero member-layout impact).
    static constexpr int      kShiftLineSnapPresetCount = 10;
    static constexpr uint32_t kShiftLineSnapPresets[kShiftLineSnapPresetCount] = {
        10u, 50u, 75u, 100u, 150u, 225u, 300u, 450u, 600u, 900u
    };

    static constexpr bool is_main_tab(WidgetId id) noexcept {
        return id == kWTabFeatures || id == kWTabSettings || id == kWTabExperimental;
    }

    static constexpr bool is_pinned_widget(WidgetId id) noexcept {
        return id == kWTabFeatures || id == kWTabSettings || id == kWTabExperimental ||
               id == kWBtnDockLeft || id == kWBtnDockRight || id == kWBtnDockFloat ||
               id == kWChkMasterEnable || id == kWPinHintLabel || id == kWBtnRefreshCanvasNow;
    }

    static constexpr bool is_section_header(WidgetId id) noexcept {
        return (id >= kWSecSmartFill && id <= kWSecGenDev) ||
               id == kWSecLayerPopup ||
               id == kWSecCmdBarGroups ||
               id == kWSecShiftLinePressure ||
               id == kWSecBrushSizeLock ||
               id == kWSecVerticalPanelDock ||
               id == kWSecLayerEye ||
               id == kWSecHeaderDblTapCollapse ||
               id == kWSecBugReport;
    }

    static constexpr uint32_t section_mask_bit(WidgetId sec_id) noexcept {
        if (sec_id == kWSecLayerPopup)        return 1u << 13u;
        if (sec_id == kWSecCmdBarGroups)      return 1u << 14u;
        if (sec_id == kWSecShiftLinePressure) return 1u << 15u;
        if (sec_id == kWSecBrushSizeLock)     return 1u << 16u;
        if (sec_id == kWSecVerticalPanelDock) return 1u << 17u;
        if (sec_id == kWSecLayerEye)          return 1u << 18u;
        if (sec_id == kWSecHeaderDblTapCollapse) return 1u << 19u;
        if (sec_id == kWSecBugReport)            return 1u << 20u;
        return 1u << static_cast<uint32_t>(sec_id - kWSecSmartFill);
    }

    // Sections added after v1.0.4 store "closed" (bit set) so they are open on every existing INI without a
    // migration (the 0x0C21 default and the shipped INIs keep bit 20 clear).
    static constexpr bool section_bit_means_closed(WidgetId sec_id) noexcept {
        return sec_id == kWSecBugReport;
    }

    static constexpr bool is_more_toggle(WidgetId id) noexcept {
        return id >= kWMoreSmart && id <= kWMorePaint;
    }

    bool is_section_open(WidgetId sec_id) const noexcept {
        if (!is_section_header(sec_id)) return true;
        const uint32_t bit = section_mask_bit(sec_id);
        const bool bit_set = (live_ext().panel_open_sections_mask & bit) != 0u;
        return section_bit_means_closed(sec_id) ? !bit_set : bit_set;
    }

    static bool is_more_open(WidgetId more_id) noexcept {
        if (!is_more_toggle(more_id)) return false;
        const uint32_t bit = 1u << static_cast<uint32_t>(more_id - kWMoreSmart);
        return (s_more_open_mask_ & bit) != 0u;
    }

    void ensure_fonts() noexcept {
        if (!ui_font_) {
            ui_font_ = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        }
        if (!sub_font_) {
            sub_font_ = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        }
        if (s_theme_sig_ == 0 || !br_bg_ || !pen_group_) {
            s_theme_     = query_csp_theme(exe_base_);
            s_theme_sig_ = s_theme_.signature;
            rebuild_theme_gdi();
        }
        if (!arrow_cursor_)  arrow_cursor_  = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    }

    void destroy_backbuffer() noexcept {
        if (bb_dc_) {
            if (bb_old_bmp_) SelectObject(bb_dc_, bb_old_bmp_);
            DeleteDC(bb_dc_);
            bb_dc_ = nullptr;
            bb_old_bmp_ = nullptr;
        }
        if (bb_bmp_) {
            DeleteObject(bb_bmp_);
            bb_bmp_ = nullptr;
        }
        bb_w_ = 0;
        bb_h_ = 0;
    }

    void ensure_backbuffer(HDC ref_dc, int w, int h) noexcept {
        if (w <= 0 || h <= 0) return;
        // Grow-only with +128px slack: eliminates CreateCompatibleBitmap/DeleteObject on every 1px drag step!
        if (bb_dc_ && bb_bmp_ && bb_w_ >= w && bb_h_ >= h) return;
        const int alloc_w = std::max(bb_w_, ((w + 127) & ~127));
        const int alloc_h = std::max(bb_h_, ((h + 127) & ~127));
        destroy_backbuffer();
        bb_dc_ = CreateCompatibleDC(ref_dc);
        if (!bb_dc_) return;
        bb_bmp_ = CreateCompatibleBitmap(ref_dc, alloc_w, alloc_h);
        if (!bb_bmp_) {
            DeleteDC(bb_dc_);
            bb_dc_ = nullptr;
            return;
        }
        bb_old_bmp_ = SelectObject(bb_dc_, bb_bmp_);
        bb_w_ = alloc_w;
        bb_h_ = alloc_h;
    }

    // The GPU / CPU switch. Picking GPU also clears an automatic switch to the CPU, so it is always a real retry.
    void set_gpu_rendering(bool gpu) {
        auto* e = live_ext_mut();
        if (!e) return;
        // CPU is compared with the stored choice: after an automatic switch, clicking CPU keeps it for the next start.
        if (gpu ? gpu_rendering_allowed(*e) : e->gpu_rendering == 0) return;
        if (gpu) GpuHealth::get().retry();
        e->gpu_rendering = gpu ? 1 : 0;
        commit_live(false);
    }

    void commit_live(bool rules_dirty = false) {
        if (on_live_apply_) {
            on_live_apply_(cfg_, rules_, rules_dirty);
        }
    }

    void select_active_tool_index() {
        if (!tool_switcher_ || avail_tools_.empty()) return;
        std::wstring u, n;
        if (!tool_switcher_->get_current_subtool_info(u, n)) return;
        for (size_t i = 0; i < avail_tools_.size(); ++i) {
            if ((!u.empty() && avail_tools_[i].uuid_hex == u) || (!n.empty() && avail_tools_[i].name == n)) {
                dd_rule_tool_ = static_cast<int>(i);
                return;
            }
        }
    }

    static const wchar_t* panel_class_name() noexcept {
        static wchar_t s_cls[64]{};
        if (s_cls[0] == L'\0') {
            std::swprintf(s_cls, 64, L"CSPTurboFeaturesPanel_%p",
                          reinterpret_cast<const void*>(&TurboFeaturesPanel::panel_wnd_proc));
        }
        return s_cls;
    }

    void ensure_panel_class_registered() noexcept {
        static bool cls_reg = false;
        if (!cls_reg) {
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.style         = 0; // Double-buffered WM_SIZE repaint avoids CS_HREDRAW/VREDRAW resize flicker
            wc.lpfnWndProc   = &TurboFeaturesPanel::panel_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.hbrBackground = nullptr;
            wc.lpszClassName = panel_class_name();
            RegisterClassExW(&wc);
            cls_reg = true;
        }
    }

    // Zero-flicker offscreen double-buffered EDIT subclass (zero WM_ERASEBKGND flash on resize!)
    static LRESULT CALLBACK buffered_edit_subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return buffered_edit_subclass_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT buffered_edit_subclass_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto orig = reinterpret_cast<WNDPROC>(GetPropW(hwnd, L"CSPTurboBufOrig"));
        if (!orig) return DefWindowProcW(hwnd, msg, wp, lp);
        if (msg == WM_NCDESTROY) {
            RemovePropW(hwnd, L"CSPTurboBufOrig");
            return CallWindowProcW(orig, hwnd, msg, wp, lp);
        }
        // Hold Space to Scroll: a Space-press on an unfocused box pans the panel instead of focusing it.
        if (GetFocus() != hwnd) {
            LRESULT fr = 0;
            if (PanelSpacePan::child_forward(hwnd, GetParent(hwnd), msg, wp, lp, fr)) return fr;
        }
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            if (hdc && w > 0 && h > 0) {
                HDC mdc = CreateCompatibleDC(hdc);
                HBITMAP mbmp = mdc ? CreateCompatibleBitmap(hdc, w, h) : nullptr;
                if (mdc && mbmp) {
                    HGDIOBJ ob = SelectObject(mdc, mbmp);
                    HBRUSH dcb = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                    SetDCBrushColor(mdc, s_theme_.list_bg);
                    FillRect(mdc, &rc, dcb);
                    CallWindowProcW(orig, hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(mdc), PRF_CLIENT);
                    BitBlt(hdc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
                    SelectObject(mdc, ob);
                    DeleteObject(mbmp);
                    DeleteDC(mdc);
                } else {
                    if (mbmp) DeleteObject(mbmp);
                    if (mdc) DeleteDC(mdc);
                    EndPaint(hwnd, &ps);
                    return CallWindowProcW(orig, hwnd, msg, wp, lp);
                }
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        return CallWindowProcW(orig, hwnd, msg, wp, lp);
    }

    void create_child_edits() {
        // CRITICAL (v3.4.5): Suppress EN_CHANGE during CreateWindowExW! Without this, creating the
        // 9 child EDIT controls fired WM_COMMAND(EN_CHANGE) -> sync_edits_and_commit() -> 100x
        // WritePrivateProfileStringW (4.2s UI freeze on load/dock AND overwrote composite_cache_mb!).
        suppress_edit_notify_ = true;
        for (auto& c : edit_cache_) c = {};
        for (auto& c : s_edit_cache_tail_) c = {};
        auto make_edit = [&](int id, const wchar_t* text, bool numeric) {
            DWORD st = WS_CHILD | WS_CLIPSIBLINGS | ES_AUTOHSCROLL | (numeric ? ES_NUMBER : 0);
            HWND e = CreateWindowExW(0, L"EDIT", text, st, -64, -64, 40, 16,
                                     panel_hwnd_, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)),
                                     GetModuleHandleW(nullptr), nullptr);
            if (e) {
                SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), FALSE);
                WNDPROC orig = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(e, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TurboFeaturesPanel::buffered_edit_subclass_proc)));
                if (orig) SetPropW(e, L"CSPTurboBufOrig", reinterpret_cast<HANDLE>(orig));
            }
        };

        make_edit(kEdtRuleNamePat, L"", false);
        make_edit(kEdtSmartGap, L"0", true);
        make_edit(kEdtHistDebounce, L"1000", true);
        make_edit(kEdtHistIdleSec, L"30", true);
        make_edit(kEdtHistBudgetMb, L"2048", true);
        make_edit(kEdtHistRetDays, L"14", true);
        make_edit(kEdtCompCacheMb, L"2048", true);
        make_edit(kEdtSlabPoolMb, L"384", true);
        make_edit(kEdtPlayTimerMs, L"1", true);
        make_edit(kEdtSmoothSpeed, L"11", true);
        make_edit(kEdtRotDtapPx, L"36", true);
        sync_edits_from_cfg();
        suppress_edit_notify_ = false;
    }

    void create_panel_window() {
        ensure_fonts();
        ensure_panel_class_registered();

        const int init_w = static_cast<int>(std::clamp<uint32_t>(cfg_.features_panel_width, 360u, 640u));
        const int init_h = 680;
        int x = 120, y = 120;
        if (owner_hwnd_ && IsWindow(owner_hwnd_)) {
            RECT or_{};
            if (GetWindowRect(owner_hwnd_, &or_)) {
                x = or_.right - init_w - 24;
                y = or_.top + 80;
            }
        }

        panel_hwnd_ = CreateWindowExW(
            WS_EX_TOOLWINDOW,
            panel_class_name(),
            L"CSP Turbo",
            WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            x, y, init_w, init_h,
            owner_hwnd_, nullptr, GetModuleHandleW(nullptr), this
        );
        if (!panel_hwnd_) return;
        SetWindowLongPtrW(panel_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TurboFeaturesPanel::panel_wnd_proc));
        SetWindowLongPtrW(panel_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));

        // Match native CSP window chrome (caption color, border color, sharp square corners)!
        apply_csp_window_chrome(panel_hwnd_, s_theme_);

        create_child_edits();

        RECT cr{};
        GetClientRect(panel_hwnd_, &cr);
        const int cw = std::max(120, static_cast<int>(cr.right - cr.left));
        last_wm_size_w_ = cw;
        last_wm_size_h_ = static_cast<int>(cr.bottom - cr.top);
        layout_controls(cw);
        reposition_edits();
        SetTimer(panel_hwnd_, kDockTrackTimerId, 120, nullptr);
    }

    void sync_edits_from_cfg() {
        if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) return;
        suppress_edit_notify_ = true;
        wchar_t b[32]{};
        std::swprintf(b, 32, L"%u", cfg_.smart_fill_gap);
        SetDlgItemTextW(panel_hwnd_, kEdtSmartGap, b);
        std::swprintf(b, 32, L"%u", cfg_.history_debounce_ms);
        SetDlgItemTextW(panel_hwnd_, kEdtHistDebounce, b);
        std::swprintf(b, 32, L"%u", cfg_.history_checkpoint_idle_sec);
        SetDlgItemTextW(panel_hwnd_, kEdtHistIdleSec, b);
        std::swprintf(b, 32, L"%u", cfg_.history_budget_mb);
        SetDlgItemTextW(panel_hwnd_, kEdtHistBudgetMb, b);
        std::swprintf(b, 32, L"%u", cfg_.history_retention_days);
        SetDlgItemTextW(panel_hwnd_, kEdtHistRetDays, b);
        std::swprintf(b, 32, L"%u", cfg_.composite_cache_mb);
        SetDlgItemTextW(panel_hwnd_, kEdtCompCacheMb, b);
        std::swprintf(b, 32, L"%u", cfg_.tile_slab_pool_mb);
        SetDlgItemTextW(panel_hwnd_, kEdtSlabPoolMb, b);
        std::swprintf(b, 32, L"%u", cfg_.playback_timer_ms);
        SetDlgItemTextW(panel_hwnd_, kEdtPlayTimerMs, b);
        std::swprintf(b, 32, L"%u", cfg_.smooth_zoom_speed);
        SetDlgItemTextW(panel_hwnd_, kEdtSmoothSpeed, b);
        std::swprintf(b, 32, L"%d", static_cast<int>(std::clamp<int32_t>(live_ext().rotate_double_tap_radius_px, 8, 120)));
        SetDlgItemTextW(panel_hwnd_, kEdtRotDtapPx, b);
        suppress_edit_notify_ = false;
    }

    void apply_dock_geometry(bool force) {
        if (!panel_hwnd_ || !IsWindow(panel_hwnd_) || dock_mode_ == 0) return;
        if (!owner_hwnd_ || !IsWindow(owner_hwnd_)) return;

        if (IsIconic(owner_hwnd_)) {
            if (IsWindowVisible(panel_hwnd_)) {
                hidden_by_minimize_ = true;
                ShowWindow(panel_hwnd_, SW_HIDE);
            }
            return;
        } else if (hidden_by_minimize_) {
            hidden_by_minimize_ = false;
            ShowWindow(panel_hwnd_, SW_SHOWNOACTIVATE);
        }

        if (!IsWindowVisible(panel_hwnd_)) return;

        RECT wr{};
        if (!GetWindowRect(owner_hwnd_, &wr)) return;
        // Inset neatly inside CSP's window frame (below title/menu bar, above status bar)
        const int top_inset    = 62;
        const int bottom_inset = 28;
        const int side_inset   = 8;
        const int cur_w = [&]() {
            RECT pr{};
            if (GetWindowRect(panel_hwnd_, &pr)) {
                return std::clamp<int>(static_cast<int>(pr.right - pr.left), 360, 640);
            }
            return static_cast<int>(std::clamp<uint32_t>(cfg_.features_panel_width, 360u, 640u));
        }();
        const int target_h = std::max(320, static_cast<int>(wr.bottom - wr.top) - top_inset - bottom_inset);
        const int target_y = wr.top + top_inset;
        const int target_x = (dock_mode_ == 1)
            ? (wr.left + side_inset)
            : (wr.right - cur_w - side_inset);

        RECT cur{};
        GetWindowRect(panel_hwnd_, &cur);
        if (force || cur.left != target_x || cur.top != target_y ||
            (cur.right - cur.left) != cur_w || (cur.bottom - cur.top) != target_h) {
            in_dock_move_ = true;
            SetWindowPos(panel_hwnd_, nullptr, target_x, target_y, cur_w, target_h,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            in_dock_move_ = false;
        }
    }

    void layout_controls(int panel_w) {
        if (panel_w <= 0) return;
        s_last_layout_w_ = panel_w;
        widgets_.clear();
        ensure_fonts();
        const int sb_w = 14;
        const int gx   = (panel_w < 240) ? 4 : 8;
        const int gw   = std::max(120, panel_w - sb_w - gx * 2);
        const int pad  = (gw < 220) ? 7 : 10;
        const int ix   = gx + pad;
        const int iw   = std::max(80, gw - pad * 2);

        // Acquire one screen DC for the entire layout pass instead of per-label GetDC/ReleaseDC churn
        HDC measure_dc = GetDC(nullptr);
        HGDIOBJ measure_old_font = measure_dc ? SelectObject(measure_dc, sub_font_) : nullptr;
        auto measure_sub_h = [&](const wchar_t* text, int avail_w) -> int {
            int ch = 15;
            if (measure_dc && avail_w > 20) {
                RECT tr{ 0, 0, avail_w, 0 };
                DrawTextW(measure_dc, text, -1, &tr, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
                if (tr.bottom > ch) ch = tr.bottom + 2;
            }
            return ch;
        };

        auto add_box = [&](int x0, int y0, int x1, int y1) {
            widgets_.push_back({ kWNone, WKind::GroupBox, { x0, y0, x1, y1 }, L"" });
        };
        auto add_chk = [&](WidgetId id, const wchar_t* label, int x, int yy, int w, bool is_exp = false) {
            Widget wg{ id, WKind::CheckBox, { x, yy, x + std::max(18, w), yy + 20 }, label };
            wg.caveat = is_exp;
            widgets_.push_back(std::move(wg));
        };
        auto add_help = [&](const wchar_t* desc, int x, int& yy, int w, int indent, int bottom_pad) {
            const int avail_w = std::max(56, w - indent);
            const int ch = measure_sub_h(desc, avail_w);
            Widget wg{ kWNone, WKind::SubLabel, { x + indent, yy, x + std::max(indent + 56, w), yy + ch }, desc };
            wg.muted = true;
            widgets_.push_back(std::move(wg));
            yy += ch + bottom_pad;
        };
        auto add_lbl = [&](const wchar_t* label, int x, int yy, int w, bool ralign = false, bool muted = false, WidgetId id = kWNone) {
            Widget wg{ id, WKind::Label, { x, yy, x + std::max(16, w), yy + 20 }, label };
            wg.right_align = ralign;
            wg.muted       = muted;
            widgets_.push_back(std::move(wg));
        };
        auto add_dd = [&](WidgetId id, int x, int yy, int w) {
            widgets_.push_back({ id, WKind::DropDown, { x, yy, x + std::max(32, w), yy + 22 }, L"" });
        };
        auto add_btn = [&](WidgetId id, const wchar_t* label, int x, int yy, int w, bool accent = false, int h = 23) {
            Widget wg{ id, WKind::Button, { x, yy, x + std::max(24, w), yy + h }, label };
            wg.accent = accent;
            widgets_.push_back(std::move(wg));
        };
        auto add_edt = [&](int edit_id, int x, int yy, int w) {
            Widget wg{ kWNone, WKind::EditFrame, { x, yy, x + std::max(28, w), yy + 22 }, L"" };
            wg.edit_id = edit_id;
            widgets_.push_back(std::move(wg));
        };

        // --------------------------------------------------------------------
        // PINNED TOP HEADER: 3 Main Tabs + Pinned Turbo On / Refresh Strip
        // --------------------------------------------------------------------
        int y = 0;
        active_tab_ = std::clamp(active_tab_, 0, 2);
        {
            const int tw0 = panel_w / 3;
            const int tw1 = (panel_w - tw0) / 2;
            const int tw2 = panel_w - tw0 - tw1;
            auto add_tab = [&](WidgetId id, const wchar_t* label, int x, int w, bool active) {
                Widget wg{ id, WKind::Button, { x, 0, x + std::max(1, w), 26 }, label };
                wg.accent = active;
                widgets_.push_back(std::move(wg));
            };
            add_tab(kWTabFeatures,     L"Tools",       0,         tw0, active_tab_ == 0);
            add_tab(kWTabSettings,     L"Performance", tw0,       tw1, active_tab_ == 1);
            add_tab(kWTabExperimental, L"General",     tw0 + tw1, tw2, active_tab_ == 2);
            y = 26;
        }
        {
            const auto& ext = live_ext();
            const int px = (panel_w < 240) ? 6 : 10;
            const int strip_y = y + 5;
            const int ref_w = (panel_w < 260) ? 88 : 102;
            const int ref_x = std::max(px + 84, panel_w - px - ref_w);
            const int chk_w = std::min(82, std::max(64, ref_x - px - 4));
            add_chk(kWChkMasterEnable, cfg_.enabled ? L"Turbo on" : L"Turbo off", px, strip_y + 1, chk_w);
            const int hint_x = px + chk_w + 4;
            const int hint_w = ref_x - hint_x - 6;
            if (hint_w >= 48 && ext.turbo_toggle_hotkey[0]) {
                add_lbl(ext.turbo_toggle_hotkey, hint_x, strip_y + 1, hint_w, false, true, kWPinHintLabel);
            }
            add_btn(kWBtnRefreshCanvasNow, (panel_w < 260) ? L"Refresh" : L"Refresh canvas", ref_x, strip_y, ref_w, false, 22);
            y += 32;
        }
        if (!native_registered_) {
            const int gap = 4;
            const int bw = std::max(44, (gw - gap * 2) / 3);
            add_btn(kWBtnDockLeft,  L"Dock Left",  gx,                y + 2, bw,               dock_mode_ == 1, 22);
            add_btn(kWBtnDockRight, L"Dock Right", gx + bw + gap,     y + 2, bw,               dock_mode_ == 2, 22);
            add_btn(kWBtnDockFloat, L"Float",      gx + (bw + gap)*2, y + 2, gw - (bw + gap)*2, dock_mode_ == 0, 22);
            y += 28;
        }
        s_scroll_top_y_ = y;
        y += 8;

        // --------------------------------------------------------------------
        // Folding Section & Control Row Helpers
        // --------------------------------------------------------------------
        auto begin_section = [&](WidgetId sec_id, const wchar_t* title, bool is_exp,
                                 WidgetId master_chk, int count_on, int count_tot, int& out_body_y0) -> bool {
            const bool open = is_section_open(sec_id);
            Widget hdr{ sec_id, WKind::Button, { gx, y, gx + gw, y + 24 }, title };
            hdr.accent  = open;
            hdr.caveat  = is_exp;
            hdr.edit_id = (master_chk == kWNone && count_tot > 1) ? ((count_on << 8) | (count_tot & 0xFF)) : 0;
            widgets_.push_back(std::move(hdr));
            if (master_chk != kWNone) {
                add_chk(master_chk, L"", gx + gw - 21, y + 2, 18, false);
            }
            y += 24;
            if (open) {
                out_body_y0 = y - 1;
                y += 8;
                return true;
            }
            y += 6;
            return false;
        };
        auto end_section = [&](int body_y0) {
            y += 4;
            add_box(gx, body_y0, gx + gw, y);
            y += 8;
        };
        auto add_more = [&](WidgetId more_id, const wchar_t* label, int x, int w) -> bool {
            const bool open = is_more_open(more_id);
            Widget btn{ more_id, WKind::Button, { x, y, x + std::max(60, w), y + 20 }, label };
            btn.accent = open;
            widgets_.push_back(std::move(btn));
            y += 22;
            return open;
        };
        auto add_dd_row = [&](const wchar_t* lbl, WidgetId dd_id, int x, int w) {
            if (w >= 252) {
                const int lw = (w >= 310) ? 116 : 102;
                add_lbl(lbl, x, y + 1, lw, false, false);
                add_dd(dd_id, x + lw + 6, y, w - lw - 6);
                y += 26;
            } else {
                add_lbl(lbl, x, y, w, false, true);
                y += 17;
                add_dd(dd_id, x, y, w);
                y += 26;
            }
        };
        auto add_num_row = [&](const wchar_t* lbl, int edit_id, int edit_w, const wchar_t* unit, int unit_w, int x, int w) {
            const int right_blk = edit_w + 4 + unit_w;
            if (w >= right_blk + 100) {
                const int lw = w - right_blk - 6;
                add_lbl(lbl, x, y + 1, lw, false, false);
                const int ex = x + w - right_blk;
                add_edt(edit_id, ex, y, edit_w);
                add_lbl(unit, ex + edit_w + 4, y + 1, unit_w, false, true);
                y += 26;
            } else {
                add_lbl(lbl, x, y, w, false, true);
                y += 17;
                add_edt(edit_id, x, y, edit_w);
                add_lbl(unit, x + edit_w + 4, y + 1, std::max(24, w - edit_w - 4), false, true);
                y += 26;
            }
        };
        auto add_chk_num = [&](WidgetId id, const wchar_t* label, int edit_id, int edit_w, const wchar_t* unit, int unit_w, bool is_exp = false) {
            const int num_block = edit_w + 4 + unit_w + 6;
            if (iw >= num_block + 145) {
                add_chk(id, label, ix, y, iw - num_block, is_exp);
                const int ex = ix + iw - edit_w - 4 - unit_w;
                add_edt(edit_id, ex, y - 1, edit_w);
                add_lbl(unit, ex + edit_w + 4, y, unit_w, false, true);
                y += 22;
            } else {
                add_chk(id, label, ix, y, iw, is_exp);
                y += 21;
                const int ew = std::min(edit_w, std::max(40, iw - 22 - unit_w - 6));
                add_edt(edit_id, ix + 22, y, ew);
                add_lbl(unit, ix + 22 + ew + 6, y + 1, std::max(24, iw - 22 - ew - 6), false, true);
                y += 25;
            }
        };
        auto add_hk_row = [&](const wchar_t* lbl, int target, const wchar_t* cur_hk, const wchar_t* empty_txt,
                              WidgetId btn_id, WidgetId reset_id, int x, int w) {
            const bool rec = (s_hotkey_capture_target_.load(std::memory_order_acquire) == target);
            const wchar_t* btxt = rec ? L"Press keys, Esc cancels" : ((cur_hk && cur_hk[0]) ? cur_hk : empty_txt);
            const int reset_w = 50;
            if (w >= 250) {
                const int lw = (w >= 310) ? 102 : 76;
                const int bw = std::max(80, w - lw - reset_w - 10);
                add_lbl(lbl, x, y + 2, lw, false, false);
                add_btn(btn_id, btxt, x + lw + 4, y, bw, rec);
                add_btn(reset_id, L"Reset", x + lw + 4 + bw + 6, y, reset_w, false);
                y += 27;
            } else {
                add_lbl(lbl, x, y, w, false, true);
                y += 17;
                const int bw = std::max(60, w - reset_w - 6);
                add_btn(btn_id, btxt, x, y, bw, rec);
                add_btn(reset_id, L"Reset", x + bw + 6, y, reset_w, false);
                y += 27;
            }
        };

        const auto& ext = live_ext();

        // ====================================================================
        // TAB 0: TOOLS
        // ====================================================================
        if (active_tab_ == 0) {
            int g0 = 0;

            // 1. Smart Fill (experimental)
            if (begin_section(kWSecSmartFill, L"Smart Fill", true, kWChkSmartFill, 0, 0, g0)) {
                add_help(L"Fills up to your line art and closes small gaps. Works on single clicks with the Fill tool.", ix, y, iw, 0, 6);
                if (cfg_.feature_smart_fill) {
                    add_chk(kWChkExpSmartFillRetroUnfill, L"Mark leaks to fix after a fill", ix, y, iw); y += 20;
                    add_help(L"Rings show where color got out. Click or drag across rings to close them.", ix, y, iw, 22, 6);
                    if (ext.exp_smart_fill_retro_unfill) {
                        const int kx = ix + 14;
                        const int kw = std::max(72, iw - 14);
                        const int ky0 = y;
                        add_chk(kWChkSmartFillGapSuggestions, L"Gap fill suggestions", kx, y, kw); y += 20;
                        add_help(L"Show clickable gap rings after a fill. Turn off to hide pins while keeping Shift/Ctrl drag fixes.", kx, y, kw, 22, 6);
                        if (ext.smart_fill_gap_suggestions != 0u) {
                            add_dd_row(L"Detect gaps up to", kWDdSmartLeakMaxGap, kx, kw);
                        }
                        add_chk(kWChkSmartFillFreehandDam, L"Free-draw dam lines", kx, y, kw, true /* experimental */); y += 20;
                        add_help(L"Shift+drag follows your stroke. Turn off for straight dam lines.", kx, y, kw, 22, 6);
                        add_box(ix + 5, ky0, ix + 6, std::max(ky0 + 2, y - 4));
                        y += 4;
                    }
                    add_dd_row(L"Fill onto", kWDdSmartMode, ix, iw);
                    add_num_row(L"Close gaps up to", kEdtSmartGap, 50, L"px", 20, ix, iw);
                    add_help(L"0 uses the Fill tool's setting", ix, y, iw, 0, 4);
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                add_chk(kWChkExpSmartFillQuickUnfill, L"Ctrl+Shift quick unfill", ix, y, iw, true); y += 20;
                add_help(L"Hold Ctrl+Shift with the Fill tool to unfill instead of Select Layer.", ix, y, iw, 22, 4);
                if (ext.exp_smart_fill_quick_unfill) {
                    add_dd_row(L"Quick unfill uses", kWDdSmartQuickUnfillMode, ix, iw);
                }
                if (cfg_.feature_smart_fill) {
                    if (add_more(kWMoreSmart, L"More options", ix, iw)) {
                        add_chk(kWChkSmartCspSliders, L"Use CSP Tolerance and Area scaling", ix, y, iw); y += 24;
                        // Compact shortcuts card
                        const int ky0 = y;
                        y += 6;
                        add_lbl(L"After a fill", ix + 8, y, iw - 16, false, false); y += 19;
                        auto add_key_row = [&](const wchar_t* ktxt, const wchar_t* atxt) {
                            const int kw1 = std::min(110, std::max(72, (iw - 20) * 44 / 100));
                            add_lbl(ktxt, ix + 8, y, kw1, false, false);
                            add_lbl(atxt, ix + 8 + kw1 + 4, y, std::max(40, iw - 20 - kw1 - 4), false, true);
                            y += 17;
                        };
                        add_key_row(L"Click / drag",       L"Close one or more leaks");
                        add_key_row(L"Ctrl + Shift",       L"Quick unfill area");
                        add_key_row(L"Shift + drag",       L"Draw your own dam");
                        add_key_row(L"Shift + click",      L"Keep the other side");
                        add_key_row(L"Ctrl + drag",        L"Let color through a pinch");
                        add_key_row(L"Ctrl + Z",           L"Step back last dam first");
                        add_key_row(L"Esc",                L"Done");
                        y += 4;
                        add_box(ix, ky0, ix + iw, y);
                        y += 6;
                    }
                }
                end_section(g0);
            }

            // 2. Undo Tree (experimental)
            if (begin_section(kWSecUndoTree, L"Undo Tree", true, kWChkRedoEnable, 0, 0, g0)) {
                add_help(L"Keeps the redo steps CSP throws away when you undo and then draw, including nested branches. The hotkey brings them back.", ix, y, iw, 0, 6);
                if (ext.feature_redo_recovery) {
                    add_hk_row(L"Hotkey", 1, ext.redo_recovery_hotkey, L"Ctrl+Shift+Alt+Z", kWBtnRedoHotkey, kWBtnRedoHotkeyReset, ix, iw);
                    add_dd_row(L"Hotkey does", kWDdRedoAction, ix, iw);
                    add_dd_row(L"Keep branches back", kWDdRedoMaxSteps, ix, iw);
                    add_dd_row(L"Children per point", kWDdRedoMaxChildren, ix, iw);
                    add_chk(kWChkRedoHud, L"Note on canvas when recovered", ix, y, iw); y += 22;
                    wchar_t st_buf[160] = L"0 branches saved for this canvas";
                    if (s_on_redo_status_) s_on_redo_status_(st_buf, 160);
                    wcsncpy_s(s_last_redo_status_, st_buf, _TRUNCATE);
                    add_help(st_buf, ix, y, iw, 0, 6);
                    if (!widgets_.empty()) widgets_.back().id = kWLblRedoStatus;
                    if (iw >= 230) {
                        const int bw = (iw - 6) / 2;
                        add_btn(kWBtnRedoRecoverNow, L"Recover now", ix, y, bw, true);
                        add_btn(kWBtnRedoPickerNow, L"Branch picker...", ix + bw + 6, y, iw - bw - 6, false);
                        y += 28;
                    } else {
                        add_btn(kWBtnRedoRecoverNow, L"Recover now", ix, y, iw, true); y += 26;
                        add_btn(kWBtnRedoPickerNow, L"Branch picker...", ix, y, iw, false); y += 28;
                    }
                    if (add_more(kWMoreUndo, L"More options", ix, iw)) {
                        add_dd_row(L"Max branches", kWDdRedoMaxBranches, ix, iw);
                        add_dd_row(L"Several branches", kWDdRedoMulti, ix, iw);
                        add_chk(kWChkRedoBeep, L"Sound when recovered", ix, y, iw); y += 22;
                    }
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 3. Animation and Timeline (experimental)
            {
                const int anim_on =
                    (ext.feature_temp_loop ? 1 : 0) +
                    (cfg_.feature_playback_scrub ? 1 : 0) +
                    (ext.feature_timeline_folder_click ? 1 : 0) +
                    (ext.exp_timeline_layer_sel_parity ? 1 : 0) +
                    (ext.exp_remember_timeline_view ? 1 : 0);
                if (begin_section(kWSecAnimTimeline, L"Animation and Timeline", true, kWNone, anim_on, 5, g0)) {
                    const int kx = ix + 14;
                    const int kw = std::max(72, iw - 14);

                    // Loop range
                    add_chk(kWChkTempLoopEnable, L"Loop range", ix, y, iw); y += 20;
                    add_help(L"Draggable In and Out handles on the Timeline ruler. Never changes your file.", ix, y, iw, 22, 4);
                    if (ext.feature_temp_loop) {
                        const int ky0 = y;
                        add_hk_row(L"Hotkey", 2, ext.temp_loop_hotkey, L"None", kWBtnTempLoopHotkey, kWBtnTempLoopHotkeyReset, kx, kw);
                        add_dd_row(L"Handles snap to", kWDdTempLoopSnap, kx, kw);
                        if (add_more(kWMoreLoop, L"More options", kx, kw)) {
                            add_dd_row(L"New loop width",  kWDdTempLoopRadius,   kx, kw);
                            add_dd_row(L"New loop starts", kWDdTempLoopInitMode, kx, kw);
                            add_dd_row(L"Scrub in a loop", kWDdTempLoopScrub,    kx, kw);
                            add_chk(kWChkTempLoopDragBand, L"Drag the bar to slide the loop", kx, y, kw); y += 22;
                            wchar_t lbuf[160] = L"Loop: off";
                            if (s_on_temp_loop_status_) s_on_temp_loop_status_(lbuf, 160);
                            add_help(lbuf, kx, y, kw, 0, 4);
                            add_btn(kWBtnTempLoopToggleNow, L"Turn loop on now", kx, y, std::min(160, kw), false); y += 27;
                        }
                        add_box(ix + 5, ky0, ix + 6, std::max(ky0 + 2, y - 4));
                        y += 4;
                    }

                    // Canvas scrub and click in playback
                    add_chk(kWChkScrubEnable, L"Canvas scrub and click in playback", ix, y, iw); y += 20;
                    add_help(L"Drag sideways on the canvas to scrub. Click to pause.", ix, y, iw, 22, 4);
                    if (cfg_.feature_playback_scrub) {
                        const int ky0 = y;
                        add_dd_row(L"Left click",        kWDdPlayLmbAction, kx, kw);
                        add_dd_row(L"Right click",       kWDdPlayRmbAction, kx, kw);
                        add_dd_row(L"Scrub by dragging", kWDdScrubModifier, kx, kw);
                        add_dd_row(L"Step through",      kWDdScrubMode,     kx, kw);
                        add_dd_row(L"When I let go",     kWDdScrubRelease,  kx, kw);
                        {
                            wchar_t px_lbl[32]{};
                            std::swprintf(px_lbl, 32, L"%u px", cfg_.playback_scrub_px_per_step);
                            const int lw = (kw >= 230) ? 102 : 84;
                            add_lbl(L"Drag per step", kx, y + 1, lw, false, false);
                            const int bx = kx + lw + 6;
                            add_btn(kWBtnScrubPxMinus, L"-", bx, y, 24, false, 22);
                            add_lbl(px_lbl, bx + 28, y + 1, 46, false, false);
                            add_btn(kWBtnScrubPxPlus,  L"+", bx + 78, y, 24, false, 22);
                            y += 26;
                        }
                        add_chk(kWChkScrubNoteMerged, L"Note on canvas", kx, y, kw); y += 22;
                        if (add_more(kWMoreScrub, L"More options", kx, kw)) {
                            add_dd_row(L"Scrubbing works",  kWDdScrubWhen,    kx, kw);
                            add_dd_row(L"Counts as a step", kWDdScrubKind,    kx, kw);
                            add_dd_row(L"At the ends",      kWDdScrubEdge,    kx, kw);
                            add_dd_row(L"Click or drag",    kWDdPlayDeadzone, kx, kw);
                            add_chk(kWChkScrubMods,     L"Shift and Ctrl switch scrub mode", kx, y, kw); y += 20;
                            add_chk(kWChkPlayAltResume, L"Alt + click plays when paused",    kx, y, kw); y += 22;
                        }
                        add_box(ix + 5, ky0, ix + 6, std::max(ky0 + 2, y - 4));
                        y += 4;
                    }

                    // Timeline folders & cel selection parity
                    add_chk(kWChkTlFolderClick, L"Ctrl/Alt click Timeline folders", ix, y, iw); y += 20;
                    add_help(L"Alt opens a folder and its subfolders. Ctrl opens every folder at that level. Same as the Layer palette.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpTlLayerSelParity, L"Selecting cels selects their layers", ix, y, iw); y += 20;
                    add_help(L"Pick several cels on the Timeline and layer commands apply to all of them.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpTlViewMemory, L"Remember timeline view between tabs", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Restores each tab's timeline scroll and zoom when you switch files.", ix, y, iw, 22, 4);

                    end_section(g0);
                }
            }

            // 4. Actions+ (experimental)
            if (begin_section(kWSecActionsPlus, L"Actions+", true, kWChkExpActionsEnable, 0, 0, g0)) {
                add_help(L"Record steps, then add conditions, loops and layer searches. Run them from a shortcut or when you select a layer.", ix, y, iw, 0, 6);
                if (ext.feature_expanded_actions) {
                    if (iw >= 230) {
                        const int bw = (iw - 6) / 2;
                        add_btn(kWBtnExpActionsMyList, L"My actions...", ix, y, bw, true);
                        add_btn(kWBtnExpActionsStudio, L"Editor...", ix + bw + 6, y, iw - bw - 6, false);
                        y += 28;
                    } else {
                        add_btn(kWBtnExpActionsMyList, L"My actions...", ix, y, iw, true); y += 26;
                        add_btn(kWBtnExpActionsStudio, L"Editor...", ix, y, iw, false); y += 28;
                    }
                    add_chk(kWChkExpActionsToast, L"Note on canvas when actions run", ix, y, iw); y += 22;
                    wchar_t st_buf[160] = L"Actions+ ready";
                    if (s_on_exp_actions_status_) s_on_exp_actions_status_(st_buf, 160);
                    add_help(st_buf, ix, y, iw, 0, 4);
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 5. Backup and Recovery (graduated — no experimental tag)
            if (begin_section(kWSecBackup, L"Backup and Recovery", false, kWChkFileHistory, 0, 0, g0)) {
                add_help(L"Saves small snapshots as you draw, so you can roll any canvas back.", ix, y, iw, 0, 6);
                if (cfg_.feature_file_history) {
                    add_btn(kWBtnOpenHistory, L"Open history...", ix, y, std::min(180, iw), true); y += 28;

                    add_chk(kWChkHistAtomicSave, L"Keep a backup while saving", ix, y, iw); y += 20;
                    add_help(L"A crash during a save can't damage your file.", ix, y, iw, 22, 6);

                    add_chk(kWChkHistCrashPrompt, L"Offer recovery after a crash", ix, y, iw); y += 20;
                    add_help(L"Unsaved work comes back as a separate recovered copy.", ix, y, iw, 22, 6);

                    add_chk(kWChkHistReplaceAR, L"Turn off CSP's own auto-recovery", ix, y, iw); y += 20;
                    add_help(L"Stops its pause every 15 minutes. Turbo backup covers the same job.", ix, y, iw, 22, 6);

                    add_num_row(L"Use up to", kEdtHistBudgetMb, 56, L"MB",   28, ix, iw);
                    add_num_row(L"Keep for",  kEdtHistRetDays,  56, L"days", 28, ix, iw);

                    if (add_more(kWMoreBackup, L"More options", ix, iw)) {
                        add_num_row(L"Save after pen lift", kEdtHistDebounce, 56, L"ms",  28, ix, iw);
                        add_num_row(L"Backup when idle",    kEdtHistIdleSec,  56, L"sec", 28, ix, iw);
                    }
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 6. Layer Preview Popup (experimental)
            if (begin_section(kWSecLayerPopup, L"Layer Preview Popup", true, kWChkExpLayerSelectPopup, 0, 0, g0)) {
                add_help(L"Briefly shows the selected layer's name, folder path, blend mode, and thumbnail when CSP's Layer panel is hidden.", ix, y, iw, 0, 6);
                if (ext.exp_layer_select_popup) {
                    add_dd_row(L"Position", kWDdLayerPopupPos, ix, iw);
                    if (ext.layer_select_popup_pos == 4u) {
                        add_dd_row(L"Cursor side", kWDdLayerPopupCursorSide, ix, iw);
                    }
                    add_dd_row(L"Fade speed", kWDdLayerPopupFadeSpeed, ix, iw);
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 7. Command Bar Groups (experimental)
            if (begin_section(kWSecCmdBarGroups, L"Command Bar Groups", true, kWChkExpCmdBarGroups, 0, 0, g0)) {
                add_help(L"Keep separate groups of pinned items on CSP's top Command Bar and switch via the bar dropdown, mouse wheel, or hotkey.", ix, y, iw, 0, 6);
                if (ext.exp_command_bar_groups) {
                    add_dd_row(L"Bar switcher", kWDdCmdBarPillPos, ix, iw);
                    add_hk_row(L"Next group", 5, ext.cmdbar_group_next_hotkey, L"None", kWBtnCmdBarNextHotkey, kWBtnCmdBarNextHotkeyReset, ix, iw);
                    add_hk_row(L"Open menu",  6, ext.cmdbar_group_menu_hotkey, L"None", kWBtnCmdBarMenuHotkey, kWBtnCmdBarMenuHotkeyReset, ix, iw);
                    wchar_t cbuf[160]{};
                    if (s_on_cmdbar_status_) s_on_cmdbar_status_(cbuf, 160);
                    if (cbuf[0]) {
                        widgets_.push_back({ kWLblCmdBarStatus, WKind::SubLabel, { ix, y, ix + iw, y + 18 }, cbuf, 0, false, true });
                        y += 20;
                    }
                    widgets_.push_back({ kWBtnCmdBarOpenMenu, WKind::Button, { ix, y, ix + std::min(iw, 150), y + 24 }, L"Manage Groups\x2026", 0 });
                    y += 28;
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 8. Shift-Line Pressure (experimental)
            if (begin_section(kWSecShiftLinePressure, L"Shift-Line Pressure", true, kWChkExpShiftLinePressure, 0, 0, g0)) {
                add_help(L"Shift-drawn straight brush lines follow your stylus pressure at each endpoint instead of full 100% pressure. Mouse clicks stay unchanged.", ix, y, iw, 0, 6);
                if (ext.exp_shift_line_pressure) {
                    add_dd_row(L"Min pressure", kWDdShiftLineMinPressure, ix, iw);
                    add_dd_row(L"Max pressure", kWDdShiftLineMaxPressure, ix, iw);
                    add_chk(kWChkExpShiftLineAngleSnap, L"Angle snap while holding modifier", ix, y, iw, true); y += 20;
                    add_help(ext.shift_line_snap_mod == 1u
                                 ? L"Hold Shift+Alt as you place the line's end to snap it to the angle step. Shift+Alt stays a straight line instead of switching tools."
                                 : L"Hold Shift+Ctrl as you place the line's end to snap it to the angle step. Shift+Ctrl stays a straight line instead of Select Layer.",
                             ix, y, iw, 22, 4);
                    if (ext.shift_line_angle_snap) {
                        add_dd_row(L"Snap modifier", kWDdShiftLineSnapMod, ix, iw);
                        add_dd_row(L"Snap angle", kWDdShiftLineSnapAngle, ix, iw);
                    }
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 9. Brush Size Lock (experimental)
            if (begin_section(kWSecBrushSizeLock, L"Brush Size Lock", true, kWChkExpBrushSizeLock, 0, 0, g0)) {
                add_help(L"Adds a lock icon beside the Brush Size slider in Tool Property to prevent accidental resizing (shortcuts, Ctrl+Alt+Drag, presets, slider) per sub-tool.", ix, y, iw, 0, 6);
                if (ext.exp_brush_size_lock) {
                    add_hk_row(L"Toggle lock", 7, ext.brush_size_lock_hotkey, L"None", kWBtnBrushLockHotkey, kWBtnBrushLockHotkeyReset, ix, iw);
                    wchar_t bbuf[160]{};
                    if (s_on_brush_lock_status_) s_on_brush_lock_status_(bbuf, 160);
                    if (bbuf[0]) {
                        widgets_.push_back({ kWLblBrushLockStatus, WKind::SubLabel, { ix, y, ix + iw, y + 18 }, bbuf, 0, false, true });
                        y += 20;
                    }
                    widgets_.push_back({ kWBtnBrushLockUnlockAll, WKind::Button, { ix, y, ix + std::min(iw, 130), y + 24 }, L"Unlock All Tools", 0 });
                    y += 28;
                } else {
                    add_help(L"Off. Tick the box above to see its options.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }
        }
        // ====================================================================
        // TAB 1: PERFORMANCE
        // ====================================================================
        else if (active_tab_ == 1) {
            int g0 = 0;
            const bool gpu_on = gpu_rendering_allowed(live_ext());

            // 0. GPU / CPU drawing switch: always visible, because it is what someone looks for when drawing breaks
            {
                const int sx = gx + 2, sw = gw - 4;
                Widget lbl{ kWLblDrawWith, WKind::Label, { sx, y, sx + sw, y + 20 }, L"Draw the canvas with" };
                lbl.caveat = true; // experimental
                widgets_.push_back(std::move(lbl));
                y += 23;
                const int half = sw / 2;
                add_btn(kWBtnDrawGpu, L"GPU", sx,        y, half,          gpu_on,  24);
                add_btn(kWBtnDrawCpu, L"CPU", sx + half, y, sw - half,     !gpu_on, 24);
                y += 29;
                const wchar_t* why = (live_ext().gpu_rendering != 0) ? gpu_fault_user_text(GpuHealth::get().reason()) : L"";
                if (why[0]) {
                    const int ch = measure_sub_h(why, sw);
                    Widget st{ kWLblGpuStatus, WKind::SubLabel, { sx, y, sx + sw, y + ch }, why };
                    st.caveat = true;
                    widgets_.push_back(std::move(st));
                    y += ch + 8;
                } else {
                    add_help(gpu_on
                                 ? L"GPU is faster. Switch to CPU if the canvas or Timeline flickers, goes blank or shows wrong colors."
                                 : L"CPU draws everything. The GPU options are hidden and come back as you left them.",
                             sx, y, sw, 0, 8);
                }
            }

            // 1. Canvas and viewport
            {
                const int on = (get_checkbox_value(kWChkSmoothViewport) ? 1 : 0) +
                               (get_checkbox_value(kWChkRotDragPivot) ? 1 : 0) +
                               (get_checkbox_value(kWChkExpRotDoubleTap) ? 1 : 0) +
                               (get_checkbox_value(kWChkFastViewMerged) ? 1 : 0);
                if (begin_section(kWSecPerfView, L"Canvas and viewport", false, kWNone, on, 4, g0)) {
                    add_chk_num(kWChkSmoothViewport, L"Smooth zoom and rotate", kEdtSmoothSpeed, 46, L"speed", 38);
                    add_help(L"Glides between zoom levels. 4 is slow, 11 is quick, 45 is instant.", ix, y, iw, 22, 6);

                    add_chk(kWChkRotDragPivot, L"Rotate around where the drag starts", ix, y, iw); y += 20;
                    add_help(L"Turn off to rotate around the canvas center, as CSP does.", ix, y, iw, 22, 6);

                    add_chk_num(kWChkExpRotDoubleTap, L"Wider double-tap to reset rotation", kEdtRotDtapPx, 40, L"px", 20, true /* experimental */);
                    add_help(L"Widens the tap area (px) when double-tapping with mouse or stylus while rotating (R or Shift+Space).", ix, y, iw, 22, 6);

                    add_chk(kWChkFastViewMerged, L"Fast pan, zoom and rotate", ix, y, iw); y += 20;
                    add_help(L"Uses every CPU core to redraw the canvas as it moves. Turn off if guides or overlays flicker.", ix, y, iw, 22, 4);
                    end_section(g0);
                }
            }

            // 2. Painting and layers
            {
                const int on = (get_checkbox_value(kWChkCompCache) ? 1 : 0) +
                               (get_checkbox_value(kWChkFastBlendMerged) ? 1 : 0) +
                               (get_checkbox_value(kWChkExpBicubicAvx2) ? 1 : 0) +
                               ((gpu_on && get_checkbox_value(kWChkExpGpuBicubic)) ? 1 : 0) +
                               (get_checkbox_value(kWChkExpBrushColorSuite) ? 1 : 0) +
                               (get_checkbox_value(kWChkFast3DMerged) ? 1 : 0) +
                               (get_checkbox_value(kWChkSlabPool) ? 1 : 0);
                if (begin_section(kWSecPerfPaint, L"Painting and layers", false, kWNone, on, gpu_on ? 7 : 6, g0)) {
                    add_chk_num(kWChkCompCache, L"Frame and tile cache", kEdtCompCacheMb, 54, L"MB", 24);
                    add_help(L"Keeps finished frames in memory so playback and scrubbing skip redrawing. Lower the limit if memory is tight.", ix, y, iw, 22, 6);

                    add_chk(kWChkFastBlendMerged, L"Fast layer blending", ix, y, iw); y += 20;
                    add_help(L"Blends layers on every CPU core. Turn off if a folder or effect blends wrong.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpBicubicAvx2, L"Fast keyframe transforms", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"AVX2 bit-exact bicubic resampling for animated keyframes and layer transforms. Turn off if transformed edges look wrong.", ix, y, iw, 22, 6);

                    if (gpu_on) {
                        add_chk(kWChkExpGpuBicubic, L"GPU keyframe transforms", ix, y, iw, true /* experimental */); y += 20;
                        add_help(L"Caches layer tiles in VRAM and runs bit-exact D3D11 compute resampling for keyframed animation. Turn off if GPU memory is tight.", ix, y, iw, 22, 6);
                    }

                    add_chk(kWChkExpBrushColorSuite, L"Fast brush strokes", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Turn off if pen pressure, zoomed-out previews or color-managed previews look off.", ix, y, iw, 22, 6);

                    add_chk(kWChkFast3DMerged, L"Fast 3D layers", ix, y, iw); y += 20;
                    add_help(L"Turn off, then press Refresh canvas, if a 3D layer draws blank or striped.", ix, y, iw, 22, 4);

                    if (add_more(kWMorePaint, L"More options", ix, iw)) {
                        add_chk_num(kWChkSlabPool, L"Reuse tile memory", kEdtSlabPoolMb, 54, L"MB", 24);
                        add_help(L"Keeps freed canvas memory ready for the next stroke. Lower the limit if Windows runs short.", ix, y, iw, 22, 4);
                    }
                    end_section(g0);
                }
            }

            // 3. Animation playback
            {
                const int on = ((gpu_on && get_checkbox_value(kWChkExpGpuPlayback)) ? 1 : 0) +
                               ((gpu_on && get_checkbox_value(kWChkExpGpuPlaybackPose3d)) ? 1 : 0) +
                               ((gpu_on && get_checkbox_value(kWChkExpGpuPlaybackCanon3d)) ? 1 : 0) +
                               (get_checkbox_value(kWChkPlayTimer) ? 1 : 0) +
                               (get_checkbox_value(kWChkPlayVsync) ? 1 : 0) +
                               (get_checkbox_value(kWChkExpTimelineUiSuite) ? 1 : 0) +
                               ((gpu_on && get_checkbox_value(kWChkExpGpuTimeline)) ? 1 : 0) +
                               (get_checkbox_value(kWChkExpFpsRenderDetails) ? 1 : 0);
                if (begin_section(kWSecPerfPlay, L"Animation playback", false, kWNone, on, gpu_on ? 8 : 4, g0)) {
                    if (gpu_on) {
                    add_chk(kWChkExpGpuPlayback, L"GPU playback renderer", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Composites animation frames on your GPU for instant playback without CPU pre-rendering. Turn off if a layer blends wrong or GPU memory is tight.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpGpuPlaybackPose3d, L"Keep 3D poses in GPU memory", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Replays animated 3D layers from GPU memory on later loops instead of re-rendering them. Turn off if a 3D layer shows an old pose.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpGpuPlaybackCanon3d, L"Render panned 3D once", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Renders a 3D layer that its folder slides across the canvas once, then only the newly exposed edge each frame. Turn off if a sliding 3D layer shows seams.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpGpuTimeline, L"GPU Timeline", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Draws the Timeline on your GPU while you scrub, play, pan, zoom, or drag loop points. Turn off if the Timeline flickers or looks stale.", ix, y, iw, 22, 6);
                    } // gpu_on

                    add_chk_num(kWChkPlayTimer, L"Precise playback timer", kEdtPlayTimerMs, 46, L"ms", 22);
                    add_help(L"Steadier frame pacing. 1 ms works best.", ix, y, iw, 22, 6);

                    add_chk(kWChkPlayVsync, L"Tear-free playback", ix, y, iw); y += 20;
                    add_help(L"Syncs frames to your monitor. Turn off if playback feels capped with monitors of different refresh rates.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpTimelineUiSuite, L"Fast Timeline drawing", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Turn off if ruler ticks or cel names look clipped or stale.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpFpsRenderDetails, L"Show render details next to FPS", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Shows render mode, frame time, and GPU details beside Clip Studio Paint's playback FPS box.", ix, y, iw, 22, 4);
                    end_section(g0);
                }
            }

            // 4. Interface
            {
                const int on = (get_checkbox_value(kWChkDragTurbo) ? 1 : 0) +
                               (get_checkbox_value(kWChkFreezeKill) ? 1 : 0);
                if (begin_section(kWSecPerfUi, L"Interface", false, kWNone, on, 2, g0)) {
                    add_chk(kWChkDragTurbo, L"Smooth palette and window dragging", ix, y, iw); y += 20;
                    add_help(L"Turn off if a floating palette jumps between monitors with different scaling.", ix, y, iw, 22, 6);

                    add_chk(kWChkFreezeKill, L"Less lag on copy, paste and undo", ix, y, iw); y += 20;
                    add_help(L"Turn off if a tooltip stops appearing.", ix, y, iw, 22, 4);
                    end_section(g0);
                }
            }

            // 5. Files and startup
            {
                const int on = (get_checkbox_value(kWChkFastClipLoadMerged) ? 1 : 0) +
                               (get_checkbox_value(kWChkExpSaveSwapSuite) ? 1 : 0) +
                               (get_checkbox_value(kWChkFastStartMerged) ? 1 : 0);
                if (begin_section(kWSecPerfFiles, L"Files and startup", false, kWNone, on, 3, g0)) {
                    add_chk(kWChkFastClipLoadMerged, L"Fast .clip loading", ix, y, iw); y += 20;
                    add_help(L"Turn off only if another program reads the same open file.", ix, y, iw, 22, 6);

                    add_chk(kWChkExpSaveSwapSuite, L"Fast .clip saving", ix, y, iw, true /* experimental */); y += 20;
                    add_help(L"Also speeds up undo snapshots. Turn off if a save or an undo step looks wrong.", ix, y, iw, 22, 6);

                    add_chk(kWChkFastStartMerged, L"Faster startup", ix, y, iw); y += 20;
                    add_help(L"Skips empty font scans and preloads brushes and plugins in the background.", ix, y, iw, 22, 4);
                    end_section(g0);
                }
            }
        }
        // ====================================================================
        // TAB 2: GENERAL
        // ====================================================================
        else {
            int g0 = 0;

            // 1. Hotkeys
            if (begin_section(kWSecGenHotkeys, L"Hotkeys", false, kWNone, 0, 0, g0)) {
                add_hk_row(L"Turbo on/off",   4, ext.turbo_toggle_hotkey,   L"None", kWBtnTurboToggleHotkey,   kWBtnTurboToggleReset,   ix, iw);
                add_hk_row(L"Refresh canvas", 3, ext.refresh_canvas_hotkey, L"None", kWBtnRefreshCanvasHotkey, kWBtnRefreshCanvasReset, ix, iw);
                add_help(L"Show or hide this panel with Ctrl+Alt+T", ix, y, iw, 0, 4);
                add_chk(kWChkExpDisableAltMenu, L"Tapping Alt does not open the menu", ix, y, iw, true /* experimental */); y += 20;
                add_help(L"Alt shortcuts, Alt+F4 and clicking the menu bar still work.", ix, y, iw, 22, 4);
                end_section(g0);
            }

            // 2. Panel
            if (begin_section(kWSecGenPanel, L"Panel", false, kWNone, 0, 0, g0)) {
                add_chk(kWChkOpenOnStart, L"Open this panel when CSP starts",            ix, y, iw); y += 22;
                add_chk(kWChkTitleTag,    L"Show [Turbo] in the title bar",              ix, y, iw); y += 22;
                add_chk(kWChkHotkeyBeep,  L"Play sound when Turbo switches on or off",   ix, y, iw); y += 22;
                add_chk(kWChkToolSounds,  L"Play sound chimes for tools",                ix, y, iw); y += 20;
                add_help(L"Soft confirmation chimes for Smart Fill leak actions and other tools.", ix, y, iw, 22, 4);
                end_section(g0);
            }

            // 2b. Bug Reports & Logs (experimental tag for the first week of drawing time)
            if (begin_section(kWSecBugReport, L"Bug Reports & Logs", true, kWNone, 0, 0, g0)) {
                add_help(L"Saves what CSP Turbo recorded just before a problem, ready to attach to a GitHub bug report.",
                         ix, y, iw, 0, 6);
                add_dd_row(L"Time frame", kWDdBugLogTimeframe, ix, iw);

                wchar_t save_lbl[40]{};
                bool    busy = false;
                if (s_on_bug_log_button_) s_on_bug_log_button_(save_lbl, 40, &busy);   // "Save log..." / "Preparing..." / "Saving..."
                if (!save_lbl[0]) wcsncpy_s(save_lbl, L"Save log\x2026", _TRUNCATE);

                if (iw >= 206) {                       // panel_w >= 256: side by side
                    const int bw = ((iw - 6) * 56) / 100;
                    add_btn(kWBtnSaveBugLog,    save_lbl,       ix,          y, bw,          !busy);
                    add_btn(kWBtnOpenBugLogDir, L"Open folder", ix + bw + 6, y, iw - bw - 6, false);
                    y += 28;
                } else {                               // narrow: stacked, full width
                    add_btn(kWBtnSaveBugLog,    save_lbl,       ix, y, iw, !busy); y += 26;
                    add_btn(kWBtnOpenBugLogDir, L"Open folder", ix, y, iw, false); y += 28;
                }

                wchar_t st[200]{};
                if (s_on_bug_log_status_) s_on_bug_log_status_(st, 200);
                if (st[0]) {
                    add_help(st, ix, y, iw, 0, 4);                        // word-wrapped, measured height
                    if (!widgets_.empty()) widgets_.back().id = kWLblBugLogStatus;
                }
                add_help(L"Usernames, local paths, and artwork filenames are automatically redacted for GitHub.",
                         ix, y, iw, 0, 4);
                end_section(g0);
            }

            // 3. Side-by-Side Panel Docking (experimental)
            if (begin_section(kWSecVerticalPanelDock, L"Side-by-Side Panel Docking", true, kWChkExpVerticalPanelDock, 0, 0, g0)) {
                add_help(L"Drag a panel to the left or right edge of any docked panel to dock them side by side with a vertical divider.", ix, y, iw, 0, 6);
                if (ext.exp_vertical_panel_dock) {
                    add_dd_row(L"Minimum panel width", kWDdVerticalDockMinWidth, ix, iw);
                } else {
                    add_help(L"Off. Tick the box above to enable side-by-side panel docking.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 3b. Double-tap a dock header bar to collapse or expand it (experimental)
            if (begin_section(kWSecHeaderDblTapCollapse, L"Double-Tap Header Bar to Collapse Dock", true,
                              kWChkExpDoubleTapHeaderCollapse, 0, 0, g0)) {
                add_help(L"Double-tap any docked panel's header bar or semi-collapsed strip with mouse or stylus to collapse or expand it.", ix, y, iw, 0, 6);
                if (ext.exp_double_tap_header_collapse) {
                    add_dd_row(L"Collapse to", kWDdHeaderDblTapTarget, ix, iw);
                } else {
                    add_help(L"Off. Tick the box above to enable double-tap dock header collapse.", ix, y, iw, 0, 4);
                }
                end_section(g0);
            }

            // 4. Layer palette: dim eye icon on empty layers (experimental)
            if (begin_section(kWSecLayerEye, L"Dim Eye on Empty Layers", true, kWChkExpDimEmptyLayerEye, 0, 0, g0)) {
                add_help(L"Dims the eye icon in the Layer palette for layers with no pixels. Folders dim when everything inside is empty.", ix, y, iw, 0, 4);
                end_section(g0);
            }

#ifndef CSP_TURBO_SINGLE_DLL
            // 3. Developer (folded shut by default; hidden in single-DLL end-user builds)
            if (begin_section(kWSecGenDev, L"Developer", false, kWNone, 0, 0, g0)) {
                add_chk(kWChkAutoHotReload, L"Reload new builds without a restart", ix, y, iw); y += 20;
                add_help(L"A reload empties the frame cache, so the first scrub after it is slower.", ix, y, iw, 22, 6);
                add_btn(kWBtnHotReloadNow, L"Reload now", ix, y, std::min(150, iw), false); y += 28;
                end_section(g0);
            }
#endif
        }

        add_help(L"Changes apply right away and save to csp_turbo.ini", gx + 2, y, gw - 4, 0, 10);

        if (measure_dc) {
            if (measure_old_font) SelectObject(measure_dc, measure_old_font);
            ReleaseDC(nullptr, measure_dc);
        }
        content_h_ = y;
    }

    bool reposition_edits() {
        if (!panel_hwnd_) return false;
        RECT cr{};
        GetClientRect(panel_hwnd_, &cr);
        const int vw = cr.right - cr.left;
        const int vh = cr.bottom - cr.top;
        const int max_right = std::max(0, vw - ((content_h_ > vh) ? 15 : 2));
        static constexpr int kAllEdits[] = {
            kEdtRuleNamePat, kEdtSmartGap, kEdtHistDebounce, kEdtHistIdleSec,
            kEdtHistBudgetMb, kEdtHistRetDays, kEdtCompCacheMb, kEdtSlabPoolMb, kEdtPlayTimerMs,
            kEdtSmoothSpeed, kEdtRotDtapPx
        };
        bool any_changed = false;
        HDWP hdwp = nullptr;
        for (size_t idx = 0; idx < sizeof(kAllEdits) / sizeof(kAllEdits[0]); ++idx) {
            const int eid = kAllEdits[idx];
            HWND ed = GetDlgItem(panel_hwnd_, eid);
            if (!ed) continue;
            const Widget* matched = nullptr;
            for (const auto& w : widgets_) {
                if (w.kind == WKind::EditFrame && w.edit_id == eid) {
                    matched = &w;
                    break;
                }
            }
            bool visible = false;
            int ex = -64, ey = -64, ew = 40, eh = 16;
            if (matched) {
                const int sy0 = matched->rc.top - scroll_y_ + 3;
                const int sy1 = matched->rc.bottom - scroll_y_ - 3;
                const int rx0 = matched->rc.left + 5;
                const int rx1 = std::min<int>(static_cast<int>(matched->rc.right) - 5, max_right - 2);
                visible = (sy0 >= s_scroll_top_y_ + 2 && sy1 <= vh - 2 && sy1 > sy0 && rx0 >= 2 && (rx1 - rx0) >= 12);
                ex = visible ? rx0 : -64;
                ey = visible ? sy0 : -64;
                ew = visible ? (rx1 - rx0) : 40;
                eh = visible ? std::max(10, sy1 - sy0) : 16;
            }
            // Skip Win32 DeferWindowPos if this edit's visibility & rect are unchanged (kills resize/dock stutter!)
            // edit_cache_[10] is Gen-0 member layout: edits past it use the static side cache.
            auto& prev = (idx < 10) ? edit_cache_[idx] : s_edit_cache_tail_[(idx - 10) % kEditCacheTail];
            if (prev.init && prev.visible == visible &&
                (!visible || (prev.x == ex && prev.y == ey && prev.w == ew && prev.h == eh))) {
                continue;
            }
            prev = { true, visible, ex, ey, ew, eh };
            any_changed = true;
            if (!hdwp) hdwp = BeginDeferWindowPos(static_cast<int>(sizeof(kAllEdits) / sizeof(kAllEdits[0])));
            const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW |
                               (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, ed, nullptr, ex, ey, ew, eh, flags);
            } else {
                SetWindowPos(ed, nullptr, ex, ey, ew, eh, flags);
            }
        }
        if (hdwp) EndDeferWindowPos(hdwp);
        return any_changed;
    }

    bool get_checkbox_value(WidgetId id) const noexcept {
        switch (id) {
            case kWChkAutoTool:        return cfg_.feature_auto_tool_switch;
            case kWChkSmartFill:       return cfg_.feature_smart_fill;
            case kWChkSmartCspSliders: return cfg_.smart_fill_use_csp_sliders;
            case kWChkFileHistory:     return cfg_.feature_file_history;
            case kWChkHistAtomicSave:  return cfg_.history_atomic_save;
            case kWChkHistCrashPrompt: return cfg_.history_crash_prompt;
            case kWChkHistReplaceAR:   return cfg_.history_replace_stock_autorecovery;
            case kWChkMasterEnable:    return live_cfg_ptr_ ? live_cfg_ptr_->enabled : cfg_.enabled;
            case kWChkSmoothViewport:  return cfg_.smooth_zoom_rotate;
            case kWChkRotDragPivot:    return cfg_.rotate_from_drag_start;
            case kWChkCompCache:       return cfg_.accel_composite_cache;
            case kWChkDirectRen:       return cfg_.accel_direct_renderer;
            case kWChkViewportMt:      return cfg_.accel_screen_blit_mt && cfg_.accel_screen_blit_batch;
            case kWChkSpinlock:        return cfg_.accel_spinlock_ttas;
            case kWChkNearestAvx2:     return cfg_.accel_viewport_nearest;
            case kWChkSlabPool:        return cfg_.accel_tile_slab_pool;
            case kWChkPlayTimer:       return cfg_.accel_timeline_timer;
            case kWChkPlayVsync:       return cfg_.playback_vsync;
            case kWChkDragTurbo:       return cfg_.accel_win32_ui_guards;
            case kWChkGl3DTurbo:       return cfg_.accel_gl_unpremul_avx2;
            case kWChkMacro3D:         return cfg_.accel_3d_macro_tile;
            case kWChkFreezeKill:      return cfg_.accel_pref_cache && cfg_.accel_tooltip_storm_guard;
            case kWChkFastClipDb:      return cfg_.accel_extchunk_cache && cfg_.sqlite_clip_exclusive;
            case kWChkFastInflate:     return cfg_.accel_fast_inflate;
            case kWChkAvx2Adler:       return cfg_.accel_avx2_adler32;
            case kWChkSeqFileIo:       return cfg_.accel_seq_file_io;
            case kWChkStartupFontSkip: return cfg_.accel_startup_font_skip;
            case kWChkStartupPrefetch: return cfg_.accel_startup_prefetch;
            case kWChkOpenOnStart:     return cfg_.features_panel_open_on_start;
            case kWChkTitleTag:        return cfg_.startup_title_tag;
            case kWChkHotkeyBeep:      return cfg_.hotkey_beep;
            case kWChkToolSounds:      return live_ext().tool_sounds_enabled;
            case kWChkAutoHotReload:   return cfg_.auto_hot_reload;
            case kWChkExpBrushDrawTurbo:return live_ext().exp_brush_draw_turbo;
            case kWChkExpGlStateShadow:return cfg_.accel_gl_state_shadow;
            case kWChkExpRender3DCache:return live_ext().exp_render3d_tile_cache;
            case kWChkExpFastClipSave: return live_ext().exp_fast_clip_save;
            case kWChkExpSwapFastZlib: return live_ext().exp_swap_fast_zlib;
            case kWChkExpBrushEngineAvx2: return live_ext().exp_brush_engine_avx2;
            case kWChkExpMipmapAvx2:   return live_ext().exp_mipmap_avx2;
            case kWChkExpTimelineUiTurbo: return live_ext().exp_timeline_ui_turbo;
            case kWChkExpColorMathAvx2:return live_ext().exp_color_math_avx2;
            case kWChkExpTimelineCelCache: return live_ext().exp_timeline_cel_cache;
            case kWChkExpViewportBilinearScanline: return live_ext().exp_viewport_bilinear_scanline;
            case kWChkExpViewport120FpsPacer:      return live_ext().exp_viewport_120fps_pacer;
            case kWChkExpViewportAreaBoxScanline:  return live_ext().exp_viewport_areabox_scanline;
            case kWChkExpViewportFastBlit:         return live_ext().exp_viewport_fast_blit;
            case kWChkExpViewportD3D11Flip:        return live_ext().exp_viewport_d3d11_flip;
            case kWChkExpGuideLayerCache:          return live_ext().exp_guide_layer_cache;
            case kWChkExpBicubicAvx2:              return live_ext().exp_bicubic_resample_avx2;
            case kWChkExpGpuBicubic:               return live_ext().exp_gpu_bicubic_resample;
            case kWChkExpGpuPlayback:              return live_ext().exp_gpu_playback;
            case kWChkExpGpuPlaybackPose3d:        return live_ext().exp_gpu_playback_pose3d != 0;
            case kWChkExpGpuPlaybackCanon3d:       return live_ext().exp_gpu_playback_canon3d != 0;
            case kWChkExpGpuTimeline:              return live_ext().exp_gpu_timeline;
            case kWChkExpFpsRenderDetails:         return live_ext().exp_fps_render_details;
            case kWChkExpRotDoubleTap:             return live_ext().exp_rotate_double_tap_reset != 0;
            case kWChkExpViewportSuite: {
                const auto& e = live_ext();
                return e.exp_viewport_bilinear_scanline || e.exp_viewport_120fps_pacer ||
                       e.exp_viewport_areabox_scanline || e.exp_viewport_fast_blit ||
                       e.exp_guide_layer_cache;
            }
            case kWChkExpBrushColorSuite: {
                const auto& e = live_ext();
                return e.exp_brush_draw_turbo || e.exp_brush_engine_avx2 ||
                       e.exp_mipmap_avx2 || e.exp_color_math_avx2;
            }
            case kWChkExpTimelineUiSuite: {
                const auto& e = live_ext();
                return e.exp_timeline_ui_turbo || e.exp_timeline_cel_cache;
            }
            case kWChkExpSaveSwapSuite: {
                const auto& e = live_ext();
                return e.exp_fast_clip_save || e.exp_swap_fast_zlib;
            }
            case kWChkExp3DSuite: {
                const auto& e = live_ext();
                return cfg_.accel_gl_state_shadow || cfg_.accel_3d_macro_tile || e.exp_render3d_tile_cache;
            }
            case kWChkScrubEnable:     return cfg_.feature_playback_scrub;
            case kWChkScrubMods:       return cfg_.playback_scrub_quick_switch == 0;
            case kWChkScrubHud:        return cfg_.playback_scrub_hud;
            case kWChkScrubMute:       return cfg_.playback_scrub_mute_audio;
            case kWChkScrubInvert:     return cfg_.playback_scrub_invert;
            case kWChkPlayLmbDragScrub:return live_ext().playback_lmb_drag_scrub;
            case kWChkPlayAltResume:   return live_ext().playback_alt_click_resume;
            case kWChkPlayClickHud:    return live_ext().playback_click_hud;
            case kWChkRedoEnable:      return live_ext().feature_redo_recovery;
            case kWChkRedoHud:         return live_ext().redo_recovery_hud;
            case kWChkRedoBeep:        return live_ext().redo_recovery_beep;
            case kWChkTempLoopEnable:  return live_ext().feature_temp_loop;
            case kWChkTempLoopDragBand:return live_ext().temp_loop_drag_band;
            case kWChkExpActionsEnable:return live_ext().feature_expanded_actions;
            case kWChkExpActionsToast: return live_ext().expanded_actions_toast;
            case kWChkTlFolderClick:   return live_ext().feature_timeline_folder_click;
            case kWChkExpTlLayerSelParity: return live_ext().exp_timeline_layer_sel_parity;
            case kWChkExpTlViewMemory: return live_ext().exp_remember_timeline_view;
            case kWChkExpSmartFillRetroUnfill: return live_ext().exp_smart_fill_retro_unfill;
            case kWChkSmartFillGapSuggestions: return live_ext().smart_fill_gap_suggestions != 0u;
            case kWChkSmartFillFreehandDam:    return live_ext().smart_fill_freehand_dam != 0;
            case kWChkExpSmartFillQuickUnfill: return live_ext().exp_smart_fill_quick_unfill;
            case kWChkExpLayerSelectPopup:     return live_ext().exp_layer_select_popup;
            case kWChkExpCmdBarGroups:         return live_ext().exp_command_bar_groups;
            case kWChkExpShiftLinePressure:    return live_ext().exp_shift_line_pressure;
            case kWChkExpShiftLineAngleSnap:   return live_ext().shift_line_angle_snap;
            case kWChkExpBrushSizeLock:        return live_ext().exp_brush_size_lock;
            case kWChkExpVerticalPanelDock:    return live_ext().exp_vertical_panel_dock;
            case kWChkExpDimEmptyLayerEye:     return live_ext().exp_dim_empty_layer_eye;
            case kWChkExpDoubleTapHeaderCollapse: return live_ext().exp_double_tap_header_collapse != 0;
            case kWChkExpDisableAltMenu:       return live_ext().exp_disable_alt_menu != 0;
            case kWChkFastViewMerged: {
                const auto& e = live_ext();
                return cfg_.accel_screen_blit_mt || cfg_.accel_viewport_nearest ||
                       e.exp_viewport_bilinear_scanline || e.exp_viewport_120fps_pacer ||
                       e.exp_viewport_areabox_scanline || e.exp_viewport_fast_blit ||
                       e.exp_guide_layer_cache;
            }
            case kWChkFastBlendMerged:
                return cfg_.accel_direct_renderer || cfg_.accel_spinlock_ttas;
            case kWChkFast3DMerged:
                return cfg_.accel_gl_unpremul_avx2 || cfg_.accel_gl_state_shadow ||
                       cfg_.accel_gl_readpixels_flush || live_ext().exp_render3d_tile_cache;
            case kWChkFastClipLoadMerged:
                return cfg_.accel_extchunk_cache || cfg_.sqlite_clip_exclusive || cfg_.accel_area_resample ||
                       cfg_.accel_fast_inflate || cfg_.accel_avx2_adler32 || cfg_.accel_seq_file_io;
            case kWChkFastStartMerged:
                return cfg_.accel_startup_font_skip || cfg_.accel_startup_prefetch;
            case kWChkScrubNoteMerged:
                return cfg_.playback_scrub_hud || live_ext().playback_click_hud;
            default:                   return false;
        }
    }

    void toggle_checkbox(WidgetId id) {
        switch (id) {
            case kWChkAutoTool:        cfg_.feature_auto_tool_switch   = !cfg_.feature_auto_tool_switch; break;
            case kWChkSmartFill:       cfg_.feature_smart_fill         = !cfg_.feature_smart_fill; break;
            case kWChkSmartCspSliders: cfg_.smart_fill_use_csp_sliders = !cfg_.smart_fill_use_csp_sliders; break;
            case kWChkFileHistory:     cfg_.feature_file_history       = !cfg_.feature_file_history; break;
            case kWChkHistAtomicSave:  cfg_.history_atomic_save        = !cfg_.history_atomic_save; break;
            case kWChkHistCrashPrompt: cfg_.history_crash_prompt       = !cfg_.history_crash_prompt; break;
            case kWChkHistReplaceAR:   cfg_.history_replace_stock_autorecovery = !cfg_.history_replace_stock_autorecovery; break;
            case kWChkMasterEnable:
                if (live_cfg_ptr_) cfg_.enabled = live_cfg_ptr_->enabled;
                cfg_.enabled = !cfg_.enabled;
                break;
            case kWChkSmoothViewport:  cfg_.smooth_zoom_rotate         = !cfg_.smooth_zoom_rotate; break;
            case kWChkRotDragPivot:    cfg_.rotate_from_drag_start     = !cfg_.rotate_from_drag_start; break;
            case kWChkCompCache:       cfg_.accel_composite_cache      = !cfg_.accel_composite_cache; break;
            case kWChkDirectRen:       cfg_.accel_direct_renderer      = !cfg_.accel_direct_renderer; break;
            case kWChkViewportMt: {
                const bool nv = !(cfg_.accel_screen_blit_mt && cfg_.accel_screen_blit_batch);
                cfg_.accel_screen_blit_mt     = nv;
                cfg_.accel_screen_blit_batch  = nv;
                cfg_.accel_clear_rect_mt      = nv;
                cfg_.accel_composite_rect_mt  = nv;
                cfg_.accel_fill_rect_mt       = nv;
                cfg_.accel_copy_rect_mt       = nv;
                break;
            }
            case kWChkSpinlock:        cfg_.accel_spinlock_ttas        = !cfg_.accel_spinlock_ttas; break;
            case kWChkNearestAvx2:     cfg_.accel_viewport_nearest     = !cfg_.accel_viewport_nearest; break;
            case kWChkSlabPool:        cfg_.accel_tile_slab_pool       = !cfg_.accel_tile_slab_pool; break;
            case kWChkPlayTimer:       cfg_.accel_timeline_timer       = !cfg_.accel_timeline_timer; break;
            case kWChkPlayVsync:       cfg_.playback_vsync             = !cfg_.playback_vsync; break;
            case kWChkDragTurbo:       cfg_.accel_win32_ui_guards      = !cfg_.accel_win32_ui_guards; break;
            case kWChkGl3DTurbo:
                cfg_.accel_gl_unpremul_avx2 = !cfg_.accel_gl_unpremul_avx2;
                break;
            case kWChkMacro3D:         cfg_.accel_3d_macro_tile        = !cfg_.accel_3d_macro_tile; break;
            case kWChkFreezeKill: {
                const bool nv = !(cfg_.accel_pref_cache && cfg_.accel_tooltip_storm_guard);
                cfg_.accel_pref_cache          = nv;
                cfg_.accel_schema_cache        = nv;
                cfg_.accel_tooltip_storm_guard = nv;
                cfg_.accel_invalidate_coalesce = nv;
                cfg_.accel_ancestor_flag_walk  = nv;
                cfg_.accel_bounds_scan_avx2    = nv;
                cfg_.accel_uniform_tile_avx2   = nv;
                cfg_.accel_ui_tree_visible     = nv;
                cfg_.accel_toolopt_coalesce    = nv;
                break;
            }
            case kWChkFastClipDb: {
                const bool nv = !(cfg_.accel_extchunk_cache && cfg_.sqlite_clip_exclusive);
                cfg_.accel_extchunk_cache  = nv;
                cfg_.sqlite_clip_exclusive = nv;
                cfg_.accel_area_resample   = nv;
                break;
            }
            case kWChkFastInflate:     cfg_.accel_fast_inflate         = !cfg_.accel_fast_inflate; break;
            case kWChkAvx2Adler:       cfg_.accel_avx2_adler32         = !cfg_.accel_avx2_adler32; break;
            case kWChkSeqFileIo:       cfg_.accel_seq_file_io          = !cfg_.accel_seq_file_io; break;
            case kWChkStartupFontSkip: cfg_.accel_startup_font_skip    = !cfg_.accel_startup_font_skip; break;
            case kWChkStartupPrefetch: cfg_.accel_startup_prefetch     = !cfg_.accel_startup_prefetch; break;
            case kWChkOpenOnStart:     cfg_.features_panel_open_on_start = !cfg_.features_panel_open_on_start; break;
            case kWChkTitleTag:        cfg_.startup_title_tag          = !cfg_.startup_title_tag; break;
            case kWChkHotkeyBeep:      cfg_.hotkey_beep                = !cfg_.hotkey_beep; break;
            case kWChkToolSounds:      if (auto* e = live_ext_mut()) e->tool_sounds_enabled = !e->tool_sounds_enabled; break;
            case kWChkAutoHotReload:   cfg_.auto_hot_reload            = !cfg_.auto_hot_reload; break;
            case kWChkExpBrushDrawTurbo:if (auto* e = live_ext_mut()) e->exp_brush_draw_turbo = !e->exp_brush_draw_turbo; break;
            case kWChkExpGlStateShadow: {
                const bool nv = !cfg_.accel_gl_state_shadow;
                cfg_.accel_gl_state_shadow     = nv;
                cfg_.accel_gl_readpixels_flush = nv;
                break;
            }
            case kWChkExpRender3DCache:if (auto* e = live_ext_mut()) e->exp_render3d_tile_cache = !e->exp_render3d_tile_cache; break;
            case kWChkExpFastClipSave: if (auto* e = live_ext_mut()) e->exp_fast_clip_save = !e->exp_fast_clip_save; break;
            case kWChkExpSwapFastZlib: if (auto* e = live_ext_mut()) e->exp_swap_fast_zlib = !e->exp_swap_fast_zlib; break;
            case kWChkExpBrushEngineAvx2: if (auto* e = live_ext_mut()) e->exp_brush_engine_avx2 = !e->exp_brush_engine_avx2; break;
            case kWChkExpMipmapAvx2:   if (auto* e = live_ext_mut()) e->exp_mipmap_avx2 = !e->exp_mipmap_avx2; break;
            case kWChkExpTimelineUiTurbo: if (auto* e = live_ext_mut()) e->exp_timeline_ui_turbo = !e->exp_timeline_ui_turbo; break;
            case kWChkExpColorMathAvx2:if (auto* e = live_ext_mut()) e->exp_color_math_avx2 = !e->exp_color_math_avx2; break;
            case kWChkExpTimelineCelCache: if (auto* e = live_ext_mut()) e->exp_timeline_cel_cache = !e->exp_timeline_cel_cache; break;
            case kWChkExpViewportBilinearScanline: if (auto* e = live_ext_mut()) e->exp_viewport_bilinear_scanline = !e->exp_viewport_bilinear_scanline; break;
            case kWChkExpViewport120FpsPacer:      if (auto* e = live_ext_mut()) e->exp_viewport_120fps_pacer = !e->exp_viewport_120fps_pacer; break;
            case kWChkExpViewportAreaBoxScanline:  if (auto* e = live_ext_mut()) e->exp_viewport_areabox_scanline = !e->exp_viewport_areabox_scanline; break;
            case kWChkExpViewportFastBlit:         if (auto* e = live_ext_mut()) e->exp_viewport_fast_blit = !e->exp_viewport_fast_blit; break;
            case kWChkExpViewportD3D11Flip:        if (auto* e = live_ext_mut()) e->exp_viewport_d3d11_flip = !e->exp_viewport_d3d11_flip; break;
            case kWChkExpGuideLayerCache:          if (auto* e = live_ext_mut()) e->exp_guide_layer_cache = !e->exp_guide_layer_cache; break;
            case kWChkExpBicubicAvx2:              if (auto* e = live_ext_mut()) e->exp_bicubic_resample_avx2 = !e->exp_bicubic_resample_avx2; break;
            case kWChkExpGpuBicubic:               if (auto* e = live_ext_mut()) e->exp_gpu_bicubic_resample = !e->exp_gpu_bicubic_resample; break;
            case kWChkExpGpuPlayback:              if (auto* e = live_ext_mut()) e->exp_gpu_playback = !e->exp_gpu_playback; break;
            case kWChkExpGpuPlaybackPose3d:        if (auto* e = live_ext_mut()) e->exp_gpu_playback_pose3d = e->exp_gpu_playback_pose3d ? 0 : 1; break;
            case kWChkExpGpuPlaybackCanon3d:       if (auto* e = live_ext_mut()) e->exp_gpu_playback_canon3d = e->exp_gpu_playback_canon3d ? 0 : 1; break;
            case kWChkExpGpuTimeline:              if (auto* e = live_ext_mut()) e->exp_gpu_timeline = !e->exp_gpu_timeline; break;
            case kWChkExpFpsRenderDetails:         if (auto* e = live_ext_mut()) e->exp_fps_render_details = !e->exp_fps_render_details; break;
            case kWChkExpRotDoubleTap:             if (auto* e = live_ext_mut()) e->exp_rotate_double_tap_reset = e->exp_rotate_double_tap_reset ? 0u : 1u; break;
            case kWChkExpViewportSuite: {
                if (auto* e = live_ext_mut()) {
                    const bool nv = !get_checkbox_value(kWChkExpViewportSuite);
                    e->exp_viewport_bilinear_scanline = nv;
                    e->exp_viewport_120fps_pacer      = nv;
                    e->exp_viewport_areabox_scanline  = nv;
                    e->exp_viewport_fast_blit         = nv;
                    e->exp_viewport_d3d11_flip        = false; // Disabled in v3.7.64 (6.45ms DWM swapchain lag)
                    e->exp_guide_layer_cache          = nv;
                }
                break;
            }
            case kWChkExpBrushColorSuite: {
                if (auto* e = live_ext_mut()) {
                    const bool nv = !get_checkbox_value(kWChkExpBrushColorSuite);
                    e->exp_brush_draw_turbo  = nv;
                    e->exp_brush_engine_avx2 = nv;
                    e->exp_mipmap_avx2       = nv;
                    e->exp_color_math_avx2   = nv;
                }
                break;
            }
            case kWChkExpTimelineUiSuite: {
                if (auto* e = live_ext_mut()) {
                    const bool nv = !get_checkbox_value(kWChkExpTimelineUiSuite);
                    e->exp_timeline_ui_turbo  = nv;
                    e->exp_timeline_cel_cache = nv;
                }
                break;
            }
            case kWChkExpSaveSwapSuite: {
                if (auto* e = live_ext_mut()) {
                    const bool nv = !get_checkbox_value(kWChkExpSaveSwapSuite);
                    e->exp_fast_clip_save = nv;
                    e->exp_swap_fast_zlib = nv;
                }
                break;
            }
            case kWChkExp3DSuite: {
                const bool nv = !get_checkbox_value(kWChkExp3DSuite);
                cfg_.accel_gl_state_shadow     = nv;
                cfg_.accel_gl_readpixels_flush = nv;
                cfg_.accel_3d_macro_tile       = nv;
                if (auto* e = live_ext_mut()) {
                    e->exp_render3d_tile_cache = nv;
                }
                break;
            }
            case kWChkScrubEnable:     cfg_.feature_playback_scrub     = !cfg_.feature_playback_scrub; break;
            case kWChkScrubMods:       cfg_.playback_scrub_quick_switch = (cfg_.playback_scrub_quick_switch == 0) ? 1u : 0u; break;
            case kWChkScrubHud:        cfg_.playback_scrub_hud         = !cfg_.playback_scrub_hud; break;
            case kWChkScrubMute:       cfg_.playback_scrub_mute_audio  = !cfg_.playback_scrub_mute_audio; break;
            case kWChkScrubInvert:     cfg_.playback_scrub_invert      = !cfg_.playback_scrub_invert; break;
            case kWChkPlayLmbDragScrub:if (auto* e = live_ext_mut()) e->playback_lmb_drag_scrub   = !e->playback_lmb_drag_scrub; break;
            case kWChkPlayAltResume:   if (auto* e = live_ext_mut()) e->playback_alt_click_resume = !e->playback_alt_click_resume; break;
            case kWChkPlayClickHud:    if (auto* e = live_ext_mut()) e->playback_click_hud        = !e->playback_click_hud; break;
            case kWChkRedoEnable:      if (auto* e = live_ext_mut()) e->feature_redo_recovery     = !e->feature_redo_recovery; break;
            case kWChkRedoHud:         if (auto* e = live_ext_mut()) e->redo_recovery_hud         = !e->redo_recovery_hud; break;
            case kWChkRedoBeep:        if (auto* e = live_ext_mut()) e->redo_recovery_beep        = !e->redo_recovery_beep; break;
            case kWChkTempLoopEnable:  if (auto* e = live_ext_mut()) e->feature_temp_loop         = !e->feature_temp_loop; break;
            case kWChkTempLoopDragBand:if (auto* e = live_ext_mut()) e->temp_loop_drag_band       = !e->temp_loop_drag_band; break;
            case kWChkExpActionsEnable:if (auto* e = live_ext_mut()) e->feature_expanded_actions  = !e->feature_expanded_actions; break;
            case kWChkExpActionsToast: if (auto* e = live_ext_mut()) e->expanded_actions_toast    = !e->expanded_actions_toast; break;
            case kWChkTlFolderClick:   if (auto* e = live_ext_mut()) e->feature_timeline_folder_click = !e->feature_timeline_folder_click; break;
            case kWChkExpTlLayerSelParity: if (auto* e = live_ext_mut()) e->exp_timeline_layer_sel_parity = !e->exp_timeline_layer_sel_parity; break;
            case kWChkExpTlViewMemory: if (auto* e = live_ext_mut()) e->exp_remember_timeline_view = !e->exp_remember_timeline_view; break;
            case kWChkExpSmartFillRetroUnfill: if (auto* e = live_ext_mut()) e->exp_smart_fill_retro_unfill = !e->exp_smart_fill_retro_unfill; break;
            case kWChkSmartFillGapSuggestions: if (auto* e = live_ext_mut()) e->smart_fill_gap_suggestions = (e->smart_fill_gap_suggestions != 0u) ? 0u : 1u; break;
            case kWChkSmartFillFreehandDam:    if (auto* e = live_ext_mut()) e->smart_fill_freehand_dam = e->smart_fill_freehand_dam ? 0 : 1; break;
            case kWChkExpSmartFillQuickUnfill: if (auto* e = live_ext_mut()) e->exp_smart_fill_quick_unfill = !e->exp_smart_fill_quick_unfill; break;
            case kWChkExpLayerSelectPopup:     if (auto* e = live_ext_mut()) e->exp_layer_select_popup = !e->exp_layer_select_popup; break;
            case kWChkExpCmdBarGroups:         if (auto* e = live_ext_mut()) e->exp_command_bar_groups = !e->exp_command_bar_groups; break;
            case kWChkExpShiftLinePressure:    if (auto* e = live_ext_mut()) e->exp_shift_line_pressure = !e->exp_shift_line_pressure; break;
            case kWChkExpShiftLineAngleSnap:   if (auto* e = live_ext_mut()) e->shift_line_angle_snap = !e->shift_line_angle_snap; break;
            case kWChkExpBrushSizeLock:        if (auto* e = live_ext_mut()) e->exp_brush_size_lock = !e->exp_brush_size_lock; break;
            case kWChkExpVerticalPanelDock:    if (auto* e = live_ext_mut()) e->exp_vertical_panel_dock = !e->exp_vertical_panel_dock; break;
            case kWChkExpDimEmptyLayerEye:     if (auto* e = live_ext_mut()) e->exp_dim_empty_layer_eye = !e->exp_dim_empty_layer_eye; break;
            case kWChkExpDoubleTapHeaderCollapse:
                if (auto* e = live_ext_mut()) e->exp_double_tap_header_collapse = e->exp_double_tap_header_collapse ? 0u : 1u;
                break;
            case kWChkExpDisableAltMenu:
                if (auto* e = live_ext_mut()) e->exp_disable_alt_menu = e->exp_disable_alt_menu ? 0 : 1;
                break;
            case kWChkFastViewMerged: {
                const bool nv = !get_checkbox_value(kWChkFastViewMerged);
                cfg_.accel_screen_blit_mt     = nv;
                cfg_.accel_screen_blit_batch  = nv;
                cfg_.accel_clear_rect_mt      = nv;
                cfg_.accel_composite_rect_mt  = nv;
                cfg_.accel_fill_rect_mt       = nv;
                cfg_.accel_copy_rect_mt       = nv;
                cfg_.accel_viewport_nearest   = nv;
                if (auto* e = live_ext_mut()) {
                    e->exp_viewport_bilinear_scanline = nv;
                    e->exp_viewport_120fps_pacer      = nv;
                    e->exp_viewport_areabox_scanline  = nv;
                    e->exp_viewport_fast_blit         = nv;
                    e->exp_viewport_d3d11_flip        = false; // Kept off (DWM swapchain lag)
                    e->exp_guide_layer_cache          = nv;
                }
                break;
            }
            case kWChkFastBlendMerged: {
                const bool nv = !get_checkbox_value(kWChkFastBlendMerged);
                cfg_.accel_direct_renderer = nv;
                cfg_.accel_spinlock_ttas   = nv;
                break;
            }
            case kWChkFast3DMerged: {
                const bool nv = !get_checkbox_value(kWChkFast3DMerged);
                cfg_.accel_gl_unpremul_avx2    = nv;
                cfg_.accel_gl_state_shadow     = nv;
                cfg_.accel_gl_readpixels_flush = nv;
                // Intentionally never enables accel_3d_macro_tile
                if (auto* e = live_ext_mut()) {
                    e->exp_render3d_tile_cache = nv;
                }
                break;
            }
            case kWChkFastClipLoadMerged: {
                const bool nv = !get_checkbox_value(kWChkFastClipLoadMerged);
                cfg_.accel_extchunk_cache  = nv;
                cfg_.sqlite_clip_exclusive = nv;
                cfg_.accel_area_resample   = nv;
                cfg_.accel_fast_inflate    = nv;
                cfg_.accel_avx2_adler32    = nv;
                cfg_.accel_seq_file_io     = nv;
                break;
            }
            case kWChkFastStartMerged: {
                const bool nv = !get_checkbox_value(kWChkFastStartMerged);
                cfg_.accel_startup_font_skip = nv;
                cfg_.accel_startup_prefetch  = nv;
                break;
            }
            case kWChkScrubNoteMerged: {
                const bool nv = !get_checkbox_value(kWChkScrubNoteMerged);
                cfg_.playback_scrub_hud = nv;
                if (auto* e = live_ext_mut()) {
                    e->playback_click_hud = nv;
                }
                break;
            }
            default: return;
        }
        commit_live(false);
    }

    std::vector<std::wstring> get_dropdown_items(WidgetId id, int& out_sel) const {
        out_sel = 0;
        switch (id) {
            case kWDdBugLogTimeframe:
                out_sel = std::clamp(s_bug_log_window_, 0, 4);
                return {
                    L"Last 1 minute",
                    L"Last 5 minutes",
                    L"Last 15 minutes",
                    L"Last 1 hour",
                    L"Entire session"
                };
            case kWDdAutoMode:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.auto_tool_switch_mode, 3u));
                return {
                    L"Remember tool per layer only",
                    L"Remember tool by layer type only",
                    L"Remember per layer + type fallback (Recommended)",
                    L"Custom rules only (no auto-memory)"
                };
            case kWDdSmartMode:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.smart_fill_mode, 3u));
                return {
                    L"Automatic",
                    L"The layer below the line art",
                    L"Same layer, transparent line art",
                    L"Same layer, opaque paper"
                };
            case kWDdRuleNameMode:
                out_sel = dd_rule_name_mode_;
                return { L"Any Name", L"Contains", L"Starts With", L"Exact", L"Ends With" };
            case kWDdRuleKind: {
                out_sel = dd_rule_kind_;
                static constexpr int32_t kKinds[] = { -1, 1, 2, 3, 4, 5, 6, 9, 10, 12, 11, 7 };
                std::vector<std::wstring> v;
                for (int32_t k : kKinds) v.push_back(layer_kind_label(k));
                return v;
            }
            case kWDdRuleColor: {
                out_sel = dd_rule_color_;
                static constexpr LayerColorTag kTags[] = {
                    LayerColorTag::Any, LayerColorTag::Red, LayerColorTag::Orange, LayerColorTag::Yellow,
                    LayerColorTag::Green, LayerColorTag::Blue, LayerColorTag::Purple, LayerColorTag::AnySet, LayerColorTag::None
                };
                std::vector<std::wstring> v;
                for (auto t : kTags) v.push_back(color_tag_label(t));
                return v;
            }
            case kWDdRuleBlend: {
                out_sel = dd_rule_blend_;
                static constexpr int32_t kBlends[] = { -1, 0, 2, 8, 14, 11, 12, 15, 16, 1, 7, 4, 9, 10, 25, 30 };
                std::vector<std::wstring> v;
                for (int32_t bm : kBlends) v.push_back(blend_mode_label(bm));
                return v;
            }
            case kWDdRuleToggle:
                out_sel = dd_rule_toggle_;
                return {
                    L"Any Flag", L"Reference Layer", L"Draft Layer", L"Clipped Below",
                    L"Lock Transparent", L"Locked Layer", L"Layer Color Effect",
                    L"Has Layer Mask", L"Inside Anim Folder",
                    L"Expr: Color", L"Expr: Gray", L"Expr: Monochrome"
                };
            case kWDdRuleTool: {
                out_sel = dd_rule_tool_;
                if (avail_tools_.empty()) {
                    if (tool_switcher_) {
                        std::wstring u, n;
                        if (tool_switcher_->get_current_subtool_info(u, n) && !n.empty()) {
                            out_sel = 0;
                            return { n };
                        }
                    }
                    return { L"(Click to choose tool)" };
                }
                std::vector<std::wstring> v;
                v.reserve(avail_tools_.size());
                for (const auto& t : avail_tools_) v.push_back(t.display_label);
                return v;
            }
            case kWDdScrubMode:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.playback_scrub_mode, 2u));
                return {
                    L"This layer's cels",
                    L"All layers' cels",
                    L"Every frame"
                };
            case kWDdScrubKind:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.playback_scrub_kf_kind, 2u));
                return {
                    L"Cels and keyframes",
                    L"Cels only",
                    L"Keyframes only"
                };
            case kWDdScrubModifier: {
                const auto& e = live_ext();
                out_sel = (e.playback_scrub_modifier == 6u || e.playback_lmb_drag_scrub || cfg_.playback_scrub_trigger == 0u)
                    ? 6 : static_cast<int>(std::min<uint32_t>(e.playback_scrub_modifier, 5u));
                return {
                    L"With Alt",
                    L"With Ctrl",
                    L"With Shift",
                    L"With Alt + Shift",
                    L"With Ctrl + Alt",
                    L"With Ctrl + Shift",
                    L"With no key"
                };
            }
            case kWDdScrubWhen:
                out_sel = (cfg_.playback_scrub_trigger == 2u) ? 1 : 0;
                return {
                    L"While playing",
                    L"Any time"
                };
            case kWDdScrubTrigger:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.playback_scrub_trigger, 2u));
                return {
                    L"Plain drag, while playing",
                    L"Key + drag, while playing",
                    L"Key + drag, any time"
                };
            case kWDdScrubRelease:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.playback_scrub_on_release, 2u));
                return {
                    L"Keep playing from here",
                    L"Pause here",
                    L"Jump back, keep playing"
                };
            case kWDdScrubEdge:
                out_sel = static_cast<int>(std::min<uint32_t>(cfg_.playback_scrub_edge, 1u));
                return {
                    L"Wrap around",
                    L"Stop"
                };
            case kWDdRedoAction:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().redo_recovery_action, 3u));
                return {
                    L"Bring back one step",
                    L"Bring back the whole branch",
                    L"Refill the redo list only",
                    L"Open the branch picker"
                };
            case kWDdRedoMulti:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().redo_recovery_multi_mode, 2u));
                return {
                    L"Cycle through them",
                    L"Ask me which one",
                    L"Swap between the last two"
                };
            case kWDdRedoMaxSteps: {
                static constexpr uint32_t kPresets[7] = { 50u, 100u, 250u, 500u, 1000u, 2000u, 5000u };
                const uint32_t v = std::clamp<uint32_t>(live_ext().redo_recovery_max_steps, 10u, 5000u);
                std::vector<std::wstring> items = {
                    L"50 steps", L"100 steps", L"250 steps", L"500 steps",
                    L"1000 steps", L"2000 steps", L"5000 steps"
                };
                out_sel = -1;
                for (int i = 0; i < 7; ++i) {
                    if (kPresets[i] == v) { out_sel = i; break; }
                }
                if (out_sel < 0) {
                    wchar_t cbuf[48]{};
                    std::swprintf(cbuf, 48, L"%u steps (custom)", v);
                    items.push_back(cbuf);
                    out_sel = 7;
                }
                return items;
            }
            case kWDdRedoMaxChildren: {
                static constexpr uint32_t kPresets[5] = { 4u, 8u, 16u, 32u, 64u };
                const uint32_t v = std::clamp<uint32_t>(live_ext().redo_recovery_max_children, 1u, 64u);
                std::vector<std::wstring> items = {
                    L"4 children", L"8 children", L"16 children", L"32 children", L"64 children"
                };
                out_sel = -1;
                for (int i = 0; i < 5; ++i) {
                    if (kPresets[i] == v) { out_sel = i; break; }
                }
                if (out_sel < 0) {
                    wchar_t cbuf[48]{};
                    std::swprintf(cbuf, 48, L"%u children (custom)", v);
                    items.push_back(cbuf);
                    out_sel = 5;
                }
                return items;
            }
            case kWDdRedoMaxBranches: {
                static constexpr uint32_t kPresets[5] = { 16u, 32u, 64u, 128u, 256u };
                const uint32_t v = std::clamp<uint32_t>(live_ext().redo_recovery_max_branches, 1u, 256u);
                std::vector<std::wstring> items = {
                    L"16 branches", L"32 branches", L"64 branches", L"128 branches", L"256 branches"
                };
                out_sel = -1;
                for (int i = 0; i < 5; ++i) {
                    if (kPresets[i] == v) { out_sel = i; break; }
                }
                if (out_sel < 0) {
                    wchar_t cbuf[48]{};
                    std::swprintf(cbuf, 48, L"%u branches (custom)", v);
                    items.push_back(cbuf);
                    out_sel = 5;
                }
                return items;
            }
            case kWDdLayerPopupPos:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().layer_select_popup_pos, 4u));
                return {
                    L"Top center of canvas",
                    L"Top left of canvas",
                    L"Top right of canvas",
                    L"Bottom left of canvas",
                    L"Near cursor"
                };
            case kWDdLayerPopupCursorSide:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().layer_select_popup_cursor_side, 3u));
                return {
                    L"Right",
                    L"Left",
                    L"Above",
                    L"Below"
                };
            case kWDdLayerPopupFadeSpeed:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().layer_select_popup_fade_speed, 3u));
                return {
                    L"Very fast (0.4s)",
                    L"Fast (0.7s)",
                    L"Normal (1.2s)",
                    L"Slow (2.0s)"
                };
            case kWDdCmdBarPillPos:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().cmdbar_group_pill_pos, 1u));
                return {
                    L"Left of Command Bar",
                    L"Right edge of Command Bar"
                };
            case kWDdVerticalDockMinWidth: {
                const uint32_t w = live_ext().vertical_panel_dock_min_width;
                out_sel = (w <= 96u) ? 0 : (w <= 120u) ? 1 : (w <= 150u) ? 2 : 3;
                return { L"96 px (compact)", L"120 px (default)", L"150 px (wide)", L"180 px (extra wide)" };
            }
            case kWDdHeaderDblTapTarget:
                out_sel = (live_ext().double_tap_header_collapse_mode != 0) ? 1 : 0;
                return { L"Fully collapsed (thin bar)", L"Semi-collapsed (icon strip)" };
            case kWDdShiftLineMinPressure: {
                static constexpr uint32_t kPresets[11] = { 1u, 5u, 10u, 15u, 20u, 30u, 40u, 50u, 60u, 75u, 100u };
                const uint32_t v = std::clamp<uint32_t>(live_ext().shift_line_min_pressure_pct, 1u, 100u);
                std::vector<std::wstring> items = {
                    L"1% (full range)", L"5%", L"10%", L"15%", L"20%", L"30%",
                    L"40%", L"50%", L"60%", L"75%", L"100%"
                };
                out_sel = -1;
                for (int i = 0; i < 11; ++i) {
                    if (kPresets[i] == v) { out_sel = i; break; }
                }
                if (out_sel < 0) {
                    wchar_t cbuf[32]{};
                    std::swprintf(cbuf, 32, L"%u%%", v);
                    items.push_back(cbuf);
                    out_sel = 11;
                }
                return items;
            }
            case kWDdShiftLineSnapMod:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().shift_line_snap_mod, 1u));
                return { L"Ctrl (default)", L"Alt" };
            case kWDdShiftLineSnapAngle: {
                const uint32_t v = std::clamp<uint32_t>(live_ext().shift_line_snap_deg_x10, 10u, 900u);
                std::vector<std::wstring> items;
                out_sel = -1;
                for (int i = 0; i < kShiftLineSnapPresetCount; ++i) {
                    const uint32_t d = kShiftLineSnapPresets[i];
                    wchar_t cbuf[40]{};
                    if (d % 10u == 0u) {
                        std::swprintf(cbuf, 40, d == 150u ? L"%u\x00B0 (default)" : L"%u\x00B0", d / 10u);
                    } else {
                        std::swprintf(cbuf, 40, L"%u.%u\x00B0", d / 10u, d % 10u);
                    }
                    items.push_back(cbuf);
                    if (d == v) out_sel = i;
                }
                if (out_sel < 0) {
                    wchar_t cbuf[40]{};
                    std::swprintf(cbuf, 40, L"%u.%u\x00B0", v / 10u, v % 10u);
                    items.push_back(cbuf);
                    out_sel = kShiftLineSnapPresetCount;
                }
                return items;
            }
            case kWDdShiftLineMaxPressure: {
                static constexpr uint32_t kPresets[10] = { 25u, 40u, 50u, 60u, 70u, 80u, 85u, 90u, 95u, 100u };
                const uint32_t v = std::clamp<uint32_t>(live_ext().shift_line_max_pressure_pct, 1u, 100u);
                std::vector<std::wstring> items = {
                    L"25%", L"40%", L"50%", L"60%", L"70%", L"80%",
                    L"85%", L"90%", L"95%", L"100% (full range)"
                };
                out_sel = -1;
                for (int i = 0; i < 10; ++i) {
                    if (kPresets[i] == v) { out_sel = i; break; }
                }
                if (out_sel < 0) {
                    wchar_t cbuf[32]{};
                    std::swprintf(cbuf, 32, L"%u%%", v);
                    items.push_back(cbuf);
                    out_sel = 10;
                }
                return items;
            }
            case kWDdSmartLeakMaxGap: {
                static constexpr uint32_t kPresets[7] = { 32u, 64u, 120u, 180u, 256u, 384u, 512u };
                const uint32_t raw = live_ext().smart_fill_max_gap_px;
                const uint32_t v = std::clamp<uint32_t>(raw == 0u ? 120u : raw, 16u, 512u);
                std::vector<std::wstring> items = {
                    L"32 px (Small)",
                    L"64 px (Medium)",
                    L"120 px (Default)",
                    L"180 px (Large)",
                    L"256 px (Very large)",
                    L"384 px (Extra large)",
                    L"512 px (Maximum)"
                };
                out_sel = -1;
                for (int i = 0; i < 7; ++i) {
                    if (kPresets[i] == v) { out_sel = i; break; }
                }
                if (out_sel < 0) {
                    wchar_t cbuf[32]{};
                    std::swprintf(cbuf, 32, L"%u px", v);
                    items.push_back(cbuf);
                    out_sel = 7;
                }
                return items;
            }
            case kWDdSmartQuickUnfillMode:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().smart_fill_unfill_mode, 1u));
                return {
                    L"Transparent (default)",
                    L"Secondary color"
                };
            case kWDdPlayLmbAction:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().playback_lmb_action, 4u));
                return {
                    L"Nothing",
                    L"Pause on this frame",
                    L"Play or pause",
                    L"Pause, step to next cel",
                    L"Restart from loop start"
                };
            case kWDdPlayRmbAction:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().playback_rmb_action, 3u));
                return {
                    L"Nothing",
                    L"Play or pause",
                    L"Jump to loop start",
                    L"Pause, step to previous cel"
                };
            case kWDdPlayDeadzone: {
                const uint32_t dz = live_ext().playback_click_deadzone_px;
                out_sel = (dz <= 6) ? 0 : (dz <= 10) ? 1 : 2;
                return {
                    L"5 px",
                    L"8 px, easier with a pen",
                    L"12 px"
                };
            }
            case kWDdTempLoopInitMode:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().temp_loop_init_mode, 1u));
                return {
                    L"Where I left it",
                    L"Centered on the playhead"
                };
            case kWDdTempLoopSnap:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().temp_loop_snap_mode, 2u));
                return {
                    L"Frames (Shift for cels)",
                    L"Cels (Shift for frames)",
                    L"Frames only"
                };
            case kWDdTempLoopScrub:
                out_sel = static_cast<int>(std::min<uint32_t>(live_ext().temp_loop_scrub_mode, 2u));
                return {
                    L"Wraps around",
                    L"Stops at the ends",
                    L"Ignores the loop"
                };
            case kWDdTempLoopRadius: {
                const uint32_t r = live_ext().temp_loop_default_radius;
                out_sel = (r <= 8) ? 0 : (r <= 18) ? 1 : 2;
                return {
                    L"13 frames",
                    L"25 frames",
                    L"49 frames"
                };
            }
            default:
                return {};
        }
    }

    void set_dropdown_selection(WidgetId id, int idx) {
        if (idx < 0) return;
        bool cfg_changed = false;
        bool relayout    = false;
        switch (id) {
            case kWDdBugLogTimeframe:   // no cfg change, no commit_live: resets to "Last 5 minutes" each launch
                s_bug_log_window_ = std::clamp(idx, 0, 4);
                break;
            case kWDdAutoMode:     cfg_.auto_tool_switch_mode = static_cast<uint32_t>(std::min(idx, 3)); cfg_changed = true; break;
            case kWDdSmartMode:    cfg_.smart_fill_mode       = static_cast<uint32_t>(std::min(idx, 3)); cfg_changed = true; break;
            case kWDdRuleNameMode: dd_rule_name_mode_ = idx; break;
            case kWDdRuleKind:     dd_rule_kind_      = idx; break;
            case kWDdRuleColor:    dd_rule_color_     = idx; break;
            case kWDdRuleBlend:    dd_rule_blend_     = idx; break;
            case kWDdRuleToggle:   dd_rule_toggle_    = idx; break;
            case kWDdRuleTool:     dd_rule_tool_      = idx; break;
            case kWDdScrubMode:    cfg_.playback_scrub_mode       = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; break;
            case kWDdScrubKind:    cfg_.playback_scrub_kf_kind    = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; break;
            case kWDdScrubModifier:
                if (auto* e = live_ext_mut()) {
                    const uint32_t sel = static_cast<uint32_t>(std::min(idx, 6));
                    e->playback_scrub_modifier = sel;
                    e->playback_lmb_drag_scrub = (sel == 6u);
                    if (sel == 6u) {
                        cfg_.playback_scrub_trigger = 0u;
                    } else if (cfg_.playback_scrub_trigger == 0u) {
                        cfg_.playback_scrub_trigger = 1u;
                    }
                    cfg_changed = true;
                }
                break;
            case kWDdScrubWhen:
                if (idx == 1) {
                    cfg_.playback_scrub_trigger = 2u;
                    if (auto* e = live_ext_mut()) {
                        if (e->playback_scrub_modifier == 6u || e->playback_lmb_drag_scrub) {
                            e->playback_scrub_modifier = 0u;
                            e->playback_lmb_drag_scrub = false;
                        }
                    }
                } else {
                    const bool plain = (live_ext().playback_scrub_modifier == 6u || live_ext().playback_lmb_drag_scrub);
                    cfg_.playback_scrub_trigger = plain ? 0u : 1u;
                }
                cfg_changed = true;
                break;
            case kWDdScrubTrigger: cfg_.playback_scrub_trigger    = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; break;
            case kWDdScrubRelease: cfg_.playback_scrub_on_release = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; break;
            case kWDdScrubEdge:    cfg_.playback_scrub_edge       = static_cast<uint32_t>(std::min(idx, 1)); cfg_changed = true; break;
            case kWDdRedoAction:   if (auto* e = live_ext_mut()) { e->redo_recovery_action     = static_cast<uint32_t>(std::min(idx, 3)); cfg_changed = true; } break;
            case kWDdRedoMulti:    if (auto* e = live_ext_mut()) { e->redo_recovery_multi_mode = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; } break;
            case kWDdRedoMaxSteps: {
                static constexpr uint32_t kPresets[7] = { 50u, 100u, 250u, 500u, 1000u, 2000u, 5000u };
                if (idx >= 0 && idx < 7) {
                    if (auto* e = live_ext_mut()) { e->redo_recovery_max_steps = kPresets[idx]; cfg_changed = true; }
                }
                break;
            }
            case kWDdRedoMaxChildren: {
                static constexpr uint32_t kPresets[5] = { 4u, 8u, 16u, 32u, 64u };
                if (idx >= 0 && idx < 5) {
                    if (auto* e = live_ext_mut()) {
                        e->redo_recovery_max_children = kPresets[idx];
                        if (e->redo_recovery_max_branches < e->redo_recovery_max_children) {
                            e->redo_recovery_max_branches = e->redo_recovery_max_children;
                        }
                        cfg_changed = true;
                    }
                }
                break;
            }
            case kWDdRedoMaxBranches: {
                static constexpr uint32_t kPresets[5] = { 16u, 32u, 64u, 128u, 256u };
                if (idx >= 0 && idx < 5) {
                    if (auto* e = live_ext_mut()) { e->redo_recovery_max_branches = kPresets[idx]; cfg_changed = true; }
                }
                break;
            }
            case kWDdLayerPopupPos:
                if (auto* e = live_ext_mut()) {
                    const uint32_t next_pos = static_cast<uint32_t>(std::min(idx, 4));
                    relayout = ((e->layer_select_popup_pos == 4u) != (next_pos == 4u));
                    e->layer_select_popup_pos = next_pos;
                    cfg_changed = true;
                }
                break;
            case kWDdLayerPopupCursorSide:
                if (auto* e = live_ext_mut()) {
                    e->layer_select_popup_cursor_side = static_cast<uint32_t>(std::min(idx, 3));
                    cfg_changed = true;
                }
                break;
            case kWDdLayerPopupFadeSpeed:
                if (auto* e = live_ext_mut()) {
                    e->layer_select_popup_fade_speed = static_cast<uint32_t>(std::min(idx, 3));
                    cfg_changed = true;
                }
                break;
            case kWDdCmdBarPillPos:if (auto* e = live_ext_mut()) { e->cmdbar_group_pill_pos   = static_cast<uint32_t>(std::min(idx, 1)); cfg_changed = true; } break;
            case kWDdVerticalDockMinWidth: if (auto* e = live_ext_mut()) {
                static constexpr uint32_t kChoices[4] = { 96u, 120u, 150u, 180u };
                e->vertical_panel_dock_min_width = kChoices[std::clamp(idx, 0, 3)];
                cfg_changed = true;
            } break;
            case kWDdHeaderDblTapTarget: if (auto* e = live_ext_mut()) {
                e->double_tap_header_collapse_mode = (idx == 1) ? 1 : 0;
                cfg_changed = true;
            } break;
            case kWDdShiftLineMinPressure: {
                static constexpr uint32_t kPresets[11] = { 1u, 5u, 10u, 15u, 20u, 30u, 40u, 50u, 60u, 75u, 100u };
                if (idx >= 0 && idx < 11) {
                    if (auto* e = live_ext_mut()) {
                        e->shift_line_min_pressure_pct = kPresets[idx];
                        if (e->shift_line_max_pressure_pct < e->shift_line_min_pressure_pct) {
                            e->shift_line_max_pressure_pct = e->shift_line_min_pressure_pct;
                        }
                        cfg_changed = true;
                    }
                }
                break;
            }
            case kWDdShiftLineSnapMod:
                if (auto* e = live_ext_mut()) {
                    e->shift_line_snap_mod = static_cast<uint32_t>(std::clamp(idx, 0, 1));
                    cfg_changed = true;
                }
                break;
            case kWDdShiftLineSnapAngle:
                if (idx >= 0 && idx < kShiftLineSnapPresetCount) {
                    if (auto* e = live_ext_mut()) {
                        e->shift_line_snap_deg_x10 = kShiftLineSnapPresets[idx];
                        cfg_changed = true;
                    }
                }
                break;
            case kWDdShiftLineMaxPressure: {
                static constexpr uint32_t kPresets[10] = { 25u, 40u, 50u, 60u, 70u, 80u, 85u, 90u, 95u, 100u };
                if (idx >= 0 && idx < 10) {
                    if (auto* e = live_ext_mut()) {
                        e->shift_line_max_pressure_pct = kPresets[idx];
                        if (e->shift_line_min_pressure_pct > e->shift_line_max_pressure_pct) {
                            e->shift_line_min_pressure_pct = e->shift_line_max_pressure_pct;
                        }
                        cfg_changed = true;
                    }
                }
                break;
            }
            case kWDdSmartLeakMaxGap: {
                static constexpr uint32_t kPresets[7] = { 32u, 64u, 120u, 180u, 256u, 384u, 512u };
                if (idx >= 0 && idx < 7) {
                    if (auto* e = live_ext_mut()) {
                        e->smart_fill_max_gap_px = kPresets[idx];
                        cfg_changed = true;
                    }
                }
                break;
            }
            case kWDdSmartQuickUnfillMode:
                if (auto* e = live_ext_mut()) {
                    e->smart_fill_unfill_mode = static_cast<uint32_t>(std::min(idx, 1));
                    cfg_changed = true;
                }
                break;
            case kWDdPlayLmbAction:if (auto* e = live_ext_mut()) { e->playback_lmb_action      = static_cast<uint32_t>(std::min(idx, 4)); cfg_changed = true; } break;
            case kWDdPlayRmbAction:if (auto* e = live_ext_mut()) { e->playback_rmb_action      = static_cast<uint32_t>(std::min(idx, 3)); cfg_changed = true; } break;
            case kWDdPlayDeadzone: if (auto* e = live_ext_mut()) { e->playback_click_deadzone_px = (idx == 0) ? 5u : (idx == 1) ? 8u : 12u; cfg_changed = true; } break;
            case kWDdTempLoopInitMode: if (auto* e = live_ext_mut()) { e->temp_loop_init_mode      = static_cast<uint32_t>(std::min(idx, 1)); cfg_changed = true; } break;
            case kWDdTempLoopSnap:     if (auto* e = live_ext_mut()) { e->temp_loop_snap_mode      = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; } break;
            case kWDdTempLoopScrub:    if (auto* e = live_ext_mut()) { e->temp_loop_scrub_mode     = static_cast<uint32_t>(std::min(idx, 2)); cfg_changed = true; } break;
            case kWDdTempLoopRadius:   if (auto* e = live_ext_mut()) { e->temp_loop_default_radius = (idx == 0) ? 6u : (idx == 1) ? 12u : 24u; cfg_changed = true; } break;
            default: break;
        }
        if (cfg_changed) commit_live(false);
        if (relayout && panel_hwnd_ && IsWindow(panel_hwnd_)) {
            RECT cr{};
            GetClientRect(panel_hwnd_, &cr);
            const int pw = std::max(120, static_cast<int>(cr.right - cr.left));
            const int ph = std::max(1, static_cast<int>(cr.bottom - cr.top));
            layout_controls(pw);
            scroll_y_ = std::clamp(scroll_y_, 0, std::max(0, content_h_ - ph));
            reposition_edits();
        }
        if (panel_hwnd_) InvalidateRect(panel_hwnd_, nullptr, FALSE);
    }

    uint32_t get_edit_u32(int id, uint32_t fallback, uint32_t lo, uint32_t hi) const {
        if (!panel_hwnd_) return fallback;
        wchar_t b[32]{};
        if (GetDlgItemTextW(panel_hwnd_, id, b, 32) <= 0) return fallback;
        wchar_t* endp = nullptr;
        unsigned long v = std::wcstoul(b, &endp, 10);
        if (endp == b) return fallback;
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return static_cast<uint32_t>(v);
    }

    void sync_edits_and_commit() {
        if (!panel_hwnd_ || !IsWindow(panel_hwnd_)) return;
        cfg_.smart_fill_gap              = get_edit_u32(kEdtSmartGap,     cfg_.smart_fill_gap,              0,   20);
        cfg_.history_debounce_ms         = get_edit_u32(kEdtHistDebounce, cfg_.history_debounce_ms,         250, 10000);
        cfg_.history_checkpoint_idle_sec = get_edit_u32(kEdtHistIdleSec,  cfg_.history_checkpoint_idle_sec, 0,   600);
        cfg_.history_budget_mb           = get_edit_u32(kEdtHistBudgetMb, cfg_.history_budget_mb,           256, 65536);
        cfg_.history_retention_days      = get_edit_u32(kEdtHistRetDays,  cfg_.history_retention_days,      0,   365);
        cfg_.composite_cache_mb          = get_edit_u32(kEdtCompCacheMb,  cfg_.composite_cache_mb,          64,  4096);
        cfg_.tile_slab_pool_mb           = get_edit_u32(kEdtSlabPoolMb,   cfg_.tile_slab_pool_mb,           32,  2048);
        cfg_.playback_timer_ms           = get_edit_u32(kEdtPlayTimerMs,  cfg_.playback_timer_ms,           1,   10);
        cfg_.smooth_zoom_speed           = get_edit_u32(kEdtSmoothSpeed,  cfg_.smooth_zoom_speed,           4,   45);
        if (auto* e = live_ext_mut()) {
            const uint32_t cur = static_cast<uint32_t>(std::clamp<int32_t>(e->rotate_double_tap_radius_px, 8, 120));
            e->rotate_double_tap_radius_px = static_cast<int32_t>(get_edit_u32(kEdtRotDtapPx, cur, 8, 120));
        }
        commit_live(false);
    }

    void on_rule_add() {
        if (!panel_hwnd_) return;
        ToolAssignmentRule r;
        r.enabled = true;
        wchar_t pat[128]{};
        GetDlgItemTextW(panel_hwnd_, kEdtRuleNamePat, pat, 128);
        if (dd_rule_name_mode_ > 0 && pat[0] != L'\0') {
            r.name_mode    = static_cast<NameMatchMode>(dd_rule_name_mode_);
            r.name_pattern = pat;
        }
        static constexpr int32_t kKinds[] = { -1, 1, 2, 3, 4, 5, 6, 9, 10, 12, 11, 7 };
        if (dd_rule_kind_ >= 0 && dd_rule_kind_ < static_cast<int>(sizeof(kKinds) / sizeof(kKinds[0]))) r.layer_kind = kKinds[dd_rule_kind_];
        static constexpr LayerColorTag kTags[] = {
            LayerColorTag::Any, LayerColorTag::Red, LayerColorTag::Orange, LayerColorTag::Yellow,
            LayerColorTag::Green, LayerColorTag::Blue, LayerColorTag::Purple, LayerColorTag::AnySet, LayerColorTag::None
        };
        if (dd_rule_color_ >= 0 && dd_rule_color_ < static_cast<int>(sizeof(kTags) / sizeof(kTags[0]))) r.color_tag = kTags[dd_rule_color_];
        static constexpr int32_t kBlends[] = { -1, 0, 2, 8, 14, 11, 12, 15, 16, 1, 7, 4, 9, 10, 25, 30 };
        if (dd_rule_blend_ >= 0 && dd_rule_blend_ < static_cast<int>(sizeof(kBlends) / sizeof(kBlends[0]))) r.blend_mode = kBlends[dd_rule_blend_];
        switch (dd_rule_toggle_) {
            case 1:  r.req_toggles = kToggleReference;        break;
            case 2:  r.req_toggles = kToggleDraft;            break;
            case 3:  r.req_toggles = kToggleClipped;          break;
            case 4:  r.req_toggles = kToggleLockTransparent;  break;
            case 5:  r.req_toggles = kToggleLockLayer;        break;
            case 6:  r.req_toggles = kToggleLayerColorEffect; break;
            case 7:  r.req_toggles = kToggleHasMask;          break;
            case 8:  r.req_toggles = kToggleInsideAnimFolder; break;
            case 9:  r.expr_color  = 0; break;
            case 10: r.expr_color  = 1; break;
            case 11: r.expr_color  = 2; break;
            default: break;
        }
        if (dd_rule_tool_ >= 0 && dd_rule_tool_ < static_cast<int>(avail_tools_.size())) {
            r.tool_uuid_hex = avail_tools_[dd_rule_tool_].uuid_hex;
            r.tool_name     = avail_tools_[dd_rule_tool_].display_label;
        } else if (tool_switcher_) {
            tool_switcher_->get_current_subtool_info(r.tool_uuid_hex, r.tool_name);
        }
        if (r.tool_uuid_hex.empty() && r.tool_name.empty()) return;

        rules_.push_back(std::move(r));
        rule_sel_ = static_cast<int>(rules_.size()) - 1;
        commit_live(true);
        InvalidateRect(panel_hwnd_, nullptr, FALSE);
    }

    void on_rule_move(int delta) {
        const int dst = rule_sel_ + delta;
        if (rule_sel_ < 0 || dst < 0 || dst >= static_cast<int>(rules_.size())) return;
        std::swap(rules_[rule_sel_], rules_[dst]);
        rule_sel_ = dst;
        commit_live(true);
        InvalidateRect(panel_hwnd_, nullptr, FALSE);
    }

    void on_rule_delete() {
        if (rule_sel_ < 0 || rule_sel_ >= static_cast<int>(rules_.size())) return;
        rules_.erase(rules_.begin() + rule_sel_);
        if (rule_sel_ >= static_cast<int>(rules_.size())) rule_sel_ = static_cast<int>(rules_.size()) - 1;
        commit_live(true);
        InvalidateRect(panel_hwnd_, nullptr, FALSE);
    }

    void close_dropdown_popup() noexcept {
        if (popup_target_ != kWNone) {
            s_last_closed_popup_target_ = popup_target_;
            s_last_closed_popup_ms_     = GetTickCount64();
        }
        if (popup_hwnd_ && IsWindow(popup_hwnd_)) DestroyWindow(popup_hwnd_);
        popup_hwnd_   = nullptr;
        popup_target_ = kWNone;
        popup_items_.clear();
        popup_hover_  = -1;
        popup_scroll_ = 0;
    }

    void open_dropdown_popup(WidgetId id, const RECT& wrc) {
        if (popup_hwnd_ && popup_target_ == id) { close_dropdown_popup(); return; }
        // Prevent immediate reopen when clicking the open dropdown button triggered WM_KILLFOCUS 1ms earlier!
        if (s_last_closed_popup_target_ == id && (GetTickCount64() - s_last_closed_popup_ms_) < 220ULL) {
            s_last_closed_popup_target_ = kWNone;
            return;
        }
        close_dropdown_popup();
        int cur_sel = 0;
        popup_items_ = get_dropdown_items(id, cur_sel);
        if (popup_items_.empty()) return;

        popup_target_ = id;
        popup_sel_    = cur_sel;
        popup_hover_  = cur_sel;
        constexpr int kRowH = 22;
        constexpr int kMaxVis = 12;
        const int vis_rows = std::min<int>(static_cast<int>(popup_items_.size()), kMaxVis);
        popup_scroll_ = std::clamp(cur_sel - vis_rows / 2, 0, std::max(0, static_cast<int>(popup_items_.size()) - vis_rows));

        POINT pt_tl{ wrc.left,  wrc.bottom - scroll_y_ };
        POINT pt_br{ wrc.right, wrc.top    - scroll_y_ };
        ClientToScreen(panel_hwnd_, &pt_tl);
        ClientToScreen(panel_hwnd_, &pt_br);
        const int pw = std::max(140, static_cast<int>(wrc.right - wrc.left));
        const int ph = vis_rows * kRowH + 2;

        HMONITOR mon = MonitorFromPoint(pt_tl, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        int px = pt_tl.x, py = pt_tl.y + 1;
        if (GetMonitorInfoW(mon, &mi) && py + ph > mi.rcWork.bottom) py = pt_br.y - ph - 1;

        static bool pop_reg = false;
        static wchar_t kPopCls[64]{};
        if (!pop_reg) {
            std::swprintf(kPopCls, 64, L"CSPTurboFeaturesPopup_%p",
                          reinterpret_cast<const void*>(&TurboFeaturesPanel::popup_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &TurboFeaturesPanel::popup_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kPopCls;
            RegisterClassExW(&wc);
            pop_reg = true;
        }
        popup_hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kPopCls, L"", WS_POPUP | WS_VISIBLE,
                                      px, py, pw, ph, panel_hwnd_, nullptr, GetModuleHandleW(nullptr), this);
        if (popup_hwnd_) {
            SetWindowLongPtrW(popup_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TurboFeaturesPanel::popup_wnd_proc));
            SetWindowLongPtrW(popup_hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            apply_csp_window_chrome(popup_hwnd_, s_theme_);
            SetFocus(popup_hwnd_);
        }
    }

    static LRESULT CALLBACK popup_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return popup_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT popup_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<TurboFeaturesPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);
        constexpr int kRowH = 22;
        // Hold Space to Scroll: row-quantized pan; the press is consumed so pick-on-down never fires.
        if (PanelSpacePan::wants(hwnd, msg)) {
            RECT cr{}; GetClientRect(hwnd, &cr);
            const int w = cr.right - cr.left, h = cr.bottom - cr.top;
            const int vis = std::max(1, (h - 2) / kRowH);
            PanRegion reg{};
            reg.viewport  = { 1, 1, w - 9, h - 1 };
            reg.pos_y     = &self->popup_scroll_;
            reg.max_y     = std::max(0, static_cast<int>(self->popup_items_.size()) - vis);
            reg.quantum_y = kRowH;
            PanHost host{};
            host.regions = &reg;
            host.count   = 1;
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }
        switch (msg) {
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                self->refresh_theme_if_changed(false, false);
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int w = cr.right - cr.left, h = cr.bottom - cr.top;
                HDC mdc = CreateCompatibleDC(hdc);
                HBITMAP mbmp = CreateCompatibleBitmap(hdc, w, h);
                HGDIOBJ obmp = SelectObject(mdc, mbmp);
                HGDIOBJ ofnt = SelectObject(mdc, self->ui_font_);
                HBRUSH bg = CreateSolidBrush(s_theme_.list_bg);
                FillRect(mdc, &cr, bg);
                DeleteObject(bg);
                const int vis_rows = std::max(1, (h - 2) / kRowH);
                const bool has_sb  = static_cast<int>(self->popup_items_.size()) > vis_rows;
                SetBkMode(mdc, TRANSPARENT);
                for (int r = 0; r < vis_rows; ++r) {
                    const int idx = self->popup_scroll_ + r;
                    if (idx >= static_cast<int>(self->popup_items_.size())) break;
                    RECT rrc{ 1, 1 + r * kRowH, w - (has_sb ? 9 : 1), 1 + (r + 1) * kRowH };
                    if (idx == self->popup_hover_) {
                        HBRUSH hb = CreateSolidBrush(s_theme_.list_sel);
                        FillRect(mdc, &rrc, hb);
                        DeleteObject(hb);
                    } else if (idx == self->popup_sel_) {
                        HBRUSH sb = CreateSolidBrush(s_theme_.popup_sel_bg);
                        FillRect(mdc, &rrc, sb);
                        DeleteObject(sb);
                    }
                    SetTextColor(mdc, (idx == self->popup_hover_ && s_theme_.is_dark) ? s_theme_.accent_text : s_theme_.text);
                    RECT trc{ 8, rrc.top, w - (has_sb ? 12 : 4), rrc.bottom };
                    DrawTextW(mdc, self->popup_items_[idx].c_str(), -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                }
                HPEN bpen = CreatePen(PS_SOLID, 1, s_theme_.ctrl_border);
                HGDIOBJ open = SelectObject(mdc, bpen);
                HGDIOBJ obr = SelectObject(mdc, GetStockObject(NULL_BRUSH));
                Rectangle(mdc, 0, 0, w, h);
                SelectObject(mdc, obr); SelectObject(mdc, open); DeleteObject(bpen);
                BitBlt(hdc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
                SelectObject(mdc, ofnt); SelectObject(mdc, obmp); DeleteObject(mbmp); DeleteDC(mdc);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_SETCURSOR: {
                if (LOWORD(lp) == HTCLIENT) {
                    SetCursor(csp_hand_cursor());
                    notify_csp_cursor_changed();
                    return TRUE;
                }
                break;
            }
            case WM_MOUSEMOVE: {
                const int idx = self->popup_scroll_ + (GET_Y_LPARAM(lp) - 1) / kRowH;
                if (idx >= 0 && idx < static_cast<int>(self->popup_items_.size()) && idx != self->popup_hover_) {
                    self->popup_hover_ = idx;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONDOWN: {
                const int idx = self->popup_scroll_ + (GET_Y_LPARAM(lp) - 1) / kRowH;
                const WidgetId tgt = self->popup_target_;
                self->close_dropdown_popup();
                if (idx >= 0) self->set_dropdown_selection(tgt, idx);
                return 0;
            }
            case WM_MOUSEWHEEL: {
                RECT cr{}; GetClientRect(hwnd, &cr);
                const int vis = std::max(1, static_cast<int>(cr.bottom - cr.top - 2) / kRowH);
                const int max_s = std::max(0, static_cast<int>(self->popup_items_.size()) - vis);
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                self->popup_scroll_ = std::clamp(self->popup_scroll_ - (delta > 0 ? 3 : -3), 0, max_s);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) { self->close_dropdown_popup(); return 0; }
                break;
            case WM_KILLFOCUS:
                self->close_dropdown_popup();
                return 0;
            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void fill_solid(HDC dc, const RECT& r, COLORREF col) const noexcept {
        HBRUSH cached = nullptr;
        if      (col == s_theme_.bg)           cached = br_bg_;
        else if (col == s_theme_.ctrl_fill)    cached = br_ctrl_fill_;
        else if (col == s_theme_.ctrl_hover)   cached = br_ctrl_hover_;
        else if (col == s_theme_.accent)       cached = br_accent_;
        else if (col == s_theme_.accent_hover) cached = br_accent_hov_;
        else if (col == s_theme_.list_bg)      cached = br_list_bg_;
        else if (col == s_theme_.list_alt)     cached = br_list_alt_;
        else if (col == s_theme_.list_sel)     cached = br_list_sel_;
        else if (col == s_theme_.sb_track)     cached = br_sb_track_;
        else if (col == s_theme_.sb_thumb)     cached = br_sb_thumb_;
        else if (col == s_theme_.sb_hover)     cached = br_sb_hover_;
        if (cached) {
            FillRect(dc, &r, cached);
            return;
        }
        SetDCBrushColor(dc, col);
        FillRect(dc, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    }

    void draw_rect_border(HDC dc, const RECT& r, COLORREF col) const noexcept {
        if (r.right <= r.left || r.bottom <= r.top) return;
        HBRUSH br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        SetDCBrushColor(dc, col);
        FrameRect(dc, &r, br);
    }

    void draw_exp_tag(HDC mdc, int x, int cy, int max_right) const noexcept {
        if (x + 28 > max_right) return;
        HGDIOBJ prev_f = SelectObject(mdc, sub_font_);
        static constexpr wchar_t kTag[] = L"experimental";
        SIZE ts{};
        GetTextExtentPoint32W(mdc, kTag, 12, &ts);
        const int tw = ts.cx + 8;
        RECT tr{ x, cy - 7, std::min(x + tw, max_right), cy + 8 };
        if (tr.right - tr.left >= 24) {
            draw_rect_border(mdc, tr, s_theme_.exp_tag);
            SetTextColor(mdc, s_theme_.exp_tag);
            DrawTextW(mdc, kTag, 12, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        SelectObject(mdc, prev_f);
    }

    int measure_exp_tag_w(HDC mdc) const noexcept {
        HGDIOBJ prev_f = SelectObject(mdc, sub_font_);
        SIZE ts{};
        GetTextExtentPoint32W(mdc, L"experimental", 12, &ts);
        SelectObject(mdc, prev_f);
        return ts.cx + 8;
    }

    void paint_panel(HDC hdc, int w, int h, const RECT* dirty_rc = nullptr) {
        if (w <= 0 || h <= 0) return;
        if (live_cfg_ptr_ && cfg_.enabled != live_cfg_ptr_->enabled) {
            cfg_.enabled = live_cfg_ptr_->enabled;
        }
        ensure_fonts();
        ensure_backbuffer(hdc, w, h);
        HDC mdc = bb_dc_ ? bb_dc_ : hdc;
        HGDIOBJ ofnt = SelectObject(mdc, ui_font_);
        RECT clip{ 0, 0, w, h };
        if (dirty_rc && dirty_rc->right > dirty_rc->left && dirty_rc->bottom > dirty_rc->top) {
            clip.left   = std::max<LONG>(0, dirty_rc->left);
            clip.top    = std::max<LONG>(0, dirty_rc->top);
            clip.right  = std::min<LONG>(w, dirty_rc->right);
            clip.bottom = std::min<LONG>(h, dirty_rc->bottom);
        }
        fill_solid(mdc, clip, s_theme_.bg);
        SetBkMode(mdc, TRANSPARENT);

        const int sy = scroll_y_;
        const int pin_h = std::clamp(s_scroll_top_y_, 0, h);
        const int max_scroll = std::max(0, content_h_ - h);
        const int content_right = std::max(0, w - (max_scroll > 0 ? 14 : 0));
        const int exp_tag_w = measure_exp_tag_w(mdc);

        auto draw_control = [&](const Widget& wg, const RECT& r) {
            const bool hov = (wg.id != kWNone && wg.id == hover_id_);
            switch (wg.kind) {
                case WKind::Label: {
                    const bool small_lbl = (wg.id == kWPinHintLabel);
                    SelectObject(mdc, small_lbl ? sub_font_ : ui_font_);
                    SetTextColor(mdc, wg.muted ? s_theme_.muted : s_theme_.text);
                    if (wg.caveat) {
                        SIZE ts{};
                        GetTextExtentPoint32W(mdc, wg.text.c_str(), static_cast<int>(wg.text.size()), &ts);
                        if (r.left + ts.cx + 7 + exp_tag_w <= r.right) {
                            draw_exp_tag(mdc, r.left + ts.cx + 7, (r.top + r.bottom) / 2, r.right);
                            SelectObject(mdc, ui_font_);
                            SetTextColor(mdc, wg.muted ? s_theme_.muted : s_theme_.text);
                        }
                    }
                    DrawTextW(mdc, wg.text.c_str(), -1, const_cast<RECT*>(&r),
                              (wg.right_align ? DT_RIGHT : DT_LEFT) | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    if (small_lbl) SelectObject(mdc, ui_font_);
                    break;
                }

                case WKind::SubLabel:
                    SelectObject(mdc, sub_font_);
                    SetTextColor(mdc, wg.caveat ? s_theme_.caveat : s_theme_.muted);
                    DrawTextW(mdc, wg.text.c_str(), -1, const_cast<RECT*>(&r), DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
                    SelectObject(mdc, ui_font_);
                    break;

                case WKind::CheckBox: {
                    const bool chk = get_checkbox_value(wg.id);
                    const int cy = (r.top + r.bottom) / 2;
                    RECT bx{ r.left, cy - 7, r.left + 15, cy + 8 };
                    fill_solid(mdc, bx, chk ? s_theme_.accent : (hov ? s_theme_.ctrl_hover : s_theme_.ctrl_fill));
                    draw_rect_border(mdc, bx, chk ? s_theme_.accent_bdr : s_theme_.ctrl_border);
                    if (chk) {
                        HGDIOBJ op = SelectObject(mdc, pen_check_);
                        MoveToEx(mdc, bx.left + 3, cy, nullptr);
                        LineTo(mdc, bx.left + 6, cy + 3);
                        LineTo(mdc, bx.left + 11, cy - 3);
                        SelectObject(mdc, op);
                    }
                    const wchar_t* lbl_txt = (wg.id == kWChkMasterEnable) ? (chk ? L"Turbo on" : L"Turbo off") : wg.text.c_str();
                    const int lbl_len = static_cast<int>(std::wcslen(lbl_txt));
                    if (lbl_len > 0 && r.right > r.left + 24) {
                        SetTextColor(mdc, s_theme_.text);
                        if (wg.caveat && (r.right - (r.left + 22)) > exp_tag_w + 48) {
                            SIZE ts{};
                            GetTextExtentPoint32W(mdc, lbl_txt, lbl_len, &ts);
                            const int avail_lbl = std::max(24, static_cast<int>(r.right - (r.left + 22)) - exp_tag_w - 8);
                            const int draw_w = std::min<int>(ts.cx + 2, avail_lbl);
                            RECT tr{ r.left + 22, r.top, r.left + 22 + draw_w, r.bottom };
                            DrawTextW(mdc, lbl_txt, lbl_len, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            draw_exp_tag(mdc, tr.right + 5, cy, r.right);
                        } else {
                            RECT tr{ r.left + 22, r.top, r.right, r.bottom };
                            DrawTextW(mdc, lbl_txt, lbl_len, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                        }
                    }
                    break;
                }

                case WKind::DropDown: {
                    const bool open = (popup_hwnd_ != nullptr && popup_target_ == wg.id);
                    fill_solid(mdc, r, open ? s_theme_.ctrl_hover : (hov ? s_theme_.ctrl_hover : s_theme_.ctrl_fill));
                    draw_rect_border(mdc, r, open ? s_theme_.accent_bdr : s_theme_.ctrl_border);
                    if (r.right - r.left >= 28) {
                        int sel = 0;
                        auto items = get_dropdown_items(wg.id, sel);
                        std::wstring disp = (sel >= 0 && sel < static_cast<int>(items.size())) ? items[sel] : L"";
                        SetTextColor(mdc, s_theme_.text);
                        RECT tr{ r.left + 8, r.top, r.right - 20, r.bottom };
                        if (tr.right > tr.left) {
                            DrawTextW(mdc, disp.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                        }
                    }
                    if (r.right - r.left >= 18) {
                        const int cx = r.right - 12, cy = (r.top + r.bottom) / 2;
                        HGDIOBJ op = SelectObject(mdc, pen_arrow_);
                        MoveToEx(mdc, cx - 4, cy - 2, nullptr); LineTo(mdc, cx, cy + 2); LineTo(mdc, cx + 5, cy - 3);
                        SelectObject(mdc, op);
                    }
                    break;
                }

                case WKind::Button: {
                    if (is_main_tab(wg.id)) {
                        const COLORREF bgc = wg.accent ? s_theme_.subtab_active
                                                       : (hov ? s_theme_.subtab_hover : s_theme_.subtab_bg);
                        fill_solid(mdc, r, bgc);
                        // Crisp 1px bottom separator and vertical divider between tabs
                        RECT bot{ r.left, r.bottom - 1, r.right, r.bottom };
                        fill_solid(mdc, bot, s_theme_.group_border);
                        if (wg.id != kWTabExperimental) {
                            RECT rdiv{ r.right - 1, r.top + 3, r.right, r.bottom - 3 };
                            fill_solid(mdc, rdiv, s_theme_.group_border);
                        }
                        if (wg.accent && (r.bottom - r.top) >= 4) {
                            RECT bar{ r.left, r.bottom - 2, r.right, r.bottom };
                            fill_solid(mdc, bar, s_theme_.accent_bdr);
                        }
                        if (r.right - r.left > 6) {
                            HGDIOBJ prev_f = SelectObject(mdc, ((r.right - r.left) < 76) ? sub_font_ : ui_font_);
                            RECT tr{ r.left + 3, r.top, r.right - 3, r.bottom - (wg.accent ? 2 : 1) };
                            SetTextColor(mdc, wg.accent ? s_theme_.text : s_theme_.subtab_text);
                            DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            SelectObject(mdc, prev_f);
                        }
                        break;
                    }
                    if (is_section_header(wg.id)) {
                        const COLORREF bgc = hov ? s_theme_.subtab_hover : s_theme_.subtab_bg;
                        fill_solid(mdc, r, bgc);
                        draw_rect_border(mdc, r, s_theme_.group_border);
                        const int cx = r.left + 10;
                        const int cy = (r.top + r.bottom) / 2;
                        HGDIOBJ op = SelectObject(mdc, pen_arrow_);
                        if (wg.accent) {
                            // Down chevron (open)
                            MoveToEx(mdc, cx - 3, cy - 1, nullptr);
                            LineTo(mdc, cx, cy + 2);
                            LineTo(mdc, cx + 4, cy - 2);
                        } else {
                            // Right chevron (closed)
                            MoveToEx(mdc, cx - 2, cy - 3, nullptr);
                            LineTo(mdc, cx + 2, cy);
                            LineTo(mdc, cx - 2, cy + 4);
                        }
                        SelectObject(mdc, op);

                        int right_limit = r.right - 8;
                        if (wg.edit_id > 0) {
                            const int n_on  = (wg.edit_id >> 8) & 0xFF;
                            const int n_tot = wg.edit_id & 0xFF;
                            wchar_t cbuf[32]{};
                            std::swprintf(cbuf, 32, L"%d of %d on", n_on, n_tot);
                            SelectObject(mdc, sub_font_);
                            SIZE cs{};
                            GetTextExtentPoint32W(mdc, cbuf, static_cast<int>(std::wcslen(cbuf)), &cs);
                            RECT crc{ std::max<LONG>(r.left + 24, r.right - cs.cx - 10), r.top, r.right - 8, r.bottom };
                            SetTextColor(mdc, s_theme_.muted);
                            DrawTextW(mdc, cbuf, -1, &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                            SelectObject(mdc, ui_font_);
                            right_limit = std::min<int>(right_limit, static_cast<int>(crc.left) - 6);
                        } else if (wg.id == kWSecSmartFill || wg.id == kWSecUndoTree ||
                                   wg.id == kWSecActionsPlus || wg.id == kWSecBackup ||
                                   wg.id == kWSecLayerPopup || wg.id == kWSecCmdBarGroups ||
                                   wg.id == kWSecShiftLinePressure || wg.id == kWSecBrushSizeLock ||
                                   wg.id == kWSecVerticalPanelDock || wg.id == kWSecLayerEye ||
                                   wg.id == kWSecHeaderDblTapCollapse) {
                            right_limit = r.right - 26;
                        }

                        const int title_x = r.left + 21;
                        if (right_limit > title_x + 12) {
                            SetTextColor(mdc, s_theme_.text);
                            if (wg.caveat && (right_limit - title_x) > exp_tag_w + 36) {
                                SIZE ts{};
                                GetTextExtentPoint32W(mdc, wg.text.c_str(), static_cast<int>(wg.text.size()), &ts);
                                const int avail_ttl = std::max(24, (right_limit - title_x) - exp_tag_w - 7);
                                const int draw_w = std::min<int>(ts.cx + 2, avail_ttl);
                                RECT tr{ title_x, r.top, title_x + draw_w, r.bottom };
                                DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                                draw_exp_tag(mdc, tr.right + 5, cy, right_limit);
                            } else {
                                RECT tr{ title_x, r.top, right_limit, r.bottom };
                                DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            }
                        }
                        break;
                    }
                    if (is_more_toggle(wg.id)) {
                        const int cx = r.left + 5;
                        const int cy = (r.top + r.bottom) / 2;
                        HGDIOBJ op = SelectObject(mdc, pen_arrow_);
                        if (wg.accent) {
                            MoveToEx(mdc, cx - 3, cy - 1, nullptr);
                            LineTo(mdc, cx, cy + 2);
                            LineTo(mdc, cx + 4, cy - 2);
                        } else {
                            MoveToEx(mdc, cx - 2, cy - 3, nullptr);
                            LineTo(mdc, cx + 2, cy);
                            LineTo(mdc, cx - 2, cy + 4);
                        }
                        SelectObject(mdc, op);
                        SelectObject(mdc, sub_font_);
                        SetTextColor(mdc, hov ? s_theme_.text : s_theme_.muted);
                        RECT tr{ r.left + 14, r.top, r.right, r.bottom };
                        DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                        SelectObject(mdc, ui_font_);
                        break;
                    }
                    const bool is_subtab = (wg.id >= kWSubTab0 && wg.id <= kWSubTab5);
                    if (is_subtab) {
                        const COLORREF bgc = wg.accent ? s_theme_.subtab_active
                                                       : (hov ? s_theme_.subtab_hover : s_theme_.subtab_bg);
                        const COLORREF bdc = wg.accent ? s_theme_.accent_bdr : s_theme_.subtab_border;
                        fill_solid(mdc, r, bgc);
                        draw_rect_border(mdc, r, bdc);
                        if (wg.accent && (r.bottom - r.top) >= 4) {
                            RECT bar{ r.left + 1, r.bottom - 3, r.right - 1, r.bottom - 1 };
                            fill_solid(mdc, bar, s_theme_.accent_bdr);
                        }
                        if (r.right - r.left > 6) {
                            HGDIOBJ prev_f = SelectObject(mdc, ((r.right - r.left) < 92) ? sub_font_ : ui_font_);
                            RECT tr{ r.left + 3, r.top, r.right - 3, r.bottom - (wg.accent ? 2 : 0) };
                            SetTextColor(mdc, wg.accent ? s_theme_.text : s_theme_.subtab_text);
                            DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            SelectObject(mdc, prev_f);
                        }
                        break;
                    }
                    const COLORREF bgc = wg.accent ? (hov ? s_theme_.accent_hover : s_theme_.accent)
                                                   : (hov ? s_theme_.ctrl_hover : s_theme_.ctrl_fill);
                    const COLORREF bdc = wg.accent ? s_theme_.accent_bdr : s_theme_.ctrl_border;
                    fill_solid(mdc, r, bgc);
                    draw_rect_border(mdc, r, bdc);
                    if (r.right - r.left > 8) {
                        RECT tr{ r.left + 4, r.top, r.right - 4, r.bottom };
                        SetTextColor(mdc, wg.accent ? s_theme_.accent_text : s_theme_.text);
                        DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    }
                    break;
                }

                case WKind::EditFrame:
                    fill_solid(mdc, r, s_theme_.list_bg);
                    draw_rect_border(mdc, r, s_theme_.ctrl_border);
                    break;

                case WKind::RuleList: {
                    fill_solid(mdc, r, s_theme_.list_bg);
                    constexpr int kRowH = 21;
                    const int vis = std::max(1, static_cast<int>(r.bottom - r.top - 2) / kRowH);
                    const int max_rs = std::max(0, static_cast<int>(rules_.size()) - vis);
                    rule_scroll_ = std::clamp(rule_scroll_, 0, max_rs);
                    if (rules_.empty()) {
                        SetTextColor(mdc, s_theme_.muted);
                        RECT tr{ r.left + 8, r.top + 6, r.right - 8, r.bottom - 4 };
                        if (tr.right > tr.left) {
                            DrawTextW(mdc, L"(No custom rules)", -1, &tr,
                                      DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                        }
                    } else {
                        for (int i = 0; i < vis; ++i) {
                            const int idx = rule_scroll_ + i;
                            if (idx >= static_cast<int>(rules_.size())) break;
                            RECT rr{ r.left + 1, r.top + 1 + i * kRowH, r.right - 1, std::min<int>(r.bottom - 1, r.top + 1 + (i + 1) * kRowH) };
                            if (idx == rule_sel_) fill_solid(mdc, rr, s_theme_.list_sel);
                            else if ((idx & 1) != 0) fill_solid(mdc, rr, s_theme_.list_alt);
                            SetTextColor(mdc, (idx == rule_sel_ && s_theme_.is_dark) ? s_theme_.accent_text : s_theme_.text);
                            std::wstring line = std::to_wstring(idx + 1) + L". " + format_rule_summary(rules_[idx]);
                            RECT tr{ rr.left + 6, rr.top, rr.right - 6, rr.bottom };
                            if (tr.right > tr.left) {
                                DrawTextW(mdc, line.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                            }
                        }
                    }
                    draw_rect_border(mdc, r, s_theme_.ctrl_border);
                    break;
                }
                default: break;
            }
        };

        // --------------------------------------------------------------------
        // SCROLLED BODY PASS: strictly clipped to [0, content_right) x [pin_h, h)
        // --------------------------------------------------------------------
        if (clip.bottom > pin_h) {
            const RECT body_clip{ clip.left, std::max<LONG>(pin_h, clip.top), std::min<LONG>(content_right, clip.right), clip.bottom };
            if (body_clip.right > body_clip.left && body_clip.bottom > body_clip.top) {
                const int saved_clip = SaveDC(mdc);
                IntersectClipRect(mdc, body_clip.left, body_clip.top, body_clip.right, body_clip.bottom);

                // Pass 1: Section body borders & vertical indent bars
                for (const auto& wg : widgets_) {
                    if (wg.kind != WKind::GroupBox) continue;
                    RECT r{ wg.rc.left, wg.rc.top - sy, wg.rc.right, wg.rc.bottom - sy };
                    if (r.bottom <= body_clip.top || r.top >= body_clip.bottom || r.right <= r.left) continue;
                    if (wg.text.empty()) {
                        draw_rect_border(mdc, r, s_theme_.group_border);
                    } else if (r.right > r.left + 8) {
                        RECT box{ r.left, r.top + 7, r.right, r.bottom };
                        draw_rect_border(mdc, box, s_theme_.group_border);
                        SIZE ts{};
                        GetTextExtentPoint32W(mdc, wg.text.c_str(), static_cast<int>(wg.text.size()), &ts);
                        const LONG max_title_r = r.right - 8;
                        if (max_title_r > r.left + 16) {
                            const LONG gap_r = std::min<LONG>(r.right - 6, r.left + 18 + ts.cx);
                            RECT gap{ r.left + 10, r.top, gap_r, r.top + 15 };
                            fill_solid(mdc, gap, s_theme_.bg);
                            SetTextColor(mdc, s_theme_.group_title);
                            RECT tr{ r.left + 14, r.top, max_title_r, r.top + 16 };
                            DrawTextW(mdc, wg.text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                        }
                    }
                }

                // Pass 2: Non-pinned controls
                for (const auto& wg : widgets_) {
                    if (wg.kind == WKind::GroupBox || is_pinned_widget(wg.id)) continue;
                    RECT r{ wg.rc.left, wg.rc.top - sy, wg.rc.right, wg.rc.bottom - sy };
                    if (r.bottom <= body_clip.top || r.top >= body_clip.bottom ||
                        r.right <= body_clip.left || r.left >= body_clip.right || r.right <= r.left) continue;
                    draw_control(wg, r);
                }

                if (saved_clip != 0) RestoreDC(mdc, saved_clip);
            }
        }

        // Scrollbar (below pinned strip)
        if (max_scroll > 0 && w >= 16 && h > pin_h + 16) {
            RECT trk{ w - 12, pin_h + 4, w - 4, h - 4 };
            fill_solid(mdc, trk, s_theme_.sb_track);
            const int trk_h   = std::max(1, static_cast<int>(trk.bottom - trk.top));
            const int vis_h   = std::max(1, h - pin_h);
            const int body_h  = std::max(1, content_h_ - pin_h);
            const int thumb_h = std::clamp((trk_h * vis_h) / body_h, 24, trk_h);
            const int thumb_y = trk.top + ((trk_h - thumb_h) * scroll_y_) / max_scroll;
            RECT thm{ w - 11, thumb_y, w - 5, thumb_y + thumb_h };
            fill_solid(mdc, thm, (sb_drag_ || hover_id_ == kWScrollBar) ? s_theme_.sb_hover : s_theme_.sb_thumb);
        }

        // --------------------------------------------------------------------
        // PINNED TOP HEADER PASS: always crisp on top of scrolled body
        // --------------------------------------------------------------------
        if (pin_h > 0 && clip.top < pin_h) {
            const RECT pin_clip{ clip.left, clip.top, clip.right, std::min<LONG>(pin_h, clip.bottom) };
            const int saved_pin = SaveDC(mdc);
            IntersectClipRect(mdc, pin_clip.left, pin_clip.top, pin_clip.right, pin_clip.bottom);
            RECT pbg{ 0, 0, w, pin_h };
            fill_solid(mdc, pbg, s_theme_.bg);
            for (const auto& wg : widgets_) {
                if (!is_pinned_widget(wg.id)) continue;
                const RECT& r = wg.rc;
                if (r.bottom <= pin_clip.top || r.top >= pin_clip.bottom ||
                    r.right <= pin_clip.left || r.left >= pin_clip.right || r.right <= r.left) continue;
                draw_control(wg, r);
            }
            RECT div{ 0, pin_h - 1, w, pin_h };
            fill_solid(mdc, div, s_theme_.group_border);
            if (saved_pin != 0) RestoreDC(mdc, saved_pin);
        }

        if (bb_dc_) {
            BitBlt(hdc, clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top,
                   mdc, clip.left, clip.top, SRCCOPY);
        }
        SelectObject(mdc, ofnt);
    }

    void invalidate_widget_by_id(HWND hwnd, WidgetId id) const noexcept {
        if (!hwnd || id == kWNone) return;
        RECT cr{};
        if (!GetClientRect(hwnd, &cr)) return;
        const int w = cr.right - cr.left, h = cr.bottom - cr.top;
        if (id == kWScrollBar) {
            RECT sb{ std::max(0, w - 16), s_scroll_top_y_, w, h };
            InvalidateRect(hwnd, &sb, FALSE);
            return;
        }
        const bool pinned = is_pinned_widget(id);
        for (const auto& wg : widgets_) {
            if (wg.id == id) {
                const int y_off = pinned ? 0 : scroll_y_;
                RECT r{ wg.rc.left - 2, wg.rc.top - y_off - 2, wg.rc.right + 2, wg.rc.bottom - y_off + 2 };
                if (r.bottom > 0 && r.top < h) {
                    InvalidateRect(hwnd, &r, FALSE);
                }
                return;
            }
        }
    }

    static constexpr bool is_interactive_widget(const Widget* wg) noexcept {
        if (!wg || wg->id == kWNone) return false;
        return wg->kind == WKind::Button   || wg->kind == WKind::CheckBox ||
               wg->kind == WKind::DropDown || wg->kind == WKind::RuleList;
    }

    const Widget* hit_test(int mx, int my, int w, int h) const noexcept {
        if (my < s_scroll_top_y_) {
            for (auto it = widgets_.rbegin(); it != widgets_.rend(); ++it) {
                if (it->id == kWNone || !is_pinned_widget(it->id)) continue;
                if (mx >= it->rc.left && mx < it->rc.right && my >= it->rc.top && my < it->rc.bottom) {
                    return &(*it);
                }
            }
            return nullptr;
        }
        if (mx >= w - 14 && content_h_ > h) return nullptr;
        const int cy = my + scroll_y_;
        for (auto it = widgets_.rbegin(); it != widgets_.rend(); ++it) {
            if (it->id == kWNone || is_pinned_widget(it->id)) continue;
            if (mx >= it->rc.left && mx < it->rc.right && cy >= it->rc.top && cy < it->rc.bottom) {
                return &(*it);
            }
        }
        return nullptr;
    }

    // Hold Space to Scroll (panel_space_pan.hpp). Static member functions only:
    // 0 bytes added to sizeof(TurboFeaturesPanel), member layout untouched (Gen-0 ABI).
    static void psp_apply(void* ctx, HWND, int /*x*/, int y) noexcept {
        static_cast<TurboFeaturesPanel*>(ctx)->scroll_to(y);           // clamp + reposition_edits + RedrawWindow
    }
    static void psp_on_begin(void* ctx, HWND, int) noexcept {
        static_cast<TurboFeaturesPanel*>(ctx)->close_dropdown_popup();  // the popup would float at a stale position
    }

public:
    // Gen-0 ABI probes (constexpr, no storage): pinned by static_assert below the class.
    static constexpr size_t abi_off_content_h() noexcept    { return offsetof(TurboFeaturesPanel, content_h_); }
    static constexpr size_t abi_off_scroll_y() noexcept     { return offsetof(TurboFeaturesPanel, scroll_y_); }
    static constexpr size_t abi_off_sb_drag() noexcept      { return offsetof(TurboFeaturesPanel, sb_drag_); }
    static constexpr size_t abi_off_popup_scroll() noexcept { return offsetof(TurboFeaturesPanel, popup_scroll_); }
    static constexpr size_t abi_off_panel_hwnd() noexcept   { return offsetof(TurboFeaturesPanel, panel_hwnd_); }
    static constexpr size_t abi_off_cfg() noexcept          { return offsetof(TurboFeaturesPanel, cfg_); }

private:
    void scroll_to(int new_y) {
        if (!panel_hwnd_) return;
        RECT cr{};
        GetClientRect(panel_hwnd_, &cr);
        const int max_s = std::max(0, content_h_ - static_cast<int>(cr.bottom - cr.top));
        new_y = std::clamp(new_y, 0, max_s);
        if (new_y == scroll_y_) return;
        scroll_y_ = new_y;
        reposition_edits();
        RedrawWindow(panel_hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    static LRESULT CALLBACK panel_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return panel_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT panel_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<TurboFeaturesPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        // Hold Space to Scroll: Space + drag pans the panel (including starts on the top header
        // strip so a Space-drag near the top never falls through to the master Turbo on/off toggle).
        if (PanelSpacePan::wants(hwnd, msg)) {
            RECT cr{}; GetClientRect(hwnd, &cr);
            const int w = cr.right - cr.left, h = cr.bottom - cr.top;
            const int max_s = std::max(0, self->content_h_ - h);                    // same expression as scroll_to()
            PanRegion reg{};
            reg.viewport = { 0, 0, w - (max_s > 0 ? 14 : 0), h };                   // whole panel left of scrollbar
            reg.pos_y = &self->scroll_y_;
            reg.max_y = max_s;
            reg.apply = &psp_apply;
            PanHost host{};
            host.regions    = &reg;
            host.count      = 1;
            host.ctx        = self;
            host.on_begin   = &psp_on_begin;
            host.suppressed = is_capturing_hotkey() || self->sb_drag_ || self->shutting_down_;
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }

        switch (msg) {
            case WM_CLOSE:
                self->close_dropdown_popup();
                ShowWindow(hwnd, SW_HIDE);
                return 0;

            case WM_TIMER:
                if (wp == kDockTrackTimerId) {
                    // Live CSP theme sync (detects Dark/Light & Interface Density slider changes automatically!)
                    self->refresh_theme_if_changed(false);
                    if (IsWindowVisible(hwnd) && self->active_tab_ == 0 && s_on_redo_status_) {
                        wchar_t cur_st[160]{};
                        s_on_redo_status_(cur_st, 160);
                        if (std::wcscmp(cur_st, s_last_redo_status_) != 0) {
                            wcsncpy_s(s_last_redo_status_, cur_st, _TRUNCATE);
                            for (auto& w : self->widgets_) {
                                if (w.id == kWLblRedoStatus) {
                                    w.text = cur_st;
                                    InvalidateRect(hwnd, nullptr, FALSE);
                                    break;
                                }
                            }
                        }
                    }
                    if (IsWindowVisible(hwnd) && self->active_tab_ == 2 && s_on_bug_log_status_) {
                        wchar_t cur_bl[200]{};
                        s_on_bug_log_status_(cur_bl, 200);
                        wchar_t cur_btn[40]{};
                        bool cur_busy = false;
                        if (s_on_bug_log_button_) s_on_bug_log_button_(cur_btn, 40, &cur_busy);
                        if (std::wcscmp(cur_bl, s_last_bug_status_) != 0 || std::wcscmp(cur_btn, s_last_bug_button_) != 0) {
                            wcsncpy_s(s_last_bug_status_, cur_bl, _TRUNCATE);
                            wcsncpy_s(s_last_bug_button_, cur_btn, _TRUNCATE);
                            RECT bcr{};
                            if (GetClientRect(hwnd, &bcr) && (bcr.right - bcr.left) > 0 && (bcr.bottom - bcr.top) > 0) {
                                const int bw = bcr.right - bcr.left;
                                const int bh = bcr.bottom - bcr.top;
                                self->last_wm_size_w_ = bw;
                                self->last_wm_size_h_ = bh;
                                self->layout_controls(bw);
                                self->scroll_y_ = std::clamp(self->scroll_y_, 0, std::max(0, self->content_h_ - bh));
                                self->reposition_edits();
                            }
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    if (self->native_registered_ && self->native_view_ptr_) {
                        // Skip fallback poll while user is mid-drag (vfn_view_set_rect already handles live resize/dock!)
                        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                            self->sync_native_view_host(self->native_view_ptr_);
                        }
                    } else {
                        self->apply_dock_geometry(false);
                    }
                }
                return 0;

            case WM_ERASEBKGND:
                return 1;

            // v3.5.0: Handle NC/cursor messages directly on borderless native child panel so
            // external Win32 DefWindowProcW hooks (e.g. Windhawk titlebar mods) never burn UI FPS!
            case WM_NCPAINT:
                if (self->native_registered_) return 0;
                break;

            case WM_NCCALCSIZE:
                // Return 0 (NOT WVR_REDRAW!) so Win32 preserves existing surface bits during resize
                // until our atomic double-buffered BitBlt paints the new frame (zero frame flicker!).
                if (self->native_registered_) return 0;
                break;

            case WM_NCHITTEST:
                if (self->native_registered_) return HTCLIENT;
                break;

            case WM_SETCURSOR: {
                HCURSOR want = self->arrow_cursor_;
                if (reinterpret_cast<HWND>(wp) == hwnd && LOWORD(lp) == HTCLIENT) {
                    POINT pt{};
                    RECT cr{};
                    if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) && GetClientRect(hwnd, &cr)) {
                        const int w = cr.right - cr.left, h = cr.bottom - cr.top;
                        const bool over_sb = (pt.y >= s_scroll_top_y_ && pt.x >= w - 14 && self->content_h_ > h);
                        if (over_sb || is_interactive_widget(self->hit_test(pt.x, pt.y, w, h))) {
                            want = csp_hand_cursor();
                        }
                    }
                }
                LRESULT cur_res = 0;
                if (handle_csp_hosted_setcursor(hwnd, wp, lp, cur_res, want)) {
                    return cur_res;
                }
                break;
            }

            case WM_CTLCOLOREDIT: {
                HDC dc = reinterpret_cast<HDC>(wp);
                SetTextColor(dc, s_theme_.text);
                SetBkColor(dc, s_theme_.list_bg);
                return reinterpret_cast<LRESULT>(self->edit_brush_);
            }

            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
                mmi->ptMinTrackSize.x = 360;
                mmi->ptMinTrackSize.y = 320;
                return 0;
            }

            case WM_SIZE: {
                const int w = LOWORD(lp), h = HIWORD(lp);
                if (w > 0 && h > 0) {
                    const bool dims_changed = (w != self->last_wm_size_w_ || h != self->last_wm_size_h_);
                    self->last_wm_size_w_ = w;
                    self->last_wm_size_h_ = h;
                    self->layout_controls(w);
                    const int max_s = std::max(0, self->content_h_ - h);
                    self->scroll_y_ = std::clamp(self->scroll_y_, 0, max_s);
                    const bool edits_moved = self->reposition_edits();
                    if (!self->in_dock_move_) {
                        RECT wr{};
                        if (GetWindowRect(hwnd, &wr)) {
                            self->cfg_.features_panel_width = static_cast<uint32_t>(std::clamp<int>(static_cast<int>(wr.right - wr.left), 220, 640));
                        }
                    }
                    // Synchronous double-buffered repaint + double-buffered child EDIT sync (zero flicker!)
                    if (dims_changed || edits_moved) {
                        RedrawWindow(hwnd, nullptr, nullptr,
                                     RDW_INVALIDATE | RDW_UPDATENOW |
                                     (edits_moved ? RDW_ALLCHILDREN : 0));
                    }
                }
                return 0;
            }

            case WM_COMMAND: {
                if (HIWORD(wp) == EN_CHANGE && !self->suppress_edit_notify_) {
                    const int id = LOWORD(wp);
                    if (id == kEdtSmartGap || id == kEdtHistDebounce || id == kEdtHistIdleSec ||
                        id == kEdtHistBudgetMb || id == kEdtHistRetDays ||
                        id == kEdtCompCacheMb || id == kEdtSlabPoolMb || id == kEdtPlayTimerMs ||
                        id == kEdtSmoothSpeed || id == kEdtRotDtapPx) {
                        self->sync_edits_and_commit();
                    }
                }
                return 0;
            }

            case WM_PAINT: {
                s_pending_resize_paint_.store(false, std::memory_order_release);
                self->refresh_theme_if_changed(false, false);
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                if (cw > 0 && ch > 0 &&
                    (cw != s_last_layout_w_ || cw != self->last_wm_size_w_ || ch != self->last_wm_size_h_ || self->widgets_.empty())) {
                    self->last_wm_size_w_ = cw;
                    self->last_wm_size_h_ = ch;
                    self->layout_controls(cw);
                    self->scroll_y_ = std::clamp(self->scroll_y_, 0, std::max(0, self->content_h_ - ch));
                    self->reposition_edits();
                }
                self->paint_panel(hdc, cw, ch, &ps.rcPaint);
                EndPaint(hwnd, &ps);
                return 0;
            }

            case WM_MOUSELEAVE: {
                notify_csp_cursor_changed();
                if (self->hover_id_ != kWNone) {
                    const WidgetId old_h = self->hover_id_;
                    self->hover_id_ = kWNone;
                    self->invalidate_widget_by_id(hwnd, old_h);
                }
                return 0;
            }

            case WM_MOUSEMOVE: {
                RECT cr{}; GetClientRect(hwnd, &cr);
                const int w = cr.right - cr.left, h = cr.bottom - cr.top;
                const int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                if (self->sb_drag_) {
                    const int pin_h = std::clamp(s_scroll_top_y_, 0, h);
                    const int max_s = std::max(1, self->content_h_ - h);
                    const int trk_h = std::max(1, (h - 4) - (pin_h + 4));
                    const int vis_h = std::max(1, h - pin_h);
                    const int body_h = std::max(1, self->content_h_ - pin_h);
                    const int thm_h = std::clamp((trk_h * vis_h) / body_h, 24, trk_h);
                    const int span  = std::max(1, trk_h - thm_h);
                    self->scroll_to(self->sb_drag_start_scroll_ + ((my - self->sb_drag_start_y_) * max_s) / span);
                    return 0;
                }
                WidgetId nh = kWNone;
                bool nh_interactive = false;
                if (my >= s_scroll_top_y_ && mx >= w - 14 && self->content_h_ > h) {
                    nh = kWScrollBar;
                    nh_interactive = true;
                } else if (const Widget* wg = self->hit_test(mx, my, w, h)) {
                    nh = wg->id;
                    nh_interactive = is_interactive_widget(wg);
                }
                if (nh != self->hover_id_) {
                    const WidgetId old_h = self->hover_id_;
                    self->hover_id_ = nh;
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    self->invalidate_widget_by_id(hwnd, old_h);
                    self->invalidate_widget_by_id(hwnd, nh);
                    sync_hosted_hover_cursor(hwnd, nh_interactive, self->arrow_cursor_);
                }
                return 0;
            }

            case WM_MOUSEACTIVATE:
                // Never steal focus/activation from CSP's canvas when clicking our docked panel!
                if (self->native_registered_) {
                    return MA_NOACTIVATE;
                }
                break;

            case WM_LBUTTONDOWN: {
                self->close_dropdown_popup();
                const int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
                // Even when max_scroll == 0 (no pan started), never let a plain Space+click on the
                // pinned header accidentally toggle the master "Turbo on" switch or change tabs.
                if (my < s_scroll_top_y_ &&
                    PanelSpacePan::plain_space_held(hwnd, is_capturing_hotkey() || self->sb_drag_ || self->shutting_down_)) {
                    return 0;
                }

                // If user clicked inside an EditFrame padding area (below pinned strip), focus its child EDIT control directly!
                if (my >= s_scroll_top_y_) {
                    const int click_cy = my + self->scroll_y_;
                    for (const auto& ew : self->widgets_) {
                        if (ew.kind == WKind::EditFrame && ew.edit_id != 0 &&
                            mx >= ew.rc.left && mx < ew.rc.right &&
                            click_cy >= ew.rc.top && click_cy < ew.rc.bottom) {
                            if (HWND ed = GetDlgItem(hwnd, ew.edit_id); ed && IsWindowVisible(ed)) {
                                SetFocus(ed);
                                return 0;
                            }
                        }
                    }
                }

                // If a child EDIT control had keyboard focus, return focus to CSP's host window
                // so Spacebar pan & tool shortcuts immediately work again on the canvas.
                if (self->native_registered_) {
                    HWND cur_focus = GetFocus();
                    if (cur_focus && IsChild(hwnd, cur_focus)) {
                        HWND host = GetParent(hwnd);
                        if (host && IsWindow(host)) SetFocus(host);
                    }
                }
                RECT cr{}; GetClientRect(hwnd, &cr);
                const int w = cr.right - cr.left, h = cr.bottom - cr.top;

                if (my >= s_scroll_top_y_ && mx >= w - 14 && self->content_h_ > h) {
                    self->sb_drag_ = true;
                    self->sb_drag_start_y_ = my;
                    self->sb_drag_start_scroll_ = self->scroll_y_;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                const Widget* wg = self->hit_test(mx, my, w, h);
                if (!wg) return 0;

                // Re-query live client bounds after any callback that may synchronously resize the
                // panel (e.g. toggling Turbo on/off or Side-by-Side Panel Docking flattens/restores
                // splits and fires WM_SIZE mid-click, invalidating the pre-click `w, h`).
                auto relayout_live = [&]() {
                    RECT lcr{};
                    if (GetClientRect(hwnd, &lcr) && (lcr.right - lcr.left) > 0 && (lcr.bottom - lcr.top) > 0) {
                        const int cw = lcr.right - lcr.left;
                        const int ch = lcr.bottom - lcr.top;
                        self->last_wm_size_w_ = cw;
                        self->last_wm_size_h_ = ch;
                        self->layout_controls(cw);
                        self->scroll_y_ = std::clamp(self->scroll_y_, 0, std::max(0, self->content_h_ - ch));
                        self->reposition_edits();
                    }
                };

                if (wg->kind == WKind::CheckBox) {
                    self->toggle_checkbox(wg->id);
                    relayout_live();
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                } else if (wg->kind == WKind::DropDown) {
                    if (wg->id == kWDdRuleTool) {
                        self->ensure_tools_loaded(false);
                    }
                    self->open_dropdown_popup(wg->id, wg->rc);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wg->kind == WKind::RuleList) {
                    const int rel_y = (my + self->scroll_y_) - wg->rc.top - 1;
                    const int idx = self->rule_scroll_ + rel_y / 21;
                    if (idx >= 0 && idx < static_cast<int>(self->rules_.size())) {
                        self->rule_sel_ = idx;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                } else if (wg->kind == WKind::Button) {
                    if (is_section_header(wg->id)) {
                        const uint32_t bit = section_mask_bit(wg->id);
                        if (auto* e = self->live_ext_mut()) {
                            e->panel_open_sections_mask ^= bit;
                            self->commit_live(false);
                        }
                        relayout_live();
                        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                        return 0;
                    }
                    if (is_more_toggle(wg->id)) {
                        const uint32_t bit = 1u << static_cast<uint32_t>(wg->id - kWMoreSmart);
                        s_more_open_mask_ ^= bit;
                        relayout_live();
                        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                        return 0;
                    }
                    switch (wg->id) {
                        case kWTabFeatures:
                            if (self->active_tab_ != 0) {
                                self->active_tab_ = 0;
                                s_hotkey_capture_target_.store(0, std::memory_order_release);
                                self->scroll_y_ = 0;
                                if (self->live_cfg_ptr_) self->cfg_ = *self->live_cfg_ptr_;
                                self->sync_edits_from_cfg();
                                self->layout_controls(w);
                                self->reposition_edits();
                                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                                return 0;
                            }
                            break;
                        case kWTabSettings:
                            if (self->active_tab_ != 1) {
                                self->active_tab_ = 1;
                                s_hotkey_capture_target_.store(0, std::memory_order_release);
                                self->scroll_y_ = 0;
                                if (self->live_cfg_ptr_) self->cfg_ = *self->live_cfg_ptr_;
                                self->sync_edits_from_cfg();
                                self->layout_controls(w);
                                self->reposition_edits();
                                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                                return 0;
                            }
                            break;
                        case kWTabExperimental:
                            if (self->active_tab_ != 2) {
                                self->active_tab_ = 2;
                                s_hotkey_capture_target_.store(0, std::memory_order_release);
                                self->scroll_y_ = 0;
                                if (self->live_cfg_ptr_) self->cfg_ = *self->live_cfg_ptr_;
                                self->sync_edits_from_cfg();
                                self->layout_controls(w);
                                self->reposition_edits();
                                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                                return 0;
                            }
                            break;
                        case kWSubTab0:
                        case kWSubTab1:
                        case kWSubTab2:
                        case kWSubTab3:
                        case kWSubTab4:
                        case kWSubTab5: {
                            const int tab_idx = std::clamp(self->active_tab_, 0, 2);
                            const int sub_idx = static_cast<int>(wg->id) - static_cast<int>(kWSubTab0);
                            if (s_sub_tab_[tab_idx] != sub_idx) {
                                s_sub_tab_[tab_idx] = sub_idx;
                                s_hotkey_capture_target_.store(0, std::memory_order_release);
                                self->scroll_y_ = 0;
                                if (self->live_cfg_ptr_) self->cfg_ = *self->live_cfg_ptr_;
                                self->sync_edits_from_cfg();
                                self->layout_controls(w);
                                self->reposition_edits();
                                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                                return 0;
                            }
                            break;
                        }
                        case kWBtnScrubPxMinus:
                            self->cfg_.playback_scrub_px_per_step = (self->cfg_.playback_scrub_px_per_step > 6)
                                ? (self->cfg_.playback_scrub_px_per_step - 2) : 4u;
                            self->commit_live(false);
                            self->layout_controls(w);
                            break;
                        case kWBtnScrubPxPlus:
                            self->cfg_.playback_scrub_px_per_step = (self->cfg_.playback_scrub_px_per_step < 118)
                                ? (self->cfg_.playback_scrub_px_per_step + 2) : 120u;
                            self->commit_live(false);
                            self->layout_controls(w);
                            break;
                        case kWBtnRedoHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 1 ? 0 : 1, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnRedoHotkeyReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                wcsncpy_s(e->redo_recovery_hotkey, L"Ctrl+Shift+Alt+Z", _TRUNCATE);
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnTempLoopHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 2 ? 0 : 2, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnTempLoopHotkeyReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                wcsncpy_s(e->temp_loop_hotkey, L"Ctrl+Alt+L", _TRUNCATE);
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnTempLoopToggleNow:
                            if (s_on_temp_loop_toggle_) s_on_temp_loop_toggle_();
                            self->layout_controls(w);
                            break;
                        case kWBtnCmdBarNextHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 5 ? 0 : 5, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnCmdBarNextHotkeyReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                wcsncpy_s(e->cmdbar_group_next_hotkey, L"Ctrl+Alt+G", _TRUNCATE);
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnCmdBarMenuHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 6 ? 0 : 6, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnCmdBarMenuHotkeyReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                e->cmdbar_group_menu_hotkey[0] = L'\0';
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnCmdBarOpenMenu:
                            if (s_on_cmdbar_open_menu_) s_on_cmdbar_open_menu_();
                            self->layout_controls(w);
                            break;
                        case kWBtnBrushLockHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 7 ? 0 : 7, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnBrushLockHotkeyReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                e->brush_size_lock_hotkey[0] = L'\0';
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnBrushLockUnlockAll:
                            if (s_on_brush_lock_unlock_all_) s_on_brush_lock_unlock_all_();
                            self->layout_controls(w);
                            InvalidateRect(hwnd, nullptr, FALSE);
                            break;
                        case kWBtnExpActionsStudio:
                            if (s_on_exp_actions_studio_) s_on_exp_actions_studio_();
                            break;
                        case kWBtnExpActionsMyList:
                            if (s_on_exp_actions_my_list_) s_on_exp_actions_my_list_();
                            break;
                        case kWBtnExpActionsRecord:
                            if (s_on_exp_actions_record_) s_on_exp_actions_record_();
                            self->layout_controls(w);
                            InvalidateRect(hwnd, nullptr, FALSE);
                            break;
                        case kWBtnExpActionsRunFirst:
                            if (s_on_exp_actions_run_) s_on_exp_actions_run_();
                            self->layout_controls(w);
                            break;
                        case kWBtnRefreshCanvasHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 3 ? 0 : 3, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnRefreshCanvasReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                wcsncpy_s(e->refresh_canvas_hotkey, L"Ctrl+Shift+Alt+R", _TRUNCATE);
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnRefreshCanvasNow:
                            if (s_on_refresh_canvas_) s_on_refresh_canvas_();
                            break;
                        case kWBtnDrawGpu:
                        case kWBtnDrawCpu:
                            self->set_gpu_rendering(wg->id == kWBtnDrawGpu);
                            relayout_live(); // `wg` dangles after this
                            break;
                        case kWBtnTurboToggleHotkey: {
                            const int cur = s_hotkey_capture_target_.load(std::memory_order_acquire);
                            s_hotkey_capture_panel_.store(self, std::memory_order_release);
                            s_hotkey_capture_target_.store(cur == 4 ? 0 : 4, std::memory_order_release);
                            self->layout_controls(w);
                            break;
                        }
                        case kWBtnTurboToggleReset:
                            s_hotkey_capture_target_.store(0, std::memory_order_release);
                            if (auto* e = self->live_ext_mut()) {
                                wcsncpy_s(e->turbo_toggle_hotkey, L"Ctrl+Alt+Home", _TRUNCATE);
                                self->commit_live(false);
                            }
                            self->layout_controls(w);
                            break;
                        case kWBtnRedoRecoverNow:
                            if (s_on_redo_recover_) s_on_redo_recover_(false);
                            self->layout_controls(w);
                            break;
                        case kWBtnRedoPickerNow:
                            if (s_on_redo_recover_) s_on_redo_recover_(true);
                            self->layout_controls(w);
                            break;
                        case kWBtnDockLeft:
                            self->dock_mode_ = 1;
                            self->cfg_.features_panel_dock = 1;
                            self->layout_controls(w);
                            self->apply_dock_geometry(true);
                            self->commit_live(false);
                            break;
                        case kWBtnDockRight:
                            self->dock_mode_ = 2;
                            self->cfg_.features_panel_dock = 2;
                            self->layout_controls(w);
                            self->apply_dock_geometry(true);
                            self->commit_live(false);
                            break;
                        case kWBtnDockFloat:
                            self->dock_mode_ = 0;
                            self->cfg_.features_panel_dock = 0;
                            self->layout_controls(w);
                            self->commit_live(false);
                            break;
                        case kWBtnUseActive:
                            self->ensure_tools_loaded(true);
                            break;
                        case kWBtnRuleAdd:  self->on_rule_add();    break;
                        case kWBtnRuleUp:   self->on_rule_move(-1); break;
                        case kWBtnRuleDown: self->on_rule_move(+1); break;
                        case kWBtnRuleDel:  self->on_rule_delete(); break;
                        case kWBtnOpenHistory:
                            if (self->history_engine_) self->history_engine_->open_history_browser(self->panel_hwnd_);
                            break;
                        case kWBtnHotReloadNow:
                            if (self->on_trigger_hot_reload_) self->on_trigger_hot_reload_();
                            break;
                        case kWBtnSaveBugLog:
                        case kWBtnOpenBugLogDir:
                            // Save captures the click instant and schedules the dialog; it returns at once.
                            // `wg` dangles after the re-layout below, so it is not touched again.
                            dispatch_bug_log_button(wg->id);
                            relayout_live();
                            break;
                        default: break;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            case WM_LBUTTONUP:
                if (self->sb_drag_) {
                    self->sb_drag_ = false;
                    ReleaseCapture();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;

            case WM_CAPTURECHANGED:
                if (self->sb_drag_) {
                    self->sb_drag_ = false;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;

            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                self->scroll_to(self->scroll_y_ - (delta > 0 ? 48 : -48));
                return 0;
            }

            default: break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    uint8_t*                  exe_base_       = nullptr;
    AutoToolSwitcher*         tool_switcher_  = nullptr;
    RunningFileHistoryEngine* history_engine_ = nullptr;
    LiveApplyCallbackFn       on_live_apply_  = nullptr;
    TriggerHotReloadFn        on_trigger_hot_reload_ = nullptr;
    const TurboConfig*        live_cfg_ptr_   = nullptr;
    HWND                      last_clipped_host_ = nullptr;
    bool                      tools_loaded_   = false;
    struct EditCacheEntry { bool init = false; bool visible = false; int x = 0, y = 0, w = 0, h = 0; };
    EditCacheEntry            edit_cache_[10]{};
    // Edits beyond the Gen-0 edit_cache_[10] (static: zero TurboFeaturesPanel layout change).
    static constexpr size_t   kEditCacheTail = 4;
    static inline EditCacheEntry s_edit_cache_tail_[kEditCacheTail]{};
    HCURSOR                   arrow_cursor_   = nullptr;
    int                       last_wm_size_w_ = 0;
    int                       last_wm_size_h_ = 0;

    PWStrCtorFn       fn_pwstr_ctor_    = nullptr;
    PWStrDtorFn       fn_pwstr_dtor_    = nullptr;
    SpDtorFn          fn_sp_dtor_       = nullptr;
    EvtIdRegFn        fn_evtid_reg_     = nullptr;
    EvtIdGetFn        fn_evtid_get_     = nullptr;
    DockRegPaletteFn  fn_reg_palette_   = nullptr;
    DockRegBubbleFn   fn_reg_bubble_    = nullptr;
    DockSetPalVisFn   fn_set_pal_vis_   = nullptr;
    CmdDispatchFn     fn_cmd_dispatch_  = nullptr;
    MenuGetFn         fn_menu_get_      = nullptr;
    MenuFindItemFn    fn_menu_find_     = nullptr;
    MenuFindEvtFn     fn_menu_find_evt_ = nullptr;
    MenuFindIdxFn     fn_menu_find_idx_ = nullptr;
    MenuItemSubMenuFn fn_item_submenu_  = nullptr;
    MenuItemCreateFn  fn_item_create_   = nullptr;
    MenuAddItemFn     fn_menu_add_item_ = nullptr;
    SetMenuMgrFn      fn_set_menumgr_   = nullptr;
    PWViewCreateFn    fn_view_create_   = nullptr;
    PWViewGetWinFn    fn_view_get_win_  = nullptr;
    PWViewLocRectFn   fn_view_loc_rect_ = nullptr;
    PWViewConvWinFn   fn_view_conv_win_ = nullptr;
    PWViewIsVisFn     fn_view_is_vis_   = nullptr;
    void**            base_view_vtable_ = nullptr;
    PWOffCreateFn     fn_off_create_    = nullptr;
    PWOffInitRgbaFn   fn_off_init_      = nullptr;
    PWOffMarkDirtyFn  fn_mark_dirty_    = nullptr;
    TileAccCtorFn     fn_acc_ctor_      = nullptr;
    TileAccDtorFn     fn_acc_dtor_      = nullptr;
    TileAccLockFn     fn_acc_lock_      = nullptr;
    TileAccMoveFn     fn_acc_move_      = nullptr;
    TileAccPtrFn      fn_acc_rgb_       = nullptr;
    TileAccPtrFn      fn_acc_alpha_     = nullptr;
    TileAccIntFn      fn_acc_rstr_      = nullptr;
    TileAccIntFn      fn_acc_astr_      = nullptr;
    PWIconEntryCtorFn fn_icon_entry_    = nullptr;
    PWIconCreateFn    fn_icon_create_   = nullptr;

    bool     native_registered_    = false;
    bool     shutting_down_        = false;
    uint32_t reg_diag_flags_       = 0;
    int32_t  win_menu_insert_idx_  = -1;
    int32_t  win_menu_total_count_ = 0;
    int      active_tab_          = 0; // 0=Workflow Features, 1=Turbo Settings
    uint32_t evt_show_id_         = 0;
    uint32_t evt_bubble_id_     = 0;
    void*    native_view_ptr_   = nullptr;
    HWND     last_native_host_  = nullptr;
    RECT     last_native_rc_{};

    HWND  owner_hwnd_  = nullptr;
    HWND  panel_hwnd_  = nullptr;
    HWND  popup_hwnd_  = nullptr;
    HFONT  ui_font_       = nullptr;
    HFONT  sub_font_      = nullptr;
    HBRUSH edit_brush_    = nullptr;
    HBRUSH br_bg_         = nullptr;
    HBRUSH br_ctrl_fill_  = nullptr;
    HBRUSH br_ctrl_hover_ = nullptr;
    HBRUSH br_accent_     = nullptr;
    HBRUSH br_accent_hov_ = nullptr;
    HBRUSH br_list_bg_    = nullptr;
    HBRUSH br_list_alt_   = nullptr;
    HBRUSH br_list_sel_   = nullptr;
    HBRUSH br_sb_track_   = nullptr;
    HBRUSH br_sb_thumb_   = nullptr;
    HBRUSH br_sb_hover_   = nullptr;
    HPEN   pen_group_     = nullptr;
    HPEN   pen_ctrl_      = nullptr;
    HPEN   pen_accent_    = nullptr;
    HPEN   pen_check_     = nullptr;
    HPEN   pen_arrow_     = nullptr;
    HDC     bb_dc_     = nullptr;
    HBITMAP bb_bmp_    = nullptr;
    HGDIOBJ bb_old_bmp_ = nullptr;
    int     bb_w_      = 0;
    int     bb_h_      = 0;

    TurboConfig                     cfg_{};
    std::vector<ToolAssignmentRule> rules_;
    std::vector<SubToolEntry>       avail_tools_;
    std::vector<Widget>             widgets_;

    int      dock_mode_            = 2; // 0=Float, 1=Dock Left, 2=Dock Right
    bool     in_dock_move_         = false;
    bool     hidden_by_minimize_   = false;
    bool     suppress_edit_notify_ = false;
    int      content_h_            = 0;
    int      scroll_y_             = 0;
    int      rule_scroll_          = 0;
    int      rule_sel_             = -1;
    WidgetId hover_id_             = kWNone;
    bool     sb_drag_              = false;
    int      sb_drag_start_y_      = 0;
    int      sb_drag_start_scroll_ = 0;

    int dd_rule_name_mode_ = 0;
    int dd_rule_kind_      = 0;
    int dd_rule_color_     = 0;
    int dd_rule_blend_     = 0;
    int dd_rule_toggle_    = 0;
    int dd_rule_tool_      = 0;

    WidgetId                  popup_target_ = kWNone;
    std::vector<std::wstring> popup_items_;
    int                       popup_sel_    = -1;
    int                       popup_hover_  = -1;
    int                       popup_scroll_ = 0;

    // Static callbacks (0 bytes added to sizeof(TurboFeaturesPanel) -> 100% Gen 0 ABI-compatible!)
    static inline TriggerRedoRecFn                s_on_redo_recover_       = nullptr;
    static inline QueryRedoStatusFn               s_on_redo_status_        = nullptr;
    static inline TriggerTempLoopFn               s_on_temp_loop_toggle_   = nullptr;
    static inline QueryTempLoopStFn               s_on_temp_loop_status_   = nullptr;
    static inline OpenCmdBarMenuFn                s_on_cmdbar_open_menu_      = nullptr;
    static inline QueryCmdBarStatusFn             s_on_cmdbar_status_         = nullptr;
    static inline TriggerTempLoopFn               s_on_brush_lock_toggle_     = nullptr;
    static inline TriggerTempLoopFn               s_on_brush_lock_unlock_all_ = nullptr;
    static inline QueryTempLoopStFn               s_on_brush_lock_status_     = nullptr;
    static inline TriggerTempLoopFn               s_on_refresh_canvas_     = nullptr;
    static inline TriggerTempLoopFn               s_on_exp_actions_studio_  = nullptr;
    static inline TriggerTempLoopFn               s_on_exp_actions_my_list_ = nullptr;
    static inline TriggerTempLoopFn               s_on_exp_actions_record_  = nullptr;
    static inline TriggerTempLoopFn               s_on_exp_actions_run_     = nullptr;
    static inline QueryTempLoopStFn               s_on_exp_actions_status_  = nullptr;
    static inline std::atomic<bool>               s_pending_resize_paint_{ false };
    static inline std::atomic<int>                s_hotkey_capture_target_{0};
    static inline std::atomic<TurboFeaturesPanel*> s_hotkey_capture_panel_{nullptr};
    static inline WidgetId                        s_last_closed_popup_target_ = kWNone;
    static inline uint64_t                        s_last_closed_popup_ms_     = 0;
    static inline int                             s_sub_tab_[3]               = { 0, 0, 0 };
    static inline CspThemePalette                 s_theme_{};
    static inline uint32_t                        s_theme_sig_                = 0;
    static inline uint32_t                        s_more_open_mask_           = 0u;
    static inline int                             s_scroll_top_y_             = 58;
    static inline int                             s_last_layout_w_            = -1;
    static inline wchar_t                         s_last_redo_status_[160]{};
    // v1.0.3 Bug Reports & Logs (static: 0 bytes added to sizeof(TurboFeaturesPanel))
    static inline TriggerBugLogSaveFn             s_on_bug_log_save_          = nullptr;
    static inline TriggerTempLoopFn               s_on_bug_log_open_dir_      = nullptr;
    static inline QueryTempLoopStFn               s_on_bug_log_status_        = nullptr;
    static inline QueryBugLogButtonFn             s_on_bug_log_button_        = nullptr;
    static inline int                             s_bug_log_window_           = 1;      // Last 5 minutes
    static inline wchar_t                         s_last_bug_status_[200]{};
    static inline wchar_t                         s_last_bug_button_[40]{};

    static void dispatch_bug_log_button(WidgetId id) {
        if (id == kWBtnSaveBugLog) {
            if (s_on_bug_log_save_) s_on_bug_log_save_(std::clamp(s_bug_log_window_, 0, 4));
        } else if (id == kWBtnOpenBugLogDir) {
            if (s_on_bug_log_open_dir_) s_on_bug_log_open_dir_();
        }
    }
};

static_assert(TurboFeaturesPanel::test_bug_log_section_bit() == (1u << 20u), "Bug Reports & Logs uses section bit 20");
static_assert(TurboFeaturesPanel::test_section_bits_unchanged(),
              "existing section bits must not move; bug report widget ids must be appended at the end");

// Gen-0 ABI lock (values read from the unmodified v1.0.4-dev layout). Hold Space to Scroll keeps all of its
// state in panel_space_pan.hpp's side table: nothing may add, remove or move a member of this class.
static_assert(sizeof(TurboFeaturesPanel) == 1856u, "Gen-0 ABI: TurboFeaturesPanel size changed");
static_assert(TurboFeaturesPanel::abi_off_panel_hwnd()   == 640u,  "Gen-0 ABI: TurboFeaturesPanel::panel_hwnd_ moved");
static_assert(TurboFeaturesPanel::abi_off_cfg()          == 840u,  "Gen-0 ABI: TurboFeaturesPanel::cfg_ moved");
static_assert(TurboFeaturesPanel::abi_off_content_h()    == 1752u, "Gen-0 ABI: TurboFeaturesPanel::content_h_ moved");
static_assert(TurboFeaturesPanel::abi_off_scroll_y()     == 1756u, "Gen-0 ABI: TurboFeaturesPanel::scroll_y_ moved");
static_assert(TurboFeaturesPanel::abi_off_sb_drag()      == 1772u, "Gen-0 ABI: TurboFeaturesPanel::sb_drag_ moved");
static_assert(TurboFeaturesPanel::abi_off_popup_scroll() == 1848u, "Gen-0 ABI: TurboFeaturesPanel::popup_scroll_ moved");

} // namespace csp_turbo
