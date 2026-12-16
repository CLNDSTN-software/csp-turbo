#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"
#include "ui_turbo_engines.hpp"
#include "bug_report_log.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 8 (v3.5.28, Experimental): Playback Mouse Scrubbing on Canvas
//
// Verified against CLIPStudioPaint.exe (SHA-256 6a80a8ff...):
//   Hooks (2 clean inline hooks, 0 IAT slots):
//     1. PWTimeLineController::StartPlayback @ RVA 0x2CFAB50 (15B, 0 RIP-rel)
//        - [ctrl + 0x58] = PWTimeLineModel*
//        - [ctrl + 0x88] = PWTimeLinePlayer*
//     2. PWTimeLinePlayer::OnTimerTick       @ RVA 0x3064500 (16B, 0 RIP-rel)
//        - [player + 0x08] = int32_t is_playing
//        - [player + 0x28] = PWTimeLine*
//        - [player + 0x38] = uint8_t has_loop_range
//        - [player + 0x40] = double loop_start
//        - [player + 0x48] = double loop_end
//        - [player + 0x5C] = int32_t loop_wrap_pending
//        - [player + 0x60] = int64_t last_tick_clock_us (from 0x143063D50)
//        - [player + 0x68] = double anchor_frame
//        - [player + 0xA8] = int64_t start_clock_us
//
//   Reused existing hooks:
//     - PWTimeLinePlayer::EmitFrame  @ RVA 0x3064180 (jump frame / stop)
//     - PWTimeLinePlayer::Start/dtor @ RVA 0x3063F20 / 0x30637F0
//     - PreTranslateMessage          @ RVA 0x1B1F9A0 (Alt+LMB intercept)
//     - ScreenBlitOffscreenToHDC     @ RVA 0x1B443A0 (canvas HWND + HUD pill)
//     - SetCachedCur / SetCurLayer   @ RVA 0xAF63D0 / 0x22B0B50 (active PWLayer*)
//
//   Owner-selected defaults:
//     - Trigger:      Alt + Left-click + drag on canvas during playback
//     - Default mode: Current Layer Cels (Animation Folder cels)
//     - Quick switch: Hold Shift -> All Layers Cels; Hold Ctrl -> All Timeline Frames
//     - On release:   Resume playback seamlessly from the scrubbed frame
//     - Edge:         Loop wrap around playback range
//     - Sensitivity:  18 px per step
//     - HUD pill:     Compact top-center overlay drawn onto canvas DC while dragging
// ============================================================================

using TimelineCtrlStartFn = void(__fastcall*)(void* ctrl, int32_t a2, int32_t a3, int32_t a4);
using TimelinePlayerTickFn = void(__fastcall*)(void* player);
using TimelineEmitFrameFn2 = void(__fastcall*)(void* player, double frame, int32_t stop_first);
using TimelineGetClockNsFn = int64_t*(__fastcall*)(int64_t* out_ns);
using TimelineSetFrameFn2  = void(__fastcall*)(void* tl, double frame);
using TimelineEndFrameFn   = double(__fastcall*)(void* tl);
using TrackGetLayerFn      = BoostSharedPtr*(__fastcall*)(void* track, BoostSharedPtr* out_sp);
using SpDtorFn2            = void(__fastcall*)(BoostSharedPtr* sp);
using PwStrEqFn            = int32_t(__fastcall*)(const void* s1, const void* s2, int32_t flags);
using ClipGetSpeedFn       = double(__fastcall*)(const void* clip);
using PlayMgrStopFn        = int32_t(__fastcall*)(void* play_mgr);
using TogglePlayStopCmdFn  = bool(*)();
using ExcludeRectQueryFn   = bool(*)(RECT& out_client_rc);

class PlaybackScrubEngine {
public:
    enum ScopeMode : uint32_t {
        kScopeCurrentLayer = 0,
        kScopeAllLayers    = 1,
        kScopeAllFrames    = 2,
    };

    enum KeyKind : uint32_t {
        kKindBoth          = 0,
        kKindCelsOnly      = 1,
        kKindKeyframesOnly = 2,
    };

    enum TriggerMode : uint32_t {
        kTrigLmbPlayback    = 0,
        kTrigAltLmbPlayback = 1,
        kTrigAltLmbAlways   = 2,
    };

    enum OnReleaseMode : uint32_t {
        kReleaseResume   = 0,
        kReleasePause    = 1,
        kReleaseSnapBack = 2,
    };

    enum EdgeMode : uint32_t {
        kEdgeLoop  = 0,
        kEdgeClamp = 1,
    };

    enum LmbAction : uint32_t {
        kLmbOff             = 0,
        kLmbPauseKeep       = 1,
        kLmbTogglePlayPause = 2,
        kLmbPauseStepNextCel= 3,
        kLmbJumpLoopStart   = 4,
    };

    enum RmbAction : uint32_t {
        kRmbOff             = 0,
        kRmbTogglePlayPause = 1,
        kRmbJumpLoopStart   = 2,
        kRmbPauseStepPrevCel= 3,
    };

    using TempLoopQueryFn = bool(*)(void* tl, int32_t& out_in, int32_t& out_out, uint32_t& out_scrub_mode);

    void init(uint8_t* exe_base) noexcept {
        exe_base_           = exe_base;
        fn_get_clock_ns_    = g_sym_table.helper_fn<TimelineGetClockNsFn>("SteadyClock::NowNs");
        fn_tl_end_frame_    = g_sym_table.helper_fn<TimelineEndFrameFn>("PWTimeLine::GetEndFrame");
        fn_track_get_layer_ = g_sym_table.helper_fn<TrackGetLayerFn>("PWTrack::GetLayer");
        fn_sp_dtor_         = g_sym_table.helper_fn<SpDtorFn2>("SharedPtr::Dtor");
        fn_pwstr_eq_        = g_sym_table.helper_fn<PwStrEqFn>("PWString::Equals");
        fn_clip_speed_      = g_sym_table.helper_fn<ClipGetSpeedFn>("PWClip::GetSpeed");
        cel_param_name_     = g_sym_table.global_ptr<const void>("g_cel_param_name");
    }

    void bind_orig_emit(TimelineEmitFrameFn2 fn_emit, TimelineSetFrameFn2 fn_set_frame,
                        TimelineCtrlStartFn fn_ctrl_start = nullptr) noexcept {
        orig_emit_frame_ = fn_emit;
        orig_set_frame_  = fn_set_frame;
        orig_ctrl_start_ = fn_ctrl_start;
    }

    void bind_play_mgr_handlers(PlayMgrStopFn fn_stop_mgr, TogglePlayStopCmdFn fn_toggle_cmd) noexcept {
        orig_stop_mgr_       = fn_stop_mgr;
        toggle_play_stop_cmd_= fn_toggle_cmd;
    }

    void bind_timeline_exclude_rect(ExcludeRectQueryFn fn) noexcept {
        timeline_exclude_query_ = fn;
    }

    void bind_temp_loop_query(TempLoopQueryFn fn) noexcept {
        temp_loop_query_ = fn;
    }

    void on_play_mgr_start(void* mgr) noexcept {
        if (mgr) active_play_mgr_.store(mgr, std::memory_order_release);
        if (drag_active_.load(std::memory_order_acquire)) abort_drag();
        cancel_pending_click();
        paused_by_scrub_.store(false, std::memory_order_release);
    }

    void on_play_mgr_stop(void* mgr) noexcept {
        if (mgr) active_play_mgr_.store(mgr, std::memory_order_release);
        if (!in_internal_stop_mgr_.load(std::memory_order_acquire)) {
            if (drag_active_.load(std::memory_order_acquire)) abort_drag();
            cancel_pending_click();
            paused_by_scrub_.store(false, std::memory_order_release);
        }
    }

