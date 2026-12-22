#pragma once

#include "gp_blend_kernels.inl"
#include "gp_lower.hpp"
#include "gp_lut.hpp"
#include "gp_homography.hpp"            // PR 4: LayerHomography3x3
#include "../composite_tile_cache.hpp" // LayerAffine2x3, DualHasher128
#include "../pose3d_key.hpp"           // E82 pose cache: canonical_frame_key_from_bits, PoseMix

#include <algorithm>
#include <cstddef>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace csp_turbo::gp {

// ============================================================================
// Core Domain Types (Pure C++, zero D3D11, zero CSP struct offsets)
// ============================================================================

static constexpr uint8_t  kMaxLod       = 7u;   // LOD 0..7 (up to 128x downsample; composite LOD is capped to CSP mip + 1)
static_assert(kMaxLod <= 7u, "kMaxLod > 7 overflows uint16_t TileOp::org_x/org_y and OccPyramid level tables");
static constexpr uint32_t kMaxStack     = 32u;  // VM register stack depth (up to 31 simultaneous isolated/clip scopes)
static constexpr uint32_t kMaxTreeDepth = 64u;  // Max folder tree depth (passthrough + isolated combined)
static constexpr int32_t  kTileSize = 256;

// Fixed-capacity FrameWindow (I-WINDOW): the composite target covers a snapped sub-window of the
// canvas at the composite LOD instead of the whole canvas, so canvases above 8192 px render too.
static constexpr int32_t  kWindowSnapTiles = 4;                            // origin snaps to 1024 px
static constexpr int32_t  kWindowSnapPx    = kWindowSnapTiles * kTileSize; // 1024
static constexpr int32_t  kMaxWindowDim    = 8192;                         // P2-17: clamp, never refuse to arm
static constexpr int32_t  kMaxCanvasDim    = 65535;                        // hard sanity limit (int16 tile coords)
static_assert(kMaxWindowDim % kWindowSnapPx == 0, "window capacity must be a whole number of snap steps");

struct Lod {
    uint8_t k = 0u;
    bool operator==(const Lod& o) const noexcept { return k == o.k; }
    bool operator!=(const Lod& o) const noexcept { return k != o.k; }
};

struct TileXY {
    int16_t x = 0;
    int16_t y = 0;
    bool operator==(const TileXY& o) const noexcept { return x == o.x && y == o.y; }
    bool operator!=(const TileXY& o) const noexcept { return !(*this == o); }
};

struct ContentKey {
    uint64_t lo = 0ULL;
    uint64_t hi = 0ULL;
    bool empty() const noexcept { return lo == 0ULL && hi == 0ULL; }
    bool operator==(const ContentKey& o) const noexcept { return lo == o.lo && hi == o.hi; }
    bool operator!=(const ContentKey& o) const noexcept { return !(*this == o); }
};

struct ContentKeyHash {
    size_t operator()(const ContentKey& k) const noexcept {
        uint64_t h = k.lo ^ (k.hi * 0x9E3779B97F4A7C15ULL);
        h ^= (h >> 33);
        h *= 0xFF51AFD7ED558CCDULL;
        h ^= (h >> 33);
        return static_cast<size_t>(h);
    }
};

struct SurfaceId {
    uint32_t v = 0u; // 0 = none; 1-based index into SurfaceTable
    bool valid() const noexcept { return v != 0u; }
    bool operator==(const SurfaceId& o) const noexcept { return v == o.v; }
    bool operator!=(const SurfaceId& o) const noexcept { return v != o.v; }
};

// Identity of one CSP tile's pixels (same fields Engine 81c validates)
struct TileIdentity {
    const void* te         = nullptr;
    uintptr_t   tb_ptr     = 0u;
    uintptr_t   tb_ctrl    = 0u;
    uint64_t    epoch      = 0ULL;
    uint32_t    format_sig = 0u;
    bool operator==(const TileIdentity& o) const noexcept {
        return te == o.te && tb_ptr == o.tb_ptr && tb_ctrl == o.tb_ctrl &&
               epoch == o.epoch && format_sig == o.format_sig;
    }
    bool operator!=(const TileIdentity& o) const noexcept { return !(*this == o); }
};

// Unified 32-bit GPU PageRef matching gp_shaders_dxbc.hpp bit-for-bit:
//   bits 28..31: PageKind
//   Solid: bits 0..27 = index into the per-dispatch solid-colour palette (I-SOLID-PAL: FramePlan::solid_palette
//          for TileVmCS ops, the engine's resample palette for ResampleCS page tables). A Solid page never
//          carries its colour in a per-op / per-job field, so any number of differently coloured uniform tiles
//          may meet in one 2x2 quad or one resample footprint.
//   bits 24..25: arena index (0..3 for Src)
//   bits  6..17: slice index inside 2048x2048 Texture2DArray (0..4095)
//   bits  3.. 5: tile row inside slice (0..7)
//   bits  0.. 2: tile col inside slice (0..7)
enum class PageKind : uint8_t {
    Transparent = 0u,
    Solid       = 1u,
    Src         = 2u,
    Memo        = 3u,
    Mask        = 4u,
    SolidMask   = 5u,
    PendingMemo = 15u, // Internal planner sentinel resolved to PageKind::Memo in sequential merge pass
};

struct PageRef {
    uint32_t bits = 0u;

    static constexpr PageRef transparent() noexcept { return PageRef{ 0u }; }
    static constexpr PageRef solid(uint32_t idx = 0u) noexcept {
        return PageRef{ (static_cast<uint32_t>(PageKind::Solid) << 28) | (idx & 0x0FFFFFFFu) };
    }
    static constexpr PageRef solid_mask(uint8_t a) noexcept {
        return PageRef{ (static_cast<uint32_t>(PageKind::SolidMask) << 28) | static_cast<uint32_t>(a) };
    }
    static constexpr PageRef make_src(uint32_t arena, uint32_t slice, uint32_t tx, uint32_t ty) noexcept {
        return PageRef{
            (static_cast<uint32_t>(PageKind::Src) << 28) |
            ((arena & 3u) << 24) |
            ((slice & 0xFFFu) << 6) |
            ((ty & 7u) << 3) |
            (tx & 7u)
        };
    }
    static constexpr PageRef make_memo(uint32_t slice, uint32_t tx, uint32_t ty) noexcept {
        return PageRef{
            (static_cast<uint32_t>(PageKind::Memo) << 28) |
            ((slice & 0xFFFu) << 6) |
            ((ty & 7u) << 3) |
            (tx & 7u)
        };
    }
    static constexpr PageRef make_mask(uint32_t slice, uint32_t tx, uint32_t ty) noexcept {
        return PageRef{
            (static_cast<uint32_t>(PageKind::Mask) << 28) |
            ((slice & 0xFFFu) << 6) |
            ((ty & 7u) << 3) |
            (tx & 7u)
        };
    }
    static constexpr PageRef make_pending_memo(uint32_t idx) noexcept {
        return PageRef{ (static_cast<uint32_t>(PageKind::PendingMemo) << 28) | (idx & 0x0FFFFFFFu) };
    }

    constexpr PageKind kind()  const noexcept { return static_cast<PageKind>((bits >> 28) & 0xFu); }
    constexpr uint32_t arena() const noexcept { return (bits >> 24) & 3u; }
    constexpr uint32_t slice() const noexcept { return (bits >> 6) & 0xFFFu; }
    constexpr uint32_t slot_x()const noexcept { return bits & 7u; }
    constexpr uint32_t slot_y()const noexcept { return (bits >> 3) & 7u; }
    constexpr uint32_t pending_idx() const noexcept { return bits & 0x0FFFFFFFu; }
    constexpr uint32_t solid_idx()   const noexcept { return bits & 0x0FFFFFFFu; }
    constexpr uint8_t  solid_alpha() const noexcept { return static_cast<uint8_t>(bits & 0xFFu); }
    constexpr bool     is_transparent() const noexcept { return kind() == PageKind::Transparent; }
    constexpr bool     operator==(const PageRef& o) const noexcept { return bits == o.bits; }
    constexpr bool     operator!=(const PageRef& o) const noexcept { return bits != o.bits; }
};

// I-SOLID-PAL: per-dispatch palette cap (BGRA u32 entries). A FramePlan whose merged palette would exceed it
// is refused like memo exhaustion (memo_exhausted + solid_palette_exhausted), so the engine splits the window
// into smaller sub-windows (each with its own, smaller palette) instead of ever aliasing two colours.
static constexpr uint32_t kMaxSolidPalette = 1u << 16;
static_assert(kMaxSolidPalette <= 0x0FFFFFFFu, "Solid palette index must fit PageRef bits 0..27");

inline bool is_blend_mode_supported(uint32_t csp_mode) noexcept {
    switch (csp_mode) {
#define GP_CASE_SUP(name, id) case id: return true;
        GP_BLEND_MODES(GP_CASE_SUP)
#undef GP_CASE_SUP
        default: return false;
    }
}

// ============================================================================
// GPU Bytecode Structs (Bit-exact mirrors of HLSL StructuredBuffers)
// ============================================================================

// Derived from the single GP_OPCODES(X) table in gp_blend_kernels.inl (shared with HLSL `GP_OP_*`).
enum class OpCode : uint8_t {
#define GP_OP_ENUM(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef) CppName = static_cast<uint8_t>(Id),
    GP_OPCODES(GP_OP_ENUM)
#undef GP_OP_ENUM
};

#define GP_OP_COUNT_ONE(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef) +1u
static constexpr uint32_t kOpCodeCount = 0u GP_OPCODES(GP_OP_COUNT_ONE);
#undef GP_OP_COUNT_ONE

// Ids must be dense 0..kOpCodeCount-1 so every switch over OpCode is total.
#define GP_OP_DENSE(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef)     static_assert(static_cast<uint32_t>(Id) < kOpCodeCount, "GP_OPCODES ids must be dense");
GP_OPCODES(GP_OP_DENSE)
#undef GP_OP_DENSE

// Every source-producing op (Src, PopSrc, Adjust) resets mk1 = mk2 = 255 (I-SRC-RESET).
constexpr bool op_produces_src(OpCode op) noexcept {
    switch (op) {
#define GP_OP_CASE(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef) case OpCode::CppName: return (ProducesSrc) != 0;
        GP_OPCODES(GP_OP_CASE)
#undef GP_OP_CASE
    }
    return false;
}

// I-QUAD0: only ops whose quad[0] carries a PageRef may resolve PageKind::PendingMemo in the merge pass.
constexpr bool op_quad0_is_pageref(OpCode op) noexcept {
    switch (op) {
#define GP_OP_CASE(CppName, HlslName, Id, ProducesSrc, Quad0IsPageRef) case OpCode::CppName: return (Quad0IsPageRef) != 0;
        GP_OPCODES(GP_OP_CASE)
#undef GP_OP_CASE
    }
    return false;
}

static_assert(op_produces_src(OpCode::Src) && op_produces_src(OpCode::PopSrc) && op_produces_src(OpCode::Adjust),
              "I-SRC-RESET: Src/PopSrc/Adjust produce src");
static_assert(!op_quad0_is_pageref(OpCode::Colorize) && !op_quad0_is_pageref(OpCode::Adjust) &&
              !op_quad0_is_pageref(OpCode::Blend) && !op_quad0_is_pageref(OpCode::Store),
              "I-QUAD0: non-page ops never carry PageRef in quad[0]");
static_assert(op_quad0_is_pageref(OpCode::Src) && op_quad0_is_pageref(OpCode::LoadAcc) &&
              op_quad0_is_pageref(OpCode::SaveAcc) && op_quad0_is_pageref(OpCode::SaveSrc),
              "I-QUAD0: memo-bearing ops carry PageRef in quad[0]");

struct TileHdr {
    uint32_t op_begin = 0u;
    uint32_t op_count = 0u;
    uint32_t dst_xy   = 0u; // low 16 = dst_x_px, high 16 = dst_y_px
    uint32_t flags    = 0u; // bit 0 = premultiply output
};
static_assert(sizeof(TileHdr) == 16u, "TileHdr must be 16 bytes");

struct TileOp {
    uint32_t op_blend_flags_shift = 0u;
    uint32_t opacity_rsv          = 0u;
    uint32_t org_xy               = 0u;
    uint32_t solid_bgra           = 0u; // Colorize MainColor only; Solid pages read FramePlan::solid_palette
    uint32_t quad[4]{};

    static TileOp make(OpCode op, uint8_t blend = 0u, uint8_t flags = 0u, uint8_t shift = 0u,
                       uint16_t opacity = 256u, uint16_t org_x = 0u, uint16_t org_y = 0u,
                       uint32_t solid = 0u) noexcept {
        TileOp t{};
        t.op_blend_flags_shift = static_cast<uint32_t>(op)
                               | (static_cast<uint32_t>(blend) << 8)
                               | (static_cast<uint32_t>(flags) << 16)
                               | (static_cast<uint32_t>(shift) << 24);
        t.opacity_rsv = static_cast<uint32_t>(opacity);
        t.org_xy      = static_cast<uint32_t>(org_x) | (static_cast<uint32_t>(org_y) << 16);
        t.solid_bgra  = solid;
        return t;
    }

    OpCode   op()      const noexcept { return static_cast<OpCode>(op_blend_flags_shift & 0xFFu); }
    uint8_t  blend()   const noexcept { return static_cast<uint8_t>((op_blend_flags_shift >> 8) & 0xFFu); }
    uint8_t  flags()   const noexcept { return static_cast<uint8_t>((op_blend_flags_shift >> 16) & 0xFFu); }
    uint8_t  shift()   const noexcept { return static_cast<uint8_t>((op_blend_flags_shift >> 24) & 0xFFu); }
    uint16_t opacity() const noexcept { return static_cast<uint16_t>(opacity_rsv & 0xFFFFu); }
    uint16_t org_x()   const noexcept { return static_cast<uint16_t>(org_xy & 0xFFFFu); }
    uint16_t org_y()   const noexcept { return static_cast<uint16_t>((org_xy >> 16) & 0xFFFFu); }
};
static_assert(sizeof(TileOp) == 32u, "TileOp must be 32 bytes");

struct ResampleJobGpu {
    uint32_t dst_page_ref    = 0u;
    uint32_t page_table_base = 0u;
    int32_t  src_w           = 0;
    int32_t  src_h           = 0;
    int32_t  src_tiles_x     = 0;
    int32_t  src_tiles_y     = 0;
    uint32_t reserved0       = 0u; // was src_solid_bgra: Solid page-table entries index the resample palette (I-SOLID-PAL)
    uint32_t flags           = 0u; // kResampleFlag* (bit 0 = nearest, bit 1 = projective, bit 2 = w negated)
    float    inv_m0          = 1.0f;
    float    inv_m1          = 0.0f;
    float    inv_m2          = 0.0f;
    float    inv_m3          = 0.0f;
    float    inv_m4          = 1.0f;
    float    inv_m5          = 0.0f;
    float    inv_m6          = 0.0f; // PR 4 (was pad0): projective row, 0 for affine jobs
    float    inv_m7          = 0.0f; // PR 4 (was pad1): projective row, 0 for affine jobs
};
static_assert(sizeof(ResampleJobGpu) == 64u, "ResampleJobGpu must be 64 bytes");
static_assert(offsetof(ResampleJobGpu, inv_m6) == 56u && offsetof(ResampleJobGpu, inv_m7) == 60u,
              "PR 4: inv_m6 / inv_m7 reuse the old pad0 / pad1 slots (HLSL ResampleJob layout)");

// ResampleJobGpu::flags (mirrors ResampleCS in compile_gpu_playback_shaders.py).
static constexpr uint32_t kResampleFlagNearest    = 1u << 0;
static constexpr uint32_t kResampleFlagProjective = 1u << 1; // normalized inverse 3x3 homography, inv_m8 == 1
static constexpr uint32_t kResampleFlagWNeg       = 1u << 2; // projective: visible iff -w > kResampleHorizonEps
static constexpr float    kResampleHorizonEps     = 1e-6f;   // sign-corrected w at/below this -> transparent

// CPU reference of ResampleCS for ONE output pixel, in the HLSL float expression order (each product
// rounded separately: no FMA contraction). `fetch(x, y)` returns the straight BGRA source pixel (0 when
// outside / transparent) exactly like fetch_src_xy. Used by T13-2 (WARP GPU vs CPU parity).
inline float resample_keys_w(float f, int i) noexcept {
    const volatile float f2 = f * f;
    const volatile float f3 = f2 * f;
    switch (i) {
        case 0:  return -f3 + 2.0f * f2 - f;
        case 1:  return f3 - 2.0f * f2 + 1.0f;
        case 2:  return -f3 + f2 + f;
        default: return f3 - f2;
    }
}

template <typename FetchFn>
inline uint32_t resample_pixel_ref(const ResampleJobGpu& jb, uint32_t px_x, uint32_t px_y, FetchFn&& fetch) noexcept {
    const float dx = static_cast<float>(px_x) + 0.5f;
    const float dy = static_cast<float>(px_y) + 0.5f;
    const volatile float t0 = jb.inv_m0 * dx, t1 = jb.inv_m1 * dy;
    const volatile float t3 = jb.inv_m3 * dx, t4 = jb.inv_m4 * dy;
    float fx = (t0 + t1) + jb.inv_m2;
    float fy = (t3 + t4) + jb.inv_m5;
    if ((jb.flags & kResampleFlagProjective) != 0u) {
        const volatile float t6 = jb.inv_m6 * dx, t7 = jb.inv_m7 * dy;
        const float w  = (t6 + t7) + 1.0f;
        const float ws = ((jb.flags & kResampleFlagWNeg) != 0u) ? -w : w;
        if (!(ws > kResampleHorizonEps)) return 0x00FFFFFFu; // past the horizon: transparent, never NaN
        fx = fx / w;
        fy = fy / w;
    }
    if ((jb.flags & kResampleFlagNearest) != 0u) {
        const float flx = std::floor(fx), fly = std::floor(fy);
        if (!(std::abs(flx) < 1.0e9f) || !(std::abs(fly) < 1.0e9f)) return 0x00FFFFFFu;
        const uint32_t p = fetch(static_cast<int32_t>(flx), static_cast<int32_t>(fly));
        return ((p >> 24) == 0u) ? 0x00FFFFFFu : p;
    }
    const float sx = fx - 0.5f, sy = fy - 0.5f;
    const float flx = std::floor(sx), fly = std::floor(sy);
    if (!(std::abs(flx) < 1.0e9f) || !(std::abs(fly) < 1.0e9f)) return 0x00FFFFFFu;
    const int32_t ix = static_cast<int32_t>(flx), iy = static_cast<int32_t>(fly);
    if (!(ix + 2 >= 0 && iy + 2 >= 0 && ix - 1 < jb.src_w && iy - 1 < jb.src_h)) return 0x00FFFFFFu;
    float wx[4], wy[4];
    for (int k = 0; k < 4; ++k) { wx[k] = resample_keys_w(sx - flx, k); wy[k] = resample_keys_w(sy - fly, k); }
    float a_sum = 0.0f, b_sum = 0.0f, g_sum = 0.0f, r_sum = 0.0f;
    bool any_nz = false;
    for (int j = 0; j < 4; ++j) {
        for (int i = 0; i < 4; ++i) {
            const uint32_t p = fetch(ix - 1 + i, iy - 1 + j);
            const uint32_t a = (p >> 24) & 0xFFu;
            if (a == 0u) continue;
            any_nz = true;
            const volatile float w  = wy[j] * wx[i];
            const volatile float wa = w * static_cast<float>(a);
            a_sum += wa;
            b_sum += static_cast<float>(p & 0xFFu) * wa;
            g_sum += static_cast<float>((p >> 8) & 0xFFu) * wa;
            r_sum += static_cast<float>((p >> 16) & 0xFFu) * wa;
        }
    }
    if (!(any_nz && a_sum > 0.5f)) return 0x00FFFFFFu;
    const float inv_a = 1.0f / a_sum;
    auto q = [](float v) noexcept { return static_cast<uint32_t>(std::clamp(std::floor(v + 0.5f), 0.0f, 255.0f)); };
    return q(b_sum * inv_a) | (q(g_sum * inv_a) << 8) | (q(r_sum * inv_a) << 16) | (q(a_sum) << 24);
}

// PR 4 (I-KEY-COMPLETE): every float the GPU sees for a resample job, plus its transform-kind flags, is
// folded into the derived memo page key, so a change of inv_m6 / inv_m7 (or projective-ness) can never
// alias a cached affine page.
inline void hash_resample_xform(DualHasher128& h, const ResampleJobGpu& jb) noexcept {
    h.add_u32(0x48504A42u); // 'HPJB'
    h.add_u32(jb.flags & (kResampleFlagNearest | kResampleFlagProjective | kResampleFlagWNeg));
    const float f[8] = { jb.inv_m0, jb.inv_m1, jb.inv_m2, jb.inv_m3, jb.inv_m4, jb.inv_m5, jb.inv_m6, jb.inv_m7 };
    for (float v : f) {
        uint32_t b = 0u;
        std::memcpy(&b, &v, sizeof(b));
        if ((b & 0x7FFFFFFFu) == 0u) b = 0u; // -0 == +0 (optimizer-proof under /O2)
        h.add_u32(b);
    }
}

// ============================================================================
// Scene Graph & Surface Metadata
// ============================================================================

struct TileBitset {
    static constexpr size_t kWords = 16u; // 1024 tiles >= 30x17 = 510 (8K)
    uint64_t w[kWords]{};

    void clear() noexcept { std::memset(w, 0, sizeof(w)); }
    bool test(int32_t idx) const noexcept {
        if (idx < 0 || idx >= static_cast<int32_t>(kWords * 64u)) return false;
        return ((w[idx >> 6] >> (idx & 63)) & 1ULL) != 0ULL;
    }
    void set(int32_t idx) noexcept {
        if (idx >= 0 && idx < static_cast<int32_t>(kWords * 64u)) {
            w[idx >> 6] |= (1ULL << (idx & 63));
        }
    }
    void reset(int32_t idx) noexcept {
        if (idx >= 0 && idx < static_cast<int32_t>(kWords * 64u)) {
            w[idx >> 6] &= ~(1ULL << (idx & 63));
        }
    }
    bool any() const noexcept {
        uint64_t acc = 0ULL;
        for (size_t i = 0; i < kWords; ++i) acc |= w[i];
        return acc != 0ULL;
    }
};

struct SurfaceLevelInfo {
    const void*    offscreen  = nullptr; // PWOffscreen* (opaque in headless tests)
    const uint8_t* te_beg     = nullptr; // TileEntry* array (stride 0x48)
    int32_t        w          = 0;
    int32_t        h          = 0;
    int32_t        tiles_x    = 0;
    int32_t        tiles_y    = 0;
    uint32_t       format_sig = 0u;
    uint8_t        def_fill   = 0u;
    bool           valid      = false;
};

// Immutable hierarchical tile occupancy (I-OCC-OWNED). Level k bit (x, y) is set iff any Level-0 tile
// in the 2^k x 2^k block [x << k, (x + 1) << k) x [y << k, (y + 1) << k) is occupied, so every
// `tile_occupied_at_lod` query is O(1) at any LOD and any canvas size (no 1024-tile / 8K ceiling).
// Owned by SurfaceDesc through shared_ptr<const>, so surface_cache_ -> surf_scratch_ / pre_surfaces_
// copies share one immutable pyramid with zero dangling offsets.
class OccPyramid {
public:
    // Build from a row-major Level-0 predicate occ(tx, ty).
    template <typename Pred>
    static std::shared_ptr<const OccPyramid> from_fn(int32_t tiles_x, int32_t tiles_y, Pred&& occ) {
        auto p = std::make_shared<OccPyramid>(Key{}, tiles_x, tiles_y);
        for (int32_t ty = 0; ty < p->h_[0]; ++ty) {
            for (int32_t tx = 0; tx < p->w_[0]; ++tx) {
                if (occ(tx, ty)) p->set_bit(0u, tx, ty);
            }
        }
        p->reduce();
        return p;
    }
    // Build from a packed row-major Level-0 bitset (bit i = tile (i % tiles_x, i / tiles_x)).
    static std::shared_ptr<const OccPyramid> from_l0_bits(int32_t tiles_x, int32_t tiles_y, const uint64_t* bits) {
        return from_fn(tiles_x, tiles_y, [&](int32_t tx, int32_t ty) {
            const size_t i = static_cast<size_t>(ty) * static_cast<size_t>(tiles_x) + static_cast<size_t>(tx);
            return bits && ((bits[i >> 6] >> (i & 63u)) & 1ULL) != 0ULL;
        });
    }
    static std::shared_ptr<const OccPyramid> all(int32_t tiles_x, int32_t tiles_y) {
        return from_fn(tiles_x, tiles_y, [](int32_t, int32_t) { return true; });
    }
    // PR 3B: per-level predicate occ(k, tx, ty) (e.g. a halo dilated per LOD), OR-ed with the reduce of the finer
    // level so the pyramid stays conservative (a coarse tile is occupied whenever any child is).
    template <typename Pred>
    static std::shared_ptr<const OccPyramid> from_level_fn(int32_t tiles_x, int32_t tiles_y, Pred&& occ) {
        auto p = std::make_shared<OccPyramid>(Key{}, tiles_x, tiles_y);
        for (uint32_t k = 0u; k <= kMaxLod; ++k) {
            for (int32_t ty = 0; ty < p->h_[k]; ++ty) {
                for (int32_t tx = 0; tx < p->w_[k]; ++tx) {
                    if (occ(static_cast<uint8_t>(k), tx, ty)) p->set_bit(k, tx, ty);
                }
            }
        }
        p->reduce();
        return p;
    }

    struct Key { explicit Key() = default; };
    OccPyramid(Key, int32_t tiles_x, int32_t tiles_y) {
        size_t off = 0u;
        int32_t w = std::max<int32_t>(0, tiles_x);
        int32_t h = std::max<int32_t>(0, tiles_y);
        for (uint32_t k = 0u; k <= kMaxLod; ++k) {
            w_[k]   = w;
            h_[k]   = h;
            off_[k] = off;
            off += static_cast<size_t>(w) * static_cast<size_t>(h);
            w = (w + 1) >> 1;
            h = (h + 1) >> 1;
        }
        words_.assign((off + 63u) >> 6, 0ULL);
    }

    bool test(uint8_t lod, int32_t tx, int32_t ty) const noexcept {
        if (lod > kMaxLod || tx < 0 || ty < 0 || tx >= w_[lod] || ty >= h_[lod]) return false;
        const size_t i = off_[lod] + static_cast<size_t>(ty) * static_cast<size_t>(w_[lod]) + static_cast<size_t>(tx);
        return ((words_[i >> 6] >> (i & 63u)) & 1ULL) != 0ULL;
    }
    int32_t tiles_x(uint8_t lod = 0u) const noexcept { return (lod <= kMaxLod) ? w_[lod] : 0; }
    int32_t tiles_y(uint8_t lod = 0u) const noexcept { return (lod <= kMaxLod) ? h_[lod] : 0; }
    bool    any() const noexcept { return count(kMaxLod) != 0u; }
    uint32_t count(uint8_t lod = 0u) const noexcept {
        uint32_t n = 0u;
        for (int32_t y = 0; y < tiles_y(lod); ++y)
            for (int32_t x = 0; x < tiles_x(lod); ++x) n += test(lod, x, y) ? 1u : 0u;
        return n;
    }

private:
    void set_bit(uint32_t lod, int32_t tx, int32_t ty) noexcept {
        const size_t i = off_[lod] + static_cast<size_t>(ty) * static_cast<size_t>(w_[lod]) + static_cast<size_t>(tx);
        words_[i >> 6] |= (1ULL << (i & 63u));
    }
    void reduce() noexcept {
        for (uint32_t k = 1u; k <= kMaxLod; ++k) {
            for (int32_t y = 0; y < h_[k - 1u]; ++y) {
                for (int32_t x = 0; x < w_[k - 1u]; ++x) {
                    if (test(static_cast<uint8_t>(k - 1u), x, y)) set_bit(k, x >> 1, y >> 1);
                }
            }
        }
    }

    int32_t               w_[kMaxLod + 1u]{};
    int32_t               h_[kMaxLod + 1u]{};
    size_t                off_[kMaxLod + 1u]{};
    std::vector<uint64_t> words_;
};

// SurfaceDesc::lazy_flags
static constexpr uint8_t kLazyAlwaysEnsure = 1u; // animated cache (keyframes / animated 3D): clean bits may lag
                                                 // the current frame -> EnsureRendered every frame (CSP decides)
static constexpr uint8_t kLazyFullCanvas   = 2u; // dirty bounds unknown (3D): logical occupancy = full grid
static constexpr uint8_t kLazyPoseKeyed    = 4u; // E82 pose cache: color pixels are a function of pose_key (VRAM pages)
static constexpr uint8_t kLazyCanonSrc     = 8u; // E82 canonical 3D: real cache surface materialized by the canonical path only

// E82 pose cache (I-POSE-ID): PagePool surface key of one pose of one surface. Mixed, never 0.
inline uint64_t pose_page_key(uint64_t stable_key, uint64_t pose_key) noexcept {
    uint64_t z = stable_key ^ 0x504F534550414745ULL; // "POSEPAGE"
    z ^= (pose_key << 21) | (pose_key >> 43);
    z += 0x9E3779B97F4A7C15ULL;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= (z >> 31);
    z ^= pose_key * 0xD6E8FEB86659FD93ULL;
    return z ? z : 1ULL;
}

struct SurfaceDesc {
    uint64_t         stable_key = 0ULL; // mipmap ptr or offscreen ptr
    bool             is_mask    = false;
    uint8_t          num_levels = 0u;
    uint8_t          def_fill   = 0u;
    SurfaceLevelInfo levels[kMaxLod + 1u]{};
    // Immutable, surface-owned hierarchical occupancy (I-OCC-OWNED). Null = no occupied tiles.
    std::shared_ptr<const OccPyramid> occ;
    int32_t          bbox_x0 = 0, bbox_y0 = 0, bbox_x1 = 0, bbox_y1 = 0; // Level-0 pixel AABB

