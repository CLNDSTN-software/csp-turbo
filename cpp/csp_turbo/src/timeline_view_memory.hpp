#pragma once

// ============================================================================
// Experimental Feature (Tools -> Animation and Timeline):
// Remember Timeline View Between Tabs
//
// In stock Clip Studio Paint (5.2.1.0), all open file tabs share a single
// Timeline palette view tree (PWTimeLineController -> PWTimeLineView ->
// PWTrackListView). On every file tab switch, PWTimeLineController::OnModelChanged
// (0x2DF3870) swaps the PWTimeLineModelReader on PWTrackListView, calls
// UpdateScrollBars (0x323DCF0) leaving vertical scroll & zoom from the previous
// tab, and calls ScrollToFrame(current_frame, align=1, force=1) (0x2E02FF0 ->
// 0x323E2C0) which clobbers horizontal scroll to playhead - 20 px.
//
// This engine remembers (frame_width, scroll_x, scroll_y) per (PWTrackListView*,
// PWTimeLine*) and restores it synchronously right after CSP's tab switch runs,
// using CSP's own PWTrackListView::SetFrameWidth (0x323F730) and
// PWTrackListView::ScrollImpl (0x323FC30, force=1) so ruler, track clip grid,
// track titles, and both scrollbars update atomically with zero desync.
//
// Architecture:
//   - TimelineViewMemoryCore: pure, deterministic, headless-testable state
//     machine (zero Win32 / SEH / CSP dependencies).
//   - TimelineViewMemoryEngine: SEH-guarded live CSP reader/restorer + atomic
//     telemetry counters (module-local; zero Gen-0 ABI impact).
// ============================================================================

#include "csp_symbol_table.hpp"
#include "crash_shield.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// Pure POD sample of a PWTrackListView's current timeline identity and view state.
struct TimelineViewSample {
    void*   track_list   = nullptr;
    void*   tl           = nullptr;
    void*   tl_model     = nullptr;
    void*   canvas_model = nullptr;
    double  frame_width  = 0.0;
    double  min_fw       = 0.0;
    double  max_fw       = 0.0;
    int32_t scroll_x     = 0;
    int32_t scroll_y     = 0;
    bool    valid        = false;
};

// Pure restore action computed by TimelineViewMemoryCore and executed by the live host.
struct TimelineViewRestorePlan {
    bool    should_restore = false;
    bool    change_fw      = false;
    double  target_fw      = 0.0;
    int32_t target_sx      = 0;
    int32_t target_sy      = 0;
};

struct TimelineViewSlot {
    void*    track_list   = nullptr;
    void*    tl           = nullptr;
    void*    tl_model     = nullptr;
    void*    canvas_model = nullptr;
    double   frame_width  = 0.0;
    int32_t  scroll_x     = 0;
    int32_t  scroll_y     = 0;
    uint64_t last_use     = 0ULL;
};

struct TimelineViewMemoryStats {
    std::atomic<uint64_t> saves{0};
    std::atomic<uint64_t> restores{0};
    std::atomic<uint64_t> zoom_restores{0};
    std::atomic<uint64_t> scroll_restores{0};
    std::atomic<uint64_t> clamped_restores{0};
    std::atomic<uint64_t> unseen_adopts{0};
    std::atomic<uint64_t> no_tl_switches{0};
    std::atomic<uint64_t> disabled_skips{0};
    std::atomic<uint64_t> purges{0};
    std::atomic<uint64_t> seh_faults{0};
    std::atomic<uint64_t> active_slots{0};
};

// ============================================================================
// Pure, headless-testable state machine (zero Win32 / SEH / CSP calls).
// ============================================================================
class TimelineViewMemoryCore {
public:
    static constexpr size_t kMaxSlots      = 128u;
    static constexpr size_t kMaxTrackLists = 16u;
    static constexpr double kMinValidFw    = 0.1;
    static constexpr double kMaxValidFw    = 1000.0;
    static constexpr double kFwEps         = 1e-6;

    static bool is_valid_fw(double fw) noexcept {
        return std::isfinite(fw) && fw > kMinValidFw && fw <= kMaxValidFw;
    }

