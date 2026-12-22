#pragma once
// ============================================================================
// Engine 83 PR 2: GPU Timeline renderer — Strip rung (public facade).
//
// The ONLY header under timeline_gpu/ that code outside timeline_gpu/ may include
// (scripts/verify_csp_turbo_dll.py fails the build on an outside include of timeline_gpu/detail/*).
//
// Honest PR 2 scope (audit P0-5): scrub, playback, playhead-follow without scroll and Temp Loop handle drag run
// on the GPU by reusing CSP's own harvested caches — the ruler strip [bar+0x318] (playhead-free across 361
// functions, audit V-1) and the Body [clip+0x3A8] (playhead-free across 841 functions, Gate Q2). The first frame of
// a lease is Run + harvest; later frames return Paint::Skip from both Draw detours and the GPU presents the frame.
// PR 3 adds GPU pan / v-scroll / zoom: while a pan is in flight the harvest is an OVERSCAN of CSP's own Draw (view
// rect and sx / sy spoofed for one call, DPI-checked, slot emptied afterwards), so every later pan frame inside the
// overscan window is Paint::Skip on both views with zero uploads and only the shader's sample offset moves; a pan
// past the margin re-harvests once in the pan direction; a zoom re-harvests the exact viewport and stays leased.
// The Title column (native GDI hole), a floating Timeline, the Graph Editor, cel drags, the splitter, inline
// rename, size-move, minimized / hidden, Stock Mode, a deactivated generation, an invalid backing and VRAM over
// budget all stay Stock (CSP draws 100% natively).
//
// Lifetime (audit P0-3 / P0-4 / P1-12): the visual mounts on CompositionLayer::Timeline of the shared
// CompositionHost, Engine 83 registers as a device user while it holds VRAM, every D3D11 resource is keyed to the
// shared device_gen, and teardown is TimelineGpu.shutdown -> GpuPlayback.release_all -> CompositionHost.unmount_all
// -> presenter.shutdown. Settle invalidates the views through CSP's own PWView::Invalidate and finishes the handoff
// only after a covering Run paint (watchdog: PWView::Invalidate + RedrawWindow). No DwmFlush on the UI thread.
//
// Stats are module-local (TimelineGpuStats): TurboStats / TurboFeaturesPanel / HotReloadHostContext are untouched.
// ============================================================================

#include "detail/tlg_units.hpp"
#include "detail/tlg_types.hpp"
#include "detail/tlg_scene.hpp"
#include "detail/tlg_lease.hpp"
#include "detail/tlg_renderer.hpp"
#include "detail/tlg_csp_reader.hpp"
#include "../composition_host.hpp"
#include "../gpu_health.hpp"

#include <atomic>
#include <cstdint>
#include <vector>

namespace csp_turbo {

// ---- public re-exports (the facade is the API surface) ----
using tlg::Paint;
using tlg::View;
using tlg::Change;
using tlg::DpiScale;
using tlg::CoordModel;
using tlg::SolidPrim;
using tlg::TempLoopPrims;
using tlg::TimelineGpuStats;
using tlg::frame_to_px;
using tlg::round_eps;
using tlg::dpi_round_i;
using tlg::rect_to_device;

// Published by Engine 83 once CSP's cache dimensions proved how ConvertToWindow rects map to client pixels; the
// GDI Temp Loop path reads it so GDI and GPU place the bracket identically (audit P1-6). Unknown = legacy identity.
inline std::atomic<uint8_t> g_tlg_view_coord_model{ static_cast<uint8_t>(CoordModel::Unknown) };

class TimelineGpu {
public:
    struct DeviceRef { ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; uint64_t gen = 0ULL; };
    struct Deps {
        const uint8_t*   exe_base   = nullptr;
        CompositionHost* host       = nullptr;
        void*            ctx        = nullptr;   // passed back to every callback
        bool     (*device)(void* ctx, DeviceRef& out) = nullptr;            // ensure + borrow the shared device
        void     (*device_lost)(void* ctx, HRESULT hr) = nullptr;           // route a removed device (P1-11)
        void     (*report_vram)(void* ctx, uint64_t bytes) = nullptr;       // Engine 82 ledger (P1-16)
        bool     (*gesture_now)(void* ctx) = nullptr;                       // playback / LMB scrub / Alt-scrub / loop drag
        uint32_t (*host_gates)(void* ctx) = nullptr;                        // Stock Mode, deactivated, E72, exp off
        HWND     (*main_hwnd)(void* ctx) = nullptr;
        bool     (*temp_loop)(void* ctx, const RECT& ruler_dev, double fw, int32_t sx, DpiScale s, TempLoopPrims& out) = nullptr;
        DWORD    (*ui_tid)(void* ctx) = nullptr;
        bool     (*external_limiter)(void* ctx) = nullptr;                  // true when external Present1 limiter is loaded
        uint32_t (*vis_gates)(void* ctx) = nullptr;                         // optional override for live visibility check (tests)
        // Tests only: a synthetic Timeline in place of CSP's view tree (sample) and of its cached offscreens (pull).
        tlg::LiveSample (*sample)(void* ctx, void* view) = nullptr;
        bool     (*pull)(void* ctx, View which, int32_t& w, int32_t& h, std::vector<uint8_t>& bgra) = nullptr;
        TIMERPROC timer_proc = nullptr;                                     // dllmain proc (enters ScopedPureUiOverlayOp)
    };
    struct Settings {
        bool     enabled         = true;
        uint32_t vram_mb         = 64u;
        uint32_t settle_ms       = 120u;
        uint32_t kind_mask       = 0xFFFFFFFFu;
        uint32_t parity_every    = 8u;
        uint32_t watchdog_ms     = 250u;
        uint32_t idle_release_ms = 45000u;
        bool operator==(const Settings& o) const noexcept {
            return enabled == o.enabled && vram_mb == o.vram_mb && settle_ms == o.settle_ms && kind_mask == o.kind_mask &&
                   parity_every == o.parity_every && watchdog_ms == o.watchdog_ms && idle_release_ms == o.idle_release_ms;
        }
    };
    struct WindowBlit {
        HWND        hwnd    = nullptr;
        RECT        rc{};
        bool        has_rc  = false;
        double      scale   = 1.0;
        const void* backing = nullptr;   // the window backing PWOffscreen being blitted
        POINT       src_off{};           // src_pt - dst_pt
        bool        canvas_presenting = false;   // Engine 82 presents the Canvas layer later in this same blit
    };

    TimelineGpu() = default;
    TimelineGpu(const TimelineGpu&) = delete;
    TimelineGpu& operator=(const TimelineGpu&) = delete;
    ~TimelineGpu() = default;   // no D3D / COM in static destruction (I-TEARDOWN): shutdown() runs explicitly

    void init(const Deps& d) noexcept {
        deps_ = d;
        helpers_.bind(d.exe_base);
        inited_ = (d.host != nullptr && d.device != nullptr);
    }
    bool helpers_ready() const noexcept { return helpers_.ok(); }

    void on_settings_changed(const Settings& s) noexcept {
        const bool was_on = settings_.enabled;
        settings_ = clamp_settings(s);
        lcfg_.enabled = settings_.enabled;
        lcfg_.settle_ms = settings_.settle_ms;
        lcfg_.watchdog_ms = settings_.watchdog_ms;
        lcfg_.vram_mb = settings_.vram_mb;
        probe_.configure(settings_.parity_every);
        sync_retry_gen();
        if (was_on && !settings_.enabled) teardown(/*release_vram=*/true);
    }
    const Settings& settings() const noexcept { return settings_; }

    // Stock Mode / gen_cb_on_deactivate / DLL detach — FIRST in the teardown order (P0-3 step 5).
    void shutdown() noexcept {
        teardown(/*release_vram=*/true);
        kill_timer();
    }

    // Old-generation DLL_PROCESS_DETACH (loader lock held): no Commit, no CSP calls, no window calls. The host's own
    // unmount_all(under_loader_lock=true) drops the layer afterwards; our stale lease handles become no-ops.
    void shutdown_under_loader_lock() noexcept {
        loader_lock_ = true;
        timer_id_ = 0u;                 // thread timers die with the thread / module; never KillTimer here
        renderer_.release_all();
        st_ = tlg::LeaseState{};
    }

    // Process-terminating DLL_PROCESS_DETACH: disarm static ~Renderer() COM Release() under loader lock.
    void mark_process_detaching() noexcept {
        loader_lock_ = true;
        timer_id_ = 0u;
        renderer_.mark_process_detaching();
    }

    // iat_DestroyWindow (before the original): forget the lease on that HWND without touching its (dying) views.
    void on_hwnd_destroy(HWND hwnd) noexcept {
        if (!hwnd || hwnd != lease_hwnd_) return;
        dying_hwnd_ = true;
        teardown(/*release_vram=*/true);
        dying_hwnd_ = false;
        lease_hwnd_ = nullptr;
        has_sample_ = false;
    }

