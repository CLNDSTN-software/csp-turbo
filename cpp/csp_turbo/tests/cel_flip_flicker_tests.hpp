#pragma once

// ============================================================================
// Cel-Flip Flicker & Scrub-Delay Regression Suite (F1-F9)
//
// Deterministic, popup-free unit + headless WARP/CompositionHost tests covering:
//   F1: WM_KEYDOWN / WM_NULL settle-detach deferral & cancel on Scrub re-arm
//   F2: Clipped GetClipBox() settle-blit coverage guard
//   F3: Multi-rect PWWindow::OnPaint re-entry PlaybackLease preservation
//   F4: 750ms keyboard cel-flip sustain tail (kScrubFlipTailMs)
//   F5: Non-settle detach / Present1 E_FAIL routing through window_invalidate_fn_
//   F6: kDirtyActiveCelSync cel-switch invalidation bitmask & tile_seq key mix
//   F7: Light Table (!snap_ok) single-pass fallback settle during active Scrub burst
//   F8: SettlePaint partial-rect no-spin / no-clock-reset rate-limited invalidation
//   F9: Fallback postpone-vs-flush & input-message sync timeout gating
// ============================================================================

#include "../src/gpu_playback_renderer.hpp"
#include "../src/d3d11_flip_presenter.hpp"
#include "../src/composition_host.hpp"
#include "../src/timeline_gpu/timeline_gpu.hpp"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace cel_flip_flicker_tests {

using namespace csp_turbo;

struct HeadlessCompBackend final : public ICompositionBackend {
    uintptr_t next_id = 0x400;
    int create_target_calls  = 0;
    int release_target_calls = 0;

    HRESULT create_device(IUnknown*) noexcept override { return S_OK; }
    void release_device() noexcept override {}
    HRESULT create_target(HWND, void** out) noexcept override {
        ++create_target_calls;
        *out = reinterpret_cast<void*>(next_id++);
        return S_OK;
    }
    void release_target(void*) noexcept override { ++release_target_calls; }
    HRESULT create_visual(void** out) noexcept override {
        *out = reinterpret_cast<void*>(next_id++);
        return S_OK;
    }
    void release_visual(void*) noexcept override {}
    HRESULT set_root(void*, void*) noexcept override { return S_OK; }
    HRESULT add_visual(void*, void*, BOOL, void*) noexcept override { return S_OK; }
    HRESULT remove_visual(void*, void*) noexcept override { return S_OK; }
    HRESULT set_content(void*, IUnknown*) noexcept override { return S_OK; }
    HRESULT set_offset(void*, float, float) noexcept override { return S_OK; }
    HRESULT commit() noexcept override { return S_OK; }
    HRESULT frame_statistics(DCOMPOSITION_FRAME_STATISTICS* out) noexcept override {
        if (out) *out = DCOMPOSITION_FRAME_STATISTICS{};
        return S_OK;
    }
    void gdi_flush() noexcept override {}
    void dwm_flush() noexcept override {}
    uint64_t now_ms() noexcept override { return 1000ULL; }
};

inline std::atomic<int>  s_inv_calls{0};
inline HWND              s_inv_last_hwnd = nullptr;
inline RECT              s_inv_last_rc{};
inline bool              s_inv_had_rc = false;

inline void __cdecl test_window_invalidate_cb(HWND h, const RECT* rp) noexcept {
    s_inv_calls.fetch_add(1, std::memory_order_relaxed);
    s_inv_last_hwnd = h;
    s_inv_had_rc = (rp != nullptr);
    if (rp) s_inv_last_rc = *rp;
    else    s_inv_last_rc = RECT{};
}