    // PR 1C lazy surfaces (I-LAZY-OCC). CspLazy = CSP render cache (3D / vector / text / RenderCache
    // keyframes / keyframed mask) materialized on the UI thread by CspSandbox; `occ` is LOGICAL occupancy
    // (allocated tiles UNION dirty tiles, or the full grid when CSP's dirty bounds are unknown).
    SurfaceOrigin    origin     = SurfaceOrigin::CspEager;
    uint8_t          lazy_flags = 0u;   // kLazyAlwaysEnsure | kLazyFullCanvas
    uintptr_t        layer_ptr  = 0u;   // PWLayer* handle for EnsureRendered/EnsureMask (never dereferenced off the UI thread)
    uintptr_t        layer_ctrl = 0u;   // its boost::shared_ptr control block
    int32_t          lazy_ox    = 0;    // Level-0 canvas origin of this surface (EnsureRendered/EnsureMask rect mapping)
    int32_t          lazy_oy    = 0;

    // PR 3B ProxyFx surfaces (canvas-aligned, origin (0, 0)): pixels exist only in PagePool (never a CSP offscreen);
    // TileIdentity(ProxyFx) = proxy_fx_tile_identity() over the source color surface `fx_src` (layer-local, Level-0
    // origin lazy_ox / lazy_oy) within tile (+) fx_halo[lod] px. `occ` = source occupancy dilated by the halo.
    SurfaceId        fx_src{};
    std::shared_ptr<const SurfaceDesc> fx_src_desc; // immutable snapshot of the source desc (safe across table copies)
    uint64_t         fx_key     = 0ULL;  // fx_param_hash ^ layer color props (proxy_fx_key)
    uint8_t          fx_src_levels = 0u; // native mip levels of the layer's own [layer+0xB8] chain (CompositeLayerFx mip)
    int16_t          fx_halo[kMaxLod + 1u]{}; // fx_halo_px() per LOD

    // E82 pose cache (animated 3D CspLazy color surfaces): pixels are a pure function of pose_key and live only
    // in PagePool (never streamed). pose_fallback_key = page key of the last pose fully shown (Stale display).
    uint64_t         pose_key          = 0ULL; // 0 = not pose-keyed
    uint64_t         pose_fallback_key = 0ULL;

    bool is_lazy() const noexcept { return origin == SurfaceOrigin::CspLazy; }
    bool is_proxy_fx() const noexcept { return origin == SurfaceOrigin::ProxyFx; }
    // E82 canonical 3D: virtual film-plane surface (offscreen / te_beg null; pixels only in PagePool).
    bool is_canon() const noexcept { return origin == SurfaceOrigin::Canon3D; }
    bool is_pose_keyed() const noexcept {
        return origin == SurfaceOrigin::CspLazy && !is_mask && pose_key != 0ULL && (lazy_flags & kLazyPoseKeyed) != 0u;
    }
    // PagePool surface key: a pose page is found by (stable_key, pose_key); every other surface by stable_key.
    uint64_t page_key() const noexcept { return is_pose_keyed() ? pose_page_key(stable_key, pose_key) : stable_key; }

    bool tile_occupied_at_lod(uint8_t lod, int32_t tx, int32_t ty) const noexcept {
        if (def_fill != 0u) return true;
        return occ && occ->test(lod, tx, ty);
    }
    bool occ_l0(int32_t tx, int32_t ty) const noexcept { return tile_occupied_at_lod(0u, tx, ty); }
};

struct SurfaceTable {
    std::vector<SurfaceDesc>                 descs; // 0-th unused (SurfaceId 1-based)
    std::unordered_map<uint64_t, SurfaceId>  by_key;

    void clear() noexcept {
        descs.clear();
        descs.emplace_back(); // dummy slot 0
        by_key.clear();
    }

    SurfaceTable() { clear(); }

    SurfaceId find(uint64_t stable_key) const noexcept {
        auto it = by_key.find(stable_key);
        return (it != by_key.end()) ? it->second : SurfaceId{ 0u };
    }

    SurfaceId upsert(const SurfaceDesc& d) {
        auto it = by_key.find(d.stable_key);
        if (it != by_key.end()) {
            descs[it->second.v] = d;
            return it->second;
        }
        SurfaceId id{ static_cast<uint32_t>(descs.size()) };
        descs.push_back(d);
        by_key[d.stable_key] = id;
        return id;
    }

    const SurfaceDesc* get(SurfaceId id) const noexcept {
        if (id.v == 0u || id.v >= descs.size()) return nullptr;
        return &descs[id.v];
    }
    SurfaceDesc* get_mut(SurfaceId id) noexcept {
        if (id.v == 0u || id.v >= descs.size()) return nullptr;
        return &descs[id.v];
    }
};

// ============================================================================
// E82 pose-keyed 3D cache (pure; Section 4 of the pose cache design)
// ============================================================================

// I-POSE-ID: synthetic identity of one pose tile. No TileEntry pointer, no epoch: independent of CSP tile state.
// Holds stable_key and pose_key in full, so a page-key collision between two poses is caught by the compare.
inline TileIdentity pose_tile_identity(const SurfaceDesc& sd, Lod lod, TileXY t) noexcept {
    TileIdentity id{};
    id.te         = nullptr;
    id.tb_ptr     = static_cast<uintptr_t>(sd.stable_key);
    id.tb_ctrl    = static_cast<uintptr_t>(sd.pose_key);
    id.epoch      = 0x504F534500000000ULL ^ (static_cast<uint64_t>(lod.k) << 40) ^
                    (static_cast<uint64_t>(static_cast<uint16_t>(t.y)) << 16) ^ static_cast<uint64_t>(static_cast<uint16_t>(t.x));
    id.format_sig = sd.levels[0].format_sig ^ 0x33444C59u; // "3DLY"
    return id;
}

// Section 4.10: a uniform pose tile's pixel_hash comes from its colour (never the pose), so an empty or solid tile
// keeps its root / scope key across poses and stays root-skipped. Empty tiles hash 0 (same as an absent tile).
inline uint64_t pose_uniform_pixel_hash(bool all_empty, uint32_t bgra) noexcept {
    if (all_empty) return 0ULL;
    uint64_t z = 0x504F5345554E4900ULL ^ static_cast<uint64_t>(bgra); // "POSEUNI"
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= (z >> 31);
    return z ? z : 1ULL;
}

// pixel_hash of a non-uniform pose page: derived from the 128-bit content hash of its committed pixels.
inline uint64_t pose_content_pixel_hash(const ContentKey& c) noexcept {
    uint64_t z = c.lo ^ (c.hi * 0x9E3779B97F4A7C15ULL) ^ 0x504F534550495850ULL; // "POSEPIXP"
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    z ^= (z >> 31);
    return z ? z : 1ULL;
}

enum class PoseKeyMode : uint8_t { None = 0u, Frame = 1u, Xf = 2u };

// decide_pose_key() rejection reasons (PoseKeyDecision::reject).
enum PoseKeyReject : uint8_t {
    kPoseRejNone     = 0u,
    kPoseRejDisabled = 1u,
    kPoseRejNot3d    = 2u,
    kPoseRejStatic   = 3u,
    kPoseRejMask     = 4u,
    kPoseRejBypass   = 5u,
    kPoseRejCensus   = 6u,
    kPoseRejNoFrame  = 7u,
    kPoseRejNoRoom   = 8u, // E82 pose hygiene (Section 4.2): admission refused before any CSP call -> plain lazy path
};

struct PoseKeyInputs {
    bool      enabled = false, is_3d = false, always_ensure = false, is_mask = false;
    bool      bypass_live_edit = false, census = false;
    bool      own_840 = true, anc_or_83f = false;
    uint64_t  xf_hash = 0ULL;                 // 0 = not usable
    uint64_t  frame_bits = 0ULL; bool frame_valid = false; // raw timeline frame bits (canonicalized by decide_pose_key)
    uint64_t  doc_id = 0ULL; int32_t canvas_w = 0, canvas_h = 0;
    uintptr_t layer_ptr = 0u, layer_ctrl = 0u, cache_mipmap = 0u, chain_ctrl = 0u;
    int32_t   l0_w = 0, l0_h = 0; uint32_t format_sig = 0u;
    int32_t   cache_ox = 0, cache_oy = 0, off[4]{};
    uint64_t  edit_epoch_3d = 0ULL, pose_salt = 0ULL;
};

struct PoseKeyDecision {
    PoseKeyMode mode     = PoseKeyMode::None;
    uint64_t    pose_key = 0ULL;
    uint8_t     reject   = kPoseRejNone;
};

// Pure and total. Key mode follows Engine 38 exactly: Xf when the layer has no own 0x0840, an ancestor / 0x083F
// keys it and the chained 0x0834 hash is usable; Frame otherwise. Prefer Speed playback hands CSP raw wall-clock
// fractional frames (14.0318 on one loop, 14.0842 on the next): frame_bits is snapped to the integer frame CSP
// evaluates (pose3d::canonical_frame_key_from_bits) BEFORE hashing, so loop replays produce the same pose_key.
inline PoseKeyDecision decide_pose_key(const PoseKeyInputs& in) noexcept {
    PoseKeyDecision d{};
    if (!in.enabled)          { d.reject = kPoseRejDisabled; return d; }
    if (!in.is_3d)            { d.reject = kPoseRejNot3d;    return d; }
    if (!in.always_ensure)    { d.reject = kPoseRejStatic;   return d; }
    if (in.is_mask)           { d.reject = kPoseRejMask;     return d; }
    if (in.census)            { d.reject = kPoseRejCensus;   return d; }
    if (in.bypass_live_edit)  { d.reject = kPoseRejBypass;   return d; }
    const bool use_xf = !in.own_840 && in.anc_or_83f && in.xf_hash != 0ULL;
    uint64_t frame_key = Timeline3DState::kNoFrame;
    if (!use_xf) {
        frame_key = pose3d::canonical_frame_key_from_bits(in.frame_valid ? in.frame_bits : Timeline3DState::kNoFrame,
                                                          Timeline3DState::kNoFrame);
        if (frame_key == Timeline3DState::kNoFrame) { d.reject = kPoseRejNoFrame; return d; }
    }
    d.mode = use_xf ? PoseKeyMode::Xf : PoseKeyMode::Frame;
    pose3d::PoseMix h;
    h.add_u64(0x504F534533444B31ULL); // "POSE3DK1" (key version)
    h.add_u32(static_cast<uint32_t>(d.mode));
    h.add_u64(in.doc_id);
    h.add_u32(static_cast<uint32_t>(in.canvas_w));
    h.add_u32(static_cast<uint32_t>(in.canvas_h));
    h.add_u64(static_cast<uint64_t>(in.layer_ptr));
    h.add_u64(static_cast<uint64_t>(in.layer_ctrl));
    h.add_u64(static_cast<uint64_t>(in.cache_mipmap));
    h.add_u64(static_cast<uint64_t>(in.chain_ctrl));
    h.add_u32(static_cast<uint32_t>(in.l0_w));
    h.add_u32(static_cast<uint32_t>(in.l0_h));
    h.add_u32(in.format_sig);
    h.add_u32(static_cast<uint32_t>(in.cache_ox));
    h.add_u32(static_cast<uint32_t>(in.cache_oy));
    for (int i = 0; i < 4; ++i) h.add_u32(static_cast<uint32_t>(in.off[i]));
    h.add_u64(use_xf ? in.xf_hash : frame_key);
    h.add_u64(in.edit_epoch_3d);
    h.add_u64(in.pose_salt);
    d.pose_key = h.finish_nonzero();
    return d;
}

// I-POSE-UI (Section 4.6 step 4): pages of a pose may be committed after EnsureRendered only when the rebuilt
// surface is still pose-keyed with the key remembered before the call. Anything else is a key drift.
inline bool pose_commit_allowed(uint64_t pose_key_before, const SurfaceDesc* after) noexcept {
    return after != nullptr && after->is_pose_keyed() && pose_key_before != 0ULL && after->pose_key == pose_key_before;
}

// Section 4.9 thrash guard. When a loop is longer than the cache, LRU evicts exactly the pose needed next and
// nothing ever hits: over a sliding window of frames with high pose evictions and a hit ratio under 25%,
// admission freezes (new poses only take free room, never evict a pose), so the frames that fit hit on every
// replay. Unfrozen by pose_admission_reset() on session arm, salt bump, or a window / LOD change.
struct PoseAdmission {
    uint32_t window      = 0u; // frames noted in the current window
    uint32_t hit_frames  = 0u;
    uint32_t miss_frames = 0u;
    uint32_t evictions   = 0u;
    bool     frozen      = false;
};
static constexpr uint32_t kPoseAdmissionWindow = 32u;

constexpr bool pose_admit_evict(const PoseAdmission& a) noexcept { return !a.frozen; }

inline void pose_admission_note(PoseAdmission& a, bool frame_hit, uint32_t evicted, uint32_t poses_live) noexcept {
    ++a.window;
    if (frame_hit) ++a.hit_frames; else ++a.miss_frames;
    a.evictions += evicted;
    if (a.window < kPoseAdmissionWindow) return;
    const uint32_t total = a.hit_frames + a.miss_frames;
    const uint32_t evict_high = std::max<uint32_t>(4u, poses_live / 2u);
    if (!a.frozen && a.evictions >= evict_high && a.hit_frames * 4u < total) a.frozen = true;
    a.window = a.hit_frames = a.miss_frames = a.evictions = 0u; // slide (frozen stays until an explicit reset)
}

inline void pose_admission_reset(PoseAdmission& a) noexcept { a = PoseAdmission{}; }

// ============================================================================
// E82 pose hygiene (canonical design Section 4.2): admission decided when the pose key is formed, before any CSP call,
// pack or hash. A refused pose is demoted to the plain always-ensure lazy path for that frame (I-POSE-DEMOTE).
// ============================================================================
enum class PoseAdmit : uint8_t { Admit = 0u, AdmitEvict = 1u, Demote = 2u };

struct PoseAdmitIn {
    bool     known     = false; // pose already in the directory
    bool     frozen    = false; // thrash guard
    uint32_t need      = 0u;    // slots this commit may need (window tiles not resident)
    uint32_t free_room = 0u;    // PagePool::pose_free_room()
    uint32_t evictable = 0u;    // PagePool::pose_evictable_slots()
    uint32_t pose_cap  = 0u;
};

constexpr PoseAdmit decide_pose_admit(const PoseAdmitIn& in) noexcept {
    if (in.need == 0u)                                        return PoseAdmit::Admit;      // fully resident: a hit
    if (in.need > in.pose_cap)                                return PoseAdmit::Demote;     // can never fit
    if (in.need <= in.free_room)                              return PoseAdmit::Admit;
    if (!in.frozen && in.need <= in.free_room + in.evictable) return PoseAdmit::AdmitEvict;
    return PoseAdmit::Demote;
}

// The decision of a demoted pose: no key, reject kPoseRejNoRoom (decide_pose_key's None shape).
inline PoseKeyDecision demote_pose_decision() noexcept {
    PoseKeyDecision d{};
    d.mode   = PoseKeyMode::None;
    d.reject = kPoseRejNoRoom;
    return d;
}

// ============================================================================
// E82 canonical-space 3D cache (pure; canonical design Section 3). A 3D layer with no keyframes of its own under a
// translating 0x0834 stores its pixels once, in film-plane ("canonical") coordinates; each frame only the newly
// exposed sliver is rendered by CSP and the frame is displayed through the existing Path B / Path A compositor.
// ============================================================================
static constexpr int32_t  kCanonBias0         = 32768;          // Level-0 px (= 256 * 2^kMaxLod)
static constexpr int32_t  kCanonSpanPx0       = 65536;          // virtual surface 65536 x 65536 at Level 0
static constexpr double   kCanonPhaseEps      = 1.0 / 512.0;    // |r| below this is an exact frame
static constexpr int32_t  kCanonCellPx        = 16;             // coverage cell (16 x 16 cells per tile)
static constexpr int32_t  kCanonApronPx       = 2;              // replicated apron beyond the cache edge (Keys support)
static constexpr uint32_t kCanonMaxStripRects = 4u;             // per layer per frame (row-run merge)
static constexpr uint32_t kCanonCoalesceTiles = 12u;            // several rects whose bounding box is this small: one rect
static constexpr int32_t  kCanonRangeMax0     = kCanonBias0 - 512;
static_assert(kCanonBias0 == kTileSize * (1 << kMaxLod), "canonical bias keeps tile grids aligned at every LOD");
static_assert(kCanonSpanPx0 == 2 * kCanonBias0, "canonical span is twice the bias");

inline int64_t canon_floor_div(int64_t a, int64_t b) noexcept {
    const int64_t q = a / b;
    return ((a % b) != 0 && ((a < 0) != (b < 0))) ? (q - 1) : q;
}

// Split of a baked translation at composite LOD k (I-CANON-SPLIT: commit and display use the same split).
//   tau = t / 2^k; d = floor(tau + 0.5); r = tau - d (snapped to 0 under kCanonPhaseEps).
//   phase_div Q > 0 (phase-class mode): m = floor(tau * Q + 0.5); d = floor_div(m, Q); q = m - d * Q; r = tau - d.
struct CanonSplit {
    int32_t dx = 0, dy = 0;
    double  rx = 0.0, ry = 0.0;
    uint8_t qx = 0u, qy = 0u;
    bool exact() const noexcept { return rx == 0.0 && ry == 0.0; }
};

inline CanonSplit canon_split(double tx0, double ty0, uint8_t lod_k, uint8_t phase_div) noexcept {
    CanonSplit s{};
    if (!std::isfinite(tx0) || !std::isfinite(ty0) || lod_k > kMaxLod) return s;
    const double inv = 1.0 / static_cast<double>(1 << lod_k);
    auto axis = [&](double t, int32_t& d, double& r, uint8_t& q) noexcept {
        const double tau = t * inv;
        if (std::fabs(tau) > 1.0e8) return;
        if (phase_div > 0u) {
            const int64_t m  = static_cast<int64_t>(std::floor(tau * static_cast<double>(phase_div) + 0.5));
            const int64_t di = canon_floor_div(m, static_cast<int64_t>(phase_div));
            d = static_cast<int32_t>(di);
            q = static_cast<uint8_t>(m - di * static_cast<int64_t>(phase_div));
            r = tau - static_cast<double>(d);
        } else {
            d = static_cast<int32_t>(std::floor(tau + 0.5));
            q = 0u;
            r = tau - static_cast<double>(d);
            if (std::fabs(r) < kCanonPhaseEps) r = 0.0;
        }
    };
    axis(tx0, s.dx, s.rx, s.qx);
    axis(ty0, s.dy, s.ry, s.qy);
    return s;
}

// One piece of a cache-pixel rect inside one canonical tile (at most 2 x 2 pieces per 256 px rect).
struct CanonPiece {
    TileXY  ctile{};
    int16_t dx0 = 0, dy0 = 0, dx1 = 0, dy1 = 0; // rect inside the canonical tile (exclusive)
    int16_t sx0 = 0, sy0 = 0;                   // top-left of the same pixels inside the source rect
};

// Pieces of the level-k cache-pixel rect [x0, x1) x [y0, y1) (cache coordinates, may extend past the cache for the
// apron). Local pixel l = x + cache_ox_lod - d + B; pieces outside the virtual surface are dropped.
inline uint32_t canon_pieces_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t cache_ox_lod, int32_t cache_oy_lod,
                                  int32_t dx, int32_t dy, uint8_t lod_k, CanonPiece out[4]) noexcept {
    if (x1 <= x0 || y1 <= y0 || lod_k > kMaxLod || (x1 - x0) > kTileSize + 2 * kCanonApronPx ||
        (y1 - y0) > kTileSize + 2 * kCanonApronPx) {
        return 0u;
    }
    const int64_t B    = static_cast<int64_t>(kCanonBias0 >> lod_k);
    const int64_t span = static_cast<int64_t>(kCanonSpanPx0 >> lod_k);
    const int64_t lx0 = static_cast<int64_t>(x0) + cache_ox_lod - dx + B;
    const int64_t ly0 = static_cast<int64_t>(y0) + cache_oy_lod - dy + B;
    const int64_t lx1 = lx0 + (x1 - x0);
    const int64_t ly1 = ly0 + (y1 - y0);
    const int64_t cx0 = std::max<int64_t>(lx0, 0), cy0 = std::max<int64_t>(ly0, 0);
    const int64_t cx1 = std::min<int64_t>(lx1, span), cy1 = std::min<int64_t>(ly1, span);
    if (cx1 <= cx0 || cy1 <= cy0) return 0u;
    uint32_t n = 0u;
    for (int64_t ty = cy0 >> 8; ty <= ((cy1 - 1) >> 8) && n < 4u; ++ty) {
        for (int64_t tx = cx0 >> 8; tx <= ((cx1 - 1) >> 8) && n < 4u; ++tx) {
            const int64_t px0 = std::max<int64_t>(cx0, tx << 8), px1 = std::min<int64_t>(cx1, (tx + 1) << 8);
            const int64_t py0 = std::max<int64_t>(cy0, ty << 8), py1 = std::min<int64_t>(cy1, (ty + 1) << 8);
            if (px1 <= px0 || py1 <= py0) continue;
            CanonPiece p{};
            p.ctile = TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
            p.dx0 = static_cast<int16_t>(px0 - (tx << 8)); p.dx1 = static_cast<int16_t>(px1 - (tx << 8));
            p.dy0 = static_cast<int16_t>(py0 - (ty << 8)); p.dy1 = static_cast<int16_t>(py1 - (ty << 8));
            p.sx0 = static_cast<int16_t>(px0 - lx0);       p.sy0 = static_cast<int16_t>(py0 - ly0);
            out[n++] = p;
        }
    }
    return n;
}

// One piece per canonical tile the cache tile (stx, sty) overlaps, clipped to the cache extent.
inline uint32_t canon_pieces(int32_t stx, int32_t sty, int32_t cache_w_lod, int32_t cache_h_lod, int32_t cache_ox_lod,
                             int32_t cache_oy_lod, int32_t dx, int32_t dy, uint8_t lod_k, CanonPiece out[4]) noexcept {
    if (stx < 0 || sty < 0) return 0u;
    const int32_t x0 = stx * kTileSize, y0 = sty * kTileSize;
    const int32_t x1 = std::min<int32_t>(x0 + kTileSize, cache_w_lod), y1 = std::min<int32_t>(y0 + kTileSize, cache_h_lod);
    return canon_pieces_rect(x0, y0, x1, y1, cache_ox_lod, cache_oy_lod, dx, dy, lod_k, out);
}

// Coverage inside one canonical tile (I-CANON-COVER): 16 x 16 cells of 16 px, plus a pixel-exact 16 x 16 bit mask for
// each partially written cell. Cells keep L-shaped coverage on diagonal pans and after loop wraps; the cell masks hold the
// parts of cells cut by a strip / piece boundary or by the canvas edge (1322 is not a multiple of 16), so such a cell is
// never requested again once every pixel of it was written. (Pieces of one canonical tile come from up to 2 x 2 cache
// tiles per frame and from many frames, so a fixed number of pixel-exact rects cannot hold their union.)
struct CanonRect {
    int16_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const noexcept { return x1 <= x0 || y1 <= y0; }
    uint32_t area() const noexcept { return empty() ? 0u : static_cast<uint32_t>(x1 - x0) * static_cast<uint32_t>(y1 - y0); }
};
struct CanonCellMask {
    uint16_t cell = 0u;      // cy * 16 + cx
    uint16_t rows[16]{};     // bit x of rows[y] = pixel (cx * 16 + x, cy * 16 + y) written
};
struct CanonCover {
    uint64_t                   cells[4]{}; // bit (cy * 16 + cx) set = every pixel of the cell was written
    std::vector<CanonCellMask> partial;    // pixel-exact coverage of partially written cells
};

inline CanonRect canon_rect_clamp(CanonRect r) noexcept {
    r.x0 = std::clamp<int16_t>(r.x0, 0, 256); r.x1 = std::clamp<int16_t>(r.x1, 0, 256);
    r.y0 = std::clamp<int16_t>(r.y0, 0, 256); r.y1 = std::clamp<int16_t>(r.y1, 0, 256);
    return r;
}
inline CanonRect canon_rect_and(CanonRect a, CanonRect b) noexcept {
    CanonRect r{ std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1) };
    if (r.empty()) r = CanonRect{};
    return r;
}
inline CanonRect canon_rect_union(CanonRect a, CanonRect b) noexcept {
    if (a.empty()) return b;
    if (b.empty()) return a;
    return CanonRect{ std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1) };
}
inline bool canon_rect_inside(CanonRect in, CanonRect outer) noexcept {
    return in.empty() || (!outer.empty() && in.x0 >= outer.x0 && in.y0 >= outer.y0 && in.x1 <= outer.x1 && in.y1 <= outer.y1);
}
inline bool canon_cell_set(const CanonCover& c, int32_t cx, int32_t cy) noexcept {
    const uint32_t i = static_cast<uint32_t>(cy * 16 + cx);
    return ((c.cells[i >> 6] >> (i & 63u)) & 1ULL) != 0ULL;
}
inline bool canon_cover_full(const CanonCover& c) noexcept {
    return (c.cells[0] & c.cells[1] & c.cells[2] & c.cells[3]) == ~0ULL;
}
inline const CanonCellMask* canon_cell_mask(const CanonCover& c, uint32_t cell) noexcept {
    for (const CanonCellMask& m : c.partial) if (m.cell == cell) return &m;
    return nullptr;
}
// True when pixel (x, y) of the tile holds a valid canonical pixel.
inline bool canon_cover_pixel(const CanonCover& c, int32_t x, int32_t y) noexcept {
    if (x < 0 || y < 0 || x >= 256 || y >= 256) return false;
    const int32_t cx = x / kCanonCellPx, cy = y / kCanonCellPx;
    if (canon_cell_set(c, cx, cy)) return true;
    const CanonCellMask* m = canon_cell_mask(c, static_cast<uint32_t>(cy * 16 + cx));
    return m && ((m->rows[y - cy * kCanonCellPx] >> (x - cx * kCanonCellPx)) & 1u) != 0u;
}
inline uint16_t canon_row_bits(int32_t x0, int32_t x1) noexcept { // bits [x0, x1) of a 16 px cell row
    return static_cast<uint16_t>(((1u << x1) - 1u) & ~((1u << x0) - 1u));
}

// True when every pixel of `need` is covered (cell set, or the cell mask holds every pixel of its part of need).
// On false, out_missing = bounding rect of the uncovered pixels.
inline bool canon_cover_test(const CanonCover& c, CanonRect need, CanonRect* out_missing) noexcept {
    need = canon_rect_clamp(need);
    if (out_missing) *out_missing = CanonRect{};
    if (need.empty()) return true;
    bool ok = true;
    CanonRect miss{};
    const int32_t cx0 = need.x0 / kCanonCellPx, cx1 = (need.x1 - 1) / kCanonCellPx;
    const int32_t cy0 = need.y0 / kCanonCellPx, cy1 = (need.y1 - 1) / kCanonCellPx;
    for (int32_t cy = cy0; cy <= cy1; ++cy) {
        for (int32_t cx = cx0; cx <= cx1; ++cx) {
            if (canon_cell_set(c, cx, cy)) continue;
            const CanonRect cell{ static_cast<int16_t>(cx * kCanonCellPx), static_cast<int16_t>(cy * kCanonCellPx),
                                  static_cast<int16_t>((cx + 1) * kCanonCellPx), static_cast<int16_t>((cy + 1) * kCanonCellPx) };
            const CanonRect part = canon_rect_and(need, cell);
            const CanonCellMask* m = canon_cell_mask(c, static_cast<uint32_t>(cy * 16 + cx));
            const uint16_t want = canon_row_bits(part.x0 - cell.x0, part.x1 - cell.x0);
            for (int32_t y = part.y0; y < part.y1; ++y) {
                const uint16_t have = m ? m->rows[y - cell.y0] : 0u;
                const uint16_t lack = static_cast<uint16_t>(want & ~have);
                if (lack == 0u) continue;
                ok = false;
                int32_t lo = 0, hi = 15;
                while (lo < 16 && ((lack >> lo) & 1u) == 0u) ++lo;
                while (hi > lo && ((lack >> hi) & 1u) == 0u) --hi;
                miss = canon_rect_union(miss, CanonRect{ static_cast<int16_t>(cell.x0 + static_cast<int32_t>(lo)), static_cast<int16_t>(y),
                                                         static_cast<int16_t>(cell.x0 + static_cast<int32_t>(hi) + 1), static_cast<int16_t>(y + 1) });
            }
        }
    }
    if (out_missing) *out_missing = miss;
    return ok;
}

// Records that `written` now holds valid pixels: a cell fully inside it is set; the part of a cell it cuts is OR-ed into
// that cell's pixel mask, and a mask that becomes full sets its cell.
inline void canon_cover_add(CanonCover& c, CanonRect w) {
    w = canon_rect_clamp(w);
    if (w.empty()) return;
    const int32_t cx0 = w.x0 / kCanonCellPx, cx1 = (w.x1 - 1) / kCanonCellPx;
    const int32_t cy0 = w.y0 / kCanonCellPx, cy1 = (w.y1 - 1) / kCanonCellPx;
    for (int32_t cy = cy0; cy <= cy1; ++cy) {
        for (int32_t cx = cx0; cx <= cx1; ++cx) {
            if (canon_cell_set(c, cx, cy)) continue;
            const uint32_t idx = static_cast<uint32_t>(cy * 16 + cx);
            const CanonRect cell{ static_cast<int16_t>(cx * kCanonCellPx), static_cast<int16_t>(cy * kCanonCellPx),
                                  static_cast<int16_t>((cx + 1) * kCanonCellPx), static_cast<int16_t>((cy + 1) * kCanonCellPx) };
            const CanonRect part = canon_rect_and(w, cell);
            bool full = canon_rect_inside(cell, w);
            auto it = std::find_if(c.partial.begin(), c.partial.end(), [&](const CanonCellMask& m) { return m.cell == idx; });
            if (!full) {
                if (it == c.partial.end()) {
                    CanonCellMask m{};
                    m.cell = static_cast<uint16_t>(idx);
                    c.partial.push_back(m);
                    it = c.partial.end() - 1;
                }
                const uint16_t bits = canon_row_bits(part.x0 - cell.x0, part.x1 - cell.x0);
                for (int32_t y = part.y0; y < part.y1; ++y) it->rows[y - cell.y0] = static_cast<uint16_t>(it->rows[y - cell.y0] | bits);
                full = true;
                for (int y = 0; y < 16 && full; ++y) full = (it->rows[y] == 0xFFFFu);
            }
            if (full) {
                c.cells[idx >> 6] |= (1ULL << (idx & 63u));
                if (it != c.partial.end()) c.partial.erase(it);
            }
        }
    }
}