    // ---- hook notifications: atomics only (P1-5); consumed at the next draw / blit / tick ----
    void notify(Change what, uint32_t arg = 0u) noexcept {
        if (what == Change::View) {
            pending_scroll_.store(true, std::memory_order_release);
            stats_.notify_scroll.fetch_add(1, std::memory_order_relaxed);
        } else if (what == Change::Model) {
            if (arg == tlg::kDirtyActiveCelSync) {
                stats_.dirty_0e.fetch_add(1, std::memory_order_relaxed);
            } else if (arg & tlg::kDirtyBody) {
                stats_.dirty_other4.fetch_add(1, std::memory_order_relaxed);
            }
            // A scrub / playback step switches the active cel of every animation folder (0x04/0x06/0x0E without bit
            // 0x01) and leaves the Timeline Body pixels alone: keep the retained GPU Body RT. The same masks from
            // anywhere else (expand / collapse, an edit while playing) are real changes.
            const bool gesture = (arg & tlg::kDirtyBody) != 0u && deps_.gesture_now && deps_.gesture_now(deps_.ctx);
            const uint32_t eff = tlg::strip_cel_switch(arg, gesture && in_cel_switch());
            if (eff != arg) {
                pending_cel_switch_.store(true, std::memory_order_release);
                stats_.cel_strips.fetch_add(1, std::memory_order_relaxed);
            } else if (gesture) {
                stats_.gesture_body_edits.fetch_add(1, std::memory_order_relaxed);
            }
            if (eff != 0u) pending_dirty_.fetch_or(eff, std::memory_order_acq_rel);
            stats_.notify_dirty.fetch_add(1, std::memory_order_relaxed);
        } else {
            pending_host_.store(true, std::memory_order_release);
        }
        if (in_render_.load(std::memory_order_acquire)) stats_.notify_queued.fetch_add(1, std::memory_order_relaxed);
        if (deps_.ui_tid && GetCurrentThreadId() != deps_.ui_tid(deps_.ctx)) {
            stats_.notify_offthread.fetch_add(1, std::memory_order_relaxed);
        }
    }

    // PWTimeLine::SetFrame / EmitFrame ran on this thread. CSP switches the active cels right after it returns, in the
    // same call chain, so the window stays open until this thread takes its next message.
    void note_set_frame() noexcept { cel_switch_tid_.store(GetCurrentThreadId(), std::memory_order_relaxed); }
    void note_message_boundary() noexcept { if (in_cel_switch()) cel_switch_tid_.store(0u, std::memory_order_relaxed); }

    // True while Engine 83 owns the Timeline draws (Engine 80 overscan + Engine 65 strips are bypassed).
    bool engaged() const noexcept { return st_.phase != tlg::Phase::Stock; }
    tlg::Phase phase() const noexcept { return st_.phase; }

