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
};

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
};

enum class EvKind : uint8_t { Draw, Notify, Tick, Overlay, HarvestResult, BlitDone };

struct LeaseEvent {
    EvKind            kind        = EvKind::Tick;
    View              view        = View::Ruler;
    const LiveSample* sample      = nullptr;
    uint64_t          now_ms      = 0ULL;
    uint32_t          dirty_mask  = 0u;
    bool              scroll      = false;
    bool              gesture_now = false;   // playback / ruler LMB scrub / canvas Alt-scrub / Temp Loop drag
    uint32_t          host_gates  = 0u;      // StockGate bits the host adds (Stock Mode, E72, floating, ...)
    bool              harvest_ok  = false;   // HarvestResult
    bool              covered     = false;   // BlitDone: the blits since handoff cover the former claims
};

struct LeaseAction {
    Paint    paint            = Paint::Run;
    bool     harvest          = false;   // harvest this view's cache right after the Run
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
    if (within(ev.now_ms, st.last_scroll_ms, cfg.settle_ms)) g |= kGateScroll;   // pan / zoom / v-scroll: Stock (P0-5)
    return g;
}

// A lease is wanted while a scrub-class gesture is live, or the cursor kept moving inside one settle window
// (>= 2 cursor-moving model notifies: arrow-key repeat, audio scrub, playback), or the Temp Loop overlay moved.
inline bool gesture_recent(const LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev) noexcept {
    return ev.gesture_now || within(ev.now_ms, st.last_gesture_ms, cfg.settle_ms);
}

inline LeaseAction lease_step(LeaseState& st, const LeaseConfig& cfg, const LeaseEvent& ev) noexcept {
    LeaseAction a{};
    switch (ev.kind) {
    case EvKind::Notify: {
        if (ev.scroll) st.last_scroll_ms = ev.now_ms ? ev.now_ms : 1ULL;
        // 0x01 clears [bar+0x318] (Ruler); 0x04 clears [clip+0x3A8] (Body); 0x08 only updates Select-Cut button (hole).
        // During an active scrub/playback gesture, CSP fires 0x04/0x06/0x0E (~12x/frame, never bit 0x01) as animation
        // folders switch their active cel, leaving Timeline Body pixels unchanged (0.000% diff). Real structural edits
        // either include bit 0x01 (0x05 / 0x105) or occur outside an active playhead gesture (ev.gesture_now == false).
        if (ev.dirty_mask & kDirtyPlayheadClear) {
            st.ruler_valid = false;
            if (ev.dirty_mask & kDirtyBody) st.body_valid = false;
        } else if ((ev.dirty_mask & kDirtyBody) && !(ev.gesture_now && (ev.dirty_mask & ~kDirtyScrubCelMask) == 0u)) {
            st.body_valid = false;
        }
        if (ev.dirty_mask & kDirtyCursorMask) {
            st.cursor_moves = within(ev.now_ms, st.last_cursor_ms, cfg.settle_ms) ? (st.cursor_moves + 1u) : 1u;
            st.last_cursor_ms = ev.now_ms;
            if (st.cursor_moves >= 2u || st.phase != Phase::Stock) st.last_gesture_ms = ev.now_ms;
        }
        return a;
    }
    case EvKind::Overlay: {
        st.last_gesture_ms = ev.now_ms;
        return a;
    }
    case EvKind::HarvestResult: {
        if (ev.view == View::Ruler) st.ruler_valid = ev.harvest_ok;
        if (ev.view == View::Clip)  st.body_valid  = ev.harvest_ok;
        if (ev.harvest_ok && ev.sample) {
            if (ev.view == View::Ruler) st.ruler_key = ev.sample->ruler_key;
            if (ev.view == View::Clip)  st.body_key  = ev.sample->body;
        }
        return a;
    }
    case EvKind::Draw: {
        if (ev.gesture_now) st.last_gesture_ms = ev.now_ms;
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
                a.start_lease = true;
                a.harvest = true;             // first lease frame is Run + harvest (P1-15)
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
            // a skipped view would leave stale backing pixels with nothing covering them.
            const bool ruler_ok = st.ruler_valid && ev.sample && ev.sample->ruler_key == st.ruler_key;
            const bool body_ok  = st.body_valid && ev.sample && ev.sample->body.matches_harvested(st.body_key) &&
                                  st.body_key.cache != nullptr;
            const bool mine_ok  = (ev.view == View::Ruler) ? ruler_ok : body_ok;
            const bool other_ok = (ev.view == View::Ruler) ? st.body_valid : st.ruler_valid;
            if (mine_ok && other_ok) {
                a.paint = Paint::Skip;
                st.skipped_this_paint |= bit;
            } else if (!mine_ok) {
                a.harvest = true;             // this view's cache changed (or never harvested): Run + re-harvest
            }                                 // else: Run, waiting for the other view's source (no re-harvest)
            return a;
        }
        case Phase::Handoff:
            a.engaged = true;
            if (gates == 0u && ev.gesture_now) {
                st.phase = Phase::Leased;   // input resumed before settle completed
                st.ran_since_handoff = 0u;
                a.resume = true;
                a.harvest = true;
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