    static bool clamp_view_to_bounds(
        double   in_fw,
        double   min_fw,
        double   max_fw,
        int32_t  in_sx,
        int32_t  in_sy,
        int32_t  max_sx,
        int32_t  max_sy,
        double&  out_fw,
        int32_t& out_sx,
        int32_t& out_sy,
        bool&    out_clamped
    ) noexcept {
        out_clamped = false;
        if (!is_valid_fw(in_fw)) return false;
        double fw = in_fw;
        if (is_valid_fw(min_fw) && is_valid_fw(max_fw) && max_fw >= min_fw) {
            const double cfw = std::clamp(fw, min_fw, max_fw);
            if (std::fabs(cfw - fw) > kFwEps) out_clamped = true;
            fw = cfw;
        }
        const int32_t hi_sx = (max_sx >= 0) ? max_sx : INT32_MAX;
        const int32_t hi_sy = (max_sy >= 0) ? max_sy : INT32_MAX;
        const int32_t csx   = std::clamp<int32_t>(in_sx, 0, hi_sx);
        const int32_t csy   = std::clamp<int32_t>(in_sy, 0, hi_sy);
        if (csx != in_sx || csy != in_sy) out_clamped = true;
        out_fw = fw;
        out_sx = csx;
        out_sy = csy;
        return true;
    }

    void reset() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        slots_.clear();
        active_lists_.clear();
        clock_              = 0ULL;
        model_change_depth_ = 0;
        restore_depth_      = 0;
        stats_.active_slots.store(0ULL, std::memory_order_relaxed);
    }

    void set_enabled(bool enabled) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        const bool was = enabled_;
        enabled_ = enabled;
        if (enabled && !was) {
            // Only suppress restore for track lists whose active timeline is unknown;
            // known track lists already track active_tl passively while disabled, so
            // staying on the current tab never jumps and the next tab switch restores.
            for (auto& al : active_lists_) {
                if (al.active_tl == nullptr) {
                    al.suppress_next_adopt = true;
                }
            }
        }
    }

    bool is_enabled() const noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        return enabled_;
    }

    void enter_restore() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        ++restore_depth_;
    }

    void leave_restore() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        if (restore_depth_ > 0) --restore_depth_;
    }

    bool is_in_transition() const noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        return model_change_depth_ > 0 || restore_depth_ > 0;
    }

    // Called at entry of PWTimeLineController::OnModelChanged BEFORE CSP swaps the reader.
    // Captures the outgoing tab's live view so nothing is lost when leaving a tab.
    void begin_model_change(const TimelineViewSample& outgoing) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        ++model_change_depth_;
        if (!enabled_ || !outgoing.valid || !outgoing.track_list || !outgoing.tl) {
            return;
        }
        TrackListState& tls = get_or_add_track_list_locked(outgoing.track_list);
        tls.suppress_next_adopt = false;
        if (tls.active_tl == nullptr || tls.active_tl == outgoing.tl) {
            if (is_valid_fw(outgoing.frame_width)) {
                upsert_slot_locked(outgoing);
                tls.active_tl       = outgoing.tl;
                tls.active_tl_model = outgoing.tl_model;
                tls.active_cm       = outgoing.canvas_model;
            }
        }
    }

    // Called immediately after PWTimeLineController::OnModelChanged returns (after CSP's
    // SetModelReader + UpdateScrollBars + ScrollToFrame have finished).
    TimelineViewRestorePlan end_model_change(const TimelineViewSample& incoming) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        if (model_change_depth_ > 0) --model_change_depth_;
        return handle_switch_locked(incoming, /*from_model_change=*/true);
    }

    // Called on live view scroll/zoom (allow_restore_on_switch=false) or on timeline view
    // dirty/draw sync (allow_restore_on_switch=true, catching in-document Timeline 1 <-> 2
    // switches and startup/hot-reload adoption).
    TimelineViewRestorePlan on_live_activity(
        const TimelineViewSample& cur,
        bool                      allow_restore_on_switch
    ) noexcept {
        TimelineViewRestorePlan empty{};
        std::lock_guard<std::mutex> lk(mtx_);
        if (model_change_depth_ > 0 || restore_depth_ > 0) return empty;
        if (!cur.valid || !cur.track_list) return empty;

        TrackListState& tls = get_or_add_track_list_locked(cur.track_list);
        if (!cur.tl) {
            if (allow_restore_on_switch) {
                if (tls.active_tl != nullptr) {
                    stats_.no_tl_switches.fetch_add(1, std::memory_order_relaxed);
                }
                tls.active_tl           = nullptr;
                tls.active_tl_model     = nullptr;
                tls.active_cm           = nullptr;
                tls.suppress_next_adopt = false;
            }
            return empty;
        }

        if (!enabled_) {
            if (allow_restore_on_switch) {
                if (tls.active_tl != nullptr && tls.active_tl != cur.tl) {
                    stats_.disabled_skips.fetch_add(1, std::memory_order_relaxed);
                }
                tls.active_tl       = cur.tl;
                tls.active_tl_model = cur.tl_model;
                tls.active_cm       = cur.canvas_model;
            }
            return empty;
        }

        if (tls.active_tl == cur.tl) {
            tls.suppress_next_adopt = false;
            if (cur.tl_model && !tls.active_tl_model) tls.active_tl_model = cur.tl_model;
            if (cur.canvas_model && !tls.active_cm)   tls.active_cm       = cur.canvas_model;
            if (is_valid_fw(cur.frame_width)) {
                upsert_slot_locked(cur);
            }
            return empty;
        }

        // Timeline identity changed outside OnModelChanged (startup/hot-reload adoption OR
        // switching between multiple timelines within the same document).
        // Never overwrite the new timeline's saved slot mid-ScrollImpl!
        if (!allow_restore_on_switch) {
            return empty;
        }
        return handle_switch_locked(cur, /*from_model_change=*/false);
    }

    // Purge all saved entries associated with a closed document or destroyed timeline so
    // heap address reuse by a newly opened document never resurrects an old tab's view.
    uint32_t purge(void* canvas_model, void* tl_model, void* tl) noexcept {
        if (!canvas_model && !tl_model && !tl) return 0u;
        std::lock_guard<std::mutex> lk(mtx_);
        const size_t before = slots_.size();
        slots_.erase(
            std::remove_if(slots_.begin(), slots_.end(), [&](const TimelineViewSlot& s) noexcept {
                return (canvas_model && s.canvas_model == canvas_model) ||
                       (tl_model && s.tl_model == tl_model) ||
                       (tl && s.tl == tl);
            }),
            slots_.end());
        const uint32_t removed = static_cast<uint32_t>(before - slots_.size());
        if (removed > 0u) {
            stats_.purges.fetch_add(removed, std::memory_order_relaxed);
            stats_.active_slots.store(static_cast<uint64_t>(slots_.size()), std::memory_order_relaxed);
        }
        for (auto& al : active_lists_) {
            if ((canvas_model && al.active_cm == canvas_model) ||
                (tl_model && al.active_tl_model == tl_model) ||
                (tl && al.active_tl == tl)) {
                al.active_tl           = nullptr;
                al.active_tl_model     = nullptr;
                al.active_cm           = nullptr;
                al.suppress_next_adopt = false;
            }
        }
        return removed;
    }

    bool lookup_slot(void* track_list, void* tl, TimelineViewSlot& out) const noexcept {
        if (!track_list || !tl) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& s : slots_) {
            if (s.track_list == track_list && s.tl == tl) {
                out = s;
                return true;
            }
        }
        return false;
    }

    size_t slot_count() const noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        return slots_.size();
    }

    void* active_timeline_for(void* track_list) const noexcept {
        if (!track_list) return nullptr;
        std::lock_guard<std::mutex> lk(mtx_);
        for (const auto& al : active_lists_) {
            if (al.track_list == track_list) return al.active_tl;
        }
        return nullptr;
    }

    TimelineViewMemoryStats&       stats() noexcept       { return stats_; }
    const TimelineViewMemoryStats& stats() const noexcept { return stats_; }

