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
    Lut3D_33   = 3u, // PR 2B (reserved)
    Lut3D_65   = 4u, // PR 2B (reserved)
};
static_assert(static_cast<uint32_t>(LutKind::Lut1D_RGB) == GP_LUT_KIND_RGB1D, "LutKind mirrors GP_LUT_KIND_*");
static_assert(static_cast<uint32_t>(LutKind::Lut1D_Luma) == GP_LUT_KIND_LUMA, "LutKind mirrors GP_LUT_KIND_*");

enum class LumaFn : uint8_t {
    Trunc = 0u, // gp_lum_bt601_csp      (0x1421B2F80 * 255 -> cvttsd2si)
    Round = 1u, // gp_lum_bt601_round_csp (0x1421B2F80 * 255 + 0.50000001 -> cvttsd2si, span 0x142533780)
};

enum class LutClass : uint8_t {
    Lut1D        = 0u,
    Luma         = 1u,
    Coupled3D    = 2u, // color-coupled (Hue/Saturation, Color Balance, ...): PR 2B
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
    uint16_t slot         = 0u;   // LutBank slot (row of the GPU LUT atlas)
    uint64_t content_hash = 0ULL; // LutCert::content_hash

    constexpr bool active() const noexcept {
        return (kind == LutKind::Lut1D_RGB || kind == LutKind::Lut1D_Luma) && content_hash != 0ULL;
    }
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

} // namespace csp_turbo::gp
