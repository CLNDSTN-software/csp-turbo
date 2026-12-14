#pragma once

// Engine 82 PR 2A: certified 1D / Luma tonal-correction LUTs (pure C++20: no Win32, no D3D11, no CSP
// struct offsets). Fully unit-testable with a mock ProbeCb20Fn.
//
//   LutBaker  classifies a correction layer from what CSP's own correction kernel does to a fixed probe
//             set (CspSandbox::probe_cb20 runs it on the UI thread), extracts an exact 256-entry table and
//             certifies it against every probe (0 LSB). Anything that is not exactly a per-channel 1D map or
//             a luma map (3D color-coupled: Hue/Saturation, Color Balance; alpha-coupled; spatially varying)
//             is reported as such and stays Stock in PR 2A (3D lifted in PR 2B, spatial in PR 3A).
//   LutBank   generation-immutable slot store for the GPU LUT atlas (I-LUT-IMMUTABLE): a new table always
//             goes to a fresh slot; a slot is only reused after it went unreferenced for kRetireFrames
//             frames, so no in-flight plan / pre-plan ever sees its bytes change.
//
// Invalidation (I-LUT-EXACT-INVAL): a certified 1D / Luma table is fully determined by the 256-step gray
// ramp, so `recheck()` re-probes the WHOLE ramp every frame (plus colored sentinels that catch a class
// change, e.g. Hue/Saturation leaving identity) -- never a sparse subset that could miss a single-value
// Binarization threshold or tone-curve point edit.
//
// PR 2B: color-coupled corrections (Hue/Saturation/Luminosity, Color Balance, Channel Mixer, ...) bake a
// tetrahedral 3D LUT on an integer-node grid (Lut3DBaker: 18^3, else 52^3; certified <= 2 LSB against
// 17^3 cell centers + 4096 random + near-gray + saturated ramps) into a generation-immutable Lut3DBank
// slot; recheck = one exact 8192-px probe (all 18^3 nodes + sentinels). ProofBaker bakes the Color Profile
// Proofing LUT (52^3) from CSP's PWColorTranslation::Convert, chunked across frames.

#include "gp_blend_kernels.inl"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace csp_turbo::gp {

enum class LutKind : uint8_t {
    None       = 0u,
    Lut1D_RGB  = 1u, // out = (T[b].B, T[g].G, T[r].R)
    Lut1D_Luma = 2u, // out = T[luma(r, g, b)].BGR
    Lut3D_18   = 3u, // PR 2B: 18^3 tetrahedral grid (step 15, 5,832 integer nodes)
    Lut3D_52   = 4u, // PR 2B: 52^3 tetrahedral grid (step 5, 140,608 integer nodes)
};
static_assert(static_cast<uint32_t>(LutKind::Lut1D_RGB) == GP_LUT_KIND_RGB1D, "LutKind mirrors GP_LUT_KIND_*");
static_assert(static_cast<uint32_t>(LutKind::Lut1D_Luma) == GP_LUT_KIND_LUMA, "LutKind mirrors GP_LUT_KIND_*");
static_assert(static_cast<uint32_t>(LutKind::Lut3D_18) == GP_LUT_KIND_3D18, "LutKind mirrors GP_LUT_KIND_*");
static_assert(static_cast<uint32_t>(LutKind::Lut3D_52) == GP_LUT_KIND_3D52, "LutKind mirrors GP_LUT_KIND_*");

constexpr bool lut_kind_is_3d(LutKind k) noexcept { return k == LutKind::Lut3D_18 || k == LutKind::Lut3D_52; }
constexpr uint32_t lut3d_n(LutKind k) noexcept {
    return (k == LutKind::Lut3D_18) ? 18u : ((k == LutKind::Lut3D_52) ? 52u : 0u);
}
constexpr LutKind lut3d_kind_of_n(uint32_t n) noexcept {
    return (n == 18u) ? LutKind::Lut3D_18 : ((n == 52u) ? LutKind::Lut3D_52 : LutKind::None);
}
// (N - 1) must divide 255 so every node is an exact 8-bit probe input (Gate G5 C4).
static_assert(255u % (18u - 1u) == 0u && 255u % (52u - 1u) == 0u, "3D LUT nodes must land on integer inputs");
static_assert(52u * 52u * 52u <= GP_LUT3D_ATLAS_W * GP_LUT3D_SLOT_ROWS, "one 52^3 LUT fits a 3D atlas slot");

enum class LumaFn : uint8_t {
    Trunc = 0u, // gp_lum_bt601_csp      (0x1421B2F80 * 255 -> cvttsd2si)
    Round = 1u, // gp_lum_bt601_round_csp (0x1421B2F80 * 255 + 0.50000001 -> cvttsd2si, span 0x142533780)
};

enum class LutClass : uint8_t {
    Lut1D        = 0u,
    Luma         = 1u,
    Coupled3D    = 2u, // color-coupled (Hue/Saturation, Color Balance, ...): 3D tetrahedral LUT (PR 2B)
    Spatial      = 3u, // output depends on position: PR 3A
    AlphaCoupled = 4u, // output RGB depends on source alpha: never representable by an RGB LUT
    ProbeFailed  = 5u, // probe refused / faulted / kernel did not write its target
};

// 256 entries, each packed B | G << 8 | R << 16 (alpha byte unused, always 0).
struct LutTable {
    std::array<uint32_t, 256> e{};
    friend bool operator==(const LutTable& a, const LutTable& b) noexcept { return a.e == b.e; }
};

// FNV-1a over every table byte + kind + luma fn (I-KEY-COMPLETE). Never 0 for an active table.
inline uint64_t lut_content_hash(const LutTable& t, LutKind kind, LumaFn luma) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mix = [&](uint32_t byte) noexcept { h ^= (byte & 0xFFu); h *= 0x100000001B3ULL; };
    mix(static_cast<uint32_t>(kind));
    mix(static_cast<uint32_t>(luma));
    for (uint32_t v : t.e) { mix(v); mix(v >> 8); mix(v >> 16); }
    return h | 1ULL;
}

