#pragma once

// ============================================================================
// GPU reliability and the GPU / CPU drawing switch (R1-R9)
//
//   R1: GpuHealth verdict (window, immediate faults, retry, auto fallback off)
//   R2: gpu_rendering config (default ON, INI round trip, master switch never edits the per-engine keys)
//   R3: panel switch (top of Performance, both buttons hittable at every width, GPU rows hidden on CPU, reason line)
//   R4: run-time GPU self-test (WARP matches the CPU reference; a wrong picture is caught)
//   R5: CompositionHost: refused move keeps the old position, refused removal drops the whole tree
//   R6: presenter: a failed viewport render is never presented; attach gate; software adapters
//   R7: controller: a frame that could not be shown hands the next paint to the CPU; latch expiry; refused playback
//   R8: scene walk over fake layers: hidden / empty clip base, folder effect, unreadable layer, exclusion list
//   R9: flicker recorder gets its GPU sample without a forced wait after a flush
//
// Headless: WARP device, mock DirectComposition, one invisible off-screen window. No CSP process.
// ============================================================================

#include "../src/gpu_health.hpp"
#include "../src/gpu_playback_renderer.hpp"
#include "../src/turbo_features_panel.hpp"
#include "cel_flip_flicker_tests.hpp"

#include <map>
#include <memory>

namespace gpu_reliability_tests {

using namespace csp_turbo;

struct FaultyCompBackend final : public ICompositionBackend {
    uintptr_t next_id = 0x900;
    int       live_targets = 0, device_releases = 0;
    HRESULT   offset_hr = S_OK, remove_hr = S_OK, commit_hr = S_OK;
    uint64_t  now = 5000ULL;
    HRESULT create_device(IUnknown*) noexcept override { return S_OK; }
    void    release_device() noexcept override { ++device_releases; }
    HRESULT create_target(HWND, void** out) noexcept override { *out = reinterpret_cast<void*>(next_id++); ++live_targets; return S_OK; }
    void    release_target(void*) noexcept override { --live_targets; }
    HRESULT create_visual(void** out) noexcept override { *out = reinterpret_cast<void*>(next_id++); return S_OK; }
    void    release_visual(void*) noexcept override {}
    HRESULT set_root(void*, void*) noexcept override { return S_OK; }
    HRESULT add_visual(void*, void*, BOOL, void*) noexcept override { return S_OK; }
    HRESULT remove_visual(void*, void*) noexcept override { return std::exchange(remove_hr, S_OK); }
    HRESULT set_content(void*, IUnknown*) noexcept override { return S_OK; }
    HRESULT set_offset(void*, float, float) noexcept override { return std::exchange(offset_hr, S_OK); }
    HRESULT commit() noexcept override { return std::exchange(commit_hr, S_OK); }
    HRESULT frame_statistics(DCOMPOSITION_FRAME_STATISTICS* out) noexcept override { if (out) *out = {}; return S_OK; }
    void    gdi_flush() noexcept override {}
    void    dwm_flush() noexcept override {}
    uint64_t now_ms() noexcept override { return now; }
};

// ---- fake CSP layers (R8) ------------------------------------------------------------------------------------
struct FakeStack {
    struct Layer { alignas(16) uint8_t b[0x400]{}; };
    struct Chain {
        alignas(16) uint8_t mip[0x80]{}, lvl[0x80]{}, off[0x140]{};
        std::vector<uint8_t> te;
        BoostSharedPtr       levels[1]{};
    };
    static inline std::map<std::pair<const void*, int32_t>, int32_t> props;   // int props and presence
    static inline std::map<std::pair<const void*, int32_t>, void*>   ptrs;    // shared_ptr payloads
    std::vector<std::unique_ptr<Layer>> layers;
    std::vector<std::unique_ptr<Chain>> chains;
    std::vector<BoostSharedPtr>         children;
    Layer                               root{};

