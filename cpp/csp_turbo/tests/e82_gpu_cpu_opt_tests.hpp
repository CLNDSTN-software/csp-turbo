#pragma once
// ============================================================================
// Engine 82 CPU-bottleneck elimination + GPU VRAM / 3D-cache pass (--gpu-cpu-opt; also in the default run):
//   V1 dedicated-VRAM exemption math (QuerySystemAndProcessMemory detour + CspMemPressureMonitor)
//   V2 GPU-sized auto VRAM budget (compute_e82_auto_vram_budget_ex)
//   V3 ephemeral ResampleCS memo recycling (500+ animated resamples in a 512 MB budget, WARP)
//   V4 Canon3D tri-state phase-class audit + occupied-pixel texture energy
//   V5 Pose3D / Canon3D cap separation, frozen-pose protection, unfreeze on growth, alpha == 0 tiles
//   V6 staging-batch uploads (WARP parity vs UpdateSubresource), content-hash skip, GPU timestamp ring
//   V7 Engine 83 post-Canvas present alignment under an external Present1 limiter
// Included by test_and_bench.cpp after e82_canon3d_tests.hpp (reuses its WARP / mock helpers).
// ============================================================================

#include "e82_canon3d_tests.hpp"
#include "composition_host.hpp"
#include "gpu_vram_exempt.hpp"
#include "swap_memory_turbo.hpp"

#include <cstdio>
#include <memory>
#include <vector>

namespace e82_cpu_opt {

using namespace csp_turbo;
using e82_canon3d::BufSrc;
using e82_canon3d::eager_sd;
using e82_canon3d::make_warp;
using e82_canon3d::test_budget;
using e82_canon3d::test_vram;
using e82_canon3d::tex_tile;
using e82_canon3d::meta_of;
using e82_canon3d::cel_sd;
using e82_canon3d::cel_id;
using e82_canon3d::pose_sd;
using e82_canon3d::CelSrc;
using e82_canon3d::mix64;

static constexpr uint64_t MB = 1ULL << 20;

static void fill_buf(BufSrc::Buf& b, int32_t w, int32_t h, uint32_t seed, bool opaque) {
    b.w = w; b.h = h; b.mask = false;
    b.c.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    for (size_t i = 0; i < b.c.size(); ++i) {
        const uint64_t z = mix64(i ^ (static_cast<uint64_t>(seed) << 40));
        const uint32_t a = opaque ? 255u : static_cast<uint32_t>(64u + (z >> 56) % 160u);
        // premultiplied-safe: color channels <= alpha
        const uint32_t r = static_cast<uint32_t>((z >> 8) & 0xFFu) * a / 255u;
        const uint32_t g = static_cast<uint32_t>((z >> 16) & 0xFFu) * a / 255u;
        const uint32_t bl = static_cast<uint32_t>((z >> 24) & 0xFFu) * a / 255u;
        b.c[i] = (a << 24) | (r << 16) | (g << 8) | bl;
    }
}

// A 256 x 256 tile whose value depends on x only (1D texture, flat along y), opaque.
static std::vector<uint32_t> ramp_x_tile() {
    std::vector<uint32_t> t(65536u);
    for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x) {
            const uint32_t v = static_cast<uint32_t>((x * 7) & 0xFF);
            t[static_cast<size_t>(y) * 256u + x] = 0xFF000000u | (v << 16) | (v << 8) | v;
        }
    return t;
}
static std::vector<uint32_t> noise_tile(uint32_t seed) {
    std::vector<uint32_t> t(65536u);
    for (size_t i = 0; i < t.size(); ++i) t[i] = 0xFF000000u | static_cast<uint32_t>(mix64(i ^ (static_cast<uint64_t>(seed) << 32)) & 0x00FFFFFFu);
    return t;
}
// B(x, y) = A(x - dx, y): content moved right by dx (edge replicated).
static std::vector<uint32_t> shifted(const std::vector<uint32_t>& a, int dx) {
    std::vector<uint32_t> b(65536u);
    for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x) b[static_cast<size_t>(y) * 256u + x] = a[static_cast<size_t>(y) * 256u + std::clamp(x - dx, 0, 255)];
    return b;
}
static gp::CanonAuditVerdict audit_full(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b) {
    gp::CanonPhaseAudit acc{};
    gp::canon_audit_phase_accumulate(acc, a.data() + 257u, 256u, b.data(), 256u, 253, 253);
    return gp::canon_audit_phase_verdict(acc);
}

} // namespace e82_cpu_opt

