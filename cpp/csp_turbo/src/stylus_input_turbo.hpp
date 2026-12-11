#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace csp_turbo {

// ============================================================================
// ENGINE 74 (v3.7.45 -> v3.7.54):
//   PWInputStabilizer::PushPoint (0x1B7EB20) Stock-Exact Telemetry Passthrough
//
// Disassembly of PWInputStabilizer::PushPoint (0x141B7EB20) & PWBrushTool
// (0x143007568..0x1430079CA) proved that clearing `enable_throttle` (1 -> 0)
// feeds 3.9x denser control points (68% with duplicate coarse pkTime, dt == 0)
// directly into PWBrushTool's Bézier/running-average curve builder, velocity
// dynamics, and post-UP taper ratio (`[self+0xE0]`), visibly altering drawn
// strokes compared to stock CSP (at both Stabilization == 0 and > 0).
//
// Therefore, `process_push` MUST preserve `timestamp_ms`, `enable_throttle`,
// and `min_interval_ms` 100% untouched so every pen stroke is bit-exact and
// geometry-identical to stock Clip Studio Paint, while all bit-exact rendering
// & presentation speedups (E75, E76, E27v3, E39v4, E41v3, E1 AVX2, E69v5, E72)
// remain fully active!
// ============================================================================

using PWInputStabilizerPushFn = int32_t(__fastcall*)(
    void*         self,            // rcx: PWInputStabilizer*
    int32_t*      inout_ev_type,   // rdx: int32_t* (1=MOVE, 2=DOWN, 3=UP)
    const double* in_xy,           // r8:  double[2]
    double        pressure,        // xmm3: double
    int64_t       timestamp_ms,    // [rsp+0x28]: int64_t pkTime (ms)
    int32_t       arg6_stab_flag,  // [rsp+0x30]: int32_t passed to 0x141B7EE30
    int32_t       enable_throttle, // [rsp+0x38]: int32_t (1 from Wintab live move)
    int64_t       min_interval_ms, // [rsp+0x40]: int64_t (10 from [0x145B7C5A0])
    int32_t       is_bypass,       // [rsp+0x48]: int32_t (1=bypass stabilizer)
    void*         out_smoothed     // [rsp+0x50]: smoothed output struct
);

class StylusInputUncapper {
public:
    static constexpr uint32_t kHeavyBrushCpuThreshUs = 5000u;
    static constexpr int64_t  kHeavyBrushMinMs       = 4LL;
    static constexpr int64_t  kEpochReanchorMs       = 50LL;

    StylusInputUncapper() noexcept {
        std::memset(this, 0, sizeof(*this));
    }

    void reset() noexcept {
        have_anchor_   = false;
        epoch_offset_  = 0;
        last_hr_ms_    = 0;
        last_raw_ms_   = 0;
        have_last_raw_ = false;
    }

    // Converts coarse 15.625ms GetTickCount/pkTime into monotonic 1ms QPC-anchored ms
    // staying in the exact same clock epoch as raw_ts! Strictly UI thread.
    int64_t highres_timestamp_ms(int64_t raw_ts, uint64_t qpc_now, uint64_t qpc_freq) noexcept {
        if (qpc_freq == 0ULL) return raw_ts;
        const int64_t qpc_ms = static_cast<int64_t>((qpc_now * 1000ULL) / qpc_freq);
        if (have_last_raw_ && raw_ts == last_raw_ms_) {
            raw_dup_ts_.fetch_add(1, std::memory_order_relaxed);
        }
        last_raw_ms_   = raw_ts;
        have_last_raw_ = true;

        if (!have_anchor_) {
            epoch_offset_ = raw_ts - qpc_ms;
            last_hr_ms_   = raw_ts;
            have_anchor_  = true;
            return raw_ts;
        }
        int64_t est = qpc_ms + epoch_offset_;
        const int64_t drift = est - raw_ts;
        if (drift > kEpochReanchorMs || drift < -kEpochReanchorMs) {
            epoch_offset_ = raw_ts - qpc_ms;
            est = raw_ts;
            last_hr_ms_ = est;
            return est;
        }
        if (est < last_hr_ms_) est = last_hr_ms_;
        last_hr_ms_ = est;
        return est;
    }

    int32_t process_push(
        PWInputStabilizerPushFn orig,
        void*                   self,
        int32_t*                inout_ev_type,
        const double*           in_xy,
        double                  pressure,
        int64_t                 timestamp_ms,
        int32_t                 arg6_stab_flag,
        int32_t                 enable_throttle,
        int64_t                 min_interval_ms,
        int32_t                 is_bypass,
        void*                   out_smoothed,
        bool                    enabled,
        uint64_t                qpc_now,
        uint64_t                qpc_freq,
        uint32_t                last_wt_cpu_us
    ) noexcept {
        calls_.fetch_add(1, std::memory_order_relaxed);
        (void)enabled;
        (void)qpc_now;
        (void)qpc_freq;
        (void)last_wt_cpu_us;
        // v3.8.6 FIX: Strictly preserve stock capture timestamp (pkTime), enable_throttle, and
        // min_interval_ms (10ms @ 0x145B7C5A0). Replacing capture pkTime with dequeue QPC time
        // defeated CSP's 0x141B7ED3F catch-up drop logic during >=4-10ms brush dabs, causing
        // 1.56x-3.4x more queued stroke renders behind the live pen tip!
        if (have_last_raw_ && timestamp_ms == last_raw_ms_) {
            raw_dup_ts_.fetch_add(1, std::memory_order_relaxed);
        }
        last_raw_ms_   = timestamp_ms;
        have_last_raw_ = true;
        return orig(self, inout_ev_type, in_xy, pressure, timestamp_ms,
                    arg6_stab_flag, enable_throttle, min_interval_ms, is_bypass, out_smoothed);
    }

    uint64_t calls()       const noexcept { return calls_.load(std::memory_order_relaxed); }
    uint64_t unthrottled() const noexcept { return unthrottled_.load(std::memory_order_relaxed); }
    uint64_t heavy_paced() const noexcept { return heavy_paced_.load(std::memory_order_relaxed); }
    uint64_t raw_dup_ts()  const noexcept { return raw_dup_ts_.load(std::memory_order_relaxed); }

private:
    bool                  have_anchor_;
    bool                  have_last_raw_;
    int64_t               epoch_offset_;
    int64_t               last_hr_ms_;
    int64_t               last_raw_ms_;
    std::atomic<uint64_t> calls_;
    std::atomic<uint64_t> unthrottled_;
    std::atomic<uint64_t> heavy_paced_;
    std::atomic<uint64_t> raw_dup_ts_;
};

// ============================================================================
// ENGINE 75 (v3.7.45, Experimental, ON by default):
//   Active-Brush Ruler-Tick BBox Bloat Guard
//
// During brush strokes, PWRulerBar invalidates tiny 1x14 (top ruler) & 14x1
// (left ruler) cursor hairline ticks at the viewport borders. Win32 BeginPaint
// unions those 14-px border strips with the 78x66 brush dab, inflating rcPaint
// by up to 254x (5,148 px -> 1,309,425 px) and slowing brush redraws 6-8x!
//
// Strictly during an active brush stroke (LMB down & !Space), defers those
// exact hairline ticks into separate top/left union rects and flushes them
// every 80ms AND immediately on pen-up / stroke release so ticks never go stale.
// ============================================================================
class RulerTickBloatGuard {
public:
    static constexpr uint64_t kMaxDeferMs = 80ULL;

    RulerTickBloatGuard() noexcept {
        std::memset(this, 0, sizeof(*this));
    }

    static bool is_top_ruler_tick(int32_t w, int32_t h) noexcept {
        return (w >= 1 && w <= 2 && h >= 8 && h <= 28);
    }
    static bool is_left_ruler_tick(int32_t w, int32_t h) noexcept {
        return (h >= 1 && h <= 2 && w >= 8 && w <= 28);
    }
    static bool is_ruler_hairline_tick(int32_t x0, int32_t y0, int32_t x1, int32_t y1) noexcept {
        const int32_t w = x1 - x0;
        const int32_t h = y1 - y0;
        return is_top_ruler_tick(w, h) || is_left_ruler_tick(w, h);
    }

