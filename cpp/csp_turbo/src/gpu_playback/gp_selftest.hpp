#pragma once

// ============================================================================
// Engine 82 run-time self-test: does THIS graphics card and driver compute the same pixels as the CPU?
//
// One small synthetic scene (every blend mode with a mask, an isolated folder, a clipping group, a flat-colour tile and
// a resampled layer, one 256x256 tile each) goes through the real upload, compute and readback path once, before the
// first GPU frame is ever shown. A grid of samples is compared with ref_interpret_tile(), the CPU reference the unit
// tests already hold bit-exact against the shaders. A card that miscompiles a shader or returns empty memory differs in
// whole tiles, never in a few rounding steps, so the limits below have room for harmless last-bit differences.
// ============================================================================

#include "gp_engine.hpp"

namespace csp_turbo::gp {

enum class SelfTestVerdict : uint8_t { Pass = 0, WrongPixels = 1, Unavailable = 2 };

struct SelfTestResult {
    SelfTestVerdict verdict    = SelfTestVerdict::Unavailable;
    uint32_t        samples    = 0u;
    uint32_t        bad        = 0u;   // samples off by more than kSelfTestTolerance in any channel
    uint32_t        max_diff   = 0u;
    uint32_t        worst_tile = 0u;
    uint32_t        elapsed_us = 0u;
    uint32_t        step       = 0u;   // Unavailable: how far it got (1 engine, 2 render, 3 exact, 4 readback, 5 reference)
};

inline constexpr uint32_t kSelfTestTolerance  = 4u;   // levels per channel
inline constexpr uint32_t kSelfTestStep       = 16u;  // every 16th pixel of every 16th row
inline constexpr uint32_t kSelfTestBadPermille = 5u;  // more than 0.5 % bad samples -> WrongPixels

// Every blend mode the GPU path accepts (gp_blend_kernels.inl).
inline constexpr uint8_t kSelfTestModes[] = {
    0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u,
    16u, 17u, 18u, 19u, 20u, 21u, 22u, 23u, 24u, 25u, 26u, 29u, 30u, 36u
};
inline constexpr uint32_t kSelfTestModeCount = static_cast<uint32_t>(sizeof(kSelfTestModes));
inline constexpr int32_t  kSelfTestGrid      = 6;   // 6 x 6 tiles
static_assert(kSelfTestModeCount + 4u <= static_cast<uint32_t>(kSelfTestGrid * kSelfTestGrid), "self-test tiles do not fit the grid");

// Three procedural source tiles: smooth and hard colour steps, alpha 0 / 255 / everything between, plus a flat tile.
class SelfTestSource final : public TileDataSource {
public:
    static constexpr uint64_t kKeyA = 0x5E1F000000000001ULL, kKeyB = 0x5E1F000000000002ULL,
                              kKeyFlat = 0x5E1F000000000003ULL, kKeyMask = 0x5E1F000000000004ULL;
    static constexpr uint32_t kFlatBgra = 0x9640C814u;

    static uint32_t color(uint64_t key, uint32_t x, uint32_t y) noexcept {
        if (key == kKeyFlat) return kFlatBgra;
        uint32_t h = (x >> 2) * 0x9E3779B1u ^ (y >> 2) * 0x85EBCA77u ^ static_cast<uint32_t>(key) * 0xC2B2AE3Du;
        h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
        const bool     hard = ((x ^ y) & 32u) != 0u;
        const uint32_t b = hard ? ((h & 1u) ? 255u : 0u) : ((x + (h & 15u)) & 255u);
        const uint32_t g = (h >> 8) & 255u;
        const uint32_t r = hard ? ((h & 2u) ? 255u : 0u) : ((y * 3u + (h >> 20)) & 255u);
        const uint32_t sel = (h >> 28) & 7u;
        const uint32_t a = (sel == 0u) ? 0u : ((sel <= 3u) ? 255u : (((h >> 16) & 255u)));
        return b | (g << 8) | (r << 16) | (a << 24);
    }
    static uint8_t mask(uint32_t x, uint32_t y) noexcept {
        const uint32_t v = (x * 5u + y * 3u) & 255u;
        return static_cast<uint8_t>(((x >> 5) & 3u) == 0u ? 0u : (((y >> 5) & 3u) == 0u ? 255u : v));
    }