inline int run_cel_flip_flicker_tests() {
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] CelFlipFlicker: %s\n", msg);
            ++fails;
        }
    };

    // F1: WM_KEYDOWN / WM_SYSKEYDOWN / WM_PAINT + active scrub burst defer settle detach; WM_NULL flushes when idle
    {
        chk(!should_flush_settle_detach_on_msg(WM_PAINT, false), "F1 WM_PAINT never flushes settle detach");
        chk(!should_flush_settle_detach_on_msg(WM_KEYDOWN, false), "F1 WM_KEYDOWN never tears down lease pre-flip");
        chk(!should_flush_settle_detach_on_msg(WM_SYSKEYDOWN, false), "F1 WM_SYSKEYDOWN never tears down lease pre-flip");
        chk(!should_flush_settle_detach_on_msg(WM_NULL, true), "F1 active scrub burst blocks queued WM_NULL detach");
        chk(should_flush_settle_detach_on_msg(WM_NULL, false), "F1 idle WM_NULL allows clean settle detach");

        GpuPlaybackController ctrl;
        ctrl.stats.settle_keydown_defers.store(0u, std::memory_order_relaxed);
        E82ScrubBurstDetector sbd{};
        sbd.arm_immediate(2000ULL, kScrubFlipTailMs);
        chk(sbd.is_burst_active(2750ULL) && !sbd.is_burst_active(2751ULL),
            "F1 kScrubFlipTailMs keeps burst alive for 750ms and expires cleanly");
        chk(!ctrl.cancel_pending_settle_detach(), "F1 cancel_pending_settle_detach returns false when nothing pending");
        chk(ctrl.stats.settle_keydown_defers.load(std::memory_order_relaxed) == 0u,
            "F1 no spurious defer count when nothing pending");
    }

    // F2: Clipped settle ScreenBlit coverage guard
    {
        const HWND h_main = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x10010u));
        const void* off_a = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x20020u));
        const D3D11FlipRect scope{ 100, 80, 1100, 780 };
        const RECT full_blit{ 100, 80, 1100, 780 };
        RECT eff{};

        chk(!compute_effective_settle_blit_rect(true, full_blit, NULLREGION, full_blit, eff),
            "F2 NULLREGION clip rejects settle blit");
        chk(!compute_effective_settle_blit_rect(true, full_blit, ERROR, full_blit, eff),
            "F2 ERROR clip rejects settle blit");

        const RECT partial_clip{ 100, 80, 300, 280 };
        chk(compute_effective_settle_blit_rect(true, full_blit, SIMPLEREGION, partial_clip, eff) &&
            eff.left == 100 && eff.top == 80 && eff.right == 300 && eff.bottom == 280,
            "F2 partial SIMPLEREGION intersects to partial effective rect");
        chk(!is_e82_covering_settle_blit(h_main, h_main, off_a, off_a, true, eff, scope),
            "F2 intersected partial clip cannot falsely pass is_e82_covering_settle_blit");

        const RECT full_clip{ 0, 0, 1920, 1080 };
        chk(compute_effective_settle_blit_rect(true, full_blit, SIMPLEREGION, full_clip, eff) &&
            is_e82_covering_settle_blit(h_main, h_main, off_a, off_a, true, eff, scope),
            "F2 full clip passes covering settle blit");
    }

    // F3: Multi-rect PWWindow::OnPaint re-entry PlaybackLease preservation
    {
        GpuViewportFrameParams vp{};
        vp.active = true;
        vp.is_playback_lease = true;
        vp.clip_x0 = 100; vp.clip_y0 = 80; vp.clip_x1 = 1100; vp.clip_y1 = 780;
        const int32_t sub_dirty[4]  = { 150, 120, 450, 380 };
        const int32_t full_dirty[4] = { 100, 80, 1100, 780 };
        const int32_t wide_dirty[4] = { 0, 80, 1200, 780 };

        chk(should_preserve_active_playback_lease_on_reentry(true, true, true, false, 7ULL, 7ULL, 3ULL, 3ULL, sub_dirty, vp),
            "F3 preserves PlaybackLease + overlays when secondary rect is partial and scene unchanged");
        chk(!should_preserve_active_playback_lease_on_reentry(true, true, true, false, 7ULL, 8ULL, 3ULL, 3ULL, sub_dirty, vp),
            "F3 re-renders when scene_gen changed before ScreenBlit");
        chk(!should_preserve_active_playback_lease_on_reentry(true, true, true, false, 7ULL, 7ULL, 3ULL, 4ULL, sub_dirty, vp),
            "F3 re-renders when tile_write_seq changed before ScreenBlit");
        chk(!should_preserve_active_playback_lease_on_reentry(true, true, true, true, 7ULL, 7ULL, 3ULL, 3ULL, sub_dirty, vp),
            "F3 re-renders when viewport matrix moved");
        chk(!should_preserve_active_playback_lease_on_reentry(true, true, true, false, 7ULL, 7ULL, 3ULL, 3ULL, full_dirty, vp),
            "F3 allows genuine full-scope repaint rather than dropping it");
        chk(!should_preserve_active_playback_lease_on_reentry(true, true, true, false, 7ULL, 7ULL, 3ULL, 3ULL, wide_dirty, vp),
            "F3 rejects partial-out-of-scope rect");
        chk(!should_preserve_active_playback_lease_on_reentry(true, false, true, false, 7ULL, 7ULL, 3ULL, 3ULL, sub_dirty, vp),
            "F3 only applies to PlaybackLease");
    }

    // F4: Legacy E82ScrubBurstDetector 350ms invariant preserved alongside 750ms kScrubFlipTailMs
    {
        chk(E82ScrubBurstDetector::kSustainTailMs == 350ULL && kScrubFlipTailMs == 750ULL,
            "F4 preserves 350ms LMB release tail and adds 750ms keyboard cel-flip tail");
    }

    // F5: Non-settle detach & Present1 E_FAIL invoke window_invalidate_fn_ (PWWindow::InvalidateRect seam)
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F5 created invisible offscreen popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            s_inv_calls.store(0, std::memory_order_relaxed);
            s_inv_last_hwnd = nullptr;
            s_inv_last_rc   = RECT{};
            s_inv_had_rc    = false;
            pres.set_window_invalidate_fn(&test_window_invalidate_cb);

            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 12, 24, 268, 280 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F5 initial PlaybackLease attach/present ok");

                // 1) Non-settle detach with repaint=true must route through window_invalidate_fn_
                pres.detach(D3D11FlipPresenter::AttachOwner::PlaybackLease, true);
                chk(s_inv_calls.load(std::memory_order_relaxed) == 1 &&
                    s_inv_last_hwnd == msg_h &&
                    s_inv_had_rc &&
                    s_inv_last_rc.left == 12 && s_inv_last_rc.top == 24 &&
                    s_inv_last_rc.right == 268 && s_inv_last_rc.bottom == 280,
                    "F5 detach(PlaybackLease, true) routes repaint through window_invalidate_fn_");

                // 2) Simulated Present1 E_FAIL during try_present_playback_lease must detach and invoke window_invalidate_fn_
                pres.debug_fail_next_present_for_test(E_FAIL);
                GpuViewportFrameParams vp{};
                vp.active = true;
                vp.is_playback_lease = true;
                vp.blank_white = true;
                vp.clip_x0 = scope.x0; vp.clip_y0 = scope.y0; vp.clip_x1 = scope.x1; vp.clip_y1 = scope.y1;
                vp.lvl0_w = 256; vp.lvl0_h = 256;
                chk(!pres.try_present_playback_lease(msg_h, scope, vp, nullptr, false),
                    "F5 try_present_playback_lease fails cleanly on injected E_FAIL");
                chk(s_inv_calls.load(std::memory_order_relaxed) == 2 &&
                    pres.attach_owner() == D3D11FlipPresenter::AttachOwner::None,
                    "F5 Present1 failure invokes window_invalidate_fn_ instead of stale raw ::InvalidateRect");

                // Safe headless no-op monitor/VBlank checks (no UI hang/block)
                chk(!D3D11FlipPresenter::is_non_primary_monitor_hwnd(nullptr) &&
                    !pres.wait_target_monitor_vblank(nullptr),
                    "F5 monitor VBlank check safe on null HWND");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F5 presenter half: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F6: kDirtyActiveCelSync bitmask & playback_lease_frame_key tile_seq sensitivity
    {
        chk(tlg::kDirtyActiveCelSync == (tlg::kDirtyTitle | tlg::kDirtyBody | tlg::kDirtySelectCut) &&
            tlg::kDirtyActiveCelSync == 0x0Eu,
            "F6 kDirtyActiveCelSync equals 0x0E cel-switch mask");

        GpuViewportFrameParams p0{};
        p0.active = true; p0.is_playback_lease = true; p0.render_seq = 5ULL; p0.content_gen = 10ULL; p0.tile_seq = 1ULL;
        GpuViewportFrameParams p1 = p0;
        p1.tile_seq = 2ULL;
        const D3D11FlipRect sc{ 0, 0, 640, 480 };
        const HWND hw = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x30030u));
        const void* swp = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x40040u));
        const std::vector<GpuRecordedOverlayLine> lines;
        const std::vector<GpuRecordedOverlayRect> rects;
        const std::vector<GpuRecordedOverlayText> texts;
        chk(D3D11FlipPresenter::playback_lease_frame_key(hw, sc, p0, swp, lines, rects, texts) !=
            D3D11FlipPresenter::playback_lease_frame_key(hw, sc, p1, swp, lines, rects, texts),
            "F6 playback_lease_frame_key incorporates tile_seq");
    }

    // F7: Light Table (!snap_ok) single-pass fallback settle during active Scrub burst
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F7 created invisible offscreen popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            pres.set_window_invalidate_fn(&test_window_invalidate_cb);
            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F7 mounted initial PlaybackLease");
                GpuPlaybackController ctrl;
                ctrl.set_window_invalidate_fn(&test_window_invalidate_cb);
                s_inv_calls.store(0, std::memory_order_relaxed);
                ctrl.debug_seed_playing_session_for_test(0xD0C1ULL, scope);
                const void* off_ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(0xABCDEF01u));
                bool expect_settle = false;
                ctrl.debug_invoke_fallback_to_stock_for_test(0xD0C1ULL, pres, false, true, off_ptr, expect_settle);
                chk(expect_settle && ctrl.phase() == gp::SessionPhase::SettleBlit &&
                    ctrl.stats.frames_fallback.load(std::memory_order_relaxed) == 1u,
                    "F7 single covering fallback transitions Playing -> SettleBlit in 1 paint");

                const RECT full_blit{ scope.x0, scope.y0, scope.x1, scope.y1 };
                ctrl.on_screen_blit_done(expect_settle, msg_h, off_ptr, true, full_blit, pres);
                chk(!expect_settle && ctrl.has_pending_settle_detach() && ctrl.is_fallback_settle_pending(),
                    "F7 on_screen_blit_done arms fallback settle detach");
                chk(!ctrl.cancel_pending_settle_detach() && ctrl.has_pending_settle_detach(),
                    "F7 cancel_pending_settle_detach preserves fallback settle detach");
                // Simulate WM_NULL even while scrub_burst_active=true (allow_settle_detach_flush=false)
                chk(ctrl.on_interactive_idle_tick(GetTickCount64(), false, pres, msg_h, false, true),
                    "F7 fallback settle flushes cleanly during active scrub burst");
                chk(pres.attach_owner() == D3D11FlipPresenter::AttachOwner::None &&
                    ctrl.phase() == gp::SessionPhase::Idle &&
                    ctrl.stats.settle_detaches_fallback.load(std::memory_order_relaxed) == 1u &&
                    ctrl.stats.settle_detaches_timeout.load(std::memory_order_relaxed) == 0u,
                    "F7 fallback detach completes cleanly with zero timeout and single fallback count");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F7 presenter half: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F8: SettlePaint partial-rect no-spin / no-clock-reset & 50ms rate-limited re-invalidation
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F8 created invisible offscreen popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F8 mounted PlaybackLease");
                GpuPlaybackController ctrl;
                ctrl.set_window_invalidate_fn(&test_window_invalidate_cb);
                s_inv_calls.store(0, std::memory_order_relaxed);
                ctrl.debug_seed_playing_session_for_test(0xD0C2ULL, scope);
                const void* off_ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(0xABCDEF02u));
                bool expect_settle = false;

                // Initial partial-rect fallback -> Playing -> SettlePaint (1 invalidate, 1 fallback count)
                ctrl.debug_invoke_fallback_to_stock_for_test(0xD0C2ULL, pres, false, false, off_ptr, expect_settle);
                chk(!expect_settle && ctrl.phase() == gp::SessionPhase::SettlePaint &&
                    ctrl.stats.frames_fallback.load(std::memory_order_relaxed) == 1u &&
                    s_inv_calls.load(std::memory_order_relaxed) == 1,
                    "F8 initial partial-rect fallback enters SettlePaint with 1 invalidate");

                // Freeze sentinel stop_stamp_ms_ and repeat 20 rapid partial-rect fallbacks
                constexpr uint64_t kSentinelStopMs = 424242ULL;
                ctrl.debug_set_stop_stamp_ms_for_test(kSentinelStopMs);
                for (int i = 0; i < 20; ++i) {
                    ctrl.debug_invoke_fallback_to_stock_for_test(0xD0C2ULL, pres, false, false, off_ptr, expect_settle);
                }
                chk(ctrl.debug_stop_stamp_ms() == kSentinelStopMs &&
                    ctrl.stats.frames_fallback.load(std::memory_order_relaxed) == 1u &&
                    s_inv_calls.load(std::memory_order_relaxed) == 1,
                    "F8 repeated partial-rect fallbacks preserve stop_stamp_ms_, avoid fb inflation, and rate-limit invalidates");

                // Simulate > 50ms elapsed -> allows exactly 1 more rate-limited invalidate
                ctrl.debug_set_last_settle_reinv_ms_for_test(GetTickCount64() - 100ULL);
                ctrl.debug_invoke_fallback_to_stock_for_test(0xD0C2ULL, pres, false, false, off_ptr, expect_settle);
                chk(s_inv_calls.load(std::memory_order_relaxed) == 2 &&
                    ctrl.debug_stop_stamp_ms() == kSentinelStopMs,
                    "F8 allows next rate-limited invalidate after 50ms without resetting stop_stamp_ms_");

                // Covering paint completes SettlePaint -> SettleBlit cleanly with 0 timeouts
                ctrl.debug_invoke_fallback_to_stock_for_test(0xD0C2ULL, pres, false, true, off_ptr, expect_settle);
                chk(expect_settle && ctrl.phase() == gp::SessionPhase::SettleBlit &&
                    ctrl.stats.settle_detaches_timeout.load(std::memory_order_relaxed) == 0u,
                    "F8 covering paint advances SettlePaint -> SettleBlit with zero timeouts");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F8 presenter half: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F9: Fallback postpone-vs-flush & input-message sync timeout gating
    {
        chk(should_flush_settle_detach_on_msg(WM_NULL, true, true),
            "F9 fallback settle detach flushes on WM_NULL even during active scrub burst");
        chk(!should_flush_settle_detach_on_msg(WM_KEYDOWN, true, true),
            "F9 fallback settle detach never flushes directly on WM_KEYDOWN");
        chk(!should_flush_settle_detach_on_msg(WM_NULL, true, false),
            "F9 non-fallback settle detach is postponed on WM_NULL during active scrub burst");
        chk(should_flush_settle_detach_on_msg(WM_NULL, false, false),
            "F9 non-fallback settle detach flushes on WM_NULL once scrub burst expires");

        chk(!should_run_sync_settle_timeout_on_msg(WM_KEYDOWN) &&
            !should_run_sync_settle_timeout_on_msg(WM_SYSKEYDOWN) &&
            !should_run_sync_settle_timeout_on_msg(WM_LBUTTONDOWN) &&
            !should_run_sync_settle_timeout_on_msg(0x7FF0u),
            "F9 sync settle timeout is suppressed on input messages");
        chk(should_run_sync_settle_timeout_on_msg(WM_NULL) &&
            should_run_sync_settle_timeout_on_msg(WM_TIMER) &&
            should_run_sync_settle_timeout_on_msg(0x8002u),
            "F9 sync settle timeout is allowed on idle/timer/VSync messages");
    }

    if (fails == 0) {
        std::printf("  [PASS] Cel-Flip Flicker & Scrub-Delay Regression Suite (F1-F9 ALL OK)\n");
    } else {
        std::printf("  [FAIL] Cel-Flip Flicker & Scrub-Delay Regression Suite: %d failure(s)\n", fails);
    }
    return fails;
}

} // namespace cel_flip_flicker_tests