    static int32_t __fastcall get_int(void* l, int32_t id, int32_t* out) {
        auto it = props.find({ l, id });
        if (it == props.end()) return 0;
        *out = it->second;
        return 1;
    }
    static int32_t __fastcall get_ptr(void*, int32_t, void** out) { *out = nullptr; return 0; }
    static int32_t __fastcall get_sp(void* l, int32_t id, BoostSharedPtr* out) {
        auto it = ptrs.find({ l, id });
        if (it == ptrs.end()) return 0;
        out->ptr = static_cast<uint8_t*>(it->second);
        return 1;
    }
    static int32_t __fastcall has_prop(void* l, int32_t id) { return (props.count({ l, id }) || ptrs.count({ l, id })) ? 1 : 0; }
    static int32_t __fastcall get_color(void*, int32_t, uint32_t*) { return 0; }
    static int32_t __fastcall zero1(void*) { return 0; }
    static int32_t __fastcall zero2(void*, int32_t) { return 0; }
    static void    __fastcall nop(void*) {}

    FakeStack() { props.clear(); ptrs.clear(); }
    ~FakeStack() { props.clear(); ptrs.clear(); }

    enum class Px { Full, EmptyGrid, NoLevels };
    uint8_t* add(bool visible, bool clipped, Px px, bool folder = false) {
        layers.push_back(std::make_unique<Layer>());
        uint8_t* b = layers.back()->b;
        *reinterpret_cast<uint32_t*>(b + 0x170) = visible ? 1u : 0u;
        *reinterpret_cast<uint32_t*>(b + 0x178) = clipped ? 1u : 0u;
        *reinterpret_cast<uint32_t*>(b + 0x1A0) = 256u;
        if (folder) *reinterpret_cast<uint32_t*>(b + g_csp_structs.pwlayer_folder_flags) = 1u;
        chains.push_back(std::make_unique<Chain>());
        Chain& c = *chains.back();
        const int32_t dim = (px == Px::EmptyGrid) ? 0 : 256, tiles = (px == Px::EmptyGrid) ? 0 : 1;
        c.te.assign(0x48u, 0u);
        *reinterpret_cast<uintptr_t*>(c.te.data() + 0x38) = 0x1000u;      // tile block present
        *reinterpret_cast<uint32_t*>(c.te.data() + 0x14)  = 1u << 28;     // clean
        *reinterpret_cast<int32_t*>(c.off + 0x60) = dim;   *reinterpret_cast<int32_t*>(c.off + 0x64) = dim;
        *reinterpret_cast<int32_t*>(c.off + 0x90) = tiles; *reinterpret_cast<int32_t*>(c.off + 0x94) = tiles;
        *reinterpret_cast<uint32_t*>(c.off + 0x98) = 0x40u;
        *reinterpret_cast<int32_t*>(c.off + 0x9C) = 1;     *reinterpret_cast<int32_t*>(c.off + 0xA0) = 4;
        *reinterpret_cast<int32_t*>(c.off + 0xC0) = 256;   *reinterpret_cast<int32_t*>(c.off + 0xC4) = 256;
        *reinterpret_cast<const uint8_t**>(c.off + 0x100) = c.te.data();
        *reinterpret_cast<const uint8_t**>(c.off + 0x108) = c.te.data() + c.te.size();
        *reinterpret_cast<const uint8_t**>(c.lvl + 0x68)  = c.off;
        c.levels[0].ptr = c.lvl;
        *reinterpret_cast<const BoostSharedPtr**>(c.mip + 0x68) = c.levels;
        *reinterpret_cast<const BoostSharedPtr**>(c.mip + 0x70) = c.levels + (px == Px::NoLevels ? 0 : 1);
        if (!folder) *reinterpret_cast<const uint8_t**>(b + 0xB8) = c.mip;
        children.push_back(BoostSharedPtr{ b, nullptr });
        return b;
    }
    bool build(gp::FrameScene& sc, void* layer_ren = nullptr) {
        *reinterpret_cast<uint32_t*>(root.b + 0x170) = 1u;
        *reinterpret_cast<uint32_t*>(root.b + 0x1A0) = 256u;
        *reinterpret_cast<uint32_t*>(root.b + g_csp_structs.pwlayer_folder_flags) = 1u;
        *reinterpret_cast<const BoostSharedPtr**>(root.b + g_csp_structs.pwlayer_children_beg) = children.data();
        *reinterpret_cast<const BoostSharedPtr**>(root.b + g_csp_structs.pwlayer_children_end) = children.data() + children.size();
        CspSceneReader rd;
        CspSceneReader::TestFns f{};
        f.sp_dtor = &nop; f.is_passthrough = &zero1; f.has_flag = &zero2; f.get_int = &get_int; f.get_ptr = &get_ptr;
        f.get_sp = &get_sp; f.has_prop = &has_prop; f.get_color = &get_color;
        rd.debug_bind_fns_for_test(f);
        rd.set_policy(gp::FeaturePolicy::current_default());
        gp::SurfaceTable surfs;
        uint32_t tot = 0u, vis = 0u;
        return rd.build_scene(this, root.b, layer_ren, 256, 256, 0, false, sc, surfs, tot, vis);
    }
};

inline int run_gpu_reliability_tests() {
    std::printf("=== GPU RELIABILITY + GPU / CPU SWITCH (R1-R9) ===\n");
    int fails = 0;
    auto chk = [&](bool ok, const char* what) {
        if (!ok) { ++fails; std::printf("  [FAIL] %s\n", what); }
    };
    GpuHealth& gh = GpuHealth::get();
    static int s_latches = 0;
    static GpuFault s_last = GpuFault::None;
    auto fresh = [&]() { gh.configure(true, 3u, 600000u); gh.retry(); s_latches = 0; s_last = GpuFault::None; };
    gh.set_latch_fn([](GpuFault f) noexcept { ++s_latches; s_last = f; });

    // R1
    {
        fresh();
        chk(!gh.note(GpuFault::DeviceLost, 1000) && !gh.note(GpuFault::DeviceLost, 1200) && !gh.note(GpuFault::DeviceLost, 3900) && !gh.cpu_forced(),
            "R1 one driver reset reported by three engines is one event");
        chk(!gh.note(GpuFault::DeviceLost, 20000) && !gh.cpu_forced(), "R1 two driver resets keep the GPU on");
        chk(gh.note(GpuFault::DeviceCreate, 30000) && gh.cpu_forced() && gh.reason() == GpuFault::DeviceCreate && s_latches == 1,
            "R1 the third failure in ten minutes switches to the CPU, once, with its reason");
        chk(!gh.note(GpuFault::DeviceLost, 40000) && s_latches == 1 && gh.reason() == GpuFault::DeviceCreate, "R1 later failures do not latch again");
        fresh();
        for (uint64_t i = 0; i < 40; ++i) (void)gh.note(GpuFault::DeviceLost, 1000 + i * 400000ULL);
        chk(!gh.cpu_forced(), "R1 one reset every seven minutes never adds up (window slides, history capped)");
        for (GpuFault f : { GpuFault::WrongPixels, GpuFault::SoftwareAdapter, GpuFault::EngineCrash }) {
            fresh();
            chk(gh.note(f, 10) && gh.reason() == f && s_last == f, "R1 wrong pixels / software renderer / engine crash switch at once");
            chk(gpu_fault_user_text(f)[0] != L'\0', "R1 every reason has a sentence for the panel");
        }
        fresh();
        gh.configure(false, 1u, 600000u);
        chk(!gh.note(GpuFault::WrongPixels, 10) && !gh.cpu_forced() && gh.count(GpuFault::WrongPixels) > 0u, "R1 automatic fallback off: counted, never switched");
        fresh();
        (void)gh.note(GpuFault::WrongPixels, 10);
        const uint32_t g0 = gh.retry_gen();
        gh.retry();
        chk(!gh.cpu_forced() && gh.retry_gen() == g0 + 1u, "R1 retry clears the verdict and tells the engines");
    }

    // R2
    {
        TurboConfigExt e{};
        chk(e.gpu_rendering == 1 && e.gpu_auto_fallback == 1 && e.gpu_playback_complete_frames == 1, "R2 defaults: GPU, automatic fallback, complete frames");
        fresh();
        e.exp_viewport_d3d11_flip = true;
        chk(gpu_playback_wanted(e) && gpu_timeline_wanted(e) && gpu_resample_wanted(e) && gpu_viewport_flip_wanted(e), "R2 GPU: every engine follows its own key");
        e.gpu_rendering = 0;
        chk(!gpu_playback_wanted(e) && !gpu_timeline_wanted(e) && !gpu_resample_wanted(e) && !gpu_viewport_flip_wanted(e) &&
            e.exp_gpu_playback && e.exp_gpu_timeline && e.exp_gpu_bicubic_resample, "R2 CPU: no engine runs, no per-engine key is touched");
        e.gpu_rendering = 1;
        (void)gh.note(GpuFault::WrongPixels, 10);
        chk(!gpu_playback_wanted(e) && !gpu_timeline_wanted(e) && !gpu_resample_wanted(e), "R2 the health verdict gates the same engines");
        fresh();
        wchar_t dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, dir);
        const std::wstring ini = std::wstring(dir) + L"csp_turbo_gpu_switch_test.ini";
        TurboConfig base{};
        e.gpu_rendering = 0; e.gpu_auto_fallback = 0; e.gpu_fallback_faults = 7; e.gpu_fallback_window_min = 30; e.gpu_playback_complete_frames = 0;
        save_config_to_ini(base, ini.c_str(), &e);
        const TurboConfigExt back = load_config_ext(ini.c_str());
        chk(back.gpu_rendering == 0 && back.gpu_auto_fallback == 0 && back.gpu_fallback_faults == 7 && back.gpu_fallback_window_min == 30 &&
            back.gpu_playback_complete_frames == 0 && back.exp_gpu_playback, "R2 INI round trip");
        DeleteFileW(ini.c_str());
        const TurboConfigExt none = load_config_ext(ini.c_str());
        chk(none.gpu_rendering == 1 && none.gpu_auto_fallback == 1 && none.gpu_fallback_faults == 3 && none.gpu_playback_complete_frames == 1, "R2 an INI without the keys means GPU");
    }

