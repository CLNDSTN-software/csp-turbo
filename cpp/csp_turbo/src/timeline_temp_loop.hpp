#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"
#include "bug_report_log.hpp"
#include "csp_theme.hpp"
#include "playback_scrub_turbo.hpp"
#include "redo_recovery_turbo.hpp"
#include "turbo_sounds.hpp"
#include "timeline_gpu/timeline_gpu.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 10 (v3.7.1, Experimental): Temporary Timeline Loop Points
//
// Native-painted, 100% Timeline-attached architecture:
//   - ZERO floating Win32 child HWNDs (button, ruler outline, and frame-range
//     readout are all painted directly inside ScreenBlitOffscreenToHDC,
//     strictly clipped to blit_rc & live vtable-verified PWView rects!).
//   - Crisp outline-only loop bracket on the Timeline ruler (no blue fill wash).
//   - Compact frame-range readout ("Loop 24-48 (25f)") rendered in CSP's
//     Timeline frame data display area right beside the current/start/end frame
//     numbers (PWTimeCodeView / PWTimeLineSettingView).
//   - Last moved IN/OUT range persisted atomically across toggles, hot-reloads,
//     and CSP restarts in csp_turbo_temp_loop.ini.
// ============================================================================

using TimelineRulerDrawFn  = void(__fastcall*)(void* ruler_view, void* gc);
using TimelineLayoutDrawFn = void(__fastcall*)(void* layout_view, void* gc);

// Engine 83 PR 2 (audit P1-6): the Temp Loop bracket and handles as solid device-pixel primitives, shared by the GDI
// overlay (draw_ruler_outline_only) and the GPU over-pass so both place them identically at every DPI scale.
// `ruler_dev` is the ruler view rect in client (device) pixels; frame offsets use CSP's exact FrameToPixelX and
// round_eps scaling (_mm_cvttsd_si32, never an (int) cast). Order and shapes match the pre-PR-2 GDI drawing exactly
// at 100%: top / bottom band edges, then IN bar + cap, then OUT bar + cap. `clip` is the ruler rect.
inline TempLoopPrims temp_loop_prims(const RECT& ruler_dev, int32_t in_f, int32_t out_f, double fw, int32_t sx,
                                     DpiScale s, bool band_hot, bool in_hot, bool out_hot) noexcept {
    TempLoopPrims out{};
    if (!(fw > 0.1) || fw > 1000.0 || out_f <= in_f) return out;
    const RECT rr = ruler_dev;
    if (rr.right <= rr.left + 8 || rr.bottom <= rr.top + 8) return out;
    const int32_t x_in  = rr.left + dpi_round_i(frame_to_px(static_cast<double>(in_f), fw) - sx, s);
    const int32_t x_out = rr.left + dpi_round_i(frame_to_px(static_cast<double>(out_f) + 1.0, fw) - sx, s);
    if (x_out < rr.left - 16 || x_in > rr.right + 16) return out;
    out.clip = rr;
    auto push = [&](LONG l, LONG t, LONG r, LONG b, COLORREF c) noexcept {
        if (r <= l || b <= t || out.n >= 8u) return;
        out.p[out.n++] = SolidPrim{ RECT{ l, t, r, b }, c };
    };
    const int32_t vis_x0 = (std::max)(static_cast<int32_t>(rr.left), x_in);
    const int32_t vis_x1 = (std::min)(static_cast<int32_t>(rr.right), x_out);
    if (vis_x1 > vis_x0) {
        const COLORREF edge_col = band_hot ? RGB(145, 215, 255) : RGB(74, 168, 255);
        const LONG top_h = band_hot ? 3 : 2;
        const LONG bot_h = band_hot ? 2 : 1;
        push(vis_x0, rr.top, vis_x1, (std::min)(rr.bottom, rr.top + top_h), edge_col);
        push(vis_x0, (std::max)(rr.top, rr.bottom - bot_h), vis_x1, rr.bottom, edge_col);
    }
    auto edge_handle = [&](int32_t hx, bool is_in, bool hot) noexcept {
        if (hx < rr.left - 10 || hx > rr.right + 10) return;
        const COLORREF col = hot ? RGB(165, 226, 255) : RGB(74, 168, 255);
        const int32_t line_w = hot ? 3 : 2;
        push(is_in ? hx : (hx - line_w), rr.top, is_in ? (hx + line_w) : hx, rr.bottom, col);
        const int32_t cap_w = hot ? 7 : 6;
        const int32_t cap_h = hot ? 6 : 5;
        push(is_in ? hx : (hx - cap_w), rr.top, is_in ? (hx + cap_w) : hx, (std::min)(rr.bottom, rr.top + cap_h), col);
    };
    edge_handle(x_in, true, in_hot);
    edge_handle(x_out, false, out_hot);
    return out;
}

// Ruler rect (as ConvertToWindow reports it) -> client pixels, using the coordinate model Engine 83 proved from
// CSP's own cache sizes (identity until proven, i.e. the pre-PR-2 behaviour).
inline RECT temp_loop_ruler_device_rect(const RECT& ruler_win, DpiScale s) noexcept {
    return rect_to_device(ruler_win, s, static_cast<CoordModel>(g_tlg_view_coord_model.load(std::memory_order_acquire)));
}

