#pragma once

#include "config_and_stats.hpp"
#include "ui_turbo_engines.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// Smooth Viewport Zoom & Rotate Engine (v3.5.0)
//
// Verified CLIPStudioPaint.exe (SHA-256 6a80a8ff...) ABIs:
//   - CanvasView::SetZoomCore     @ 0x142AAF840 (callee-owned BoostSharedPtr* view, double scale_pct, int32_t is_rel, const int32_t* anchor_pt)
//   - CanvasView::SetRotationCore @ 0x142AAD610 (callee-owned BoostSharedPtr* view, double angle_deg, int32_t is_rel)
//   - CanvasView::GetScale        @ 0x142AA2360 (callee-owned BoostSharedPtr* view) -> double scale_pct (0.78125..3200.0, 100.0 = 100%)
//   - CanvasView::GetRotation     @ 0x142AA1610 (callee-owned BoostSharedPtr* view) -> double angle_deg
//
// Design:
//   - Perceptually uniform log-scale exponential interpolation for zoom
//     (preserves exact cursor/view anchor point on every frame!)
//   - Shortest-arc [-180, +180] exponential interpolation for rotation
//     (so Reset Rotation 0 deg from 350 deg glides +10 deg instead of -350 deg!)
//   - Rapid wheel / shortcut accumulation: if a new discrete step arrives while
//     an animation is mid-flight in the same direction, accumulates the step
//     onto target_scale / target_angle so fast scrolling never gets stuck!
//   - Scrubby drag damping (Ctrl+Space+Drag / R+Drag): follows the live drag
//     target directly with crisp exponential smoothing.
//   - Zero interference on document open: passes through for 400ms after a new
//     CanvasView is first seen so initial Fit-to-Screen snaps immediately.
//   - High-refresh-rate monitor-matched pacing (up to 165-240 Hz, ~6ms step)
//     via a dormant worker thread that sleeps indefinitely when idle (0% CPU)
//     and posts WM_APP+0x57 ticks to our hidden UI message window only while
//     an animation is active!
// ============================================================================

using CanvasSetZoomCoreFn     = void(__fastcall*)(BoostSharedPtr* view_sp, double scale_pct, int32_t is_relative, const int32_t* anchor_pt);
using CanvasSetRotationCoreFn = void(__fastcall*)(BoostSharedPtr* view_sp, double angle_deg, int32_t is_relative);
using CanvasSetRotAnchorFn    = void(__fastcall*)(BoostSharedPtr* view_sp, double angle_deg, int32_t is_relative, const double* canvas_anchor);
using CanvasGetScaleFn        = double(__fastcall*)(BoostSharedPtr* view_sp);
using CanvasGetRotationFn     = double(__fastcall*)(BoostSharedPtr* view_sp);
using CanvasViewToCanvasFn    = double*(__fastcall*)(double out_canvas[2], BoostSharedPtr* view_sp, const double view_pt[2]);
using CanvasCanvasToViewFn    = double*(__fastcall*)(double out_view[2], BoostSharedPtr* view_sp, const double canvas_pt[2]);
using CanvasScrollByFn        = void(__fastcall*)(BoostSharedPtr* view_sp, const int32_t delta_xy[2], int32_t is_relative);
using RotateToolMouseDownFn   = void(__fastcall*)(void* tool_state, void* event_ctx, int32_t* out_handled);
using RotateToolMouseDragFn   = void(__fastcall*)(void* tool_state, void* event_ctx);

// Pure math helpers (unit-tested in test_and_bench.cpp)
inline double smooth_clamp_scale(double s) noexcept {
    if (!(s > 0.0) || !std::isfinite(s)) return 100.0;
    return std::clamp(s, 0.78125, 3200.0);
}

inline double smooth_wrap_angle_deg(double a) noexcept {
    if (!std::isfinite(a)) return 0.0;
    double r = std::fmod(a, 360.0);
    if (r <= -180.0) r += 360.0;
    if (r > 180.0)   r -= 360.0;
    return r;
}

inline double smooth_shortest_delta_deg(double from_deg, double to_deg) noexcept {
    return smooth_wrap_angle_deg(to_deg - from_deg);
}

// Compute exponential interpolation alpha = 1 - exp(-speed * dt_sec), clamped cleanly.
// v3.5.9: Cap per-frame dt at 16ms so even a heavy frame never teleports in a large jump.
inline double smooth_exp_alpha(double speed, double dt_sec) noexcept {
    if (dt_sec <= 0.0) return 0.0;
    if (speed <= 0.0)  return 1.0;
    const double clamped_dt = std::min(dt_sec, 0.016);
    const double a = 1.0 - std::exp(-speed * clamped_dt);
    return std::clamp(a, 0.0, 1.0);
}

// Pure testable orbital pivot rotation around drag-start point (Feature 7 v2)
struct OrbitalPivotState {
    bool   orbit_locked    = false;
    double start_vx        = 0.0;
    double start_vy        = 0.0;
    double start_angle_deg = 0.0;
    double prev_rad        = 0.0;
    double accum_deg       = 0.0;
};

inline double step_orbital_pivot_rotation(
    OrbitalPivotState& st,
    double             cur_vx,
    double             cur_vy,
    bool               snap_enabled,
    int32_t            snap_step_deg,
    double             deadzone_px = 10.0
) noexcept {
    const double dx = cur_vx - st.start_vx;
    const double dy = cur_vy - st.start_vy;
    const double dist = std::hypot(dx, dy);
    if (dist >= deadzone_px) {
        const double cur_rad = std::atan2(dy, dx);
        if (!st.orbit_locked) {
            st.prev_rad     = cur_rad;
            st.orbit_locked = true;
        } else {
            constexpr double kPi = 3.14159265358979323846;
            constexpr double kRadToDeg = 180.0 / kPi;
            double d_rad = cur_rad - st.prev_rad;
            if (d_rad >  kPi) d_rad -= 2.0 * kPi;
            if (d_rad < -kPi) d_rad += 2.0 * kPi;
            st.prev_rad   = cur_rad;
            st.accum_deg += d_rad * kRadToDeg;
        }
    }
    double angle = st.start_angle_deg + st.accum_deg;
    if (snap_enabled && snap_step_deg > 0) {
        const double step = static_cast<double>(snap_step_deg);
        angle = std::floor(angle / step + 0.5) * step;
    }
    return smooth_wrap_angle_deg(angle);
}

// Compute pixel-exact scroll correction delta for Rotate-From-Drag-Start (unit-tested!)
inline bool compute_anchor_pin_delta(
    const double desired_view[2],
    const double actual_view[2],
    int32_t      out_delta[2]
) noexcept {
    if (!desired_view || !actual_view || !out_delta) return false;
    const double ex = desired_view[0] - actual_view[0];
    const double ey = desired_view[1] - actual_view[1];
    if (!std::isfinite(ex) || !std::isfinite(ey)) return false;
    if (std::fabs(ex) < 0.5 && std::fabs(ey) < 0.5) {
        out_delta[0] = 0;
        out_delta[1] = 0;
        return false;
    }
    // Clamp extreme corrections defensively (never teleport if canvas bounds clamp view)
    const int32_t dx = static_cast<int32_t>(std::llround(std::clamp(ex, -8192.0, 8192.0)));
    const int32_t dy = static_cast<int32_t>(std::llround(std::clamp(ey, -8192.0, 8192.0)));
    out_delta[0] = dx;
    out_delta[1] = dy;
    return (dx != 0 || dy != 0);
}