struct LutCert {
    LutKind  kind         = LutKind::None;
    LumaFn   luma         = LumaFn::Trunc;
    uint8_t  max_err_lsb  = 255u; // worst channel error of the model over every probe
    bool     certified    = false; // max_err_lsb <= 1
    uint64_t content_hash = 0ULL;  // lut_content_hash(table, kind, luma)
    uint32_t probes       = 0u;    // probe pixels the model was certified against
};

// Payload of NodeKind::AdjustLut (resolved on the UI thread; inactive until certified + slot assigned).
struct AdjustSpec {
    LutKind  kind         = LutKind::None;
    LumaFn   luma         = LumaFn::Trunc;
    uint16_t slot         = 0u;   // LutBank slot (row of the 1D atlas) or Lut3DBank slot (3D kinds)
    uint64_t content_hash = 0ULL; // LutCert::content_hash

    constexpr bool active() const noexcept {
        return (kind == LutKind::Lut1D_RGB || kind == LutKind::Lut1D_Luma || lut_kind_is_3d(kind)) && content_hash != 0ULL;
    }
    constexpr bool is_3d() const noexcept { return lut_kind_is_3d(kind); }
    // Deterministic content key (slot-independent: identical tables hash identically in any slot).
    constexpr uint64_t key() const noexcept {
        if (!active()) return 0ULL;
        uint64_t h = 0x41444A5553544C55ULL; // "ADJUSTLU"
        h ^= content_hash; h *= 0x100000001B3ULL; h ^= h >> 29;
        h ^= static_cast<uint64_t>(kind) | (static_cast<uint64_t>(luma) << 8); h *= 0x100000001B3ULL; h ^= h >> 31;
        return h | 1ULL;
    }
};

// CPU evaluation of a table on a straight BGRA pixel: exactly what OpCode::Adjust computes.
inline uint32_t lut_eval(const uint32_t* rows256, LutKind kind, LumaFn luma, uint32_t px) noexcept {
    const uint32_t b = px & 0xFFu, g = (px >> 8) & 0xFFu, r = (px >> 16) & 0xFFu;
    const uint32_t l = gp_adjust_luma_index(px, static_cast<uint32_t>(luma));
    return gp_adjust_apply(static_cast<uint32_t>(kind), rows256[b], rows256[g], rows256[r], rows256[l]);
}
inline uint32_t lut_eval(const LutTable& t, LutKind kind, LumaFn luma, uint32_t px) noexcept {
    return lut_eval(t.e.data(), kind, luma, px);
}

// PR 2B: CPU evaluation of a tetrahedral 3D LUT (nodes packed B | G<<8 | R<<16, n^3 entries): exactly what
// OpCode::Adjust (3D kinds) and the vp_ps_ proof pass compute. Returns the corrected straight pixel, alpha 255.
inline uint32_t lut3d_eval(const uint32_t* nodes, uint32_t n, uint32_t px) noexcept {
    uint32_t i0 = 0u, s1 = 0u, s2 = 0u, f1 = 0u, f2 = 0u, f3 = 0u;
    gp_lut3d_cell(px, n, i0, s1, s2, f1, f2, f3);
    uint32_t sb = 0u, sg = 0u, sr = 0u;
    for (uint32_t k = 0u; k < 4u; ++k) {
        gp_lut3d_accum(sb, sg, sr, nodes[gp_lut3d_vidx(k, n, i0, s1, s2)], gp_lut3d_vweight(k, f1, f2, f3));
    }
    return gp_lut3d_finish(sb, sg, sr);
}

// Probe callback (CspSandbox::probe_cb20 live, mocks in tests). `in` holds `n` straight BGRA pixels laid
// out row-major in rows of kProbeRowPx; before running the correction the implementation fills the
// correction target with `target_fill` (BGR), then writes the corrected RGB of every input pixel to
// `out` (alpha byte ignored). Returns false on refusal or fault.
using ProbeCb20Fn = bool (*)(void* ctx, const uint32_t* in_bgra, uint32_t* out_bgra, uint32_t n, uint32_t target_fill) noexcept;
static constexpr uint32_t kProbeRowPx = 256u;

class LutBaker {
public:
    // Full-probe row layout (each row 256 px).
    static constexpr uint32_t kRowRamp      = 0u;  // gray i, a = 255
    static constexpr uint32_t kRowRampRev   = 1u;  // gray 255 - i, a = 255           (spatial check)
    static constexpr uint32_t kRowRand0     = 2u;  // rows 2..17: 4096 colors, a = 255 (1D / luma certification)
    static constexpr uint32_t kRandRows     = 16u;
    static constexpr uint32_t kRowAlphaRamp = 18u; // gray i, a = 128                  (alpha coupling)
    static constexpr uint32_t kRowAlphaRand = 19u; // colors of row 2, a = 1..254      (alpha coupling)
    static constexpr uint32_t kRowShifted   = 20u; // colors of row 3 rotated by 97 px (spatial check)
    static constexpr uint32_t kFullRows     = 21u;
    static constexpr uint32_t kFullPx       = kFullRows * kProbeRowPx;
    static constexpr uint32_t kRecheckPx    = 2u * kProbeRowPx; // ramp + 256 colored sentinels
    static constexpr uint32_t kFillA        = 0x00000000u;
    static constexpr uint32_t kFillB        = 0x00FFFFFFu;

    struct Result {
        LutClass cls = LutClass::ProbeFailed;
        LutTable table{};
        LutCert  cert{};
    };

    static uint32_t rand_color(uint32_t i) noexcept {
        uint32_t x = i * 0x9E3779B9u + 0x7F4A7C15u;
        x ^= x >> 16; x *= 0x85EBCA6Bu; x ^= x >> 13; x *= 0xC2B2AE35u; x ^= x >> 16;
        return x & 0x00FFFFFFu;
    }

