#pragma once
// ============================================================================
// Engine 82 canonical-space 3D cache + pose hygiene + duplicate paints (canonical design Section 8):
//   C1-C15 (headless, pure + driver orchestration on a mock CSP film), G1-G7 (D3D11 WARP parity through the real
//   PagePool / compositor / CanonDriver), Z1-Z10 (pose hygiene), D1-D4 (duplicate paints), and the canonical cache
//   upgrade: T-COALESCE (strip coalescing), T-ALLOC (Bug A), T-PIN (Bug B), T-CAMSEAM (camera seam + probe tile),
//   T-APRON (Bug C), T-AUDIT (audit throttle).
// Included by test_and_bench.cpp; run alone with `csp_turbo_tests.exe --e82-canon3d`.
// ============================================================================

#include "gpu_playback_renderer.hpp"
#include "config_and_stats.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace e82_canon3d {

using namespace csp_turbo;

static bool make_warp(ID3D11Device** dev, ID3D11DeviceContext** ctx) {
    *dev = nullptr; *ctx = nullptr;
    HMODULE h11 = LoadLibraryW(L"d3d11.dll");
    if (!h11) return false;
    auto fn = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"));
    if (!fn) return false;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    return SUCCEEDED(fn(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2u, D3D11_SDK_VERSION, dev, &got, ctx)) && *dev && *ctx;
}
static gp::EngineVramConfig test_vram() {
    gp::EngineVramConfig c{};
    c.caps   = gp::FrameWindowCaps{ 2048, 2048 };
    c.lut_mb = 0u;
    return c;
}
static uint64_t test_budget(uint64_t mb) {
    return (std::max<uint64_t>(mb, 104u) << 20) + gp::frame_window_bytes(gp::FrameWindowCaps{ 2048, 2048 });
}

static inline uint64_t mix64(uint64_t z) noexcept {
    z += 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

// ---- film: lattice F_int(c) (pixel c has its center at c + 0.5) and its continuous sampling ----
struct Film {
    int      kind = 0;   // 0 = hash noise (bilinear between lattice points), 1 = smooth sinusoid ramps (analytic),
                         // 2 = smooth value noise (cosine-interpolated 8 px lattice: a real 3D render is smooth),
                         // 3 = value noise inside a central box only (flat elsewhere: empty corners), 4 = flat
    uint32_t seed = 1u;
    double   box_cx = 430.0, box_cy = 385.0, box_hw = 270.0, box_hh = 175.0; // kind 3 textured box (film coordinates)
    static int32_t ch(uint32_t px, int sh) noexcept { return static_cast<int32_t>((px >> sh) & 0xFFu); }
    // Smooth: B ~ 4.9 LSB/px along x (period 128), G ~ 3.0 LSB/px along y (period 192), R mixed.
    double smooth(int c, double u, double v) const noexcept {
        const double k = static_cast<double>(seed % 7u);
        if (c == 0) return 128.0 + 100.0 * std::sin(6.283185307179586 * (u + 3.0 * k) / 128.0);
        if (c == 1) return 128.0 + 92.0 * std::sin(6.283185307179586 * (v + 5.0 * k) / 192.0);
        return 128.0 + 60.0 * std::sin(6.283185307179586 * (u + v + k) / 300.0);
    }
    double vnoise(int c, double u, double v) const noexcept {
        const double gx = u / 8.0, gy = v / 8.0;
        const double x0 = std::floor(gx), y0 = std::floor(gy);
        const double sx = 0.5 - 0.5 * std::cos(3.141592653589793 * (gx - x0));
        const double sy = 0.5 - 0.5 * std::cos(3.141592653589793 * (gy - y0));
        auto h = [&](double xx, double yy) {
            const uint64_t k = mix64((static_cast<uint64_t>(static_cast<int64_t>(xx)) << 32) ^ static_cast<uint64_t>(static_cast<int64_t>(yy) & 0xFFFFFFFF) ^
                                     (static_cast<uint64_t>(seed) << 40));
            return static_cast<double>((k >> (8 * c)) & 0xFFu);
        };
        const double a = h(x0, y0) * (1.0 - sx) + h(x0 + 1.0, y0) * sx;
        const double b = h(x0, y0 + 1.0) * (1.0 - sx) + h(x0 + 1.0, y0 + 1.0) * sx;
        return a * (1.0 - sy) + b * sy;
    }
    uint32_t lattice(int64_t cx, int64_t cy) const noexcept {
        if (kind != 0) return sample(static_cast<double>(cx) + 0.5, static_cast<double>(cy) + 0.5);
        const uint64_t h = mix64((static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) ^ static_cast<uint32_t>(cy) ^
                                 (static_cast<uint64_t>(seed) << 17));
        return 0xFF000000u | static_cast<uint32_t>(h & 0x00FFFFFFu);
    }
    // Film value seen by a pixel whose center maps to film coordinate (u, v).
    uint32_t sample(double u, double v) const noexcept {
        if (kind == 4) return 0xFF404040u;
        if (kind == 3 && (std::fabs(u - box_cx) >= box_hw || std::fabs(v - box_cy) >= box_hh)) return 0xFF404040u;
        if (kind == 2 || kind == 3) {
            uint32_t out = 0xFF000000u;
            for (int c = 0; c < 3; ++c) out |= static_cast<uint32_t>(std::lround(std::clamp(vnoise(c, u, v), 0.0, 255.0))) << (8 * c);
            return out;
        }
        if (kind == 1) {
            uint32_t out = 0xFF000000u;
            for (int c = 0; c < 3; ++c) {
                const double val = std::clamp(smooth(c, u, v), 0.0, 255.0);
                out |= static_cast<uint32_t>(std::lround(val)) << (8 * c);
            }
            return out;
        }
        const double fx = u - 0.5, fy = v - 0.5;
        const double x0 = std::floor(fx), y0 = std::floor(fy);
        const double ax = fx - x0, ay = fy - y0;
        if (ax < 1e-9 && ay < 1e-9) return lattice(static_cast<int64_t>(x0), static_cast<int64_t>(y0));
        const uint32_t p00 = lattice(static_cast<int64_t>(x0), static_cast<int64_t>(y0));
        const uint32_t p10 = lattice(static_cast<int64_t>(x0) + 1, static_cast<int64_t>(y0));
        const uint32_t p01 = lattice(static_cast<int64_t>(x0), static_cast<int64_t>(y0) + 1);
        const uint32_t p11 = lattice(static_cast<int64_t>(x0) + 1, static_cast<int64_t>(y0) + 1);
        uint32_t out = 0xFF000000u;
        for (int sh = 0; sh < 24; sh += 8) {
            const double v0 = ch(p00, sh) * (1.0 - ax) + ch(p10, sh) * ax;
            const double v1 = ch(p01, sh) * (1.0 - ax) + ch(p11, sh) * ax;
            out |= static_cast<uint32_t>(std::lround(v0 * (1.0 - ay) + v1 * ay)) << sh;
        }
        return out;
    }
    double smooth_truth(int c, double u, double v) const noexcept { return std::clamp(smooth(c, u, v), 0.0, 255.0); }
};

// ---- mock CSP: the real cache of one 3D layer at LOD k (TileEntry valid bits + pixels) ----
struct MockCsp final : public gp::CanonBackend {
    enum Mode { Honor = 0, Ignore = 1, IntOnly = 2 };
    Mode        mode = Honor;
    const Film* film = nullptr;
    double      tau_x = 0.0, tau_y = 0.0;   // frame translation at LOD k
    int32_t     w = 0, h = 0, tx_n = 0, ty_n = 0;
    bool        inval_ok = true;
    bool        read_fail = false;
    bool        cam_seam = true;            // false: Cam3DExtract2DSimilarity not hooked (snapped renders unshifted, calls 0)
    double      extra_shift_x = 0.0;        // audit tests: a wrong translation mapping
    double      noise_frac = 0.0;           // audit tests: per-pixel noise probability
    uint32_t    noise_lsb = 0u;
    uint32_t    noise_seed = 0u;
    uint64_t    renders = 0u, tiles_rendered = 0u, tiles_invalidated = 0u, settles = 0u;
    struct Tile { bool valid = false; std::vector<uint32_t> px; };
    std::vector<Tile> tiles;

    void reset(int32_t cw, int32_t chh) {
        w = cw; h = chh;
        tx_n = (w + 255) / 256; ty_n = (h + 255) / 256;
        tiles.assign(static_cast<size_t>(tx_n) * static_cast<size_t>(ty_n), Tile{});
    }
    Tile* tile(int32_t tx, int32_t ty) {
        if (tx < 0 || ty < 0 || tx >= tx_n || ty >= ty_n) return nullptr;
        return &tiles[static_cast<size_t>(ty) * static_cast<size_t>(tx_n) + static_cast<size_t>(tx)];
    }
    void invalidate_everything() { for (auto& t : tiles) t.valid = false; }
    bool can_invalidate() const noexcept override { return inval_ok; }
    bool invalidate_rect(const gp::CanonLayerRef&, const gp::CanonTileRect& r) noexcept override {
        if (!inval_ok) return false;
        for (int32_t ty = r.ty0; ty < r.ty1; ++ty)
            for (int32_t tx = r.tx0; tx < r.tx1; ++tx)
                if (Tile* t = tile(tx, ty)) { t->valid = false; ++tiles_invalidated; }
        return true;
    }
    gp::CspSandbox::Status render_rect(const gp::CanonLayerRef&, const gp::CanonTileRect& r, bool snapped,
                                       double off_x, double off_y, uint32_t& out_calls) noexcept override {
        ++renders;
        out_calls = (snapped && cam_seam) ? 1u : 0u;
        double ox = 0.0, oy = 0.0;
        if (snapped && cam_seam) {
            if (mode == Honor)        { ox = off_x; oy = off_y; }
            else if (mode == IntOnly) { ox = std::round(off_x); oy = std::round(off_y); }
        }
        for (int32_t ty = r.ty0; ty < r.ty1; ++ty) {
            for (int32_t tx = r.tx0; tx < r.tx1; ++tx) {
                Tile* t = tile(tx, ty);
                if (!t || t->valid) continue; // EnsureRendered renders only invalid tiles (G-RECT)
                t->px.assign(65536u, 0u);
                for (int32_t y = 0; y < 256; ++y) {
                    const int32_t Y = ty * 256 + y;
                    if (Y >= h) break;
                    for (int32_t x = 0; x < 256; ++x) {
                        const int32_t X = tx * 256 + x;
                        if (X >= w) break;
                        // Content moves right by the offset (sign +1): pixel X shows F at X + 0.5 - tau - off.
                        uint32_t v = film->sample(X + 0.5 - tau_x - ox - extra_shift_x, Y + 0.5 - tau_y - oy);
                        if (noise_frac > 0.0) {
                            const uint64_t hh = mix64((static_cast<uint64_t>(X) << 32) ^ static_cast<uint64_t>(Y) ^
                                                      (static_cast<uint64_t>(noise_seed) << 48));
                            if (static_cast<double>(hh & 0xFFFFFFu) / 16777216.0 < noise_frac) {
                                const uint32_t b = std::min<uint32_t>(255u, (v & 0xFFu) + noise_lsb);
                                v = (v & 0xFFFFFF00u) | b;
                            }
                        }
                        t->px[static_cast<size_t>(y) * 256u + static_cast<size_t>(x)] = v;
                    }
                }
                t->valid = true;
                ++tiles_rendered;
            }
        }
        return gp::CspSandbox::Status::Ok;
    }
    bool refresh(const gp::CanonLayerRef&) noexcept override { return true; }
    bool read_tile(const gp::CanonLayerRef&, gp::TileXY t, uint32_t* px, bool& out_opaque) noexcept override {
        out_opaque = false;
        Tile* tt = tile(t.x, t.y);
        if (read_fail || !tt || !tt->valid) return false;
        std::memcpy(px, tt->px.data(), 65536u * 4u);
        out_opaque = (t.x * 256 + 256 <= w) && (t.y * 256 + 256 <= h);
        return true;
    }
    bool tile_clean(const gp::CanonLayerRef&, gp::TileXY t) noexcept override {
        Tile* tt = tile(t.x, t.y);
        return tt && tt->valid;
    }
    void invalidate_all(uintptr_t, uintptr_t, uint64_t) noexcept override { invalidate_everything(); ++settles; }
};

struct NullSrc final : public gp::TileDataSource {
    bool peek_color_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
    bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
    bool read_color_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint32_t*, uint32_t, gp::TileReadMeta&) noexcept override { return false; }
    bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
};

// Eager CPU-backed surfaces (G5 reference stack): BGRA color or A8 mask buffers keyed by stable_key.
struct BufSrc final : public gp::TileDataSource {
    struct Buf { int32_t w = 0, h = 0; bool mask = false; std::vector<uint32_t> c; std::vector<uint8_t> a; uint64_t ver = 1u; };
    std::unordered_map<uint64_t, Buf> bufs;
    static gp::TileIdentity id_of(uint64_t key, gp::Lod lod, gp::TileXY t, uint64_t ver) noexcept {
        gp::TileIdentity id{};
        id.te = reinterpret_cast<const void*>(static_cast<uintptr_t>(key ^ 0xB0F0u));
        id.tb_ptr = static_cast<uintptr_t>((static_cast<uint32_t>(static_cast<uint16_t>(t.y)) << 16) | static_cast<uint16_t>(t.x));
        id.tb_ctrl = lod.k + 1u;
        id.epoch = ver;
        id.format_sig = 0x0104u;
        return id;
    }
    bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY t, gp::TileIdentity& out) const noexcept override {
        auto it = bufs.find(sd.stable_key);
        if (it == bufs.end() || it->second.mask) return false;
        out = id_of(sd.stable_key, lod, t, it->second.ver);
        return true;
    }
    bool peek_mask_identity(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY t, gp::TileIdentity& out) const noexcept override {
        auto it = bufs.find(sd.stable_key);
        if (it == bufs.end() || !it->second.mask) return false;
        out = id_of(sd.stable_key, lod, t, it->second.ver);
        return true;
    }
    bool read_color_tile(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY t, uint32_t* dst, uint32_t stride,
                         gp::TileReadMeta& meta) noexcept override {
        auto it = bufs.find(sd.stable_key);
        if (it == bufs.end() || it->second.mask || lod.k != 0u) return false;
        const Buf& b = it->second;
        for (int32_t y = 0; y < 256; ++y)
            for (int32_t x = 0; x < 256; ++x) {
                const int32_t X = t.x * 256 + x, Y = t.y * 256 + y;
                dst[static_cast<size_t>(y) * stride + x] = (X < b.w && Y < b.h) ? b.c[static_cast<size_t>(Y) * b.w + X] : 0u;
            }
        meta = gp::TileReadMeta{};
        meta.id = id_of(sd.stable_key, lod, t, b.ver);
        gp::analyze_bgra_tile_facts(dst, stride, meta.all_empty, meta.uniform, meta.uniform_bgra, meta.all_opaque);
        return true;
    }
    bool read_mask_tile(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY t, uint8_t* dst, uint32_t stride,
                        gp::MaskReadMeta& meta) noexcept override {
        auto it = bufs.find(sd.stable_key);
        if (it == bufs.end() || !it->second.mask || lod.k != 0u) return false;
        const Buf& b = it->second;
        for (int32_t y = 0; y < 256; ++y)
            for (int32_t x = 0; x < 256; ++x) {
                const int32_t X = t.x * 256 + x, Y = t.y * 256 + y;
                dst[static_cast<size_t>(y) * stride + x] = (X < b.w && Y < b.h) ? b.a[static_cast<size_t>(Y) * b.w + X] : 0u;
            }
        meta = gp::MaskReadMeta{};
        meta.id = id_of(sd.stable_key, lod, t, b.ver);
        gp::analyze_mask_tile_facts(dst, stride, meta.uniform, meta.uniform_a);
        return true;
    }
};

static gp::SurfaceDesc eager_sd(uint64_t key, int32_t w, int32_t h, bool mask) {
    gp::SurfaceDesc sd{};
    sd.stable_key = key;
    sd.is_mask = mask;
    sd.num_levels = 1u;
    sd.levels[0].w = w; sd.levels[0].h = h;
    sd.levels[0].tiles_x = (w + 255) / 256; sd.levels[0].tiles_y = (h + 255) / 256;
    sd.levels[0].valid = true; sd.levels[0].format_sig = mask ? 0x0100u : 0x0104u;
    sd.occ = gp::OccPyramid::all(sd.levels[0].tiles_x, sd.levels[0].tiles_y);
    sd.bbox_x1 = w; sd.bbox_y1 = h;
    return sd;
}

// ---- one canonical layer driven like the scene reader + renderer do it (decide_canon -> CanonLayerRef -> driver) ----
struct Rig {
    gp::GpuPlaybackEngine* eng = nullptr;
    gp::CanonDriver  drv;
    gp::CanonStats   st{};
    gp::CanonConfig  cfg{};
    MockCsp          csp;
    Film             film;
    int32_t          canvas_w = 1000, canvas_h = 700;
    uint8_t          lod = 0u;
    uint64_t         real_key = 0x7E5700000000ULL;
    uint64_t         shape = 0x5A5A5A5AULL;
    gp::PoseKeyInputs base{};
    gp::FrameScene   sc{};
    gp::SurfaceTable tbl{};
    gp::CanonLayerRef ref{};
    gp::CanonDecision dec{};
    gp::ViewWindow   win{};
    double           cur_tx = 0.0, cur_ty = 0.0;