// Step zoom in log space. Returns true if snapped to exact target (finished).
inline bool smooth_step_zoom(double& cur_scale, double target_scale, double speed, double dt_sec) noexcept {
    cur_scale    = smooth_clamp_scale(cur_scale);
    target_scale = smooth_clamp_scale(target_scale);
    const double log_cur = std::log(cur_scale);
    const double log_tgt = std::log(target_scale);
    const double diff    = log_tgt - log_cur;
    if (std::fabs(diff) <= 0.0008) {
        cur_scale = target_scale;
        return true;
    }
    const double alpha = smooth_exp_alpha(speed, dt_sec);
    const double next_log = log_cur + diff * alpha;
    if (std::fabs(log_tgt - next_log) <= 0.0008) {
        cur_scale = target_scale;
        return true;
    }
    cur_scale = smooth_clamp_scale(std::exp(next_log));
    return false;
}

// Step rotation along shortest arc. Returns true if snapped to exact target (finished).
inline bool smooth_step_rotation(double& cur_deg, double target_deg, double speed, double dt_sec) noexcept {
    const double delta = smooth_shortest_delta_deg(cur_deg, target_deg);
    if (std::fabs(delta) <= 0.08) {
        cur_deg = smooth_wrap_angle_deg(target_deg);
        return true;
    }
    const double alpha = smooth_exp_alpha(speed, dt_sec);
    const double step  = delta * alpha;
    if (std::fabs(delta - step) <= 0.08) {
        cur_deg = smooth_wrap_angle_deg(target_deg);
        return true;
    }
    cur_deg = smooth_wrap_angle_deg(cur_deg + step);
    return false;
}

// ============================================================================
// v1.0.4 Experimental: Wider double-tap to reset rotation (Rotate tool, R or Shift+Space)
//
// CSP 5.2.1.0 PWRotateTool vtable @ RVA 0x4D6D2A0 (verified read-only):
//   +0x08 MouseDown   0x31582C0  (this, PWEvent&, int* handled)  - records start pos ts+0x60/+0x68,
//                                 start angle ts+0x70 (GetRotation), snap prefs 0x834/0x835
//   +0x10 MouseDrag   0x3158410  (this, PWEvent&)                - angle = start angle + atan2 delta
//                                 around the view center; skips when the point did not move
//   +0x18 MouseUp     0x3158860  (this, PWEvent&, int* handled)
//   +0x20 DoubleClick 0x31581D0  (this, PWEvent&, ., ., int* handled) - gated by tool pref 0x83E,
//                                 then SetRotationCore(view, 0.0, 0) @ 0x2AEA6A0 (= the reset)
// CSP's own DoubleClick only fires inside the OS double-click box (a few px), which a pen
// rarely hits. Every input path (mouse, Wintab, Windows Ink) reaches the same PWEvent
// MouseDown/MouseDrag, so detecting the double tap there covers all three.
//
// Units: radius and slop are canvas-view pixels exactly as CSP reports them in
// PWEvent+0x60/+0x68 (the same space the Rotate tool itself uses); no extra DPI scaling.
// Timing: measured press-to-press (down to down), like Windows' double-click time.
// ============================================================================
inline constexpr int32_t  kRotDtapRadiusMinPx   = 8;
inline constexpr int32_t  kRotDtapRadiusMaxPx   = 120;
inline constexpr int32_t  kRotDtapRadiusDefPx   = 36;
inline constexpr int32_t  kRotDtapWindowMinMs   = 150;
inline constexpr int32_t  kRotDtapWindowMaxMs   = 900;
inline constexpr int32_t  kRotDtapWindowDefMs   = 400;
inline constexpr uint32_t kRotDtapDebounceMs    = 45;   // presses closer than this are one physical tap
inline constexpr double   kRotDtapTapSlopPx     = 8.0;  // movement beyond this turns tap 1 into a drag

inline int32_t clamp_rotate_double_tap_radius_px(int32_t v) noexcept {
    return std::clamp(v, kRotDtapRadiusMinPx, kRotDtapRadiusMaxPx);
}
inline int32_t clamp_rotate_double_tap_window_ms(int32_t v) noexcept {
    return std::clamp(v, kRotDtapWindowMinMs, kRotDtapWindowMaxMs);
}

enum class RotateTapVerdict : uint8_t {
    PassThrough = 0, // feature off / Stock Mode / bad input: CSP runs untouched
    FirstTap,        // new press armed as tap 1
    Duplicate,       // synthetic or bounced copy of a press we already counted
    ResetRotation,   // genuine double tap: reset rotation to 0 and swallow this press's drags
};

// Pure, deterministic state machine (unit-tested in test_and_bench.cpp). UI thread only.
class RotateDoubleTapDetector {
public:
    RotateTapVerdict on_down(bool enabled, uint64_t now_ms, double x, double y,
                             int32_t radius_px, int32_t window_ms) noexcept {
        if (!enabled || !std::isfinite(x) || !std::isfinite(y)) {
            clear();
            return RotateTapVerdict::PassThrough;
        }
        const double   radius = static_cast<double>(clamp_rotate_double_tap_radius_px(radius_px));
        const uint64_t window = static_cast<uint64_t>(clamp_rotate_double_tap_window_ms(window_ms));

        // A copy of the press that just reset (pointer + promoted mouse message, or CSP's own
        // DoubleClick plus a MouseDown for the same press): same press, never a new tap 1.
        if (reset_armed_ && now_ms >= reset_ms_ && (now_ms - reset_ms_) < kRotDtapDebounceMs &&
            (!reset_pos_valid_ || dist(x, y, reset_x_, reset_y_) <= radius)) {
            return RotateTapVerdict::Duplicate;
        }
        if (has_tap1_ && now_ms >= tap1_ms_) {
            const uint64_t dt   = now_ms - tap1_ms_;
            const double   d    = dist(x, y, tap1_x_, tap1_y_);
            if (dt < kRotDtapDebounceMs && d <= radius) {
                return RotateTapVerdict::Duplicate; // keep tap 1 pending, its press is still live
            }
            if (dt <= window && d <= radius) {
                has_tap1_        = false;
                suppress_drag_   = true;
                reset_armed_     = true;
                swallow_native_  = true;
                reset_pos_valid_ = true;
                reset_ms_        = now_ms;
                reset_x_         = x;
                reset_y_         = y;
                return RotateTapVerdict::ResetRotation;
            }
        }
        has_tap1_       = true;
        tap1_ms_        = now_ms;
        tap1_x_         = x;
        tap1_y_         = y;
        suppress_drag_  = false;
        swallow_native_ = false; // CSP's duplicate reset belongs to the previous press only
        return RotateTapVerdict::FirstTap;
    }

