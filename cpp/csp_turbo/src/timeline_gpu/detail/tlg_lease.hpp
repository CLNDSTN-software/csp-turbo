#pragma once
// Engine 83 (GPU Timeline) — the pure lease_step() reducer and the hardened ParityProbe (audit P0-4 / P0-5 /
// P1-3 / P1-15). No CSP access and no D3D here: TimelineGpu executes the returned actions.
// INTERNAL: include only from cpp/csp_turbo/src/timeline_gpu/.

#include "tlg_scene.hpp"

#include <cstdint>
#include <cstdlib>

namespace csp_turbo::tlg {

enum class Phase : uint8_t { Stock = 0, Leased = 1, Handoff = 2 };

struct LeaseConfig {
    bool     enabled         = true;
    uint32_t settle_ms       = 120u;
    uint32_t watchdog_ms     = 250u;
    uint32_t vram_mb         = 64u;    // PR 3: overscan plans shrink to fit this budget
    bool     overscan        = true;   // PR 3: pan harvests inflate CSP's offscreen (false = viewport-only)
    bool     reversal_overscan = true; // balanced X padding after a pan direction reversal (false = always directional)
};

// Why a view is re-harvested (telemetry: pan_ov_rebuilds / zoom_rebuilds).
enum class HarvestWhy : uint8_t { None = 0, Start, Invalid, PanMiss, Zoom, Resume };

inline constexpr uint8_t view_bit(View v) noexcept { return static_cast<uint8_t>(1u << static_cast<uint32_t>(v)); }
inline constexpr uint8_t kRanRuler = view_bit(View::Ruler);
inline constexpr uint8_t kRanClip  = view_bit(View::Clip);

struct LeaseState {
    Phase    phase            = Phase::Stock;
    bool     body_valid       = false;
    bool     ruler_valid      = false;
    BodyKey  body_key{};
    RulerKey ruler_key{};
    uint64_t lease_start_ms   = 0ULL;
    uint64_t last_gesture_ms  = 0ULL;    // 0 = never
    uint64_t last_cursor_ms   = 0ULL;
    uint32_t cursor_moves     = 0u;      // cursor-moving notifies inside one settle window
    uint64_t last_scroll_ms   = 0ULL;
    uint64_t handoff_start_ms = 0ULL;
    uint8_t  ran_since_handoff = 0u;
    uint8_t  skipped_this_paint = 0u;
    bool     demoted          = false;
    uint32_t last_gates       = 0u;
    // PR 3: GPU pan / zoom.
    OverscanRegion ruler_ov{};           // window the harvested ruler covers
    OverscanRegion body_ov{};            // window the harvested Body covers
    uint32_t scroll_moves     = 0u;      // ScrollImpl notifies inside one settle window
    bool     seen             = false;   // seen_* hold the last sampled Body scroll / zoom
    int32_t  seen_sx = 0, seen_sy = 0;
    double   seen_fw          = 0.0;
    int32_t  pan_dsx = 0, pan_dsy = 0;   // last scroll step while panning (0, 0 = no direction yet)
    uint64_t last_zoom_ms     = 0ULL;
    uint8_t  ov_disabled      = 0u;      // view bits: overscan dims mismatched once -> viewport-only harvests
    // Reversal-tolerant overscan: last horizontal pan sign (-1 / 0 / +1) and when it last flipped in this gesture.
    int8_t   pan_dir_x        = 0;
    uint64_t last_reversal_ms = 0ULL;
    bool     pan_reversing    = false;   // a reversal happened within kReversalWindowMs (balanced X padding)
    uint32_t pan_reversals    = 0u;      // telemetry: reversals seen (monotonic)
};

// How long after a horizontal pan reversal the overscan stays balanced (a zigzag repeats well inside this).
inline constexpr uint32_t kReversalWindowMs = 600u;

enum class EvKind : uint8_t { Draw, Notify, Tick, Overlay, HarvestResult, BlitDone };

struct LeaseEvent {
    EvKind            kind        = EvKind::Tick;
    View              view        = View::Ruler;
    const LiveSample* sample      = nullptr;
    uint64_t          now_ms      = 0ULL;
    uint32_t          dirty_mask  = 0u;      // Notify: already without cel-switch bits (strip_cel_switch)
    bool              cel_switch  = false;   // Notify: SetFrame's cel switch emptied CSP's Body slot
    bool              scroll      = false;
    bool              gesture_now = false;   // playback / ruler LMB scrub / canvas Alt-scrub / Temp Loop drag
    uint32_t          host_gates  = 0u;      // StockGate bits the host adds (Stock Mode, E72, floating, ...)
    bool              harvest_ok  = false;   // HarvestResult
    const OverscanRegion* region  = nullptr; // HarvestResult: window the harvest covers (nullptr = exact viewport)
    bool              cleared_slot = false;  // HarvestResult: Engine 83 emptied CSP's slot after an overscan harvest
    bool              covered     = false;   // BlitDone: the blits since handoff cover the former claims
    bool              visual_mounted = true; // Draw: true once the DComp visual covers claims (safe to overscan-draw)
};

struct LeaseAction {
    Paint    paint            = Paint::Run;
    bool     harvest          = false;   // harvest this view's cache right after the Run
    OverscanPlan plan{};                 // PR 3: logical padding for that harvest (none = viewport-only)
    HarvestWhy why            = HarvestWhy::None;
    bool     pan              = false;   // a pan / v-scroll is in flight
    bool     zoom             = false;   // frame width changed inside one settle window
    bool     engaged          = false;   // bypass Engine 80 / Engine 65 for this view
    bool     start_lease      = false;
    bool     begin_handoff    = false;   // VisualLease::begin_handoff + PWView::Invalidate on the 3 views
    bool     resume           = false;   // HandoffLease::resume
    bool     finish           = false;   // HandoffLease::finish (deferred unmount, no DwmFlush)
    bool     watchdog         = false;   // P0-4c: PWView::Invalidate + RedrawWindow, then finish
    uint32_t gates            = 0u;
};

inline bool within(uint64_t now, uint64_t t, uint32_t window_ms) noexcept {
    return t != 0ULL && now >= t && (now - t) <= window_ms;
}

inline uint32_t eval_gates(const LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev) noexcept {
    uint32_t g = ev.host_gates;
    if (!cfg.enabled) g |= kGateDisabled;
    if (st.demoted)   g |= kGateDemoted;
    if (ev.sample) {
        if (!ev.sample->valid) g |= kGateGeometry;
        g |= ev.sample->gates;
    }
    // PR 3: pan / zoom / v-scroll (kGateScroll) and pan drags (kGatePanDrag) no longer gate: they lease the GPU.
    return g;
}

// A lease is wanted while a scrub-class gesture is live, or the cursor kept moving inside one settle window
// (>= 2 cursor-moving model notifies: arrow-key repeat, audio scrub, playback), or the Temp Loop overlay moved,
// or (PR 3) the view kept scrolling / zooming / pan-dragging.
inline bool gesture_recent(const LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev) noexcept {
    return ev.gesture_now || within(ev.now_ms, st.last_gesture_ms, cfg.settle_ms);
}

// PR 3: a pan / v-scroll is in flight (ScrollImpl inside one settle window, or a pan drag right now).
inline bool pan_active(const LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev) noexcept {
    return within(ev.now_ms, st.last_scroll_ms, cfg.settle_ms) || (ev.sample && ev.sample->valid && ev.sample->pan_drag);
}

// The pure overscan input for one view of a sample (also used by TimelineGpu to validate the built offscreen).
inline OverscanInput overscan_input(const LeaseState& st, const LeaseConfig& cfg, const LiveSample& s, View v) noexcept {
    OverscanInput in{};
    const bool ruler = (v == View::Ruler);
    in.is_ruler = ruler;
    in.sx = ruler ? s.ruler_key.sx : s.body.sx;
    in.sy = ruler ? 0 : s.body.sy;
    in.prev_sx = in.sx - st.pan_dsx;
    in.prev_sy = in.sy - (ruler ? 0 : st.pan_dsy);
    in.list_sx = s.list_sx;            // both views scroll as list_sx - margin: bounds the left padding
    in.reversal = st.pan_reversing;
    const RECT& r = ruler ? s.rects.ruler : s.rects.clip;
    in.x0 = r.left;
    in.y0 = r.top;
    in.lw = ruler ? s.ruler_key.lw : s.body.lw;
    in.lh = ruler ? s.ruler_key.lh : s.body.lh;
    in.s = s.dpi;
    visual_dims_estimate(s, in.vw, in.vh);
    const int32_t body_vp_w  = cache_extent(s.rects.clip.left,  s.rects.clip.right,  s.dpi);
    const int32_t body_vp_h  = cache_extent(s.rects.clip.top,   s.rects.clip.bottom, s.dpi);
    const int32_t ruler_vp_w = cache_extent(s.rects.ruler.left, s.rects.ruler.right, s.dpi);
    const int32_t ruler_vp_h = cache_extent(s.rects.ruler.top,  s.rects.ruler.bottom, s.dpi);
    const bool body_also_rebuilding =
        !st.body_valid || (st.body_ov.ov_lw > 0 && !s.body.matches_harvested(st.body_key, st.body_ov));
    const bool ruler_also_rebuilding =
        !st.ruler_valid || (st.ruler_ov.ov_lw > 0 && !s.ruler_key.matches_harvested(st.ruler_key, st.ruler_ov));
    if (ruler) {
        in.other_w = body_also_rebuilding ? (std::max)(s.body.cw, body_vp_w) : st.body_ov.src_cw;
        in.other_h = body_also_rebuilding ? (std::max)(s.body.ch, body_vp_h) : st.body_ov.src_ch;
        in.reserve_other_pad = body_also_rebuilding;
    } else {
        in.other_w = ruler_also_rebuilding ? (std::max)(s.ruler_cw, ruler_vp_w) : st.ruler_ov.src_cw;
        in.other_h = ruler_also_rebuilding ? (std::max)(s.ruler_ch, ruler_vp_h) : st.ruler_ov.src_ch;
        in.reserve_other_pad = ruler_also_rebuilding;
    }
    in.vram_mb = cfg.vram_mb;
    return in;
}

// Overscan only while panning; a zoom (frame width moved inside one settle window) renders the exact viewport so
// the new zoom level is fast and sharp; a view whose overscan dims once mismatched stays viewport-only.
inline OverscanPlan lease_plan(const LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev, View v) noexcept {
    if (!cfg.overscan || !ev.visual_mounted || !ev.sample || !ev.sample->valid || (v != View::Ruler && v != View::Clip)) {
        return OverscanPlan{};
    }
    if ((st.ov_disabled & view_bit(v)) != 0u || within(ev.now_ms, st.last_zoom_ms, cfg.settle_ms)) return OverscanPlan{};
    if (!pan_active(st, cfg, ev)) return OverscanPlan{};
    return plan_overscan(overscan_input(st, cfg, *ev.sample, v));
}

// Region of an exact (viewport-only) harvest of this sample.
inline OverscanRegion exact_region(const LiveSample& s, View v) noexcept {
    OverscanRegion r{};
    const bool ruler = (v == View::Ruler);
    r.base_sx = ruler ? s.ruler_key.sx : s.body.sx;
    r.base_sy = ruler ? 0 : s.body.sy;
    r.ov_lw = ruler ? s.ruler_key.lw : s.body.lw;
    r.ov_lh = ruler ? s.ruler_key.lh : s.body.lh;
    r.src_cw = r.vp_cw = ruler ? s.ruler_cw : s.body.cw;
    r.src_ch = r.vp_ch = ruler ? s.ruler_ch : s.body.ch;
    return r;
}

inline LeaseAction lease_step(LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev) noexcept {
    LeaseAction a{};
    switch (ev.kind) {
    case EvKind::Notify: {
        if (ev.scroll) {
            // PR 3: pan / zoom / v-scroll lease the GPU. One isolated ScrollImpl (a single wheel notch) stays Stock
            // like a single arrow-key step; a second one inside the settle window (a continuing pan, scrollbar drag,
            // wheel stream) leases, and every further one extends a running lease.
            const uint64_t t = ev.now_ms ? ev.now_ms : 1ULL;
            st.scroll_moves = within(t, st.last_scroll_ms, cfg.settle_ms) ? (st.scroll_moves + 1u) : 1u;
            st.last_scroll_ms = t;
            if (st.scroll_moves >= 2u || st.phase != Phase::Stock) st.last_gesture_ms = t;
        }
        // 0x01 clears [bar+0x318] (Ruler); 0x04 clears [clip+0x3A8] (Body); 0x08 only updates Select-Cut button (hole).
        // CSP also fires 0x04/0x06/0x0E (~12x/frame, never bit 0x01) as SetFrame switches the active cel of animation
        // folders, leaving Timeline Body pixels unchanged (0.000% diff). TimelineGpu::notify() drops exactly those and
        // reports them as cel_switch; every Body bit that arrives here is a real edit, gesture or not.
        if (ev.dirty_mask & kDirtyPlayheadClear) st.ruler_valid = false;
        if (ev.dirty_mask & kDirtyBody) st.body_valid = false;
        if (ev.cel_switch) st.body_key.null_ok = true;
        if (ev.dirty_mask & kDirtyCursorMask) {
            st.cursor_moves = within(ev.now_ms, st.last_cursor_ms, cfg.settle_ms) ? (st.cursor_moves + 1u) : 1u;
            st.last_cursor_ms = ev.now_ms;
            if (st.cursor_moves >= 2u || st.phase != Phase::Stock) st.last_gesture_ms = ev.now_ms;
        }
        return a;
    }
    case EvKind::Overlay: {
        // Only extend an active lease or active gesture: tab switches and Temp Loop handle hovers
        // while Stock must not arm a spurious GPU Timeline lease + harvest + settle cycle.
        if (st.phase != Phase::Stock || ev.gesture_now) {
            st.last_gesture_ms = ev.now_ms;
        }
        return a;
    }
    case EvKind::HarvestResult: {
        if (ev.view == View::Ruler) st.ruler_valid = ev.harvest_ok;
        if (ev.view == View::Clip)  st.body_valid  = ev.harvest_ok;
        if (ev.harvest_ok && ev.sample) {
            const OverscanRegion r = ev.region ? *ev.region : exact_region(*ev.sample, ev.view);
            if (ev.view == View::Ruler) { st.ruler_key = ev.sample->ruler_key; st.ruler_ov = r; }
            if (ev.view == View::Clip)  {
                st.body_key = ev.sample->body;
                st.body_ov  = r;
                // The slot was emptied after an overscan harvest: any cache CSP builds from now on is new content.
                if (ev.cleared_slot) st.body_key.cache = kClearedSlotCache;
            }
        }
        return a;
    }
    case EvKind::Draw: {
        if (ev.gesture_now) st.last_gesture_ms = ev.now_ms;
        // PR 3: track the pan direction / zoom from the live scroll state (pure, from the sample).
        if (ev.sample && ev.sample->valid && (ev.view == View::Ruler || ev.view == View::Clip)) {
            const LiveSample& s = *ev.sample;
            if (s.pan_drag) {
                st.last_scroll_ms = ev.now_ms ? ev.now_ms : 1ULL;
                st.last_gesture_ms = ev.now_ms;
            }
            const bool panning = pan_active(st, cfg, ev);
            if (st.seen && st.phase != Phase::Stock) {
                const int32_t dx = s.body.sx - st.seen_sx, dy = s.body.sy - st.seen_sy;
                if (dx != 0 || dy != 0) { st.pan_dsx = dx; st.pan_dsy = dy; }   // axis-selective (Engine 80 rule)
                if (dx != 0) {
                    const int8_t dir = (dx > 0) ? int8_t{ 1 } : int8_t{ -1 };
                    if (st.pan_dir_x != 0 && dir != st.pan_dir_x) {
                        st.last_reversal_ms = ev.now_ms ? ev.now_ms : 1ULL;
                        ++st.pan_reversals;
                    }
                    st.pan_dir_x = dir;
                }
                if (s.body.fw != st.seen_fw) {   // continuous zoom: stay leased, viewport-only re-harvests
                    st.last_zoom_ms = ev.now_ms ? ev.now_ms : 1ULL;
                    st.last_gesture_ms = ev.now_ms;
                }
            }
            if (!panning) { st.pan_dsx = 0; st.pan_dsy = 0; st.pan_dir_x = 0; st.last_reversal_ms = 0ULL; }
            st.pan_reversing = cfg.reversal_overscan && within(ev.now_ms, st.last_reversal_ms, kReversalWindowMs);
            st.seen = true;
            st.seen_sx = s.body.sx; st.seen_sy = s.body.sy; st.seen_fw = s.body.fw;
            a.pan  = panning;
            a.zoom = within(ev.now_ms, st.last_zoom_ms, cfg.settle_ms);
        }
        const uint32_t gates = eval_gates(st, cfg, ev);
        st.last_gates = gates;
        a.gates = gates;
        if (ev.view == View::Title) return a;   // PR 2: Title stays a native GDI hole (always Run, never engaged)
        const uint8_t bit = view_bit(ev.view);
        const bool wanted = gesture_recent(st, cfg, ev);
        switch (st.phase) {
        case Phase::Stock:
            if (gates == 0u && wanted) {
                st.phase = Phase::Leased;
                st.lease_start_ms = ev.now_ms;
                st.body_valid = false;
                st.ruler_valid = false;
                st.skipped_this_paint = 0u;
                st.pan_dsx = st.pan_dsy = 0;  // no direction yet: symmetric overscan for the first pan step
                st.pan_dir_x = 0;
                st.last_reversal_ms = 0ULL;
                st.pan_reversing = false;
                st.last_zoom_ms = 0ULL;
                a.start_lease = true;
                a.harvest = true;             // first lease frame is Run + harvest (P1-15)
                a.why = HarvestWhy::Start;
                a.plan = lease_plan(st, cfg, ev, ev.view);
                a.engaged = true;
            }
            return a;
        case Phase::Leased: {
            a.engaged = true;
            if (gates != 0u || !wanted) {
                st.phase = Phase::Handoff;
                st.handoff_start_ms = ev.now_ms;
                st.ran_since_handoff = bit;
                a.begin_handoff = true;
                return a;
            }
            // Skip only while BOTH sources are harvested and current: the GPU frame must be presentable, otherwise
            // a skipped view would leave stale backing pixels with nothing covering them. PR 3: "current" = the
            // live (sx, sy) lies inside the harvested overscan window (panning only moves the sample offset).
            const bool ruler_ok = st.ruler_valid && ev.sample && ev.sample->ruler_key.matches_harvested(st.ruler_key, st.ruler_ov);
            const bool body_ok  = st.body_valid && ev.sample && ev.sample->body.matches_harvested(st.body_key, st.body_ov) &&
                                  st.body_key.cache != nullptr;
            const bool mine_ok  = (ev.view == View::Ruler) ? ruler_ok : body_ok;
            const bool other_ok = (ev.view == View::Ruler) ? st.body_valid : st.ruler_valid;
            if (mine_ok && other_ok) {
                a.paint = Paint::Skip;
                st.skipped_this_paint |= bit;
            } else if (!mine_ok) {
                a.harvest = true;             // this view's cache changed (or never harvested): Run + re-harvest
                const bool valid = (ev.view == View::Ruler) ? st.ruler_valid : st.body_valid;
                const double hfw = (ev.view == View::Ruler) ? st.ruler_key.fw : st.body_key.fw;
                const double sfw = ev.sample ? ((ev.view == View::Ruler) ? ev.sample->ruler_key.fw : ev.sample->body.fw) : hfw;
                if (valid && ev.sample && sfw != hfw)  a.why = HarvestWhy::Zoom;
                else if (valid && a.pan)               a.why = HarvestWhy::PanMiss;
                else                                   a.why = HarvestWhy::Invalid;
                a.plan = lease_plan(st, cfg, ev, ev.view);
            }                                 // else: Run, waiting for the other view's source (no re-harvest)
            return a;
        }
        case Phase::Handoff:
            a.engaged = true;
            // Renewed input resumes before settle completed: a scrub-class gesture, or (PR 3) a pan / v-scroll that
            // arrived after the handoff began.
            if (gates == 0u && (ev.gesture_now || (st.last_scroll_ms > st.handoff_start_ms && pan_active(st, cfg, ev)) ||
                                (ev.sample && ev.sample->valid && ev.sample->pan_drag))) {
                st.phase = Phase::Leased;
                st.ran_since_handoff = 0u;
                a.resume = true;
                a.harvest = true;
                a.why = HarvestWhy::Resume;
                a.plan = lease_plan(st, cfg, ev, ev.view);
                return a;
            }
            st.ran_since_handoff |= bit;
            return a;
        }
        return a;
    }
    case EvKind::Tick: {
        const uint32_t gates = eval_gates(st, cfg, ev);
        if (st.phase == Phase::Leased) {
            if (gates != 0u || !gesture_recent(st, cfg, ev)) {
                st.phase = Phase::Handoff;
                st.handoff_start_ms = ev.now_ms;
                st.ran_since_handoff = 0u;
                a.begin_handoff = true;
            }
        } else if (st.phase == Phase::Handoff) {
            if (ev.now_ms >= st.handoff_start_ms && (ev.now_ms - st.handoff_start_ms) >= cfg.watchdog_ms) {
                a.watchdog = true;
                a.finish = true;
                st.phase = Phase::Stock;
                st.ran_since_handoff = 0u;
            }
        }
        a.gates = gates;
        return a;
    }
    case EvKind::BlitDone: {
        if (st.phase == Phase::Handoff && (st.ran_since_handoff & (kRanRuler | kRanClip)) == (kRanRuler | kRanClip) &&
            ev.covered) {
            a.finish = true;
            st.phase = Phase::Stock;
            st.ran_since_handoff = 0u;
        }
        st.skipped_this_paint = 0u;
        return a;
    }
    }
    return a;
}

// ---------------------------------------------------------------------------------------------
// ParityProbe (P1-3). Compares CSP's settle paint with a GPU frame of the SAME state on 16 sampled rows,
// masks the Temp Loop primitives (drawn on the HDC, absent from the backing), reads the GPU side through an
// async staging Map(DO_NOT_WAIT), and demotes only on gross mismatch (> 1 LSB on > 0.5% of sampled pixels)
// for 3 consecutive settles at integer DPI. Fractional DPI never demotes (P1-2 seams).
// ---------------------------------------------------------------------------------------------
struct ParityVerdict {
    uint32_t sampled_px  = 0u;
    uint32_t mismatch_px = 0u;   // any channel differs by > 1 LSB
    uint32_t max_lsb     = 0u;
    bool     gross       = false;
};

class ParityProbe {
public:
    static constexpr uint32_t kGrossNum = 5u, kGrossDen = 1000u;   // > 0.5 %
    static constexpr uint32_t kDemoteAfter = 3u;