private:
    struct TrackListState {
        void* track_list          = nullptr;
        void* active_tl           = nullptr;
        void* active_tl_model     = nullptr;
        void* active_cm           = nullptr;
        bool  suppress_next_adopt = false;
    };

    TrackListState& get_or_add_track_list_locked(void* track_list) noexcept {
        for (auto& al : active_lists_) {
            if (al.track_list == track_list) return al;
        }
        if (active_lists_.size() >= kMaxTrackLists) {
            active_lists_.erase(active_lists_.begin());
        }
        active_lists_.push_back(TrackListState{ track_list, nullptr, nullptr, nullptr, false });
        return active_lists_.back();
    }

    TimelineViewSlot* find_slot_locked(void* track_list, void* tl) noexcept {
        for (auto& s : slots_) {
            if (s.track_list == track_list && s.tl == tl) return &s;
        }
        return nullptr;
    }

    void upsert_slot_locked(const TimelineViewSample& sample) noexcept {
        if (!sample.track_list || !sample.tl || !is_valid_fw(sample.frame_width)) return;
        const int32_t sx = (sample.scroll_x > 0) ? sample.scroll_x : 0;
        const int32_t sy = (sample.scroll_y > 0) ? sample.scroll_y : 0;
        const uint64_t tick = ++clock_;

        if (TimelineViewSlot* s = find_slot_locked(sample.track_list, sample.tl)) {
            const bool changed = (std::fabs(s->frame_width - sample.frame_width) > kFwEps) ||
                                 (s->scroll_x != sx) || (s->scroll_y != sy);
            s->frame_width = sample.frame_width;
            s->scroll_x    = sx;
            s->scroll_y    = sy;
            if (sample.tl_model)     s->tl_model     = sample.tl_model;
            if (sample.canvas_model) s->canvas_model = sample.canvas_model;
            s->last_use = tick;
            if (changed) stats_.saves.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        if (slots_.size() >= kMaxSlots) {
            auto oldest = std::min_element(slots_.begin(), slots_.end(),
                [](const TimelineViewSlot& a, const TimelineViewSlot& b) noexcept {
                    return a.last_use < b.last_use;
                });
            if (oldest != slots_.end()) slots_.erase(oldest);
        }
        slots_.push_back(TimelineViewSlot{
            sample.track_list,
            sample.tl,
            sample.tl_model,
            sample.canvas_model,
            sample.frame_width,
            sx,
            sy,
            tick
        });
        stats_.saves.fetch_add(1, std::memory_order_relaxed);
        stats_.active_slots.store(static_cast<uint64_t>(slots_.size()), std::memory_order_relaxed);
    }

    TimelineViewRestorePlan handle_switch_locked(
        const TimelineViewSample& incoming,
        bool                      from_model_change
    ) noexcept {
        TimelineViewRestorePlan plan{};
        if (!incoming.track_list) return plan;

        TrackListState& tls = get_or_add_track_list_locked(incoming.track_list);
        void* const prev_tl = tls.active_tl;

        if (!incoming.valid || !incoming.tl) {
            if (prev_tl != nullptr) {
                stats_.no_tl_switches.fetch_add(1, std::memory_order_relaxed);
            }
            tls.active_tl           = nullptr;
            tls.active_tl_model     = nullptr;
            tls.active_cm           = nullptr;
            tls.suppress_next_adopt = false;
            return plan;
        }

        if (!enabled_) {
            if (prev_tl != incoming.tl) {
                stats_.disabled_skips.fetch_add(1, std::memory_order_relaxed);
            }
            tls.active_tl       = incoming.tl;
            tls.active_tl_model = incoming.tl_model;
            tls.active_cm       = incoming.canvas_model;
            return plan;
        }

        if (incoming.tl == prev_tl && !tls.suppress_next_adopt) {
            if (incoming.tl_model && !tls.active_tl_model) tls.active_tl_model = incoming.tl_model;
            if (incoming.canvas_model && !tls.active_cm)   tls.active_cm       = incoming.canvas_model;
            return plan;
        }

        tls.active_tl       = incoming.tl;
        tls.active_tl_model = incoming.tl_model;
        tls.active_cm       = incoming.canvas_model;

        if (tls.suppress_next_adopt) {
            tls.suppress_next_adopt = false;
            if (is_valid_fw(incoming.frame_width)) {
                upsert_slot_locked(incoming);
            }
            return plan;
        }

        // First observation of a track_list outside OnModelChanged (e.g. first paint after
        // startup or hot-reload): adopt the live tab cleanly if not already saved.
        TimelineViewSlot* saved = find_slot_locked(incoming.track_list, incoming.tl);
        if (!saved) {
            stats_.unseen_adopts.fetch_add(1, std::memory_order_relaxed);
            if (is_valid_fw(incoming.frame_width)) {
                upsert_slot_locked(incoming);
            }
            return plan;
        }

        // Only restore when switching into an existing saved slot (either from OnModelChanged
        // or from an in-document timeline switch where a previous timeline was active).
        if (!from_model_change && prev_tl == nullptr) {
            // Re-entered a known timeline after a null/hidden state (e.g., tab with no timeline -> tab with timeline).
        }

        if (incoming.tl_model)     saved->tl_model     = incoming.tl_model;
        if (incoming.canvas_model) saved->canvas_model = incoming.canvas_model;
        saved->last_use = ++clock_;

        double  clamped_fw = saved->frame_width;
        int32_t clamped_sx = saved->scroll_x;
        int32_t clamped_sy = saved->scroll_y;
        bool    clamped    = false;
        if (!clamp_view_to_bounds(saved->frame_width, incoming.min_fw, incoming.max_fw,
                                  saved->scroll_x, saved->scroll_y, -1, -1,
                                  clamped_fw, clamped_sx, clamped_sy, clamped)) {
            return plan;
        }

        plan.should_restore = true;
        plan.target_fw      = clamped_fw;
        plan.change_fw      = is_valid_fw(incoming.frame_width)
                                ? (std::fabs(clamped_fw - incoming.frame_width) > kFwEps)
                                : true;
        plan.target_sx      = clamped_sx;
        plan.target_sy      = clamped_sy;
        return plan;
    }

    mutable std::mutex          mtx_;
    bool                        enabled_            = true;
    int32_t                     model_change_depth_ = 0;
    int32_t                     restore_depth_      = 0;
    uint64_t                    clock_              = 0ULL;
    std::vector<TimelineViewSlot> slots_;
    std::vector<TrackListState>   active_lists_;
    TimelineViewMemoryStats       stats_;
};