    // Returns true when this drag event must NOT reach CSP (the rest of a reset press).
    bool on_drag(bool enabled, double x, double y) noexcept {
        if (!enabled) {
            clear();
            return false;
        }
        if (suppress_drag_) return true;
        if (has_tap1_ && (!std::isfinite(x) || !std::isfinite(y) ||
                          dist(x, y, tap1_x_, tap1_y_) > kRotDtapTapSlopPx)) {
            has_tap1_ = false; // a rotation drag is never tap 1
        }
        return false;
    }

    // Every absolute SetRotation(0) that is not ours (CSP's DoubleClick, Reset Rotation menu,
    // a shortcut). Returns true when the call duplicates the reset we just made on the same
    // view and can be swallowed (one-shot). Otherwise the native reset consumed the pending tap.
    bool on_external_zero_reset(uint64_t now_ms, int32_t window_ms, bool same_view) noexcept {
        const uint64_t window = static_cast<uint64_t>(clamp_rotate_double_tap_window_ms(window_ms));
        if (swallow_native_ && same_view && now_ms >= reset_ms_ && (now_ms - reset_ms_) <= window) {
            swallow_native_ = false;
            return true;
        }
        swallow_native_ = false;
        if (has_tap1_) {
            has_tap1_        = false;
            reset_armed_     = true;
            reset_pos_valid_ = false;
            reset_ms_        = now_ms;
        }
        return false;
    }

    void clear() noexcept {
        has_tap1_        = false;
        suppress_drag_   = false;
        reset_armed_     = false;
        reset_pos_valid_ = false;
        swallow_native_  = false;
    }

    bool has_pending_tap() const noexcept { return has_tap1_; }
    bool suppressing_drag() const noexcept { return suppress_drag_; }

private:
    static double dist(double ax, double ay, double bx, double by) noexcept {
        return std::hypot(ax - bx, ay - by);
    }

    bool     has_tap1_        = false;
    bool     suppress_drag_   = false;
    bool     reset_armed_     = false;
    bool     reset_pos_valid_ = false;
    bool     swallow_native_  = false;
    uint64_t tap1_ms_         = 0;
    double   tap1_x_          = 0.0;
    double   tap1_y_          = 0.0;
    uint64_t reset_ms_        = 0;
    double   reset_x_         = 0.0;
    double   reset_y_         = 0.0;
};

class SmoothViewportEngine {
public:
    static constexpr UINT kMsgSmoothTick = WM_APP + 0x57u;

    void init(uint8_t* /*exe_base*/, const std::atomic<uint64_t>* paint_epoch_ptr = nullptr) noexcept {
        fn_get_scale_      = g_sym_table.helper_fn<CanvasGetScaleFn>("CanvasView::GetScale");
        fn_get_rot_        = g_sym_table.helper_fn<CanvasGetRotationFn>("CanvasView::GetRotation");
        fn_set_rot_anchor_ = g_sym_table.helper_fn<CanvasSetRotAnchorFn>("CanvasView::SetRotAtPivot");
        fn_view_to_canvas_ = g_sym_table.helper_fn<CanvasViewToCanvasFn>("CanvasView::ViewToCanvas");
        fn_canvas_to_view_ = g_sym_table.helper_fn<CanvasCanvasToViewFn>("CanvasView::CanvasToView");
        fn_scroll_by_      = g_sym_table.helper_fn<CanvasScrollByFn>("CanvasView::ScrollBy");
        paint_epoch_ptr_   = paint_epoch_ptr;
        QueryPerformanceFrequency(&qpc_freq_);
        if (qpc_freq_.QuadPart <= 0) qpc_freq_.QuadPart = 10000000LL;
        refresh_monitor_hz(nullptr);
    }

    uint32_t refresh_monitor_hz(HWND hwnd) noexcept {
        const uint32_t hz = detect_monitor_hz(hwnd);
        refresh_hz_.store(hz, std::memory_order_relaxed);
        const uint32_t period_ms = std::max<uint32_t>(
            2u, std::min<uint32_t>(33u, (1000u + hz / 2u) / std::max<uint32_t>(30u, hz)));
        frame_period_ms_.store(period_ms, std::memory_order_relaxed);
        return hz;
    }

    // ------------------------------------------------------------------------
    // Feature 7 (v3.5.3): Rotate From Center of Mouse Drag Start
    // Called from RotateTool::MouseDown (0x1430C2B00) & MouseDrag (0x1430C2DB0)
    // ------------------------------------------------------------------------
    void on_rotate_tool_mouse_down(void* tool_state, void* event_ctx, bool enabled) noexcept {
        rot_drag_anchor_valid_ = false;
        rot_drag_tool_state_   = nullptr;
        if (!enabled || !tool_state || !event_ctx || !fn_view_to_canvas_) return;
        const auto* ev = reinterpret_cast<const uint8_t*>(event_ctx);
        const BoostSharedPtr view_sp = *reinterpret_cast<const BoostSharedPtr*>(ev + 0x10);
        if (!view_sp.ptr) return;
        const double vx = *reinterpret_cast<const double*>(ev + 0x60);
        const double vy = *reinterpret_cast<const double*>(ev + 0x68);
        if (!std::isfinite(vx) || !std::isfinite(vy)) return;
        capture_drag_start_anchor(tool_state, &view_sp, vx, vy);
    }

    struct ScopedRotateToolDrag {
        SmoothViewportEngine* eng = nullptr;
        bool                  prev = false;
        ScopedRotateToolDrag(SmoothViewportEngine* e, void* tool_state, void* event_ctx, bool enabled) noexcept
            : eng(e), prev(e ? e->in_rotate_tool_drag_ : false) {
            if (!eng) return;
            if (enabled && tool_state && event_ctx) {
                const auto* ev = reinterpret_cast<const uint8_t*>(event_ctx);
                const auto* ts = reinterpret_cast<const uint8_t*>(tool_state);
                // Fallback capture if drag started before toggle was enabled
                if (!eng->rot_drag_anchor_valid_ || eng->rot_drag_tool_state_ != tool_state) {
                    const BoostSharedPtr view_sp = *reinterpret_cast<const BoostSharedPtr*>(ev + 0x10);
                    if (view_sp.ptr) {
                        const int32_t sx = *reinterpret_cast<const int32_t*>(ts + 0x60);
                        const int32_t sy = *reinterpret_cast<const int32_t*>(ts + 0x64);
                        eng->capture_drag_start_anchor(tool_state, &view_sp, static_cast<double>(sx) + 0.5, static_cast<double>(sy) + 0.5);
                    }
                }
                if (eng->rot_drag_anchor_valid_) {
                    const double cur_vx = *reinterpret_cast<const double*>(ev + 0x60);
                    const double cur_vy = *reinterpret_cast<const double*>(ev + 0x68);
                    // Exact Shift / tool-property snap check from 0x1430C2E1E..0x1430C2F15
                    const bool snap_on = (*reinterpret_cast<const int32_t*>(ts + 0x78) != 0) ||
                                         ((ev[0xCC] & 1u) != 0u);
                    const int32_t snap_step = *reinterpret_cast<const int32_t*>(ts + 0x7C);
                    if (std::isfinite(cur_vx) && std::isfinite(cur_vy)) {
                        eng->rot_drag_override_angle_deg_ = step_orbital_pivot_rotation(
                            eng->rot_orbit_, cur_vx, cur_vy, snap_on, snap_step > 0 ? snap_step : 5
                        );
                        eng->rot_drag_has_override_ = true;
                    }
                }
                eng->in_rotate_tool_drag_ = eng->rot_drag_anchor_valid_;
            } else {
                eng->in_rotate_tool_drag_   = false;
                eng->rot_drag_has_override_ = false;
            }
        }
        ~ScopedRotateToolDrag() noexcept {
            if (eng) {
                eng->in_rotate_tool_drag_   = prev;
                eng->rot_drag_has_override_ = false;
            }
        }
    };