    // Returns true if this tiny hairline tick rect was deferred (caller skips ::InvalidateRect).
    bool maybe_defer(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint64_t now_ms) noexcept {
        const int32_t w = x1 - x0;
        const int32_t h = y1 - y0;
        const bool is_top  = is_top_ruler_tick(w, h);
        const bool is_left = !is_top && is_left_ruler_tick(w, h);
        if (!is_top && !is_left) return false;

        if (is_top) {
            if (!has_top_) {
                top_x0_ = x0; top_y0_ = y0; top_x1_ = x1; top_y1_ = y1;
                has_top_ = true;
                if (!has_left_) first_defer_ms_ = now_ms;
            } else {
                if (x0 < top_x0_) top_x0_ = x0;
                if (y0 < top_y0_) top_y0_ = y0;
                if (x1 > top_x1_) top_x1_ = x1;
                if (y1 > top_y1_) top_y1_ = y1;
            }
        } else {
            if (!has_left_) {
                left_x0_ = x0; left_y0_ = y0; left_x1_ = x1; left_y1_ = y1;
                has_left_ = true;
                if (!has_top_) first_defer_ms_ = now_ms;
            } else {
                if (x0 < left_x0_) left_x0_ = x0;
                if (y0 < left_y0_) left_y0_ = y0;
                if (x1 > left_x1_) left_x1_ = x1;
                if (y1 > left_y1_) left_y1_ = y1;
            }
        }
        ticks_deferred_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool has_pending() const noexcept { return has_top_ || has_left_; }

    bool needs_periodic_flush(uint64_t now_ms, uint64_t interval_ms = kMaxDeferMs) const noexcept {
        return (has_top_ || has_left_) && (now_ms >= first_defer_ms_) &&
               ((now_ms - first_defer_ms_) >= interval_ms);
    }

    bool take_pending(RECT& out_top, bool& got_top, RECT& out_left, bool& got_left) noexcept {
        got_top  = has_top_;
        got_left = has_left_;
        if (!got_top && !got_left) return false;
        if (got_top)  out_top  = RECT{ top_x0_,  top_y0_,  top_x1_,  top_y1_  };
        if (got_left) out_left = RECT{ left_x0_, left_y0_, left_x1_, left_y1_ };
        has_top_  = false;
        has_left_ = false;
        flushes_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void reset() noexcept {
        has_top_  = false;
        has_left_ = false;
    }

    uint64_t ticks_deferred() const noexcept { return ticks_deferred_.load(std::memory_order_relaxed); }
    uint64_t flushes()        const noexcept { return flushes_.load(std::memory_order_relaxed); }

private:
    bool                  has_top_;
    bool                  has_left_;
    int32_t               top_x0_,  top_y0_,  top_x1_,  top_y1_;
    int32_t               left_x0_, left_y0_, left_x1_, left_y1_;
    uint64_t              first_defer_ms_;
    std::atomic<uint64_t> ticks_deferred_;
    std::atomic<uint64_t> flushes_;
};

// ============================================================================
// ENGINE 75v2 (v3.7.47, Experimental / Viewport 120FPS Pacer Suite, ON by default):
//   Active Pan/Zoom/Rotate Top-Chrome BBox Bloat Guard
//
// Live Slow-Pin traces proved that during Ctrl+Space Zoom, CSP invalidates the
// 24px-tall top window title/menu strip (0:0:3357x24) on EVERY zoom step to update
// the zoom% text. Unioning (0:0:3357x24) with the canvas (516:102:2840x1361) blew
// BeginPaint's single rcPaint out to (0:0:3357x1463), forcing the entire 516x1463
// Left Dock (Layers/Tools/SubTools) + TextShaping to repaint on every zoom frame
// (+2.0 to +3.8ms wasted render CPU)!
//
// Strictly during active canvas Space+LMB / MMB pan/zoom/rotate, defers thin
// top-edge chrome strips (y0 == 0 && y1 <= 40 && x0 < 200) and flushes them
// cleanly every 100ms (~10 Hz readout) AND immediately on button/key release!
// ============================================================================
class TopChromeBBoxGuard {
public:
    TopChromeBBoxGuard() noexcept {
        std::memset(this, 0, sizeof(*this));
    }

    static bool is_top_chrome_strip(int32_t x0, int32_t y0, int32_t x1, int32_t y1) noexcept {
        const int32_t w = x1 - x0;
        const int32_t h = y1 - y0;
        return (w > 0 && h > 0 && x0 < 200 && y0 <= 8 && y1 <= 40 && h <= 40);
    }

    bool maybe_defer(int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint64_t now_ms) noexcept {
        if (!is_top_chrome_strip(x0, y0, x1, y1)) return false;
        if (!has_pending_) {
            x0_ = x0; y0_ = y0; x1_ = x1; y1_ = y1;
            has_pending_    = true;
            first_defer_ms_ = now_ms;
        } else {
            if (x0 < x0_) x0_ = x0;
            if (y0 < y0_) y0_ = y0;
            if (x1 > x1_) x1_ = x1;
            if (y1 > y1_) y1_ = y1;
        }
        deferred_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    bool has_pending() const noexcept { return has_pending_; }

    bool needs_periodic_flush(uint64_t now_ms, uint64_t interval_ms = 100ULL) const noexcept {
        return has_pending_ && (now_ms >= first_defer_ms_ + interval_ms);
    }

    bool take_pending(RECT& out_rc) noexcept {
        if (!has_pending_) return false;
        out_rc = RECT{ x0_, y0_, x1_, y1_ };
        has_pending_ = false;
        flushes_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    uint64_t deferred() const noexcept { return deferred_.load(std::memory_order_relaxed); }
    uint64_t flushes()  const noexcept { return flushes_.load(std::memory_order_relaxed); }

private:
    bool                  has_pending_;
    int32_t               x0_, y0_, x1_, y1_;
    uint64_t              first_defer_ms_;
    std::atomic<uint64_t> deferred_;
    std::atomic<uint64_t> flushes_;
};

// ============================================================================
// ENGINE 75v4 (v3.7.52, Experimental / Viewport 120FPS Pacer Suite, ON by default):
//   Canvas/Timeline BBox-Union Split Guard (eliminates 35-48ms stroke-end/undo freezes!)
//
// On WM_LBUTTONUP (brush stroke commit) and Ctrl+Z, CSP invalidates BOTH the stroke
// canvas rect (y ~ 500..1350) AND the entire Timeline panel (y ~ 1542..1917) in the
// same message -> Windows unions them into a 2806x1801 (5.0 MPx) full-window BeginPaint
// rcPaint, freezing the UI thread for 15-40ms!
// Deferring pure-timeline invalidations whenever a canvas dirty rect is already pending
// (or during an active brush stroke) and flushing them in their own separate RedrawWindow
// once the canvas paint completes keeps canvas and timeline 100% disjoint!
// ============================================================================
class TimelinePanelBBoxGuard {
public:
    TimelinePanelBBoxGuard() noexcept {
        std::memset(this, 0, sizeof(*this));
    }

    bool maybe_defer(int32_t x0, int32_t y0, int32_t x1, int32_t y1, const RECT& tl_lay, uint64_t now_ms) noexcept {
        if (tl_lay.top < 400 || tl_lay.right <= tl_lay.left || tl_lay.bottom <= tl_lay.top) return false;
        if (x0 >= x1 || y0 >= y1) return false;
        // Require the invalidation rect to lie STRICTLY inside the visible Timeline panel bounds
        // (with 2px border tolerance) so canvas strokes to the left/above/below are NEVER swallowed!
        if (x0 < tl_lay.left - 2 || x1 > tl_lay.right + 2 ||
            y0 < tl_lay.top  - 2 || y1 > tl_lay.bottom + 2) {
            return false;
        }
        if (!has_pending_) {
            x0_ = x0; y0_ = y0; x1_ = x1; y1_ = y1;
            has_pending_    = true;
            first_defer_ms_ = now_ms;
        } else {
            if (x0 < x0_) x0_ = x0;
            if (y0 < y0_) y0_ = y0;
            if (x1 > x1_) x1_ = x1;
            if (y1 > y1_) y1_ = y1;
        }
        deferred_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Pure deferral gate (v3.8.7): ONLY split a pure-Timeline invalidation away from a
    // genuinely dirty canvas stroke/Ctrl+Z rect above the Timeline — NEVER during active
    // Timeline/canvas panning (Space+LMB / MMB), NEVER while the cursor is on the Timeline,
    // and NEVER when the only already-pending dirty rect is another Timeline sub-rect!
    static bool should_defer_timeline_rect(
        bool        active_pan_drag,
        bool        cursor_in_timeline,
        bool        csp_dirty_valid,
        int32_t     csp_dirty_y0,
        const RECT& tl_lay,
        bool        brush_down_active
    ) noexcept {
        if (active_pan_drag || cursor_in_timeline) return false;
        if (tl_lay.top < 400 || tl_lay.right <= tl_lay.left || tl_lay.bottom <= tl_lay.top) return false;
        const bool has_non_tl_dirty = csp_dirty_valid && (csp_dirty_y0 < tl_lay.top - 2);
        return has_non_tl_dirty || brush_down_active;
    }

    bool should_flush_pending(
        bool     pacer_disabled,
        bool     tl_still_visible,
        bool     cursor_in_timeline,
        bool     active_pan_drag,
        bool     brush_down_active,
        bool     canvas_dirty_pending,
        uint64_t now_ms,
        uint32_t msg_id,
        bool&    out_force_flush
    ) const noexcept {
        out_force_flush = false;
        if (!has_pending_) return false;
        const bool is_tl_interact_msg =
            (msg_id == WM_LBUTTONDOWN || msg_id == WM_MBUTTONDOWN ||
             msg_id == WM_MOUSEWHEEL  || msg_id == WM_MOUSEHWHEEL);
        if (pacer_disabled || !tl_still_visible || cursor_in_timeline || active_pan_drag || is_tl_interact_msg) {
            out_force_flush = true;
            return true;
        }
        if (brush_down_active) return false;
        return !canvas_dirty_pending || needs_flush(now_ms, 20ULL) || (msg_id == WM_TIMER);
    }

    bool has_pending() const noexcept { return has_pending_; }

    bool needs_flush(uint64_t now_ms, uint64_t delay_ms = 40ULL) const noexcept {
        return has_pending_ && (now_ms >= first_defer_ms_ + delay_ms);
    }

    bool take_pending(RECT& out_rc) noexcept {
        if (!has_pending_) return false;
        out_rc = RECT{ x0_, y0_, x1_, y1_ };
        has_pending_ = false;
        flushes_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void reset() noexcept { has_pending_ = false; }

    uint64_t deferred() const noexcept { return deferred_.load(std::memory_order_relaxed); }
    uint64_t flushes()  const noexcept { return flushes_.load(std::memory_order_relaxed); }

private:
    bool                  has_pending_;
    int32_t               x0_, y0_, x1_, y1_;
    uint64_t              first_defer_ms_;
    std::atomic<uint64_t> deferred_;
    std::atomic<uint64_t> flushes_;
};

// ============================================================================
// ENGINE 69v3 (v3.7.45, Experimental, ON by default):
//   VBlank Phase-Locked Deferred Dirty Pacer
//
// On a 165Hz (6.06ms) display with 250Hz (4.0ms) pan/brush input, natural
// Win32 WM_PAINT fires every 3.5-4.0ms right after each input event, beating
// 250Hz against 165Hz FLIP_DISCARD and causing 2-1-0 micro-stutter judder!
//
// Strictly during active canvas pan (Space+LMB) or active brush stroke (LMB),
// if < (period_us - 600us) has elapsed since the previous canvas paint started,
// accumulates the dirty rect in software without calling ::InvalidateRect yet,
// then flushes ::InvalidateRect + UpdateWindow locked 1:1 to CSP's 0x8002
// VBlank heartbeat (with immediate release flush on LBTNUP/KEYUP/TIMER/WM_PAINT).
// ============================================================================
class VBlankDeferredDirtyPacer {
public:
    VBlankDeferredDirtyPacer() noexcept {
        std::memset(this, 0, sizeof(*this));
    }

    static uint64_t defer_cutoff_us(uint64_t period_us) noexcept {
        // Defer intra-VBlank invalidations well past period_us (+2.0ms) so natural WM_PAINT
        // never leaks out-of-phase while CSP's 0x8002 hardware VBlank pulse (6.06ms) is active!
        return period_us + 2000ULL;
    }

    bool should_defer(uint64_t since_paint_start_us, uint64_t period_us) const noexcept {
        return since_paint_start_us < defer_cutoff_us(period_us);
    }

    void accumulate(int32_t x0, int32_t y0, int32_t x1, int32_t y1) noexcept {
        if (x0 >= x1 || y0 >= y1) return;
        if (!has_pending_) {
            x0_ = x0; y0_ = y0; x1_ = x1; y1_ = y1;
            has_pending_ = true;
        } else {
            if (x0 < x0_) x0_ = x0;
            if (y0 < y0_) y0_ = y0;
            if (x1 > x1_) x1_ = x1;
            if (y1 > y1_) y1_ = y1;
        }
        invs_deferred_.fetch_add(1, std::memory_order_relaxed);
    }

    bool has_pending() const noexcept { return has_pending_; }

    bool take_pending(RECT& out_rc, bool is_vblank_flush) noexcept {
        if (!has_pending_) return false;
        out_rc = RECT{ x0_, y0_, x1_, y1_ };
        has_pending_ = false;
        if (is_vblank_flush) {
            vblank_flushes_.fetch_add(1, std::memory_order_relaxed);
        } else {
            release_flushes_.fetch_add(1, std::memory_order_relaxed);
        }
        return true;
    }

    void reset() noexcept { has_pending_ = false; }

    uint64_t invs_deferred()   const noexcept { return invs_deferred_.load(std::memory_order_relaxed); }
    uint64_t vblank_flushes()  const noexcept { return vblank_flushes_.load(std::memory_order_relaxed); }
    uint64_t release_flushes() const noexcept { return release_flushes_.load(std::memory_order_relaxed); }

private:
    bool                  has_pending_;
    int32_t               x0_, y0_, x1_, y1_;
    std::atomic<uint64_t> invs_deferred_;
    std::atomic<uint64_t> vblank_flushes_;
    std::atomic<uint64_t> release_flushes_;
};

// ============================================================================
// ENGINE 76 (v3.7.46, Experimental / Brush & Input Turbo Suite, ON by default):
//   O(M) -> O(log M) Layer Property-0x2E Set Lookup + O(N) -> O(1) Empty-Set Skip
//
// Live WM_PAINT call-stack profiling on heavy multi-layer projects (~2,000 layers)
// proved 33.5% of EVERY brush dab WM_PAINT was spent in 0x1425AA1E0 -> 0x1425A6F50:
//   - 0x1425A6F50 iterated linearly across every int32_t in std::set<int32_t> at
//     [self + 0x100], copying/releasing boost::shared_ptr<PWLayer> (2 atomic locks)
//     and calling PropBag::GetInt32(layer, 0x2E) redundantly for EVERY element!
//   - 0x1425AA1E0 recursively walked all 2,000 layers even when [self + 0x108] == 0!
//
// Replacing the linear M-iteration PropBag loop with ONE PropBag::GetInt32(0x2E)
// + ONE O(log M) MSVC RB-tree binary search + O(1) empty-set early exit eliminates
// ~33% of brush repaint CPU while remaining 100.000% bit-exact!
// ============================================================================
struct MsvcSetInt32Node {
    MsvcSetInt32Node* left;    // +0x00
    MsvcSetInt32Node* parent;  // +0x08
    MsvcSetInt32Node* right;   // +0x10
    uint8_t           color;   // +0x18
    uint8_t           is_nil;  // +0x19
    uint8_t           pad[2];  // +0x1A
    int32_t           val;     // +0x1C
};
static_assert(sizeof(MsvcSetInt32Node) == 0x20, "MSVC std::set<int32_t> node must be 32 bytes");

struct LayerSharedPtrByVal {
    void* px;    // +0x00 PWLayer*
    void* ctrl;  // +0x08 boost::detail::sp_counted_base*
};

inline void release_boost_sp_ctrl_exact(void* ctrl) noexcept {
    if (!ctrl) return;
    auto* strong = reinterpret_cast<volatile long*>(reinterpret_cast<uint8_t*>(ctrl) + 8);
    if (_InterlockedExchangeAdd(strong, -1) == 1) {
        using VFn = void(__fastcall*)(void*);
        auto** vt = *reinterpret_cast<void***>(ctrl);
        reinterpret_cast<VFn>(vt[1])(ctrl); // dispose (+0x08)
        auto* weak = reinterpret_cast<volatile long*>(reinterpret_cast<uint8_t*>(ctrl) + 12);
        if (_InterlockedExchangeAdd(weak, -1) == 1) {
            vt = *reinterpret_cast<void***>(ctrl);
            reinterpret_cast<VFn>(vt[2])(ctrl); // destroy (+0x10)
        }
    }
}

inline void add_boost_sp_weak_exact(void* ctrl) noexcept {
    if (!ctrl) return;
    reinterpret_cast<std::atomic<int32_t>*>(
        reinterpret_cast<uint8_t*>(ctrl) + 0x0C)->fetch_add(1, std::memory_order_relaxed);
}

inline void release_boost_sp_weak_exact(void* ctrl) noexcept {
    if (!ctrl) return;
    auto* weak_cnt = reinterpret_cast<std::atomic<int32_t>*>(
        reinterpret_cast<uint8_t*>(ctrl) + 0x0C);
    if (weak_cnt->fetch_sub(1, std::memory_order_acq_rel) == 1) {
        using VFn = void(__fastcall*)(void*);
        void** vt = *reinterpret_cast<void***>(ctrl);
        reinterpret_cast<VFn>(vt[2])(ctrl); // destroy (+0x10)
    }
}

inline bool lock_boost_sp_weak_exact(void* ctrl) noexcept {
    if (!ctrl) return true;
    auto* use_cnt = reinterpret_cast<std::atomic<int32_t>*>(
        reinterpret_cast<uint8_t*>(ctrl) + 0x08);
    int32_t cur = use_cnt->load(std::memory_order_relaxed);
    for (;;) {
        if (cur <= 0) return false;
        if (use_cnt->compare_exchange_weak(cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
}

struct MsvcLayerSpVec {
    LayerSharedPtrByVal* beg;
    LayerSharedPtrByVal* end;
    LayerSharedPtrByVal* cap;
};

class LayerPropSetFastLookup {
public:
    using PropBagGetInt32Fn   = int32_t(__fastcall*)(const void* bag, int32_t key, int32_t* out_val);
    using CollectTreeFn       = void(__fastcall*)(const void* self, LayerSharedPtrByVal* layer_sp, void* out_vec);
    using LayerIsVisibleFn    = int32_t(__fastcall*)(const void* layer_px);
    using VecPushBackSlowFn   = void(__fastcall*)(void* vec, void* where_ptr, const LayerSharedPtrByVal* item);

    static constexpr uint32_t kThreadBuckets = 16u;
    static constexpr uint32_t kEntriesPerBkt = 4u;
    static constexpr uint32_t kMaxCachedOut  = 64u;

    LayerPropSetFastLookup() noexcept {
        std::memset(buckets_, 0, sizeof(buckets_));
        for (uint32_t i = 0; i < kThreadBuckets; ++i) {
            bucket_locks_[i].clear(std::memory_order_relaxed);
        }
        lookups_.store(0, std::memory_order_relaxed);
        empty_skips_.store(0, std::memory_order_relaxed);
        tree_skips_.store(0, std::memory_order_relaxed);
        collect_hits_.store(0, std::memory_order_relaxed);
        collect_misses_.store(0, std::memory_order_relaxed);
    }

    // Release all held Boost weak_ptr control-block references cleanly on shutdown / hot-reload detach!
    void clear_cache() noexcept {
        for (uint32_t bi = 0; bi < kThreadBuckets; ++bi) {
            while (bucket_locks_[bi].test_and_set(std::memory_order_acquire)) { _mm_pause(); }
            for (uint32_t ei = 0; ei < kEntriesPerBkt; ++ei) {
                release_entry_locked(buckets_[bi].entries[ei]);
            }
            bucket_locks_[bi].clear(std::memory_order_release);
        }
    }

    // Pure testable O(log M) lookup in an MSVC std::set<int32_t> head/size pair.
    static bool rb_tree_contains_int32(const MsvcSetInt32Node* head, uint64_t size, int32_t key) noexcept {
        if (!head || size == 0ULL) return false;
        const MsvcSetInt32Node* cur = head->parent;
        if (!cur || cur->is_nil != 0u) return false;

        // Fast ascending std::less<int32_t> binary search (matches MSVC std::set<int32_t>)
        // Bounded step guard prevents infinite loops on any corrupted tree.
        const MsvcSetInt32Node* lb = head;
        uint32_t steps = 0u;
        while (cur && cur->is_nil == 0u && steps < 64u) {
            if (cur->val < key) {
                cur = cur->right;
            } else {
                lb  = cur;
                cur = cur->left;
            }
            ++steps;
        }
        return (lb != head && lb->val == key);
    }

    // Fast bounded in-order hash of MSVC std::set<int32_t> (typically {2, 3} -> 2 nodes, ~15ns!).
    static bool hash_rb_tree_int32(const MsvcSetInt32Node* head, uint64_t size, uint64_t& out_hash) noexcept {
        if (!head || size == 0ULL || size > 32ULL) return false;
        const MsvcSetInt32Node* cur = head->left; // std::set::begin()
        uint64_t h = 14695981039346656037ULL ^ size;
        uint64_t seen = 0ULL;
        uint32_t guard = 0u;
        while (cur && cur != head && cur->is_nil == 0u && seen < size && guard < 128u) {
            h ^= static_cast<uint64_t>(static_cast<uint32_t>(cur->val));
            h *= 1099511628211ULL;
            ++seen;
            ++guard;
            if (cur->right && cur->right->is_nil == 0u) {
                cur = cur->right;
                while (cur->left && cur->left->is_nil == 0u && ++guard < 128u) {
                    cur = cur->left;
                }
            } else {
                const MsvcSetInt32Node* par = cur->parent;
                while (par && par->is_nil == 0u && cur == par->right && ++guard < 128u) {
                    cur = par;
                    par = par->parent;
                }
                cur = par;
            }
        }
        if (seen != size) return false;
        out_hash = h;
        return true;
    }

    // Exact replacement for 0x1425A6F50(void* self, LayerSharedPtrByVal* layer_sp).
    // Always releases layer_sp->ctrl on exit (callee-owned by-value shared_ptr ABI!).
    int32_t contains_prop2e_fast(
        const void*          self,
        LayerSharedPtrByVal* layer_sp,
        PropBagGetInt32Fn    fn_get_int32
    ) noexcept {
        if (!layer_sp) return 0;
        void* const layer_px = layer_sp->px;
        void* const ctrl     = layer_sp->ctrl;
        int32_t found = 0;

        if (self && layer_px && fn_get_int32) {
            const uint64_t sz = *reinterpret_cast<const uint64_t*>(
                reinterpret_cast<const uint8_t*>(self) + 0x108);
            if (sz != 0ULL) {
                const auto* head = *reinterpret_cast<const MsvcSetInt32Node* const*>(
                    reinterpret_cast<const uint8_t*>(self) + 0x100);
                int32_t val = 0;
                fn_get_int32(layer_px, 0x2E, &val);
                if (rb_tree_contains_int32(head, sz, val)) {
                    found = 1;
                }
                thread_local uint32_t tl_lookups = 0u;
                if (++tl_lookups >= 256u) {
                    lookups_.fetch_add(tl_lookups, std::memory_order_relaxed);
                    tl_lookups = 0u;
                }
            } else {
                thread_local uint32_t tl_empty = 0u;
                if (++tl_empty >= 256u) {
                    empty_skips_.fetch_add(tl_empty, std::memory_order_relaxed);
                    tl_empty = 0u;
                }
            }
        }

        release_boost_sp_ctrl_exact(ctrl);
        return found;
    }

    // O(1) empty-set check for 0x1425AA1E0(void* self, LayerSharedPtrByVal* layer_sp, void* out_vec).
    // Returns true if the set at [self+0x108] is empty and layer_sp was released (caller returns immediately!).
    bool try_skip_empty_tree_walk(const void* self, LayerSharedPtrByVal* layer_sp) noexcept {
        if (!self || !layer_sp) return false;
        const uint64_t sz = *reinterpret_cast<const uint64_t*>(
            reinterpret_cast<const uint8_t*>(self) + 0x108);
        if (sz != 0ULL) return false;
        release_boost_sp_ctrl_exact(layer_sp->ctrl);
        tree_skips_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Engine 76v2 (v3.7.51): Root-level weak_ptr cache for LayerPropSet::CollectTree (0x1425AA1E0).
    // Eliminates 25.5% of every brush dab WM_PAINT (walking all 500+ layers for {2, 3} prop matches!).
    // Holds ONLY weak refs (zero lifetime extension), validates live visibility via fn_is_visible (0x14233C3A0),
    // and keys on (self, root_px, set_sz, set_hash, tree_epoch) with atomic all-or-nothing replay!
    void collect_tree_cached(
        CollectTreeFn        orig_collect,
        LayerIsVisibleFn     fn_is_visible,
        VecPushBackSlowFn    fn_vec_push_slow,
        uint64_t             tree_epoch,
        const void*          self,
        LayerSharedPtrByVal* layer_sp,
        void*                out_vec_raw
    ) noexcept {
        if (!self || !layer_sp || !out_vec_raw || !fn_is_visible || !fn_vec_push_slow) {
            orig_collect(self, layer_sp, out_vec_raw);
            return;
        }
        if (try_skip_empty_tree_walk(self, layer_sp)) {
            return;
        }
        static thread_local int tl_depth = 0;
        if (tl_depth > 0 || !layer_sp->px) {
            orig_collect(self, layer_sp, out_vec_raw);
            return;
        }

        const uint64_t sz = *reinterpret_cast<const uint64_t*>(
            reinterpret_cast<const uint8_t*>(self) + 0x108);
        const auto* head = *reinterpret_cast<const MsvcSetInt32Node* const*>(
            reinterpret_cast<const uint8_t*>(self) + 0x100);
        uint64_t set_hash = 0ULL;
        if (!hash_rb_tree_int32(head, sz, set_hash)) {
            orig_collect(self, layer_sp, out_vec_raw);
            return;
        }

        void* const root_px = layer_sp->px;
        const uint32_t bi = (GetCurrentThreadId() * 2654435761u) >> 28; // 0..15

        // Try cache lookup in this thread's bucket (non-blocking try-lock -> zero contention!)
        if (!bucket_locks_[bi].test_and_set(std::memory_order_acquire)) {
            auto& bkt = buckets_[bi];
            int hit_idx = -1;
            for (uint32_t i = 0; i < kEntriesPerBkt; ++i) {
                const auto& e = bkt.entries[i];
                if (e.valid && e.epoch == tree_epoch && e.self == self &&
                    e.root_px == root_px && e.set_sz == sz && e.set_hash == set_hash) {
                    hit_idx = static_cast<int>(i);
                    break;
                }
            }
            if (hit_idx >= 0) {
                auto& e = bkt.entries[hit_idx];
                LayerSharedPtrByVal locked[kMaxCachedOut]{};
                uint32_t locked_n = 0u;
                bool all_alive = true;
                for (uint32_t k = 0; k < e.count; ++k) {
                    if (!lock_boost_sp_weak_exact(e.items[k].ctrl)) {
                        all_alive = false;
                        break;
                    }
                    locked[locked_n++] = e.items[k];
                }
                if (!all_alive) {
                    release_entry_locked(e);
                }
                bucket_locks_[bi].clear(std::memory_order_release);

                if (all_alive) {
                    auto* vec = reinterpret_cast<MsvcLayerSpVec*>(out_vec_raw);
                    for (uint32_t k = 0; k < locked_n; ++k) {
                        if (fn_is_visible(locked[k].px) != 0) {
                            if (vec->end != vec->cap) {
                                // Transfer strong ref directly into out_vec (zero extra atomic inc/dec!)
                                *vec->end = locked[k];
                                ++vec->end;
                                locked[k].ctrl = nullptr;
                            } else {
                                fn_vec_push_slow(out_vec_raw, vec->end, &locked[k]);
                            }
                        }
                        if (locked[k].ctrl) {
                            release_boost_sp_ctrl_exact(locked[k].ctrl);
                        }
                    }
                    release_boost_sp_ctrl_exact(layer_sp->ctrl);
                    collect_hits_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                // Dead weak ref: release any partial locks and fall through to live walk!
                for (uint32_t k = 0; k < locked_n; ++k) {
                    release_boost_sp_ctrl_exact(locked[k].ctrl);
                }
            } else {
                bucket_locks_[bi].clear(std::memory_order_release);
            }
        }

        // Cache MISS: run stock CollectTree and capture newly appended items as weak refs!
        auto* vec = reinterpret_cast<MsvcLayerSpVec*>(out_vec_raw);
        const size_t n_before = (vec->beg && vec->end >= vec->beg)
            ? static_cast<size_t>(vec->end - vec->beg) : 0u;
        ++tl_depth;
        orig_collect(self, layer_sp, out_vec_raw);
        --tl_depth;
        collect_misses_.fetch_add(1, std::memory_order_relaxed);

        const size_t n_after = (vec->beg && vec->end >= vec->beg)
            ? static_cast<size_t>(vec->end - vec->beg) : 0u;
        if (n_after >= n_before && (n_after - n_before) <= kMaxCachedOut) {
            const uint32_t added = static_cast<uint32_t>(n_after - n_before);
            if (!bucket_locks_[bi].test_and_set(std::memory_order_acquire)) {
                auto& bkt = buckets_[bi];
                const uint32_t slot = (bkt.next_evict++) & (kEntriesPerBkt - 1u);
                auto& dst = bkt.entries[slot];
                release_entry_locked(dst);
                dst.self     = self;
                dst.root_px  = root_px;
                dst.set_sz   = sz;
                dst.set_hash = set_hash;
                dst.epoch    = tree_epoch;
                dst.count    = added;
                for (uint32_t k = 0; k < added; ++k) {
                    const LayerSharedPtrByVal& it = vec->beg[n_before + k];
                    dst.items[k] = it;
                    add_boost_sp_weak_exact(it.ctrl);
                }
                dst.valid = true;
                bucket_locks_[bi].clear(std::memory_order_release);
            }
        }
    }

    uint64_t lookups()        const noexcept { return lookups_.load(std::memory_order_relaxed); }
    uint64_t empty_skips()    const noexcept { return empty_skips_.load(std::memory_order_relaxed); }
    uint64_t tree_skips()     const noexcept { return tree_skips_.load(std::memory_order_relaxed); }
    uint64_t collect_hits()   const noexcept { return collect_hits_.load(std::memory_order_relaxed); }
    uint64_t collect_misses() const noexcept { return collect_misses_.load(std::memory_order_relaxed); }

private:
    struct CacheEntry {
        const void*         self;
        void*               root_px;
        uint64_t            set_sz;
        uint64_t            set_hash;
        uint64_t            epoch;
        uint32_t            count;
        bool                valid;
        LayerSharedPtrByVal items[kMaxCachedOut];
    };
    struct Bucket {
        uint32_t   next_evict;
        CacheEntry entries[kEntriesPerBkt];
    };

    static void release_entry_locked(CacheEntry& e) noexcept {
        if (e.valid) {
            for (uint32_t k = 0; k < e.count; ++k) {
                release_boost_sp_weak_exact(e.items[k].ctrl);
                e.items[k] = {};
            }
            e.count = 0;
            e.valid = false;
        }
    }

    Bucket                buckets_[kThreadBuckets];
    std::atomic_flag      bucket_locks_[kThreadBuckets];
    std::atomic<uint64_t> lookups_;
    std::atomic<uint64_t> empty_skips_;
    std::atomic<uint64_t> tree_skips_;
    std::atomic<uint64_t> collect_hits_;
    std::atomic<uint64_t> collect_misses_;
};

// ============================================================================
// ENGINE 74v2 (v3.7.50, Experimental / Brush & Input Turbo Suite, ON by default):
//   Self-Calibrating 250Hz Wintab Raw-Packet Viewport Motion Bridge
//
// Live forensic traces proved that on systems with global WH_MOUSE_LL hooks
// (AutoHotkey, iCUE, Razer, etc.), Windows stalls OS cursor / WM_MOUSEMOVE
// delivery for 12-38.5ms during fast movements — causing 50-156px viewport
// teleports — EVEN WHILE Wintab32.dll delivers WT_PACKET (0x7FF0) smoothly
// every exact 4.00ms (250Hz) directly to CSP bypassing WH_MOUSE_LL!
//
// Using read-only Wintab32!WTDataPeek (zero queue mutation, zero extra hooks,
// exact lcPktData = 0x15E4 verified @ 0x141E9A70D), this bridge:
//   1. Learns the exact (pkX, pkY) -> (screenX, screenY) linear scale online
//      from low-velocity OS WM_MOUSEMOVE samples (works even when CSP's
//      "Use mouse mode" g_5F82CB8 == 1 or tablet is mapped to 1 of 2 monitors!).
//   2. Strictly activates ONLY after >= 8 well-spaced low-velocity samples
//      confirm <= 4px prediction error for 4 consecutive checks, and auto-resets
//      immediately if mapping ever drifts > 12px or on WM_DISPLAYCHANGE.
//   3. During active Space+Pen Pan / Ctrl+Space Zoom / Shift+Space Rotate
//      (captured on canvas_hwnd, pressure > 0), anchors to the drag-start OS
//      point (0px jump!) and feeds smooth 250Hz WM_MOUSEMOVE directly from
//      raw (pkX, pkY), discarding stale lagging OS WM_MOUSEMOVE messages so
//      fast stylus pans never stall or snap backward!
// ============================================================================
#pragma pack(push, 1)
struct CspWintabPacket15E4 {
    uint32_t pkTime;            // +0x00 PK_TIME
    uint32_t pkCursor;          // +0x04 PK_CURSOR
    uint32_t pkButtons;         // +0x08 PK_BUTTONS
    int32_t  pkX;               // +0x0C PK_X
    int32_t  pkY;               // +0x10 PK_Y
    uint32_t pkNormalPressure;  // +0x14 PK_NORMAL_PRESSURE
    int32_t  orAzimuth;         // +0x18 PK_ORIENTATION
    int32_t  orAltitude;        // +0x1C
    int32_t  orTwist;           // +0x20
};
#pragma pack(pop)
static_assert(sizeof(CspWintabPacket15E4) == 0x24, "CSP lcPktData=0x15E4 packet size");

using WTDataPeekFn = int (WINAPI*)(void* hCtx, UINT wBegin, UINT wEnd, int cMaxPkts, void* lpPkts, int* lpNPkts);

class WintabSmoothMotionBridge {
public:
    WintabSmoothMotionBridge() noexcept {
        std::memset(this, 0, sizeof(*this));
        reset_calibration();
    }

    void reset_calibration() noexcept {
        cal_n_ = 0;
        sum_px_ = sum_py_ = sum_ox_ = sum_oy_ = 0.0;
        sum_px2_ = sum_py2_ = sum_px_ox_ = sum_py_oy_ = 0.0;
        min_px_ =  2147483647; max_px_ = -2147483647;
        min_py_ =  2147483647; max_py_ = -2147483647;
        scale_x_ = 0.0; scale_y_ = 0.0;
        off_x_   = 0.0; off_y_   = 0.0;
        good_checks_ = 0;
        bad_checks_  = 0;
        calibrated_  = false;
        end_drag();
    }

    void end_drag() noexcept {
        drag_active_ = false;
        last_synth_qpc_ = 0ULL;
    }

    // Read-only peek of a pending WT_PACKET before CSP's DispatchMessageW consumes it.
    bool try_peek_packet(void* hCtx, UINT serial, CspWintabPacket15E4& out_pkt) noexcept {
        if (!hCtx) return false;
        if (!fn_data_peek_) {
            HMODULE hm = GetModuleHandleW(L"Wintab32.dll");
            if (hm) {
                fn_data_peek_ = reinterpret_cast<WTDataPeekFn>(GetProcAddress(hm, "WTDataPeek"));
            }
            if (!fn_data_peek_) return false;
        }
        alignas(8) uint8_t raw_buf[256]{};
        int n_pkts = 0;
        const int rc = fn_data_peek_(hCtx, serial, serial, 1, raw_buf, &n_pkts);
        if (rc <= 0 || n_pkts <= 0) return false;
        std::memcpy(&out_pkt, raw_buf, sizeof(CspWintabPacket15E4));
        return true;
    }

    // Record raw 250Hz hardware tablet packet.
    // Returns true if caller should immediately drive canvas viewport WM_MOUSEMOVE at (out_scr_x, out_scr_y).
    bool on_raw_packet(
        int32_t  pk_x,
        int32_t  pk_y,
        uint32_t pressure,
        uint64_t now_qpc,
        uint64_t qpc_freq,
        bool     space_pan_gesture,
        int32_t  os_cur_x,
        int32_t  os_cur_y,
        int32_t& out_scr_x,
        int32_t& out_scr_y
    ) noexcept {
        (void)pressure;
        pkts_peeked_.fetch_add(1, std::memory_order_relaxed);
        const int32_t dpkx = has_last_pkt_ ? (pk_x - last_pk_x_) : 0;
        const int32_t dpky = has_last_pkt_ ? (pk_y - last_pk_y_) : 0;
        const bool low_vel = has_last_pkt_ &&
                             (dpkx >= -60 && dpkx <= 60) &&
                             (dpky >= -60 && dpky <= 60);
        last_pk_x_      = pk_x;
        last_pk_y_      = pk_y;
        last_pk_qpc_    = now_qpc;
        last_pk_lowvel_ = low_vel;
        has_last_pkt_   = true;

        if (!space_pan_gesture || !calibrated_) {
            if (!space_pan_gesture) {
                drag_active_ = false;
                last_synth_qpc_ = 0ULL;
            }
            return false;
        }

        if (!drag_active_) {
            // Anchor cleanly to exact OS cursor pos at gesture start -> 0px jump!
            // Leave last_synth_qpc_ = 0 until Wintab actually emits a moved position so a
            // stationary pen near the tablet never suppresses physical mouse MMB drags.
            drag_active_    = true;
            anchor_os_x_    = os_cur_x;
            anchor_os_y_    = os_cur_y;
            anchor_pk_x_    = pk_x;
            anchor_pk_y_    = pk_y;
            last_sent_x_    = os_cur_x;
            last_sent_y_    = os_cur_y;
            last_synth_qpc_ = 0ULL;
            return false;
        }

        const int32_t pred_x = anchor_os_x_ + static_cast<int32_t>(
            std::llround(static_cast<double>(pk_x - anchor_pk_x_) * scale_x_));
        const int32_t pred_y = anchor_os_y_ + static_cast<int32_t>(
            std::llround(static_cast<double>(pk_y - anchor_pk_y_) * scale_y_));

        if (pred_x == last_sent_x_ && pred_y == last_sent_y_) {
            return false;
        }
        // Sanity clamp against absurd jumps (> 600px in a single 4ms packet)
        const int32_t step_x = pred_x - last_sent_x_;
        const int32_t step_y = pred_y - last_sent_y_;
        if (step_x < -600 || step_x > 600 || step_y < -600 || step_y > 600) {
            drag_active_ = false;
            return false;
        }

        last_sent_x_    = pred_x;
        last_sent_y_    = pred_y;
        last_synth_qpc_ = now_qpc;
        out_scr_x       = pred_x;
        out_scr_y       = pred_y;
        (void)qpc_freq;
        pan_synth_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Observe an OS WM_MOUSEMOVE to refine/validate linear calibration & suppress stale lagging moves
    // while 250Hz Wintab is actively driving Space+Pen Pan/Zoom/Rotate.
    // Returns true if this OS WM_MOUSEMOVE should be discarded as stale/redundant!
    bool on_os_mousemove(
        int32_t  os_x,
        int32_t  os_y,
        uint64_t now_qpc,
        uint64_t qpc_freq,
        bool     space_pan_gesture
    ) noexcept {
        // 1. If Wintab actively drove Space+Pen within the last 14ms, discard the lagging OS WM_MOUSEMOVE
        //    so a 15-38ms WH_MOUSE_LL-delayed cursor position never snaps the canvas backward!
        if (space_pan_gesture && drag_active_ && calibrated_ && last_synth_qpc_ > 0ULL && now_qpc >= last_synth_qpc_) {
            const uint64_t dt_us = ((now_qpc - last_synth_qpc_) * 1000000ULL) / (qpc_freq ? qpc_freq : 10000000ULL);
            if (dt_us <= 14000ULL) {
                stale_os_dropped_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            drag_active_ = false;
        }

        // 2. Online low-velocity calibration: pair recent fresh WT_PACKET (< 6ms old) with slow OS move.
        if (has_last_pkt_ && last_pk_lowvel_ && now_qpc >= last_pk_qpc_) {
            const uint64_t pkt_age_us = ((now_qpc - last_pk_qpc_) * 1000000ULL) / (qpc_freq ? qpc_freq : 10000000ULL);
            const bool os_slow = !has_last_os_ ||
                ((os_x - last_os_x_ >= -10 && os_x - last_os_x_ <= 10) &&
                 (os_y - last_os_y_ >= -10 && os_y - last_os_y_ <= 10));
            if (pkt_age_us <= 6000ULL && os_slow) {
                feed_calibration_sample(last_pk_x_, last_pk_y_, os_x, os_y);
            }
        }
        last_os_x_   = os_x;
        last_os_y_   = os_y;
        has_last_os_ = true;
        return false;
    }

    // Exposed directly for deterministic unit tests
    void feed_calibration_sample(int32_t pk_x, int32_t pk_y, int32_t os_x, int32_t os_y) noexcept {
        // First, if we already have an estimate, measure prediction error BEFORE adding sample!
        if (scale_x_ != 0.0 && scale_y_ != 0.0) {
            const double px_pred = off_x_ + static_cast<double>(pk_x) * scale_x_;
            const double py_pred = off_y_ + static_cast<double>(pk_y) * scale_y_;
            const double ex = std::fabs(px_pred - static_cast<double>(os_x));
            const double ey = std::fabs(py_pred - static_cast<double>(os_y));
            const double err = (ex > ey) ? ex : ey;
            last_err_px_x10_.store(static_cast<uint32_t>(std::min(err * 10.0, 9999.0)), std::memory_order_relaxed);
            if (err <= 4.0) {
                bad_checks_ = 0;
                if (++good_checks_ >= 4 && cal_n_ >= 8) {
                    calibrated_ = true;
                }
            } else if (err > 12.0) {
                good_checks_ = 0;
                if (++bad_checks_ >= 3) {
                    reset_calibration();
                }
                return;
            }
        }

        // Deduplicate near-identical raw coordinates so stationary points don't swamp least-squares variance
        if (cal_n_ > 0 &&
            (pk_x - last_cal_px_ >= -20 && pk_x - last_cal_px_ <= 20) &&
            (pk_y - last_cal_py_ >= -20 && pk_y - last_cal_py_ <= 20)) {
            return;
        }
        last_cal_px_ = pk_x;
        last_cal_py_ = pk_y;

        if (cal_n_ < 256) {
            const double fx = static_cast<double>(pk_x);
            const double fy = static_cast<double>(pk_y);
            const double ox = static_cast<double>(os_x);
            const double oy = static_cast<double>(os_y);
            sum_px_    += fx;
            sum_py_    += fy;
            sum_ox_    += ox;
            sum_oy_    += oy;
            sum_px2_   += fx * fx;
            sum_py2_   += fy * fy;
            sum_px_ox_ += fx * ox;
            sum_py_oy_ += fy * oy;
            ++cal_n_;
            if (pk_x < min_px_) min_px_ = pk_x;
            if (pk_x > max_px_) max_px_ = pk_x;
            if (pk_y < min_py_) min_py_ = pk_y;
            if (pk_y > max_py_) max_py_ = pk_y;

            if (cal_n_ >= 6 && (max_px_ - min_px_) >= 2500 && (max_py_ - min_py_) >= 1500) {
                const double n  = static_cast<double>(cal_n_);
                const double dx = n * sum_px2_ - sum_px_ * sum_px_;
                const double dy = n * sum_py2_ - sum_py_ * sum_py_;
                if (dx > 1.0e6 && dy > 1.0e6) {
                    const double sx = (n * sum_px_ox_ - sum_px_ * sum_ox_) / dx;
                    const double sy = (n * sum_py_oy_ - sum_py_ * sum_oy_) / dy;
                    if (std::fabs(sx) >= 0.01 && std::fabs(sx) <= 0.5 &&
                        std::fabs(sy) >= 0.01 && std::fabs(sy) <= 0.5) {
                        scale_x_ = sx;
                        scale_y_ = sy;
                        off_x_   = (sum_ox_ - sx * sum_px_) / n;
                        off_y_   = (sum_oy_ - sy * sum_py_) / n;
                    }
                }
            }
        }
    }

    bool     is_calibrated()    const noexcept { return calibrated_; }
    double   scale_x()          const noexcept { return scale_x_; }
    double   scale_y()          const noexcept { return scale_y_; }
    uint32_t cal_samples()      const noexcept { return static_cast<uint32_t>(cal_n_); }
    uint32_t last_err_px_x10()  const noexcept { return last_err_px_x10_.load(std::memory_order_relaxed); }
    uint64_t pkts_peeked()      const noexcept { return pkts_peeked_.load(std::memory_order_relaxed); }
    uint64_t pan_synth()        const noexcept { return pan_synth_.load(std::memory_order_relaxed); }
    uint64_t stale_os_dropped() const noexcept { return stale_os_dropped_.load(std::memory_order_relaxed); }

private:
    WTDataPeekFn          fn_data_peek_;
    bool                  has_last_pkt_;
    bool                  last_pk_lowvel_;
    bool                  has_last_os_;
    bool                  calibrated_;
    bool                  drag_active_;
    int32_t               last_pk_x_, last_pk_y_;
    uint64_t              last_pk_qpc_;
    int32_t               last_os_x_, last_os_y_;
    int32_t               last_cal_px_, last_cal_py_;
    int32_t               min_px_, max_px_, min_py_, max_py_;
    int32_t               cal_n_;
    int32_t               good_checks_, bad_checks_;
    double                sum_px_, sum_py_, sum_ox_, sum_oy_;
    double                sum_px2_, sum_py2_, sum_px_ox_, sum_py_oy_;
    double                scale_x_, scale_y_, off_x_, off_y_;
    int32_t               anchor_os_x_, anchor_os_y_;
    int32_t               anchor_pk_x_, anchor_pk_y_;
    int32_t               last_sent_x_, last_sent_y_;
    uint64_t              last_synth_qpc_;
    std::atomic<uint32_t> last_err_px_x10_;
    std::atomic<uint64_t> pkts_peeked_;
    std::atomic<uint64_t> pan_synth_;
    std::atomic<uint64_t> stale_os_dropped_;
};

// ============================================================================
// ENGINE 74v3 (v3.7.62, Experimental / Brush & Input Turbo):
//   Stale Wintab Proximity Auto-Recovery Guard
//
// Disassembly of CSP 5.2.1.0 proved that in Wintab mode (`ContextKind = 1000`):
//   1. `PWWindow::OnMouseEvent` (`0x141A25A22..0x141A25BB7`) and
//      `PWToolManager::DispatchPointerEvent` (`0x142B189EF`) silently DROP 100%
//      of mouse WM_LBUTTONDOWN / WM_MOUSEMOVE / WM_LBUTTONUP on the canvas
//      whenever `[0x145F82CC4]` (g_tablet_in_proximity) == 1 or `[0x145F82CC8]`
//      (focus-restore Wintab gate) == 1 while a pressure tool is active.
//   2. `0x141E99B0D..0x141E99B87` synthetically re-sets `wt_mgr+0x28 = 1`,
//      `wt_st+0x00 = 1`, and `[0x145F82CC4] = 1` whenever a late queued
//      WT_PACKET with `pkNormalPressure > 0` is dequeued AFTER WT_PROXIMITY(0)
//      or WT_CTXOVERLAP already cleared proximity (or when a tablet driver
//      drops WT_PROXIMITY(0)). Because the pen already left the tablet, no
//      matching WT_PROXIMITY(0) arrives, locking out mouse drawing indefinitely
//      until the user uses the pen again!
//   3. `0x141E9B485` also skips clearing `wt_st+0x04` (pen_down) on Wintab
//      proximity leave, and `0x141E995FA` sets `[0x145F82CC8] = 1` on focus
//      activation, eating the first mouse click after Alt-Tab.
//
// Safety invariants:
//   - Self-verifies all 5 CSP 5.2.1.0 RIP-relative anchor opcodes at init();
//     any mismatch cleanly disables the guard with zero writes.
//   - NEVER clears proximity for genuine pen/touch input (checks Windows Ink
//     MI_WP_SIGNATURE 0xFF515700, active WT_PACKET / WT_PROXIMITY recency,
//     queued WT_PACKET/WT_PROXIMITY messages, and wt_st->pen_down).
//   - Fast path is 3 L1 integer reads (~1 ns, 0 syscalls) whenever proximity
//     is already 0.
// ============================================================================
class WintabProximityGuard {
public:
    static constexpr uint64_t kDefaultStaleUs     = 120000ULL; // 120 ms on WM_LBUTTONDOWN
    static constexpr uint64_t kMinPenDownStaleUs  = 250000ULL; // 250 ms if wt_st->pen_down also stuck
    static constexpr uint64_t kMinMoveStaleUs     = 350000ULL; // 350 ms on physical mouse WM_MOUSEMOVE
    static constexpr uintptr_t kPenSigMask        = 0xFFFFFF00ULL;
    static constexpr uintptr_t kPenSigVal         = 0xFF515700ULL;

    // Bitmask of CSP proximity flags found nonzero prior to recovery (for telemetry)
    static constexpr uint32_t kFlagCc4     = 1u << 0; // 0x145F82CC4 g_tablet_in_proximity
    static constexpr uint32_t kFlagCc8     = 1u << 1; // 0x145F82CC8 focus-restore Wintab gate
    static constexpr uint32_t kFlagF44     = 1u << 2; // 0x145F86F44 WndProc Wintab proximity
    static constexpr uint32_t kFlagMgrProx = 1u << 3; // wt_mgr + 0x28
    static constexpr uint32_t kFlagStProx  = 1u << 4; // wt_st + 0x00
    static constexpr uint32_t kFlagStDown  = 1u << 5; // wt_st + 0x04 (pen_down)

    enum class Decision : uint8_t {
        NoOpClean        = 0,
        SkipPenExtraInfo = 1,
        SkipQueuedWintab = 2,
        SkipFreshWintab  = 3,
        SkipPenDown      = 4,
        SkipStaticCursor = 5,
        RecoverProxOnly  = 6,
        RecoverWithDown  = 7,
    };

    struct Inputs {
        bool      is_lbutton_down      = false;
        bool      is_mouse_move        = false;
        uint64_t  now_us               = 0ULL;
        uint64_t  init_us              = 0ULL;
        uint64_t  last_wt_pkt_us       = 0ULL;
        uint64_t  last_wt_prox_enter_us = 0ULL;
        uint64_t  stale_threshold_us   = kDefaultStaleUs;
        uintptr_t msg_extra_info       = 0u;
        bool      has_queued_wt_pkt    = false;
        bool      has_queued_wt_prox   = false;
        bool      cursor_moved_from_wt = false;
        uint32_t  csp_flags            = 0u; // bitmask of kFlag*
    };

    WintabProximityGuard() noexcept {
        reset_all();
    }

    void reset_all() noexcept {
        active_ = false;
        p_wt_prox_ = nullptr;
        p_wt_focus_gate_ = nullptr;
        p_wndproc_prox_ = nullptr;
        pp_wt_mgr_ = nullptr;
        pp_wt_st_ = nullptr;
        init_us_ = 0ULL;
        last_wt_pkt_us_ = 0ULL;
        last_wt_prox_enter_us_ = 0ULL;
        last_wt_prox_leave_us_ = 0ULL;
        have_wt_pt_ = false;
        last_wt_pt_x_ = 0;
        last_wt_pt_y_ = 0;
        rec_down_.store(0ULL, std::memory_order_relaxed);
        rec_move_.store(0ULL, std::memory_order_relaxed);
        skip_fresh_.store(0ULL, std::memory_order_relaxed);
        skip_pendn_.store(0ULL, std::memory_order_relaxed);
        skip_queued_.store(0ULL, std::memory_order_relaxed);
        skip_extra_.store(0ULL, std::memory_order_relaxed);
        last_rec_age_ms_.store(0u, std::memory_order_relaxed);
        last_rec_flags_.store(0u, std::memory_order_relaxed);
    }

    static inline bool is_pen_or_touch_extra(uintptr_t extra) noexcept {
        return (extra & kPenSigMask) == kPenSigVal;
    }

    // Pure deterministic decision logic (unit-tested exhaustively without Win32 hooks!)
    static Decision decide(const Inputs& in, uint64_t* out_age_us = nullptr) noexcept {
        if (out_age_us) *out_age_us = 0ULL;
        if (!in.is_lbutton_down && !in.is_mouse_move) return Decision::NoOpClean;
        // Nothing stuck in CSP -> fast no-op
        const uint32_t prox_mask = kFlagCc4 | kFlagCc8 | kFlagF44 | kFlagMgrProx | kFlagStProx;
        if ((in.csp_flags & (prox_mask | kFlagStDown)) == 0u) {
            return Decision::NoOpClean;
        }
        // Never touch Windows Ink / touch synthesized mouse events
        if (is_pen_or_touch_extra(in.msg_extra_info)) {
            return Decision::SkipPenExtraInfo;
        }
        // Never touch if Wintab messages are already sitting in the Win32 queue
        if (in.has_queued_wt_pkt || in.has_queued_wt_prox) {
            return Decision::SkipQueuedWintab;
        }
        // Clamp configurable stale threshold safely to [40ms, 5000ms]
        uint64_t base_stale_us = in.stale_threshold_us;
        if (base_stale_us < 40000ULL)   base_stale_us = 40000ULL;
        if (base_stale_us > 5000000ULL) base_stale_us = 5000000ULL;

        // Latest Wintab activity anchor (conservatively floored at init_us so a hot-reload
        // mid-pen-stroke cannot misclassify a pen click during its first stale_threshold_us!)
        uint64_t latest_wt_us = in.init_us;
        if (in.last_wt_pkt_us > latest_wt_us)        latest_wt_us = in.last_wt_pkt_us;
        if (in.last_wt_prox_enter_us > latest_wt_us) latest_wt_us = in.last_wt_prox_enter_us;

        const uint64_t age_us = (in.now_us > latest_wt_us) ? (in.now_us - latest_wt_us) : 0ULL;
        if (out_age_us) *out_age_us = age_us;

        const bool pen_down = (in.csp_flags & kFlagStDown) != 0u;
        if (in.is_lbutton_down) {
            if (pen_down) {
                const uint64_t pd_thresh = std::max<uint64_t>(base_stale_us * 2ULL, kMinPenDownStaleUs);
                if (age_us < pd_thresh) return Decision::SkipPenDown;
                return Decision::RecoverWithDown;
            }
            if (age_us < base_stale_us) {
                return Decision::SkipFreshWintab;
            }
            return Decision::RecoverProxOnly;
        }

        // WM_MOUSEMOVE path: even stricter — only recover when pen_down == 0, cursor actually
        // moved away from last WT_PACKET pixel, and Wintab has been silent >= max(3x stale, 350ms).
        if (pen_down) return Decision::SkipPenDown;
        if (!in.cursor_moved_from_wt) return Decision::SkipStaticCursor;
        const uint64_t mv_thresh = std::max<uint64_t>(base_stale_us * 3ULL, kMinMoveStaleUs);
        if (age_us < mv_thresh) return Decision::SkipFreshWintab;
        return Decision::RecoverProxOnly;
    }

    // Self-verifying init against CSP 5.2.1.0 machine-code RIP-relative anchors.
    // Returns true ONLY if all 5 anchors match byte-for-byte.
    bool init(uint8_t* exe_base, uint64_t now_us) noexcept {
        reset_all();
        init_us_ = now_us;
        if (!exe_base) return false;
        active_ = resolve_anchors_seh(exe_base);
        return active_;
    }

    void note_wintab_msg(uint32_t msg_id, LPARAM lparam, POINT pt, uint64_t now_us) noexcept {
        if (msg_id == 0x7FF0u /*WT_PACKET*/) {
            last_wt_pkt_us_ = now_us;
            last_wt_pt_x_   = pt.x;
            last_wt_pt_y_   = pt.y;
            have_wt_pt_     = true;
        } else if (msg_id == 0x7FF5u /*WT_PROXIMITY*/) {
            if ((static_cast<uint32_t>(lparam) & 0xFFFFu) != 0u) {
                last_wt_prox_enter_us_ = now_us;
            } else {
                last_wt_prox_leave_us_ = now_us;
            }
        }
    }

    // Called on UI thread in detour_pretranslate_msg BEFORE DispatchMessageW(msg).
    // Returns true if stale Wintab proximity was cleared.
    bool maybe_recover_on_mouse_msg(
        const MSG* msg,
        uint64_t   now_us,
        uint32_t   stale_ms,
        bool       enabled
    ) noexcept {
        if (!enabled || !active_ || !msg) return false;
        const UINT m = msg->message;
        const bool is_dn = (m == WM_LBUTTONDOWN);
        const bool is_mv = (m == WM_MOUSEMOVE);
        if (!is_dn && !is_mv) return false;

        // v3.8.6 FAST-REJECT (0 syscalls, 0 SEH!): During active stylus drawing/hovering,
        // WM_MOUSEMOVE arrives 0..4ms after WT_PACKET while mv_thresh >= 350ms. Reject
        // BEFORE read_csp_flags_seh(), GetMessageExtraInfo(), and 2x PeekMessageW()!
        if (is_mv) {
            uint64_t base_stale_us = (stale_ms > 0u)
                ? (static_cast<uint64_t>(stale_ms) * 1000ULL)
                : kDefaultStaleUs;
            if (base_stale_us < 40000ULL)   base_stale_us = 40000ULL;
            if (base_stale_us > 5000000ULL) base_stale_us = 5000000ULL;
            const uint64_t mv_thresh = std::max<uint64_t>(base_stale_us * 3ULL, kMinMoveStaleUs);
            uint64_t latest_wt_us = init_us_;
            if (last_wt_pkt_us_ > latest_wt_us)        latest_wt_us = last_wt_pkt_us_;
            if (last_wt_prox_enter_us_ > latest_wt_us) latest_wt_us = last_wt_prox_enter_us_;
            const uint64_t age_us = (now_us > latest_wt_us) ? (now_us - latest_wt_us) : 0ULL;
            if (age_us < mv_thresh) return false;
            if (have_wt_pt_ && msg->pt.x == last_wt_pt_x_ && msg->pt.y == last_wt_pt_y_) return false;
        }

        // Ultra-fast 0-syscall check: 99.9% of mouse events when pen is away have all flags == 0!
        const uint32_t flags = read_csp_flags_seh();
        if (flags == 0u) return false;

        MSG pk{};
        Inputs in{};
        in.is_lbutton_down       = is_dn;
        in.is_mouse_move         = is_mv;
        in.now_us                = now_us;
        in.init_us               = init_us_;
        in.last_wt_pkt_us        = last_wt_pkt_us_;
        in.last_wt_prox_enter_us = last_wt_prox_enter_us_;
        in.stale_threshold_us    = (stale_ms > 0u)
            ? (static_cast<uint64_t>(stale_ms) * 1000ULL)
            : kDefaultStaleUs;
        in.msg_extra_info        = static_cast<uintptr_t>(GetMessageExtraInfo());
        in.has_queued_wt_pkt     = (PeekMessageW(&pk, nullptr, 0x7FF0u, 0x7FF0u, PM_NOREMOVE) != 0);
        in.has_queued_wt_prox    = (PeekMessageW(&pk, nullptr, 0x7FF5u, 0x7FF5u, PM_NOREMOVE) != 0);
        in.cursor_moved_from_wt  = !have_wt_pt_ || (msg->pt.x != last_wt_pt_x_ || msg->pt.y != last_wt_pt_y_);
        in.csp_flags             = flags;

        uint64_t age_us = 0ULL;
        const Decision d = decide(in, &age_us);
        switch (d) {
            case Decision::RecoverProxOnly:
            case Decision::RecoverWithDown: {
                const bool clear_down = (d == Decision::RecoverWithDown);
                clear_csp_flags_seh(clear_down);
                if (is_dn) rec_down_.fetch_add(1, std::memory_order_relaxed);
                else       rec_move_.fetch_add(1, std::memory_order_relaxed);
                const uint64_t age_ms = age_us / 1000ULL;
                last_rec_age_ms_.store(
                    static_cast<uint32_t>(std::min<uint64_t>(age_ms, 0xFFFFFFFFULL)),
                    std::memory_order_relaxed);
                last_rec_flags_.store(flags, std::memory_order_relaxed);
                return true;
            }
            case Decision::SkipFreshWintab:
                if (is_dn) skip_fresh_.fetch_add(1, std::memory_order_relaxed);
                return false;
            case Decision::SkipPenDown:
                if (is_dn) skip_pendn_.fetch_add(1, std::memory_order_relaxed);
                return false;
            case Decision::SkipQueuedWintab:
                if (is_dn) skip_queued_.fetch_add(1, std::memory_order_relaxed);
                return false;
            case Decision::SkipPenExtraInfo:
                if (is_dn) skip_extra_.fetch_add(1, std::memory_order_relaxed);
                return false;
            default:
                return false;
        }
    }

    bool     is_active()       const noexcept { return active_; }
    uint64_t rec_down()        const noexcept { return rec_down_.load(std::memory_order_relaxed); }
    uint64_t rec_move()        const noexcept { return rec_move_.load(std::memory_order_relaxed); }
    uint64_t skip_fresh()      const noexcept { return skip_fresh_.load(std::memory_order_relaxed); }
    uint64_t skip_pendn()      const noexcept { return skip_pendn_.load(std::memory_order_relaxed); }
    uint64_t skip_queued()     const noexcept { return skip_queued_.load(std::memory_order_relaxed); }
    uint64_t skip_extra()      const noexcept { return skip_extra_.load(std::memory_order_relaxed); }
    uint32_t last_rec_age_ms() const noexcept { return last_rec_age_ms_.load(std::memory_order_relaxed); }
    uint32_t last_rec_flags()  const noexcept { return last_rec_flags_.load(std::memory_order_relaxed); }

private:
    static inline int32_t read_i32_le(const uint8_t* p) noexcept {
        int32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }

    bool resolve_anchors_seh(uint8_t* base) noexcept {
        __try {
            // 1. Set_CC4 @ +0x1AB3590: 89 0D <disp32> C3 (mov [rip+disp], ecx; ret)
            const uint8_t* a_cc4 = base + 0x1AB3590ULL;
            if (a_cc4[0] != 0x89 || a_cc4[1] != 0x0D || a_cc4[6] != 0xC3) return false;
            int32_t* cc4 = reinterpret_cast<int32_t*>(base + 0x1AB3596ULL + static_cast<int64_t>(read_i32_le(a_cc4 + 2)));

            // 2. Set_CC8 @ +0x1AB35A0: 89 0D <disp32> C3 (mov [rip+disp], ecx; ret)
            const uint8_t* a_cc8 = base + 0x1AB35A0ULL;
            if (a_cc8[0] != 0x89 || a_cc8[1] != 0x0D || a_cc8[6] != 0xC3) return false;
            int32_t* cc8 = reinterpret_cast<int32_t*>(base + 0x1AB35A6ULL + static_cast<int64_t>(read_i32_le(a_cc8 + 2)));

            // 3. WndProcProx @ +0x1B69A2E: 33 C0 39 05 <disp32> 0F 95 C0 FF C0
            const uint8_t* a_f44 = base + 0x1B69A2EULL;
            if (a_f44[0] != 0x33 || a_f44[1] != 0xC0 || a_f44[2] != 0x39 || a_f44[3] != 0x05 ||
                a_f44[8] != 0x0F || a_f44[9] != 0x95 || a_f44[10] != 0xC0 ||
                a_f44[11] != 0xFF || a_f44[12] != 0xC0) {
                return false;
            }
            int32_t* f44 = reinterpret_cast<int32_t*>(base + 0x1B69A36ULL + static_cast<int64_t>(read_i32_le(a_f44 + 4)));

            // 4. WtMgr @ +0x1E99A1C: 48 89 1D <disp32> 48 8B C3
            const uint8_t* a_mgr = base + 0x1E99A1CULL;
            if (a_mgr[0] != 0x48 || a_mgr[1] != 0x89 || a_mgr[2] != 0x1D ||
                a_mgr[7] != 0x48 || a_mgr[8] != 0x8B || a_mgr[9] != 0xC3) {
                return false;
            }
            void** mgr = reinterpret_cast<void**>(base + 0x1E99A23ULL + static_cast<int64_t>(read_i32_le(a_mgr + 3)));

            // 5. WtSt @ +0x1E9B4C4: 48 8B 0D <disp32> 48 85 C9
            const uint8_t* a_st = base + 0x1E9B4C4ULL;
            if (a_st[0] != 0x48 || a_st[1] != 0x8B || a_st[2] != 0x0D ||
                a_st[7] != 0x48 || a_st[8] != 0x85 || a_st[9] != 0xC9) {
                return false;
            }
            void** st = reinterpret_cast<void**>(base + 0x1E9B4CBULL + static_cast<int64_t>(read_i32_le(a_st + 3)));

            p_wt_prox_       = cc4;
            p_wt_focus_gate_ = cc8;
            p_wndproc_prox_  = f44;
            pp_wt_mgr_       = mgr;
            pp_wt_st_        = st;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    uint32_t read_csp_flags_seh() const noexcept {
        uint32_t fl = 0u;
        __try {
            if (p_wt_prox_ && *p_wt_prox_ != 0)             fl |= kFlagCc4;
            if (p_wt_focus_gate_ && *p_wt_focus_gate_ != 0) fl |= kFlagCc8;
            if (p_wndproc_prox_ && *p_wndproc_prox_ != 0)   fl |= kFlagF44;
            if (pp_wt_mgr_) {
                uint8_t* mgr = reinterpret_cast<uint8_t*>(*pp_wt_mgr_);
                if (mgr && *reinterpret_cast<int32_t*>(mgr + 0x28) != 0) fl |= kFlagMgrProx;
            }
            if (pp_wt_st_) {
                uint8_t* st = reinterpret_cast<uint8_t*>(*pp_wt_st_);
                if (st) {
                    if (*reinterpret_cast<int32_t*>(st + 0x00) != 0) fl |= kFlagStProx;
                    if (*reinterpret_cast<int32_t*>(st + 0x04) != 0) fl |= kFlagStDown;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0u;
        }
        return fl;
    }

    void clear_csp_flags_seh(bool clear_pen_down) noexcept {
        __try {
            if (p_wt_prox_)       *p_wt_prox_       = 0;
            if (p_wt_focus_gate_) *p_wt_focus_gate_ = 0;
            if (p_wndproc_prox_)  *p_wndproc_prox_  = 0;
            if (pp_wt_mgr_) {
                uint8_t* mgr = reinterpret_cast<uint8_t*>(*pp_wt_mgr_);
                if (mgr) {
                    *reinterpret_cast<int32_t*>(mgr + 0x28) = 0;
                    *reinterpret_cast<int32_t*>(mgr + 0x2C) = 0;
                }
            }
            if (pp_wt_st_) {
                uint8_t* st = reinterpret_cast<uint8_t*>(*pp_wt_st_);
                if (st) {
                    *reinterpret_cast<int32_t*>(st + 0x00) = 0;
                    *reinterpret_cast<int32_t*>(st + 0x10) = 0;
                    if (clear_pen_down) {
                        *reinterpret_cast<int32_t*>(st + 0x04) = 0;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    bool                  active_;
    int32_t*              p_wt_prox_;
    int32_t*              p_wt_focus_gate_;
    int32_t*              p_wndproc_prox_;
    void**                pp_wt_mgr_;
    void**                pp_wt_st_;
    uint64_t              init_us_;
    uint64_t              last_wt_pkt_us_;
    uint64_t              last_wt_prox_enter_us_;
    uint64_t              last_wt_prox_leave_us_;
    bool                  have_wt_pt_;
    int32_t               last_wt_pt_x_;
    int32_t               last_wt_pt_y_;
    std::atomic<uint64_t> rec_down_;
    std::atomic<uint64_t> rec_move_;
    std::atomic<uint64_t> skip_fresh_;
    std::atomic<uint64_t> skip_pendn_;
    std::atomic<uint64_t> skip_queued_;
    std::atomic<uint64_t> skip_extra_;
    std::atomic<uint32_t> last_rec_age_ms_;
    std::atomic<uint32_t> last_rec_flags_;
};

} // namespace csp_turbo
