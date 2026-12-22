#pragma once

// ============================================================================
// Cel-Flip Flicker & Scrub-Delay Regression Suite (F1-F15)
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
//   F10: Persistent CompositionHost IDCompositionTarget across unmount cycles
//   F11: Warm PlaybackLease swapchain reuse across park/remount + resize/release
//   F12: SettleLatchGate mixed-Hz/DWM matrix & mid-latch cancel on re-engage
//   F13: COMPLEXREGION interior-hole clip rejection via is_clip_region_covering_rect
//   F14: E83 TimelineGpu post-EndPaint handoff defer + latch + mid-latch resume
//   F15: Real D3D11 vp_ps_ checkerboard phase parity for scoped PlaybackLease rects
// ============================================================================

#include "../src/gpu_playback_renderer.hpp"
#include "../src/d3d11_flip_presenter.hpp"
#include "../src/composition_host.hpp"
#include "../src/timeline_gpu/timeline_gpu.hpp"
#include "../src/anim_preview_turbo.hpp"
#include "../src/flicker_blackbox.hpp"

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

struct F41MockAccState {
    static inline uint8_t  pixel[4]   = { 0x11u, 0x22u, 0x33u, 0xFFu };
    static inline uint32_t ctor_calls = 0u;
    static inline uint32_t dtor_calls = 0u;
    static inline bool     ctor_ok    = false;
    static inline bool     dtor_ok    = false;
    static int32_t __fastcall get_w(void*) noexcept { return 64; }
    static int32_t __fastcall get_h(void*) noexcept { return 64; }
    static int32_t __fastcall get_bpc(void*) noexcept { return 1; }
    static void __fastcall acc_ctor(void* acc, void*) noexcept {
        ++ctor_calls;
        std::memset(acc, 0xA5, 0x180u);
        auto* cur = reinterpret_cast<PWTileCursorView*>(static_cast<uint8_t*>(acc) + 0x38);
        cur->rgb_bpp = 4;
        ctor_ok = true;
    }
    static void __fastcall acc_dtor(void* acc) noexcept {
        ++dtor_calls;
        const auto* b = static_cast<const uint8_t*>(acc);
        dtor_ok = (b[0] == 0xA5u && b[0x17Fu] == 0xA5u);
    }
    static int32_t __fastcall acc_lock(void*, int32_t, const int32_t*) noexcept { return 1; }
    static int32_t __fastcall acc_move(void*, int32_t, int32_t) noexcept { return 1; }
    static uint8_t* __fastcall acc_rgb(void*) noexcept { return pixel; }
};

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
                // Stage 1 arms 2-frame latch (never tears down prematurely at 0ms); Stage 2 completes via park.
                const uint64_t f7_t0 = GetTickCount64();
                chk(!ctrl.on_interactive_idle_tick(f7_t0, false, pres, msg_h, false, true),
                    "F7 Stage 1 arms non-blocking settle latch during active scrub burst");
                chk(pres.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease &&
                    ctrl.has_pending_settle_detach(),
                    "F7 overlay stays mounted while Stage 1 latch waits for DWM");
                chk(ctrl.on_interactive_idle_tick(f7_t0 + 130ULL, false, pres, msg_h, false, true),
                    "F7 Stage 2 fallback settle completes cleanly via park once latch is ready");
                chk(pres.attach_owner() == D3D11FlipPresenter::AttachOwner::None &&
                    pres.has_warm_playback_swapchain() &&
                    ctrl.phase() == gp::SessionPhase::Idle &&
                    ctrl.stats.settle_detaches_fallback.load(std::memory_order_relaxed) == 1u &&
                    ctrl.stats.settle_detaches_timeout.load(std::memory_order_relaxed) == 0u &&
                    ctrl.stats.settle_latch_ok.load(std::memory_order_relaxed) == 1u,
                    "F7 fallback park completes cleanly with zero timeout and single latch/fallback count");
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

    // F10: Persistent CompositionHost IDCompositionTarget across 10 unmount cycles + full release when idle/destroyed
    {
        HeadlessCompBackend mb;
        CompositionHost host(&mb);
        const HWND kMain  = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x30010u));
        const HWND kOther = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x30020u));
        IUnknown* const kDev     = reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0xD3D1u));
        IUnknown* const kContent = reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0xC001u));
        const RECT rc{ 0, 0, 640, 480 };
        for (int i = 0; i < 10; ++i) {
            VisualLease vl = host.acquire(kMain, CompositionLayer::Canvas, kDev, 1ULL, kContent, rc, &rc, 1u);
            chk(vl.valid() && SUCCEEDED(vl.present()) && host.layer_mounted(CompositionLayer::Canvas),
                "F10 acquire+present succeeds on persistent target cycle");
            vl.release();
            chk(!host.any_layer_mounted() && host.target_count() == 1u && host.has_target_for(kMain),
                "F10 release keeps IDCompositionTarget warm on same HWND");
        }
        chk(mb.create_target_calls == 1 && host.target_creates() == 1ULL &&
            mb.release_target_calls == 0 && host.target_releases() == 0ULL,
            "F10 10 mount/unmount cycles incur only 1 target creation and 0 releases");
        chk(host.release_device_if_idle() && host.target_count() == 0u && host.target_releases() == 1ULL &&
            !host.has_dcomp_device(),
            "F10 release_device_if_idle frees kept-warm empty targets and DComp device");

        VisualLease v2 = host.acquire(kOther, CompositionLayer::Canvas, kDev, 1ULL, kContent, rc, &rc, 1u);
        v2.present();
        v2.release();
        host.on_hwnd_destroy(kOther);
        chk(!host.has_target_for(kOther) && host.target_count() == 0u && host.target_releases() == 2ULL,
            "F10 on_hwnd_destroy releases warm empty target for destroyed HWND");
        host.unmount_all(false);
    }

    // F11: Warm PlaybackLease swapchain reuse across park_playback_lease() + resize + explicit teardown
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F11 created invisible offscreen popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect sc1{ 10, 20, 310, 300 };
                const D3D11FlipRect sc2{ 10, 20, 250, 220 };
                chk(pres.debug_attach_and_present_for_test(msg_h, sc1, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F11 initial PlaybackLease attach+present succeeds");
                chk(pres.swapchain_creates_count() == 1ULL && pres.swapchain_reuses_count() == 0ULL &&
                    mb.create_target_calls == 1,
                    "F11 initial attach creates 1 swapchain and 1 target");
                pres.park_playback_lease();
                chk(pres.attach_owner() == D3D11FlipPresenter::AttachOwner::None &&
                    pres.has_warm_playback_swapchain() && host.target_count() == 1u &&
                    !host.any_layer_mounted() && mb.release_target_calls == 0,
                    "F11 park_playback_lease keeps target + warm swapchain alive");

                // Remount same HWND & size -> zero new swapchain creation
                chk(pres.debug_attach_and_present_for_test(msg_h, sc1, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F11 same-size remount succeeds");
                chk(pres.swapchain_creates_count() == 1ULL && pres.swapchain_reuses_count() == 1ULL &&
                    !pres.has_warm_playback_swapchain() && mb.create_target_calls == 1,
                    "F11 same-size remount reuses warm swapchain and target");

                // Park and remount at different size -> ResizeBuffers reuses swapchain
                pres.park_playback_lease();
                chk(pres.debug_attach_and_present_for_test(msg_h, sc2, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F11 resized remount succeeds");
                chk(pres.swapchain_creates_count() == 1ULL && pres.swapchain_reuses_count() == 2ULL &&
                    mb.create_target_calls == 1,
                    "F11 resized remount reuses swapchain via ResizeBuffers");

                // Park then release via release_idle_canvas_slots() and separately via on_hwnd_destroy()
                pres.park_playback_lease();
                pres.release_idle_canvas_slots();
                chk(!pres.has_warm_playback_swapchain(), "F11 release_idle_canvas_slots drops warm swapchain");

                chk(pres.debug_attach_and_present_for_test(msg_h, sc1, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F11 fresh attach after idle reclaim creates new swapchain");
                pres.park_playback_lease();
                chk(pres.has_warm_playback_swapchain(), "F11 warm swapchain armed before on_hwnd_destroy");
                pres.on_hwnd_destroy(msg_h);
                chk(!pres.has_warm_playback_swapchain(), "F11 on_hwnd_destroy releases warm swapchain");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F11 presenter test: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F12: SettleLatchGate mixed-Hz/DWM matrix & mid-latch cancel on re-engage
    {
        SettleLatchGate g{};
        // 60 Hz primary / 90 Hz secondary (12ms): needs >= 2 compositor frames AND >= 24ms elapsed
        g.arm(1000ULL, true, 500ULL, true, 12ULL);
        chk(!g.ready(1010ULL, true, 501ULL), "F12 60/90 rejects df=1 dt=10ms");
        chk(!g.ready(1024ULL, true, 501ULL), "F12 60/90 rejects df=1 even at dt=24ms");
        chk(!g.ready(1020ULL, true, 502ULL), "F12 60/90 rejects df=2 if < 2*12ms on secondary");
        chk(g.ready(1024ULL, true, 502ULL),  "F12 60/90 accepts df=2 and dt=24ms");

        // 144 Hz primary / 30 Hz secondary (34ms): needs >= 2 cframes AND >= 68ms elapsed
        g.arm(2000ULL, true, 100ULL, true, 34ULL);
        chk(!g.ready(2014ULL, true, 102ULL), "F12 144/30 rejects df=2 at dt=14ms (< 68ms)");
        chk(g.ready(2068ULL, true, 110ULL),  "F12 144/30 accepts df=10 and dt=68ms");

        // Primary monitor (60/60): needs >= 2 cframes
        g.arm(3000ULL, true, 200ULL, false, 17ULL);
        chk(!g.ready(3017ULL, true, 201ULL), "F12 primary rejects df=1");
        chk(g.ready(3033ULL, true, 202ULL),  "F12 primary accepts df=2");

        // DWM timing unavailable: fallback waits >= 34ms
        g.arm(4000ULL, false, 0ULL, false, 17ULL);
        chk(!g.ready(4020ULL, false, 0ULL),  "F12 no-DWM rejects dt=20ms (< 34ms)");
        chk(g.ready(4034ULL, false, 0ULL),   "F12 no-DWM accepts dt=34ms");

        // Max wait ceiling (120ms) always unblocks
        g.arm(5000ULL, true, 300ULL, true, 34ULL);
        chk(!g.ready(5119ULL, true, 300ULL), "F12 max_wait_ms holds at 119ms with stalled cFrame");
        chk(g.ready(5120ULL, true, 300ULL),  "F12 max_wait_ms unblocks at 120ms ceiling");

        // Controller mid-latch cancel increments settle_latch_cancelled and preserves PlaybackLease
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F12 created invisible popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F12 mounted PlaybackLease");
                GpuPlaybackController ctrl;
                ctrl.set_window_invalidate_fn(&test_window_invalidate_cb);
                ctrl.debug_seed_playing_session_for_test(0xD0C5ULL, scope);
                ctrl.on_play_stop(pres, msg_h);
                bool expect_settle = true;
                const RECT full_blit{ scope.x0, scope.y0, scope.x1, scope.y1 };
                ctrl.on_screen_blit_done(expect_settle, msg_h, nullptr, true, full_blit, pres);
                chk(!expect_settle && ctrl.has_pending_settle_detach(), "F12 clean settle blit armed pending detach");
                const uint64_t t0 = GetTickCount64();
                chk(!ctrl.flush_pending_settle_detach(pres, t0, false), "F12 Stage 1 arms latch cleanly");
                chk(ctrl.cancel_pending_settle_detach() && !ctrl.has_pending_settle_detach() &&
                    ctrl.stats.settle_latch_cancelled.load(std::memory_order_relaxed) == 1ULL &&
                    pres.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease,
                    "F12 mid-latch cancel increments settle_latch_cancelled and keeps PlaybackLease mounted");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F12 controller latch cancel: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F13: COMPLEXREGION interior-hole clip rejection via is_clip_region_covering_rect
    {
        HDC hdc = ::CreateCompatibleDC(nullptr);
        HBITMAP bmp = hdc ? ::CreateCompatibleBitmap(hdc, 100, 100) : nullptr;
        chk(hdc != nullptr && bmp != nullptr, "F13 created memory DC + 100x100 DIB");
        if (hdc && bmp) {
            HGDIOBJ old_b = ::SelectObject(hdc, bmp);
            const RECT full{ 0, 0, 100, 100 };

            HRGN full_rgn = ::CreateRectRgn(0, 0, 100, 100);
            ::SelectClipRgn(hdc, full_rgn);
            chk(is_clip_region_covering_rect(hdc, full), "F13 full SIMPLEREGION clip covers 100x100 rect");

            // Punch an interior 30x30 hole -> GetClipBox still reports {0,0,100,100} with COMPLEXREGION
            ::ExcludeClipRect(hdc, 30, 30, 60, 60);
            RECT box{};
            const int ct = ::GetClipBox(hdc, &box);
            chk(ct == COMPLEXREGION && box.left == 0 && box.top == 0 && box.right == 100 && box.bottom == 100,
                "F13 holed region still has full GetClipBox COMPLEXREGION");
            chk(!is_clip_region_covering_rect(hdc, full),
                "F13 is_clip_region_covering_rect rejects COMPLEXREGION with interior hole");

            // Union of two adjacent halves covers full 100x100 even as COMPLEXREGION
            HRGN left_rgn  = ::CreateRectRgn(0, 0, 50, 100);
            HRGN right_rgn = ::CreateRectRgn(50, 0, 100, 100);
            ::CombineRgn(full_rgn, left_rgn, right_rgn, RGN_OR);
            ::SelectClipRgn(hdc, full_rgn);
            chk(is_clip_region_covering_rect(hdc, full),
                "F13 full two-piece union region covers 100x100 rect");

            ::SelectClipRgn(hdc, nullptr);
            ::DeleteObject(left_rgn);
            ::DeleteObject(right_rgn);
            ::DeleteObject(full_rgn);
            ::SelectObject(hdc, old_b);
        }
        if (bmp) ::DeleteObject(bmp);
        if (hdc) ::DeleteDC(hdc);
    }

    // F14: E83 TimelineGpu post-EndPaint handoff defer + latch + mid-latch resume
    {
        HeadlessCompBackend mb;
        CompositionHost host(&mb);
        TimelineGpu tg;
        const HWND h_main = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x40010u));
        const RECT claim{ 0, 600, 800, 900 };
        IUnknown* const kDev = reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0xD3D2u));
        IUnknown* const kCt  = reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0x7100u));

        VisualLease vl = host.acquire(h_main, CompositionLayer::Timeline, kDev, 1ULL, kCt, claim, &claim, 1u);
        chk(vl.valid() && SUCCEEDED(vl.present()), "F14 initial Timeline lease mounted");
        HandoffLease hl = std::move(vl).begin_handoff();
        tg.debug_seed_handoff_for_test(h_main, std::move(hl), claim);

        TimelineGpu::WindowBlit wb{};
        wb.hwnd = h_main;
        wb.rc = claim;
        wb.has_rc = true;
        tg.on_window_blit_done(wb);
        chk(tg.has_pending_handoff_finish() && tg.stats().handoff_finishes.load(std::memory_order_relaxed) == 0ULL &&
            tg.phase() == tlg::Phase::Handoff && tg.debug_handoff_valid() && host.layer_mounted(CompositionLayer::Timeline),
            "F14 on_window_blit_done defers finish_handoff out of WM_PAINT keeping visual mounted");

        const uint64_t t0 = 10000ULL;
        tg.tick(t0);
        chk(tg.has_pending_handoff_finish() && tg.stats().handoff_finishes.load(std::memory_order_relaxed) == 0ULL &&
            tg.debug_handoff_valid(),
            "F14 first tick arms Stage 1 latch cleanly");
        tg.tick(t0 + 130ULL);
        chk(!tg.has_pending_handoff_finish() && tg.stats().handoff_finishes.load(std::memory_order_relaxed) == 1ULL &&
            tg.phase() == tlg::Phase::Stock && !tg.debug_handoff_valid() && !host.layer_mounted(CompositionLayer::Timeline),
            "F14 Stage 2 tick finishes handoff after latch expires");

        // Second cycle: mid-latch resume cancels pending_handoff_finish_ and restores live VisualLease
        VisualLease vl2 = host.acquire(h_main, CompositionLayer::Timeline, kDev, 1ULL, kCt, claim, &claim, 1u);
        vl2.present();
        tg.debug_seed_handoff_for_test(h_main, std::move(vl2).begin_handoff(), claim);
        tg.on_window_blit_done(wb);
        tg.tick(20000ULL);
        chk(tg.has_pending_handoff_finish(), "F14 second cycle Stage 1 armed");
        tg.debug_invoke_resume_for_test();
        chk(!tg.has_pending_handoff_finish() && tg.debug_lease_valid() &&
            tg.stats().handoff_finishes.load(std::memory_order_relaxed) == 1ULL &&
            host.layer_mounted(CompositionLayer::Timeline),
            "F14 mid-latch do_resume restores live VisualLease and cancels pending finish");

        tg.shutdown();
        host.unmount_all(false);
    }

    // F15: Real D3D11 vp_ps_ checkerboard phase parity for non-multiple-of-8 scoped PlaybackLease origins
    {
        D3D11FlipPresenter pres;
        if (!pres.ensure_device()) {
            std::printf("  [SKIP] F15 shader checkerboard test: no D3D11 device\n");
        } else {
            const auto dref = pres.device_ref();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 256u; td.Height = 256u; td.MipLevels = 1u; td.ArraySize = 1u;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1u;
            td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            std::vector<uint32_t> transparent(256u * 256u, 0x00000000u);
            D3D11_SUBRESOURCE_DATA init_d{ transparent.data(), 256u * 4u, 0u };
            ID3D11Texture2D* tex = nullptr;
            ID3D11ShaderResourceView* srv = nullptr;
            const HRESULT ht = dref.dev->CreateTexture2D(&td, &init_d, &tex);
            const HRESULT hs = SUCCEEDED(ht) && tex ? dref.dev->CreateShaderResourceView(tex, nullptr, &srv) : E_FAIL;
            chk(SUCCEEDED(hs) && srv != nullptr, "F15 created transparent 256x256 D3D11 canvas SRV");
            if (srv) {
                GpuViewportFrameParams p{};
                p.active              = true;
                p.external_canvas_srv = srv;
                p.ext_w               = 256;
                p.ext_h               = 256;
                p.lvl0_w              = 256;
                p.lvl0_h              = 256;
                p.origin_x            = 180;
                p.origin_y            = 60;
                p.matrix6[0]          = 1.0;
                p.matrix6[4]          = 1.0;
                p.mip_scale           = 1.0;
                p.zoom_scale          = 1.0;
                p.dpi_scale           = 1.0;
                p.half_px_center      = 1;
                p.checker_sz          = 8;
                p.checker_a_rgb[0] = p.checker_a_rgb[1] = p.checker_a_rgb[2] = 255;
                p.checker_b_rgb[0] = p.checker_b_rgb[1] = p.checker_b_rgb[2] = 204;

                std::vector<uint32_t> out_full, out_sub;
                const D3D11FlipRect sc_full{ 0, 0, 274, 160 };
                const D3D11FlipRect sc_sub{ 210, 96, 274, 160 }; // exact 210 % 8 = 2px phase offset
                p.clip_x0 = sc_full.x0; p.clip_y0 = sc_full.y0; p.clip_x1 = sc_full.x1; p.clip_y1 = sc_full.y1;
                const bool ok_full = pres.debug_render_gpu_vp_overlays_to_bgra(p, sc_full, out_full);
                p.clip_x0 = sc_sub.x0;  p.clip_y0 = sc_sub.y0;  p.clip_x1 = sc_sub.x1;  p.clip_y1 = sc_sub.y1;
                const bool ok_sub  = pres.debug_render_gpu_vp_overlays_to_bgra(p, sc_sub, out_sub);
                chk(ok_full && ok_sub && out_full.size() == 274u * 160u && out_sub.size() == 64u * 64u,
                    "F15 rendered full and scoped (x0=210,y0=96) checkerboard targets");
                if (ok_full && ok_sub && out_sub.size() == 64u * 64u) {
                    int mismatches = 0;
                    bool saw_a = false, saw_b = false;
                    for (int y = 0; y < 64; ++y) {
                        for (int x = 0; x < 64; ++x) {
                            const uint32_t pf = out_full[static_cast<size_t>(y + 96) * 274u + static_cast<size_t>(x + 210)];
                            const uint32_t ps = out_sub[static_cast<size_t>(y) * 64u + static_cast<size_t>(x)];
                            if (pf != ps) ++mismatches;
                            const uint8_t ch = static_cast<uint8_t>(ps & 0xFFu);
                            if (ch >= 250u) saw_a = true;
                            if (ch <= 210u && ch >= 198u) saw_b = true;
                        }
                    }
                    chk(saw_a && saw_b && mismatches == 0,
                        "F15 scoped vp_ps_ checkerboard matches full-window phase pixel-for-pixel across 64x64 overlap");
                }
            }
            if (srv) srv->Release();
            if (tex) tex->Release();
            pres.shutdown(false);
        }
    }

    // F16: Warm swapchain content/state invalidation & persistent IDCompositionTarget preservation
    {
        chk(D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 10ULL, 20ULL, 20ULL, 30ULL, 30ULL, false, false, false, false, 40ULL, 40ULL),
            "F16 identical warm swapchain state allows reuse");
        chk(!D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                true, true, 10ULL, 10ULL, 20ULL, 20ULL, 30ULL, 30ULL, false, false, false, false, 40ULL, 40ULL),
            "F16 explicitly stale warm swapchain refuses reuse");
        chk(!D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 11ULL, 20ULL, 20ULL, 30ULL, 30ULL, false, false, false, false, 40ULL, 40ULL),
            "F16 changed content_gen refuses warm swapchain reuse");
        chk(!D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 10ULL, 20ULL, 21ULL, 30ULL, 30ULL, false, false, false, false, 40ULL, 40ULL),
            "F16 changed tile_seq refuses warm swapchain reuse");
        chk(!D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 10ULL, 20ULL, 20ULL, 30ULL, 31ULL, false, false, false, false, 40ULL, 40ULL),
            "F16 changed proof_key refuses warm swapchain reuse");
        chk(!D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 10ULL, 20ULL, 20ULL, 30ULL, 30ULL, false, true, false, false, 40ULL, 40ULL) &&
            !D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 10ULL, 20ULL, 20ULL, 30ULL, 30ULL, false, false, false, true, 40ULL, 40ULL),
            "F16 changed blank_white or all_surround refuses warm swapchain reuse");
        chk(!D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, true, 10ULL, 10ULL, 20ULL, 20ULL, 30ULL, 30ULL, false, false, false, false, 40ULL, 41ULL),
            "F16 changed overlay hash refuses warm swapchain reuse");
        chk(D3D11FlipPresenter::can_reuse_warm_playback_swapchain(
                false, false, 10ULL, 99ULL, 20ULL, 88ULL, 30ULL, 77ULL, false, true, false, true, 40ULL, 66ULL),
            "F16 unstamped headless swapchain stays reusable when not marked stale");

        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F16 created invisible offscreen popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect sc{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, sc, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F16 initial PlaybackLease attach+present succeeds");
                pres.debug_stamp_last_pl_state_for_test(10ULL, 20ULL);
                pres.park_playback_lease();
                chk(pres.has_warm_playback_swapchain() && !pres.debug_warm_stale_for_test() &&
                    mb.create_target_calls == 1 && mb.release_target_calls == 0,
                    "F16 park preserves warm swapchain and persistent DComp target");

                pres.mark_warm_playback_swapchain_stale();
                chk(pres.debug_warm_stale_for_test(), "F16 mark_warm_playback_swapchain_stale marks parked swapchain stale");

                chk(pres.debug_attach_and_present_for_test(msg_h, sc, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F16 remount after stale mark creates fresh swapchain");
                chk(pres.swapchain_creates_count() == 2ULL && pres.swapchain_reuses_count() == 0ULL &&
                    pres.swapchain_stale_drops_count() == 1ULL &&
                    mb.create_target_calls == 1 && mb.release_target_calls == 0,
                    "F16 stale warm swapchain drops cleanly while persistent DComp target stays untouched");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F16 presenter half: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F17: COMPLEXREGION Info-panel union passes scope_rc check while interior canvas cutout fails
    {
        HDC hdc = ::CreateCompatibleDC(nullptr);
        HBITMAP bmp = hdc ? ::CreateCompatibleBitmap(hdc, 320, 240) : nullptr;
        chk(hdc != nullptr && bmp != nullptr, "F17 created offscreen memory DC and 320x240 bitmap");
        if (hdc && bmp) {
            HGDIOBJ old_bmp = ::SelectObject(hdc, bmp);
            const D3D11FlipRect scope_rc{ 100, 20, 300, 200 };
            HRGN r_canvas = ::CreateRectRgn(scope_rc.x0, scope_rc.y0, scope_rc.x1, scope_rc.y1);
            HRGN r_info   = ::CreateRectRgn(10, 20, 40, 50);
            HRGN r_union  = ::CreateRectRgn(0, 0, 0, 0);
            HRGN r_hole   = ::CreateRectRgn(150, 80, 180, 110);
            HRGN r_diff   = ::CreateRectRgn(0, 0, 0, 0);

            ::CombineRgn(r_union, r_canvas, r_info, RGN_OR);
            ::SelectClipRgn(hdc, r_union);
            RECT bbox{};
            const int clip_type = ::GetClipBox(hdc, &bbox);
            chk(clip_type == COMPLEXREGION &&
                bbox.left == 10 && bbox.top == 20 && bbox.right == 300 && bbox.bottom == 200,
                "F17 union with disjoint Info panel rect produces COMPLEXREGION outer bbox");
            chk(!is_clip_region_covering_rect(hdc, bbox),
                "F17 raw outer bbox check falsely fails over gap outside canvas scope");

            RECT check_rc{};
            chk(compute_complex_clip_check_rect(bbox, scope_rc, check_rc) &&
                check_rc.left == scope_rc.x0 && check_rc.top == scope_rc.y0 &&
                check_rc.right == scope_rc.x1 && check_rc.bottom == scope_rc.y1 &&
                is_clip_region_covering_rect(hdc, check_rc),
                "F17 scope-restricted COMPLEXREGION check passes when 100% of canvas scope is covered");

            ::CombineRgn(r_diff, r_canvas, r_hole, RGN_DIFF);
            ::SelectClipRgn(hdc, r_diff);
            chk(!is_clip_region_covering_rect(hdc, check_rc),
                "F17 interior hole punched inside canvas scope still fails COMPLEXREGION coverage check");

            RECT partial_check{};
            const RECT partial_settle{ 110, 20, 300, 200 };
            chk(!compute_complex_clip_check_rect(partial_settle, scope_rc, partial_check),
                "F17 partial settle rect smaller than scope_rc is rejected");

            ::SelectClipRgn(hdc, nullptr);
            ::SelectObject(hdc, old_bmp);
            ::DeleteObject(r_canvas);
            ::DeleteObject(r_info);
            ::DeleteObject(r_union);
            ::DeleteObject(r_hole);
            ::DeleteObject(r_diff);
            ::DeleteObject(bmp);
            ::DeleteDC(hdc);
        } else {
            if (bmp) ::DeleteObject(bmp);
            if (hdc) ::DeleteDC(hdc);
        }
    }

    // F18: complete_armed_settle_latch_sync enforces 2 composition frames & non-primary vblank wait
    {
        // Primary 165Hz armed at 0 frames: must flush twice to reach df >= 2
        SettleLatchGate g1{};
        uint64_t sim_now = 1000ULL, sim_cf = 100ULL;
        bool sim_has_cf = true;
        g1.arm(sim_now, sim_has_cf, sim_cf, false, 6ULL);
        int flushes = 0, vblanks = 0;
        complete_armed_settle_latch_sync(
            g1, sim_now, sim_has_cf, sim_cf, false,
            [&]() noexcept { ++flushes; sim_cf += 1ULL; sim_now += 6ULL; },
            [&]() noexcept -> bool { ++vblanks; return true; },
            [&](uint64_t& qn, bool& qh, uint64_t& qc) noexcept { qn = sim_now; qh = sim_has_cf; qc = sim_cf; }
        );
        chk(flushes == 2 && vblanks == 0 && g1.ready(sim_now, sim_has_cf, sim_cf),
            "F18 primary armed latch flushes twice (not once) to satisfy 2 DWM composition frames");

        // Secondary 83Hz (12ms -> need_ms = 24ms): waits target vblank once and reaches ready
        SettleLatchGate g2{};
        sim_now = 1000ULL; sim_cf = 100ULL; sim_has_cf = true;
        g2.arm(sim_now, sim_has_cf, sim_cf, true, 12ULL);
        flushes = 0; vblanks = 0;
        complete_armed_settle_latch_sync(
            g2, sim_now, sim_has_cf, sim_cf, true,
            [&]() noexcept { ++flushes; sim_cf += 1ULL; sim_now += 6ULL; },
            [&]() noexcept -> bool { ++vblanks; sim_now += 12ULL; return true; },
            [&](uint64_t& qn, bool& qh, uint64_t& qc) noexcept { qn = sim_now; qh = sim_has_cf; qc = sim_cf; }
        );
        chk(vblanks == 1 && flushes == 2 && g2.ready(sim_now, sim_has_cf, sim_cf),
            "F18 non-primary armed latch runs single target vblank wait and waits until ready");

        // Already-ready latch performs zero extra flushes
        SettleLatchGate g3{};
        g3.arm(1000ULL, true, 100ULL, false, 6ULL);
        sim_now = 1012ULL; sim_cf = 102ULL; sim_has_cf = true;
        flushes = 0; vblanks = 0;
        complete_armed_settle_latch_sync(
            g3, sim_now, sim_has_cf, sim_cf, false,
            [&]() noexcept { ++flushes; },
            [&]() noexcept -> bool { ++vblanks; return true; },
            [&](uint64_t& qn, bool& qh, uint64_t& qc) noexcept { qn = sim_now; qh = sim_has_cf; qc = sim_cf; }
        );
        chk(flushes == 0 && vblanks == 0, "F18 already-ready armed latch does zero extra DWM flushes");
    }

    // F19: force_immediate_settle expedites SettlePaint once even inside 50ms throttle window without spinning
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F19 created invisible offscreen popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F19 mounted PlaybackLease");
                GpuPlaybackController ctrl;
                ctrl.set_window_invalidate_fn(&test_window_invalidate_cb);
                s_inv_calls.store(0, std::memory_order_relaxed);
                ctrl.debug_seed_playing_session_for_test(0xD0C3ULL, scope);
                const void* off_ptr = reinterpret_cast<const void*>(static_cast<uintptr_t>(0xABCDEF03u));
                bool expect_settle = false;
                ctrl.debug_invoke_fallback_to_stock_for_test(0xD0C3ULL, pres, false, false, off_ptr, expect_settle);
                ctrl.debug_set_last_settle_reinv_ms_for_test(GetTickCount64());
                const int before = s_inv_calls.load(std::memory_order_relaxed);
                ctrl.force_immediate_settle(pres, msg_h);
                ctrl.force_immediate_settle(pres, msg_h);
                chk(ctrl.phase() == gp::SessionPhase::SettlePaint &&
                    s_inv_calls.load(std::memory_order_relaxed) == before + 1,
                    "F19 force_immediate_settle issues single immediate SettlePaint invalidation without spinning");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F19 presenter half: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F20: should_expand_dirty_overlay_clear only expands partial rects on guide draw, settle blit, or full clears
    {
        const int32_t dab[4]  = { 100, 100, 164, 164 };
        const int32_t full[4] = { 0, 0, 2832, 1786 };
        chk(!should_expand_dirty_overlay_clear(false, false, dab, 2832, 1786),
            "F20 partial brush-dab ClearRect outside guide draw / settle does not wipe full overlay");
        chk(should_expand_dirty_overlay_clear(true, false, dab, 2832, 1786),
            "F20 guide-view ClearRect expands full bounds");
        chk(should_expand_dirty_overlay_clear(false, true, dab, 2832, 1786),
            "F20 settle-blit ClearRect expands full bounds");
        chk(should_expand_dirty_overlay_clear(false, false, full, 2832, 1786),
            "F20 full-viewport ClearRect remains expanded");
    }

    // F21: should_reengage_gpu_during_settle blocks stale grace tails while allowing fresh input
    {
        chk(!should_reengage_gpu_during_settle(true, false),
            "F21 stale grace tail does not re-engage GPU during settle");
        chk(should_reengage_gpu_during_settle(true, true),
            "F21 fresh gesture input re-engages GPU during settle");
        chk(!should_reengage_gpu_during_settle(false, true),
            "F21 want_gpu=false never re-engages GPU during settle");
    }

    // F22: should_defer_pan_for_brush_commit guards Idle pan start during post-stroke commit window
    {
        chk(should_defer_pan_for_brush_commit(true, 1000ULL, 960ULL, 50ULL),
            "F22 Idle pan within 50ms of brush write is deferred");
        chk(should_defer_pan_for_brush_commit(true, 1050ULL, 1000ULL, 50ULL),
            "F22 Idle pan at exact 50ms boundary is deferred");
        chk(!should_defer_pan_for_brush_commit(true, 1051ULL, 1000ULL, 50ULL),
            "F22 Idle pan past 50ms boundary proceeds");
        chk(!should_defer_pan_for_brush_commit(false, 1000ULL, 990ULL, 50ULL),
            "F22 already-Playing session is not deferred by brush-commit guard");
        chk(!should_defer_pan_for_brush_commit(true, 1000ULL, 0ULL, 50ULL),
            "F22 zero last_brush_write_ms never defers pan");
        chk(!should_defer_pan_for_brush_commit(true, 990ULL, 1000ULL, 50ULL),
            "F22 clock behind last_brush_write_ms never defers pan");
    }

    // F23: Headless WARP read_color_tile failure increments read_failures & tiles_deferred and clears on retry
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* dctx = nullptr;
        if (HMODULE h11 = LoadLibraryW(L"d3d11.dll")) {
            if (auto fn_create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"))) {
                const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
                D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
                if (FAILED(fn_create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2u, D3D11_SDK_VERSION, &dev, &got, &dctx))) {
                    dev = nullptr; dctx = nullptr;
                }
            }
        }
        if (dev && dctx) {
            struct ToggleFailSource final : gp::TileDataSource {
                bool fail_reads = true;
                bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, gp::TileIdentity& out) const noexcept override {
                    if (tile.x != 0 || tile.y != 0) return false;
                    out.tb_ptr = static_cast<uintptr_t>(sd.stable_key);
                    out.epoch  = 1ULL + static_cast<uint64_t>(lod.k) * 10ULL;
                    return true;
                }
                bool read_color_tile(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, uint32_t* dst, uint32_t stride, gp::TileReadMeta& meta) noexcept override {
                    if (fail_reads) return false;
                    if (!peek_color_identity(sd, lod, tile, meta.id)) return false;
                    for (int y = 0; y < 256; ++y) {
                        uint32_t* row = dst + static_cast<size_t>(y) * stride;
                        for (int x = 0; x < 256; ++x) row[x] = 0xFF2288EEu;
                    }
                    meta.uniform = false; meta.all_opaque = true; meta.all_empty = false;
                    return true;
                }
                bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
                bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
            } src;

            gp::SurfaceTable tbl{};
            gp::SurfaceDesc sd{};
            sd.stable_key = 0xF2301ULL;
            sd.num_levels = 1u;
            sd.levels[0].valid = true; sd.levels[0].w = 256; sd.levels[0].h = 256;
            sd.levels[0].tiles_x = 1; sd.levels[0].tiles_y = 1;
            sd.bbox_x0 = 0; sd.bbox_y0 = 0; sd.bbox_x1 = 256; sd.bbox_y1 = 256;
            sd.occ = gp::OccPyramid::from_fn(1, 1, [](int32_t, int32_t) { return true; });
            const gp::SurfaceId sid = tbl.upsert(sd);

            gp::FrameScene sc{};
            sc.canvas_w = 256; sc.canvas_h = 256; sc.doc_id = 0xF2302ULL;
            gp::LayerState paper{}; paper.kind = gp::NodeKind::Paper; paper.paper_bgr = 0x00FFFFFFu; paper.opacity = 256u; paper.layer_id = 1ULL;
            gp::LayerState layer{}; layer.kind = gp::NodeKind::Raster; layer.color = sid; layer.opacity = 256u; layer.layer_id = 2ULL;
            sc.layers = { paper, layer };

            gp::EngineVramConfig vram{};
            vram.caps   = gp::FrameWindowCaps{ 2048, 2048 };
            vram.lut_mb = 0u;
            const uint64_t budget = (104ULL << 20) + gp::frame_window_bytes(vram.caps);
            gp::GpuPlaybackEngine eng;
            chk(eng.init(dev, dctx, 201ULL, budget, vram), "F23 WARP eng init");
            const gp::ViewWindow win{ gp::Lod{ 0u }, 256, 256, gp::TileXY{ 0, 0 }, gp::TileXY{ 1, 1 } };
            const gp::CompileOptions opt{ true, false, false, false };
            auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };

            const auto r1 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r1.ok && !r1.exact && r1.has_missing_content &&
                r1.stats.tiles_deferred > 0u && r1.stats.read_failures > 0u,
                "F23 Frame 1 read failure reports tiles_deferred>0, read_failures>0, !exact, has_missing_content");
            chk(should_fallback_on_armed_read_failure(true, r1.stats.read_failures) &&
                !should_fallback_on_armed_read_failure(false, r1.stats.read_failures),
                "F23 should_fallback_on_armed_read_failure only triggers while Armed");

            src.fail_reads = false;
            const auto r2 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r2.ok && r2.exact && !r2.has_missing_content && r2.stats.read_failures == 0u,
                "F23 Frame 2 retry succeeds cleanly with read_failures=0 and exact=true");

            eng.release_all();
            dctx->Release();
            dev->Release();
        } else {
            std::printf("  [SKIP] F23 read failure test: no D3D11 WARP device\n");
        }
    }

    // F24: GpuTileEpochTable::read_write_seq monotonic tracking + is_native_mip_write_seq_stale
    {
        auto* tbl = new GpuTileEpochTable();
        tbl->add_extra_user();
        uint8_t dummy_mip[8]{};
        uint8_t dummy_l0[8]{};
        const void* mip_te = &dummy_mip[0];
        const void* l0_te  = &dummy_l0[0];
        // Ensure distinct hash buckets for this test
        if (GpuTileEpochTable::hash_ptr(mip_te) == GpuTileEpochTable::hash_ptr(l0_te)) {
            l0_te = &dummy_l0[1];
        }

        chk(tbl->read_write_seq(mip_te) == 0ULL && tbl->read_write_seq(l0_te) == 0ULL &&
            !is_native_mip_write_seq_stale(0ULL, 0ULL),
            "F24 untouched tile sequences start at 0 and are not stale");
        tbl->bump(l0_te);
        const uint64_t s1 = tbl->read_write_seq(l0_te);
        chk(s1 > 0ULL && is_native_mip_write_seq_stale(tbl->read_write_seq(mip_te), s1),
            "F24 L0 bump makes un-bumped mip stale");
        tbl->bump(mip_te);
        const uint64_t s2 = tbl->read_write_seq(mip_te);
        chk(s2 > s1 && !is_native_mip_write_seq_stale(s2, s1),
            "F24 mip bump after L0 bump marks mip fresh");
        tbl->bump(l0_te);
        const uint64_t s3 = tbl->read_write_seq(l0_te);
        chk(s3 > s2 && is_native_mip_write_seq_stale(s2, s3),
            "F24 subsequent L0 bump marks mip stale again");
        tbl->remove_extra_user();
        delete tbl;
    }

    // F25: Headless WARP PagePool::stale_tile_fallbacks increments on step-3 stale resident fallback
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* dctx = nullptr;
        if (HMODULE h11 = LoadLibraryW(L"d3d11.dll")) {
            if (auto fn_create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"))) {
                const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
                D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
                if (FAILED(fn_create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2u, D3D11_SDK_VERSION, &dev, &got, &dctx))) {
                    dev = nullptr; dctx = nullptr;
                }
            }
        }
        if (dev && dctx) {
            struct StaleFallbackSrc final : gp::TileDataSource {
                uint64_t epoch = 1ULL;
                bool fail_reads = false;
                bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod, gp::TileXY tile, gp::TileIdentity& out) const noexcept override {
                    if (tile.x != 0 || tile.y != 0) return false;
                    out.tb_ptr = static_cast<uintptr_t>(sd.stable_key);
                    out.epoch  = epoch;
                    return true;
                }
                bool read_color_tile(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, uint32_t* dst, uint32_t stride, gp::TileReadMeta& meta) noexcept override {
                    if (fail_reads) return false;
                    if (!peek_color_identity(sd, lod, tile, meta.id)) return false;
                    for (int y = 0; y < 256; ++y) {
                        uint32_t* row = dst + static_cast<size_t>(y) * stride;
                        for (int x = 0; x < 256; ++x) row[x] = 0xFF44AA55u;
                    }
                    meta.uniform = false; meta.all_opaque = true; meta.all_empty = false;
                    return true;
                }
                bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
                bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
            } src;

            gp::SurfaceTable tbl{};
            gp::SurfaceDesc sd{};
            sd.stable_key = 0xF2501ULL;
            sd.num_levels = 1u;
            sd.levels[0].valid = true; sd.levels[0].w = 256; sd.levels[0].h = 256;
            sd.levels[0].tiles_x = 1; sd.levels[0].tiles_y = 1;
            sd.bbox_x0 = 0; sd.bbox_y0 = 0; sd.bbox_x1 = 256; sd.bbox_y1 = 256;
            sd.occ = gp::OccPyramid::from_fn(1, 1, [](int32_t, int32_t) { return true; });
            const gp::SurfaceId sid = tbl.upsert(sd);

            gp::FrameScene sc{};
            sc.canvas_w = 256; sc.canvas_h = 256; sc.doc_id = 0xF2502ULL;
            gp::LayerState paper{}; paper.kind = gp::NodeKind::Paper; paper.paper_bgr = 0x00FFFFFFu; paper.opacity = 256u; paper.layer_id = 1ULL;
            gp::LayerState layer{}; layer.kind = gp::NodeKind::Raster; layer.color = sid; layer.opacity = 256u; layer.layer_id = 2ULL;
            sc.layers = { paper, layer };

            gp::EngineVramConfig vram{};
            vram.caps   = gp::FrameWindowCaps{ 2048, 2048 };
            vram.lut_mb = 0u;
            const uint64_t budget = (104ULL << 20) + gp::frame_window_bytes(vram.caps);
            gp::GpuPlaybackEngine eng;
            chk(eng.init(dev, dctx, 202ULL, budget, vram), "F25 WARP eng init");
            const gp::ViewWindow win{ gp::Lod{ 0u }, 256, 256, gp::TileXY{ 0, 0 }, gp::TileXY{ 1, 1 } };
            const gp::CompileOptions opt{ true, false, false, false };
            auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };

            const auto r1 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r1.ok && r1.exact && eng.stale_tile_fallbacks() == 0ULL,
                "F25 Frame 1 uploads epoch 1 cleanly with zero stale fallbacks");

            src.epoch = 2ULL;
            src.fail_reads = true;
            const auto r2 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r2.ok && !r2.exact && r2.stats.read_failures > 0u &&
                r2.stats.tiles_deferred > 0u && eng.stale_tile_fallbacks() > 0ULL,
                "F25 Frame 2 failing epoch 2 increments stale_tile_fallbacks, read_failures, and tiles_deferred");

            eng.release_all();
            dctx->Release();
            dev->Release();
        } else {
            std::printf("  [SKIP] F25 stale fallback test: no D3D11 WARP device\n");
        }
    }

    // F26: should_clear_vp_timers_on_space_up keeps timers alive during Space-released-before-LMB drags
    {
        chk(!should_clear_vp_timers_on_space_up(true, false, true),
            "F26 Space up while LMB vp-drag latched keeps timers alive");
        chk(should_clear_vp_timers_on_space_up(false, false, false),
            "F26 Space up with nothing held clears timers");
        chk(!should_clear_vp_timers_on_space_up(false, true, false),
            "F26 Space up while MMB held keeps timers alive");
        chk(should_clear_vp_timers_on_space_up(true, false, false),
            "F26 Space up while non-vp LMB held clears timers");
    }

    // F27: should_keydown_invalidate_e82_scene filters tool-key auto-repeat while preserving edits/Ctrl shortcuts
    {
        chk(!should_keydown_invalidate_e82_scene(VK_SPACE, false, false) &&
            !should_keydown_invalidate_e82_scene(VK_CONTROL, false, true) &&
            !should_keydown_invalidate_e82_scene(VK_SHIFT, false, false) &&
            !should_keydown_invalidate_e82_scene(VK_MENU, false, false),
            "F27 modifier and Space keys never invalidate E82 scene");
        chk(should_keydown_invalidate_e82_scene('R', false, false) &&
            should_keydown_invalidate_e82_scene('Z', false, false) &&
            should_keydown_invalidate_e82_scene('H', false, false),
            "F27 initial press of R/Z/H invalidates E82 scene");
        chk(!should_keydown_invalidate_e82_scene('R', true, false) &&
            !should_keydown_invalidate_e82_scene('Z', true, false) &&
            !should_keydown_invalidate_e82_scene('H', true, false),
            "F27 auto-repeat of held R/Z/H does not thrash E82 scene");
        chk(should_keydown_invalidate_e82_scene(VK_PRIOR, true, false) &&
            should_keydown_invalidate_e82_scene(VK_NEXT, true, false) &&
            should_keydown_invalidate_e82_scene(VK_DELETE, true, false) &&
            should_keydown_invalidate_e82_scene(VK_LEFT, true, false),
            "F27 repeatable nav/edit keys invalidate E82 scene");
        chk(should_keydown_invalidate_e82_scene('Z', true, true),
            "F27 held Ctrl+Z auto-repeat invalidates E82 scene");
    }

    // F28: Pointer-tagged 4-way GpuTileEpochTable collision & UI-write isolation
    {
        auto* tbl = new GpuTileEpochTable();
        tbl->add_extra_user();
        auto* pool = new uint8_t[200000]{};
        const void* l0_te = &pool[0];
        const size_t target_set = GpuTileEpochTable::hash_ptr(l0_te) & GpuTileEpochTable::kSeqMask;
        const void* mip_te = nullptr;
        const void* ui_te = nullptr;
        const void* other_te = nullptr;
        for (size_t i = 1u; i < 200000u; ++i) {
            const void* cand = &pool[i];
            if ((GpuTileEpochTable::hash_ptr(cand) & GpuTileEpochTable::kSeqMask) != target_set) continue;
            if (!mip_te)        mip_te = cand;
            else if (!ui_te)    ui_te = cand;
            else if (!other_te) { other_te = cand; break; }
        }
        chk(mip_te && ui_te && other_te, "F28 found colliding addresses in same seq_table set");
        if (mip_te && ui_te && other_te) {
            tbl->bump(l0_te, true);
            tbl->bump(ui_te, false);
            tbl->bump(other_te, true);
            const uint64_t l0_seq  = tbl->read_write_seq(l0_te);
            const uint64_t mip_seq = tbl->read_write_seq(mip_te);
            const uint64_t ui_seq  = tbl->read_write_seq(ui_te);
            chk(mip_seq == 0ULL && ui_seq == 0ULL && l0_seq > 0ULL &&
                is_native_mip_write_seq_stale(mip_seq, l0_seq),
                "F28 tagged 4-way seq_table isolates colliding and UI writes");
        }
        tbl->remove_extra_user();
        delete[] pool;
        delete tbl;
    }

    // F29: Headless WARP PagePool::stale_tile_fallbacks counts displayed frames only (no Pass-1 noise)
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* dctx = nullptr;
        if (HMODULE h11 = LoadLibraryW(L"d3d11.dll")) {
            if (auto fn_create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"))) {
                const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
                D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
                if (FAILED(fn_create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2u, D3D11_SDK_VERSION, &dev, &got, &dctx))) {
                    dev = nullptr; dctx = nullptr;
                }
            }
        }
        if (dev && dctx) {
            struct PassIsolateSrc final : gp::TileDataSource {
                uint64_t epoch = 1ULL;
                bool fail_reads = false;
                bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod, gp::TileXY tile, gp::TileIdentity& out) const noexcept override {
                    if (tile.x != 0 || tile.y != 0) return false;
                    out.tb_ptr = static_cast<uintptr_t>(sd.stable_key);
                    out.epoch  = epoch;
                    return true;
                }
                bool read_color_tile(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, uint32_t* dst, uint32_t stride, gp::TileReadMeta& meta) noexcept override {
                    if (fail_reads) return false;
                    if (!peek_color_identity(sd, lod, tile, meta.id)) return false;
                    for (int y = 0; y < 256; ++y) {
                        uint32_t* row = dst + static_cast<size_t>(y) * stride;
                        for (int x = 0; x < 256; ++x) row[x] = 0xFF55BB77u;
                    }
                    meta.uniform = false; meta.all_opaque = true; meta.all_empty = false;
                    return true;
                }
                bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
                bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
            } src;

            gp::SurfaceTable tbl{};
            gp::SurfaceDesc sd{};
            sd.stable_key = 0xF2901ULL;
            sd.num_levels = 1u;
            sd.levels[0].valid = true; sd.levels[0].w = 256; sd.levels[0].h = 256;
            sd.levels[0].tiles_x = 1; sd.levels[0].tiles_y = 1;
            sd.bbox_x0 = 0; sd.bbox_y0 = 0; sd.bbox_x1 = 256; sd.bbox_y1 = 256;
            sd.occ = gp::OccPyramid::from_fn(1, 1, [](int32_t, int32_t) { return true; });
            const gp::SurfaceId sid = tbl.upsert(sd);

            gp::FrameScene sc{};
            sc.canvas_w = 256; sc.canvas_h = 256; sc.doc_id = 0xF2902ULL;
            gp::LayerState paper{}; paper.kind = gp::NodeKind::Paper; paper.paper_bgr = 0x00FFFFFFu; paper.opacity = 256u; paper.layer_id = 1ULL;
            gp::LayerState layer{}; layer.kind = gp::NodeKind::Raster; layer.color = sid; layer.opacity = 256u; layer.layer_id = 2ULL;
            sc.layers = { paper, layer };

            gp::EngineVramConfig vram{};
            vram.caps   = gp::FrameWindowCaps{ 2048, 2048 };
            vram.lut_mb = 0u;
            const uint64_t budget = (104ULL << 20) + gp::frame_window_bytes(vram.caps);
            gp::GpuPlaybackEngine eng;
            chk(eng.init(dev, dctx, 203ULL, budget, vram), "F29 WARP eng init");
            const gp::ViewWindow win{ gp::Lod{ 0u }, 256, 256, gp::TileXY{ 0, 0 }, gp::TileXY{ 1, 1 } };
            const gp::CompileOptions opt{ true, false, false, false };
            auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };

            const auto r1 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r1.ok && r1.exact && eng.stale_tile_fallbacks() == 0ULL,
                "F29 Frame 1 uploads epoch 1 with stale_tile_fallbacks == 0");

            src.epoch = 2ULL;
            src.fail_reads = false;
            const auto r2 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r2.ok && r2.exact && eng.stale_tile_fallbacks() == 0ULL,
                "F29 Frame 2 Pass-1 stale replaced by Pass-2 keeps stale_tile_fallbacks == 0");

            src.epoch = 3ULL;
            src.fail_reads = true;
            const auto r3 = eng.render(sc, tbl, win, src, 100u, opt, true, seq);
            chk(r3.ok && !r3.exact && eng.stale_tile_fallbacks() > 0ULL,
                "F29 Frame 3 displayed stale fallback increments stale_tile_fallbacks");

            eng.release_all();
            dctx->Release();
            dev->Release();
        } else {
            std::printf("  [SKIP] F29 stale pass isolation test: no D3D11 WARP device\n");
        }
    }

    // F30: classify_window_overlay_line_capture handles strict, expanded intersecting, and outside-viewport clips
    {
        int32_t out[4]{};
        const auto c1 = classify_window_overlay_line_capture(
            524, 116, 3356, 1902, 524, 116, 3356, 1902,
            600.0f, 200.0f, 900.0f, 500.0f, 2, out);
        chk(c1 == WinOverlayLineCapture::CaptureAndSwallow,
            "F30 strict inside clip captures and swallows");

        const auto c2 = classify_window_overlay_line_capture(
            509, 81, 3356, 1902, 524, 116, 3356, 1902,
            600.0f, 200.0f, 900.0f, 500.0f, 2, out);
        chk(c2 == WinOverlayLineCapture::CaptureAndPassThrough &&
            out[0] == 524 && out[1] == 116 && out[2] == 3356 && out[3] == 1902,
            "F30 expanded clip with viewport line captures clamped rect and passes through");

        const auto c3 = classify_window_overlay_line_capture(
            509, 81, 3356, 1902, 524, 116, 3356, 1902,
            510.0f, 200.0f, 520.0f, 200.0f, 1, out);
        chk(c3 == WinOverlayLineCapture::PassThroughOnly,
            "F30 expanded clip with ruler tick outside viewport passes through only");
    }

    // F31: should_abort_settle_on_scope_change catches panel expand/collapse shifts (>2 px)
    {
        const D3D11FlipRect mounted{ 313, 81, 3356, 1872 };
        const D3D11FlipRect same_jitter{ 315, 81, 3354, 1872 };
        const D3D11FlipRect shrunk{ 509, 81, 3356, 1872 };
        const D3D11FlipRect empty_rc{};
        chk(!should_abort_settle_on_scope_change(mounted, mounted), "F31 identical scope does not abort settle");
        chk(!should_abort_settle_on_scope_change(mounted, same_jitter), "F31 <=2px jitter does not abort settle");
        chk(should_abort_settle_on_scope_change(mounted, shrunk), "F31 panel expand x0 313->509 aborts settle");
        chk(!should_abort_settle_on_scope_change(mounted, empty_rc), "F31 empty clip does not abort settle");
    }

    // F32: should_defer_mounted_lease_reshape defers reshape only while PlaybackLease is mounted
    {
        chk(D3D11FlipPresenter::should_defer_mounted_lease_reshape(true, true, true),
            "F32 mounted PlaybackLease with geometry change defers reshape");
        chk(!D3D11FlipPresenter::should_defer_mounted_lease_reshape(true, false, true),
            "F32 unmounted PlaybackLease reshapes immediately");
        chk(!D3D11FlipPresenter::should_defer_mounted_lease_reshape(false, true, true),
            "F32 ViewportFlip reshapes immediately");
        chk(!D3D11FlipPresenter::should_defer_mounted_lease_reshape(true, true, false),
            "F32 unchanged geometry does not defer reshape");
    }

    // F33: should_check_l0_for_native_mip bounds L0 scans & GpuTileEpochTable tracks seq_evictions
    {
        chk(!should_check_l0_for_native_mip(0u, 1), "F33 lk=0 skips L0 check");
        chk(should_check_l0_for_native_mip(1u, 4), "F33 lk=1 valid span checks L0");
        chk(should_check_l0_for_native_mip(4u, 256), "F33 lk=4 span=256 checks L0");
        chk(!should_check_l0_for_native_mip(7u, 16384), "F33 huge span>4096 conservatively rejects native mip");

        auto* tbl = new GpuTileEpochTable();
        tbl->active.store(true, std::memory_order_release);
        const uintptr_t base = 0x10000000ULL;
        const size_t target_set = GpuTileEpochTable::hash_ptr(reinterpret_cast<const void*>(base)) & GpuTileEpochTable::kSeqMask;
        const void* ptrs[5]{ reinterpret_cast<const void*>(base), nullptr, nullptr, nullptr, nullptr };
        size_t found = 1u;
        for (size_t step = 1u; step < 500000u && found < 5u; ++step) {
            const void* cand = reinterpret_cast<const void*>(base + step * 72u);
            if ((GpuTileEpochTable::hash_ptr(cand) & GpuTileEpochTable::kSeqMask) == target_set) {
                ptrs[found++] = cand;
            }
        }
        chk(found == 5u, "F33 found 5 colliding addresses in same 4-way set");
        if (found == 5u) {
            for (size_t i = 0u; i < 4u; ++i) tbl->bump(ptrs[i], true);
            chk(tbl->seq_evictions.load(std::memory_order_relaxed) == 0ULL,
                "F33 first 4 distinct entries fit without eviction");
            tbl->bump(ptrs[4], true);
            chk(tbl->seq_evictions.load(std::memory_order_relaxed) == 1ULL,
                "F33 5th distinct entry in same 4-way set increments seq_evictions");
        }
        delete tbl;
    }

    // F34: ScreenBlitMtEngine::can_diff_scan_for_clip_type allows diff-scan only on SIMPLEREGION
    {
        chk(ScreenBlitMtEngine::can_diff_scan_for_clip_type(SIMPLEREGION),
            "F34 SIMPLEREGION allows diff-scan");
        chk(!ScreenBlitMtEngine::can_diff_scan_for_clip_type(COMPLEXREGION),
            "F34 COMPLEXREGION bypasses diff-scan");
        chk(!ScreenBlitMtEngine::can_diff_scan_for_clip_type(NULLREGION),
            "F34 NULLREGION bypasses diff-scan");
        chk(!ScreenBlitMtEngine::can_diff_scan_for_clip_type(ERROR),
            "F34 ERROR bypasses diff-scan");
    }

    // F35: should_preserve_active_playback_lease_on_reentry rejects small dirty rect when vp_matrix_moved
    {
        GpuViewportFrameParams vp{};
        vp.active = true;
        vp.is_playback_lease = true;
        vp.clip_x0 = 313; vp.clip_y0 = 81; vp.clip_x1 = 3356; vp.clip_y1 = 1872;
        const int32_t tiny_dirty[4]{ 600, 300, 700, 400 };
        chk(!should_preserve_active_playback_lease_on_reentry(
                true, true, true, true, 7ULL, 7ULL, 3ULL, 3ULL, tiny_dirty, vp),
            "F35 vp_matrix_moved on tiny dirty rect invalidates preserved lease");
        chk(should_preserve_active_playback_lease_on_reentry(
                true, true, true, false, 7ULL, 7ULL, 3ULL, 3ULL, tiny_dirty, vp),
            "F35 unchanged transform on tiny dirty rect still preserves lease");
    }

    // F36: GpuTileEpochTable::read_write_seq_or_evict watermark catches evicted L0 child writes
    {
        auto* tbl = new GpuTileEpochTable();
        tbl->active.store(true, std::memory_order_release);
        const uintptr_t base = 0x20000000ULL;
        const size_t target_set = GpuTileEpochTable::hash_ptr(reinterpret_cast<const void*>(base)) & GpuTileEpochTable::kSeqMask;
        const void* ptrs[6]{ reinterpret_cast<const void*>(base), nullptr, nullptr, nullptr, nullptr, nullptr };
        size_t found = 1u;
        for (size_t step = 1u; step < 500000u && found < 6u; ++step) {
            const void* cand = reinterpret_cast<const void*>(base + step * 72u);
            if ((GpuTileEpochTable::hash_ptr(cand) & GpuTileEpochTable::kSeqMask) == target_set) {
                ptrs[found++] = cand;
            }
        }
        chk(found == 6u, "F36 found 6 colliding addresses in same seq_table set");
        if (found == 6u) {
            for (size_t i = 0u; i < 5u; ++i) tbl->bump(ptrs[i], true); // evicts ptrs[0] (seq=1)
            bool from_ev = false;
            const uint64_t ev_seq = tbl->read_write_seq_or_evict(ptrs[0], from_ev);
            chk(from_ev && ev_seq >= 1ULL, "F36 evicted L0 entry returns watermark with from_ev=true");
            const uint64_t live_seq = tbl->read_write_seq_or_evict(ptrs[4], from_ev);
            chk(!from_ev && live_seq >= 5ULL, "F36 resident entry returns exact seq with from_ev=false");
        }
        delete tbl;
    }

    // F37: compute_sample16_diff ignores alpha & LSB jitter, detects real RGB differences
    {
        BbSample16 a{}, b{};
        a.valid = b.valid = true;
        for (int i = 0; i < 16; ++i) {
            a.bgra[i] = 0xFF806040u;
            b.bgra[i] = 0x0082613Fu; // alpha changed + +-2 RGB jitter
        }
        const BbDiff d0 = compute_sample16_diff(a, b, 8u);
        chk(d0.bad_pts == 0u && d0.max_ch == 2u, "F37 ignores alpha and <=2 LSB jitter");
        b.bgra[3] = 0xFFAA6040u;
        b.bgra[9] = 0xFF802040u;
        const BbDiff d1 = compute_sample16_diff(a, b, 8u);
        chk(d1.bad_pts == 2u && d1.max_ch >= 0x40u, "F37 flags 2 points with large RGB delta");
    }

    // F38: classify_blackbox_event distinguishes GPU_CPU, M6_DRIFT, FRAME0, POST500, and OK
    {
        const BbDiff ok{ 0u, 1u, 0u };
        const BbDiff bad{ 4u, 40u, 10u };
        chk(classify_blackbox_event(true, ok, true, true, ok, true, true, ok, true) == BbVerdict::Ok,
            "F38 clean probes classify OK");
        chk(classify_blackbox_event(true, ok, true, true, bad, true, false, ok, false) == BbVerdict::GpuCpuMismatch,
            "F38 settle diff with equal m6 classifies GPU_CPU");
        chk(classify_blackbox_event(true, ok, true, true, bad, false, false, ok, false) == BbVerdict::M6Drift,
            "F38 settle diff with changed m6 classifies M6_DRIFT");
        chk(classify_blackbox_event(true, bad, true, true, ok, true, false, ok, false) == BbVerdict::Frame0Mismatch,
            "F38 frame0 diff with equal m6 classifies FRAME0");
        chk(classify_blackbox_event(true, ok, true, true, ok, true, true, bad, true) == BbVerdict::PostSettleRefine,
            "F38 post-settle diff with unchanged inputs classifies POST500");
        chk(classify_blackbox_event(true, ok, true, true, ok, true, true, bad, false) == BbVerdict::Ok,
            "F38 post-settle diff with changed inputs stays OK");
    }

    // F39: FlickerBlackBox preserves sticky anomalies even after 40 clean settles
    {
        FlickerBlackBox bb;
        BbSample16 wpre{}, s0{}, slast{}, wpost{}, wnext{};
        wpre.valid = s0.valid = slast.valid = wpost.valid = wnext.valid = true;
        wpre.has_m6 = s0.has_m6 = slast.has_m6 = wpost.has_m6 = true;
        wpre.m6[0] = s0.m6[0] = slast.m6[0] = wpost.m6[0] = 1.0;
        for (int i = 0; i < 16; ++i) {
            wpre.bgra[i] = s0.bgra[i] = wpost.bgra[i] = wnext.bgra[i] = 0xFF404040u;
            slast.bgra[i] = 0xFF808080u;
        }
        wpost.ts_ms = 1000ULL;
        bb.on_pan_start(wpre, 0, 0, 0, 0);
        bb.on_frame0_presented(s0);
        bb.on_settle_captured(slast, wpost, 1u, 0u, 0u, 0u, 0, 0, 0, 0, 3u, 1u, 100u, 10u, 2u, 16u, 0u);
        for (int k = 0; k < 40; ++k) {
            bb.on_pan_start(wpre, 0, 0, 0, 0);
            bb.on_frame0_presented(s0);
            bb.on_settle_captured(wpost, wpost, 0u, 0u, 0u, 0u, 0, 0, 0, 0, 3u, static_cast<uint32_t>(k + 2), 100u, 10u, 2u, 16u, 0u);
        }
        const BbSnapshot snap = bb.snapshot();
        chk(snap.settles == 41ULL && snap.gpu_cpu == 1ULL && snap.clean_settles == 40ULL &&
            snap.anom_n == 1u && snap.anoms[0].verdict == BbVerdict::GpuCpuMismatch,
            "F39 sticky anomaly ring retains mismatch after 40 clean settles");
    }

    // F40: bb_m6_equal tolerance
    {
        BbSample16 a{}, b{};
        a.has_m6 = b.has_m6 = true;
        a.m6[0] = 1.0; b.m6[0] = 1.0005;
        chk(bb_m6_equal(a, b), "F40 within 1e-3 is equal");
        b.m6[0] = 1.01;
        chk(!bb_m6_equal(a, b), "F40 >1e-3 drift is not equal");
    }

    // F41: ScreenBlitMtEngine::sample_16_seh allocates full >=0x180-byte TileAcc buffer under /GS
    {
        chk(ScreenBlitMtEngine::kTileAccBufBytes >= 0x180u, "F41 kTileAccBufBytes >= 0x180");
        F41MockAccState::ctor_calls = 0u;
        F41MockAccState::dtor_calls = 0u;
        F41MockAccState::ctor_ok = false;
        F41MockAccState::dtor_ok = false;
        ScreenBlitMtEngine eng;
        eng.bind_test_fns(
            &F41MockAccState::get_w, &F41MockAccState::get_h, &F41MockAccState::get_bpc,
            &F41MockAccState::acc_ctor, &F41MockAccState::acc_dtor, &F41MockAccState::acc_lock,
            &F41MockAccState::acc_move, &F41MockAccState::acc_rgb);
        uint32_t out[16]{};
        int dummy_off = 0;
        const bool ok = eng.sample_16_seh(&dummy_off, 0, 0, 64, 64, out);
        bool px_ok = ok;
        for (int i = 0; i < 16; ++i) {
            if (out[i] != 0xFF332211u) px_ok = false;
        }
        chk(px_ok && F41MockAccState::ctor_ok && F41MockAccState::dtor_ok &&
            F41MockAccState::ctor_calls == 1u && F41MockAccState::dtor_calls == 1u,
            "F41 sample_16_seh writes full 0x180 TileAcc buffer cleanly with all 16 BGRA pixels");
    }

    // F42: Primary-monitor SettleLatchGate requires elapsed >= target_period_ms even when df >= 2
    {
        SettleLatchGate g{};
        g.arm(3000ULL, true, 200ULL, false, 17ULL);
        chk(!g.ready(3005ULL, true, 202ULL), "F42 primary rejects df=2 if elapsed=5ms < 17ms");
        chk(g.ready(3017ULL, true, 202ULL),  "F42 primary accepts df=2 once elapsed >= 17ms");
        chk(!should_run_sync_settle_timeout_on_msg(WM_PAINT), "F42 WM_PAINT excluded from sync settle timeout");
        chk(should_run_sync_settle_timeout_on_msg(WM_NULL),   "F42 WM_NULL still allowed for sync settle timeout");
    }

    // F43: is_stale_pre_gesture_settle_sample catches unchanged w_pre==w_post without false positives
    {
        BbSample16 wpre{}, slast{}, wpost_stale{}, wpost_fresh{}, wpost_guides{};
        wpre.valid = slast.valid = wpost_stale.valid = wpost_fresh.valid = wpost_guides.valid = true;
        for (int i = 0; i < 16; ++i) {
            wpre.bgra[i]        = 0xFF202020u;
            slast.bgra[i]       = (i < 6) ? 0xFFE0E0E0u : 0xFF202020u; // 6 pts moved by +192 levels
            wpost_stale.bgra[i] = 0xFF202020u; // unchanged pre-pan buffer!
            wpost_fresh.bgra[i] = (i < 6) ? 0xFFE0E0E0u : 0xFF202020u; // fresh CPU match
            wpost_guides.bgra[i]= (i < 6) ? 0xFF80A0C0u : 0xFF202020u; // fresh CPU with guide/grid diff vs GPU
        }
        chk(is_stale_pre_gesture_settle_sample(wpre, slast, wpost_stale),
            "F43 detects unchanged w_pre==w_post when GPU visibly moved");
        chk(!is_stale_pre_gesture_settle_sample(wpre, slast, wpost_fresh),
            "F43 accepts fresh matching w_post");
        chk(!is_stale_pre_gesture_settle_sample(wpre, slast, wpost_guides),
            "F43 zero false positives when w_post genuinely updated with guide/grid differences");
        // Small gesture (only 2 pts moved) never falsely rejects
        BbSample16 slast_tiny = wpre;
        slast_tiny.bgra[0] = 0xFFE0E0E0u; slast_tiny.bgra[1] = 0xFFE0E0E0u;
        chk(!is_stale_pre_gesture_settle_sample(wpre, slast_tiny, wpost_stale),
            "F43 does not false-reject when <4 probe points moved");
    }

    // F44: on_screen_blit_done rejects detach on stale_pre_gesture_pixels and keeps DComp mounted
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F44 created invisible popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F44 mounted PlaybackLease");
                GpuPlaybackController ctrl;
                ctrl.set_window_invalidate_fn(&test_window_invalidate_cb);
                ctrl.debug_seed_playing_session_for_test(0xD0C6ULL, scope);
                ctrl.on_play_stop(pres, msg_h);
                bool expect_settle = true;
                const RECT full_blit{ scope.x0, scope.y0, scope.x1, scope.y1 };
                ctrl.on_screen_blit_done(expect_settle, msg_h, nullptr, true, full_blit, pres, /*stale=*/true, /*rend_us=*/0u);
                chk(!expect_settle && !ctrl.has_pending_settle_detach() &&
                    ctrl.stats.diag_settle_stale_wpre.load(std::memory_order_relaxed) == 1ULL &&
                    ctrl.stats.diag_settle_blit_rend0.load(std::memory_order_relaxed) == 1ULL &&
                    pres.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease,
                    "F44 stale pre-gesture blit refuses detach and keeps PlaybackLease mounted");
                // Subsequent fresh blit succeeds cleanly
                expect_settle = true;
                ctrl.on_screen_blit_done(expect_settle, msg_h, nullptr, true, full_blit, pres, /*stale=*/false, /*rend_us=*/4500u);
                chk(!expect_settle && ctrl.has_pending_settle_detach(),
                    "F44 subsequent fresh covering blit arms pending settle detach cleanly");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F44 stale settle gate test: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F45: complete_armed_settle_latch_sync returns bool and allows 6 retries + 2 non-primary vblank waits
    {
        SettleLatchGate g{};
        g.arm(1000ULL, true, 100ULL, true, 17ULL);
        uint64_t now = 1005ULL, cf = 100ULL;
        bool has_cf = true;
        int flushes = 0, vblanks = 0;
        const bool ok_ready = complete_armed_settle_latch_sync(
            g, now, has_cf, cf, true,
            [&]() noexcept { ++flushes; now += 7ULL; cf += 1ULL; },
            [&]() noexcept -> bool { ++vblanks; now += 10ULL; return true; },
            [&](uint64_t&, bool&, uint64_t&) noexcept {});
        chk(ok_ready && vblanks == 2 && flushes >= 2 && flushes <= 6,
            "F45 non-primary sync latch reaches readiness with <=2 vblank waits");

        SettleLatchGate g_stall{};
        g_stall.arm(1000ULL, true, 100ULL, true, 34ULL);
        now = 1000ULL; cf = 100ULL; flushes = 0; vblanks = 0;
        const bool ok_stall = complete_armed_settle_latch_sync(
            g_stall, now, has_cf, cf, true,
            [&]() noexcept { ++flushes; },
            [&]() noexcept -> bool { ++vblanks; return true; },
            [&](uint64_t&, bool&, uint64_t&) noexcept {});
        chk(!ok_stall && flushes == 6 && vblanks == 2,
            "F45 stalled sync latch bounds at 6 flushes / 2 vblanks and returns false");
    }

    // F46: should_clear_vp_timers_on_nav_release unifies LMB/MMB/Space/Z/R release predicate
    {
        chk(should_clear_vp_timers_on_nav_release(false, false, false, false, false),
            "F46 all released clears timers");
        chk(should_clear_vp_timers_on_nav_release(false, false, true, false, false),
            "F46 Space held without LMB clears drag timers");
        chk(!should_clear_vp_timers_on_nav_release(true, false, true, false, false),
            "F46 active Space+LMB drag keeps timers");
        chk(!should_clear_vp_timers_on_nav_release(true, false, false, true, false),
            "F46 active Z/R vp_drag_lmb_hold keeps timers");
        chk(!should_clear_vp_timers_on_nav_release(false, true, false, false, false),
            "F46 active MMB drag keeps timers");
        chk(!should_clear_vp_timers_on_nav_release(false, false, false, false, true),
            "F46 smooth viewport animation keeps timers");
    }

    // F47: cached read_mirror_sample_16 + stale_reject_latched_ blocks fail-open detach on unsampled blit (Round 7 F2)
    {
        HWND msg_h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320,
                                     nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(msg_h != nullptr && IsWindow(msg_h), "F47 created invisible popup window");
        if (msg_h) {
            HeadlessCompBackend mb;
            CompositionHost host(&mb);
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            if (pres.ensure_device()) {
                const D3D11FlipRect scope{ 10, 20, 310, 300 };
                chk(pres.debug_attach_and_present_for_test(msg_h, scope, D3D11FlipPresenter::AttachOwner::PlaybackLease),
                    "F47 mounted PlaybackLease");
                // Cached readback returns the same 16 samples across multiple reads without failing open
                uint32_t seed_px[16]{};
                for (int i = 0; i < 16; ++i) seed_px[i] = 0xFF112200u + static_cast<uint32_t>(i);
                pres.debug_seed_mirror_sample_for_test(seed_px);
                uint32_t r1[16]{}, r2[16]{};
                chk(pres.read_mirror_sample_16(r1, false) && pres.read_mirror_sample_16(r2, false) &&
                    std::memcmp(r1, seed_px, sizeof(seed_px)) == 0 && std::memcmp(r2, seed_px, sizeof(seed_px)) == 0,
                    "F47 presenter read_mirror_sample_16 retains last valid GPU sample across repeated reads");

                GpuPlaybackController ctrl;
                ctrl.set_window_invalidate_fn(&test_window_invalidate_cb);
                ctrl.debug_seed_playing_session_for_test(0xD0C7ULL, scope);
                ctrl.on_play_stop(pres, msg_h);
                const RECT full_blit{ scope.x0, scope.y0, scope.x1, scope.y1 };
                // Blit 1: confirmed stale pre-gesture pixels -> rejects & latches stale_reject_latched_
                bool exp1 = true;
                ctrl.on_screen_blit_done(exp1, msg_h, nullptr, true, full_blit, pres, /*stale=*/true, /*rend_us=*/0u, /*has_gpu=*/true);
                chk(!exp1 && !ctrl.has_pending_settle_detach(), "F47 first stale blit rejects detach");
                // Blit 2: unavailable GPU sample -> MUST NOT fail open while stale_reject_latched_ is armed!
                bool exp2 = true;
                ctrl.on_screen_blit_done(exp2, msg_h, nullptr, true, full_blit, pres, /*stale=*/false, /*rend_us=*/0u, /*has_gpu=*/false);
                chk(!exp2 && !ctrl.has_pending_settle_detach() &&
                    ctrl.stats.diag_settle_stale_nosample.load(std::memory_order_relaxed) == 1ULL,
                    "F47 second blit with missing GPU sample does not fail open after stale reject");
                // Blit 3: valid fresh GPU sample -> clears latch and arms detach
                bool exp3 = true;
                ctrl.on_screen_blit_done(exp3, msg_h, nullptr, true, full_blit, pres, /*stale=*/false, /*rend_us=*/2500u, /*has_gpu=*/true);
                chk(!exp3 && ctrl.has_pending_settle_detach(), "F47 fresh sampled blit clears latch and arms detach");
                pres.shutdown(false);
            } else {
                std::printf("  [SKIP] F47 cached sample + latch test: no D3D11 device\n");
            }
            host.unmount_all(false);
            DestroyWindow(msg_h);
        }
    }

    // F48: bump_touched_epochs records write_seq ONLY at t.lod.k, never certifying unwritten coarse mips (Round 7 F6)
    {
        auto* tbl = new GpuTileEpochTable();
        tbl->add_extra_user();
        auto* fake_l0 = new uint8_t[4 * 0x48]{};
        auto* fake_l1 = new uint8_t[1 * 0x48]{};
        gp::SurfaceDesc sd{};
        sd.num_levels = 2u;
        sd.lazy_flags = gp::kLazyAlwaysEnsure;
        sd.levels[0].valid = true; sd.levels[0].tiles_x = 2; sd.levels[0].tiles_y = 2; sd.levels[0].te_beg = fake_l0;
        sd.levels[1].valid = true; sd.levels[1].tiles_x = 1; sd.levels[1].tiles_y = 1; sd.levels[1].te_beg = fake_l1;
        gp::MaterializeResult::Touched t{};
        t.lod = gp::Lod{ 0u };
        t.tx0 = 0; t.ty0 = 0; t.tx1 = 1; t.ty1 = 1;
        const uint32_t bumped = CspTileDataSource::bump_touched_epochs(sd, t, tbl);
        const uint64_t l0_seq = tbl->read_write_seq(fake_l0);
        const uint64_t l1_seq = tbl->read_write_seq(fake_l1);
        chk(bumped == 2u && l0_seq > 0ULL && l1_seq == 0ULL && is_native_mip_write_seq_stale(l1_seq, l0_seq),
            "F48 bump_touched_epochs bumps coarse epoch without certifying unwritten L1 write_seq as fresh");
        tbl->remove_extra_user();
        delete[] fake_l0;
        delete[] fake_l1;
        delete tbl;
    }

    // F49: FlickerBlackBox FRAME0 ignores cel/scroll changes and separates unsampled settles from clean (Round 7 F8)
    {
        FlickerBlackBox bb;
        BbSample16 wpre{};
        wpre.valid = true; wpre.has_m6 = true; wpre.has_scr = true;
        wpre.m6[0] = 1.0; wpre.m6[4] = 1.0; wpre.scr = 100LL; wpre.cgen = 10ULL; wpre.tseq = 5ULL;
        wpre.sc[0] = 0; wpre.sc[1] = 0; wpre.sc[2] = 512; wpre.sc[3] = 512;
        for (int i = 0; i < 16; ++i) wpre.bgra[i] = 0xFF202020u;
        bb.on_pan_start(wpre, 0, 0, 0, 0);

        // Cel change (cgen 10 -> 11) with different pixels MUST NOT classify as FRAME0 anomaly!
        BbSample16 s0_cel = wpre;
        s0_cel.cgen = 11ULL;
        for (int i = 0; i < 16; ++i) s0_cel.bgra[i] = 0xFFE0E0E0u;
        bb.on_frame0_presented(s0_cel);
        // Unsampled settle (s_last invalid) MUST count under unsampled_settles, NOT clean_settles!
        BbSample16 slast_inv{};
        BbSample16 wpost = s0_cel;
        bb.on_settle_captured(slast_inv, wpost, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1000, 16, 1, 16, 0);
        const BbSnapshot snap = bb.snapshot();
        chk(snap.frame0 == 0ULL && snap.f0_view_changed == 1ULL &&
            snap.clean_settles == 0ULL && snap.unsampled_settles == 1ULL && snap.anom_n == 0u,
            "F49 cel/scroll view change is not a FRAME0 anomaly and unsampled settle is not counted clean");

        // Scroll-only pan (scr 100 -> 200, identical m6/cgen/tseq) MUST also be f0_view_changed, not FRAME0!
        bb.on_pan_start(wpre, 0, 0, 0, 0);
        BbSample16 s0_scr = wpre;
        s0_scr.scr = 200LL;
        for (int i = 0; i < 16; ++i) s0_scr.bgra[i] = 0xFFE0E0E0u;
        bb.on_frame0_presented(s0_scr);
        BbSample16 slast_ok = s0_scr;
        bb.on_settle_captured(slast_ok, s0_scr, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 1000, 16, 1, 16, 0);
        const BbSnapshot snap2 = bb.snapshot();
        chk(snap2.frame0 == 0ULL && snap2.f0_view_changed == 2ULL &&
            snap2.clean_settles == 1ULL && snap2.unsampled_settles == 1ULL,
            "F49 scroll-only pan is f0_view_changed and valid matching settle increments clean_settles");
    }

    // F50: sample_16_seh SEH fault after TileAcc ctor/lock still runs TileAcc destructor (Round 7 F9)
    {
        static int s_f50_dtor_calls = 0;
        s_f50_dtor_calls = 0;
        auto fake_dim  = +[](void*) noexcept -> int32_t { return 256; };
        auto fake_bpc  = +[](void*) noexcept -> int32_t { return 1; };
        auto fake_ctor = +[](void* acc, void*) noexcept { std::memset(acc, 0, 0x180); };
        auto fake_dtor = +[](void*) noexcept { ++s_f50_dtor_calls; };
        auto fake_lock = +[](void*, int32_t, const int32_t*) noexcept -> int32_t { return 1; };
        auto fake_move = +[](void*, int32_t, int32_t) noexcept -> int32_t {
            volatile int* bad = nullptr;
            return *bad; // Trigger AV inside __try after ctor + lock!
        };
        auto fake_rgb  = +[](void*) noexcept -> uint8_t* { return nullptr; };
        ScreenBlitMtEngine mt;
        mt.debug_bind_probe_accessors_for_test(fake_dim, fake_dim, fake_bpc, fake_ctor, fake_dtor, fake_lock, fake_move, fake_rgb);
        uint32_t out_px[16]{};
        int dummy_off = 0;
        const bool ok = mt.sample_16_seh(&dummy_off, 0, 0, 256, 256, out_px);
        chk(!ok && s_f50_dtor_calls == 1 && mt.probe_seh_dtor_cleanups() == 1ULL,
            "F50 SEH fault inside sample_16_seh runs TileAcc destructor exactly once and increments cleanup counter");
    }

    // F51: preplanned tile failure compaction preserves failed wants & tail offset without duplicating (Round 7 F7)
    {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* dctx = nullptr;
        if (HMODULE h11 = LoadLibraryW(L"d3d11.dll")) {
            if (auto fn_create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"))) {
                const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
                D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
                if (FAILED(fn_create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2u, D3D11_SDK_VERSION, &dev, &got, &dctx))) {
                    dev = nullptr; dctx = nullptr;
                }
            }
        }
        if (dev && dctx) {
            struct PreplanFailSrc final : gp::TileDataSource {
                bool fail_t0 = true;
                uint32_t reads_t0 = 0u;
                bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod, gp::TileXY tile, gp::TileIdentity& out) const noexcept override {
                    out.tb_ptr = static_cast<uintptr_t>(sd.stable_key) + static_cast<uintptr_t>(tile.y * 8 + tile.x) * 72u;
                    out.epoch  = 1ULL;
                    return true;
                }
                bool read_color_tile(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY tile, uint32_t* dst, uint32_t stride, gp::TileReadMeta& meta) noexcept override {
                    if (tile.x == 0 && tile.y == 0) {
                        ++reads_t0;
                        if (fail_t0) return false;
                    }
                    if (!peek_color_identity(sd, lod, tile, meta.id)) return false;
                    for (int y = 0; y < 256; ++y) {
                        uint32_t* row = dst + static_cast<size_t>(y) * stride;
                        for (int x = 0; x < 256; ++x) row[x] = 0xFF3399CCu;
                    }
                    meta.uniform = false; meta.all_opaque = true; meta.all_empty = false;
                    return true;
                }
                bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
                bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
            } src;

            gp::SurfaceTable tbl{};
            gp::SurfaceDesc sd{};
            sd.stable_key = 0xF5101ULL;
            sd.num_levels = 1u;
            sd.levels[0].valid = true; sd.levels[0].w = 512; sd.levels[0].h = 512;
            sd.levels[0].tiles_x = 2; sd.levels[0].tiles_y = 2;
            sd.bbox_x0 = 0; sd.bbox_y0 = 0; sd.bbox_x1 = 512; sd.bbox_y1 = 512;
            sd.occ = gp::OccPyramid::from_fn(2, 2, [](int32_t, int32_t) { return true; });
            const gp::SurfaceId sid = tbl.upsert(sd);

            gp::FrameScene sc{};
            sc.canvas_w = 512; sc.canvas_h = 512; sc.doc_id = 0xF5102ULL;
            gp::LayerState paper{}; paper.kind = gp::NodeKind::Paper; paper.paper_bgr = 0x00FFFFFFu; paper.opacity = 256u; paper.layer_id = 1ULL;
            gp::LayerState layer{}; layer.kind = gp::NodeKind::Raster; layer.color = sid; layer.opacity = 256u; layer.layer_id = 2ULL;
            sc.layers = { paper, layer };

            gp::EngineVramConfig vram{};
            vram.caps   = gp::FrameWindowCaps{ 2048, 2048 };
            vram.lut_mb = 0u;
            const uint64_t budget = (104ULL << 20) + gp::frame_window_bytes(vram.caps);
            gp::GpuPlaybackEngine eng;
            chk(eng.init(dev, dctx, 204ULL, budget, vram), "F51 WARP eng init");
            const gp::ViewWindow win{ gp::Lod{ 0u }, 512, 512, gp::TileXY{ 0, 0 }, gp::TileXY{ 2, 2 } };
            const gp::CompileOptions opt{ true, false, false, false };
            auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };

            gp::GpuPlaybackEngine::PreplannedFrame pre{};
            chk(eng.prepare_async_preplan(sc, tbl, win, src, opt, pre), "F51 prepare_async_preplan");
            eng.run_async_preplan_cpu(pre, sc, tbl, src, seq);
            chk(pre.cpu_done && pre.staged_src_n == 4u && pre.staged.size() == 3u && pre.failed_wants.size() == 1u,
                "F51 run_async_preplan_cpu preserves staged_src_n=4, 3 succeeded, and 1 failed want");
            const auto r1 = eng.finish_preplanned_render(pre, sc, tbl, src, 100u, true, seq);
            chk(r1.ok && r1.stats.read_failures >= 1u && src.reads_t0 >= 2u,
                "F51 finish_preplanned_render retries failed tile (0,0) and accounts persistent read_failures");
            eng.release_all();
            dctx->Release();
            dev->Release();
        } else {
            std::printf("  [SKIP] F51 preplan failure compaction test: no D3D11 WARP device\n");
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Cel-Flip Flicker & Scrub-Delay Regression Suite (F1-F51 ALL OK)\n");
    } else {
        std::printf("  [FAIL] Cel-Flip Flicker & Scrub-Delay Regression Suite: %d failure(s)\n", fails);
    }
    return fails;
}

} // namespace cel_flip_flicker_tests