    // Called from detour_screen_blit ONLY right after a LARGE canvas frame (>= 200K px)
    // finishes blitting to screen! Never fires for tiny scrollbar/status-bar/ruler widgets
    // so WM_PAINT is never starved during smooth zoom!
    void notify_canvas_frame_presented() noexcept {
        canvas_paint_epoch_.fetch_add(1, std::memory_order_release);
        if (anim_running_.load(std::memory_order_relaxed) && wake_event_) {
            SetEvent(wake_event_);
        }
    }

    void set_pacer_target(HWND msg_hwnd, DWORD ui_tid) noexcept {
        msg_hwnd_.store(msg_hwnd, std::memory_order_release);
        ui_tid_.store(ui_tid, std::memory_order_release);
        start_pacer_thread();
    }

    void shutdown(bool process_terminating) noexcept {
        shutting_down_.store(true, std::memory_order_release);
        anim_running_.store(false, std::memory_order_release);
        if (wake_event_) {
            SetEvent(wake_event_);
        }
        if (pacer_thread_) {
            if (!process_terminating) {
                WaitForSingleObject(pacer_thread_, 500);
            }
            CloseHandle(pacer_thread_);
            pacer_thread_ = nullptr;
        }
        if (wake_event_) {
            CloseHandle(wake_event_);
            wake_event_ = nullptr;
        }
        if (!process_terminating) {
            release_active_view();
            release_weak_last_view();
        } else {
            active_view_ = {};
            last_view_weak_ = {};
            zoom_active_ = false;
            rot_active_  = false;
        }
    }

    void note_view_sp(const BoostSharedPtr* sp) noexcept {
        if (!sp || !sp->ptr || !sp->ctrl || shutting_down_.load(std::memory_order_acquire)) return;
        remember_weak_last_view(*sp);
    }

    // Force CSP to invalidate & re-composite every visible viewport tile with 0.00% net zoom change!
    bool nudge_force_redraw(CanvasSetZoomCoreFn orig_zoom) noexcept {
        if (!orig_zoom || !fn_get_scale_ || shutting_down_.load(std::memory_order_acquire)) return false;
        BoostSharedPtr sp = lock_weak_last_view();
        if (!sp.ptr || !sp.ctrl) return false;

        const double cur = query_scale(&sp);
        if (!(cur > 0.0) || !std::isfinite(cur)) {
            RTDynamicCastVtableCache::sp_release(sp.ctrl);
            return false;
        }
        const double nudged = (cur < 3000.0) ? (cur * 1.0005) : (cur * 0.9995);
        const bool prev_apply = in_apply_;
        in_apply_ = true;

        BoostSharedPtr sp1 = sp;
        RTDynamicCastVtableCache::sp_addref(sp1.ctrl);
        orig_zoom(&sp1, nudged, 0, nullptr); // callee consumes sp1

        BoostSharedPtr sp2 = sp;
        RTDynamicCastVtableCache::sp_addref(sp2.ctrl);
        orig_zoom(&sp2, cur, 0, nullptr); // callee consumes sp2

        in_apply_ = prev_apply;
        RTDynamicCastVtableCache::sp_release(sp.ctrl);
        return true;
    }

    bool is_animating() const noexcept {
        return anim_running_.load(std::memory_order_relaxed);
    }

    // Live CSP rotation of *view_sp in degrees (NaN if unavailable). view_sp is NOT consumed.
    double current_rotation_deg(const BoostSharedPtr* view_sp) const noexcept {
        if (!view_sp || !view_sp->ptr || !fn_get_rot_) return std::numeric_limits<double>::quiet_NaN();
        return query_rotation(view_sp);
    }
    bool rotation_glide_active() const noexcept { return rot_active_; }

    // Cancel any active animation cleanly (e.g., if user disables turbo live)
    void cancel_on_ui_thread() noexcept {
        zoom_active_    = false;
        rot_active_     = false;
        was_scrub_drag_ = false;
        anim_running_.store(false, std::memory_order_release);
        release_active_view();
    }

    void on_set_zoom(
        CanvasSetZoomCoreFn orig_zoom,
        BoostSharedPtr*     view_sp,
        double              scale_pct,
        int32_t             is_relative,
        const int32_t*      anchor_pt,
        bool                enabled,
        uint32_t            speed_setting,
        TurboStats&         stats,
        bool                track
    ) noexcept {
        if (view_sp && view_sp->ptr && view_sp->ctrl) {
            remember_weak_last_view(*view_sp);
        }
        if (!enabled || in_apply_ || !view_sp || !view_sp->ptr || !fn_get_scale_ ||
            shutting_down_.load(std::memory_order_acquire) ||
            !msg_hwnd_.load(std::memory_order_acquire) ||
            (ui_tid_.load(std::memory_order_relaxed) != 0 &&
             GetCurrentThreadId() != ui_tid_.load(std::memory_order_relaxed))) {
            orig_zoom(view_sp, scale_pct, is_relative, anchor_pt);
            return;
        }

        const uint64_t now_ms = GetTickCount64();
        // Skip smoothing during initial canvas creation/open so Fit-to-Screen snaps immediately
        if (is_newly_seen_view(view_sp->ptr, now_ms)) {
            if (track) stats.smooth_zoom_skip_new.fetch_add(1, std::memory_order_relaxed);
            orig_zoom(view_sp, scale_pct, is_relative, anchor_pt);
            return;
        }

        const double actual_cur = query_scale(view_sp);
        if (!(actual_cur > 0.0) || !std::isfinite(actual_cur)) {
            orig_zoom(view_sp, scale_pct, is_relative, anchor_pt);
            return;
        }

        const double req_target = smooth_clamp_scale(is_relative ? (actual_cur + scale_pct) : scale_pct);
        const double log_diff   = std::fabs(std::log(req_target / actual_cur));
        const bool   same_view  = (active_view_.ptr == view_sp->ptr);

        if (log_diff < 0.003 && !(same_view && zoom_active_)) {
            if (track) stats.smooth_zoom_skip_small.fetch_add(1, std::memory_order_relaxed);
            orig_zoom(view_sp, scale_pct, is_relative, anchor_pt);
            return;
        }

        const bool lbtn_down = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
        // v3.5.9 Fix: Keep scrubby drag (Ctrl+Space+Drag) strictly in direct-target mode
        // even on fast drags (never multiply discrete wheel steps while LBUTTON is held!).
        const bool is_scrub_drag = lbtn_down && (was_scrub_drag_ || log_diff < 0.25);
        was_scrub_drag_ = is_scrub_drag;

        double new_target = req_target;
        if (!is_scrub_drag && same_view && zoom_active_ && is_relative == 0) {
            // Discrete wheel / keyboard / click step while previous glide is still in flight:
            // Accumulate ratio onto target_scale when continuing in the same direction.
            // Because CSP's WheelZoom snaps actual_cur to fixed zoom buckets, if the bucket
            // truncated cur_to_req near target_scale_, guarantee a clean >= 1.25x / <= 0.80x step!
            const double cur_to_tgt = target_scale_ / actual_cur;
            const double cur_to_req = req_target / actual_cur;
            const bool same_dir = (cur_to_tgt > 1.001 && cur_to_req >= 0.999) ||
                                  (cur_to_tgt < 0.999 && cur_to_req <= 1.001);
            if (same_dir && cur_to_req < 2.2 && cur_to_req > 0.45) {
                double step_ratio = cur_to_req;
                if (cur_to_tgt > 1.001 && step_ratio < 1.25) step_ratio = 1.25;
                if (cur_to_tgt < 0.999 && step_ratio > 0.80) step_ratio = 0.80;
                new_target = smooth_clamp_scale(target_scale_ * step_ratio);
            }
        }

        const bool was_active = (same_view && zoom_active_);
        bind_active_view_take(view_sp); // takes ownership of callee-owned *view_sp!
        cur_scale_    = actual_cur;
        target_scale_ = new_target;
        if (anchor_pt) {
            has_anchor_   = true;
            anchor_pt_[0] = anchor_pt[0];
            anchor_pt_[1] = anchor_pt[1];
        } else {
            has_anchor_ = false;
        }
        zoom_active_ = true;
        const double base_spd = static_cast<double>(std::clamp<uint32_t>(speed_setting, 4u, 45u));
        // Scrubby drag uses responsive damping capped cleanly so fast drags glide smoothly
        speed_ = is_scrub_drag ? std::clamp(base_spd * 1.6, 16.0, 36.0) : base_spd;

        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);