static int run_e82_gpu_cpu_opt_tests() {
    using namespace e82_cpu_opt;
    std::printf("=== E82 GPU/CPU OPT: VRAM exemption, GPU-sized budget, ephemeral memos, canon audit/probe, caps, staging, E83 ===\n");
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) { std::printf("  [FAIL] GpuCpuOpt: %s\n", msg); ++fails; }
    };

    // ======================= V1: dedicated-VRAM exemption math =======================
    {
        using namespace vram_exempt;
        const uint64_t sum = 2000 * MB + 64 * MB + 100 * MB;
        chk(raw_exempt_bytes(2000 * MB, 64 * MB, 100 * MB, 11000 * MB) == sum + sum / 4ULL,
            "V1 raw = (E82 + E83 + presenter) x 1.25 when DXGI LOCAL usage covers it");
        chk(raw_exempt_bytes(4000 * MB, 0, 0, 3000 * MB) == 3000 * MB, "V1 raw clamped to DXGI LOCAL CurrentUsage (never CPU RAM)");
        chk(raw_exempt_bytes(4000 * MB, 0, 0, 0ULL) == 0ULL, "V1 unknown DXGI usage (WARP / no IDXGIAdapter3) -> no exemption");
        chk(raw_exempt_bytes(UINT64_MAX, UINT64_MAX, UINT64_MAX, 5000 * MB) == 5000 * MB, "V1 saturating sums never wrap");
        chk(taper_for_avail_phys(1000 * MB, 1535 * MB) == 0ULL && taper_for_avail_phys(1000 * MB, 1536 * MB) == 0ULL,
            "V1 free RAM below 1536 MB: exemption 0");
        chk(taper_for_avail_phys(1000 * MB, 2304 * MB) == 500 * MB, "V1 free RAM 2304 MB (mid taper): 50% exemption");
        chk(taper_for_avail_phys(1000 * MB, 3072 * MB) == 1000 * MB && taper_for_avail_phys(1000 * MB, 40000 * MB) == 1000 * MB,
            "V1 free RAM >= 3072 MB: full exemption");
        chk(taper_for_avail_phys(UINT64_MAX, 3071 * MB) <= UINT64_MAX && taper_for_avail_phys(UINT64_MAX, 3071 * MB) > 0ULL,
            "V1 taper overflow-safe");
        chk(apply_private_usage(8000 * MB, 2000 * MB, 10000 * MB, true) == 6000 * MB, "V1 PrivateUsage drops by the exemption");
        chk(apply_private_usage(1000 * MB, 2000 * MB, 10000 * MB, true) == 0ULL, "V1 PrivateUsage never below 0");
        chk(apply_private_usage(8000 * MB, 2000 * MB, 10000 * MB, false) == 8000 * MB, "V1 Stock Mode / hook inactive: exact passthrough");
        chk(apply_private_usage(8000 * MB, 2000 * MB, 1000 * MB, true) == 8000 * MB, "V1 low free RAM: exact passthrough");
        // The detour's out-struct layout (+0x08 AvailPhys, +0x20 PrivateUsage).
        alignas(8) uint8_t snap[0x30]{};
        const uint64_t avail = 20000 * MB, priv = 9900 * MB;
        std::memcpy(snap + kOffAvailPhys, &avail, 8);
        std::memcpy(snap + kOffPrivUsage, &priv, 8);
        uint64_t p2 = 0; std::memcpy(&p2, snap + kOffPrivUsage, 8);
        p2 = apply_private_usage(p2, 1500 * MB, avail, true);
        chk(p2 == 8400 * MB && kOffAvailPhys == 0x08u && kOffPrivUsage == 0x20u, "V1 out+0x20 PrivateUsage 9900 -> 8400 MB with 1500 MB dedicated VRAM");
        // CspMemPressureMonitor: the same exemption keeps E15/E27 from draining on VRAM charged to PrivateUsage.
        const MemPressureBudgets raw_b = compute_memory_budgets(9650 * MB, 9900 * MB, 300 * MB, 64 * MB, 1024u, 256u, 8000 * MB);
        const MemPressureBudgets ex_b  = compute_memory_budgets(9650 * MB, apply_private_usage(9900 * MB, 1500 * MB, avail, true),
                                                                300 * MB, 64 * MB, 1024u, 256u, 8000 * MB);
        chk(raw_b.under_pressure && !ex_b.under_pressure && ex_b.eff_comp_cache_bytes >= raw_b.eff_comp_cache_bytes,
            "V1 mem_pressure: 1.5 GB of dedicated VRAM no longer reads as CSP over its MemCheck cap");
    }

    // ======================= V2: GPU-sized auto VRAM budget =======================
    {
        auto ram35 = [](uint64_t avail) { return (avail / 100ULL) * 35ULL + ((avail % 100ULL) * 35ULL) / 100ULL; };
        auto gpu40 = [](uint64_t g) { return (g / 100ULL) * 40ULL + ((g % 100ULL) * 40ULL) / 100ULL; };
        E82AutoBudgetIn in{};
        in.exempt_hook_active = true;
        in.dedicated_vram_bytes = 12ULL << 30; in.gpu_local_budget = 11ULL << 30;
        in.avail_phys_bytes = 11ULL << 30; in.total_phys_bytes = 48ULL << 30;
        in.csp_mem_limit_bytes = 9650 * MB; in.non_e82_priv_bytes = 9500 * MB; in.external_vram_bytes = 234 * MB;
        chk(compute_e82_auto_vram_budget_ex(in) == 3072 * MB,
            "V2 hook active: 12 GB GPU (11 GB DXGI budget) + 11 GB free RAM -> 3072 MB (no longer the 512 MB floor)");
        in.avail_phys_bytes = 2ULL << 30; in.external_vram_bytes = 0ULL;
        chk(compute_e82_auto_vram_budget_ex(in) == ram35(2ULL << 30),
            "V2 hook active: 12 GB GPU + 2 GB free RAM -> clamped to 35% of free RAM (a low-RAM PC never pages)");
        in.avail_phys_bytes = 1ULL << 30;
        chk(compute_e82_auto_vram_budget_ex(in) == 512 * MB, "V2 hook active: tiny free RAM -> the 512 MB floor");
        in.dedicated_vram_bytes = 4ULL << 30; in.gpu_local_budget = 3584 * MB; in.avail_phys_bytes = 30ULL << 30;
        chk(compute_e82_auto_vram_budget_ex(in) == gpu40(3584 * MB), "V2 hook active: 4 GB GPU -> 40% of its DXGI budget");
        in.gpu_local_budget = 0ULL;
        chk(compute_e82_auto_vram_budget_ex(in) == gpu40(4ULL << 30), "V2 no IDXGIAdapter3: falls back to dedicated_vram_bytes");
        // Hook inactive: the legacy csp_mem_limit clamp (tight) and the slab-aware 3072 MB ceiling (rich headroom).
        E82AutoBudgetIn lg{};
        lg.dedicated_vram_bytes = 12ULL << 30; lg.csp_mem_limit_bytes = 9600 * MB; lg.non_e82_priv_bytes = 9500 * MB;
        lg.external_vram_bytes = 234 * MB;
        chk(compute_e82_auto_vram_budget_ex(lg) == compute_e82_auto_vram_budget(0, 12ULL << 30, 9600 * MB, 9500 * MB, 234 * MB) &&
            compute_e82_auto_vram_budget_ex(lg) == (512 + 234) * MB,
            "V2 hook inactive + tight CSP commit: legacy csp_mem_limit clamp (512 MB + external)");
        lg.csp_mem_limit_bytes = 20000 * MB; lg.non_e82_priv_bytes = 4000 * MB;
        chk(compute_e82_auto_vram_budget_ex(lg) == 3072 * MB, "V2 hook inactive + rich commit headroom: slab-aware up to 3072 MB");
        lg.cfg_mb = 1536;
        lg.exempt_hook_active = true;
        chk(compute_e82_auto_vram_budget_ex(lg) == 1536 * MB, "V2 explicit gpu_playback_vram_mb wins in both modes");
        bool bounded = true;
        for (uint64_t g : { 0ULL, 2ULL << 30, 8ULL << 30, 24ULL << 30 })
            for (uint64_t av : { 0ULL, 512 * MB, 4ULL << 30, 64ULL << 30 }) {
                E82AutoBudgetIn x{}; x.exempt_hook_active = true; x.dedicated_vram_bytes = g; x.gpu_local_budget = g; x.avail_phys_bytes = av;
                const uint64_t b = compute_e82_auto_vram_budget_ex(x);
                bounded = bounded && b >= 512 * MB && b <= 3072 * MB + 0ULL;
            }
        chk(bounded, "V2 hook-active auto budget always within [512 MB, 3072 MB]");
    }

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* dctx = nullptr;
    if (!make_warp(&dev, &dctx)) {
        std::printf("  [FAIL] GpuCpuOpt: WARP device unavailable\n");
        return fails + 1;
    }

    // ======================= V3: ephemeral ResampleCS memos (WARP) =======================
    {
        const int32_t W = 1536, H = 1024;          // 6 x 4 = 24 tiles
        const int kAnimated = 21;                  // 21 x 24 = 504 animated resamples per frame
        BufSrc src;
        gp::SurfaceTable tbl;
        fill_buf(src.bufs[0xE1000001ULL], W, H, 11u, true);
        fill_buf(src.bufs[0xE1000002ULL], W, H, 12u, false);
        fill_buf(src.bufs[0xE1000003ULL], W, H, 13u, false);
        const gp::SurfaceId s_base = tbl.upsert(eager_sd(0xE1000001ULL, W, H, false));
        const gp::SurfaceId s_a    = tbl.upsert(eager_sd(0xE1000002ULL, W, H, false));
        const gp::SurfaceId s_b    = tbl.upsert(eager_sd(0xE1000003ULL, W, H, false));
        auto build = [&](int f) {
            gp::FrameScene sc{};
            sc.canvas_w = W; sc.canvas_h = H; sc.doc_id = 0xE1ULL;
            gp::LayerState paper{}; paper.kind = gp::NodeKind::Paper; paper.opacity = 256u; paper.paper_bgr = 0x00F0F0F0u; paper.layer_id = 1ULL;
            sc.layers.push_back(paper);
            for (int k = 0; k < 3; ++k) { // static prefix: memoized after two frames, must survive the resample churn
                gp::LayerState rl{}; rl.kind = gp::NodeKind::Raster; rl.opacity = 256u; rl.blend = 0u;
                rl.color = (k == 0) ? s_base : s_a; rl.layer_id = 10ULL + static_cast<uint64_t>(k);
                rl.opacity = static_cast<uint16_t>(k == 0 ? 256u : 180u);
                sc.layers.push_back(rl);
            }
            for (int k = 0; k < kAnimated; ++k) {
                const double s = 0.997 - 0.0005 * k;
                sc.affines.push_back(LayerAffine2x3{ s, 0.0, 0.37 * f + 0.11 * k, 0.0, s, 0.23 * f + 0.07 * k });
                gp::LayerState rl{}; rl.kind = gp::NodeKind::Raster; rl.opacity = static_cast<uint16_t>(120 + (k % 5) * 20);
                rl.blend = 0u; rl.color = (k & 1) ? s_a : s_b; rl.flags = gp::kNodeHasAffine;
                rl.affine_idx = static_cast<uint32_t>(k); rl.layer_id = 100ULL + static_cast<uint64_t>(k);
                sc.layers.push_back(rl);
            }
            return sc;
        };
        const gp::ViewWindow win{ gp::Lod{ 0u }, W, H, gp::TileXY{ 0, 0 }, gp::TileXY{ 6, 4 } };
        const gp::CompileOptions opt{ true, true, true, false };
        auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };
        gp::GpuPlaybackEngine eng;
        chk(eng.init(dev, dctx, 701ULL, test_budget(512), test_vram()), "V3 engine init at a 512 MB budget");
        bool all_ok = true, prefix_hit = false;
        uint32_t min_resamp = UINT32_MAX;
        const int kFrames = 5;
        for (int f = 0; f < kFrames && all_ok; ++f) {
            const gp::FrameScene sc = build(f);
            gp::FrameResult r{};
            for (int a = 0; a < 3; ++a) { r = eng.render(sc, tbl, win, src, 20000u, opt, false, seq); if (!r.ok || r.exact) break; }
            all_ok = all_ok && r.ok && r.exact;
            if (f >= 1) min_resamp = std::min<uint32_t>(min_resamp, r.stats.resample_jobs);
            if (f >= 2 && r.stats.prefix_memo_hits > 0u) prefix_hit = true;
        }
        char msg[256];
        std::snprintf(msg, sizeof(msg), "V3 %d animated frames, >= 500 resamples each (min %u): memo_exh %llu, strips %u, recycled %llu, prefix hits %d",
                      kFrames, min_resamp == UINT32_MAX ? 0u : min_resamp, static_cast<unsigned long long>(eng.memo_exhausted_frames()),
                      eng.hint_y_strips(), static_cast<unsigned long long>(eng.memo_ephemeral_recycled()), prefix_hit ? 1 : 0);
        chk(all_ok && min_resamp != UINT32_MAX && min_resamp >= 500u && eng.memo_exhausted_frames() == 0u && eng.hint_y_strips() == 1u &&
            eng.memo_ephemeral_recycled() > 0u && prefix_hit, msg);
        std::printf("  [INFO] %s\n", msg);
        // Bit-exact: the warm engine (recycled ephemeral slots) == a cold engine rendering the same last frame.
        std::vector<uint32_t> warm, cold; int32_t ww = 0, wh = 0, cw = 0, ch = 0;
        const bool rb1 = eng.readback_frame_bgra(warm, ww, wh);
        gp::GpuPlaybackEngine eng2;
        eng2.init(dev, dctx, 702ULL, test_budget(512), test_vram());
        const gp::FrameScene last = build(kFrames - 1);
        gp::FrameResult r2{};
        for (int a = 0; a < 3; ++a) { r2 = eng2.render(last, tbl, win, src, 20000u, opt, false, seq); if (!r2.ok || r2.exact) break; }
        const bool rb2 = r2.ok && eng2.readback_frame_bgra(cold, cw, ch);
        chk(rb1 && rb2 && ww == cw && wh == ch && warm == cold,
            "V3 warm frame (recycled resample slots) is bit-identical to a cold render of the same frame (Keys bicubic untouched)");
        eng.release_all();
        eng2.release_all();
    }

    // ======================= V4: Canon3D tri-state audit + occupied-pixel texture energy =======================
    {
        const std::vector<uint32_t> zero(65536u, 0u);
        chk(audit_full(zero, zero) == gp::CanonAuditVerdict::Inconclusive && gp::canon_audit_phase_class(zero.data() + 257u, 256u, zero.data(), 256u, 253, 253),
            "V4 transparent overlap -> Inconclusive (the old strict 0 < 0 test failed it and latched the layer)");
        const std::vector<uint32_t> flat(65536u, 0xFF404040u);
        chk(audit_full(flat, flat) == gp::CanonAuditVerdict::Inconclusive, "V4 flat opaque overlap -> Inconclusive");
        const auto ramp = ramp_x_tile();
        chk(audit_full(ramp, ramp) == gp::CanonAuditVerdict::Pass,
            "V4 1D X-gradient overlap at the right place -> Pass (strict on X, <= on the flat Y axis)");
        chk(audit_full(ramp, shifted(ramp, 1)) == gp::CanonAuditVerdict::Fail, "V4 1D X-gradient overlap off by one px -> Fail");
        const auto nz = noise_tile(5u);
        chk(audit_full(nz, nz) == gp::CanonAuditVerdict::Pass && audit_full(nz, shifted(nz, 1)) == gp::CanonAuditVerdict::Fail,
            "V4 textured overlap: right place Pass, one px off Fail");
        // Strip-wide aggregation: one transparent pair beside a good textured pair never fails the strip.
        gp::CanonPhaseAudit acc{};
        gp::canon_audit_phase_accumulate(acc, zero.data() + 257u, 256u, zero.data(), 256u, 253, 253);
        gp::canon_audit_phase_accumulate(acc, nz.data() + 257u, 256u, nz.data(), 256u, 253, 253);
        chk(gp::canon_audit_phase_verdict(acc) == gp::CanonAuditVerdict::Pass, "V4 aggregated strip: transparent pair + textured pair -> Pass");
        // Occupied-pixel texture energy: a sparse pose (48 x 48 textured blob on a transparent tile) is textured now.
        std::vector<uint32_t> sparse(65536u, 0u);
        for (int y = 100; y < 148; ++y)
            for (int x = 60; x < 108; ++x) sparse[static_cast<size_t>(y) * 256u + x] = nz[static_cast<size_t>(y) * 256u + x];
        std::vector<uint32_t> tiny(65536u, 0u);
        for (int y = 10; y < 20; ++y)
            for (int x = 10; x < 20; ++x) tiny[static_cast<size_t>(y) * 256u + x] = nz[static_cast<size_t>(y) * 256u + x];
        chk(gp::canon_has_texture_energy(sparse.data()) && !gp::canon_has_texture_energy(zero.data()) &&
            !gp::canon_has_texture_energy(flat.data()) && !gp::canon_has_texture_energy(tiny.data()) && gp::canon_has_texture_energy(nz.data()),
            "V4 texture energy over occupied pixels: sparse 48x48 pose textured; transparent / flat / < 512 px not");
        chk(gp::kCanonAuditFailLatch == 2u, "V4 two consecutive failed audits latch (C15 covers the driver)");
    }

    // ======================= V5: Pose3D / Canon3D caps, frozen protection, unfreeze, alpha == 0 =======================
    {
        const auto px = tex_tile(31u);
        const gp::ContentKey ck{ 0x1234ULL, 0x5678ULL };
        {   // separate caps: canonical tiles never shrink the Pose3D room
            auto pool = std::make_unique<gp::PagePool>();
            pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
            gp::SurfaceTable tbl; CelSrc cs;
            pool->begin_frame(&tbl, &cs, 1ULL);
            const uint32_t ccap = pool->canon_cap_slots(), pcap = pool->pose_cap_slots();
            const gp::SurfaceDesc real = cel_sd(0x5A110000ULL, 4, 4);
            const gp::SurfaceDesc ca = gp::make_canon_surface(real, 0xC1ULL, gp::CanonSplit{}, 0u, 0, 0);
            const gp::CanonRect full{ 0, 0, 256, 256 };
            bool ok = true;
            for (uint32_t i = 0; i < ccap; ++i)
                ok = ok && pool->commit_canon_rect(ca, gp::Lod{ 0u }, gp::TileXY{ static_cast<int16_t>(i % 32u), static_cast<int16_t>(i / 32u) }, full, full, px.data(), 256u, true);
            char msg[200];
            std::snprintf(msg, sizeof(msg), "V5 canon at its own cap (%u) leaves Pose3D its whole cap (room %u of %u)", ccap, pool->pose_free_room(), pcap);
            chk(ok && pool->canon_slots_live() == ccap && pool->pose_free_room() == pcap && ccap + pcap <= pool->color_slot_capacity(), msg);
        }
        {   // Canon at its cap / with excess Cel never evicts a pose; frozen poses are never evicted by Canon
            auto pool = std::make_unique<gp::PagePool>();
            pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
            gp::SurfaceTable tbl; CelSrc cs;
            uint64_t frame = 1ULL;
            pool->begin_frame(&tbl, &cs, frame);
            const uint32_t cap_all = pool->color_slot_capacity();
            const gp::SurfaceDesc ps = pose_sd(0x5B000000ULL, 0x77ULL, 8, 8);
            uint32_t pose_ok = 0u;
            for (int i = 0; i < 40; ++i)
                pose_ok += pool->commit_pose_color_tile(ps, gp::Lod{ 0u }, gp::TileXY{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) },
                                                        meta_of(px), px.data(), ck, true) ? 1u : 0u;
            ++frame; pool->begin_frame(&tbl, &cs, frame);
            const gp::SurfaceDesc cel = cel_sd(0x5B100000ULL, 16, 16);
            uint32_t cels = 0u;
            for (uint32_t i = 0; i < cap_all - 40u; ++i) {
                const gp::TileXY t{ static_cast<int16_t>(i % 16u), static_cast<int16_t>(i / 16u) };
                gp::TileReadMeta m = meta_of(px); m.id = cel_id(cel, t);
                cels += pool->commit_color_tile(cel, gp::Lod{ 0u }, t, m, px.data()) ? 1u : 0u;
            }
            chk(pose_ok == 40u && cels == cap_all - 40u && pool->pose_slots_live() == 40u, "V5 setup: pose (40) + cels fill the pool");
            const gp::SurfaceDesc real = cel_sd(0x5B200000ULL, 4, 4);
            const gp::SurfaceDesc ca = gp::make_canon_surface(real, 0xC2ULL, gp::CanonSplit{}, 0u, 0, 0);
            const gp::CanonRect full{ 0, 0, 256, 256 };
            pool->set_pose_frozen(true);
            const bool frozen_commit = pool->commit_canon_rect(ca, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }, full, full, px.data(), 256u, true);
            chk(!frozen_commit && pool->pose_known(ps.page_key()) && pool->pose_slots_live() == 40u,
                "V5 frozen thrash guard: with no excess Cel / untouched Canon, Canon never evicts the frozen pose (paint goes Stock)");
            ++frame; pool->begin_frame(&tbl, &cs, frame); // the cels are untouched now
            const bool cel_first = pool->commit_canon_rect(ca, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }, full, full, px.data(), 256u, true);
            chk(cel_first && pool->pose_known(ps.page_key()) && pool->pose_slots_live() == 40u && pool->cel_slots_live() == cap_all - 41u,
                "V5 Canon takes an excess untouched Cel slot before any pose (frozen pose kept)");
            pool->set_pose_frozen(false);
            uint32_t extra = 0u;
            for (uint32_t i = 1; i < pool->canon_cap_slots() + 8u; ++i)
                extra += pool->commit_canon_rect(ca, gp::Lod{ 0u }, gp::TileXY{ static_cast<int16_t>(i % 32u), static_cast<int16_t>(i / 32u) }, full, full, px.data(), 256u, true) ? 1u : 0u;
            chk(pool->canon_slots_live() == pool->canon_cap_slots() && pool->pose_known(ps.page_key()) && pool->pose_slots_live() == 40u,
                "V5 Canon at its own cap recycles its own tiles only: the pose is never evicted");
            (void)extra;
        }
        {   // unfreeze on growth: a larger budget raises pose_cap_slots (the renderer resets the thrash guard then)
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 711ULL, test_budget(104), test_vram());
            const uint32_t cap0 = eng.pose_cap_slots();
            const bool rb = eng.rebudget(test_budget(1024), 0ULL);
            chk(rb && eng.pose_cap_slots() > cap0, "V5 rebudget growth raises pose_cap_slots (renderer unfreezes Pose3D admission)");
            gp::PoseAdmission adm{}; adm.frozen = true;
            gp::pose_admission_reset(adm);
            chk(!adm.frozen && gp::pose_admit_evict(adm), "V5 pose_admission_reset unfreezes");
            eng.release_all();
        }
        {   // alpha == 0 with dirty RGB (OpenGL readback junk): all_empty, zero VRAM slots
            std::vector<uint32_t> junk(65536u);
            for (size_t i = 0; i < junk.size(); ++i) junk[i] = static_cast<uint32_t>(mix64(i) & 0x00FFFFFFu);
            const gp::TileReadMeta m = meta_of(junk);
            auto pool = std::make_unique<gp::PagePool>();
            pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
            gp::SurfaceTable tbl; CelSrc cs;
            pool->begin_frame(&tbl, &cs, 1ULL);
            const gp::SurfaceDesc cel = cel_sd(0x5C000000ULL, 4, 4);
            gp::TileReadMeta cm = m; cm.id = cel_id(cel, gp::TileXY{ 1, 1 });
            const bool c_ok = pool->commit_color_tile(cel, gp::Lod{ 0u }, gp::TileXY{ 1, 1 }, cm, junk.data());
            const gp::SurfaceDesc ps = pose_sd(0x5C100000ULL, 0x99ULL, 4, 4);
            const bool p_ok = pool->commit_pose_color_tile(ps, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }, m, junk.data(), ck, true);
            chk(m.all_empty && c_ok && p_ok && pool->cel_slots_live() == 0u && pool->pose_slots_live() == 0u,
                "V5 alpha == 0 tiles with non-zero RGB are all_empty: 0 VRAM slots for cels and sparse 3D poses");
        }
    }

    // ======================= V6: staging-batch uploads, content-hash skip, GPU timestamps (WARP) =======================
    {
        const int32_t W = 2048, H = 1024; // 8 x 4 = 32 tiles per layer, 3 layers -> 96 streamed tiles
        BufSrc src;
        gp::SurfaceTable tbl;
        std::vector<gp::SurfaceId> sids;
        for (int k = 0; k < 3; ++k) {
            fill_buf(src.bufs[0xE6000000ULL + static_cast<uint64_t>(k)], W, H, 60u + static_cast<uint32_t>(k), k == 0);
            sids.push_back(tbl.upsert(eager_sd(0xE6000000ULL + static_cast<uint64_t>(k), W, H, false)));
        }
        gp::FrameScene sc{};
        sc.canvas_w = W; sc.canvas_h = H; sc.doc_id = 0xE6ULL;
        gp::LayerState paper{}; paper.kind = gp::NodeKind::Paper; paper.opacity = 256u; paper.paper_bgr = 0x00FFFFFFu; paper.layer_id = 1ULL;
        sc.layers.push_back(paper);
        for (int k = 0; k < 3; ++k) {
            gp::LayerState rl{}; rl.kind = gp::NodeKind::Raster; rl.opacity = static_cast<uint16_t>(k == 0 ? 256 : 200); rl.blend = static_cast<uint8_t>(k == 2 ? 8u : 0u);
            rl.color = sids[static_cast<size_t>(k)]; rl.layer_id = 20ULL + static_cast<uint64_t>(k);
            sc.layers.push_back(rl);
        }
        const gp::ViewWindow win{ gp::Lod{ 0u }, W, H, gp::TileXY{ 0, 0 }, gp::TileXY{ 8, 4 } };
        const gp::CompileOptions opt{ true, true, true, false };
        auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };
        gp::GpuPlaybackEngine es, eu;
        es.init(dev, dctx, 721ULL, test_budget(256), test_vram());
        eu.init(dev, dctx, 722ULL, test_budget(256), test_vram());
        eu.set_staging_uploads(false);
        const gp::FrameResult rs = es.render(sc, tbl, win, src, 20000u, opt, false, seq);
        const gp::FrameResult ru = eu.render(sc, tbl, win, src, 20000u, opt, false, seq);
        std::vector<uint32_t> ps, pu; int32_t sw = 0, sh = 0, uw = 0, uh = 0;
        const bool okr = rs.ok && ru.ok && es.readback_frame_bgra(ps, sw, sh) && eu.readback_frame_bgra(pu, uw, uh);
        char msg[220];
        std::snprintf(msg, sizeof(msg), "V6 staging batch (%llu tiles, %llu batches, %llu fallbacks) == UpdateSubresource path bit-exact (%u uploads)",
                      static_cast<unsigned long long>(es.staged_tiles()), static_cast<unsigned long long>(es.staged_batches()),
                      static_cast<unsigned long long>(es.staged_fallbacks()), rs.stats.tiles_uploaded);
        chk(okr && rs.exact && ru.exact && sw == uw && sh == uh && ps == pu && es.staged_tiles() >= 90u && eu.staged_tiles() == 0u &&
            rs.stats.tiles_uploaded == ru.stats.tiles_uploaded && gp::GpuPlaybackEngine::kStreamBatch == 128u, msg);
        std::printf("  [INFO] %s\n", msg);
        // GPU timestamp ring: several frames, never waited on; results arrive within a few frames.
        for (int f = 0; f < 8; ++f) {
            src.bufs[0xE6000002ULL].ver += 1u; // top layer changes: re-upload + re-dispatch every frame
            (void)es.render(sc, tbl, win, src, 20000u, opt, false, seq);
            std::vector<uint32_t> tmp; int32_t tw = 0, th = 0;
            (void)es.readback_frame_bgra(tmp, tw, th);
        }
        std::snprintf(msg, sizeof(msg), "V6 D3D11 timestamp ring read back non-blocking (frames %llu skips %llu last %u us)",
                      static_cast<unsigned long long>(es.gpu_query_frames()), static_cast<unsigned long long>(es.gpu_query_skips()), es.gpu_us_last());
        chk(es.gpu_query_frames() > 0u, msg);
        std::printf("  [INFO] %s\n", msg);
        es.release_all();
        eu.release_all();
        // Content-hash skip (lazy / 3D tiles): an unchanged tile under a new identity is not re-uploaded.
        auto pool = std::make_unique<gp::PagePool>();
        pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
        gp::SurfaceTable t2; CelSrc cs;
        pool->begin_frame(&t2, &cs, 1ULL);
        const auto px = tex_tile(77u);
        const uint64_t h1 = gp::GpuPlaybackEngine::tile_content_hash(px.data(), 256u);
        const gp::SurfaceDesc lz = cel_sd(0xE6100000ULL, 4, 4);
        gp::TileReadMeta m1 = meta_of(px); m1.id = cel_id(lz, gp::TileXY{ 2, 1 });
        gp::TileReadMeta m2 = m1; m2.id.epoch = 2ULL;
        gp::TileReadMeta m3 = m1; m3.id.epoch = 3ULL;
        bool skip1 = true, skip2 = false, skip3 = true;
        const bool c1 = pool->commit_color_tile(lz, gp::Lod{ 0u }, gp::TileXY{ 2, 1 }, m1, px.data(), h1, &skip1);
        const uint64_t up1 = pool->stats().color_pages_uploaded;
        const bool c2 = pool->commit_color_tile(lz, gp::Lod{ 0u }, gp::TileXY{ 2, 1 }, m2, px.data(), h1, &skip2);
        const uint64_t up2 = pool->stats().color_pages_uploaded;
        auto px3 = px; px3[1000] ^= 0x00010101u;
        const uint64_t h3 = gp::GpuPlaybackEngine::tile_content_hash(px3.data(), 256u);
        const bool c3 = pool->commit_color_tile(lz, gp::Lod{ 0u }, gp::TileXY{ 2, 1 }, m3, px3.data(), h3, &skip3);
        chk(c1 && c2 && c3 && !skip1 && skip2 && !skip3 && up2 == up1 && pool->stats().color_pages_uploaded == up1 + 1u &&
            pool->color_resident(lz, gp::Lod{ 0u }, gp::TileXY{ 2, 1 }, m3.id) && h1 != h3 && pool->hash_skips() == 1u &&
            pool->debug_color_px_hash(lz, gp::Lod{ 0u }, gp::TileXY{ 2, 1 }) == h3,
            "V6 content-hash skip: same pixels under a new identity -> no upload; changed pixels -> upload");
    }

    // ======================= V7: E83 post-Canvas present alignment =======================
    {
        const uint64_t f = 10000000ULL, ms = f / 1000ULL, t0 = 1000ULL * f;
        const uint64_t p24 = 41667ULL;
        auto al = [&](uint64_t since_canvas_ms10, uint64_t period_us, bool active, uint64_t pending_ms) {
            const uint64_t now = t0;
            return starved_present_aligned(now, f, now - pending_ms * ms, now - since_canvas_ms10 * (ms / 10ULL), period_us, active);
        };
        chk(!al(50, p24, false, 120), "V7 24 fps Canvas, 5 ms after its present: a starved Timeline frame waits (limiter would sleep)");
        chk(al(180, p24, false, 120), "V7 24 fps Canvas, 18 ms after: inside the free post-Canvas window -> present");
        chk(!al(300, p24, false, 120), "V7 24 fps Canvas, 30 ms after: too close to the next Canvas frame -> wait");
        chk(!al(180, p24, true, 120), "V7 never two Present1 on one blit");
        chk(al(50, p24, false, 260), "V7 hard bound (250 ms) presents anyway");
        chk(al(50, 16667ULL, false, 120) && al(50, 0ULL, false, 120), "V7 60 Hz / unknown Canvas cadence: legacy starvation present");
        chk(al(1500, p24, false, 120), "V7 Canvas idle (no present for 150 ms): legacy starvation present");
        chk(pace_layer_present(CompositionLayer::Timeline, t0, f, true, false, t0 - 5ULL * ms, t0 - 120ULL * ms, t0 - 5ULL * ms, p24) &&
            !pace_layer_present(CompositionLayer::Timeline, t0, f, true, false, t0 - 18ULL * ms, t0 - 120ULL * ms, t0 - 18ULL * ms, p24) &&
            !pace_layer_present(CompositionLayer::Timeline, t0, f, true, false, t0 - 5ULL * ms, t0 - 120ULL * ms),
            "V7 pace_layer_present: starved frame deferred to the post-Canvas window; default args keep the legacy bound");
        // CompositionHost measures the Canvas cadence.
        e83_pr1::MockCompBackend mb;
        CompositionHost host(&mb);
        host.debug_set_qpc_freq(f);
        host.record_present_qpc(t0, CompositionLayer::Canvas);
        host.record_present_qpc(t0 + p24 * 10ULL, CompositionLayer::Canvas);
        chk(host.canvas_period_us() >= p24 - 1ULL && host.canvas_period_us() <= p24 + 1ULL, "V7 host tracks the Canvas Present1 cadence");
        // 1 s simulation at 24 fps: the Timeline is starved every Canvas period (live: starved=56/57) and flushes from
        // ticks at +5 / +20 / +38 ms after each Canvas present. Limiter model: a Present1 < 16.667 ms after the previous
        // one sleeps the rest (charged to whichever layer presents second).
        struct Sim { uint64_t sleep_us = 0, canvas_sleep_us = 0; uint32_t e83 = 0; };
        auto run = [&](bool aligned) {
            CompositionHost h(&mb);
            h.debug_set_qpc_freq(f);
            Sim s{};
            uint64_t last_present = 0ULL;
            auto present = [&](uint64_t q, CompositionLayer l) {
                if (last_present != 0ULL) {
                    const uint64_t gap = comp_qpc_elapsed_us(last_present, q, f);
                    if (gap < 16667ULL) { s.sleep_us += 16667ULL - gap; if (l == CompositionLayer::Canvas) s.canvas_sleep_us += 16667ULL - gap; }
                }
                h.record_present_qpc(q, l);
                last_present = q;
            };
            present(t0 - p24 * 10ULL, CompositionLayer::Canvas); // the Canvas was already streaming
            for (uint64_t c = 0; c < 24ULL; ++c) {
                const uint64_t qc = t0 + c * p24 * 10ULL;
                present(qc, CompositionLayer::Canvas);
                const uint64_t pending_since = qc - 120ULL * ms; // starved
                for (uint64_t off_ms : { 5ULL, 20ULL, 38ULL }) {
                    const uint64_t q = qc + off_ms * ms;
                    const bool defer = aligned
                        ? h.should_pace_layer_present(CompositionLayer::Timeline, q, f, true, false, pending_since)
                        : pace_layer_present(CompositionLayer::Timeline, q, f, true, false, h.last_any_present_qpc(), pending_since);
                    if (!defer) { present(q, CompositionLayer::Timeline); ++s.e83; break; }
                }
            }
            return s;
        };
        const Sim legacy = run(false), aligned = run(true);
        char msg[220];
        std::snprintf(msg, sizeof(msg), "V7 24 fps starved Timeline: limiter sleep %.1f -> %.1f ms/s, Canvas sleep %.1f -> %.1f ms/s, e83 %u/%u",
                      legacy.sleep_us / 1000.0, aligned.sleep_us / 1000.0, legacy.canvas_sleep_us / 1000.0, aligned.canvas_sleep_us / 1000.0,
                      legacy.e83, aligned.e83);
        chk(aligned.sleep_us == 0ULL && aligned.canvas_sleep_us == 0ULL && aligned.e83 == 24u && legacy.sleep_us > aligned.sleep_us, msg);
        std::printf("  [INFO] %s\n", msg);
    }

    dctx->Release();
    dev->Release();
    std::printf(fails == 0 ? "  [PASS] E82 GPU/CPU OPT: all checks passed\n" : "  [FAIL] E82 GPU/CPU OPT: %d failures\n", fails);
    return fails;
}