    static const std::vector<uint32_t>& full_probe() {
        static const std::vector<uint32_t> v = [] {
            std::vector<uint32_t> p(kFullPx, 0u);
            for (uint32_t i = 0u; i < 256u; ++i) {
                p[kRowRamp * 256u + i]      = 0xFF000000u | (i * 0x010101u);
                p[kRowRampRev * 256u + i]   = 0xFF000000u | ((255u - i) * 0x010101u);
                p[kRowAlphaRamp * 256u + i] = 0x80000000u | (i * 0x010101u);
            }
            for (uint32_t i = 0u; i < kRandRows * 256u; ++i) {
                uint32_t c = rand_color(i);
                // Edge coverage: every 16th probe pins one channel to 0 or 255.
                if ((i & 15u) == 0u) c = (c & 0xFFFF00u) | (((i >> 4) & 1u) ? 0xFFu : 0u);
                if ((i & 15u) == 5u) c = (c & 0x00FFFFu) | ((((i >> 4) & 1u) ? 0xFFu : 0u) << 16);
                p[kRowRand0 * 256u + i] = 0xFF000000u | c;
            }
            for (uint32_t i = 0u; i < 256u; ++i) {
                const uint32_t a = 1u + (i * 37u) % 254u;
                p[kRowAlphaRand * 256u + i] = (a << 24) | (p[kRowRand0 * 256u + i] & 0x00FFFFFFu);
                p[kRowShifted * 256u + i]   = p[(kRowRand0 + 1u) * 256u + ((i + 97u) & 255u)];
            }
            return p;
        }();
        return v;
    }

    static const std::vector<uint32_t>& recheck_probe() {
        static const std::vector<uint32_t> v = [] {
            std::vector<uint32_t> p(kRecheckPx, 0u);
            for (uint32_t i = 0u; i < 256u; ++i) {
                p[i]        = 0xFF000000u | (i * 0x010101u);
                p[256u + i] = 0xFF000000u | rand_color(0x51000u + i);
            }
            return p;
        }();
        return v;
    }

    // Pure classification + certification of one full-probe run (`out` = corrected RGB per input pixel).
    static Result classify(const uint32_t* in, const uint32_t* out, uint32_t n) noexcept {
        Result r{};
        if (!in || !out || n < kFullPx) return r;
        auto rgb = [](uint32_t v) noexcept { return v & 0x00FFFFFFu; };
        const uint32_t* ramp = out + kRowRamp * 256u;
        for (uint32_t i = 0u; i < 256u; ++i) r.table.e[i] = rgb(ramp[i]);

        // Spatial: identical inputs at different positions must give identical outputs.
        for (uint32_t i = 0u; i < 256u; ++i) {
            if (rgb(out[kRowRampRev * 256u + i]) != r.table.e[255u - i] ||
                rgb(out[kRowShifted * 256u + i]) != rgb(out[(kRowRand0 + 1u) * 256u + ((i + 97u) & 255u)])) {
                r.cls = LutClass::Spatial;
                return r;
            }
        }
        // Alpha coupling: same RGB at a different (non-zero) alpha must give the same RGB.
        for (uint32_t i = 0u; i < 256u; ++i) {
            if (rgb(out[kRowAlphaRamp * 256u + i]) != r.table.e[i] ||
                rgb(out[kRowAlphaRand * 256u + i]) != rgb(out[kRowRand0 * 256u + i])) {
                r.cls = LutClass::AlphaCoupled;
                return r;
            }
        }
        const uint32_t n_cert = kRandRows * 256u + 256u; // random colors + the ramp itself
        auto max_err_of = [&](LutKind k, LumaFn f) noexcept -> uint32_t {
            uint32_t worst = 0u;
            auto acc = [&](uint32_t px_in, uint32_t px_out) noexcept {
                const uint32_t e = lut_eval(r.table, k, f, px_in);
                for (uint32_t s = 0u; s < 24u; s += 8u) {
                    const int32_t d = static_cast<int32_t>((e >> s) & 0xFFu) - static_cast<int32_t>((px_out >> s) & 0xFFu);
                    worst = std::max<uint32_t>(worst, static_cast<uint32_t>(d < 0 ? -d : d));
                }
            };
            for (uint32_t i = 0u; i < 256u; ++i) acc(in[kRowRamp * 256u + i], out[kRowRamp * 256u + i]);
            for (uint32_t i = 0u; i < kRandRows * 256u; ++i) acc(in[kRowRand0 * 256u + i], out[kRowRand0 * 256u + i]);
            return worst;
        };
        struct Cand { LutKind k; LumaFn f; LutClass c; };
        const Cand cands[3] = {
            { LutKind::Lut1D_RGB,  LumaFn::Trunc, LutClass::Lut1D },
            { LutKind::Lut1D_Luma, LumaFn::Trunc, LutClass::Luma },
            { LutKind::Lut1D_Luma, LumaFn::Round, LutClass::Luma },
        };
        uint32_t best = 255u;
        for (const Cand& c : cands) {
            const uint32_t e = max_err_of(c.k, c.f);
            best = std::min(best, e);
            if (e == 0u) { // exact (0 LSB) or nothing: a 1-LSB model would show visible drift vs CSP
                r.cls               = c.c;
                r.cert.kind         = c.k;
                r.cert.luma         = c.f;
                r.cert.max_err_lsb  = 0u;
                r.cert.certified    = true;
                r.cert.probes       = n_cert;
                r.cert.content_hash = lut_content_hash(r.table, c.k, c.f);
                return r;
            }
        }
        r.cls = LutClass::Coupled3D;
        r.cert.max_err_lsb = static_cast<uint8_t>(std::min<uint32_t>(best, 255u));
        r.cert.probes      = n_cert;
        return r;
    }