        if (track) {
            if (is_scrub_drag) stats.smooth_zoom_drag_events.fetch_add(1, std::memory_order_relaxed);
            else               stats.smooth_zoom_events.fetch_add(1, std::memory_order_relaxed);
        }

        // If a previous frame hasn't painted onto the canvas yet during rapid drag/wheel input,
        // just update target_scale_ and let the high-res lockstep pacer step once the canvas blits!
        // v3.5.9: Ceiling tightened 45ms -> 16ms so zoom never stalls below 62+ FPS!
        if (was_active) {
            const uint64_t cur_ep = canvas_paint_epoch_.load(std::memory_order_acquire);
            const uint64_t app_ep = applied_canvas_epoch_.load(std::memory_order_acquire);
            const int64_t  since_apply = now_qpc.QuadPart - last_apply_qpc_.load(std::memory_order_acquire);
            const int64_t  max_wait = (qpc_freq_.QuadPart * 16LL) / 1000LL;
            if (cur_ep == app_ep && since_apply >= 0 && since_apply < max_wait) {
                if (track) stats.smooth_zoom_paint_defers.fetch_add(1, std::memory_order_relaxed);
                wake_pacer();
                return;
            }
        }

        // Execute an immediate first sub-step (~1 frame) for 0ms visual latency!
        last_tick_qpc_ = now_qpc.QuadPart;
        const double first_dt = 1.0 / static_cast<double>(std::max<uint32_t>(30u, refresh_hz_.load(std::memory_order_relaxed)));
        const bool done = smooth_step_zoom(cur_scale_, target_scale_, speed_, first_dt);
        apply_zoom_now(orig_zoom, cur_scale_, has_anchor_ ? anchor_pt_ : nullptr);