    // The scene places the same few tiles dozens of times, so each one is computed once. May throw (caught by the caller).
    SelfTestSource() {
        for (std::vector<uint32_t>& p : pages_) p.resize(65536u);
        mask_.resize(65536u);
        for (uint32_t i = 0u; i < 65536u; ++i) {
            pages_[0][i] = color(kKeyA, i & 255u, i >> 8);
            pages_[1][i] = color(kKeyB, i & 255u, i >> 8);
            pages_[2][i] = kFlatBgra;
            mask_[i]     = mask(i & 255u, i >> 8);
        }
    }
    const std::vector<uint32_t>& color_page(uint64_t key) const noexcept { return pages_[(key == kKeyFlat) ? 2 : ((key == kKeyB) ? 1 : 0)]; }
    const std::vector<uint8_t>&  mask_page() const noexcept { return mask_; }

    bool peek_color_identity(const SurfaceDesc& sd, Lod lod, TileXY t, TileIdentity& id) const noexcept override {
        if (sd.is_mask) return false;
        return identity(sd, lod, t, id);
    }
    bool peek_mask_identity(const SurfaceDesc& sd, Lod lod, TileXY t, TileIdentity& id) const noexcept override {
        if (!sd.is_mask) return false;
        return identity(sd, lod, t, id);
    }
    bool read_color_tile(const SurfaceDesc& sd, Lod lod, TileXY t, uint32_t* dst, uint32_t stride, TileReadMeta& meta) noexcept override {
        meta = TileReadMeta{};
        if (!dst || !peek_color_identity(sd, lod, t, meta.id)) return false;
        const std::vector<uint32_t>& page = color_page(sd.stable_key);
        for (uint32_t y = 0u; y < 256u; ++y) std::memcpy(dst + static_cast<size_t>(y) * stride, page.data() + static_cast<size_t>(y) * 256u, 1024u);
        analyze_bgra_tile_facts(dst, stride, meta.all_empty, meta.uniform, meta.uniform_bgra, meta.all_opaque);
        return true;
    }
    bool read_mask_tile(const SurfaceDesc& sd, Lod lod, TileXY t, uint8_t* dst, uint32_t stride, MaskReadMeta& meta) noexcept override {
        meta = MaskReadMeta{};
        if (!dst || !peek_mask_identity(sd, lod, t, meta.id)) return false;
        for (uint32_t y = 0u; y < 256u; ++y) std::memcpy(dst + static_cast<size_t>(y) * stride, mask_.data() + static_cast<size_t>(y) * 256u, 256u);
        analyze_mask_tile_facts(dst, stride, meta.uniform, meta.uniform_a);
        return true;
    }

private:
    std::vector<uint32_t> pages_[3];
    std::vector<uint8_t>  mask_;