    // Full bake: two runs with different target fills (a kernel that did not write its target is a
    // ProbeFailed, never an "identity" LUT), then classify + certify.
    static Result bake(ProbeCb20Fn fn, void* ctx) noexcept {
        Result r{};
        if (!fn) return r;
        const std::vector<uint32_t>& in = full_probe();
        std::vector<uint32_t> out_a(kFullPx, 0u), out_b(kFullPx, 0u);
        if (!fn(ctx, in.data(), out_a.data(), kFullPx, kFillA)) return r;
        if (!fn(ctx, in.data(), out_b.data(), kFullPx, kFillB)) return r;
        for (uint32_t i = 0u; i < kFullPx; ++i) {
            if ((in[i] >> 24) == 0u) continue;
            if (((out_a[i] ^ out_b[i]) & 0x00FFFFFFu) != 0u) return r; // ProbeFailed
        }
        return classify(in.data(), out_a.data(), kFullPx);
    }

    // I-LUT-EXACT-INVAL: true iff the live correction still equals the certified table on the FULL ramp
    // and on every colored sentinel (one probe call, 512 px).
    static bool recheck(ProbeCb20Fn fn, void* ctx, const LutTable& t, const LutCert& c) noexcept {
        if (!fn || !c.certified) return false;
        const std::vector<uint32_t>& in = recheck_probe();
        std::array<uint32_t, kRecheckPx> out{};
        if (!fn(ctx, in.data(), out.data(), kRecheckPx, kFillA)) return false;
        return recheck_matches(in.data(), out.data(), t, c);
    }
    static bool recheck_matches(const uint32_t* in, const uint32_t* out, const LutTable& t, const LutCert& c) noexcept {
        for (uint32_t i = 0u; i < 256u; ++i) {
            if ((out[i] & 0x00FFFFFFu) != t.e[i]) return false; // exact 256-step ramp
        }
        for (uint32_t i = 256u; i < kRecheckPx; ++i) {
            if ((out[i] & 0x00FFFFFFu) != (lut_eval(t, c.kind, c.luma, in[i]) & 0x00FFFFFFu)) return false;
        }
        return true;
    }
};

// Generation-immutable slot store backing the GPU LUT atlas (256 x kSlots, R32_UINT rows).
class LutBank {
public:
    static constexpr uint32_t kSlots        = 256u;
    static constexpr uint32_t kRetireFrames = 3u;
    static constexpr uint32_t kNoSlot       = 0xFFFFu;
    static constexpr uint64_t gpu_bytes() noexcept { return static_cast<uint64_t>(kSlots) * 256u * 4u; }

    LutBank() { reset(); }

    void reset() {
        rows_.assign(static_cast<size_t>(kSlots) * 256u, 0u);
        slots_.assign(kSlots, Slot{});
        by_hash_.clear();
        dirty_.clear();
        frame_ = 1ULL;
        bakes_ = 0ULL;
    }

    // Once per paint, on the UI thread, before any acquire()/touch() of that paint.
    void begin_frame(uint64_t frame_no) noexcept { if (frame_no > frame_) frame_ = frame_no; }
    uint64_t frame() const noexcept { return frame_; }

    // Existing slot for `hash` (and keep it alive this frame), else kNoSlot.
    uint32_t touch(uint64_t hash) noexcept {
        auto it = by_hash_.find(hash);
        if (it == by_hash_.end()) return kNoSlot;
        slots_[it->second].last_used = frame_;
        return it->second;
    }

    // Slot holding `t` (hash `hash`). A new table always goes to a slot that is free or has been
    // unreferenced for >= kRetireFrames frames: bytes of a slot referenced by any plan never change.
    uint32_t acquire(const LutTable& t, uint64_t hash) {
        if (hash == 0ULL) return kNoSlot;
        if (const uint32_t s = touch(hash); s != kNoSlot) return s;
        uint32_t pick = kNoSlot;
        uint64_t oldest = ~0ULL;
        for (uint32_t i = 0u; i < kSlots; ++i) {
            const Slot& sl = slots_[i];
            if (!sl.used) { pick = i; break; }
            if (sl.last_used + kRetireFrames <= frame_ && sl.last_used < oldest) { oldest = sl.last_used; pick = i; }
        }
        if (pick == kNoSlot) return kNoSlot; // every slot referenced recently: caller goes Stock
        Slot& sl = slots_[pick];
        if (sl.used) by_hash_.erase(sl.hash);
        sl.used = true;
        sl.hash = hash;
        sl.last_used = frame_;
        std::memcpy(rows_.data() + static_cast<size_t>(pick) * 256u, t.e.data(), 256u * sizeof(uint32_t));
        by_hash_[hash] = pick;
        dirty_.push_back(pick);
        ++bakes_;
        return pick;
    }

    // Slots whose rows must be uploaded before the next dispatch (D3D11 owner thread == UI thread).
    void take_dirty(std::vector<uint32_t>& out) {
        out.swap(dirty_);
        dirty_.clear();
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }
    void mark_all_dirty() {
        dirty_.clear();
        for (uint32_t i = 0u; i < kSlots; ++i) if (slots_[i].used) dirty_.push_back(i);
    }

    const uint32_t* rows() const noexcept { return rows_.data(); }
    const uint32_t* row(uint32_t slot) const noexcept {
        return (slot < kSlots) ? rows_.data() + static_cast<size_t>(slot) * 256u : nullptr;
    }
    uint32_t live_slots() const noexcept {
        uint32_t n = 0u;
        for (const Slot& s : slots_) n += s.used ? 1u : 0u;
        return n;
    }
    uint64_t bakes() const noexcept { return bakes_; }
    uint64_t hash_of(uint32_t slot) const noexcept { return (slot < kSlots && slots_[slot].used) ? slots_[slot].hash : 0ULL; }

private:
    struct Slot {
        uint64_t hash      = 0ULL;
        uint64_t last_used = 0ULL;
        bool     used      = false;
    };
    std::vector<uint32_t>                  rows_;
    std::vector<Slot>                      slots_;
    std::unordered_map<uint64_t, uint32_t> by_hash_;
    std::vector<uint32_t>                  dirty_;
    uint64_t                               frame_ = 1ULL;
    uint64_t                               bakes_ = 0ULL;
};