// Strip planning (Section 3.6 step 2): distinct cache tiles -> at most `max_rects` tile rects. Row runs, then runs with
// the same x range on consecutive rows merge vertically; more than max_rects collapse to the bounding rect. Several
// rects whose bounding box holds at most kCanonCoalesceTiles tiles also collapse to it: one EnsureRendered of the small
// box is one Engine 38 macro-tile pass (~5-7 ms), while 2-4 separate calls each pay the ~3.5 ms OpenGL setup.
struct CanonTileRect {
    int32_t tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0; // exclusive
    uint32_t tiles() const noexcept {
        return (tx1 > tx0 && ty1 > ty0) ? static_cast<uint32_t>(tx1 - tx0) * static_cast<uint32_t>(ty1 - ty0) : 0u;
    }
};
inline uint32_t canon_merge_tile_rects(const TileXY* tiles, size_t n_tiles, CanonTileRect* out, uint32_t max_rects) {
    if (!tiles || n_tiles == 0u || !out || max_rects == 0u) return 0u;
    std::vector<TileXY> v(tiles, tiles + n_tiles);
    std::sort(v.begin(), v.end(), [](const TileXY& a, const TileXY& b) { return a.y != b.y ? a.y < b.y : a.x < b.x; });
    v.erase(std::unique(v.begin(), v.end(), [](const TileXY& a, const TileXY& b) { return a.x == b.x && a.y == b.y; }), v.end());
    std::vector<CanonTileRect> rects;
    size_t i = 0u;
    while (i < v.size()) {
        const int32_t y = v[i].y, x0 = v[i].x;
        int32_t x1 = x0 + 1;
        size_t j = i + 1u;
        while (j < v.size() && v[j].y == y && v[j].x == x1) { ++x1; ++j; }
        bool merged = false;
        for (CanonTileRect& r : rects) {
            if (r.tx0 == x0 && r.tx1 == x1 && r.ty1 == y) { r.ty1 = y + 1; merged = true; break; }
        }
        if (!merged) rects.push_back(CanonTileRect{ x0, y, x1, y + 1 });
        i = j;
    }
    if (rects.size() > 1u) {
        CanonTileRect bb = rects[0];
        for (const CanonTileRect& r : rects) {
            bb.tx0 = std::min(bb.tx0, r.tx0); bb.ty0 = std::min(bb.ty0, r.ty0);
            bb.tx1 = std::max(bb.tx1, r.tx1); bb.ty1 = std::max(bb.ty1, r.ty1);
        }
        if (rects.size() > max_rects || bb.tiles() <= kCanonCoalesceTiles) {
            out[0] = bb;
            return 1u;
        }
    }
    for (size_t k = 0u; k < rects.size(); ++k) out[k] = rects[k];
    return static_cast<uint32_t>(rects.size());
}

// decide_canon() rejection reasons (CanonDecision::reject), in gate order (Section 3.1).
enum CanonReject : uint8_t {
    kCanonOk = 0u, kCanonRejDisabled, kCanonRejNotEligiblePose, kCanonRejOwn840, kCanonRejMask,
    kCanonRejXfUnknown, kCanonRejLinear, kCanonRejShape, kCanonRejOrigin, kCanonRejLod,
    kCanonRejRange, kCanonRejLatched
};

struct CanonInputs {
    bool     enabled = false, pose_eligible = false, own_840 = true, lazy_mask = false, latched = false;
    bool     baked_valid = false; LayerAffine2x3 baked{};       // from resolve_e82_node_kf_state
    uint64_t shape_hash = 0ULL;                                  // 0 = unusable
    int32_t  cache_ox = 0, cache_oy = 0, canvas_w = 0, canvas_h = 0;
    uint8_t  lod_k = 0u, num_levels = 0u;
    bool     snap = false; uint8_t phase_div = 4u;               // Section 3.3
    PoseKeyInputs base{};                                        // doc, layer, cache, format, epoch, salt (xf_hash / frame unused)
};

struct CanonDecision {
    uint8_t    reject = kCanonRejDisabled;
    uint64_t   space_key = 0ULL;     // 0 = not canonical
    CanonSplit split{};              // at lod_k
    double     tx = 0.0, ty = 0.0;   // baked translation, Level-0 px
    bool       phase_locked = false; // false = phase-class space
    uint64_t   family_key = 0ULL;    // space_key without the phase class (an epoch / salt / shape change moves it)
};

inline bool canon_linear_identity(const LayerAffine2x3& m) noexcept {
    return std::fabs(m.a - 1.0) <= 1e-9 && std::fabs(m.d - 1.0) <= 1e-9 && std::fabs(m.b) <= 1e-9 && std::fabs(m.c) <= 1e-9;
}

// Pure and total (Section 3.1 / 3.2). The key holds no frame number and no translation (I-CANON-KEY).
inline CanonDecision decide_canon(const CanonInputs& in) noexcept {
    CanonDecision d{};
    if (!in.enabled)            { d.reject = kCanonRejDisabled;        return d; }
    if (!in.pose_eligible)      { d.reject = kCanonRejNotEligiblePose; return d; }
    if (in.own_840)             { d.reject = kCanonRejOwn840;          return d; }
    if (in.lazy_mask)           { d.reject = kCanonRejMask;            return d; }
    if (!in.baked_valid || !std::isfinite(in.baked.tx) || !std::isfinite(in.baked.ty) ||
        !std::isfinite(in.baked.a) || !std::isfinite(in.baked.b) || !std::isfinite(in.baked.c) || !std::isfinite(in.baked.d)) {
        d.reject = kCanonRejXfUnknown; return d;
    }
    if (!canon_linear_identity(in.baked)) { d.reject = kCanonRejLinear; return d; }
    if (in.shape_hash == 0ULL)  { d.reject = kCanonRejShape;           return d; }
    if (in.lod_k > kMaxLod)     { d.reject = kCanonRejLod;             return d; }
    const int64_t s = static_cast<int64_t>(1) << in.lod_k;
    if (canon_floor_div(in.cache_ox, s) * s != in.cache_ox || canon_floor_div(in.cache_oy, s) * s != in.cache_oy) {
        d.reject = kCanonRejOrigin; return d;
    }
    if (in.lod_k >= in.num_levels) { d.reject = kCanonRejLod; return d; }
    const double ext = static_cast<double>(std::max(in.canvas_w, in.canvas_h));
    if (std::fabs(std::round(in.baked.tx)) + ext >= static_cast<double>(kCanonRangeMax0) ||
        std::fabs(std::round(in.baked.ty)) + ext >= static_cast<double>(kCanonRangeMax0) ||
        std::abs(static_cast<int64_t>(in.cache_ox)) + static_cast<int64_t>(ext) >= kCanonRangeMax0 ||
        std::abs(static_cast<int64_t>(in.cache_oy)) + static_cast<int64_t>(ext) >= kCanonRangeMax0) {
        d.reject = kCanonRejRange; return d;
    }
    if (in.latched)             { d.reject = kCanonRejLatched;         return d; }
    const CanonSplit s0 = canon_split(in.baked.tx, in.baked.ty, in.lod_k, 0u);
    d.phase_locked = s0.exact() || in.snap;
    const uint8_t q = static_cast<uint8_t>(std::clamp<uint32_t>(in.phase_div, 1u, 8u));
    d.split = d.phase_locked ? s0 : canon_split(in.baked.tx, in.baked.ty, in.lod_k, q);
    d.tx = in.baked.tx;
    d.ty = in.baked.ty;
    pose3d::PoseMix h;
    h.add_u64(0x43414E4F4E334431ULL); // "CANON3D1" (key version)
    h.add_u64(in.base.doc_id);
    h.add_u32(static_cast<uint32_t>(in.canvas_w));
    h.add_u32(static_cast<uint32_t>(in.canvas_h));
    h.add_u64(static_cast<uint64_t>(in.base.layer_ptr));
    h.add_u64(static_cast<uint64_t>(in.base.layer_ctrl));
    h.add_u64(static_cast<uint64_t>(in.base.cache_mipmap));
    h.add_u64(static_cast<uint64_t>(in.base.chain_ctrl));
    h.add_u32(static_cast<uint32_t>(in.base.l0_w));
    h.add_u32(static_cast<uint32_t>(in.base.l0_h));
    h.add_u32(in.base.format_sig);
    h.add_u64(in.shape_hash);
    h.add_u64(in.base.edit_epoch_3d);
    h.add_u64(in.base.pose_salt);
    d.family_key = h.finish_nonzero();
    if (!d.phase_locked) {
        h.add_u32(0x50484153u); // "PHAS": phase-class space
        h.add_u32(in.lod_k);
        h.add_u32(q);
        h.add_u32(d.split.qx);
        h.add_u32(d.split.qy);
    }
    d.space_key = h.finish_nonzero();
    d.reject    = kCanonOk;
    return d;
}

// One canonical layer of the scene (renderer strip materialize; handles are opaque).
struct CanonLayerRef {
    uintptr_t  layer_ptr = 0u, layer_ctrl = 0u;
    SurfaceId  real{};  SurfaceId canon{};
    uint64_t   real_key  = 0ULL;    // real cache surface stable_key ([layer+0xB8] mipmap)
    uint64_t   space_key = 0ULL;
    uint64_t   family_key = 0ULL;   // space_key without the phase class
    CanonSplit split{};             // at the build's lod_k (I-CANON-SPLIT)
    uint8_t    lod_k = 0u;
    bool       phase_locked = false;  // false = phase-class space
    bool       subpixel_disp = false; // this frame is displayed at U = t (Path A) instead of U = s * d
    double     tx = 0.0, ty = 0.0;    // baked translation, Level-0 px
    int32_t    cache_ox = 0, cache_oy = 0;          // Level-0 canvas origin of the real cache
    int32_t    cache_w_lod = 0, cache_h_lod = 0;    // real cache extent at lod_k
};

// Self-test of fractional offset_xy honouring (Section 3.4): four renders of one 256 x 256 tile at offsets
// a = (0,0), px1 = (+1,0), py1 = (0,+1), ph = (+0.5,0). Honored when px1 equals a shifted by exactly +-1 px in x
// (<= 2 LSB on the interior), likewise py1 in y, and ph is neither a nor px1 but closer to their half-shift blend than
// to either (SAD(ph, blend) * 2 < min(SAD(ph, a), SAD(ph, px1))). A flat tile is Inconclusive.
enum class SnapProbe : uint8_t { Inconclusive = 0u, Unsupported = 1u, Honored = 2u };

inline uint32_t canon_px_maxdiff(uint32_t a, uint32_t b) noexcept {
    uint32_t m = 0u;
    for (int sh = 0; sh < 32; sh += 8) {
        const int32_t d = static_cast<int32_t>((a >> sh) & 0xFFu) - static_cast<int32_t>((b >> sh) & 0xFFu);
        m = std::max<uint32_t>(m, static_cast<uint32_t>(d < 0 ? -d : d));
    }
    return m;
}
inline uint32_t canon_px_sad(uint32_t a, uint32_t b) noexcept {
    uint32_t s = 0u;
    for (int sh = 0; sh < 32; sh += 8) {
        const int32_t d = static_cast<int32_t>((a >> sh) & 0xFFu) - static_cast<int32_t>((b >> sh) & 0xFFu);
        s += static_cast<uint32_t>(d < 0 ? -d : d);
    }
    return s;
}
// Texture energy of a packed 256 x 256 tile (stride 256): enough horizontal AND vertical gradient on the interior for the
// self-test to tell a 1 px shift from a 0.5 px one (< ~0.5 LSB / channel / px along either axis = flat). Measured over the
// OCCUPIED interior pixels only (alpha > 0; at least kCanonMinOccupiedPx of them): a sparse 3D pose on a mostly
// transparent tile is judged by its own pixels, not diluted by 61,504 transparent ones. Only gradients between two
// occupied pixels count: a flat silhouette against transparency (or the canvas edge) is not texture.
static constexpr uint64_t kCanonMinOccupiedPx = 512u;
static constexpr uint64_t kCanonEnergyPerPx   = 2u;   // summed |d| over 4 channels per occupied pixel and axis
inline bool canon_has_texture_energy(const uint32_t* a) noexcept {
    if (!a) return false;
    constexpr int32_t kB = 4; // interior border
    uint64_t ex = 0u, ey = 0u, occ = 0u;
    for (int32_t y = kB; y < 256 - kB; ++y) {
        for (int32_t x = kB; x < 256 - kB; ++x) {
            const uint32_t p = a[y * 256 + x];
            if ((p >> 24) == 0u) continue;
            ++occ;
            const uint32_t r = a[y * 256 + x + 1], d = a[(y + 1) * 256 + x];
            if ((r >> 24) != 0u) ex += canon_px_sad(p, r);
            if ((d >> 24) != 0u) ey += canon_px_sad(p, d);
        }
    }
    return occ >= kCanonMinOccupiedPx && ex >= occ * kCanonEnergyPerPx && ey >= occ * kCanonEnergyPerPx;
}
inline SnapProbe classify_snap_probe(const uint32_t* a, const uint32_t* px1, const uint32_t* py1, const uint32_t* ph,
                                     int8_t& out_sign_x, int8_t& out_sign_y) noexcept {
    out_sign_x = 0; out_sign_y = 0;
    if (!a || !px1 || !py1 || !ph) return SnapProbe::Inconclusive;
    constexpr int32_t kB = 4; // interior border
    if (!canon_has_texture_energy(a)) return SnapProbe::Inconclusive;
    auto shifted_match = [&](const uint32_t* img, int32_t sx, int32_t sy) noexcept {
        for (int32_t y = kB; y < 256 - kB; ++y) {
            for (int32_t x = kB; x < 256 - kB; ++x) {
                if (canon_px_maxdiff(img[y * 256 + x], a[(y - sy) * 256 + (x - sx)]) > 2u) return false;
            }
        }
        return true;
    };
    if (shifted_match(px1, 1, 0))       out_sign_x = 1;
    else if (shifted_match(px1, -1, 0)) out_sign_x = -1;
    if (shifted_match(py1, 0, 1))       out_sign_y = 1;
    else if (shifted_match(py1, 0, -1)) out_sign_y = -1;
    if (out_sign_x == 0 || out_sign_y == 0) { out_sign_x = out_sign_y = 0; return SnapProbe::Unsupported; }
    uint64_t sad_a = 0u, sad_p = 0u, sad_b = 0u;
    for (int32_t y = kB; y < 256 - kB; ++y) {
        for (int32_t x = kB; x < 256 - kB; ++x) {
            const uint32_t pa = a[y * 256 + x], pp = px1[y * 256 + x], q = ph[y * 256 + x];
            uint32_t bl = 0u;
            for (int sh = 0; sh < 32; sh += 8) {
                const uint32_t ca = (pa >> sh) & 0xFFu, cp = (pp >> sh) & 0xFFu;
                bl |= (((ca + cp + 1u) >> 1) & 0xFFu) << sh;
            }
            sad_a += canon_px_sad(q, pa);
            sad_p += canon_px_sad(q, pp);
            sad_b += canon_px_sad(q, bl);
        }
    }
    if (sad_a == 0u || sad_p == 0u || sad_b * 2u >= std::min(sad_a, sad_p)) {
        out_sign_x = out_sign_y = 0;
        return SnapProbe::Unsupported; // offset ignored, integer-only, or not a half shift
    }
    return SnapProbe::Honored;
}

// Overlap audit (Section 3.9): compares the overlapping pixels of two strips that map to the same canonical pixels.
// Phase-locked / exact: at most 0.1% of the overlapping pixels may differ by more than `lsb` on any channel.
struct CanonAuditResult { uint64_t compared = 0u, bad = 0u; bool ok = true; };
inline CanonAuditResult canon_audit_overlap(const uint32_t* a, uint32_t a_stride, const uint32_t* b, uint32_t b_stride,
                                            int32_t w, int32_t h, uint32_t lsb) noexcept {
    CanonAuditResult r{};
    if (!a || !b || w <= 0 || h <= 0) return r;
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            ++r.compared;
            if (canon_px_maxdiff(a[static_cast<size_t>(y) * a_stride + x], b[static_cast<size_t>(y) * b_stride + x]) > lsb) ++r.bad;
        }
    }
    r.ok = (r.bad * 1000u <= r.compared);
    return r;
}
// Phase-class audit (tri-state). The SADs at the claimed shift and at +-1 px on each axis, plus the texture energy of
// `a` along each axis, are aggregated over EVERY overlapping tile pair of the strip before any verdict:
//   * no texture on either axis (flat / transparent overlap), or sad_00 == 0 with flat neighbours -> Inconclusive;
//   * an axis with real texture energy must have sad_00 < min(sad_-1, sad_+1) (strict), else Fail;
//   * an axis without texture must have sad_00 <= min(sad_-1, sad_+1), else Inconclusive (nothing to judge with);
//   * otherwise Pass. A Fail latches the layer only after kCanonAuditFailLatch consecutive Fails (gp_canon3d.hpp).
enum class CanonAuditVerdict : uint8_t { Pass = 0u, Inconclusive = 1u, Fail = 2u };
static constexpr uint32_t kCanonAuditFailLatch = 2u;
struct CanonPhaseAudit {
    uint64_t sad00 = 0u, sad_px = 0u, sad_mx = 0u, sad_py = 0u, sad_my = 0u;
    uint64_t ex = 0u, ey = 0u, occ = 0u, n = 0u;
};
// `b` holds a (w + 2) x (h + 2) window around the claimed position (b(1, 1) aligned with a(0, 0)); `a` must be readable
// one pixel right of and below its w x h window (the gradient of the last column / row).
inline void canon_audit_phase_accumulate(CanonPhaseAudit& acc, const uint32_t* a, uint32_t a_stride, const uint32_t* b,
                                         uint32_t b_stride, int32_t w, int32_t h) noexcept {
    if (!a || !b || w <= 0 || h <= 0) return;
    for (int32_t y = 0; y < h; ++y) {
        const uint32_t* ar  = a + static_cast<size_t>(y) * a_stride;
        const uint32_t* ar1 = ar + a_stride;
        const uint32_t* bm  = b + static_cast<size_t>(y) * b_stride;       // row y + 1 - 1
        const uint32_t* b0  = bm + b_stride;                                // row y + 1
        const uint32_t* bp  = b0 + b_stride;                                // row y + 1 + 1
        for (int32_t x = 0; x < w; ++x) {
            const uint32_t p = ar[x];
            acc.sad00  += canon_px_sad(p, b0[x + 1]);
            acc.sad_px += canon_px_sad(p, b0[x + 2]);
            acc.sad_mx += canon_px_sad(p, b0[x]);
            acc.sad_py += canon_px_sad(p, bp[x + 1]);
            acc.sad_my += canon_px_sad(p, bm[x + 1]);
            if ((p >> 24) != 0u) {
                ++acc.occ;
                if ((ar[x + 1] >> 24) != 0u) acc.ex += canon_px_sad(p, ar[x + 1]);
                if ((ar1[x] >> 24) != 0u)    acc.ey += canon_px_sad(p, ar1[x]);
            }
            ++acc.n;
        }
    }
}
inline CanonAuditVerdict canon_audit_phase_verdict(const CanonPhaseAudit& acc) noexcept {
    if (acc.n == 0u || acc.occ < 64u) return CanonAuditVerdict::Inconclusive;
    const bool tex_x = acc.ex >= acc.occ * kCanonEnergyPerPx;
    const bool tex_y = acc.ey >= acc.occ * kCanonEnergyPerPx;
    if (!tex_x && !tex_y) return CanonAuditVerdict::Inconclusive;
    const uint64_t min_x = std::min(acc.sad_px, acc.sad_mx), min_y = std::min(acc.sad_py, acc.sad_my);
    if (acc.sad00 == 0u && min_x == 0u && min_y == 0u) return CanonAuditVerdict::Inconclusive;
    if (tex_x && acc.sad00 >= min_x) return CanonAuditVerdict::Fail;
    if (tex_y && acc.sad00 >= min_y) return CanonAuditVerdict::Fail;
    if (!tex_x && acc.sad00 > min_x) return CanonAuditVerdict::Inconclusive;
    if (!tex_y && acc.sad00 > min_y) return CanonAuditVerdict::Inconclusive;
    return CanonAuditVerdict::Pass;
}
// Single-window form (tests / callers with one overlap): false only on a Fail.
inline bool canon_audit_phase_class(const uint32_t* a, uint32_t a_stride, const uint32_t* b, uint32_t b_stride,
                                    int32_t w, int32_t h) noexcept {
    CanonPhaseAudit acc{};
    canon_audit_phase_accumulate(acc, a, a_stride, b, b_stride, w, h);
    return canon_audit_phase_verdict(acc) != CanonAuditVerdict::Fail;
}

enum class NodeKind : uint8_t {
    Raster            = 0u,
    Paper             = 1u,
    FolderInline      = 2u, // Passthrough 100% unmasked unclipped — children flattened directly
    FolderIsolated    = 3u, // Non-passthrough folder (clears scope buffer to transparent)
    FolderPassthrough = 4u, // Passthrough folder with opacity < 256, masks, or clip (copies backdrop, blends via Mode 30)
    AdjustLut         = 5u, // PR 2A: tonal correction layer = OpCode::Adjust over the running accumulator
};
static constexpr uint32_t kNodeKindCount = static_cast<uint32_t>(NodeKind::AdjustLut) + 1u;

inline bool is_folder_kind(NodeKind k) noexcept {
    return k == NodeKind::FolderInline ||
           k == NodeKind::FolderIsolated ||
           k == NodeKind::FolderPassthrough;
}

static constexpr uint8_t kNodeClipped   = 1u << 0;
static constexpr uint8_t kNodeHasAffine = 1u << 1;
static constexpr uint8_t kNodeHasHomography = 1u << 2; // PR 4: FrameScene::homographies[homog_idx] (unmasked leaf raster)
static constexpr uint8_t kNodeResampleNearest = 1u << 3; // PR 4: CSP samples the projective xf with nearest (else Keys)

struct LayerState {
    uint64_t  layer_id    = 0ULL;
    SurfaceId color{};
    SurfaceId mask[2]{};
    int32_t   ox          = 0;   // Level-0 layer offset
    int32_t   oy          = 0;
    int32_t   mox         = 0;   // Level-0 mask offset
    int32_t   moy         = 0;
    uint16_t  opacity     = 256u; // 0..256
    uint8_t   blend       = 0u;   // CSP blend mode id
    NodeKind  kind        = NodeKind::Raster;
    uint8_t   flags       = 0u;   // kNodeClipped | kNodeHasAffine
    uint32_t  subtree_end = 0u;   // exclusive index in FrameScene::layers (for Folder*)
    uint32_t  affine_idx  = 0u;   // index into FrameScene::affines when kNodeHasAffine
    uint32_t  homog_idx   = 0u;   // PR 4: index into FrameScene::homographies when kNodeHasHomography
    uint32_t  paper_bgr   = 0x00FFFFFFu; // packed B | (G<<8) | (R<<16)
    // PR 1D: resolved expression-color tone / Layer Color tint (inactive = plain path). Lowered as
    // OpCode::Colorize right after the layer's source op (I-COLORIZE-ALPHA); hashed into every key.
    ColorizeSpec colorize{};
    // PR 2A: NodeKind::AdjustLut payload (certified LUT kind / slot / content hash). Inactive = Pending.
    AdjustSpec   adjust{};
    uintptr_t    layer_ctrl  = 0u; // PR 2A: AdjustLut boost::shared_ptr control block (UI-thread probes only)
};

// PR 2A (I-QUAD0 / I-SRC-RESET): OpCode::Adjust encoding. quad[0] stays 0 (never a PageRef / PendingMemo).
//   blend = LutKind   flags = LumaFn   org_xy = LutBank slot (Lut3DBank slot for 3D kinds, PR 2B)
//   quad[1..2] = content hash (lo, hi)
inline TileOp make_adjust_op(const AdjustSpec& a) noexcept {
    TileOp t = TileOp::make(OpCode::Adjust, static_cast<uint8_t>(a.kind), static_cast<uint8_t>(a.luma), 0u, 256u,
                            a.slot, 0u, 0u);
    t.quad[0] = 0u;
    t.quad[1] = static_cast<uint32_t>(a.content_hash);
    t.quad[2] = static_cast<uint32_t>(a.content_hash >> 32);
    t.quad[3] = 0u;
    return t;
}

// CPU reference of OpCode::Adjust: reads straight acc, returns the corrected straight src (alpha 255).
// PR 2B: 3D kinds (Lut3D_18 / Lut3D_52) evaluate the clamped tetrahedral LUT of Lut3DBank slot `org_x`.
inline uint32_t apply_adjust_op(const TileOp& o, uint32_t acc, const uint32_t* lut_rows, uint32_t lut_slots,
                                const uint32_t* lut3d_words = nullptr, uint32_t lut3d_slots = 0u) noexcept {
    const uint32_t slot = o.org_x();
    const LutKind kind = static_cast<LutKind>(o.blend());
    if (lut_kind_is_3d(kind)) {
        if (!lut3d_words || slot >= lut3d_slots) return acc | 0xFF000000u; // unreachable in a valid plan
        return lut3d_eval(lut3d_words + static_cast<size_t>(slot) * Lut3DBank::kSlotWords, lut3d_n(kind), acc);
    }
    if (!lut_rows || slot >= lut_slots) return acc | 0xFF000000u; // unreachable in a valid plan
    return lut_eval(lut_rows + static_cast<size_t>(slot) * 256u, static_cast<LutKind>(o.blend()),
                    static_cast<LumaFn>(o.flags()), acc);
}

// PR 1D (I-COLORIZE-ALPHA / I-QUAD0): OpCode::Colorize encoding. quad[0] stays 0 (never a PageRef, never a
// PendingMemo even when SubColor's top nibble is 0xF); SubColor lives in quad[1], MainColor in solid_bgra.
//   blend   = ColorizeSpec::mode_bits()   flags = ColorizeSpec::ink_bits()   shift = color threshold
//   opacity = layer opacity folded into the eval (0..256); opacity_rsv[16..23] = alpha threshold
inline TileOp make_colorize_op(const ColorizeSpec& cz, uint16_t opacity) noexcept {
    TileOp t = TileOp::make(OpCode::Colorize, cz.mode_bits(), cz.ink_bits(), cz.mono_thresh, opacity, 0u, 0u, cz.main_bgra);
    t.opacity_rsv |= static_cast<uint32_t>(cz.alpha_thresh) << 16;
    t.quad[0] = 0u;
    t.quad[1] = cz.sub_bgra;
    t.quad[2] = 0u;
    t.quad[3] = 0u;
    return t;
}

inline uint32_t apply_colorize_op(const TileOp& o, uint32_t src) noexcept {
    return gp_colorize_pixel(src, o.blend(), o.flags(), o.shift(), o.opacity_rsv & 0xFFFFu,
                             (o.opacity_rsv >> 16) & 0xFFu, o.solid_bgra, o.quad[1]);
}

// IneligibleBit lives in gp_lower.hpp (single policy seam).

struct Ineligible {
    uint32_t feature_mask       = 0u;
    uint64_t blend_mask         = 0ULL;
    uint64_t first_layer        = 0ULL;
    uint8_t  reject_branch      = 0u; // 1=Header,2=LazyPre,3=LazyMaskPre,4=LazyMaskReg,5=Masks,6=Leaf,7=Final,8=Homog,9=Canvas
    uint8_t  reject_feature     = 0xFFu;
    uint16_t reject_depth       = 0u;
    uint32_t reject_layer_flags = 0u;
    uint32_t reject_cb50_rva    = 0u;
    uint32_t reject_is_fld      = 0u;
    uint32_t reject_blend       = 0u;
    uint32_t reject_fmt_pack    = 0u; // packed bad offscreen format (bit1<<16 | abpp<<8 | rbpp | diag flags<<24)
    uint32_t reject_cz_pack     = 0u; // packed resolve_colorize inputs/verdict on Final rejection
    bool any() const noexcept { return feature_mask != 0u || blend_mask != 0ULL; }
};

// PR 1C: one CspLazy layer of the scene (UI-thread materialize list; handles are opaque).
struct LazyLayerRef {
    uintptr_t layer_ptr  = 0u;  // PWLayer*
    uintptr_t layer_ctrl = 0u;  // boost::shared_ptr control block (refcount at +8)
    SurfaceId color{};          // [layer+0xB8] render cache (EnsureRendered)
    SurfaceId mask{};           // [layer+0xC8] mask cache (EnsureMask), keyframed-mask path only
    FeatureId feature    = FeatureId::None;
    uint8_t   flags      = 0u;  // kLazyAlwaysEnsure / kLazyFullCanvas
    uint64_t  fill_key   = 0ULL; // PR 3A: fill_content_key() of a LazyFillLayer (0 for 3D / vector / text / masks)
    uintptr_t cache_ptr  = 0u;   // PR 4: [layer+0xB8] mipmap (materialize-ahead surface_cache_ eviction key)
};

// PR 3B: one ProxyFx (leaf layer effect) layer of the scene (UI-thread CompositeLayerFx list; handles opaque).
struct ProxyFxLayerRef {
    uintptr_t layer_ptr  = 0u;  // PWLayer*
    uintptr_t layer_ctrl = 0u;  // boost::shared_ptr control block
    uintptr_t chain_ptr  = 0u;  // [layer+0xB8] CanvasMipChain* (CompositeLayerFx r8, consumed copy)
    uintptr_t chain_ctrl = 0u;  // [layer+0xC0] (verified 0x1412B3B00 via 0x1425AA650)
    SurfaceId fx{};             // canvas-aligned ProxyFx surface (PagePool-only pixels)
    SurfaceId src{};            // the layer's own [layer+0xB8] color surface (identity source)
    uint64_t  fx_key = 0ULL;    // proxy_fx_key(fx_param_hash, color props)
};

