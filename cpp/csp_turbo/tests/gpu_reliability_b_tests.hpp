#pragma once
// ============================================================================
// GPU reliability, part B (--gpu-rel-b; also in the default run):
//   B1 Timeline: a cel switch keeps the retained Body, every other Body change (edit, expand / collapse) drops it
//   B2 Timeline: a second Timeline window or another document never reaches the running lease
//   B3 Timeline: Temp Loop bars stay inside the claimed area (scrollbar and corner are holes)
//   B4 Timeline: a theme change redraws the Body
//   B5 Timeline: repeated present failures / watchdogs demote to the CPU; HRESULTs reach the device-loss route
//   B6 keyframe transforms: known-answer self-test, and a corrupted readback trips it
//   B7 keyframe transforms: adapter choice, software renderer refused, driver reset backs off and comes back
//   B8 keyframe transforms: layer cache key, tile bounds, format signature, out-of-memory paths
//   B9 integrated graphics: no RAM exemption, small budget; the 512 MB floor never exceeds the card's free memory
//   B10 four budget polls over the limit give the pools back at the next idle moment
// GPU work runs on Microsoft's software renderer (WARP) only. Included by test_and_bench.cpp after the Engine 83 suites
// (reuses their WARP / mock helpers).
// ============================================================================

namespace gpu_rel_b {

using namespace csp_turbo;
static constexpr uint64_t MB = 1ULL << 20;

// A Timeline without CSP: two view trees, synthetic caches, WARP and a mock DirectComposition backend.
struct FakeTimeline {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    e83_pr1::MockCompBackend mb;
    CompositionHost host{ &mb };
    TimelineGpu tg;
    tlg::LiveSample a, b;                 // a = the leased Timeline, b = a second window
    bool     gesture = true;
    int      lost_calls = 0;
    HRESULT  lost_hr = S_OK;
    uintptr_t next_cache = 0xCA0000u;
    int      csp_draws = 0;

    static void* ptr(uintptr_t v) { return reinterpret_cast<void*>(v); }
    static FakeTimeline* self(void* c) { return static_cast<FakeTimeline*>(c); }

    FakeTimeline(ID3D11Device* d, ID3D11DeviceContext* c) : dev(d), ctx(c) {
        a = e83_pr2::sample(0, 0, 420, 200);
        a.list = ptr(0x1000u); a.ruler = ptr(0x1100u); a.clip = ptr(0x1200u);
        a.ruler_cache = ptr(0xAB00u);
        a.body.reader = a.ruler_key.reader = ptr(0xD0C1u);
        b = e83_pr2::sample(500, 300, 300, 160);
        b.list = ptr(0x2000u); b.ruler = ptr(0x2100u); b.clip = ptr(0x2200u);
        b.body.sx = b.ruler_key.sx = 77;
        TimelineGpu::Deps deps{};
        deps.host = &host;
        deps.ctx = this;
        deps.device = [](void* p, TimelineGpu::DeviceRef& o) { o.dev = self(p)->dev; o.ctx = self(p)->ctx; o.gen = 1ULL; return o.dev != nullptr; };
        deps.device_lost = [](void* p, HRESULT hr) { ++self(p)->lost_calls; self(p)->lost_hr = hr; };
        deps.gesture_now = [](void* p) { return self(p)->gesture; };
        deps.sample = [](void* p, void* v) {
            FakeTimeline* f = self(p);
            return (v == f->a.ruler || v == f->a.clip) ? f->a : f->b;
        };
        deps.pull = [](void* p, View which, int32_t& w, int32_t& h, std::vector<uint8_t>& px) {
            const tlg::LiveSample& s = self(p)->a;
            const bool r = which == View::Ruler;
            w = r ? s.ruler_cw : s.body.cw;
            h = r ? s.ruler_ch : s.body.ch;
            px = r ? e83_pr2::make_ruler(w, h) : e83_pr2::make_body(w, h);
            return true;
        };
        tg.init(deps);
        TimelineGpu::Settings st{};
        st.parity_every = 0u;
        tg.on_settings_changed(st);
    }
    ~FakeTimeline() { tg.shutdown(); }