// ============================================================================
// PR 2B: tetrahedral 3D LUTs (3D-coupled tonal corrections + Color Profile Proofing)
// ============================================================================

// A baked 3D LUT: n^3 nodes (index (ir * n + ig) * n + ib), each packed B | G<<8 | R<<16.
struct Lut3DTable {
    LutKind               kind = LutKind::None;
    uint32_t              n    = 0u;
    std::vector<uint32_t> nodes;
};

// FNV-1a over kind + n + every node byte (I-KEY-COMPLETE). Never 0.
inline uint64_t lut3d_content_hash(const uint32_t* nodes, uint32_t n, LutKind kind) noexcept {
    uint64_t h = 0xCBF29CE484222325ULL;
    auto mix = [&](uint32_t byte) noexcept { h ^= (byte & 0xFFu); h *= 0x100000001B3ULL; };
    mix(static_cast<uint32_t>(kind));
    mix(n); mix(n >> 8);
    const size_t cnt = static_cast<size_t>(n) * n * n;
    for (size_t i = 0; i < cnt && nodes; ++i) { const uint32_t v = nodes[i]; mix(v); mix(v >> 8); mix(v >> 16); }
    return h | 1ULL;
}
inline uint64_t lut3d_content_hash(const Lut3DTable& t) noexcept {
    return lut3d_content_hash(t.nodes.data(), t.n, t.kind);
}

class Lut3DBaker {
public:
    static constexpr uint32_t kChunkPx    = kProbeRowPx * 32u; // CspSandbox probe scratch (kCorrProbeMaxRows)
    static constexpr uint32_t kMaxErr18   = 1u;  // 18^3 accepted only within 1 LSB, else 52^3
    static constexpr uint32_t kMaxErrCert = 2u;  // certification bound (Gate G5): > 2 LSB -> Stock
    static constexpr uint32_t kRecheckPx  = kChunkPx; // 18^3 nodes + certification sentinels, ONE probe call

    struct Result {
        LutClass              cls = LutClass::ProbeFailed; // Coupled3D (certified or not) / ProbeFailed
        Lut3DTable            table{};
        LutCert               cert{};
        std::vector<uint32_t> recheck_ref; // exact RGB of recheck_probe() at bake time (I-LUT-EXACT-INVAL)
    };

    static uint32_t round_up_px(uint32_t n) noexcept { return (n + kProbeRowPx - 1u) / kProbeRowPx * kProbeRowPx; }

    static uint32_t node_px(uint32_t idx, uint32_t n) noexcept {
        const uint32_t step = 255u / (n - 1u);
        const uint32_t ib = idx % n, ig = (idx / n) % n, ir = idx / (n * n);
        return 0xFF000000u | (ib * step) | ((ig * step) << 8) | ((ir * step) << 16);
    }

    // Every grid node as an opaque straight probe pixel (padded to whole probe rows with black).
    static std::vector<uint32_t> grid_probe(uint32_t n) {
        const uint32_t cnt = n * n * n;
        std::vector<uint32_t> p(round_up_px(cnt), 0xFF000000u);
        for (uint32_t i = 0u; i < cnt; ++i) p[i] = node_px(i, n);
        return p;
    }

    // Certification set (~40.5k px): all 17^3 integer cell centers of the step-15 grid (7 + 15k, never a node of
    // either grid), 4096 random colors, near-gray (+-1..2 off the diagonal) and saturated primary /
    // secondary / hue-edge ramps. Padded with opaque black.
    static const std::vector<uint32_t>& cert_probe() {
        static const std::vector<uint32_t> v = [] {
            std::vector<uint32_t> p;
            p.reserve(40960u);
            auto px = [](uint32_t r, uint32_t g, uint32_t b) noexcept {
                return 0xFF000000u | (b & 0xFFu) | ((g & 0xFFu) << 8) | ((r & 0xFFu) << 16);
            };
            for (uint32_t r = 0u; r < 17u; ++r)
                for (uint32_t g = 0u; g < 17u; ++g)
                    for (uint32_t b = 0u; b < 17u; ++b) p.push_back(px(7u + 15u * r, 7u + 15u * g, 7u + 15u * b));
            for (uint32_t i = 0u; i < 4096u; ++i) p.push_back(0xFF000000u | LutBaker::rand_color(0x3D000u + i));
            for (uint32_t t = 0u; t < 256u; ++t) {
                const uint32_t u = (t < 255u) ? t + 1u : t - 1u, d = (t > 1u) ? t - 2u : t + 2u;
                p.push_back(px(t, u, t)); p.push_back(px(u, t, d)); p.push_back(px(t, t, d));
            }
            for (uint32_t t = 0u; t < 256u; ++t) {
                p.push_back(px(t, 0u, 0u));   p.push_back(px(0u, t, 0u));   p.push_back(px(0u, 0u, t));
                p.push_back(px(t, t, 0u));    p.push_back(px(0u, t, t));    p.push_back(px(t, 0u, t));
                p.push_back(px(255u, t, 0u)); p.push_back(px(t, 255u, 0u)); p.push_back(px(0u, 255u, t));
                p.push_back(px(0u, t, 255u)); p.push_back(px(t, 0u, 255u)); p.push_back(px(255u, 0u, t));
            }
            // Dense dark / light corners: every integer color in [0, 23]^3 and [232, 255]^3. HSL-style saturation
            // (d / (max + min), d / (2 - max - min)) is steepest there; sparse sets missed 3-LSB cells near black.
            for (uint32_t r = 0u; r < 24u; ++r)
                for (uint32_t g = 0u; g < 24u; ++g)
                    for (uint32_t b = 0u; b < 24u; ++b) { p.push_back(px(r, g, b)); p.push_back(px(232u + r, 232u + g, 232u + b)); }
            p.resize(round_up_px(static_cast<uint32_t>(p.size())), 0xFF000000u);
            return p;
        }();
        return v;
    }