    // Safety net called before orig StopMgr(mgr): CSP's StopMgr (0x142EE3C00) returns early when
    // [mgr + 0x78] == nullptr. If PWTimeLinePlayer is somehow still playing despite [mgr + 0x78] == 0
    // (e.g. a controller-only start or mid-session desync), stop the player cleanly so the Stop
    // button/command NEVER silently no-ops!
    bool recover_desynced_player_on_stop_mgr(void* mgr) noexcept {
        if (!mgr || is_mgr_playing_seh(mgr)) return false;
        void* player = active_player_.load(std::memory_order_acquire);
        if (!player || !is_player_playing_seh(player) || !orig_emit_frame_) return false;
        int32_t r_start = 0, r_end = 0, r_cur = 0;
        double r_fps = 24.0;
        if (!read_playback_range_seh(player, active_tl_.load(std::memory_order_acquire), r_start, r_end, r_cur, r_fps)) {
            r_cur = 0;
        }
        __try {
            orig_emit_frame_(player, static_cast<double>(r_cur), 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        play_stop_desync_fixes_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Exact main canvas viewport rect in client coordinates of the primary canvas HWND,
    // captured from CanvasViewRenderer::Paint (excludes Timeline, Command Bar, and docked palettes).
    void note_canvas_viewport_rect(HWND hwnd, int32_t x0, int32_t y0, int32_t x1, int32_t y1) noexcept {
        if (x1 <= x0 + 64 || y1 <= y0 + 64) return;
        if (hwnd) {
            canvas_vp_hwnd_.store(hwnd, std::memory_order_release);
        }
        canvas_vp_x0_.store(x0, std::memory_order_relaxed);
        canvas_vp_y0_.store(y0, std::memory_order_relaxed);
        canvas_vp_x1_.store(x1, std::memory_order_relaxed);
        canvas_vp_y1_.store(y1, std::memory_order_relaxed);
        canvas_vp_valid_.store(true, std::memory_order_release);
    }

    // Pure unit-testable canvas viewport hit-test in client coordinates.
    // Prevents PlaybackScrubEngine from ever swallowing clicks on CSP's Timeline Play/Stop button,
    // Command Bar, Menu Bar, or docked palettes inside CSP's shared main HWND.
    static bool is_client_point_in_canvas_viewport(
        POINT       cli_pt,
        bool        has_vp_rect,
        const RECT& vp_rc,
        bool        has_timeline_rect,
        const RECT& timeline_rc
    ) noexcept {
        if (has_timeline_rect &&
            timeline_rc.right > timeline_rc.left &&
            timeline_rc.bottom > timeline_rc.top &&
            PtInRect(&timeline_rc, cli_pt)) {
            return false;
        }
        if (!has_vp_rect || vp_rc.right <= vp_rc.left || vp_rc.bottom <= vp_rc.top) {
            return false;
        }
        return PtInRect(&vp_rc, cli_pt) != FALSE;
    }

    uint64_t play_stop_desync_fixes() const noexcept { return play_stop_desync_fixes_.load(std::memory_order_relaxed); }
    uint64_t ui_clicks_passed_through() const noexcept { return ui_clicks_passed_through_.load(std::memory_order_relaxed); }
    uint64_t mgr_synced_stops() const noexcept { return mgr_synced_stops_.load(std::memory_order_relaxed); }
    uint64_t cmd_synced_resumes() const noexcept { return cmd_synced_resumes_.load(std::memory_order_relaxed); }

    void on_controller_start(void* ctrl, int32_t a2 = 0, int32_t a3 = 0, int32_t a4 = 0) noexcept {
        if (!ctrl) return;
        active_ctrl_.store(ctrl, std::memory_order_release);
        last_start_a2_.store(a2, std::memory_order_relaxed);
        last_start_a3_.store(a3, std::memory_order_relaxed);
        last_start_a4_.store(a4, std::memory_order_relaxed);
        has_start_args_.store(true, std::memory_order_release);
        void* model  = nullptr;
        void* player = nullptr;
        void* tl     = nullptr;
        __try {
            const auto* c = reinterpret_cast<const uint8_t*>(ctrl);
            model  = *reinterpret_cast<void* const*>(c + 0x58);
            player = *reinterpret_cast<void* const*>(c + 0x88);
            if (player) {
                tl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(player) + g_csp_structs.tl_player_timeline);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return;
        }
        if (model)  active_model_.store(model, std::memory_order_release);
        if (player) active_player_.store(player, std::memory_order_release);
        if (tl)     active_tl_.store(tl, std::memory_order_release);
        paused_by_scrub_.store(false, std::memory_order_release);
    }

    void* get_active_player() const noexcept { return active_player_.load(std::memory_order_acquire); }
    void* get_active_timeline() const noexcept { return active_tl_.load(std::memory_order_acquire); }
    void* get_active_model() const noexcept { return active_model_.load(std::memory_order_acquire); }
    HWND  get_canvas_hwnd() const noexcept { return canvas_hwnd_.load(std::memory_order_acquire); }

    bool query_timeline_bounds(int32_t& out_start, int32_t& out_end, int32_t& out_cur, double& out_fps) const noexcept {
        return read_playback_range_seh(active_player_.load(std::memory_order_acquire),
                                       active_tl_.load(std::memory_order_acquire),
                                       out_start, out_end, out_cur, out_fps);
    }

    void collect_cel_stops_for_snap(int32_t range_start, int32_t range_end, double fps,
                                    std::vector<int32_t>& out_stops) const noexcept {
        bool fb = false;
        build_stops_for_scope(kScopeCurrentLayer, kKindCelsOnly, range_start, range_end, fps, out_stops, fb);
    }

    void on_stock_mode_enter(bool preserve_forced_toggle_hud = true) noexcept {
        if (drag_active_.load(std::memory_order_acquire)) abort_drag();
        cancel_pending_click();
        paused_by_scrub_.store(false, std::memory_order_release);
        if (!preserve_forced_toggle_hud || !click_hud_force_.load(std::memory_order_acquire)) {
            const uint64_t prev = click_hud_until_ms_.exchange(0ULL, std::memory_order_acq_rel);
            click_hud_force_.store(false, std::memory_order_relaxed);
            if (prev != 0ULL) {
                if (HWND ch = canvas_hwnd_.load(std::memory_order_acquire); ch && IsWindow(ch)) {
                    RECT cr{};
                    if (GetClientRect(ch, &cr) && cr.right > 0 && cr.bottom > 0) {
                        RECT hrc{ 0, 0, cr.right, (cr.bottom < 96) ? cr.bottom : 96 };
                        RedrawWindow(ch, &hrc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                    }
                }
            }
        }
    }

    void show_brief_hud_message(
        const wchar_t* text,
        uint64_t       duration_ms   = 1600ULL,
        bool           force_show    = true,
        HWND           fallback_hwnd = nullptr,
        bool           sync_redraw   = true
    ) noexcept {
        if (!text) return;
        wcsncpy_s(click_hud_text_, text, _TRUNCATE);
        click_hud_force_.store(force_show, std::memory_order_relaxed);
        click_hud_until_ms_.store(GetTickCount64() + duration_ms, std::memory_order_release);
        click_hud_needs_erase_.store(true, std::memory_order_release);
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if ((!ch || !IsWindow(ch)) && fallback_hwnd && IsWindow(fallback_hwnd)) {
            ch = fallback_hwnd;
            canvas_hwnd_.store(ch, std::memory_order_release);
        }
        if (ch && IsWindow(ch)) {
            RECT cr{};
            RECT hud_rc{};
            const RECT* rc_ptr = nullptr;
            if (GetClientRect(ch, &cr) && cr.right > 0 && cr.bottom > 0) {
                hud_rc = RECT{ 0, 0, cr.right, (cr.bottom < 96) ? cr.bottom : 96 };
                rc_ptr = &hud_rc;
            }
            if (sync_redraw) {
                RedrawWindow(ch, rc_ptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            } else {
                InvalidateRect(ch, rc_ptr, FALSE);
            }
        }
    }

    bool has_expired_hud_peek(uint64_t now_ms) const noexcept {
        if (!click_hud_needs_erase_.load(std::memory_order_acquire)) return false;
        if (drag_active_.load(std::memory_order_acquire)) return false;
        const uint64_t until = click_hud_until_ms_.load(std::memory_order_acquire);
        return (until == 0ULL || now_ms >= until);
    }

    // Pure testable expiry state check: returns true exactly once when a previously shown brief
    // HUD pill has expired and needs a top-band repaint to erase cleanly (even with Turbo OFF!).
    bool check_hud_expiry_state(uint64_t now_ms) noexcept {
        if (!click_hud_needs_erase_.load(std::memory_order_acquire)) return false;
        if (drag_active_.load(std::memory_order_acquire)) return false;
        const uint64_t until = click_hud_until_ms_.load(std::memory_order_acquire);
        if (until != 0ULL && now_ms < until) return false;
        if (!click_hud_needs_erase_.exchange(false, std::memory_order_acq_rel)) return false;
        click_hud_until_ms_.store(0ULL, std::memory_order_release);
        click_hud_force_.store(false, std::memory_order_relaxed);
        return true;
    }

    // Call from UI message pump AND background watcher (regardless of g_live_enabled!) so
    // brief toggle/status HUD pills always erase cleanly at expiry without moving the window.
    bool poll_hud_expiry(HWND fallback_hwnd, uint64_t now_ms, bool sync_redraw = false) noexcept {
        if (!check_hud_expiry_state(now_ms)) return false;
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if ((!ch || !IsWindow(ch)) && fallback_hwnd && IsWindow(fallback_hwnd)) {
            ch = fallback_hwnd;
        }
        if (ch && IsWindow(ch)) {
            RECT cr{};
            RECT hud_rc{};
            const RECT* rc_ptr = nullptr;
            if (GetClientRect(ch, &cr) && cr.right > 0 && cr.bottom > 0) {
                hud_rc = RECT{ 0, 0, cr.right, (cr.bottom < 96) ? cr.bottom : 96 };
                rc_ptr = &hud_rc;
            }
            if (sync_redraw) {
                RedrawWindow(ch, rc_ptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            } else {
                InvalidateRect(ch, rc_ptr, FALSE);
            }
        }
        return true;
    }

    void on_player_start(void* player) noexcept {
        if (!player) return;
        active_player_.store(player, std::memory_order_release);
        void* tl = nullptr;
        __try {
            tl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(player) + g_csp_structs.tl_player_timeline);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            tl = nullptr;
        }
        if (tl) active_tl_.store(tl, std::memory_order_release);
        if (is_player_playing_seh(player)) {
            paused_by_scrub_.store(false, std::memory_order_release);
        }
    }

    void on_player_dtor(void* player) noexcept {
        if (!player) return;
        if (drag_active_.load(std::memory_order_acquire) &&
            drag_player_ == player) {
            abort_drag();
        }
        paused_by_scrub_.store(false, std::memory_order_release);
        void* expected = player;
        active_player_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        void* ptl = nullptr;
        __try {
            ptl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(player) + g_csp_structs.tl_player_timeline);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ptl = nullptr;
        }
        if (ptl) {
            void* exp_tl = ptl;
            active_tl_.compare_exchange_strong(exp_tl, nullptr, std::memory_order_acq_rel);
        }
    }

    void on_current_layer_changed(void* layer_ptr) noexcept {
        if (layer_ptr) {
            current_layer_.store(layer_ptr, std::memory_order_release);
        }
    }

    void on_canvas_model_destroyed(void* canvas_model) noexcept {
        if (!canvas_model) return;
        void* am = active_model_.load(std::memory_order_acquire);
        void* ctrl = active_ctrl_.load(std::memory_order_acquire);
        void* ctrl_model = nullptr;
        if (!am && ctrl) {
            __try {
                ctrl_model = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x58);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ctrl_model = nullptr;
            }
        }
        if (am == canvas_model || ctrl_model == canvas_model) {
            abort_drag();
            paused_by_scrub_.store(false, std::memory_order_release);
            click_pending_.store(false, std::memory_order_release);
            swallow_next_rmb_up_.store(false, std::memory_order_release);
            has_start_args_.store(false, std::memory_order_release);
            active_model_.store(nullptr, std::memory_order_release);
            active_ctrl_.store(nullptr, std::memory_order_release);
            active_player_.store(nullptr, std::memory_order_release);
            active_tl_.store(nullptr, std::memory_order_release);
            current_layer_.store(nullptr, std::memory_order_release);
        }
    }

    // Pure testable helpers (v3.7.6) for canvas HWND hijack protection & post-lift scrub continuity.
    static bool should_replace_canvas_hwnd(
        HWND     prev_hwnd,
        bool     prev_valid,
        int64_t  prev_area,
        uint64_t prev_time,
        HWND     cand_hwnd,
        int64_t  cand_area,
        uint64_t now_ms
    ) noexcept {
        if (!cand_hwnd || cand_area <= 0) return false;
        if (!prev_hwnd || !prev_valid) return true;
        if (cand_hwnd == prev_hwnd) return true;
        if (cand_area >= prev_area) return true;
        // Only allow a smaller HWND to replace after 1.5s if it is at least half the previous area
        // (supports shrinking a canvas window while blocking small floating palettes from hijacking!).
        if (now_ms > prev_time && (now_ms - prev_time) > 1500ULL && cand_area >= (prev_area / 2)) {
            return true;
        }
        return false;
    }

    // Pure gate helper: Space+LMB / Space+pen / MMB must NEVER be swallowed by playback click/scrub.
    static constexpr bool should_yield_click_to_pan(bool space_down, uint32_t msg_id) noexcept {
        return space_down || msg_id == WM_MBUTTONDOWN;
    }

    static bool should_allow_paused_scrub_continue(
        bool     feature_enabled,
        uint32_t trigger_mode,
        bool     is_playing,
        bool     paused_by_scrub,
        bool     scrub_mod_held
    ) noexcept {
        if (!feature_enabled || !scrub_mod_held) return false;
        if (is_playing) return true;
        if (trigger_mode == kTrigAltLmbAlways) return true;
        return paused_by_scrub;
    }

    void note_canvas_blit_hwnd(HWND hwnd, int32_t w, int32_t h, HWND turbo_panel_hwnd) noexcept {
        if (!hwnd || hwnd == turbo_panel_hwnd || w < 240 || h < 200) return;
        const int64_t area = static_cast<int64_t>(w) * static_cast<int64_t>(h);
        const uint64_t now = GetTickCount64();
        const HWND     prev_h = canvas_hwnd_.load(std::memory_order_acquire);
        const uint64_t prev_t = canvas_hwnd_time_.load(std::memory_order_relaxed);
        const int64_t  prev_a = canvas_hwnd_area_.load(std::memory_order_relaxed);
        // v3.7.27: Zero-syscall fast path when blitting the same active canvas HWND!
        if (hwnd == prev_h) {
            if (area > prev_a) {
                canvas_hwnd_area_.store(area, std::memory_order_relaxed);
                canvas_hwnd_time_.store(now, std::memory_order_relaxed);
            } else if ((now - prev_t) >= 1000ULL) {
                canvas_hwnd_time_.store(now, std::memory_order_relaxed);
            }
            return;
        }
        const bool prev_v = (prev_h != nullptr && IsWindow(prev_h) && IsWindowVisible(prev_h));
        if (should_replace_canvas_hwnd(prev_h, prev_v, prev_a, prev_t, hwnd, area, now)) {
            canvas_hwnd_.store(hwnd, std::memory_order_release);
            canvas_hwnd_area_.store(area, std::memory_order_relaxed);
            canvas_hwnd_time_.store(now, std::memory_order_relaxed);
        }
    }

    bool is_dragging() const noexcept {
        return drag_active_.load(std::memory_order_acquire);
    }

    bool should_suppress_timer_tick(void* player) const noexcept {
        if (!drag_active_.load(std::memory_order_acquire)) return false;
        return (drag_player_ == nullptr || drag_player_ == player);
    }

    // Intercept UI thread messages BEFORE CSP's tools & menu bar.
    // Returns true if the message was consumed by Playback Mouse Scrubbing or Playback Click Options.
    bool handle_pretranslate_msg(MSG* msg, const TurboConfig& cfg, const TurboConfigExt& ext, HWND turbo_panel_hwnd) noexcept {
        if (!msg || !cfg.enabled || CrashShieldRegistry::get().is_tripped(ShieldEngine::PlaybackScrub)) {
            if (drag_active_.load(std::memory_order_acquire)) abort_drag();
            cancel_pending_click();
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::PlaybackScrub, "playback_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, cfg, ext, turbo_panel_hwnd);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(MSG* msg, const TurboConfig& cfg, const TurboConfigExt& ext, HWND turbo_panel_hwnd) noexcept {

        const UINT m = msg->message;

        // Prevent Windows from focusing CSP's menu bar after an Alt-scrub or Alt-click-resume,
        // while ALWAYS letting WM_SYSKEYUP/WM_KEYUP reach CSP so its internal Alt modifier state never gets stuck!
        if (suppress_alt_keyup_.load(std::memory_order_relaxed)) {
            if (m == WM_SYSCOMMAND && (msg->wParam & 0xFFF0) == SC_KEYMENU) {
                suppress_alt_keyup_.store(false, std::memory_order_relaxed);
                return true;
            }
            if (m == WM_KEYDOWN || m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == 0x0246u /*WM_POINTERDOWN*/) {
                suppress_alt_keyup_.store(false, std::memory_order_relaxed);
            }
        }

        if (m == WM_RBUTTONUP && swallow_next_rmb_up_.exchange(false, std::memory_order_acq_rel)) {
            return true;
        }

        constexpr UINT kWmPointerUpdate = 0x0245u;
        constexpr UINT kWmPointerDown   = 0x0246u;
        constexpr UINT kWmPointerUp     = 0x0247u;

        // 1. Handle active click-pending state (Feature 8b: Playback Left-Click / Alt-Click Resume)
        if (click_pending_.load(std::memory_order_acquire)) {
            if (m == WM_MOUSEMOVE || m == kWmPointerUpdate) {
                if (m == WM_MOUSEMOVE && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                    finish_pending_click(cfg, ext);
                    return false;
                }
                POINT pt{};
                GetCursorPos(&pt);
                const int32_t dz = static_cast<int32_t>(std::clamp<uint32_t>(ext.playback_click_deadzone_px, 3u, 24u));
                const int32_t dist = std::max(std::abs(pt.x - click_anchor_.x), std::abs(pt.y - click_anchor_.y));
                if (dist >= dz) {
                    const bool can_promote_plain =
                        (click_mode_ == kClickLmbPlayback) && cfg.feature_playback_scrub &&
                        (ext.playback_scrub_modifier == kModNone || ext.playback_lmb_drag_scrub || cfg.playback_scrub_trigger == kTrigLmbPlayback);
                    const bool can_promote_alt =
                        (click_mode_ == kClickAltResume) && cfg.feature_playback_scrub &&
                        (cfg.playback_scrub_trigger == kTrigAltLmbAlways ||
                         paused_by_scrub_.load(std::memory_order_acquire));
                    if (can_promote_plain || can_promote_alt) {
                        HWND hwnd = click_hwnd_;
                        const bool alt_was = (click_mode_ == kClickAltResume);
                        const bool cont_pause = alt_was && paused_by_scrub_.load(std::memory_order_acquire);
                        click_pending_.store(false, std::memory_order_release);
                        if (begin_drag_internal(hwnd, pt, alt_was, cfg, ext, cont_pause)) {
                            update_drag(pt.x, cfg, ext);
                            return true;
                        }
                        if (GetCapture() == hwnd) ReleaseCapture();
                        return true;
                    }
                }
                return true;
            }
            if (m == WM_LBUTTONUP || m == kWmPointerUp) {
                finish_pending_click(cfg, ext);
                return true;
            }
            if (m == WM_RBUTTONDOWN || m == WM_CAPTURECHANGED ||
                ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && msg->wParam == VK_ESCAPE)) {
                cancel_pending_click();
                return (m != WM_CAPTURECHANGED);
            }
            return false;
        }

        // 2. Idle state: check for playback RMB action, playback LMB click/drag, or Alt+LMB scrub/resume
        if (!drag_active_.load(std::memory_order_acquire)) {
            if (m == WM_RBUTTONDOWN && ext.playback_rmb_action != kRmbOff) {
                return try_handle_playback_rmb(msg, ext, turbo_panel_hwnd);
            }
            if (m != WM_LBUTTONDOWN && m != kWmPointerDown) return false;
            return try_begin_click_or_drag(msg, cfg, ext, turbo_panel_hwnd);
        }

        // 3. Active scrubbing drag!
        if (!cfg.feature_playback_scrub) {
            abort_drag();
            return false;
        }
        if (m == WM_MOUSEMOVE || m == kWmPointerUpdate) {
            if (m == WM_MOUSEMOVE && (GetAsyncKeyState(VK_LBUTTON) & 0x8000) == 0) {
                finish_drag(cfg, false);
                return false;
            }
            POINT pt{};
            GetCursorPos(&pt);
            update_drag(pt.x, cfg, ext);
            return true;
        }
        if (m == WM_LBUTTONUP || m == kWmPointerUp || m == WM_RBUTTONDOWN || m == WM_CAPTURECHANGED) {
            finish_drag(cfg, m == WM_RBUTTONDOWN);
            return (m == WM_LBUTTONUP || m == kWmPointerUp || m == WM_RBUTTONDOWN);
        }
        if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && msg->wParam == VK_ESCAPE) {
            finish_drag(cfg, true /* cancel/snap-back */);
            return true;
        }
        if (m == WM_KEYDOWN || m == WM_KEYUP || m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) {
            // Live modifier switch (Shift / Ctrl) while dragging!
            // Never swallow VK_MENU key-up so CSP's internal Alt modifier state always clears cleanly.
            if (msg->wParam == VK_SHIFT || msg->wParam == VK_CONTROL || msg->wParam == VK_MENU) {
                POINT pt{};
                GetCursorPos(&pt);
                update_drag(pt.x, cfg, ext);
            }
        }
        return false;
    }

    bool is_hud_visible(HWND blit_hwnd, const TurboConfig& cfg, const TurboConfigExt& ext) const noexcept {
        const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && blit_hwnd && blit_hwnd != ch) return false;
        if (drag_active_.load(std::memory_order_acquire)) return cfg.playback_scrub_hud;
        if (!ext.playback_click_hud && !click_hud_force_.load(std::memory_order_relaxed)) return false;
        const uint64_t until = click_hud_until_ms_.load(std::memory_order_acquire);
        return until != 0 && GetTickCount64() < until;
    }

    // Draw a crisp compact HUD pill directly onto the canvas DC while dragging or after a playback click.
    void draw_hud_pill(HDC hdc, HWND blit_hwnd, const TurboConfig& cfg, const TurboConfigExt& ext) const noexcept {
        if (!hdc || (blit_hwnd && !IsWindow(blit_hwnd))) return;
        const bool is_drag = drag_active_.load(std::memory_order_acquire);
        if (!is_drag) {
            if (!ext.playback_click_hud && !click_hud_force_.load(std::memory_order_relaxed)) return;
            const uint64_t until = click_hud_until_ms_.load(std::memory_order_acquire);
            if (until == 0 || GetTickCount64() >= until) return;
            const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
            if (ch && blit_hwnd && blit_hwnd != ch) return;
            RECT cr{};
            if (blit_hwnd && !GetClientRect(blit_hwnd, &cr)) return;
            const int cw = cr.right - cr.left;
            const int ch_px = cr.bottom - cr.top;
            if (cw < 200 || ch_px < 100) return;
            wchar_t txt[128]{};
            wcsncpy_s(txt, click_hud_text_, _TRUNCATE);
            if (!txt[0]) return;

            click_hud_needs_erase_.store(true, std::memory_order_release);
            const int saved = SaveDC(hdc);
            SetBkMode(hdc, TRANSPARENT);
            HFONT f = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
            if (f) SelectObject(hdc, f);
            SIZE sz{};
            GetTextExtentPoint32W(hdc, txt, static_cast<int>(std::wcslen(txt)), &sz);
            const int pw = std::min(cw - 24, static_cast<int>(sz.cx) + 32);
            const int ph = 30;
            const int px = (cw - pw) / 2;
            const int py = 18;
            HBRUSH bg_br = CreateSolidBrush(RGB(26, 28, 34));
            HPEN   bd_pn = CreatePen(PS_SOLID, 1, RGB(74, 158, 255));
            SelectObject(hdc, bg_br);
            SelectObject(hdc, bd_pn);
            RoundRect(hdc, px, py, px + pw, py + ph, 10, 10);
            SetTextColor(hdc, RGB(242, 245, 250));
            RECT rc{ px + 10, py, px + pw - 10, py + ph };
            DrawTextW(hdc, txt, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            RestoreDC(hdc, saved);
            if (f) DeleteObject(f);
            if (bg_br) DeleteObject(bg_br);
            if (bd_pn) DeleteObject(bd_pn);
            return;
        }
        if (!cfg.playback_scrub_hud) return;
        const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && blit_hwnd && blit_hwnd != ch) return;

        RECT cr{};
        if (blit_hwnd && !GetClientRect(blit_hwnd, &cr)) return;
        const int cw = cr.right - cr.left;
        const int ch_px = cr.bottom - cr.top;
        if (cw < 240 || ch_px < 120) return;

        const int32_t cur_f   = hud_cur_frame_.load(std::memory_order_relaxed);
        const int32_t end_f   = hud_end_frame_.load(std::memory_order_relaxed);
        const uint32_t scope  = hud_active_scope_.load(std::memory_order_relaxed);
        const uint32_t kind   = hud_active_kind_.load(std::memory_order_relaxed);
        const int32_t stop_i  = hud_stop_idx_.load(std::memory_order_relaxed);
        const int32_t stop_n  = hud_stop_count_.load(std::memory_order_relaxed);
        const bool fallback   = hud_fallback_.load(std::memory_order_relaxed);

        const wchar_t* mode_txt = L"Current Layer";
        if (scope == kScopeCurrentLayer) {
            mode_txt = (kind == kKindCelsOnly) ? L"Current Layer Cels" :
                       (kind == kKindKeyframesOnly) ? L"Current Layer Keys" : L"Current Layer Cels+Keys";
        } else if (scope == kScopeAllLayers) {
            mode_txt = (kind == kKindCelsOnly) ? L"All Layers Cels" :
                       (kind == kKindKeyframesOnly) ? L"All Layers Keys" : L"All Layers Cels+Keys";
        } else {
            mode_txt = L"All Timeline Frames";
        }

        wchar_t line1[128]{};
        if (scope != kScopeAllFrames && stop_n > 0) {
            std::swprintf(line1, 128, L"Frame %d / %d  \x00B7  %s (%d/%d)%s",
                          cur_f + 1, end_f + 1, mode_txt, stop_i + 1, stop_n,
                          fallback ? L" [all]" : L"");
        } else {
            std::swprintf(line1, 128, L"Frame %d / %d  \x00B7  %s",
                          cur_f + 1, end_f + 1, mode_txt);
        }
        const wchar_t* line2 = L"Drag L/R to scrub  \x00B7  Shift: All Layers  \x00B7  Ctrl: All Frames  \x00B7  Esc: Cancel";

        const int saved = SaveDC(hdc);
        SetBkMode(hdc, TRANSPARENT);
        HFONT f_main = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HFONT f_sub  = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        SIZE sz1{}, sz2{};
        if (f_main) SelectObject(hdc, f_main);
        GetTextExtentPoint32W(hdc, line1, static_cast<int>(std::wcslen(line1)), &sz1);
        if (f_sub) SelectObject(hdc, f_sub);
        GetTextExtentPoint32W(hdc, line2, static_cast<int>(std::wcslen(line2)), &sz2);

        const int pill_w = std::min(cw - 24, std::max<int>(static_cast<int>(sz1.cx), static_cast<int>(sz2.cx)) + 32);
        const int pill_h = 46;
        const int px = (cw - pill_w) / 2;
        const int py = 18;

        COLORREF accent = (scope == kScopeCurrentLayer) ? RGB(74, 158, 255)
                        : (scope == kScopeAllLayers)    ? RGB(245, 166, 35)
                                                        : RGB(72, 209, 145);

        HBRUSH bg_br = CreateSolidBrush(RGB(26, 28, 34));
        HPEN   bd_pn = CreatePen(PS_SOLID, 1, accent);
        SelectObject(hdc, bg_br);
        SelectObject(hdc, bd_pn);
        RoundRect(hdc, px, py, px + pill_w, py + pill_h, 12, 12);

        // Small colored mode dot on the left
        HBRUSH dot_br = CreateSolidBrush(accent);
        HPEN   dot_pn = CreatePen(PS_SOLID, 1, accent);
        SelectObject(hdc, dot_br);
        SelectObject(hdc, dot_pn);
        Ellipse(hdc, px + 11, py + 11, px + 19, py + 19);

        if (f_main) SelectObject(hdc, f_main);
        SetTextColor(hdc, RGB(242, 245, 250));
        RECT rc1{ px + 24, py + 6, px + pill_w - 10, py + 24 };
        DrawTextW(hdc, line1, -1, &rc1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        if (f_sub) SelectObject(hdc, f_sub);
        SetTextColor(hdc, RGB(158, 166, 180));
        RECT rc2{ px + 12, py + 24, px + pill_w - 10, py + 41 };
        DrawTextW(hdc, line2, -1, &rc2, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

        RestoreDC(hdc, saved);
        if (f_main) DeleteObject(f_main);
        if (f_sub)  DeleteObject(f_sub);
        if (bg_br)  DeleteObject(bg_br);
        if (bd_pn)  DeleteObject(bd_pn);
        if (dot_br) DeleteObject(dot_br);
        if (dot_pn) DeleteObject(dot_pn);
    }

private:
    bool is_player_playing_seh(void* player) const noexcept {
        if (!player) return false;
        const uint32_t off_play = (g_csp_structs.tl_player_timeline == 0x28u) ? 0x08u : 0x18u;
        __try {
            return (*reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(player) + off_play)) == 1;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool read_playback_range_seh(
        void*    player,
        void*    tl,
        int32_t& out_start,
        int32_t& out_end,
        int32_t& out_cur,
        double&  out_fps
    ) const noexcept {
        out_start = 0;
        out_end   = 23;
        out_cur   = 0;
        out_fps   = 24.0;
        __try {
            if (!tl && player) {
                tl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(player) + g_csp_structs.tl_player_timeline);
            }
            if (!tl) return false;
            const auto* t = reinterpret_cast<const uint8_t*>(tl);
            // Verified at 0x143063AE8 -> 0x1420C6B50: [PWTimeLine + 0x08] = double fps!
            const double fps = *reinterpret_cast<const double*>(t + 0x08);
            if (std::isfinite(fps) && fps >= 0.1 && fps <= 240.0) {
                out_fps = fps;
            }
            double s = *reinterpret_cast<const double*>(t + 0x10);
            double e = fn_tl_end_frame_ ? fn_tl_end_frame_(tl) : *reinterpret_cast<const double*>(t + 0x18);
            double c = *reinterpret_cast<const double*>(t + 0x20);
            if (player) {
                const auto* p = reinterpret_cast<const uint8_t*>(player);
                if (*(p + g_csp_structs.tl_player_use_range) != 0) {
                    const double ls = *reinterpret_cast<const double*>(p + g_csp_structs.tl_player_range_start);
                    const double le = *reinterpret_cast<const double*>(p + g_csp_structs.tl_player_range_end);
                    if (le >= ls) {
                        s = ls;
                        e = le;
                    }
                }
            }
            if (e < s) e = s;
            out_start = static_cast<int32_t>(std::llround(s));
            out_end   = static_cast<int32_t>(std::llround(e));
            out_cur   = static_cast<int32_t>(std::llround(c));
            if (out_cur < out_start) out_cur = out_start;
            if (out_cur > out_end)   out_cur = out_end;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void reanchor_player_clock_seh(void* player, double frame) const noexcept {
        if (!player || !fn_get_clock_ns_) return;
        __try {
            int64_t now_ns = 0;
            fn_get_clock_ns_(&now_ns);
            auto* p = reinterpret_cast<uint8_t*>(player);
            // Verified in PWTimeLinePlayer::Start (0x30EF3B0) & OnTimerTick (5.2.1.0 @ 0x30EFE20):
            //   +0x104 = loop_wrap_pending, +0x108 = last_tick_clock_ns, +0x110 = anchor_frame, +0x150 = start_clock_ns
            *reinterpret_cast<int32_t*>(p + 0x104) = 0;
            *reinterpret_cast<int64_t*>(p + 0x108) = now_ns;
            *reinterpret_cast<double*>(p + 0x110)  = frame;
            *reinterpret_cast<int64_t*>(p + 0x150) = now_ns;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static bool is_layer_or_ancestor_seh(const void* track_layer, const void* cur_layer) noexcept {
        if (!track_layer || !cur_layer) return false;
        if (track_layer == cur_layer) return true;
        __try {
            const void* cur = cur_layer;
            for (int hop = 0; hop < 12 && cur != nullptr; ++hop) {
                const auto* cb  = reinterpret_cast<const uint8_t*>(cur);
                const auto* rep = *reinterpret_cast<const uint8_t* const*>(cb + g_csp_structs.pwlayer_parent_ctrl);
                if (!rep || *reinterpret_cast<const int32_t*>(rep + 8) <= 0) break;
                const void* par = *reinterpret_cast<void* const*>(cb + g_csp_structs.pwlayer_parent_px);
                if (!par) break;
                if (par == track_layer) return true;
                cur = par;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return false;
    }

    void collect_track_stops_seh(
        void*    track,
        uint32_t kf_kind,
        int32_t  range_start,
        int32_t  range_end,
        double   fps,
        int32_t* out_buf,
        size_t   out_cap,
        size_t&  out_cnt,
        uint32_t& out_cel_hits,
        uint32_t& out_kf_hits
    ) const noexcept {
        if (!track || !out_buf || out_cnt >= out_cap) return;
        __try {
            const auto* tr = reinterpret_cast<const uint8_t*>(track);
            const uint32_t ttype = *reinterpret_cast<const uint32_t*>(tr + 0x60);
            // Verified via IsCelTrack (0x1436CBFC0) & PWTrack (0x143705060):
            //   0x07D0 (2000) / 0x07D2 (2002) = Animation Folder / Cel track (cel specs in "ImageCelName" channel!)
            //   0x07D5 (2005)                 = 2D Camera track
            //   0x0BB8 (3000)                 = Layer track (Raster / Vector / Folder keyframes)
            //   0x03E8 (1000) / 0x0C21 (3105) = Audio / Other timeline tracks
            const bool is_cel_track = (ttype == 0x07D0u || ttype == 0x07D2u);
            const bool want_cels = (kf_kind == kKindBoth || kf_kind == kKindCelsOnly);
            const bool want_kfs  = (kf_kind == kKindBoth || kf_kind == kKindKeyframesOnly);
            if (!want_cels && !want_kfs) return;

            // Walk [track + 0x90] -> PWTrackContentList* -> [+0x08..+0x10] = vector<shared_ptr<PWClip>>
            const auto* clip_list = *reinterpret_cast<const uint8_t* const*>(tr + 0x90);
            if (!clip_list) return;
            const auto* cbeg = *reinterpret_cast<const BoostSharedPtr* const*>(clip_list + 0x08);
            const auto* cend = *reinterpret_cast<const BoostSharedPtr* const*>(clip_list + 0x10);
            if (!cbeg || cend <= cbeg) return;
            const ptrdiff_t nclips = cend - cbeg;
            if (nclips <= 0 || nclips > 8192) return;

            const double kTimeBase = 60.0; // Verified at 0x1420C6060 -> 0x144440488 = 60.0
            const double safe_fps  = (std::isfinite(fps) && fps >= 0.1 && fps <= 240.0) ? fps : 24.0;
            using GetTrackDataFn   = void*(__fastcall*)(void*);

            for (ptrdiff_t i = 0; i < nclips; ++i) {
                const auto* clip = reinterpret_cast<const uint8_t*>(cbeg[i].ptr);
                if (!clip) continue;

                // Exact time-to-frame transform verified at 0x1420D0170:
                //   out_start = *(double*)(clip + 0x48)  (in 60-Hz ticks)
                //   in_start  = *(double*)(clip + 0x58)  (in 60-Hz ticks)
                //   speed     = fn_clip_speed_(clip)     (1.0 for normal clips)
                //   scale     = fps / (60.0 * speed)
                //   offset    = out_start * fps / 60.0 - in_start * scale
                const double out_start = *reinterpret_cast<const double*>(clip + 0x48);
                const double in_start  = *reinterpret_cast<const double*>(clip + 0x58);
                double speed = 1.0;
                if (fn_clip_speed_) {
                    const double s = fn_clip_speed_(clip);
                    if (std::isfinite(s) && s > 1e-6 && s < 1e6) speed = s;
                }
                const double scale  = safe_fps / (kTimeBase * speed);
                const double offset = (out_start * safe_fps / kTimeBase) - (in_start * scale);

                // For split animation folder clips (nclips >= 2), include clip boundary starts too.
                if (want_cels && is_cel_track && nclips >= 2 && std::isfinite(out_start)) {
                    const int32_t fi = static_cast<int32_t>(std::llround(out_start * safe_fps / kTimeBase));
                    if (fi >= range_start && fi <= range_end && out_cnt < out_cap) {
                        out_buf[out_cnt++] = fi;
                        ++out_cel_hits;
                    }
                }

                // Walk 2D / Animation Cel / Layer / Camera channels in [clip_body + 0x08] (0x1401C47C0):
                //   [container_2d + 0x30..+0x38] = vector<shared_ptr<Channel>> (0x1420CB82B)
                //   [ch + 0x08]                  = PWString channel name ("ImageCelName" for cels! 0x140859B50)
                //   ch->vt[5]() -> [td + 0x40]   = vector of 0x58-byte keyframes, time at +0x08 (0x1420D17C2)
                const auto* clip_body = *reinterpret_cast<const uint8_t* const*>(clip + 0x38);
                if (!clip_body) continue;

                auto extract_channel_keys = [&](void* ch, bool is_cel_ch) noexcept {
                    if (!ch) return;
                    const auto* vt = *reinterpret_cast<const uintptr_t* const*>(ch);
                    if (!vt || !vt[5]) return;
                    const auto fn_td = reinterpret_cast<GetTrackDataFn>(vt[5]);
                    const auto* td = reinterpret_cast<const uint8_t*>(fn_td(ch));
                    if (!td) return;
                    const auto* kv = *reinterpret_cast<const uint8_t* const*>(td + 0x40);
                    if (!kv) return;
                    const auto* kb = *reinterpret_cast<const uint8_t* const*>(kv + 0x00);
                    const auto* ke = *reinterpret_cast<const uint8_t* const*>(kv + 0x08);
                    if (!kb || ke <= kb) return;
                    const size_t nbytes = static_cast<size_t>(ke - kb);
                    if ((nbytes % 0x58u) != 0) return;
                    const size_t nkeys = (nbytes / 0x58u > 4096u) ? 4096u : (nbytes / 0x58u);
                    for (size_t ki = 0; ki < nkeys; ++ki) {
                        const double kt = *reinterpret_cast<const double*>(kb + ki * 0x58u + 0x08);
                        if (!std::isfinite(kt)) continue;
                        const double fv = kt * scale + offset;
                        if (!std::isfinite(fv)) continue;
                        const int32_t fi = static_cast<int32_t>(std::llround(fv));
                        if (fi >= range_start && fi <= range_end && out_cnt < out_cap) {
                            out_buf[out_cnt++] = fi;
                            if (is_cel_ch) ++out_cel_hits;
                            else           ++out_kf_hits;
                        }
                    }
                };

                const auto* container_2d = *reinterpret_cast<const uint8_t* const*>(clip_body + 0x08);
                if (container_2d) {
                    const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(container_2d + 0x30);
                    const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(container_2d + 0x38);
                    if (ch_beg && ch_end > ch_beg) {
                        const ptrdiff_t nch = ch_end - ch_beg;
                        if (nch > 0 && nch <= 2048) {
                            for (ptrdiff_t ci = 0; ci < nch; ++ci) {
                                auto* ch = reinterpret_cast<uint8_t*>(ch_beg[ci].ptr);
                                if (!ch) continue;
                                const bool is_cel_ch = (fn_pwstr_eq_ && cel_param_name_ &&
                                                        fn_pwstr_eq_(ch + 0x08, cel_param_name_, 0) != 0);
                                if (is_cel_ch && !want_cels) continue;
                                if (!is_cel_ch && !want_kfs) continue;
                                extract_channel_keys(ch, is_cel_ch);
                            }
                        }
                    }
                }

                // Also walk 3D pose/bone/camera keyframe channels in [clip_body + 0x18] when keyframes are wanted
                if (want_kfs) {
                    const auto* ch_mgr = *reinterpret_cast<const uint8_t* const*>(clip_body + 0x18);
                    if (ch_mgr) {
                        const auto* param_slots = reinterpret_cast<const BoostSharedPtr*>(ch_mgr + 0x30);
                        for (int k = 0; k < 100; ++k) {
                            const auto* param = reinterpret_cast<const uint8_t*>(param_slots[k].ptr);
                            if (!param) continue;
                            const auto* sub_slots = reinterpret_cast<const BoostSharedPtr*>(param + 0x88);
                            for (int c = 0; c < 9; ++c) {
                                if (sub_slots[c].ptr) {
                                    extract_channel_keys(sub_slots[c].ptr, false);
                                }
                            }
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    void scan_model_tracks_seh(
        void*     model,
        void*     cur_l,
        bool      cur_only,
        uint32_t  kf_kind,
        int32_t   range_start,
        int32_t   range_end,
        double    fps,
        int32_t*  out_buf,
        size_t    out_cap,
        size_t&   out_cnt,
        uint32_t& out_ntracks,
        uint32_t& out_matched,
        uint32_t& out_cel_hits,
        uint32_t& out_kf_hits
    ) const noexcept {
        if (!model || !out_buf) return;
        __try {
            const auto* m = reinterpret_cast<const uint8_t*>(model);
            const auto* tbeg = *reinterpret_cast<const BoostSharedPtr* const*>(m + 0x50);
            const auto* tend = *reinterpret_cast<const BoostSharedPtr* const*>(m + 0x58);
            if (!tbeg || tend <= tbeg) return;
            const ptrdiff_t ntracks = tend - tbeg;
            if (ntracks <= 0 || ntracks > 2048) return;
            out_ntracks = static_cast<uint32_t>(ntracks);

            for (ptrdiff_t i = 0; i < ntracks; ++i) {
                void* track = tbeg[i].ptr;
                if (!track) continue;
                if (cur_only) {
                    if (!cur_l || !fn_track_get_layer_ || !fn_sp_dtor_) continue;
                    BoostSharedPtr sp_l{ nullptr, nullptr };
                    fn_track_get_layer_(track, &sp_l);
                    const bool match = (sp_l.ptr != nullptr) && is_layer_or_ancestor_seh(sp_l.ptr, cur_l);
                    if (sp_l.ptr || sp_l.ctrl) fn_sp_dtor_(&sp_l);
                    if (!match) continue;
                    ++out_matched;
                }
                collect_track_stops_seh(track, kf_kind, range_start, range_end, fps,
                                        out_buf, out_cap, out_cnt, out_cel_hits, out_kf_hits);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    void build_stops_for_scope(
        uint32_t              scope,
        uint32_t              kf_kind,
        int32_t               range_start,
        int32_t               range_end,
        double                fps,
        std::vector<int32_t>& out_stops,
        bool&                 out_used_fallback
    ) const noexcept {
        out_stops.clear();
        out_used_fallback = false;
        if (range_end < range_start) return;

        if (scope == kScopeAllFrames) {
            const int32_t cnt = range_end - range_start + 1;
            out_stops.reserve(static_cast<size_t>(std::min(cnt, 20000)));
            for (int32_t f = range_start; f <= range_end; ++f) out_stops.push_back(f);
            return;
        }

        void* model = active_model_.load(std::memory_order_acquire);
        void* cur_l = current_layer_.load(std::memory_order_acquire);

        static constexpr size_t kBufCap = 8192;
        std::vector<int32_t> scratch(kBufCap);
        uint32_t ntracks = 0, matched = 0, cel_hits = 0, kf_hits = 0;

        auto run_scan = [&](bool cur_only) {
            size_t cnt = 0;
            ntracks = 0; matched = 0; cel_hits = 0; kf_hits = 0;
            scan_model_tracks_seh(model, cur_l, cur_only, kf_kind, range_start, range_end, fps,
                                  scratch.data(), kBufCap, cnt, ntracks, matched, cel_hits, kf_hits);
            out_stops.assign(scratch.begin(), scratch.begin() + static_cast<ptrdiff_t>(cnt));
            std::sort(out_stops.begin(), out_stops.end());
            out_stops.erase(std::unique(out_stops.begin(), out_stops.end()), out_stops.end());
        };

        uint32_t cur_matched = 0;
        if (scope == kScopeCurrentLayer) {
            run_scan(true);
            cur_matched = matched;
            if (out_stops.size() < 2) {
                // Graceful fallback to all layers if current layer has 0 or 1 cel/keyframe
                out_stops.clear();
                run_scan(false);
                if (out_stops.size() >= 2) out_used_fallback = true;
            }
        } else {
            run_scan(false);
        }

        log_scrub_diag("[SCRUB] SCAN scope=%u kind=%u fps=%.2f cur_l=%p ntracks=%u cur_match=%u cel_hits=%u kf_hits=%u stops=%zu fb=%d",
                       scope, kf_kind, fps, cur_l, ntracks, cur_matched, cel_hits, kf_hits,
                       out_stops.size(), out_used_fallback ? 1 : 0);

        if (out_stops.size() < 2) {
            // Final fallback: all integer timeline frames so dragging ALWAYS scrubs!
            out_stops.clear();
            out_used_fallback = true;
            const int32_t cnt = range_end - range_start + 1;
            out_stops.reserve(static_cast<size_t>(std::min(cnt, 20000)));
            for (int32_t f = range_start; f <= range_end; ++f) out_stops.push_back(f);
        }
    }

    static void log_scrub_diag(const char* fmt, ...) noexcept {
        static std::atomic<uint32_t> s_lines{0};
        if (s_lines.fetch_add(1, std::memory_order_relaxed) >= 64u) return;
        char buf[384]{};
        va_list ap;
        va_start(ap, fmt);
        const int n = std::vsnprintf(buf, sizeof(buf) - 2, fmt, ap);
        va_end(ap);
        if (n <= 0) return;
        buf[n]     = '\n';
        buf[n + 1] = '\0';
        HANDLE hf = CreateFileW(paths::scrub_diag_path(),
                                FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            DWORD w = 0;
            WriteFile(hf, buf, static_cast<DWORD>(n + 1), &w, nullptr);
            CloseHandle(hf);
        }
    }

    enum ScrubModifier : uint32_t {
        kModAlt       = 0,
        kModCtrl      = 1,
        kModShift     = 2,
        kModAltShift  = 3,
        kModCtrlAlt   = 4,
        kModCtrlShift = 5,
        kModNone      = 6,
    };

    static bool is_scrub_modifier_held(uint32_t mod, bool& out_uses_alt) noexcept {
        const bool alt   = ((GetKeyState(VK_MENU)    & 0x8000) != 0) || ((GetAsyncKeyState(VK_MENU)    & 0x8000) != 0);
        const bool ctrl  = ((GetKeyState(VK_CONTROL) & 0x8000) != 0) || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        const bool shift = ((GetKeyState(VK_SHIFT)   & 0x8000) != 0) || ((GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0);
        out_uses_alt = false;
        switch (mod) {
            case kModAlt:       out_uses_alt = true;  return alt;
            case kModCtrl:      return ctrl;
            case kModShift:     return shift;
            case kModAltShift:  out_uses_alt = true;  return alt && shift;
            case kModCtrlAlt:   out_uses_alt = true;  return ctrl && alt;
            case kModCtrlShift: return ctrl && shift;
            case kModNone:      return true;
            default:            out_uses_alt = true;  return alt;
        }
    }

    uint32_t resolve_live_scope(const TurboConfig& cfg, uint32_t scrub_mod) const noexcept {
        if (cfg.playback_scrub_quick_switch == 0) { // quick-switch using unused modifiers!
            const bool shift_down = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
            const bool ctrl_down  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool alt_down   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
            switch (scrub_mod) {
                case kModCtrl:
                    if (alt_down)   return kScopeAllFrames;
                    if (shift_down) return kScopeAllLayers;
                    break;
                case kModShift:
                    if (ctrl_down)  return kScopeAllFrames;
                    if (alt_down)   return kScopeAllLayers;
                    break;
                case kModAltShift:
                    if (ctrl_down)  return kScopeAllFrames;
                    break;
                case kModCtrlAlt:
                    if (shift_down) return kScopeAllLayers;
                    break;
                case kModCtrlShift:
                    if (alt_down)   return kScopeAllFrames;
                    break;
                case kModAlt:
                case kModNone:
                default:
                    if (ctrl_down)  return kScopeAllFrames;
                    if (shift_down) return kScopeAllLayers;
                    break;
            }
        }
        return cfg.playback_scrub_mode;
    }

    bool is_mgr_playing_seh(void* mgr) const noexcept {
        if (!mgr) return false;
        __try {
            // Verified at 0x142492640 (PlayMgr::IsPlaying): cmp qword ptr [rcx+0x78], 0; setne al
            return (*reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(mgr) + 0x78)) != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool is_point_on_canvas(HWND msg_hwnd, POINT pt, HWND turbo_panel_hwnd) const noexcept {
        if (!msg_hwnd || msg_hwnd == turbo_panel_hwnd) return false;
        if (turbo_panel_hwnd && IsChild(turbo_panel_hwnd, msg_hwnd)) return false;

        // Reject clicks over any floating palette, popup, or modal dialog overlapping the canvas.
        const HWND pt_hwnd = WindowFromPoint(pt);
        if (pt_hwnd && pt_hwnd != msg_hwnd && !IsChild(msg_hwnd, pt_hwnd) && !IsChild(pt_hwnd, msg_hwnd)) {
            return false;
        }

        const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (!ch || !IsWindow(ch)) return false;
        const bool hwnd_match = (msg_hwnd == ch) || IsChild(ch, msg_hwnd) || IsChild(msg_hwnd, ch);
        if (!hwnd_match) return false;

        // Convert screen point into primary canvas HWND client coords and require it to sit
        // strictly inside the active CanvasViewRenderer viewport (never on Timeline Play/Stop,
        // Command Bar, Layer palette, Tool Property, or Menu Bar!).
        POINT cli_pt = pt;
        if (!ScreenToClient(ch, &cli_pt)) return false;

        RECT tl_rc{};
        const bool has_tl = (timeline_exclude_query_ != nullptr) && timeline_exclude_query_(tl_rc);

        bool has_vp = canvas_vp_valid_.load(std::memory_order_acquire);
        RECT vp_rc{};
        if (has_vp) {
            const HWND vp_h = canvas_vp_hwnd_.load(std::memory_order_acquire);
            if (vp_h && vp_h != ch) {
                has_vp = false;
            } else {
                vp_rc.left   = canvas_vp_x0_.load(std::memory_order_relaxed);
                vp_rc.top    = canvas_vp_y0_.load(std::memory_order_relaxed);
                vp_rc.right  = canvas_vp_x1_.load(std::memory_order_relaxed);
                vp_rc.bottom = canvas_vp_y1_.load(std::memory_order_relaxed);
            }
        }
        if (!is_client_point_in_canvas_viewport(cli_pt, has_vp, vp_rc, has_tl, tl_rc)) {
            ui_clicks_passed_through_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    void show_click_hud(const wchar_t* text, const TurboConfigExt& ext) noexcept {
        if (!ext.playback_click_hud || !text) return;
        wcsncpy_s(click_hud_text_, text, _TRUNCATE);
        click_hud_force_.store(false, std::memory_order_relaxed);
        click_hud_until_ms_.store(GetTickCount64() + 1400ULL, std::memory_order_release);
        click_hud_needs_erase_.store(true, std::memory_order_release);
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && IsWindow(ch)) {
            RECT cr{};
            if (GetClientRect(ch, &cr) && cr.right > 0 && cr.bottom > 0) {
                RECT hud_rc{ 0, 0, cr.right, (cr.bottom < 96) ? cr.bottom : 96 };
                InvalidateRect(ch, &hud_rc, FALSE);
            } else {
                InvalidateRect(ch, nullptr, FALSE);
            }
        }
    }

public:
    // Synchronized playback stop at exact frame: calls CSP's official PlayMgr::Stop (0x142EE3C00)
    // whenever [PlayMgr + 0x78] != nullptr so PlayMgr clears its active session, restores onion
    // skin/grid/precache mode, and flips the Timeline Play/Stop button back to "Play" even when
    // Loop Play (g_loop_play == 1) is enabled! Then pins the playhead to target_frame (protecting
    // against CSP's "Return to start frame after playback" jumping away from the paused/scrubbed frame).
    bool stop_playback_at_frame_seh(int32_t target_frame) noexcept {
        void* mgr    = active_play_mgr_.load(std::memory_order_acquire);
        void* player = active_player_.load(std::memory_order_acquire);
        void* tl     = active_tl_.load(std::memory_order_acquire);

        bool used_mgr = false;
        if (mgr && orig_stop_mgr_ && is_mgr_playing_seh(mgr)) {
            in_internal_stop_mgr_.store(true, std::memory_order_release);
            __try {
                orig_stop_mgr_(mgr);
                used_mgr = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                used_mgr = false;
            }
            in_internal_stop_mgr_.store(false, std::memory_order_release);
            if (used_mgr) {
                mgr_synced_stops_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        // Ensure PWTimeLinePlayer itself is stopped if PlayMgr didn't own it or failed.
        if (player && is_player_playing_seh(player) && orig_emit_frame_) {
            __try {
                orig_emit_frame_(player, static_cast<double>(target_frame), 1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            return true;
        }

        // Pin exact paused/scrubbed frame (overrides StopPlayCmd's optional jump-to-start only when needed).
        if (used_mgr) {
            int32_t s_a = 0, e_a = 0, c_a = target_frame;
            double fps_a = 24.0;
            const bool have_after = read_playback_range_seh(player, tl, s_a, e_a, c_a, fps_a);
            if (have_after && c_a == target_frame) {
                return true;
            }
        }
        if (player && orig_emit_frame_) {
            __try {
                orig_emit_frame_(player, static_cast<double>(target_frame), used_mgr ? 0 : 1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            return true;
        }
        if (tl && orig_set_frame_) {
            __try {
                orig_set_frame_(tl, static_cast<double>(target_frame));
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            return true;
        }
        return used_mgr;
    }

    bool resume_playback_seh() noexcept {
        void* player = active_player_.load(std::memory_order_acquire);
        if (player && is_player_playing_seh(player)) return true;

        // If PlayMgr was left with a stale active session while player is stopped, clear it first
        // so CSP's official Play/Stop command enters StartMgr cleanly on the very first dispatch!
        void* mgr = active_play_mgr_.load(std::memory_order_acquire);
        if (mgr && orig_stop_mgr_ && is_mgr_playing_seh(mgr)) {
            in_internal_stop_mgr_.store(true, std::memory_order_release);
            __try { orig_stop_mgr_(mgr); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            in_internal_stop_mgr_.store(false, std::memory_order_release);
            play_stop_desync_fixes_.fetch_add(1, std::memory_order_relaxed);
        }

        // Preferred path: invoke CSP's official "animationplaystop" command so StartMgr (0x142EE2BF0)
        // sets [PlayMgr + 0x78], flips the Play/Stop button to Stop, and keeps Play/Stop 100% synced!
        if (toggle_play_stop_cmd_) {
            bool ok = false;
            __try {
                ok = toggle_play_stop_cmd_();
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }
            if (ok) {
                cmd_synced_resumes_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }

        // Fallback if command dispatcher is unavailable
        void* ctrl = active_ctrl_.load(std::memory_order_acquire);
        if (!ctrl || !orig_ctrl_start_) return false;
        const int32_t a2 = has_start_args_.load(std::memory_order_acquire) ? last_start_a2_.load(std::memory_order_relaxed) : 0;
        const int32_t a3 = has_start_args_.load(std::memory_order_acquire) ? last_start_a3_.load(std::memory_order_relaxed) : 0;
        const int32_t a4 = has_start_args_.load(std::memory_order_acquire) ? last_start_a4_.load(std::memory_order_relaxed) : 1;
        __try {
            orig_ctrl_start_(ctrl, a2, a3, a4);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

private:
    int32_t step_cel_direction(int32_t dir, int32_t r_start, int32_t r_end, int32_t r_cur, double r_fps) const noexcept {
        std::vector<int32_t> stops;
        bool fb = false;
        build_stops_for_scope(kScopeCurrentLayer, kKindCelsOnly, r_start, r_end, r_fps, stops, fb);
        if (stops.empty()) return r_cur;
        const int32_t n = static_cast<int32_t>(stops.size());
        if (dir > 0) {
            for (int32_t i = 0; i < n; ++i) {
                if (stops[static_cast<size_t>(i)] > r_cur) return stops[static_cast<size_t>(i)];
            }
            return stops[0];
        } else {
            for (int32_t i = n - 1; i >= 0; --i) {
                if (stops[static_cast<size_t>(i)] < r_cur) return stops[static_cast<size_t>(i)];
            }
            return stops[static_cast<size_t>(n - 1)];
        }
    }

    void execute_playback_action(uint32_t action, bool is_rmb, const TurboConfigExt& ext) noexcept {
        void* player = active_player_.load(std::memory_order_acquire);
        void* tl     = active_tl_.load(std::memory_order_acquire);
        const bool playing = is_player_playing_seh(player);

        int32_t r_start = 0, r_end = 0, r_cur = 0;
        double r_fps = 24.0;
        if (!read_playback_range_seh(player, tl, r_start, r_end, r_cur, r_fps)) return;

        int32_t loop_in = r_start, loop_out = r_end;
        uint32_t loop_scrub = 2;
        const bool has_temp_loop = (temp_loop_query_ && temp_loop_query_(tl, loop_in, loop_out, loop_scrub) && loop_out >= loop_in);
        if (has_temp_loop) {
            loop_in  = std::clamp(loop_in, r_start, r_end);
            loop_out = std::clamp(loop_out, loop_in, r_end);
        }

        wchar_t msg[128]{};
        auto do_pause_at = [&](int32_t frame, const wchar_t* prefix) {
            stop_playback_at_frame_seh(frame);
            std::swprintf(msg, 128, L"%ls \x2014 Frame %d", prefix, frame + 1);
            show_click_hud(msg, ext);
        };

        auto do_jump_start = [&]() {
            const int32_t target = has_temp_loop ? loop_in : r_start;
            if (player && orig_emit_frame_) {
                __try { orig_emit_frame_(player, static_cast<double>(target), 0); } __except (EXCEPTION_EXECUTE_HANDLER) {}
                if (playing) reanchor_player_clock_seh(player, static_cast<double>(target));
            } else if (tl && orig_set_frame_) {
                __try { orig_set_frame_(tl, static_cast<double>(target)); } __except (EXCEPTION_EXECUTE_HANDLER) {}
            }
            std::swprintf(msg, 128, L"%ls \x2014 Frame %d",
                          has_temp_loop ? L"Loop Start" : L"Restarted", target + 1);
            show_click_hud(msg, ext);
        };

        if (!is_rmb) {
            switch (action) {
                case kLmbPauseKeep:
                    if (playing) do_pause_at(r_cur, L"Paused");
                    break;
                case kLmbTogglePlayPause:
                    if (playing) {
                        do_pause_at(r_cur, L"Paused");
                    } else if (resume_playback_seh()) {
                        std::swprintf(msg, 128, L"Playing \x2014 Frame %d", r_cur + 1);
                        show_click_hud(msg, ext);
                    }
                    break;
                case kLmbPauseStepNextCel: {
                    const int32_t lo = has_temp_loop ? loop_in : r_start;
                    const int32_t hi = has_temp_loop ? loop_out : r_end;
                    const int32_t nf = step_cel_direction(+1, lo, hi, r_cur, r_fps);
                    do_pause_at(nf, L"Next Cel");
                    break;
                }
                case kLmbJumpLoopStart:
                    do_jump_start();
                    break;
                default:
                    break;
            }
        } else {
            switch (action) {
                case kRmbTogglePlayPause:
                    if (playing) {
                        do_pause_at(r_cur, L"Paused");
                    } else if (resume_playback_seh()) {
                        std::swprintf(msg, 128, L"Playing \x2014 Frame %d", r_cur + 1);
                        show_click_hud(msg, ext);
                    }
                    break;
                case kRmbJumpLoopStart:
                    do_jump_start();
                    break;
                case kRmbPauseStepPrevCel: {
                    const int32_t lo = has_temp_loop ? loop_in : r_start;
                    const int32_t hi = has_temp_loop ? loop_out : r_end;
                    const int32_t pf = step_cel_direction(-1, lo, hi, r_cur, r_fps);
                    do_pause_at(pf, L"Prev Cel");
                    break;
                }
                default:
                    break;
            }
        }
    }

    bool try_handle_playback_rmb(const MSG* msg, const TurboConfigExt& ext, HWND turbo_panel_hwnd) noexcept {
        void* player = active_player_.load(std::memory_order_acquire);
        if (!is_player_playing_seh(player)) return false;
        POINT pt{};
        GetCursorPos(&pt);
        if (!is_point_on_canvas(msg->hwnd, pt, turbo_panel_hwnd)) return false;
        execute_playback_action(ext.playback_rmb_action, true, ext);
        swallow_next_rmb_up_.store(true, std::memory_order_release);
        return true;
    }

    void finish_pending_click(const TurboConfig& /*cfg*/, const TurboConfigExt& ext) noexcept {
        if (!click_pending_.exchange(false, std::memory_order_acq_rel)) return;
        if (click_hwnd_ && GetCapture() == click_hwnd_) {
            ReleaseCapture();
        }
        const ClickMode mode = click_mode_;
        click_hwnd_ = nullptr;
        click_mode_ = kClickNone;

        if (mode == kClickAltResume) {
            execute_playback_action(kLmbTogglePlayPause, false, ext);
        } else if (mode == kClickLmbPlayback && ext.playback_lmb_action != kLmbOff) {
            execute_playback_action(ext.playback_lmb_action, false, ext);
        }
    }

    void cancel_pending_click() noexcept {
        if (!click_pending_.exchange(false, std::memory_order_acq_rel)) return;
        if (click_hwnd_ && GetCapture() == click_hwnd_) {
            ReleaseCapture();
        }
        click_hwnd_ = nullptr;
        click_mode_ = kClickNone;
    }

    bool try_begin_click_or_drag(
        const MSG*            msg,
        const TurboConfig&    cfg,
        const TurboConfigExt& ext,
        HWND                  turbo_panel_hwnd
    ) noexcept {
        // v3.7.33: 0-syscall fast exit on every brush pen-down while paused!
        // When playback is NOT running and neither paused-scrub-continue, Always-mode, nor
        // Alt-Click-Resume is active, nothing below can ever trigger -> skip GetCursorPos,
        // WindowFromPoint, and 3x GetAsyncKeyState completely!
        void* player = active_player_.load(std::memory_order_acquire);
        const bool playing = is_player_playing_seh(player);
        const bool paused_cont = paused_by_scrub_.load(std::memory_order_acquire);
        if (!playing && !paused_cont &&
            !(cfg.feature_playback_scrub && cfg.playback_scrub_trigger == kTrigAltLmbAlways) &&
            !ext.playback_alt_click_resume) {
            return false;
        }

        POINT pt{};
        GetCursorPos(&pt);
        if (!is_point_on_canvas(msg->hwnd, pt, turbo_panel_hwnd)) return false;

        void* tl     = active_tl_.load(std::memory_order_acquire);
        const bool space_down = ((GetKeyState(VK_SPACE) & 0x8000) != 0) ||
                                ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0);
        if (should_yield_click_to_pan(space_down, msg->message)) return false;

        const bool alt_down = ((GetKeyState(VK_MENU) & 0x8000) != 0) ||
                              ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0);
        const bool ctrl_down  = ((GetKeyState(VK_CONTROL) & 0x8000) != 0) ||
                                ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        const bool shift_down = ((GetKeyState(VK_SHIFT) & 0x8000) != 0) ||
                                ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);

        const uint32_t mod_id = std::min<uint32_t>(ext.playback_scrub_modifier, 6u);
        bool mod_uses_alt = false;
        const bool scrub_mod_held = (mod_id != kModNone) && is_scrub_modifier_held(mod_id, mod_uses_alt);
        const bool plain_scrub_mode = (mod_id == kModNone) ||
                                      ext.playback_lmb_drag_scrub ||
                                      (cfg.playback_scrub_trigger == kTrigLmbPlayback);

        if (scrub_mod_held) {
            if (playing) {
                if (cfg.feature_playback_scrub) {
                    return begin_drag_internal(msg->hwnd, pt, mod_uses_alt, cfg, ext, false);
                }
                return false;
            }
            // Paused + Alt+LMB quick-resume (only when Alt is held alone; promotes to scrub on drag!)
            if (ext.playback_alt_click_resume && alt_down && !ctrl_down && !shift_down &&
                (player || tl || active_ctrl_.load(std::memory_order_acquire))) {
                click_hwnd_   = msg->hwnd;
                click_anchor_ = pt;
                click_mode_   = kClickAltResume;
                suppress_alt_keyup_.store(true, std::memory_order_relaxed);
                click_pending_.store(true, std::memory_order_release);
                SetCapture(msg->hwnd);
                return true;
            }
            // v3.7.6: Allow continuing to scrub after mouse-lift when On-Release=Pause paused playback,
            // as well as Always mode — so lifting mouse/pen mid-scrub never locks out further scrubbing!
            if (should_allow_paused_scrub_continue(
                    cfg.feature_playback_scrub, cfg.playback_scrub_trigger, playing, paused_cont, scrub_mod_held)) {
                return begin_drag_internal(msg->hwnd, pt, mod_uses_alt, cfg, ext, paused_cont);
            }
            log_scrub_diag("[SCRUB] REJECT paused msg=0x%X hwnd=%p ch=%p player=%p playing=%d trig=%u paused_cont=%d",
                           msg->message, msg->hwnd, canvas_hwnd_.load(std::memory_order_relaxed),
                           player, playing ? 1 : 0, cfg.playback_scrub_trigger, paused_cont ? 1 : 0);
            return false;
        }

        // Plain canvas click while paused (without scrub modifier) means user resumed drawing/editing:
        // clear paused_by_scrub_ so Alt+LMB returns to CSP's native Eyedropper tool!
        if (!playing) {
            paused_by_scrub_.store(false, std::memory_order_release);
        }

        // Paused + Alt-Click Resume when scrub modifier isn't Alt
        if (!playing && ext.playback_alt_click_resume && alt_down && !ctrl_down && !shift_down &&
            (player || tl || active_ctrl_.load(std::memory_order_acquire))) {
            click_hwnd_   = msg->hwnd;
            click_anchor_ = pt;
            click_mode_   = kClickAltResume;
            suppress_alt_keyup_.store(true, std::memory_order_relaxed);
            click_pending_.store(true, std::memory_order_release);
            SetCapture(msg->hwnd);
            return true;
        }

        // Plain LMB (without scrub modifier): ONLY intercept during active playback!
        if (!playing) return false;

        const bool want_click = (ext.playback_lmb_action != kLmbOff);
        const bool want_drag  = cfg.feature_playback_scrub && plain_scrub_mode;
        if (!want_click && !want_drag) return false;

        if (want_click) {
            click_hwnd_   = msg->hwnd;
            click_anchor_ = pt;
            click_mode_   = kClickLmbPlayback;
            click_pending_.store(true, std::memory_order_release);
            SetCapture(msg->hwnd);
            return true;
        }
        return begin_drag_internal(msg->hwnd, pt, false, cfg, ext);
    }

    bool begin_drag_internal(HWND hwnd, POINT pt, bool alt_down, const TurboConfig& cfg, const TurboConfigExt& ext, bool continued_pause = false) noexcept {
        void* player = active_player_.load(std::memory_order_acquire);
        void* tl     = active_tl_.load(std::memory_order_acquire);
        const bool playing = is_player_playing_seh(player);
        if (!player && !tl) {
            log_scrub_diag("[SCRUB] REJECT no_player_or_tl hwnd=%p", hwnd);
            return false;
        }

        int32_t r_start = 0, r_end = 0, r_cur = 0;
        double r_fps = 24.0;
        if (!read_playback_range_seh(player, tl, r_start, r_end, r_cur, r_fps) || r_end <= r_start) {
            log_scrub_diag("[SCRUB] REJECT bad_range player=%p tl=%p start=%d end=%d", player, tl, r_start, r_end);
            return false;
        }

        // Feature 10 integration: honor active Temporary Timeline Loop Points during scrubbing!
        drag_override_edge_ = false;
        drag_edge_mode_     = cfg.playback_scrub_edge;
        int32_t loop_in = 0, loop_out = 0;
        uint32_t loop_scrub_mode = 2;
        if (temp_loop_query_ && temp_loop_query_(tl, loop_in, loop_out, loop_scrub_mode)) {
            if (loop_scrub_mode == 0 || loop_scrub_mode == 1) {
                const int32_t clamped_in  = std::clamp(loop_in, r_start, r_end);
                const int32_t clamped_out = std::clamp(loop_out, clamped_in, r_end);
                if (clamped_out > clamped_in) {
                    r_start = clamped_in;
                    r_end   = clamped_out;
                    if (r_cur < r_start) r_cur = r_start;
                    if (r_cur > r_end)   r_cur = r_end;
                    drag_override_edge_ = true;
                    drag_edge_mode_     = (loop_scrub_mode == 0) ? kEdgeLoop : kEdgeClamp;
                }
            }
        }

        const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        drag_hwnd_        = hwnd;
        drag_player_      = player;
        drag_tl_          = tl;
        drag_was_playing_     = playing;
        drag_continued_pause_ = continued_pause;
        drag_range_start_     = r_start;
        drag_range_end_   = r_end;
        drag_fps_         = r_fps;
        drag_start_frame_ = r_cur;
        drag_cur_frame_   = r_cur;
        drag_anchor_x_    = pt.x;
        drag_scope_       = resolve_live_scope(cfg, ext.playback_scrub_modifier);
        drag_kf_kind_     = cfg.playback_scrub_kf_kind;
        drag_moves_logged_= 0;

        bool fb = false;
        build_stops_for_scope(drag_scope_, drag_kf_kind_, r_start, r_end, r_fps, drag_stops_, fb);
        drag_stop_idx_ = find_nearest_stop_idx(drag_stops_, r_cur);

        log_scrub_diag("[SCRUB] BEGIN hwnd=%p ch=%p player=%p model=%p range=%d..%d cur=%d scope=%u stops=%zu fb=%d pt.x=%ld",
                       hwnd, ch, player, active_model_.load(std::memory_order_relaxed),
                       r_start, r_end, r_cur, drag_scope_, drag_stops_.size(), fb ? 1 : 0, pt.x);

        hud_cur_frame_.store(r_cur, std::memory_order_relaxed);
        hud_end_frame_.store(r_end, std::memory_order_relaxed);
        hud_active_scope_.store(drag_scope_, std::memory_order_relaxed);
        hud_active_kind_.store(drag_kf_kind_, std::memory_order_relaxed);
        hud_stop_idx_.store(drag_stop_idx_, std::memory_order_relaxed);
        hud_stop_count_.store(static_cast<int32_t>(drag_stops_.size()), std::memory_order_relaxed);
        hud_fallback_.store(fb, std::memory_order_relaxed);

        if (alt_down) {
            suppress_alt_keyup_.store(true, std::memory_order_relaxed);
        }

        drag_active_.store(true, std::memory_order_release);
        bug_report::record_event(bug_report::EvtSrc::Scrub, "scrub drag started");
        SetCapture(drag_hwnd_);

        HWND paint_h = (ch && IsWindow(ch)) ? ch : drag_hwnd_;
        InvalidateRect(paint_h, nullptr, FALSE);
        return true;
    }

    static int32_t find_nearest_stop_idx(const std::vector<int32_t>& stops, int32_t frame) noexcept {
        if (stops.empty()) return 0;
        auto it = std::lower_bound(stops.begin(), stops.end(), frame);
        if (it == stops.end()) return static_cast<int32_t>(stops.size()) - 1;
        if (it == stops.begin()) return 0;
        const int32_t hi = *it;
        const int32_t lo = *(it - 1);
        return (frame - lo <= hi - frame) ? static_cast<int32_t>((it - 1) - stops.begin())
                                          : static_cast<int32_t>(it - stops.begin());
    }

    void emit_target_frame(int32_t frame, bool stop_first) noexcept {
        if (drag_player_ && orig_emit_frame_) {
            __try {
                orig_emit_frame_(drag_player_, static_cast<double>(frame), stop_first ? 1 : 0);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
            if (!stop_first && drag_was_playing_) {
                reanchor_player_clock_seh(drag_player_, static_cast<double>(frame));
            }
        } else if (drag_tl_ && orig_set_frame_) {
            __try {
                orig_set_frame_(drag_tl_, static_cast<double>(frame));
            } __except (EXCEPTION_EXECUTE_HANDLER) {
            }
        }
        // Pump pending WM_PAINT immediately so continuous WM_MOUSEMOVE never starves canvas rendering!
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        HWND paint_h = (ch && IsWindow(ch)) ? ch : drag_hwnd_;
        if (paint_h && IsWindow(paint_h)) {
            InvalidateRect(paint_h, nullptr, FALSE);
            static thread_local bool t_in_scrub_paint = false;
            if (!t_in_scrub_paint) {
                t_in_scrub_paint = true;
                MSG pm{};
                int pumped = 0;
                while (pumped < 3 && PeekMessageW(&pm, nullptr, WM_PAINT, WM_PAINT, PM_REMOVE)) {
                    if (pm.message == WM_QUIT) {
                        PostQuitMessage(static_cast<int>(pm.wParam));
                        break;
                    }
                    DispatchMessageW(&pm);
                    ++pumped;
                }
                t_in_scrub_paint = false;
            }
        }
    }

    void update_drag(int32_t cur_x, const TurboConfig& cfg, const TurboConfigExt& ext) noexcept {
        if (!drag_active_.load(std::memory_order_acquire)) return;

        const uint32_t new_scope = resolve_live_scope(cfg, ext.playback_scrub_modifier);
        if (new_scope != drag_scope_ || cfg.playback_scrub_kf_kind != drag_kf_kind_) {
            drag_scope_   = new_scope;
            drag_kf_kind_ = cfg.playback_scrub_kf_kind;
            bool fb = false;
            build_stops_for_scope(drag_scope_, drag_kf_kind_, drag_range_start_, drag_range_end_, drag_fps_, drag_stops_, fb);
            drag_stop_idx_ = find_nearest_stop_idx(drag_stops_, drag_cur_frame_);
            drag_anchor_x_ = cur_x; // re-anchor cleanly on live mode switch -> zero jump!
            hud_active_scope_.store(drag_scope_, std::memory_order_relaxed);
            hud_active_kind_.store(drag_kf_kind_, std::memory_order_relaxed);
            hud_stop_idx_.store(drag_stop_idx_, std::memory_order_relaxed);
            hud_stop_count_.store(static_cast<int32_t>(drag_stops_.size()), std::memory_order_relaxed);
            hud_fallback_.store(fb, std::memory_order_relaxed);
            if (drag_hwnd_) InvalidateRect(drag_hwnd_, nullptr, FALSE);
        }

        const int32_t n = static_cast<int32_t>(drag_stops_.size());
        if (n <= 0) return;

        int32_t px_step = static_cast<int32_t>(cfg.playback_scrub_px_per_step);
        if (px_step < 4) px_step = 4;
        if (px_step > 120) px_step = 120;

        const int32_t raw_dx = cur_x - drag_anchor_x_;
        const int32_t steps = raw_dx / px_step;
        if (steps == 0) return;

        // Advance anchor by exact consumed pixels so sub-step residual stays smooth!
        drag_anchor_x_ += steps * px_step;

        int32_t next_idx = drag_stop_idx_ + steps;
        const uint32_t edge_mode = drag_override_edge_ ? drag_edge_mode_ : cfg.playback_scrub_edge;
        if (edge_mode == kEdgeLoop) {
            next_idx = ((next_idx % n) + n) % n;
        } else {
            if (next_idx < 0) next_idx = 0;
            if (next_idx >= n) next_idx = n - 1;
        }

        drag_stop_idx_ = next_idx;
        const int32_t target_frame = drag_stops_[static_cast<size_t>(next_idx)];
        hud_stop_idx_.store(drag_stop_idx_, std::memory_order_relaxed);

        if (target_frame != drag_cur_frame_) {
            if (drag_moves_logged_ < 4) {
                ++drag_moves_logged_;
                log_scrub_diag("[SCRUB] MOVE cur_x=%d steps=%d frame %d -> %d (idx %d/%d)",
                               cur_x, steps, drag_cur_frame_, target_frame, next_idx + 1, n);
            }
            drag_cur_frame_ = target_frame;
            hud_cur_frame_.store(target_frame, std::memory_order_relaxed);
            emit_target_frame(target_frame, false);
        }
    }

    void finish_drag(const TurboConfig& cfg, bool force_cancel) noexcept {
        if (!drag_active_.exchange(false, std::memory_order_acq_rel)) return;
        bug_report::record_event(bug_report::EvtSrc::Scrub, "scrub drag ended (cancel=%d)", force_cancel ? 1 : 0);
        log_scrub_diag("[SCRUB] END cancel=%d final_frame=%d was_playing=%d",
                       force_cancel ? 1 : 0, drag_cur_frame_, drag_was_playing_ ? 1 : 0);
        if (GetCapture() == drag_hwnd_) {
            ReleaseCapture();
        }

        if (force_cancel || cfg.playback_scrub_on_release == kReleaseSnapBack) {
            paused_by_scrub_.store(false, std::memory_order_release);
            drag_cur_frame_ = drag_start_frame_;
            emit_target_frame(drag_start_frame_, false);
        } else if (cfg.playback_scrub_on_release == kReleasePause && (drag_was_playing_ || drag_continued_pause_)) {
            if (drag_was_playing_) {
                stop_playback_at_frame_seh(drag_cur_frame_);
            }
            paused_by_scrub_.store(true, std::memory_order_release);
        } else if (drag_was_playing_ && drag_player_) {
            // Seamless resume from scrubbed frame!
            paused_by_scrub_.store(false, std::memory_order_release);
            reanchor_player_clock_seh(drag_player_, static_cast<double>(drag_cur_frame_));
        } else {
            paused_by_scrub_.store(false, std::memory_order_release);
        }

        if (drag_hwnd_) {
            InvalidateRect(drag_hwnd_, nullptr, FALSE);
        }
        drag_hwnd_            = nullptr;
        drag_player_          = nullptr;
        drag_tl_              = nullptr;
        drag_continued_pause_ = false;
    }

    void abort_drag() noexcept {
        if (!drag_active_.exchange(false, std::memory_order_acq_rel)) return;
        bug_report::record_event(bug_report::EvtSrc::Scrub, "scrub drag aborted");
        paused_by_scrub_.store(false, std::memory_order_release);
        if (drag_hwnd_ && GetCapture() == drag_hwnd_) {
            ReleaseCapture();
        }
        if (drag_hwnd_) {
            InvalidateRect(drag_hwnd_, nullptr, FALSE);
        }
        drag_hwnd_            = nullptr;
        drag_player_          = nullptr;
        drag_tl_              = nullptr;
        drag_continued_pause_ = false;
    }

    uint8_t*             exe_base_           = nullptr;
    TimelineGetClockNsFn fn_get_clock_ns_    = nullptr;
    TimelineEndFrameFn   fn_tl_end_frame_    = nullptr;
    TrackGetLayerFn      fn_track_get_layer_ = nullptr;
    SpDtorFn2            fn_sp_dtor_         = nullptr;
    PwStrEqFn            fn_pwstr_eq_        = nullptr;
    ClipGetSpeedFn       fn_clip_speed_      = nullptr;
    const void*          cel_param_name_     = nullptr;
    TimelineEmitFrameFn2 orig_emit_frame_       = nullptr;
    TimelineSetFrameFn2  orig_set_frame_        = nullptr;
    TimelineCtrlStartFn  orig_ctrl_start_       = nullptr;
    PlayMgrStopFn        orig_stop_mgr_         = nullptr;
    TogglePlayStopCmdFn  toggle_play_stop_cmd_  = nullptr;
    ExcludeRectQueryFn   timeline_exclude_query_= nullptr;
    TempLoopQueryFn      temp_loop_query_       = nullptr;

    std::atomic<void*>   active_play_mgr_{nullptr};
    std::atomic<bool>    in_internal_stop_mgr_{false};
    std::atomic<void*>   active_ctrl_{nullptr};
    std::atomic<int32_t> last_start_a2_{0};
    std::atomic<int32_t> last_start_a3_{0};
    std::atomic<int32_t> last_start_a4_{1};
    std::atomic<bool>    has_start_args_{false};
    std::atomic<void*>   active_model_{nullptr};
    std::atomic<void*>   active_player_{nullptr};
    std::atomic<void*>   active_tl_{nullptr};
    std::atomic<void*>   current_layer_{nullptr};
    std::atomic<HWND>    canvas_hwnd_{nullptr};
    std::atomic<int64_t> canvas_hwnd_area_{0};
    std::atomic<uint64_t> canvas_hwnd_time_{0};
    std::atomic<HWND>    canvas_vp_hwnd_{nullptr};
    std::atomic<int32_t> canvas_vp_x0_{0};
    std::atomic<int32_t> canvas_vp_y0_{0};
    std::atomic<int32_t> canvas_vp_x1_{0};
    std::atomic<int32_t> canvas_vp_y1_{0};
    std::atomic<bool>    canvas_vp_valid_{false};
    mutable std::atomic<uint64_t> ui_clicks_passed_through_{0};
    std::atomic<uint64_t> play_stop_desync_fixes_{0};
    std::atomic<uint64_t> mgr_synced_stops_{0};
    std::atomic<uint64_t> cmd_synced_resumes_{0};

    enum ClickMode : uint8_t { kClickNone = 0, kClickLmbPlayback = 1, kClickAltResume = 2 };
    std::atomic<bool>    click_pending_{false};
    std::atomic<bool>    swallow_next_rmb_up_{false};
    HWND                 click_hwnd_         = nullptr;
    POINT                click_anchor_{ 0, 0 };
    ClickMode            click_mode_         = kClickNone;
    mutable wchar_t      click_hud_text_[128]{};
    std::atomic<uint64_t> click_hud_until_ms_{0};
    std::atomic<bool>     click_hud_force_{false};
    mutable std::atomic<bool> click_hud_needs_erase_{false};

    std::atomic<bool>    drag_active_{false};
    std::atomic<bool>    suppress_alt_keyup_{false};
    std::atomic<bool>    paused_by_scrub_{false};
    bool                 drag_override_edge_   = false;
    uint32_t             drag_edge_mode_       = kEdgeLoop;
    HWND                 drag_hwnd_            = nullptr;
    void*                drag_player_          = nullptr;
    void*                drag_tl_              = nullptr;
    bool                 drag_was_playing_     = false;
    bool                 drag_continued_pause_ = false;
    int32_t              drag_range_start_ = 0;
    int32_t              drag_range_end_   = 0;
    double               drag_fps_         = 24.0;
    int32_t              drag_start_frame_ = 0;
    int32_t              drag_cur_frame_   = 0;
    int32_t              drag_anchor_x_    = 0;
    int32_t              drag_stop_idx_    = 0;
    uint32_t             drag_scope_        = kScopeCurrentLayer;
    uint32_t             drag_kf_kind_      = kKindCelsOnly;
    int                  drag_moves_logged_ = 0;
    std::vector<int32_t> drag_stops_;

    std::atomic<int32_t>  hud_cur_frame_{0};
    std::atomic<int32_t>  hud_end_frame_{0};
    std::atomic<uint32_t> hud_active_scope_{kScopeCurrentLayer};
    std::atomic<uint32_t> hud_active_kind_{kKindCelsOnly};
    std::atomic<int32_t>  hud_stop_idx_{0};
    std::atomic<int32_t>  hud_stop_count_{0};
    std::atomic<bool>     hud_fallback_{false};
};

} // namespace csp_turbo