// ============================================================================
// Live CSP 5.2.1.0 Engine (SEH-guarded accessors + native setter invocation)
// ============================================================================
class TimelineViewMemoryEngine {
public:
    using SetFrameWidthFn     = void(__fastcall*)(void* track_list, double new_fw, int32_t has_anchor, double anchor_frame);
    using ScrollImplFn        = void(__fastcall*)(void* track_list, int32_t new_sx, int32_t new_sy, int32_t force);
    using ActiveCanvasQueryFn = bool(*)(void*& out_canvas_model);
    using AfterRestoreCbFn    = void(*)();

    // Verified CSP 5.2.1.0 struct offsets (static disassembly of 0x2DF3870, 0x323F450, 0x323F730, 0x323FC30)
    static constexpr uint32_t kCtrlViewPx      = 0x38u;  // PWViewController -> PWTimeLineView*
    static constexpr uint32_t kTlViewTrackList = 0x240u; // PWTimeLineView -> PWTrackListView*
    static constexpr uint32_t kViewParentPx    = 0x28u;  // PWView weak_ptr<PWView> parent
    static constexpr uint32_t kViewParentCtrl  = 0x30u;
    static constexpr uint32_t kListHScroll     = 0x280u; // PWTrackListView -> PWScrollBarView* (H)
    static constexpr uint32_t kListVScroll     = 0x290u; // PWTrackListView -> PWScrollBarView* (V)
    static constexpr uint32_t kListReader      = 0x2A8u; // PWTrackListView -> PWTimeLineModelReader*
    static constexpr uint32_t kListFw          = 0x2C0u; // double frame_width
    static constexpr uint32_t kListMinFw       = 0x2C8u; // double min_frame_width
    static constexpr uint32_t kListMaxFw       = 0x2D0u; // double max_frame_width
    static constexpr uint32_t kListSx          = 0x2D8u; // int32_t scroll_x
    static constexpr uint32_t kListSy          = 0x2DCu; // int32_t scroll_y
    static constexpr uint32_t kListHScrollStep = 0x2ECu; // int32_t hscroll step (divisor in ScrollImpl)