    // Per-frame exact recheck set (one probe call): every 18^3 node (also nodes of the 52^3 grid) followed
    // by the first certification sentinels (cell centers, then random colors).
    static const std::vector<uint32_t>& recheck_probe() {
        static const std::vector<uint32_t> v = [] {
            std::vector<uint32_t> p(kRecheckPx, 0xFF000000u);
            const uint32_t nodes = 18u * 18u * 18u;
            for (uint32_t i = 0u; i < nodes; ++i) p[i] = node_px(i, 18u);
            const std::vector<uint32_t>& c = cert_probe();
            for (uint32_t i = nodes; i < kRecheckPx; ++i) p[i] = c[i - nodes];
            return p;
        }();
        return v;
    }

    // Probe `n` pixels (any multiple of kProbeRowPx) in chunks the sandbox scratch accepts.
    static bool probe_all(ProbeCb20Fn fn, void* ctx, const uint32_t* in, uint32_t* out, uint32_t n) noexcept {
        if (!fn || (n % kProbeRowPx) != 0u) return false;
        for (uint32_t off = 0u; off < n; off += kChunkPx) {
            const uint32_t m = std::min<uint32_t>(kChunkPx, n - off);
            if (!fn(ctx, in + off, out + off, m, LutBaker::kFillA)) return false;
        }
        return true;
    }

    // Worst channel error (LSB) of the tetrahedral model against reference outputs `out` for inputs `in`.
    static uint32_t max_err(const uint32_t* nodes, uint32_t n, const uint32_t* in, const uint32_t* out, uint32_t cnt) noexcept {
        uint32_t worst = 0u;
        for (uint32_t i = 0u; i < cnt; ++i) {
            const uint32_t e = lut3d_eval(nodes, n, in[i]);
            for (uint32_t s = 0u; s < 24u; s += 8u) {
                const int32_t d = static_cast<int32_t>((e >> s) & 0xFFu) - static_cast<int32_t>((out[i] >> s) & 0xFFu);
                worst = std::max<uint32_t>(worst, static_cast<uint32_t>(d < 0 ? -d : d));
            }
        }
        return worst;
    }

    // Bake 18^3; if it misses the certification set by > 1 LSB, bake 52^3; certify (<= 2 LSB) or report
    // Coupled3D uncertified (-> Stock). `recheck_ref` is captured either way (cheap negative cache).
    static Result bake(ProbeCb20Fn fn, void* ctx) {
        Result r{};
        if (!fn) return r;
        const std::vector<uint32_t>& cin = cert_probe();
        const uint32_t ncert = static_cast<uint32_t>(cin.size());
        std::vector<uint32_t> cout(ncert, 0u);
        if (!probe_all(fn, ctx, cin.data(), cout.data(), ncert)) return r;
        uint32_t best = 255u;
        for (uint32_t n : { 18u, 52u }) {
            const std::vector<uint32_t> gin = grid_probe(n);
            std::vector<uint32_t> gout(gin.size(), 0u);
            if (!probe_all(fn, ctx, gin.data(), gout.data(), static_cast<uint32_t>(gin.size()))) return Result{};
            const uint32_t cnt = n * n * n;
            Lut3DTable t{};
            t.kind = lut3d_kind_of_n(n);
            t.n    = n;
            t.nodes.resize(cnt);
            for (uint32_t i = 0u; i < cnt; ++i) t.nodes[i] = gout[i] & 0x00FFFFFFu;
            const uint32_t e = max_err(t.nodes.data(), n, cin.data(), cout.data(), ncert);
            best = std::min(best, e);
            r.cls = LutClass::Coupled3D;
            if (e <= ((n == 18u) ? kMaxErr18 : kMaxErrCert)) {
                r.cert.kind         = t.kind;
                r.cert.max_err_lsb  = static_cast<uint8_t>(e);
                r.cert.certified    = true;
                r.cert.probes       = ncert;
                r.cert.content_hash = lut3d_content_hash(t);
                r.table             = std::move(t);
                break;
            }
        }
        if (!r.cert.certified) {
            r.cert.max_err_lsb = static_cast<uint8_t>(std::min<uint32_t>(best, 255u));
            r.cert.probes      = ncert;
        }
        r.recheck_ref.assign(kRecheckPx, 0u);
        if (!probe_all(fn, ctx, recheck_probe().data(), r.recheck_ref.data(), kRecheckPx)) return Result{};
        for (uint32_t& v : r.recheck_ref) v &= 0x00FFFFFFu;
        return r;
    }

    // I-LUT-EXACT-INVAL: true iff the live kernel still reproduces `ref` exactly on every 18^3 node and
    // every sentinel (one probe call, 8192 px).
    static bool recheck(ProbeCb20Fn fn, void* ctx, const std::vector<uint32_t>& ref) {
        if (!fn || ref.size() != kRecheckPx) return false;
        std::vector<uint32_t> out(kRecheckPx, 0u);
        if (!fn(ctx, recheck_probe().data(), out.data(), kRecheckPx, LutBaker::kFillA)) return false;
        for (uint32_t i = 0u; i < kRecheckPx; ++i) if ((out[i] & 0x00FFFFFFu) != ref[i]) return false;
        return true;
    }
};