    void configure(uint32_t every) noexcept { every_ = every; }
    uint32_t every() const noexcept { return every_; }
    // Called once per settle; true when this settle should be probed.
    bool due() noexcept {
        if (every_ == 0u || demoted_) return false;
        return (++settles_ % every_) == 0u;
    }
    // Pure comparison of two BGRA row sets; mask (optional) marks pixels to ignore (non-zero = masked).
    static ParityVerdict compare(const uint8_t* cpu_bgra, const uint8_t* gpu_bgra, const uint8_t* mask,
                                 uint32_t n_px) noexcept {
        ParityVerdict v{};
        if (!cpu_bgra || !gpu_bgra) return v;
        for (uint32_t i = 0; i < n_px; ++i) {
            if (mask && mask[i]) continue;
            ++v.sampled_px;
            uint32_t worst = 0u;
            for (uint32_t c = 0; c < 3u; ++c) {
                const int32_t d = static_cast<int32_t>(cpu_bgra[i * 4u + c]) - static_cast<int32_t>(gpu_bgra[i * 4u + c]);
                const uint32_t ad = static_cast<uint32_t>(d < 0 ? -d : d);
                if (ad > worst) worst = ad;
            }
            if (worst > v.max_lsb) v.max_lsb = worst;
            if (worst > 1u) ++v.mismatch_px;
        }
        v.gross = v.sampled_px > 0u &&
                  static_cast<uint64_t>(v.mismatch_px) * kGrossDen > static_cast<uint64_t>(v.sampled_px) * kGrossNum;
        return v;
    }
    // Feeds one verdict; returns true when this verdict demotes Engine 83 for the session.
    // same_state == false or a fractional DPI never counts toward demotion.
    bool record(const ParityVerdict& v, bool same_state, bool integer_dpi) noexcept {
        last_ = v;
        if (!same_state) return false;
        if (v.gross && integer_dpi) {
            if (++consecutive_ >= kDemoteAfter) { demoted_ = true; return true; }
        } else {
            consecutive_ = 0u;
        }
        return false;
    }
    bool demoted() const noexcept { return demoted_; }
    uint32_t consecutive() const noexcept { return consecutive_; }
    const ParityVerdict& last() const noexcept { return last_; }
    void reset_session() noexcept { consecutive_ = 0u; demoted_ = false; settles_ = 0u; last_ = ParityVerdict{}; }

private:
    uint32_t      every_       = 8u;
    uint32_t      settles_     = 0u;
    uint32_t      consecutive_ = 0u;
    bool          demoted_     = false;
    ParityVerdict last_{};
};

// Async GPU readback poll: map_fn(ctx) returns S_OK when the staging copy is readable, or
// DXGI_ERROR_WAS_STILL_DRAWING (never blocks; retried on a later paint / tick).
enum class ReadbackPoll : uint8_t { Idle, Pending, Ready, Failed };
struct PendingReadback {
    bool     armed    = false;
    uint32_t attempts = 0u;
    template <typename MapFn>
    ReadbackPoll poll(MapFn&& map_fn) noexcept {
        if (!armed) return ReadbackPoll::Idle;
        ++attempts;
        const HRESULT hr = map_fn();
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            if (attempts > 64u) { armed = false; return ReadbackPoll::Failed; }
            return ReadbackPoll::Pending;
        }
        armed = false;
        return SUCCEEDED(hr) ? ReadbackPoll::Ready : ReadbackPoll::Failed;
    }
};

// 16 sample rows spread over the claim bounds (deterministic, avoids the first / last row).
inline uint32_t parity_rows(const RECT& bounds, int32_t* out_rows, uint32_t max_rows) noexcept {
    const int32_t h = bounds.bottom - bounds.top;
    if (h <= 0 || !out_rows || max_rows == 0u) return 0u;
    const uint32_t n = (static_cast<uint32_t>(h) < max_rows) ? static_cast<uint32_t>(h) : max_rows;
    for (uint32_t i = 0; i < n; ++i) {
        out_rows[i] = bounds.top + static_cast<int32_t>((static_cast<int64_t>(2 * i + 1) * h) / (2 * static_cast<int64_t>(n)));
    }
    return n;
}

} // namespace csp_turbo::tlg