    void init(uint8_t* exe_base) noexcept {
        exe_base_ = exe_base;
        fn_set_frame_width_ = nullptr;
        fn_scroll_impl_     = nullptr;
        vtbl_tl_view_       = 0ULL;
        vtbl_track_list_    = 0ULL;
        core_.reset();
        if (exe_base) {
            rebind_symbols(exe_base);
        }
    }

    void rebind_symbols(uint8_t* exe_base) noexcept {
        exe_base_ = exe_base;
        if (!exe_base) return;
        fn_set_frame_width_ = g_sym_table.helper_fn<SetFrameWidthFn>("PWTrackListView::SetFrameWidth");
        vtbl_tl_view_       = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTimeLineView"));
        vtbl_track_list_    = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWTrackListView"));
        if (!fn_scroll_impl_) {
            const uint64_t sc_rva = g_sym_table.hook_rva("PWTrackListView::ScrollImpl");
            if (sc_rva != 0ULL) {
                fn_scroll_impl_ = reinterpret_cast<ScrollImplFn>(exe_base + sc_rva);
            }
        }
    }

    void bind_scroll_impl(ScrollImplFn fn) noexcept {
        if (fn) fn_scroll_impl_ = fn;
    }

    void bind_callbacks(ActiveCanvasQueryFn fn_active_cm, AfterRestoreCbFn fn_after_restore) noexcept {
        fn_active_canvas_query_ = fn_active_cm;
        fn_after_restore_       = fn_after_restore;
    }

    void on_settings_changed(bool active) noexcept {
        core_.set_enabled(active);
    }