    // R3
    {
        fresh();
        struct Padded { TurboConfig val{}; uint8_t pad[1024]{}; } pc;
        TurboConfigExt* ext = turbo_config_ext_ptr(&pc.val);
        *ext = TurboConfigExt{};
        ext->panel_open_sections_mask |= TurboFeaturesPanel::test_perf_sections_mask();
        pc.val.enabled = true;
        auto panel = std::make_unique<TurboFeaturesPanel>();
        for (int w : { 420, 320, 260, 220, 150 }) {
            const auto t = panel->test_gpu_switch(w, &pc.val);
            chk(t.present && t.hittable && t.experimental_tag, "R3 both buttons are there and clickable at every panel width");
            chk(t.gpu_selected && !t.cpu_selected && t.gpu_rows_visible && t.status.empty(), "R3 GPU selected by default, GPU options visible, no warning");
            chk(t.gpu.bottom <= t.first_section_y && t.gpu.right <= t.cpu.left, "R3 above every folding section, side by side");
        }
        ext->exp_gpu_timeline = false;
        panel->test_set_gpu_rendering(false);
        auto t = panel->test_gpu_switch(320, &pc.val);
        chk(ext->gpu_rendering == 0 && t.cpu_selected && !t.gpu_selected && !t.gpu_rows_visible, "R3 CPU: selected, GPU options hidden");
        panel->test_set_gpu_rendering(true);
        t = panel->test_gpu_switch(320, &pc.val);
        chk(ext->gpu_rendering == 1 && t.gpu_selected && t.gpu_rows_visible && ext->exp_gpu_playback && !ext->exp_gpu_timeline,
            "R3 back to GPU: the per-engine choices are exactly as they were");
        (void)gh.note(GpuFault::WrongPixels, 10);
        t = panel->test_gpu_switch(320, &pc.val);
        chk(t.cpu_selected && t.status == gpu_fault_user_text(GpuFault::WrongPixels) && ext->gpu_rendering == 1, "R3 automatic switch: CPU shown with the reason, setting untouched");
        panel->test_set_gpu_rendering(true);
        chk(!gh.cpu_forced() && panel->test_gpu_switch(320, &pc.val).gpu_selected, "R3 clicking GPU after an automatic switch is a real retry");
        (void)gh.note(GpuFault::WrongPixels, 10);
        panel->test_set_gpu_rendering(false);
        t = panel->test_gpu_switch(320, &pc.val);
        chk(ext->gpu_rendering == 0 && t.cpu_selected, "R3 clicking CPU after an automatic switch keeps the CPU for the next start");
        panel->test_set_gpu_rendering(true);
        chk(ext->gpu_rendering == 1 && !gh.cpu_forced() && panel->test_gpu_switch(320, &pc.val).gpu_selected, "R3 ... and GPU brings it back");
        fresh();
        // Optional picture for a look at the layout: CSP_TURBO_PANEL_BMP=<folder> writes gpu.bmp, cpu.bmp and auto.bmp.
        char   dir[MAX_PATH]{};
        size_t dn = 0;
        getenv_s(&dn, dir, sizeof(dir), "CSP_TURBO_PANEL_BMP");
        for (int k = 0; dn != 0 && k < 3; ++k) {
            constexpr int pw = 387, ph = 560;
            fresh();
            ext->gpu_rendering = (k == 1) ? 0 : 1;
            if (k == 2) (void)gh.note(GpuFault::WrongPixels, 10);
            BITMAPINFO bi{};
            bi.bmiHeader = { sizeof(BITMAPINFOHEADER), pw, -ph, 1, 32, BI_RGB, 0, 0, 0, 0, 0 };
            void* bits = nullptr;
            HDC dc = CreateCompatibleDC(nullptr);
            HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            HGDIOBJ old = SelectObject(dc, bmp);
            panel->test_paint_performance_tab(dc, pw, ph, &pc.val);
            GdiFlush();
            const std::string path = std::string(dir) + (k == 0 ? "/gpu.bmp" : (k == 1 ? "/cpu.bmp" : "/auto.bmp"));
            FILE* f = nullptr;
            if (fopen_s(&f, path.c_str(), "wb") == 0 && f) {
                BITMAPFILEHEADER fh{};
                fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(BITMAPINFOHEADER); fh.bfSize = fh.bfOffBits + pw * ph * 4;
                std::fwrite(&fh, sizeof(fh), 1, f); std::fwrite(&bi.bmiHeader, sizeof(BITMAPINFOHEADER), 1, f);
                std::fwrite(bits, 1, static_cast<size_t>(pw) * ph * 4, f);
                std::fclose(f);
            }
            SelectObject(dc, old); DeleteObject(bmp); DeleteDC(dc);
        }
        fresh();
    }

