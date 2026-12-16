#pragma once

#include "auto_tool_switch.hpp"
#include "config_and_stats.hpp"
#include "panel_space_pan.hpp"
#include "running_file_history.hpp"
#include "ui_turbo_engines.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 1 (v3.2.1): Native CSP-Matched "Turbo" Section in File -> Preferences
//
// Custom double-buffered dark UI matching CSP's exact visual language:
//   - Canvas BG #383838, Group Boxes (1px #626262 border + #BEBEBE title),
//     15x15 dark checkboxes (#4A4A4A + #747474 border + crisp white checkmark),
//     dark dropdowns (#4A4A4A + chevron + dark scrollable popup menu),
//     dark buttons (#4D4D4D / #667BA2 blue accent matching CSP's OK button),
//     dark rules list (#2D2D2D + #5A6F94 selection), slim dark pill scrollbar!
//   - Zero white Win32 chrome, zero black-on-dark labels, zero mojibake!
// ============================================================================

using PrefDoModalFn       = int32_t(__fastcall*)(BoostSharedPtr* pItemsVecByVal, int32_t* pSelectedCatId);
using PrefLayoutAndInitFn = void(__fastcall*)(void* self, BoostSharedPtr* pDlgByVal, int32_t initCatId);
using PrefUpdatePageFn    = void(__fastcall*)(void* self);

class TurboPreferencesUI {
public:
    static constexpr int32_t kTurboCategoryId = 0x100;

    using CommitCallbackFn       = void(*)(const TurboConfig& new_cfg, const std::vector<ToolAssignmentRule>& new_rules, bool rules_dirty);
    using OpenFeaturesPanelFn    = void(*)();

    void init(uint8_t* exe_base, AutoToolSwitcher* tool_switcher, RunningFileHistoryEngine* history_engine, CommitCallbackFn on_commit, OpenFeaturesPanelFn on_open_features = nullptr) noexcept {
        fn_csp_new_            = reinterpret_cast<CspNewFn>(exe_base + 0x39D3DB8ULL);
        fn_pwstr_ctor_ascii_   = reinterpret_cast<PWStrCtorAsciiFn>(exe_base + 0x20EADA0ULL);
        fn_make_pwstr_counted_ = reinterpret_cast<MakeCountedFn>(exe_base + 0x1C7A60ULL);
        fn_push_category_      = reinterpret_cast<PushCategoryFn>(exe_base + 0xDF4140ULL);
        fn_get_selected_idx_   = reinterpret_cast<GetSelIdxFn>(exe_base + 0xDC7970ULL);
        fn_find_ctrl_by_id_    = reinterpret_cast<FindCtrlByIdFn>(exe_base + 0x19C9AC0ULL);
        fn_sp_dtor_            = reinterpret_cast<SpDtorFn>(exe_base + 0x183290ULL);
        tool_switcher_         = tool_switcher;
        history_engine_        = history_engine;
        on_commit_             = on_commit;
        on_open_features_      = on_open_features;
    }

    int32_t on_do_modal(
        PrefDoModalFn      orig,
        BoostSharedPtr*    pItemsVecByVal,
        int32_t*           pSelectedCatId,
        const TurboConfig& current_cfg,
        TurboStats&        stats,
        bool               track,
        bool               feature_enabled
    ) {
        if (!feature_enabled || !pItemsVecByVal || !pItemsVecByVal->ptr ||
            !fn_csp_new_ || !fn_pwstr_ctor_ascii_ || !fn_make_pwstr_counted_ || !fn_push_category_) {
            return orig(pItemsVecByVal, pSelectedCatId);
        }

        staged_cfg_   = current_cfg;
        staged_rules_ = tool_switcher_ ? tool_switcher_->get_rules() : std::vector<ToolAssignmentRule>{};
        rules_dirty_  = false;
        dlg_hwnd_     = nullptr;
        turbo_hwnd_   = nullptr;
        popup_hwnd_   = nullptr;
        pref_dlg_     = nullptr;
        turbo_index_  = -1;
        scroll_y_     = 0;
        rule_scroll_  = 0;
        rule_sel_     = -1;
        hover_id_     = kWNone;
        avail_tools_.clear();

        if (append_turbo_category_seh(pItemsVecByVal->ptr)) {
            if (track) stats.turbo_prefs_opens.fetch_add(1, std::memory_order_relaxed);
        }

        const int32_t res = orig(pItemsVecByVal, pSelectedCatId);

        close_dropdown_popup();
        remove_dlg_subclass();
        destroy_backbuffer();
        dlg_hwnd_    = nullptr;
        turbo_hwnd_  = nullptr;
        pref_dlg_    = nullptr;
        turbo_index_ = -1;
        avail_tools_.clear();

        if (res == 1 && on_commit_) {
            on_commit_(staged_cfg_, staged_rules_, rules_dirty_);
        }
        return res;
    }

    void on_layout_and_init(
        PrefLayoutAndInitFn orig,
        void*               self,
        BoostSharedPtr*     pDlgByVal,
        int32_t             initCatId
    ) {
        if (turbo_index_ >= 0) {
            pref_dlg_ = self;
            if (pDlgByVal && pDlgByVal->ptr) {
                capture_dlg_hwnd_seh(self, pDlgByVal->ptr);
            }
        }

        orig(self, pDlgByVal, initCatId);

        if (turbo_index_ >= 0) {
            if (!dlg_hwnd_ || !IsWindow(dlg_hwnd_)) {
                dlg_hwnd_ = find_live_prefs_hwnd();
            }
            if (dlg_hwnd_ && IsWindow(dlg_hwnd_)) {
                apply_clip_children(dlg_hwnd_);
                install_dlg_subclass(dlg_hwnd_);
                // Fix: if Preferences opened with Turbo already selected, CSP does NOT call
                // UpdateActivePage until the user clicks again — show the Turbo page immediately!
                const bool want_turbo = (initCatId == kTurboCategoryId) ||
                                        (fn_get_selected_idx_ && self && fn_get_selected_idx_(self) == turbo_index_);
                if (want_turbo) {
                    sync_turbo_panel(self, true);
                    PostMessageW(dlg_hwnd_, kMsgSyncTurboInit, 0, 0);
                }
            }
        }
    }

    void on_update_active_page(PrefUpdatePageFn orig, void* self) {
        orig(self);

        if (!self || turbo_index_ < 0 || !fn_get_selected_idx_) return;
        if (pref_dlg_ && self != pref_dlg_) return;
        pref_dlg_ = self;

        if (!dlg_hwnd_ || !IsWindow(dlg_hwnd_)) {
            dlg_hwnd_ = find_live_prefs_hwnd();
        }
        if (!dlg_hwnd_ || !IsWindow(dlg_hwnd_)) return;

        apply_clip_children(dlg_hwnd_);
        install_dlg_subclass(dlg_hwnd_);
        sync_turbo_panel(self, false);
    }

    void shutdown() noexcept {
        close_dropdown_popup();
        remove_dlg_subclass();
        destroy_backbuffer();
        if (edit_brush_) { DeleteObject(edit_brush_); edit_brush_ = nullptr; }
        if (ui_font_)    { DeleteObject(ui_font_);    ui_font_    = nullptr; }
        if (sub_font_)   { DeleteObject(sub_font_);   sub_font_   = nullptr; }
    }

private:
    struct MsvcVec {
        uint8_t* begin;
        uint8_t* end;
        uint8_t* cap;
    };

    // Exact CSP Dark Theme Palette (sampled from CSP's Tools / Performance / Animation pages)
    static constexpr COLORREF kColBg          = RGB(0x38, 0x38, 0x38);
    static constexpr COLORREF kColGroupBorder = RGB(0x62, 0x62, 0x62);
    static constexpr COLORREF kColGroupTitle  = RGB(0xBE, 0xBE, 0xBE);
    static constexpr COLORREF kColText        = RGB(0xD6, 0xD6, 0xD6);
    static constexpr COLORREF kColMuted       = RGB(0x9A, 0x9A, 0x9A);
    static constexpr COLORREF kColCtrlFill    = RGB(0x4A, 0x4A, 0x4A);
    static constexpr COLORREF kColCtrlHover   = RGB(0x57, 0x57, 0x57);
    static constexpr COLORREF kColCtrlBorder  = RGB(0x6E, 0x6E, 0x6E);
    static constexpr COLORREF kColAccent      = RGB(0x66, 0x7B, 0xA2);
    static constexpr COLORREF kColAccentHover = RGB(0x75, 0x8B, 0xB4);
    static constexpr COLORREF kColAccentBdr   = RGB(0x82, 0x97, 0xBF);
    static constexpr COLORREF kColListBg      = RGB(0x2D, 0x2D, 0x2D);
    static constexpr COLORREF kColListAlt     = RGB(0x32, 0x32, 0x32);
    static constexpr COLORREF kColListSel     = RGB(0x5A, 0x6F, 0x94);
    static constexpr COLORREF kColScrollTrack = RGB(0x2D, 0x2D, 0x2D);
    static constexpr COLORREF kColScrollThumb = RGB(0x5B, 0x5B, 0x5B);
    static constexpr COLORREF kColScrollHover = RGB(0x70, 0x70, 0x70);
    static constexpr COLORREF kColCheckMark   = RGB(0xEC, 0xEC, 0xEC);

    enum WidgetId : int {
        kWNone = 0,
        // Group 1: Auto-Switch Tool
        kWChkAutoTool,
        kWDdAutoMode,
        // Group 2: Rules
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
        // Group 3: Smart Fill
        kWChkSmartFill,
        kWDdSmartMode,
        kWChkSmartCspSliders,
        // Group 3b: Running File History (Crash Protection)
        kWChkFileHistory,
        kWChkHistAtomicSave,
        kWChkHistCrashPrompt,
        kWChkHistReplaceAR,
        kWBtnOpenHistory,
        // Group 4: Startup & File Loading
        kWChkFastInflate,
        kWChkAvx2Adler,
        kWChkFastClipDb,
        kWChkSeqFileIo,
        kWChkStartupFontSkip,
        kWChkStartupPrefetch,
        // Live Features Panel launcher
        kWBtnOpenFeaturesPanel,
        kWChkFeaturesOpenOnStart,
        // Group 5: Renderer & Performance
        kWChkMasterEnable,
        kWChkSmoothViewport,
        kWChkRotDragPivot,
        kWChkCompCache,
        kWChkDirectRen,
        kWChkSpinlock,
        kWChkNearestAvx2,
        kWChkSlabPool,
        kWChkPlayTimer,
        kWChkPlayVsync,
        kWChkFreezeKill,
        kWChkTitleTag,
        kWChkHotkeyBeep,
        kWChkAutoHotReload,
        // Scrollbar
        kWScrollBar,
    };