    void init(gp::GpuPlaybackEngine& e, int32_t w0, int32_t h0, uint8_t k) {
        eng = &e; canvas_w = w0; canvas_h = h0; lod = k;
        base = gp::PoseKeyInputs{};
        base.doc_id = 0xD0C0ULL; base.canvas_w = w0; base.canvas_h = h0;
        base.layer_ptr = 0x10000u; base.layer_ctrl = 0x20000u; base.cache_mipmap = static_cast<uintptr_t>(real_key);
        base.chain_ctrl = 0x30000u; base.l0_w = w0; base.l0_h = h0; base.format_sig = 0x0104u;
        base.edit_epoch_3d = 1ULL; base.pose_salt = 1ULL;
        csp.film = &film;
        csp.reset(lod_w(), lod_h());
    }
    int32_t lod_w() const { return std::max<int32_t>(1, (canvas_w + (1 << lod) - 1) >> lod); }
    int32_t lod_h() const { return std::max<int32_t>(1, (canvas_h + (1 << lod) - 1) >> lod); }
    gp::SurfaceDesc real_desc() const {
        gp::SurfaceDesc sd{};
        sd.stable_key = real_key;
        sd.num_levels = static_cast<uint8_t>(lod + 1u);
        for (uint32_t j = 0; j <= lod; ++j) {
            const int32_t lw = std::max<int32_t>(1, (canvas_w + (1 << j) - 1) >> j), lh = std::max<int32_t>(1, (canvas_h + (1 << j) - 1) >> j);
            sd.levels[j].w = lw; sd.levels[j].h = lh;
            sd.levels[j].tiles_x = (lw + 255) / 256; sd.levels[j].tiles_y = (lh + 255) / 256;
            sd.levels[j].valid = true; sd.levels[j].format_sig = 0x0104u;
        }
        sd.origin = gp::SurfaceOrigin::CspLazy;
        sd.lazy_flags = static_cast<uint8_t>(gp::kLazyAlwaysEnsure | gp::kLazyFullCanvas | gp::kLazyCanonSrc);
        sd.layer_ptr = base.layer_ptr; sd.layer_ctrl = base.layer_ctrl;
        sd.occ = gp::OccPyramid::all(sd.levels[0].tiles_x, sd.levels[0].tiles_y);
        sd.bbox_x1 = canvas_w; sd.bbox_y1 = canvas_h;
        return sd;
    }
    // Emulates the scene reader for one frame at baked translation (tx, ty) (Level-0 px). Extra layers may follow.
    bool build(double tx, double ty, bool push_layer = true) {
        cur_tx = tx; cur_ty = ty;
        tbl.clear();
        sc = gp::FrameScene{};
        sc.canvas_w = canvas_w; sc.canvas_h = canvas_h; sc.doc_id = base.doc_id;
        const gp::SurfaceDesc real = real_desc();
        const gp::SurfaceId real_sid = tbl.upsert(real);
        gp::CanonInputs cin{};
        cin.enabled = cfg.enabled; cin.pose_eligible = true; cin.own_840 = false; cin.lazy_mask = false;
        cin.latched = drv.is_latched(real_key);
        cin.baked_valid = true; cin.baked = LayerAffine2x3::translation(tx, ty);
        cin.shape_hash = shape; cin.cache_ox = 0; cin.cache_oy = 0; cin.canvas_w = canvas_w; cin.canvas_h = canvas_h;
        cin.lod_k = lod; cin.num_levels = real.num_levels;
        cin.snap = cfg.snap && drv.snap_honored(real_key);
        cin.phase_div = cfg.phase_div;
        cin.base = base;
        dec = gp::decide_canon(cin);
        if (dec.reject != gp::kCanonOk) return false;
        ref = gp::CanonLayerRef{};
        ref.layer_ptr = base.layer_ptr; ref.layer_ctrl = base.layer_ctrl;
        ref.real = real_sid; ref.real_key = real_key;
        ref.space_key = dec.space_key; ref.family_key = dec.family_key;
        ref.split = dec.split; ref.lod_k = lod; ref.phase_locked = dec.phase_locked;
        ref.subpixel_disp = cfg.subpixel && dec.phase_locked && !dec.split.exact();
        ref.tx = tx; ref.ty = ty; ref.cache_ox = 0; ref.cache_oy = 0;
        ref.cache_w_lod = lod_w(); ref.cache_h_lod = lod_h();
        ref.canon = tbl.upsert(gp::make_canon_surface(real, dec.space_key, dec.split, lod, 0, 0));
        if (push_layer) {
            gp::LayerState ls{};
            ls.layer_id = 0x10000ULL; ls.kind = gp::NodeKind::Raster; ls.opacity = 256u; ls.blend = 0u;
            ls.color = ref.canon; ls.ox = -gp::kCanonBias0; ls.oy = -gp::kCanonBias0;
            ls.flags = gp::kNodeHasAffine; ls.affine_idx = static_cast<uint32_t>(sc.affines.size());
            sc.affines.push_back(gp::canon_display_affine(ref));
            sc.layers.push_back(ls);
        }
        sc.canon.push_back(ref);
        gp::LazyLayerRef lz{};
        lz.layer_ptr = base.layer_ptr; lz.layer_ctrl = base.layer_ctrl; lz.color = real_sid;
        lz.flags = real.lazy_flags; lz.feature = gp::FeatureId::LazyStatic3D;
        sc.lazy.push_back(lz);
        win = gp::ViewWindow{ gp::Lod{ lod }, lod_w(), lod_h(), gp::TileXY{ 0, 0 },
                              gp::TileXY{ static_cast<int16_t>((lod_w() + 255) / 256), static_cast<int16_t>((lod_h() + 255) / 256) } };
        const double s = static_cast<double>(1 << lod);
        csp.tau_x = tx / s; csp.tau_y = ty / s;
        return true;
    }
    gp::CanonFrameResult paint() { return drv.run(*eng, sc, tbl, win, csp, cfg, st); }
    bool render(gp::TileDataSource& src, std::vector<uint32_t>& out, int32_t& w, int32_t& h) {
        gp::CompileOptions opt{ true, true, false, false };
        auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };
        gp::FrameResult r{};
        for (int a = 0; a < 4; ++a) {
            r = eng->render(sc, tbl, win, src, 5000u, opt, false, seq);
            if (!r.ok) return false;
            if (r.exact) break;
        }
        return r.ok && eng->readback_frame_bgra(out, w, h);
    }
};

// Bit-exact check of an integer-displayed frame: every canvas pixel X equals F_int(X - d).
static bool frame_matches_lattice(const Rig& rg, const std::vector<uint32_t>& out, int32_t w, int32_t h, uint32_t* first_bad = nullptr) {
    for (int32_t y = 0; y < std::min(h, rg.lod_h()); ++y) {
        for (int32_t x = 0; x < std::min(w, rg.lod_w()); ++x) {
            const uint32_t want = rg.film.lattice(x - rg.ref.split.dx, y - rg.ref.split.dy);
            const uint32_t got = out[static_cast<size_t>(y) * w + x];
            if (got != want) { if (first_bad) *first_bad = static_cast<uint32_t>(y * 65536 + x); return false; }
        }
    }
    return true;
}

// ---- fake CSP offscreens with a tile grid (D tests / Z4 fake mipmap) ----
static std::unordered_map<const void*, const uint8_t*> g_raw;
static const uint8_t* __fastcall fake_lock(void* te) {
    auto it = g_raw.find(te);
    return (it != g_raw.end()) ? it->second : nullptr;
}
static void __fastcall fake_unlock(void*) {}
struct FakeGrid {
    alignas(64) uint8_t off[0x140]{};
    std::vector<uint8_t> te;
    std::vector<std::vector<uint8_t>> raw;
    int32_t tx_n = 0, ty_n = 0;
    FakeGrid(int32_t tx, int32_t ty, bool clean, uint32_t seed) : te(static_cast<size_t>(tx * ty) * 0x48u, 0u), tx_n(tx), ty_n(ty) {
        const int32_t w = tx * 256, h = ty * 256, ts = 256, sh = 8, zero = 0, four = 4;
        std::memcpy(off + 0x60, &w, 4); std::memcpy(off + 0x64, &h, 4);
        std::memcpy(off + 0x90, &tx, 4); std::memcpy(off + 0x94, &ty, 4);
        std::memcpy(off + 0x9C, &zero, 4); std::memcpy(off + 0xA0, &four, 4); // abpp 0, rbpp 4 (BGRX)
        std::memcpy(off + 0xC0, &ts, 4); std::memcpy(off + 0xC4, &ts, 4);
        std::memcpy(off + 0xC8, &sh, 4); std::memcpy(off + 0xCC, &sh, 4);
        std::memcpy(off + 0xD0, &zero, 4); std::memcpy(off + 0xD8, &zero, 4);
        uint8_t* tb = te.data();
        uint8_t* te_end = te.data() + te.size();
        std::memcpy(off + 0x100, &tb, sizeof(tb));
        std::memcpy(off + 0x108, &te_end, sizeof(te_end));
        raw.resize(static_cast<size_t>(tx * ty));
        for (int32_t i = 0; i < tx * ty; ++i) {
            uint8_t* e = te.data() + static_cast<size_t>(i) * 0x48u;
            raw[static_cast<size_t>(i)].assign(256u * 1024u, 0u);
            void* blk = raw[static_cast<size_t>(i)].data();
            std::memcpy(e + 0x38, &blk, sizeof(blk));
            for (size_t p = 0; p < 65536u; ++p) {
                const uint32_t v = static_cast<uint32_t>(mix64(p ^ (static_cast<uint64_t>(i) << 20) ^ seed) & 0x00FFFFFFu);
                std::memcpy(raw[static_cast<size_t>(i)].data() + p * 4u, &v, 4);
            }
            g_raw[e] = raw[static_cast<size_t>(i)].data();
            set_clean(i % tx, i / tx, clean);
        }
    }
    ~FakeGrid() { for (int32_t i = 0; i < tx_n * ty_n; ++i) g_raw.erase(te.data() + static_cast<size_t>(i) * 0x48u); }
    void set_clean(int32_t x, int32_t y, bool clean) {
        uint8_t* e = te.data() + static_cast<size_t>(y * tx_n + x) * 0x48u;
        const uint32_t flags = clean ? (1u << 28) : 0u;
        std::memcpy(e + 0x14, &flags, 4);
    }
};

static gp::SurfaceDesc pose_sd(uint64_t stable_key, uint64_t pose_key, int32_t tx, int32_t ty, const void* off0 = nullptr) {
    gp::SurfaceDesc sd{};
    sd.stable_key = stable_key;
    sd.num_levels = 1u;
    sd.levels[0].w = tx * 256; sd.levels[0].h = ty * 256;
    sd.levels[0].tiles_x = tx; sd.levels[0].tiles_y = ty;
    sd.levels[0].valid = true; sd.levels[0].format_sig = 0x0104u;
    sd.levels[0].offscreen = off0;
    sd.origin = gp::SurfaceOrigin::CspLazy;
    sd.lazy_flags = static_cast<uint8_t>(gp::kLazyAlwaysEnsure | gp::kLazyFullCanvas | (pose_key ? gp::kLazyPoseKeyed : 0u));
    sd.layer_ptr = 0x10000ULL; sd.layer_ctrl = 0x20000ULL;
    sd.occ = gp::OccPyramid::all(tx, ty);
    sd.pose_key = pose_key;
    sd.bbox_x1 = sd.levels[0].w; sd.bbox_y1 = sd.levels[0].h;
    return sd;
}
static gp::SurfaceDesc cel_sd(uint64_t key, int32_t tx, int32_t ty) {
    gp::SurfaceDesc sd{};
    sd.stable_key = key;
    sd.num_levels = 1u;
    sd.levels[0].w = tx * 256; sd.levels[0].h = ty * 256;
    sd.levels[0].tiles_x = tx; sd.levels[0].tiles_y = ty;
    sd.levels[0].valid = true; sd.levels[0].format_sig = 0x0104u;
    sd.occ = gp::OccPyramid::all(tx, ty);
    return sd;
}
static gp::TileIdentity cel_id(const gp::SurfaceDesc& sd, gp::TileXY t) {
    gp::TileIdentity id{};
    id.te = reinterpret_cast<const void*>(static_cast<uintptr_t>(sd.stable_key ^ 0xCE1u));
    id.tb_ptr = static_cast<uintptr_t>((static_cast<uint32_t>(static_cast<uint16_t>(t.y)) << 16) | static_cast<uint16_t>(t.x));
    id.tb_ctrl = 1u; id.epoch = 1ULL; id.format_sig = 0x0104u;
    return id;
}
static std::vector<uint32_t> tex_tile(uint32_t seed) {
    std::vector<uint32_t> t(65536u);
    uint32_t s = seed * 2654435761u + 1u;
    for (auto& p : t) { s = s * 1664525u + 1013904223u; p = 0x80000000u | (s >> 8); }
    return t;
}
static gp::TileReadMeta meta_of(const std::vector<uint32_t>& px) {
    gp::TileReadMeta m{};
    gp::analyze_bgra_tile_facts(px.data(), 256u, m.all_empty, m.uniform, m.uniform_bgra, m.all_opaque);
    return m;
}
struct CelSrc final : public gp::TileDataSource {
    bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod, gp::TileXY t, gp::TileIdentity& out) const noexcept override { out = cel_id(sd, t); return true; }
    bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
    bool read_color_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint32_t*, uint32_t, gp::TileReadMeta&) noexcept override { return false; }
    bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
};
// Every pose of `keys` is either fully resident (tiles_per_pose tiles) or gone.
static bool poses_whole(const gp::PagePool& pool, const std::vector<gp::SurfaceDesc>& poses, int32_t tiles_per_pose) {
    for (const auto& sd : poses) {
        int32_t res = 0;
        for (int32_t i = 0; i < tiles_per_pose; ++i)
            res += pool.pose_color_resident(sd, gp::Lod{ 0u }, gp::TileXY{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) }) ? 1 : 0;
        if (res != 0 && res != tiles_per_pose) return false;
        if ((res == tiles_per_pose) != pool.pose_known(sd.page_key())) return false;
    }
    return pool.debug_pose_dir_consistent();
}

} // namespace e82_canon3d