struct FrameScene {
    std::vector<LayerState>     layers;
    std::vector<LazyLayerRef>   lazy;    // PR 1C: CspLazy layers (materialized on the UI thread only)
    std::vector<LazyLayerRef>   ahead;   // PR 4: static CspLazy leaves of INACTIVE cels (materialize-ahead only, never composited)
    bool                        census = false; // built with census_all_cels (I-CENSUS-PURE: never materialized)
    std::vector<LayerAffine2x3> affines; // composed world-space affine (canvas_0 = M * local_0)
    std::vector<LayerHomography3x3> homographies; // PR 4: forward projective maps (canvas_0 ~ H * (local_0 + o))
    int32_t                     canvas_w = 0;
    int32_t                     canvas_h = 0;
    uint64_t                    doc_id   = 0ULL; // PWCanvasModel*
    Ineligible                  ineligible{};
    uint32_t                    rung_mask = 0u;  // bit (1 << Rung) for every accepted layer (plan_layer)
    uint32_t                    mask_dups = 0u;  // duplicate mask slots dropped (I-MASK-UNIQ)
    uint8_t                     max_csp_mip = kMaxLod; // deepest native CSP mip level over color surfaces (P1-15 cap)
    uint64_t                    colorize_hash = 0ULL;  // PR 1D: scene_colorize_hash() at build time (I-KEY-COMPLETE)
    uint64_t                    adjust_hash   = 0ULL;  // PR 2A: scene_adjust_hash() after the UI-thread LUT resolve
    uint32_t                    adjust_count  = 0u;    // PR 2A: NodeKind::AdjustLut layers in `layers`
    uint64_t                    fill_hash     = 0ULL;  // PR 3A: scene_fill_hash() at build time (folded into colorize_hash)
    std::vector<ProxyFxLayerRef> proxy_fx;             // PR 3B: ProxyFx leaf effect layers (UI-thread materialize)
    std::vector<CanonLayerRef>  canon;                 // E82 canonical 3D layers (UI-thread strip materialize)
    uint64_t                    fx_hash       = 0ULL;  // PR 3B: scene_fx_hash() at build time (folded into colorize_hash)

    void clear() noexcept {
        layers.clear();
        lazy.clear();
        ahead.clear();
        proxy_fx.clear();
        canon.clear();
        fx_hash = 0ULL;
        census = false;
        affines.clear();
        homographies.clear();
        canvas_w = 0;
        canvas_h = 0;
        doc_id   = 0ULL;
        ineligible = Ineligible{};
        rung_mask = 0u;
        mask_dups = 0u;
        max_csp_mip = kMaxLod;
        colorize_hash = 0ULL;
        adjust_hash   = 0ULL;
        adjust_count  = 0u;
        fill_hash     = 0ULL;
    }
};

// PR 1D (I-KEY-COMPLETE): order-sensitive hash of every layer's ColorizeSpec (0 when no layer is colorized).
// The renderer folds it into same-frame reuse (rmiss bit 10) and the async pre-plan match; the per-layer
// specs are also hashed into scope_h / fh (and therefore root / frame / prefix / folder memo keys).
inline uint64_t scene_colorize_hash(const FrameScene& s) noexcept {
    uint64_t h = 0ULL;
    for (size_t i = 0; i < s.layers.size(); ++i) {
        const uint64_t k = s.layers[i].colorize.key();
        if (k == 0ULL) continue;
        h ^= (k + 0x9E3779B97F4A7C15ULL + (static_cast<uint64_t>(i) << 6) + (h >> 2));
        h *= 0x100000001B3ULL;
        h ^= s.layers[i].layer_id * 0xBF58476D1CE4E5B9ULL;
    }
    return h;
}
// PR 3A (Gate G5 C8, I-KEY-COMPLETE): order-sensitive hash of every LazyFillLayer's fill_content_key (0 = none).
// build_scene folds it into FrameScene::colorize_hash, so a fill settings swap forces reuse-miss bit 10 and fails
// the async pre-plan match exactly like a Layer Color edit (tile validity stays the primary invalidation).
inline uint64_t scene_fill_hash(const FrameScene& s) noexcept {
    uint64_t h = 0ULL;
    for (size_t i = 0; i < s.lazy.size(); ++i) {
        const uint64_t k = s.lazy[i].fill_key;
        if (k == 0ULL) continue;
        h ^= (k + 0x9E3779B97F4A7C15ULL + (static_cast<uint64_t>(i) << 6) + (h >> 2));
        h *= 0x100000001B3ULL;
    }
    return h;
}
// I-COLORIZE-ALPHA: a colorized raster seeding a Clip-to-Layer-Below group is tinted raw (opacity 256) while
// CSP folds the layer opacity into its eval; the two only agree at opacity 256. Conservative: any clipped
// node directly after a colorized raster with opacity < 256 forces the frame to Stock.
inline bool colorized_clip_base_needs_stock(const FrameScene& s) noexcept {
    for (size_t i = 0; i + 1u < s.layers.size(); ++i) {
        const LayerState& b = s.layers[i];
        if (b.kind != NodeKind::Raster || !b.colorize.active() || b.opacity >= 256u) continue;
        if ((s.layers[i + 1u].flags & kNodeClipped) != 0u) return true;
    }
    return false;
}

// PR 2A (I-KEY-COMPLETE): order-sensitive hash of every AdjustLut layer's certified LUT content (0 = none).
// Unresolved (Pending) correction layers hash a distinct marker so they can never alias a resolved scene.
inline uint64_t scene_adjust_hash(const FrameScene& s) noexcept {
    uint64_t h = 0ULL;
    for (size_t i = 0; i < s.layers.size(); ++i) {
        const LayerState& l = s.layers[i];
        if (l.kind != NodeKind::AdjustLut) continue;
        const uint64_t k = l.adjust.active() ? l.adjust.key() : 0x50454E44494E4755ULL; // "PENDINGU"
        h ^= (k + 0x9E3779B97F4A7C15ULL + (static_cast<uint64_t>(i) << 6) + (h >> 2));
        h *= 0x100000001B3ULL;
        h ^= l.layer_id * 0xBF58476D1CE4E5B9ULL;
    }
    return h;
}
// A correction layer as the base of a Clip-to-Layer-Below group (or any AdjustLut that is not resolved):
// CSP's clip-base path for kind 0x0D is not verified (G4) -> the frame stays Stock.
inline bool adjust_needs_stock(const FrameScene& s) noexcept {
    for (size_t i = 0; i < s.layers.size(); ++i) {
        const LayerState& b = s.layers[i];
        if (b.kind != NodeKind::AdjustLut) continue;
        if (!b.adjust.active()) return true;
        if (i + 1u < s.layers.size() && (s.layers[i + 1u].flags & kNodeClipped) != 0u) return true;
    }
    return false;
}

constexpr uint32_t kReuseMissColorize = 1u << 10;
constexpr uint32_t kReuseMissAdjust   = 1u << 11;
constexpr uint32_t adjust_reuse_miss(uint64_t last_rendered_h, uint64_t latest_h) noexcept {
    return (last_rendered_h != latest_h) ? kReuseMissAdjust : 0u;
}
constexpr bool adjust_preplan_ok(uint64_t preplan_h, uint64_t latest_h) noexcept {
    return preplan_h == latest_h;
}
constexpr uint32_t colorize_reuse_miss(uint64_t last_rendered_h, uint64_t latest_scene_h) noexcept {
    return (last_rendered_h != latest_scene_h) ? kReuseMissColorize : 0u;
}
constexpr bool colorize_preplan_ok(uint64_t preplan_h, uint64_t latest_scene_h) noexcept {
    return preplan_h == latest_scene_h;
}

// P1-15: never composite deeper than CSP's own mip chain + 1 level. Every source tile at that LOD is
// then a 2x box of a native CSP mip tile (<= 4 tiles per CPU downsample) instead of (1 << lod)^2
// Level-0 tiles; vp_ps_ hardware trilinear covers anything more zoomed out.
constexpr uint8_t cap_composite_lod(uint8_t target_lod, uint8_t max_csp_mip) noexcept {
    const uint32_t cap = static_cast<uint32_t>(max_csp_mip) + 1u;
    uint32_t l = target_lod;
    if (l > cap) l = cap;
    if (l > kMaxLod) l = kMaxLod;
    return static_cast<uint8_t>(l);
}

// P1-15: source level for a synthesized LOD `lk` tile. Uses the native level just below when it is
// present and every child tile there is clean (4 source tiles); otherwise Level 0.
constexpr uint8_t pick_downsample_source(uint8_t lk, uint8_t num_levels, bool level_below_clean) noexcept {
    if (lk >= 2u && static_cast<uint32_t>(lk - 1u) < num_levels && level_below_clean) {
        return static_cast<uint8_t>(lk - 1u);
    }
    return 0u;
}

constexpr uint32_t downsample_tile_count(uint8_t lk, uint8_t src_level) noexcept {
    return (lk >= src_level) ? (1u << (2u * static_cast<uint32_t>(lk - src_level))) : 0u;
}

// Visible tile window at composite LOD `lod`
struct ViewWindow {
    Lod     lod{ 0u };
    int32_t canvas_w_lod = 0;
    int32_t canvas_h_lod = 0;
    TileXY  t0{ 0, 0 }; // inclusive
    TileXY  t1{ 0, 0 }; // exclusive

    int32_t tiles_w() const noexcept { return std::max<int32_t>(0, t1.x - t0.x); }
    int32_t tiles_h() const noexcept { return std::max<int32_t>(0, t1.y - t0.y); }
    bool    empty()   const noexcept { return t0.x >= t1.x || t0.y >= t1.y; }
    bool    operator==(const ViewWindow& o) const noexcept {
        return lod.k == o.lod.k && canvas_w_lod == o.canvas_w_lod && canvas_h_lod == o.canvas_h_lod &&
               t0.x == o.t0.x && t0.y == o.t0.y && t1.x == o.t1.x && t1.y == o.t1.y;
    }
    bool    operator!=(const ViewWindow& o) const noexcept { return !(*this == o); }
    bool    contains(const ViewWindow& inner) const noexcept {
        if (lod.k != inner.lod.k || canvas_w_lod != inner.canvas_w_lod || canvas_h_lod != inner.canvas_h_lod) {
            return false;
        }
        if (inner.empty()) return true;
        return !empty() &&
               t0.x <= inner.t0.x && t0.y <= inner.t0.y &&
               t1.x >= inner.t1.x && t1.y >= inner.t1.y;
    }
};

// ============================================================================
// Fixed-Capacity FrameWindow (I-WINDOW)
// ============================================================================

constexpr int32_t snap_up_i32(int32_t v, int32_t q) noexcept {
    return (v <= 0) ? 0 : ((v + q - 1) / q) * q;
}

// Allocation capacity of the composite target in pixels (multiples of kWindowSnapPx, <= kMaxWindowDim).
struct FrameWindowCaps {
    int32_t cap_w = 2048;
    int32_t cap_h = 2048;
    constexpr int32_t tiles_x() const noexcept { return cap_w / kTileSize; }
    constexpr int32_t tiles_y() const noexcept { return cap_h / kTileSize; }
};

// Capacity for the largest monitor: CSP keeps a mip level down to ~50% zoom, so up to 2x the view in
// composite-LOD pixels is visible, plus an apron on both sides and one snap step of pan slack.
constexpr int32_t frame_window_cap_for_dim(int32_t v) noexcept {
    if (v <= 0) v = 1024;
    const int32_t need = snap_up_i32(2 * v + 2 * kTileSize, kWindowSnapPx) + kWindowSnapPx;
    return (need > kMaxWindowDim) ? kMaxWindowDim : need;
}
constexpr FrameWindowCaps frame_window_caps_for_view(int32_t max_view_w, int32_t max_view_h) noexcept {
    return FrameWindowCaps{ frame_window_cap_for_dim(max_view_w), frame_window_cap_for_dim(max_view_h) };
}
// Cap the monitor-derived FrameWindow reservation to the document's snapped LOD-0 canvas bounds
// so a 2048x1536 canvas on a 4K monitor reserves ~21.3 MB instead of 256.0 MB (unlocking +235 MB
// of PagePool headroom inside the same VRAM budget without adding WDDM PrivateUsage).
constexpr FrameWindowCaps frame_window_caps_for_doc(
    int32_t max_view_w, int32_t max_view_h,
    int32_t canvas_w,   int32_t canvas_h
) noexcept {
    FrameWindowCaps c = frame_window_caps_for_view(max_view_w, max_view_h);
    if (canvas_w > 0) {
        const int32_t cw = std::clamp<int32_t>(snap_up_i32(canvas_w, kWindowSnapPx), kWindowSnapPx, kMaxWindowDim);
        if (cw < c.cap_w) c.cap_w = cw;
    }
    if (canvas_h > 0) {
        const int32_t ch = std::clamp<int32_t>(snap_up_i32(canvas_h, kWindowSnapPx), kWindowSnapPx, kMaxWindowDim);
        if (ch < c.cap_h) c.cap_h = ch;
    }
    return c;
}

// RGBA8 + full mip chain (I-VRAM-ORDER frame reservation).
constexpr uint64_t frame_window_bytes(const FrameWindowCaps& c) noexcept {
    uint64_t total = 0ULL;
    int32_t w = c.cap_w, h = c.cap_h;
    for (;;) {
        total += static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;
        if (w <= 1 && h <= 1) break;
        w = (w > 1) ? (w >> 1) : 1;
        h = (h > 1) ? (h >> 1) : 1;
    }
    return total;
}

struct FrameWindow {
    Lod     lod{ 0u };
    int32_t canvas_w_lod = 0;
    int32_t canvas_h_lod = 0;
    TileXY  t0{ 0, 0 };   // origin tile at the composite LOD (multiple of kWindowSnapTiles)
    int32_t tiles_x = 0;  // extent of the allocation in tiles
    int32_t tiles_y = 0;

    bool    valid()    const noexcept { return tiles_x > 0 && tiles_y > 0; }
    int32_t org_px_x() const noexcept { return static_cast<int32_t>(t0.x) * kTileSize; }
    int32_t org_px_y() const noexcept { return static_cast<int32_t>(t0.y) * kTileSize; }
    // Window-relative extent that still lies on the canvas (TileVmCS Store bound + readback crop).
    int32_t limit_w() const noexcept { return std::clamp<int32_t>(canvas_w_lod - org_px_x(), 0, tiles_x * kTileSize); }
    int32_t limit_h() const noexcept { return std::clamp<int32_t>(canvas_h_lod - org_px_y(), 0, tiles_y * kTileSize); }
    bool same_grid(const ViewWindow& w) const noexcept {
        return lod == w.lod && canvas_w_lod == w.canvas_w_lod && canvas_h_lod == w.canvas_h_lod;
    }
    bool covers(const ViewWindow& w) const noexcept {
        if (!valid() || !same_grid(w)) return false;
        if (w.empty()) return true;
        return w.t0.x >= t0.x && w.t0.y >= t0.y &&
               static_cast<int32_t>(w.t1.x) <= static_cast<int32_t>(t0.x) + tiles_x &&
               static_cast<int32_t>(w.t1.y) <= static_cast<int32_t>(t0.y) + tiles_y;
    }
    bool operator==(const FrameWindow& o) const noexcept {
        return lod == o.lod && canvas_w_lod == o.canvas_w_lod && canvas_h_lod == o.canvas_h_lod &&
               t0 == o.t0 && tiles_x == o.tiles_x && tiles_y == o.tiles_y;
    }
    bool operator!=(const FrameWindow& o) const noexcept { return !(*this == o); }
};

// Pure placement: keep `prev` (same allocation, same origin) while it still covers `need`; otherwise
// snap the origin down to kWindowSnapTiles. Returns false when `need` cannot fit the allocation.
inline bool place_frame_window(
    const ViewWindow& need, int32_t alloc_tiles_x, int32_t alloc_tiles_y,
    const FrameWindow& prev, FrameWindow& out, bool& out_origin_changed
) noexcept {
    out_origin_changed = false;
    if (alloc_tiles_x <= 0 || alloc_tiles_y <= 0) return false;
    FrameWindow cand = prev;
    cand.tiles_x = alloc_tiles_x;
    cand.tiles_y = alloc_tiles_y;
    if (prev.valid() && prev.tiles_x == alloc_tiles_x && prev.tiles_y == alloc_tiles_y && cand.covers(need)) {
        out = cand;
        return true;
    }
    FrameWindow fw{};
    fw.lod          = need.lod;
    fw.canvas_w_lod = need.canvas_w_lod;
    fw.canvas_h_lod = need.canvas_h_lod;
    fw.tiles_x      = alloc_tiles_x;
    fw.tiles_y      = alloc_tiles_y;
    if (!need.empty()) {
        // Snapped origin; when the snap slack would cut off `need.t1`, fall back to the tightest origin
        // that still covers it (only possible while the need fits the allocation at all).
        auto axis = [](int32_t t0, int32_t t1, int32_t alloc) noexcept -> int32_t {
            int32_t o = (std::max<int32_t>(0, t0) / kWindowSnapTiles) * kWindowSnapTiles;
            if (o + alloc < t1) o = std::max<int32_t>(0, t1 - alloc);
            return o;
        };
        fw.t0 = TileXY{ static_cast<int16_t>(axis(need.t0.x, need.t1.x, alloc_tiles_x)),
                        static_cast<int16_t>(axis(need.t0.y, need.t1.y, alloc_tiles_y)) };
    }
    if (!fw.covers(need)) return false;
    out_origin_changed = !prev.valid() || prev.t0 != fw.t0 || !prev.same_grid(need);
    out = fw;
    return true;
}

// Edge apron (P2-4): vp_ps_ trilinear reads frame mips up to `mips_used`; a 2^m texel block never
// reaches further than 2^m px from the visible rect, so render max(4, 1 << mips_used) px beyond it.
constexpr int32_t window_apron_px(uint32_t mips_used) noexcept {
    const uint32_t m = (mips_used > 8u) ? 8u : mips_used;
    const int32_t a = 1 << m;
    return (a < 4) ? 4 : a;
}

// Mip levels the viewport sampler can touch for `texels_per_px` composite-LOD texels per client pixel.
inline uint32_t mips_used_for_scale(double texels_per_px) noexcept {
    if (!(texels_per_px > 1.0) || !std::isfinite(texels_per_px)) return 1u;
    const double lam = std::log2(texels_per_px);
    const uint32_t m = static_cast<uint32_t>(std::ceil(lam)) + 1u;
    return (m > 8u) ? 8u : m;
}

// Visible composite-LOD pixel rect [x0, x1) x [y0, y1) + apron -> tile window clamped to the canvas.
inline ViewWindow tiles_for_visible_rect(
    int32_t x0, int32_t y0, int32_t x1, int32_t y1,
    Lod lod, int32_t lod_w, int32_t lod_h, int32_t apron_px
) noexcept {
    ViewWindow win{};
    win.lod          = lod;
    win.canvas_w_lod = lod_w;
    win.canvas_h_lod = lod_h;
    if (x1 <= x0 || y1 <= y0 || lod_w <= 0 || lod_h <= 0) return win;
    const int32_t max_tx = (lod_w + kTileSize - 1) / kTileSize;
    const int32_t max_ty = (lod_h + kTileSize - 1) / kTileSize;
    const int32_t ax0 = std::max<int32_t>(0, x0 - apron_px);
    const int32_t ay0 = std::max<int32_t>(0, y0 - apron_px);
    const int32_t ax1 = std::min<int32_t>(lod_w, x1 + apron_px);
    const int32_t ay1 = std::min<int32_t>(lod_h, y1 + apron_px);
    if (ax1 <= ax0 || ay1 <= ay0) return win;
    const int32_t tx0 = std::clamp<int32_t>(ax0 / kTileSize, 0, max_tx);
    const int32_t ty0 = std::clamp<int32_t>(ay0 / kTileSize, 0, max_ty);
    const int32_t tx1 = std::clamp<int32_t>((ax1 - 1) / kTileSize + 1, tx0, max_tx);
    const int32_t ty1 = std::clamp<int32_t>((ay1 - 1) / kTileSize + 1, ty0, max_ty);
    win.t0 = TileXY{ static_cast<int16_t>(tx0), static_cast<int16_t>(ty0) };
    win.t1 = TileXY{ static_cast<int16_t>(tx1), static_cast<int16_t>(ty1) };
    return win;
}

// ============================================================================
// Pure Page Lookup & Stream Want Types (Abstracts PagePool for Pure Compiler)
// ============================================================================

struct StreamWant {
    SurfaceId sid{};
    Lod       lod{ 0u };
    TileXY    tile{ 0, 0 };
    uint16_t  priority = 0u; // lower = higher priority (top layer / center first)
};

struct TilePageFacts {
    PageRef  ref          = PageRef::transparent();
    uint32_t solid_bgra   = 0u;
    uint8_t  shift        = 0u;    // 0 = exact LOD; >0 = coarser resident ancestor
    bool     is_opaque    = false; // every pixel has alpha == 255
    bool     is_uniform   = false;
    bool     missing_want = false; // requested LOD was not resident (caller should stream)
    uint64_t pixel_hash       = 0ULL;  // stable hash of the resident tile's TileIdentity (for ContentKey)
    TileState state           = TileState::Ready; // Stale => tile_exact = false + MaterializeReq (PR 1C)
    bool     missing_resident = false; // Stale fallback had no same-LOD resident page (hole / coarser / default mask)
};

// I-SOLID-PAL key stability: a Solid page is keyed by its COLOUR, never by its palette index (indices are
// assigned per tile / per dispatch and may differ from frame to frame), so root-skip, prefix and folder memo
// and resample keys hit across frames exactly as before.
inline void hash_color_page_fact(DualHasher128& h, const TilePageFacts& f) noexcept {
    if (f.ref.kind() == PageKind::Solid) {
        h.add_u32(PageRef::solid().bits);
        h.add_u32(f.solid_bgra);
    } else {
        h.add_u32(f.ref.bits);
    }
}

// Appends `bgra` to a small palette (dedup against the most recent entries only: exact dedup happens in the
// sequential merge) and returns its index.
inline uint32_t intern_solid_recent(std::vector<uint32_t>& pal, uint32_t bgra) {
    const size_t n = pal.size();
    const size_t lo = (n > 8u) ? (n - 8u) : 0u;
    for (size_t i = n; i > lo; --i) {
        if (pal[i - 1u] == bgra) return static_cast<uint32_t>(i - 1u);
    }
    pal.push_back(bgra);
    return static_cast<uint32_t>(n);
}

// Ops whose quads carry colour PageRefs (Solid may appear): Src (quad[0..3]) and LoadAcc (quad[0]).
// Every other op's quads are masks (SolidMask), memo destinations or raw data (Colorize SubColor).
inline uint32_t op_color_quad_count(OpCode op) noexcept {
    if (op == OpCode::Src)     return 4u;
    if (op == OpCode::LoadAcc) return 1u;
    return 0u;
}

// ============================================================================
// UI-thread capability token + materialize seam (I-UI-TOKEN; no-op until PR 1C)
// ============================================================================

// Proof that the caller runs on CSP's UI thread. Minted ONLY by `try_ui_token()` after a runtime
// GetCurrentThreadId() check against the UI thread id latched at hook install. Non-copyable and
// non-movable, so it cannot be stashed and replayed from a worker thread; pass by const&.
class UiThreadToken {
    struct Key { explicit Key() = default; };
public:
    UiThreadToken(Key, uint32_t tid) noexcept : tid_(tid) {}
    UiThreadToken(const UiThreadToken&)            = delete;
    UiThreadToken(UiThreadToken&&)                 = delete;
    UiThreadToken& operator=(const UiThreadToken&) = delete;
    UiThreadToken& operator=(UiThreadToken&&)      = delete;
    uint32_t tid() const noexcept { return tid_; }
private:
    uint32_t tid_ = 0u;
    friend std::optional<UiThreadToken> try_ui_token_for(uint32_t, uint32_t) noexcept;
};

// Pure core (testable): refuses an unknown (0) UI thread id or any other thread.
inline std::optional<UiThreadToken> try_ui_token_for(uint32_t expected_ui_tid, uint32_t current_tid) noexcept {
    if (expected_ui_tid == 0u || current_tid != expected_ui_tid) return std::nullopt;
    return std::optional<UiThreadToken>(std::in_place, UiThreadToken::Key{}, current_tid);
}

inline std::optional<UiThreadToken> try_ui_token(uint32_t expected_ui_tid) noexcept {
    return try_ui_token_for(expected_ui_tid, static_cast<uint32_t>(::GetCurrentThreadId()));
}

struct MaterializeReq {
    SurfaceId sid{};
    Lod       lod{ 0u };
    TileXY    tile{ 0, 0 };
};

struct MaterializeResult {
    uint32_t tiles_done     = 0u;
    uint32_t tiles_deferred = 0u; // over gpu_playback_mat_budget_ms; retried next frame
    uint32_t elapsed_us     = 0u;
    uint32_t calls          = 0u; // CSP callee invocations (EnsureRendered / EnsureMask)
    bool     ok             = true;
    bool     faulted        = false; // SEH fault inside a CSP callee (I-SEH-LATCH tripped)
    bool     refused        = false; // wrong thread / unknown UI TID / census scene / tripped sandbox
    // I-MAT-INVAL: surfaces whose tiles the callee may have rewritten (caller bumps epochs per touched
    // TileEntry, evicts them from surface_cache_ and invalidates frame keys).
    struct Touched {
        SurfaceId sid{};
        uint64_t  stable_key = 0ULL;
        Lod       lod{ 0u };
        int32_t   tx0 = 0, ty0 = 0, tx1 = 0, ty1 = 0; // surface-local tile rect at `lod` (exclusive)
    };
    std::vector<Touched> touched;
};

// Interface queried by pure `compile_frame` so compiler has zero D3D dependency
struct PageResolver {
    virtual TilePageFacts resolve_color(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept = 0;
    virtual TilePageFacts resolve_mask(SurfaceId sid, Lod want_lod, TileXY tile) const noexcept = 0;
    virtual PageRef       find_memo(ContentKey key) const noexcept = 0;
    virtual PageRef       reserve_memo(ContentKey key) noexcept = 0;
    virtual bool          frame_tile_matches(TileXY tile, Lod lod, ContentKey root_key) const noexcept = 0;
    // M1/M2/M3 (I-MEMO-PIN, I-MEMO-REQ). Defaults keep headless mocks compiling and behaving as before.
    // peek_memo: lookup with no recency touch and no pin (prefix scan candidates that may not be used).
    virtual PageRef       peek_memo(ContentKey key) const noexcept { return find_memo(key); }
    // pin_memo: the merge pass marks a memo an op of this plan reads, so no reserve_memo of the plan evicts it.
    virtual void          pin_memo(PageRef ref) noexcept { (void)ref; }
    // memo_evictable: slots a reserve_memo of this plan may still take (free + not pinned this frame).
    virtual uint32_t      memo_evictable() const noexcept { return UINT32_MAX; }
    // Required ResampleCS outputs (write-once / read-once when the transform animates): the pool recycles these
    // ephemeral slots first instead of evicting persistent prefix / folder memos. Default: a plain reserve.
    virtual PageRef       reserve_memo_ephemeral(ContentKey key) noexcept { return reserve_memo(key); }
    virtual ~PageResolver() = default;
};

struct PlannedResample {
    ContentKey     key{};
    PageRef        dst_memo{};
    SurfaceId      src_sid{};
    Lod            src_lod{ 0u };
    int32_t        src_tx0 = 0, src_ty0 = 0, src_tx1 = 0, src_ty1 = 0;
    int32_t        src_w   = 0, src_h   = 0;
    int32_t        src_tiles_x = 0, src_tiles_y = 0;
    LayerAffine2x3 inv_local{}; // dst tile local pixel (px+0.5, py+0.5) -> src_lod offscreen pixel
    bool           use_nearest = false;
    // PR 4: projective row of the normalized inverse homography (inv_local holds rows 0..1, inv_m8 == 1).
    bool           projective  = false;
    bool           w_neg       = false;
    double         inv_m6 = 0.0, inv_m7 = 0.0;
};

// The GPU job transform fields of a planned resample (ResampleJobGpu flags + inv_m0..inv_m7).
inline void fill_resample_job_xform(const PlannedResample& pr, ResampleJobGpu& jg) noexcept {
    jg.flags  = (pr.use_nearest ? kResampleFlagNearest : 0u) |
                (pr.projective ? kResampleFlagProjective : 0u) |
                ((pr.projective && pr.w_neg) ? kResampleFlagWNeg : 0u);
    jg.inv_m0 = static_cast<float>(pr.inv_local.a);
    jg.inv_m1 = static_cast<float>(pr.inv_local.b);
    jg.inv_m2 = static_cast<float>(pr.inv_local.tx);
    jg.inv_m3 = static_cast<float>(pr.inv_local.c);
    jg.inv_m4 = static_cast<float>(pr.inv_local.d);
    jg.inv_m5 = static_cast<float>(pr.inv_local.ty);
    jg.inv_m6 = pr.projective ? static_cast<float>(pr.inv_m6) : 0.0f;
    jg.inv_m7 = pr.projective ? static_cast<float>(pr.inv_m7) : 0.0f;
}

struct TileProgram {
    TileXY     tile{ 0, 0 };
    ContentKey root_key{};
    uint32_t   op_begin = 0u;
    uint32_t   op_count = 0u;
    bool       exact    = true;
};

struct FramePlan;
inline void note_stale(FramePlan& plan, SurfaceId sid, Lod lod, TileXY tile) noexcept;
static constexpr size_t kMaxMatReqs = 4096u; // per-frame cap on recorded MaterializeReqs (has_stale is exact)

struct FramePlan {
    std::vector<TileOp>          ops;
    std::vector<TileProgram>     programs;
    std::vector<StreamWant>      wants;
    std::vector<PlannedResample> resamples;
    std::vector<MaterializeReq>  mat_reqs;   // PR 1C: Stale CspLazy tiles seen by the compiler (I-LAZY-OCC)
    std::vector<uint32_t>        solid_palette; // I-SOLID-PAL: BGRA of every PageKind::Solid index in `ops`
    bool                         has_stale           = false;
    bool                         has_missing_content = false; // deferred wants, missing/coarser stale tiles, or memo exhaustion
    uint32_t                     tiles_skipped_root_hit = 0u;
    uint32_t                     tiles_prefix_memo_hit  = 0u;
    uint32_t                     tiles_folder_memo_hit  = 0u;
    uint32_t                     tiles_occluded_ops     = 0u;
    bool                         all_exact              = true;
    bool                         memo_exhausted         = false;
    bool                         solid_palette_exhausted = false; // implies memo_exhausted (split the window)
    uint32_t                     memo_need_slots        = 0u; // M4: pinned + required memo slots of this plan
    uint32_t                     memo_saves_dropped     = 0u; // M3: optional saves dropped to keep required room