    void shutdown() noexcept {
        core_.set_enabled(false);
        core_.reset();
        fn_set_frame_width_     = nullptr;
        fn_scroll_impl_         = nullptr;
        fn_active_canvas_query_ = nullptr;
        fn_after_restore_       = nullptr;
        vtbl_tl_view_           = 0ULL;
        vtbl_track_list_        = 0ULL;
        exe_base_               = nullptr;
    }

    // Hook entry: PWTimeLineController::OnModelChanged (0x2DF3870) — BEFORE calling orig.
    void on_controller_model_changing(void* tl_controller) noexcept {
        TimelineViewSample outgoing{};
        if (void* list = resolve_track_list_from_controller_seh(tl_controller)) {
            sample_track_list_seh(list, outgoing);
        }
        core_.begin_model_change(outgoing);
    }

    // Hook exit: PWTimeLineController::OnModelChanged (0x2DF3870) — AFTER orig returns.
    // Returns true if a saved view was restored.
    bool on_controller_model_changed(void* tl_controller) noexcept {
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::TimelineUi)) return false;
        bool restored = false;
        (void)crash_shield_call(ShieldEngine::TimelineUi, "tl_view_mem_changed", [&]() {
            TimelineViewSample incoming{};
            void* list = resolve_track_list_from_controller_seh(tl_controller);
            if (list) {
                sample_track_list_seh(list, incoming);
            }
            const TimelineViewRestorePlan plan = core_.end_model_change(incoming);
            if (!plan.should_restore || !list) {
                return;
            }
            restored = execute_restore_seh(list, plan);
        });
        return restored;
    }

    // Hook: PWTrackListView::ScrollImpl (0x323FC30) — AFTER orig returns.
    // Continuously updates the active tab's saved view on user scroll/zoom.
    void on_track_list_scrolled(void* track_list) noexcept {
        if (!track_list || !core_.is_enabled() || core_.is_in_transition() ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::TimelineUi)) return;
        (void)crash_shield_call(ShieldEngine::TimelineUi, "tl_view_mem_scroll", [&]() {
            TimelineViewSample cur{};
            if (!sample_track_list_seh(track_list, cur)) return;
            (void)core_.on_live_activity(cur, /*allow_restore_on_switch=*/false);
        });
    }

    // Hook: PWTimeLineView::UpdateDirtyFlags (0x2E02BE0) — AFTER orig returns.
    // Catches in-document Timeline 1 <-> Timeline 2 switches and startup/hot-reload adoption.
    bool on_timeline_view_dirty(void* timeline_view) noexcept {
        if (!timeline_view || core_.is_in_transition() ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::TimelineUi)) return false;
        bool restored = false;
        (void)crash_shield_call(ShieldEngine::TimelineUi, "tl_view_mem_dirty", [&]() {
            void* list = resolve_track_list_from_tl_view_seh(timeline_view);
            if (!list) return;
            TimelineViewSample cur{};
            if (!sample_track_list_seh(list, cur)) return;
            const TimelineViewRestorePlan plan = core_.on_live_activity(cur, /*allow_restore_on_switch=*/true);
            if (!plan.should_restore) return;
            restored = execute_restore_seh(list, plan);
        });
        return restored;
    }

    // Hook: PWTimeControllBarView::Draw (0x302B820) — passive startup/hot-reload adoption.
    void on_ruler_draw_observe(void* ruler_view) noexcept {
        if (!ruler_view || core_.is_in_transition() ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::TimelineUi)) return;
        (void)crash_shield_call(ShieldEngine::TimelineUi, "tl_view_mem_ruler", [&]() {
            void* list = resolve_track_list_from_child_seh(ruler_view);
            if (!list) return;
            if (core_.active_timeline_for(list) != nullptr) return; // fast O(1) exit once adopted
            TimelineViewSample cur{};
            if (!sample_track_list_seh(list, cur)) return;
            (void)core_.on_live_activity(cur, /*allow_restore_on_switch=*/true);
        });
    }

    // Hook: PWCanvasModel::~PWCanvasModel (0x2A604E0) — BEFORE orig destroys the model.
    void on_canvas_model_destroyed(void* canvas_model) noexcept {
        if (!canvas_model) return;
        void* tl_model = nullptr;
        void* tl       = nullptr;
        resolve_timeline_from_canvas_seh(canvas_model, tl_model, tl);
        core_.purge(canvas_model, tl_model, tl);
    }

    // Hook: PWTimeLinePlayer::dtor (0x30EEA90) — BEFORE orig destroys the player.
    void on_timeline_destroyed(void* tl) noexcept {
        if (!tl) return;
        core_.purge(nullptr, nullptr, tl);
    }

    TimelineViewMemoryCore&       core() noexcept        { return core_; }
    const TimelineViewMemoryCore& core() const noexcept  { return core_; }
    const TimelineViewMemoryStats& stats() const noexcept { return core_.stats(); }

    static bool resolve_timeline_from_canvas_seh(void* cm, void*& out_tl_model, void*& out_tl) noexcept {
        out_tl_model = nullptr;
        out_tl       = nullptr;
        if (!cm) return false;
        __try {
            const auto* cb = reinterpret_cast<const uint8_t*>(cm);
            void* ctrl = *reinterpret_cast<void* const*>(cb + 0x1B8u);
            if (!ctrl) return true;
            out_tl_model = ctrl;
            const auto* mgr = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x58u);
            if (!mgr) return true;
            out_tl = *reinterpret_cast<void* const*>(mgr + 0xB0u);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_tl_model = nullptr;
            out_tl       = nullptr;
            return false;
        }
    }