    enum EditId : int {
        kEdtRuleNamePat   = 9301,
        kEdtSmartGap      = 9302,
        kEdtCompCacheMb   = 9303,
        kEdtSlabPoolMb    = 9304,
        kEdtPlayTimerMs   = 9305,
        kEdtHistDebounce  = 9306,
        kEdtHistIdleSec   = 9307,
        kEdtHistBudgetMb  = 9308,
        kEdtHistRetDays   = 9309,
        kEdtSmoothSpeed   = 9310,
    };

    enum class WKind : uint8_t { GroupBox, CheckBox, DropDown, Button, Label, SubLabel, EditFrame, RuleList };

    struct Widget {
        WidgetId     id    = kWNone;
        WKind        kind  = WKind::Label;
        RECT         rc{};               // in virtual content coords (before scroll_y_)
        std::wstring text;
        bool         accent     = false;
        bool         right_align = false;
        bool         muted      = false;
        int          edit_id    = 0;
    };

    static constexpr UINT kMsgSyncTurboInit = WM_APP + 0x371u;

    static void apply_clip_children(HWND h) noexcept {
        if (!h || !IsWindow(h)) return;
        const LONG_PTR st = GetWindowLongPtrW(h, GWL_STYLE);
        const LONG_PTR want = WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
        if ((st & want) != want) {
            SetWindowLongPtrW(h, GWL_STYLE, st | want);
            SetWindowPos(h, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }

    static RECT compute_turbo_pane_rect(HWND dlg) noexcept {
        RECT cr{};
        GetClientRect(dlg, &cr);
        const int cw = cr.right - cr.left;
        const int ch = cr.bottom - cr.top;
        // Pixel-exact interior of CSP's dark right content frame (never overlaps title bar / sidebar / OK-Cancel!)
        RECT r{};
        r.left   = std::max(146, (cw * 195) / 1000);
        r.top    = std::max(34,  (ch * 51)  / 1000);
        r.right  = cw - std::max(107, (cw * 142) / 1000);
        r.bottom = ch - std::max(14,  (ch * 21)  / 1000);
        if (r.right - r.left < 240) r.right = r.left + 240;
        if (r.bottom - r.top < 180) r.bottom = r.top + 180;
        return r;
    }

    void sync_turbo_panel(void* self, bool force_show) {
        if (!dlg_hwnd_ || !IsWindow(dlg_hwnd_)) return;
        const bool is_turbo = force_show ||
                              (self && fn_get_selected_idx_ && turbo_index_ >= 0 &&
                               fn_get_selected_idx_(self) == turbo_index_);
        if (is_turbo) {
            const RECT r = compute_turbo_pane_rect(dlg_hwnd_);
            const int w = static_cast<int>(r.right - r.left);
            const int h = static_cast<int>(r.bottom - r.top);
            ensure_panel_created(w, h);
            if (turbo_hwnd_ && IsWindow(turbo_hwnd_)) {
                SetWindowPos(turbo_hwnd_, HWND_TOP, r.left, r.top, w, h,
                             SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW);
                layout_controls(w);
                const int max_y = std::max(0, content_h_ - h);
                if (scroll_y_ > max_y) scroll_y_ = max_y;
                reposition_edits();
                RedrawWindow(turbo_hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            }
        } else {
            close_dropdown_popup();
            if (turbo_hwnd_ && IsWindow(turbo_hwnd_)) {
                sync_edits_to_staged();
                ShowWindow(turbo_hwnd_, SW_HIDE);
            }
        }
    }

    void resize_turbo_panel_for_dlg() {
        if (!dlg_hwnd_ || !IsWindow(dlg_hwnd_) || !turbo_hwnd_ || !IsWindow(turbo_hwnd_)) return;
        if (!IsWindowVisible(turbo_hwnd_)) return;
        close_dropdown_popup();
        const RECT r = compute_turbo_pane_rect(dlg_hwnd_);
        const int w = static_cast<int>(r.right - r.left);
        const int h = static_cast<int>(r.bottom - r.top);
        SetWindowPos(turbo_hwnd_, HWND_TOP, r.left, r.top, w, h,
                     SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOCOPYBITS | SWP_NOREDRAW);
        layout_controls(w);
        const int max_y = std::max(0, content_h_ - h);
        if (scroll_y_ > max_y) scroll_y_ = max_y;
        reposition_edits();
        RedrawWindow(turbo_hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    }

    template <typename Fn>
    static int32_t call_int_fn_pod_seh(Fn fn, void* dlg, int32_t fallback) noexcept {
        if (!fn || !dlg) return fallback;
        __try {
            return fn(dlg);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return fallback;
        }
    }

    static LRESULT CALLBACK dlg_subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return dlg_subclass_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT dlg_subclass_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = s_active_dlg_ui_;
        WNDPROC orig = self ? self->orig_dlg_wndproc_ : nullptr;
        if (!self || !orig || hwnd != self->subclassed_dlg_hwnd_) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        if (msg == WM_ERASEBKGND) {
            // CSP custom-paints the entire Preferences dialog dark surface in WM_PAINT,
            // and our Turbo panel double-buffers its own surface: suppressing default
            // background erase prevents white/gray flashes during window resize!
            return 1;
        }
        if (msg == kMsgSyncTurboInit) {
            if (self->pref_dlg_ && self->turbo_index_ >= 0) {
                self->sync_turbo_panel(self->pref_dlg_, false);
            }
            return 0;
        }
        if (msg == WM_NCDESTROY) {
            self->remove_dlg_subclass();
            return CallWindowProcW(orig, hwnd, msg, wp, lp);
        }
        const LRESULT res = CallWindowProcW(orig, hwnd, msg, wp, lp);
        if (msg == WM_SIZE && wp != SIZE_MINIMIZED) {
            self->resize_turbo_panel_for_dlg();
        } else if (msg == WM_SHOWWINDOW && wp == TRUE) {
            if (self->pref_dlg_ && self->turbo_index_ >= 0 &&
                self->fn_get_selected_idx_ &&
                call_int_fn_pod_seh(self->fn_get_selected_idx_, self->pref_dlg_, -1) == self->turbo_index_) {
                self->sync_turbo_panel(self->pref_dlg_, true);
            }
        }
        return res;
    }

    void install_dlg_subclass(HWND h) noexcept {
        if (!h || !IsWindow(h)) return;
        if (subclassed_dlg_hwnd_ == h && orig_dlg_wndproc_ != nullptr) return;
        remove_dlg_subclass();
        s_active_dlg_ui_ = this;
        WNDPROC prev = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TurboPreferencesUI::dlg_subclass_proc))
        );
        if (prev && prev != &TurboPreferencesUI::dlg_subclass_proc) {
            subclassed_dlg_hwnd_ = h;
            orig_dlg_wndproc_    = prev;
        } else {
            s_active_dlg_ui_ = nullptr;
        }
    }