static int run_e82_canon3d_tests() {
    using namespace e82_canon3d;
    std::printf("=== ENGINE 82 CANONICAL 3D CACHE + POSE HYGIENE + DUPLICATE PAINTS (C1-C15, G1-G7, T, Z1-Z10, D1-D4) ===\n");
    int fails = 0;
    int passed_groups = 0;
    auto chk = [&](bool cond, const char* m) {
        if (!cond) { std::printf("  [FAIL] E82-CANON3D: %s\n", m); ++fails; }
    };
    auto group = [&](const char* name, int before) {
        if (fails == before) { std::printf("  [PASS] %s\n", name); ++passed_groups; }
    };

    // ======================= C1: canon_split =======================
    {
        const int f0 = fails;
        const double taus[] = { 0.0, 3.0, -3.0, 3.37, -3.37, 2.5, -2.5, 0.5, -0.5, 7.0009, -7.0009, 7.0021, 123.999, -0.25, 1e-4 };
        bool ok_sum = true, ok_range = true, ok_snap = true, ok_class = true;
        for (uint8_t k = 0; k <= 3; ++k) {
            const double s = static_cast<double>(1 << k);
            for (double tau : taus) {
                const gp::CanonSplit sp = gp::canon_split(tau * s, -tau * s, k, 0u);
                const double r = tau - std::floor(tau + 0.5);
                if (std::fabs(r) < gp::kCanonPhaseEps) ok_snap = ok_snap && sp.rx == 0.0 && sp.dx == static_cast<int32_t>(std::floor(tau + 0.5));
                else ok_sum = ok_sum && std::fabs(static_cast<double>(sp.dx) + sp.rx - tau) < 1e-9;
                ok_range = ok_range && sp.rx >= -0.5 && sp.rx < 0.5 && sp.ry >= -0.5 && sp.ry < 0.5;
                for (uint8_t q : { uint8_t(1), uint8_t(2), uint8_t(4) }) {
                    const gp::CanonSplit c = gp::canon_split(tau * s, tau * s, k, q);
                    const double approx = static_cast<double>(c.dx) + static_cast<double>(c.qx) / q;
                    ok_class = ok_class && std::fabs(approx - tau) <= 0.5 / q + 1e-9 && c.qx < q && c.dx == c.dy && c.qx == c.qy;
                }
            }
        }
        chk(ok_sum, "C1 d + r == tau");
        chk(ok_range, "C1 r in [-0.5, 0.5)");
        chk(ok_snap, "C1 |r| < 1/512 snaps to an exact frame");
        chk(ok_class, "C1 phase class: d + q/Q within 1/(2Q) of tau (Q = 1, 2, 4)");
        group("C1 canon_split", f0);
    }

    // ======================= C2: canon_pieces =======================
    {
        const int f0 = fails;
        uint64_t seed = 0xC2C2C2ULL;
        bool ok = true;
        for (int it = 0; it < 400 && ok; ++it) {
            seed = mix64(seed);
            const uint8_t k = static_cast<uint8_t>(seed % 3u);
            const int32_t cw = 300 + static_cast<int32_t>((seed >> 8) % 1500u), chh = 200 + static_cast<int32_t>((seed >> 20) % 1100u);
            const int32_t cox = static_cast<int32_t>((seed >> 32) % 9u) - 4, coy = static_cast<int32_t>((seed >> 36) % 9u) - 4;
            const int32_t d_x = static_cast<int32_t>((seed >> 40) % 2001u) - 1000, d_y = static_cast<int32_t>((seed >> 52) % 2001u) - 1000;
            const int32_t stx = static_cast<int32_t>((seed >> 12) % static_cast<uint64_t>((cw + 255) / 256));
            const int32_t sty = static_cast<int32_t>((seed >> 24) % static_cast<uint64_t>((chh + 255) / 256));
            gp::CanonPiece pcs[4];
            const uint32_t n = gp::canon_pieces(stx, sty, cw, chh, cox, coy, d_x, d_y, k, pcs);
            const int32_t B = gp::kCanonBias0 >> k;
            const int32_t x1 = std::min(stx * 256 + 256, cw), y1 = std::min(sty * 256 + 256, chh);
            int64_t area = 0;
            for (uint32_t i = 0; i < n; ++i) {
                const gp::CanonPiece& p = pcs[i];
                area += static_cast<int64_t>(p.dx1 - p.dx0) * (p.dy1 - p.dy0);
                // every pixel: l = x + ox - d + B
                for (int32_t yy = p.dy0; yy < p.dy1; yy += 17) {
                    for (int32_t xx = p.dx0; xx < p.dx1; xx += 13) {
                        const int32_t x = stx * 256 + p.sx0 + (xx - p.dx0), y = sty * 256 + p.sy0 + (yy - p.dy0);
                        ok = ok && (p.ctile.x * 256 + xx) == x + cox - d_x + B && (p.ctile.y * 256 + yy) == y + coy - d_y + B;
                    }
                }
                for (uint32_t j = i + 1; j < n; ++j) ok = ok && !(pcs[j].ctile.x == p.ctile.x && pcs[j].ctile.y == p.ctile.y);
            }
            ok = ok && area == static_cast<int64_t>(x1 - stx * 256) * (y1 - sty * 256) && n >= 1u && n <= 4u;
        }
        chk(ok, "C2 pieces are disjoint, cover the clipped cache tile and map l = x + ox - d + B");
        group("C2 canon_pieces", f0);
    }

    // ======================= C3 / C4: compositor origins =======================
    {
        const int f0 = fails;
        bool ok3 = true;
        for (uint8_t k = 0; k <= 3; ++k) {
            const int32_t s = 1 << k, B = gp::kCanonBias0 >> k;
            for (int32_t d : { -37, 0, 5, 1234 }) {
                int32_t ox = 0, oy = 0;
                const bool r = gp::detail::try_affine_exact_int_translate(LayerAffine2x3::translation(s * d, -s * d), -gp::kCanonBias0, -gp::kCanonBias0, k, ox, oy);
                ok3 = ok3 && r && ox == d - B && oy == -d - B;
            }
        }
        chk(ok3, "C3 Path B origin of translate(s*d) over ox = -B0: integer, ox_lod == d - B (LOD 0-3)");
        bool ok4 = true;
        for (uint8_t k = 0; k <= 3; ++k) {
            const double s = static_cast<double>(1 << k);
            const int32_t B = gp::kCanonBias0 >> k;
            for (double tau : { 3.37, -2.75, 10.125 }) {
                const gp::CanonSplit sp = gp::canon_split(tau * s, 0.0, k, 0u);
                // gp_core Path A: source coordinate of output pixel centre (X + 0.5) = ((X + 0.5) * s - tx - ls.ox) / s
                for (int32_t X : { 0, 77, 511 }) {
                    const double src = ((X + 0.5) * s - tau * s - static_cast<double>(-gp::kCanonBias0)) / s;
                    const double l = static_cast<double>(X - sp.dx + B);
                    ok4 = ok4 && std::fabs(src - (l + 0.5 - sp.rx)) < 1e-9;
                }
            }
        }
        chk(ok4, "C4 Path A source coordinate of X + 0.5 equals l + 0.5 - r");
        group("C3/C4 compositor origins", f0);
    }

    // ======================= C5: coverage =======================
    {
        const int f0 = fails;
        auto run_seq = [&](const std::vector<gp::CanonRect>& writes, const char* name) {
            gp::CanonCover c{};
            std::vector<uint8_t> bm(65536u, 0u);
            bool sound = true;
            uint64_t s = 0x55ULL;
            for (const gp::CanonRect& w : writes) {
                gp::canon_cover_add(c, w);
                const gp::CanonRect cw = gp::canon_rect_clamp(w);
                for (int32_t y = cw.y0; y < cw.y1; ++y) for (int32_t x = cw.x0; x < cw.x1; ++x) bm[static_cast<size_t>(y) * 256u + x] = 1u;
                for (int t = 0; t < 300; ++t) {
                    s = mix64(s);
                    const int16_t x0 = static_cast<int16_t>(s % 256u), y0 = static_cast<int16_t>((s >> 8) % 256u);
                    const int16_t x1 = static_cast<int16_t>(std::min<int>(256, x0 + 1 + static_cast<int>((s >> 16) % 64u)));
                    const int16_t y1 = static_cast<int16_t>(std::min<int>(256, y0 + 1 + static_cast<int>((s >> 24) % 64u)));
                    const gp::CanonRect need{ x0, y0, x1, y1 };
                    gp::CanonRect miss{};
                    const bool cov = gp::canon_cover_test(c, need, &miss);
                    bool truth = true;
                    for (int32_t y = y0; y < y1 && truth; ++y) for (int32_t x = x0; x < x1 && truth; ++x) truth = bm[static_cast<size_t>(y) * 256u + x] != 0u;
                    if (cov && !truth) sound = false;
                    if (!cov && miss.empty()) sound = false;
                    for (int32_t y = y0; y < y1 && sound; ++y) for (int32_t x = x0; x < x1 && sound; ++x)
                        if (!bm[static_cast<size_t>(y) * 256u + x] && !(x >= miss.x0 && x < miss.x1 && y >= miss.y0 && y < miss.y1)) sound = false;
                }
                for (int32_t y = 0; y < 256 && sound; y += 3) for (int32_t x = 0; x < 256 && sound; x += 3)
                    if (gp::canon_cover_pixel(c, x, y) && !bm[static_cast<size_t>(y) * 256u + x]) sound = false;
            }
            char msg[160];
            std::snprintf(msg, sizeof(msg), "C5 %s: never reports covered for an unwritten pixel (256 x 256 bitmap)", name);
            chk(sound, msg);
            return c;
        };
        std::vector<gp::CanonRect> hpan, diag, rev;
        for (int i = 0; i < 80; ++i) hpan.push_back(gp::CanonRect{ static_cast<int16_t>(i * 3), 0, static_cast<int16_t>(i * 3 + 3), 201 });
        for (int i = 0; i < 60; ++i) {
            diag.push_back(gp::CanonRect{ static_cast<int16_t>(i * 4), 0, static_cast<int16_t>(i * 4 + 4), static_cast<int16_t>(std::min(256, 40 + i * 3)) });
            diag.push_back(gp::CanonRect{ 0, static_cast<int16_t>(i * 3), static_cast<int16_t>(std::min(256, 40 + i * 4)), static_cast<int16_t>(i * 3 + 3) });
        }
        for (int i = 0; i < 40; ++i) rev.push_back(gp::CanonRect{ static_cast<int16_t>(i * 5), 0, static_cast<int16_t>(i * 5 + 5), 256 });
        for (int i = 39; i >= 20; --i) rev.push_back(gp::CanonRect{ static_cast<int16_t>(i * 5 + 2), 10, static_cast<int16_t>(i * 5 + 9), 250 });
        rev.push_back(gp::CanonRect{ 230, 0, 256, 256 }); // loop wrap: an unrelated rect
        const gp::CanonCover ch = run_seq(hpan, "horizontal pan (cut edge at y 201)");
        (void)run_seq(diag, "diagonal pan (L shapes)");
        (void)run_seq(rev, "reversal + loop wrap");
        chk(gp::canon_cover_test(ch, gp::CanonRect{ 0, 0, 240, 201 }, nullptr), "C5 a static cut edge (201 is not a multiple of 16) is covered after one pass");
        chk(!gp::canon_cover_test(ch, gp::CanonRect{ 0, 0, 240, 202 }, nullptr), "C5 one row past the cut edge is not covered");
        gp::CanonCover full{};
        gp::canon_cover_add(full, gp::CanonRect{ 0, 0, 256, 256 });
        chk(gp::canon_cover_full(full), "C5 a full write sets all 256 cells");
        group("C5 canon_cover_test / canon_cover_add", f0);
    }

    // ======================= C6 / C7: decide_canon gates and space key =======================
    {
        const int f0 = fails;
        gp::CanonInputs in{};
        in.enabled = true; in.pose_eligible = true; in.own_840 = false; in.lazy_mask = false; in.latched = false;
        in.baked_valid = true; in.baked = LayerAffine2x3::translation(962.31, 695.0);
        in.shape_hash = 0x1234ULL; in.cache_ox = 0; in.cache_oy = 0; in.canvas_w = 1872; in.canvas_h = 1322;
        in.lod_k = 0u; in.num_levels = 3u; in.snap = true; in.phase_div = 4u;
        in.base.doc_id = 0xD0C0ULL; in.base.layer_ptr = 0x1000u; in.base.layer_ctrl = 0x2000u; in.base.cache_mipmap = 0x3000u;
        in.base.chain_ctrl = 0x4000u; in.base.l0_w = 1872; in.base.l0_h = 1322; in.base.format_sig = 0x0104u;
        in.base.edit_epoch_3d = 7ULL; in.base.pose_salt = 1ULL;
        const gp::CanonDecision d0 = gp::decide_canon(in);
        chk(d0.reject == gp::kCanonOk && d0.space_key != 0ULL && d0.phase_locked, "C6 base inputs (live fractional 0x0834 translation) are canonical");
        struct Gate { const char* n; void (*f)(gp::CanonInputs&); uint8_t rej; };
        const Gate gates[] = {
            { "disabled", [](gp::CanonInputs& i) { i.enabled = false; }, gp::kCanonRejDisabled },
            { "not pose eligible", [](gp::CanonInputs& i) { i.pose_eligible = false; }, gp::kCanonRejNotEligiblePose },
            { "own 0x0840", [](gp::CanonInputs& i) { i.own_840 = true; }, gp::kCanonRejOwn840 },
            { "keyframed mask", [](gp::CanonInputs& i) { i.lazy_mask = true; }, gp::kCanonRejMask },
            { "xf unknown", [](gp::CanonInputs& i) { i.baked_valid = false; }, gp::kCanonRejXfUnknown },
            { "rotation", [](gp::CanonInputs& i) { i.baked.b = 0.01; }, gp::kCanonRejLinear },
            { "scale", [](gp::CanonInputs& i) { i.baked.a = 1.001; }, gp::kCanonRejLinear },
            { "shape 0", [](gp::CanonInputs& i) { i.shape_hash = 0ULL; }, gp::kCanonRejShape },
            { "origin", [](gp::CanonInputs& i) { i.lod_k = 1u; i.cache_ox = 3; }, gp::kCanonRejOrigin },
            { "lod", [](gp::CanonInputs& i) { i.lod_k = 3u; }, gp::kCanonRejLod },
            { "range", [](gp::CanonInputs& i) { i.baked.tx = 31000.0; }, gp::kCanonRejRange },
            { "latched", [](gp::CanonInputs& i) { i.latched = true; }, gp::kCanonRejLatched },
        };
        for (const Gate& g : gates) {
            gp::CanonInputs x = in;
            g.f(x);
            const gp::CanonDecision d = gp::decide_canon(x);
            char msg[128];
            std::snprintf(msg, sizeof(msg), "C6 gate '%s' -> reject %u, space_key 0", g.n, static_cast<unsigned>(g.rej));
            chk(d.reject == g.rej && d.space_key == 0ULL, msg);
        }
        group("C6 decide_canon gates", f0);
        const int f1 = fails;
        struct Mut { const char* n; void (*f)(gp::CanonInputs&); };
        const Mut muts[] = {
            { "doc", [](gp::CanonInputs& i) { i.base.doc_id ^= 1ULL; } },
            { "canvas_w", [](gp::CanonInputs& i) { i.canvas_w += 1; } },
            { "layer", [](gp::CanonInputs& i) { i.base.layer_ptr += 8u; } },
            { "ctrl", [](gp::CanonInputs& i) { i.base.layer_ctrl += 8u; } },
            { "cache", [](gp::CanonInputs& i) { i.base.cache_mipmap += 8u; } },
            { "chain", [](gp::CanonInputs& i) { i.base.chain_ctrl += 8u; } },
            { "l0_w", [](gp::CanonInputs& i) { i.base.l0_w += 1; } },
            { "format", [](gp::CanonInputs& i) { i.base.format_sig ^= 0x10000u; } },
            { "shape", [](gp::CanonInputs& i) { i.shape_hash += 1ULL; } },
            { "epoch", [](gp::CanonInputs& i) { i.base.edit_epoch_3d += 1ULL; } },
            { "salt", [](gp::CanonInputs& i) { i.base.pose_salt += 1ULL; } },
        };
        std::unordered_set<uint64_t> seen{ d0.space_key };
        for (const Mut& m : muts) {
            gp::CanonInputs x = in; m.f(x);
            const uint64_t k = gp::decide_canon(x).space_key;
            char msg[128];
            std::snprintf(msg, sizeof(msg), "C7 changing %s alone changes the space key", m.n);
            chk(k != 0ULL && seen.insert(k).second, msg);
        }
        gp::CanonInputs t2 = in; t2.baked = LayerAffine2x3::translation(-417.77, 12.5);
        chk(gp::decide_canon(t2).space_key == d0.space_key, "C7 phase-locked: only t changes -> same space key");
        gp::CanonInputs pc = in; pc.snap = false;
        gp::CanonInputs pc2 = pc; pc2.baked = LayerAffine2x3::translation(962.31 + 7.0, 695.0); // same class (+ integer)
        gp::CanonInputs pc3 = pc; pc3.baked = LayerAffine2x3::translation(962.55, 695.0);       // other class
        const gp::CanonDecision a = gp::decide_canon(pc), b = gp::decide_canon(pc2), c = gp::decide_canon(pc3);
        chk(!a.phase_locked && a.space_key == b.space_key && a.space_key != c.space_key && a.family_key == c.family_key &&
            a.space_key != d0.space_key, "C7 phase-class: t changes the key only with the class (one family)");
        gp::CanonInputs ex = pc; ex.baked = LayerAffine2x3::translation(962.0, 695.0);
        chk(gp::decide_canon(ex).phase_locked && gp::decide_canon(ex).space_key == d0.space_key, "C7 an exact frame uses the phase-locked space");
        group("C7 space_key sensitivity", f1);
    }

    // ======================= C8: shape hash =======================
    {
        const int f0 = fails;
        double c8[8] = { 1.0, 1.0, 0.0, 0.0, 962.31, 695.0, 10.0, 20.0 };
        double sub[6] = { 1.0, 0.0, 4.25, 0.0, 1.0, -3.5 };
        const uint64_t h0 = pose3d::hash_3d_0834_shape_core8(0, c8, 0.0, sub);
        double c8b[8]; std::memcpy(c8b, c8, sizeof(c8)); c8b[4] = -17.875; c8b[5] = 1021.99;
        double subb[6]; std::memcpy(subb, sub, sizeof(sub)); subb[2] = 99.0; subb[5] = -1.0;
        chk(h0 != 0ULL && pose3d::hash_3d_0834_shape_core8(0, c8b, 0.0, subb) == h0, "C8 translation carriers do not change the shape hash");
        double cs[8]; std::memcpy(cs, c8, sizeof(c8)); cs[0] = 1.5;
        double cr[8]; std::memcpy(cr, c8, sizeof(c8)); cr[2] = 10.0;
        double sm[6]; std::memcpy(sm, sub, sizeof(sub)); sm[1] = 0.2;
        chk(pose3d::hash_3d_0834_shape_core8(0, cs, 0.0, sub) == 0ULL && pose3d::hash_3d_0834_shape_core8(0, cr, 0.0, sub) == 0ULL &&
            pose3d::hash_3d_0834_shape_core8(0, c8, 12.0, sub) == 0ULL && pose3d::hash_3d_0834_shape_core8(0, c8, 0.0, sm) == 0ULL &&
            pose3d::hash_3d_0834_shape_core8(2, c8, 0.0, sub) == 0ULL, "C8 scale / rotation / angle / sub-matrix / non-affine mode -> 0");
        group("C8 hash_3d_0834_shape_core8", f0);
    }

    // ======================= C9: resolve_e82_node_kf_state baked transform =======================
    {
        const int f0 = fails;
        E82NodeKfInputs in{}; in.is_special_lazy = true; in.prop_83f = true;
        E82AncKfContext anc{}; anc.in_anim_folder = true; anc.anc_kf_active = true; anc.anim_xf_from_0834 = true;
        anc.parent_xf = LayerAffine2x3::translation(962.31, 695.0);
        E82NodeKfResult r = resolve_e82_node_kf_state(in, anc);
        chk(r.baked_xf_valid && r.baked_xf.tx == 962.31 && r.baked_xf.ty == 695.0 && r.clear_lazy_node_xf && r.node_xf.is_identity() &&
            r.lazy_always_ensure, "C9 Animation Folder 0x0834: valid with the folder's transform; node_xf / clear / always-ensure unchanged");
        E82NodeKfInputs own{}; own.is_special_lazy = true; own.prop_83f = true; own.has_kf_xf = true; own.kf_from_0834 = true;
        own.kf_is_affine = true; own.local_xf = LayerAffine2x3::translation(867.94, 1021.99);
        E82AncKfContext root{}; root.anc_kf_active = true;
        r = resolve_e82_node_kf_state(own, root);
        chk(r.baked_xf_valid && r.baked_xf.tx == 867.94 && r.clear_lazy_node_xf && r.node_xf.is_identity(), "C9 own 0x0834: valid with the own transform");
        E82NodeKfInputs cam = own; cam.kf_from_0834 = false; cam.kf_from_0a8c = true;
        r = resolve_e82_node_kf_state(cam, root);
        chk(!r.baked_xf_valid, "C9 2D camera: invalid");
        E82AncKfContext na = anc; na.anim_xf_from_0834 = false; na.anc_kf_non_aff = true;
        r = resolve_e82_node_kf_state(in, na);
        chk(!r.baked_xf_valid && r.clear_lazy_node_xf, "C9 non-affine folder: invalid (existing outputs unchanged)");
        E82NodeKfInputs ras{}; ras.prop_840 = true; ras.has_kf_xf = true; ras.kf_from_0834 = true; ras.kf_is_affine = true; ras.has_0848 = true;
        ras.local_xf = LayerAffine2x3::translation(5.0, 6.0); ras.pos_x = 1; ras.pos_y = 2;
        r = resolve_e82_node_kf_state(ras, E82AncKfContext{});
        chk(!r.baked_xf_valid && r.node_xf.tx == 6.0 && r.node_xf.ty == 8.0 && r.use_kf_ox, "C9 raster leaf: never baked, Bug A placement unchanged");
        group("C9 resolve_e82_node_kf_state baked_xf", f0);
    }

    // ======================= C10: strip planning =======================
    {
        const int f0 = fails;
        std::vector<gp::TileXY> col, l, many;
        for (int16_t y = 0; y < 6; ++y) col.push_back(gp::TileXY{ 0, y });
        for (int16_t y = 0; y < 6; ++y) l.push_back(gp::TileXY{ 7, y });
        for (int16_t x = 0; x < 8; ++x) l.push_back(gp::TileXY{ x, 5 });
        for (int16_t i = 0; i < 6; ++i) many.push_back(gp::TileXY{ static_cast<int16_t>(i * 2), static_cast<int16_t>(i) });
        gp::CanonTileRect r[4];
        uint32_t n = gp::canon_merge_tile_rects(col.data(), col.size(), r, 4u);
        chk(n == 1u && r[0].tx0 == 0 && r[0].tx1 == 1 && r[0].ty0 == 0 && r[0].ty1 == 6, "C10 horizontal pan: one column rect");
        n = gp::canon_merge_tile_rects(l.data(), l.size(), r, 4u);
        uint32_t tiles = 0; for (uint32_t i = 0; i < n; ++i) tiles += r[i].tiles();
        chk(n == 2u && tiles == 13u, "C10 diagonal pan: one column and one row rect (13 tiles), never the bounding box (48)");
        n = gp::canon_merge_tile_rects(many.data(), many.size(), r, 4u);
        chk(n == 1u && r[0].tx0 == 0 && r[0].tx1 == 11 && r[0].ty0 == 0 && r[0].ty1 == 6, "C10 more than 4 rects collapse to the bounding box");
        group("C10 strip planning", f0);
    }

    // ======================= C11: classify_snap_probe =======================
    {
        const int f0 = fails;
        auto lat = [](int32_t x, int32_t y) -> uint32_t { return 0xFF000000u | static_cast<uint32_t>(mix64((static_cast<uint64_t>(x + 1000) << 20) ^ static_cast<uint64_t>(y + 1000)) & 0xFFFFFFu); };
        auto img = [&](double sx, double sy) {
            std::vector<uint32_t> v(65536u);
            for (int32_t y = 0; y < 256; ++y) for (int32_t x = 0; x < 256; ++x) {
                const double fx = x - sx, fy = y - sy;
                const int32_t x0 = static_cast<int32_t>(std::floor(fx)), y0 = static_cast<int32_t>(std::floor(fy));
                const double ax = fx - x0, ay = fy - y0;
                uint32_t o = 0xFF000000u;
                for (int sh = 0; sh < 24; sh += 8) {
                    auto c = [&](int32_t xx, int32_t yy) { return static_cast<double>((lat(xx, yy) >> sh) & 0xFFu); };
                    const double val = (c(x0, y0) * (1 - ax) + c(x0 + 1, y0) * ax) * (1 - ay) + (c(x0, y0 + 1) * (1 - ax) + c(x0 + 1, y0 + 1) * ax) * ay;
                    o |= static_cast<uint32_t>(std::lround(val)) << sh;
                }
                v[static_cast<size_t>(y) * 256u + x] = o;
            }
            return v;
        };
        const auto a = img(0, 0);
        bool signs_ok = true;
        for (int sx : { 1, -1 }) for (int sy : { 1, -1 }) {
            const auto px1 = img(sx, 0), py1 = img(0, sy), ph = img(0.5 * sx, 0);
            int8_t ox = 0, oy = 0;
            const gp::SnapProbe p = gp::classify_snap_probe(a.data(), px1.data(), py1.data(), ph.data(), ox, oy);
            signs_ok = signs_ok && p == gp::SnapProbe::Honored && ox == sx && oy == sy;
        }
        chk(signs_ok, "C11 honoured with each sign pair -> Honored, signs recovered");
        int8_t ox = 0, oy = 0;
        chk(gp::classify_snap_probe(a.data(), a.data(), a.data(), a.data(), ox, oy) == gp::SnapProbe::Unsupported, "C11 offset ignored -> Unsupported");
        const auto px1 = img(1, 0), py1 = img(0, 1);
        chk(gp::classify_snap_probe(a.data(), px1.data(), py1.data(), a.data(), ox, oy) == gp::SnapProbe::Unsupported &&
            gp::classify_snap_probe(a.data(), px1.data(), py1.data(), px1.data(), ox, oy) == gp::SnapProbe::Unsupported,
            "C11 integer-only (half shift rounded) -> Unsupported");
        std::vector<uint32_t> flat(65536u, 0xFF808080u);
        chk(gp::classify_snap_probe(flat.data(), flat.data(), flat.data(), flat.data(), ox, oy) == gp::SnapProbe::Inconclusive, "C11 flat tile -> Inconclusive");
        group("C11 classify_snap_probe", f0);
    }

    // ======================= C12: Render3D + Cam3DExtract2DSimilarity camera seam (T-CAMSEAM, seam half) =======================
    {
        const int f0 = fails;
        struct FakeSp { void* ptr; void* ctrl; };
        uint8_t la[16]{}, lb[16]{};
        FakeSp spa{ la, nullptr }, spb{ lb, nullptr };
        bool r3d_prepass_ran = false;
        const double* seen_off = nullptr;
        double out_tx = 0.0, out_ty = 0.0;
        // Mirror of Cam3DExtract2DSimilarity (0x144702410): out[0] = m[6], out[1] = m[7]; returns 1 on a uniform similarity.
        auto cam_orig = [](double* out, const double* m, bool uniform) -> uint32_t {
            if (!uniform) return 0u;
            out[0] = m[6]; out[1] = m[7];
            return 1u;
        };
        // Mirror of detour_cam3d_extract_2d_similarity (dllmain.cpp).
        auto cam_detour = [&](double* out, const double* m, bool uniform) -> uint32_t {
            const uint32_t ret = cam_orig(out, m, uniform);
            (void)pose3d::canon_cam_apply(out, ret);
            return ret;
        };
        // Mirror of detour_render3d_to_offscreen (dllmain.cpp): offset_xy is forwarded untouched; the original extracts the
        // camera once (0x142426EB0 -> 0x14242742A, render_id == 0).
        auto detour = [&](void* layer_sp, const double* offset_xy, bool e51_on, bool uniform) {
            const bool canon_cam     = pose3d::canon_snap_match(layer_sp);
            const bool canon_render  = pose3d::t_canon_snap.in_canon_render;
            const bool use_r3d_cache = e51_on && !canon_render;
            r3d_prepass_ran = use_r3d_cache;
            seen_off = offset_xy;
            pose3d::CanonCamTxScope cam_tx(canon_cam);
            double out[6]{ -1.0, -1.0, 0.0, 0.0, 0.0, 0.0 };
            const double m[9]{ 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 12.25, -3.5, 1.0 };
            (void)cam_detour(out, m, uniform);
            out_tx = out[0]; out_ty = out[1];
        };
        const double zero[2]{ 0.0, 0.0 };
        detour(&spa, zero, true, true);
        chk(out_tx == 12.25 && out_ty == -3.5 && r3d_prepass_ran && seen_off == zero, "C12 unarmed: camera untouched, Engine 51 pre-pass runs");
        {
            pose3d::CanonRenderScope rs;
            detour(&spa, zero, true, true);
            chk(out_tx == 12.25 && out_ty == -3.5 && !r3d_prepass_ran, "C12 phase-class canonical render: camera untouched, Engine 51 bypassed");
        }
        chk(!pose3d::t_canon_snap.in_canon_render, "C12 canonical render scope exit restores");
        {
            pose3d::CanonSnapScope sc(reinterpret_cast<uintptr_t>(la), -0.37, 0.25);
            detour(&spa, zero, true, true);
            chk(out_tx == 12.25 - 0.37 && out_ty == -3.5 + 0.25 && seen_off == zero && zero[0] == 0.0 && zero[1] == 0.0 &&
                sc.calls() == 1u && sc.cam_hits() == 1u && sc.honored() && !r3d_prepass_ran,
                "C12 armed + matching layer: camera tx/ty shifted, offset_xy untouched, calls == cam_hits == 1, Engine 51 bypassed");
            chk(!pose3d::t_canon_snap.cam_tx_active, "C12 cam_tx_active only for the duration of the matching call");
            detour(&spb, zero, true, true);
            chk(out_tx == 12.25 && out_ty == -3.5 && sc.calls() == 1u && sc.cam_hits() == 1u && !r3d_prepass_ran,
                "C12 another layer: camera untouched and not counted (still a canonical render: Engine 51 bypassed)");
            double o2[2]{ 7.0, 8.0 };
            const double m2[9]{ 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 7.0, 8.0, 1.0 };
            (void)cam_detour(o2, m2, true);
            chk(o2[0] == 7.0 && o2[1] == 8.0 && sc.cam_hits() == 1u, "C12 camera extraction outside the armed Render3D call: untouched");
        }
        {
            pose3d::CanonSnapScope sc(reinterpret_cast<uintptr_t>(la), 1.0, 0.0);
            detour(&spa, nullptr, false, false);
            chk(out_tx == -1.0 && sc.calls() == 1u && sc.cam_hits() == 0u && !sc.honored(),
                "C12 non-similarity camera (ret 0): nothing written, contract fails (cam_hits 0)");
        }
        {
            pose3d::CanonSnapScope sc(reinterpret_cast<uintptr_t>(la), std::nan(""), 0.0);
            detour(&spa, zero, false, true);
            chk(out_tx == 12.25 && sc.cam_hits() == 0u, "C12 non-finite shift: never written");
        }
        {
            pose3d::CanonSnapScope sc(reinterpret_cast<uintptr_t>(la), 0.5, 0.0);
            detour(&spa, zero, false, true);
            detour(&spa, zero, false, true);
            chk(sc.calls() == 2u && sc.cam_hits() == 2u && !sc.honored(), "C12 two Render3D calls of the layer: contract fails");
        }
        chk(!pose3d::t_canon_snap.armed && !pose3d::t_canon_snap.in_canon_render && !pose3d::t_canon_snap.cam_tx_active &&
            pose3d::t_canon_snap.layer_ptr == 0u, "C12 scope exit disarms");
        // ensure_rendered_snapped's out_calls rule: one call with no camera shift (seam missing, render_id != 0) -> 0.
        auto out_calls = [](uint32_t calls, uint32_t hits) { return (calls == 1u && hits != 1u) ? 0u : calls; };
        chk(out_calls(1u, 1u) == 1u && out_calls(1u, 0u) == 0u && out_calls(0u, 0u) == 0u && out_calls(2u, 2u) == 2u,
            "C12 ensure_rendered_snapped: only calls == cam_hits == 1 keeps the phase-locked contract");
        group("C12 Render3D + camera seam", f0);
    }

    // ======================= T-COALESCE: small-bbox strip coalescing =======================
    {
        const int f0 = fails;
        gp::CanonTileRect r[4];
        auto disjoint_cover = [](const gp::CanonTileRect* rr, uint32_t n, const std::vector<gp::TileXY>& want) {
            uint32_t sum = 0u;
            for (uint32_t i = 0; i < n; ++i) sum += rr[i].tiles();
            for (const gp::TileXY& t : want) {
                uint32_t hits = 0u;
                for (uint32_t i = 0; i < n; ++i) hits += (t.x >= rr[i].tx0 && t.x < rr[i].tx1 && t.y >= rr[i].ty0 && t.y < rr[i].ty1) ? 1u : 0u;
                if (hits != 1u) return false;
            }
            return sum == static_cast<uint32_t>(want.size());
        };
        std::vector<gp::TileXY> small_l; // LOD-1 diagonal pan: column x = 3 (y 0..1) + row y = 2 (x 0..3): bbox 4 x 3 = 12
        for (int16_t y = 0; y < 2; ++y) small_l.push_back(gp::TileXY{ 3, y });
        for (int16_t x = 0; x < 4; ++x) small_l.push_back(gp::TileXY{ x, 2 });
        uint32_t n = gp::canon_merge_tile_rects(small_l.data(), small_l.size(), r, 4u);
        chk(n == 1u && r[0].tx0 == 0 && r[0].ty0 == 0 && r[0].tx1 == 4 && r[0].ty1 == 3,
            "T-COALESCE small L (bbox 12 tiles) -> one rect = its bounding box (one Engine 38 pass)");
        std::vector<gp::TileXY> big_l; // LOD-0 diagonal pan: column x = 7 (y 0..5) + row y = 5 (x 0..7): bbox 8 x 6 = 48
        for (int16_t y = 0; y < 6; ++y) big_l.push_back(gp::TileXY{ 7, y });
        for (int16_t x = 0; x < 8; ++x) big_l.push_back(gp::TileXY{ x, 5 });
        n = gp::canon_merge_tile_rects(big_l.data(), big_l.size(), r, 4u);
        std::vector<gp::TileXY> big_u = big_l;
        std::sort(big_u.begin(), big_u.end(), [](const gp::TileXY& a, const gp::TileXY& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
        big_u.erase(std::unique(big_u.begin(), big_u.end(), [](const gp::TileXY& a, const gp::TileXY& b) { return a.x == b.x && a.y == b.y; }), big_u.end());
        chk(n == 2u && disjoint_cover(r, n, big_u), "T-COALESCE large L (bbox 48 tiles) -> 2 non-overlapping rects covering the 13 tiles once");
        const gp::TileXY far2[2] = { gp::TileXY{ 0, 0 }, gp::TileXY{ 12, 0 } }; // bbox 13 x 1 = 13 > 12
        n = gp::canon_merge_tile_rects(far2, 2u, r, 4u);
        chk(n == 2u, "T-COALESCE two rects with a 13-tile bbox stay separate");
        const gp::TileXY one[1] = { gp::TileXY{ 5, 4 } };
        n = gp::canon_merge_tile_rects(one, 1u, r, 4u);
        chk(n == 1u && r[0].tiles() == 1u, "T-COALESCE a single rect is unchanged");
        group("T-COALESCE strip coalescing", f0);
    }

    // WARP-backed groups
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* dctx = nullptr;
    const bool have_warp = make_warp(&dev, &dctx);
    chk(have_warp, "D3D11 WARP device (no WARP test may be skipped)");
    if (!have_warp) return fails;

    // ======================= C13: collect_lazy_reqs / needs_ui_materialize_pure =======================
    {
        const int f0 = fails;
        gp::GpuPlaybackEngine eng;
        chk(eng.init(dev, dctx, 101ULL, test_budget(128), test_vram()), "C13 engine init");
        Rig rg; rg.init(eng, 700, 500, 0u); rg.cfg.subpixel = false;
        chk(rg.build(12.0, 0.0), "C13 build");
        CspTileDataSource ts;
        std::vector<gp::MaterializeReq> reqs;
        gp::collect_lazy_reqs(rg.sc, rg.tbl, rg.win, ts, reqs);
        chk(reqs.empty(), "C13 kLazyCanonSrc surface: collect_lazy_reqs asks for nothing");
        std::vector<gp::TileXY> tmp;
        auto res = [&](const gp::SurfaceDesc&, gp::Lod, gp::TileXY) noexcept { return false; };
        auto covered = [&](const gp::CanonLayerRef& cr) noexcept { return eng.canon_missing_tiles(*rg.tbl.get(cr.canon), cr, rg.win, tmp); };
        chk(GpuPlaybackController::needs_ui_materialize_pure(rg.sc, rg.tbl, rg.win, res, covered), "C13 uncovered window -> UI materialize");
        chk(rg.paint() == gp::CanonFrameResult::Strip, "C13 strip paint");
        chk(!GpuPlaybackController::needs_ui_materialize_pure(rg.sc, rg.tbl, rg.win, res, covered), "C13 covered window -> pre-plan may run");
        chk(eng.debug_pool().debug_evict_canon_tile(*rg.tbl.get(rg.ref.canon), gp::Lod{ 0u },
                gp::TileXY{ static_cast<int16_t>((gp::kCanonBias0 - 12) >> 8), static_cast<int16_t>(gp::kCanonBias0 >> 8) }),
            "C13 evict one canonical tile");
        chk(GpuPlaybackController::needs_ui_materialize_pure(rg.sc, rg.tbl, rg.win, res, covered), "C13 one uncovered pixel -> UI materialize");
        eng.release_all();
        group("C13 collect_lazy_reqs / needs_ui_materialize_pure", f0);
    }

    // ======================= C14: invalidation matrix =======================
    {
        const int f0 = fails;
        gp::GpuPlaybackEngine eng;
        chk(eng.init(dev, dctx, 102ULL, test_budget(128), test_vram()), "C14 engine init");
        Rig rg; rg.init(eng, 700, 500, 0u); rg.cfg.subpixel = false;
        rg.build(0.0, 0.0); rg.paint();
        uint64_t old_pk = rg.tbl.get(rg.ref.canon)->stable_key;
        chk(eng.canon_space_known(old_pk), "C14 space resident");
        auto bump_and_check = [&](const char* what, auto&& mutate) {
            mutate();
            rg.build(3.0, 0.0);
            rg.paint();
            const uint64_t pk = rg.tbl.get(rg.ref.canon)->stable_key;
            char msg[128];
            std::snprintf(msg, sizeof(msg), "C14 %s: old space evicted, new space resident", what);
            chk(!eng.canon_space_known(old_pk) && eng.canon_space_known(pk) && pk != old_pk, msg);
            old_pk = pk;
        };
        bump_and_check("edit epoch", [&] { rg.base.edit_epoch_3d += 1ULL; });
        bump_and_check("salt", [&] { rg.base.pose_salt += 1ULL; });
        bump_and_check("shape", [&] { rg.shape += 1ULL; });
        const uint64_t settles0 = rg.csp.settles;
        chk(rg.drv.settle_all(rg.csp, rg.st) == 1u && rg.csp.settles == settles0 + 1u, "C14 stop: invalidate_tiles on every level of the presented layer");
        rg.build(40.0, 0.0);
        rg.csp.read_fail = true; // CSP leaves the tiles dirty: coverage stays incomplete
        const uint64_t settles1 = rg.csp.settles;
        chk(rg.paint() == gp::CanonFrameResult::Stock && rg.csp.settles == settles1 + 1u, "C14 Stock paint: invalidate_tiles on the layer");
        rg.csp.read_fail = false;
        eng.purge_poses();
        chk(eng.canon_slots_live() == 0u && eng.canon_spaces_live() == 0u, "C14 disable: purge_poses releases every canonical slot");
        eng.release_all();
        group("C14 invalidation matrix", f0);
    }

    // ======================= C15: overlap audit =======================
    {
        const int f0 = fails;
        // expect: 0 = clean, 1 = one isolated failed audit (space dropped, Stock frame, NOT latched), 2 = latched after
        // kCanonAuditFailLatch consecutive failed audits.
        auto run_case = [&](const char* name, double shift, double noise, int expect, bool shift_twice = false) {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 103ULL, test_budget(128), test_vram());
            Rig rg; rg.init(eng, 700, 500, 0u); rg.cfg.subpixel = false; rg.cfg.audit_every = 1u; rg.cfg.audit_lsb = 2u;
            bool latched = false;
            for (int f = 0; f < 8; ++f) {
                rg.csp.extra_shift_x = (f == 4 || (shift_twice && f == 6)) ? shift : 0.0;
                rg.csp.noise_frac = (f >= 2 && (f & 1)) ? noise : 0.0;
                rg.csp.noise_lsb = 3u; rg.csp.noise_seed = static_cast<uint32_t>(f);
                if (!rg.build(3.0 * f, 0.0)) { latched = true; break; }
                if (rg.paint() == gp::CanonFrameResult::Stock && rg.drv.is_latched(rg.real_key)) { latched = true; break; }
            }
            char msg[200];
            std::snprintf(msg, sizeof(msg), "C15 %s -> %s (bad=%llu isolated=%llu)", name,
                          expect == 0 ? "ok" : (expect == 1 ? "one isolated failure, space dropped, not latched" : "latched"),
                          static_cast<unsigned long long>(rg.st.audit_bad), static_cast<unsigned long long>(rg.st.audit_isolated));
            if (expect == 0)      chk(!latched && rg.st.audit_bad == 0u && rg.st.audit_ok > 0u, msg);
            else if (expect == 1) chk(!latched && rg.st.audit_bad == 1u && rg.st.audit_isolated == 1u && rg.st.frames_stock >= 1u, msg);
            else                  chk(latched && rg.st.audit_bad >= gp::kCanonAuditFailLatch, msg);
            eng.release_all();
        };
        run_case("equal strips", 0.0, 0.0, 0);
        run_case("one pixel shifted once", 1.0, 0.0, 1);
        run_case("one pixel shifted on two audited strips", 1.0, 0.0, 2, /*shift_twice=*/true);
        run_case("3 LSB noise on 0.05% of pixels", 0.0, 0.0005, 0);
        run_case("3 LSB noise on 1% of pixels", 0.0, 0.01, 2);
        group("C15 overlap audit", f0);
    }

    // ======================= G1: integer pans, bit-identical, strip bound, warm loop =======================
    {
        const int f0 = fails;
        const double pans[3][2] = { { 3.0, 0.0 }, { -5.0, 2.0 }, { 0.0, 7.0 } };
        for (uint8_t k = 0; k <= 1; ++k) {
            for (const auto& v : pans) {
                gp::GpuPlaybackEngine eng;
                eng.init(dev, dctx, 110ULL + k, test_budget(160), test_vram());
                Rig rg; rg.init(eng, 1000, 700, k); rg.cfg.subpixel = false;
                NullSrc ns;
                const double s = static_cast<double>(1 << k);
                std::vector<double> tx, ty;
                for (int f = 0; f < 20; ++f) { tx.push_back(v[0] * s * f); ty.push_back(v[1] * s * f); }
                for (int f = 19; f >= 0; --f) { tx.push_back(v[0] * s * f); ty.push_back(v[1] * s * f); } // reversal (loop wraps at the end)
                bool exact = true, bound = true;
                uint64_t max_tiles = 0;
                uint64_t er_after_first_loop = 0;
                for (int loop = 0; loop < 2; ++loop) {
                    if (loop == 1) er_after_first_loop = rg.st.tiles_er;
                    for (size_t f = 0; f < tx.size(); ++f) {
                        rg.build(tx[f], ty[f]);
                        const uint64_t before = rg.st.tiles_er;
                        const gp::CanonFrameResult r = rg.paint();
                        if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { exact = false; break; }
                        const uint64_t used = rg.st.tiles_er - before;
                        if (f > 0) { max_tiles = std::max(max_tiles, used); bound = bound && used <= 2u * (static_cast<uint64_t>(rg.csp.tx_n) + rg.csp.ty_n); }
                        std::vector<uint32_t> out; int32_t w = 0, h = 0;
                        if (!rg.render(ns, out, w, h) || !frame_matches_lattice(rg, out, w, h)) { exact = false; break; }
                    }
                }
                char msg[200];
                std::snprintf(msg, sizeof(msg), "G1 LOD %u pan (%g,%g): every frame bit-identical to a fresh render", k, v[0], v[1]);
                chk(exact, msg);
                std::snprintf(msg, sizeof(msg), "G1 LOD %u pan (%g,%g): tiles per frame within the strip bound (max %llu)", k, v[0], v[1],
                              static_cast<unsigned long long>(max_tiles));
                chk(bound, msg);
                std::snprintf(msg, sizeof(msg), "G1 LOD %u pan (%g,%g): second loop renders 0 tiles", k, v[0], v[1]);
                chk(rg.st.tiles_er == er_after_first_loop, msg);
                eng.release_all();
            }
        }
        group("G1 integer pans (WARP)", f0);
    }

    // ======================= G2: fractional pans, phase-locked, sub-pixel off: bit-identical =======================
    {
        const int f0 = fails;
        const double pans[2][2] = { { 3.37, 0.0 }, { 1.6, -2.3 } };
        for (const auto& v : pans) {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 120ULL, test_budget(160), test_vram());
            Rig rg; rg.init(eng, 1000, 700, 0u); rg.film.kind = 2; rg.cfg.subpixel = false; rg.cfg.snap = true;
            NullSrc ns;
            bool exact = true;
            int pre_cal = 0;
            for (int f = 0; f < 40 && exact; ++f) {
                const double t = static_cast<double>(f < 20 ? f : 39 - f);
                rg.build(100.0 + v[0] * t, 50.0 + v[1] * t);
                const bool locked = rg.ref.phase_locked;
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { exact = false; break; }
                if (!locked) { ++pre_cal; continue; } // the self-test frame (phase class) precedes calibration
                std::vector<uint32_t> out; int32_t w = 0, h = 0;
                if (!rg.render(ns, out, w, h) || !frame_matches_lattice(rg, out, w, h)) exact = false;
            }
            char msg[160];
            std::snprintf(msg, sizeof(msg), "G2 pan (%g,%g): self-test Honored with sign +1 after one frame", v[0], v[1]);
            chk(rg.drv.snap_state(rg.real_key) == gp::CanonSnapState::Honored && pre_cal == 1, msg);
            std::snprintf(msg, sizeof(msg), "G2 pan (%g,%g): every phase-locked frame bit-identical to F(X - d)", v[0], v[1]);
            chk(exact, msg);
            chk(rg.st.audit_bad == 0u, "G2 overlap audit clean");
            eng.release_all();
        }
        group("G2 fractional pans, phase-locked (WARP)", f0);
    }

    // ======================= G3: sub-pixel display (Keys) on smooth ramps =======================
    {
        const int f0 = fails;
        const double pans[2][2] = { { 3.37, 0.0 }, { 1.6, -2.3 } };
        for (const auto& v : pans) {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 130ULL, test_budget(160), test_vram());
            Rig rg; rg.init(eng, 700, 500, 0u); rg.film.kind = 1; rg.cfg.subpixel = true;
            NullSrc ns;
            int32_t worst = 0;
            bool ok = true;
            int frac_frames = 0;
            for (int f = 0; f < 24 && ok; ++f) {
                rg.build(40.0 + v[0] * f, 30.0 + v[1] * f);
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { ok = false; break; }
                if (!rg.ref.phase_locked) continue;
                if (rg.ref.subpixel_disp) ++frac_frames;
                std::vector<uint32_t> out; int32_t w = 0, h = 0;
                if (!rg.render(ns, out, w, h)) { ok = false; break; }
                for (int32_t y = 2; y < std::min(h, rg.lod_h()) - 2; ++y) {
                    for (int32_t x = 2; x < std::min(w, rg.lod_w()) - 2; ++x) {
                        const uint32_t got = out[static_cast<size_t>(y) * w + x];
                        for (int c = 0; c < 3; ++c) {
                            const double truth = rg.film.smooth_truth(c, x + 0.5 - rg.cur_tx, y + 0.5 - rg.cur_ty);
                            const int32_t d = std::abs(static_cast<int32_t>((got >> (8 * c)) & 0xFFu) - static_cast<int32_t>(std::lround(truth)));
                            worst = std::max(worst, d);
                        }
                    }
                }
            }
            char msg[160];
            std::snprintf(msg, sizeof(msg), "G3 pan (%g,%g): <= 2 LSB from F(X + 0.5 - tau) off the 2 px border (worst %d, %d fractional frames)",
                          v[0], v[1], worst, frac_frames);
            chk(ok && worst <= 2 && frac_frames > 0, msg);
            eng.release_all();
        }
        group("G3 sub-pixel display (WARP)", f0);
    }

    // ======================= G4: offset ignored -> phase classes =======================
    {
        const int f0 = fails;
        const double pans[2][2] = { { 3.37, 0.0 }, { 1.6, -2.3 } };
        for (const auto& v : pans) {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 140ULL, test_budget(200), test_vram());
            Rig rg; rg.init(eng, 700, 500, 0u); rg.film.kind = 1; rg.cfg.subpixel = true; rg.cfg.phase_div = 4u;
            rg.csp.mode = MockCsp::Ignore;
            NullSrc ns;
            std::unordered_set<uint64_t> spaces;
            double worst_ratio = 0.0;
            bool ok = true;
            const double slopes[3] = { 100.0 * 6.283185307179586 / 128.0, 92.0 * 6.283185307179586 / 192.0, 60.0 * 6.283185307179586 / 300.0 * 2.0 };
            for (int f = 0; f < 32 && ok; ++f) {
                rg.build(40.0 + v[0] * f, 30.0 + v[1] * f);
                if (!rg.ref.split.exact()) spaces.insert(rg.ref.space_key);
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { ok = false; break; }
                std::vector<uint32_t> out; int32_t w = 0, h = 0;
                if (!rg.render(ns, out, w, h)) { ok = false; break; }
                for (int32_t y = 2; y < std::min(h, rg.lod_h()) - 2; ++y) {
                    for (int32_t x = 2; x < std::min(w, rg.lod_w()) - 2; ++x) {
                        const uint32_t got = out[static_cast<size_t>(y) * w + x];
                        for (int c = 0; c < 3; ++c) {
                            const double truth = rg.film.smooth_truth(c, x + 0.5 - rg.cur_tx, y + 0.5 - rg.cur_ty);
                            const double d = std::fabs(static_cast<double>((got >> (8 * c)) & 0xFFu) - truth);
                            worst_ratio = std::max(worst_ratio, d - (slopes[c] / 4.0 + 1.0));
                        }
                    }
                }
            }
            const bool diag = v[1] != 0.0;
            char msg[200];
            std::snprintf(msg, sizeof(msg), "G4 pan (%g,%g): self-test Unsupported, error <= slope/Q + 1 LSB (excess %.2f), spaces %zu <= %u",
                          v[0], v[1], worst_ratio, spaces.size(), diag ? 16u : 4u);
            chk(ok && rg.drv.snap_state(rg.real_key) == gp::CanonSnapState::Unsupported && worst_ratio <= 0.5 &&
                spaces.size() <= (diag ? 16u : 4u), msg);
            eng.release_all();
        }
        group("G4 phase classes (WARP)", f0);
    }

    // ======================= G5: opacity, Multiply, clip, mask =======================
    {
        const int f0 = fails;
        gp::GpuPlaybackEngine eng;
        eng.init(dev, dctx, 150ULL, test_budget(200), test_vram());
        Rig rg; rg.init(eng, 700, 500, 0u); rg.cfg.subpixel = false;
        BufSrc src;
        const uint64_t kBase = 0xBA5E0000ULL, kMask = 0x3A5C0000ULL, kRef = 0x4EF00000ULL;
        BufSrc::Buf base{}; base.w = 700; base.h = 500; base.c.resize(700u * 500u);
        for (int32_t y = 0; y < 500; ++y) for (int32_t x = 0; x < 700; ++x)
            base.c[static_cast<size_t>(y) * 700u + x] = 0xFF000000u | (static_cast<uint32_t>(x & 0xFF) << 16) | (static_cast<uint32_t>(y & 0xFF) << 8) | 0x40u;
        BufSrc::Buf mask{}; mask.w = 700; mask.h = 500; mask.mask = true; mask.a.resize(700u * 500u);
        for (int32_t y = 0; y < 500; ++y) for (int32_t x = 0; x < 700; ++x)
            mask.a[static_cast<size_t>(y) * 700u + x] = static_cast<uint8_t>(((x / 37) + (y / 23)) % 3 == 0 ? 0u : ((x * 7 + y * 3) & 0xFFu));
        src.bufs[kBase] = base;
        src.bufs[kMask] = mask;
        bool exact = true;
        for (int f = 0; f < 12 && exact; ++f) {
            rg.build(3.0 * f, 2.0 * f, /*push_layer=*/false);
            const gp::SurfaceId sb = rg.tbl.upsert(eager_sd(kBase, 700, 500, false));
            const gp::SurfaceId sm = rg.tbl.upsert(eager_sd(kMask, 700, 500, true));
            gp::LayerState lb{}; lb.layer_id = 1; lb.kind = gp::NodeKind::Raster; lb.opacity = 256u; lb.color = sb;
            gp::LayerState lc{}; lc.layer_id = 2; lc.kind = gp::NodeKind::Raster; lc.opacity = 128u; lc.blend = 2u; // Multiply
            lc.flags = static_cast<uint8_t>(gp::kNodeClipped | gp::kNodeHasAffine); lc.color = rg.ref.canon;
            lc.ox = -gp::kCanonBias0; lc.oy = -gp::kCanonBias0; lc.mask[0] = sm;
            lc.affine_idx = static_cast<uint32_t>(rg.sc.affines.size());
            rg.sc.affines.push_back(gp::canon_display_affine(rg.ref));
            rg.sc.layers.clear();
            rg.sc.layers.push_back(lb); rg.sc.layers.push_back(lc);
            const gp::CanonFrameResult pr = rg.paint();
            if (pr == gp::CanonFrameResult::Stock || pr == gp::CanonFrameResult::Faulted) { exact = false; break; }
            std::vector<uint32_t> got; int32_t w = 0, h = 0;
            if (!rg.render(src, got, w, h)) { exact = false; break; }
            // Reference: the same stack with a full fresh render as an eager raster layer.
            BufSrc::Buf rb{}; rb.w = 700; rb.h = 500; rb.c.resize(700u * 500u); rb.ver = 100u + static_cast<uint64_t>(f);
            for (int32_t y = 0; y < 500; ++y) for (int32_t x = 0; x < 700; ++x)
                rb.c[static_cast<size_t>(y) * 700u + x] = rg.film.lattice(x - rg.ref.split.dx, y - rg.ref.split.dy);
            src.bufs[kRef] = rb;
            gp::FrameScene rs = rg.sc;
            rs.canon.clear(); rs.lazy.clear(); rs.affines.clear();
            const gp::SurfaceId sr = rg.tbl.upsert(eager_sd(kRef, 700, 500, false));
            rs.layers[1].color = sr; rs.layers[1].ox = 0; rs.layers[1].oy = 0;
            rs.layers[1].flags = gp::kNodeClipped;
            gp::CompileOptions opt{ true, true, false, false };
            auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };
            gp::FrameResult r{};
            for (int a = 0; a < 4; ++a) { r = eng.render(rs, rg.tbl, rg.win, src, 5000u, opt, false, seq); if (!r.ok || r.exact) break; }
            std::vector<uint32_t> want; int32_t w2 = 0, h2 = 0;
            if (!r.ok || !eng.readback_frame_bgra(want, w2, h2) || w2 != w || h2 != h || want != got) exact = false;
        }
        chk(exact, "G5 opacity 50% + Multiply + clip + layer mask: bit-identical to the same stack with a full fresh render");
        eng.release_all();
        group("G5 blend / clip / mask stack (WARP)", f0);
    }

    // ======================= G6: pool pressure (canonical tiles evicted singly) =======================
    {
        const int f0 = fails;
        gp::GpuPlaybackEngine eng;
        eng.init(dev, dctx, 160ULL, test_budget(160), test_vram());
        Rig rg; rg.init(eng, 1000, 700, 0u); rg.cfg.subpixel = false;
        NullSrc ns;
        bool exact = true;
        uint64_t evicted = 0, seed = 0x6666ULL;
        for (int f = 0; f < 30 && exact; ++f) {
            rg.build(4.0 * f, 0.0);
            if (f > 0 && (f % 3) == 0) {
                const gp::SurfaceDesc& cd = *rg.tbl.get(rg.ref.canon);
                for (int e = 0; e < 3; ++e) {
                    seed = mix64(seed);
                    const int16_t cx = static_cast<int16_t>(((gp::kCanonBias0 - rg.ref.split.dx) >> 8) + static_cast<int>(seed % 4u));
                    const int16_t cy = static_cast<int16_t>((gp::kCanonBias0 >> 8) + static_cast<int>((seed >> 8) % 3u));
                    evicted += eng.debug_pool().debug_evict_canon_tile(cd, gp::Lod{ 0u }, gp::TileXY{ cx, cy }) ? 1u : 0u;
                }
            }
            const gp::CanonFrameResult r = rg.paint();
            if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { exact = false; break; }
            std::vector<uint32_t> out; int32_t w = 0, h = 0;
            if (!rg.render(ns, out, w, h) || !frame_matches_lattice(rg, out, w, h)) exact = false;
        }
        chk(evicted > 0u && exact, "G6 evicted canonical tiles are re-rendered when visible; output stays bit-identical (no hole frame)");
        eng.release_all();
        group("G6 pool pressure (WARP)", f0);
    }

    // ======================= G7: edit epoch bump mid-pan =======================
    {
        const int f0 = fails;
        gp::GpuPlaybackEngine eng;
        eng.init(dev, dctx, 170ULL, test_budget(160), test_vram());
        Rig rg; rg.init(eng, 1000, 700, 0u); rg.cfg.subpixel = false;
        NullSrc ns;
        bool ok = true;
        for (int f = 0; f < 16 && ok; ++f) {
            if (f == 8) { rg.film.seed = 777u; rg.base.edit_epoch_3d += 1ULL; rg.csp.invalidate_everything(); }
            rg.build(5.0 * f, 0.0);
            const gp::CanonFrameResult r = rg.paint();
            if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { ok = false; break; }
            std::vector<uint32_t> out; int32_t w = 0, h = 0;
            if (!rg.render(ns, out, w, h) || !frame_matches_lattice(rg, out, w, h)) ok = false;
        }
        chk(ok, "G7 after an edit-epoch bump the next frame shows the new F everywhere");
        eng.release_all();
        group("G7 edit epoch (WARP)", f0);
    }

    // ======================= T-ALLOC: Canon evicts excess Cel above cel_floor before its own tiles (Bug A) =======================
    {
        const int f0 = fails;
        auto pool = std::make_unique<gp::PagePool>();
        pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
        pool->set_pose_limits(50u, 64u);
        gp::SurfaceTable tbl; CelSrc cs;
        uint64_t frame = 1ULL;
        pool->begin_frame(&tbl, &cs, frame);
        const auto px = tex_tile(11u);
        const uint32_t cap_all = pool->color_slot_capacity();
        // Canonical tiles have their own cap (canon_cap_slots, separate from Pose3D): "pose_cap" below is that canonical
        // cap and "cel_floor" the Cel pages left beside a full canonical cap.
        const uint32_t pose_cap = pool->canon_cap_slots(), cel_floor = cap_all - pose_cap;
        auto fill_cels = [&](uint64_t key0, uint32_t n) {
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < n; ++i) {
                const gp::SurfaceDesc cel = cel_sd(key0 + (i / 256u), 16, 16);
                const gp::TileXY t{ static_cast<int16_t>(i % 16u), static_cast<int16_t>((i / 16u) % 16u) };
                gp::TileReadMeta m = meta_of(px); m.id = cel_id(cel, t);
                ok += pool->commit_color_tile(cel, gp::Lod{ 0u }, t, m, px.data()) ? 1u : 0u;
            }
            return ok;
        };
        const gp::SurfaceDesc real = cel_sd(0x7A110000ULL, 4, 4);
        const gp::SurfaceDesc ca = gp::make_canon_surface(real, 0xA1ULL, gp::CanonSplit{}, 0u, 0, 0);
        const gp::CanonRect full{ 0, 0, 256, 256 };
        auto ct = [](uint32_t i) { return gp::TileXY{ static_cast<int16_t>(i % 32u), static_cast<int16_t>(i / 32u) }; };
        auto commit = [&](uint32_t i) { return pool->commit_canon_rect(ca, gp::Lod{ 0u }, ct(i), full, full, px.data(), 256u, true); };
        auto resident = [&](uint32_t i) { gp::CanonCover cv{}; return pool->canon_cover(ca, gp::Lod{ 0u }, ct(i), cv) && gp::canon_cover_full(cv); };
        chk(fill_cels(0xA0C00000ULL, cap_all) == cap_all && pool->cel_slots_live() == cap_all && pose_cap > 8u && cel_floor > 0u,
            "T-ALLOC setup: every color slot holds a Cel page");
        const uint32_t h = pose_cap / 2u;
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        bool ok2 = true;
        for (uint32_t i = 0; i < h; ++i) ok2 = ok2 && commit(i);
        chk(ok2 && pool->canon_slots_live() == h && pool->cel_slots_live() == cap_all - h, "T-ALLOC frame 2: canonical tiles take Cel slots above cel_floor");
        ++frame; pool->begin_frame(&tbl, &cs, frame); // the frame-2 canonical tiles are now untouched
        bool ok3 = true;
        for (uint32_t i = h; i < pose_cap; ++i) ok3 = ok3 && commit(i);
        bool kept = true;
        for (uint32_t i = 0; i < h; ++i) kept = kept && resident(i);
        char msg[200];
        std::snprintf(msg, sizeof(msg), "T-ALLOC frame 3: Canon reaches pose_cap (%u / %u) while Cel drops to cel_floor (%u / %u), no own tile evicted",
                      pool->canon_slots_live(), pose_cap, pool->cel_slots_live(), cel_floor);
        chk(ok3 && kept && pool->canon_slots_live() == pose_cap && pool->cel_slots_live() == cel_floor, msg);
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        chk(commit(pose_cap) && pool->canon_slots_live() == pose_cap && pool->cel_slots_live() == cel_floor && pool->stats().canon_commit_fail == 0u,
            "T-ALLOC at pose_cap: an untouched canonical tile is reused, Cel stays at its floor");
        group("T-ALLOC canonical slot order (Bug A)", f0);
    }

    // ======================= T-PIN: per-paint canonical tile pinning (Bug B) =======================
    {
        const int f0 = fails;
        auto pool = std::make_unique<gp::PagePool>();
        pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
        pool->set_pose_limits(90u, 64u);
        gp::SurfaceTable tbl; CelSrc cs;
        uint64_t frame = 1ULL;
        pool->begin_frame(&tbl, &cs, frame);
        const auto px = tex_tile(12u);
        const uint32_t cap_all = pool->color_slot_capacity();
        // Canonical tiles have their own cap (canon_cap_slots, separate from Pose3D): "pose_cap" below is that canonical
        // cap and "cel_floor" the Cel pages left beside a full canonical cap.
        const uint32_t pose_cap = pool->canon_cap_slots(), cel_floor = cap_all - pose_cap;
        auto fill_cels = [&](uint64_t key0, uint32_t n) {
            uint32_t ok = 0u;
            for (uint32_t i = 0; i < n; ++i) {
                const gp::SurfaceDesc cel = cel_sd(key0 + (i / 256u), 16, 16);
                const gp::TileXY t{ static_cast<int16_t>(i % 16u), static_cast<int16_t>((i / 16u) % 16u) };
                gp::TileReadMeta m = meta_of(px); m.id = cel_id(cel, t);
                ok += pool->commit_color_tile(cel, gp::Lod{ 0u }, t, m, px.data()) ? 1u : 0u;
            }
            return ok;
        };
        const gp::SurfaceDesc real = cel_sd(0x7B110000ULL, 4, 4);
        const gp::SurfaceDesc sa = gp::make_canon_surface(real, 0xB1ULL, gp::CanonSplit{}, 0u, 0, 0); // layer 0
        const gp::SurfaceDesc sb = gp::make_canon_surface(real, 0xB2ULL, gp::CanonSplit{}, 0u, 0, 0); // layer 1
        const gp::CanonRect full{ 0, 0, 256, 256 };
        auto ct = [](uint32_t i) { return gp::TileXY{ static_cast<int16_t>(i % 32u), static_cast<int16_t>(i / 32u) }; };
        auto commit = [&](const gp::SurfaceDesc& sd, uint32_t i) { return pool->commit_canon_rect(sd, gp::Lod{ 0u }, ct(i), full, full, px.data(), 256u, true); };
        auto resident = [&](const gp::SurfaceDesc& sd, uint32_t i) { gp::CanonCover cv{}; return pool->canon_cover(sd, gp::Lod{ 0u }, ct(i), cv) && gp::canon_cover_full(cv); };
        const uint32_t na = pose_cap / 2u, nb = pose_cap - na;
        pool->begin_canon_paint();
        bool ok1 = true;
        for (uint32_t i = 0; i < na; ++i) ok1 = ok1 && commit(sa, i);
        for (uint32_t i = 0; i < nb; ++i) ok1 = ok1 && commit(sb, i);
        ok1 = ok1 && fill_cels(0xB0C00000ULL, cap_all - pose_cap) == cap_all - pose_cap;
        chk(ok1 && pool->canon_slots_live() == pose_cap && pool->cel_slots_live() == cel_floor, "T-PIN setup: canonical tiles at pose_cap, Cel at its floor, pool full");
        // Paint 2 (a later frame): layer 0 verifies its tiles as covered (pinned); layer 1 commits a new strip at pose_cap.
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        pool->begin_canon_paint();
        for (uint32_t i = 0; i < na; ++i) (void)pool->pin_canon_tile(sa, gp::Lod{ 0u }, ct(i));
        bool okb = true;
        for (uint32_t i = nb; i < 2u * nb; ++i) okb = okb && commit(sb, i);
        bool a_kept = true, b_old_gone = true;
        for (uint32_t i = 0; i < na; ++i) a_kept = a_kept && resident(sa, i);
        for (uint32_t i = 0; i < nb; ++i) b_old_gone = b_old_gone && !resident(sb, i);
        chk(okb && a_kept && b_old_gone && pool->canon_slots_live() == pose_cap,
            "T-PIN cross-layer: layer 1's strip at pose_cap takes only unpinned tiles, never layer 0's verified tiles");
        const uint64_t fail0 = pool->stats().canon_commit_fail;
        bool a_kept2 = !commit(sb, 2u * nb);
        for (uint32_t i = 0; i < na; ++i) a_kept2 = a_kept2 && resident(sa, i);
        for (uint32_t i = nb; i < 2u * nb; ++i) a_kept2 = a_kept2 && resident(sb, i);
        chk(a_kept2 && pool->stats().canon_commit_fail == fail0 + 1u,
            "T-PIN intra-paint: with every tile pinned the next commit is refused (paint goes Stock), no verified tile is evicted");
        // Post-strip: the engine render of the same paint advances the frame; its Cel uploads never take a pinned tile.
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        const uint32_t cel_ok = fill_cels(0xB0D00000ULL, cel_floor + 4u);
        bool all_kept = pool->canon_slots_live() == pose_cap;
        for (uint32_t i = 0; i < na; ++i) all_kept = all_kept && resident(sa, i);
        for (uint32_t i = nb; i < 2u * nb; ++i) all_kept = all_kept && resident(sb, i);
        char msg[200];
        std::snprintf(msg, sizeof(msg), "T-PIN post-strip: Cel uploads (%u of %u placed) never evict a pinned canonical tile (no transparent hole)",
                      cel_ok, cel_floor + 4u);
        chk(cel_ok == cel_floor && all_kept, msg);
        pool->begin_canon_paint(); // next paint: the previous pins are released
        chk(fill_cels(0xB0E00000ULL, 1u) == 1u && pool->canon_slots_live() == pose_cap - 1u,
            "T-PIN next paint: pins released, the same Cel upload may take an untouched canonical tile again");
        group("T-PIN per-paint pinning (pool)", f0);
    }

    // ======================= T-PIN driver: wiring through CanonDriver + engine render, and a jump pan at a tight cap =======================
    {
        const int f0 = fails;
        {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 180ULL, test_budget(160), test_vram());
            Rig rg; rg.init(eng, 1000, 700, 0u); rg.cfg.subpixel = false;
            NullSrc ns;
            gp::PagePool& pool = eng.debug_pool();
            auto visible_pinned = [&](uint32_t& n, uint32_t& p) {
                n = p = 0u;
                std::vector<gp::TileXY> tmp;
                const gp::SurfaceDesc& cd = *rg.tbl.get(rg.ref.canon);
                (void)gp::canon_collect_missing(rg.ref, rg.win, [&](gp::TileXY t, gp::CanonCover& c) noexcept {
                    if (!pool.canon_cover(cd, gp::Lod{ rg.lod }, t, c)) return false;
                    ++n;
                    p += pool.debug_canon_tile_pinned(cd, gp::Lod{ rg.lod }, t) ? 1u : 0u;
                    return true;
                }, tmp);
            };
            bool ok = true;
            for (int f = 0; f < 6 && ok; ++f) {
                rg.build(7.0 * f, 0.0);
                const uint64_t e0 = pool.canon_pin_epoch();
                const gp::CanonFrameResult r = rg.paint();
                uint32_t n = 0u, p = 0u;
                visible_pinned(n, p);
                ok = ok && r != gp::CanonFrameResult::Stock && r != gp::CanonFrameResult::Faulted && pool.canon_pin_epoch() == e0 + 1u && n > 0u && p == n;
                std::vector<uint32_t> out; int32_t w = 0, h = 0;
                ok = ok && rg.render(ns, out, w, h) && frame_matches_lattice(rg, out, w, h);
                visible_pinned(n, p);
                ok = ok && n > 0u && p == n;
            }
            chk(ok, "T-PIN driver: one pin epoch per paint; every visible canonical tile stays pinned through the engine render");
            eng.release_all();
        }
        {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 181ULL, test_budget(104), test_vram());
            // The canonical cap (pose 28% -> canon 14%: 35 slots) holds the previous frame's tiles (still touched until the next render, ~15) plus this
            // frame's (~15), but not the union of the five regions (~51): every jump evicts, and only unpinned tiles may go.
            eng.debug_pool().set_pose_limits(28u, 64u);
            Rig rg; rg.init(eng, 1000, 700, 0u); rg.cfg.subpixel = false;
            NullSrc ns;
            const double jumps[5] = { 0.0, 640.0, -640.0, 1280.0, -1280.0 };
            uint64_t stock = 0u;
            bool exact = true;
            for (int f = 0; f < 25 && exact; ++f) {
                rg.build(jumps[f % 5] + ((f / 5) & 1 ? 3.0 : 0.0), 0.0);
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) { ++stock; continue; }
                std::vector<uint32_t> out; int32_t w = 0, h = 0;
                if (!rg.render(ns, out, w, h) || !frame_matches_lattice(rg, out, w, h)) exact = false;
            }
            char msg[220];
            std::snprintf(msg, sizeof(msg), "T-PIN jump pan at a tight cap (%u slots, %llu evicted): stock == 0 (%llu), commit_fail == 0 (%llu), every frame bit-identical",
                          eng.debug_pool().pose_cap_slots(), static_cast<unsigned long long>(eng.pool_stats().color_pages_evicted),
                          static_cast<unsigned long long>(stock), static_cast<unsigned long long>(eng.canon_commit_fail()));
            chk(stock == 0u && exact && eng.canon_commit_fail() == 0u && rg.st.frames_stock == 0u && eng.pool_stats().color_pages_evicted > 0u, msg);
            eng.release_all();
        }
        group("T-PIN per-paint pinning (driver, WARP)", f0);
    }

    // ======================= T-CAMSEAM: textured probe tile, waits instead of tries, seam missing =======================
    {
        const int f0 = fails;
        {   // Center-textured film, flat corners; the first canonical frame is already fractional (nothing clean yet).
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 190ULL, test_budget(160), test_vram());
            Rig rg; rg.init(eng, 1000, 700, 0u); rg.film.kind = 3; rg.cfg.subpixel = false; rg.cfg.snap = true;
            NullSrc ns;
            rg.build(100.37, 50.0);
            const gp::CanonFrameResult r0 = rg.paint();
            const gp::CanonLayerState* ls = rg.drv.find(rg.real_key);
            // Post-render self-test: the first fractional paint renders + commits its strips first, so clean textured
            // tiles exist and the probe runs on this very paint (no 64-paint wait at LOD 0).
            chk(r0 == gp::CanonFrameResult::Strip && ls && ls->cal.state == gp::CanonSnapState::Honored && ls->cal.waits == 0u &&
                ls->cal.tries == 0u && rg.st.probes == 1u && rg.st.probe_waits == 0u && rg.st.probe_post == 1u,
                "T-CAMSEAM first fractional paint: post-render probe on a clean textured tile -> Honored, no waits, no tries");
            const uint64_t renders0 = rg.csp.renders;
            rg.build(103.74, 50.0);
            const gp::CanonFrameResult r1 = rg.paint();
            ls = rg.drv.find(rg.real_key);
            const gp::TileXY pt = rg.drv.debug_last_probe_tile();
            std::vector<uint32_t> tile(65536u);
            bool flat_corner = false;
            {
                MockCsp m2 = rg.csp; m2.invalidate_everything();
                uint32_t calls = 0u;
                (void)m2.render_rect(rg.ref, gp::CanonTileRect{ 0, 0, 1, 1 }, false, 0.0, 0.0, calls);
                bool opq = false;
                flat_corner = m2.read_tile(rg.ref, gp::TileXY{ 0, 0 }, tile.data(), opq) && !gp::canon_has_texture_energy(tile.data());
            }
            char msg[220];
            std::snprintf(msg, sizeof(msg), "T-CAMSEAM textured tile (%d,%d) probed once: Honored, tries 0; flat (0,0) never probed; no second probe",
                          pt.x, pt.y);
            chk(r1 != gp::CanonFrameResult::Stock && ls && ls->cal.state == gp::CanonSnapState::Honored && ls->cal.tries == 0u &&
                rg.st.probes == 1u && !(pt.x == 0 && pt.y == 0) && flat_corner && rg.csp.renders >= renders0, msg);
            bool exact = true;
            for (int f = 2; f < 8 && exact; ++f) {
                rg.build(100.37 + 3.37 * f, 50.0);
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted || !rg.ref.phase_locked) { exact = false; break; }
                std::vector<uint32_t> out; int32_t w = 0, h = 0;
                if (!rg.render(ns, out, w, h) || !frame_matches_lattice(rg, out, w, h)) exact = false;
            }
            chk(exact, "T-CAMSEAM phase-locked frames after the textured-tile calibration are bit-identical to F(X - d)");
            eng.release_all();
        }
        {   // Entirely flat film: the self-test never burns tries or renders; Unsupported after kCanonSnapMaxWaits paints.
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 191ULL, test_budget(128), test_vram());
            Rig rg; rg.init(eng, 300, 300, 0u); rg.film.kind = 4; rg.cfg.subpixel = false; rg.cfg.snap = true;
            uint64_t stock = 0u;
            for (int f = 0; f < 70; ++f) {
                rg.build(10.37 + 1.37 * f, 5.0);
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) ++stock;
            }
            const gp::CanonLayerState* ls = rg.drv.find(rg.real_key);
            char fmsg[240];
            std::snprintf(fmsg, sizeof(fmsg), "T-CAMSEAM all-flat film: Unsupported after the wait cap with 0 probe renders and 0 tries, no Stock frame "
                          "(state %u tries %u probes %llu waits %llu stock %llu hit %llu strip %llu)",
                          ls ? static_cast<unsigned>(ls->cal.state) : 99u, ls ? ls->cal.tries : 99u,
                          static_cast<unsigned long long>(rg.st.probes), static_cast<unsigned long long>(rg.st.probe_waits),
                          static_cast<unsigned long long>(stock), static_cast<unsigned long long>(rg.st.frames_hit),
                          static_cast<unsigned long long>(rg.st.frames_strip));
            chk(ls && ls->cal.state == gp::CanonSnapState::Unsupported && ls->cal.tries == 0u && rg.st.probes == 0u &&
                rg.st.probe_waits >= gp::kCanonSnapMaxWaits && stock == 0u, fmsg);
            eng.release_all();
        }
        {   // Camera seam missing (hook not installed / render_id != 0): out_calls 0 -> Unsupported -> phase classes.
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 192ULL, test_budget(160), test_vram());
            Rig rg; rg.init(eng, 700, 500, 0u); rg.film.kind = 2; rg.cfg.subpixel = false; rg.cfg.snap = true;
            rg.csp.cam_seam = false;
            uint64_t stock = 0u;
            for (int f = 0; f < 12; ++f) {
                rg.build(40.0 + 3.37 * f, 30.0);
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) ++stock;
            }
            chk(rg.drv.snap_state(rg.real_key) == gp::CanonSnapState::Unsupported && rg.st.probes == 1u && stock == 0u && !rg.ref.phase_locked,
                "T-CAMSEAM no camera shift (cam_hits 0): self-test Unsupported on its first probe, phase classes, no Stock frame");
            eng.release_all();
        }
        group("T-CAMSEAM probe tile + seam fallback (WARP)", f0);
    }

    // ======================= T-APRON: aprons only for phase-locked spaces (Bug C) =======================
    {
        const int f0 = fails;
        auto run = [&](bool snap, bool subpixel, uint64_t& rects, uint64_t& stock) {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 200ULL, test_budget(200), test_vram());
            Rig rg; rg.init(eng, 700, 500, 0u); rg.film.kind = 2; rg.cfg.subpixel = subpixel; rg.cfg.snap = snap;
            stock = 0u;
            for (int f = 0; f < 10; ++f) {
                rg.build(40.37 + 3.37 * f, 30.2 + 1.6 * f); // never an exact frame
                const gp::CanonFrameResult r = rg.paint();
                if (r == gp::CanonFrameResult::Stock || r == gp::CanonFrameResult::Faulted) ++stock;
            }
            rects = eng.pool_stats().canon_rects_committed;
            eng.release_all();
        };
        uint64_t a = 0u, b = 0u, c = 0u, d = 0u, sa = 0u, sb = 0u, sc = 0u, sd = 0u;
        run(false, true, a, sa);
        run(false, false, b, sb);
        run(true, true, c, sc);
        run(true, false, d, sd);
        char msg[220];
        std::snprintf(msg, sizeof(msg), "T-APRON phase classes: sub-pixel on commits no apron (%llu == %llu rects); phase-locked does (%llu > %llu)",
                      static_cast<unsigned long long>(a), static_cast<unsigned long long>(b),
                      static_cast<unsigned long long>(c), static_cast<unsigned long long>(d));
        chk(a == b && c > d && sa + sb + sc + sd == 0u, msg);
        group("T-APRON aprons only when phase-locked (WARP)", f0);
    }

    // ======================= T-AUDIT: overlap audit thins out once warm (audit_every 1) =======================
    {
        const int f0 = fails;
        auto run = [&](uint32_t every, gp::CanonStats& out) {
            gp::GpuPlaybackEngine eng;
            eng.init(dev, dctx, 210ULL, test_budget(160), test_vram());
            Rig rg; rg.init(eng, 1000, 700, 0u); rg.cfg.subpixel = false; rg.cfg.audit_every = every;
            for (int f = 0; f < 40; ++f) { rg.build(3.0 * f, 0.0); (void)rg.paint(); }
            out = rg.st;
            eng.release_all();
        };
        gp::CanonStats s1{}, s0{};
        run(1u, s1);
        run(0u, s0);
        char msg[200];
        std::snprintf(msg, sizeof(msg), "T-AUDIT audit_every 1: %llu audits ok, %llu strips skipped once warm, 0 bad",
                      static_cast<unsigned long long>(s1.audit_ok), static_cast<unsigned long long>(s1.audit_skipped));
        chk(s1.audit_ok >= gp::kCanonAuditWarmStreak && s1.audit_skipped > 0u && s1.audit_bad == 0u && s1.frames_stock == 0u, msg);
        chk(s0.audit_ok == 0u && s0.audit_bad == 0u && s0.audit_skipped == 0u, "T-AUDIT audit_every 0: no overlap audit (sentinel only)");
        group("T-AUDIT overlap audit throttle (WARP)", f0);
    }

    // ======================= Z1 - Z10: pose hygiene =======================
    {
        const int f0 = fails;
        auto pool = std::make_unique<gp::PagePool>();
        pool->bind_device(dev, dctx, nullptr, 72ULL << 20);
        gp::SurfaceTable tbl; CelSrc cs;
        uint64_t frame = 1ULL;
        pool->begin_frame(&tbl, &cs, frame);
        std::vector<gp::SurfaceDesc> poses;
        for (int p = 0; p < 3; ++p) poses.push_back(pose_sd(0x51000ULL + p, 0xA00ULL + p, 8, 8));
        const auto px = tex_tile(5u);
        for (const auto& sd : poses)
            for (int i = 0; i < 16; ++i)
                pool->commit_pose_color_tile(sd, gp::Lod{ 0u }, gp::TileXY{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) }, meta_of(px), px.data(), gp::ContentKey{ 1u, 2u }, true);
        const gp::SurfaceDesc cel = cel_sd(0xCE10000ULL, 16, 16);
        for (int i = 0; i < 80; ++i) {
            const gp::TileXY t{ static_cast<int16_t>(i % 16), static_cast<int16_t>(i / 16) };
            gp::TileReadMeta m = meta_of(px); m.id = cel_id(cel, t);
            pool->commit_color_tile(cel, gp::Lod{ 0u }, t, m, px.data());
        }
        chk(pool->pose_slots_live() == 48u && pool->cel_slots_live() == 80u && poses_whole(*pool, poses, 16), "Z1 setup: 3 whole poses + 80 cels");
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        const gp::SurfaceDesc cel2 = cel_sd(0xCE20000ULL, 16, 16);
        bool whole_always = true;
        for (int i = 0; i < 96; ++i) {
            const gp::TileXY t{ static_cast<int16_t>(i % 16), static_cast<int16_t>(i / 16) };
            gp::TileReadMeta m = meta_of(px); m.id = cel_id(cel2, t);
            pool->commit_color_tile(cel2, gp::Lod{ 0u }, t, m, px.data());
            whole_always = whole_always && poses_whole(*pool, poses, 16);
        }
        chk(whole_always, "Z1 a same-frame cel burst never takes a single pose slot (debug_pose_dir_consistent after every upload)");
        chk(pool->poses_live() == 2u && pool->pose_slots_live() == 32u && pool->stats().pose_orphans == 0u,
            "Z1 when the floor allows, one whole LRU pose leaves (48 -> 32 = pose floor)");
        group("Z1 cel uploads vs whole poses", f0);

        // Z2: pose commit at pose_cap
        const int f1 = fails;
        pool->purge_poses();
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        const gp::SurfaceDesc pa = pose_sd(0x52000ULL, 0xB01ULL, 8, 8), pb = pose_sd(0x52001ULL, 0xB02ULL, 8, 8), pc = pose_sd(0x52002ULL, 0xB03ULL, 8, 8);
        pool->set_pose_limits(50u, 64u); // cap 64
        for (int i = 0; i < 32; ++i) {
            const gp::TileXY t{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) };
            pool->commit_pose_color_tile(pa, gp::Lod{ 0u }, t, meta_of(px), px.data(), gp::ContentKey{ 3u, 4u }, true);
        }
        ++frame; pool->begin_frame(&tbl, &cs, frame); // pb is touched after pa: pa is the LRU pose
        for (int i = 0; i < 32; ++i) {
            const gp::TileXY t{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) };
            pool->commit_pose_color_tile(pb, gp::Lod{ 0u }, t, meta_of(px), px.data(), gp::ContentKey{ 3u, 4u }, true);
        }
        ++frame; pool->begin_frame(&tbl, &cs, frame);
        const uint32_t slots0 = pool->pose_slots_live();
        const size_t poses0 = pool->poses_live();
        chk(!pool->commit_pose_color_tile(pc, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }, meta_of(px), px.data(), gp::ContentKey{ 5u, 6u }, false) &&
            pool->pose_slots_live() == slots0 && pool->poses_live() == poses0 && !pool->pose_known(pc.page_key()) && pool->debug_pose_dir_consistent(),
            "Z2 at pose_cap, eviction not allowed: refused with nothing changed");
        chk(pool->commit_pose_color_tile(pc, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }, meta_of(px), px.data(), gp::ContentKey{ 5u, 6u }, true) &&
            !pool->pose_known(pa.page_key()) && pool->pose_known(pb.page_key()) && pool->pose_slots_of(pb.page_key()) == 32u &&
            pool->debug_pose_dir_consistent(), "Z2 at pose_cap, eviction allowed: the whole LRU pose is evicted");
        group("Z2 pose commit at pose_cap", f1);

        // Z3: decide_pose_admit table
        const int f2 = fails;
        auto adm = [](bool known, bool frozen, uint32_t need, uint32_t room, uint32_t ev, uint32_t cap) {
            gp::PoseAdmitIn i{}; i.known = known; i.frozen = frozen; i.need = need; i.free_room = room; i.evictable = ev; i.pose_cap = cap;
            return gp::decide_pose_admit(i);
        };
        chk(adm(true, true, 0, 0, 0, 64) == gp::PoseAdmit::Admit && adm(false, false, 65, 100, 100, 64) == gp::PoseAdmit::Demote &&
            adm(false, true, 10, 10, 0, 64) == gp::PoseAdmit::Admit && adm(false, false, 20, 10, 10, 64) == gp::PoseAdmit::AdmitEvict &&
            adm(false, true, 20, 10, 10, 64) == gp::PoseAdmit::Demote && adm(false, false, 30, 10, 10, 64) == gp::PoseAdmit::Demote,
            "Z3 decide_pose_admit: hit / never fits / fits / evict / frozen / not enough");
        group("Z3 decide_pose_admit", f2);

        // Z4: frozen and full, 48-tile pose: demoted before any pack / hash
        const int f3 = fails;
        {
            auto p4 = std::make_unique<gp::PagePool>();
            p4->bind_device(dev, dctx, nullptr, 72ULL << 20);
            uint64_t fr = 1ULL;
            p4->begin_frame(&tbl, &cs, fr);
            const gp::SurfaceDesc filler = cel_sd(0xF111000ULL, 16, 16);
            for (int i = 0; i < 128; ++i) { // same-frame burst: every slot touched now
                const gp::TileXY t{ static_cast<int16_t>(i % 16), static_cast<int16_t>(i / 16) };
                gp::TileReadMeta m = meta_of(px); m.id = cel_id(filler, t);
                p4->commit_color_tile(filler, gp::Lod{ 0u }, t, m, px.data());
            }
            FakeGrid grid(8, 6, true, 9u);
            struct Lvl { void* pad[13]; const void* off; } lvl{};
            lvl.off = grid.off;
            struct Sp { void* ptr; void* ctrl; } sps[1]{ { &lvl, nullptr } };
            alignas(16) uint8_t mip[0x80]{};
            Sp* beg = sps; Sp* end = sps + 1;
            std::memcpy(mip + 0x68, &beg, sizeof(beg));
            std::memcpy(mip + 0x70, &end, sizeof(end));
            CspSceneReader reader;
            struct AdmCtx { gp::PagePool* p; } actx{ p4.get() };
            CspSceneReader::PoseCtx pc4{};
            pc4.enabled = true;
            pc4.admit = [](void* c, const gp::SurfaceDesc& sd) {
                auto* a = static_cast<AdmCtx*>(c);
                return admit_pose_against(*a->p, sd.page_key(), 48u, /*frozen=*/true);
            };
            pc4.admit_ctx = &actx;
            reader.set_pose_ctx(pc4);
            gp::PoseKeyInputs pin{};
            pin.enabled = true; pin.is_3d = true; pin.always_ensure = true; pin.own_840 = true;
            double f14 = 14.0; std::memcpy(&pin.frame_bits, &f14, 8); pin.frame_valid = true;
            pin.doc_id = 0xD0C0ULL; pin.canvas_w = 2048; pin.canvas_h = 1536; pin.layer_ptr = 0x1000u; pin.layer_ctrl = 0x2000u;
            pin.edit_epoch_3d = 1ULL; pin.pose_salt = 1ULL;
            const uint64_t pack0 = CspTileDataSource::s_dbg_pack_calls.load(), hash0 = CspTileDataSource::s_dbg_hash_calls.load();
            gp::SurfaceTable t4; gp::SurfaceId sid{};
            const bool reg = reader.debug_register_lazy(mip, t4, sid, 0x1000u, 0x2000u, gp::kLazyAlwaysEnsure, &pin);
            const gp::SurfaceDesc* r4 = t4.get(sid);
            chk(reg && r4 && !r4->is_pose_keyed() && r4->pose_key == 0ULL && reader.pose_build_stats().no_room == 1u,
                "Z4 frozen and full: verdict Demote, surface not pose-keyed (kPoseRejNoRoom)");
            chk(CspTileDataSource::s_dbg_pack_calls.load() == pack0 && CspTileDataSource::s_dbg_hash_calls.load() == hash0,
                "Z4 0 pack calls, 0 hash calls");
            chk(gp::demote_pose_decision().reject == gp::kPoseRejNoRoom && gp::demote_pose_decision().pose_key == 0ULL, "Z4 demoted decision shape");
        }
        group("Z4 demote before work", f3);

        // Z5: upload failure on tile 20 of 48 of a new pose
        const int f4 = fails;
        {
            auto p5 = std::make_unique<gp::PagePool>();
            p5->bind_device(dev, dctx, nullptr, 72ULL << 20);
            p5->begin_frame(&tbl, &cs, 1ULL);
            p5->set_pose_limits(16u, 64u); // cap 20 slots
            const gp::SurfaceDesc np = pose_sd(0x55000ULL, 0xC05ULL, 8, 6);
            std::vector<gp::TileXY> tiles;
            for (int i = 0; i < 48; ++i) tiles.push_back(gp::TileXY{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) });
            const auto br = p5->commit_pose_batch(np, gp::Lod{ 0u }, tiles.data(), tiles.size(), /*allow_evict=*/false,
                [&](gp::TileXY, const uint32_t*& p, gp::TileReadMeta& m, gp::ContentKey& ck) { p = px.data(); m = meta_of(px); ck = gp::ContentKey{ 9u, 9u }; return true; });
            PoseAdmitMemo memo; memo.begin(5ULL, 1ULL);
            if (br.failed) memo.set(np.page_key(), gp::PoseAdmit::Demote);
            gp::PoseAdmit mv = gp::PoseAdmit::Admit;
            chk(br.failed && br.rolled_back && br.committed == 20u, "Z5 the batch stops at tile 20 of 48");
            chk(!p5->pose_known(np.page_key()) && p5->pose_slots_live() == 0u && p5->stats().pose_rollbacks == 1u && p5->debug_pose_dir_consistent(),
                "Z5 the new pose is absent from the directory and all its slots are free");
            chk(memo.find(np.page_key(), mv) && mv == gp::PoseAdmit::Demote, "Z5 memo Demote for the rest of the frame");
        }
        group("Z5 rollback", f4);

        // Z6: known pose must grow by 12 tiles with no room while frozen
        const int f5 = fails;
        {
            auto p6 = std::make_unique<gp::PagePool>();
            p6->bind_device(dev, dctx, nullptr, 72ULL << 20);
            p6->begin_frame(&tbl, &cs, 1ULL);
            p6->set_pose_limits(16u, 64u);
            const gp::SurfaceDesc kp = pose_sd(0x56000ULL, 0xC06ULL, 8, 8);
            for (int i = 0; i < 20; ++i)
                p6->commit_pose_color_tile(kp, gp::Lod{ 0u }, gp::TileXY{ static_cast<int16_t>(i % 8), static_cast<int16_t>(i / 8) }, meta_of(px), px.data(), gp::ContentKey{ 1u, 1u }, true);
            p6->begin_frame(&tbl, &cs, 2ULL);
            const gp::PoseAdmit v = admit_pose_against(*p6, kp.page_key(), 12u, /*frozen=*/true);
            chk(v == gp::PoseAdmit::Demote && !p6->pose_known(kp.page_key()) && p6->pose_slots_live() == 0u && p6->debug_pose_dir_consistent(),
                "Z6 the known pose is evicted whole and demoted");
        }
        group("Z6 known pose cannot grow", f5);

        // Z7: 300 frames of a loop three times the capacity
        const int f6 = fails;
        {
            auto p7 = std::make_unique<gp::PagePool>();
            p7->bind_device(dev, dctx, nullptr, 72ULL << 20);
            p7->set_pose_limits(50u, 64u); // cap 64 = 8 poses of 8 tiles
            std::vector<gp::SurfaceDesc> loop;
            for (int p = 0; p < 24; ++p) loop.push_back(pose_sd(0x57000ULL, 0xD000ULL + p, 8, 1));
            gp::PoseAdmission admission{};
            bool invariant = true, no_foreign = true;
            uint32_t hits_loop[13]{};
            std::vector<gp::TileXY> tiles;
            for (int i = 0; i < 8; ++i) tiles.push_back(gp::TileXY{ static_cast<int16_t>(i), 0 });
            for (int f = 0; f < 300; ++f) {
                p7->begin_frame(&tbl, &cs, 10ULL + static_cast<uint64_t>(f));
                const gp::SurfaceDesc& sd = loop[static_cast<size_t>(f % 24)];
                uint32_t need = 0;
                for (const auto& t : tiles) need += p7->pose_color_resident(sd, gp::Lod{ 0u }, t) ? 0u : 1u;
                const uint64_t ev0 = p7->stats().pose_evictions;
                const gp::PoseAdmit v = admit_pose_against(*p7, sd.page_key(), need, admission.frozen);
                bool hit = (need == 0u);
                if (v != gp::PoseAdmit::Demote && need > 0u) {
                    if (p7->pose_reserve(sd.page_key(), need, v == gp::PoseAdmit::AdmitEvict)) {
                        const auto br = p7->commit_pose_batch(sd, gp::Lod{ 0u }, tiles.data(), tiles.size(), !admission.frozen,
                            [&](gp::TileXY, const uint32_t*& p, gp::TileReadMeta& m, gp::ContentKey& ck) { p = px.data(); m = meta_of(px); ck = gp::ContentKey{ 7u, 7u }; return true; });
                        if (!br.failed) {
                            for (const auto& t : tiles) no_foreign = no_foreign && p7->pose_color_resident(sd, gp::Lod{ 0u }, t);
                        }
                    }
                }
                if (hit) ++hits_loop[f / 24];
                gp::pose_admission_note(admission, hit, static_cast<uint32_t>(p7->stats().pose_evictions - ev0), static_cast<uint32_t>(p7->poses_live()));
                invariant = invariant && p7->debug_pose_dir_consistent() && p7->poses_live() * 8u == p7->pose_slots_live();
            }
            chk(invariant, "Z7 poses_live * tiles == pose_slots_live at every frame (debug_pose_dir_consistent)");
            chk(admission.frozen && hits_loop[10] == 8u && hits_loop[11] == 8u, "Z7 frozen: the 8 poses that fit hit on every replay");
            chk(no_foreign, "Z7 a pose-keyed frame is always fully resident (never another frame's pose)");
        }
        group("Z7 loop three times the capacity", f6);

        // Z8: admit memo
        const int f7 = fails;
        {
            PoseAdmitMemo memo;
            memo.begin(40ULL, 3ULL);
            int calls = 0;
            gp::PoseAdmit next = gp::PoseAdmit::Demote;
            auto decide = [&]() { ++calls; return next; };
            const gp::PoseAdmit pre = memo.get(0xABCULL, true, decide);  // pre-plan build
            next = gp::PoseAdmit::Admit;                                   // pool state changed in between
            const gp::PoseAdmit b1 = memo.get(0xABCULL, true, decide);   // paint build 1
            const gp::PoseAdmit b2 = memo.get(0xABCULL, true, decide);   // paint build 2 (after EnsureRendered)
            chk(pre == gp::PoseAdmit::Demote && b1 == pre && b2 == pre && calls == 1, "Z8 pre-plan build and both paint builds agree (key_drift 0)");
            chk(memo.get(0xDEFULL, false, decide) == gp::PoseAdmit::Admit && memo.size() == 1u, "Z8 a busy pool is never memoized");
            memo.begin(41ULL, 3ULL);
            chk(memo.get(0xABCULL, true, decide) == gp::PoseAdmit::Admit && calls == 2, "Z8 a new content generation decides again");
        }
        group("Z8 admit memo", f7);

        // Z9: one salt bump per apply_pose_config_ui
        const int f8 = fails;
        {
            PoseConfigState stc{};
            PoseConfigStep s1 = pose_config_transition(stc, true, true, 5ULL, 9ULL);
            chk(s1.bump && !s1.purge, "Z9 enable with the first device and document: one bump (the enable)");
            PoseConfigStep s2 = pose_config_transition(stc, true, true, 5ULL, 9ULL);
            chk(!s2.bump, "Z9 nothing changed: no bump");
            PoseConfigStep s3 = pose_config_transition(stc, false, true, 6ULL, 10ULL);
            chk(s3.bump && s3.purge, "Z9 enable toggle + device change + document change in one call: one bump (salt +1)");
            PoseConfigState fresh{}; fresh.applied = true;
            PoseConfigStep s4 = pose_config_transition(fresh, true, true, 5ULL, 9ULL);
            chk(!s4.bump, "Z9 first device and first document: salt +0");
        }
        group("Z9 salt bumps", f8);

        // Z10: idle reclaim under pressure
        const int f9 = fails;
        {
            const uint64_t t_mild = idle_reclaim_timeout_ms(true, false, 45000ULL, 20000ULL);
            chk(t_mild == 20000ULL && 6000ULL < t_mild && 21000ULL >= t_mild, "Z10 default: 6 s not released, 21 s released");
            chk(idle_reclaim_timeout_ms(true, true, 45000ULL, 20000ULL) == 5000ULL, "Z10 critical pressure keeps 5 s");
            chk(idle_reclaim_timeout_ms(true, false, 45000ULL, 1000ULL) == 5000ULL && idle_reclaim_timeout_ms(true, false, 90000ULL, 99999ULL) == 60000ULL,
                "Z10 range 5000..60000");
            GpuPlaybackController ctrl;
            ctrl.configure_pose3d(true, 50, 2048, 0, true, true, true, 4, 1, 2, 30000);
            chk(ctrl.idle_pressure_ms() == 30000u, "Z10 gpu_playback_idle_pressure_ms reaches the renderer");
            ctrl.configure_pose3d(true, 50, 2048, 0, true, true, true, 4, 1, 2, 999);
            chk(ctrl.idle_pressure_ms() == 5000u, "Z10 renderer clamps the pressure timeout");
        }
        group("Z10 idle reclaim", f9);
    }

    // ======================= D1 - D4: duplicate paints =======================
    {
        const int f0 = fails;
        CspTileDataSource ts;
        ts.bind(&fake_lock, &fake_unlock, nullptr);
        FakeGrid grid(2, 2, true, 3u);
        const gp::SurfaceDesc sd = pose_sd(0x0D100000ULL, 0x77ULL, 2, 2, grid.off);
        gp::SurfaceTable tbl;
        const gp::SurfaceId sid = tbl.upsert(sd);
        gp::FrameScene sc{};
        sc.canvas_w = 512; sc.canvas_h = 512;
        gp::LayerState ls{}; ls.layer_id = 1; ls.kind = gp::NodeKind::Raster; ls.opacity = 256u; ls.color = sid;
        sc.layers.push_back(ls);
        gp::LazyLayerRef lz{}; lz.layer_ptr = 0x10000u; lz.layer_ctrl = 0x20000u; lz.color = sid; lz.flags = sd.lazy_flags;
        sc.lazy.push_back(lz);
        const gp::ViewWindow win{ gp::Lod{ 0u }, 512, 512, gp::TileXY{ 0, 0 }, gp::TileXY{ 2, 2 } };
        ts.begin_mat_frame(50ULL, 1ULL);
        chk(ts.tile_state(sd, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }) == gp::TileState::Stale, "D1 not ensured: Stale");
        ts.mark_ensured(sd.stable_key, 0u, 0, 0, 2, 2);
        std::vector<gp::MaterializeReq> reqs;
        gp::collect_lazy_reqs(sc, tbl, win, ts, reqs);
        chk(ts.tile_state(sd, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }) == gp::TileState::Ready && reqs.empty(),
            "D1 not resident, ensured and clean: Ready, collect_lazy_reqs empty");
        grid.set_clean(1, 1, false);
        chk(ts.tile_state(sd, gp::Lod{ 0u }, gp::TileXY{ 1, 1 }) == gp::TileState::Stale, "D1 ensured but not clean: Stale");
        grid.set_clean(1, 1, true);
        ts.begin_mat_frame(51ULL, 1ULL);
        chk(ts.tile_state(sd, gp::Lod{ 0u }, gp::TileXY{ 0, 0 }) == gp::TileState::Stale, "D1 a new generation gives Stale");
        group("D1 tile_state I-ENSURE-ONCE", f0);

        // D2: duplicate paint after a rollback
        const int f1 = fails;
        {
            gp::GpuPlaybackEngine eng;
            chk(eng.init(dev, dctx, 201ULL, test_budget(128), test_vram()), "D2 engine init");
            ts.begin_mat_frame(60ULL, 1ULL);
            ts.mark_ensured(sd.stable_key, 0u, 0, 0, 2, 2); // paint 1 rendered the tiles; its commit rolled back
            uint64_t sandbox_calls = 0;
            gp::collect_lazy_reqs(sc, tbl, win, ts, reqs);
            sandbox_calls += reqs.empty() ? 0u : 1u;
            int32_t bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
            auto res = [&](const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t) noexcept { return eng.pose_color_resident(s, l, t); };
            const bool any = collect_recommit_tiles(sd, win, ts, res, bx0, by0, bx1, by1);
            std::vector<gp::TileXY> tiles;
            for (int32_t y = by0; any && y < by1; ++y) for (int32_t x = bx0; x < bx1; ++x) tiles.push_back(gp::TileXY{ static_cast<int16_t>(x), static_cast<int16_t>(y) });
            std::vector<uint32_t> buf(65536u);
            const auto br = eng.commit_pose_batch(sd, gp::Lod{ 0u }, tiles.data(), tiles.size(), true,
                [&](gp::TileXY t, const uint32_t*& p, gp::TileReadMeta& m, gp::ContentKey& ck) {
                    p = buf.data();
                    return ts.read_pose_tile_after_ensure(sd, gp::Lod{ 0u }, t, buf.data(), m, ck);
                });
            ts.bind_pose_probe([](void* x, const gp::SurfaceDesc& s, gp::Lod l, gp::TileXY t) {
                return static_cast<gp::GpuPlaybackEngine*>(x)->pose_color_resident(s, l, t);
            }, &eng);
            gp::CompileOptions opt{ true, true, true, false };
            auto seq = [](size_t n, auto&& fn) { for (size_t i = 0; i < n; ++i) fn(i); };
            const gp::FrameResult fr = eng.render(sc, tbl, win, ts, 500u, opt, false, seq);
            chk(sandbox_calls == 0u, "D2 duplicate paint: 0 sandbox calls");
            chk(any && br.committed == 4u && !br.failed, "D2 the ensured tiles are re-committed from CSP's clean tiles");
            chk(fr.ok && fr.exact, "D2 the frame is exact");
            ts.bind_pose_probe(nullptr, nullptr);
            eng.release_all();
        }
        group("D2 duplicate paint after a rollback", f1);

        // D3: last_rendered_final_ conditions
        const int f2 = fails;
        chk(compute_last_rendered_final(false, false, 0u, 0u, 3u, true), "D3 all conditions hold -> final");
        chk(!compute_last_rendered_final(true, false, 0u, 0u, 3u, true) && !compute_last_rendered_final(false, true, 0u, 0u, 3u, true) &&
            !compute_last_rendered_final(false, false, 1u, 0u, 3u, true) && !compute_last_rendered_final(false, false, 0u, 1u, 3u, true) &&
            !compute_last_rendered_final(false, false, 0u, 0u, gp::kMaxMatReqs, true) && !compute_last_rendered_final(false, false, 0u, 0u, 3u, false),
            "D3 one condition false at a time -> not final");
        chk(can_reuse_inexact_frame_for_pan(false, false, false, true) && !can_reuse_inexact_frame_for_pan(false, false, true, false),
            "D3 reuse only when final (bit 6 set otherwise)");
        group("D3 last_rendered_final_", f2);

        // D4: two paints per frame over 100 frames with a demoted pose
        const int f3 = fails;
        {
            const gp::SurfaceDesc dem = pose_sd(0x0D400000ULL, 0ULL, 2, 2, grid.off); // demoted: plain always-ensure lazy
            gp::SurfaceTable t4; const gp::SurfaceId s4 = t4.upsert(dem);
            gp::FrameScene sc4 = sc; sc4.layers[0].color = s4; sc4.lazy[0].color = s4; sc4.lazy[0].flags = dem.lazy_flags;
            uint64_t calls = 0;
            for (int f = 0; f < 100; ++f) {
                ts.begin_mat_frame(1000ULL + static_cast<uint64_t>(f), 1ULL);
                for (int paint = 0; paint < 2; ++paint) {
                    gp::collect_lazy_reqs(sc4, t4, win, ts, reqs);
                    if (!reqs.empty()) { ++calls; ts.mark_ensured(dem.stable_key, 0u, 0, 0, 2, 2); }
                }
            }
            chk(!dem.is_pose_keyed() && calls == 100u, "D4 sandbox calls equal the frame count, not twice it");
        }
        group("D4 duplicate paints with a demoted pose", f3);
    }

    // ======================= Settings: TurboConfigExt tail, defaults, INI round-trip, clamps =======================
    {
        const int f0 = fails;
        static_assert(offsetof(TurboConfigExt, exp_gpu_playback_canon3d) == 860u, "exp_gpu_playback_canon3d offset");
        static_assert(offsetof(TurboConfigExt, gpu_playback_idle_pressure_ms) == 884u, "gpu_playback_idle_pressure_ms offset");
        static_assert(sizeof(TurboConfigExt) == 920u, "TurboConfigExt size");
        TurboConfigExt def{};
        chk(def.exp_gpu_playback_canon3d == 1 && def.gpu_playback_canon3d_subpixel == 1 && def.gpu_playback_canon3d_snap == 1 &&
            def.gpu_playback_canon3d_phase_div == 4 && def.gpu_playback_canon3d_audit_every == 1 && def.gpu_playback_canon3d_audit_lsb == 2 &&
            def.gpu_playback_idle_pressure_ms == 20000, "S defaults: experimental ON, subpixel 1, snap 1, Q 4, audit 1 / 2 LSB, 20 s");
        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring ini = std::wstring(tmp_dir) + L"csp_turbo_canon3d_test.ini";
        TurboConfig cfg{};
        TurboConfigExt e{};
        e.exp_gpu_playback_canon3d = 0; e.gpu_playback_canon3d_subpixel = 0; e.gpu_playback_canon3d_snap = 0;
        e.gpu_playback_canon3d_phase_div = 3; e.gpu_playback_canon3d_audit_every = 9; e.gpu_playback_canon3d_audit_lsb = 5;
        e.gpu_playback_idle_pressure_ms = 33000;
        save_config_to_ini(cfg, ini.c_str(), &e);
        const TurboConfigExt rt = load_config_ext(ini.c_str());
        chk(rt.exp_gpu_playback_canon3d == 0 && rt.gpu_playback_canon3d_subpixel == 0 && rt.gpu_playback_canon3d_snap == 0 &&
            rt.gpu_playback_canon3d_phase_div == 3 && rt.gpu_playback_canon3d_audit_every == 9 && rt.gpu_playback_canon3d_audit_lsb == 5 &&
            rt.gpu_playback_idle_pressure_ms == 33000, "S INI round-trip of the 7 canonical keys");
        WritePrivateProfileStringW(L"csp_turbo", L"gpu_playback_canon3d_phase_div", L"99", ini.c_str());
        WritePrivateProfileStringW(L"csp_turbo", L"gpu_playback_canon3d_audit_every", L"-3", ini.c_str());
        WritePrivateProfileStringW(L"csp_turbo", L"gpu_playback_canon3d_audit_lsb", L"400", ini.c_str());
        WritePrivateProfileStringW(L"csp_turbo", L"gpu_playback_idle_pressure_ms", L"100", ini.c_str());
        const TurboConfigExt cl = load_config_ext(ini.c_str());
        chk(cl.gpu_playback_canon3d_phase_div == 8 && cl.gpu_playback_canon3d_audit_every == 0 && cl.gpu_playback_canon3d_audit_lsb == 16 &&
            cl.gpu_playback_idle_pressure_ms == 5000, "S INI values are clamped (1..8, 0..1000, 0..16, 5000..60000)");
        DeleteFileW(ini.c_str());
        group("S settings", f0);
    }

    dctx->Release();
    dev->Release();
    if (fails == 0) std::printf("  [PASS] E82 canonical 3D: C1-C15, G1-G7, T-*, Z1-Z10, D1-D4 + settings (%d groups)\n", passed_groups);
    return fails;
}