    void clear() noexcept {
        ops.clear();
        programs.clear();
        wants.clear();
        resamples.clear();
        mat_reqs.clear();
        solid_palette.clear();
        has_stale              = false;
        has_missing_content    = false;
        tiles_skipped_root_hit = 0u;
        tiles_prefix_memo_hit  = 0u;
        tiles_folder_memo_hit  = 0u;
        tiles_occluded_ops     = 0u;
        all_exact              = true;
        memo_exhausted         = false;
        solid_palette_exhausted = false;
        memo_need_slots        = 0u;
        memo_saves_dropped     = 0u;
    }
};

// M4: adaptive window strip count from measured memo demand.
//  * exhausted: double (at least 2, at most win_rows).
//  * otherwise, every kStripProbeFrames frames, halve only when the demand would fit in half as many
//    strips with 15% to spare: need_slots * 115 <= cap_slots * 100 * (cur / 2). Constant demand above that
//    line holds the hint, so it never cycles 2 -> 1 -> exhaust -> 2.
// need_slots is the whole-window demand (pinned + required, summed over strips).
static constexpr uint32_t kStripProbeFrames = 60u;
struct StripHintIn {
    uint32_t cur        = 1u;
    uint32_t win_rows   = 1u;
    uint32_t probe_cnt  = 0u;
    bool     exhausted  = false;
    uint32_t need_slots = 0u;
    uint32_t cap_slots  = 0u;
};
struct StripHintOut {
    uint32_t hint      = 1u;
    uint32_t probe_cnt = 0u;
};
constexpr StripHintOut next_strip_hint(const StripHintIn& in) noexcept {
    const uint32_t rows = (in.win_rows < 1u) ? 1u : in.win_rows;
    const uint32_t cur  = (in.cur < 1u) ? 1u : ((in.cur > rows) ? rows : in.cur);
    if (in.exhausted) {
        const uint64_t dbl  = static_cast<uint64_t>(cur) * 2ULL;
        const uint64_t want = (dbl < 2ULL) ? 2ULL : dbl;
        return StripHintOut{ static_cast<uint32_t>((want > rows) ? rows : want), 0u };
    }
    if (cur <= 1u) return StripHintOut{ 1u, 0u };
    const uint32_t probe = in.probe_cnt + 1u;
    if (probe < kStripProbeFrames) return StripHintOut{ cur, probe };
    const uint32_t half = cur / 2u;
    const bool fits_half = static_cast<uint64_t>(in.need_slots) * 115ULL <=
                           static_cast<uint64_t>(in.cap_slots) * 100ULL * static_cast<uint64_t>(half);
    return StripHintOut{ fits_half ? ((half < 1u) ? 1u : half) : cur, 0u };
}
static_assert(next_strip_hint(StripHintIn{ 1u, 6u, 0u, true, 0u, 576u }).hint == 2u, "M4: exhaustion doubles");
static_assert(next_strip_hint(StripHintIn{ 4u, 6u, 0u, true, 0u, 576u }).hint == 6u, "M4: capped at win_rows");
static_assert(next_strip_hint(StripHintIn{ 2u, 6u, 59u, false, 600u, 576u }).hint == 2u, "M4: holds near cap");
static_assert(next_strip_hint(StripHintIn{ 2u, 6u, 59u, false, 200u, 576u }).hint == 1u, "M4: halves well below");

inline void note_stale(FramePlan& plan, SurfaceId sid, Lod lod, TileXY tile) noexcept {
    plan.has_stale = true;
    if (plan.mat_reqs.size() < kMaxMatReqs) plan.mat_reqs.push_back(MaterializeReq{ sid, lod, tile });
}

// Tracks rolling prefix hashes across frames so static prefixes & static folders
// are memoized ONLY once they appear unchanged across >= 2 frames (zero wasted memo writes
// on single-frame transient states, instant hit on frame 1..239!).
struct MemoHistory {
    // Per tile (packed (ty<<16)|tx), last frame's depth-0 prefix ContentKey after each top-level item
    struct TileHist {
        std::vector<ContentKey> prefix_keys;
        std::vector<ContentKey> folder_keys;
    };
    Lod                                       lod{ 0u };
    uint64_t                                  doc_id = 0ULL;
    std::unordered_map<uint32_t, TileHist>    by_tile;

    void reset(uint64_t doc, Lod l) noexcept {
        doc_id = doc;
        lod    = l;
        by_tile.clear();
    }