    static bool identity(const SurfaceDesc& sd, Lod lod, TileXY t, TileIdentity& id) noexcept {
        if (lod.k != 0u || t.x != 0 || t.y != 0) return false;
        id.te         = reinterpret_cast<const void*>(static_cast<uintptr_t>(sd.stable_key));
        id.tb_ptr     = static_cast<uintptr_t>(sd.stable_key & 0xFFFFu);
        id.tb_ctrl    = 1u;
        id.epoch      = 1ULL;
        id.format_sig = sd.is_mask ? 0x0100u : 0x0104u;
        return true;
    }
};

namespace detail {

inline uint32_t selftest_channel_diff(uint32_t a, uint32_t b) noexcept {
    const uint32_t aa = a >> 24, ab = b >> 24;
    uint32_t m = (aa > ab) ? (aa - ab) : (ab - aa);
    if (aa == 0u && ab == 0u) return 0u;        // the colour of a fully transparent pixel is not visible
    for (uint32_t s = 0u; s < 24u; s += 8u) {
        const uint32_t ca = (a >> s) & 0xFFu, cb = (b >> s) & 0xFFu;
        m = std::max(m, (ca > cb) ? (ca - cb) : (cb - ca));
    }
    return m;
}

} // namespace detail

// UI thread, between frames. Uses its own small engine on the shared device, so nothing of the real one is touched.
// `corrupt_for_test` flips one tile of the readback: the unit tests prove with it that a wrong picture is caught.
inline SelfTestResult run_gpu_selftest_untimed(ID3D11Device* dev, ID3D11DeviceContext* ctx, bool corrupt_for_test) noexcept {
    SelfTestResult out{};
    if (!dev || !ctx) return out;
    try {
        EngineVramConfig vcfg{};
        vcfg.caps   = FrameWindowCaps{ 2048, 2048 };
        vcfg.lut_mb = 0u;
        GpuPlaybackEngine eng;
        out.step = 1u;
        if (!eng.init(dev, ctx, 1ULL, (128ULL << 20) + frame_window_bytes(vcfg.caps), vcfg)) {
            ctx->ClearState();
            return out; // no memory or no shaders: ensure_engine_ready() reports that on its own
        }

        out.step = 2u;
        SelfTestSource src;
        SurfaceTable   surfaces;
        auto add = [&](uint64_t key, bool is_mask) {
            SurfaceDesc sd{};
            sd.stable_key = key;
            sd.is_mask    = is_mask;
            sd.num_levels = 1u;
            sd.levels[0].w = 256; sd.levels[0].h = 256;
            sd.levels[0].tiles_x = 1; sd.levels[0].tiles_y = 1;
            sd.levels[0].valid = true;
            sd.bbox_x1 = 256; sd.bbox_y1 = 256;
            sd.occ = OccPyramid::all(1, 1);
            return surfaces.upsert(sd);
        };
        const SurfaceId a = add(SelfTestSource::kKeyA, false), b = add(SelfTestSource::kKeyB, false),
                        flat = add(SelfTestSource::kKeyFlat, false), m = add(SelfTestSource::kKeyMask, true);

        FrameScene sc{};
        sc.canvas_w = kSelfTestGrid * 256;
        sc.canvas_h = kSelfTestGrid * 256;
        sc.doc_id   = 0x5E1F7E57ULL;
        uint64_t next_id = 1ULL;
        auto leaf = [&](uint32_t tile, SurfaceId color, uint8_t blend, uint16_t opacity) {
            LayerState l{};
            l.layer_id = next_id++;
            l.color    = color;
            l.blend    = blend;
            l.opacity  = opacity;
            l.ox = static_cast<int32_t>(tile % static_cast<uint32_t>(kSelfTestGrid)) * 256;
            l.oy = static_cast<int32_t>(tile / static_cast<uint32_t>(kSelfTestGrid)) * 256;
            l.mox = l.ox;
            l.moy = l.oy;
            return l;
        };
        for (uint32_t i = 0u; i < kSelfTestModeCount; ++i) {
            sc.layers.push_back(leaf(i, a, 0u, 256u));
            LayerState top = leaf(i, b, kSelfTestModes[i], 197u);
            top.mask[0] = m;
            sc.layers.push_back(top);
        }
        const uint32_t t_folder = kSelfTestModeCount, t_clip = t_folder + 1u, t_flat = t_folder + 2u, t_affine = t_folder + 3u;
        {
            LayerState fld = leaf(t_folder, SurfaceId{}, 2u, 150u);
            fld.kind = NodeKind::FolderIsolated;
            sc.layers.push_back(leaf(t_folder, a, 0u, 256u));
            const size_t fi = sc.layers.size();
            sc.layers.push_back(fld);
            sc.layers.push_back(leaf(t_folder, b, 0u, 256u));
            sc.layers.push_back(leaf(t_folder, a, 11u, 120u));
            sc.layers[fi].subtree_end = static_cast<uint32_t>(sc.layers.size());
        }
        {
            sc.layers.push_back(leaf(t_clip, b, 0u, 230u));
            LayerState clipped = leaf(t_clip, a, 0u, 200u);
            clipped.flags = kNodeClipped;
            sc.layers.push_back(clipped);
        }
        sc.layers.push_back(leaf(t_flat, flat, 0u, 256u));
        sc.layers.push_back(leaf(t_flat, b, 0u, 128u));
        {
            // A quarter turn maps pixel centres onto pixel centres, so the expected result is the source tile, turned.
            LayerState rot = leaf(t_affine, a, 0u, 256u);
            const double tx = static_cast<double>(rot.ox), ty = static_cast<double>(rot.oy);
            rot.ox = 0; rot.oy = 0;
            rot.flags = kNodeHasAffine;
            rot.affine_idx = 0u;
            sc.affines.push_back(LayerAffine2x3{ 0.0, -1.0, tx + 256.0, 1.0, 0.0, ty });
            sc.layers.push_back(rot);
        }

        const ViewWindow win{ Lod{ 0u }, sc.canvas_w, sc.canvas_h, TileXY{ 0, 0 },
                              TileXY{ static_cast<int16_t>(kSelfTestGrid), static_cast<int16_t>(kSelfTestGrid) } };
        CompileOptions opt{};
        opt.enable_memo      = false;
        opt.enable_occlusion = false;
        opt.enable_root_skip = false;
        opt.premul_output    = false;
        auto seq_for = [](size_t n, auto&& fn) { for (size_t i = 0u; i < n; ++i) fn(i); };
        // A clipping group asks for its upper layers only once its base is resident: a second pass completes the frame.
        FrameResult fr{};
        for (int pass = 0; pass < 3; ++pass) {
            fr = eng.render(sc, surfaces, win, src, 2000u, opt, /*generate_mips=*/false, seq_for);
            if (!fr.ok || fr.exact) break;
        }
        std::vector<uint32_t> gpu;
        int32_t gw = 0, gh = 0;
        out.step = !fr.ok ? 2u : (!fr.exact ? 3u : 4u);
        const bool have = fr.ok && fr.exact && eng.readback_frame_bgra(gpu, gw, gh) && gw >= sc.canvas_w && gh >= sc.canvas_h;
        if (!have) {
            eng.release_all();
            ctx->ClearState();
            return out;
        }
        if (corrupt_for_test) {
            for (int32_t y = 0; y < 256; ++y) {
                for (int32_t x = 0; x < 256; ++x) gpu[static_cast<size_t>(y) * static_cast<size_t>(gw) + static_cast<size_t>(x)] ^= 0x00FF00FFu;
            }
        }

        out.step = 5u;
        // The same scene once more, on the CPU reference, against the pages the GPU just read.
        FramePlan   ref{};
        MemoHistory hist{};
        opt.frame_origin = eng.frame_window().t0;
        compile_frame(sc, surfaces, win, eng.debug_pool(), hist, opt, ref);
        CpuPageStore store{};
        store.solid_palette = ref.solid_palette;
        for (const TileOp& op : ref.ops) {
            for (int q = 0; q < 4; ++q) {
                const PageRef pr{ op.quad[q] };
                PagePool::PageKey pk{};
                if (pr.kind() == PageKind::Src && store.color_pages.count(pr.bits) == 0u && eng.debug_pool().debug_lookup_color_key(pr, pk)) {
                    store.color_pages[pr.bits] = src.color_page(pk.surface_key);
                } else if (pr.kind() == PageKind::Mask && store.mask_pages.count(pr.bits) == 0u && eng.debug_pool().debug_lookup_mask_key(pr, pk)) {
                    store.mask_pages[pr.bits] = src.mask_page();
                }
            }
        }
        uint32_t worst_bad = 0u;
        std::vector<uint32_t> cpu;
        for (const TileProgram& prog : ref.programs) {
            const uint32_t ti = static_cast<uint32_t>(prog.tile.y) * static_cast<uint32_t>(kSelfTestGrid) + static_cast<uint32_t>(prog.tile.x);
            const bool affine = (ti == t_affine);
            if (!affine) ref_interpret_tile(prog, ref.ops, store, cpu, kSelfTestStep);
            uint32_t tile_bad = 0u;
            for (uint32_t y = 0u; y < 256u; y += kSelfTestStep) {
                for (uint32_t x = 0u; x < 256u; x += kSelfTestStep) {
                    const uint32_t want = affine ? SelfTestSource::color(SelfTestSource::kKeyA, y, 255u - x) : cpu[y * 256u + x];
                    const size_t gi = (static_cast<size_t>(prog.tile.y) * 256u + y) * static_cast<size_t>(gw) +
                                      static_cast<size_t>(prog.tile.x) * 256u + x;
                    const uint32_t d = detail::selftest_channel_diff(gpu[gi], want);
                    ++out.samples;
                    out.max_diff = std::max(out.max_diff, d);
                    if (d > kSelfTestTolerance) ++tile_bad;
                }
            }
            out.bad += tile_bad;
            if (tile_bad > worst_bad) { worst_bad = tile_bad; out.worst_tile = ti; }
        }
        eng.release_all();
        ctx->ClearState();
        const uint32_t expect_samples = (kSelfTestModeCount + 4u) * (256u / kSelfTestStep) * (256u / kSelfTestStep);
        if (out.samples < expect_samples) return out; // the reference plan lost tiles: no verdict
        out.verdict = (static_cast<uint64_t>(out.bad) * 1000u > static_cast<uint64_t>(out.samples) * kSelfTestBadPermille)
            ? SelfTestVerdict::WrongPixels : SelfTestVerdict::Pass;
    } catch (...) {
        out.verdict = SelfTestVerdict::Unavailable;
    }
    return out;
}

inline SelfTestResult run_gpu_selftest(ID3D11Device* dev, ID3D11DeviceContext* ctx, bool corrupt_for_test = false) noexcept {
    LARGE_INTEGER f{}, q0{}, q1{};
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    SelfTestResult out = run_gpu_selftest_untimed(dev, ctx, corrupt_for_test);
    QueryPerformanceCounter(&q1);
    if (f.QuadPart > 0) out.elapsed_us = static_cast<uint32_t>(((q1.QuadPart - q0.QuadPart) * 1000000LL) / f.QuadPart);
    return out;
}

} // namespace csp_turbo::gp