    void remove_dlg_subclass() noexcept {
        if (subclassed_dlg_hwnd_ && orig_dlg_wndproc_) {
            if (IsWindow(subclassed_dlg_hwnd_)) {
                const LONG_PTR cur = GetWindowLongPtrW(subclassed_dlg_hwnd_, GWLP_WNDPROC);
                if (cur == reinterpret_cast<LONG_PTR>(&TurboPreferencesUI::dlg_subclass_proc)) {
                    SetWindowLongPtrW(subclassed_dlg_hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig_dlg_wndproc_));
                }
            }
        }
        subclassed_dlg_hwnd_ = nullptr;
        orig_dlg_wndproc_    = nullptr;
        if (s_active_dlg_ui_ == this) s_active_dlg_ui_ = nullptr;
    }

    void destroy_backbuffer() noexcept {
        if (bb_dc_) {
            if (bb_old_bmp_) { SelectObject(bb_dc_, bb_old_bmp_); bb_old_bmp_ = nullptr; }
            DeleteDC(bb_dc_);
            bb_dc_ = nullptr;
        }
        if (bb_bmp_) {
            DeleteObject(bb_bmp_);
            bb_bmp_ = nullptr;
        }
        bb_w_ = 0;
        bb_h_ = 0;
    }

    bool ensure_backbuffer(HDC ref_hdc, int w, int h) noexcept {
        if (w <= 0 || h <= 0) return false;
        if (bb_dc_ && bb_bmp_ && bb_w_ == w && bb_h_ == h) return true;
        destroy_backbuffer();
        bb_dc_ = CreateCompatibleDC(ref_hdc);
        if (!bb_dc_) return false;
        bb_bmp_ = CreateCompatibleBitmap(ref_hdc, w, h);
        if (!bb_bmp_) {
            DeleteDC(bb_dc_);
            bb_dc_ = nullptr;
            return false;
        }
        bb_old_bmp_ = SelectObject(bb_dc_, bb_bmp_);
        bb_w_ = w;
        bb_h_ = h;
        return true;
    }

    static bool is_prefs_candidate(HWND h) noexcept {
        if (!h || !IsWindow(h) || !IsWindowVisible(h)) return false;
        if ((GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) != 0) return false;
        RECT r{};
        if (!GetClientRect(h, &r)) return false;
        const int w = r.right - r.left;
        const int hr = r.bottom - r.top;
        if (w < 400 || hr < 300 || w > 1800 || hr > 1400) return false;
        wchar_t title[128]{};
        GetWindowTextW(h, title, 128);
        return (std::wcsstr(title, L"Preferences") != nullptr ||
                std::wcsstr(title, L"\u74B0\u5883\u8A2D\u5B9A") != nullptr);
    }

    HWND find_live_prefs_hwnd() noexcept {
        HWND act = GetActiveWindow();
        if (is_prefs_candidate(act)) return act;
        HWND fg = GetForegroundWindow();
        if (fg && GetWindowThreadProcessId(fg, nullptr) == GetCurrentThreadId() && is_prefs_candidate(fg)) {
            return fg;
        }
        struct SearchCtx { HWND matched_title = nullptr; HWND matched_modal = nullptr; HWND skip = nullptr; } ctx{ nullptr, nullptr, turbo_hwnd_ };
        EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<SearchCtx*>(lp);
            if (h == c->skip || !IsWindowVisible(h)) return TRUE;
            if ((GetWindowLongPtrW(h, GWL_STYLE) & WS_CHILD) != 0) return TRUE;
            if (is_prefs_candidate(h)) { c->matched_title = h; return FALSE; }
            if (GetWindow(h, GW_OWNER) != nullptr) {
                RECT r{};
                if (GetClientRect(h, &r) && (r.right - r.left) >= 450 && (r.bottom - r.top) >= 350) {
                    if (!c->matched_modal) c->matched_modal = h;
                }
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&ctx));
        return ctx.matched_title ? ctx.matched_title : ctx.matched_modal;
    }

    bool append_turbo_category_seh(void* items_vec) noexcept {
        __try {
            void* pStr = fn_csp_new_(0x30);
            if (!pStr) return false;
            fn_pwstr_ctor_ascii_(pStr, "Turbo");
            void* pn = nullptr;
            fn_make_pwstr_counted_(&pn, pStr);
            BoostSharedPtr labelSp{ pStr, reinterpret_cast<uint8_t*>(pn) };
            BoostSharedPtr emptyCtrl{ nullptr, nullptr };
            fn_push_category_(items_vec, &labelSp, &emptyCtrl, kTurboCategoryId);
            const auto* vec = reinterpret_cast<const MsvcVec*>(items_vec);
            if (vec && vec->begin && vec->end > vec->begin) {
                const ptrdiff_t count = (vec->end - vec->begin) / 0x40;
                turbo_index_ = static_cast<int32_t>(count - 1);
                return turbo_index_ >= 0;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            turbo_index_ = -1;
            return false;
        }
    }

    void capture_dlg_hwnd_seh(void* self, void* dlg) noexcept {
        __try {
            void* pwWin = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(dlg) + 0x20);
            if (!pwWin) return;
            HWND h = *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(pwWin) + 0xD0);
            if (h && IsWindow(h)) {
                dlg_hwnd_ = h;
                pref_dlg_ = self;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void ensure_gdi_resources() {
        if (!edit_brush_) edit_brush_ = CreateSolidBrush(kColCtrlFill);
        if (!ui_font_) {
            ui_font_ = CreateFontW(
                -12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
            );
        }
    }

    HWND make_edit(int id, const wchar_t* text, bool numeric) {
        DWORD st = WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | (numeric ? ES_NUMBER : 0);
        HWND c = CreateWindowExW(
            0, L"EDIT", text, st, 0, 0, 60, 18, turbo_hwnd_,
            reinterpret_cast<HMENU>(static_cast<intptr_t>(id)),
            GetModuleHandleW(nullptr), nullptr
        );
        if (c) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(ui_font_), FALSE);
        return c;
    }

    void ensure_panel_created(int w, int h) {
        if (turbo_hwnd_ && IsWindow(turbo_hwnd_)) return;
        ensure_gdi_resources();

        static bool cls_reg = false;
        static wchar_t kCls[64]{};
        if (!cls_reg) {
            std::swprintf(kCls, 64, L"CSPTurboPreferencesPage_%p",
                          reinterpret_cast<const void*>(&TurboPreferencesUI::panel_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &TurboPreferencesUI::panel_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.hbrBackground = nullptr; // double-buffered custom paint!
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            cls_reg = true;
        }

        turbo_hwnd_ = CreateWindowExW(
            0, kCls, L"",
            WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
            0, 0, w, h,
            dlg_hwnd_, nullptr, GetModuleHandleW(nullptr), this
        );
        if (!turbo_hwnd_) return;

        avail_tools_ = tool_switcher_ ? tool_switcher_->enumerate_subtools() : std::vector<SubToolEntry>{};
        std::sort(avail_tools_.begin(), avail_tools_.end(), [](const SubToolEntry& a, const SubToolEntry& b) {
            return a.display_label < b.display_label;
        });

        // Default rule builder selections
        dd_rule_name_mode_ = 1; // Contains
        dd_rule_kind_      = 0;
        dd_rule_color_     = 0;
        dd_rule_blend_     = 0;
        dd_rule_toggle_    = 0;
        dd_rule_tool_      = 0;
        select_active_tool_index();

        // Create the tiny dark-styled numeric EDIT inputs needed for Performance settings!
        // (Feature options now live in their own live dockable Turbo Features Panel!)
        wchar_t b[32]{};
        std::swprintf(b, 32, L"%u", staged_cfg_.smooth_zoom_speed);
        make_edit(kEdtSmoothSpeed, b, true);
        std::swprintf(b, 32, L"%u", staged_cfg_.composite_cache_mb);
        make_edit(kEdtCompCacheMb, b, true);
        std::swprintf(b, 32, L"%u", staged_cfg_.tile_slab_pool_mb);
        make_edit(kEdtSlabPoolMb, b, true);
        std::swprintf(b, 32, L"%u", staged_cfg_.playback_timer_ms);
        make_edit(kEdtPlayTimerMs, b, true);

        if (!sub_font_) {
            sub_font_ = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                    DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                    CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        }

        layout_controls(w);
        reposition_edits();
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

    // Build CSP-authentic group-box layout
    void layout_controls(int panel_w) {
        widgets_.clear();
        const int sb_w = 14;
        const int gx   = 10;
        const int gw   = std::max(300, panel_w - sb_w - gx * 2);
        const int ix   = gx + 14;
        const int iw   = gw - 28;
        int y = 12;

        auto add_group = [&](const wchar_t* title, int y0, int y1) {
            widgets_.push_back({ kWNone, WKind::GroupBox, { gx, y0, gx + gw, y1 }, title });
        };
        auto add_chk = [&](WidgetId id, const wchar_t* label, int x, int yy, int w) {
            widgets_.push_back({ id, WKind::CheckBox, { x, yy, x + w, yy + 20 }, label });
        };
        auto add_sub = [&](const wchar_t* desc, int x, int yy, int w) {
            Widget wg{ kWNone, WKind::SubLabel, { x + 22, yy, x + w, yy + 16 }, desc };
            wg.muted = true;
            widgets_.push_back(std::move(wg));
        };
        auto add_lbl = [&](const wchar_t* label, int x, int yy, int w, bool ralign = false, bool muted = false) {
            Widget wg{ kWNone, WKind::Label, { x, yy, x + w, yy + 20 }, label };
            wg.right_align = ralign;
            wg.muted       = muted;
            widgets_.push_back(std::move(wg));
        };
        auto add_btn = [&](WidgetId id, const wchar_t* label, int x, int yy, int w, bool accent = false) {
            Widget wg{ id, WKind::Button, { x, yy, x + w, yy + 23 }, label };
            wg.accent = accent;
            widgets_.push_back(std::move(wg));
        };
        auto add_edt = [&](int edit_id, int x, int yy, int w) {
            Widget wg{ kWNone, WKind::EditFrame, { x, yy, x + w, yy + 22 }, L"" };
            wg.edit_id = edit_id;
            widgets_.push_back(std::move(wg));
        };

        // --------------------------------------------------------------------
        // Group 1: Live Dockable Turbo Features Panel
        // --------------------------------------------------------------------
        {
            const int g0 = y;
            y += 20;
            add_lbl(L"Time-Travel Backup, Actions+, and all Turbo controls now live in their own", ix, y, iw, false, false); y += 18;
            add_lbl(L"native dockable CSP panel (Window -> CSP Turbo) with instant live controls.", ix, y, iw, false, true); y += 24;
            add_btn(kWBtnOpenFeaturesPanel, L"Open Native CSP Turbo Panel (Ctrl+Alt+T)", ix, y, 290, true); y += 30;
            add_chk(kWChkFeaturesOpenOnStart, L"Open CSP Turbo Panel automatically when CSP starts", ix, y, iw); y += 26;
            add_group(L"Turbo Workflow Features (Native CSP Dockable Panel)", g0, y);
            y += 14;
        }

        // --------------------------------------------------------------------
        // Group 2: Canvas, Animation & UI Performance
        // --------------------------------------------------------------------
        {
            const int g0 = y;
            y += 20;
            add_chk(kWChkMasterEnable, L"Enable CSP-Turbo Performance Engine  (Live toggle: Ctrl+Alt+Home)", ix, y, iw); y += 19;
            add_sub(L"Master switch to turn all speedups on or off instantly without restarting CSP.", ix, y, iw); y += 23;

            add_chk(kWChkSmoothViewport, L"Smooth Zoom & Rotate (Monitor-Matched)  (Speed:", ix, y, iw - 148);
            add_edt(kEdtSmoothSpeed, ix + iw - 96, y - 1, 58);
            add_lbl(L"4-45)", ix + iw - 34, y, 34, false, true);
            y += 19;
            add_sub(L"High-FPS silky zoom & canvas rotation (4=dreamy, 11=silky, 45=instant).", ix, y, iw); y += 23;

            add_chk(kWChkRotDragPivot, L"Rotate Canvas From Mouse Drag Start (Orbital Pivot)", ix, y, iw); y += 19;
            add_sub(L"Orbits canvas around your R+Drag start point as cursor circles it (Shift snaps).", ix, y, iw); y += 23;

            add_chk(kWChkCompCache, L"Frame & Canvas Tile Cache  (RAM limit:", ix, y, iw - 148);
            add_edt(kEdtCompCacheMb, ix + iw - 96, y - 1, 58);
            add_lbl(L"MB)", ix + iw - 34, y, 30, false, true);
            y += 19;
            add_sub(L"Remembers finished canvas tiles so animation playback & scrubbing skip redrawing.", ix, y, iw); y += 23;

            add_chk(kWChkDirectRen, L"Multi-Core Lock-Free Layer Compositing", ix, y, iw); y += 19;
            add_sub(L"Blends normal layers across all CPU cores without waiting on CSP's folder lock.", ix, y, iw); y += 23;

            add_chk(kWChkSpinlock, L"Fast CPU Thread Synchronization", ix, y, iw); y += 19;
            add_sub(L"Reduces pause time between worker threads during painting and timeline playback.", ix, y, iw); y += 23;

            add_chk(kWChkNearestAvx2, L"Fast Pixelated Zoom Display (Nearest-Neighbor)", ix, y, iw); y += 19;
            add_sub(L"Accelerates zoomed-in pixel-art / crisp nearest-neighbor canvas viewport redraws.", ix, y, iw); y += 23;

            add_chk(kWChkSlabPool, L"Instant Tile Memory Reuse  (Pool limit:", ix, y, iw - 148);
            add_edt(kEdtSlabPoolMb, ix + iw - 96, y - 1, 58);
            add_lbl(L"MB)", ix + iw - 34, y, 30, false, true);
            y += 19;
            add_sub(L"Recycles canvas tile memory immediately instead of repeatedly asking Windows.", ix, y, iw); y += 23;

            add_chk(kWChkPlayTimer, L"High-Precision Animation Playback Timer  (Interval:", ix, y, iw - 148);
            add_edt(kEdtPlayTimerMs, ix + iw - 96, y - 1, 58);
            add_lbl(L"ms)", ix + iw - 34, y, 30, false, true);
            y += 19;
            add_sub(L"Uses a finer Windows timer during playback for steadier frame pacing (1 ms best).", ix, y, iw); y += 23;

            add_chk(kWChkPlayVsync, L"Tear-Free VSync Playback", ix, y, iw); y += 19;
            add_sub(L"Syncs animation frames to your monitor refresh. Turn off for uncapped speed.", ix, y, iw); y += 23;

            add_chk(kWChkFreezeKill, L"Copy/Paste, Undo & UI Lag Reduction", ix, y, iw); y += 19;
            add_sub(L"Accelerates layer lookups & bounds scans and stops tooltip/UI storms during edits.", ix, y, iw); y += 25;

            add_group(L"Canvas, Animation & UI Performance", g0, y);
            y += 14;
        }

        // --------------------------------------------------------------------
        // Group 3: Startup & .clip File Loading
        // --------------------------------------------------------------------
        {
            const int g0 = y;
            y += 20;
            add_chk(kWChkFastClipDb, L"Fast .clip Chunk Index & Database Loading", ix, y, iw); y += 19;
            add_sub(L"Caches .clip chunk offsets in RAM and removes per-tile file-lock overhead.", ix, y, iw); y += 23;

            add_chk(kWChkFastInflate, L"Fast Layer Decompression", ix, y, iw); y += 19;
            add_sub(L"Uses an optimized decompressor to accelerate unpacking .clip layer pixel data.", ix, y, iw); y += 23;

            add_chk(kWChkAvx2Adler, L"Fast File Integrity Checksums", ix, y, iw); y += 19;
            add_sub(L"Uses CPU vector instructions to verify .clip data faster when opening and saving.", ix, y, iw); y += 23;

            add_chk(kWChkSeqFileIo, L"Read-Ahead Sequential Disk Loading", ix, y, iw); y += 19;
            add_sub(L"Hints to Windows to pre-read .clip and startup files ahead of time from disk.", ix, y, iw); y += 23;

            add_chk(kWChkStartupFontSkip, L"Skip Empty Startup Font Scans", ix, y, iw); y += 19;
            add_sub(L"Prevents CSP from stalling at launch while checking empty font directories.", ix, y, iw); y += 23;

            add_chk(kWChkStartupPrefetch, L"Background Startup Preload", ix, y, iw); y += 19;
            add_sub(L"Warms plugins and brush databases in parallel while CSP finishes launching.", ix, y, iw); y += 25;

            add_group(L"Startup & .clip File Loading", g0, y);
            y += 14;
        }

        // --------------------------------------------------------------------
        // Group 4: Indicators & Hotkeys
        // --------------------------------------------------------------------
        {
            const int g0 = y;
            y += 20;
            add_chk(kWChkTitleTag, L"Show [Turbo] Status Badge in Window Title Bar", ix, y, iw); y += 19;
            add_sub(L"Displays whether CSP-Turbo is currently ON or OFF in the title bar.", ix, y, iw); y += 23;

            add_chk(kWChkHotkeyBeep, L"Play Confirmation Beep on Hotkey Toggle & Profile Capture", ix, y, iw); y += 19;
            add_sub(L"Plays a brief tone for Ctrl+Alt+Home (toggle) and Ctrl+Alt+End (save 30s profile).", ix, y, iw); y += 23;

            add_chk(kWChkAutoHotReload, L"Auto Hot-Reload New Turbo Builds  (Manual: Ctrl+Alt+R)", ix, y, iw); y += 19;
            add_sub(L"Applies newly compiled CSP-Turbo-Core.dll builds live without closing CSP.", ix, y, iw); y += 25;

            add_group(L"Indicators, Hot-Reload & Hotkeys", g0, y);
            y += 14;
        }

        add_lbl(L"Click OK to apply immediately and save to csp_turbo.ini.", ix, y, iw, false, true);
        y += 26;
        content_h_ = y;
    }

    void reposition_edits() {
        if (!turbo_hwnd_) return;
        RECT cr{};
        GetClientRect(turbo_hwnd_, &cr);
        const int vh = cr.bottom - cr.top;
        // Batch all child EDIT moves atomically with SWP_NOCOPYBITS | SWP_NOREDRAW so
        // scrolling never smears old EDIT pixels across the scrolled dark panel!
        HDWP hdwp = BeginDeferWindowPos(12);
        for (const auto& w : widgets_) {
            if (w.kind != WKind::EditFrame || w.edit_id == 0) continue;
            HWND ed = GetDlgItem(turbo_hwnd_, w.edit_id);
            if (!ed) continue;
            const int sy0 = w.rc.top - scroll_y_ + 3;
            const int sy1 = w.rc.bottom - scroll_y_ - 3;
            const bool visible = (sy0 >= 2 && sy1 <= vh - 2 && sy1 > sy0);
            const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW |
                               (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
            const int ex = w.rc.left + 5;
            const int ew = std::max(8, static_cast<int>(w.rc.right - w.rc.left) - 10);
            const int eh = std::max(10, sy1 - sy0);
            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, ed, nullptr, ex, visible ? sy0 : -64, ew, eh, flags);
            } else {
                SetWindowPos(ed, nullptr, ex, visible ? sy0 : -64, ew, eh, flags);
            }
        }
        if (hdwp) EndDeferWindowPos(hdwp);
    }

    bool get_checkbox_value(WidgetId id) const noexcept {
        switch (id) {
            case kWChkAutoTool:        return staged_cfg_.feature_auto_tool_switch;
            case kWChkSmartFill:       return staged_cfg_.feature_smart_fill;
            case kWChkSmartCspSliders: return staged_cfg_.smart_fill_use_csp_sliders;
            case kWChkFileHistory:     return staged_cfg_.feature_file_history;
            case kWChkHistAtomicSave:  return staged_cfg_.history_atomic_save;
            case kWChkHistCrashPrompt: return staged_cfg_.history_crash_prompt;
            case kWChkHistReplaceAR:   return staged_cfg_.history_replace_stock_autorecovery;
            case kWChkFastInflate:         return staged_cfg_.accel_fast_inflate;
            case kWChkAvx2Adler:           return staged_cfg_.accel_avx2_adler32;
            case kWChkFastClipDb:          return staged_cfg_.accel_extchunk_cache && staged_cfg_.sqlite_clip_exclusive;
            case kWChkSeqFileIo:           return staged_cfg_.accel_seq_file_io;
            case kWChkStartupFontSkip:     return staged_cfg_.accel_startup_font_skip;
            case kWChkStartupPrefetch:     return staged_cfg_.accel_startup_prefetch;
            case kWChkFeaturesOpenOnStart: return staged_cfg_.features_panel_open_on_start;
            case kWChkMasterEnable:        return staged_cfg_.enabled;
            case kWChkSmoothViewport:      return staged_cfg_.smooth_zoom_rotate;
            case kWChkRotDragPivot:        return staged_cfg_.rotate_from_drag_start;
            case kWChkCompCache:       return staged_cfg_.accel_composite_cache;
            case kWChkDirectRen:       return staged_cfg_.accel_direct_renderer;
            case kWChkSpinlock:        return staged_cfg_.accel_spinlock_ttas;
            case kWChkNearestAvx2:     return staged_cfg_.accel_viewport_nearest;
            case kWChkSlabPool:        return staged_cfg_.accel_tile_slab_pool;
            case kWChkPlayTimer:       return staged_cfg_.accel_timeline_timer;
            case kWChkPlayVsync:       return staged_cfg_.playback_vsync;
            case kWChkFreezeKill:      return staged_cfg_.accel_pref_cache && staged_cfg_.accel_tooltip_storm_guard;
            case kWChkTitleTag:        return staged_cfg_.startup_title_tag;
            case kWChkHotkeyBeep:      return staged_cfg_.hotkey_beep;
            case kWChkAutoHotReload:   return staged_cfg_.auto_hot_reload;
            default:                   return false;
        }
    }

    void toggle_checkbox(WidgetId id) noexcept {
        switch (id) {
            case kWChkAutoTool:        staged_cfg_.feature_auto_tool_switch   = !staged_cfg_.feature_auto_tool_switch; break;
            case kWChkSmartFill:       staged_cfg_.feature_smart_fill         = !staged_cfg_.feature_smart_fill; break;
            case kWChkSmartCspSliders: staged_cfg_.smart_fill_use_csp_sliders = !staged_cfg_.smart_fill_use_csp_sliders; break;
            case kWChkFileHistory:     staged_cfg_.feature_file_history       = !staged_cfg_.feature_file_history; break;
            case kWChkHistAtomicSave:  staged_cfg_.history_atomic_save        = !staged_cfg_.history_atomic_save; break;
            case kWChkHistCrashPrompt: staged_cfg_.history_crash_prompt       = !staged_cfg_.history_crash_prompt; break;
            case kWChkHistReplaceAR:   staged_cfg_.history_replace_stock_autorecovery = !staged_cfg_.history_replace_stock_autorecovery; break;
            case kWChkFastInflate:         staged_cfg_.accel_fast_inflate         = !staged_cfg_.accel_fast_inflate; break;
            case kWChkAvx2Adler:           staged_cfg_.accel_avx2_adler32         = !staged_cfg_.accel_avx2_adler32; break;
            case kWChkFastClipDb: {
                const bool nv = !(staged_cfg_.accel_extchunk_cache && staged_cfg_.sqlite_clip_exclusive);
                staged_cfg_.accel_extchunk_cache  = nv;
                staged_cfg_.sqlite_clip_exclusive = nv;
                staged_cfg_.accel_area_resample   = nv;
                break;
            }
            case kWChkSeqFileIo:           staged_cfg_.accel_seq_file_io          = !staged_cfg_.accel_seq_file_io; break;
            case kWChkStartupFontSkip:     staged_cfg_.accel_startup_font_skip    = !staged_cfg_.accel_startup_font_skip; break;
            case kWChkStartupPrefetch:     staged_cfg_.accel_startup_prefetch     = !staged_cfg_.accel_startup_prefetch; break;
            case kWChkFeaturesOpenOnStart: staged_cfg_.features_panel_open_on_start = !staged_cfg_.features_panel_open_on_start; break;
            case kWChkMasterEnable:        staged_cfg_.enabled                    = !staged_cfg_.enabled; break;
            case kWChkSmoothViewport:      staged_cfg_.smooth_zoom_rotate         = !staged_cfg_.smooth_zoom_rotate; break;
            case kWChkRotDragPivot:        staged_cfg_.rotate_from_drag_start     = !staged_cfg_.rotate_from_drag_start; break;
            case kWChkCompCache:       staged_cfg_.accel_composite_cache      = !staged_cfg_.accel_composite_cache; break;
            case kWChkDirectRen:       staged_cfg_.accel_direct_renderer      = !staged_cfg_.accel_direct_renderer; break;
            case kWChkSpinlock:        staged_cfg_.accel_spinlock_ttas        = !staged_cfg_.accel_spinlock_ttas; break;
            case kWChkNearestAvx2:     staged_cfg_.accel_viewport_nearest     = !staged_cfg_.accel_viewport_nearest; break;
            case kWChkSlabPool:        staged_cfg_.accel_tile_slab_pool       = !staged_cfg_.accel_tile_slab_pool; break;
            case kWChkPlayTimer:       staged_cfg_.accel_timeline_timer       = !staged_cfg_.accel_timeline_timer; break;
            case kWChkPlayVsync:       staged_cfg_.playback_vsync             = !staged_cfg_.playback_vsync; break;
            case kWChkFreezeKill: {
                const bool nv = !(staged_cfg_.accel_pref_cache && staged_cfg_.accel_tooltip_storm_guard);
                staged_cfg_.accel_pref_cache          = nv;
                staged_cfg_.accel_schema_cache        = nv;
                staged_cfg_.accel_tooltip_storm_guard = nv;
                staged_cfg_.accel_invalidate_coalesce = nv;
                staged_cfg_.accel_ancestor_flag_walk  = nv;
                staged_cfg_.accel_bounds_scan_avx2    = nv;
                staged_cfg_.accel_uniform_tile_avx2   = nv;
                staged_cfg_.accel_ui_tree_visible     = nv;
                staged_cfg_.accel_toolopt_coalesce    = nv;
                break;
            }
            case kWChkTitleTag:        staged_cfg_.startup_title_tag          = !staged_cfg_.startup_title_tag; break;
            case kWChkHotkeyBeep:      staged_cfg_.hotkey_beep                = !staged_cfg_.hotkey_beep; break;
            case kWChkAutoHotReload:   staged_cfg_.auto_hot_reload            = !staged_cfg_.auto_hot_reload; break;
            default: break;
        }
    }

    std::vector<std::wstring> get_dropdown_items(WidgetId id, int& out_sel) const {
        out_sel = 0;
        switch (id) {
            case kWDdAutoMode:
                out_sel = static_cast<int>(std::min<uint32_t>(staged_cfg_.auto_tool_switch_mode, 3u));
                return {
                    L"Rules -> Per-Layer memory only",
                    L"Rules -> Per-Layer-Type memory only",
                    L"Rules -> Per-Layer + Type fallback (Recommended)",
                    L"Custom Rules only (no auto-learning)"
                };
            case kWDdSmartMode:
                out_sel = static_cast<int>(std::min<uint32_t>(staged_cfg_.smart_fill_mode, 3u));
                return {
                    L"Auto (Opaque/Paper -> Path-D, Trans Multi -> Below)",
                    L"Below Lineart (fill on layer under lines)",
                    L"Same Layer Transparent (preserves AA lineart)",
                    L"Same Layer Opaque (Path-D lineart unmixing)"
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
                    L"Any Setting", L"Reference Layer", L"Draft Layer", L"Clipped Below",
                    L"Lock Transparent", L"Locked Layer", L"Layer Color Effect",
                    L"Has Layer Mask", L"Inside Anim Folder",
                    L"Expr: Color", L"Expr: Gray", L"Expr: Monochrome"
                };
            case kWDdRuleTool: {
                out_sel = dd_rule_tool_;
                if (avail_tools_.empty()) return { L"(Select any tool in CSP first)" };
                std::vector<std::wstring> v;
                v.reserve(avail_tools_.size());
                for (const auto& t : avail_tools_) v.push_back(t.display_label);
                return v;
            }
            default:
                return {};
        }
    }

    void set_dropdown_selection(WidgetId id, int idx) {
        if (idx < 0) return;
        switch (id) {
            case kWDdAutoMode:     staged_cfg_.auto_tool_switch_mode = static_cast<uint32_t>(std::min(idx, 3)); break;
            case kWDdSmartMode:    staged_cfg_.smart_fill_mode       = static_cast<uint32_t>(std::min(idx, 3)); break;
            case kWDdRuleNameMode: dd_rule_name_mode_ = idx; break;
            case kWDdRuleKind:     dd_rule_kind_      = idx; break;
            case kWDdRuleColor:    dd_rule_color_     = idx; break;
            case kWDdRuleBlend:    dd_rule_blend_     = idx; break;
            case kWDdRuleToggle:   dd_rule_toggle_    = idx; break;
            case kWDdRuleTool:     dd_rule_tool_      = idx; break;
            default: break;
        }
        if (turbo_hwnd_) InvalidateRect(turbo_hwnd_, nullptr, FALSE);
    }

    uint32_t get_edit_u32(int id, uint32_t fallback, uint32_t lo, uint32_t hi) const {
        if (!turbo_hwnd_) return fallback;
        wchar_t b[32]{};
        if (GetDlgItemTextW(turbo_hwnd_, id, b, 32) <= 0) return fallback;
        wchar_t* endp = nullptr;
        unsigned long v = std::wcstoul(b, &endp, 10);
        if (endp == b) return fallback;
        if (v < lo) v = lo;
        if (v > hi) v = hi;
        return static_cast<uint32_t>(v);
    }

    void sync_edits_to_staged() {
        if (!turbo_hwnd_ || !IsWindow(turbo_hwnd_)) return;
        staged_cfg_.smart_fill_gap     = get_edit_u32(kEdtSmartGap,    staged_cfg_.smart_fill_gap,     0, 20);
        staged_cfg_.smooth_zoom_speed  = get_edit_u32(kEdtSmoothSpeed, staged_cfg_.smooth_zoom_speed,  4, 45);
        staged_cfg_.composite_cache_mb = get_edit_u32(kEdtCompCacheMb, staged_cfg_.composite_cache_mb, 64, 4096);
        staged_cfg_.tile_slab_pool_mb  = get_edit_u32(kEdtSlabPoolMb,  staged_cfg_.tile_slab_pool_mb,  32, 2048);
        staged_cfg_.playback_timer_ms  = get_edit_u32(kEdtPlayTimerMs, staged_cfg_.playback_timer_ms,  1, 10);
        staged_cfg_.history_debounce_ms         = get_edit_u32(kEdtHistDebounce, staged_cfg_.history_debounce_ms,         250, 10000);
        staged_cfg_.history_checkpoint_idle_sec = get_edit_u32(kEdtHistIdleSec,  staged_cfg_.history_checkpoint_idle_sec, 0,   600);
        staged_cfg_.history_budget_mb           = get_edit_u32(kEdtHistBudgetMb, staged_cfg_.history_budget_mb,           256, 65536);
        staged_cfg_.history_retention_days      = get_edit_u32(kEdtHistRetDays,  staged_cfg_.history_retention_days,      0,   365);
    }

    void on_rule_add() {
        if (!turbo_hwnd_) return;
        ToolAssignmentRule r;
        r.enabled = true;
        wchar_t pat[128]{};
        GetDlgItemTextW(turbo_hwnd_, kEdtRuleNamePat, pat, 128);
        if (dd_rule_name_mode_ > 0 && pat[0] != L'\0') {
            r.name_mode    = static_cast<NameMatchMode>(dd_rule_name_mode_);
            r.name_pattern = pat;
        }
        static constexpr int32_t kKinds[] = { -1, 1, 2, 3, 4, 5, 6, 9, 10, 12, 11, 7 };
        if (dd_rule_kind_ >= 0 && dd_rule_kind_ < static_cast<int>(sizeof(kKinds) / sizeof(kKinds[0]))) {
            r.layer_kind = kKinds[dd_rule_kind_];
        }
        static constexpr LayerColorTag kTags[] = {
            LayerColorTag::Any, LayerColorTag::Red, LayerColorTag::Orange, LayerColorTag::Yellow,
            LayerColorTag::Green, LayerColorTag::Blue, LayerColorTag::Purple, LayerColorTag::AnySet, LayerColorTag::None
        };
        if (dd_rule_color_ >= 0 && dd_rule_color_ < static_cast<int>(sizeof(kTags) / sizeof(kTags[0]))) {
            r.color_tag = kTags[dd_rule_color_];
        }
        static constexpr int32_t kBlends[] = { -1, 0, 2, 8, 14, 11, 12, 15, 16, 1, 7, 4, 9, 10, 25, 30 };
        if (dd_rule_blend_ >= 0 && dd_rule_blend_ < static_cast<int>(sizeof(kBlends) / sizeof(kBlends[0]))) {
            r.blend_mode = kBlends[dd_rule_blend_];
        }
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

        staged_rules_.push_back(std::move(r));
        rule_sel_    = static_cast<int>(staged_rules_.size()) - 1;
        rules_dirty_ = true;
        InvalidateRect(turbo_hwnd_, nullptr, FALSE);
    }

    void on_rule_move(int delta) {
        const int dst = rule_sel_ + delta;
        if (rule_sel_ < 0 || dst < 0 || dst >= static_cast<int>(staged_rules_.size())) return;
        std::swap(staged_rules_[rule_sel_], staged_rules_[dst]);
        rule_sel_    = dst;
        rules_dirty_ = true;
        InvalidateRect(turbo_hwnd_, nullptr, FALSE);
    }

    void on_rule_delete() {
        if (rule_sel_ < 0 || rule_sel_ >= static_cast<int>(staged_rules_.size())) return;
        staged_rules_.erase(staged_rules_.begin() + rule_sel_);
        if (rule_sel_ >= static_cast<int>(staged_rules_.size())) {
            rule_sel_ = static_cast<int>(staged_rules_.size()) - 1;
        }
        rules_dirty_ = true;
        InvalidateRect(turbo_hwnd_, nullptr, FALSE);
    }

    // ========================================================================
    // Custom Dark Scrollable Dropdown Popup (ZERO white Windows combobox!)
    // ========================================================================
    void close_dropdown_popup() noexcept {
        if (popup_hwnd_ && IsWindow(popup_hwnd_)) {
            DestroyWindow(popup_hwnd_);
        }
        popup_hwnd_    = nullptr;
        popup_target_  = kWNone;
        popup_items_.clear();
        popup_hover_   = -1;
        popup_scroll_  = 0;
    }

    void open_dropdown_popup(WidgetId id, const RECT& widget_rc_content) {
        if (popup_hwnd_ && popup_target_ == id) {
            close_dropdown_popup();
            return;
        }
        close_dropdown_popup();

        int cur_sel = 0;
        popup_items_ = get_dropdown_items(id, cur_sel);
        if (popup_items_.empty()) return;

        popup_target_ = id;
        popup_sel_    = cur_sel;
        popup_hover_  = cur_sel;

        constexpr int kRowH      = 22;
        constexpr int kMaxVis    = 12;
        const int vis_rows       = std::min<int>(static_cast<int>(popup_items_.size()), kMaxVis);
        popup_scroll_            = std::clamp(cur_sel - vis_rows / 2, 0,
                                              std::max(0, static_cast<int>(popup_items_.size()) - vis_rows));

        POINT pt_tl{ widget_rc_content.left,  widget_rc_content.bottom - scroll_y_ };
        POINT pt_br{ widget_rc_content.right, widget_rc_content.top    - scroll_y_ };
        ClientToScreen(turbo_hwnd_, &pt_tl);
        ClientToScreen(turbo_hwnd_, &pt_br);

        const int pw = std::max(140, static_cast<int>(widget_rc_content.right - widget_rc_content.left));
        const int ph = vis_rows * kRowH + 2;

        // Flip above dropdown if near bottom of monitor
        HMONITOR mon = MonitorFromPoint(pt_tl, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        int px = pt_tl.x;
        int py = pt_tl.y + 1;
        if (GetMonitorInfoW(mon, &mi) && py + ph > mi.rcWork.bottom) {
            py = pt_br.y - ph - 1;
        }

        static bool pop_reg = false;
        static wchar_t kPopCls[64]{};
        if (!pop_reg) {
            std::swprintf(kPopCls, 64, L"CSPTurboDarkDropdown_%p",
                          reinterpret_cast<const void*>(&TurboPreferencesUI::popup_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &TurboPreferencesUI::popup_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kPopCls;
            RegisterClassExW(&wc);
            pop_reg = true;
        }

        popup_hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kPopCls, L"",
            WS_POPUP | WS_VISIBLE,
            px, py, pw, ph,
            dlg_hwnd_, nullptr, GetModuleHandleW(nullptr), this
        );
        if (popup_hwnd_) {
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
        auto* self = reinterpret_cast<TurboPreferencesUI*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int w = cr.right - cr.left;
                const int h = cr.bottom - cr.top;

                HDC mdc = CreateCompatibleDC(hdc);
                HBITMAP mbmp = CreateCompatibleBitmap(hdc, w, h);
                HGDIOBJ obmp = SelectObject(mdc, mbmp);
                HGDIOBJ ofnt = SelectObject(mdc, self->ui_font_);

                HBRUSH bg = CreateSolidBrush(kColListBg);
                FillRect(mdc, &cr, bg);
                DeleteObject(bg);

                const int vis_rows = std::max(1, (h - 2) / kRowH);
                const bool has_sb  = static_cast<int>(self->popup_items_.size()) > vis_rows;
                const int text_r   = w - (has_sb ? 12 : 4);

                SetBkMode(mdc, TRANSPARENT);
                for (int r = 0; r < vis_rows; ++r) {
                    const int idx = self->popup_scroll_ + r;
                    if (idx >= static_cast<int>(self->popup_items_.size())) break;
                    RECT rrc{ 1, 1 + r * kRowH, w - (has_sb ? 9 : 1), 1 + (r + 1) * kRowH };
                    if (idx == self->popup_hover_) {
                        HBRUSH hb = CreateSolidBrush(kColListSel);
                        FillRect(mdc, &rrc, hb);
                        DeleteObject(hb);
                    } else if (idx == self->popup_sel_) {
                        HBRUSH sb = CreateSolidBrush(RGB(0x42, 0x4E, 0x62));
                        FillRect(mdc, &rrc, sb);
                        DeleteObject(sb);
                    }
                    SetTextColor(mdc, kColText);
                    RECT trc{ 8, rrc.top, text_r, rrc.bottom };
                    DrawTextW(mdc, self->popup_items_[idx].c_str(), -1, &trc,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                }

                if (has_sb) {
                    const int total = static_cast<int>(self->popup_items_.size());
                    const int track_h = h - 4;
                    const int thumb_h = std::max(18, (track_h * vis_rows) / total);
                    const int max_s   = std::max(1, total - vis_rows);
                    const int thumb_y = 2 + ((track_h - thumb_h) * self->popup_scroll_) / max_s;
                    HBRUSH tb = CreateSolidBrush(kColScrollThumb);
                    RECT tr{ w - 7, thumb_y, w - 2, thumb_y + thumb_h };
                    FillRect(mdc, &tr, tb);
                    DeleteObject(tb);
                }

                HPEN bpen = CreatePen(PS_SOLID, 1, kColCtrlBorder);
                HGDIOBJ open = SelectObject(mdc, bpen);
                HGDIOBJ obr  = SelectObject(mdc, GetStockObject(NULL_BRUSH));
                Rectangle(mdc, 0, 0, w, h);
                SelectObject(mdc, obr);
                SelectObject(mdc, open);
                DeleteObject(bpen);

                BitBlt(hdc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
                SelectObject(mdc, ofnt);
                SelectObject(mdc, obmp);
                DeleteObject(mbmp);
                DeleteDC(mdc);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_MOUSEMOVE: {
                const int my = GET_Y_LPARAM(lp);
                const int idx = self->popup_scroll_ + (my - 1) / kRowH;
                if (idx >= 0 && idx < static_cast<int>(self->popup_items_.size()) && idx != self->popup_hover_) {
                    self->popup_hover_ = idx;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONDOWN: {
                const int my  = GET_Y_LPARAM(lp);
                const int idx = self->popup_scroll_ + (my - 1) / kRowH;
                const WidgetId tgt = self->popup_target_;
                if (idx >= 0 && idx < static_cast<int>(self->popup_items_.size())) {
                    self->set_dropdown_selection(tgt, idx);
                }
                self->close_dropdown_popup();
                return 0;
            }
            case WM_MOUSEWHEEL: {
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int vis = std::max<int>(1, static_cast<int>((cr.bottom - cr.top) - 2) / kRowH);
                const int max_s = std::max(0, static_cast<int>(self->popup_items_.size()) - vis);
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                self->popup_scroll_ = std::clamp(self->popup_scroll_ - (delta / 40), 0, max_s);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) { self->close_dropdown_popup(); return 0; }
                return 0;
            case WM_KILLFOCUS:
                self->close_dropdown_popup();
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    // ========================================================================
    // Double-Buffered CSP-Native Panel Painting
    // ========================================================================
    static void draw_rect_border(HDC hdc, int l, int t, int r, int b, COLORREF fill, COLORREF border) {
        HBRUSH br = CreateSolidBrush(fill);
        RECT rc{ l, t, r, b };
        FillRect(hdc, &rc, br);
        DeleteObject(br);
        HPEN pen = CreatePen(PS_SOLID, 1, border);
        HGDIOBJ op = SelectObject(hdc, pen);
        HGDIOBJ ob = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, l, t, r, b);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(pen);
    }

    void get_scrollbar_rects(int panel_w, int panel_h, RECT& track_rc, RECT& thumb_rc) const noexcept {
        track_rc = { panel_w - 11, 2, panel_w - 2, panel_h - 2 };
        const int th = track_rc.bottom - track_rc.top;
        if (content_h_ <= panel_h) {
            thumb_rc = { 0, 0, 0, 0 };
            return;
        }
        const int max_s  = std::max(1, content_h_ - panel_h);
        const int thumb_h = std::max(30, (th * panel_h) / content_h_);
        const int ty     = track_rc.top + ((th - thumb_h) * scroll_y_) / max_s;
        thumb_rc = { track_rc.left + 1, ty, track_rc.right - 1, ty + thumb_h };
    }

    void paint_panel(HWND hwnd) {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT cr{};
        GetClientRect(hwnd, &cr);
        const int w = cr.right - cr.left;
        const int h = cr.bottom - cr.top;
        if (w <= 0 || h <= 0) { EndPaint(hwnd, &ps); return; }

        if (!ensure_backbuffer(hdc, w, h)) { EndPaint(hwnd, &ps); return; }
        HDC mdc = bb_dc_;
        HGDIOBJ ofnt = SelectObject(mdc, ui_font_);

        HBRUSH bg = CreateSolidBrush(kColBg);
        FillRect(mdc, &cr, bg);
        DeleteObject(bg);

        SetBkMode(mdc, TRANSPARENT);

        for (const auto& wg : widgets_) {
            RECT r{ wg.rc.left, wg.rc.top - scroll_y_, wg.rc.right, wg.rc.bottom - scroll_y_ };
            if (r.bottom < 0 || r.top > h) continue;

            if (wg.kind == WKind::GroupBox) {
                // Exact CSP Group Box: 1px #626262 outline with title breaking top border
                const int top_line = r.top + 6;
                HPEN pen = CreatePen(PS_SOLID, 1, kColGroupBorder);
                HGDIOBJ op = SelectObject(mdc, pen);
                HGDIOBJ ob = SelectObject(mdc, GetStockObject(NULL_BRUSH));
                Rectangle(mdc, r.left, top_line, r.right, r.bottom);
                SelectObject(mdc, ob);
                SelectObject(mdc, op);
                DeleteObject(pen);

                SIZE ts{};
                GetTextExtentPoint32W(mdc, wg.text.c_str(), static_cast<int>(wg.text.size()), &ts);
                RECT clear_rc{ r.left + 8, r.top, r.left + 16 + ts.cx, r.top + ts.cy + 2 };
                HBRUSH cbr = CreateSolidBrush(kColBg);
                FillRect(mdc, &clear_rc, cbr);
                DeleteObject(cbr);

                SetTextColor(mdc, kColGroupTitle);
                RECT trc{ r.left + 12, r.top - 1, r.left + 16 + ts.cx, r.top + 16 };
                DrawTextW(mdc, wg.text.c_str(), -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            } else if (wg.kind == WKind::CheckBox) {
                const bool checked = get_checkbox_value(wg.id);
                const bool hov     = (hover_id_ == wg.id);
                const int bx = r.left;
                const int by = r.top + 2;
                draw_rect_border(mdc, bx, by, bx + 15, by + 15, hov ? kColCtrlHover : kColCtrlFill, kColCtrlBorder);
                if (checked) {
                    // Crisp CSP-style white checkmark
                    HPEN cpen = CreatePen(PS_SOLID, 2, kColCheckMark);
                    HGDIOBJ op = SelectObject(mdc, cpen);
                    MoveToEx(mdc, bx + 3, by + 7, nullptr);
                    LineTo(mdc, bx + 6, by + 11);
                    LineTo(mdc, bx + 12, by + 4);
                    SelectObject(mdc, op);
                    DeleteObject(cpen);
                }
                SetTextColor(mdc, kColText);
                RECT trc{ bx + 22, r.top, r.right, r.bottom };
                DrawTextW(mdc, wg.text.c_str(), -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            } else if (wg.kind == WKind::DropDown) {
                const bool hov = (hover_id_ == wg.id) || (popup_hwnd_ && popup_target_ == wg.id);
                draw_rect_border(mdc, r.left, r.top, r.right, r.bottom, hov ? kColCtrlHover : kColCtrlFill, kColCtrlBorder);

                int sel = 0;
                const auto items = get_dropdown_items(wg.id, sel);
                const std::wstring cur = (sel >= 0 && sel < static_cast<int>(items.size())) ? items[sel] : L"";
                SetTextColor(mdc, kColText);
                RECT trc{ r.left + 8, r.top, r.right - 22, r.bottom };
                DrawTextW(mdc, cur.c_str(), -1, &trc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

                // Crisp CSP downward chevron
                const int cx = r.right - 12;
                const int cy = (r.top + r.bottom) / 2 - 2;
                HPEN pen = CreatePen(PS_SOLID, 1, kColGroupTitle);
                HGDIOBJ op = SelectObject(mdc, pen);
                MoveToEx(mdc, cx - 4, cy, nullptr);
                LineTo(mdc, cx, cy + 4);
                LineTo(mdc, cx + 5, cy - 1);
                SelectObject(mdc, op);
                DeleteObject(pen);
            } else if (wg.kind == WKind::Button) {
                const bool hov = (hover_id_ == wg.id);
                const COLORREF fill = wg.accent ? (hov ? kColAccentHover : kColAccent) : (hov ? kColCtrlHover : kColCtrlFill);
                const COLORREF bdr  = wg.accent ? kColAccentBdr : kColCtrlBorder;
                draw_rect_border(mdc, r.left, r.top, r.right, r.bottom, fill, bdr);
                SetTextColor(mdc, RGB(0xEE, 0xEE, 0xEE));
                DrawTextW(mdc, wg.text.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            } else if (wg.kind == WKind::EditFrame) {
                draw_rect_border(mdc, r.left, r.top, r.right, r.bottom, kColCtrlFill, kColCtrlBorder);
            } else if (wg.kind == WKind::Label) {
                SetTextColor(mdc, wg.muted ? kColMuted : kColText);
                const UINT align = wg.right_align ? DT_RIGHT : DT_LEFT;
                DrawTextW(mdc, wg.text.c_str(), -1, &r, align | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            } else if (wg.kind == WKind::SubLabel) {
                if (sub_font_) SelectObject(mdc, sub_font_);
                SetTextColor(mdc, kColMuted);
                DrawTextW(mdc, wg.text.c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                SelectObject(mdc, ui_font_);
            } else if (wg.kind == WKind::RuleList) {
                draw_rect_border(mdc, r.left, r.top, r.right, r.bottom, kColListBg, kColGroupBorder);
                constexpr int kRowH = 21;
                const int vis = std::max<int>(1, static_cast<int>(r.bottom - r.top - 2) / kRowH);
                if (staged_rules_.empty()) {
                    SetTextColor(mdc, kColMuted);
                    RECT trc{ r.left + 10, r.top, r.right - 10, r.bottom };
                    DrawTextW(mdc, L"No rules yet. Set criteria below, pick a tool, and click '+ Add Rule'.", -1, &trc,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                } else {
                    for (int i = 0; i < vis; ++i) {
                        const int idx = rule_scroll_ + i;
                        if (idx >= static_cast<int>(staged_rules_.size())) break;
                        RECT rrc{ r.left + 1, r.top + 1 + i * kRowH, r.right - 1, std::min<LONG>(r.bottom - 1, r.top + 1 + (i + 1) * kRowH) };
                        const COLORREF rbg = (idx == rule_sel_) ? kColListSel : ((idx & 1) ? kColListAlt : kColListBg);
                        HBRUSH rb = CreateSolidBrush(rbg);
                        FillRect(mdc, &rrc, rb);
                        DeleteObject(rb);

                        std::wstring line = std::to_wstring(idx + 1) + L". " + format_rule_summary(staged_rules_[idx]);
                        SetTextColor(mdc, kColText);
                        RECT trc{ rrc.left + 8, rrc.top, rrc.right - 8, rrc.bottom };
                        DrawTextW(mdc, line.c_str(), -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    }
                }
            }
        }

        // Slim dark CSP-style rounded scrollbar on right edge
        RECT sb_track{}, sb_thumb{};
        get_scrollbar_rects(w, h, sb_track, sb_thumb);
        if (sb_thumb.bottom > sb_thumb.top) {
            HBRUSH tb = CreateSolidBrush(kColScrollTrack);
            FillRect(mdc, &sb_track, tb);
            DeleteObject(tb);

            const COLORREF tc = (sb_dragging_ || hover_id_ == kWScrollBar) ? kColScrollHover : kColScrollThumb;
            HBRUSH thb = CreateSolidBrush(tc);
            HPEN   thp = CreatePen(PS_SOLID, 1, tc);
            HGDIOBJ op = SelectObject(mdc, thp);
            HGDIOBJ ob = SelectObject(mdc, thb);
            RoundRect(mdc, sb_thumb.left, sb_thumb.top, sb_thumb.right, sb_thumb.bottom, 6, 6);
            SelectObject(mdc, ob);
            SelectObject(mdc, op);
            DeleteObject(thb);
            DeleteObject(thp);
        }

        BitBlt(hdc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
        SelectObject(mdc, ofnt);
        EndPaint(hwnd, &ps);
    }

    const Widget* hit_test(int mx, int my) const noexcept {
        for (const auto& wg : widgets_) {
            if (wg.kind == WKind::GroupBox || wg.kind == WKind::Label || wg.kind == WKind::SubLabel || wg.kind == WKind::EditFrame) continue;
            RECT r{ wg.rc.left, wg.rc.top - scroll_y_, wg.rc.right, wg.rc.bottom - scroll_y_ };
            if (mx >= r.left && mx < r.right && my >= r.top && my < r.bottom) {
                return &wg;
            }
        }
        return nullptr;
    }

    // Hold Space to Scroll (panel_space_pan.hpp): static, no member added.
    static void psp_apply(void* ctx, HWND, int /*x*/, int y) noexcept {
        static_cast<TurboPreferencesUI*>(ctx)->scroll_to(y);   // clamp + close dropdown + reposition_edits + RedrawWindow
    }

    void scroll_to(int new_y) {
        if (!turbo_hwnd_) return;
        RECT cr{};
        GetClientRect(turbo_hwnd_, &cr);
        const int vh    = cr.bottom - cr.top;
        const int max_y = std::max(0, content_h_ - vh);
        new_y = std::clamp(new_y, 0, max_y);
        if (new_y != scroll_y_) {
            scroll_y_ = new_y;
            close_dropdown_popup();
            reposition_edits();
            // Repaint parent double-buffer AND repositioned EDIT children together atomically (zero scroll trails!)
            RedrawWindow(turbo_hwnd_, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        }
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
        auto* self = reinterpret_cast<TurboPreferencesUI*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self) return DefWindowProcW(hwnd, msg, wp, lp);

        // Hold Space to Scroll. Inside CSP's modal Preferences dialog Space would press a focused native
        // button, so the page pans only while it owns focus (one click in empty space gives it focus).
        if (PanelSpacePan::wants(hwnd, msg)) {
            RECT cr{}; GetClientRect(hwnd, &cr);
            const int w = cr.right - cr.left, h = cr.bottom - cr.top;
            PanRegion reg{};
            reg.viewport = { 0, 0, w - 13, h };
            reg.pos_y    = &self->scroll_y_;
            reg.max_y    = std::max(0, self->content_h_ - h);
            reg.apply    = &psp_apply;
            PanHost host{};
            host.regions    = &reg;
            host.count      = 1;
            host.ctx        = self;
            host.flags      = PanelSpacePan::kRequireOwnFocus;
            host.suppressed = self->sb_dragging_;
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }

        switch (msg) {
            case WM_ERASEBKGND:
                return 1; // prevent flicker — WM_PAINT double-buffers entire client area!
            case WM_SETCURSOR: {
                HCURSOR want = (self->hover_id_ != kWNone || self->sb_dragging_) ? csp_hand_cursor() : csp_arrow_cursor();
                if (reinterpret_cast<HWND>(wp) == hwnd && LOWORD(lp) == HTCLIENT && !self->sb_dragging_) {
                    POINT pt{};
                    RECT cr{};
                    if (GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) && GetClientRect(hwnd, &cr)) {
                        const int w = cr.right - cr.left;
                        const int h = cr.bottom - cr.top;
                        RECT tr{}, th{};
                        self->get_scrollbar_rects(w, h, tr, th);
                        const bool over_sb = (pt.x >= tr.left && pt.x <= tr.right && pt.y >= tr.top && pt.y <= tr.bottom);
                        want = (over_sb || self->hit_test(pt.x, pt.y) != nullptr) ? csp_hand_cursor() : csp_arrow_cursor();
                    }
                }
                LRESULT cur_res = 0;
                if (handle_csp_hosted_setcursor(hwnd, wp, lp, cur_res, want)) {
                    return cur_res;
                }
                break;
            }
            case WM_PAINT:
                self->paint_panel(hwnd);
                return 0;
            case WM_CTLCOLOREDIT: {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetBkColor(hdc, kColCtrlFill);
                SetTextColor(hdc, kColText);
                return reinterpret_cast<LRESULT>(self->edit_brush_);
            }
            case WM_COMMAND:
                if (HIWORD(wp) == EN_CHANGE) {
                    self->sync_edits_to_staged();
                }
                return 0;
            case WM_MOUSEMOVE: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int w = cr.right - cr.left;
                const int h = cr.bottom - cr.top;

                if (self->sb_dragging_) {
                    RECT tr{}, th{};
                    self->get_scrollbar_rects(w, h, tr, th);
                    const int track_h = std::max<int>(1, static_cast<int>((tr.bottom - tr.top) - (th.bottom - th.top)));
                    const int dy      = my - self->sb_drag_start_y_;
                    const int max_s   = std::max(0, self->content_h_ - h);
                    self->scroll_to(self->sb_drag_start_scroll_ + (dy * max_s) / track_h);
                    return 0;
                }

                RECT tr{}, th{};
                self->get_scrollbar_rects(w, h, tr, th);
                WidgetId nh = kWNone;
                if (mx >= tr.left && mx <= tr.right && my >= tr.top && my <= tr.bottom) {
                    nh = kWScrollBar;
                } else if (const Widget* wg = self->hit_test(mx, my)) {
                    nh = wg->id;
                }
                if (nh != self->hover_id_) {
                    self->hover_id_ = nh;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    sync_hosted_hover_cursor(hwnd, nh != kWNone);
                }
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                return 0;
            }
            case WM_MOUSELEAVE:
                notify_csp_cursor_changed();
                if (self->hover_id_ != kWNone) {
                    self->hover_id_ = kWNone;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int w = cr.right - cr.left;
                const int h = cr.bottom - cr.top;

                // Scrollbar click/drag
                RECT tr{}, th{};
                self->get_scrollbar_rects(w, h, tr, th);
                if (th.bottom > th.top && mx >= tr.left - 2 && mx <= tr.right + 2) {
                    self->sb_dragging_          = true;
                    self->sb_drag_start_y_      = my;
                    self->sb_drag_start_scroll_ = self->scroll_y_;
                    SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }

                const Widget* wg = self->hit_test(mx, my);
                if (!wg) {
                    self->close_dropdown_popup();
                    SetFocus(hwnd);
                    return 0;
                }
                if (wg->kind == WKind::CheckBox) {
                    self->close_dropdown_popup();
                    self->toggle_checkbox(wg->id);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (wg->kind == WKind::DropDown) {
                    self->open_dropdown_popup(wg->id, wg->rc);
                } else if (wg->kind == WKind::Button) {
                    self->close_dropdown_popup();
                    if (wg->id == kWBtnUseActive) {
                        self->select_active_tool_index();
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else if (wg->id == kWBtnRuleAdd)  self->on_rule_add();
                    else if (wg->id == kWBtnRuleUp)     self->on_rule_move(-1);
                    else if (wg->id == kWBtnRuleDown)   self->on_rule_move(+1);
                    else if (wg->id == kWBtnRuleDel)    self->on_rule_delete();
                    else if (wg->id == kWBtnOpenHistory && self->history_engine_) {
                        self->history_engine_->open_history_browser(self->dlg_hwnd_);
                    } else if (wg->id == kWBtnOpenFeaturesPanel && self->on_open_features_) {
                        self->on_open_features_();
                    }
                } else if (wg->kind == WKind::RuleList) {
                    self->close_dropdown_popup();
                    const int rel_y = my - (wg->rc.top - self->scroll_y_) - 1;
                    const int idx   = self->rule_scroll_ + (rel_y / 21);
                    if (idx >= 0 && idx < static_cast<int>(self->staged_rules_.size())) {
                        self->rule_sel_ = idx;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            case WM_LBUTTONUP:
                if (self->sb_dragging_) {
                    self->sb_dragging_ = false;
                    ReleaseCapture();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                // Check if hovering over the Rules list box and it has scrollable rows
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ScreenToClient(hwnd, &pt);
                if (const Widget* wg = self->hit_test(pt.x, pt.y); wg && wg->kind == WKind::RuleList && self->staged_rules_.size() > 4) {
                    const int max_rs = static_cast<int>(self->staged_rules_.size()) - 4;
                    self->rule_scroll_ = std::clamp(self->rule_scroll_ - (delta / 120), 0, max_rs);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                self->scroll_to(self->scroll_y_ - (delta / 3));
                return 0;
            }
            case WM_DESTROY:
                self->close_dropdown_popup();
                self->sync_edits_to_staged();
                self->destroy_backbuffer();
                self->turbo_hwnd_ = nullptr;
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    using CspNewFn         = void*(__fastcall*)(size_t);
    using PWStrCtorAsciiFn = void*(__fastcall*)(void*, const char*);
    using MakeCountedFn    = void*(__fastcall*)(void**, void*);
    using PushCategoryFn   = void(__fastcall*)(void*, BoostSharedPtr*, BoostSharedPtr*, int32_t);
    using GetSelIdxFn      = int32_t(__fastcall*)(void*);
    using FindCtrlByIdFn   = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*, uint32_t);
    using SpDtorFn         = void(__fastcall*)(BoostSharedPtr*);

    CspNewFn          fn_csp_new_            = nullptr;
    PWStrCtorAsciiFn  fn_pwstr_ctor_ascii_   = nullptr;
    MakeCountedFn     fn_make_pwstr_counted_ = nullptr;
    PushCategoryFn    fn_push_category_      = nullptr;
    GetSelIdxFn       fn_get_selected_idx_   = nullptr;
    FindCtrlByIdFn    fn_find_ctrl_by_id_    = nullptr;
    SpDtorFn          fn_sp_dtor_            = nullptr;
    AutoToolSwitcher*         tool_switcher_  = nullptr;
    RunningFileHistoryEngine* history_engine_ = nullptr;
    CommitCallbackFn          on_commit_      = nullptr;

    TurboConfig                     staged_cfg_{};
    std::vector<ToolAssignmentRule> staged_rules_;
    bool                            rules_dirty_ = false;
    std::vector<SubToolEntry>       avail_tools_;
    std::vector<Widget>             widgets_;

    void*    pref_dlg_             = nullptr;
    HWND     dlg_hwnd_             = nullptr;
    HWND     turbo_hwnd_           = nullptr;
    HWND     popup_hwnd_           = nullptr;
    int32_t  turbo_index_          = -1;
    int      content_h_            = 900;
    int      scroll_y_             = 0;
    int      rule_scroll_          = 0;
    int      rule_sel_             = -1;
    WidgetId hover_id_             = kWNone;

    bool     sb_dragging_          = false;
    int      sb_drag_start_y_      = 0;
    int      sb_drag_start_scroll_ = 0;

    // Rule builder dropdown indices
    int dd_rule_name_mode_ = 1;
    int dd_rule_kind_      = 0;
    int dd_rule_color_     = 0;
    int dd_rule_blend_     = 0;
    int dd_rule_toggle_    = 0;
    int dd_rule_tool_      = 0;

    // Open dark dropdown popup state
    WidgetId                  popup_target_ = kWNone;
    std::vector<std::wstring> popup_items_;
    int                       popup_sel_    = -1;
    int                       popup_hover_  = -1;
    int                       popup_scroll_ = 0;

    HBRUSH edit_brush_ = nullptr;
    HFONT  ui_font_    = nullptr;
    HFONT  sub_font_   = nullptr;
    OpenFeaturesPanelFn on_open_features_ = nullptr;

    // Persistent double-buffer surface for flicker-free resize & scroll
    HDC     bb_dc_      = nullptr;
    HBITMAP bb_bmp_     = nullptr;
    HGDIOBJ bb_old_bmp_ = nullptr;
    int     bb_w_       = 0;
    int     bb_h_       = 0;

    // Temporary Preferences dialog subclass (detached on WM_NCDESTROY & modal exit)
    HWND    subclassed_dlg_hwnd_ = nullptr;
    WNDPROC orig_dlg_wndproc_    = nullptr;
    static inline TurboPreferencesUI* s_active_dlg_ui_ = nullptr;
};

} // namespace csp_turbo