private:
    bool is_valid_track_list_ptr_seh(const void* p) const noexcept {
        if (!p || vtbl_track_list_ == 0ULL) return false;
        __try {
            return *reinterpret_cast<const uint64_t*>(p) == vtbl_track_list_;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void* resolve_track_list_from_tl_view_seh(void* tl_view) const noexcept {
        if (!tl_view || vtbl_tl_view_ == 0ULL || vtbl_track_list_ == 0ULL) return nullptr;
        __try {
            if (*reinterpret_cast<const uint64_t*>(tl_view) != vtbl_tl_view_) return nullptr;
            void* list = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tl_view) + kTlViewTrackList);
            if (!list || *reinterpret_cast<const uint64_t*>(list) != vtbl_track_list_) return nullptr;
            return list;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    void* resolve_track_list_from_controller_seh(void* tl_controller) const noexcept {
        if (!tl_controller || vtbl_tl_view_ == 0ULL || vtbl_track_list_ == 0ULL) return nullptr;
        __try {
            void* tl_view = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tl_controller) + kCtrlViewPx);
            if (!tl_view) return nullptr;
            if (*reinterpret_cast<const uint64_t*>(tl_view) != vtbl_tl_view_) return nullptr;
            void* list = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tl_view) + kTlViewTrackList);
            if (!list || *reinterpret_cast<const uint64_t*>(list) != vtbl_track_list_) return nullptr;
            return list;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    void* resolve_track_list_from_child_seh(void* child_view) const noexcept {
        if (!child_view || vtbl_track_list_ == 0ULL) return nullptr;
        __try {
            const auto* b = reinterpret_cast<const uint8_t*>(child_view);
            void* parent = *reinterpret_cast<void* const*>(b + kViewParentPx);
            const auto* ctrl = *reinterpret_cast<const uint8_t* const*>(b + kViewParentCtrl);
            if (!parent || !ctrl || *reinterpret_cast<const int32_t*>(ctrl + 8u) <= 0) return nullptr;
            if (*reinterpret_cast<const uint64_t*>(parent) != vtbl_track_list_) return nullptr;
            return parent;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    bool sample_track_list_seh(void* track_list, TimelineViewSample& out) noexcept {
        out = TimelineViewSample{};
        if (!track_list || vtbl_track_list_ == 0ULL) return false;
        out.track_list = track_list;
        __try {
            if (*reinterpret_cast<const uint64_t*>(track_list) != vtbl_track_list_) {
                return false;
            }
            const auto* b = reinterpret_cast<const uint8_t*>(track_list);
            out.frame_width = *reinterpret_cast<const double*>(b + kListFw);
            out.min_fw      = *reinterpret_cast<const double*>(b + kListMinFw);
            out.max_fw      = *reinterpret_cast<const double*>(b + kListMaxFw);
            out.scroll_x    = *reinterpret_cast<const int32_t*>(b + kListSx);
            out.scroll_y    = *reinterpret_cast<const int32_t*>(b + kListSy);

            const auto* reader = *reinterpret_cast<const uint8_t* const*>(b + kListReader);
            if (reader) {
                const auto* m_ctrl = *reinterpret_cast<const uint8_t* const*>(reader + 0x10u);
                if (m_ctrl && *reinterpret_cast<const int32_t*>(m_ctrl + 8u) > 0) {
                    void* model = *reinterpret_cast<void* const*>(reader + 0x08u);
                    if (model) {
                        out.tl_model = model;
                        const auto* container = *reinterpret_cast<const uint8_t* const*>(
                            reinterpret_cast<const uint8_t*>(model) + 0x58u);
                        if (container) {
                            out.tl = *reinterpret_cast<void* const*>(container + 0xB0u);
                        }
                    }
                }
            }
            out.valid = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            core_.stats().seh_faults.fetch_add(1, std::memory_order_relaxed);
            out = TimelineViewSample{};
            out.track_list = track_list;
            return false;
        }

        // Match owning PWCanvasModel* so PWCanvasModel::~PWCanvasModel reliably purges closed tabs.
        if (out.tl && fn_active_canvas_query_) {
            void* cm = nullptr;
            if (fn_active_canvas_query_(cm) && cm) {
                void* cm_model = nullptr;
                void* cm_tl    = nullptr;
                if (resolve_timeline_from_canvas_seh(cm, cm_model, cm_tl) && cm_tl == out.tl) {
                    out.canvas_model = cm;
                }
            }
        }
        return out.valid;
    }

    bool execute_restore_seh(void* track_list, const TimelineViewRestorePlan& plan) noexcept {
        if (!track_list || !plan.should_restore || !fn_scroll_impl_) return false;
        bool ok = false;
        bool did_zoom = false;
        bool did_scroll = false;
        bool clamped = false;

        core_.enter_restore();
        __try {
            if (vtbl_track_list_ != 0ULL && *reinterpret_cast<const uint64_t*>(track_list) == vtbl_track_list_) {
                const auto* b = reinterpret_cast<const uint8_t*>(track_list);
                void* reader = *reinterpret_cast<void* const*>(b + kListReader);
                if (reader) {
                    if (plan.change_fw && fn_set_frame_width_ && TimelineViewMemoryCore::is_valid_fw(plan.target_fw)) {
                        const double min_fw = *reinterpret_cast<const double*>(b + kListMinFw);
                        const double max_fw = *reinterpret_cast<const double*>(b + kListMaxFw);
                        if (TimelineViewMemoryCore::is_valid_fw(min_fw) &&
                            TimelineViewMemoryCore::is_valid_fw(max_fw) && max_fw >= min_fw) {
                            fn_set_frame_width_(track_list, plan.target_fw, 0, 0.0);
                            did_zoom = true;
                        }
                    }
                    // Verify hscroll != nullptr, vscroll != nullptr, and hscroll_step > 0
                    // (ScrollImpl dereferences both scrollbars and divides by [+0x2EC]).
                    void*   hscroll = *reinterpret_cast<void* const*>(b + kListHScroll);
                    void*   vscroll = *reinterpret_cast<void* const*>(b + kListVScroll);
                    int32_t hstep   = *reinterpret_cast<const int32_t*>(b + kListHScrollStep);
                    if (hscroll && vscroll && hstep > 0) {
                        const int32_t req_sx = (plan.target_sx > 0) ? plan.target_sx : 0;
                        const int32_t req_sy = (plan.target_sy > 0) ? plan.target_sy : 0;
                        fn_scroll_impl_(track_list, req_sx, req_sy, /*force=*/1);
                        did_scroll = true;
                        const int32_t act_sx = *reinterpret_cast<const int32_t*>(b + kListSx);
                        const int32_t act_sy = *reinterpret_cast<const int32_t*>(b + kListSy);
                        if (act_sx != req_sx || act_sy != req_sy) {
                            clamped = true;
                        }
                    }
                    ok = did_zoom || did_scroll;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            core_.stats().seh_faults.fetch_add(1, std::memory_order_relaxed);
            ok = false;
        }
        core_.leave_restore();

        if (ok) {
            core_.stats().restores.fetch_add(1, std::memory_order_relaxed);
            if (did_zoom)   core_.stats().zoom_restores.fetch_add(1, std::memory_order_relaxed);
            if (did_scroll) core_.stats().scroll_restores.fetch_add(1, std::memory_order_relaxed);
            if (clamped)    core_.stats().clamped_restores.fetch_add(1, std::memory_order_relaxed);
            if (fn_after_restore_) {
                fn_after_restore_();
            }
        }
        return ok;
    }

    uint8_t*                exe_base_               = nullptr;
    SetFrameWidthFn         fn_set_frame_width_     = nullptr;
    ScrollImplFn            fn_scroll_impl_         = nullptr;
    ActiveCanvasQueryFn     fn_active_canvas_query_ = nullptr;
    AfterRestoreCbFn        fn_after_restore_       = nullptr;
    uint64_t                vtbl_tl_view_           = 0ULL;
    uint64_t                vtbl_track_list_        = 0ULL;
    TimelineViewMemoryCore  core_;
};

} // namespace csp_turbo