    // CSP's own Draw: an empty Body slot gets a new cache object.
    void draw(View v, tlg::LiveSample& s) {
        void* view = (v == View::Ruler) ? s.ruler : s.clip;
        if (tg.on_stock_draw(v, view) == Paint::Skip) return;
        s_drawing = this;
        if (tg.engaged()) tg.run_engaged_draw(v, view, nullptr, &csp_draw);
        else csp_draw(view, nullptr);
    }
    inline static FakeTimeline* s_drawing = nullptr;
    static void __fastcall csp_draw(void* view, void*) {
        FakeTimeline* f = s_drawing;
        ++f->csp_draws;
        if (view == f->a.clip && !f->a.body.cache) {
            const tlg::LiveSample full = e83_pr2::sample(0, 0, 420, 200);
            f->a.body.cache = ptr(f->next_cache += 0x100u);
            f->a.body.cw = full.body.cw; f->a.body.ch = full.body.ch;
        }
    }
    TimelineGpu::WindowBlit blit() const {
        TimelineGpu::WindowBlit w{};
        w.hwnd = a.hwnd; w.has_rc = true; w.rc = a.client;
        return w;
    }
    bool paint() {
        draw(View::Ruler, a);
        draw(View::Clip, a);
        const bool shown = tg.on_window_blit(blit());
        tg.on_window_blit_done(blit());
        return shown;
    }
    void clear_body_slot() { a.body.cache = nullptr; a.body.cw = a.body.ch = 0; }
    // One playback step: SetFrame, then CSP switches the active cels and empties the Body slot.
    void step(double frame) {
        tg.note_message_boundary();
        a.cursor.frame = frame;
        tg.note_set_frame();
        tg.notify(Change::Model, 0x110u);
        for (uint32_t m : { 0x0Eu, 0x06u, 0x04u }) tg.notify(Change::Model, m);
        clear_body_slot();
    }
    uint64_t bodies() const { return tg.stats().harvests_body.load(); }
    uint64_t rulers() const { return tg.stats().harvests_ruler.load(); }
};

// Request over a grid of opaque-ish tiles for the layer cache tests; counts tile reads outside the live grid.
struct GridSource {
    static constexpr size_t kTileBytes = 65536u + 2u * 262144u;   // alpha + two RGB planes (format-signature test)
    std::vector<uint8_t> px;
    int32_t tiles_x = 3, tiles_y = 2;
    int     out_of_grid = 0;
    std::vector<uint32_t> out;

    GridSource() : px(6u * kTileBytes) {
        for (size_t i = 0; i < px.size(); ++i) px[i] = static_cast<uint8_t>((i * 131u) ^ (i >> 9) ^ (i >> 16));
    }
    static GridSource* self(void* p) { return static_cast<GridSource*>(p); }
    const uint8_t* tile(int32_t tx, int32_t ty) const { return px.data() + static_cast<size_t>(ty * 3 + tx) * kTileBytes; }

    GpuBicubicResampleRequest request() {
        GpuBicubicResampleRequest r{};
        r.src_off = this;
        r.src_off_w = 768; r.src_off_h = 512; r.tiles_x = tiles_x; r.tiles_y = tiles_y;
        r.dst_off_w = 400; r.dst_off_h = 300;
        r.src_clip[2] = 512; r.src_clip[3] = 512;
        r.dst_bounds_d[2] = 400.0; r.dst_bounds_d[3] = 300.0;
        r.clip_rc = GpuRect{ 0, 0, 256, 256 }; r.layer_rc = GpuRect{ 0, 0, 400, 300 };
        r.scale_x = 512.0 / 400.0; r.scale_y = 512.0 / 300.0;
        r.off_x = -0.5 + 0.5 * r.scale_x; r.off_y = -0.5 + 0.5 * r.scale_y;
        r.lock_x1 = 768; r.lock_y1 = 512; r.vs_x1 = 512; r.vs_y1 = 512; r.clip_en = true;
        r.cb_ctx = this;
        r.fn_pin = [](void* p, int32_t tx, int32_t ty, const void** te, uintptr_t* tb, uintptr_t* meta) noexcept -> const uint8_t* {
            const uint8_t* t = self(p)->tile(tx, ty);
            *te = t; *tb = 1u; *meta = 0u;
            return t;
        };
        r.fn_unpin = [](void*, const void*) noexcept {};
        r.fn_peek = [](void* p, int32_t tx, int32_t ty, const void** te, uintptr_t* tb, uintptr_t* meta) noexcept {
            GridSource* s = self(p);
            if (tx >= s->tiles_x || ty >= s->tiles_y) ++s->out_of_grid;
            *te = s->tile(tx, ty); *tb = 1u; *meta = 0u;
        };
        r.fn_write_dst = [](void* p, const uint32_t* b, int32_t, int32_t, int32_t w, int32_t h) noexcept {
            self(p)->out.assign(b, b + static_cast<size_t>(w) * static_cast<size_t>(h));
        };
        return r;
    }
};

} // namespace gpu_rel_b