class TimelineTempLoopEngine {
public:
    using PWViewGetWinFn    = BoostSharedPtr*(__fastcall*)(void* view, BoostSharedPtr* out_sp);
    using PWViewLocRectFn   = void(__fastcall*)(void* view, int32_t* out_rect);
    using PWViewConvWinFn   = void(__fastcall*)(void* view, int32_t* out_win_rect, const int32_t* in_local_rect);
    using PWViewIsVisFn     = int32_t(__fastcall*)(void* view);
    using SpDtorFn3         = void(__fastcall*)(BoostSharedPtr* sp);
    using TlEndFrameFn      = double(__fastcall*)(void* tl);
    using GdiAlphaBlendFn     = BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, int, int, BLENDFUNCTION);
    using RawSetClassLongFn   = ULONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
    using ActiveCanvasQueryFn = bool(*)(void*& out_model) noexcept;

    void init(uint8_t* exe_base, PlaybackScrubEngine* scrub_engine) noexcept {
        exe_base_     = exe_base;
        scrub_engine_ = scrub_engine;
        persist_ini_  = (exe_base != nullptr);
        cur_sizewe_   = LoadCursorA(nullptr, IDC_SIZEWE);
        cur_sizeall_  = LoadCursorA(nullptr, IDC_SIZEALL);
        cur_hand_     = LoadCursorA(nullptr, IDC_HAND);

        // Destroy any legacy floating Win32 CspTurboTempLoopBtn HWND from an older generation!
        if (exe_base) {
            cleanup_all_orphan_buttons_in_process();
        }

        if (exe_base) {
            // Resolved via CspSymbolTable (zero hardcoded per-version RVAs!)
            fn_view_get_win_  = g_sym_table.helper_fn<PWViewGetWinFn>("PWView::GetRootView");
            fn_view_loc_rect_ = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
            fn_view_conv_win_ = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");
            fn_view_is_vis_   = g_sym_table.helper_fn<PWViewIsVisFn>("PWView::IsTreeVisible");
            fn_sp_dtor_       = g_sym_table.helper_fn<SpDtorFn3>("SharedPtr::Dtor");
            fn_tl_end_frame_  = g_sym_table.helper_fn<TlEndFrameFn>("PWTimeLine::GetEndFrame");
            p_g_loop_play_    = g_sym_table.global_ptr<int32_t>("g_loop_play");

            vtbl_layout_   = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeLineLayoutView"));
            vtbl_ruler_    = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeControllBarView"));
            vtbl_cmdbar_   = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeLineCommandBarView"));
            vtbl_setting_  = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeLineSettingView"));
            vtbl_ux_set_   = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("URUXTimeLineSettingView"));
            vtbl_timecode_ = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeCodeView"));
        }
        if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
            fn_alpha_blend_ = reinterpret_cast<GdiAlphaBlendFn>(GetProcAddress(gdi, "GdiAlphaBlend"));
        }

        // Restore last moved IN/OUT range persisted across hot-reloads & restarts (live mode only)
        if (persist_ini_) {
            load_saved_range_from_ini();
        }
    }

    void bind_raw_set_class_long_ptr(RawSetClassLongFn fn) noexcept {
        fn_raw_set_class_long_ = fn;
    }

    void bind_active_canvas_query(ActiveCanvasQueryFn fn) noexcept {
        fn_active_canvas_query_ = fn;
    }

    // Purge per-timeline state when a document tab is closed (prevents stale pointers & heap-reuse resurrection).
    void on_canvas_model_destroyed(void* canvas_model) noexcept {
        if (!canvas_model) return;
        void* ctrl = nullptr;
        void* tl   = nullptr;
        resolve_timeline_from_canvas_seh(canvas_model, ctrl, tl);
        purge_slots(canvas_model, ctrl, tl);
    }

    void on_timeline_destroyed(void* tl) noexcept {
        if (!tl) return;
        purge_slots(nullptr, nullptr, tl);
    }

    // Headless test seam: simulate switching active document/timeline tab without live CSP pointers.
    void set_active_timeline_for_test(void* tl, void* ctrl = nullptr, void* cm = nullptr) noexcept {
        sync_active_timeline(tl, ctrl, cm, false);
    }

    // Queried by BOTH iat_SetClassLongPtrW(GCLP_HCURSOR) and iat_SetCursor so CSP's own
    // WM_SETCURSOR/WM_MOUSEMOVE/Wintab never resets the cursor back to IDC_ARROW while hovering
    // our button or loop handles (including first-frame WM_SETCURSOR before WM_MOUSEMOVE!).
    HCURSOR desired_cursor_for_hwnd(HWND hwnd, const POINT* opt_spt = nullptr) const noexcept {
        if (drag_mode_ != kDragNone) {
            HWND host = drag_host_ ? drag_host_ : ruler_host_hwnd_.load(std::memory_order_acquire);
            if (host && (!hwnd || hwnd == host || IsChild(host, hwnd))) {
                return (drag_mode_ == kDragBand) ? cur_sizeall_ : cur_sizewe_;
            }
        }
        const bool has_btn   = btn_valid_.load(std::memory_order_acquire);
        const bool has_ruler = loop_on_.load(std::memory_order_acquire) && ruler_valid_.load(std::memory_order_acquire);
        if (!has_btn && !has_ruler) return nullptr;

        POINT spt{};
        if (opt_spt) spt = *opt_spt;
        else if (!GetCursorPos(&spt)) return nullptr;

        if (screen_tl_valid_.load(std::memory_order_acquire) && !is_screen_pt_near_timeline(spt, 24)) {
            return nullptr;
        }
        if (has_btn) {
            HWND bhost = btn_host_hwnd_.load(std::memory_order_acquire);
            if (bhost && (!hwnd || hwnd == bhost || IsChild(bhost, hwnd)) && is_cursor_on_host(bhost, spt)) {
                POINT cpt = spt;
                if (ScreenToClient(bhost, &cpt) && PtInRect(&btn_rc_, cpt)) {
                    return cur_hand_;
                }
            }
        }
        if (has_ruler) {
            HWND rhost = ruler_host_hwnd_.load(std::memory_order_acquire);
            if (rhost && (!hwnd || hwnd == rhost || IsChild(rhost, hwnd)) && is_cursor_on_host(rhost, spt)) {
                POINT rpt = spt;
                if (ScreenToClient(rhost, &rpt) && PtInRect(&ruler_rect_, rpt)) {
                    if (hover_part_ != kDragNone) {
                        return (hover_part_ == kDragBand) ? cur_sizeall_ : cur_sizewe_;
                    }
                    const DragMode hit = hit_test_ruler_core(rpt.x, rpt.y, drag_band_enabled_.load(std::memory_order_relaxed));
                    if (hit != kDragNone) {
                        return (hit == kDragBand) ? cur_sizeall_ : cur_sizewe_;
                    }
                }
            }
        }
        return nullptr;
    }

    void shutdown() noexcept {
        abort_drag();
        restore_hover_cursor();
        btn_hover_ = false;
        hover_part_ = kDragNone;
        invalidate_all_overlays();
        layout_valid_.store(false, std::memory_order_release);
        ruler_valid_.store(false, std::memory_order_release);
        btn_valid_.store(false, std::memory_order_release);
        frame_data_valid_.store(false, std::memory_order_release);
        cleanup_all_orphan_buttons_in_process();
    }

    void on_settings_changed(bool active) noexcept {
        if (!active) {
            abort_drag();
            restore_hover_cursor();
            btn_hover_          = false;
            hover_part_         = kDragNone;
            btn_click_consumed_ = false;

            const HWND bh = btn_host_hwnd_.load(std::memory_order_acquire);
            const HWND rh = ruler_host_hwnd_.load(std::memory_order_acquire);
            const HWND fh = frame_data_host_hwnd_.load(std::memory_order_acquire);
            const RECT brc = btn_rc_;
            const RECT rrc = ruler_rect_;
            const RECT frc = frame_data_rc_;

            btn_valid_.store(false, std::memory_order_release);
            ruler_valid_.store(false, std::memory_order_release);
            frame_data_valid_.store(false, std::memory_order_release);
            screen_tl_valid_.store(false, std::memory_order_release);

            auto redraw_rect = [](HWND h, const RECT& r) noexcept {
                if (h && IsWindow(h) && r.right > r.left && r.bottom > r.top) {
                    RECT ir = r;
                    InflateRect(&ir, 4, 4);
                    RedrawWindow(h, &ir, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                }
            };
            redraw_rect(bh, brc);
            redraw_rect(rh, rrc);
            redraw_rect(fh, frc);
            return;
        }

        screen_tl_valid_.store(false, std::memory_order_release);
        last_child_scan_ms_ = 0ULL;
        const HWND lh = layout_host_hwnd_.load(std::memory_order_acquire);
        const HWND bh = btn_host_hwnd_.load(std::memory_order_acquire);
        const HWND rh = ruler_host_hwnd_.load(std::memory_order_acquire);
        if (lh && IsWindow(lh)) InvalidateRect(lh, nullptr, FALSE);
        if (bh && bh != lh && IsWindow(bh)) InvalidateRect(bh, nullptr, FALSE);
        if (rh && rh != lh && rh != bh && IsWindow(rh)) InvalidateRect(rh, nullptr, FALSE);
    }

    bool has_visible_overlay_state() const noexcept {
        return btn_valid_.load(std::memory_order_acquire) ||
               ruler_valid_.load(std::memory_order_acquire) ||
               frame_data_valid_.load(std::memory_order_acquire) ||
               btn_hover_ || hover_part_ != kDragNone || drag_mode_ != kDragNone;
    }

    bool is_loop_active(const TurboConfig& cfg, const TurboConfigExt& ext) const noexcept {
        if (!cfg.enabled || !ext.feature_temp_loop) return false;
        void* live_tl = resolve_live_timeline_const();
        if (!live_tl) return false;
        int32_t a = 0, b = 0;
        return lookup_active_range_for_timeline(live_tl, a, b) && (b > a);
    }

    // Query for PlaybackScrubEngine integration (strictly scoped to `tl` when provided!)
    bool query_active_loop_for_timeline(
        void*                 tl,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        int32_t&              out_in,
        int32_t&              out_out,
        uint32_t&             out_scrub_mode
    ) const noexcept {
        if (!cfg.enabled || !ext.feature_temp_loop) return false;
        void* key_tl = tl ? tl : resolve_live_timeline_const();
        if (!key_tl) return false;
        int32_t lo = 0, hi = 0;
        if (!lookup_active_range_for_timeline(key_tl, lo, hi) || hi <= lo) return false;
        out_in         = lo;
        out_out        = hi;
        out_scrub_mode = ext.temp_loop_scrub_mode;
        return true;
    }

    bool query_active_loop(
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        int32_t&              out_in,
        int32_t&              out_out,
        uint32_t&             out_scrub_mode
    ) const noexcept {
        return query_active_loop_for_timeline(nullptr, cfg, ext, out_in, out_out, out_scrub_mode);
    }

    void get_status_text(wchar_t* out_buf, size_t cap) const noexcept {
        if (!out_buf || cap == 0) return;
        void* live_tl = resolve_live_timeline_const();
        int32_t a = 0, b = 0;
        if (!live_tl || !lookup_active_range_for_timeline(live_tl, a, b) || b <= a) {
            wcsncpy_s(out_buf, cap, L"Temp Loop: OFF (click toolbar button or press hotkey)", _TRUNCATE);
            return;
        }
        std::swprintf(out_buf, cap, L"Temp Loop: ON  \x00B7  Frames %d \x2192 %d (%df)",
                      a + 1, b + 1, (b - a + 1));
    }

    void* get_ruler_timeline() const noexcept {
        return ruler_tl_.load(std::memory_order_acquire);
    }

    // Called from PWTimeControllBarView::Draw on CSP's UI thread
    void on_ruler_draw(void* ruler_view, const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        if (!ruler_view) return;
        ruler_view_.store(ruler_view, std::memory_order_release);
        update_ruler_metrics_seh(ruler_view, true);
        refresh_live_geometry(cfg, ext, false);
    }

    // Called from PWTimeLineLayoutView::Draw on CSP's UI thread
    void on_layout_draw(void* layout_view, const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        if (!layout_view) return;
        layout_view_.store(layout_view, std::memory_order_release);
        sync_from_live_context(true);
        // v3.8.7: Never force two 256-384 node SEH view-tree walks on every Timeline pan frame!
        // refresh_live_geometry() already rescans immediately whenever layout_rect_/ruler_rect_
        // changes, btn_valid_ is false, or 1000ms has elapsed.
        refresh_live_geometry(cfg, ext, false);
    }

    // Non-destructive scoped override for PWTimeLinePlayer::Start & OnTimerTick!
    struct SavedPlayerLoopState {
        bool    applied       = false;
        void*   player        = nullptr;
        uint8_t orig_use      = 0;
        double  orig_start    = 0.0;
        double  orig_end      = 0.0;
        int32_t orig_glb_loop = 0;
        bool    restored_glb  = false;
    };

    SavedPlayerLoopState begin_player_override(
        void*                 player,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext
    ) const noexcept {
        SavedPlayerLoopState st{};
        if (!player || !cfg.enabled || !ext.feature_temp_loop) return st;

        void*   player_tl  = nullptr;
        bool    has_bounds = false;
        int32_t tl_start   = 0;
        int32_t tl_end     = 0;
        if (!read_player_timeline_and_bounds_seh(player, player_tl, has_bounds, tl_start, tl_end) || !player_tl) {
            return st;
        }

        int32_t lo = 0, hi = 0;
        if (!lookup_active_range_for_timeline(player_tl, lo, hi) || hi <= lo) {
            return st;
        }
        if (has_bounds) {
            if (tl_end <= tl_start) return st;
            lo = std::clamp(lo, tl_start, std::max(tl_start, tl_end - 1));
            hi = std::clamp(hi, lo + 1, tl_end);
            if (hi <= lo) return st;
        }
        return apply_player_override_seh(player, lo, hi);
    }

    void end_player_override(const SavedPlayerLoopState& st) const noexcept {
        if (!st.applied || !st.player) return;
        __try {
            auto* p = reinterpret_cast<uint8_t*>(st.player);
            *(p + g_csp_structs.tl_player_use_range)                            = st.orig_use;
            *reinterpret_cast<double*>(p + g_csp_structs.tl_player_range_start) = st.orig_start;
            *reinterpret_cast<double*>(p + g_csp_structs.tl_player_range_end)   = st.orig_end;
            if (st.restored_glb && p_g_loop_play_) {
                *p_g_loop_play_ = st.orig_glb_loop;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool is_dragging() const noexcept {
        return drag_mode_ != kDragNone;
    }

    bool has_screen_timeline_rect() const noexcept {
        return screen_tl_valid_.load(std::memory_order_acquire);
    }

    bool get_layout_rect(RECT& out, HWND expected_host = nullptr) const noexcept {
        if (!layout_valid_.load(std::memory_order_acquire)) {
            return false;
        }
        if (expected_host != nullptr &&
            layout_host_hwnd_.load(std::memory_order_acquire) != expected_host) {
            return false;
        }
        if (layout_rect_.right > layout_rect_.left && layout_rect_.bottom > layout_rect_.top) {
            out = layout_rect_;
            return true;
        }
        return false;
    }

    void invalidate_screen_rect() noexcept {
        screen_tl_valid_.store(false, std::memory_order_release);
    }

    void on_workspace_applied() noexcept {
        abort_drag();
        restore_hover_cursor();
        btn_hover_ = false;
        hover_part_ = kDragNone;
        invalidate_all_overlays();
        layout_valid_.store(false, std::memory_order_release);
        ruler_valid_.store(false, std::memory_order_release);
        btn_valid_.store(false, std::memory_order_release);
        screen_tl_valid_.store(false, std::memory_order_release);
    }

    // 0-syscall screen-space proximity test using MSG::pt (works for main_hwnd AND child canvas HWNDs!)
    bool is_screen_pt_near_timeline(POINT spt, int32_t pad = 32) const noexcept {
        if (!screen_tl_valid_.load(std::memory_order_acquire)) return true;
        return spt.x >= (screen_tl_rc_.left - pad) && spt.x <= (screen_tl_rc_.right + pad) &&
               spt.y >= (screen_tl_rc_.top  - pad) && spt.y <= (screen_tl_rc_.bottom + pad);
    }

    void toggle_temp_loop(const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        sync_from_live_context(false);
        void* tl   = active_tl_.load(std::memory_order_acquire);
        void* ctrl = active_ctrl_.load(std::memory_order_acquire);
        void* cm   = active_cm_.load(std::memory_order_acquire);
        if (!cfg.enabled || !ext.feature_temp_loop || !tl) {
            abort_drag();
            restore_hover_cursor();
            loop_on_.store(false, std::memory_order_release);
            if (tl) {
                upsert_slot_state(tl, ctrl, cm, false,
                                  in_frame_.load(std::memory_order_relaxed),
                                  out_frame_.load(std::memory_order_relaxed), false);
            }
            invalidate_all_overlays();
            return;
        }

        bool    slot_active    = false;
        int32_t slot_in        = 0;
        int32_t slot_out       = 24;
        bool    slot_has_range = false;
        lookup_slot_for_timeline(tl, slot_active, slot_in, slot_out, slot_has_range);

        const bool next_on = !slot_active;
        if (next_on) {
            int32_t tl_start = 0, tl_end = 47, cur_f = 0;
            double fps = 24.0;
            read_current_timeline_bounds(tl_start, tl_end, cur_f, fps);

            const bool use_existing = (ext.temp_loop_init_mode == 0) && (slot_has_range || has_saved_range_);
            int32_t lo = 0, hi = 0;
            if (!use_existing) {
                const int32_t rad = static_cast<int32_t>(std::clamp<uint32_t>(ext.temp_loop_default_radius, 2u, 240u));
                lo = std::max(tl_start, cur_f - rad);
                hi = std::min(tl_end,   cur_f + rad);
                if (hi <= lo) {
                    lo = tl_start;
                    hi = std::max(tl_start + 1, tl_end);
                }
                has_saved_range_ = true;
                global_saved_in_ = lo;
                global_saved_out_ = hi;
                save_saved_range_to_ini(lo, hi);
            } else {
                const int32_t seed_in  = slot_has_range ? slot_in  : global_saved_in_;
                const int32_t seed_out = slot_has_range ? slot_out : global_saved_out_;
                lo = std::clamp(seed_in,  tl_start, std::max(tl_start, tl_end - 1));
                hi = std::clamp(seed_out, lo + 1,   std::max(lo + 1,   tl_end));
            }
            in_frame_.store(lo, std::memory_order_relaxed);
            out_frame_.store(hi, std::memory_order_relaxed);
            upsert_slot_state(tl, ctrl, cm, true, lo, hi, true);
            loop_on_.store(true, std::memory_order_release);
        } else {
            abort_drag();
            restore_hover_cursor();
            upsert_slot_state(tl, ctrl, cm, false,
                              in_frame_.load(std::memory_order_relaxed),
                              out_frame_.load(std::memory_order_relaxed), slot_has_range);
            loop_on_.store(false, std::memory_order_release);
        }

        invalidate_all_overlays();
        if (ext.tool_sounds_enabled) {
            play_turbo_sound_async(next_on ? TurboSoundId::TempLoopOn : TurboSoundId::TempLoopOff);
        }
    }

    // Explicit Action+ control: mode 0 = around_playhead (+/- radius), mode 1 = cel_range (or radius), mode 2 = clear
    bool apply_action_mode(int mode, int radius_frames, const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        if (!cfg.enabled || !ext.feature_temp_loop) return false;
        sync_from_live_context(false);
        void* tl   = active_tl_.load(std::memory_order_acquire);
        void* ctrl = active_ctrl_.load(std::memory_order_acquire);
        void* cm   = active_cm_.load(std::memory_order_acquire);
        if (mode == 2) {
            abort_drag();
            restore_hover_cursor();
            if (tl) {
                upsert_slot_state(tl, ctrl, cm, false,
                                  in_frame_.load(std::memory_order_relaxed),
                                  out_frame_.load(std::memory_order_relaxed), false);
            }
            loop_on_.store(false, std::memory_order_release);
            invalidate_all_overlays();
            return true;
        }
        if (!tl) return false;
        int32_t tl_start = 0, tl_end = 47, cur_f = 0;
        double fps = 24.0;
        read_current_timeline_bounds(tl_start, tl_end, cur_f, fps);
        const int32_t rad = std::clamp<int32_t>(radius_frames > 0 ? radius_frames : static_cast<int32_t>(ext.temp_loop_default_radius), 1, 240);
        int32_t lo = std::max(tl_start, cur_f - rad);
        int32_t hi = std::min(tl_end,   cur_f + rad);
        if (mode == 1 && scrub_engine_) {
            std::vector<int32_t> stops;
            scrub_engine_->collect_cel_stops_for_snap(tl_start, tl_end, fps, stops);
            if (stops.size() >= 2) {
                int32_t prev_s = tl_start, next_s = tl_end;
                for (int32_t s : stops) {
                    if (s <= cur_f) prev_s = s;
                    if (s > cur_f) { next_s = s; break; }
                }
                lo = std::max(tl_start, prev_s);
                hi = std::min(tl_end, std::max(lo + 1, next_s));
            }
        }
        if (hi <= lo) {
            lo = tl_start;
            hi = std::max(tl_start + 1, tl_end);
        }
        in_frame_.store(lo, std::memory_order_relaxed);
        out_frame_.store(hi, std::memory_order_relaxed);
        has_saved_range_ = true;
        global_saved_in_ = lo;
        global_saved_out_ = hi;
        save_saved_range_to_ini(lo, hi);
        upsert_slot_state(tl, ctrl, cm, true, lo, hi, true);
        loop_on_.store(true, std::memory_order_release);
        invalidate_all_overlays();
        return true;
    }

    // Intercept configured toggle hotkey, native Timeline toolbar button hover/click,
    // and mouse drag on IN/OUT handles & top loop outline bar!
    bool handle_pretranslate_msg(MSG* msg, const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        if (!msg || !cfg.enabled || !ext.feature_temp_loop ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::TempLoop)) {
            abort_drag();
            if (btn_hover_ || hover_part_ != kDragNone) {
                btn_hover_ = false;
                hover_part_ = kDragNone;
                restore_hover_cursor();
                invalidate_all_overlays();
            }
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::TempLoop, "temp_loop_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, cfg, ext);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(MSG* msg, const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {

        const UINT m = msg->message;

        // 1. Optional toggle hotkey (default Ctrl+Alt+L)
        if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && ((msg->lParam & (1LL << 30)) == 0)) {
            if (ext.temp_loop_hotkey[0] != L'\0') {
                const ParsedRedoHotkey hk = parse_redo_hotkey(ext.temp_loop_hotkey);
                if (static_cast<uint32_t>(msg->wParam) == hk.vk) {
                    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
                    const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
                    if (ctrl == hk.ctrl && shift == hk.shift && alt == hk.alt) {
                        toggle_temp_loop(cfg, ext);
                        return true;
                    }
                }
            }
        }

        drag_band_enabled_.store(ext.temp_loop_drag_band != 0, std::memory_order_relaxed);

        // 2. Active handle / band drag (takes priority while dragging)
        if (drag_mode_ != kDragNone) {
            HWND host = drag_host_ ? drag_host_ : ruler_host_hwnd_.load(std::memory_order_acquire);
            if (!host || !IsWindow(host) || !loop_on_.load(std::memory_order_acquire)) {
                abort_drag();
                restore_hover_cursor();
                return false;
            }
            if (m == WM_MOUSEMOVE || m == 0x0245u /*WM_POINTERUPDATE*/ || m == 0x7FF0u /*WT_PACKET*/) {
                if (m == WM_MOUSEMOVE && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                    end_drag(false);
                    restore_hover_cursor();
                    return false;
                }
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(host, &pt);
                update_drag_from_client_x(pt.x, ext);
                HCURSOR want = (drag_mode_ == kDragBand) ? cur_sizeall_ : cur_sizewe_;
                apply_hover_cursor(host, want);
                if (want && GetCursor() != want) SetCursor(want);
                return true;
            }
            if (m == WM_LBUTTONUP || m == 0x0247u /*WM_POINTERUP*/ || m == WM_CAPTURECHANGED) {
                end_drag(false);
                restore_hover_cursor();
                return (m == WM_LBUTTONUP || m == 0x0247u);
            }
            if (m == WM_RBUTTONDOWN || ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && msg->wParam == VK_ESCAPE)) {
                end_drag(true /* cancel & revert */);
                restore_hover_cursor();
                return true;
            }
            return false;
        }

        if (m == WM_LBUTTONUP || m == 0x0247u /*WM_POINTERUP*/) {
            if (btn_click_consumed_) {
                btn_click_consumed_ = false;
                return true;
            }
            return false;
        }

        if (m == WM_MOUSELEAVE) {
            bool changed = false;
            if (btn_hover_) {
                btn_hover_ = false;
                changed = true;
            }
            if (hover_part_ != kDragNone) {
                hover_part_ = kDragNone;
                changed = true;
            }
            if (changed) {
                restore_hover_cursor();
                invalidate_all_overlays();
            }
            return false;
        }

        const bool is_wintab_pkt = (m == 0x7FF0u /*WT_PACKET*/);
        const bool is_move = (m == WM_MOUSEMOVE || m == 0x0245u /*WM_POINTERUPDATE*/ || is_wintab_pkt);
        const bool is_down = (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == 0x0246u /*WM_POINTERDOWN*/);
        if (!is_move && !is_down) {
            return false;
        }
        // v3.7.6 / v3.8.7: Zero hover/geometry/WindowFromPoint overhead while panning, zooming, or drawing!
        // Covers BOTH WM_MOUSEMOVE AND Wintab WT_PACKET / WM_POINTERUPDATE during Space/MMB/button drags.
        if (m == WM_MOUSEMOVE && (msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) != 0) {
            return false;
        }
        if (is_move &&
            (((GetKeyState(VK_SPACE) | GetKeyState(VK_MBUTTON)) & 0x8000) != 0 ||
             (m != WM_MOUSEMOVE && (GetKeyState(VK_LBUTTON) & 0x8000) != 0))) {
            return false;
        }

        // v3.7.33: 0-syscall screen-space fast reject for BOTH main_hwnd AND child canvas HWNDs
        // (eliminates 100% of live-measured NtUserWindowFromPoint + GetCursorPos + IsChild storms
        //  during canvas pen/mouse hover and brush strokes!).
        const bool have_msg_pt = (msg->pt.x != 0 || msg->pt.y != 0);
        if (screen_tl_valid_.load(std::memory_order_acquire) && have_msg_pt &&
            !is_screen_pt_near_timeline(msg->pt, is_wintab_pkt ? 48 : 32)) {
            if (btn_hover_ || hover_part_ != kDragNone) {
                btn_hover_ = false;
                hover_part_ = kDragNone;
                restore_hover_cursor();
                invalidate_all_overlays();
            }
            return false;
        }

        // Refresh live geometry when mouse/stylus is on a Timeline host (or bootstrap once if uncached!)
        HWND bhost = btn_host_hwnd_.load(std::memory_order_acquire);
        HWND rhost = ruler_host_hwnd_.load(std::memory_order_acquire);
        if (!bhost && !rhost) {
            const uint64_t now_boot = GetTickCount64();
            if ((now_boot - last_boot_probe_ms_) >= 250ULL) {
                last_boot_probe_ms_ = now_boot;
                refresh_live_geometry(cfg, ext, false);
                bhost = btn_host_hwnd_.load(std::memory_order_acquire);
                rhost = ruler_host_hwnd_.load(std::memory_order_acquire);
            }
        }
        // Note: Wintab WT_PACKET (0x7FF0) is posted to CSP's main frame HWND even for floating palettes,
        // so bypass msg->hwnd matching for is_wintab_pkt and rely on WindowFromPoint(spt) below!
        const bool on_btn_win   = (bhost && (is_wintab_pkt || msg->hwnd == bhost || (IsWindow(bhost) && IsChild(bhost, msg->hwnd))));
        const bool on_ruler_win = (rhost && (is_wintab_pkt || msg->hwnd == rhost || (IsWindow(rhost) && IsChild(rhost, msg->hwnd))));
        if (!on_btn_win && !on_ruler_win) {
            if (btn_hover_ || hover_part_ != kDragNone) {
                btn_hover_ = false;
                hover_part_ = kDragNone;
                restore_hover_cursor();
                invalidate_all_overlays();
            }
            return false;
        }

        // Fallback client-space reject before screen_tl_rc_ is populated
        if (m == WM_MOUSEMOVE && (msg->hwnd == bhost || msg->hwnd == rhost)) {
            const int32_t mx = static_cast<int32_t>(static_cast<int16_t>(LOWORD(msg->lParam)));
            const int32_t my = static_cast<int32_t>(static_cast<int16_t>(HIWORD(msg->lParam)));
            if (has_any_cached_timeline_rect(msg->hwnd) && !is_point_near_cached_timeline(msg->hwnd, mx, my, 32)) {
                if (btn_hover_ || hover_part_ != kDragNone) {
                    btn_hover_ = false;
                    hover_part_ = kDragNone;
                    restore_hover_cursor();
                    invalidate_all_overlays();
                }
                return false;
            }
        }

        refresh_live_geometry(cfg, ext, false);
        bhost = btn_host_hwnd_.load(std::memory_order_acquire);
        rhost = ruler_host_hwnd_.load(std::memory_order_acquire);

        POINT spt{};
        if (!GetCursorPos(&spt)) spt = msg->pt;

        // 3. Native Timeline-attached Toggle Button hover & click (runs even when Temp Loop is OFF!)
        if (btn_valid_.load(std::memory_order_acquire) && bhost && IsWindow(bhost) &&
            (is_wintab_pkt || msg->hwnd == bhost || IsChild(bhost, msg->hwnd)) &&
            is_cursor_on_host(bhost, spt)) {
            POINT cpt = spt;
            ScreenToClient(bhost, &cpt);
            if (PtInRect(&btn_rc_, cpt)) {
                if (hover_part_ != kDragNone) {
                    hover_part_ = kDragNone;
                    invalidate_ruler();
                }
                if (is_move) {
                    if (!btn_hover_) {
                        btn_hover_ = true;
                        invalidate_button();
                    }
                    if (cur_hand_) {
                        apply_hover_cursor(is_wintab_pkt ? bhost : msg->hwnd, cur_hand_);
                        if (GetCursor() != cur_hand_) SetCursor(cur_hand_);
                    }
                    return true;
                }
                if (is_down) {
                    const uint64_t now_t = GetTickCount64();
                    btn_click_consumed_ = true;
                    if (m != WM_LBUTTONDOWN || (now_t - last_btn_toggle_ms_) >= 40ULL) {
                        last_btn_toggle_ms_ = now_t;
                        toggle_temp_loop(cfg, ext);
                    }
                    return true;
                }
            }
        }

        if (btn_hover_) {
            btn_hover_ = false;
            invalidate_button();
            if (hover_part_ == kDragNone) {
                restore_hover_cursor();
            }
        }

        // 4. Ruler handle / outline band hover & drag (only when Temp Loop is ON)
        if (!loop_on_.load(std::memory_order_acquire) || !ruler_valid_.load(std::memory_order_acquire) ||
            !rhost || !IsWindow(rhost) || !(is_wintab_pkt || msg->hwnd == rhost || IsChild(rhost, msg->hwnd)) ||
            !is_cursor_on_host(rhost, spt)) {
            if (hover_part_ != kDragNone) {
                hover_part_ = kDragNone;
                restore_hover_cursor();
                invalidate_ruler();
            }
            return false;
        }

        POINT rpt = spt;
        ScreenToClient(rhost, &rpt);
        if (!PtInRect(&ruler_rect_, rpt)) {
            if (hover_part_ != kDragNone) {
                hover_part_ = kDragNone;
                restore_hover_cursor();
                invalidate_ruler();
            }
            return false;
        }

        if (void* rv = ruler_view_.load(std::memory_order_acquire)) {
            update_ruler_metrics_seh(rv, true);
        }
        if (!loop_on_.load(std::memory_order_acquire)) {
            if (hover_part_ != kDragNone) {
                hover_part_ = kDragNone;
                restore_hover_cursor();
                invalidate_ruler();
            }
            return false;
        }

        const DragMode hit = hit_test_ruler(rpt.x, rpt.y, ext);
        if (is_move) {
            if (hit != hover_part_) {
                hover_part_ = hit;
                invalidate_ruler();
            }
            if (hit != kDragNone) {
                HCURSOR want = (hit == kDragBand) ? cur_sizeall_ : cur_sizewe_;
                apply_hover_cursor(is_wintab_pkt ? rhost : msg->hwnd, want);
                if (want && GetCursor() != want) SetCursor(want);
                return true;
            }
            restore_hover_cursor();
            return false;
        }

        if ((m == WM_LBUTTONDOWN || m == 0x0246u /*WM_POINTERDOWN*/) && hit != kDragNone) {
            drag_mode_     = hit;
            drag_host_     = rhost;
            drag_start_x_  = rpt.x;
            drag_orig_in_  = in_frame_.load(std::memory_order_relaxed);
            drag_orig_out_ = out_frame_.load(std::memory_order_relaxed);
            read_current_timeline_bounds(drag_tl_start_, drag_tl_end_, drag_tl_cur_, drag_tl_fps_);
            drag_cel_stops_.clear();
            if (scrub_engine_ && (ext.temp_loop_snap_mode == 0 || ext.temp_loop_snap_mode == 1)) {
                scrub_engine_->collect_cel_stops_for_snap(drag_tl_start_, drag_tl_end_, drag_tl_fps_, drag_cel_stops_);
            }
            SetCapture(rhost);
            HCURSOR want = (hit == kDragBand) ? cur_sizeall_ : cur_sizewe_;
            apply_hover_cursor(rhost, want);
            if (want && GetCursor() != want) SetCursor(want);
            invalidate_all_overlays();
            return true;
        }

        return false;
    }

    // Native paint pass invoked from ScreenBlitOffscreenToHDC:
    bool needs_overlay_in_rect(
        HWND                  blit_hwnd,
        const RECT*           blit_rc,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext
    ) const noexcept {
        if (!blit_hwnd || !cfg.enabled || !ext.feature_temp_loop) return false;
        HWND lh = layout_host_hwnd_.load(std::memory_order_acquire);
        HWND rh = ruler_host_hwnd_.load(std::memory_order_acquire);
        HWND bh = btn_host_hwnd_.load(std::memory_order_acquire);
        if (blit_hwnd != lh && blit_hwnd != rh && blit_hwnd != bh) return false;
        if (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top) {
            // Fast zero-GetDC reject when Temp Loop is OFF: ONLY the tiny command-bar [⇄] button
            // is drawn, so timeline track/ruler pans never trigger IDXGISurface1::GetDC GPU flushes!
            if (!is_loop_active(cfg, ext)) {
                if (btn_valid_.load(std::memory_order_acquire) && blit_hwnd == bh) {
                    RECT hit{};
                    return IntersectRect(&hit, blit_rc, &btn_rc_) != FALSE;
                }
                return false;
            }
            if (has_any_cached_timeline_rect(blit_hwnd) &&
                !is_rect_near_cached_timeline(blit_hwnd, *blit_rc, 24)) {
                return false;
            }
        }
        return true;
    }

    //   1. Timeline-attached [⇄] toggle button inside PWTimeLineCommandBarView
    //   2. Outline-only IN/OUT loop bracket inside PWTimeControllBarView (NO blue fill wash!)
    //   3. Compact frame-range readout inside CSP's Timeline frame data display area (beside 76 / 1 / 144)
    // Every pass is strictly clipped to Intersect(blit_rc, view_rect) with live PWView coords!
    void draw_ruler_overlay(
        HDC                   hdc,
        HWND                  blit_hwnd,
        const RECT*           blit_rc,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext
    ) noexcept {
        if (!hdc || !blit_hwnd || !cfg.enabled || !ext.feature_temp_loop) return;

        // Ultra-fast rejection when blitting any non-Timeline window (floating palette, dialog, etc.)
        HWND lh = layout_host_hwnd_.load(std::memory_order_acquire);
        HWND rh = ruler_host_hwnd_.load(std::memory_order_acquire);
        HWND bh = btn_host_hwnd_.load(std::memory_order_acquire);
        if (blit_hwnd != lh && blit_hwnd != rh && blit_hwnd != bh) {
            return;
        }

        // v3.7.27: Ultra-fast 0-syscall spatial reject on canvas brush-dab blits inside main_hwnd!
        // When Timeline is docked in main_hwnd, canvas blits do NOT overlap Timeline bounds -> skip
        // refresh_live_geometry() + 1,000-node PWView walks completely! (Full-window workspace/resize
        // blits overlap Timeline bounds and refresh live geometry immediately.)
        if (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top &&
            has_any_cached_timeline_rect(blit_hwnd) &&
            !is_rect_near_cached_timeline(blit_hwnd, *blit_rc, 24)) {
            return;
        }

        // Sync active document/timeline BEFORE Pass 1 so the toggle button, bracket, and readout
        // reflect a newly selected tab immediately on the very first paint!
        sync_from_live_context(false);

        // Refresh live PWView coordinates on this paint frame so button, outline, and frame-range
        // readout track Timeline moves/resizes/docks/undocks/collapses with ZERO lag!
        refresh_live_geometry(cfg, ext, false);

        RECT eff_blit{};
        if (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top) {
            eff_blit = *blit_rc;
        } else {
            GetClientRect(blit_hwnd, &eff_blit);
        }
        if (eff_blit.right <= eff_blit.left || eff_blit.bottom <= eff_blit.top) return;

        // --------------------------------------------------------------------
        // Pass 1: Native Timeline-attached Toggle Button ([⇄])
        // --------------------------------------------------------------------
        if (btn_valid_.load(std::memory_order_acquire) &&
            blit_hwnd == btn_host_hwnd_.load(std::memory_order_acquire)) {
            RECT btn_clip{};
            if (IntersectRect(&btn_clip, &eff_blit, &btn_clip_rc_)) {
                RECT btn_hit{};
                if (IntersectRect(&btn_hit, &btn_clip, &btn_rc_)) {
                    draw_native_toggle_button(hdc, btn_clip, cfg, ext);
                }
            }
        }

        if (!is_loop_active(cfg, ext)) return;

        const int32_t in_f  = in_frame_.load(std::memory_order_relaxed);
        const int32_t out_f = out_frame_.load(std::memory_order_relaxed);
        if (out_f <= in_f) return;

        // --------------------------------------------------------------------
        // Pass 2: Outline-only Loop Bracket inside Timeline Ruler (NO blue fill!)
        // --------------------------------------------------------------------
        if (ruler_valid_.load(std::memory_order_acquire) &&
            blit_hwnd == ruler_host_hwnd_.load(std::memory_order_acquire)) {
            RECT ruler_clip{};
            if (IntersectRect(&ruler_clip, &eff_blit, &ruler_rect_)) {
                draw_ruler_outline_only(hdc, ruler_clip, in_f, out_f);
            }
        }

        // --------------------------------------------------------------------
        // Pass 3: Compact Frame Range Text in Timeline Frame Data Display Area
        // --------------------------------------------------------------------
        if (frame_data_valid_.load(std::memory_order_acquire) &&
            blit_hwnd == frame_data_host_hwnd_.load(std::memory_order_acquire)) {
            RECT fd_clip{};
            if (IntersectRect(&fd_clip, &eff_blit, &frame_data_rc_)) {
                draw_frame_data_range_text(hdc, fd_clip, in_f, out_f);
            }
        }
    }

private:
    enum DragMode : uint8_t {
        kDragNone = 0,
        kDragIn   = 1,
        kDragOut  = 2,
        kDragBand = 3,
    };

    static const wchar_t* state_ini_path() noexcept { return paths::temp_loop_ini_path(); }

    void load_saved_range_from_ini() noexcept {
        const wchar_t* ini = state_ini_path();
        const UINT has = GetPrivateProfileIntW(L"temp_loop", L"has_range", 0, ini);
        if (has == 0) return;
        const int in_f  = static_cast<int>(GetPrivateProfileIntW(L"temp_loop", L"in_frame",  -1, ini));
        const int out_f = static_cast<int>(GetPrivateProfileIntW(L"temp_loop", L"out_frame", -1, ini));
        if (in_f >= 0 && out_f > in_f && out_f <= 1000000) {
            global_saved_in_  = in_f;
            global_saved_out_ = out_f;
            has_saved_range_  = true;
        }
    }

    void save_saved_range_to_ini(int32_t lo, int32_t hi) const noexcept {
        if (!persist_ini_ || hi <= lo || lo < 0) return;
        const wchar_t* ini = state_ini_path();
        wchar_t tmp_path[MAX_PATH]{};
        std::swprintf(tmp_path, MAX_PATH, L"%ls.tmp", ini);
        char body[128]{};
        const int n = std::snprintf(
            body, sizeof(body),
            "[temp_loop]\r\nhas_range=1\r\nin_frame=%d\r\nout_frame=%d\r\n",
            static_cast<int>(lo), static_cast<int>(hi)
        );
        if (n <= 0) return;
        HANDLE h = CreateFileW(tmp_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD written = 0;
        const BOOL ok = WriteFile(h, body, static_cast<DWORD>(n), &written, nullptr);
        CloseHandle(h);
        if (ok && written == static_cast<DWORD>(n)) {
            MoveFileExW(tmp_path, ini, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        } else {
            DeleteFileW(tmp_path);
        }
    }

    static bool is_cursor_on_host(HWND host, POINT screen_pt) noexcept {
        if (!host || !IsWindow(host)) return false;
        HWND top = WindowFromPoint(screen_pt);
        return (top != nullptr) && (top == host || IsChild(host, top));
    }

    static inline int32_t frame_to_local_x(double frame, double frame_width, int32_t scroll_x) noexcept {
        if (frame_width <= 0.0) return -scroll_x;
        return frame_to_px(frame, frame_width) - scroll_x;   // bit-exact 0x302A570, cvttsd2si (no UB on NaN)
    }

    static inline int32_t local_x_to_frame(int32_t local_x, double frame_width, int32_t scroll_x, bool round_nearest) noexcept {
        if (frame_width <= 0.0) return 0;
        const double f = static_cast<double>(local_x + scroll_x) / frame_width;
        const double r = round_nearest ? ((f < 0.0) ? (f - 0.50000001) : (f + 0.50000001))
                                       : ((f < 0.0) ? (f - 0.99999999) : (f + 1e-8));
        return _mm_cvttsd_si32(_mm_set_sd(r));   // P2-10: NaN / overflow -> INT32_MIN, never UB
    }

    void draw_translucent_rect(HDC hdc, int x, int y, int w, int h, COLORREF col, uint8_t alpha) const noexcept {
        if (w <= 0 || h <= 0 || !fn_alpha_blend_) return;
        HDC mem = CreateCompatibleDC(hdc);
        if (!mem) return;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = 1;
        bmi.bmiHeader.biHeight      = -1;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        uint32_t* px = nullptr;
        HBITMAP bmp = CreateDIBSection(mem, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&px), nullptr, 0);
        if (bmp && px) {
            const uint32_t a = alpha;
            const uint32_t r = (static_cast<uint32_t>(GetRValue(col)) * a) / 255u;
            const uint32_t g = (static_cast<uint32_t>(GetGValue(col)) * a) / 255u;
            const uint32_t b = (static_cast<uint32_t>(GetBValue(col)) * a) / 255u;
            *px = (a << 24) | (r << 16) | (g << 8) | b;
            HGDIOBJ old = SelectObject(mem, bmp);
            BLENDFUNCTION bf{};
            bf.BlendOp             = AC_SRC_OVER;
            bf.SourceConstantAlpha = 255;
            bf.AlphaFormat         = AC_SRC_ALPHA;
            fn_alpha_blend_(hdc, x, y, w, h, mem, 0, 0, 1, 1, bf);
            SelectObject(mem, old);
        }
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);
    }

    void draw_native_toggle_button(
        HDC                   hdc,
        const RECT&           clip_rc,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext
    ) const noexcept {
        const int saved = SaveDC(hdc);
        if (!saved) return;
        IntersectClipRect(hdc, clip_rc.left, clip_rc.top, clip_rc.right, clip_rc.bottom);

        const RECT rc = btn_rc_;
        const int x0 = rc.left;
        const int y0 = rc.top;
        const int w  = rc.right - rc.left;
        const int h  = rc.bottom - rc.top;
        if (w >= 14 && h >= 14) {
            const bool on  = is_loop_active(cfg, ext);
            const bool hov = btn_hover_;
            const CspThemePalette theme = query_csp_theme(exe_base_);

            // When OFF & unhovered: NO background fill — draws directly over CSP's actual toolbar!
            if (on) {
                const COLORREF fill_col = hov ? theme.accent_hover : theme.accent;
                HBRUSH bg_br = CreateSolidBrush(fill_col);
                HPEN   bg_pn = CreatePen(PS_SOLID, 1, fill_col);
                HGDIOBJ ob = SelectObject(hdc, bg_br);
                HGDIOBJ op = SelectObject(hdc, bg_pn);
                RoundRect(hdc, x0 + 1, y0 + 1, rc.right - 1, rc.bottom - 1, 4, 4);
                SelectObject(hdc, ob);
                SelectObject(hdc, op);
                DeleteObject(bg_br);
                DeleteObject(bg_pn);
            } else if (hov) {
                draw_translucent_rect(hdc, x0 + 1, y0 + 1, w - 2, h - 2,
                                      theme.is_dark ? RGB(255, 255, 255) : RGB(0, 0, 0),
                                      theme.is_dark ? 32 : 24);
            }

            // Crisp monochrome vector icon matching CSP's native command bar icons:
            // Left '[' and Right ']' loop-point brackets + twin loop arrows inside!
            const COLORREF ico_col = on
                ? theme.accent_text
                : (hov ? theme.text : (theme.is_dark ? RGB(0xB8, 0xB8, 0xB8) : RGB(0x3A, 0x3A, 0x3A)));
            HPEN ico_pn = CreatePen(PS_SOLID, 1, ico_col);
            HGDIOBJ old_pn = SelectObject(hdc, ico_pn);

            const int cx = x0 + w / 2;
            const int cy = y0 + h / 2;

            const int lx = cx - 8;
            const int rx = cx + 7;
            const int yt = cy - 6;
            const int yb = cy + 6;
            // Left loop bracket '['
            MoveToEx(hdc, lx + 2, yt, nullptr); LineTo(hdc, lx, yt); LineTo(hdc, lx, yb); LineTo(hdc, lx + 3, yb);
            MoveToEx(hdc, lx + 1, yt, nullptr); LineTo(hdc, lx + 1, yb + 1);

            // Right loop bracket ']'
            MoveToEx(hdc, rx - 2, yt, nullptr); LineTo(hdc, rx, yt); LineTo(hdc, rx, yb); LineTo(hdc, rx - 3, yb);
            MoveToEx(hdc, rx - 1, yt, nullptr); LineTo(hdc, rx - 1, yb + 1);

            // Top right-pointing loop arrow
            const int ax0 = cx - 4;
            const int ax1 = cx + 4;
            const int ay_top = cy - 3;
            const int ay_bot = cy + 3;
            MoveToEx(hdc, ax0, ay_top + 2, nullptr);
            LineTo(hdc, ax0, ay_top);
            LineTo(hdc, ax1, ay_top);
            MoveToEx(hdc, ax1 - 2, ay_top - 2, nullptr); LineTo(hdc, ax1, ay_top); LineTo(hdc, ax1 - 3, ay_top + 3);

            // Bottom left-pointing loop arrow
            MoveToEx(hdc, ax1, ay_bot - 2, nullptr);
            LineTo(hdc, ax1, ay_bot);
            LineTo(hdc, ax0, ay_bot);
            MoveToEx(hdc, ax0 + 2, ay_bot - 2, nullptr); LineTo(hdc, ax0, ay_bot); LineTo(hdc, ax0 + 3, ay_bot + 3);

            SelectObject(hdc, old_pn);
            DeleteObject(ico_pn);
        }
        RestoreDC(hdc, saved);
    }

    void draw_ruler_outline_only(HDC hdc, const RECT& clip_rc, int32_t in_f, int32_t out_f) noexcept {
        if (void* rv = ruler_view_.load(std::memory_order_acquire)) {
            update_ruler_metrics_seh(rv, false);
        }
        if (!loop_on_.load(std::memory_order_acquire)) return;
        const double  fw = frame_width_.load(std::memory_order_relaxed);
        const int32_t sx = scroll_x_.load(std::memory_order_relaxed);
        if (fw <= 0.1 || fw > 1000.0) return;

        // Engine 83 PR 2 (P1-6): the same device-pixel primitives the GPU over-pass draws.
        const TempLoopPrims prims = current_prims(fw, sx, in_f, out_f);
        if (prims.n == 0u) return;

        const int saved = SaveDC(hdc);
        if (!saved) return;
        IntersectClipRect(hdc, clip_rc.left, clip_rc.top, clip_rc.right, clip_rc.bottom);
        // Outline ONLY (zero translucent fill wash -> CSP's frame ticks & numbers stay 100% clear!)
        for (uint8_t i = 0; i < prims.n; ++i) {
            HBRUSH br = CreateSolidBrush(prims.p[i].col);
            FillRect(hdc, &prims.p[i].rc, br);
            DeleteObject(br);
        }
        RestoreDC(hdc, saved);
    }

    TempLoopPrims current_prims(double fw, int32_t sx, int32_t in_f, int32_t out_f) const noexcept {
        HWND host = ruler_host_hwnd_.load(std::memory_order_acquire);
        const UINT dpi = (host && IsWindow(host)) ? GetDpiForWindow(host) : 96u;
        const DpiScale s = DpiScale::from_dpi(dpi ? dpi : 96u);
        return temp_loop_prims(temp_loop_ruler_device_rect(ruler_rect_, s), in_f, out_f, fw, sx, s,
                               drag_mode_ == kDragBand || hover_part_ == kDragBand,
                               drag_mode_ == kDragIn   || hover_part_ == kDragIn,
                               drag_mode_ == kDragOut  || hover_part_ == kDragOut);
    }

public:
    // Engine 83 GPU over-pass: the current bracket primitives for `ruler_dev` (the GPU's own ruler device rect, so
    // GDI and GPU agree once the coordinate model is proven). Returns false when no bracket is visible.
    bool gpu_overlay_prims(const RECT& ruler_dev, double fw, int32_t sx, DpiScale s, TempLoopPrims& out,
                           const TurboConfig& cfg, const TurboConfigExt& ext) const noexcept {
        out = TempLoopPrims{};
        if (!cfg.enabled || !ext.feature_temp_loop) return false;
        void* live_tl = resolve_live_timeline_const();
        int32_t in_f = 0, out_f = 0;
        if (!live_tl || !lookup_active_range_for_timeline(live_tl, in_f, out_f) || out_f <= in_f) return false;
        out = temp_loop_prims(ruler_dev, in_f, out_f, fw, sx, s,
                              drag_mode_ == kDragBand || hover_part_ == kDragBand,
                              drag_mode_ == kDragIn   || hover_part_ == kDragIn,
                              drag_mode_ == kDragOut  || hover_part_ == kDragOut);
        return out.n != 0u;
    }
    // Engine 83: invalidate_ruler() first offers the change to the GPU Timeline (true = presented on the GPU).
    void set_overlay_changed_cb(bool (*cb)()) noexcept { overlay_changed_cb_ = cb; }

private:
    bool (*overlay_changed_cb_)() = nullptr;

    void draw_frame_data_range_text(HDC hdc, const RECT& clip_rc, int32_t in_f, int32_t out_f) const noexcept {
        const RECT fd = frame_data_rc_;
        const int avail_w = fd.right - fd.left;
        const int avail_h = fd.bottom - fd.top;
        if (avail_w < 44 || avail_h < 14) return;

        const int saved = SaveDC(hdc);
        if (!saved) return;
        IntersectClipRect(hdc, clip_rc.left, clip_rc.top, clip_rc.right, clip_rc.bottom);

        const CspThemePalette theme = query_csp_theme(exe_base_);
        HFONT f = CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        if (f) SelectObject(hdc, f);

        const int32_t f_in  = in_f + 1;
        const int32_t f_out = out_f + 1;
        const int32_t f_cnt = out_f - in_f + 1;

        wchar_t label_long[48]{};
        wchar_t label_med[48]{};
        wchar_t label_short[32]{};
        if (drag_mode_ == kDragIn) {
            std::swprintf(label_long,  48, L"Loop IN %d (%df)", f_in, f_cnt);
            std::swprintf(label_med,   48, L"Loop IN %d", f_in);
            std::swprintf(label_short, 32, L"IN %d", f_in);
        } else if (drag_mode_ == kDragOut) {
            std::swprintf(label_long,  48, L"Loop OUT %d (%df)", f_out, f_cnt);
            std::swprintf(label_med,   48, L"Loop OUT %d", f_out);
            std::swprintf(label_short, 32, L"OUT %d", f_out);
        } else {
            std::swprintf(label_long,  48, L"Loop %d\x2013%d (%df)", f_in, f_out, f_cnt);
            std::swprintf(label_med,   48, L"%d\x2013%d (%df)", f_in, f_out, f_cnt);
            std::swprintf(label_short, 32, L"%d\x2013%d", f_in, f_out);
        }

        const int text_max_w = avail_w - 10; // leave room for subtle right divider
        const wchar_t* chosen = nullptr;
        SIZE tsz{};
        for (const wchar_t* cand : { label_long, label_med, label_short }) {
            GetTextExtentPoint32W(hdc, cand, static_cast<int>(std::wcslen(cand)), &tsz);
            if (tsz.cx <= text_max_w) {
                chosen = cand;
                break;
            }
        }

        if (chosen) {
            const bool active_drag = (drag_mode_ != kDragNone);
            const COLORREF txt_col = theme.is_dark
                ? (active_drag ? RGB(175, 228, 255) : RGB(122, 194, 255))
                : (active_drag ? RGB(12, 86, 184)   : RGB(28, 108, 204));
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, txt_col);

            // Subtle vertical hairline divider immediately after the Loop Points button, followed by left-aligned range text
            const COLORREF sep_col = theme.is_dark ? RGB(84, 84, 88) : RGB(176, 176, 182);
            HBRUSH sep_br = CreateSolidBrush(sep_col);
            const LONG cy = (fd.top + fd.bottom) / 2;
            RECT src{ fd.left + 2, std::max<LONG>(fd.top + 3, cy - 6), fd.left + 3, std::min<LONG>(fd.bottom - 3, cy + 6) };
            FillRect(hdc, &src, sep_br);
            DeleteObject(sep_br);

            RECT trc{ fd.left + 8, fd.top, fd.right, fd.bottom };
            DrawTextW(hdc, chosen, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        if (f) DeleteObject(f);
        RestoreDC(hdc, saved);
    }

    DragMode hit_test_ruler_core(int32_t client_x, int32_t client_y, bool allow_band) const noexcept {
        const double fw = frame_width_.load(std::memory_order_relaxed);
        const int32_t sx = scroll_x_.load(std::memory_order_relaxed);
        if (fw <= 0.1) return kDragNone;
        const int32_t in_f  = in_frame_.load(std::memory_order_relaxed);
        const int32_t out_f = out_frame_.load(std::memory_order_relaxed);
        if (out_f <= in_f) return kDragNone;

        // P1-6 / P2-10: the same device-pixel mapping as temp_loop_prims() (no (int) casts, DPI-correct).
        const DpiScale s = host_dpi_scale();
        const RECT rr = temp_loop_ruler_device_rect(ruler_rect_, s);
        const int32_t x_in  = rr.left + dpi_round_i(frame_to_px(static_cast<double>(in_f), fw) - sx, s);
        const int32_t x_out = rr.left + dpi_round_i(frame_to_px(static_cast<double>(out_f) + 1.0, fw) - sx, s);

        const int32_t d_in  = std::abs(client_x - x_in);
        const int32_t d_out = std::abs(client_x - x_out);
        if (d_in <= 8 && d_in <= d_out) return kDragIn;
        if (d_out <= 8) return kDragOut;

        if (allow_band && client_x > x_in + 8 && client_x < x_out - 8) {
            // Top 10px edge strip OR Shift+drag inside the loop range slides both handles!
            const bool shift_down = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if ((client_y - rr.top) <= 10 || shift_down) {
                return kDragBand;
            }
        }
        return kDragNone;
    }

    DpiScale host_dpi_scale() const noexcept {
        HWND host = ruler_host_hwnd_.load(std::memory_order_acquire);
        const UINT dpi = (host && IsWindow(host)) ? GetDpiForWindow(host) : 96u;
        return DpiScale::from_dpi(dpi ? dpi : 96u);
    }

    DragMode hit_test_ruler(int32_t client_x, int32_t client_y, const TurboConfigExt& ext) const noexcept {
        return hit_test_ruler_core(client_x, client_y, ext.temp_loop_drag_band != 0);
    }

    int32_t snap_frame_if_needed(int32_t raw_frame, const TurboConfigExt& ext) const noexcept {
        const bool shift_down = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool want_cel_snap =
            (ext.temp_loop_snap_mode == 0 && shift_down) ||
            (ext.temp_loop_snap_mode == 1 && !shift_down);
        if (!want_cel_snap || drag_cel_stops_.empty()) return raw_frame;

        auto it = std::lower_bound(drag_cel_stops_.begin(), drag_cel_stops_.end(), raw_frame);
        if (it == drag_cel_stops_.end()) return drag_cel_stops_.back();
        if (it == drag_cel_stops_.begin()) return drag_cel_stops_.front();
        const int32_t hi = *it;
        const int32_t lo = *(it - 1);
        return (raw_frame - lo <= hi - raw_frame) ? lo : hi;
    }

    void update_drag_from_client_x(int32_t client_x, const TurboConfigExt& ext) noexcept {
        if (void* rv = ruler_view_.load(std::memory_order_acquire)) {
            update_ruler_metrics_seh(rv, true);
        }
        if (drag_mode_ == kDragNone) return;
        const double fw = frame_width_.load(std::memory_order_relaxed);
        const int32_t sx = scroll_x_.load(std::memory_order_relaxed);
        if (fw <= 0.1) return;

        const int32_t lo_bound = drag_tl_start_;
        const int32_t hi_bound = std::max(lo_bound + 1, drag_tl_end_);
        const DpiScale s = host_dpi_scale();
        const RECT rr_dev = temp_loop_ruler_device_rect(ruler_rect_, s);
        const int32_t local_x  = s.is_one() ? (client_x - rr_dev.left)
                                            : static_cast<int32_t>(std::lround(static_cast<double>(client_x - rr_dev.left) / s.s));

        int32_t cur_in  = in_frame_.load(std::memory_order_relaxed);
        int32_t cur_out = out_frame_.load(std::memory_order_relaxed);

        if (drag_mode_ == kDragIn) {
            int32_t f = local_x_to_frame(local_x, fw, sx, true);
            f = snap_frame_if_needed(f, ext);
            f = std::clamp(f, lo_bound, cur_out - 1);
            if (f != cur_in) {
                in_frame_.store(f, std::memory_order_relaxed);
                update_slot_range_if_exists(active_tl_.load(std::memory_order_acquire), f, cur_out, true);
                invalidate_ruler();
                invalidate_frame_data();
            }
        } else if (drag_mode_ == kDragOut) {
            // Right edge of frame F is at (F + 1) * fw -> subtract 1!
            int32_t f = local_x_to_frame(local_x, fw, sx, true) - 1;
            f = snap_frame_if_needed(f, ext);
            f = std::clamp(f, cur_in + 1, hi_bound);
            if (f != cur_out) {
                out_frame_.store(f, std::memory_order_relaxed);
                update_slot_range_if_exists(active_tl_.load(std::memory_order_acquire), cur_in, f, true);
                invalidate_ruler();
                invalidate_frame_data();
            }
        } else if (drag_mode_ == kDragBand) {
            const int32_t df = static_cast<int32_t>(std::llround(static_cast<double>(client_x - drag_start_x_) / fw));
            const int32_t span = drag_orig_out_ - drag_orig_in_;
            int32_t new_in = std::clamp(drag_orig_in_ + df, lo_bound, std::max(lo_bound, hi_bound - span));
            new_in = snap_frame_if_needed(new_in, ext);
            new_in = std::clamp(new_in, lo_bound, std::max(lo_bound, hi_bound - span));
            const int32_t new_out = std::min(hi_bound, new_in + span);
            if (new_in != cur_in || new_out != cur_out) {
                in_frame_.store(new_in, std::memory_order_relaxed);
                out_frame_.store(new_out, std::memory_order_relaxed);
                update_slot_range_if_exists(active_tl_.load(std::memory_order_acquire), new_in, new_out, true);
                invalidate_ruler();
                invalidate_frame_data();
            }
        }
    }

    void end_drag(bool cancel) noexcept {
        if (drag_mode_ == kDragNone) return;
        void* tl = active_tl_.load(std::memory_order_acquire);
        if (cancel) {
            in_frame_.store(drag_orig_in_, std::memory_order_relaxed);
            out_frame_.store(drag_orig_out_, std::memory_order_relaxed);
            update_slot_range_if_exists(tl, drag_orig_in_, drag_orig_out_, true);
        } else {
            const int32_t lo = in_frame_.load(std::memory_order_relaxed);
            const int32_t hi = out_frame_.load(std::memory_order_relaxed);
            if (hi > lo && lo >= 0) {
                has_saved_range_  = true;
                global_saved_in_  = lo;
                global_saved_out_ = hi;
                update_slot_range_if_exists(tl, lo, hi, true);
                save_saved_range_to_ini(lo, hi);
            }
        }
        if (drag_host_ && GetCapture() == drag_host_) {
            ReleaseCapture();
        }
        drag_mode_ = kDragNone;
        drag_host_ = nullptr;
        invalidate_all_overlays();
    }

    void abort_drag() noexcept {
        if (drag_mode_ != kDragNone) {
            end_drag(false);
        }
    }

    bool query_view_rect_seh(void* view, uint64_t expected_vtbl, HWND& out_hwnd, RECT& out_rc, bool& out_vis) const noexcept {
        out_hwnd = nullptr;
        out_rc   = {};
        out_vis  = false;
        if (!view || !fn_view_get_win_ || !fn_view_loc_rect_ || !fn_view_conv_win_ || !fn_view_is_vis_ || !fn_sp_dtor_) {
            return false;
        }
        __try {
            if (expected_vtbl != 0 && *reinterpret_cast<const uint64_t*>(view) != expected_vtbl) {
                return false;
            }
            const auto* vb = reinterpret_cast<const uint8_t*>(view);
            if (*reinterpret_cast<const int32_t*>(vb + 0xCC) == 0 ||
                *reinterpret_cast<const int32_t*>(vb + 0x4C) != 0) {
                return true; // valid view, currently hidden
            }
            out_vis = (fn_view_is_vis_(view) != 0);
            BoostSharedPtr root_sp{};
            fn_view_get_win_(view, &root_sp);
            if (root_sp.ptr) {
                const auto* rv      = reinterpret_cast<const uint8_t*>(root_sp.ptr);
                const auto* pw_win  = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_px);
                const auto* pw_ctrl = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_ctrl);
                if (pw_win && pw_ctrl && *reinterpret_cast<const int32_t*>(pw_ctrl + 8) > 0) {
                    if (*reinterpret_cast<const int32_t*>(pw_win + 0x18) != 0) {
                        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + 0x20);
                        if (os_win) out_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
                    }
                }
            }
            if (root_sp.ptr || root_sp.ctrl) fn_sp_dtor_(&root_sp);

            if (out_vis && out_hwnd && IsWindow(out_hwnd)) {
                if (!IsWindowVisible(out_hwnd) || IsIconic(out_hwnd)) {
                    out_vis = false;
                } else {
                    int32_t loc[4]{ 0, 0, 0, 0 };
                    int32_t win[4]{ 0, 0, 0, 0 };
                    fn_view_loc_rect_(view, loc);
                    fn_view_conv_win_(view, win, loc);
                    out_rc = { win[0], win[1], win[2], win[3] };
                    RECT hcr{};
                    GetClientRect(out_hwnd, &hcr);
                    RECT inter{};
                    if (!IntersectRect(&inter, &out_rc, &hcr) ||
                        (inter.right - inter.left) < 6 || (inter.bottom - inter.top) < 6) {
                        out_vis = false;
                    }
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Verified from PWView::GetRootView (0x19F1330): parent weak_ptr is at [view+0x28/+0x30]
    static void* get_parent_view_seh(void* view) noexcept {
        if (!view) return nullptr;
        __try {
            const auto* v = reinterpret_cast<const uint8_t*>(view);
            void* p = *reinterpret_cast<void* const*>(v + 0x28);
            const auto* ctrl = *reinterpret_cast<const uint8_t* const*>(v + 0x30);
            if (p && ctrl && *reinterpret_cast<const int32_t*>(ctrl + 8) > 0) {
                return p;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return nullptr;
    }

    struct TimelineLoopSlot {
        void*    tl           = nullptr;
        void*    tl_ctrl      = nullptr;
        void*    canvas_model = nullptr;
        bool     active       = false;
        int32_t  in_frame     = 0;
        int32_t  out_frame    = 24;
        bool     has_range    = false;
        uint64_t last_use     = 0;
    };
    static constexpr size_t kMaxTimelineSlots = 64u;

    static bool resolve_timeline_from_canvas_seh(void* cm, void*& out_ctrl, void*& out_tl) noexcept {
        out_ctrl = nullptr;
        out_tl   = nullptr;
        if (!cm) return false;
        __try {
            const auto* cb = reinterpret_cast<const uint8_t*>(cm);
            void* ctrl = *reinterpret_cast<void* const*>(cb + 0x1B8);
            if (!ctrl) return true;
            out_ctrl = ctrl;
            const auto* mgr = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x58);
            if (!mgr) return true;
            out_tl = *reinterpret_cast<void* const*>(mgr + 0xB0);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_ctrl = nullptr;
            out_tl   = nullptr;
            return false;
        }
    }

    bool read_ruler_metrics_and_tl_seh(
        void*    ruler_view,
        double&  out_fw,
        bool&    out_has_fw,
        int32_t& out_sx,
        bool&    out_has_sx,
        void*&   out_ctrl,
        void*&   out_tl
    ) const noexcept {
        out_fw = 0.0; out_has_fw = false;
        out_sx = 0;   out_has_sx = false;
        out_ctrl = nullptr;
        out_tl   = nullptr;
        if (!ruler_view) return false;
        __try {
            if (vtbl_ruler_ != 0 && *reinterpret_cast<const uint64_t*>(ruler_view) != vtbl_ruler_) {
                return false;
            }
            const auto* r = reinterpret_cast<const uint8_t*>(ruler_view);
            const double  fw = *reinterpret_cast<const double*>(r + g_csp_structs.tl_ruler_frame_width);
            const int32_t sx = *reinterpret_cast<const int32_t*>(r + g_csp_structs.tl_ruler_scroll_x);
            if (std::isfinite(fw) && fw > 0.1 && fw <= 1000.0) {
                out_fw = fw;
                out_has_fw = true;
            }
            out_sx = sx;
            out_has_sx = true;

            // Capture live PWTimeLine* via PWTimeLineModelReader ([+tl_ruler_reader]); nullptr when unattached!
            const auto* reader = *reinterpret_cast<const uint8_t* const*>(r + g_csp_structs.tl_ruler_reader);
            if (reader) {
                const auto* m_ctrl = *reinterpret_cast<const uint8_t* const*>(reader + 0x10);
                if (m_ctrl && *reinterpret_cast<const int32_t*>(m_ctrl + 8) > 0) {
                    void* model = *reinterpret_cast<void* const*>(reader + 0x08);
                    if (model) {
                        out_ctrl = model;
                        const auto* container = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(model) + 0x58);
                        if (container) {
                            out_tl = *reinterpret_cast<void* const*>(container + 0xB0);
                        }
                    }
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_ctrl = nullptr;
            out_tl   = nullptr;
            return false;
        }
    }

    bool read_player_timeline_and_bounds_seh(
        void*    player,
        void*&   out_tl,
        bool&    out_has_bounds,
        int32_t& out_start,
        int32_t& out_end
    ) const noexcept {
        out_tl = nullptr;
        out_has_bounds = false;
        out_start = 0;
        out_end = 0;
        if (!player) return false;
        __try {
            const auto* p = reinterpret_cast<const uint8_t*>(player);
            void* tl = *reinterpret_cast<void* const*>(p + g_csp_structs.tl_player_timeline);
            out_tl = tl;
            if (!tl) return false;
            const auto* t = reinterpret_cast<const uint8_t*>(tl);
            const double s = *reinterpret_cast<const double*>(t + 0x10);
            const double e = fn_tl_end_frame_ ? fn_tl_end_frame_(tl) : *reinterpret_cast<const double*>(t + 0x18);
            if (std::isfinite(s) && std::isfinite(e) && e > s && s >= -100000.0 && e <= 10000000.0) {
                out_start = static_cast<int32_t>(std::llround(s));
                out_end   = static_cast<int32_t>(std::llround(e));
                out_has_bounds = (out_end > out_start);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_tl = nullptr;
            out_has_bounds = false;
            return false;
        }
    }

    SavedPlayerLoopState apply_player_override_seh(void* player, int32_t lo, int32_t hi) const noexcept {
        SavedPlayerLoopState st{};
        if (!player || hi <= lo) return st;
        __try {
            auto* p = reinterpret_cast<uint8_t*>(player);
            st.player     = player;
            st.orig_use   = *(p + g_csp_structs.tl_player_use_range);
            st.orig_start = *reinterpret_cast<const double*>(p + g_csp_structs.tl_player_range_start);
            st.orig_end   = *reinterpret_cast<const double*>(p + g_csp_structs.tl_player_range_end);

            *(p + g_csp_structs.tl_player_use_range)                            = 1;
            *reinterpret_cast<double*>(p + g_csp_structs.tl_player_range_start) = static_cast<double>(lo);
            *reinterpret_cast<double*>(p + g_csp_structs.tl_player_range_end)   = static_cast<double>(hi);

            if (p_g_loop_play_) {
                st.orig_glb_loop = *p_g_loop_play_;
                *p_g_loop_play_  = 1;
                st.restored_glb  = true;
            }
            st.applied = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            st.applied = false;
        }
        return st;
    }

    bool lookup_active_range_for_timeline(void* tl, int32_t& out_in, int32_t& out_out) const noexcept {
        if (!tl) return false;
        std::lock_guard<std::mutex> lk(slots_mtx_);
        for (const auto& s : slots_) {
            if (s.tl == tl) {
                if (!s.active || s.out_frame <= s.in_frame) return false;
                out_in  = s.in_frame;
                out_out = s.out_frame;
                return true;
            }
        }
        return false;
    }

    bool lookup_slot_for_timeline(
        void*    tl,
        bool&    out_active,
        int32_t& out_in,
        int32_t& out_out,
        bool&    out_has_range
    ) const noexcept {
        out_active = false; out_in = 0; out_out = 24; out_has_range = false;
        if (!tl) return false;
        std::lock_guard<std::mutex> lk(slots_mtx_);
        for (const auto& s : slots_) {
            if (s.tl == tl) {
                out_active    = s.active;
                out_in        = s.in_frame;
                out_out       = s.out_frame;
                out_has_range = s.has_range;
                return true;
            }
        }
        return false;
    }

    void upsert_slot_state(
        void*   tl,
        void*   ctrl,
        void*   cm,
        bool    active,
        int32_t in_f,
        int32_t out_f,
        bool    has_range
    ) noexcept {
        if (!tl) return;
        std::lock_guard<std::mutex> lk(slots_mtx_);
        const uint64_t tick = ++slot_clock_;
        for (auto& s : slots_) {
            if (s.tl == tl) {
                if (ctrl) s.tl_ctrl = ctrl;
                if (cm)   s.canvas_model = cm;
                s.active    = active;
                s.in_frame  = in_f;
                s.out_frame = out_f;
                s.has_range = has_range || s.has_range;
                s.last_use  = tick;
                return;
            }
        }
        if (slots_.size() >= kMaxTimelineSlots) {
            auto oldest = std::min_element(slots_.begin(), slots_.end(),
                [](const TimelineLoopSlot& a, const TimelineLoopSlot& b) noexcept { return a.last_use < b.last_use; });
            if (oldest != slots_.end()) slots_.erase(oldest);
        }
        slots_.push_back(TimelineLoopSlot{ tl, ctrl, cm, active, in_f, out_f, has_range, tick });
    }

    void update_slot_range_if_exists(void* tl, int32_t in_f, int32_t out_f, bool mark_has_range) noexcept {
        if (!tl) return;
        std::lock_guard<std::mutex> lk(slots_mtx_);
        for (auto& s : slots_) {
            if (s.tl == tl) {
                s.in_frame  = in_f;
                s.out_frame = out_f;
                if (mark_has_range) s.has_range = true;
                s.last_use = ++slot_clock_;
                return;
            }
        }
    }

    void purge_slots(void* cm, void* ctrl, void* tl) noexcept {
        bool cleared_active = false;
        {
            std::lock_guard<std::mutex> lk(slots_mtx_);
            slots_.erase(
                std::remove_if(slots_.begin(), slots_.end(), [&](const TimelineLoopSlot& s) noexcept {
                    return (cm && s.canvas_model == cm) || (ctrl && s.tl_ctrl == ctrl) || (tl && s.tl == tl);
                }),
                slots_.end());
        }
        void* cur_tl   = active_tl_.load(std::memory_order_acquire);
        void* cur_ctrl = active_ctrl_.load(std::memory_order_acquire);
        void* cur_cm   = active_cm_.load(std::memory_order_acquire);
        if ((cm && cur_cm == cm) || (ctrl && cur_ctrl == ctrl) || (tl && cur_tl == tl)) {
            cleared_active = true;
            abort_drag();
            hover_part_ = kDragNone;
            restore_hover_cursor();
            active_tl_.store(nullptr, std::memory_order_release);
            active_ctrl_.store(nullptr, std::memory_order_release);
            active_cm_.store(nullptr, std::memory_order_release);
            ruler_tl_.store(nullptr, std::memory_order_release);
            loop_on_.store(false, std::memory_order_release);
        }
        if (cleared_active) {
            invalidate_all_overlays();
        }
    }

    void* resolve_live_timeline_const() const noexcept {
        if (fn_active_canvas_query_) {
            void* cm = nullptr;
            if (fn_active_canvas_query_(cm)) {
                if (!cm) return nullptr;
                void* ctrl = nullptr;
                void* tl   = nullptr;
                if (resolve_timeline_from_canvas_seh(cm, ctrl, tl)) {
                    return tl;
                }
            }
        }
        return active_tl_.load(std::memory_order_acquire);
    }

    void sync_active_timeline(void* new_tl, void* new_ctrl, void* new_cm, bool notify_overlays) noexcept {
        void* old_tl = active_tl_.load(std::memory_order_acquire);
        if (new_tl == old_tl) {
            if (new_ctrl) active_ctrl_.store(new_ctrl, std::memory_order_release);
            if (new_cm)   active_cm_.store(new_cm, std::memory_order_release);
            ruler_tl_.store(new_tl, std::memory_order_release);
            if (new_tl && (new_ctrl || new_cm)) {
                std::lock_guard<std::mutex> lk(slots_mtx_);
                for (auto& s : slots_) {
                    if (s.tl == new_tl) {
                        if (new_ctrl && !s.tl_ctrl) s.tl_ctrl = new_ctrl;
                        if (new_cm && !s.canvas_model) s.canvas_model = new_cm;
                        break;
                    }
                }
            }
            return;
        }

        // Active document or timeline switched! Abort any in-progress handle drag on the outgoing tab.
        abort_drag();
        hover_part_ = kDragNone;
        restore_hover_cursor();

        active_tl_.store(new_tl, std::memory_order_release);
        active_ctrl_.store(new_ctrl, std::memory_order_release);
        active_cm_.store(new_cm, std::memory_order_release);
        ruler_tl_.store(new_tl, std::memory_order_release);

        bool    next_on        = false;
        int32_t next_in        = 0;
        int32_t next_out       = 24;
        bool    next_has_range = false;
        if (new_tl && lookup_slot_for_timeline(new_tl, next_on, next_in, next_out, next_has_range)) {
            in_frame_.store(next_in, std::memory_order_relaxed);
            out_frame_.store(next_out, std::memory_order_relaxed);
            loop_on_.store(next_on, std::memory_order_release);
            if (new_ctrl || new_cm) {
                std::lock_guard<std::mutex> lk(slots_mtx_);
                for (auto& s : slots_) {
                    if (s.tl == new_tl) {
                        if (new_ctrl && !s.tl_ctrl) s.tl_ctrl = new_ctrl;
                        if (new_cm && !s.canvas_model) s.canvas_model = new_cm;
                        break;
                    }
                }
            }
        } else {
            loop_on_.store(false, std::memory_order_release);
        }

        if (persist_ini_) {
            static std::atomic<uint32_t> s_sw_log{0};
            if (s_sw_log.fetch_add(1, std::memory_order_relaxed) < 32u) {
                bug_report::diag_printf("[TempLoop] tl switch %p -> %p (cm=%p) active=%d range=%d..%d\n",
                             old_tl, new_tl, new_cm, next_on ? 1 : 0, next_in, next_out);
            }
        }

        if (notify_overlays) {
            invalidate_all_overlays();
        } else {
            invalidate_button();
            invalidate_frame_data();
        }
    }

    void sync_from_live_context(bool notify_overlays) noexcept {
        if (fn_active_canvas_query_) {
            void* cm = nullptr;
            if (fn_active_canvas_query_(cm)) {
                void* ctrl = nullptr;
                void* tl   = nullptr;
                if (cm) resolve_timeline_from_canvas_seh(cm, ctrl, tl);
                sync_active_timeline(tl, ctrl, cm, notify_overlays);
                return;
            }
        }
        if (void* rv = ruler_view_.load(std::memory_order_acquire)) {
            update_ruler_metrics_seh(rv, notify_overlays);
        }
    }

    void update_ruler_metrics_seh(void* ruler_view, bool notify_overlays = true) noexcept {
        if (!ruler_view) return;
        double  fw = 0.0;
        bool    has_fw = false;
        int32_t sx = 0;
        bool    has_sx = false;
        void*   ctrl = nullptr;
        void*   tl   = nullptr;
        if (!read_ruler_metrics_and_tl_seh(ruler_view, fw, has_fw, sx, has_sx, ctrl, tl)) {
            return;
        }
        if (has_fw) frame_width_.store(fw, std::memory_order_relaxed);
        if (has_sx) scroll_x_.store(sx, std::memory_order_relaxed);

        void* matched_cm = nullptr;
        if (tl && fn_active_canvas_query_) {
            void* cm = nullptr;
            if (fn_active_canvas_query_(cm) && cm) {
                void* cm_ctrl = nullptr;
                void* cm_tl   = nullptr;
                if (resolve_timeline_from_canvas_seh(cm, cm_ctrl, cm_tl) && cm_tl == tl) {
                    matched_cm = cm;
                }
            }
        }
        sync_active_timeline(tl, ctrl, matched_cm, notify_overlays);
    }

    bool read_current_timeline_bounds(int32_t& out_start, int32_t& out_end, int32_t& out_cur, double& out_fps) const noexcept {
        out_start = 0; out_end = 47; out_cur = 0; out_fps = 24.0;
        void* tl = ruler_tl_.load(std::memory_order_acquire);
        if (tl) {
            __try {
                const auto* t = reinterpret_cast<const uint8_t*>(tl);
                const double fps = *reinterpret_cast<const double*>(t + 0x08);
                if (std::isfinite(fps) && fps >= 0.1 && fps <= 240.0) out_fps = fps;
                const double s = *reinterpret_cast<const double*>(t + 0x10);
                const double e = fn_tl_end_frame_ ? fn_tl_end_frame_(tl) : *reinterpret_cast<const double*>(t + 0x18);
                const double c = *reinterpret_cast<const double*>(t + 0x20);
                out_start = static_cast<int32_t>(std::llround(s));
                out_end   = std::max(out_start + 1, static_cast<int32_t>(std::llround(e)));
                out_cur   = std::clamp(static_cast<int32_t>(std::llround(c)), out_start, out_end);
                return true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        if (scrub_engine_ && scrub_engine_->query_timeline_bounds(out_start, out_end, out_cur, out_fps)) {
            return true;
        }
        return false;
    }

    void invalidate_button() const noexcept {
        HWND host = btn_host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && btn_valid_.load(std::memory_order_acquire)) {
            InvalidateRect(host, &btn_rc_, FALSE);
        }
    }

    void invalidate_ruler() const noexcept {
        // Engine 83: while the GPU Timeline is leased the bracket animates on the GPU at display rate.
        // Only notify Engine 83 if Temp Loop is active OR was active on the previous notify (so turning
        // Temp Loop off still erases the bracket, while tab switches/hovers while OFF never wake Engine 83).
        const bool loop_now = loop_on_.load(std::memory_order_acquire);
        const bool prev_on  = last_overlay_notified_on_.exchange(loop_now, std::memory_order_acq_rel);
        if ((loop_now || prev_on) && overlay_changed_cb_ && overlay_changed_cb_()) return;
        HWND host = ruler_host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && ruler_valid_.load(std::memory_order_acquire)) {
            InvalidateRect(host, &ruler_rect_, FALSE);
        }
    }

    void invalidate_frame_data() const noexcept {
        HWND host = frame_data_host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && frame_data_valid_.load(std::memory_order_acquire)) {
            InvalidateRect(host, &frame_data_rc_, FALSE);
        }
    }

    void invalidate_all_overlays() const noexcept {
        invalidate_button();
        invalidate_ruler();
        invalidate_frame_data();
    }

    // Walk CSP's verified PWView child std::list<shared_ptr<PWView>> at [view + 0x38]
    void collect_toolbar_buttons_seh(
        void*       view,
        const RECT& bar_rc,
        int         depth,
        int&        nodes_budget,
        bool&       found,
        int32_t&    max_r,
        RECT&       out_last_btn_rc
    ) const noexcept {
        if (!view || depth > 4 || nodes_budget <= 0) return;
        __try {
            const auto* v = reinterpret_cast<const uint8_t*>(view);
            const auto* head = *reinterpret_cast<const uint8_t* const*>(v + 0x38);
            if (!head) return;

            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
            int guard = 0;
            while (cur && cur != head && guard < 128 && nodes_budget > 0) {
                ++guard;
                --nodes_budget;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child) continue;

                const uint64_t cvt = *reinterpret_cast<const uint64_t*>(child);
                // Never treat timecode/setting display views as toolbar icon buttons!
                if ((vtbl_timecode_ && cvt == vtbl_timecode_) ||
                    (vtbl_setting_  && cvt == vtbl_setting_) ||
                    (vtbl_ux_set_   && cvt == vtbl_ux_set_)) {
                    continue;
                }

                const auto* cb = reinterpret_cast<const uint8_t*>(child);
                if (*reinterpret_cast<const int32_t*>(cb + 0xCC) == 0) continue;
                if (*reinterpret_cast<const int32_t*>(cb + 0x4C) != 0) continue;

                HWND ch_hwnd = nullptr;
                RECT brc{};
                bool bvis = false;
                if (!query_view_rect_seh(child, 0, ch_hwnd, brc, bvis) || !bvis) continue;

                const int32_t bw = brc.right - brc.left;
                const int32_t bh = brc.bottom - brc.top;
                if (bw <= 0 || bh <= 0) continue;
                if (brc.top < bar_rc.top - 4 || brc.bottom > bar_rc.bottom + 6) continue;
                if (brc.right > bar_rc.right + 4) continue;

                // Leaf toolbar icon button / dropdown trigger (10..64px wide, 14..40px tall)
                if (bw >= 10 && bw <= 64 && bh >= 14 && bh <= 40) {
                    if (!found || brc.right > max_r) {
                        max_r = brc.right;
                        out_last_btn_rc = brc;
                        found = true;
                    }
                } else {
                    collect_toolbar_buttons_seh(child, bar_rc, depth + 1, nodes_budget, found, max_r, out_last_btn_rc);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    void* find_view_by_vtbl_seh(void* view, uint64_t target_vtbl, int depth, int& nodes_budget) const noexcept {
        if (!view || !target_vtbl || depth > 6 || nodes_budget <= 0) return nullptr;
        __try {
            if (*reinterpret_cast<const uint64_t*>(view) == target_vtbl) return view;
            const auto* v = reinterpret_cast<const uint8_t*>(view);
            const auto* head = *reinterpret_cast<const uint8_t* const*>(v + 0x38);
            if (!head) return nullptr;

            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
            int guard = 0;
            while (cur && cur != head && guard < 128 && nodes_budget > 0) {
                ++guard;
                --nodes_budget;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child) continue;
                if (*reinterpret_cast<const uint64_t*>(child) == target_vtbl) return child;
                if (void* nested = find_view_by_vtbl_seh(child, target_vtbl, depth + 1, nodes_budget)) {
                    return nested;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return nullptr;
    }

    // Collect union rect of all visible PWTimeCodeView / PWTimeLineSettingView widgets in the Timeline header row!
    void collect_frame_data_views_seh(
        void*       view,
        HWND        expected_host,
        const RECT& header_band,
        int         depth,
        int&        nodes_budget,
        bool&       found_tc,
        RECT&       tc_union,
        bool&       found_set,
        RECT&       set_rc
    ) const noexcept {
        if (!view || depth > 7 || nodes_budget <= 0) return;
        __try {
            const uint64_t vt = *reinterpret_cast<const uint64_t*>(view);
            const auto* vb = reinterpret_cast<const uint8_t*>(view);
            if (*reinterpret_cast<const int32_t*>(vb + 0xCC) == 0) return;
            if (*reinterpret_cast<const int32_t*>(vb + 0x4C) != 0) return;

            const bool is_tc  = (vtbl_timecode_ && vt == vtbl_timecode_);
            const bool is_set = ((vtbl_setting_ && vt == vtbl_setting_) || (vtbl_ux_set_ && vt == vtbl_ux_set_));
            if (is_tc || is_set) {
                HWND h = nullptr;
                RECT rc{};
                bool vis = false;
                if (query_view_rect_seh(view, 0, h, rc, vis) && vis && h == expected_host) {
                    // Must sit inside the Timeline header row!
                    if (rc.top >= header_band.top - 6 && rc.bottom <= header_band.bottom + 8 &&
                        rc.left >= header_band.left && rc.right <= header_band.right + 4) {
                        if (is_tc) {
                            if (!found_tc) {
                                tc_union = rc;
                                found_tc = true;
                            } else {
                                UnionRect(&tc_union, &tc_union, &rc);
                            }
                        } else if (is_set) {
                            if (!found_set) {
                                set_rc = rc;
                                found_set = true;
                            } else {
                                UnionRect(&set_rc, &set_rc, &rc);
                            }
                        }
                    }
                }
                if (is_tc) return; // leaf timecode widget
            }

            const auto* head = *reinterpret_cast<const uint8_t* const*>(vb + 0x38);
            if (!head) return;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
            int guard = 0;
            while (cur && cur != head && guard < 128 && nodes_budget > 0) {
                ++guard;
                --nodes_budget;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (child) {
                    collect_frame_data_views_seh(child, expected_host, header_band, depth + 1,
                                                 nodes_budget, found_tc, tc_union, found_set, set_rc);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool find_cmdbar_and_last_btn_seh(
        void* layout_view,
        HWND& out_host,
        RECT& out_last_btn_rc,
        RECT& out_bar_rc
    ) const noexcept {
        out_host = nullptr;
        out_last_btn_rc = {};
        out_bar_rc = {};
        if (!layout_view || !vtbl_cmdbar_) return false;

        int search_budget = 256;
        void* cmdbar = find_view_by_vtbl_seh(layout_view, vtbl_cmdbar_, 0, search_budget);
        if (!cmdbar) {
            __try {
                const auto* lv  = reinterpret_cast<const uint8_t*>(layout_view);
                const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(lv + 0x240);
                const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(lv + 0x248);
                if (beg && end > beg && (end - beg) <= 64) {
                    for (const BoostSharedPtr* it = beg; it < end; ++it) {
                        if (it->ptr && *reinterpret_cast<const uint64_t*>(it->ptr) == vtbl_cmdbar_) {
                            cmdbar = it->ptr;
                            break;
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (!cmdbar) return false;

        bool bar_vis = false;
        if (!query_view_rect_seh(cmdbar, vtbl_cmdbar_, out_host, out_bar_rc, bar_vis) || !bar_vis || !out_host) {
            return false;
        }

        bool found = false;
        int32_t max_r = INT32_MIN;
        int btn_budget = 256;
        collect_toolbar_buttons_seh(cmdbar, out_bar_rc, 0, btn_budget, found, max_r, out_last_btn_rc);
        return found;
    }

    void refresh_live_geometry(const TurboConfig& cfg, const TurboConfigExt& ext, bool force_child_scan) noexcept {
        if (!cfg.enabled || !ext.feature_temp_loop) {
            layout_valid_.store(false, std::memory_order_release);
            ruler_valid_.store(false, std::memory_order_release);
            btn_valid_.store(false, std::memory_order_release);
            frame_data_valid_.store(false, std::memory_order_release);
            return;
        }

        const RECT prev_lay   = layout_rect_;
        const RECT prev_ruler = ruler_rect_;
        bool lay_ok = false;
        bool rul_ok = false;

        if (void* lv = layout_view_.load(std::memory_order_acquire)) {
            HWND host = nullptr;
            RECT rc{};
            bool vis = false;
            if (query_view_rect_seh(lv, vtbl_layout_, host, rc, vis) && host && vis &&
                (rc.right - rc.left) >= 40 && (rc.bottom - rc.top) >= 24) {
                layout_host_hwnd_.store(host, std::memory_order_release);
                layout_rect_ = rc;
                layout_valid_.store(true, std::memory_order_release);
                lay_ok = true;
            } else {
                layout_valid_.store(false, std::memory_order_release);
            }
        }

        if (void* rv = ruler_view_.load(std::memory_order_acquire)) {
            HWND host = nullptr;
            RECT rc{};
            bool vis = false;
            if (query_view_rect_seh(rv, vtbl_ruler_, host, rc, vis) && host && vis &&
                (rc.right - rc.left) >= 20 && (rc.bottom - rc.top) >= 10) {
                ruler_host_hwnd_.store(host, std::memory_order_release);
                ruler_rect_ = rc;
                ruler_valid_.store(true, std::memory_order_release);
                rul_ok = true;
            } else {
                ruler_valid_.store(false, std::memory_order_release);
            }
        }

        if (!lay_ok && !rul_ok) {
            btn_valid_.store(false, std::memory_order_release);
            frame_data_valid_.store(false, std::memory_order_release);
            if (btn_hover_ || hover_part_ != kDragNone) {
                btn_hover_ = false;
                hover_part_ = kDragNone;
                restore_hover_cursor();
            }
            return;
        }

        const uint64_t now_ms = GetTickCount64();
        const bool geom_changed =
            !EqualRect(&prev_lay, &layout_rect_) ||
            !EqualRect(&prev_ruler, &ruler_rect_);
        const bool need_scan =
            force_child_scan || geom_changed ||
            !btn_valid_.load(std::memory_order_acquire) ||
            (now_ms - last_child_scan_ms_) >= 1000ULL;

        if (!need_scan) return;
        last_child_scan_ms_ = now_ms;

        // 1. Locate command bar + last native button + frame data display area (PWTimeCodeView / SettingView)
        HWND  bhost = nullptr;
        RECT  new_btn{};
        RECT  new_btn_clip{};
        RECT  bar_rc{};
        bool  has_bar = false;

        bool  found_tc  = false;
        RECT  tc_union{};
        bool  found_set = false;
        RECT  set_rc{};

        if (lay_ok) {
            void* lv = layout_view_.load(std::memory_order_acquire);
            HWND  lhost = layout_host_hwnd_.load(std::memory_order_acquire);

            RECT last_btn{};
            HWND bar_host = nullptr;
            if (lv && find_cmdbar_and_last_btn_seh(lv, bar_host, last_btn, bar_rc) && bar_host) {
                has_bar = true;
                {
                    bhost = bar_host;
                    const int32_t bw = std::clamp<int32_t>(last_btn.right - last_btn.left, 24, 30);
                    const int32_t bh = std::clamp<int32_t>(last_btn.bottom - last_btn.top, 20, 28);
                    int32_t x0 = last_btn.right + 4;
                    if (x0 + bw > bar_rc.right - 2) {
                        x0 = std::max<int32_t>(bar_rc.left + 2, bar_rc.right - bw - 2);
                    }
                    const int32_t y0 = last_btn.top;
                    new_btn = { x0, y0, x0 + bw, y0 + bh };
                    IntersectRect(&new_btn_clip, &bar_rc, &layout_rect_);
                }
            }

            // Search for CSP's Timeline frame data display widgets (76 / 1 / 144) in the Timeline header row!
            const RECT header_band{
                layout_rect_.left,
                layout_rect_.top - 2,
                layout_rect_.right,
                has_bar ? (bar_rc.bottom + 4) : (layout_rect_.top + 38)
            };
            if (lv && lhost) {
                int budget = 384;
                collect_frame_data_views_seh(lv, lhost, header_band, 0, budget, found_tc, tc_union, found_set, set_rc);
                if (!found_tc && !found_set) {
                    // Also check 1 parent level up in case PWTimeLineSettingView is a sibling of PWTimeLineLayoutView
                    if (void* parent = get_parent_view_seh(lv)) {
                        int pbudget = 384;
                        collect_frame_data_views_seh(parent, lhost, header_band, 0, pbudget, found_tc, tc_union, found_set, set_rc);
                    }
                }
            }

            // Fallback button placement on Timeline header bar if toolbar scan hasn't finished yet
            if (!bhost) {
                bhost = lhost;
                const int32_t tb_h = has_bar ? (bar_rc.bottom - bar_rc.top) : 24;
                const int32_t bw = 26;
                const int32_t bh = std::clamp<int32_t>(tb_h - 2, 20, 26);
                const int32_t right_lim = found_tc ? (tc_union.left - 8) : (layout_rect_.right - 160);
                const int32_t x0 = std::max<int32_t>(layout_rect_.left + 4, right_lim - bw);
                const int32_t y0 = layout_rect_.top + std::max<int32_t>(0, (tb_h - bh) / 2);
                new_btn = { x0, y0, x0 + bw, y0 + bh };
                new_btn_clip = layout_rect_;
            }
        }

        if (!bhost && rul_ok) {
            bhost = ruler_host_hwnd_.load(std::memory_order_acquire);
            const int32_t bw = 26;
            const int32_t bh = 22;
            const int32_t x0 = ruler_rect_.left + 4;
            const int32_t y0 = std::max<int32_t>(2, ruler_rect_.top - bh - 2);
            new_btn = { x0, y0, x0 + bw, y0 + bh };
            new_btn_clip = lay_ok ? layout_rect_ : RECT{ x0 - 2, y0 - 2, x0 + bw + 2, y0 + bh + 2 };
        }

        if (bhost && IsWindow(bhost) && (new_btn.right - new_btn.left) >= 16 && (new_btn.bottom - new_btn.top) >= 14) {
            // Keep button strictly left of CSP's frame data display widgets!
            if (found_tc && new_btn.right > tc_union.left - 4) {
                const int32_t bw = new_btn.right - new_btn.left;
                new_btn.right = tc_union.left - 4;
                new_btn.left  = new_btn.right - bw;
            }
            btn_host_hwnd_.store(bhost, std::memory_order_release);
            btn_rc_      = new_btn;
            btn_clip_rc_ = new_btn_clip;
            btn_valid_.store(true, std::memory_order_release);
        } else {
            btn_valid_.store(false, std::memory_order_release);
        }

        // 2. Position Loop Point range numbers directly AFTER the Loop Points button (instead of at the far right end!)
        const bool has_btn = btn_valid_.load(std::memory_order_acquire);
        if (lay_ok || has_btn) {
            HWND fd_host = has_btn
                ? btn_host_hwnd_.load(std::memory_order_acquire)
                : layout_host_hwnd_.load(std::memory_order_acquire);
            LONG fd_top = has_btn ? btn_rc_.top : layout_rect_.top;
            LONG fd_bot = has_btn ? btn_rc_.bottom : (has_bar ? bar_rc.bottom : (layout_rect_.top + 24));
            if (!has_btn) {
                if (found_tc && (tc_union.bottom - tc_union.top) >= 14) {
                    fd_top = tc_union.top;
                    fd_bot = tc_union.bottom;
                } else if (found_set && (set_rc.bottom - set_rc.top) >= 14) {
                    fd_top = set_rc.top;
                    fd_bot = set_rc.bottom;
                }
            }

            LONG fd_right = lay_ok ? (layout_rect_.right - 156) : (rul_ok ? (ruler_rect_.right - 8) : (btn_rc_.right + 194));
            if (found_tc && tc_union.left > (lay_ok ? layout_rect_.left : btn_rc_.left) + 80) {
                fd_right = tc_union.left - 6;
            } else if (found_set && set_rc.left > (lay_ok ? layout_rect_.left : btn_rc_.left) + 80) {
                fd_right = set_rc.left - 6;
            }

            LONG fd_left = has_btn ? (btn_rc_.right + 4) : (layout_rect_.left + 8);
            // Cap width right after the Loop Points button (anchored LEFT to btn_rc_.right!)
            if (fd_right - fd_left > 190) {
                fd_right = fd_left + 190;
            }

            if (fd_host && IsWindow(fd_host) && (fd_right - fd_left) >= 44 && (fd_bot - fd_top) >= 14) {
                frame_data_host_hwnd_.store(fd_host, std::memory_order_release);
                frame_data_rc_ = { fd_left, fd_top, fd_right, fd_bot };
                frame_data_valid_.store(true, std::memory_order_release);
            } else {
                frame_data_valid_.store(false, std::memory_order_release);
            }
        } else {
            frame_data_valid_.store(false, std::memory_order_release);
        }

        // v3.7.33: Cache unified Timeline screen-space bounding rect for 0-syscall canvas reject!
        {
            RECT u{};
            bool has_u = false;
            auto merge_host_rect = [&](HWND h, const RECT& r) noexcept {
                if (!h || r.right <= r.left || r.bottom <= r.top) return;
                POINT p0{ r.left, r.top }, p1{ r.right, r.bottom };
                if (!ClientToScreen(h, &p0) || !ClientToScreen(h, &p1)) return;
                if (!has_u) {
                    u = RECT{ p0.x, p0.y, p1.x, p1.y };
                    has_u = true;
                } else {
                    if (p0.x < u.left)   u.left   = p0.x;
                    if (p0.y < u.top)    u.top    = p0.y;
                    if (p1.x > u.right)  u.right  = p1.x;
                    if (p1.y > u.bottom) u.bottom = p1.y;
                }
            };
            if (lay_ok)                                     merge_host_rect(layout_host_hwnd_.load(std::memory_order_acquire), layout_rect_);
            if (btn_valid_.load(std::memory_order_acquire)) merge_host_rect(btn_host_hwnd_.load(std::memory_order_acquire), btn_rc_);
            if (rul_ok)                                     merge_host_rect(ruler_host_hwnd_.load(std::memory_order_acquire), ruler_rect_);
            if (frame_data_valid_.load(std::memory_order_acquire)) merge_host_rect(frame_data_host_hwnd_.load(std::memory_order_acquire), frame_data_rc_);
            if (has_u) {
                screen_tl_rc_ = u;
                screen_tl_valid_.store(true, std::memory_order_release);
            } else {
                screen_tl_valid_.store(false, std::memory_order_release);
            }
        }

        // One-shot layout verification log so live geometry can be inspected in csp_turbo_diag.log
        if (btn_valid_.load(std::memory_order_acquire) && lay_ok && rul_ok) {
            static std::atomic<int> s_layout_log{0};
            if (s_layout_log.fetch_add(1, std::memory_order_relaxed) < 2) {
                bug_report::diag_printf(
                    "[TempLoopLayout] host=%p lay=(%ld,%ld,%ld,%ld) bar=(%ld,%ld,%ld,%ld) btn=(%ld,%ld,%ld,%ld) "
                    "ruler=(%ld,%ld,%ld,%ld) tc=%d(%ld,%ld,%ld,%ld) set=%d(%ld,%ld,%ld,%ld) fd=%d(%ld,%ld,%ld,%ld) saved=%d(%d..%d)\n",
                    static_cast<void*>(layout_host_hwnd_.load(std::memory_order_acquire)),
                    layout_rect_.left, layout_rect_.top, layout_rect_.right, layout_rect_.bottom,
                    bar_rc.left, bar_rc.top, bar_rc.right, bar_rc.bottom,
                    btn_rc_.left, btn_rc_.top, btn_rc_.right, btn_rc_.bottom,
                    ruler_rect_.left, ruler_rect_.top, ruler_rect_.right, ruler_rect_.bottom,
                    found_tc ? 1 : 0, tc_union.left, tc_union.top, tc_union.right, tc_union.bottom,
                    found_set ? 1 : 0, set_rc.left, set_rc.top, set_rc.right, set_rc.bottom,
                    frame_data_valid_.load(std::memory_order_acquire) ? 1 : 0,
                    frame_data_rc_.left, frame_data_rc_.top, frame_data_rc_.right, frame_data_rc_.bottom,
                    has_saved_range_ ? 1 : 0,
                    in_frame_.load(std::memory_order_relaxed),
                    out_frame_.load(std::memory_order_relaxed));
            }
        }
    }

    // Cleans up any legacy floating Win32 CspTurboTempLoopBtn HWNDs left over from prior generations!
    static void cleanup_all_orphan_buttons_in_process() noexcept {
        struct EnumCtx {
            DWORD pid;
            std::vector<HWND> to_destroy;
        } ctx{ GetCurrentProcessId(), {} };

        auto check_top = [](HWND top, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<EnumCtx*>(lp);
            DWORD pid = 0;
            GetWindowThreadProcessId(top, &pid);
            if (pid == c->pid) {
                EnumChildWindows(top, [](HWND ch, LPARAM lp2) -> BOOL {
                    auto* c2 = reinterpret_cast<EnumCtx*>(lp2);
                    wchar_t cls[64]{};
                    if (GetClassNameW(ch, cls, 64) > 0 && std::wcsncmp(cls, L"CspTurboTempLoopBtn", 19) == 0) {
                        c2->to_destroy.push_back(ch);
                    }
                    return TRUE;
                }, lp);
            }
            return TRUE;
        };
        EnumWindows(check_top, reinterpret_cast<LPARAM>(&ctx));
        for (HWND o : ctx.to_destroy) {
            if (IsWindow(o)) {
                HWND p = GetParent(o);
                ShowWindow(o, SW_HIDE);
                DestroyWindow(o);
                if (p && IsWindow(p)) InvalidateRect(p, nullptr, FALSE);
            }
        }
    }

    void apply_hover_cursor(HWND target, HCURSOR want) noexcept {
        if (!target || !want || !IsWindow(target)) return;
        if (cursor_override_hwnd_ == target && active_override_cursor_ == want) return;
        if (cursor_override_hwnd_ && cursor_override_hwnd_ != target) {
            restore_hover_cursor();
        }
        auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
        if (!cursor_override_hwnd_) {
            saved_class_cursor_ = reinterpret_cast<HCURSOR>(GetClassLongPtrW(target, GCLP_HCURSOR));
            cursor_override_hwnd_ = target;
        }
        set_cls(target, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(want));
        active_override_cursor_ = want;
        notify_csp_cursor_changed();
    }

    void restore_hover_cursor() noexcept {
        if (!cursor_override_hwnd_) return;
        HWND h = cursor_override_hwnd_;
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

    bool has_any_cached_timeline_rect(HWND host) const noexcept {
        if (layout_valid_.load(std::memory_order_acquire) &&
            layout_host_hwnd_.load(std::memory_order_acquire) == host &&
            layout_rect_.right > layout_rect_.left && layout_rect_.bottom > layout_rect_.top) {
            return true;
        }
        if (btn_valid_.load(std::memory_order_acquire) &&
            btn_host_hwnd_.load(std::memory_order_acquire) == host &&
            btn_rc_.right > btn_rc_.left && btn_rc_.bottom > btn_rc_.top) {
            return true;
        }
        if (ruler_valid_.load(std::memory_order_acquire) &&
            ruler_host_hwnd_.load(std::memory_order_acquire) == host &&
            ruler_rect_.right > ruler_rect_.left && ruler_rect_.bottom > ruler_rect_.top) {
            return true;
        }
        return false;
    }

    bool is_rect_near_cached_timeline(HWND host, const RECT& rc, int32_t pad) const noexcept {
        auto overlaps = [&](const RECT& tr) noexcept -> bool {
            return rc.left < (tr.right + pad) && rc.right > (tr.left - pad) &&
                   rc.top < (tr.bottom + pad) && rc.bottom > (tr.top - pad);
        };
        if (layout_valid_.load(std::memory_order_acquire) &&
            layout_host_hwnd_.load(std::memory_order_acquire) == host && overlaps(layout_rect_)) {
            return true;
        }
        if (btn_valid_.load(std::memory_order_acquire) &&
            btn_host_hwnd_.load(std::memory_order_acquire) == host && overlaps(btn_rc_)) {
            return true;
        }
        if (ruler_valid_.load(std::memory_order_acquire) &&
            ruler_host_hwnd_.load(std::memory_order_acquire) == host && overlaps(ruler_rect_)) {
            return true;
        }
        if (frame_data_valid_.load(std::memory_order_acquire) &&
            frame_data_host_hwnd_.load(std::memory_order_acquire) == host && overlaps(frame_data_rc_)) {
            return true;
        }
        return false;
    }

    bool is_point_near_cached_timeline(HWND host, int32_t x, int32_t y, int32_t pad) const noexcept {
        const RECT pt_rc{ x, y, x + 1, y + 1 };
        return is_rect_near_cached_timeline(host, pt_rc, pad);
    }

    uint8_t*             exe_base_         = nullptr;
    PlaybackScrubEngine* scrub_engine_     = nullptr;
    PWViewGetWinFn       fn_view_get_win_  = nullptr;
    PWViewLocRectFn      fn_view_loc_rect_ = nullptr;
    PWViewConvWinFn      fn_view_conv_win_ = nullptr;
    PWViewIsVisFn        fn_view_is_vis_   = nullptr;
    SpDtorFn3            fn_sp_dtor_       = nullptr;
    TlEndFrameFn         fn_tl_end_frame_  = nullptr;
    GdiAlphaBlendFn      fn_alpha_blend_   = nullptr;
    int32_t*             p_g_loop_play_    = nullptr;

    uint64_t             vtbl_layout_      = 0;
    uint64_t             vtbl_ruler_       = 0;
    uint64_t             vtbl_cmdbar_      = 0;
    uint64_t             vtbl_setting_     = 0;
    uint64_t             vtbl_ux_set_      = 0;
    uint64_t             vtbl_timecode_    = 0;

    std::atomic<bool>    loop_on_{false};
    std::atomic<int32_t> in_frame_{0};
    std::atomic<int32_t> out_frame_{24};
    bool                 has_saved_range_  = false;
    int32_t              global_saved_in_  = 0;
    int32_t              global_saved_out_ = 24;
    bool                 persist_ini_      = false;
    ActiveCanvasQueryFn  fn_active_canvas_query_ = nullptr;
    mutable std::mutex   slots_mtx_;
    std::vector<TimelineLoopSlot> slots_;
    uint64_t             slot_clock_       = 0ULL;
    std::atomic<void*>   active_tl_{nullptr};
    std::atomic<void*>   active_ctrl_{nullptr};
    std::atomic<void*>   active_cm_{nullptr};

    std::atomic<void*>   ruler_view_{nullptr};
    std::atomic<void*>   layout_view_{nullptr};
    std::atomic<void*>   ruler_tl_{nullptr};
    std::atomic<HWND>    ruler_host_hwnd_{nullptr};
    std::atomic<HWND>    layout_host_hwnd_{nullptr};
    std::atomic<HWND>    btn_host_hwnd_{nullptr};
    std::atomic<HWND>    frame_data_host_hwnd_{nullptr};
    std::atomic<bool>    ruler_valid_{false};
    std::atomic<bool>    layout_valid_{false};
    std::atomic<bool>    btn_valid_{false};
    std::atomic<bool>    frame_data_valid_{false};
    std::atomic<bool>    screen_tl_valid_{false};
    RECT                 screen_tl_rc_{};
    RECT                 ruler_rect_{};
    RECT                 layout_rect_{};
    RECT                 btn_rc_{};
    RECT                 btn_clip_rc_{};
    RECT                 frame_data_rc_{};
    uint64_t             last_child_scan_ms_ = 0;
    uint32_t             last_btn_loc_mode_  = 0xFFFFFFFFu;  // unused since the pill placement was removed; kept for layout stability
    std::atomic<double>  frame_width_{12.0};
    std::atomic<int32_t> scroll_x_{0};

    bool                 btn_hover_              = false;
    bool                 btn_click_consumed_     = false;
    uint64_t             last_btn_toggle_ms_     = 0ULL;
    uint64_t             last_boot_probe_ms_     = 0ULL;
    std::atomic<bool>    drag_band_enabled_{true};
    DragMode             drag_mode_              = kDragNone;
    DragMode             hover_part_             = kDragNone;
    HWND                 drag_host_              = nullptr;
    RawSetClassLongFn    fn_raw_set_class_long_  = nullptr;
    HCURSOR              cur_sizewe_             = nullptr;
    HCURSOR              cur_sizeall_            = nullptr;
    HCURSOR              cur_hand_               = nullptr;
    HWND                 cursor_override_hwnd_   = nullptr;
    HCURSOR              saved_class_cursor_     = nullptr;
    HCURSOR              active_override_cursor_ = nullptr;
    int32_t              drag_start_x_     = 0;
    int32_t              drag_orig_in_     = 0;
    int32_t              drag_orig_out_    = 0;
    int32_t              drag_tl_start_    = 0;
    int32_t              drag_tl_end_      = 47;
    int32_t              drag_tl_cur_      = 0;
    double               drag_tl_fps_      = 24.0;
    std::vector<int32_t> drag_cel_stops_;
    mutable std::atomic<bool> last_overlay_notified_on_{false};
};

} // namespace csp_turbo