    static uint32_t pack_xy(TileXY t) noexcept {
        return (static_cast<uint32_t>(static_cast<uint16_t>(t.y)) << 16) |
               static_cast<uint32_t>(static_cast<uint16_t>(t.x));
    }
};

// ============================================================================
// Pure Helpers: Integer Floor Div & Hashing
// ============================================================================

inline int32_t floor_div_pow2(int32_t v, int32_t shift) noexcept {
    return v >> shift; // arithmetic shift right in C++20 is exact floor division by 2^shift!
}
// N (Section 3.5): the window's canvas rect at LOD k clipped to the canvas and the cache extent, in canonical local px.
inline bool canon_window_need(const CanonLayerRef& ref, const ViewWindow& win,
                              int32_t& lx0, int32_t& ly0, int32_t& lx1, int32_t& ly1) noexcept {
    lx0 = ly0 = lx1 = ly1 = 0;
    if (win.empty() || win.lod.k != ref.lod_k || ref.lod_k > kMaxLod) return false;
    const uint8_t k = ref.lod_k;
    const int32_t B = kCanonBias0 >> k;
    const int32_t cox = floor_div_pow2(ref.cache_ox, k), coy = floor_div_pow2(ref.cache_oy, k);
    const int32_t X0 = std::max<int32_t>({ static_cast<int32_t>(win.t0.x) * kTileSize, 0, cox });
    const int32_t Y0 = std::max<int32_t>({ static_cast<int32_t>(win.t0.y) * kTileSize, 0, coy });
    const int32_t X1 = std::min<int32_t>({ static_cast<int32_t>(win.t1.x) * kTileSize, win.canvas_w_lod, cox + ref.cache_w_lod });
    const int32_t Y1 = std::min<int32_t>({ static_cast<int32_t>(win.t1.y) * kTileSize, win.canvas_h_lod, coy + ref.cache_h_lod });
    if (X1 <= X0 || Y1 <= Y0) return false;
    lx0 = X0 - ref.split.dx + B; ly0 = Y0 - ref.split.dy + B;
    lx1 = X1 - ref.split.dx + B; ly1 = Y1 - ref.split.dy + B;
    const int32_t span = kCanonSpanPx0 >> k;
    if (lx0 < 0 || ly0 < 0 || lx1 > span || ly1 > span) return false;
    return true;
}

// Coverage of N over every canonical tile it touches. `cover_of(TileXY, CanonCover&)` returns false for a tile with no
// page. Uncovered parts are mapped back to the level-k cache tiles that hold them (out_tiles, distinct). Returns true
// when N is fully covered (out_tiles empty).
template <typename CoverFn>
inline bool canon_collect_missing(const CanonLayerRef& ref, const ViewWindow& win, CoverFn&& cover_of,
                                  std::vector<TileXY>& out_tiles) {
    out_tiles.clear();
    int32_t lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
    if (!canon_window_need(ref, win, lx0, ly0, lx1, ly1)) return true;
    const uint8_t k = ref.lod_k;
    const int32_t B = kCanonBias0 >> k;
    const int32_t cox = floor_div_pow2(ref.cache_ox, k), coy = floor_div_pow2(ref.cache_oy, k);
    const int32_t ctx_n = (ref.cache_w_lod + kTileSize - 1) / kTileSize, cty_n = (ref.cache_h_lod + kTileSize - 1) / kTileSize;
    auto add_local_rect = [&](int32_t mx0, int32_t my0, int32_t mx1, int32_t my1) {
        // local -> cache px: x = l + d - B - cox
        const int32_t x0 = mx0 + ref.split.dx - B - cox, x1 = mx1 + ref.split.dx - B - cox;
        const int32_t y0 = my0 + ref.split.dy - B - coy, y1 = my1 + ref.split.dy - B - coy;
        const int32_t tx0 = std::max<int32_t>(0, floor_div_pow2(x0, 8u)), tx1 = std::min<int32_t>(ctx_n, floor_div_pow2(x1 - 1, 8u) + 1);
        const int32_t ty0 = std::max<int32_t>(0, floor_div_pow2(y0, 8u)), ty1 = std::min<int32_t>(cty_n, floor_div_pow2(y1 - 1, 8u) + 1);
        for (int32_t ty = ty0; ty < ty1; ++ty) {
            for (int32_t tx = tx0; tx < tx1; ++tx) {
                const TileXY t{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                if (std::find_if(out_tiles.begin(), out_tiles.end(), [&](const TileXY& e) { return e.x == t.x && e.y == t.y; }) == out_tiles.end()) {
                    out_tiles.push_back(t);
                }
            }
        }
    };
    for (int32_t cty = ly0 >> 8; cty <= ((ly1 - 1) >> 8); ++cty) {
        for (int32_t ctx = lx0 >> 8; ctx <= ((lx1 - 1) >> 8); ++ctx) {
            const int32_t tx0p = ctx << 8, ty0p = cty << 8;
            const CanonRect need{ static_cast<int16_t>(std::max(lx0, tx0p) - tx0p), static_cast<int16_t>(std::max(ly0, ty0p) - ty0p),
                                  static_cast<int16_t>(std::min(lx1, tx0p + 256) - tx0p), static_cast<int16_t>(std::min(ly1, ty0p + 256) - ty0p) };
            CanonCover cv{};
            const bool has = cover_of(TileXY{ static_cast<int16_t>(ctx), static_cast<int16_t>(cty) }, cv);
            CanonRect miss{};
            if (has && canon_cover_test(cv, need, &miss)) continue;
            if (!has) miss = need;
            add_local_rect(tx0p + miss.x0, ty0p + miss.y0, tx0p + miss.x1, ty0p + miss.y1);
        }
    }
    return out_tiles.empty();
}

// Virtual canonical surface (Section 3.8): origin Canon3D, num_levels = real.num_levels, levels[j] valid with
// w = h = kCanonSpanPx0 >> j, offscreen = te_beg = nullptr, format_sig = real's, def_fill = 0, occupancy = the shared
// full 256 x 256 pyramid, bbox = this frame's cache extent in local Level-0 px, pose_key = space_key.
inline std::shared_ptr<const OccPyramid> canon_shared_occ() {
    static const std::shared_ptr<const OccPyramid> s_occ = OccPyramid::all(kCanonSpanPx0 / kTileSize, kCanonSpanPx0 / kTileSize);
    return s_occ;
}
inline SurfaceDesc make_canon_surface(const SurfaceDesc& real, uint64_t space_key, const CanonSplit& split, uint8_t lod_k,
                                      int32_t cache_ox, int32_t cache_oy) {
    SurfaceDesc sd{};
    sd.stable_key = pose_page_key(real.stable_key, space_key); // never a CSP pointer
    sd.is_mask    = false;
    sd.num_levels = static_cast<uint8_t>(std::min<uint32_t>(real.num_levels, kMaxLod + 1u));
    sd.def_fill   = 0u;
    for (uint32_t j = 0u; j < sd.num_levels; ++j) {
        SurfaceLevelInfo& li = sd.levels[j];
        li.offscreen  = nullptr;
        li.te_beg     = nullptr;
        li.w          = kCanonSpanPx0 >> j;
        li.h          = kCanonSpanPx0 >> j;
        li.tiles_x    = (kCanonSpanPx0 >> j) / kTileSize;
        li.tiles_y    = (kCanonSpanPx0 >> j) / kTileSize;
        li.def_fill   = 0u;
        li.format_sig = real.levels[0].format_sig;
        li.valid      = true;
    }
    sd.occ = canon_shared_occ();
    const int32_t s = 1 << std::min<uint32_t>(lod_k, kMaxLod);
    const int32_t l0w = real.levels[0].w, l0h = real.levels[0].h;
    sd.bbox_x0 = std::clamp<int32_t>(cache_ox - s * split.dx + kCanonBias0, 0, kCanonSpanPx0);
    sd.bbox_y0 = std::clamp<int32_t>(cache_oy - s * split.dy + kCanonBias0, 0, kCanonSpanPx0);
    sd.bbox_x1 = std::clamp<int32_t>(cache_ox - s * split.dx + kCanonBias0 + l0w, 0, kCanonSpanPx0);
    sd.bbox_y1 = std::clamp<int32_t>(cache_oy - s * split.dy + kCanonBias0 + l0h, 0, kCanonSpanPx0);
    sd.origin     = SurfaceOrigin::Canon3D;
    sd.lazy_flags = 0u;
    sd.layer_ptr  = real.layer_ptr;
    sd.layer_ctrl = real.layer_ctrl;
    sd.lazy_ox    = 0;
    sd.lazy_oy    = 0;
    sd.pose_key   = space_key;
    return sd;
}

// Display translation U (Section 3.2): integer U = s * d for exact frames, sub-pixel display off, or phase-class mode;
// U = t (Path A, Keys) for a fractional phase-locked frame with sub-pixel display on.
inline LayerAffine2x3 canon_display_affine(const CanonLayerRef& ref) noexcept {
    const double s = static_cast<double>(1 << std::min<uint32_t>(ref.lod_k, kMaxLod));
    if (ref.subpixel_disp) return LayerAffine2x3::translation(ref.tx, ref.ty);
    return LayerAffine2x3::translation(s * static_cast<double>(ref.split.dx), s * static_cast<double>(ref.split.dy));
}


inline ContentKey finish_key(const DualHasher128& h) noexcept {
    return ContentKey{ h.a, h.b };
}

inline void hash_double(DualHasher128& h, double v) noexcept {
    if (v == 0.0) v = 0.0; // normalize -0.0
    uint64_t bits = 0ULL;
    std::memcpy(&bits, &v, 8u);
    h.add_u64(bits);
}

// ============================================================================
// PR 3B: ProxyFx (leaf layer effects) — pure identity / halo / occupancy helpers
// ============================================================================

// Order-sensitive hash of every ProxyFx layer's fx_key (0 = none). build_scene folds it into colorize_hash, so any
// Border / Watercolor / Tone / Extract Line / Layer Color edit forces reuse-miss bit 10 and fails the pre-plan
// match (I-KEY-COMPLETE); per-tile TileIdentity(ProxyFx) carries the same key, so PagePool pages miss too.
inline uint64_t scene_fx_hash(const FrameScene& s) noexcept {
    uint64_t h = 0ULL;
    for (size_t i = 0; i < s.proxy_fx.size(); ++i) {
        const uint64_t k = s.proxy_fx[i].fx_key;
        h ^= (k + 0x9E3779B97F4A7C15ULL + (static_cast<uint64_t>(i) << 6) + (h >> 2));
        h *= 0x100000001B3ULL;
        h ^= s.proxy_fx[i].layer_ptr * 0xBF58476D1CE4E5B9ULL;
    }
    return h;
}

// Key of one effect layer: canonical PWLayerEffectInfo parameter hash x layer color props (never 0).
constexpr uint64_t proxy_fx_key(uint64_t fx_param_hash, uint64_t color_props_key) noexcept {
    uint64_t h = 0x50524F5859465831ULL; // "PROXYFX1"
    h ^= fx_param_hash; h *= 0x100000001B3ULL; h ^= h >> 31;
    h ^= color_props_key; h *= 0x100000001B3ULL; h ^= h >> 29;
    return h | 1ULL;
}

// A ProxyFx raster as the base of a Clip-to-Layer-Below group: CSP's clip-base coupling with the effect tail is
// not verified -> the frame stays Stock (clipped effect layers themselves are refused by classify_leaf_fx).
inline bool proxy_fx_clip_base_needs_stock(const FrameScene& s, const SurfaceTable& surfaces) noexcept {
    for (size_t i = 0; i + 1u < s.layers.size(); ++i) {
        const LayerState& b = s.layers[i];
        if (b.kind != NodeKind::Raster) continue;
        const SurfaceDesc* sd = surfaces.get(b.color);
        if (!sd || !sd->is_proxy_fx()) continue;
        if ((s.layers[i + 1u].flags & kNodeClipped) != 0u) return true;
    }
    return false;
}

// Source tile range (layer-local, at `lod`, inclusive-exclusive, clamped to the source grid) that can influence
// canvas tile `tile` of a ProxyFx surface: (tile rect (+) halo) translated by -layer offset.
struct ProxySrcRange { int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; bool empty() const noexcept { return x1 <= x0 || y1 <= y0; } };
inline ProxySrcRange proxy_fx_src_range(const SurfaceDesc& fx, const SurfaceDesc& src, Lod lod, TileXY tile) noexcept {
    ProxySrcRange r{};
    const uint8_t k = (lod.k <= kMaxLod) ? lod.k : kMaxLod;
    const int32_t halo = std::max<int32_t>(0, fx.fx_halo[k]);
    const int32_t ox = floor_div_pow2(fx.lazy_ox, k);
    const int32_t oy = floor_div_pow2(fx.lazy_oy, k);
    const int32_t px0 = static_cast<int32_t>(tile.x) * kTileSize - halo - ox;
    const int32_t py0 = static_cast<int32_t>(tile.y) * kTileSize - halo - oy;
    const int32_t px1 = (static_cast<int32_t>(tile.x) + 1) * kTileSize + halo - ox; // exclusive
    const int32_t py1 = (static_cast<int32_t>(tile.y) + 1) * kTileSize + halo - oy;
    const int32_t l0w = src.levels[0].w, l0h = src.levels[0].h;
    const int32_t lw = std::max<int32_t>(1, (l0w + (1 << k) - 1) >> k);
    const int32_t lh = std::max<int32_t>(1, (l0h + (1 << k) - 1) >> k);
    const int32_t tx_n = (lw + kTileSize - 1) / kTileSize;
    const int32_t ty_n = (lh + kTileSize - 1) / kTileSize;
    r.x0 = std::clamp<int32_t>(floor_div_pow2(px0, 8), 0, tx_n);
    r.y0 = std::clamp<int32_t>(floor_div_pow2(py0, 8), 0, ty_n);
    r.x1 = std::clamp<int32_t>(floor_div_pow2(px1 - 1, 8) + 1, r.x0, tx_n);
    r.y1 = std::clamp<int32_t>(floor_div_pow2(py1 - 1, 8) + 1, r.y0, ty_n);
    return r;
}

// TileIdentity(ProxyFx) = H(layer_ptr, fx_key, lod, tile_xy, layer_off, halo, union of source tile identities in
// tile (+) halo_px). `peek(sid_desc, lod, tile, TileIdentity&) -> bool` is the source's lock-free identity probe
// (zero CSP calls). Returns false when no source tile in the neighbourhood has pixels (the effect tile is empty).
template <typename PeekFn>
inline bool proxy_fx_tile_identity(const SurfaceDesc& fx, const SurfaceDesc& src, Lod lod, TileXY tile,
                                   PeekFn&& peek, TileIdentity& out) noexcept {
    out = TileIdentity{};
    if (!fx.is_proxy_fx() || tile.x < 0 || tile.y < 0) return false;
    const ProxySrcRange r = proxy_fx_src_range(fx, src, lod, tile);
    DualHasher128 h;
    h.add_u64(0x50524F5859494431ULL); // "PROXYID1"
    h.add_u64(fx.layer_ptr);
    h.add_u64(fx.fx_key);
    h.add_u32(lod.k);
    h.add_u32((static_cast<uint32_t>(static_cast<uint16_t>(tile.y)) << 16) | static_cast<uint16_t>(tile.x));
    h.add_u32(static_cast<uint32_t>(fx.lazy_ox));
    h.add_u32(static_cast<uint32_t>(fx.lazy_oy));
    h.add_u32(static_cast<uint32_t>(fx.fx_halo[(lod.k <= kMaxLod) ? lod.k : kMaxLod]));
    bool any = false;
    for (int32_t sy = r.y0; sy < r.y1; ++sy) {
        for (int32_t sx = r.x0; sx < r.x1; ++sx) {
            TileIdentity sid{};
            if (!src.tile_occupied_at_lod(lod.k, sx, sy)) continue;
            if (!peek(src, lod, TileXY{ static_cast<int16_t>(sx), static_cast<int16_t>(sy) }, sid)) continue;
            any = true;
            h.add_u32((static_cast<uint32_t>(static_cast<uint16_t>(sy)) << 16) | static_cast<uint16_t>(sx));
            h.add_u64(reinterpret_cast<uintptr_t>(sid.te));
            h.add_u64(sid.tb_ptr);
            h.add_u64(sid.tb_ctrl);
            h.add_u64(sid.epoch);
            h.add_u32(sid.format_sig);
        }
    }
    if (!any) return false;
    const ContentKey k = finish_key(h);
    out.te         = nullptr;
    out.tb_ptr     = static_cast<uintptr_t>(k.lo);
    out.tb_ctrl    = static_cast<uintptr_t>(k.hi);
    out.epoch      = fx.fx_key;
    out.format_sig = 0x50465831u; // "PFX1"
    return true;
}

// Logical occupancy of a ProxyFx surface (canvas grid): at EVERY LOD k, each canvas tile within fx_halo[k] lod-px of
// an occupied source tile at LOD k (layer offset applied), clamped to the canvas — the halo is dilated per LOD (it is
// measured in mip pixels), then OR-reduced so coarser levels stay conservative. Halo tiles outside the strokes are
// therefore never culled at any zoom.
inline std::shared_ptr<const OccPyramid> build_proxy_fx_occupancy(const SurfaceDesc& src, int32_t ox, int32_t oy,
                                                                  const int16_t (&halo)[kMaxLod + 1u],
                                                                  int32_t canvas_w, int32_t canvas_h) {
    const int32_t ctx = std::max<int32_t>(1, (canvas_w + kTileSize - 1) / kTileSize);
    const int32_t cty = std::max<int32_t>(1, (canvas_h + kTileSize - 1) / kTileSize);
    // Per-level canvas bitsets (level k grid = ceil(ctx / 2^k) x ceil(cty / 2^k)).
    std::vector<std::vector<uint8_t>> lv(kMaxLod + 1u);
    for (uint32_t k = 0u; k <= kMaxLod; ++k) {
        const int32_t cw = std::max<int32_t>(1, (ctx + (1 << k) - 1) >> k), ch = std::max<int32_t>(1, (cty + (1 << k) - 1) >> k);
        lv[k].assign(static_cast<size_t>(cw) * static_cast<size_t>(ch), 0u);
        const int32_t h  = std::max<int32_t>(0, halo[k]);
        const int32_t ok = floor_div_pow2(ox, static_cast<int32_t>(k)), okk = floor_div_pow2(oy, static_cast<int32_t>(k));
        const int32_t sw = std::max<int32_t>(1, (src.levels[0].tiles_x + (1 << k) - 1) >> k);
        const int32_t sh = std::max<int32_t>(1, (src.levels[0].tiles_y + (1 << k) - 1) >> k);
        for (int32_t sy = 0; sy < sh; ++sy) {
            for (int32_t sx = 0; sx < sw; ++sx) {
                if (!src.tile_occupied_at_lod(static_cast<uint8_t>(k), sx, sy)) continue;
                const int32_t px0 = sx * kTileSize + ok - h, py0 = sy * kTileSize + okk - h;
                const int32_t px1 = (sx + 1) * kTileSize + ok + h, py1 = (sy + 1) * kTileSize + okk + h;
                const int32_t tx0 = std::clamp<int32_t>(floor_div_pow2(px0, 8), 0, cw);
                const int32_t ty0 = std::clamp<int32_t>(floor_div_pow2(py0, 8), 0, ch);
                const int32_t tx1 = std::clamp<int32_t>(floor_div_pow2(px1 - 1, 8) + 1, tx0, cw);
                const int32_t ty1 = std::clamp<int32_t>(floor_div_pow2(py1 - 1, 8) + 1, ty0, ch);
                for (int32_t y = ty0; y < ty1; ++y) {
                    for (int32_t x = tx0; x < tx1; ++x) lv[k][static_cast<size_t>(y) * static_cast<size_t>(cw) + static_cast<size_t>(x)] = 1u;
                }
            }
        }
    }
    return OccPyramid::from_level_fn(ctx, cty, [&](uint8_t k, int32_t tx, int32_t ty) {
        const int32_t cw = std::max<int32_t>(1, (ctx + (1 << k) - 1) >> k);
        return lv[k][static_cast<size_t>(ty) * static_cast<size_t>(cw) + static_cast<size_t>(tx)] != 0u;
    });
}

// Build the canvas-aligned ProxyFx SurfaceDesc of an effect layer whose source color surface is `src`.
inline SurfaceDesc make_proxy_fx_surface(const SurfaceDesc& src, SurfaceId src_sid, uintptr_t layer_ptr, uintptr_t layer_ctrl,
                                         int32_t ox, int32_t oy, uint64_t fx_key, const FxInfoParams& prm,
                                         int32_t canvas_w, int32_t canvas_h) {
    SurfaceDesc sd{};
    sd.stable_key = (static_cast<uint64_t>(layer_ptr) * 0x9E3779B97F4A7C15ULL) ^ 0x50524F5859465800ULL; // never a CSP ptr
    sd.is_mask    = false;
    sd.num_levels = 1u;
    sd.def_fill   = 0u;
    sd.levels[0].w       = canvas_w;
    sd.levels[0].h       = canvas_h;
    sd.levels[0].tiles_x = std::max<int32_t>(1, (canvas_w + kTileSize - 1) / kTileSize);
    sd.levels[0].tiles_y = std::max<int32_t>(1, (canvas_h + kTileSize - 1) / kTileSize);
    sd.levels[0].valid   = true;
    sd.levels[0].format_sig = 4u; // straight BGRA (rbpp 4) as read back from the scratch offscreen
    sd.origin     = SurfaceOrigin::ProxyFx;
    sd.layer_ptr  = layer_ptr;
    sd.layer_ctrl = layer_ctrl;
    sd.lazy_ox    = ox;
    sd.lazy_oy    = oy;
    sd.fx_src     = src_sid;
    sd.fx_src_desc = std::make_shared<const SurfaceDesc>(src);
    sd.fx_key     = fx_key;
    sd.fx_src_levels = src.num_levels;
    for (uint32_t k = 0u; k <= kMaxLod; ++k) {
        sd.fx_halo[k] = static_cast<int16_t>(std::min<int32_t>(fx_halo_px(prm, k), 4096));
    }
    sd.occ = build_proxy_fx_occupancy(src, ox, oy, sd.fx_halo, canvas_w, canvas_h);
    // Level-0 pixel AABB: source AABB + offset, dilated by the halo, clamped to the canvas.
    const int32_t h = sd.fx_halo[0];
    if (src.bbox_x1 > src.bbox_x0 && src.bbox_y1 > src.bbox_y0) {
        sd.bbox_x0 = std::clamp<int32_t>(src.bbox_x0 + ox - h, 0, canvas_w);
        sd.bbox_y0 = std::clamp<int32_t>(src.bbox_y0 + oy - h, 0, canvas_h);
        sd.bbox_x1 = std::clamp<int32_t>(src.bbox_x1 + ox + h, sd.bbox_x0, canvas_w);
        sd.bbox_y1 = std::clamp<int32_t>(src.bbox_y1 + oy + h, sd.bbox_y0, canvas_h);
    }
    return sd;
}

// Canvas-space rect (at `lod`) of one ProxyFx tile, clamped to the canvas at that LOD (CompositeLayerFx a7).
inline bool proxy_fx_tile_rect(int32_t canvas_w, int32_t canvas_h, Lod lod, TileXY tile, int32_t out_rect[4]) noexcept {
    const uint8_t k = (lod.k <= kMaxLod) ? lod.k : kMaxLod;
    const int32_t cw = std::max<int32_t>(1, (canvas_w + (1 << k) - 1) >> k);
    const int32_t ch = std::max<int32_t>(1, (canvas_h + (1 << k) - 1) >> k);
    out_rect[0] = std::clamp<int32_t>(static_cast<int32_t>(tile.x) * kTileSize, 0, cw);
    out_rect[1] = std::clamp<int32_t>(static_cast<int32_t>(tile.y) * kTileSize, 0, ch);
    out_rect[2] = std::clamp<int32_t>((static_cast<int32_t>(tile.x) + 1) * kTileSize, 0, cw);
    out_rect[3] = std::clamp<int32_t>((static_cast<int32_t>(tile.y) + 1) * kTileSize, 0, ch);
    return out_rect[2] > out_rect[0] && out_rect[3] > out_rect[1];
}

// ============================================================================
// Pure Frame Compiler: FrameScene -> Per-Tile Culled Bytecode + Merkle Memos
// ============================================================================

struct CompileOptions {
    bool     enable_memo          = true;
    bool     enable_occlusion     = true;
    bool     enable_root_skip     = true;
    bool     premul_output        = true;
    // I-KEY-COMPLETE: folded into every tile root key (frame keys / root skip). The engine stamps the
    // FrameWindow origin; the renderer stamps FeaturePolicy::policy_hash().
    TileXY   frame_origin{ 0, 0 };
    uint64_t policy_hash          = 0ULL;
};

namespace detail {

struct LayerPrecomp {
    bool           valid     = false;
    bool           is_affine = false;
    uint8_t        src_lod   = 0u;
    int32_t        sw        = 0;
    int32_t        sh        = 0;
    int32_t        stx_tot   = 0;
    int32_t        sty_tot   = 0;
    double         inv_src_s = 1.0;
    LayerAffine2x3 inv0{};
    bool           is_homog          = false;      // PR 4: projective keyframe (inv0 unused, hinv0 holds the inverse)
    bool           nearest           = false;      // PR 4: kNodeResampleNearest
    bool           has_path_b_origin = false;      // Pure integer affine translation routed directly via Path B
    int32_t        path_b_ox_lod     = 0;
    int32_t        path_b_oy_lod     = 0;
    LayerHomography3x3 hinv0{};           // PR 4: exact inverse of the forward homography (w-sign preserved)
    int32_t        dst_tx0   =  1;
    int32_t        dst_ty0   =  1;
    int32_t        dst_tx1   = -1;
    int32_t        dst_ty1   = -1;

    bool overlaps_tile(TileXY t) const noexcept {
        return valid && t.x >= dst_tx0 && t.x <= dst_tx1 && t.y >= dst_ty0 && t.y <= dst_ty1;
    }
};

// Pure helper: detects a pure 2D translation affine whose effective origin (ls.ox + tx, ls.oy + ty)
// lands on an exact integer pixel at composite LOD `out_lod`. Routing these via Path B produces
// bit-identical output to ResampleCS with zero resample jobs and zero memo slots.
inline bool try_affine_exact_int_translate(
    const LayerAffine2x3& fwd0,
    int32_t               ls_ox,
    int32_t               ls_oy,
    uint8_t               out_lod,
    int32_t&              out_ox_lod,
    int32_t&              out_oy_lod
) noexcept {
    if (std::abs(fwd0.a - 1.0) > 1e-6 || std::abs(fwd0.d - 1.0) > 1e-6 ||
        std::abs(fwd0.b)       > 1e-6 || std::abs(fwd0.c)       > 1e-6) {
        return false;
    }
    const double inv_s = 1.0 / static_cast<double>(1 << out_lod);
    const double eff_x = (static_cast<double>(ls_ox) + fwd0.tx) * inv_s;
    const double eff_y = (static_cast<double>(ls_oy) + fwd0.ty) * inv_s;
    if (!std::isfinite(eff_x) || !std::isfinite(eff_y) ||
        std::abs(eff_x) > 1.0e7 || std::abs(eff_y) > 1.0e7) {
        return false;
    }
    const double rx = std::round(eff_x);
    const double ry = std::round(eff_y);
    if (std::abs(eff_x - rx) > 1e-4 || std::abs(eff_y - ry) > 1e-4) {
        return false;
    }
    out_ox_lod = static_cast<int32_t>(rx);
    out_oy_lod = static_cast<int32_t>(ry);
    return true;
}

inline void build_layer_precomp(
    const FrameScene&            scene,
    const SurfaceTable&          surfaces,
    const ViewWindow&            win,
    std::vector<LayerPrecomp>&   out
) {
    // I-PRECOMP-TOTAL: every NodeKind needs a rule below (Paper / AdjustLut = full window (AdjustLut
    // intersected with its mask bboxes), Raster = bbox/affine, folders = union of children).
    // Adding a NodeKind must update kNodeKindCount AND this function.
    static_assert(kNodeKindCount == 6u, "build_layer_precomp: add a precomp rule for the new NodeKind");
    const size_t n = scene.layers.size();
    out.assign(n, LayerPrecomp{});
    if (n == 0u || win.empty()) return;

    const uint8_t lod = win.lod.k;
    const double out_scale = static_cast<double>(1 << lod);
    const double inv_out_scale = 1.0 / out_scale;

    for (size_t i = 0u; i < n; ++i) {
        const LayerState& ls = scene.layers[i];
        LayerPrecomp& lp = out[i];
        if (ls.opacity == 0u) continue;

        if (ls.kind == NodeKind::Paper) {
            lp.valid   = true;
            lp.dst_tx0 = win.t0.x;
            lp.dst_ty0 = win.t0.y;
            lp.dst_tx1 = win.t1.x - 1;
            lp.dst_ty1 = win.t1.y - 1;
            continue;
        }
        if (ls.kind == NodeKind::AdjustLut) {
            // Corrects whatever is below it: every window tile, clipped to each zero-default mask's extent.
            if (!ls.adjust.active()) continue;
            int32_t x0 = win.t0.x, y0 = win.t0.y, x1 = win.t1.x - 1, y1 = win.t1.y - 1;
            for (int m = 0; m < 2; ++m) {
                if (!ls.mask[m].valid()) continue;
                const SurfaceDesc* md = surfaces.get(ls.mask[m]);
                if (!md || md->num_levels == 0u || md->def_fill != 0u) continue;
                if (md->bbox_x1 <= md->bbox_x0 || md->bbox_y1 <= md->bbox_y0) { x1 = x0 - 1; break; } // all-zero mask
                const int32_t mx0 = floor_div_pow2(md->bbox_x0 + ls.mox, lod) - 1;
                const int32_t my0 = floor_div_pow2(md->bbox_y0 + ls.moy, lod) - 1;
                const int32_t mx1 = ((md->bbox_x1 + ls.mox + (1 << lod) - 1) >> lod) + 1;
                const int32_t my1 = ((md->bbox_y1 + ls.moy + (1 << lod) - 1) >> lod) + 1;
                x0 = std::max<int32_t>(x0, floor_div_pow2(mx0, 8));
                y0 = std::max<int32_t>(y0, floor_div_pow2(my0, 8));
                x1 = std::min<int32_t>(x1, floor_div_pow2(mx1, 8));
                y1 = std::min<int32_t>(y1, floor_div_pow2(my1, 8));
            }
            lp.dst_tx0 = x0; lp.dst_ty0 = y0; lp.dst_tx1 = x1; lp.dst_ty1 = y1;
            lp.valid   = (x0 <= x1 && y0 <= y1);
            continue;
        }
        if (ls.kind != NodeKind::Raster) continue;

        const SurfaceDesc* sd = surfaces.get(ls.color);
        if (!sd || sd->num_levels == 0u) continue;

        const int32_t l0_w = sd->levels[0].w;
        const int32_t l0_h = sd->levels[0].h;
        if (l0_w <= 0 || l0_h <= 0) continue;

        const int32_t bx0 = (sd->def_fill != 0u) ? 0    : sd->bbox_x0;
        const int32_t by0 = (sd->def_fill != 0u) ? 0    : sd->bbox_y0;
        const int32_t bx1 = (sd->def_fill != 0u) ? l0_w : sd->bbox_x1;
        const int32_t by1 = (sd->def_fill != 0u) ? l0_h : sd->bbox_y1;
        if (bx1 <= bx0 || by1 <= by0) continue;

        if ((ls.flags & kNodeHasHomography) != 0u) {
            // PR 4: projective keyframe. Exact inverse keeps the w-sign (visible <=> w_inv > 0).
            if (ls.homog_idx >= scene.homographies.size()) continue;
            const LayerHomography3x3& fwd = scene.homographies[ls.homog_idx];
            LayerHomography3x3 inv{};
            if (!fwd.invert(inv)) continue; // degenerate: contributes nothing (lowering rejected it already)
            lp.hinv0 = inv;
            // P2-15: source LOD from the inverse Jacobian at the projected footprint center (per layer).
            double step = 1.0;
            {
                const double scx = 0.5 * static_cast<double>(bx0 + bx1) + ls.ox, scy = 0.5 * static_cast<double>(by0 + by1) + ls.oy;
                double ccx = 0.0, ccy = 0.0, ccw = 0.0;
                if (fwd.map_point(scx, scy, ccx, ccy, ccw)) step = inv.jacobian_step(ccx, ccy) * out_scale;
            }
            uint8_t src_lod = 0u;
            if (std::isfinite(step) && step >= 1.95) {
                int32_t sl = static_cast<int32_t>(std::floor(std::log2(step)));
                const int32_t max_sl = static_cast<int32_t>(std::min<uint8_t>(kMaxLod, sd->num_levels - 1u));
                src_lod = static_cast<uint8_t>(std::clamp<int32_t>(sl, 0, max_sl));
            }
            lp.src_lod   = src_lod;
            lp.inv_src_s = 1.0 / static_cast<double>(1 << src_lod);
            const auto& slvl = sd->levels[src_lod];
            lp.sw      = (slvl.valid && slvl.w > 0) ? slvl.w : std::max<int32_t>(1, (l0_w + (1 << src_lod) - 1) >> src_lod);
            lp.sh      = (slvl.valid && slvl.h > 0) ? slvl.h : std::max<int32_t>(1, (l0_h + (1 << src_lod) - 1) >> src_lod);
            lp.stx_tot = (lp.sw + kTileSize - 1) / kTileSize;
            lp.sty_tot = (lp.sh + kTileSize - 1) / kTileSize;
            lp.is_homog = true;
            lp.nearest  = (ls.flags & kNodeResampleNearest) != 0u;
            // Forward-project the conservative Level-0 occupied bbox (+4 src_lod px Keys bicubic margin).
            const double pad = static_cast<double>(4 << src_lod);
            const double xs[2] = { static_cast<double>(bx0 + ls.ox) - pad, static_cast<double>(bx1 + ls.ox) + pad };
            const double ys[2] = { static_cast<double>(by0 + ls.oy) - pad, static_cast<double>(by1 + ls.oy) + pad };
            double min_cx = 1e30, min_cy = 1e30, max_cx = -1e30, max_cy = -1e30;
            bool all_front = true;
            for (int iy = 0; iy < 2 && all_front; ++iy) {
                for (int ix = 0; ix < 2; ++ix) {
                    double cx = 0.0, cy = 0.0, cw = 0.0;
                    if (!fwd.map_point(xs[ix], ys[iy], cx, cy, cw)) { all_front = false; break; }
                    min_cx = std::min(min_cx, cx); max_cx = std::max(max_cx, cx);
                    min_cy = std::min(min_cy, cy); max_cy = std::max(max_cy, cy);
                }
            }
            if (!all_front || !std::isfinite(min_cx) || !std::isfinite(max_cx) || !std::isfinite(min_cy) || !std::isfinite(max_cy)) {
                // A padded corner crosses the horizon: conservative full window (per-tile w test culls).
                lp.dst_tx0 = win.t0.x; lp.dst_ty0 = win.t0.y;
                lp.dst_tx1 = win.t1.x - 1; lp.dst_ty1 = win.t1.y - 1;
                lp.valid = true;
            } else {
                min_cx *= inv_out_scale; max_cx *= inv_out_scale; min_cy *= inv_out_scale; max_cy *= inv_out_scale;
                const double lim = 1.0e8;
                const int32_t tx0 = floor_div_pow2(static_cast<int32_t>(std::floor(std::clamp(min_cx, -lim, lim))) - 2, 8);
                const int32_t ty0 = floor_div_pow2(static_cast<int32_t>(std::floor(std::clamp(min_cy, -lim, lim))) - 2, 8);
                const int32_t tx1 = floor_div_pow2(static_cast<int32_t>(std::ceil(std::clamp(max_cx, -lim, lim))) + 2, 8);
                const int32_t ty1 = floor_div_pow2(static_cast<int32_t>(std::ceil(std::clamp(max_cy, -lim, lim))) + 2, 8);
                lp.dst_tx0 = std::max<int32_t>(win.t0.x, tx0);
                lp.dst_ty0 = std::max<int32_t>(win.t0.y, ty0);
                lp.dst_tx1 = std::min<int32_t>(win.t1.x - 1, tx1);
                lp.dst_ty1 = std::min<int32_t>(win.t1.y - 1, ty1);
                lp.valid   = (lp.dst_tx0 <= lp.dst_tx1 && lp.dst_ty0 <= lp.dst_ty1);
            }
        } else if ((ls.flags & kNodeHasAffine) != 0u && ls.affine_idx < scene.affines.size()) {
            const LayerAffine2x3& fwd0 = scene.affines[ls.affine_idx];
            int32_t int_ox_lod = 0, int_oy_lod = 0;
            if (sd->def_fill == 0u && (lod == 0u || sd->levels[lod].valid) &&
                try_affine_exact_int_translate(fwd0, ls.ox, ls.oy, lod, int_ox_lod, int_oy_lod)) {
                lp.has_path_b_origin = true;
                lp.path_b_ox_lod     = int_ox_lod;
                lp.path_b_oy_lod     = int_oy_lod;
                const int32_t px0 = floor_div_pow2(bx0, lod) + int_ox_lod - 1;
                const int32_t py0 = floor_div_pow2(by0, lod) + int_oy_lod - 1;
                const int32_t px1 = ((bx1 + (1 << lod) - 1) >> lod) + int_ox_lod + 1;
                const int32_t py1 = ((by1 + (1 << lod) - 1) >> lod) + int_oy_lod + 1;
                lp.dst_tx0 = std::max<int32_t>(win.t0.x, floor_div_pow2(px0, 8));
                lp.dst_ty0 = std::max<int32_t>(win.t0.y, floor_div_pow2(py0, 8));
                lp.dst_tx1 = std::min<int32_t>(win.t1.x - 1, floor_div_pow2(px1, 8));
                lp.dst_ty1 = std::min<int32_t>(win.t1.y - 1, floor_div_pow2(py1, 8));
                lp.valid   = (lp.dst_tx0 <= lp.dst_tx1 && lp.dst_ty0 <= lp.dst_ty1);
                continue;
            }
            const double det = fwd0.a * fwd0.d - fwd0.b * fwd0.c;
            if (!std::isfinite(det) || std::abs(det) < 1e-8) continue;
            const double inv_det = 1.0 / det;
            lp.inv0 = LayerAffine2x3{
                 fwd0.d * inv_det, -fwd0.b * inv_det, (fwd0.b * fwd0.ty - fwd0.d * fwd0.tx) * inv_det,
                -fwd0.c * inv_det,  fwd0.a * inv_det, (fwd0.c * fwd0.tx - fwd0.a * fwd0.ty) * inv_det
            };
            const double step_x = std::hypot(lp.inv0.a * out_scale, lp.inv0.c * out_scale);
            const double step_y = std::hypot(lp.inv0.b * out_scale, lp.inv0.d * out_scale);
            const double step   = std::max(step_x, step_y);
            uint8_t src_lod = 0u;
            if (step >= 1.95) {
                int32_t sl = static_cast<int32_t>(std::floor(std::log2(step)));
                if (sl < 0) sl = 0;
                const int32_t max_sl = static_cast<int32_t>(std::min<uint8_t>(kMaxLod, sd->num_levels - 1u));
                if (sl > max_sl) sl = max_sl;
                src_lod = static_cast<uint8_t>(sl);
            }
            lp.src_lod   = src_lod;
            lp.inv_src_s = 1.0 / static_cast<double>(1 << src_lod);
            const auto& slvl = sd->levels[src_lod];
            lp.sw      = (slvl.valid && slvl.w > 0) ? slvl.w : std::max<int32_t>(1, (l0_w + (1 << src_lod) - 1) >> src_lod);
            lp.sh      = (slvl.valid && slvl.h > 0) ? slvl.h : std::max<int32_t>(1, (l0_h + (1 << src_lod) - 1) >> src_lod);
            lp.stx_tot = (lp.sw + kTileSize - 1) / kTileSize;
            lp.sty_tot = (lp.sh + kTileSize - 1) / kTileSize;
            lp.is_affine = true;

            // Forward-project conservative Level-0 occupied bbox (+4 src_lod px Keys bicubic margin)
            const double pad = static_cast<double>(4 << src_lod);
            const double xs[2] = { static_cast<double>(bx0 + ls.ox) - pad, static_cast<double>(bx1 + ls.ox) + pad };
            const double ys[2] = { static_cast<double>(by0 + ls.oy) - pad, static_cast<double>(by1 + ls.oy) + pad };
            double min_cx = 1e30, min_cy = 1e30, max_cx = -1e30, max_cy = -1e30;
            for (int iy = 0; iy < 2; ++iy) {
                for (int ix = 0; ix < 2; ++ix) {
                    const double cx = (fwd0.a * xs[ix] + fwd0.b * ys[iy] + fwd0.tx) * inv_out_scale;
                    const double cy = (fwd0.c * xs[ix] + fwd0.d * ys[iy] + fwd0.ty) * inv_out_scale;
                    if (cx < min_cx) min_cx = cx;
                    if (cx > max_cx) max_cx = cx;
                    if (cy < min_cy) min_cy = cy;
                    if (cy > max_cy) max_cy = cy;
                }
            }
            if (!std::isfinite(min_cx) || !std::isfinite(max_cx) || !std::isfinite(min_cy) || !std::isfinite(max_cy)) {
                lp.dst_tx0 = win.t0.x; lp.dst_ty0 = win.t0.y;
                lp.dst_tx1 = win.t1.x - 1; lp.dst_ty1 = win.t1.y - 1;
                lp.valid = true;
            } else {
                const int32_t tx0 = floor_div_pow2(static_cast<int32_t>(std::floor(min_cx)) - 2, 8);
                const int32_t ty0 = floor_div_pow2(static_cast<int32_t>(std::floor(min_cy)) - 2, 8);
                const int32_t tx1 = floor_div_pow2(static_cast<int32_t>(std::ceil(max_cx)) + 2, 8);
                const int32_t ty1 = floor_div_pow2(static_cast<int32_t>(std::ceil(max_cy)) + 2, 8);
                lp.dst_tx0 = std::max<int32_t>(win.t0.x, tx0);
                lp.dst_ty0 = std::max<int32_t>(win.t0.y, ty0);
                lp.dst_tx1 = std::min<int32_t>(win.t1.x - 1, tx1);
                lp.dst_ty1 = std::min<int32_t>(win.t1.y - 1, ty1);
                lp.valid   = (lp.dst_tx0 <= lp.dst_tx1 && lp.dst_ty0 <= lp.dst_ty1);
            }
        } else {
            const int32_t ox_lod = floor_div_pow2(ls.ox, lod);
            const int32_t oy_lod = floor_div_pow2(ls.oy, lod);
            const int32_t px0 = floor_div_pow2(bx0, lod) + ox_lod - 1;
            const int32_t py0 = floor_div_pow2(by0, lod) + oy_lod - 1;
            const int32_t px1 = ((bx1 + (1 << lod) - 1) >> lod) + ox_lod + 1;
            const int32_t py1 = ((by1 + (1 << lod) - 1) >> lod) + oy_lod + 1;
            lp.dst_tx0 = std::max<int32_t>(win.t0.x, floor_div_pow2(px0, 8));
            lp.dst_ty0 = std::max<int32_t>(win.t0.y, floor_div_pow2(py0, 8));
            lp.dst_tx1 = std::min<int32_t>(win.t1.x - 1, floor_div_pow2(px1, 8));
            lp.dst_ty1 = std::min<int32_t>(win.t1.y - 1, floor_div_pow2(py1, 8));
            lp.valid   = (lp.dst_tx0 <= lp.dst_tx1 && lp.dst_ty0 <= lp.dst_ty1);
        }
    }

    // Bottom-up conservative union bbox for every folder subtree so empty subtrees cull in O(1)!
    for (size_t ri = n; ri > 0u; --ri) {
        const size_t i = ri - 1u;
        const LayerState& ls = scene.layers[i];
        if (!is_folder_kind(ls.kind) || ls.opacity == 0u) continue;
        const uint32_t sub_end = std::min<uint32_t>(ls.subtree_end, static_cast<uint32_t>(n));
        int32_t ux0 = win.t1.x, uy0 = win.t1.y, ux1 = win.t0.x - 1, uy1 = win.t0.y - 1;
        bool any = false;
        uint32_t ci = static_cast<uint32_t>(i + 1u);
        while (ci < sub_end) {
            const LayerPrecomp& cp = out[ci];
            if (cp.valid) {
                if (!any) {
                    ux0 = cp.dst_tx0; uy0 = cp.dst_ty0; ux1 = cp.dst_tx1; uy1 = cp.dst_ty1;
                    any = true;
                } else {
                    if (cp.dst_tx0 < ux0) ux0 = cp.dst_tx0;
                    if (cp.dst_ty0 < uy0) uy0 = cp.dst_ty0;
                    if (cp.dst_tx1 > ux1) ux1 = cp.dst_tx1;
                    if (cp.dst_ty1 > uy1) uy1 = cp.dst_ty1;
                }
            }
            const LayerState& cls = scene.layers[ci];
            ci = is_folder_kind(cls.kind) ? cls.subtree_end : (ci + 1u);
        }
        if (any) {
            out[i].valid   = true;
            out[i].dst_tx0 = ux0; out[i].dst_ty0 = uy0;
            out[i].dst_tx1 = ux1; out[i].dst_ty1 = uy1;
        }
    }
}

struct DeferredMemoReq {
    ContentKey key{};
    uint32_t   resample_idx = UINT32_MAX; // UINT32_MAX = optional SaveAcc/SaveSrc; else index in PerTileOut::plan.resamples
};

struct ScopeEmitter {
    const FrameScene&                scene;
    const SurfaceTable&              surfaces;
    const ViewWindow&                win;
    const std::vector<LayerPrecomp>& precomp;
    PageResolver&                    resolver;
    const CompileOptions&            opt;
    FramePlan&                       plan;
    TileXY                           tile;
    std::vector<TileOp>&             tile_ops;
    std::vector<DeferredMemoReq>&    deferred_memos;
    bool                             tile_exact = true;
    std::vector<ContentKey>*         new_prefix_keys = nullptr;
    const std::vector<ContentKey>*   prev_prefix_keys = nullptr;
    std::vector<ContentKey>*         new_folder_keys = nullptr;
    const std::vector<ContentKey>*   prev_folder_keys = nullptr;

    // I-SOLID-PAL: tile-local palette index for a uniform colour (remapped to the frame palette in the merge).
    PageRef solid_ref(uint32_t bgra) { return PageRef::solid(intern_solid_recent(plan.solid_palette, bgra)); }
    PageRef color_quad_ref(const TilePageFacts& f) {
        return (f.ref.kind() == PageKind::Solid) ? solid_ref(f.solid_bgra) : f.ref;
    }

    // Emit a Src op for a raster layer (either direct/shifted quad or affine-resampled memo page)
    bool emit_raster_src(
        const LayerState& ls,
        uint32_t          layer_idx,
        DualHasher128&    scope_h,
        bool&             out_opaque_full,
        uint16_t          prio
    ) {
        out_opaque_full = false;
        const LayerPrecomp& lp = precomp[layer_idx];
        if (!lp.overlaps_tile(tile)) return false;

        const SurfaceDesc* sd = surfaces.get(ls.color);
        if (!sd || sd->num_levels == 0u) return false;

        const uint8_t lod = win.lod.k;
        const int32_t tile_px0_lod = static_cast<int32_t>(tile.x) * kTileSize;
        const int32_t tile_py0_lod = static_cast<int32_t>(tile.y) * kTileSize;

        // Path A: 2D Affine / PR 4 projective keyframe -> Derived Memo Page via ResampleCS
        if (lp.is_affine || lp.is_homog) {
            const double out_scale = static_cast<double>(1 << lod);
            const uint8_t src_lod  = lp.src_lod;
            const double inv_src_s = lp.inv_src_s;
            const int32_t sw      = lp.sw;
            const int32_t sh      = lp.sh;
            const int32_t stx_tot = lp.stx_tot;
            const int32_t sty_tot = lp.sty_tot;

            PlannedResample xf{}; // transform fields of this tile's job
            double min_x = 1e30, min_y = 1e30, max_x = -1e30, max_y = -1e30;
            bool full_src = false;
            const double cs[2] = { 0.5, 255.5 };
            if (lp.is_homog) {
                // tile_inv = T_src * H^-1 * T_dst. Both T_* have a positive w-scale, so the visible
                // half-plane (w > 0) of the exact inverse survives composition (see gp_homography.hpp).
                const LayerHomography3x3 t_dst = LayerHomography3x3::scale_translate(
                    out_scale, out_scale, tile_px0_lod * out_scale, tile_py0_lod * out_scale);
                const LayerHomography3x3 t_src = LayerHomography3x3::scale_translate(
                    inv_src_s, inv_src_s, -static_cast<double>(ls.ox) * inv_src_s, -static_cast<double>(ls.oy) * inv_src_s);
                const LayerHomography3x3 tile_inv = LayerHomography3x3::compose(t_src, LayerHomography3x3::compose(lp.hinv0, t_dst));
                HomographyTileJob hj{};
                if (!normalize_tile_homography(tile_inv, hj)) { tile_exact = false; return false; }
                if (hj.corners_front == 0u) return false; // whole tile past the horizon: layer adds nothing here
                xf.projective  = true;
                xf.use_nearest = lp.nearest;
                xf.w_neg       = hj.w_neg;
                xf.inv_local  = LayerAffine2x3{ hj.c[0], hj.c[1], hj.c[2], hj.c[3], hj.c[4], hj.c[5] };
                xf.inv_m6     = hj.c[6];
                xf.inv_m7     = hj.c[7];
                if (hj.corners_front == 4u) {
                    // w > 0 on the whole (convex) tile: the footprint is the hull of the 4 mapped corners.
                    for (int iy = 0; iy < 2 && !full_src; ++iy) {
                        for (int ix = 0; ix < 2; ++ix) {
                            double lx = 0.0, ly = 0.0, lw = 0.0;
                            if (!tile_inv.map_point(cs[ix], cs[iy], lx, ly, lw)) { full_src = true; break; }
                            min_x = std::min(min_x, lx); max_x = std::max(max_x, lx);
                            min_y = std::min(min_y, ly); max_y = std::max(max_y, ly);
                        }
                    }
                } else {
                    full_src = true; // horizon crosses this tile: unbounded footprint -> whole source (clipped)
                }
            } else {
                const LayerAffine2x3& inv0 = lp.inv0;
                // Map output tile pixel (px + 0.5, py + 0.5) -> Level-0 canvas -> Layer local_0 -> src_lod offscreen
                LayerAffine2x3 tile_inv{};
                tile_inv.a  = inv0.a * out_scale * inv_src_s;
                tile_inv.b  = inv0.b * out_scale * inv_src_s;
                tile_inv.c  = inv0.c * out_scale * inv_src_s;
                tile_inv.d  = inv0.d * out_scale * inv_src_s;
                tile_inv.tx = (inv0.a * (tile_px0_lod * out_scale) + inv0.b * (tile_py0_lod * out_scale) + inv0.tx - static_cast<double>(ls.ox)) * inv_src_s;
                tile_inv.ty = (inv0.c * (tile_px0_lod * out_scale) + inv0.d * (tile_py0_lod * out_scale) + inv0.ty - static_cast<double>(ls.oy)) * inv_src_s;
                xf.inv_local = tile_inv;
                // Compute source footprint AABB in src_lod pixels (+2 px Keys bicubic margin!)
                for (int iy = 0; iy < 2; ++iy) {
                    for (int ix = 0; ix < 2; ++ix) {
                        const double lx = tile_inv.a * cs[ix] + tile_inv.b * cs[iy] + tile_inv.tx;
                        const double ly = tile_inv.c * cs[ix] + tile_inv.d * cs[iy] + tile_inv.ty;
                        if (lx < min_x) min_x = lx;
                        if (lx > max_x) max_x = lx;
                        if (ly < min_y) min_y = ly;
                        if (ly > max_y) max_y = ly;
                    }
                }
            }
            const LayerAffine2x3& tile_inv = xf.inv_local;

            int32_t ix0 = 0, iy0 = 0, ix1 = sw, iy1 = sh;
            if (!full_src) {
                const double lim = 1.0e8; // keep the int conversions defined for extreme projective footprints
                ix0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(std::clamp(min_x, -lim, lim))) - 2);
                iy0 = std::max<int32_t>(0, static_cast<int32_t>(std::floor(std::clamp(min_y, -lim, lim))) - 2);
                ix1 = std::min<int32_t>(sw, static_cast<int32_t>(std::ceil(std::clamp(max_x, -lim, lim))) + 2);
                iy1 = std::min<int32_t>(sh, static_cast<int32_t>(std::ceil(std::clamp(max_y, -lim, lim))) + 2);
            }
            if (ix0 >= ix1 || iy0 >= iy1) return false;

            const int32_t stx0 = ix0 >> 8;
            const int32_t sty0 = iy0 >> 8;
            const int32_t stx1 = (ix1 - 1) >> 8;
            const int32_t sty1 = (iy1 - 1) >> 8;

            bool any_occ = false;
            bool any_missing_src = false;
            DualHasher128 rkey_h;
            rkey_h.add_u64(0x524553414D504C45ULL);
            rkey_h.add_u64(sd->stable_key);
            rkey_h.add_u32(src_lod);
            rkey_h.add_u32(static_cast<uint32_t>(tile.x));
            rkey_h.add_u32(static_cast<uint32_t>(tile.y));
            rkey_h.add_u32(win.lod.k);
            hash_double(rkey_h, tile_inv.a); hash_double(rkey_h, tile_inv.b); hash_double(rkey_h, tile_inv.tx);
            hash_double(rkey_h, tile_inv.c); hash_double(rkey_h, tile_inv.d); hash_double(rkey_h, tile_inv.ty);
            if (xf.projective) {
                // PR 4 (I-KEY-COMPLETE): projective row, w-sign flag and the exact GPU floats.
                hash_double(rkey_h, xf.inv_m6); hash_double(rkey_h, xf.inv_m7);
                ResampleJobGpu kj{};
                fill_resample_job_xform(xf, kj);
                hash_resample_xform(rkey_h, kj);
            }

            for (int32_t sy = sty0; sy <= sty1; ++sy) {
                for (int32_t sx = stx0; sx <= stx1; ++sx) {
                    if (!sd->tile_occupied_at_lod(src_lod, sx, sy)) continue;
                    any_occ = true;
                    TilePageFacts f = resolver.resolve_color(ls.color, Lod{ src_lod }, TileXY{ static_cast<int16_t>(sx), static_cast<int16_t>(sy) });
                    if (f.state == TileState::Stale) {
                        note_stale(plan, ls.color, Lod{ src_lod }, TileXY{ static_cast<int16_t>(sx), static_cast<int16_t>(sy) });
                        tile_exact = false;
                        if (f.missing_resident || f.shift > 0u) plan.has_missing_content = true;
                        if (f.ref.is_transparent() || f.shift > 0u) any_missing_src = true;
                    } else if (f.missing_want) {
                        plan.wants.push_back(StreamWant{ ls.color, Lod{ src_lod }, TileXY{ static_cast<int16_t>(sx), static_cast<int16_t>(sy) }, prio });
                        tile_exact = false;
                        plan.has_missing_content = true;
                        // Use a valid same-LOD stale resident page (shift==0) if available instead of
                        // dropping the transformed layer as a 256x256 transparent hole when uploads defer.
                        if (f.ref.is_transparent() || f.shift > 0u) any_missing_src = true;
                    }
                    rkey_h.add_u32(static_cast<uint32_t>(sx));
                    rkey_h.add_u32(static_cast<uint32_t>(sy));
                    rkey_h.add_u64(f.pixel_hash);
                    hash_color_page_fact(rkey_h, f);
                }
            }
            if (!any_occ || any_missing_src) return false;

            const ContentKey rkey = finish_key(rkey_h);
            PageRef memo_ref = opt.enable_memo ? resolver.find_memo(rkey) : PageRef::transparent();
            if (memo_ref.is_transparent()) {
                const uint32_t r_idx = static_cast<uint32_t>(plan.resamples.size());
                const uint32_t p_idx = static_cast<uint32_t>(deferred_memos.size());
                memo_ref = PageRef::make_pending_memo(p_idx);
                deferred_memos.push_back(DeferredMemoReq{ rkey, r_idx });
                PlannedResample pr{};
                pr.key         = rkey;
                pr.dst_memo    = memo_ref;
                pr.src_sid     = ls.color;
                pr.src_lod     = Lod{ src_lod };
                pr.src_tx0     = stx0;
                pr.src_ty0     = sty0;
                pr.src_tx1     = stx1;
                pr.src_ty1     = sty1;
                pr.src_w       = sw;
                pr.src_h       = sh;
                pr.src_tiles_x = stx_tot;
                pr.src_tiles_y = sty_tot;
                pr.inv_local   = tile_inv;
                pr.use_nearest = xf.use_nearest;
                pr.projective  = xf.projective;
                pr.w_neg       = xf.w_neg;
                pr.inv_m6      = xf.inv_m6;
                pr.inv_m7      = xf.inv_m7;
                plan.resamples.push_back(pr);
            }

            TileOp sop = TileOp::make(OpCode::Src, 0u, 0u, 0u, 256u, 0u, 0u, 0u);
            sop.quad[0] = memo_ref.bits;
            tile_ops.push_back(sop);
            scope_h.add_u64(rkey.lo);
            scope_h.add_u64(rkey.hi);
            return true;
        }

        // Path B: Direct Integer Translation (99% of layers + exact integer affine translations — zero resample pass!)
        const int32_t ox_lod = lp.has_path_b_origin ? lp.path_b_ox_lod : floor_div_pow2(ls.ox, lod);
        const int32_t oy_lod = lp.has_path_b_origin ? lp.path_b_oy_lod : floor_div_pow2(ls.oy, lod);
        const int32_t lx0 = tile_px0_lod - ox_lod;
        const int32_t ly0 = tile_py0_lod - oy_lod;
        const int32_t stx = floor_div_pow2(lx0, 8);
        const int32_t sty = floor_div_pow2(ly0, 8);
        const int32_t org_x0 = lx0 - (stx << 8); // 0..255
        const int32_t org_y0 = ly0 - (sty << 8); // 0..255
        const int32_t nx = (org_x0 == 0) ? 1 : 2;
        const int32_t ny = (org_y0 == 0) ? 1 : 2;

        const auto& lvl = sd->levels[lod];
        const int32_t lw = (lvl.valid && lvl.w > 0) ? lvl.w : std::max<int32_t>(1, (sd->levels[0].w + (1 << lod) - 1) >> lod);
        const int32_t lh = (lvl.valid && lvl.h > 0) ? lvl.h : std::max<int32_t>(1, (sd->levels[0].h + (1 << lod) - 1) >> lod);
        const int32_t ltx = (lw + kTileSize - 1) / kTileSize;
        const int32_t lty = (lh + kTileSize - 1) / kTileSize;

        // Check quick occupancy before resolving pages
        bool any_in_bounds = false;
        for (int32_t dy = 0; dy < ny; ++dy) {
            for (int32_t dx = 0; dx < nx; ++dx) {
                const int32_t qtx = stx + dx;
                const int32_t qty = sty + dy;
                if (qtx >= 0 && qty >= 0 && qtx < ltx && qty < lty &&
                    sd->tile_occupied_at_lod(lod, qtx, qty)) {
                    any_in_bounds = true;
                }
            }
        }
        if (!any_in_bounds) return false;

        // Resolve the 1..4 touching tiles; use uniform shift (max shift across touching quad)
        TilePageFacts qf[4]{};
        uint8_t max_shift = 0u;
        bool any_non_trans = false;
        bool all_quad_opaque = (nx == 1 && ny == 1) && (tile_px0_lod + kTileSize <= lw + ox_lod) &&
                               (tile_py0_lod + kTileSize <= lh + oy_lod) && (lx0 >= 0) && (ly0 >= 0);
        for (int32_t dy = 0; dy < ny; ++dy) {
            for (int32_t dx = 0; dx < nx; ++dx) {
                const int32_t qtx = stx + dx;
                const int32_t qty = sty + dy;
                const int32_t qi  = dy * 2 + dx;
                if (qtx < 0 || qty < 0 || qtx >= ltx || qty >= lty ||
                    !sd->tile_occupied_at_lod(lod, qtx, qty)) {
                    qf[qi].ref = PageRef::transparent();
                    all_quad_opaque = false;
                    continue;
                }
                qf[qi] = resolver.resolve_color(ls.color, Lod{ lod }, TileXY{ static_cast<int16_t>(qtx), static_cast<int16_t>(qty) });
                if (qf[qi].state == TileState::Stale) {
                    note_stale(plan, ls.color, Lod{ lod }, TileXY{ static_cast<int16_t>(qtx), static_cast<int16_t>(qty) });
                    tile_exact = false;
                    if (qf[qi].missing_resident || qf[qi].shift > 0u) plan.has_missing_content = true;
                } else if (qf[qi].missing_want) {
                    plan.wants.push_back(StreamWant{ ls.color, Lod{ lod }, TileXY{ static_cast<int16_t>(qtx), static_cast<int16_t>(qty) }, prio });
                    tile_exact = false;
                    plan.has_missing_content = true;
                }
                if (qf[qi].shift > max_shift) max_shift = qf[qi].shift;
                if (!qf[qi].ref.is_transparent()) any_non_trans = true;
                if (!qf[qi].is_opaque) all_quad_opaque = false;
            }
        }
        if (!any_non_trans) return false;

        // If any quad slot fell back to a coarser LOD (max_shift > 0), align quad to the coarser grid!
        TileOp sop{};
        if (max_shift == 0u) {
            sop = TileOp::make(OpCode::Src, 0u, 0u, 0u, 256u,
                               static_cast<uint16_t>(org_x0), static_cast<uint16_t>(org_y0));
            for (int i = 0; i < 4; ++i) sop.quad[i] = color_quad_ref(qf[i]).bits; // I-SOLID-PAL: per-slot colour
        } else {
            const uint8_t eff_lod = static_cast<uint8_t>(std::min<int32_t>(kMaxLod, static_cast<int32_t>(lod) + max_shift));
            const uint8_t s = static_cast<uint8_t>(eff_lod - lod);
            const int32_t atx = floor_div_pow2(lx0, 8 + s);
            const int32_t aty = floor_div_pow2(ly0, 8 + s);
            const uint16_t aox = static_cast<uint16_t>(lx0 - (atx << (8 + s)));
            const uint16_t aoy = static_cast<uint16_t>(ly0 - (aty << (8 + s)));
            sop = TileOp::make(OpCode::Src, 0u, 0u, s, 256u, aox, aoy);
            for (int dy = 0; dy < 2; ++dy) {
                for (int dx = 0; dx < 2; ++dx) {
                    TilePageFacts af = resolver.resolve_color(ls.color, Lod{ eff_lod },
                        TileXY{ static_cast<int16_t>(atx + dx), static_cast<int16_t>(aty + dy) });
                    if (af.shift > 0u) af.ref = PageRef::transparent();
                    sop.quad[dy * 2 + dx] = color_quad_ref(af).bits; // I-SOLID-PAL: per-slot colour
                }
            }
            all_quad_opaque = false; // never aggressively occlusion-cull on fallback LOD
        }

        tile_ops.push_back(sop);
        out_opaque_full = all_quad_opaque;

        scope_h.add_u64(sd->stable_key);
        scope_h.add_u32(static_cast<uint32_t>(lx0));
        scope_h.add_u32(static_cast<uint32_t>(ly0));
        scope_h.add_u32(max_shift);
        for (int i = 0; i < 4; ++i) {
            scope_h.add_u64(qf[i].pixel_hash);
            hash_color_page_fact(scope_h, qf[i]); // colour, never the per-tile palette index
        }
        return true;
    }

    // Emit Mask ops for mask[0] / mask[1]. Returns false if mask is guaranteed 0 across this tile!
    bool emit_masks(const LayerState& ls, DualHasher128& scope_h, uint16_t prio, bool& any_mask_active) {
        any_mask_active = false;
        const uint8_t lod = win.lod.k;
        const int32_t tile_px0_lod = static_cast<int32_t>(tile.x) * kTileSize;
        const int32_t tile_py0_lod = static_cast<int32_t>(tile.y) * kTileSize;
        const int32_t mox_lod = floor_div_pow2(ls.mox, lod);
        const int32_t moy_lod = floor_div_pow2(ls.moy, lod);

        for (int slot = 0; slot < 2; ++slot) {
            if (!ls.mask[slot].valid()) continue;
            const SurfaceDesc* md = surfaces.get(ls.mask[slot]);
            if (!md || md->num_levels == 0u) continue;

            const int32_t lx0 = tile_px0_lod - mox_lod;
            const int32_t ly0 = tile_py0_lod - moy_lod;
            const int32_t stx = floor_div_pow2(lx0, 8);
            const int32_t sty = floor_div_pow2(ly0, 8);
            const int32_t org_x0 = lx0 - (stx << 8);
            const int32_t org_y0 = ly0 - (sty << 8);
            const int32_t nx = (org_x0 == 0) ? 1 : 2;
            const int32_t ny = (org_y0 == 0) ? 1 : 2;
            const auto& mlvl = md->levels[lod];
            const int32_t mw = (mlvl.valid && mlvl.w > 0) ? mlvl.w : std::max<int32_t>(1, (md->levels[0].w + (1 << lod) - 1) >> lod);
            const int32_t mh = (mlvl.valid && mlvl.h > 0) ? mlvl.h : std::max<int32_t>(1, (md->levels[0].h + (1 << lod) - 1) >> lod);
            const int32_t mtx = (mw + kTileSize - 1) / kTileSize;
            const int32_t mty = (mh + kTileSize - 1) / kTileSize;

            TileOp mop = TileOp::make(OpCode::Mask, 0u, static_cast<uint8_t>(slot ? 2u : 0u), 0u, 256u,
                                      static_cast<uint16_t>(org_x0), static_cast<uint16_t>(org_y0), 0u);
            scope_h.add_u64(md->stable_key);
            scope_h.add_u32((static_cast<uint32_t>(slot) << 24) |
                            ((static_cast<uint32_t>(org_y0) & 0xFFu) << 8) |
                            (static_cast<uint32_t>(org_x0) & 0xFFu));
            bool all_zero = true;
            bool all_255  = true;
            for (int32_t dy = 0; dy < ny; ++dy) {
                for (int32_t dx = 0; dx < nx; ++dx) {
                    const int32_t qtx = stx + dx;
                    const int32_t qty = sty + dy;
                    const int32_t qi  = dy * 2 + dx;
                    if (qtx < 0 || qty < 0 || qtx >= mtx || qty >= mty) {
                        const uint8_t def_a = md->def_fill;
                        mop.quad[qi] = PageRef::solid_mask(def_a).bits;
                        scope_h.add_u64(0x4D44454600000000ULL | static_cast<uint64_t>(def_a));
                        if (def_a != 0u)   all_zero = false;
                        if (def_a != 255u) all_255  = false;
                        continue;
                    }
                    TilePageFacts mf = resolver.resolve_mask(ls.mask[slot], Lod{ lod },
                        TileXY{ static_cast<int16_t>(qtx), static_cast<int16_t>(qty) });
                    if (mf.state == TileState::Stale) {
                        note_stale(plan, ls.mask[slot], Lod{ lod }, TileXY{ static_cast<int16_t>(qtx), static_cast<int16_t>(qty) });
                        tile_exact = false;
                        if (mf.missing_resident) plan.has_missing_content = true;
                    } else if (mf.missing_want) {
                        plan.wants.push_back(StreamWant{ ls.mask[slot], Lod{ lod },
                            TileXY{ static_cast<int16_t>(qtx), static_cast<int16_t>(qty) }, prio });
                        tile_exact = false;
                        plan.has_missing_content = true;
                    }
                    mop.quad[qi] = mf.ref.bits;
                    if (mf.ref.kind() == PageKind::SolidMask) {
                        if (mf.ref.solid_alpha() != 0u)   all_zero = false;
                        if (mf.ref.solid_alpha() != 255u) all_255  = false;
                    } else if (!mf.ref.is_transparent()) {
                        all_zero = false;
                        all_255  = false;
                    }
                    scope_h.add_u64(mf.pixel_hash);
                    scope_h.add_u32(mf.ref.bits);
                }
            }
            if (all_zero) return false; // mask completely hides this layer in this tile!
            if (!all_255) {
                any_mask_active = true;
                tile_ops.push_back(mop);
            }
        }
        return true;
    }

    // Emit a contiguous range of sibling nodes [beg, end) inside the current scope
    void emit_range(uint32_t beg, uint32_t end, uint32_t depth, DualHasher128& scope_h, bool is_root_scope) {
        size_t     best_hit_op_pos  = 0u;
        PageRef    best_hit_memo    = PageRef::transparent();
        ContentKey best_hit_key{};
        size_t     best_save_op_pos = 0u;
        ContentKey best_save_key{};

        uint32_t i = beg;
        uint32_t top_item_idx = 0u;

        while (i < end) {
            const LayerState& base = scene.layers[i];
            const uint32_t base_end = is_folder_kind(base.kind)
                                    ? base.subtree_end : (i + 1u);

            // Detect Clip-to-Layer-Below group: consecutive siblings immediately following `base` with kNodeClipped!
            uint32_t clip_end = base_end;
            while (clip_end < end && (scene.layers[clip_end].flags & kNodeClipped) != 0u) {
                const LayerState& cs = scene.layers[clip_end];
                clip_end = is_folder_kind(cs.kind)
                         ? cs.subtree_end : (clip_end + 1u);
            }
            const bool has_clip_group = (clip_end > base_end);

            // Priority: higher layers get slightly smaller priority number (streamed first!)
            const uint16_t prio = static_cast<uint16_t>(std::max<int32_t>(1, 1000 - static_cast<int32_t>(i)));
            const size_t ops_before = tile_ops.size();
            const DualHasher128 h_before = scope_h;

            bool item_opaque_cover = false;

            if (has_clip_group) {
                // Exact CSP Clip-to-Layer-Below lowering (verified @ 0x1425ACFD0..0x1425AD3CA):
                //   Push; draw Base (raw, comp_a=1); draw Clipped_i (comp_a=0)...; PopSrc; BaseMasks; Blend(BaseMode, BaseOpacity)
                if (depth + 1u < kMaxStack) {
                    tile_ops.push_back(TileOp::make(OpCode::Push));
                    const size_t after_push = tile_ops.size();
                    DualHasher128 grp_h;
                    grp_h.add_u64(0x434C495047525000ULL);
                    // Render base into empty clip buffer at 100% Normal (comp_a=1)
                    const size_t wants_before_base = plan.wants.size();
                    bool base_had_px = emit_single_raw_into_acc(base, i, base_end, depth + 1u, grp_h, prio);
                    if (!base_had_px) {
                        // If base only missed because its tiles aren't resident yet, still discover
                        // clipped siblings' StreamWants on Pass 1 so the entire clip group uploads together!
                        if (plan.wants.size() > wants_before_base) {
                            uint32_t ci = base_end;
                            while (ci < clip_end) {
                                const LayerState& cl = scene.layers[ci];
                                const uint32_t c_end = is_folder_kind(cl.kind)
                                                     ? cl.subtree_end : (ci + 1u);
                                bool dummy_cov = false;
                                emit_one_node(cl, ci, c_end, depth + 1u, grp_h, /*comp_a=*/0u, prio, dummy_cov);
                                ci = c_end;
                            }
                        }
                        // Base has zero resident pixels in this tile -> entire clip group produces zero pixels!
                        tile_ops.resize(ops_before);
                    } else {
                        // Composite each clipped sibling onto clip buffer with comp_a = 0!
                        uint32_t ci = base_end;
                        while (ci < clip_end) {
                            const LayerState& cl = scene.layers[ci];
                            const uint32_t c_end = is_folder_kind(cl.kind)
                                                 ? cl.subtree_end : (ci + 1u);
                            emit_one_node(cl, ci, c_end, depth + 1u, grp_h, /*comp_a=*/0u, prio, item_opaque_cover);
                            ci = c_end;
                        }
                        item_opaque_cover = false;
                        tile_ops.push_back(TileOp::make(OpCode::PopSrc));
                        bool any_mk = false;
                        if (!emit_masks(base, grp_h, prio, any_mk)) {
                            tile_ops.resize(ops_before);
                        } else {
                            tile_ops.push_back(TileOp::make(OpCode::Blend, base.blend, /*comp_a=*/1u, 0u, base.opacity));
                            scope_h.add_u64(grp_h.a);
                            scope_h.add_u64(grp_h.b);
                            scope_h.add_u32(base.blend);
                            scope_h.add_u32(base.opacity);
                        }
                    }
                    (void)after_push;
                }
            } else {
                // Single unclipped node (or orphaned clipped node at bottom of folder -> unclipped in CSP)
                emit_one_node(base, i, base_end, depth, scope_h, /*comp_a=*/1u, prio, item_opaque_cover);
            }

            // Opaque occlusion culling (within current scope, at depth 0):
            // If this item completely covered the 256x256 tile with Normal 100% unmasked opaque pixels,
            // every earlier op in this scope is dead!
            if (opt.enable_occlusion && is_root_scope && item_opaque_cover && ops_before > 0u) {
                plan.tiles_occluded_ops += static_cast<uint32_t>(ops_before);
                tile_ops.erase(tile_ops.begin(), tile_ops.begin() + static_cast<ptrdiff_t>(ops_before));
                best_hit_memo    = PageRef::transparent();
                best_hit_key     = ContentKey{};
                best_hit_op_pos  = 0u;
                best_save_key    = ContentKey{};
                best_save_op_pos = 0u;
                // Rebuild scope_h from just this opaque item + tile identity (independent of anything below it,
                // while never colliding with another (tx, ty) tile in memo_map_!)
                DualHasher128 fresh;
                fresh.add_u64(0x4F50415155450000ULL);
                fresh.add_u32(static_cast<uint32_t>(tile.x));
                fresh.add_u32(static_cast<uint32_t>(tile.y));
                fresh.add_u32(win.lod.k);
                fresh.add_u64(scope_h.a ^ h_before.a);
                fresh.add_u64(scope_h.b ^ h_before.b);
                scope_h = fresh;
            }

            // Root-scope prefix memoization (exact by construction!):
            if (opt.enable_memo && is_root_scope && tile_exact && new_prefix_keys) {
                const ContentKey pk = finish_key(scope_h);
                new_prefix_keys->push_back(pk);
                if (prev_prefix_keys && top_item_idx < prev_prefix_keys->size() &&
                    (*prev_prefix_keys)[top_item_idx] == pk) {
                    // This prefix has been identical across >= 2 frames!
                    // M1: peek only. Shorter prefix hits are superseded by longer ones; touching each would
                    // keep every resident depth alive. The hit actually used is touched once below and
                    // pinned by the merge pass (I-MEMO-PIN).
                    PageRef existing = resolver.peek_memo(pk);
                    if (!existing.is_transparent()) {
                        best_hit_memo   = existing;
                        best_hit_key    = pk;
                        best_hit_op_pos = tile_ops.size();
                    } else if (tile_ops.size() >= 6u) {
                        // Worth caching: track longest unsaved stable prefix separately from hit!
                        best_save_key    = pk;
                        best_save_op_pos = tile_ops.size();
                    }
                }
            }

            ++top_item_idx;
            i = clip_end;
        }

        // Apply best prefix memoization at root scope (hit and save tracked separately so a
        // longer unsaved prefix can never overwrite best_hit_op_pos and drop intermediate ops!).
        // Any recorded best_hit_* / best_save_* came from a prefix where tile_exact was still true,
        // so applying it remains bit-exact even if a higher layer in the stack later became Stale.
        if (opt.enable_memo && is_root_scope && new_prefix_keys) {
            size_t save_pos = best_save_op_pos;
            const bool have_hit = (!best_hit_memo.is_transparent() && best_hit_op_pos >= 2u && best_hit_op_pos <= tile_ops.size());
            if (have_hit) {
                // HIT! Replace all ops [0 .. best_hit_op_pos) with ONE single LoadAcc op!
                (void)resolver.find_memo(best_hit_key); // recency for the one prefix memo in use (no pin)
                TileOp load_op = TileOp::make(OpCode::LoadAcc);
                load_op.quad[0] = best_hit_memo.bits;
                tile_ops.erase(tile_ops.begin(), tile_ops.begin() + static_cast<ptrdiff_t>(best_hit_op_pos));
                tile_ops.insert(tile_ops.begin(), load_op);
                ++plan.tiles_prefix_memo_hit;
                if (save_pos >= best_hit_op_pos + 6u) {
                    save_pos = (save_pos - best_hit_op_pos) + 1u;
                } else {
                    save_pos = 0u;
                }
            }
            if (!best_save_key.empty() && save_pos >= 6u && save_pos <= tile_ops.size()) {
                // Stable prefix not yet saved -> defer memo reservation to sequential merge pass (lock-free!)
                const uint32_t p_idx = static_cast<uint32_t>(deferred_memos.size());
                deferred_memos.push_back(DeferredMemoReq{ best_save_key, UINT32_MAX });
                TileOp save_op = TileOp::make(OpCode::SaveAcc);
                save_op.quad[0] = PageRef::make_pending_memo(p_idx).bits;
                tile_ops.insert(tile_ops.begin() + static_cast<ptrdiff_t>(save_pos), save_op);
            }
        }
    }

    // PR 1D: append OpCode::Colorize for an active spec and fold the spec + folded opacity into `h`.
    bool emit_colorize(const ColorizeSpec& cz, uint16_t opacity, DualHasher128& h) {
        if (!cz.active()) return false;
        tile_ops.push_back(make_colorize_op(cz, opacity));
        h.add_u64(0x434F4C5A00000000ULL | opacity);
        h.add_u64(cz.key());
        return true;
    }

    // Render base layer raw into empty clip buffer (100% Normal, comp_a=1, no base opacity/blend yet)
    bool emit_single_raw_into_acc(
        const LayerState& ls, uint32_t idx, uint32_t sub_end, uint32_t depth,
        DualHasher128& grp_h, uint16_t prio
    ) {
        if (ls.kind == NodeKind::Paper) {
            const uint32_t bgra = (ls.paper_bgr & 0x00FFFFFFu) | 0xFF000000u;
            TileOp sop = TileOp::make(OpCode::Src, 0u, 0u, 0u, 256u, 0u, 0u);
            sop.quad[0] = sop.quad[1] = sop.quad[2] = sop.quad[3] = solid_ref(bgra).bits;
            tile_ops.push_back(sop);
            tile_ops.push_back(TileOp::make(OpCode::Blend, 0u, 1u, 0u, 256u));
            grp_h.add_u32(bgra);
            return true;
        }
        if (ls.kind == NodeKind::Raster) {
            bool dummy_op = false;
            if (!emit_raster_src(ls, idx, grp_h, dummy_op, prio)) return false;
            // I-COLORIZE-ALPHA: the clip base is tinted before it seeds the clip buffer (raw: opacity 256,
            // the group Blend applies the base opacity).
            emit_colorize(ls.colorize, 256u, grp_h);
            tile_ops.push_back(TileOp::make(OpCode::Blend, 0u, 1u, 0u, 256u));
            return true;
        }
        if (ls.kind == NodeKind::AdjustLut) return false; // never a clip base (adjust_needs_stock -> Stock)
        if (!precomp[idx].overlaps_tile(tile)) return false;
        // Folder as clip base: emit its children into the clip buffer
        const size_t before = tile_ops.size();
        emit_range(idx + 1u, sub_end, depth, grp_h, /*is_root_scope=*/false);
        return tile_ops.size() > before;
    }

    void emit_one_node(
        const LayerState& ls, uint32_t idx, uint32_t sub_end, uint32_t depth,
        DualHasher128& scope_h, uint8_t comp_a, uint16_t prio, bool& out_opaque_cover
    ) {
        out_opaque_cover = false;
        if (ls.opacity == 0u || !precomp[idx].overlaps_tile(tile)) return;

        if (ls.kind == NodeKind::Paper) {
            const uint32_t bgra = (ls.paper_bgr & 0x00FFFFFFu) | 0xFF000000u;
            TileOp sop = TileOp::make(OpCode::Src, 0u, 0u, 0u, 256u, 0u, 0u);
            sop.quad[0] = sop.quad[1] = sop.quad[2] = sop.quad[3] = solid_ref(bgra).bits;
            tile_ops.push_back(sop);
            bool any_mk = false;
            if (!emit_masks(ls, scope_h, prio, any_mk)) {
                tile_ops.pop_back();
                return;
            }
            tile_ops.push_back(TileOp::make(OpCode::Blend, ls.blend, comp_a, 0u, ls.opacity));
            scope_h.add_u32(0x50415052u);
            scope_h.add_u32(bgra);
            scope_h.add_u32(ls.blend);
            scope_h.add_u32(ls.opacity);
            if (comp_a != 0u && ls.blend == 0u && ls.opacity >= 256u && !any_mk) {
                out_opaque_cover = true;
            }
            return;
        }

        if (ls.kind == NodeKind::FolderInline) {
            emit_range(idx + 1u, sub_end, depth, scope_h, /*is_root_scope=*/false);
            return;
        }

        if (ls.kind == NodeKind::AdjustLut) {
            // PR 2A: Adjust (src = LUT(acc), mk1 = mk2 = 255) -> masks -> Blend(mode, opacity, comp_a = 0).
            // I-ADJ-COMPA: CSP forces composite_alpha = 0 for kind 0x0D (clipped or not), so a transparent
            // backdrop stays transparent; never an occluder.
            if (!ls.adjust.active()) return;
            const size_t ops_before = tile_ops.size();
            tile_ops.push_back(make_adjust_op(ls.adjust));
            bool any_mk = false;
            if (!emit_masks(ls, scope_h, prio, any_mk)) {
                tile_ops.resize(ops_before);
                return;
            }
            tile_ops.push_back(TileOp::make(OpCode::Blend, ls.blend, /*comp_a=*/0u, 0u, ls.opacity));
            scope_h.add_u64(0x41444A5553540000ULL | static_cast<uint64_t>(ls.adjust.slot)); // "ADJUST"
            scope_h.add_u64(ls.adjust.key());
            scope_h.add_u32(ls.blend);
            scope_h.add_u32(ls.opacity);
            (void)comp_a;
            return;
        }

        if (ls.kind == NodeKind::FolderPassthrough) {
            // Exact CSP Passthrough folder with opacity < 256, masks, or clip (0x1425AC789 + 0x1425AD302):
            //   Push(copy_backdrop=1); composite children onto backdrop copy; PopSrc; Masks; Blend(Mode 30, opacity)
            if (depth + 1u >= kMaxStack) return;
            const size_t ops_before = tile_ops.size();
            const DualHasher128 saved_h = scope_h;
            scope_h.add_u32(0x50534850u); // Opening passthrough boundary prevents [A, P(B)] == [P(A, B)] key collision (G2)
            scope_h.add_u64(ls.layer_id);
            tile_ops.push_back(TileOp::make(OpCode::Push, 0u, /*copy_backdrop=*/1u));
            emit_range(idx + 1u, sub_end, depth + 1u, scope_h, /*is_root_scope=*/false);
            if (tile_ops.size() == ops_before + 1u) {
                // No child touched this tile -> Mode 30 lerp of backdrop onto itself is a no-op!
                tile_ops.resize(ops_before);
                scope_h = saved_h;
                return;
            }
            tile_ops.push_back(TileOp::make(OpCode::PopSrc));
            bool any_mk = false;
            if (!emit_masks(ls, scope_h, prio, any_mk)) {
                tile_ops.resize(ops_before);
                scope_h = saved_h;
                return;
            }
            tile_ops.push_back(TileOp::make(OpCode::Blend, 30u, comp_a, 0u, ls.opacity));
            scope_h.add_u32(0x50415353u);
            scope_h.add_u32(ls.opacity);
            return;
        }

        if (ls.kind == NodeKind::FolderIsolated) {
            if (depth + 1u >= kMaxStack) return;
            const size_t ops_before = tile_ops.size();
            tile_ops.push_back(TileOp::make(OpCode::Push));
            DualHasher128 fh;
            fh.add_u64(0x464F4C4445520000ULL);
            fh.add_u64(ls.layer_id);
            fh.add_u32(static_cast<uint32_t>(tile.x));
            fh.add_u32(static_cast<uint32_t>(tile.y));
            fh.add_u32(win.lod.k);
            emit_range(idx + 1u, sub_end, depth + 1u, fh, /*is_root_scope=*/false);
            if (tile_ops.size() == ops_before + 1u) {
                // Empty folder in this tile -> drop Push completely!
                tile_ops.resize(ops_before);
                return;
            }
            tile_ops.push_back(TileOp::make(OpCode::PopSrc));
            // I-COLORIZE-ALPHA: PopSrc -> Colorize -> SaveSrc -> masks -> Blend. The spec (and the opacity it
            // folds in) is part of fh, so a folder memo hit (Src(fmemo)) is already tinted: no double tint.
            const uint16_t fold_blend_op = emit_colorize(ls.colorize, ls.opacity, fh) ? uint16_t{ 256u } : ls.opacity;

            // Isolated folder memoization (exact by construction — independent of backdrop!)
            if (opt.enable_memo && tile_exact && new_folder_keys) {
                const ContentKey fk = finish_key(fh);
                new_folder_keys->push_back(fk);
                PageRef fmemo = resolver.find_memo(fk);
                if (!fmemo.is_transparent()) {
                    // HIT! Collapse entire folder Push..PopSrc into ONE single Src(fmemo)!
                    tile_ops.resize(ops_before);
                    TileOp fsrc = TileOp::make(OpCode::Src);
                    fsrc.quad[0] = fmemo.bits;
                    tile_ops.push_back(fsrc);
                    ++plan.tiles_folder_memo_hit;
                } else if (prev_folder_keys && (tile_ops.size() - ops_before) >= 6u) {
                    // Was this exact folder key seen on the previous frame?
                    bool seen_prev = false;
                    for (const auto& pk : *prev_folder_keys) {
                        if (pk == fk) { seen_prev = true; break; }
                    }
                    if (seen_prev) {
                        const uint32_t p_idx = static_cast<uint32_t>(deferred_memos.size());
                        deferred_memos.push_back(DeferredMemoReq{ fk, UINT32_MAX });
                        TileOp save_op = TileOp::make(OpCode::SaveSrc);
                        save_op.quad[0] = PageRef::make_pending_memo(p_idx).bits;
                        tile_ops.push_back(save_op);
                    }
                }
            }

            bool any_mk = false;
            if (!emit_masks(ls, fh, prio, any_mk)) {
                tile_ops.resize(ops_before);
                return;
            }
            tile_ops.push_back(TileOp::make(OpCode::Blend, ls.blend, comp_a, 0u, fold_blend_op));
            scope_h.add_u64(fh.a);
            scope_h.add_u64(fh.b);
            scope_h.add_u32(ls.blend);
            scope_h.add_u32(ls.opacity);
            return;
        }

        // Leaf Raster
        const size_t ops_before = tile_ops.size();
        bool src_opaque = false;
        if (!emit_raster_src(ls, idx, scope_h, src_opaque, prio)) return;
        // PR 1D: Src -> Colorize (layer opacity folded into CSP's eval) -> masks -> Blend(opacity 256).
        uint16_t blend_op = ls.opacity;
        if (emit_colorize(ls.colorize, ls.opacity, scope_h)) {
            blend_op = 256u;
            if (ls.colorize.alters_alpha()) src_opaque = false; // I-COLORIZE-ALPHA: never an occluder
        }
        bool any_mk = false;
        if (!emit_masks(ls, scope_h, prio, any_mk)) {
            tile_ops.resize(ops_before);
            return;
        }
        tile_ops.push_back(TileOp::make(OpCode::Blend, ls.blend, comp_a, 0u, blend_op));
        scope_h.add_u32(ls.blend);
        scope_h.add_u32(ls.opacity);
        scope_h.add_u32(comp_a);
        if (comp_a != 0u && src_opaque && ls.blend == 0u && ls.opacity >= 256u && !any_mk) {
            out_opaque_cover = true;
        }
    }
};

} // namespace detail