static int run_gpu_reliability_b_tests() {
    using namespace gpu_rel_b;
    std::printf("=== GPU RELIABILITY B: Timeline lease, keyframe transforms, video memory (B1..B10) ===\n");
    int fails = 0, checks = 0;
    auto chk = [&](bool cond, const char* msg) { ++checks; if (!cond) { std::printf("  [FAIL] GpuRelB: %s\n", msg); ++fails; } };
    GpuHealth& health = GpuHealth::get();
    health.configure(true, 3u, 600000u);
    health.retry();

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (!e83_pr2::make_warp(&dev, &ctx)) {
        std::printf("  [FAIL] GpuRelB: WARP device unavailable\n");
        return 1;
    }

    // ======================= B1: what may keep the retained Body =======================
    {
        chk(tlg::strip_cel_switch(0x0Eu, true) == 0x0Au && tlg::strip_cel_switch(0x04u, true) == 0u &&
            tlg::strip_cel_switch(0x0Eu, false) == 0x0Eu && tlg::strip_cel_switch(0x05u, true) == 0x05u,
            "B1 only a cel-switch mask inside SetFrame loses its Body bit");
        FakeTimeline f(dev, ctx);
        f.paint();
        chk(f.tg.phase() == tlg::Phase::Leased && f.bodies() == 1u && f.rulers() == 1u && f.tg.stats().presents.load() == 1u,
            "B1 the fake Timeline leases, harvests once and presents");
        const int draws0 = f.csp_draws;
        for (int i = 0; i < 60; ++i) { f.step(static_cast<double>(i)); f.paint(); }
        chk(f.bodies() == 1u && f.rulers() == 1u && f.csp_draws == draws0 && f.tg.stats().cel_strips.load() == 180u,
            "B1 60 playback steps with cel switches: 0 Body rebuilds, 0 CSP draws");
        // An edit while playing arrives in its own message with the very same mask.
        f.tg.note_message_boundary();
        f.tg.notify(Change::Model, 0x04u);
        f.clear_body_slot();
        f.paint();
        chk(f.bodies() == 2u && f.rulers() == 1u && f.tg.stats().gesture_body_edits.load() == 1u,
            "B1 an edit during playback (mask 0x04) rebuilds the Body once");
        f.paint();
        chk(f.bodies() == 2u, "B1 ... and the next frame reuses it");
        // CSP empties the slot without any notify: nobody vouches for the old pixels.
        f.clear_body_slot();
        f.paint();
        chk(f.bodies() == 3u, "B1 a Body slot emptied for an unknown reason is redrawn, not kept");
        f.tg.invalidate_sources();   // detour_tl_set_track_open_impl
        f.paint();
        chk(f.bodies() == 4u && f.rulers() == 2u, "B1 expand / collapse redraws Body and ruler");
        f.tg.tick(GetTickCount64());
        // CSP repaints only the track list before the next tick: the ruler's old cache must not count as current.
        f.tg.invalidate_sources();
        f.draw(View::Clip, f.a);
        (void)f.tg.on_window_blit(f.blit());
        f.tg.on_window_blit_done(f.blit());
        chk(f.rulers() == 2u && !f.tg.debug_state().ruler_valid, "B1 an old ruler cache is not taken for the new one");
        f.tg.tick(GetTickCount64());
        f.paint();
        chk(f.rulers() == 3u && f.tg.debug_state().ruler_valid && f.tg.debug_state().body_valid, "B1 ... and the next paint has both");
        // Off the UI thread: a request, applied at the next draw.
        TimelineGpu tg2;
        TimelineGpu::Deps d2{};
        d2.host = &f.host; d2.device = [](void*, TimelineGpu::DeviceRef&) { return false; };
        d2.ui_tid = [](void*) { return DWORD{ 0u }; };
        tg2.init(d2);
        tg2.debug_state().body_valid = tg2.debug_state().ruler_valid = true;
        tg2.invalidate_sources();
        const bool kept = tg2.debug_state().body_valid;
        tg2.tick(1000ULL);
        chk(kept && !tg2.debug_state().body_valid && !tg2.debug_state().ruler_valid, "B1 off-thread invalidate waits for the UI thread");
    }

    // ======================= B2: second window, other document =======================
    {
        FakeTimeline f(dev, ctx);
        f.paint();
        f.b.gates = tlg::kGateFloating;
        const uint64_t h0 = f.bodies();
        f.draw(View::Ruler, f.b);
        f.draw(View::Clip, f.b);
        chk(f.tg.phase() == tlg::Phase::Leased && f.tg.debug_last_sample().clip == f.a.clip && f.bodies() == h0 &&
            f.tg.stats().foreign_draws.load() == 2u, "B2 another Timeline window is drawn by CSP and changes nothing in the lease");
        f.gesture = false;
        f.tg.tick(GetTickCount64() + 1000ULL);
        chk(f.tg.phase() == tlg::Phase::Handoff && f.tg.debug_last_sample().ruler == f.a.ruler, "B2 the handoff still knows the leased views");
        f.draw(View::Ruler, f.b);
        f.draw(View::Clip, f.b);
        chk(f.tg.debug_state().ran_since_handoff == 0u, "B2 the other window's draws never count as the handoff's repaint");

        FakeTimeline g(dev, ctx);
        g.paint();
        g.a.body.reader = g.a.ruler_key.reader = FakeTimeline::ptr(0xD0C2u);
        g.paint();
        chk(g.bodies() == 2u && g.rulers() == 2u, "B2 another document's model with identical geometry redraws both views");
    }

    // ======================= B3: Temp Loop bars stay inside the claims =======================
    {
        tlg::LiveSample ls = e83_pr2::sample(40, 50, 460, 220);
        const e83_pr2::Rendered r = e83_pr2::build_frame(ls, true, 1, 32);   // OUT handle on the scrollbar column
        auto claimed = [&](int32_t x, int32_t y) {
            for (uint8_t i = 0; i < r.f.claims.n; ++i) {
                const RECT& c = r.f.claims.r[i];
                if (x >= c.left && x < c.right && y >= c.top && y < c.bottom) return true;
            }
            return false;
        };
        size_t bar_over_hole = 0;
        const RECT lim = tlg::rc_intersect(r.f.loop.clip, RECT{ 0, 0, r.f.w, r.f.h });
        for (uint8_t i = 0; i < r.f.loop.n; ++i) {
            const RECT p = tlg::rc_intersect(r.f.loop.p[i].rc, lim);
            for (int32_t y = p.top; y < p.bottom; ++y) for (int32_t x = p.left; x < p.right; ++x) bar_over_hole += claimed(x, y) ? 0u : 1u;
        }
        tlg::Renderer rd;
        std::vector<uint8_t> px;
        int32_t w = 0, h = 0;
        const bool ok = e83_pr2::gpu_render(dev, ctx, rd, r, false) && e83_pr2::readback(dev, ctx, rd.compose_texture(), px, w, h);
        size_t painted_holes = 0;
        for (int32_t y = 0; y < h; ++y) for (int32_t x = 0; x < w; ++x) {
            if (!claimed(x, y) && px[(static_cast<size_t>(y) * w + x) * 4u + 3u] != 0u) ++painted_holes;
        }
        std::printf("  [INFO] B3 Temp Loop: %zu bar px lie over a hole, %zu painted there\n", bar_over_hole, painted_holes);
        chk(ok && bar_over_hole > 0u && painted_holes == 0u, "B3 no Temp Loop pixel lands on the scrollbar or corner");
    }

    // ======================= B4: theme =======================
    {
        FakeTimeline f(dev, ctx);
        f.paint();
        f.a.body.theme_sig = f.a.ruler_key.theme_sig = 0x77u;
        f.paint();
        chk(f.bodies() == 2u && f.rulers() == 2u, "B4 a theme change during a lease redraws Body and ruler");
    }

    // ======================= B5: failures end somewhere =======================
    {
        FakeTimeline f(dev, ctx);
        f.mb.fail_create_target_n = 1000;
        f.mb.fail_create_target_hr = DXGI_ERROR_DEVICE_REMOVED;
        f.paint();
        chk(f.lost_calls == 1 && f.lost_hr == DXGI_ERROR_DEVICE_REMOVED, "B5 (G3) a device loss inside acquire() reaches the device-loss route");
        f.mb.fail_create_target_hr = E_FAIL;
        f.tg.debug_clear_backoff(); f.paint();
        chk(!f.tg.debug_state().demoted && f.lost_calls == 1, "B5 two failures: still trying, and E_FAIL is no device loss");
        f.tg.debug_clear_backoff(); f.paint();
        chk(f.tg.debug_state().demoted && f.tg.stats().present_fails.load() == 3u && f.tg.stats().fault_demotions.load() == 1u,
            "B5 three present failures in a row demote the Timeline to the CPU");
        f.mb.fail_create_target_n = 0;
        f.tg.debug_clear_backoff(); f.paint();
        chk(!f.tg.engaged() && f.tg.stats().present_fails.load() == 3u, "B5 a demoted Timeline never asks the driver again");
        health.retry();
        const bool shown = f.paint();
        chk(shown && f.tg.engaged() && !f.tg.debug_state().demoted, "B5 picking GPU again clears the demotion and presents");

        FakeTimeline s(dev, ctx);
        s.mb.fail_create_target_hr = E_FAIL;
        for (int i = 0; i < 4; ++i) {   // fail, fail, good, fail, fail, good ... never three in a row
            for (int k = 0; k < 2; ++k) { s.mb.fail_create_target_n = 1; s.tg.debug_clear_backoff(); s.paint(); }
            s.mb.fail_create_target_n = 0; s.tg.debug_clear_backoff(); s.paint();
            s.host.unmount_all(false);
            s.tg.tick(GetTickCount64());
        }
        chk(!s.tg.debug_state().demoted && s.tg.stats().present_fails.load() == 8u, "B5 a good present in between starts the count again");
        s.mb.fail_create_target_hr = kDcompErrWindowAlreadyComposed;
        for (int k = 0; k < 4; ++k) { s.mb.now += 600000ULL; s.mb.fail_create_target_n = 1; s.tg.debug_clear_backoff(); s.paint(); }
        chk(!s.tg.debug_state().demoted, "B5 a window another app composes is not a driver fault");

        // Watchdogs: the handoff's repaint never comes.
        FakeTimeline w(dev, ctx);
        auto watchdog = [&](FakeTimeline& t) {
            t.gesture = true; t.tg.debug_clear_backoff(); t.paint();
            t.gesture = false;
            const uint64_t t0 = GetTickCount64() + 1000ULL;
            t.tg.tick(t0);
            t.tg.tick(t0 + 5000ULL);
        };
        for (int i = 0; i < 4; ++i) watchdog(w);
        chk(w.tg.stats().watchdog_fires.load() == 4u && !w.tg.debug_state().demoted, "B5 four watchdogs: still trying");
        w.gesture = true; w.paint();                       // a clean settle: both views repaint and the blit covers them
        w.gesture = false;
        const uint64_t t0 = GetTickCount64() + 1000ULL;
        w.tg.tick(t0);
        w.paint();
        w.tg.tick(t0 + 10ULL);
        for (int i = 0; i < 200 && w.tg.has_pending_handoff_finish(); ++i) { Sleep(5); w.tg.tick(t0 + 20ULL + static_cast<uint64_t>(i) * 5ULL); }
        chk(w.tg.phase() == tlg::Phase::Stock && w.tg.stats().watchdog_fires.load() == 4u, "B5 clean settle without the watchdog");
        for (int i = 0; i < 4; ++i) watchdog(w);
        chk(!w.tg.debug_state().demoted, "B5 a clean settle starts the watchdog count again");
        watchdog(w);
        chk(w.tg.debug_state().demoted, "B5 five watchdogs without a clean settle demote");

        // G4: only the ruler was uploaded before the lease ended.
        FakeTimeline r(dev, ctx);
        r.gesture = false;
        std::vector<uint8_t> px = e83_pr2::make_ruler(64, 16);
        r.tg.debug_renderer().upload_source(dev, ctx, tlg::Renderer::Src::Ruler, px.data(), 64, 16, 256u);
        r.tg.debug_set_last_use(1000ULL);
        const bool held = r.tg.holds_vram();
        r.tg.tick(1000ULL + 60000ULL);
        chk(held && !r.tg.holds_vram() && r.tg.stats().idle_releases.load() == 1u, "B5 (G4) an idle ruler-only upload is released");

        // G9: a slot CSP's helper could not empty keeps its identity, so emptying it later is a change.
        tlg::LeaseConfig cfg{};
        tlg::LeaseState st{};
        const tlg::LiveSample ls = e83_pr2::sample(0, 0, 600, 200);
        e83_pr2::lease_up(st, cfg, ls, 1000ULL);
        tlg::LeaseEvent hv{}; hv.kind = tlg::EvKind::HarvestResult; hv.view = View::Clip; hv.sample = &ls; hv.harvest_ok = true;
        tlg::BodyKey empty = ls.body; empty.cache = nullptr;
        hv.cleared_slot = false; tlg::lease_step(st, cfg, hv);
        const bool not_cleared_miss = !empty.matches_harvested(st.body_key, st.body_ov) && ls.body.matches_harvested(st.body_key, st.body_ov);
        hv.cleared_slot = true; tlg::lease_step(st, cfg, hv);
        chk(not_cleared_miss && empty.matches_harvested(st.body_key, st.body_ov), "B5 (G9) an empty slot is a hit only after Engine 83 emptied it");
    }

    using Eng = GpuBicubicResampleEngine;
    // ======================= B6: known-answer self-test =======================
    {
        health.retry();
        Eng eng;
        eng.configure(-1, 64);
        eng.debug_set_adapter(Eng::TestAdapter::WarpAsHardware);
        const bool ok = eng.debug_init();
        std::printf("  [INFO] B6 self-test on WARP: %u us (4 cases, 0 different pixels required), fail_step=%u\n",
                    eng.self_test_us.load(), eng.init_fail_step.load());
        chk(ok && eng.is_initialized() && eng.init_fail_step.load() == 0u && eng.self_test_us.load() > 0u &&
            eng.active_pool_used.load() == 0u && eng.gpu_dispatches.load() == 0u, "B6 a correct device passes and leaves nothing in the caches");
        eng.shutdown(false);
        eng.debug_corrupt_self_test(true);
        const uint32_t n0 = health.count(GpuFault::WrongPixels);
        chk(!eng.debug_init() && eng.init_fail_step.load() == 12u && eng.debug_permanently_disabled() && !eng.is_initialized() &&
            eng.active_pool_slots.load() == 0u, "B6 one wrong pixel: step 12, released, disabled");
        chk(health.count(GpuFault::WrongPixels) == n0 + 1u && health.cpu_forced() && health.reason() == GpuFault::WrongPixels,
            "B6 wrong pixels switch the session to the CPU");
        eng.debug_corrupt_self_test(false);
        eng.allow_device_retry();
        health.retry();
        chk(eng.debug_init(), "B6 picking GPU again runs the check again");
        eng.shutdown(false);
    }

    // ======================= B7: adapters and driver resets =======================
    {
        const GpuAdapterInfo igpu{ 0x8086u, 0x1u, 0u, 128 * MB }, card{ 0x10DEu, 0x2u, 0u, 12288 * MB }, card2{ 0x10DEu, 0x3u, 0u, 24576 * MB },
                             basic{ 0x1414u, 0x008Cu, 0u, 0u }, flagged{ 0x1234u, 0x1u, DXGI_ADAPTER_FLAG_SOFTWARE, 0u };
        const GpuAdapterInfo all[] = { igpu, card, basic, card2, flagged };
        const GpuAdapterInfo soft[] = { basic, flagged };
        chk(pick_resample_adapter(all, 5, -1) == 3 && pick_resample_adapter(all, 3, -1) == 1 && pick_resample_adapter(all, 1, -1) == 0,
            "B7 automatic choice: the hardware adapter with the most memory of its own");
        chk(pick_resample_adapter(all, 5, 0) == 0 && pick_resample_adapter(all, 5, 2) == 3 && pick_resample_adapter(all, 5, 9) == 3,
            "B7 a configured adapter wins, unless it is gone or the software renderer");
        chk(pick_resample_adapter(soft, 2, -1) == -1 && pick_resample_adapter(soft, 2, 0) == -1 && pick_resample_adapter(nullptr, 0, -1) == -1,
            "B7 only software renderers: no adapter");
        chk(resample_pool_cap_mb(512, 0) == 128 && resample_pool_cap_mb(512, 128) == 128 && resample_pool_cap_mb(64, 0) == 64 &&
            resample_pool_cap_mb(512, 512) == 128 && resample_pool_cap_mb(512, 1024) == 256 && resample_pool_cap_mb(512, 12288) == 512 &&
            resample_pool_cap_mb(4096, 1ULL << 40) == 4096, "B7 tile pool: 128 MB on integrated graphics, a quarter of a card's memory");
        health.retry();
        Eng sw;
        sw.debug_set_adapter(Eng::TestAdapter::WarpAsIs);
        const uint32_t s0 = health.count(GpuFault::SoftwareAdapter);
        chk(!sw.debug_init() && sw.init_fail_step.load() == 13u && !sw.is_ready_or_uninitialized() &&
            health.count(GpuFault::SoftwareAdapter) == s0 + 1u && health.reason() == GpuFault::SoftwareAdapter,
            "B7 a device on the software renderer is refused and reported");

        health.retry();
        Eng eng;
        eng.configure(-1, 64);
        eng.debug_set_adapter(Eng::TestAdapter::WarpAsHardware);
        chk(eng.debug_init(), "B7 init");
        const uint32_t l0 = health.count(GpuFault::DeviceLost);
        eng.debug_device_error();
        chk(!eng.is_initialized() && eng.in_retry_backoff() && !eng.is_ready_or_uninitialized() && !eng.debug_permanently_disabled() &&
            health.count(GpuFault::DeviceLost) == l0 + 1u && !health.cpu_forced(), "B7 one driver reset: reported once, CPU for now, not for good");
        chk(!eng.debug_init(), "B7 no new device inside the backoff");
        GridSource src;
        chk(!eng.try_resample_rect(src.request(), true), "B7 requests go to the CPU inside the backoff");
        eng.debug_expire_backoff();
        chk(eng.is_ready_or_uninitialized() && eng.try_resample_rect(src.request(), true) && eng.is_initialized(),
            "B7 after the backoff the engine comes back by itself");
        for (int i = 0; i < 2; ++i) { eng.debug_device_error(); eng.debug_expire_backoff(); eng.debug_init(); }
        chk(eng.is_initialized() && !eng.debug_permanently_disabled(), "B7 two more resets: still coming back");
        eng.debug_device_error();
        eng.debug_expire_backoff();
        chk(eng.debug_permanently_disabled() && !eng.debug_init(), "B7 three resets without a good request in between end it");
        eng.allow_device_retry();
        health.retry();
        chk(eng.is_ready_or_uninitialized() && eng.debug_init(), "B7 allow_device_retry() clears the disable, the backoff and the count");
        eng.shutdown(false);
    }

    // ======================= B8: layer cache key, bounds, signature, out of memory =======================
    {
        health.retry();
        Eng eng;
        eng.configure(-1, 64);
        eng.debug_set_adapter(Eng::TestAdapter::WarpAsHardware);
        GridSource src;
        const GpuBicubicResampleRequest base = src.request();
        chk(eng.try_resample_rect(base, true) && eng.try_resample_rect(base, true) && eng.gpu_dispatches.load() == 1u && eng.ring_hits.load() == 1u,
            "B8 the same layer twice: one dispatch, one cache hit");
        const std::vector<uint32_t> good = src.out;
        // The source lost its third tile column between two calls.
        src.tiles_x = 2;
        GpuBicubicResampleRequest shrunk = src.request();
        chk(eng.try_resample_rect(shrunk, true) && eng.ring_hits.load() == 1u && src.out_of_grid == 0,
            "B8 a source with another tile grid is a miss and never reads outside it");
        src.tiles_x = 3;
        GpuBicubicResampleRequest lock = base, valid = base, size = base;
        lock.lock_x1 = 600; valid.vs_x1 = 500; size.src_off_w = 700;
        chk(eng.try_resample_rect(lock, true) && eng.try_resample_rect(valid, true) && eng.try_resample_rect(size, true) && eng.ring_hits.load() == 1u,
            "B8 another lock rect, valid rect or source size is a miss");
        chk(bicubic_tile_in_grid(2, 1, 3, 2, 6) && !bicubic_tile_in_grid(3, 0, 3, 2, 6) && !bicubic_tile_in_grid(0, 2, 3, 2, 6) &&
            !bicubic_tile_in_grid(-1, 0, 3, 2, 6) && !bicubic_tile_in_grid(0, -1, 3, 2, 6) && !bicubic_tile_in_grid(2, 1, 3, 2, 5) &&
            !bicubic_tile_in_grid(INT32_MAX - 1, INT32_MAX - 1, INT32_MAX, INT32_MAX, INT32_MAX), "B8 tile bounds: grid and TileEntry count");
        // Two RGB planes whose offsets differ only above bit 15.
        GpuBicubicResampleRequest plane = base;
        plane.src_rgb_off = 65536 * 5;
        const uint64_t up0 = eng.tile_vram_uploads.load();
        chk(eng.try_resample_rect(plane, true) && eng.tile_vram_uploads.load() > up0 && src.out != good,
            "B8 RGB plane at +65536 and at +327680 are different formats (bit 16 and up count)");
        // No memory for the cache: the pixels still arrive, nothing is stored.
        eng.reset_caches();
        eng.debug_fail_ring_alloc(true);
        const uint64_t rh0 = eng.ring_hits.load();
        const bool served = eng.try_resample_rect(base, true) && eng.try_resample_rect(base, true);
        chk(served && src.out == good && eng.ring_hits.load() == rh0, "B8 out of memory for the layer cache: exact pixels, no cache entry, no crash");
        eng.debug_fail_ring_alloc(false);
        chk(eng.try_resample_rect(base, true) && eng.try_resample_rect(base, true) && src.out == good && eng.ring_hits.load() == rh0 + 1u,
            "B8 the cache works again once memory is back");
        eng.shutdown(false);
    }

    // ======================= B9: integrated graphics and full cards =======================
    {
        using namespace vram_exempt;
        chk(is_unified_memory(true, true, 8192 * MB) && !is_unified_memory(true, false, 0u) && is_unified_memory(false, false, 128 * MB) &&
            !is_unified_memory(false, false, 512 * MB), "B9 unified memory: the driver's answer, else under 512 MB of its own");
        const uint64_t keep_u = state().dxgi_local_usage.load(), keep_b = state().dxgi_local_budget.load();
        note_local_sample(8000 * MB, 3000 * MB, true);
        chk(state().dxgi_local_usage.load() == 0ULL && state().unified.load() == 1u && update_raw(3000 * MB, 0u, 0u) == 0ULL,
            "B9 integrated graphics: 3 GB of GPU pools stay visible to CSP's memory limit");
        note_local_sample(8000 * MB, 3000 * MB, false);
        chk(update_raw(1000 * MB, 0u, 0u) == 1250 * MB && state().unified.load() == 0u, "B9 a graphics card keeps its exemption");
        note_local_sample(keep_b, keep_u, false);
        update_raw(0u, 0u, 0u);
        uint64_t qb = 1u, qu = 1u;
        bool uni = true;
        chk(!query_local_video_memory(dev, qb, qu, uni) && qb == 0u && qu == 0u && !uni, "B9 the software renderer reports no video memory");

        E82AutoBudgetIn in{};
        in.exempt_hook_active = true; in.unified_memory = true;
        in.dedicated_vram_bytes = 128 * MB; in.gpu_local_budget = 16000 * MB; in.avail_phys_bytes = 20000 * MB;
        chk(compute_e82_auto_vram_budget_ex(in) == 768 * MB, "B9 integrated, 20 GB free RAM: 768 MB");
        in.avail_phys_bytes = 2000 * MB;
        chk(compute_e82_auto_vram_budget_ex(in) == 300 * MB, "B9 integrated, 2 GB free RAM: 15% of it, no 512 MB floor");
        in.exempt_hook_active = false;
        chk(compute_e82_auto_vram_budget_ex(in) == 300 * MB, "B9 integrated without the memory hook: the same");
        in.avail_phys_bytes = 200 * MB;
        const uint64_t tiny = compute_e82_auto_vram_budget_ex(in);
        chk(tiny == 30 * MB && !gp::plan_vram_reservations(tiny, 0u, 64 * MB, 16 * MB).ok(), "B9 too little RAM: refused, the CPU draws");
        in.cfg_mb = 1024;
        chk(compute_e82_auto_vram_budget_ex(in) == 1024 * MB, "B9 an explicit gpu_playback_vram_mb still wins");

        E82AutoBudgetIn card{};
        card.exempt_hook_active = true; card.dedicated_vram_bytes = 12288 * MB; card.gpu_local_budget = 11000 * MB; card.avail_phys_bytes = 30000 * MB;
        chk(compute_e82_auto_vram_budget_ex(card) == 3072 * MB, "B9 a card with free memory: unchanged");
        card.gpu_free_bytes = 200 * MB;
        chk(compute_e82_auto_vram_budget_ex(card) == 200 * MB, "B9 a card with 200 MB free is never asked for the 512 MB floor");
        card.exempt_hook_active = false; card.csp_mem_limit_bytes = 9600 * MB; card.non_e82_priv_bytes = 9500 * MB;
        chk(compute_e82_auto_vram_budget_ex(card) == 200 * MB, "B9 ... nor without the memory hook");
    }

    // ======================= B10: over the video memory budget =======================
    {
        vram_exempt::BudgetPressure p;
        bool early = false;
        for (int i = 0; i < 3; ++i) early |= p.poll(1000 * MB, 1001 * MB);
        early |= p.poll(1000 * MB, 1000 * MB);           // back inside: start again
        for (int i = 0; i < 3; ++i) early |= p.poll(1000 * MB, 1001 * MB);
        chk(!early && p.poll(1000 * MB, 1001 * MB) && !p.poll(0u, 5000 * MB), "B10 four polls in a row over the budget, unknown budgets never count");

        GpuPlaybackController ctrl;
        D3D11FlipPresenter pres;
        const uint64_t now = GetTickCount64();
        ctrl.stats.vram_bytes.store(900 * MB);
        ctrl.debug_mark_active(now);
        ctrl.stats.last_phase.store(static_cast<uint32_t>(gp::SessionPhase::Playing));
        for (int i = 0; i < 4; ++i) ctrl.debug_budget_poll(1000 * MB, 1500 * MB);
        chk(!ctrl.needs_idle_reclaim(now + 10ULL, false), "B10 never while a session draws");
        ctrl.stats.last_phase.store(static_cast<uint32_t>(gp::SessionPhase::Idle));
        const uint64_t rel0 = vram_exempt::state().pressure_releases.load();
        chk(ctrl.needs_idle_reclaim(now + 10ULL, false) && ctrl.maybe_reclaim_idle_vram(now + 10ULL, pres, false),
            "B10 the first idle moment gives the pools back, without the 45 s wait");
        ctrl.stats.vram_bytes.store(900 * MB);
        chk(vram_exempt::state().pressure_releases.load() == rel0 + 1u && !ctrl.needs_idle_reclaim(now + 20ULL, false), "B10 once per request");
    }

    ctx->Release();
    dev->Release();
    health.retry();   // the faults above were ours: later suites start with a healthy GPU
    std::printf(fails == 0 ? "  [PASS] GPU RELIABILITY B: all %d checks passed\n" : "  [FAIL] GPU RELIABILITY B: %d checks run\n", checks);
    return fails;
}