// Generation-immutable slot store backing the GPU 3D LUT atlas (R32_UINT, GP_LUT3D_ATLAS_W wide,
// GP_LUT3D_SLOT_ROWS rows per slot). Same retirement contract as LutBank (I-LUT-IMMUTABLE). The slot
// count is sized by the engine from the gpu_playback_lut_vram_mb reservation (0 = 3D LUTs disabled).
class Lut3DBank {
public:
    static constexpr uint32_t kMaxSlots     = 16u;
    static constexpr uint32_t kSlotWords    = GP_LUT3D_ATLAS_W * GP_LUT3D_SLOT_ROWS;
    static constexpr uint32_t kRetireFrames = LutBank::kRetireFrames;
    static constexpr uint32_t kNoSlot       = LutBank::kNoSlot;
    static constexpr uint64_t slot_bytes() noexcept { return static_cast<uint64_t>(kSlotWords) * 4u; }
    static constexpr uint64_t gpu_bytes(uint32_t slots) noexcept { return slot_bytes() * slots; }

    Lut3DBank() = default;

    void reset(uint32_t slots) {
        slots_n_ = std::min<uint32_t>(slots, kMaxSlots);
        words_.assign(static_cast<size_t>(slots_n_) * kSlotWords, 0u);
        slots_.assign(slots_n_, Slot{});
        by_hash_.clear();
        dirty_.clear();
        frame_ = 1ULL;
        bakes_ = 0ULL;
    }

    uint32_t slots() const noexcept { return slots_n_; }
    void begin_frame(uint64_t frame_no) noexcept { if (frame_no > frame_) frame_ = frame_no; }
    uint64_t frame() const noexcept { return frame_; }

    uint32_t touch(uint64_t hash) noexcept {
        auto it = by_hash_.find(hash);
        if (it == by_hash_.end()) return kNoSlot;
        slots_[it->second].last_used = frame_;
        return it->second;
    }

    uint32_t acquire(const Lut3DTable& t, uint64_t hash) {
        if (hash == 0ULL || t.n < 2u || static_cast<size_t>(t.n) * t.n * t.n > kSlotWords ||
            t.nodes.size() != static_cast<size_t>(t.n) * t.n * t.n) return kNoSlot;
        if (const uint32_t s = touch(hash); s != kNoSlot) return s;
        uint32_t pick = kNoSlot;
        uint64_t oldest = ~0ULL;
        for (uint32_t i = 0u; i < slots_n_; ++i) {
            const Slot& sl = slots_[i];
            if (!sl.used) { pick = i; break; }
            if (sl.last_used + kRetireFrames <= frame_ && sl.last_used < oldest) { oldest = sl.last_used; pick = i; }
        }
        if (pick == kNoSlot) return kNoSlot; // caller goes Stock (SlotExhausted)
        Slot& sl = slots_[pick];
        if (sl.used) by_hash_.erase(sl.hash);
        sl.used = true;
        sl.hash = hash;
        sl.last_used = frame_;
        uint32_t* dst = words_.data() + static_cast<size_t>(pick) * kSlotWords;
        std::memcpy(dst, t.nodes.data(), t.nodes.size() * sizeof(uint32_t));
        std::memset(dst + t.nodes.size(), 0, (kSlotWords - t.nodes.size()) * sizeof(uint32_t));
        by_hash_[hash] = pick;
        dirty_.push_back(pick);
        ++bakes_;
        return pick;
    }

    void take_dirty(std::vector<uint32_t>& out) {
        out.swap(dirty_);
        dirty_.clear();
        std::sort(out.begin(), out.end());
        out.erase(std::unique(out.begin(), out.end()), out.end());
    }
    void mark_all_dirty() {
        dirty_.clear();
        for (uint32_t i = 0u; i < slots_n_; ++i) if (slots_[i].used) dirty_.push_back(i);
    }

    const uint32_t* words() const noexcept { return words_.empty() ? nullptr : words_.data(); }
    const uint32_t* slot_words(uint32_t slot) const noexcept {
        return (slot < slots_n_) ? words_.data() + static_cast<size_t>(slot) * kSlotWords : nullptr;
    }
    uint32_t live_slots() const noexcept {
        uint32_t n = 0u;
        for (const Slot& s : slots_) n += s.used ? 1u : 0u;
        return n;
    }
    uint64_t bakes() const noexcept { return bakes_; }
    uint64_t hash_of(uint32_t slot) const noexcept { return (slot < slots_n_ && slots_[slot].used) ? slots_[slot].hash : 0ULL; }

private:
    struct Slot {
        uint64_t hash      = 0ULL;
        uint64_t last_used = 0ULL;
        bool     used      = false;
    };
    uint32_t                               slots_n_ = 0u;
    std::vector<uint32_t>                  words_;
    std::vector<Slot>                      slots_;
    std::unordered_map<uint64_t, uint32_t> by_hash_;
    std::vector<uint32_t>                  dirty_;
    uint64_t                               frame_ = 1ULL;
    uint64_t                               bakes_ = 0ULL;
};

// ---------------------------------------------------------------------------------------------
// Color Profile Proofing (Gate G5 §1): CSP's PWColorTranslation::Convert (0x141BAEE30) maps straight
// 8-bit RGB in place (alpha never read). ProofBaker probes it at every node of the 52^3 integer grid
// (140,608 calls), chunked across frames within a microsecond budget, then certifies the tetrahedral
// model against the same set as 3D corrections (<= 2 LSB). Stepped CMYK ink curves fail -> Stock.
// Pure C++ (the converter is a callback): `fn(ctx, in, out, n)` writes Convert(in[i]) RGB to out[i].
// ---------------------------------------------------------------------------------------------
using ProofConvertFn = bool (*)(void* ctx, const uint32_t* in_bgra, uint32_t* out_bgra, uint32_t n) noexcept;

class ProofBaker {
public:
    enum class State : uint8_t { Idle = 0u, Grid = 1u, Cert = 2u, Ready = 3u, Uncertified = 4u, Failed = 5u };
    static constexpr uint32_t kN       = 52u;
    static constexpr uint32_t kNodes   = kN * kN * kN;
    static constexpr uint32_t kChunk   = 512u;
    static constexpr uint32_t kMaxErr  = Lut3DBaker::kMaxErrCert;
    static constexpr uint32_t kSentinelAxis = 5u; // 5^3 = 125 per-frame node sentinels (all 8 corners)
    static constexpr uint32_t kSentinels    = kSentinelAxis * kSentinelAxis * kSentinelAxis;