struct CompileScratch {
    struct PerTileOut {
        FramePlan                            plan;
        std::vector<TileOp>                  ops;
        std::vector<detail::DeferredMemoReq> deferred_memos;
        std::vector<ContentKey>              next_prefix;
        std::vector<ContentKey>              next_folder;
        TileXY                               tile{};
        ContentKey                           root_key{};
        bool                                 tile_exact       = true;
        bool                                 skipped_root_hit = false;

        void reset_keep_cap() noexcept {
            plan.clear();
            ops.clear();
            deferred_memos.clear();
            next_prefix.clear();
            next_folder.clear();
            tile             = TileXY{};
            root_key         = ContentKey{};
            tile_exact       = true;
            skipped_root_hit = false;
        }
    };

    std::vector<detail::LayerPrecomp>   precomp;
    std::vector<MemoHistory::TileHist*> tile_hists;
    std::vector<PerTileOut>             per_tile;
    std::unordered_map<uint32_t, uint32_t> solid_lookup; // I-SOLID-PAL merge: BGRA -> frame palette index
    std::vector<uint32_t>                  solid_remap;  // tile-local palette index -> frame palette index
    std::vector<uint32_t>                  memo_pins;     // M2: Memo PageRef bits read by live tiles' ops
    std::vector<ContentKey>                memo_required; // M3: distinct keys of required (resample) slots