        if (done) {
            zoom_active_    = false;
            was_scrub_drag_ = false;
            if (!rot_active_) {
                anim_running_.store(false, std::memory_order_release);
                release_active_view();
            }
        } else {
            wake_pacer();
        }
    }

    void on_set_rotation(
        CanvasSetRotationCoreFn orig_rot,
        BoostSharedPtr*         view_sp,
        double                  angle_deg,
        int32_t                 is_relative,
        bool                    enabled,
        bool                    drag_pivot_enabled,
        uint32_t                speed_setting,
        TurboStats&             stats,
        bool                    track
    ) noexcept {
        // Feature 7 (v3.5.3): Rotate From Center of Mouse Drag Start!
        // When inside RotateTool::MouseDrag (R+Drag) and drag_pivot_enabled is ON,
        // redirect SetRotationCore -> CSP's native SetRotationWithAnchor (0x142AAD880)
        // pinned to the exact canvas point under the cursor where the drag started,
        // with sub-pixel scroll pin correction matching CELSYS TouchRotate (0x1432073DA)!
        if (drag_pivot_enabled && in_rotate_tool_drag_ && rot_drag_anchor_valid_ &&
            !in_apply_ && view_sp && view_sp->ptr && fn_set_rot_anchor_) {
            if (zoom_active_ || rot_active_) {
                cancel_on_ui_thread();
            }
            const double use_angle = rot_drag_has_override_ ? rot_drag_override_angle_deg_ : angle_deg;
            const int32_t use_rel  = rot_drag_has_override_ ? 0 : is_relative;
            apply_anchored_drag_rotation_take(view_sp, use_angle, use_rel);
            if (track) stats.rotate_drag_anchor_calls.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        if (!enabled || in_apply_ || !view_sp || !view_sp->ptr || !fn_get_rot_ ||
            shutting_down_.load(std::memory_order_acquire) ||
            !msg_hwnd_.load(std::memory_order_acquire) ||
            (ui_tid_.load(std::memory_order_relaxed) != 0 &&
             GetCurrentThreadId() != ui_tid_.load(std::memory_order_relaxed))) {
            orig_rot(view_sp, angle_deg, is_relative);
            return;
        }

        const uint64_t now_ms = GetTickCount64();
        if (is_newly_seen_view(view_sp->ptr, now_ms)) {
            orig_rot(view_sp, angle_deg, is_relative);
            return;
        }

        const double actual_cur = query_rotation(view_sp);
        if (!std::isfinite(actual_cur)) {
            orig_rot(view_sp, angle_deg, is_relative);
            return;
        }

        const double req_target = smooth_wrap_angle_deg(is_relative ? (actual_cur + angle_deg) : angle_deg);
        const double delta      = smooth_shortest_delta_deg(actual_cur, req_target);
        if (std::fabs(delta) < 0.25) {
            orig_rot(view_sp, angle_deg, is_relative);
            return;
        }

        const bool lbtn_down = ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0);
        // v3.5.3 Fix: Continuous drag-rotate (R+Drag) passes straight through with 0ms latency,
        // while discrete Navigator/Command Bar rotation button clicks (larger jumps >= 4 deg) glide smoothly!
        if (lbtn_down && std::fabs(delta) < 4.0) {
            if (zoom_active_ || rot_active_) {
                cancel_on_ui_thread();
            }
            orig_rot(view_sp, angle_deg, is_relative);
            return;
        }
        const bool same_view = (active_view_.ptr == view_sp->ptr);

        double new_target = req_target;
        // Reset Rotation to 0 deg always targets exact 0.0; discrete +/- steps accumulate cleanly!
        const bool is_reset_zero = (is_relative == 0 && std::fabs(angle_deg) < 0.01);
        if (same_view && rot_active_ && !is_reset_zero) {
            const double cur_to_tgt = smooth_shortest_delta_deg(actual_cur, target_angle_);
            const bool same_dir = (cur_to_tgt > 0.2 && delta > 0.2) ||
                                  (cur_to_tgt < -0.2 && delta < -0.2);
            if (same_dir && std::fabs(delta) <= 45.0) {
                new_target = smooth_wrap_angle_deg(target_angle_ + delta);
            }
        }

        bind_active_view_take(view_sp);
        cur_angle_    = actual_cur;
        target_angle_ = new_target;
        rot_active_   = true;
        speed_        = static_cast<double>(std::clamp<uint32_t>(speed_setting, 4u, 45u));

        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);
        last_tick_qpc_ = now_qpc.QuadPart;
        const double first_dt = 1.0 / static_cast<double>(std::max<uint32_t>(30u, refresh_hz_.load(std::memory_order_relaxed)));
        const bool done = smooth_step_rotation(cur_angle_, target_angle_, speed_, first_dt);
        apply_rotation_now(orig_rot, cur_angle_);

        if (track) stats.smooth_rotate_events.fetch_add(1, std::memory_order_relaxed);
        if (done) {
            rot_active_ = false;
            if (!zoom_active_) {
                anim_running_.store(false, std::memory_order_release);
                release_active_view();
            }
        } else {
            wake_pacer();
        }
    }

    void on_tick_ui_thread(
        CanvasSetZoomCoreFn     orig_zoom,
        CanvasSetRotationCoreFn orig_rot,
        TurboStats&             stats,
        bool                    track
    ) noexcept {
        tick_posted_.store(false, std::memory_order_release);
        if ((!zoom_active_ && !rot_active_) || !active_view_.ptr || shutting_down_.load(std::memory_order_acquire)) {
            anim_running_.store(false, std::memory_order_release);
            release_active_view();
            return;
        }

        // If the view's strong refcount dropped to 1 (only our active_view_ holds it),
        // the document/window was closed -> stop and release immediately!
        if (active_view_.ctrl) {
            const int32_t refs = *reinterpret_cast<const int32_t*>(active_view_.ctrl + 8);
            if (refs <= 1) {
                cancel_on_ui_thread();
                return;
            }
        }

        LARGE_INTEGER now_qpc{};
        QueryPerformanceCounter(&now_qpc);

        // v3.5.9 WM_PAINT Anti-Starvation Guard (16ms ceiling, >=62-165 Hz floor):
        // Never advance to the next interpolated scale before the previous canvas frame
        // actually presented through ScreenBlit (with 16ms safety ceiling if occluded)!
        {
            const uint64_t cur_ep = canvas_paint_epoch_.load(std::memory_order_acquire);
            const uint64_t app_ep = applied_canvas_epoch_.load(std::memory_order_acquire);
            const int64_t  since_apply = now_qpc.QuadPart - last_apply_qpc_.load(std::memory_order_acquire);
            const int64_t  max_wait = (qpc_freq_.QuadPart * 16LL) / 1000LL;
            if (cur_ep == app_ep && since_apply >= 0 && since_apply < max_wait) {
                if (track) stats.smooth_zoom_paint_defers.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }

        const double dt = (last_tick_qpc_ > 0 && now_qpc.QuadPart > last_tick_qpc_)
                              ? static_cast<double>(now_qpc.QuadPart - last_tick_qpc_) / static_cast<double>(qpc_freq_.QuadPart)
                              : (1.0 / static_cast<double>(std::max<uint32_t>(30u, refresh_hz_.load(std::memory_order_relaxed))));
        last_tick_qpc_ = now_qpc.QuadPart;

        if (zoom_active_ && orig_zoom) {
            const bool done = smooth_step_zoom(cur_scale_, target_scale_, speed_, dt);
            apply_zoom_now(orig_zoom, cur_scale_, has_anchor_ ? anchor_pt_ : nullptr);
            if (done) {
                zoom_active_    = false;
                was_scrub_drag_ = false;
            }
        }
        if (rot_active_ && orig_rot) {
            const bool done = smooth_step_rotation(cur_angle_, target_angle_, speed_, dt);
            apply_rotation_now(orig_rot, cur_angle_);
            if (done) rot_active_ = false;
        }

        if (track) stats.smooth_viewport_frames.fetch_add(1, std::memory_order_relaxed);

        if (!zoom_active_ && !rot_active_) {
            anim_running_.store(false, std::memory_order_release);
            release_active_view();
        }
    }

    uint32_t refresh_hz() const noexcept { return refresh_hz_.load(std::memory_order_relaxed); }

    static uint32_t detect_monitor_hz(HWND hwnd = nullptr) noexcept {
        if (hwnd && IsWindow(hwnd)) {
            HMONITOR hm = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (hm && GetMonitorInfoW(hm, &mi)) {
                DEVMODEW dm{};
                dm.dmSize = sizeof(dm);
                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                    dm.dmDisplayFrequency >= 30u && dm.dmDisplayFrequency <= 540u) {
                    return dm.dmDisplayFrequency;
                }
            }
        }
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency >= 30u && dm.dmDisplayFrequency <= 540u) {
            return dm.dmDisplayFrequency;
        }
        return 60u;
    }