    void reset() noexcept {
        state_ = State::Idle; key_ = 0ULL; next_ = 0u; cert_ = LutCert{};
        nodes_.clear(); nodes_.shrink_to_fit(); cert_out_.clear(); cert_out_.shrink_to_fit();
    }
    void begin(uint64_t key) {
        state_ = State::Grid;
        key_   = key;
        next_  = 0u;
        cert_  = LutCert{};
        nodes_.assign(kNodes, 0u);
        cert_out_.assign(Lut3DBaker::cert_probe().size(), 0u);
        ++bakes_;
    }

    State    state()   const noexcept { return state_; }
    uint64_t key()     const noexcept { return key_; }
    bool     ready()   const noexcept { return state_ == State::Ready; }
    bool     busy()    const noexcept { return state_ == State::Grid || state_ == State::Cert; }
    uint64_t bakes()   const noexcept { return bakes_; }
    uint64_t calls()   const noexcept { return calls_; }
    const LutCert& cert() const noexcept { return cert_; }
    const std::vector<uint32_t>& nodes() const noexcept { return nodes_; }

    // Advance the bake by at least one chunk and until `budget_us` elapsed. Returns the new state.
    template <typename NowUsFn>
    State step(ProofConvertFn fn, void* ctx, uint32_t budget_us, NowUsFn&& now_us) {
        if (!busy()) return state_;
        if (!fn) { state_ = State::Failed; return state_; }
        const uint64_t t0 = now_us();
        uint32_t in[kChunk];
        uint32_t out[kChunk];
        bool first = true;
        while (busy() && (first || (now_us() - t0) < budget_us)) {
            first = false;
            if (state_ == State::Grid) {
                const uint32_t m = std::min<uint32_t>(kChunk, kNodes - next_);
                for (uint32_t i = 0u; i < m; ++i) in[i] = Lut3DBaker::node_px(next_ + i, kN);
                ++calls_;
                if (!fn(ctx, in, out, m)) { state_ = State::Failed; break; }
                for (uint32_t i = 0u; i < m; ++i) nodes_[next_ + i] = out[i] & 0x00FFFFFFu;
                next_ += m;
                if (next_ >= kNodes) { state_ = State::Cert; next_ = 0u; }
            } else {
                const std::vector<uint32_t>& cin = Lut3DBaker::cert_probe();
                const uint32_t total = static_cast<uint32_t>(cin.size());
                const uint32_t m = std::min<uint32_t>(kChunk, total - next_);
                ++calls_;
                if (!fn(ctx, cin.data() + next_, out, m)) { state_ = State::Failed; break; }
                for (uint32_t i = 0u; i < m; ++i) cert_out_[next_ + i] = out[i] & 0x00FFFFFFu;
                next_ += m;
                if (next_ >= total) finish();
            }
        }
        return state_;
    }

    // Run the whole bake synchronously (tests).
    State bake_all(ProofConvertFn fn, void* ctx, uint64_t key) {
        begin(key);
        uint64_t fake = 0ULL;
        while (busy()) step(fn, ctx, 0u, [&]() noexcept { return fake++; });
        return state_;
    }

    // Per-frame exact sentinel recheck (125 nodes incl. all 8 corners): false = the converter changed.
    bool recheck(ProofConvertFn fn, void* ctx) {
        if (!fn || state_ != State::Ready) return false;
        uint32_t in[kSentinels];
        uint32_t out[kSentinels];
        uint32_t idx[kSentinels];
        uint32_t k = 0u;
        auto ax = [](uint32_t a) noexcept { return (a * (kN - 1u)) / (kSentinelAxis - 1u); };
        for (uint32_t r = 0u; r < kSentinelAxis; ++r)
            for (uint32_t g = 0u; g < kSentinelAxis; ++g)
                for (uint32_t b = 0u; b < kSentinelAxis; ++b, ++k) {
                    idx[k] = (ax(r) * kN + ax(g)) * kN + ax(b);
                    in[k]  = Lut3DBaker::node_px(idx[k], kN);
                }
        ++calls_;
        if (!fn(ctx, in, out, k)) return false;
        for (uint32_t i = 0u; i < k; ++i) if ((out[i] & 0x00FFFFFFu) != nodes_[idx[i]]) return false;
        return true;
    }

private:
    void finish() {
        const std::vector<uint32_t>& cin = Lut3DBaker::cert_probe();
        const uint32_t e = Lut3DBaker::max_err(nodes_.data(), kN, cin.data(), cert_out_.data(), static_cast<uint32_t>(cin.size()));
        cert_.kind         = LutKind::Lut3D_52;
        cert_.max_err_lsb  = static_cast<uint8_t>(std::min<uint32_t>(e, 255u));
        cert_.probes       = static_cast<uint32_t>(cin.size());
        cert_.certified    = (e <= kMaxErr);
        cert_.content_hash = cert_.certified ? lut3d_content_hash(nodes_.data(), kN, LutKind::Lut3D_52) : 0ULL;
        state_ = cert_.certified ? State::Ready : State::Uncertified;
        cert_out_.clear();
        cert_out_.shrink_to_fit();
        if (!cert_.certified) { nodes_.clear(); nodes_.shrink_to_fit(); }
    }

    State                 state_ = State::Idle;
    uint64_t              key_   = 0ULL;
    uint32_t              next_  = 0u;
    LutCert               cert_{};
    std::vector<uint32_t> nodes_;
    std::vector<uint32_t> cert_out_;
    uint64_t              bakes_ = 0ULL;
    uint64_t              calls_ = 0ULL;
};

} // namespace csp_turbo::gp