    void release() noexcept {
        solid_lookup.clear(); solid_lookup.rehash(0u);
        solid_remap.clear();  solid_remap.shrink_to_fit();
        memo_pins.clear();     memo_pins.shrink_to_fit();
        memo_required.clear(); memo_required.shrink_to_fit();
        precomp.clear();    precomp.shrink_to_fit();
        tile_hists.clear(); tile_hists.shrink_to_fit();
        per_tile.clear();   per_tile.shrink_to_fit();
    }
};

template <typename ParallelForFn>
inline void compile_frame_parallel(
    const FrameScene&     scene,
    const SurfaceTable&   surfaces,
    const ViewWindow&     win,
    PageResolver&         resolver,
    MemoHistory&          history,
    const CompileOptions& opt,
    FramePlan&            out_plan,
    ParallelForFn&&       parallel_for_fn,
    CompileScratch*       ext_scratch = nullptr
) {
    out_plan.clear();
    if (win.empty() || scene.ineligible.any()) return;

    if (history.doc_id != scene.doc_id || history.lod != win.lod) {
        history.reset(scene.doc_id, win.lod);
    }

    const int32_t nx = win.t1.x - win.t0.x;
    const int32_t ny = win.t1.y - win.t0.y;
    const size_t num_tiles = static_cast<size_t>(nx) * static_cast<size_t>(ny);
    if (num_tiles == 0u) return;

    CompileScratch local_scratch;
    CompileScratch& sc = ext_scratch ? *ext_scratch : local_scratch;

    // 1. Precompute per-layer affine inverses + tight conservative viewport-tile bboxes ONCE per frame!
    detail::build_layer_precomp(scene, surfaces, win, sc.precomp);

    // 2. Pre-fetch TileHistory pointers on calling thread (zero concurrent map mutation in workers!)
    sc.tile_hists.resize(num_tiles);
    for (int32_t ty = win.t0.y; ty < win.t1.y; ++ty) {
        for (int32_t tx = win.t0.x; tx < win.t1.x; ++tx) {
            const size_t ti = static_cast<size_t>(ty - win.t0.y) * static_cast<size_t>(nx) + static_cast<size_t>(tx - win.t0.x);
            TileXY txy{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
            sc.tile_hists[ti] = &history.by_tile[MemoHistory::pack_xy(txy)];
        }
    }

    if (sc.per_tile.size() < num_tiles) {
        sc.per_tile.resize(num_tiles);
    }

    auto compile_one = [&](size_t ti) {
        const int32_t dy = static_cast<int32_t>(ti / static_cast<size_t>(nx));
        const int32_t dx = static_cast<int32_t>(ti % static_cast<size_t>(nx));
        const int32_t tx = win.t0.x + dx;
        const int32_t ty = win.t0.y + dy;
        TileXY txy{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
        const auto& th = *sc.tile_hists[ti];

        auto& po = sc.per_tile[ti];
        po.reset_keep_cap();
        po.tile = txy;
        if (po.ops.capacity() < 128u) po.ops.reserve(128u);
        if (po.next_prefix.capacity() < th.prefix_keys.size()) po.next_prefix.reserve(th.prefix_keys.size());
        if (po.next_folder.capacity() < th.folder_keys.size()) po.next_folder.reserve(th.folder_keys.size());

        DualHasher128 root_h;
        root_h.add_u64(0x524F4F5454494C45ULL);
        root_h.add_u32(static_cast<uint32_t>(tx));
        root_h.add_u32(static_cast<uint32_t>(ty));
        root_h.add_u32(win.lod.k);
        root_h.add_u32((static_cast<uint32_t>(static_cast<uint16_t>(opt.frame_origin.y)) << 16) |
                       static_cast<uint32_t>(static_cast<uint16_t>(opt.frame_origin.x)));
        root_h.add_u64(opt.policy_hash);

        detail::ScopeEmitter em{
            scene, surfaces, win, sc.precomp, resolver, opt, po.plan, txy, po.ops, po.deferred_memos, true,
            &po.next_prefix, &th.prefix_keys, &po.next_folder, &th.folder_keys
        };
        em.emit_range(0u, static_cast<uint32_t>(scene.layers.size()), 0u, root_h, /*is_root_scope=*/true);

        root_h.add_u32(opt.premul_output ? 0x5052454Du : 0x53545241u);
        po.root_key   = finish_key(root_h);
        po.tile_exact = em.tile_exact;

        if (opt.enable_root_skip && po.tile_exact &&
            resolver.frame_tile_matches(txy, win.lod, po.root_key)) {
            po.plan.resamples.clear();
            po.ops.clear();
            po.deferred_memos.clear();
            po.skipped_root_hit = true;
            return;
        }
        po.ops.push_back(TileOp::make(OpCode::Store));
    };

    if (num_tiles >= 4u) {
        parallel_for_fn(num_tiles, compile_one);
    } else {
        for (size_t ti = 0u; ti < num_tiles; ++ti) compile_one(ti);
    }

    sc.solid_lookup.clear();

    // 3. Deterministic row-major (ty, tx) merge + lock-free sequential memo reservation!
    //    Only ops that survived occlusion/root_skip/empty-folder pruning reserve memo slots or
    //    emit PlannedResample GPU jobs — zero mutexes in workers and zero wasted memo slots!
    size_t tot_ops = 0u, tot_res = 0u, tot_wants = 0u, tot_progs = 0u;
    for (size_t ti = 0u; ti < num_tiles; ++ti) {
        const auto& po = sc.per_tile[ti];
        tot_wants += po.plan.wants.size();
        if (!po.skipped_root_hit) {
            tot_ops += po.ops.size();
            tot_res += po.plan.resamples.size();
            ++tot_progs;
        }
    }
    out_plan.ops.reserve(tot_ops);
    out_plan.resamples.reserve(tot_res);
    out_plan.wants.reserve(tot_wants);
    out_plan.programs.reserve(tot_progs);

    // 3a. I-MEMO-PIN (M2): BEFORE the first reserve_memo of this plan, pin every committed memo that an op of a
    //     live (non root-skipped) tile reads: Src(resample / folder memo), LoadAcc(prefix memo), any color quad.
    //     A root-skipped tile runs nothing, so the memos it merely looked up stay evictable.
    // I-MEMO-REQ (M3): count the distinct required slots (deferred resample outputs of live tiles).
    sc.memo_pins.clear();
    sc.memo_required.clear();
    for (size_t ti = 0u; ti < num_tiles; ++ti) {
        const auto& po = sc.per_tile[ti];
        if (po.skipped_root_hit) continue;
        for (const TileOp& op : po.ops) {
            const OpCode oc = op.op();
            const uint32_t nq = std::max<uint32_t>(op_quad0_is_pageref(oc) ? 1u : 0u, op_color_quad_count(oc));
            for (uint32_t q = 0u; q < nq; ++q) {
                const PageRef r{ op.quad[q] };
                if (r.kind() == PageKind::Memo) {
                    sc.memo_pins.push_back(r.bits);
                } else if (q == 0u && r.kind() == PageKind::PendingMemo) { // I-QUAD0
                    const uint32_t pidx = r.pending_idx();
                    if (pidx < po.deferred_memos.size() && po.deferred_memos[pidx].resample_idx != UINT32_MAX) {
                        sc.memo_required.push_back(po.deferred_memos[pidx].key);
                    }
                }
            }
        }
    }
    std::sort(sc.memo_pins.begin(), sc.memo_pins.end());
    sc.memo_pins.erase(std::unique(sc.memo_pins.begin(), sc.memo_pins.end()), sc.memo_pins.end());
    for (uint32_t bits : sc.memo_pins) resolver.pin_memo(PageRef{ bits });
    std::sort(sc.memo_required.begin(), sc.memo_required.end(), [](const ContentKey& a, const ContentKey& b) {
        return (a.hi != b.hi) ? (a.hi < b.hi) : (a.lo < b.lo);
    });
    sc.memo_required.erase(std::unique(sc.memo_required.begin(), sc.memo_required.end()), sc.memo_required.end());
    const uint32_t memo_required = static_cast<uint32_t>(sc.memo_required.size());
    out_plan.memo_need_slots = static_cast<uint32_t>(sc.memo_pins.size()) + memo_required;
    const uint32_t memo_evictable = resolver.memo_evictable();
    // Room left for this plan's reservations and the required part still owed. An optional save may only
    // take a slot while room exceeds what the remaining required resamples need.
    uint32_t evictable_left = memo_evictable;
    uint32_t required_left  = memo_required;
    if (memo_required > memo_evictable) {
        // Cannot fit even with every save dropped: refuse at once, zero partial reservations (the engine splits).
        out_plan.memo_exhausted      = true;
        out_plan.all_exact           = false;
        out_plan.has_missing_content = true;
    }

    for (size_t ti = 0u; ti < num_tiles; ++ti) {
        auto& po = sc.per_tile[ti];
        if (!po.tile_exact) out_plan.all_exact = false;
        if (po.plan.has_missing_content || !po.plan.wants.empty()) out_plan.has_missing_content = true;
        if (po.plan.memo_exhausted) {
            out_plan.memo_exhausted      = true;
            out_plan.has_missing_content = true;
        }
        out_plan.tiles_prefix_memo_hit += po.plan.tiles_prefix_memo_hit;
        out_plan.tiles_folder_memo_hit += po.plan.tiles_folder_memo_hit;
        out_plan.tiles_occluded_ops    += po.plan.tiles_occluded_ops;

        if (!po.plan.wants.empty()) {
            out_plan.wants.insert(out_plan.wants.end(), po.plan.wants.begin(), po.plan.wants.end());
        }
        if (po.plan.has_stale) {
            out_plan.has_stale = true;
            out_plan.all_exact = false;
            const size_t room = (out_plan.mat_reqs.size() < kMaxMatReqs) ? (kMaxMatReqs - out_plan.mat_reqs.size()) : 0u;
            const size_t n = std::min(room, po.plan.mat_reqs.size());
            out_plan.mat_reqs.insert(out_plan.mat_reqs.end(), po.plan.mat_reqs.begin(), po.plan.mat_reqs.begin() + static_cast<ptrdiff_t>(n));
        }
        if (out_plan.memo_exhausted) continue;

        if (po.skipped_root_hit) {
            if (po.tile_exact) {
                sc.tile_hists[ti]->prefix_keys.swap(po.next_prefix);
                sc.tile_hists[ti]->folder_keys.swap(po.next_folder);
            }
            ++out_plan.tiles_skipped_root_hit;
            continue;
        }

        // I-SOLID-PAL: dedup this tile's palette into the frame palette BEFORE any memo is reserved for it.
        if (!po.plan.solid_palette.empty()) {
            sc.solid_remap.resize(po.plan.solid_palette.size());
            bool pal_full = false;
            for (size_t k = 0u; k < po.plan.solid_palette.size(); ++k) {
                const uint32_t bgra = po.plan.solid_palette[k];
                auto it = sc.solid_lookup.find(bgra);
                if (it == sc.solid_lookup.end()) {
                    if (out_plan.solid_palette.size() >= kMaxSolidPalette) { pal_full = true; break; }
                    it = sc.solid_lookup.emplace(bgra, static_cast<uint32_t>(out_plan.solid_palette.size())).first;
                    out_plan.solid_palette.push_back(bgra);
                }
                sc.solid_remap[k] = it->second;
            }
            if (pal_full) {
                out_plan.solid_palette_exhausted = true;
                out_plan.memo_exhausted          = true;
                out_plan.all_exact               = false;
                out_plan.has_missing_content     = true;
                continue;
            }
        }
        auto remap_solid = [&](TileOp& op) noexcept {
            const uint32_t nq = op_color_quad_count(op.op());
            for (uint32_t q = 0u; q < nq; ++q) {
                const PageRef r{ op.quad[q] };
                if (r.kind() == PageKind::Solid) op.quad[q] = PageRef::solid(sc.solid_remap[r.solid_idx()]).bits;
            }
        };

        const size_t ops_beg = out_plan.ops.size();
        if (po.deferred_memos.empty()) {
            out_plan.ops.insert(out_plan.ops.end(), po.ops.begin(), po.ops.end());
            if (!po.plan.solid_palette.empty()) {
                for (size_t k = ops_beg; k < out_plan.ops.size(); ++k) remap_solid(out_plan.ops[k]);
            }
        } else {
            for (TileOp op : po.ops) {
                if (!po.plan.solid_palette.empty()) remap_solid(op);
                const PageRef q0{ op.quad[0] };
                if (op_quad0_is_pageref(op.op()) && q0.kind() == PageKind::PendingMemo) { // I-QUAD0
                    const uint32_t pidx = q0.pending_idx();
                    const auto& req = po.deferred_memos[pidx];
                    const bool required = (req.resample_idx != UINT32_MAX);
                    if (!required && evictable_left <= required_left) {
                        // I-MEMO-REQ: this slot is owed to a later required resample -> omit the optional save
                        ++out_plan.memo_saves_dropped;
                        continue;
                    }
                    const PageRef real_ref = required ? resolver.reserve_memo_ephemeral(req.key) : resolver.reserve_memo(req.key);
                    if (real_ref.is_transparent()) {
                        if (required) {
                            out_plan.memo_exhausted      = true;
                            out_plan.all_exact           = false;
                            out_plan.has_missing_content = true;
                            break;
                        }
                        // Optional SaveAcc / SaveSrc when memo pool is full -> simply omit save op
                        ++out_plan.memo_saves_dropped;
                        continue;
                    }
                    if (evictable_left != UINT32_MAX && evictable_left > 0u) --evictable_left;
                    if (required && required_left > 0u) --required_left;
                    op.quad[0] = real_ref.bits;
                    if (required) {
                        PlannedResample pr = po.plan.resamples[req.resample_idx];
                        pr.dst_memo = real_ref;
                        out_plan.resamples.push_back(pr);
                    }
                }
                out_plan.ops.push_back(op);
            }
            if (out_plan.memo_exhausted) {
                out_plan.ops.resize(ops_beg);
                continue;
            }
        }

        if (po.tile_exact) {
            sc.tile_hists[ti]->prefix_keys.swap(po.next_prefix);
            sc.tile_hists[ti]->folder_keys.swap(po.next_folder);
        }
        TileProgram prog{};
        prog.tile     = po.tile;
        prog.root_key = po.root_key;
        prog.op_begin = static_cast<uint32_t>(ops_beg);
        prog.op_count = static_cast<uint32_t>(out_plan.ops.size() - ops_beg);
        prog.exact    = po.tile_exact;
        out_plan.programs.push_back(prog);
    }

    // Deduplicate & sort StreamWants by priority so top/visible tiles stream first!
    if (!out_plan.wants.empty()) {
        std::sort(out_plan.wants.begin(), out_plan.wants.end(), [](const StreamWant& a, const StreamWant& b) {
            if (a.priority != b.priority) return a.priority < b.priority;
            if (a.sid.v != b.sid.v)       return a.sid.v < b.sid.v;
            if (a.lod.k != b.lod.k)       return a.lod.k < b.lod.k;
            if (a.tile.y != b.tile.y)     return a.tile.y < b.tile.y;
            return a.tile.x < b.tile.x;
        });
        out_plan.wants.erase(std::unique(out_plan.wants.begin(), out_plan.wants.end(),
            [](const StreamWant& a, const StreamWant& b) {
                return a.sid == b.sid && a.lod == b.lod && a.tile == b.tile;
            }), out_plan.wants.end());
    }
}

inline void compile_frame(
    const FrameScene&     scene,
    const SurfaceTable&   surfaces,
    const ViewWindow&     win,
    PageResolver&         resolver,
    MemoHistory&          history,
    const CompileOptions& opt,
    FramePlan&            out_plan
) {
    compile_frame_parallel(scene, surfaces, win, resolver, history, opt, out_plan,
        [](size_t n, auto&& fn) { for (size_t i = 0u; i < n; ++i) fn(i); });
}

// ============================================================================
// Pure CPU Reference Interpreter (Executes IDENTICAL TileOp Bytecode & gp_blend_pixel!)
// Used for exhaustive bit-exact GPU-vs-CPU parity testing without needing CSP!
// ============================================================================

struct CpuPageStore {
    std::unordered_map<uint32_t, std::vector<uint32_t>> color_pages; // PageRef.bits -> 65536 BGRA32
    std::unordered_map<uint32_t, std::vector<uint8_t>>  mask_pages;  // PageRef.bits -> 65536 A8
    const uint32_t*                                     lut_rows  = nullptr; // PR 2A: LutBank rows (slot * 256 + i)
    uint32_t                                            lut_slots = 0u;
    const uint32_t*                                     lut3d_words = nullptr; // PR 2B: Lut3DBank words (slot * kSlotWords + node)
    uint32_t                                            lut3d_slots = 0u;
    std::vector<uint32_t>                               solid_palette; // I-SOLID-PAL: FramePlan::solid_palette

    uint32_t load_color(PageRef ref, uint32_t lx, uint32_t ly) const noexcept {
        const PageKind k = ref.kind();
        if (k == PageKind::Transparent) return 0u;
        if (k == PageKind::Solid) {
            const uint32_t idx = ref.solid_idx();
            return (idx < solid_palette.size()) ? solid_palette[idx] : 0u; // out of range == D3D11 OOB SRV read
        }
        auto it = color_pages.find(ref.bits);
        if (it == color_pages.end() || it->second.size() < 65536u) return 0u;
        return it->second[(ly & 255u) * 256u + (lx & 255u)];
    }

    uint32_t load_mask(PageRef ref, uint32_t lx, uint32_t ly) const noexcept {
        const PageKind k = ref.kind();
        if (k == PageKind::Transparent) return 0u;
        if (k == PageKind::SolidMask)   return ref.solid_alpha();
        if (k == PageKind::Mask) {
            auto it = mask_pages.find(ref.bits);
            if (it == mask_pages.end() || it->second.size() < 65536u) return 0u;
            return it->second[(ly & 255u) * 256u + (lx & 255u)];
        }
        auto it = color_pages.find(ref.bits);
        if (it == color_pages.end() || it->second.size() < 65536u) return 0u;
        return (it->second[(ly & 255u) * 256u + (lx & 255u)] >> 24) & 0xFFu;
    }

    void store_memo(PageRef ref, uint32_t lx, uint32_t ly, uint32_t px) {
        if (ref.kind() != PageKind::Memo) return;
        auto& vec = color_pages[ref.bits];
        if (vec.size() < 65536u) vec.assign(65536u, 0x00FFFFFFu);
        vec[(ly & 255u) * 256u + (lx & 255u)] = px;
    }
};

// Count of opcodes `ref_interpret_tile` refused to execute (out-of-table ids).
inline std::atomic<uint64_t> g_ref_unknown_op_total{ 0u };

inline void ref_interpret_tile(
    const TileProgram&          prog,
    std::span<const TileOp>     all_ops,
    CpuPageStore&               store,
    std::vector<uint32_t>&      out_bgra_256x256,
    uint32_t                    step = 1u   // > 1: only every step-th pixel of every step-th row is computed
) {
    out_bgra_256x256.assign(65536u, 0x00FFFFFFu);
    if (step == 0u) step = 1u;
    for (uint32_t py = 0u; py < 256u; py += step) {
        for (uint32_t px = 0u; px < 256u; px += step) {
            uint32_t acc = 0x00FFFFFFu;
            uint32_t src = 0u;
            uint32_t mk1 = 255u;
            uint32_t mk2 = 255u;
            uint32_t sp  = 0u;
            uint32_t stack[kMaxStack];
            for (uint32_t s = 0u; s < kMaxStack; ++s) stack[s] = 0x00FFFFFFu;

            for (uint32_t i = 0u; i < prog.op_count; ++i) {
                const TileOp& o = all_ops[prog.op_begin + i];
                const OpCode  op    = o.op();
                const uint8_t shift = o.shift();
                switch (op) {
                    case OpCode::Src: {
                        const uint32_t sx = (static_cast<uint32_t>(o.org_x()) + px) >> shift;
                        const uint32_t sy = (static_cast<uint32_t>(o.org_y()) + py) >> shift;
                        const uint32_t qi = (((sy >> 8) & 1u) << 1) | ((sx >> 8) & 1u);
                        src = store.load_color(PageRef{ o.quad[qi] }, sx & 255u, sy & 255u);
                        mk1 = 255u;
                        mk2 = 255u;
                        break;
                    }
                    case OpCode::Mask: {
                        const uint32_t sx = (static_cast<uint32_t>(o.org_x()) + px) >> shift;
                        const uint32_t sy = (static_cast<uint32_t>(o.org_y()) + py) >> shift;
                        const uint32_t qi = (((sy >> 8) & 1u) << 1) | ((sx >> 8) & 1u);
                        const uint32_t mv = store.load_mask(PageRef{ o.quad[qi] }, sx & 255u, sy & 255u);
                        if ((o.flags() & 2u) == 0u) mk1 = mv;
                        else                        mk2 = mv;
                        break;
                    }
                    case OpCode::Blend: {
                        acc = gp_blend_pixel(acc, src, o.blend(), o.opacity(), mk1, mk2, o.flags() & 1u);
                        break;
                    }
                    case OpCode::Push: {
                        if (sp < kMaxStack) {
                            stack[sp++] = acc;
                            if ((o.flags() & 1u) == 0u) {
                                acc = 0x00FFFFFFu;
                            }
                        }
                        break;
                    }
                    case OpCode::PopSrc: {
                        if (sp > 0u) {
                            src = acc;
                            acc = stack[--sp];
                            mk1 = 255u;
                            mk2 = 255u;
                        }
                        break;
                    }
                    case OpCode::LoadAcc: {
                        acc = store.load_color(PageRef{ o.quad[0] }, px, py);
                        break;
                    }
                    case OpCode::SaveAcc: {
                        store.store_memo(PageRef{ o.quad[0] }, px, py, acc);
                        break;
                    }
                    case OpCode::SaveSrc: {
                        store.store_memo(PageRef{ o.quad[0] }, px, py, src);
                        break;
                    }
                    case OpCode::Store: {
                        out_bgra_256x256[py * 256u + px] = acc;
                        break;
                    }
                    case OpCode::Colorize: {
                        src = apply_colorize_op(o, src); // straight alpha in, straight alpha out (I-ALPHA)
                        break;
                    }
                    case OpCode::Adjust: {
                        // PR 2A: straight acc -> corrected straight src (alpha 255); I-SRC-RESET.
                        src = apply_adjust_op(o, acc, store.lut_rows, store.lut_slots, store.lut3d_words, store.lut3d_slots);
                        mk1 = 255u;
                        mk2 = 255u;
                        break;
                    }
                    default: {
                        // Reserved / unknown opcode: never silently skipped. Count it (TileVmCS no-ops it)
                        // so tests and telemetry catch a compiler emitting an op the VM cannot execute.
                        g_ref_unknown_op_total.fetch_add(1u, std::memory_order_relaxed);
                        break;
                    }
                }
            }
        }
    }
}

// ============================================================================
// Pure Total & Idempotent Session Lifecycle State Machine
// ============================================================================

enum class SessionPhase : uint8_t {
    Idle        = 0u,
    Armed       = 1u, // Pre-render suppressed; waiting for first GPU frame; NO DComp attached yet
    Playing     = 2u, // Canvas-scoped DComp lease active; GPU renders frames directly
    SettlePaint = 3u, // Stop requested; visual still holds last GPU frame while CSP paints 1 GDI settle frame
    SettleBlit  = 4u, // CPU settle paint done; waiting for ScreenBlit to land in GDI before detaching DComp
};

enum class SessionEvent : uint8_t {
    PlayStartEligible,
    PlayStartRefused,
    PlayStartFailed,
    FirstFrameReady,
    FrameRendered,
    FrameFailed,
    PlayStop,
    SettlePaintDone,
    SettleBlitDone,
    SettleTimeout,
    DisableOrStockMode,
    DeviceLost,
    Shutdown,
};

struct SessionEffects {
    bool acquire_lease     = false;
    bool release_lease     = false;
    bool flush_dwm         = false;
    bool invalidate_canvas = false;
    bool release_vram      = false;
};

struct SessionState {
    SessionPhase phase      = SessionPhase::Idle;
    uint64_t     doc_id     = 0ULL;
    bool         lease_held = false;
    uint64_t     frames     = 0ULL;
};

inline SessionState reduce_session(SessionState s, SessionEvent ev, SessionEffects& eff) noexcept {
    eff = SessionEffects{};
    switch (ev) {
        case SessionEvent::DisableOrStockMode:
        case SessionEvent::DeviceLost:
        case SessionEvent::Shutdown:
            if (s.lease_held) {
                eff.release_lease     = true;
                eff.invalidate_canvas = true;
            }
            eff.release_vram = true;
            s.phase      = SessionPhase::Idle;
            s.lease_held = false;
            s.doc_id     = 0ULL;
            return s;

        case SessionEvent::PlayStartEligible:
            if (s.phase == SessionPhase::Idle || s.phase == SessionPhase::SettlePaint || s.phase == SessionPhase::SettleBlit) {
                s.phase = s.lease_held ? SessionPhase::Playing : SessionPhase::Armed;
            }
            return s;

        case SessionEvent::PlayStartRefused:
            return s;

        case SessionEvent::PlayStartFailed:
            if (s.phase == SessionPhase::Armed) {
                s.phase = SessionPhase::Idle;
            }
            return s;

        case SessionEvent::FirstFrameReady:
            if (s.phase == SessionPhase::Armed) {
                s.phase = SessionPhase::Playing;
                if (!s.lease_held) {
                    s.lease_held      = true;
                    eff.acquire_lease = true;
                }
                ++s.frames;
            } else if (s.phase == SessionPhase::Playing) {
                ++s.frames;
            }
            return s;

        case SessionEvent::FrameRendered:
            if (s.phase == SessionPhase::Playing) {
                ++s.frames;
            }
            return s;

        case SessionEvent::FrameFailed:
        case SessionEvent::PlayStop:
            if (s.phase == SessionPhase::Playing && s.lease_held) {
                s.phase               = SessionPhase::SettlePaint;
                eff.invalidate_canvas = true;
            } else if (s.phase == SessionPhase::Armed) {
                s.phase = SessionPhase::Idle;
            }
            return s;

        case SessionEvent::SettlePaintDone:
            if (s.phase == SessionPhase::SettlePaint) {
                s.phase = SessionPhase::SettleBlit;
            }
            return s;

        case SessionEvent::SettleBlitDone:
            if (s.phase == SessionPhase::SettleBlit || s.phase == SessionPhase::SettlePaint) {
                s.phase = SessionPhase::Idle;
                if (s.lease_held) {
                    s.lease_held      = false;
                    eff.flush_dwm     = true;
                    eff.release_lease = true;
                }
            }
            return s;

        case SessionEvent::SettleTimeout:
            if (s.phase == SessionPhase::SettlePaint || s.phase == SessionPhase::SettleBlit) {
                s.phase = SessionPhase::Idle;
                if (s.lease_held) {
                    s.lease_held          = false;
                    eff.release_lease     = true;
                    eff.invalidate_canvas = true;
                }
            }
            return s;
    }
    return s;
}

} // namespace csp_turbo::gp