private:

    bool is_newly_seen_view(void* ptr, uint64_t now_ms) noexcept {
        for (size_t i = 0; i < kSeenSlots; ++i) {
            if (seen_views_[i].ptr == ptr) {
                return (now_ms - seen_views_[i].first_ms) < 400ULL;
            }
        }
        seen_views_[seen_next_ % kSeenSlots] = { ptr, now_ms };
        ++seen_next_;
        return true;
    }

    double query_scale(const BoostSharedPtr* view_sp) const noexcept {
        BoostSharedPtr tmp = *view_sp;
        RTDynamicCastVtableCache::sp_addref(tmp.ctrl);
        return fn_get_scale_(&tmp); // callee releases tmp
    }

    double query_rotation(const BoostSharedPtr* view_sp) const noexcept {
        BoostSharedPtr tmp = *view_sp;
        RTDynamicCastVtableCache::sp_addref(tmp.ctrl);
        return fn_get_rot_(&tmp); // callee releases tmp
    }

    // Takes ownership of callee-owned *incoming (caller must NOT release incoming after this!)
    void bind_active_view_take(BoostSharedPtr* incoming) noexcept {
        if (active_view_.ptr == incoming->ptr && active_view_.ctrl == incoming->ctrl) {
            // Same view already pinned -> release the extra incoming ref
            RTDynamicCastVtableCache::sp_release(incoming->ctrl);
            incoming->ptr  = nullptr;
            incoming->ctrl = nullptr;
            return;
        }
        release_active_view();
        active_view_   = *incoming;
        incoming->ptr  = nullptr;
        incoming->ctrl = nullptr;
        zoom_active_   = false;
        rot_active_    = false;
    }

    void release_active_view() noexcept {
        if (active_view_.ctrl) {
            RTDynamicCastVtableCache::sp_release(active_view_.ctrl);
        }
        active_view_ = {};
    }

    void mark_step_applied_qpc(int64_t qpc_now, uint64_t pre_apply_epoch) noexcept {
        applied_canvas_epoch_.store(pre_apply_epoch, std::memory_order_release);
        last_apply_qpc_.store(qpc_now, std::memory_order_release);
    }

    void apply_zoom_now(CanvasSetZoomCoreFn orig_zoom, double scale_pct, const int32_t* anchor_pt) noexcept {
        if (!active_view_.ptr || !orig_zoom) return;
        BoostSharedPtr tmp = active_view_;
        RTDynamicCastVtableCache::sp_addref(tmp.ctrl);
        // v3.5.9 Fix: Capture canvas_paint_epoch_ BEFORE orig_zoom so synchronous repaints
        // inside SetZoomCore immediately satisfy the lockstep epoch instead of stalling!
        const uint64_t pre_ep = canvas_paint_epoch_.load(std::memory_order_acquire);
        in_apply_ = true;
        orig_zoom(&tmp, scale_pct, 0, anchor_pt);
        in_apply_ = false;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        mark_step_applied_qpc(now.QuadPart, pre_ep);
    }

    void apply_rotation_now(CanvasSetRotationCoreFn orig_rot, double angle_deg) noexcept {
        if (!active_view_.ptr || !orig_rot) return;
        BoostSharedPtr tmp = active_view_;
        RTDynamicCastVtableCache::sp_addref(tmp.ctrl);
        const uint64_t pre_ep = canvas_paint_epoch_.load(std::memory_order_acquire);
        in_apply_ = true;
        orig_rot(&tmp, angle_deg, 0);
        in_apply_ = false;
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        mark_step_applied_qpc(now.QuadPart, pre_ep);
    }

    void start_pacer_thread() noexcept {
        if (pacer_thread_ || shutting_down_.load(std::memory_order_acquire)) return;
        wake_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!wake_event_) return;
        pacer_thread_ = CreateThread(
            nullptr, 256u * 1024u, &pacer_thread_proc, this,
            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr
        );
        if (pacer_thread_) {
            SetThreadPriority(pacer_thread_, THREAD_PRIORITY_BELOW_NORMAL);
        }
    }

    void wake_pacer() noexcept {
        anim_running_.store(true, std::memory_order_release);
        if (wake_event_) SetEvent(wake_event_);
    }

    static DWORD WINAPI pacer_thread_proc(LPVOID param) {
        auto* self = reinterpret_cast<SmoothViewportEngine*>(param);
        // Use Windows 10/11 high-resolution waitable timer for exact 165Hz (~6ms) pacing
        // without globally changing the OS timer tick!
        constexpr DWORD kHighResFlag = 0x00000002u; // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
        HANDLE htimer = CreateWaitableTimerExW(nullptr, nullptr, kHighResFlag, TIMER_ALL_ACCESS);
        const int64_t max_paint_wait_ticks = (self->qpc_freq_.QuadPart * 16LL) / 1000LL;

        // Sub-millisecond wait interruptible by wake_event_ (never falls back to 15.6ms OS tick!)
        auto wait_hi_res = [&](int64_t wait_100ns) noexcept {
            if (wait_100ns < 5000LL) wait_100ns = 5000LL; // min 0.5ms
            if (htimer) {
                LARGE_INTEGER due{};
                due.QuadPart = -wait_100ns;
                if (SetWaitableTimer(htimer, &due, 0, nullptr, nullptr, FALSE)) {
                    HANDLE objs[2] = { self->wake_event_, htimer };
                    WaitForMultipleObjects(2, objs, FALSE, static_cast<DWORD>(wait_100ns / 10000LL) + 20u);
                    return;
                }
            }
            const DWORD ms = static_cast<DWORD>(std::max<int64_t>(1LL, (wait_100ns + 5000LL) / 10000LL));
            WaitForSingleObject(self->wake_event_, ms);
        };

        while (!self->shutting_down_.load(std::memory_order_acquire)) {
            if (!self->anim_running_.load(std::memory_order_acquire)) {
                // Zero-wakeup idle sleep: both wake_pacer() and shutdown() signal wake_event_!
                WaitForSingleObject(self->wake_event_, INFINITE);
                continue;
            }

            const uint32_t cur_hz = std::max<uint32_t>(30u, std::min<uint32_t>(540u, self->refresh_hz_.load(std::memory_order_relaxed)));
            const int64_t period_ticks = self->qpc_freq_.QuadPart / static_cast<int64_t>(cur_hz);
            const int64_t period_100ns = 10000000LL / static_cast<int64_t>(cur_hz);

            // v3.5.9 True High-Res Canvas-Lockstep Pacing:
            // Wait until canvas frame presents through ScreenBlit (or 16ms ceiling) using
            // interruptible high-resolution timer (eliminates 15.6ms-45ms stepped stalls!).
            {
                LARGE_INTEGER now{};
                QueryPerformanceCounter(&now);
                const int64_t  since_apply = now.QuadPart - self->last_apply_qpc_.load(std::memory_order_acquire);
                const uint64_t cur_ep = self->canvas_paint_epoch_.load(std::memory_order_acquire);
                const uint64_t app_ep = self->applied_canvas_epoch_.load(std::memory_order_acquire);
                if (cur_ep == app_ep && since_apply >= 0 && since_apply < max_paint_wait_ticks) {
                    const int64_t rem_ticks = std::min<int64_t>(max_paint_wait_ticks - since_apply, period_ticks);
                    const int64_t rem_100ns = (rem_ticks * 10000000LL) / self->qpc_freq_.QuadPart;
                    wait_hi_res(std::min<int64_t>(rem_100ns, 30000LL)); // <= 3ms check, instant wake on blit!
                    continue;
                }
                // Respect exact monitor refresh period spacing since last apply (e.g. 6.06ms @ 165Hz)
                if (since_apply >= 0 && since_apply < period_ticks) {
                    const int64_t rem_100ns = ((period_ticks - since_apply) * 10000000LL) / self->qpc_freq_.QuadPart;
                    if (rem_100ns >= 3000LL) {
                        wait_hi_res(rem_100ns);
                        continue;
                    }
                }
            }

            const HWND hwnd = self->msg_hwnd_.load(std::memory_order_acquire);
            if (hwnd && IsWindow(hwnd) && !self->tick_posted_.exchange(true, std::memory_order_acq_rel)) {
                if (!PostMessageW(hwnd, kMsgSmoothTick, 0, 0)) {
                    self->tick_posted_.store(false, std::memory_order_release);
                }
            }
            wait_hi_res(period_100ns);
        }
        if (htimer) CloseHandle(htimer);
        return 0;
    }

    struct SeenView {
        void*    ptr      = nullptr;
        uint64_t first_ms = 0;
    };
    static constexpr size_t kSeenSlots = 16;

    template <typename Fn>
    static bool capture_drag_start_anchor_pod_seh(
        Fn fn_v2c,
        const BoostSharedPtr* view_sp,
        double vx,
        double vy,
        double (&out_cpt)[2]
    ) noexcept {
        if (!fn_v2c || !view_sp) return false;
        __try {
            if (!view_sp->ptr) return false;
            BoostSharedPtr tmp = *view_sp;
            RTDynamicCastVtableCache::sp_addref(tmp.ctrl);
            const double vpt[2] = { vx, vy };
            fn_v2c(out_cpt, &tmp, vpt); // callee releases tmp
            return std::isfinite(out_cpt[0]) && std::isfinite(out_cpt[1]);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void capture_drag_start_anchor(void* tool_state, const BoostSharedPtr* view_sp, double vx, double vy) noexcept {
        double cpt[2] = { 0.0, 0.0 };
        if (capture_drag_start_anchor_pod_seh(fn_view_to_canvas_, view_sp, vx, vy, cpt)) {
            rot_drag_anchor_canvas_[0] = cpt[0];
            rot_drag_anchor_canvas_[1] = cpt[1];
            rot_drag_start_view_[0]    = vx;
            rot_drag_start_view_[1]    = vy;
            rot_drag_tool_state_       = tool_state;
            rot_drag_anchor_valid_     = true;
            rot_orbit_ = OrbitalPivotState{};
            rot_orbit_.start_vx        = vx;
            rot_orbit_.start_vy        = vy;
            rot_orbit_.start_angle_deg = fn_get_rot_ ? query_rotation(view_sp) : 0.0;
            rot_drag_override_angle_deg_ = rot_orbit_.start_angle_deg;
            rot_drag_has_override_     = false;
        }
    }

    // Consumes callee-owned *view_sp! Rotates around rot_drag_anchor_canvas_ and pins
    // any integer-scroll rounding drift back onto rot_drag_start_view_ (exact TouchRotate math).
    void apply_anchored_drag_rotation_take(BoostSharedPtr* view_sp, double angle_deg, int32_t is_relative) noexcept {
        // Keep a local ref if we also run CanvasToView + ScrollBy after SetRotationWithAnchor
        BoostSharedPtr keep = *view_sp;
        const bool do_pin = (fn_canvas_to_view_ != nullptr && fn_scroll_by_ != nullptr);
        if (do_pin) {
            RTDynamicCastVtableCache::sp_addref(keep.ctrl);
        }

        in_apply_ = true;
        fn_set_rot_anchor_(view_sp, angle_deg, is_relative, rot_drag_anchor_canvas_); // callee releases *view_sp
        in_apply_ = false;

        if (do_pin && keep.ptr) {
            BoostSharedPtr q_sp = keep;
            RTDynamicCastVtableCache::sp_addref(q_sp.ctrl);
            double after_view[2] = { 0.0, 0.0 };
            fn_canvas_to_view_(after_view, &q_sp, rot_drag_anchor_canvas_); // callee releases q_sp

            int32_t delta[2] = { 0, 0 };
            if (compute_anchor_pin_delta(rot_drag_start_view_, after_view, delta)) {
                BoostSharedPtr s_sp = keep;
                RTDynamicCastVtableCache::sp_addref(s_sp.ctrl);
                fn_scroll_by_(&s_sp, delta, 1); // callee releases s_sp
            }
            RTDynamicCastVtableCache::sp_release(keep.ctrl);
        }
    }

    CanvasGetScaleFn              fn_get_scale_      = nullptr;
    CanvasGetRotationFn           fn_get_rot_        = nullptr;
    CanvasSetRotAnchorFn          fn_set_rot_anchor_ = nullptr;
    CanvasViewToCanvasFn          fn_view_to_canvas_ = nullptr;
    CanvasCanvasToViewFn          fn_canvas_to_view_ = nullptr;
    CanvasScrollByFn              fn_scroll_by_      = nullptr;
    const std::atomic<uint64_t>*  paint_epoch_ptr_   = nullptr;
    LARGE_INTEGER                 qpc_freq_{};
    std::atomic<uint32_t>         refresh_hz_{60u};
    std::atomic<uint32_t>         frame_period_ms_{8u};

    // Feature 7: Orbital Rotate-from-drag-start state (UI thread only)
    bool                          in_rotate_tool_drag_         = false;
    bool                          rot_drag_anchor_valid_       = false;
    bool                          rot_drag_has_override_       = false;
    void*                         rot_drag_tool_state_         = nullptr;
    double                        rot_drag_anchor_canvas_[2]{ 0.0, 0.0 };
    double                        rot_drag_start_view_[2]{ 0.0, 0.0 };
    double                        rot_drag_override_angle_deg_ = 0.0;
    OrbitalPivotState             rot_orbit_{};

    std::atomic<HWND>     msg_hwnd_{nullptr};
    std::atomic<DWORD>    ui_tid_{0};
    std::atomic<bool>     shutting_down_{false};
    std::atomic<bool>     anim_running_{false};
    std::atomic<bool>     tick_posted_{false};
    std::atomic<uint64_t> canvas_paint_epoch_{0};
    std::atomic<uint64_t> applied_canvas_epoch_{0};
    std::atomic<int64_t>  last_apply_qpc_{0};
    HANDLE                wake_event_     = nullptr;
    HANDLE                pacer_thread_   = nullptr;

    void remember_weak_last_view(const BoostSharedPtr& sp) noexcept {
        if (!sp.ptr || !sp.ctrl) return;
        if (last_view_weak_.ptr == sp.ptr && last_view_weak_.ctrl == sp.ctrl) return;
        release_weak_last_view();
        __try {
            _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(sp.ctrl + 12), 1);
            last_view_weak_ = sp;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            last_view_weak_ = {};
        }
    }

    void release_weak_last_view() noexcept {
        uint8_t* ctrl = last_view_weak_.ctrl;
        last_view_weak_ = {};
        if (!ctrl) return;
        __try {
            const long prev_weak = _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 12), -1);
            if (prev_weak == 1) {
                void** vt = *reinterpret_cast<void***>(ctrl);
                using VFn = void(__fastcall*)(void*);
                reinterpret_cast<VFn>(vt[2])(ctrl); // destroy()
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    BoostSharedPtr lock_weak_last_view() const noexcept {
        BoostSharedPtr out{ nullptr, nullptr };
        if (!last_view_weak_.ptr || !last_view_weak_.ctrl) return out;
        __try {
            volatile long* use_ptr = reinterpret_cast<volatile long*>(last_view_weak_.ctrl + 8);
            long c = *use_ptr;
            while (c > 0) {
                const long prev = _InterlockedCompareExchange(use_ptr, c + 1, c);
                if (prev == c) {
                    out = last_view_weak_;
                    return out;
                }
                c = prev;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return out;
    }

    BoostSharedPtr      active_view_{};
    BoostSharedPtr      last_view_weak_{};
    bool                in_apply_       = false;
    bool                zoom_active_    = false;
    bool                rot_active_     = false;
    bool                was_scrub_drag_ = false;
    double              cur_scale_      = 100.0;
    double              target_scale_   = 100.0;
    bool                has_anchor_     = false;
    int32_t             anchor_pt_[2]{ 0, 0 };
    double              cur_angle_      = 0.0;
    double              target_angle_   = 0.0;
    double              speed_          = 18.0;
    int64_t             last_tick_qpc_  = 0;
    SeenView            seen_views_[kSeenSlots]{};
    size_t              seen_next_      = 0;
};

} // namespace csp_turbo