    // R4 + R6 + R9 share one WARP device
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (HMODULE h11 = LoadLibraryW(L"d3d11.dll")) {
        if (auto fn = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"))) {
            const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_0 };   // the lowest level we support
            D3D_FEATURE_LEVEL got{};
            (void)fn(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 1u, D3D11_SDK_VERSION, &dev, &got, &ctx);
        }
    }
    chk(dev && ctx, "R4 WARP device at feature level 11_0");
    if (dev && ctx) {
        const gp::SelfTestResult ok = gp::run_gpu_selftest(dev, ctx);
        chk(ok.elapsed_us > 0u, "R4 time recorded");
        chk(ok.verdict == gp::SelfTestVerdict::Pass && ok.bad == 0u && ok.max_diff == 0u && ok.samples == 36u * 256u, "R4 WARP is bit-exact with the CPU reference in every tile");
        const gp::SelfTestResult bad = gp::run_gpu_selftest(dev, ctx, /*corrupt_for_test=*/true);
        chk(bad.verdict == gp::SelfTestVerdict::WrongPixels && bad.worst_tile == 0u && bad.bad > 0u, "R4 one wrong tile out of 36 is caught and named");
        std::printf("  R4 self-test: verdict %u step %u, %u samples, %u bad (worst tile %u), max diff %u, %u us on WARP\n",
                    static_cast<unsigned>(ok.verdict), ok.step, ok.samples, ok.bad, ok.worst_tile, ok.max_diff, ok.elapsed_us);
    }
    {
        chk(vram_exempt::is_software_adapter(0x1414u, 0x008Cu, 0u) && vram_exempt::is_software_adapter(0x10DEu, 1u, DXGI_ADAPTER_FLAG_SOFTWARE) &&
            !vram_exempt::is_software_adapter(0x10DEu, 0x2D04u, 0u) && !vram_exempt::is_software_adapter(0x8086u, 0x46A6u, 0u) &&
            !vram_exempt::is_software_adapter(0x1002u, 0x73DFu, 0u), "R6 only Microsoft's software renderer counts as software");
    }
    if (dev && ctx) {
        HWND h = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, -32000, -32000, 320, 320, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(h != nullptr, "R6 invisible off-screen window");
        FaultyCompBackend fb;
        CompositionHost host(&fb);
        {
            D3D11FlipPresenter pres;
            pres.set_composition_host(&host);
            pres.debug_borrow_device(dev, ctx);
            const D3D11FlipRect scope{ 0, 0, 256, 256 };
            GpuViewportFrameParams vp{};
            vp.active = true; vp.is_playback_lease = true; vp.blank_white = true;
            vp.clip_x1 = 256; vp.clip_y1 = 256; vp.lvl0_w = 256; vp.lvl0_h = 256;
            fresh();
            chk(pres.can_attach_now(), "R6 a healthy presenter accepts an overlay");
            const bool shown = h && pres.try_present_playback_lease(h, scope, vp);
            chk(shown && pres.attach_owner() == D3D11FlipPresenter::AttachOwner::PlaybackLease, "R6 frame shown");
            // R9: the sample queued now is readable shortly after, without the caller forcing the GPU to finish.
            uint32_t px[16]{};
            chk(pres.queue_mirror_sample_16(scope), "R9 sample queued");
            bool got = false;
            for (int i = 0; i < 200 && !got; ++i) { got = pres.read_mirror_sample_16(px, false); if (!got) Sleep(1); }
            chk(got && (px[0] & 0x00FFFFFFu) == 0x00FFFFFFu, "R9 flushed sample completes by itself and holds the white canvas");
            // A viewport render that fails must take the overlay down, not present the previous picture.
            const uint64_t presents = pres.gpu_vp_presents_count();
            const uint32_t pf0 = gh.count(GpuFault::PresentFailed);
            pres.debug_fail_next_viewport_map_for_test(E_OUTOFMEMORY);
            chk(!pres.try_present_playback_lease(h, scope, vp) && pres.gpu_vp_presents_count() == presents &&
                pres.attach_owner() == D3D11FlipPresenter::AttachOwner::None, "R6 failed render: nothing presented, overlay down");
            chk(gh.count(GpuFault::PresentFailed) == pf0 + 1u && pres.last_lease_failure_was_gpu(), "R6 ... and reported as a present failure");
            // While a failed swapchain waits for its next try, no caller may build another one.
            const uint64_t sc0 = pres.swapchain_creates_count();
            pres.release_warm_playback_swapchain();
            pres.debug_hold_attach_for_test(GetTickCount64() + 60000ULL);
            chk(!pres.can_attach_now() && !pres.try_present_playback_lease(h, scope, vp) && pres.swapchain_creates_count() == sc0, "R6 back-off holds for every caller");
            pres.debug_hold_attach_for_test(0ULL);
            // A refused move: same treatment.
            chk(pres.try_present_playback_lease(h, scope, vp) && !pres.last_lease_failure_was_gpu(), "R6 shown again");
            fb.offset_hr = E_FAIL;
            const D3D11FlipRect moved{ 32, 16, 288, 272 };
            vp.clip_x0 = 32; vp.clip_y0 = 16; vp.clip_x1 = 288; vp.clip_y1 = 272;
            chk(!pres.try_present_playback_lease(h, moved, vp) && pres.attach_owner() == D3D11FlipPresenter::AttachOwner::None,
                "R6 a move Windows refuses takes the overlay down instead of leaving it at the old place");
            // A minimised / too small window is not the graphics card's fault.
            const uint32_t pf1 = gh.count(GpuFault::PresentFailed);
            const D3D11FlipRect outside{ 0, 0, 4096, 4096 };
            chk(!pres.try_present_playback_lease(h, outside, vp) && gh.count(GpuFault::PresentFailed) == pf1 && !pres.last_lease_failure_was_gpu(),
                "R6 a scope outside the window is refused without blaming the GPU");
            pres.detach(D3D11FlipPresenter::AttachOwner::None, false);
            pres.debug_unborrow_device();
            fresh();
        }
        host.unmount_all(false);
        if (h) DestroyWindow(h);
    }

    // R5
    {
        FaultyCompBackend fb;
        CompositionHost host(&fb);
        static int s_inv = 0;
        s_inv = 0;
        auto inv = [](void*, HWND, const RECT&) noexcept { ++s_inv; };
        HWND w = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x7100));
        IUnknown* content = reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0xC0));
        const RECT a{ 0, 0, 800, 600 }, b{ 0, 600, 800, 900 }, moved{ 40, 40, 840, 640 };
        VisualLease c = host.acquire(w, CompositionLayer::Canvas, nullptr, 1ULL, content, a, &a, 1u, nullptr, inv, nullptr);
        VisualLease t = host.acquire(w, CompositionLayer::Timeline, nullptr, 1ULL, content, b, &b, 1u, nullptr, inv, nullptr);
        chk(c.valid() && t.valid() && SUCCEEDED(c.present()) && SUCCEEDED(t.present()), "R5 both layers up");
        fb.offset_hr = E_FAIL;
        chk(FAILED(c.reshape(moved, &moved, 1u)), "R5 refused move is reported");
        chk(SUCCEEDED(c.reshape(moved, &moved, 1u)), "R5 ... and the same move is tried again, not mistaken for done");
        fb.commit_hr = E_FAIL;
        chk(FAILED(c.reshape(a, &a, 1u)), "R5 a move whose Commit fails is reported");
        fb.remove_hr = E_FAIL;
        c.release();
        chk(host.hard_resets() == 1u && fb.live_targets == 0 && fb.device_releases == 1 && !host.any_layer_mounted() && !t.valid() && s_inv >= 1,
            "R5 a removal Windows refuses drops the whole tree and repaints the other layer's view");
        VisualLease c2 = host.acquire(w, CompositionLayer::Canvas, nullptr, 1ULL, content, a, &a, 1u);
        chk(c2.valid() && SUCCEEDED(c2.present()) && fb.live_targets == 1, "R5 the next overlay starts clean");
        c2.release();
        chk(host.hard_resets() == 1u, "R5 an ordinary removal is not a reset");
        host.unmount_all(false);
    }

    // R7
    {
        fresh();
        FaultyCompBackend fb;
        CompositionHost host(&fb);
        D3D11FlipPresenter pres;
        pres.set_composition_host(&host);
        GpuPlaybackController ctrl;
        const D3D11FlipRect sc{ 0, 0, 100, 100 };
        const auto fail_once = [&](uint64_t doc, bool gpu_side = false) {
            ctrl.debug_seed_playing_session_for_test(doc, sc);
            ctrl.note_lease_present_failed(pres, gpu_side);
        };
        fail_once(0xD0C7ULL);
        uint64_t now = GetTickCount64();
        chk(ctrl.phase() == gp::SessionPhase::Idle && !ctrl.is_playing_or_armed() && !ctrl.has_interactive_lease() &&
            ctrl.stats.gp_present_fails.load(std::memory_order_relaxed) == 1u, "R7 a frame nobody could show ends GPU mode");
        chk(!ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, now), "R7 one frame lost to a moving window costs nothing more");
        ctrl.note_lease_presented();
        fail_once(0xD0C7ULL);
        chk(!ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, GetTickCount64()), "R7 ... nor does another one after a good frame");
        fail_once(0xD0C7ULL);
        now = GetTickCount64();
        chk(ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, now) && ctrl.debug_fallback_latched_for_test(0xD0C7ULL, true, now),
            "R7 two in a row: the next paints of that document are CPU paints");
        chk(!ctrl.debug_fallback_latched_for_test(0xD0C8ULL, false, now), "R7 another document is not affected");
        // The hand-over that follows ends in the idle tick; it must not give the same gesture back to the GPU.
        (void)ctrl.flush_pending_settle_detach(pres, now, false);
        (void)ctrl.on_interactive_idle_tick(now, true, pres, nullptr);
        chk(ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, now), "R7 a finished hand-over does not end the pause");
        chk(ctrl.debug_fallback_latched_for_test(0xD0C7ULL, true, now + 60000ULL), "R7 playback stays on the CPU until it stops");
        chk(!ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, now + 3500ULL), "R7 a pan or scrub three seconds later tries the GPU again");
        fail_once(0xD0C7ULL);
        now = GetTickCount64();
        chk(ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, now + 3500ULL) && !ctrl.debug_fallback_latched_for_test(0xD0C7ULL, false, now + 6500ULL),
            "R7 the pause doubles while it keeps failing");
        fail_once(0xD0C8ULL);
        chk(!ctrl.debug_fallback_latched_for_test(0xD0C8ULL, false, GetTickCount64()), "R7 failures of one document do not count for another");
        fail_once(0xD0C8ULL, /*gpu_side=*/true);
        now = GetTickCount64();
        chk(ctrl.debug_fallback_latched_for_test(0xD0C8ULL, false, now) && !ctrl.debug_fallback_latched_for_test(0xD0C8ULL, false, now + 3500ULL),
            "R7 another document starts with the short pause");
    }

    // R8
    {
        using Px = FakeStack::Px;
        gp::FrameScene sc{};
        {
            FakeStack s;
            s.add(true, false, Px::Full); s.add(true, false, Px::Full); s.add(true, true, Px::Full);
            chk(s.build(sc) && sc.layers.size() == 3u && (sc.layers[2].flags & gp::kNodeClipped) != 0u, "R8 visible clip base: all three layers, the top one clipped");
        }
        {
            FakeStack s;
            const uint8_t* bottom = s.add(true, false, Px::Full);
            s.add(false, false, Px::Full); s.add(true, true, Px::Full); s.add(true, true, Px::Full);
            const uint8_t* top = s.add(true, false, Px::Full);
            chk(s.build(sc) && sc.layers.size() == 2u && sc.layers[0].layer_id == reinterpret_cast<uint64_t>(bottom) &&
                sc.layers[1].layer_id == reinterpret_cast<uint64_t>(top), "R8 hidden clip base takes its clipped layers with it (they used to land on the layer below)");
        }
        {
            FakeStack s;
            s.add(true, false, Px::Full); s.add(true, false, Px::EmptyGrid); s.add(true, true, Px::Full);
            chk(s.build(sc) && sc.layers.size() == 1u, "R8 an empty clip base has nothing to clip to");
        }
        {
            // Cels of an animation folder: only one belongs to this frame.
            FakeStack s;
            s.add(true, false, Px::Full);
            uint8_t* off_frame = s.add(true, false, Px::Full);
            *reinterpret_cast<uint32_t*>(off_frame + 0x168) |= 0x010000u;
            uint8_t* clipped = s.add(true, true, Px::Full);
            chk(!s.build(sc) && sc.ineligible.any() && sc.ineligible.reject_branch == 12u, "R8 this frame's cel clipped to another frame's cel is left to CSP");
            *reinterpret_cast<uint32_t*>(clipped + 0x168) |= 0x010000u;
            chk(s.build(sc) && sc.layers.size() == 1u, "R8 ... two cels of other frames are simply not drawn");
        }
        {
            FakeStack s;
            s.add(true, true, Px::Full); s.add(true, false, Px::Full);
            chk(s.build(sc) && sc.layers.size() == 2u, "R8 a clipped layer at the bottom of its folder is drawn unclipped, as CSP does");
        }
        {
            FakeStack s;
            s.add(true, false, Px::Full);
            uint8_t* fld = s.add(true, false, Px::Full, /*folder=*/true);
            chk(s.build(sc), "R8 plain folder is fine");
            static uint8_t fx[64]{};
            FakeStack::ptrs[{ fld, 0x012C }] = fx;
            sc = gp::FrameScene{};
            chk(!s.build(sc) && sc.ineligible.any() && sc.ineligible.reject_feature == static_cast<uint8_t>(gp::FeatureId::FolderLayerFx),
                "R8 a folder with an effect goes to the CPU (it was drawn without the effect)");
        }
        {
            FakeStack s;
            s.add(true, false, Px::Full); s.add(true, false, Px::NoLevels);
            sc = gp::FrameScene{};
            chk(!s.build(sc) && sc.ineligible.any(), "R8 a layer whose pixels cannot be read is refused, not left out");
        }
        {
            FakeStack s;
            s.add(true, false, Px::Full);
            alignas(16) static uint8_t ren[0x200]{};
            std::memset(ren, 0, sizeof(ren));
            chk(s.build(sc, ren), "R8 empty exclusion list");
            *reinterpret_cast<uint64_t*>(ren + 0x108) = 40ULL;
            sc = gp::FrameScene{};
            chk(!s.build(sc, ren) && sc.ineligible.any(), "R8 an exclusion list we cannot hold completely is refused");
        }
    }

    if (ctx) ctx->Release();
    if (dev) dev->Release();
    gh.set_latch_fn(nullptr);
    fresh();
    std::printf(fails == 0 ? "  [PASS] GPU reliability R1-R9\n" : "  GPU reliability: %d failure(s)\n", fails);
    return fails;
}

} // namespace gpu_reliability_tests