    // Called first thing inside the existing PWTimeControllBarView / PWTrackClipView Draw detours (both already
    // inside ScopedPureUiOverlayOp). Run: the caller runs CSP's draw and then after_run_draw(). Skip: nothing.
    Paint on_stock_draw(View which, void* view) noexcept {
        if (!inited_ || !view || which == View::Title) return Paint::Run;
        const uint64_t now = GetTickCount64();
        const bool gesture = deps_.gesture_now && deps_.gesture_now(deps_.ctx);
        sync_retry_gen();
        drain_notifies(now);
        if (st_.phase == tlg::Phase::Stock && !gesture && !tlg::within(now, st_.last_gesture_ms, lcfg_.settle_ms)) {
            pending_harvest_[idx(which)] = false;
            return Paint::Run;   // idle fast path: no sampling at all
        }
        if (deps_.ui_tid && GetCurrentThreadId() != deps_.ui_tid(deps_.ctx)) return Paint::Run;
        if (st_.phase != tlg::Phase::Stock && view != (which == View::Ruler ? lease_ruler_ : lease_clip_)) {
            // Another Timeline window paints while this one is leased: CSP draws it, and its scroll, rects and gates
            // never reach the lease or the handoff.
            pending_harvest_[idx(which)] = false;
            stats_.foreign_draws.fetch_add(1, std::memory_order_relaxed);
            return Paint::Run;
        }
        tlg::LiveSample s = take_sample(view);
        s.gates |= host_gates(s.hwnd);
        tlg::LeaseEvent ev{};
        ev.kind = tlg::EvKind::Draw;
        ev.view = which;
        ev.sample = &s;
        ev.now_ms = now;
        ev.gesture_now = gesture;
        ev.visual_mounted = lease_.mounted() || handoff_.valid();
        if (ev.view == View::Ruler || ev.view == View::Clip) {
            if (st_.phase == tlg::Phase::Leased && s.valid) {
                if (which == View::Ruler && st_.ruler_valid && !s.ruler_key.matches_harvested(st_.ruler_key, st_.ruler_ov))
                    stats_.inv_rkey.fetch_add(1, std::memory_order_relaxed);
                if (which == View::Clip && st_.body_valid && !s.body.matches_harvested(st_.body_key, st_.body_ov)) {
                    if (s.body.cache != nullptr && s.body.cache != st_.body_key.cache) stats_.inv_bcache.fetch_add(1, std::memory_order_relaxed);
                    else stats_.inv_bkey.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        const uint32_t rev0 = st_.pan_reversals;
        const tlg::LeaseAction a = tlg::lease_step(st_, lcfg_, ev);
        if (st_.pan_reversals > rev0) stats_.pan_reversals.fetch_add(st_.pan_reversals - rev0, std::memory_order_relaxed);
        stats_.last_gates.store(a.gates, std::memory_order_relaxed);
        if (s.valid) { last_sample_ = s; has_sample_ = true; }
        if (a.start_lease) { stats_.leases.fetch_add(1, std::memory_order_relaxed); lease_hwnd_ = s.hwnd; lease_ruler_ = s.ruler; lease_clip_ = s.clip; ensure_timer(); }
        if (a.begin_handoff) do_begin_handoff(now);
        if (a.resume) do_resume();
        pending_harvest_[idx(which)] = a.harvest;
        pending_plan_[idx(which)] = a.harvest ? a.plan : tlg::OverscanPlan{};
        if (a.harvest && a.plan.any() && s.valid) pending_in_[idx(which)] = tlg::overscan_input(st_, lcfg_, s, which);
        if (a.harvest && a.why == tlg::HarvestWhy::PanMiss) stats_.pan_ov_rebuilds.fetch_add(1, std::memory_order_relaxed);
        if (a.harvest && a.why == tlg::HarvestWhy::Zoom)    stats_.zoom_rebuilds.fetch_add(1, std::memory_order_relaxed);
        if (a.paint == Paint::Skip) {
            (which == View::Ruler ? stats_.skips_ruler : stats_.skips_clip).fetch_add(1, std::memory_order_relaxed);
            if (a.pan) stats_.pan_ov_hits.fetch_add(1, std::memory_order_relaxed);
            paint_skipped_ = true;
        } else {
            (which == View::Ruler ? stats_.runs_ruler : stats_.runs_clip).fetch_add(1, std::memory_order_relaxed);
        }
        return a.paint;
    }

    // Right after CSP's own (Engine 80-bypassed) draw ran: harvest the cache it just built (P1-18).
    void after_run_draw(View which, void* view) noexcept {
        if (!inited_ || which == View::Title || !pending_harvest_[idx(which)]) return;
        pending_harvest_[idx(which)] = false;
        pending_plan_[idx(which)] = tlg::OverscanPlan{};
        harvest(which, view);
    }

    // PR 3: an engaged Run paint (the caller is the Draw detour, inside ScopedPureUiOverlayOp). When the lease planned
    // an overscan harvest, CSP's own Draw renders the inflated window (view rect / sx / sy spoofed for that one call,
    // slot emptied first), the offscreen is harvested, its dims are checked against the DPI plan, and the slot is
    // emptied again so CSP never treats the oversized offscreen as a viewport cache. Any mismatch or failure falls
    // back to a plain Draw + viewport-only harvest in the same paint. Otherwise: CSP's Draw, then after_run_draw().
    template <typename DrawFn>
    void run_engaged_draw(View which, void* view, void* gc, DrawFn orig) noexcept {
        if (!orig) return;
        const uint32_t i = idx(which);
        const tlg::OverscanPlan plan = pending_plan_[i];
        pending_plan_[i] = tlg::OverscanPlan{};
        if (!inited_ || which == View::Title || !pending_harvest_[i] || !plan.any() || !helpers_.ok()) {
            orig(view, gc);
            after_run_draw(which, view);
            return;
        }
        pending_harvest_[i] = false;
        const tlg::OverscanInput in = pending_in_[i];
        if (!tlg::csp::run_overscan_draw(helpers_, which, view, gc, orig, plan.pad_l, plan.pad_t, plan.ov_lw, plan.ov_lh,
                                         in.sx, in.sy, in.list_sx)) {
            orig(view, gc);
            harvest(which, view);
            return;
        }
        if (!harvest_overscan(which, view, plan, in)) {
            orig(view, gc);      // the oversized offscreen is gone from the slot: repaint + harvest the exact viewport
            harvest(which, view);
        }
    }

    // At the window blit (detour_screen_blit, inside ScopedPureUiOverlayOp). Renders + presents when the frame
    // changed and returns true when the Timeline layer shows the frame for THIS paint (presented_layer_mask, P1-7).
    bool on_window_blit(const WindowBlit& b) noexcept {
        if (!inited_ || st_.phase == tlg::Phase::Stock || !b.hwnd || b.hwnd != lease_hwnd_) return false;
        if (st_.phase == tlg::Phase::Handoff) return false;
        const uint64_t now = GetTickCount64();
        drain_notifies(now);
        if (const uint32_t vis_g = live_visibility_gates(); vis_g != 0u) {
            teardown_on_hidden(vis_g, now);
            return false;
        }
        if (!lease_.valid() && lease_started_) {
            // The host force-unmounted us (HWND destroy / device loss): back to Stock, views repaint natively.
            teardown(/*release_vram=*/false);
            return false;
        }
        // Unrelated non-Timeline GDI blits (canvas / other panels) must not trigger Timeline renders or consume
        // waitable swapchain slots when no Timeline draw, dirty frame, or deferred present is pending.
        if (lease_.mounted() && !pending_present_ && !frame_dirty_ && !paint_skipped_ &&
            b.has_rc && last_geom_.ok && tlg::rc_empty(tlg::rc_intersect(b.rc, last_geom_.visual))) {
            return true;
        }
        // A view CSP did not redraw this paint still has a valid cache of its own: harvest it directly.
        // Not after invalidate_sources(): that cache may be the out-of-date one. The next tick has both views redrawn.
        if (has_sample_ && !sources_dropped_ && !st_.body_valid && last_sample_.body.cache) harvest(View::Clip, last_sample_.clip);
        if (has_sample_ && !sources_dropped_ && !st_.ruler_valid && last_sample_.ruler_cache) harvest(View::Ruler, last_sample_.ruler);
        canvas_this_blit_ = b.canvas_presenting;
        const bool ok = st_.phase == tlg::Phase::Leased && render_and_present(now, /*from_overlay=*/false);
        canvas_this_blit_ = false;
        if (!ok && paint_skipped_ && st_.phase == tlg::Phase::Leased) {
            // A skipped view left stale backing pixels and nothing current covers them: repair through a settle.
            st_.phase = tlg::Phase::Handoff;
            st_.handoff_start_ms = now;
            st_.ran_since_handoff = 0u;
            do_begin_handoff(now);
        }
        paint_skipped_ = false;
        const bool shown = ok && lease_.mounted() && st_.phase == tlg::Phase::Leased;
        if (shown && b.has_rc) {
            const RectSet8 claims = lease_.claims();
            for (uint8_t i = 0; i < claims.n; ++i) {
                stats_.gdi_px_saved.fetch_add(static_cast<uint64_t>(tlg::rc_area(tlg::rc_intersect(claims.r[i], b.rc))),
                                              std::memory_order_relaxed);
            }
        }
        return shown;
    }

    // After the GDI blit of the paint completed (handoff finish point, P0-4 b). Also runs the ParityProbe.
    // Defers finish_handoff(false) out of WM_PAINT until EndPaint + GdiFlush + 2 DWM frames complete.
    void on_window_blit_done(const WindowBlit& b) noexcept {
        if (!inited_ || st_.phase != tlg::Phase::Handoff || b.hwnd != lease_hwnd_ || !b.has_rc) return;
        if (pending_handoff_finish_) return;
        if (handoff_claims_.n > 0u && tlg::rc_empty(tlg::rc_intersect(b.rc, bounds_of(handoff_claims_)))) return;
        if (n_cover_ < 8u) cover_[n_cover_++] = b.rc;
        tlg::LeaseEvent ev{};
        ev.kind = tlg::EvKind::BlitDone;
        ev.now_ms = GetTickCount64();
        ev.covered = tlg::claims_covered(handoff_claims_, cover_, n_cover_);
        const tlg::LeaseAction a = tlg::lease_step(st_, lcfg_, ev);
        if (a.finish) {
            maybe_probe(b);
            // lease_step transitions BlitDone -> Stock immediately; hold Handoff until Stage 1+2 complete.
            st_.phase = tlg::Phase::Handoff;
            pending_handoff_finish_ = true;
            handoff_latch_.reset();
            ensure_timer();
            if (lease_hwnd_ && IsWindow(lease_hwnd_)) ::PostMessageW(lease_hwnd_, WM_NULL, 0, 0);
        }
    }

    bool has_pending_handoff_finish() const noexcept { return pending_handoff_finish_; }

    // TimelineTempLoopEngine::invalidate_ruler(): present the moved bracket directly on the GPU (true) or let GDI
    // repaint (false). The caller (dllmain) wraps this in ScopedPureUiOverlayOp.
    bool overlay_changed() noexcept {
        if (!inited_) return false;
        const uint64_t now = GetTickCount64();
        tlg::LeaseEvent ev{};
        ev.kind = tlg::EvKind::Overlay;
        ev.now_ms = now;
        ev.gesture_now = deps_.gesture_now && deps_.gesture_now(deps_.ctx);
        tlg::lease_step(st_, lcfg_, ev);
        if (st_.phase != tlg::Phase::Leased || !lease_.mounted()) return false;
        if (deps_.ui_tid && GetCurrentThreadId() != deps_.ui_tid(deps_.ctx)) return false;
        const bool ok = render_and_present(now, /*from_overlay=*/true);
        if (ok) stats_.overlay_presents.fetch_add(1, std::memory_order_relaxed);
        return ok;
    }

    // UI-thread heartbeat (settle timer + PreTranslateMessage throttle). The dllmain caller enters
    // ScopedPureUiOverlayOp (the watchdog may synchronously repaint).
    void tick(uint64_t now_ms) noexcept {
        if (!inited_) return;
        sync_retry_gen();
        drain_notifies(now_ms);
        poll_probe();
        if (pending_handoff_finish_) {
            if (!handoff_.valid() || st_.phase != tlg::Phase::Handoff) {
                pending_handoff_finish_ = false;
                handoff_latch_.reset();
            } else {
                uint64_t cframe = 0ULL;
                const bool has_cf = query_dwm_composition_frame(cframe);
                if (!handoff_latch_.armed) {
                    ::GdiFlush();
                    const bool non_pri = is_non_primary_monitor_hwnd(lease_hwnd_);
                    const uint64_t period_ms = target_monitor_period_ms(lease_hwnd_);
                    handoff_latch_.arm(now_ms, has_cf, cframe, non_pri, period_ms);
                    ensure_timer();
                    return;
                }
                if (!handoff_latch_.ready(now_ms, has_cf, cframe)) return;
                pending_handoff_finish_ = false;
                handoff_latch_.reset();
                finish_handoff(/*watchdog=*/false);
                if (st_.phase == tlg::Phase::Stock && !pending_rb_.armed) kill_timer();
                return;
            }
        }
        if (st_.phase != tlg::Phase::Stock) {
            if (st_.phase == tlg::Phase::Leased) {
                if (const uint32_t vis_g = live_visibility_gates(); vis_g != 0u) {
                    teardown_on_hidden(vis_g, now_ms);
                } else if (sources_dropped_) {
                    // CSP may repaint only the view it changed; the other one has to be harvested again too.
                    sources_dropped_ = false;
                    if (!st_.body_valid || !st_.ruler_valid) invalidate_views();
                }
            }
            if (st_.phase != tlg::Phase::Stock && lease_started_ && !lease_.valid() && !handoff_.valid()) {
                teardown(/*release_vram=*/false);
            } else if (st_.phase != tlg::Phase::Stock) {
                // Flush any deferred backbuffer once the VBlank window opens (or user paused >= 16 ms).
                if (st_.phase == tlg::Phase::Leased && lease_.mounted() && pending_present_ && renderer_.has_frame()) {
                    flush_pending_present(now_ms, /*check_pace=*/true);
                }
                if (st_.phase != tlg::Phase::Stock) {
                    tlg::LeaseEvent ev{};
                    ev.kind = tlg::EvKind::Tick;
                    ev.now_ms = now_ms;
                    ev.gesture_now = deps_.gesture_now && deps_.gesture_now(deps_.ctx);
                    ev.host_gates = deps_.host_gates ? deps_.host_gates(deps_.ctx) : 0u;
                    const tlg::LeaseAction a = tlg::lease_step(st_, lcfg_, ev);
                    if (a.begin_handoff) {
                        stats_.settles.fetch_add(1, std::memory_order_relaxed);
                        do_begin_handoff(now_ms);
                    }
                    if (a.watchdog) run_watchdog();
                }
            }
        } else if (renderer_.has_frame() || renderer_.has_source(tlg::Renderer::Src::Body) ||
                   renderer_.has_source(tlg::Renderer::Src::Ruler)) {
            if (last_use_ms_ != 0ULL && now_ms > last_use_ms_ && (now_ms - last_use_ms_) >= settings_.idle_release_ms &&
                !pending_rb_.armed) {
                release_vram();
                stats_.idle_releases.fetch_add(1, std::memory_order_relaxed);
            }
        }
        if (st_.phase == tlg::Phase::Stock && !pending_rb_.armed) kill_timer();
    }

    // Body / ruler harvests are no longer trusted (clear caches, theme reload, hot-reload resync, expand / collapse,
    // document switch). Off the UI thread the request waits for the next draw / tick.
    void invalidate_sources() noexcept {
        if (deps_.ui_tid && GetCurrentThreadId() != deps_.ui_tid(deps_.ctx)) {
            pending_invalidate_.store(true, std::memory_order_release);
            return;
        }
        drop_sources();
    }

    const TimelineGpuStats& stats() const noexcept { return stats_; }
    TimelineGpuStats&       stats_mut() noexcept { return stats_; }
    bool holds_vram() const noexcept { return renderer_.vram_bytes() != 0ULL; }
    uint64_t vram_bytes() const noexcept { return renderer_.vram_bytes(); }
    const tlg::ParityProbe& probe() const noexcept { return probe_; }
    CoordModel coord_model() const noexcept { return model_; }

    // ---- test seams (csp_turbo_tests.exe): drive the core without CSP ----
    tlg::LeaseState&        debug_state() noexcept { return st_; }
    tlg::Renderer&          debug_renderer() noexcept { return renderer_; }
    void debug_set_in_render(bool v) noexcept { in_render_.store(v, std::memory_order_release); }
    void debug_set_last_use(uint64_t ms) noexcept { last_use_ms_ = ms; }
    void debug_report_vram() noexcept { report_vram(); }
    const tlg::LiveSample&  debug_last_sample() const noexcept { return last_sample_; }
    void debug_clear_backoff() noexcept { backoff_gate_ = 0u; }
    void debug_mark_registered() noexcept { device_user_ok(); }
    bool debug_coord_should_defer(int64_t qpc_now, bool ext_lim, bool canvas_this_blit) const noexcept {
        return coord_should_defer(qpc_now, ext_lim, canvas_this_blit);
    }
    void debug_seed_handoff_for_test(HWND hwnd, HandoffLease&& hl, const RECT& claim) noexcept {
        inited_ = true;
        lease_hwnd_ = hwnd;
        handoff_ = std::move(hl);
        handoff_claims_ = RectSet8{};
        handoff_claims_.r[0] = claim;
        handoff_claims_.n = 1u;
        n_cover_ = 0u;
        st_.phase = tlg::Phase::Handoff;
        st_.ran_since_handoff = tlg::kRanRuler | tlg::kRanClip;
        lease_started_ = true;
        pending_handoff_finish_ = false;
        handoff_latch_.reset();
    }
    void debug_invoke_resume_for_test() noexcept { do_resume(); }
    bool debug_handoff_valid() const noexcept { return handoff_.valid(); }
    bool debug_lease_valid() const noexcept { return lease_.valid(); }
    static Settings clamp_settings(Settings s) noexcept {
        auto cl = [](uint32_t v, uint32_t lo, uint32_t hi) noexcept { return v < lo ? lo : (v > hi ? hi : v); };
        s.vram_mb = cl(s.vram_mb, 16u, 128u);
        s.settle_ms = cl(s.settle_ms, 40u, 1000u);
        s.parity_every = cl(s.parity_every, 0u, 1000u);
        s.watchdog_ms = cl(s.watchdog_ms, 50u, 2000u);
        s.idle_release_ms = cl(s.idle_release_ms, 5000u, 600000u);
        return s;
    }

private:
    static uint32_t idx(View v) noexcept { return static_cast<uint32_t>(v) & 3u; }
    bool in_cel_switch() const noexcept { return cel_switch_tid_.load(std::memory_order_relaxed) == GetCurrentThreadId(); }

    void drop_sources() noexcept {
        st_.body_valid = false;
        st_.ruler_valid = false;
        sources_dropped_ = (st_.phase != tlg::Phase::Stock);
        // A frame drawn from the old sources and still waiting to be shown is out of date as well.
        pending_present_ = false;
        frame_dirty_     = true;
    }
    tlg::LiveSample take_sample(void* view) const noexcept {
        return deps_.sample ? deps_.sample(deps_.ctx, view) : tlg::csp::sample(helpers_, view);
    }
    bool pull_cache(View which, const void* cache, int32_t& w, int32_t& h) noexcept {
        return deps_.pull ? deps_.pull(deps_.ctx, which, w, h, scratch_) : tlg::csp::harvest_seh(helpers_, cache, w, h, scratch_);
    }

    // A driver that keeps failing here would otherwise be asked again every kBackoffMs for as long as the user
    // scrubs. Session-long, like a ParityProbe demotion, until the user picks GPU again.
    void demote_for_faults(const char* why) noexcept {
        if (st_.demoted) return;
        st_.demoted = true;
        stats_.fault_demotions.fetch_add(1, std::memory_order_relaxed);
        OutputDebugStringA("csp_turbo: Engine 83 demoted the GPU Timeline to Stock for this session: ");
        OutputDebugStringA(why);
        OutputDebugStringA("\n");
    }
    void sync_retry_gen() noexcept {
        const uint32_t gen = GpuHealth::get().retry_gen();
        if (gen == retry_gen_seen_) return;
        retry_gen_seen_ = gen;
        st_.demoted = false;
        probe_.reset_session();
        fail_streak_ = 0u;
        watchdog_streak_ = 0u;
    }

    void on_present_failed(HRESULT hr, uint64_t now) noexcept {
        stats_.present_fails.fetch_add(1, std::memory_order_relaxed);
        if (is_device_lost_hr(hr)) {
            // The presenter behind device_lost reports GpuFault::DeviceLost itself.
            if (deps_.device_lost) deps_.device_lost(deps_.ctx, hr);
            else GpuHealth::get().note(GpuFault::DeviceLost, now);
        } else if (FAILED(hr) && deps_.host) {
            deps_.host->report_hr(hr);
        }
        // Counted before the handoff below: its own flush can fail again and must not reset or outrun the streak.
        // A window another app composes has its own growing backoff in CompositionHost: not the driver's fault.
        if (hr != kDcompErrWindowAlreadyComposed && ++fail_streak_ >= kDemoteAfterFails) demote_for_faults("present failures");
        force_stock_gate(tlg::kGateDevice, now);
    }

    uint32_t live_visibility_gates() const noexcept {
        uint32_t g = deps_.vis_gates ? deps_.vis_gates(deps_.ctx) : 0u;
        if (lease_hwnd_ && helpers_.ok()) {
            const uint32_t wg = tlg::csp::window_gates(lease_hwnd_, deps_.main_hwnd ? deps_.main_hwnd(deps_.ctx) : nullptr);
            g |= (wg & (tlg::kGateHidden | tlg::kGateIconic | tlg::kGateGeometry));
        }
        if (has_sample_ && helpers_.ok()) {
            if (!tlg::csp::view_tree_visible_seh(helpers_, last_sample_.list, last_sample_.ruler, last_sample_.clip)) {
                g |= tlg::kGateHidden;
            }
        }
        return g;
    }

    void teardown_on_hidden(uint32_t gate, uint64_t now) noexcept {
        stats_.last_gates.store(gate, std::memory_order_relaxed);
        backoff_gate_ = gate;
        backoff_ms_ = now ? now : 1ULL;
        const HWND h = lease_hwnd_;
        const RECT rc = last_geom_.ok ? last_geom_.visual : RECT{};
        const bool had_rc = last_geom_.ok;
        teardown(/*release_vram=*/false);
        if (h && IsWindow(h)) {
            InvalidateRect(h, had_rc ? &rc : nullptr, FALSE);
        }
    }

    uint32_t host_gates(HWND hwnd) const noexcept {
        uint32_t g = deps_.host_gates ? deps_.host_gates(deps_.ctx) : 0u;
        if (backoff_gate_ != 0u && tlg::within(GetTickCount64(), backoff_ms_, kBackoffMs)) g |= backoff_gate_;
        if (deps_.sample) return g;
        if (hwnd) g |= tlg::csp::window_gates(hwnd, deps_.main_hwnd ? deps_.main_hwnd(deps_.ctx) : nullptr);
        if (!helpers_.ok()) g |= tlg::kGateGeometry;
        return g;
    }

    void drain_notifies(uint64_t now) noexcept {
        const bool scroll = pending_scroll_.exchange(false, std::memory_order_acq_rel);
        const uint32_t dirty = pending_dirty_.exchange(0u, std::memory_order_acq_rel);
        const bool cel_switch = pending_cel_switch_.exchange(false, std::memory_order_acq_rel);
        if (pending_invalidate_.exchange(false, std::memory_order_acq_rel)) drop_sources();
        if (!scroll && dirty == 0u && !cel_switch) return;
        if (st_.phase != tlg::Phase::Stock && dirty != 0u) {
            stats_.dirty_leased_or.fetch_or(dirty, std::memory_order_relaxed);
            if (dirty & (tlg::kDirtyBody | tlg::kDirtyPlayheadClear)) stats_.inv_dirty.fetch_add(1, std::memory_order_relaxed);
        }
        tlg::LeaseEvent ev{};
        ev.kind = tlg::EvKind::Notify;
        ev.now_ms = now;
        ev.scroll = scroll;
        ev.dirty_mask = dirty;
        ev.cel_switch = cel_switch;
        ev.gesture_now = deps_.gesture_now && deps_.gesture_now(deps_.ctx);
        tlg::lease_step(st_, lcfg_, ev);
    }

    void harvest(View which, void* view) noexcept {
        const tlg::LiveSample s = take_sample(view);
        bool ok = false;
        const void* cache = (which == View::Ruler) ? s.ruler_cache : s.body.cache;
        int32_t w = 0, h = 0;
        DeviceRef d{};
        if (s.valid && cache && pull_cache(which, cache, w, h) &&
            deps_.device && deps_.device(deps_.ctx, d) && d.dev && d.ctx &&
            renderer_.ensure_pipeline(d.dev, d.gen) && device_user_ok()) {
            ok = renderer_.upload_source(d.dev, d.ctx,
                                         which == View::Ruler ? tlg::Renderer::Src::Ruler : tlg::Renderer::Src::Body,
                                         scratch_.data(), w, h, static_cast<uint32_t>(w) * 4u);
            if (ok) {
                (which == View::Ruler ? stats_.harvests_ruler : stats_.harvests_body).fetch_add(1, std::memory_order_relaxed);
                (which == View::Ruler ? stats_.ruler_uploads : stats_.body_uploads).fetch_add(1, std::memory_order_relaxed);
                last_use_ms_ = GetTickCount64();
                frame_dirty_ = true;
            }
        }
        if (!ok) {
            stats_.harvest_drops.fetch_add(1, std::memory_order_relaxed);
            force_stock_gate(tlg::kGateNoSource, GetTickCount64());   // P1-15 / P1-18: drop to Stock, never partial
        }
        if (s.valid) { last_sample_ = s; has_sample_ = true; }
        tlg::LeaseEvent ev{};
        ev.kind = tlg::EvKind::HarvestResult;
        ev.view = which;
        ev.sample = &s;
        ev.harvest_ok = ok;
        tlg::lease_step(st_, lcfg_, ev);
        report_vram();
    }

    // PR 3: harvest the inflated offscreen CSP just built. Always empties the slot afterwards (whatever happened), so
    // the oversized offscreen never survives as CSP's "viewport" cache. false = the caller repaints the viewport.
    bool harvest_overscan(View which, void* view, const tlg::OverscanPlan& plan, const tlg::OverscanInput& in) noexcept {
        const tlg::LiveSample s = tlg::csp::sample(helpers_, view);
        const bool ruler = (which == View::Ruler);
        const void* cache = ruler ? s.ruler_cache : s.body.cache;
        const int32_t cw = ruler ? s.ruler_cw : s.body.cw, ch = ruler ? s.ruler_ch : s.body.ch;
        const int32_t sx = ruler ? s.ruler_key.sx : s.body.sx, sy = ruler ? 0 : s.body.sy;
        tlg::OverscanRegion region{};
        const bool same_scroll = s.valid && sx == in.sx && (ruler || sy == in.sy);
        const bool dims_ok = same_scroll && cache && tlg::region_from_harvest(plan, in, cw, ch, region);
        bool ok = false;
        int32_t w = 0, h = 0;
        DeviceRef d{};
        if (dims_ok && tlg::csp::harvest_seh(helpers_, cache, w, h, scratch_) && w == cw && h == ch &&
            deps_.device && deps_.device(deps_.ctx, d) && d.dev && d.ctx &&
            renderer_.ensure_pipeline(d.dev, d.gen) && device_user_ok()) {
            ok = renderer_.upload_source(d.dev, d.ctx, ruler ? tlg::Renderer::Src::Ruler : tlg::Renderer::Src::Body,
                                         scratch_.data(), w, h, static_cast<uint32_t>(w) * 4u);
        }
        const bool cleared = cache && tlg::csp::clear_slot_seh(helpers_, view, tlg::csp::slot_spec(which).off_slot);
        tlg::LiveSample after = s;
        if (cleared) {               // the slot is empty now: never keep the released pointer in last_sample_
            stats_.ov_slot_clears.fetch_add(1, std::memory_order_relaxed);
            if (ruler) { after.ruler_cache = nullptr; after.ruler_cw = after.ruler_ch = 0; }
            else       { after.body.cache = nullptr; after.body.cw = after.body.ch = 0; }
        }
        if (after.valid) { last_sample_ = after; has_sample_ = true; }
        if (same_scroll && cache && !dims_ok) {
            // Unexpected device dims for this DPI: viewport-only harvests for this view from now on (Engine 80 rule).
            st_.ov_disabled |= tlg::view_bit(which);
            stats_.ov_mismatch.fetch_add(1, std::memory_order_relaxed);
        }
        if (!ok) return false;
        (ruler ? stats_.harvests_ruler : stats_.harvests_body).fetch_add(1, std::memory_order_relaxed);
        (ruler ? stats_.ruler_uploads : stats_.body_uploads).fetch_add(1, std::memory_order_relaxed);
        stats_.ov_harvests.fetch_add(1, std::memory_order_relaxed);
        last_use_ms_ = GetTickCount64();
        frame_dirty_ = true;
        tlg::LeaseEvent ev{};
        ev.kind = tlg::EvKind::HarvestResult;
        ev.view = which;
        ev.sample = &after;
        ev.harvest_ok = true;
        ev.region = &region;
        ev.cleared_slot = cleared;
        tlg::lease_step(st_, lcfg_, ev);
        report_vram();
        return true;
    }

    bool device_user_ok() noexcept {
        if (!registered_ && deps_.host) {
            deps_.host->register_device_user(CompositionDeviceUser::Engine83);
            registered_ = true;
        }
        return true;
    }

    // Sources may have been harvested while the lease was pending; once both exist, fix the coordinate model from the
    // VIEWPORT extents (PR 3: an overscan source is larger than the view; its viewport window is what CSP would cache).
    bool resolve_model(const tlg::SrcWindow& rwin, const tlg::SrcWindow& bwin) noexcept {
        if (!has_sample_) return false;
        const CoordModel m = tlg::detect_coord_model(last_sample_.rects.ruler, rwin.vp_w, rwin.vp_h, last_sample_.rects.clip,
                                                     bwin.vp_w, bwin.vp_h, last_sample_.dpi);
        model_ = m;
        g_tlg_view_coord_model.store(static_cast<uint8_t>(m), std::memory_order_release);
        stats_.coord_model.store(static_cast<uint32_t>(m), std::memory_order_relaxed);
        return m != CoordModel::Unknown;
    }

    bool render_and_present(uint64_t now, bool from_overlay) noexcept {
        if (!has_sample_ || !st_.body_valid || !st_.ruler_valid) return false;
        // Verify BOTH harvested sources cover the live scroll/zoom state before rendering: never clamp a lagging
        // view's sample window to its old overscan edge and present a sheared Ruler-vs-Body frame!
        const bool ruler_fresh = last_sample_.ruler_key.matches_harvested(st_.ruler_key, st_.ruler_ov);
        const bool body_fresh  = last_sample_.body.matches_harvested(st_.body_key, st_.body_ov) &&
                                 st_.body_key.cache != nullptr;
        if (!ruler_fresh || !body_fresh) {
            if (!ruler_fresh) tlg::csp::invalidate_view_seh(helpers_, last_sample_.ruler);
            if (!body_fresh)  tlg::csp::invalidate_view_seh(helpers_, last_sample_.clip);
            return !from_overlay && lease_.mounted();
        }
        int32_t rcw = 0, rch = 0, bcw = 0, bch = 0;
        renderer_.source_dims(tlg::Renderer::Src::Ruler, rcw, rch);
        renderer_.source_dims(tlg::Renderer::Src::Body, bcw, bch);
        // PR 3: sample windows inside the (possibly overscan) sources for the live scroll position.
        const tlg::SrcWindow rwin = source_window(st_.ruler_ov, rcw, rch, last_sample_.ruler_key.sx, 0, last_sample_.dpi, true);
        const tlg::SrcWindow bwin = source_window(st_.body_ov, bcw, bch, last_sample_.body.sx, last_sample_.body.sy,
                                                  last_sample_.dpi, false);
        if (!resolve_model(rwin, bwin)) { force_stock_gate(tlg::kGateNoSource, now); return false; }
        const tlg::Geometry g = tlg::build_geometry(last_sample_, model_);
        if (!g.ok) { force_stock_gate(tlg::kGateGeometry, now); return false; }
        const int32_t vw = g.visual.right - g.visual.left, vh = g.visual.bottom - g.visual.top;
        if (!tlg::vram_plan_fits(tlg::vram_plan_bytes(vw, vh, bcw, bch, rcw, rch), settings_.vram_mb)) {
            stats_.budget_refusals.fetch_add(1, std::memory_order_relaxed);
            force_stock_gate(tlg::kGateVram, now);
            return false;
        }
        tlg::TempLoopPrims loop{};
        if (deps_.temp_loop) {
            deps_.temp_loop(deps_.ctx, g.ruler_dev, last_sample_.ruler_key.fw, last_sample_.ruler_key.sx, g.s, loop);
        }
        const tlg::PlayheadPrims ph = tlg::playhead_prims(last_sample_.cursor, last_sample_.ruler_key,
                                                          last_sample_.rects.ruler, g.ruler_dev, g.s, model_);
        tlg::FrameDesc f = tlg::lower_frame(g, ph, loop, rcw, rch, bcw, bch, tlg::csp::theme_clear_rgb(helpers_));
        f.ruler_win = rwin;
        f.body_win = bwin;
        const tlg::PresentKey key{ g, last_sample_.cursor, last_sample_.ruler_key.sx, last_sample_.body.sx,
                                   last_sample_.body.sy, last_sample_.body.fw, rwin, bwin };
        const bool same = !frame_dirty_ && !pending_present_ && presented_ && key == last_key_ && prims_equal(loop, last_loop_);
        if (same && lease_.mounted()) return true;
        DeviceRef d{};
        if (!deps_.device || !deps_.device(deps_.ctx, d) || !d.dev || !d.ctx) { force_stock_gate(tlg::kGateDevice, now); return false; }
        if (renderer_.device_gen() != d.gen) {
            // Device generation moved under us: every resource (incl. harvested sources) is gone; re-harvest.
            renderer_.check_gen(d.gen);
            stats_.device_rebuilds.fetch_add(1, std::memory_order_relaxed);
            st_.body_valid = st_.ruler_valid = false;
            lease_.reset();
            lease_started_ = false;
            pending_present_ = false;
            return false;
        }
        LARGE_INTEGER t0{}, t_c{}, t_p{}, t1{};
        QueryPerformanceCounter(&t0);
        in_render_.store(true, std::memory_order_release);
        IDXGISwapChain1* const prev_sc = renderer_.swap_chain();
        HRESULT hr = S_OK;
        bool ok = renderer_.ensure_pipeline(d.dev, d.gen) && renderer_.ensure_frame(d.dev, vw, vh, /*want_swapchain=*/true) &&
                  renderer_.render(d.ctx, f);
        if (ok) {
            hr = renderer_.copy_to_backbuffer(d.ctx);
            ok = SUCCEEDED(hr);
        }
        const bool sc_changed = (renderer_.swap_chain() != prev_sc);
        QueryPerformanceCounter(&t_c);
        bool reshaped = false;
        if (ok) {
            if (!lease_.valid() || sc_changed) {
                RECT claims[8]{};
                for (uint8_t i = 0; i < g.claims.n; ++i) claims[i] = g.claims.r[i];
                HRESULT ahr = S_OK;
                lease_ = deps_.host->acquire(lease_hwnd_, CompositionLayer::Timeline, d.dev, d.gen, renderer_.swap_chain(),
                                             g.visual, claims, g.claims.n, &ahr, &TimelineGpu::host_invalidate_cb, this);
                lease_started_ = lease_.valid();
                ok = lease_started_;
                if (!ok) hr = FAILED(ahr) ? ahr : E_FAIL;
                reshaped = ok;
            } else if (!(g == last_geom_)) {
                RECT claims[8]{};
                for (uint8_t i = 0; i < g.claims.n; ++i) claims[i] = g.claims.r[i];
                if (const HRESULT rhr = lease_.reshape(g.visual, claims, g.claims.n); FAILED(rhr)) {
                    hr = rhr;       // the layer is still at its old place: never show this frame there
                    ok = false;
                }
                reshaped = ok;
            }
        }
        bool busy_skip = false;
        if (ok) {
            // Once mounted (and not reshaping), avoid calling Present1 inside a known DWM/VBlank blocking window
            // (e.g. a maximized window whose frame overlaps a 60Hz secondary monitor). With an external Present1
            // limiter loaded, the self-calibrated DWM period is never learned (the limiter distorts it); instead the
            // shared CompositionHost coordinator defers this present whenever the Canvas presents on this blit or any
            // layer presented < one limiter slot ago, so the limiter never sleeps 16.7 ms inside our Present1.
            const bool allow_skip = lease_.mounted() && !reshaped;
            const bool ext_lim = external_limiter_on();
            if (pace_period_us_ > 0ULL && (ext_lim || (now > last_pace_cal_ms_ && (now - last_pace_cal_ms_) > 15000ULL))) {
                pace_period_us_ = 0ULL;
            }
            const uint64_t since_prev_us = (last_present_qpc_ > 0) ? qpc_elapsed_us(last_present_qpc_, t_c.QuadPart) : UINT64_MAX;
            const bool coord_defer = allow_skip && coord_should_defer(t_c.QuadPart, ext_lim, canvas_this_blit_);
            if (allow_skip && (coord_defer || (pace_period_us_ > 0ULL && since_prev_us + 250ULL < pace_period_us_))) {
                busy_skip = true;
                if (coord_defer) note_coord_defer(t_c.QuadPart);
                QueryPerformanceCounter(&t_p);
            } else {
                hr = renderer_.present(allow_skip);
                QueryPerformanceCounter(&t_p);
                if (hr == DXGI_ERROR_WAS_STILL_DRAWING && allow_skip) {
                    busy_skip = true;
                } else {
                    if (SUCCEEDED(hr)) hr = lease_.present();   // first present mounts + Commit (I1); claims grow after it
                    ok = SUCCEEDED(hr);
                }
            }
        } else {
            QueryPerformanceCounter(&t_p);
        }
        in_render_.store(false, std::memory_order_release);
        QueryPerformanceCounter(&t1);
        if (!ok) {
            // A removed device fails the resource calls above without saying why: ask it.
            if (!is_device_lost_hr(hr)) {
                const HRESULT removed = d.dev->GetDeviceRemovedReason();
                if (FAILED(removed)) hr = removed;
            }
            pending_present_ = false; // the back buffer now holds this frame: the hand-over must not show it at the old place
            on_present_failed(hr, now);
            return false;
        }
        const uint64_t us = qpc_elapsed_us(t0.QuadPart, t1.QuadPart);
        const uint64_t us_p = qpc_elapsed_us(t_c.QuadPart, t_p.QuadPart);
        stats_.present_us_last.store(us, std::memory_order_relaxed);
        if (us > stats_.present_us_max.load(std::memory_order_relaxed)) stats_.present_us_max.store(us, std::memory_order_relaxed);
        if (busy_skip) {
            stats_.present_busy_skips.fetch_add(1, std::memory_order_relaxed);
            pending_present_ = true;
            pending_key_ = key;
            pending_geom_ = g;
            pending_cursor_ = last_sample_.cursor;
            pending_loop_ = loop;
            pending_frame_ = f;
            frame_dirty_ = true;
        } else {
            // Self-calibrate the DWM retirement period if Present1 blocked (> 2.5 ms) waiting on VBlank
            // (skipped when an external frame limiter is active, which otherwise locks us below display rate).
            const bool ext_lim = external_limiter_on();
            if (!ext_lim && us_p > 2500ULL && last_present_qpc_ > 0) {
                const uint64_t period = qpc_elapsed_us(last_present_qpc_, t_p.QuadPart);
                if (period >= 5000ULL && period <= 25000ULL) {
                    pace_period_us_ = period;
                    last_pace_cal_ms_ = now;
                }
            }
            last_present_qpc_ = t_p.QuadPart;
            note_presented(t_p.QuadPart);
            stats_.presents.fetch_add(1, std::memory_order_relaxed);
            if (tlg::within(now, st_.last_scroll_ms, lcfg_.settle_ms) || last_sample_.pan_drag) {
                stats_.pan_presents.fetch_add(1, std::memory_order_relaxed);
            }
            pending_present_ = false;
            presented_ = true;
            fail_streak_ = 0u;
            last_key_ = key;
            last_geom_ = g;
            last_cursor_ = last_sample_.cursor;
            last_loop_ = loop;
            last_frame_ = f;
            frame_dirty_ = false;
        }
        last_use_ms_ = now;
        (void)from_overlay;
        report_vram();
        return true;
    }

    // The region's sample window, or the whole source when the region does not describe the uploaded texture.
    static tlg::SrcWindow source_window(const tlg::OverscanRegion& r, int32_t cw, int32_t ch, int32_t sx, int32_t sy,
                                        DpiScale s, bool is_ruler) noexcept {
        if (r.src_cw != cw || r.src_ch != ch || r.vp_cw <= 0 || r.vp_ch <= 0) return tlg::SrcWindow{ 0, 0, cw, ch };
        return tlg::src_window(r, sx, sy, s, is_ruler);
    }

    static bool prims_equal(const TempLoopPrims& a, const TempLoopPrims& b) noexcept {
        if (a.n != b.n || !comp_rect_equal(a.clip, b.clip)) return false;
        for (uint8_t i = 0; i < a.n; ++i) {
            if (!comp_rect_equal(a.p[i].rc, b.p[i].rc) || a.p[i].col != b.p[i].col) return false;
        }
        return true;
    }

    // Any source / budget / device / geometry refusal backs off for kBackoffMs so a failing lease never re-arms (and
    // re-harvests) on every frame of a continuing gesture.
    void force_stock_gate(uint32_t gate, uint64_t now) noexcept {
        stats_.last_gates.store(gate, std::memory_order_relaxed);
        backoff_gate_ = gate;
        backoff_ms_ = now ? now : 1ULL;
        if (st_.phase == tlg::Phase::Leased) {
            st_.phase = tlg::Phase::Handoff;
            st_.handoff_start_ms = now;
            st_.ran_since_handoff = 0u;
            do_begin_handoff(now);
        }
    }

    // P0-4 (a): CSP's own view invalidation, so the next paint re-runs the skipped Draws.
    void invalidate_views() noexcept {
        if (!has_sample_ || loader_lock_ || dying_hwnd_ || !lease_hwnd_ || !IsWindow(lease_hwnd_)) return;
        tlg::csp::invalidate_view_seh(helpers_, last_sample_.ruler);
        tlg::csp::invalidate_view_seh(helpers_, last_sample_.clip);
        tlg::csp::invalidate_view_seh(helpers_, last_sample_.title);
    }

    static void host_invalidate_cb(void* ctx, HWND hwnd, const RECT& rc) {
        auto* self = static_cast<TimelineGpu*>(ctx);
        if (!self || self->loader_lock_ || self->dying_hwnd_) return;
        self->invalidate_views();
        if (hwnd && IsWindow(hwnd)) InvalidateRect(hwnd, &rc, FALSE);
    }

    void flush_pending_present(uint64_t now_ms, bool check_pace) noexcept {
        if (!pending_present_ || !lease_.mounted() || !renderer_.has_frame()) return;
        if (check_pace) {
            LARGE_INTEGER now_q{}; QueryPerformanceCounter(&now_q);
            if (pace_period_us_ > 0ULL) {
                const uint64_t el_us = qpc_elapsed_us(last_present_qpc_, now_q.QuadPart);
                if (el_us + 1500ULL < pace_period_us_) return;
            }
            // External limiter: flush only on a quiet interval (>= one limiter slot since ANY Present1), or once
            // the deferred frame hit the starvation bound.
            if (coord_should_defer(now_q.QuadPart, external_limiter_on(), /*canvas_this_blit=*/false)) {
                stats_.present_coord_defers.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        in_render_.store(true, std::memory_order_release);
        const HRESULT phr = renderer_.present(/*allow_skip=*/true);
        in_render_.store(false, std::memory_order_release);
        if (SUCCEEDED(phr)) {
            LARGE_INTEGER done_q{}; QueryPerformanceCounter(&done_q);
            last_present_qpc_ = done_q.QuadPart;
            note_presented(done_q.QuadPart);
            pending_present_ = false;
            frame_dirty_ = false;
            presented_ = true;
            fail_streak_ = 0u;
            last_key_ = pending_key_;
            last_geom_ = pending_geom_;
            last_cursor_ = pending_cursor_;
            last_loop_ = pending_loop_;
            last_frame_ = pending_frame_;
            last_use_ms_ = now_ms;
            stats_.presents.fetch_add(1, std::memory_order_relaxed);
            if (tlg::within(now_ms, st_.last_scroll_ms, lcfg_.settle_ms) || last_sample_.pan_drag) {
                stats_.pan_presents.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (phr != DXGI_ERROR_WAS_STILL_DRAWING) {
            pending_present_ = false;   // the handoff below would flush the same frame into the same failure
            on_present_failed(phr, now_ms);
        }
    }

    void do_begin_handoff(uint64_t now) noexcept {
        pending_handoff_finish_ = false;
        handoff_latch_.reset();
        if (pending_present_ && lease_.mounted() && renderer_.has_frame()) {
            flush_pending_present(now, /*check_pace=*/false);
        }
        pending_present_ = false;
        handoff_claims_ = lease_.valid() ? lease_.claims() : RectSet8{};
        n_cover_ = 0u;
        if (lease_.valid()) {
            handoff_ = std::move(lease_).begin_handoff();   // I2: claims cleared, visual stays mounted
        }
        invalidate_views();
        handoff_start_ms_ = now;
        ensure_timer();
        if (!handoff_.valid()) {
            // Nothing mounted yet: nothing to hand off.
            st_.phase = tlg::Phase::Stock;
            lease_started_ = false;
        }
    }

    void do_resume() noexcept {
        pending_handoff_finish_ = false;
        handoff_latch_.reset();
        if (handoff_.valid()) {
            lease_ = std::move(handoff_).resume();
            stats_.handoff_resumes.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void finish_handoff(bool watchdog) noexcept {
        pending_handoff_finish_ = false;
        handoff_latch_.reset();
        if (handoff_.valid()) std::move(handoff_).finish();   // GdiFlush + unmount + Commit, never DwmFlush (P1-12)
        if (lease_.valid()) lease_.release();
        lease_started_ = false;
        presented_ = false;
        pending_present_ = false;
        sources_dropped_ = false;
        st_.phase = tlg::Phase::Stock;
        stats_.handoff_finishes.fetch_add(1, std::memory_order_relaxed);
        if (watchdog) stats_.watchdog_fires.fetch_add(1, std::memory_order_relaxed);
        else watchdog_streak_ = 0u;
        if (ID3D11Device* dev = renderer_.held_device()) { trim(dev); dev->Release(); }   // P1-16: Trim() on unmount
    }

    void run_watchdog() noexcept {
        invalidate_views();
        HWND h = lease_hwnd_;
        if (h && IsWindow(h)) {
            const RECT rc = handoff_claims_.n ? bounds_of(handoff_claims_) : RECT{};
            RedrawWindow(h, handoff_claims_.n ? &rc : nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
        if (st_.phase != tlg::Phase::Stock || handoff_.valid()) finish_handoff(/*watchdog=*/true);
        else stats_.watchdog_fires.fetch_add(1, std::memory_order_relaxed);
        st_.phase = tlg::Phase::Stock;
        if (++watchdog_streak_ >= kDemoteAfterWatchdogs) demote_for_faults("handoffs that never settled");
    }

    static RECT bounds_of(const RectSet8& s) noexcept {
        RECT b = s.r[0];
        for (uint8_t i = 1; i < s.n; ++i) {
            b.left = (std::min)(b.left, s.r[i].left);   b.top = (std::min)(b.top, s.r[i].top);
            b.right = (std::max)(b.right, s.r[i].right); b.bottom = (std::max)(b.bottom, s.r[i].bottom);
        }
        return b;
    }

    void teardown(bool release_vram_now) noexcept {
        pending_handoff_finish_ = false;
        handoff_latch_.reset();
        const bool had = lease_.valid() || handoff_.valid();
        if (had) invalidate_views();
        if (handoff_.valid()) { HandoffLease h = std::move(handoff_); }   // teardown dtor: invalidate cb + unmount + Commit
        if (lease_.valid()) lease_.reset();
        lease_started_ = false;
        presented_ = false;
        pending_present_ = false;
        sources_dropped_ = false;
        st_.phase = tlg::Phase::Stock;
        st_.body_valid = st_.ruler_valid = false;
        pending_rb_.armed = false;
        if (had) stats_.teardowns.fetch_add(1, std::memory_order_relaxed);
        if (release_vram_now) release_vram();
    }

    void release_vram() noexcept {
        ID3D11Device* dev = renderer_.held_device();   // grabbed before the release; never creates a device
        renderer_.release_all();
        pace_period_us_ = 0ULL;
        last_present_qpc_ = 0;
        scratch_.clear(); scratch_.shrink_to_fit();
        cpu_rows_.clear(); cpu_rows_.shrink_to_fit();
        gpu_rows_.clear(); gpu_rows_.shrink_to_fit();
        if (dev) { trim(dev); dev->Release(); }
        if (registered_ && deps_.host) {
            deps_.host->unregister_device_user(CompositionDeviceUser::Engine83);
            registered_ = false;
        }
        report_vram();
        last_use_ms_ = 0ULL;
    }

    static void trim(ID3D11Device* dev) noexcept {
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        if (ctx) { ctx->Flush(); ctx->Release(); }   // deferred destructions reach the driver before Trim
        IDXGIDevice3* d3 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice3), reinterpret_cast<void**>(&d3))) && d3) {
            d3->Trim();
            d3->Release();
        }
    }

    void report_vram() noexcept {
        const uint64_t b = renderer_.vram_bytes();
        stats_.vram_bytes.store(b, std::memory_order_relaxed);
        if (deps_.report_vram) deps_.report_vram(deps_.ctx, b);
    }

    void ensure_timer() noexcept {
        if (timer_id_ != 0u || !deps_.timer_proc) return;
        // 16ms heartbeat while leased so deferred non-blocking presents flush within one VBlank on pause.
        timer_id_ = SetTimer(nullptr, 0u, 16u, deps_.timer_proc);
    }
    void kill_timer() noexcept {
        if (timer_id_ != 0u) { KillTimer(nullptr, timer_id_); timer_id_ = 0u; }
    }

    // ---- ParityProbe (P1-3) ----
    void maybe_probe(const WindowBlit& b) noexcept {
        if (!probe_.due() || !presented_ || !b.backing || !has_sample_) return;
        stats_.parity_checks.fetch_add(1, std::memory_order_relaxed);
        // Same state: the settle paint's sample vs the presented frame's inputs.
        const tlg::Geometry g = tlg::build_geometry(last_sample_, model_);
        probe_same_state_ = g.ok && g == last_geom_ && last_sample_.cursor.frame == last_cursor_.frame &&
                            last_sample_.cursor.indicator_mode == last_cursor_.indicator_mode &&
                            last_sample_.ruler_key.sx == last_key_.ruler_sx && last_sample_.body.sx == last_key_.body_sx &&
                            last_sample_.body.sy == last_key_.body_sy && last_sample_.body.fw == last_key_.fw;
        probe_integer_dpi_ = last_sample_.dpi.is_integer();
        if (!probe_same_state_) return;
        const RECT bounds = g.claim_bounds;
        int32_t rows[tlg::kParityRows]{};
        const uint32_t n = tlg::parity_rows(bounds, rows, tlg::kParityRows);
        if (n == 0u) return;
        // CPU side: the window backing (opaque) at the claim bounds' columns.
        const int32_t x0 = bounds.left + b.src_off.x, x1 = bounds.right + b.src_off.x;
        int32_t src_rows[tlg::kParityRows]{};
        for (uint32_t i = 0; i < n; ++i) src_rows[i] = rows[i] + b.src_off.y;
        if (!tlg::csp::read_backing_rows_seh(helpers_, b.backing, x0, x1, src_rows, n, cpu_rows_)) return;
        // GPU side: same rows of the Compose RT (visual-local), mapped asynchronously.
        int32_t vrows[tlg::kParityRows]{};
        for (uint32_t i = 0; i < n; ++i) vrows[i] = rows[i] - last_geom_.visual.top;
        DeviceRef d{};
        if (!deps_.device || !deps_.device(deps_.ctx, d) || !renderer_.begin_readback(d.dev, d.ctx, vrows, n)) return;
        probe_rows_ = n;
        probe_x0_ = bounds.left - last_geom_.visual.left;
        probe_w_ = bounds.right - bounds.left;
        probe_bounds_ = bounds;
        probe_rows_y_.assign(rows, rows + n);
        pending_rb_.armed = true;
        pending_rb_.attempts = 0u;
        ensure_timer();
        poll_probe();
    }

    void poll_probe() noexcept {
        if (!pending_rb_.armed) return;
        DeviceRef d{};
        if (!deps_.device || !deps_.device(deps_.ctx, d) || !d.ctx) { pending_rb_.armed = false; return; }
        const tlg::ReadbackPoll r = pending_rb_.poll([&]() noexcept { return renderer_.try_map_readback(d.ctx, gpu_rows_); });
        if (r == tlg::ReadbackPoll::Pending) { stats_.parity_retries.fetch_add(1, std::memory_order_relaxed); return; }
        if (r != tlg::ReadbackPoll::Ready) return;
        // Compose rows are the full visual width; slice the claim-bounds columns and build the mask: pixels outside
        // the claims and the Temp Loop primitives (drawn on the HDC, absent from the backing) are ignored.
        const uint32_t n = probe_rows_;
        const int32_t w = probe_w_;
        const int32_t vw = renderer_.width();
        std::vector<uint8_t> gpu(static_cast<size_t>(w) * n * 4u), mask(static_cast<size_t>(w) * n, 0u);
        for (uint32_t i = 0; i < n; ++i) {
            if (static_cast<size_t>(i + 1u) * vw * 4u > gpu_rows_.size()) return;
            std::memcpy(gpu.data() + static_cast<size_t>(i) * w * 4u,
                        gpu_rows_.data() + (static_cast<size_t>(i) * vw + probe_x0_) * 4u, static_cast<size_t>(w) * 4u);
            const int32_t y = probe_rows_y_[i];
            for (int32_t x = 0; x < w; ++x) {
                const int32_t cx = probe_bounds_.left + x;
                bool in_claim = false;
                for (uint8_t k = 0; k < last_geom_.claims.n && !in_claim; ++k) {
                    const RECT& c = last_geom_.claims.r[k];
                    in_claim = cx >= c.left && cx < c.right && y >= c.top && y < c.bottom;
                }
                bool in_loop = false;
                for (uint8_t k = 0; k < last_loop_.n && !in_loop; ++k) {
                    const RECT& c = last_loop_.p[k].rc;
                    in_loop = cx >= c.left && cx < c.right && y >= c.top && y < c.bottom;
                }
                mask[static_cast<size_t>(i) * w + x] = (!in_claim || in_loop) ? 1u : 0u;
            }
        }
        if (cpu_rows_.size() < gpu.size()) return;
        const tlg::ParityVerdict v = tlg::ParityProbe::compare(cpu_rows_.data(), gpu.data(), mask.data(), static_cast<uint32_t>(w) * n);
        stats_.parity_mismatch_px.store(v.mismatch_px, std::memory_order_relaxed);
        if (v.gross) stats_.parity_gross.fetch_add(1, std::memory_order_relaxed);
        if (probe_.record(v, probe_same_state_, probe_integer_dpi_)) {
            stats_.parity_demotions.fetch_add(1, std::memory_order_relaxed);
            st_.demoted = true;
            OutputDebugStringA("csp_turbo: Engine 83 ParityProbe demoted the GPU Timeline to Stock for this session\n");
        }
    }

    static int64_t qpc_freq() noexcept {
        static const int64_t s_freq = [] { LARGE_INTEGER f{}; QueryPerformanceFrequency(&f); return f.QuadPart > 0 ? f.QuadPart : 10000000LL; }();
        return s_freq;
    }
    static uint64_t qpc_elapsed_us(int64_t a, int64_t b) noexcept {
        if (a <= 0 || b <= a) return 0ULL;
        return static_cast<uint64_t>(((b - a) * 1000000LL) / qpc_freq());
    }

    // ---- Cross-engine present coordination (external Present1 limiter, CompositionHost::pace_layer_present) ----
    bool external_limiter_on() const noexcept { return deps_.external_limiter && deps_.external_limiter(deps_.ctx); }
    bool coord_should_defer(int64_t qpc_now, bool ext_lim, bool canvas_this_blit) const noexcept {
        if (!ext_lim || !deps_.host || qpc_now <= 0) return false;
        return deps_.host->should_pace_layer_present(CompositionLayer::Timeline, static_cast<uint64_t>(qpc_now),
                                                     static_cast<uint64_t>(qpc_freq()), ext_lim, canvas_this_blit,
                                                     pending_present_ ? coord_defer_since_qpc_ : 0ULL);
    }
    void note_coord_defer(int64_t qpc_now) noexcept {
        if (!pending_present_ || coord_defer_since_qpc_ == 0ULL) coord_defer_since_qpc_ = static_cast<uint64_t>(qpc_now);
        stats_.present_coord_defers.fetch_add(1, std::memory_order_relaxed);
    }
    void note_presented(int64_t qpc_done) noexcept {
        if (coord_defer_since_qpc_ != 0ULL && qpc_done > 0 &&
            comp_qpc_elapsed_us(coord_defer_since_qpc_, static_cast<uint64_t>(qpc_done), static_cast<uint64_t>(qpc_freq())) >= kExtLimStarveUs) {
            stats_.present_coord_starved.fetch_add(1, std::memory_order_relaxed);
        }
        coord_defer_since_qpc_ = 0ULL;
        if (deps_.host && qpc_done > 0) deps_.host->record_present_qpc(static_cast<uint64_t>(qpc_done), CompositionLayer::Timeline);
    }

    static constexpr uint32_t kBackoffMs = 1500u;
    static constexpr uint32_t kDemoteAfterFails     = 3u;   // present failures in a row
    static constexpr uint32_t kDemoteAfterWatchdogs = 5u;   // watchdog fires without a clean settle between them

    Deps              deps_{};
    tlg::csp::Helpers helpers_{};
    uint32_t          backoff_gate_ = 0u;
    uint64_t          backoff_ms_ = 0ULL;
    Settings          settings_{};
    tlg::LeaseConfig  lcfg_{};
    tlg::LeaseState   st_{};
    tlg::Renderer     renderer_{};
    TimelineGpuStats  stats_{};
    tlg::ParityProbe  probe_{};
    tlg::PendingReadback pending_rb_{};
    VisualLease       lease_{};
    HandoffLease      handoff_{};
    RectSet8          handoff_claims_{};
    RECT              cover_[8]{};
    uint32_t          n_cover_ = 0u;
    tlg::LiveSample   last_sample_{};
    bool              has_sample_ = false;
    tlg::Geometry     last_geom_{};
    tlg::Cursor       last_cursor_{};
    TempLoopPrims     last_loop_{};
    tlg::FrameDesc    last_frame_{};
    tlg::PresentKey   last_key_{};
    tlg::PresentKey   pending_key_{};
    tlg::Geometry     pending_geom_{};
    tlg::Cursor       pending_cursor_{};
    TempLoopPrims     pending_loop_{};
    tlg::FrameDesc    pending_frame_{};
    CoordModel        model_ = CoordModel::Unknown;
    HWND              lease_hwnd_ = nullptr;
    const void*       lease_ruler_ = nullptr;          // the views the running lease belongs to (identity only)
    const void*       lease_clip_ = nullptr;
    bool              sources_dropped_ = false;        // invalidate_sources() during a lease: repaint both views once
    uint32_t          fail_streak_ = 0u, watchdog_streak_ = 0u, retry_gen_seen_ = 0u;
    bool              lease_started_ = false;
    bool              presented_ = false;
    bool              pending_present_ = false;
    bool              pending_handoff_finish_ = false;
    SettleLatchGate   handoff_latch_{};
    bool              frame_dirty_ = true;
    bool              paint_skipped_ = false;
    bool              registered_ = false;
    bool              inited_ = false;
    bool              loader_lock_ = false;
    bool              dying_hwnd_ = false;
    bool              pending_harvest_[4]{};
    tlg::OverscanPlan pending_plan_[4]{};
    tlg::OverscanInput pending_in_[4]{};
    bool              probe_same_state_ = false;
    bool              probe_integer_dpi_ = true;
    uint32_t          probe_rows_ = 0u;
    int32_t           probe_x0_ = 0, probe_w_ = 0;
    RECT              probe_bounds_{};
    std::vector<int32_t> probe_rows_y_;
    uint64_t          handoff_start_ms_ = 0ULL;
    uint64_t          last_use_ms_ = 0ULL;
    int64_t           last_present_qpc_ = 0;
    uint64_t          pace_period_us_ = 0ULL;
    uint64_t          last_pace_cal_ms_ = 0ULL;
    uint64_t          coord_defer_since_qpc_ = 0ULL;   // first coordinator deferral of the pending frame (0 = none)
    bool              canvas_this_blit_ = false;       // on_window_blit: Engine 82 presents later in this blit
    UINT_PTR          timer_id_ = 0u;
    std::vector<uint8_t> scratch_, cpu_rows_, gpu_rows_;
    std::atomic<bool>     pending_scroll_{false};
    std::atomic<uint32_t> pending_dirty_{0u};
    std::atomic<bool>     pending_host_{false};
    std::atomic<bool>     in_render_{false};
    std::atomic<bool>     pending_cel_switch_{false};
    std::atomic<bool>     pending_invalidate_{false};
    std::atomic<DWORD>    cel_switch_tid_{0u};
};

} // namespace csp_turbo
