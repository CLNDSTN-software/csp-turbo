#pragma once
// ============================================================================
// fuzz_edge_tests.hpp: deterministic, seeded edge-case + fuzz suite for the v1.0.3 feature set.
//
//   csp_turbo_tests.exe --fuzz         fast pass (also part of the default / --no-bench run)
//   csp_turbo_tests.exe --fuzz-heavy   10x iterations
//
// Every randomized case derives its own SplitMix64 seed from the master seed and prints it on failure,
// so a failing case is reproduced by re-running the same binary. Nothing here touches CSP, a window, the
// owner's GPU (WARP only) or any path outside %TEMP%.
//
// Sections:
//   1. Engine 82 pose keys, auto VRAM budget, strip hint, pose admission (pure)
//   2. Engine 82 PagePool pose / cel slot chaos (real WARP device)
//   3. Engine 83 GPU Timeline: lease_step() state machine driving a real CompositionHost, geometry / overscan
//   4. CompositionHost: subtract_rects exact coverage + lease lifetime fuzz with fault injection
//   5. Redo Recovery live-preview picker on a fake undo stack (failure injection, stack integrity)
//   6. Input / UI micro-engines: dock header double tap, rotate double tap, timeline view memory,
//      workspace dockplacement blob codec / sanitizer
//   7. INI loader: hostile files, clamping, save -> load round trip
//   8. E51v4 ShardedCompositeLRU accounting under shrink / grow / trim / concurrency
// ============================================================================

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <limits>
#include <cfloat>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fuzz_edge {

using namespace csp_turbo;

// ----------------------------------------------------------------------------
// Common helpers
// ----------------------------------------------------------------------------
struct SplitMix64 {
    uint64_t s;
    explicit SplitMix64(uint64_t seed) noexcept : s(seed) {}
    uint64_t next() noexcept {
        uint64_t z = (s += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    uint32_t u32() noexcept { return static_cast<uint32_t>(next() >> 32); }
    uint32_t below(uint32_t n) noexcept { return n ? static_cast<uint32_t>(((next() >> 32) * static_cast<uint64_t>(n)) >> 32) : 0u; }
    int32_t range(int32_t lo, int32_t hi) noexcept {   // inclusive, hi - lo must fit in int32
        return lo + static_cast<int32_t>(below(static_cast<uint32_t>(hi - lo) + 1u));
    }
    bool coin(uint32_t pct) noexcept { return below(100u) < pct; }
    double unit() noexcept { return static_cast<double>(next() >> 11) * (1.0 / 9007199254740992.0); }
    template <typename T, size_t N> T pick(const T (&a)[N]) noexcept { return a[below(static_cast<uint32_t>(N))]; }
};

inline uint64_t fz_seed(uint64_t master, uint64_t a, uint64_t b = 0ULL) noexcept {
    SplitMix64 r(master ^ (a * 0xD6E8FEB86659FD93ULL) ^ (b * 0x9E3779B97F4A7C15ULL));
    r.next();
    return r.next();
}
inline uint64_t fz_bits(double d) noexcept { uint64_t b = 0ULL; std::memcpy(&b, &d, sizeof(b)); return b; }
inline double   fz_dbl(uint64_t b) noexcept { double d = 0.0; std::memcpy(&d, &b, sizeof(d)); return d; }

struct Rep {
    const char* sec = "";
    int fails = 0;
    int printed = 0;
    explicit Rep(const char* s) noexcept : sec(s) {}
    void fail(uint64_t seed, const char* fmt, ...) {
        ++fails;
        if (printed >= 24) return;
        ++printed;
        std::printf("  [FAIL] FUZZ %s seed=0x%016llX: ", sec, static_cast<unsigned long long>(seed));
        va_list ap;
        va_start(ap, fmt);
        std::vprintf(fmt, ap);
        va_end(ap);
        std::printf("\n");
    }
    void note(const char* fmt, ...) {
        std::printf("  [NOTE] FUZZ %s: ", sec);
        va_list ap;
        va_start(ap, fmt);
        std::vprintf(fmt, ap);
        va_end(ap);
        std::printf("\n");
    }
    int done() const {
        std::printf("  %s FUZZ %s%s\n", fails ? "[FAIL]" : "[PASS]", sec, fails ? "" : " (ALL OK)");
        if (fails) std::printf("         %d failure(s) in %s\n", fails, sec);
        return fails;
    }
};

// FZ_TRACE=<seed> prints a step-by-step trace of that one case (redo picker / host fuzz).
inline uint64_t fz_trace_seed() {
    static const uint64_t v = [] { char buf[32]{}; size_t n = 0; getenv_s(&n, buf, sizeof(buf), "FZ_TRACE"); return n ? std::strtoull(buf, nullptr, 0) : 0ULL; }();
    return v;
}
#define FZ_CHECK(rep, cond, seed, ...) do { if (!(cond)) (rep).fail((seed), __VA_ARGS__); } while (0)

inline bool fz_rect_valid(const RECT& r) noexcept { return r.right >= r.left && r.bottom >= r.top; }

// ============================================================================
// 1. Engine 82 pure helpers
// ============================================================================
inline int fz_e82_pure(uint64_t master, uint32_t mult) {
    Rep r("E82 pose keys / auto VRAM budget / strip hint / admission");
    constexpr uint64_t kNoFrame = Timeline3DState::kNoFrame;

    // ---- 1a. canonical_frame_key_from_bits ----
    auto ref_snap = [](double f) noexcept -> double {
        if (std::fabs(f) >= 9.0e15) return (f == 0.0) ? 0.0 : f;
        const int64_t s = (f < 0.0) ? static_cast<int64_t>(f - 0.99999999) : static_cast<int64_t>(f + 1e-8);
        double d = static_cast<double>(s);
        if (d == 0.0) d = 0.0;
        return d;
    };
    auto check_canon = [&](uint64_t bits, uint64_t seed) {
        const uint64_t out = pose3d::canonical_frame_key_from_bits(bits, kNoFrame);
        const double f = fz_dbl(bits);
        if (bits == kNoFrame || !std::isfinite(f)) {
            FZ_CHECK(r, out == kNoFrame, seed, "canonical(bits 0x%016llX, non-finite) = 0x%016llX, want kNoFrame",
                     static_cast<unsigned long long>(bits), static_cast<unsigned long long>(out));
            return;
        }
        const double o = fz_dbl(out);
        FZ_CHECK(r, std::isfinite(o) && o == std::trunc(o), seed, "canonical(%.17g) = %.17g is not a finite integer", f, o);
        FZ_CHECK(r, out != 0x8000000000000000ULL, seed, "canonical(%.17g) leaked -0.0", f);
        FZ_CHECK(r, out != kNoFrame, seed, "canonical(%.17g) collided with kNoFrame", f);
        FZ_CHECK(r, out == fz_bits(ref_snap(f)), seed, "canonical(%.17g) = %.17g but CSP's own snap gives %.17g", f, o, ref_snap(f));
        if (std::fabs(f) < 67108864.0) {   // below 2^26 the -0.99999999 bias never rounds to the next integer
            FZ_CHECK(r, pose3d::canonical_frame_key_from_bits(out, kNoFrame) == out, seed, "canonical() not idempotent at %.17g", f);
        }
    };
    {
        const double specials[] = {
            0.0, -0.0, 1.0, -1.0, -1.5, 0.5, 0.99999999, 0.999999999, 1.0 - 1e-9, -0.00000001, -1e-9, -1e-300,
            std::numeric_limits<double>::denorm_min(), -std::numeric_limits<double>::denorm_min(), DBL_MIN, -DBL_MIN,
            DBL_MAX, -DBL_MAX, 1e12 - 1.0, 1e12, 1e12 + 1.0, -1e12 - 1.0, 8.999999999999998e15, 9e15, -9e15,
            9.007199254740992e15, -9.007199254740993e15, 1e300, -1e300, 14.0318472, 14.0842913, 14.9999999999,
            static_cast<double>(INT64_MAX), static_cast<double>(INT64_MIN), 2147483647.5, -2147483648.5,
            std::numeric_limits<double>::infinity(), -std::numeric_limits<double>::infinity(),
            std::numeric_limits<double>::quiet_NaN(), -std::numeric_limits<double>::quiet_NaN(),
        };
        for (double d : specials) check_canon(fz_bits(d), 0x1A00ULL);
        const uint64_t raw_bits[] = { kNoFrame, 0x7FF0000000000001ULL, 0xFFF0000000000001ULL, 0x7FFFFFFFFFFFFFFFULL,
                                      0xFFFFFFFFFFFFFFFFULL, 0x8000000000000000ULL, 0x0000000000000001ULL, 0x7FEFFFFFFFFFFFFFULL };
        for (uint64_t b : raw_bits) check_canon(b, 0x1A01ULL);
        const uint32_t n = 20000u * mult;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t seed = fz_seed(master, 0x1A, i);
            SplitMix64 g(seed);
            uint64_t bits = 0ULL;
            switch (g.below(4u)) {
            case 0: bits = g.next(); break;                                                    // any bit pattern
            case 1: bits = fz_bits(static_cast<double>(g.range(-100000, 100000)) + (g.unit() - 0.5) * 2e-8); break;
            case 2: bits = fz_bits((g.unit() - 0.5) * std::pow(10.0, static_cast<double>(g.range(-12, 18)))); break;
            default: bits = fz_bits(static_cast<double>(g.range(-5000, 5000)) * 0.001); break;
            }
            check_canon(bits, seed);
        }
    }

    // ---- 1b. hash_3d_affine_0834_transform_core8 ----
    {
        auto hval = [](SplitMix64& g) noexcept -> double {
            switch (g.below(16u)) {
            case 0: return 0.0;
            case 1: return -0.0;
            case 2: return std::numeric_limits<double>::quiet_NaN();
            case 3: return -std::numeric_limits<double>::quiet_NaN();
            case 4: return std::numeric_limits<double>::infinity();
            case 5: return -std::numeric_limits<double>::infinity();
            case 6: return (g.coin(50) ? 1.0 : -1.0) * std::numeric_limits<double>::denorm_min();
            case 7: return (g.coin(50) ? 1.0 : -1.0) * DBL_MAX;
            case 8: return 1e12 + static_cast<double>(g.range(-1, 1));
            case 9: return -1e12 - static_cast<double>(g.range(0, 1));
            case 10: return 1e-15;
            default: return (g.unit() * 2.0 - 1.0) * std::pow(10.0, static_cast<double>(g.range(-6, 6)));
            }
        };
        const uint32_t n = 6000u * mult;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t seed = fz_seed(master, 0x1B, i);
            SplitMix64 g(seed);
            const int32_t mode = g.coin(70) ? g.range(0, 1) : g.range(-5, 10);
            double core[8]{}, sub[6]{};
            double angle = g.coin(85) ? (g.unit() * 720.0 - 360.0) : hval(g);
            for (double& c : core) c = g.coin(80) ? (g.unit() * 4000.0 - 2000.0) : hval(g);
            for (double& s : sub) s = g.coin(80) ? (g.unit() * 4.0 - 2.0) : hval(g);
            switch (g.below(6u)) {
            case 0: core[3] = 1e-15; break;
            case 1: core[3] = -0.0; break;
            case 2: core[3] = std::numeric_limits<double>::quiet_NaN(); break;
            default: core[3] = 0.0; break;
            }
            const int32_t px = g.coin(50) ? g.range(-4096, 4096) : static_cast<int32_t>(g.u32());
            const int32_t py = g.coin(50) ? g.range(-4096, 4096) : static_cast<int32_t>(g.u32());
            bool finite = std::isfinite(angle);
            for (double c : core) finite = finite && std::isfinite(c);
            for (double s : sub) finite = finite && std::isfinite(s);
            const bool want_zero = (mode != 0 && mode != 1) || !(core[3] == 0.0) || !finite;
            const uint64_t h = pose3d::hash_3d_affine_0834_transform_core8(mode, core, angle, sub, px, py);
            FZ_CHECK(r, (h == 0ULL) == want_zero, seed, "0x0834 hash usable=%d but inputs say usable=%d (mode %d core3 %.17g finite %d)",
                     h != 0ULL, !want_zero, mode, core[3], finite);
            if (!want_zero) {
                double core2[8], sub2[6];
                std::memcpy(core2, core, sizeof(core));
                std::memcpy(sub2, sub, sizeof(sub));
                double angle2 = angle;
                for (double& c : core2) if (c == 0.0) c = std::signbit(c) ? 0.0 : -0.0;
                for (double& s : sub2) if (s == 0.0) s = std::signbit(s) ? 0.0 : -0.0;
                if (angle2 == 0.0) angle2 = std::signbit(angle2) ? 0.0 : -0.0;
                FZ_CHECK(r, pose3d::hash_3d_affine_0834_transform_core8(mode, core2, angle2, sub2, px, py) == h, seed,
                         "0x0834 hash depends on the sign of a zero");
                FZ_CHECK(r, pose3d::hash_3d_affine_0834_transform_core8(mode, core, angle, sub, px, py) == h, seed,
                         "0x0834 hash not deterministic");
                FZ_CHECK(r, pose3d::hash_3d_affine_0834_transform_core8(mode ^ 1, core, angle, sub, px, py) != h, seed,
                         "0x0834 hash ignores the mode");
                // a 2-pixel move of the position is a real move -> new key
                double core3[8];
                std::memcpy(core3, core, sizeof(core));
                if (std::fabs(core3[4]) < 1e11) {
                    core3[4] += 2.0;
                    FZ_CHECK(r, pose3d::hash_3d_affine_0834_transform_core8(mode, core3, angle, sub, px, py) != h, seed,
                             "0x0834 hash ignores a 2 px position move");
                }
            }
        }
        const double c8[8] = { 1, 1, 0, 0, 0, 0, 0, 0 };
        const double s6[6] = { 1, 0, 0, 0, 1, 0 };
        FZ_CHECK(r, pose3d::hash_3d_affine_0834_transform_core8(0, nullptr, 0.0, s6, 0, 0) == 0ULL, 0x1B01ULL, "null core8 not rejected");
        FZ_CHECK(r, pose3d::hash_3d_affine_0834_transform_core8(0, c8, 0.0, nullptr, 0, 0) == 0ULL, 0x1B02ULL, "null submat not rejected");
        double qa[8] = { 1, 1, 0, 0, pose3d::kQuantMax, 0, 0, 0 };
        double qb[8] = { 1, 1, 0, 0, std::nextafter(pose3d::kQuantMax, DBL_MAX), 0, 0, 0 };
        const uint64_t ha = pose3d::hash_3d_affine_0834_transform_core8(0, qa, 0.0, s6, 0, 0);
        const uint64_t hb = pose3d::hash_3d_affine_0834_transform_core8(0, qb, 0.0, s6, 0, 0);
        FZ_CHECK(r, ha != 0ULL && hb != 0ULL && ha != hb, 0x1B03ULL, "kQuantMax boundary: quantized and exact-bits keys must differ");
        // combine: 0 node hash poisons the chain
        FZ_CHECK(r, pose3d::combine_3d_0834_hashes(123ULL, 0, 0ULL) == 0ULL, 0x1B04ULL, "combine with an unusable node must be 0");
        FZ_CHECK(r, pose3d::combine_3d_0834_hashes(0ULL, -1, 1ULL) != 0ULL, 0x1B05ULL, "combine never yields 0 for usable nodes");
    }

    // ---- 1c. decide_pose_key ----
    {
        const double frames[] = { 0.0, -0.0, 14.0, 14.03, 14.97, 15.0, -0.5, -1.0, -1e-9, -0.00000001, 1e12 + 1.0, -1e12 - 1.0,
                                  std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                                  -std::numeric_limits<double>::infinity(), static_cast<double>(INT64_MAX), static_cast<double>(INT64_MIN) };
        const uint32_t n = 8000u * mult;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t seed = fz_seed(master, 0x1C, i);
            SplitMix64 g(seed);
            gp::PoseKeyInputs in{};
            in.enabled = g.coin(90); in.is_3d = g.coin(90); in.always_ensure = g.coin(90); in.is_mask = g.coin(8);
            in.bypass_live_edit = g.coin(8); in.census = g.coin(8);
            in.own_840 = g.coin(50); in.anc_or_83f = g.coin(50); in.xf_hash = g.coin(70) ? (g.next() | 1ULL) : 0ULL;
            in.frame_valid = g.coin(85);
            in.frame_bits = g.coin(70) ? fz_bits(g.pick(frames)) : (g.coin(50) ? kNoFrame : g.next());
            in.doc_id = g.next(); in.canvas_w = static_cast<int32_t>(g.u32()); in.canvas_h = static_cast<int32_t>(g.u32());
            in.layer_ptr = static_cast<uintptr_t>(g.next()); in.layer_ctrl = static_cast<uintptr_t>(g.next());
            in.l0_w = g.range(-5, 70000); in.l0_h = g.range(-5, 70000); in.format_sig = g.u32();
            in.cache_ox = static_cast<int32_t>(g.u32()); in.cache_oy = static_cast<int32_t>(g.u32());
            for (int32_t& o : in.off) o = static_cast<int32_t>(g.u32());
            in.edit_epoch_3d = g.next(); in.pose_salt = g.next();
            uint8_t want_rej = gp::kPoseRejNone;
            if (!in.enabled) want_rej = gp::kPoseRejDisabled;
            else if (!in.is_3d) want_rej = gp::kPoseRejNot3d;
            else if (!in.always_ensure) want_rej = gp::kPoseRejStatic;
            else if (in.is_mask) want_rej = gp::kPoseRejMask;
            else if (in.census) want_rej = gp::kPoseRejCensus;
            else if (in.bypass_live_edit) want_rej = gp::kPoseRejBypass;
            const bool use_xf = !in.own_840 && in.anc_or_83f && in.xf_hash != 0ULL;
            if (want_rej == gp::kPoseRejNone && !use_xf) {
                const uint64_t fk = pose3d::canonical_frame_key_from_bits(in.frame_valid ? in.frame_bits : kNoFrame, kNoFrame);
                if (fk == kNoFrame) want_rej = gp::kPoseRejNoFrame;
            }
            const gp::PoseKeyDecision d = gp::decide_pose_key(in);
            FZ_CHECK(r, d.reject == want_rej, seed, "decide_pose_key reject %u, want %u", d.reject, want_rej);
            if (want_rej != gp::kPoseRejNone) {
                FZ_CHECK(r, d.mode == gp::PoseKeyMode::None && d.pose_key == 0ULL, seed, "rejected decision carries a key");
                continue;
            }
            FZ_CHECK(r, d.pose_key != 0ULL, seed, "accepted decision has key 0");
            FZ_CHECK(r, d.mode == (use_xf ? gp::PoseKeyMode::Xf : gp::PoseKeyMode::Frame), seed, "wrong key mode");
            // same canonical frame -> same key; Xf ignores the frame entirely
            gp::PoseKeyInputs in2 = in;
            const double f = fz_dbl(in.frame_bits);
            if (use_xf) {
                in2.frame_bits = fz_bits(f + 1.0); in2.frame_valid = !in.frame_valid;
                FZ_CHECK(r, gp::decide_pose_key(in2).pose_key == d.pose_key, seed, "Xf key depends on the frame");
            } else if (std::fabs(f) < 1e6) {
                const double snapped = fz_dbl(pose3d::canonical_frame_key_from_bits(in.frame_bits, kNoFrame));
                in2.frame_bits = fz_bits(snapped + 0.25);
                FZ_CHECK(r, gp::decide_pose_key(in2).pose_key == d.pose_key, seed, "frame %.17g and %.17g (same CSP frame) key differently", f, snapped + 0.25);
                in2.frame_bits = fz_bits(snapped + 1.0);
                FZ_CHECK(r, gp::decide_pose_key(in2).pose_key != d.pose_key, seed, "frames %.17g and %.17g share a key", snapped, snapped + 1.0);
            }
        }
    }

    // ---- 1d. compute_e82_auto_vram_budget ----
    {
        const uint64_t MB = 1ULL << 20;
        const uint64_t deds[] = { 0ULL, 1ULL, 512 * MB, 2048 * MB, 4096 * MB, 8192 * MB, 24576 * MB, UINT64_MAX };
        const uint64_t limits[] = { 0ULL, 511 * MB, 512 * MB, 1024 * MB, 4096 * MB, 16384 * MB, 65536 * MB, 1ULL << 40,
                                    UINT64_MAX / 3ULL, UINT64_MAX / 2ULL, UINT64_MAX };
        const uint64_t nons[] = { 0ULL, 100 * MB, 3000 * MB, 16384 * MB, 1ULL << 41, UINT64_MAX - 1024 * MB, UINT64_MAX - 100 * MB, UINT64_MAX };
        const uint64_t exts[] = { 0ULL, 64 * MB, 600 * MB, 4096 * MB, UINT64_MAX - 256 * MB, UINT64_MAX };
        const int32_t cfgs[] = { 0, -1, INT32_MIN, 1, 255, 256, 2048, 8192, 8193, INT32_MAX };
        auto base_of = [&](uint64_t ded) noexcept -> uint64_t {
            return ded ? std::clamp<uint64_t>(ded / 2ULL, 1024 * MB, 2048 * MB) : 1024 * MB;
        };
        int overflow_cases = 0;
        for (int32_t cfg : cfgs) for (uint64_t ded : deds) for (uint64_t lim : limits) for (uint64_t non : nons) for (uint64_t ext : exts) {
            const uint64_t seed = 0x1D000000ULL ^ (fz_seed(cfg, ded, lim) ^ fz_seed(non, ext));
            const uint64_t b = compute_e82_auto_vram_budget(cfg, ded, lim, non, ext);
            if (cfg > 0) {
                FZ_CHECK(r, b == (static_cast<uint64_t>(std::clamp<int32_t>(cfg, 256, 8192)) << 20), seed, "explicit cfg_mb %d -> %llu", cfg,
                         static_cast<unsigned long long>(b));
                continue;
            }
            const uint64_t base = base_of(ded);
            FZ_CHECK(r, b <= base, seed, "auto budget %llu above base %llu", static_cast<unsigned long long>(b), static_cast<unsigned long long>(base));
            if (lim < 512 * MB) {
                FZ_CHECK(r, b == base, seed, "no mem limit: budget must equal base");
                continue;
            }
            const uint64_t floor_lo = std::min<uint64_t>(base, 512 * MB);
            if (b < floor_lo) {
                ++overflow_cases;
                r.fail(seed, "auto budget %llu MB below the 512 MB floor (limit %llu, non_e82 %llu, external %llu): unsigned overflow",
                       static_cast<unsigned long long>(b / MB), static_cast<unsigned long long>(lim),
                       static_cast<unsigned long long>(non), static_cast<unsigned long long>(ext));
            }
            if (non >= lim) {
                // CSP alone already exceeds its limit: the pool must drop to the floor, never jump to base.
                const uint64_t want = std::min<uint64_t>(base, (ext > UINT64_MAX - 512 * MB) ? UINT64_MAX : 512 * MB + ext);
                if (b != want) {
                    ++overflow_cases;
                    r.fail(seed, "non_e82 %llu >= limit %llu (external %llu): budget %llu MB, want floor %llu MB (unsigned overflow)",
                           static_cast<unsigned long long>(non), static_cast<unsigned long long>(lim), static_cast<unsigned long long>(ext),
                           static_cast<unsigned long long>(b / MB), static_cast<unsigned long long>(want / MB));
                }
            }
            // monotonic: a larger limit never shrinks the budget
            if (lim <= UINT64_MAX - 4096 * MB) {
                const uint64_t b2 = compute_e82_auto_vram_budget(cfg, ded, lim + 4096 * MB, non, ext);
                if (b2 < b) {
                    ++overflow_cases;
                    r.fail(seed, "raising the mem limit %llu by 4 GB shrank the budget %llu -> %llu MB (unsigned overflow)",
                           static_cast<unsigned long long>(lim), static_cast<unsigned long long>(b / MB), static_cast<unsigned long long>(b2 / MB));
                }
            }
        }
        (void)overflow_cases;
    }

    // ---- 1e. next_strip_hint ----
    {
        const uint32_t n = 20000u * mult;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t seed = fz_seed(master, 0x1E, i);
            SplitMix64 g(seed);
            gp::StripHintIn in{};
            const uint32_t edge[] = { 0u, 1u, 2u, 59u, 60u, 61u, 576u, 0x7FFFFFFFu, 0xFFFFFFFEu, 0xFFFFFFFFu };
            in.cur = g.coin(70) ? g.below(10u) : g.pick(edge);
            in.win_rows = g.coin(70) ? g.below(10u) : g.pick(edge);
            in.probe_cnt = g.coin(70) ? g.below(70u) : g.pick(edge);
            in.exhausted = g.coin(30);
            in.need_slots = g.coin(70) ? g.below(5000u) : g.pick(edge);
            in.cap_slots = g.coin(70) ? g.below(5000u) : g.pick(edge);
            const gp::StripHintOut o = gp::next_strip_hint(in);
            const uint32_t rows = in.win_rows < 1u ? 1u : in.win_rows;
            const uint32_t cur = in.cur < 1u ? 1u : (in.cur > rows ? rows : in.cur);
            FZ_CHECK(r, o.hint >= 1u && o.hint <= rows, seed, "strip hint %u outside [1, %u]", o.hint, rows);
            FZ_CHECK(r, o.probe_cnt < gp::kStripProbeFrames, seed, "probe count %u not below %u", o.probe_cnt, gp::kStripProbeFrames);
            if (in.exhausted) FZ_CHECK(r, o.hint >= cur && o.hint >= std::min<uint32_t>(2u, rows), seed, "exhaustion shrank the hint");
            else FZ_CHECK(r, o.hint <= cur, seed, "no exhaustion but the hint grew %u -> %u", cur, o.hint);
        }
    }

    // ---- 1f. PoseAdmission waves ----
    {
        const uint32_t n = 400u * mult;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t seed = fz_seed(master, 0x1F, i);
            SplitMix64 g(seed);
            gp::PoseAdmission a{};
            uint32_t win = 0u, hits = 0u, miss = 0u;
            uint64_t ev = 0ULL;
            bool frozen = false;
            const uint32_t frames = 64u + g.below(400u);
            for (uint32_t f = 0; f < frames; ++f) {
                if (g.coin(2)) { gp::pose_admission_reset(a); win = hits = miss = 0u; ev = 0ULL; frozen = false; }
                const bool hit = g.coin(g.coin(50) ? 90u : 10u);
                const uint32_t evicted = g.coin(70) ? 0u : g.below(64u);
                const uint32_t live = g.below(20000u);
                gp::pose_admission_note(a, hit, evicted, live);
                ++win; if (hit) ++hits; else ++miss; ev += evicted;
                if (win >= gp::kPoseAdmissionWindow) {
                    if (!frozen && ev >= std::max<uint32_t>(4u, live / 2u) && hits * 4u < hits + miss) frozen = true;
                    win = hits = miss = 0u; ev = 0ULL;
                }
                FZ_CHECK(r, a.window < gp::kPoseAdmissionWindow, seed, "admission window %u not slid", a.window);
                FZ_CHECK(r, a.frozen == frozen, seed, "admission frozen=%d, model says %d at frame %u", a.frozen, frozen, f);
                FZ_CHECK(r, gp::pose_admit_evict(a) == !a.frozen, seed, "pose_admit_evict disagrees with frozen");
            }
        }
    }

    // ---- 1g. is_e82_canvas_occluded_by_ui ----
    {
        const uint32_t n = 20000u * mult;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t seed = fz_seed(master, 0x1F1, i);
            SplitMix64 g(seed);
            int32_t w[4], d[4], c[4];
            for (int32_t* rr : { w, d, c }) for (int k = 0; k < 4; ++k) rr[k] = g.coin(85) ? g.range(-3000, 9000) : static_cast<int32_t>(g.u32());
            const bool occ = is_e82_canvas_occluded_by_ui(w, d, c);
            if (w[2] <= w[0] || w[3] <= w[1] || c[2] <= c[0] || c[3] <= c[1]) {
                FZ_CHECK(r, occ, seed, "degenerate canvas / clip must report occluded");
                continue;
            }
            const int32_t ex0 = std::max(w[0], d[0]), ey0 = std::max(w[1], d[1]), ex1 = std::min(w[2], d[2]), ey1 = std::min(w[3], d[3]);
            if (ex1 <= ex0 || ey1 <= ey0) { FZ_CHECK(r, !occ, seed, "empty paint intersection reported occluded"); continue; }
            const bool covers = c[0] <= ex0 && c[1] <= ey0 && c[2] >= ex1 && c[3] >= ey1;
            FZ_CHECK(r, occ == !covers, seed, "occlusion=%d but clip covers the paint=%d", occ, covers);
        }
        FZ_CHECK(r, is_e82_canvas_occluded_by_ui(nullptr, nullptr, nullptr), 0x1F2ULL, "null rects must report occluded");
    }
    return r.done();
}

// ============================================================================
// 2. Engine 82 PagePool chaos (real WARP device)
// ============================================================================
struct FzCelSrc final : public gp::TileDataSource {
    static gp::TileIdentity id_of(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY t) noexcept {
        gp::TileIdentity id{};
        id.te = reinterpret_cast<const void*>(static_cast<uintptr_t>(sd.stable_key ^ 0xCE1u));
        id.tb_ptr = static_cast<uintptr_t>((static_cast<uint32_t>(static_cast<uint16_t>(t.y)) << 16) | static_cast<uint16_t>(t.x));
        id.tb_ctrl = lod.k + 1u;
        id.epoch = 1ULL;
        id.format_sig = 0x0104u;
        return id;
    }
    bool peek_color_identity(const gp::SurfaceDesc& sd, gp::Lod lod, gp::TileXY t, gp::TileIdentity& out) const noexcept override {
        out = id_of(sd, lod, t);
        return true;
    }
    bool peek_mask_identity(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, gp::TileIdentity&) const noexcept override { return false; }
    bool read_color_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint32_t*, uint32_t, gp::TileReadMeta&) noexcept override { return false; }
    bool read_mask_tile(const gp::SurfaceDesc&, gp::Lod, gp::TileXY, uint8_t*, uint32_t, gp::MaskReadMeta&) noexcept override { return false; }
};

inline gp::SurfaceDesc fz_pose_sd(uint64_t stable_key, uint64_t pose_key, int32_t tiles_x, int32_t tiles_y, uint64_t fallback) {
    gp::SurfaceDesc sd{};
    sd.stable_key = stable_key;
    sd.num_levels = 1u;
    sd.levels[0].w = tiles_x * 256; sd.levels[0].h = tiles_y * 256;
    sd.levels[0].tiles_x = tiles_x; sd.levels[0].tiles_y = tiles_y;
    sd.levels[0].valid = true; sd.levels[0].format_sig = 0x0104u;
    sd.origin = gp::SurfaceOrigin::CspLazy;
    sd.lazy_flags = static_cast<uint8_t>(gp::kLazyAlwaysEnsure | gp::kLazyFullCanvas | gp::kLazyPoseKeyed);
    sd.layer_ptr = static_cast<uintptr_t>(0x10000ULL + stable_key);
    sd.layer_ctrl = static_cast<uintptr_t>(0x20000ULL + stable_key);
    sd.occ = gp::OccPyramid::all(tiles_x, tiles_y);
    sd.pose_key = pose_key;
    sd.pose_fallback_key = fallback;
    sd.bbox_x1 = sd.levels[0].w; sd.bbox_y1 = sd.levels[0].h;
    return sd;
}

inline gp::SurfaceDesc fz_cel_sd(uint64_t key, int32_t tiles_x, int32_t tiles_y) {
    gp::SurfaceDesc sd{};
    sd.stable_key = key;
    sd.num_levels = 1u;
    sd.levels[0].w = tiles_x * 256; sd.levels[0].h = tiles_y * 256;
    sd.levels[0].tiles_x = tiles_x; sd.levels[0].tiles_y = tiles_y;
    sd.levels[0].valid = true; sd.levels[0].format_sig = 0x0104u;
    sd.occ = gp::OccPyramid::all(tiles_x, tiles_y);
    return sd;
}

inline bool fz_make_warp(ID3D11Device** dev, ID3D11DeviceContext** ctx) {
    *dev = nullptr; *ctx = nullptr;
    HMODULE h11 = LoadLibraryW(L"d3d11.dll");
    if (!h11) return false;
    auto fn = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice"));
    if (!fn) return false;
    const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
    return SUCCEEDED(fn(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, fls, 2u, D3D11_SDK_VERSION, dev, &got, ctx)) && *dev && *ctx;
}

inline int fz_e82_pagepool(uint64_t master, uint32_t mult) {
    Rep r("E82 PagePool pose/cel slot chaos (WARP)");
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (!fz_make_warp(&dev, &ctx)) {
        std::printf("  [SKIP] FUZZ E82 PagePool: no D3D11 WARP device\n");
        return 0;
    }
    std::vector<std::vector<uint32_t>> tex(6);
    for (size_t i = 0; i < tex.size(); ++i) {
        tex[i].resize(65536u);
        uint32_t s = static_cast<uint32_t>(i) * 2654435761u + 7u;
        for (auto& p : tex[i]) { s = s * 1664525u + 1013904223u; p = 0x80000000u | (s >> 8); }
    }
    std::vector<uint32_t> uni(65536u, 0xFF336699u), empty(65536u, 0u);
    auto meta_of = [](const std::vector<uint32_t>& px) {
        gp::TileReadMeta m{};
        gp::analyze_bgra_tile_facts(px.data(), 256u, m.all_empty, m.uniform, m.uniform_bgra, m.all_opaque);
        return m;
    };
    const gp::TileReadMeta m_uni = meta_of(uni), m_empty = meta_of(empty);
    std::vector<gp::TileReadMeta> m_tex;
    for (auto& t : tex) m_tex.push_back(meta_of(t));

    const uint32_t runs = 5u * mult;
    for (uint32_t run = 0; run < runs; ++run) {
        const uint64_t seed = fz_seed(master, 0x20, run);
        SplitMix64 g(seed);
        auto pool = std::make_unique<gp::PagePool>();
        const uint64_t headroom = (g.coin(60) ? 72ULL : (90ULL + g.below(80u))) << 20;
        pool->bind_device(dev, ctx, nullptr, headroom);
        pool->set_pose_limits(10u + g.below(81u), 64u + g.below(40u));
        gp::SurfaceTable tbl;
        FzCelSrc src;
        const int32_t TX = 4 + g.range(0, 6), TY = 4 + g.range(0, 6);
        const int32_t L = 1 + g.range(0, 5);                  // animated 3D layers
        const int32_t P = L * (2 + g.range(0, 24));           // poses (pose variants per layer)
        const int32_t C = 1 + g.range(0, 4);                  // cel surfaces
        std::vector<gp::SurfaceDesc> poses;
        for (int32_t p = 0; p < P; ++p) {
            const uint64_t stable = 0x5000ULL + static_cast<uint64_t>(p % L) * 0x100ULL;
            const uint64_t pose_key = 0xA000ULL + static_cast<uint64_t>(p) * 0x9E37ULL;
            poses.push_back(fz_pose_sd(stable, pose_key, TX, TY, 0ULL));
        }
        for (int32_t p = 0; p < P; ++p) {
            const int32_t q = (p >= L) ? (p - L) : -1;            // previous pose of the same layer
            if (q >= 0 && g.coin(70)) poses[p].pose_fallback_key = poses[q].page_key();
        }
        std::vector<gp::SurfaceDesc> cels;
        for (int32_t c = 0; c < C; ++c) cels.push_back(fz_cel_sd(0xCE10000ULL + static_cast<uint64_t>(c) * 0x1000ULL, 16, 16));
        // model: 0 none, 1 textured, 2 uniform/empty (last successful commit kind)
        std::vector<std::vector<uint8_t>> kind(static_cast<size_t>(P), std::vector<uint8_t>(static_cast<size_t>(TX * TY), 0u));
        std::vector<std::pair<int32_t, int32_t>> pose_touched, cel_touched;
        uint64_t frame = 1ULL;
        pool->begin_frame(&tbl, &src, frame);
        const gp::Lod lod0{ 0u };
        const uint32_t ops = 700u * mult;
        auto tile_of = [&](int32_t idx) { return gp::TileXY{ static_cast<int16_t>(idx % TX), static_cast<int16_t>(idx / TX) }; };
        auto count_pose_slots = [&]() {
            uint32_t n = 0u;
            const uint32_t cap = pool->color_slot_capacity();
            for (uint32_t i = 0; i < cap; ++i) n += pool->debug_slot_is_pose(i) ? 1u : 0u;
            return n;
        };
        for (uint32_t op = 0; op < ops; ++op) {
            const uint32_t k = g.below(100u);
            if (k < 45u) {
                const int32_t p = g.range(0, P - 1);
                const int32_t ti = g.range(0, TX * TY - 1);
                const gp::SurfaceDesc& sd = poses[static_cast<size_t>(p)];
                const uint32_t kk = g.below(100u);
                const std::vector<uint32_t>* px = nullptr;
                gp::TileReadMeta meta{};
                uint8_t kcode = 1u;
                if (kk < 60u) { const uint32_t t = g.below(6u); px = &tex[t]; meta = m_tex[t]; kcode = 1u; }
                else if (kk < 85u) { px = &uni; meta = m_uni; kcode = 2u; }
                else { px = &empty; meta = m_empty; kcode = 2u; }
                const bool allow = g.coin(80);
                const bool known_before = pool->pose_known(sd.page_key());
                gp::ContentKey ck{ g.next() | 1ULL, g.next() };
                const bool ok = pool->commit_pose_color_tile(sd, lod0, tile_of(ti), meta, px->data(), ck, allow);
                if (ok) {
                    kind[static_cast<size_t>(p)][static_cast<size_t>(ti)] = kcode;
                    pose_touched.emplace_back(p, ti);
                    FZ_CHECK(r, pool->pose_color_resident(sd, lod0, tile_of(ti)), seed, "op %u: committed pose tile not resident", op);
                    FZ_CHECK(r, pool->pose_known(sd.page_key()), seed, "op %u: committed pose missing from the directory", op);
                }
                if (!known_before && pool->pose_known(sd.page_key())) {
                    FZ_CHECK(r, pool->poses_live() <= pool->pose_max_poses(), seed, "op %u: directory %zu above max_poses %u", op,
                             pool->poses_live(), pool->pose_max_poses());
                }
                if (!ok && !known_before) {
                    FZ_CHECK(r, !pool->pose_known(sd.page_key()), seed, "op %u: failed first commit left an empty pose directory entry", op);
                }
            } else if (k < 75u) {
                const int32_t c = g.range(0, C - 1);
                const gp::TileXY t{ static_cast<int16_t>(g.range(0, 15)), static_cast<int16_t>(g.range(0, 15)) };
                const gp::SurfaceDesc& sd = cels[static_cast<size_t>(c)];
                const bool textured = g.coin(80);
                const uint32_t ti = g.below(6u);
                gp::TileReadMeta meta = textured ? m_tex[ti] : m_uni;
                meta.id = FzCelSrc::id_of(sd, lod0, t);
                const bool ok = pool->commit_color_tile(sd, lod0, t, meta, textured ? tex[ti].data() : uni.data());
                if (ok) {
                    cel_touched.emplace_back(c, (t.y << 8) | t.x);
                    FZ_CHECK(r, pool->color_resident(sd, lod0, t, meta.id), seed, "op %u: committed cel tile not resident", op);
                }
            } else if (k < 80u) {
                const int32_t p = g.range(0, P - 1);
                pool->evict_pose(poses[static_cast<size_t>(p)].page_key());
                for (auto& kc : kind[static_cast<size_t>(p)]) kc = 0u;
                pose_touched.erase(std::remove_if(pose_touched.begin(), pose_touched.end(), [&](const auto& e) { return e.first == p; }),
                                   pose_touched.end());
                FZ_CHECK(r, !pool->pose_known(poses[static_cast<size_t>(p)].page_key()), seed, "op %u: evict_pose left the directory entry", op);
                for (int32_t ti = 0; ti < TX * TY; ++ti) {
                    if (pool->pose_color_resident(poses[static_cast<size_t>(p)], lod0, tile_of(ti))) {
                        r.fail(seed, "op %u: I-POSE-EVICT: tile %d of an evicted pose is still resident", op, ti);
                        break;
                    }
                }
            } else if (k < 81u) {
                pool->purge_poses();
                for (auto& v : kind) for (auto& kc : v) kc = 0u;
                pose_touched.clear();
                FZ_CHECK(r, pool->pose_slots_live() == 0u && pool->poses_live() == 0u, seed, "op %u: purge_poses left pose slots / poses", op);
            } else if (k < 83u) {
                pool->set_pose_limits(g.coin(20) ? g.u32() : g.below(120u), g.coin(20) ? g.u32() : g.below(300u));
                FZ_CHECK(r, pool->pose_cap_pct() >= 10u && pool->pose_cap_pct() <= 90u && pool->pose_max_poses() >= 64u &&
                         pool->pose_max_poses() <= 16384u, seed, "set_pose_limits did not clamp");
            } else {
                ++frame;
                pool->begin_frame(&tbl, &src, frame);
                pose_touched.clear();
                cel_touched.clear();
            }

            // ---- cheap invariants (every op) ----
            const gp::PoolStats st = pool->stats();
            FZ_CHECK(r, st.color_pages_resident == static_cast<uint64_t>(pool->pose_slots_live()) + pool->cel_slots_live(), seed,
                     "op %u: color_pages_resident %llu != pose %u + cel %u", op, static_cast<unsigned long long>(st.color_pages_resident),
                     pool->pose_slots_live(), pool->cel_slots_live());
            const uint32_t real_pose_slots = count_pose_slots();
            FZ_CHECK(r, real_pose_slots == pool->pose_slots_live(), seed, "op %u: pose_slots_live %u but %u slots hold pose pages", op,
                     pool->pose_slots_live(), real_pose_slots);
            FZ_CHECK(r, pool->pose_slots_live() + pool->cel_slots_live() <= pool->color_slot_capacity(), seed, "op %u: more live slots than capacity", op);
            // a page committed in the current frame is never evicted in that frame
            for (const auto& e : pose_touched) {
                if (!pool->pose_color_resident(poses[static_cast<size_t>(e.first)], lod0, tile_of(e.second))) {
                    r.fail(seed, "op %u: pose %d tile %d committed THIS frame was evicted in the same frame", op, e.first, e.second);
                    break;
                }
            }
            for (const auto& e : cel_touched) {
                const gp::TileXY t{ static_cast<int16_t>(e.second & 0xFF), static_cast<int16_t>(e.second >> 8) };
                const gp::SurfaceDesc& sd = cels[static_cast<size_t>(e.first)];
                if (!pool->color_resident(sd, lod0, t, FzCelSrc::id_of(sd, lod0, t))) {
                    r.fail(seed, "op %u: cel %d tile (%d,%d) committed THIS frame was evicted in the same frame", op, e.first, t.x, t.y);
                    break;
                }
            }

            // ---- expensive invariants (periodic) ----
            if ((op % 23u) == 0u || op + 1u == ops) {
                uint32_t textured_resident = 0u;
                for (int32_t p = 0; p < P; ++p) {
                    const gp::SurfaceDesc& sd = poses[static_cast<size_t>(p)];
                    const bool known = pool->pose_known(sd.page_key());
                    for (int32_t ti = 0; ti < TX * TY; ++ti) {
                        const bool res = pool->pose_color_resident(sd, lod0, tile_of(ti));
                        if (!known && res) { r.fail(seed, "op %u: I-POSE-EVICT: pose %d unknown but tile %d resident", op, p, ti); break; }
                        if (res && kind[static_cast<size_t>(p)][static_cast<size_t>(ti)] == 1u) ++textured_resident;
                    }
                    // I-POSE-NOSTREAM / I-POSE-NOHOLE through the PageResolver interface
                    tbl.upsert(sd);
                    const gp::SurfaceId sid = tbl.find(sd.stable_key);
                    for (int32_t ti = 0; ti < TX * TY; ti += 3) {
                        const gp::TilePageFacts f = pool->resolve_color(sid, lod0, tile_of(ti));
                        FZ_CHECK(r, !f.missing_want, seed, "op %u: I-POSE-NOSTREAM: pose surface asked to stream (pose %d tile %d)", op, p, ti);
                        const bool res = pool->pose_color_resident(sd, lod0, tile_of(ti));
                        if (res) FZ_CHECK(r, f.state == gp::TileState::Ready, seed, "op %u: resident pose tile resolved Stale", op);
                        else     FZ_CHECK(r, f.state == gp::TileState::Stale, seed, "op %u: missing pose tile resolved Ready", op);
                    }
                }
                FZ_CHECK(r, textured_resident == pool->pose_slots_live(), seed,
                         "op %u: %u resident textured pose tiles but pose_slots_live %u (orphan / leaked pose slots)", op,
                         textured_resident, pool->pose_slots_live());
            }
        }
        pool->purge_poses();
        FZ_CHECK(r, pool->pose_slots_live() == 0u && count_pose_slots() == 0u && pool->poses_live() == 0u, seed, "final purge left pose slots");
        FZ_CHECK(r, pool->stats().color_pages_resident == pool->cel_slots_live(), seed, "after purge resident != cel slots");
    }
    ctx->Release();
    dev->Release();
    return r.done();
}

// ============================================================================
// 4 (shared by 3). Fault-injecting CompositionHost backend
// ============================================================================
struct FzCompMock final : public ICompositionBackend {
    std::set<uintptr_t> visuals, targets;
    std::vector<std::pair<uintptr_t, std::vector<uintptr_t>>> kids;
    std::vector<std::pair<uintptr_t, uintptr_t>> content_of;
    bool device_live = false;
    int  bad_release = 0, dwm_flush_calls = 0, commit_calls = 0;
    HRESULT fail_device = S_OK, fail_target = S_OK, fail_visual = S_OK, fail_add = S_OK, fail_commit = S_OK, fail_offset = S_OK;
    uint64_t now = 1000ULL;
    uintptr_t next_id = 0x1000;

    std::vector<uintptr_t>& children(uintptr_t p) {
        for (auto& e : kids) if (e.first == p) return e.second;
        kids.emplace_back(p, std::vector<uintptr_t>{});
        return kids.back().second;
    }
    bool in_tree(uintptr_t v) {
        for (auto& e : kids) for (uintptr_t c : e.second) if (c == v) return true;
        return false;
    }
    uintptr_t content(uintptr_t v) { for (auto& e : content_of) if (e.first == v) return e.second; return 0; }
    static HRESULT take(HRESULT& h) { const HRESULT x = h; h = S_OK; return x; }

    HRESULT create_device(IUnknown*) noexcept override {
        const HRESULT h = take(fail_device);
        if (FAILED(h)) return h;
        if (device_live) ++bad_release;   // double create without release = leaked device
        device_live = true;
        return S_OK;
    }
    void release_device() noexcept override { if (!device_live) ++bad_release; device_live = false; }
    HRESULT create_target(HWND, void** out) noexcept override {
        const HRESULT h = take(fail_target);
        if (FAILED(h)) { *out = nullptr; return h; }
        const uintptr_t id = next_id++;
        targets.insert(id);
        *out = reinterpret_cast<void*>(id);
        return S_OK;
    }
    void release_target(void* t) noexcept override { if (!targets.erase(reinterpret_cast<uintptr_t>(t))) ++bad_release; }
    HRESULT create_visual(void** out) noexcept override {
        const HRESULT h = take(fail_visual);
        if (FAILED(h)) { *out = nullptr; return h; }
        const uintptr_t id = next_id++;
        visuals.insert(id);
        *out = reinterpret_cast<void*>(id);
        return S_OK;
    }
    void release_visual(void* v) noexcept override {
        const uintptr_t id = reinterpret_cast<uintptr_t>(v);
        if (!visuals.erase(id)) ++bad_release;
        // Releasing a still-parented visual is legal DComp (the parent keeps it alive): it only matters while that
        // parent root stays alive, which fz_check_host() reports as a dangling visible visual. A released parent
        // drops its own children.
        for (auto it = kids.begin(); it != kids.end(); ++it) if (it->first == id) { kids.erase(it); break; }
    }
    HRESULT set_root(void* t, void*) noexcept override { return t ? S_OK : E_POINTER; }
    HRESULT add_visual(void* parent, void* child, BOOL above, void* ref) noexcept override {
        const HRESULT h = take(fail_add);
        if (FAILED(h)) return h;
        auto& ch = children(reinterpret_cast<uintptr_t>(parent));
        const uintptr_t c = reinterpret_cast<uintptr_t>(child);
        for (uintptr_t x : ch) if (x == c) return E_INVALIDARG;
        if (!ref) {
            if (above) ch.insert(ch.begin(), c); else ch.push_back(c);
            return S_OK;
        }
        for (size_t i = 0; i < ch.size(); ++i) {
            if (ch[i] == reinterpret_cast<uintptr_t>(ref)) {
                ch.insert(ch.begin() + static_cast<std::ptrdiff_t>(above ? i + 1 : i), c);
                return S_OK;
            }
        }
        return E_INVALIDARG;
    }
    HRESULT remove_visual(void* parent, void* child) noexcept override {
        auto& ch = children(reinterpret_cast<uintptr_t>(parent));
        for (size_t i = 0; i < ch.size(); ++i) {
            if (ch[i] == reinterpret_cast<uintptr_t>(child)) { ch.erase(ch.begin() + static_cast<std::ptrdiff_t>(i)); return S_OK; }
        }
        ++bad_release;
        return E_INVALIDARG;
    }
    HRESULT set_content(void* v, IUnknown* c) noexcept override {
        const uintptr_t k = reinterpret_cast<uintptr_t>(v);
        for (auto& e : content_of) if (e.first == k) { e.second = reinterpret_cast<uintptr_t>(c); return S_OK; }
        content_of.emplace_back(k, reinterpret_cast<uintptr_t>(c));
        return S_OK;
    }
    HRESULT set_offset(void*, float x, float y) noexcept override {
        const HRESULT h = take(fail_offset);
        if (FAILED(h)) return h;
        return (std::isfinite(x) && std::isfinite(y)) ? S_OK : E_INVALIDARG;
    }
    HRESULT commit() noexcept override { ++commit_calls; return take(fail_commit); }
    HRESULT frame_statistics(DCOMPOSITION_FRAME_STATISTICS* out) noexcept override { if (out) *out = DCOMPOSITION_FRAME_STATISTICS{}; return S_OK; }
    void gdi_flush() noexcept override {}
    void dwm_flush() noexcept override { ++dwm_flush_calls; }
    uint64_t now_ms() noexcept override { return now; }
};

// Host <-> mock consistency (live object accounting, tree membership, z-order, P1-12).
inline void fz_check_host(Rep& r, uint64_t seed, uint32_t op, CompositionHost& host, FzCompMock& m) {
    uint32_t acquired = 0u;
    for (uint32_t li = 0; li < kCompositionLayerCount; ++li) acquired += host.layer_acquired(static_cast<CompositionLayer>(li)) ? 1u : 0u;
    const size_t want_vis = static_cast<size_t>(acquired) + host.target_count();
    FZ_CHECK(r, m.visuals.size() == want_vis, seed, "op %u: %zu live visuals, host accounts for %zu (leak or double free)", op, m.visuals.size(), want_vis);
    FZ_CHECK(r, m.targets.size() == host.target_count(), seed, "op %u: %zu live targets, host says %u", op, m.targets.size(), host.target_count());
    FZ_CHECK(r, m.device_live == host.has_dcomp_device(), seed, "op %u: DComp device live=%d, host says %d", op, m.device_live, host.has_dcomp_device());
    FZ_CHECK(r, m.bad_release == 0, seed, "op %u: %d invalid release / remove calls (double free, release while parented)", op, m.bad_release);
    FZ_CHECK(r, m.dwm_flush_calls == 0, seed, "op %u: DwmFlush called (P1-12)", op);
    uint32_t tree_visuals = 0u;
    for (auto& e : m.kids) {
        if (!m.visuals.count(e.first)) continue;   // children of a released root died with it
        tree_visuals += static_cast<uint32_t>(e.second.size());
        for (uintptr_t c : e.second) {
            FZ_CHECK(r, m.visuals.count(c) != 0u, seed, "op %u: a released layer visual is still parented under a live root (stuck on screen)", op);
        }
    }
    uint32_t mounted = 0u;
    for (uint32_t li = 0; li < kCompositionLayerCount; ++li) mounted += host.layer_mounted(static_cast<CompositionLayer>(li)) ? 1u : 0u;
    FZ_CHECK(r, tree_visuals == mounted, seed, "op %u: %u visuals parented in the tree but %u layers mounted (I1)", op, tree_visuals, mounted);
    if (host.layer_mounted(CompositionLayer::Canvas) && host.layer_mounted(CompositionLayer::Timeline) &&
        host.layer_hwnd(CompositionLayer::Canvas) == host.layer_hwnd(CompositionLayer::Timeline)) {
        for (auto& e : m.kids) {
            if (e.second.size() == 2u) {
                FZ_CHECK(r, m.content(e.second[0]) == 0xC0ULL && m.content(e.second[1]) == 0x71ULL, seed,
                         "op %u: z-order broken: canvas must sit behind timeline", op);
            }
        }
    }
    m.bad_release = 0;
}

// ============================================================================
// 3. Engine 83 GPU Timeline
// ============================================================================
inline int fz_e83_timeline(uint64_t master, uint32_t mult) {
    Rep r("E83 GPU Timeline lease state machine / geometry / overscan");

    // ---- 3a. lease_step() driving a real CompositionHost (mock DComp) ----
    const uint32_t runs = 40u * mult;
    for (uint32_t run = 0; run < runs; ++run) {
        const uint64_t seed = fz_seed(master, 0x30, run);
        SplitMix64 g(seed);
        FzCompMock mock;
        CompositionHost host(&mock);
        VisualLease lease;
        HandoffLease handoff;
        bool lease_started = false;
        tlg::LeaseState st{};
        tlg::LeaseConfig cfg{};
        cfg.settle_ms = static_cast<uint32_t>(g.range(40, 1000));
        cfg.watchdog_ms = static_cast<uint32_t>(g.range(50, 2000));
        cfg.vram_mb = static_cast<uint32_t>(g.range(16, 128));
        cfg.overscan = g.coin(80);
        uint64_t now = 1000ULL + g.below(100000u);
        uint32_t host_gates = 0u;
        tlg::LiveSample s{};
        s.valid = true;
        s.hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x7100));
        s.dpi = tlg::DpiScale::from_dpi(96u);
        s.client = RECT{ 0, 0, 1600, 900 };
        s.rects.list = RECT{ 0, 500, 1600, 900 };
        s.rects.ruler = RECT{ 200, 500, 1580, 530 };
        s.rects.clip = RECT{ 200, 530, 1580, 880 };
        s.rects.title = RECT{ 0, 500, 200, 900 };
        s.body.cache = reinterpret_cast<const void*>(static_cast<uintptr_t>(0xB0D0));
        s.body.lw = 1380; s.body.lh = 350; s.body.cw = 1380; s.body.ch = 350; s.body.fw = 12.0;
        s.ruler_key.lw = 1380; s.ruler_key.lh = 30; s.ruler_key.fw = 12.0; s.ruler_key.ruler_h = 30;
        s.ruler_cache = reinterpret_cast<const void*>(static_cast<uintptr_t>(0xA0D0));
        s.ruler_cw = 1380; s.ruler_ch = 30;
        uint32_t gated_since_tick = 0u;   // ticks seen while gated (0 = not gated)
        uint64_t gated_handoff_t = 0ULL;
        const uint32_t steps = 5000u;
        auto executor = [&](const tlg::LeaseAction& a, uint32_t step) {
            if (a.start_lease) {
                FZ_CHECK(r, !lease.valid() && !handoff.valid(), seed, "step %u: start_lease while still holding a lease", step);
                const RECT place = s.rects.list;
                HRESULT hr = S_OK;
                lease = host.acquire(s.hwnd, CompositionLayer::Timeline, reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0xD3D)), 7ULL,
                                     reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0x71)), place, &s.rects.ruler, 1u, &hr);
                lease_started = lease.valid();
                if (lease.valid()) {
                    if (FAILED(lease.present())) { lease.reset(); }
                }
                if (!lease.valid()) { st = tlg::LeaseState{}; lease_started = false; }   // TimelineGpu: acquire failure stays Stock
            }
            if (a.begin_handoff) {
                if (lease.valid()) handoff = std::move(lease).begin_handoff();
                if (!handoff.valid()) { st.phase = tlg::Phase::Stock; st.ran_since_handoff = 0u; lease_started = false; }
            }
            if (a.resume) {
                if (handoff.valid()) {
                    lease = std::move(handoff).resume();
                    if (lease.valid() && FAILED(lease.present())) lease.reset();
                }
                if (!lease.valid()) { st = tlg::LeaseState{}; lease_started = false; }
            }
            if (a.finish) {
                if (handoff.valid()) std::move(handoff).finish();
                if (lease.valid()) lease.release();
                lease_started = false;
            }
        };
        for (uint32_t step = 0; step < steps; ++step) {
            const uint32_t k = g.below(1000u);
            now += g.coin(95) ? g.below(40u) : g.below(3000u);
            mock.now = now;
            tlg::LeaseEvent ev{};
            ev.now_ms = now;
            ev.gesture_now = g.coin(35);
            ev.host_gates = host_gates;
            if (k < 330u) {                                           // draw (scrub / play / pan / zoom content)
                if (g.coin(10)) s.body.sx = std::max(0, s.body.sx + g.range(-300, 300));
                if (g.coin(5))  s.body.sy = std::max(0, s.body.sy + g.range(-80, 80));
                if (g.coin(3))  { s.body.fw = std::clamp(s.body.fw * (g.coin(50) ? 1.25 : 0.8), 0.5, 200.0); s.ruler_key.fw = s.body.fw; }
                if (g.coin(4))  s.body.cache = g.coin(30) ? nullptr : reinterpret_cast<const void*>(static_cast<uintptr_t>(0xB000 + g.below(16u)));
                s.ruler_key.sx = s.body.sx;
                s.pan_drag = g.coin(8);
                s.gates = g.coin(3) ? (1u << g.below(19u)) : 0u;
                s.valid = !g.coin(2);
                ev.kind = tlg::EvKind::Draw;
                ev.view = static_cast<View>(g.below(3u));
                ev.sample = &s;
                ev.visual_mounted = lease.mounted() || handoff.valid();
                const tlg::Phase before = st.phase;
                const tlg::LeaseAction a = tlg::lease_step(st, cfg, ev);
                FZ_CHECK(r, !a.start_lease || before == tlg::Phase::Stock, seed, "step %u: start_lease outside Stock", step);
                FZ_CHECK(r, !a.begin_handoff || before == tlg::Phase::Leased, seed, "step %u: begin_handoff outside Leased", step);
                FZ_CHECK(r, !a.resume || before == tlg::Phase::Handoff, seed, "step %u: resume outside Handoff", step);
                FZ_CHECK(r, ev.view != View::Title || (!a.start_lease && a.paint == Paint::Run), seed, "step %u: Title view engaged", step);
                FZ_CHECK(r, a.paint == Paint::Run || st.phase == tlg::Phase::Leased, seed, "step %u: Skip outside Leased", step);
                if (a.plan.any()) {
                    FZ_CHECK(r, a.plan.pad_l >= 0 && a.plan.pad_r >= 0 && a.plan.pad_t >= 0 && a.plan.pad_b >= 0, seed, "step %u: negative overscan pad", step);
                    FZ_CHECK(r, a.plan.exp_w <= tlg::kOvMaxTexW && a.plan.exp_h <= tlg::kOvMaxTexH, seed, "step %u: overscan plan above harvest limits", step);
                }
                executor(a, step);
                if (a.harvest && st.phase != tlg::Phase::Stock) {   // harvest result right after the Run
                    tlg::LeaseEvent hv{};
                    hv.kind = tlg::EvKind::HarvestResult;
                    hv.view = ev.view;
                    hv.sample = &s;
                    hv.now_ms = now;
                    hv.harvest_ok = g.coin(90);
                    hv.cleared_slot = a.plan.any() && g.coin(50);
                    tlg::lease_step(st, cfg, hv);
                }
            } else if (k < 500u) {                                    // notify (scroll / model dirty)
                ev.kind = tlg::EvKind::Notify;
                ev.scroll = g.coin(40);
                const uint32_t masks[] = { 0u, 0x01u, 0x04u, 0x05u, 0x06u, 0x0Eu, 0x10u, 0x101u, 0x105u, 0x100u, 0xFFFFFFFFu };
                ev.dirty_mask = g.pick(masks);
                tlg::lease_step(st, cfg, ev);
            } else if (k < 760u) {                                    // UI-thread tick (TimelineGpu::tick)
                if (st.phase != tlg::Phase::Stock && lease_started && !lease.valid() && !handoff.valid()) {
                    st = tlg::LeaseState{};   // host force-unmounted us -> teardown
                    lease_started = false;
                } else if (st.phase != tlg::Phase::Stock) {
                    ev.kind = tlg::EvKind::Tick;
                    const tlg::Phase before = st.phase;
                    const tlg::LeaseAction a = tlg::lease_step(st, cfg, ev);
                    if (host_gates != 0u && before == tlg::Phase::Leased) {
                        FZ_CHECK(r, st.phase == tlg::Phase::Handoff, seed, "step %u: gated tick kept the lease (Leased with gates 0x%X)", step, host_gates);
                    }
                    if (a.watchdog || a.finish) {
                        tlg::LeaseAction fa{};
                        fa.finish = true;
                        executor(fa, step);
                    } else {
                        executor(a, step);
                    }
                }
                if (host_gates != 0u) {
                    if (gated_since_tick == 0u) gated_handoff_t = now;
                    ++gated_since_tick;
                }
            } else if (k < 820u) {                                    // overlay (Temp Loop drag)
                ev.kind = tlg::EvKind::Overlay;
                tlg::lease_step(st, cfg, ev);
            } else if (k < 900u) {                                    // blit done after a GDI paint
                ev.kind = tlg::EvKind::BlitDone;
                ev.covered = g.coin(70);
                const tlg::Phase before = st.phase;
                const tlg::LeaseAction a = tlg::lease_step(st, cfg, ev);
                FZ_CHECK(r, !a.finish || before == tlg::Phase::Handoff, seed, "step %u: finish outside Handoff", step);
                executor(a, step);
            } else if (k < 940u) {                                    // Stock Mode / hidden / floating / E72 toggle
                host_gates = host_gates ? 0u : (g.coin(50) ? tlg::kGateDisabled : (1u << g.below(19u)));
                if (host_gates == 0u) gated_since_tick = 0u;
            } else if (k < 955u) {                                    // device lost / window composed elsewhere
                if (g.coin(50)) host.on_device_lost();
                else host.report_hr(g.coin(50) ? DXGI_ERROR_DEVICE_REMOVED : static_cast<HRESULT>(0x88980801L));
            } else if (k < 965u) {                                    // HWND destroyed
                host.on_hwnd_destroy(s.hwnd);
            } else if (k < 970u) {                                    // full teardown (shutdown / hot reload)
                if (handoff.valid()) { HandoffLease h = std::move(handoff); }
                if (lease.valid()) lease.reset();
                st = tlg::LeaseState{};
                lease_started = false;
                host.unmount_all(g.coin(20));
            } else if (k < 990u) {                                    // resize / DPI change
                const int32_t ws[] = { 0, 1, 2, 640, 1600, 3840, 7680 };
                const int32_t hs[] = { 0, 1, 2, 360, 900, 2160, 4320 };
                const int32_t w = g.pick(ws), h = g.pick(hs);
                s.client = RECT{ 0, 0, w, h };
                s.rects.list = RECT{ 0, h / 2, w, h };
                s.rects.ruler = RECT{ w / 8, h / 2, w, h / 2 + 30 };
                s.rects.clip = RECT{ w / 8, h / 2 + 30, w, h };
                s.dpi = tlg::DpiScale::from_dpi(96u + 24u * g.below(9u));
                s.body.lw = s.rects.clip.right - s.rects.clip.left; s.body.lh = std::max<int32_t>(0, s.rects.clip.bottom - s.rects.clip.top);
                s.body.cw = tlg::cache_extent(s.rects.clip.left, s.rects.clip.right, s.dpi);
                s.body.ch = tlg::cache_extent(s.rects.clip.top, s.rects.clip.bottom, s.dpi);
                s.ruler_key.lw = s.body.lw;
                s.ruler_cw = s.body.cw;
            } else {
                // a long idle: the UI heartbeat keeps ticking
                now += 2500ULL;
                mock.now = now;
            }

            // ---- invariants ----
            if (st.phase == tlg::Phase::Stock) {
                FZ_CHECK(r, !lease.valid() && !handoff.valid(), seed, "step %u: Stock phase but a %s lease is still alive (stuck visual)", step,
                         lease.valid() ? "Visual" : "Handoff");
            }
            FZ_CHECK(r, !(lease.valid() && handoff.valid()), seed, "step %u: VisualLease and HandoffLease alive together", step);
            if (host.layer_mounted(CompositionLayer::Timeline)) {
                FZ_CHECK(r, lease.valid() || handoff.valid(), seed, "step %u: Timeline layer mounted with no lease (leaked visual)", step);
            }
            fz_check_host(r, seed, step, host, mock);
            // gated (Stock Mode / hidden): after a tick moved it to Handoff and watchdog_ms more of ticks, it is Stock
            if (host_gates != 0u && gated_since_tick >= 2u && now >= gated_handoff_t + cfg.watchdog_ms + 2u * 3000u) {
                FZ_CHECK(r, st.phase != tlg::Phase::Leased, seed, "step %u: still Leased %llu ms into a host gate", step,
                         static_cast<unsigned long long>(now - gated_handoff_t));
            }
        }
        // settle everything: Stock Mode ON + ticks past the watchdog must leave nothing mounted
        host_gates = tlg::kGateDisabled;
        for (int i = 0; i < 4; ++i) {
            now += cfg.watchdog_ms + 10u;
            mock.now = now;
            if (st.phase != tlg::Phase::Stock && lease_started && !lease.valid() && !handoff.valid()) { st = tlg::LeaseState{}; lease_started = false; continue; }
            if (st.phase == tlg::Phase::Stock) continue;
            tlg::LeaseEvent ev{};
            ev.kind = tlg::EvKind::Tick; ev.now_ms = now; ev.host_gates = host_gates;
            const tlg::LeaseAction a = tlg::lease_step(st, cfg, ev);
            tlg::LeaseAction fa = a;
            if (a.watchdog) fa.finish = true;
            executor(fa, 9000u + static_cast<uint32_t>(i));
        }
        FZ_CHECK(r, st.phase == tlg::Phase::Stock && !lease.valid() && !handoff.valid(), seed,
                 "Stock Mode + watchdog did not settle (phase %u, lease %d, handoff %d)", static_cast<unsigned>(st.phase), lease.valid(), handoff.valid());
        FZ_CHECK(r, !host.layer_acquired(CompositionLayer::Timeline), seed, "Timeline layer still acquired after Stock Mode settle");
        host.unmount_all(false);
        FZ_CHECK(r, mock.visuals.empty() && mock.targets.empty() && !mock.device_live, seed, "teardown leaked %zu visuals / %zu targets / device %d",
                 mock.visuals.size(), mock.targets.size(), mock.device_live);
    }

    // ---- 3b. geometry, playhead and overscan on hostile rects / DPI / frames ----
    const uint32_t n = 20000u * mult;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t seed = fz_seed(master, 0x31, i);
        SplitMix64 g(seed);
        auto coord = [&]() -> int32_t {
            switch (g.below(10u)) {
            case 0: return 0;
            case 1: return g.range(-1920, -1);
            case 2: return g.range(7000, 8000);
            case 3: return g.coin(50) ? 1 : -1;
            default: return g.range(-64, 4000);
            }
        };
        auto rect = [&]() { RECT x{ coord(), coord(), coord(), coord() }; if (g.coin(70)) { if (x.right < x.left) std::swap(x.left, x.right); if (x.bottom < x.top) std::swap(x.top, x.bottom); } return x; };
        tlg::LiveSample s{};
        s.valid = true;
        s.dpi = g.coin(80) ? tlg::DpiScale::from_dpi(96u + 24u * g.below(9u)) : tlg::DpiScale::from_dpi(g.u32() % 1200u);
        s.client = RECT{ 0, 0, g.pick({ 0, 1, 640, 1920, 7680 }), g.pick({ 0, 1, 360, 1080, 4320 }) };
        s.rects.list = rect(); s.rects.ruler = rect(); s.rects.clip = rect(); s.rects.title = rect();
        s.rects.vscroll = rect(); s.rects.hscroll = rect(); s.rects.corner = rect();
        s.rects.parent = g.coin(50) ? rect() : RECT{};
        const tlg::CoordModel model = static_cast<tlg::CoordModel>(g.range(1, 2));
        const tlg::Geometry geo = tlg::build_geometry(s, model);
        if (geo.ok) {
            FZ_CHECK(r, geo.claims.n >= 1u && geo.claims.n <= 8u, seed, "geometry ok with %u claims", geo.claims.n);
            int64_t px = 0;
            for (uint8_t c = 0; c < geo.claims.n; ++c) {
                const RECT& cr = geo.claims.r[c];
                FZ_CHECK(r, !comp_rect_empty(cr), seed, "empty claim rect");
                FZ_CHECK(r, cr.left >= geo.visual.left && cr.top >= geo.visual.top && cr.right <= geo.visual.right && cr.bottom <= geo.visual.bottom,
                         seed, "claim outside the visual scope");
                px += tlg::rc_area(cr);
                for (uint8_t d = 0; d < c; ++d) {
                    FZ_CHECK(r, comp_rect_empty(comp_rect_intersect(cr, geo.claims.r[d])), seed, "overlapping claims %u / %u", c, d);
                }
            }
            FZ_CHECK(r, px == geo.claim_px, seed, "claim_px %lld != sum of claim areas %lld", static_cast<long long>(geo.claim_px), static_cast<long long>(px));
            tlg::Cursor cur{};
            const double frames[] = { 0.0, 14.5, -3.0, 1e6, 2147483647.0, -2147483648.0, 1e300,
                                      std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -1e300 };
            cur.frame = g.coin(70) ? static_cast<double>(g.range(0, 100000)) * 0.5 : g.pick(frames);
            cur.indicator_mode = g.range(0, 2);
            tlg::RulerKey rk{};
            rk.fw = g.coin(85) ? (0.5 + g.unit() * 100.0) : g.pick({ 0.0, -1.0, std::numeric_limits<double>::quiet_NaN(), 1e300 });
            rk.sx = g.coin(85) ? g.range(0, 200000) : static_cast<int32_t>(g.u32());
            const tlg::PlayheadPrims ph = tlg::playhead_prims(cur, rk, s.rects.ruler, geo.ruler_dev, s.dpi, model);
            FZ_CHECK(r, ph.line_x1 >= ph.line_x0, seed, "playhead line has negative width (%d..%d) frame %.17g fw %.17g sx %d",
                     ph.line_x0, ph.line_x1, cur.frame, rk.fw, rk.sx);
            if (ph.band) FZ_CHECK(r, ph.band_x1 > ph.band_x0, seed, "playhead band negative width (%d..%d) frame %.17g fw %.17g sx %d",
                                  ph.band_x0, ph.band_x1, cur.frame, rk.fw, rk.sx);
            tlg::TempLoopPrims loop{};
            const tlg::FrameDesc fd = tlg::lower_frame(geo, ph, loop, s.ruler_cw, s.ruler_ch, s.body.cw, s.body.ch, 0u);
            FZ_CHECK(r, fd.w > 0 && fd.h > 0, seed, "lowered frame %dx%d not positive", fd.w, fd.h);
            for (uint8_t c = 0; c < fd.claims.n; ++c) {
                const RECT& cr = fd.claims.r[c];
                FZ_CHECK(r, cr.left >= 0 && cr.top >= 0 && cr.right <= fd.w && cr.bottom <= fd.h, seed, "visual-local claim outside the frame");
            }
            const uint64_t vb = tlg::vram_plan_bytes(fd.w, fd.h, s.body.cw, s.body.ch, s.ruler_cw, s.ruler_ch);
            FZ_CHECK(r, vb >= static_cast<uint64_t>(fd.w) * static_cast<uint64_t>(fd.h) * 4ULL * 5ULL, seed, "VRAM plan below 5 frames of %dx%d", fd.w, fd.h);
        } else {
            FZ_CHECK(r, geo.claims.n == 0u, seed, "failed geometry still carries claims");
        }
    }
    // ---- 3c. vram_plan_bytes / plan_overscan / region_from_harvest / src_window ----
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t seed = fz_seed(master, 0x32, i);
        SplitMix64 g(seed);
        tlg::OverscanInput in{};
        in.is_ruler = g.coin(50);
        in.sx = g.coin(80) ? g.range(-100, 100000) : static_cast<int32_t>(g.u32() >> 1);
        in.sy = g.coin(80) ? g.range(-100, 20000) : static_cast<int32_t>(g.u32() >> 1);
        in.prev_sx = in.sx - g.range(-500, 500);
        in.prev_sy = in.sy - g.range(-200, 200);
        in.x0 = g.range(-2000, 6000);
        in.y0 = g.range(-2000, 4000);
        in.lw = g.coin(90) ? g.range(-5, 6000) : g.range(6000, 40000);
        in.lh = g.coin(90) ? g.range(-5, 3000) : g.range(3000, 20000);
        in.s = tlg::DpiScale::from_dpi(96u + 24u * g.below(9u));
        in.vw = g.range(0, 7680); in.vh = g.range(0, 4320);
        in.other_w = g.range(0, 8192); in.other_h = g.range(0, 4096);
        in.reserve_other_pad = g.coin(50);
        in.vram_mb = static_cast<uint32_t>(g.range(0, 256));
        const tlg::OverscanPlan p = tlg::plan_overscan(in);
        FZ_CHECK(r, p.pad_l >= 0 && p.pad_r >= 0 && p.pad_t >= 0 && p.pad_b >= 0, seed, "negative overscan pad");
        FZ_CHECK(r, p.pad_l <= std::max(0, in.sx) && p.pad_t <= std::max(0, in.sy), seed, "overscan spoofs a negative sx / sy");
        if (in.is_ruler) FZ_CHECK(r, p.pad_t == 0 && p.pad_b == 0, seed, "ruler padded vertically");
        if (p.any()) {
            FZ_CHECK(r, p.exp_w > 0 && p.exp_h > 0 && p.exp_w <= tlg::kOvMaxTexW && p.exp_h <= tlg::kOvMaxTexH, seed, "padded plan %dx%d outside limits",
                     p.exp_w, p.exp_h);
            const int32_t add_w = (p.exp_w > p.vp_w) ? (p.exp_w - p.vp_w) : 0;
            const int32_t eff_ow = in.reserve_other_pad ? (in.other_w + add_w) : in.other_w;
            const uint64_t bytes = in.is_ruler ? tlg::vram_plan_bytes(in.vw, in.vh, eff_ow, in.other_h, p.exp_w, p.exp_h)
                                               : tlg::vram_plan_bytes(in.vw, in.vh, p.exp_w, p.exp_h, eff_ow, in.other_h);
            FZ_CHECK(r, bytes <= static_cast<uint64_t>(in.vram_mb) << 20, seed, "padded plan over the VRAM budget");
            tlg::OverscanRegion reg{};
            const bool ok = tlg::region_from_harvest(p, in, p.exp_w, p.exp_h, reg);
            if (ok) {
                FZ_CHECK(r, reg.vp_cw > 0 && reg.vp_ch > 0 && reg.vp_cw <= reg.src_cw && reg.vp_ch <= reg.src_ch, seed, "bad harvest region");
                const tlg::SrcWindow w = tlg::src_window(reg, in.sx + g.range(-3000, 3000), in.sy + g.range(-500, 500), in.s, in.is_ruler);
                FZ_CHECK(r, w.off_x >= 0 && w.off_y >= 0 && w.off_x + w.vp_w <= reg.src_cw && w.off_y + w.vp_h <= reg.src_ch, seed,
                         "shader sample window outside the texture (off %d,%d vp %dx%d src %dx%d)", w.off_x, w.off_y, w.vp_w, w.vp_h, reg.src_cw, reg.src_ch);
            }
        }
    }
    // vram_plan_bytes must not wrap for any int32 dims (garbage CSP cache dims must never "fit" a budget)
    {
        const uint64_t big = tlg::vram_plan_bytes(INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX, INT32_MAX);
        FZ_CHECK(r, !tlg::vram_plan_fits(big, 128u), 0x3201ULL, "vram_plan_bytes(INT32_MAX dims) = %llu wraps and fits a 128 MB budget",
                 static_cast<unsigned long long>(big));
        const uint64_t b2 = tlg::vram_plan_bytes(65536, 32768, 65536, 32768, 1, 1);
        FZ_CHECK(r, !tlg::vram_plan_fits(b2, 128u), 0x3202ULL, "vram_plan_bytes(65536x32768) = %llu fits a 128 MB budget",
                 static_cast<unsigned long long>(b2));
    }
    // ParityProbe: 3 consecutive gross integer-DPI verdicts demote, fractional never does
    {
        SplitMix64 g(fz_seed(master, 0x33));
        for (uint32_t i = 0; i < 2000u * mult; ++i) {
            tlg::ParityProbe pp;
            pp.configure(g.below(4u));
            uint32_t consec = 0u;
            bool demoted = false;
            for (int k = 0; k < 40; ++k) {
                tlg::ParityVerdict v{};
                v.gross = g.coin(60);
                const bool same = g.coin(80), integer = g.coin(70);
                const bool dem = pp.record(v, same, integer);
                if (same) {
                    if (v.gross && integer) { if (++consec >= 3u) demoted = true; }
                    else consec = 0u;
                }
                FZ_CHECK(r, pp.demoted() == demoted, 0x3300ULL + i, "parity probe demotion mismatch");
                (void)dem;
            }
        }
    }
    return r.done();
}

// ============================================================================
// 4. CompositionHost
// ============================================================================
inline int fz_composition_host(uint64_t master, uint32_t mult) {
    Rep r("CompositionHost RectSet8 coverage + lease lifetime (fault injection)");

    // ---- 4a. subtract_rects exact pixel coverage on a small grid ----
    const uint32_t n = 6000u * mult;
    for (uint32_t i = 0; i < n; ++i) {
        const uint64_t seed = fz_seed(master, 0x40, i);
        SplitMix64 g(seed);
        auto c = [&]() { return static_cast<LONG>(g.range(-6, 26)); };
        RECT from{ c(), c(), c(), c() };
        if (g.coin(80)) { if (from.right < from.left) std::swap(from.left, from.right); if (from.bottom < from.top) std::swap(from.top, from.bottom); }
        const size_t nh = g.below(13u);
        RECT holes[12]{};
        for (size_t h = 0; h < nh; ++h) {
            holes[h] = RECT{ c(), c(), c(), c() };
            if (g.coin(75)) { if (holes[h].right < holes[h].left) std::swap(holes[h].left, holes[h].right); if (holes[h].bottom < holes[h].top) std::swap(holes[h].top, holes[h].bottom); }
            if (h > 0 && g.coin(10)) holes[h] = holes[h - 1];   // coincident
        }
        bool ovf = false;
        const bool null_holes = g.coin(5);
        const RectSet8 out = subtract_rects(from, null_holes ? nullptr : holes, nh, &ovf);
        if (null_holes) {
            FZ_CHECK(r, comp_rect_empty(from) ? out.n == 0u : (out.n == 1u && comp_rect_equal(out.r[0], from)), seed, "null holes must return {from}");
            continue;
        }
        FZ_CHECK(r, out.n <= 8u, seed, "RectSet8 with %u rects", out.n);
        if (comp_rect_empty(from)) { FZ_CHECK(r, out.n == 0u, seed, "empty from produced rects"); continue; }
        for (uint8_t k = 0; k < out.n; ++k) {
            FZ_CHECK(r, !comp_rect_empty(out.r[k]), seed, "empty output rect %u", k);
            FZ_CHECK(r, out.r[k].left >= from.left && out.r[k].top >= from.top && out.r[k].right <= from.right && out.r[k].bottom <= from.bottom,
                     seed, "output rect outside from");
        }
        if (ovf) { FZ_CHECK(r, out.n == 1u && comp_rect_equal(out.r[0], from), seed, "overflow must return exactly {from}"); continue; }
        for (LONG y = from.top; y < from.bottom; ++y) {
            for (LONG x = from.left; x < from.right; ++x) {
                bool holed = false;
                for (size_t h = 0; h < nh; ++h) {
                    const RECT& hr = holes[h];
                    if (!comp_rect_empty(hr) && x >= hr.left && x < hr.right && y >= hr.top && y < hr.bottom) holed = true;
                }
                uint32_t cov = 0u;
                for (uint8_t k = 0; k < out.n; ++k) {
                    if (x >= out.r[k].left && x < out.r[k].right && y >= out.r[k].top && y < out.r[k].bottom) ++cov;
                }
                const uint32_t want = holed ? 0u : 1u;
                if (cov != want) {
                    r.fail(seed, "pixel (%ld,%ld) covered %u times, want %u (%s)", x, y, cov, want, holed ? "overlapping artifact" : "dropped pixel");
                    y = from.bottom; break;
                }
            }
        }
    }
    // huge coordinates: structural invariants only
    for (uint32_t i = 0; i < 2000u * mult; ++i) {
        const uint64_t seed = fz_seed(master, 0x41, i);
        SplitMix64 g(seed);
        const LONG ext[] = { LONG_MIN, LONG_MIN + 1, -1, 0, 1, LONG_MAX - 1, LONG_MAX, 1 << 30, -(1 << 30) };
        RECT from{ g.pick(ext), g.pick(ext), g.pick(ext), g.pick(ext) };
        RECT holes[8];
        for (RECT& h : holes) h = RECT{ g.pick(ext), g.pick(ext), g.pick(ext), g.pick(ext) };
        const RectSet8 out = subtract_rects(from, holes, 8u);
        FZ_CHECK(r, out.n <= 8u, seed, "huge coords: %u rects", out.n);
        for (uint8_t k = 0; k < out.n; ++k) {
            FZ_CHECK(r, !comp_rect_empty(out.r[k]) && out.r[k].left >= from.left && out.r[k].right <= from.right &&
                     out.r[k].top >= from.top && out.r[k].bottom <= from.bottom, seed, "huge coords: bad output rect");
        }
    }

    // ---- 4b. host lifetime fuzz with fault injection ----
    const uint32_t runs = 60u * mult;
    for (uint32_t run = 0; run < runs; ++run) {
        const uint64_t seed = fz_seed(master, 0x42, run);
        SplitMix64 g(seed);
        FzCompMock m;
        CompositionHost host(&m);
        VisualLease vl[2];
        HandoffLease hl[2];
        const HWND hwnds[] = { reinterpret_cast<HWND>(0x11), reinterpret_cast<HWND>(0x22), reinterpret_cast<HWND>(0x33),
                               reinterpret_cast<HWND>(0x44), reinterpret_cast<HWND>(0x55) };
        const HRESULT faults[] = { E_FAIL, kDcompErrWindowAlreadyComposed, DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET, E_OUTOFMEMORY };
        auto rnd_rect = [&]() {
            RECT x{ g.range(-50, 200), g.range(-50, 200), g.range(-50, 400), g.range(-50, 400) };
            if (g.coin(85)) { if (x.right < x.left) std::swap(x.left, x.right); if (x.bottom < x.top) std::swap(x.top, x.bottom); }
            return x;
        };
        const uint32_t ops = 1500u * mult;
        for (uint32_t op = 0; op < ops; ++op) {
            m.now += g.below(600u);
            if (g.coin(6)) {
                switch (g.below(6u)) {
                case 0: m.fail_device = g.coin(10) ? HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND) : g.pick(faults); break;
                case 1: m.fail_target = g.pick(faults); break;
                case 2: m.fail_visual = g.pick(faults); break;
                case 3: m.fail_add = g.pick(faults); break;
                case 4: m.fail_commit = g.pick(faults); break;
                default: m.fail_offset = g.pick(faults); break;
                }
            }
            const uint32_t li = g.below(2u);
            const CompositionLayer layer = static_cast<CompositionLayer>(li);
            const uint32_t k = g.below(100u);
            if (k < 22u) {
                RECT claims[10];
                const size_t nc = g.below(11u);
                for (size_t c = 0; c < nc; ++c) claims[c] = rnd_rect();
                const RECT place = rnd_rect();
                const bool was_backoff = host.in_backoff();
                HRESULT hr = S_OK;
                const size_t vis_before = m.visuals.size(), tgt_before = m.targets.size();
                if (hl[li].valid()) { HandoffLease h = std::move(hl[li]); }
                vl[li] = host.acquire(g.pick(hwnds), layer, reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(0xD3D)), g.coin(90) ? 7ULL : 8ULL,
                                      reinterpret_cast<IUnknown*>(static_cast<uintptr_t>(li == 0 ? 0xC0 : 0x71)), place, claims, nc, &hr);
                if (was_backoff && !host.permanently_disabled() && !comp_rect_empty(place)) {   // invalid args are refused first (E_INVALIDARG)
                    FZ_CHECK(r, hr == kDcompErrWindowAlreadyComposed && !vl[li].valid(), seed, "op %u: acquire during backoff did not refuse", op);
                    FZ_CHECK(r, m.visuals.size() <= vis_before && m.targets.size() <= tgt_before, seed, "op %u: acquire during backoff created objects", op);
                }
                if (vl[li].valid()) FZ_CHECK(r, !vl[li].mounted(), seed, "op %u: I1 violated: mounted before first present", op);
            } else if (k < 40u) {
                if (vl[li].valid()) {
                    const HRESULT hr = vl[li].present();
                    if (SUCCEEDED(hr)) FZ_CHECK(r, vl[li].mounted(), seed, "op %u: present succeeded but layer not mounted", op);
                }
            } else if (k < 50u) {
                RECT claims[10];
                const size_t nc = g.below(11u);
                for (size_t c = 0; c < nc; ++c) claims[c] = rnd_rect();
                if (vl[li].valid()) {
                    const RectSet8 before = vl[li].claims();
                    vl[li].reshape(rnd_rect(), claims, nc);
                    // P1-8b: claims only shrink on reshape (growth waits for present)
                    const RectSet8 after = vl[li].claims();
                    for (uint8_t a = 0; a < after.n; ++a) {
                        bool inside = false;
                        for (uint8_t b = 0; b < before.n; ++b) {
                            const RECT& o = before.r[b];
                            if (after.r[a].left >= o.left && after.r[a].top >= o.top && after.r[a].right <= o.right && after.r[a].bottom <= o.bottom) inside = true;
                        }
                        FZ_CHECK(r, inside || !vl[li].valid(), seed, "op %u: reshape grew the claims before present", op);
                    }
                }
            } else if (k < 58u) {
                if (vl[li].valid()) { hl[li] = std::move(vl[li]).begin_handoff(); FZ_CHECK(r, vl[li].valid() == false, seed, "op %u: begin_handoff left the VisualLease valid", op);
                                       if (hl[li].valid()) FZ_CHECK(r, host.layer_in_handoff(layer), seed, "op %u: handoff not recorded", op); }
            } else if (k < 64u) {
                if (hl[li].valid()) vl[li] = std::move(hl[li]).resume();
            } else if (k < 70u) {
                if (hl[li].valid()) { std::move(hl[li]).finish(); FZ_CHECK(r, !host.layer_acquired(layer) || vl[li].valid(), seed, "op %u: finish left the layer acquired", op); }
            } else if (k < 74u) {
                vl[li].release();
            } else if (k < 78u) {
                vl[li].reset();
                if (hl[li].valid()) { HandoffLease h = std::move(hl[li]); }
            } else if (k < 81u) {
                host.on_hwnd_destroy(g.pick(hwnds));
            } else if (k < 83u) {
                host.unmount_layer(layer);
            } else if (k < 86u) {
                const int commits_before = m.commit_calls;
                const bool loader = g.coin(50);
                host.unmount_all(loader);
                if (loader) FZ_CHECK(r, m.commit_calls == commits_before, seed, "op %u: unmount_all(under_loader_lock) committed", op);
                FZ_CHECK(r, !host.any_layer_mounted() && host.target_count() == 0u && !host.has_dcomp_device(), seed, "op %u: unmount_all left objects", op);
            } else if (k < 89u) {
                const uint64_t gen = host.device_gen();
                host.on_device_lost();
                FZ_CHECK(r, host.device_gen() == gen + 1ULL && !host.any_layer_mounted(), seed, "op %u: device lost did not reset", op);
            } else if (k < 91u) {
                host.report_hr(g.pick(faults));
            } else if (k < 93u) {
                host.release_device_if_idle();
            } else {
                const RECT blit = RECT{ g.range(-20, 100), g.range(-20, 100), g.range(0, 300), g.range(0, 300) };
                const uint32_t mask = g.below(4u);
                const double scale = g.coin(85) ? 1.0 : g.pick({ 0.5, 2.0, std::numeric_limits<double>::quiet_NaN() });
                const HWND h = g.pick(hwnds);
                const RectSet8 plan = host.plan_gdi_blit(h, blit, mask, scale);
                FZ_CHECK(r, plan.n <= 8u, seed, "op %u: GDI plan with %u rects", op, plan.n);
                if (comp_rect_empty(blit)) FZ_CHECK(r, plan.n == 0u, seed, "op %u: empty blit planned rects", op);
                for (uint8_t a = 0; a < plan.n; ++a) {
                    FZ_CHECK(r, plan.r[a].left >= blit.left && plan.r[a].right <= blit.right && plan.r[a].top >= blit.top && plan.r[a].bottom <= blit.bottom,
                             seed, "op %u: GDI plan blits outside the blit rect", op);
                }
                // never under-blit: every skipped pixel is claimed by a presented, mounted layer on this HWND
                if (!comp_rect_empty(blit)) {
                    for (LONG y = std::max<LONG>(blit.top, -20); y < std::min<LONG>(blit.bottom, 300); y += 7) {
                        for (LONG x = std::max<LONG>(blit.left, -20); x < std::min<LONG>(blit.right, 300); x += 7) {
                            bool planned = false;
                            for (uint8_t a = 0; a < plan.n; ++a) if (x >= plan.r[a].left && x < plan.r[a].right && y >= plan.r[a].top && y < plan.r[a].bottom) planned = true;
                            if (planned) continue;
                            bool claimed = false;
                            for (uint32_t l2 = 0; l2 < 2u; ++l2) {
                                const CompositionLayer cl = static_cast<CompositionLayer>(l2);
                                if (!host.layer_mounted(cl) || host.layer_hwnd(cl) != h || (mask & (1u << l2)) == 0u) continue;
                                const RectSet8 cs = vl[l2].valid() ? vl[l2].claims() : RectSet8{};
                                for (uint8_t q = 0; q < cs.n; ++q) if (x >= cs.r[q].left && x < cs.r[q].right && y >= cs.r[q].top && y < cs.r[q].bottom) claimed = true;
                            }
                            if (!claimed) { r.fail(seed, "op %u: GDI plan skips pixel (%ld,%ld) that no presented layer claims (under-blit)", op, x, y); y = 300; break; }
                        }
                    }
                }
            }
            for (uint32_t l2 = 0; l2 < 2u; ++l2) {
                FZ_CHECK(r, !(vl[l2].valid() && hl[l2].valid()), seed, "op %u: Visual + Handoff lease both valid on layer %u", op, l2);
                if (host.layer_acquired(static_cast<CompositionLayer>(l2))) {
                    FZ_CHECK(r, vl[l2].valid() || hl[l2].valid(), seed, "op %u: layer %u acquired with no live lease (orphan slot)", op, l2);
                }
            }
            if (host.permanently_disabled()) {
                // only a missing dcomp.dll may disable composition for good (P1-10)
            }
            fz_check_host(r, seed, op, host, m);
        }
        vl[0].reset(); vl[1].reset();
        { HandoffLease a = std::move(hl[0]); HandoffLease b = std::move(hl[1]); }
        host.unmount_all(false);
        fz_check_host(r, seed, 99999u, host, m);
        FZ_CHECK(r, m.visuals.empty() && m.targets.empty() && !m.device_live, seed, "final teardown leaked objects");
    }
    // transient 0x88980801 never disables composition permanently and backs off exponentially (capped)
    {
        FzCompMock m;
        CompositionHost host(&m);
        uint64_t prev = 0ULL;
        for (int i = 0; i < 20; ++i) {
            m.fail_target = kDcompErrWindowAlreadyComposed;
            RECT place{ 0, 0, 10, 10 };
            HRESULT hr = S_OK;
            VisualLease v = host.acquire(reinterpret_cast<HWND>(0x99), CompositionLayer::Canvas, reinterpret_cast<IUnknown*>(1), 1ULL,
                                         reinterpret_cast<IUnknown*>(0xC0), place, &place, 1u, &hr);
            const uint64_t win = host.backoff_until_ms() - m.now;
            FZ_CHECK(r, !host.permanently_disabled(), 0x4300ULL + i, "0x88980801 disabled composition permanently");
            FZ_CHECK(r, win >= prev && win <= CompositionHost::kBackoffMaxMs, 0x4300ULL + i, "backoff window %llu not exponential / capped",
                     static_cast<unsigned long long>(win));
            prev = win;
            m.now = host.backoff_until_ms() + 1ULL;
        }
        RECT place{ 0, 0, 10, 10 };
        VisualLease v = host.acquire(reinterpret_cast<HWND>(0x99), CompositionLayer::Canvas, reinterpret_cast<IUnknown*>(1), 1ULL,
                                     reinterpret_cast<IUnknown*>(0xC0), place, &place, 1u);
        FZ_CHECK(r, v.valid(), 0x4399ULL, "composition did not recover after the backoff window");
        v.reset();
        host.unmount_all(false);
    }
    return r.done();
}

// ============================================================================
// 5. Redo Recovery live-preview picker
// ============================================================================
namespace rr {

struct FakeCmd { alignas(16) uint8_t bytes[64]; };
static FakeCmd g_pool[512]{};
inline void* cmd(int i) { return &g_pool[i]; }

struct World {
    alignas(16) uint8_t stack_raw[0x68]{};
    PWDoCommandListNode head{};
    RedoRecoveryEngine* eng = nullptr;
    int  repaints = 0;
    std::vector<std::vector<void*>> repaint_states;
    bool track_hud = false;
    uint64_t min_hud = UINT64_MAX;
    int  undo_redo_calls = 0;
    int  insert_count = 0;
    int  fail_insert_at = -1;     // single failure (Nth insert from now)
    bool fail_all_inserts = false;
    int64_t live_nodes = 0;

    World() noexcept {
        head.next = &head; head.prev = &head;
        *reinterpret_cast<PWDoCommandListNode**>(stack_raw + 0x00) = &head;
        cursor() = &head;
        *reinterpret_cast<PWDoCommandListNode**>(stack_raw + 0x18) = &head;
    }
    ~World() {
        PWDoCommandListNode* c = head.next;
        while (c && c != &head) { PWDoCommandListNode* nx = c->next; delete c; --live_nodes; c = nx; }
    }
    World(const World&) = delete;
    World& operator=(const World&) = delete;
    void* stack() noexcept { return stack_raw; }
    PWDoCommandListNode*& cursor() noexcept { return *reinterpret_cast<PWDoCommandListNode**>(stack_raw + 0x20); }
    void build(const std::vector<void*>& cmds, size_t cursor_pos) {
        PWDoCommandListNode* at = &head;
        for (size_t i = 0; i < cmds.size(); ++i) {
            auto* nd = new PWDoCommandListNode{ &head, head.prev, cmds[i], nullptr };
            ++live_nodes;
            head.prev->next = nd; head.prev = nd;
            if (i == cursor_pos) at = nd;
        }
        cursor() = (cursor_pos >= cmds.size()) ? &head : at;
    }
    std::vector<void*> applied() const {
        std::vector<void*> out;
        const PWDoCommandListNode* cur = *reinterpret_cast<PWDoCommandListNode* const*>(stack_raw + 0x20);
        for (const PWDoCommandListNode* c = head.next; c && c != &head && c != cur; c = c->next) out.push_back(c->cmd_px);
        return out;
    }
    std::vector<void*> full() const {
        std::vector<void*> out;
        for (const PWDoCommandListNode* c = head.next; c && c != &head; c = c->next) out.push_back(c->cmd_px);
        return out;
    }
    int64_t list_len() const { int64_t n = 0; for (const PWDoCommandListNode* c = head.next; c && c != &head; c = c->next) ++n; return n; }
    bool cursor_in_list() const {
        const PWDoCommandListNode* cur = *reinterpret_cast<PWDoCommandListNode* const*>(stack_raw + 0x20);
        if (cur == &head) return true;
        for (const PWDoCommandListNode* c = head.next; c && c != &head; c = c->next) if (c == cur) return true;
        return false;
    }
    void note_hud() { if (track_hud && eng) min_hud = std::min(min_hud, eng->test_hud_until_ms()); }
};

static World* g_w = nullptr;
static void __fastcall f_undo(void*, int32_t n) {
    World& w = *g_w; ++w.undo_redo_calls;
    for (int32_t i = 0; i < n; ++i) { PWDoCommandListNode* p = w.cursor()->prev; if (p == &w.head) break; w.cursor() = p; }
    w.note_hud();
}
static void __fastcall f_redo(void*, int32_t n) {
    World& w = *g_w; ++w.undo_redo_calls;
    for (int32_t i = 0; i < n; ++i) { PWDoCommandListNode* c = w.cursor(); if (c == &w.head) break; w.cursor() = c->next; }
    w.note_hud();
}
static PWDoCommandListNode* __fastcall f_insert(void*, PWDoCommandListNode* where, const BoostSharedPtr* sp) {
    World& w = *g_w;
    if (w.fail_all_inserts) return nullptr;
    if (w.fail_insert_at >= 0 && w.insert_count++ == w.fail_insert_at) return nullptr;
    auto* nd = new PWDoCommandListNode{ where, where->prev, sp->ptr, sp->ctrl };
    ++w.live_nodes;
    where->prev->next = nd; where->prev = nd;
    return nd;
}
static void* __fastcall f_erase(void*, void* out_iter, PWDoCommandListNode* first, PWDoCommandListNode* last) {
    PWDoCommandListNode* before = first->prev;
    for (PWDoCommandListNode* c = first; c != last;) { PWDoCommandListNode* nx = c->next; delete c; --g_w->live_nodes; c = nx; }
    before->next = last; last->prev = before;
    if (out_iter) *reinterpret_cast<PWDoCommandListNode**>(out_iter) = last;
    return out_iter;
}
static void f_repaint(void* user) noexcept {
    auto* w = static_cast<World*>(user);
    ++w->repaints;
    w->repaint_states.push_back(w->applied());
}
static int g_diag = 0;
static void f_diag(const char*) { ++g_diag; }
static void* s_model = reinterpret_cast<void*>(0x5B0000ULL);
static bool f_model(void*& out) noexcept { out = s_model; return true; }

} // namespace rr

inline int fz_redo_picker(uint64_t master, uint32_t mult) {
    Rep r("Redo Recovery live-preview picker (fake undo stack)");
    const uint32_t seqs = 2000u * mult;
    uint32_t sessions_ok = 0u;
    for (uint32_t sq = 0; sq < seqs; ++sq) {
        const uint64_t seed = fz_seed(master, 0x50, sq);
        SplitMix64 g(seed);
        rr::World w;
        RedoRecoveryEngine eng;
        rr::g_w = &w;
        w.eng = &eng;
        TurboConfigExt ext{};
        ext.redo_recovery_max_branches = 64;
        ext.redo_recovery_max_steps = 500;
        ext.redo_recovery_max_children = 16;
        ext.redo_recovery_hud = true;
        ext.redo_recovery_action = RedoRecoveryEngine::kActionApplyAll;
        ext.tool_sounds_enabled = false;
        eng.bind_active_model_query(&rr::f_model);
        eng.bind_diag_log(&rr::f_diag);
        eng.test_bind_stack_ops(&rr::f_undo, &rr::f_redo, &rr::f_insert, &rr::f_erase);
        eng.test_set_repaint_hook(&rr::f_repaint, &w);
        const int N = g.range(1, 24);
        std::vector<void*> trunk;
        for (int i = 0; i < N; ++i) trunk.push_back(rr::cmd(i));
        const size_t cur_pos = g.below(static_cast<uint32_t>(N) + 1u);
        w.build(trunk, cur_pos);
        struct Br { uint64_t id; int root; std::vector<void*> cmds; };
        std::vector<Br> brs;
        const int B = g.range(1, 6);
        int next_cmd = 64;
        for (int b = 0; b < B; ++b) {
            const int root = g.range(0, N);                       // 0 = branch at the stack bottom (root cmd nullptr)
            std::vector<void*> cs;
            const int len = g.range(1, 5);
            for (int k = 0; k < len && next_cmd < 500; ++k) cs.push_back(rr::cmd(next_cmd++));
            void* root_cmd = (root == 0) ? nullptr : trunk[static_cast<size_t>(root - 1)];
            const uint64_t id = eng.test_add_synthetic_branch(rr::s_model, root_cmd, cs, L"B", 100ULL + b, ext, &trunk);
            if (id) brs.push_back(Br{ id, root, cs });
        }
        if (g.coin(10)) {   // unreachable branch point (command not on the stack)
            std::vector<void*> cs{ rr::cmd(next_cmd++) };
            eng.test_add_synthetic_branch(rr::s_model, rr::cmd(505), cs, L"X", 99ULL, ext, &trunk);
        }
        std::vector<RedoRecoveryEngine::BranchPreview> pv;
        eng.test_query_active_tree(pv, &trunk);
        const std::vector<void*> base_full = trunk;
        const std::vector<void*> base_applied(trunk.begin(), trunk.begin() + static_cast<std::ptrdiff_t>(cur_pos));
        auto canvas_of = [&](uint64_t id, std::vector<void*>& out) -> bool {
            for (const Br& b : brs) if (b.id == id) {
                out.assign(trunk.begin(), trunk.begin() + b.root);
                out.insert(out.end(), b.cmds.begin(), b.cmds.end());
                return true;
            }
            return false;
        };
        RedoRecoveryEngine::PickerTestSession s(eng);
        if (seed == fz_trace_seed()) {
            std::printf("    [TRACE] trunk %d cursor %zu branches:", N, cur_pos);
            for (const Br& b : brs) std::printf(" {id %llu root %d len %zu}", static_cast<unsigned long long>(b.id), b.root, b.cmds.size());
            std::printf(" previews %zu\n", pv.size());
        }
        if (!s.begin(rr::s_model, w.stack(), pv, ext)) {
            FZ_CHECK(r, w.full() == base_full && w.applied() == base_applied, seed, "failed begin touched the stack");
            rr::g_w = nullptr;
            continue;
        }
        ++sessions_ok;
        const int rows = s.row_count();
        bool persistent_fail = false;
        bool stale = false;
        const uint32_t ops = 4u + g.below(40u);
        bool finished = false;
        for (uint32_t op = 0; op < ops && !finished; ++op) {
            const uint64_t prev_id = s.previewed_id();
            w.repaints = 0; w.repaint_states.clear(); w.min_hud = UINT64_MAX; w.undo_redo_calls = 0;
            w.insert_count = 0; w.fail_insert_at = -1;
            const bool inject = g.coin(10);
            if (inject) w.fail_insert_at = g.range(0, 6);
            if (g.coin(3)) { persistent_fail = true; w.fail_all_inserts = true; }
            else if (persistent_fail && g.coin(40)) { persistent_fail = false; w.fail_all_inserts = false; }
            const int target_row = g.coin(85) ? g.range(0, rows - 1) : g.range(-3, rows + 3);
            w.track_hud = true;
            const uint32_t kind = g.below(100u);
            bool is_preview = false;
            if (kind < 40u) { s.preview_row(target_row); is_preview = true; }
            else if (kind < 55u) { s.hover(target_row); }
            else if (kind < 65u) { is_preview = s.hover_timer(g.coin(70) ? s.pending_hover_row() : target_row); }
            else if (kind < 80u) {
                const uint32_t keys[] = { VK_UP, VK_DOWN, VK_TAB, VK_PRIOR, VK_NEXT, VK_HOME, VK_END, VK_LEFT, 0u, 0xFFFFFFFFu };
                is_preview = s.nav_key(g.pick(keys));
            } else if (kind < 88u) {
                s.click_row(target_row);
                if (s.done()) {
                    w.fail_all_inserts = false; persistent_fail = false;
                    s.finish_as_chosen(ext);
                    finished = true;
                }
            } else {
                w.fail_all_inserts = false; persistent_fail = false;
                const bool confirm = g.coin(50);
                uint64_t cid = 0ULL;
                if (confirm) cid = (g.coin(80) && !brs.empty()) ? brs[g.below(static_cast<uint32_t>(brs.size()))].id : (g.coin(50) ? 0xDEADBEEFULL : 0ULL);
                s.finish(confirm, cid, ext);
                finished = true;
            }
            w.track_hud = false;
            if (seed == fz_trace_seed()) {
                std::printf("    [TRACE] op %u kind %u row %d inject %d persist %d prev %llu now %llu sel %d full %zu applied %zu repaints %d done %d\n",
                            op, kind, target_row, inject, persistent_fail, static_cast<unsigned long long>(prev_id),
                            static_cast<unsigned long long>(s.previewed_id()), s.sel_row(), w.full().size(), w.applied().size(), w.repaints, finished);
            }
            FZ_CHECK(r, w.cursor_in_list(), seed, "op %u: undo cursor points outside the command list", op);
            FZ_CHECK(r, w.live_nodes == w.list_len(), seed, "op %u: %lld nodes allocated but %lld linked (leak)", op,
                     static_cast<long long>(w.live_nodes), static_cast<long long>(w.list_len()));
            if (finished) break;
            FZ_CHECK(r, s.sel_row() >= 0 && s.sel_row() < rows, seed, "op %u: sel_row %d outside [0,%d)", op, s.sel_row(), rows);
            FZ_CHECK(r, w.repaints <= 1, seed, "op %u: %d canvas repaints in one picker step (intermediate flash)", op, w.repaints);
            if (persistent_fail) { stale = true; continue; }   // integrity is re-checked once inserts work again
            if (stale) {
                if (!is_preview) continue;   // only a preview step re-links the stack after an insert outage
                stale = false;
            }
            std::vector<void*> want_full, want_applied;
            if (s.previewed_id() == 0ULL) { want_full = base_full; want_applied = base_applied; }
            else if (canvas_of(s.previewed_id(), want_full)) { want_applied = want_full; }
            else { r.fail(seed, "op %u: previewed id %llu is not a known branch", op, static_cast<unsigned long long>(s.previewed_id())); continue; }
            FZ_CHECK(r, w.full() == want_full, seed, "op %u: stack content does not match the %s (prev %llu now %llu, inject %d)", op,
                     s.previewed_id() ? "previewed branch" : "baseline", static_cast<unsigned long long>(prev_id),
                     static_cast<unsigned long long>(s.previewed_id()), inject);
            FZ_CHECK(r, w.applied() == want_applied, seed, "op %u: undo cursor position wrong after the step", op);
            if (w.repaints == 1) {
                FZ_CHECK(r, w.repaint_states[0] == want_applied, seed, "op %u: the single repaint showed a state other than the final one", op);
            }
            if (is_preview && !inject && prev_id != 0ULL && s.previewed_id() != 0ULL && prev_id != s.previewed_id()) {
                const std::vector<void*> cur_canvas = base_applied;
                for (const auto& st : w.repaint_states) {
                    FZ_CHECK(r, st != cur_canvas || cur_canvas == want_applied, seed, "op %u: A->B switch flashed Current Canvas", op);
                }
                if (w.undo_redo_calls > 0) FZ_CHECK(r, w.min_hud != 0ULL, seed, "op %u: HUD cleared mid A->B switch", op);
            }
        }
        if (!finished) {
            w.fail_all_inserts = false;
            s.finish(false, 0ULL, ext);
        }
        // after commit / cancel the stack is coherent: baseline, or a committed branch canvas
        const std::vector<void*> f = w.full();
        bool ok = (f == base_full && w.applied() == base_applied);
        if (!ok) {
            for (const Br& b : brs) {
                std::vector<void*> want;
                canvas_of(b.id, want);
                if (f == want && w.applied() == want) ok = true;
            }
        }
        FZ_CHECK(r, ok, seed, "after commit/cancel the undo stack is neither the baseline nor a branch canvas (%zu cmds, %zu applied)",
                 f.size(), w.applied().size());
        FZ_CHECK(r, w.live_nodes == w.list_len(), seed, "final: node leak");
        rr::g_w = nullptr;
    }
    std::printf("  [INFO] FUZZ redo picker: %u / %u sessions opened\n", sessions_ok, seqs);
    return r.done();
}

// ============================================================================
// 6. Input & UI micro-engines
// ============================================================================
inline int fz_input_ui(uint64_t master, uint32_t mult) {
    Rep r("Input & UI micro-engines (double taps, view memory, workspace blob codec)");
    using namespace dock_dbltap;

    // ---- 6a. DoubleTapHeaderCore ----
    for (uint32_t run = 0; run < 300u * mult; ++run) {
        const uint64_t seed = fz_seed(master, 0x60, run);
        SplitMix64 g(seed);
        HeaderCandidate cands[6];
        const size_t nc = g.below(7u);
        for (size_t i = 0; i < nc; ++i) {
            HeaderCandidate& c = cands[i];
            c.id = 0x1000u + i;
            c.kind = static_cast<HeaderKind>(g.below(3u));
            c.state = g.range(-1, 4);
            const int32_t x = g.coin(30) ? g.range(-1920, -100) : g.range(0, 3000);
            const int32_t y = g.coin(30) ? g.range(-1080, -20) : g.range(0, 1500);
            c.bar = RectI{ x, y, x + (g.coin(10) ? 0 : g.range(1, 400)), y + g.range(0, 30) };
            for (int b = 0; b < kButtonSlots; ++b) {
                c.btn_vis[b] = g.coin(50);
                const int32_t bx = x + g.range(0, 380);
                c.btn[b] = RectI{ bx, y, bx + 16, y + 16 };
            }
        }
        DoubleTapHeaderCore core;
        uint64_t t = g.coin(30) ? (0xFFFFFFFFULL - g.below(2000u)) : g.below(100000u);   // 49.7-day GetTickCount boundary
        bool enabled = true;
        uint64_t last_fire_t = 0ULL;
        bool fire_ok_pending = false;
        struct Down { uint64_t t; int32_t x, y; uint64_t id; bool consumed; };
        std::vector<Down> downs;
        for (uint32_t ev = 0; ev < 400u; ++ev) {
            t += g.coin(90) ? g.below(300u) : g.below(5000u);
            if (g.coin(1)) t -= std::min<uint64_t>(t, g.below(500u));        // clock jump backwards (32-bit wrap fed as 64)
            if (g.coin(2)) enabled = !enabled;                                // Stock Mode flip mid-gesture
            const InputKind kind = static_cast<InputKind>(g.below(4u));
            int32_t x = 0, y = 0;
            if (nc && g.coin(80)) {
                const HeaderCandidate& c = cands[g.below(static_cast<uint32_t>(nc))];
                x = c.bar.left + (c.bar.width() > 0 ? g.range(0, c.bar.width() - 1) : 0) + g.range(-3, 3);
                y = c.bar.top + (c.bar.height() > 0 ? g.range(0, c.bar.height() - 1) : 0);
            } else {
                x = g.range(-4000, 4000); y = g.range(-2000, 2000);
            }
            const CoreDecision d = core.on_input(kind, x, y, t, cands, nc, enabled);
            if (!enabled) {
                FZ_CHECK(r, !d.consume && !d.fire && !core.armed(), seed, "ev %u: disabled core consumed / fired / stayed armed", ev);
                continue;
            }
            if (kind == InputKind::Cancel) FZ_CHECK(r, !core.armed(), seed, "ev %u: Cancel left the core armed", ev);
            if (d.fire) {
                FZ_CHECK(r, d.consume, seed, "ev %u: fire without consume", ev);
                FZ_CHECK(r, d.cand_index >= 0 && static_cast<size_t>(d.cand_index) < nc && d.toggle.valid(), seed, "ev %u: fire with bad candidate / toggle", ev);
                FZ_CHECK(r, kind == InputKind::Down, seed, "ev %u: fire on a non-Down event", ev);
                if (d.cand_index >= 0 && static_cast<size_t>(d.cand_index) < nc) {
                    const uint64_t id = cands[d.cand_index].id;
                    bool paired = false;
                    for (auto it = downs.rbegin(); it != downs.rend(); ++it) {
                        if (it->t <= t && t - it->t <= kTapWindowMs && it->id == id && !it->consumed &&
                            dist_sq(x, y, it->x, it->y) <= int64_t{ kTapRadiusPx } * kTapRadiusPx) { paired = true; break; }
                        if (t - it->t > kTapWindowMs) break;
                    }
                    FZ_CHECK(r, paired, seed, "ev %u: fired with no matching first tap on the same header within window / radius", ev);
                }
                const bool success = g.coin(80);
                core.on_fire_result(success, t);
                if (success) { last_fire_t = t; fire_ok_pending = true; }
            } else if (d.consume) {
                FZ_CHECK(r, fire_ok_pending && t >= last_fire_t && t - last_fire_t <= kSwallowMaxMs, seed,
                         "ev %u: consumed a message %llu ms after the last toggle (swallow cap %llu)", ev,
                         static_cast<unsigned long long>(t - last_fire_t), static_cast<unsigned long long>(kSwallowMaxMs));
            }
            if (kind == InputKind::Down) {
                const HeaderLookup lk = find_header_at(cands, nc, x, y);
                const uint64_t id = (lk.index >= 0 && lk.hit == HeaderHit::Bar && cands[lk.index].toggle().valid()) ? cands[lk.index].id : 0ULL;
                downs.push_back(Down{ t, x, y, id, d.consume });
                if (downs.size() > 64u) downs.erase(downs.begin());
            }
        }
    }

    // ---- 6b. RotateDoubleTapDetector ----
    for (uint32_t run = 0; run < 300u * mult; ++run) {
        const uint64_t seed = fz_seed(master, 0x61, run);
        SplitMix64 g(seed);
        RotateDoubleTapDetector det;
        uint64_t t = g.coin(30) ? (0xFFFFFFFFULL - g.below(3000u)) : 1000ULL;
        bool enabled = true;
        bool have_tap1 = false;
        uint64_t tap1_t = 0ULL; double tap1_x = 0.0, tap1_y = 0.0;
        bool suppress = false;
        for (uint32_t ev = 0; ev < 300u; ++ev) {
            t += g.coin(85) ? g.below(400u) : g.below(3000u);
            if (g.coin(3)) enabled = !enabled;
            const int32_t radius = g.coin(80) ? 36 : static_cast<int32_t>(g.u32());
            const int32_t window = g.coin(80) ? 400 : static_cast<int32_t>(g.u32());
            const double rad_c = static_cast<double>(clamp_rotate_double_tap_radius_px(radius));
            const uint64_t win_c = static_cast<uint64_t>(clamp_rotate_double_tap_window_ms(window));
            double x = have_tap1 && g.coin(60) ? tap1_x + (g.unit() - 0.5) * 60.0 : (g.unit() - 0.5) * 8000.0;
            double y = have_tap1 && g.coin(60) ? tap1_y + (g.unit() - 0.5) * 60.0 : (g.unit() - 0.5) * 8000.0;
            if (g.coin(3)) x = g.pick({ std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), -1e308 });
            const uint32_t k = g.below(100u);
            if (k < 60u) {
                const RotateTapVerdict v = det.on_down(enabled, t, x, y, radius, window);
                if (!enabled || !std::isfinite(x) || !std::isfinite(y)) {
                    FZ_CHECK(r, v == RotateTapVerdict::PassThrough && !det.has_pending_tap() && !det.suppressing_drag(), seed,
                             "ev %u: disabled / non-finite press not passed through", ev);
                    have_tap1 = false; suppress = false;
                    continue;
                }
                if (v == RotateTapVerdict::ResetRotation) {
                    FZ_CHECK(r, have_tap1 && t >= tap1_t && t - tap1_t <= win_c && std::hypot(x - tap1_x, y - tap1_y) <= rad_c, seed,
                             "ev %u: rotation reset without a first tap inside window %llu / radius %.1f", ev,
                             static_cast<unsigned long long>(win_c), rad_c);
                    have_tap1 = false; suppress = true;
                } else if (v == RotateTapVerdict::FirstTap) {
                    have_tap1 = true; tap1_t = t; tap1_x = x; tap1_y = y; suppress = false;
                }
                FZ_CHECK(r, det.has_pending_tap() == have_tap1 || v == RotateTapVerdict::Duplicate, seed, "ev %u: pending-tap model mismatch", ev);
            } else if (k < 90u) {
                const bool sw = det.on_drag(enabled, x, y);
                if (!enabled) { FZ_CHECK(r, !sw, seed, "ev %u: disabled drag swallowed", ev); have_tap1 = false; suppress = false; continue; }
                FZ_CHECK(r, sw == suppress, seed, "ev %u: drag swallow=%d, model=%d", ev, sw, suppress);
                if (!suppress && have_tap1 && (!std::isfinite(x) || !std::isfinite(y) || std::hypot(x - tap1_x, y - tap1_y) > kRotDtapTapSlopPx)) have_tap1 = false;
            } else {
                det.on_external_zero_reset(t, window, g.coin(50));
                if (have_tap1) have_tap1 = false;
            }
        }
    }

    // ---- 6c. TimelineViewMemoryCore ----
    for (uint32_t run = 0; run < 200u * mult; ++run) {
        const uint64_t seed = fz_seed(master, 0x62, run);
        SplitMix64 g(seed);
        TimelineViewMemoryCore core;
        int depth = 0, rdepth = 0;
        auto ptr = [&](uint32_t n) { return reinterpret_cast<void*>(static_cast<uintptr_t>(0x10000u + 0x40u * g.below(n))); };
        auto fw = [&]() -> double {
            switch (g.below(10u)) {
            case 0: return std::numeric_limits<double>::quiet_NaN();
            case 1: return std::numeric_limits<double>::infinity();
            case 2: return -5.0;
            case 3: return 0.0;
            case 4: return 1e9;
            case 5: return 0.1;
            default: return 0.2 + g.unit() * 900.0;
            }
        };
        for (uint32_t op = 0; op < 1500u; ++op) {
            TimelineViewSample smp{};
            smp.track_list = g.coin(95) ? ptr(20u) : nullptr;
            smp.tl = g.coin(90) ? ptr(200u) : nullptr;
            smp.tl_model = g.coin(80) ? ptr(50u) : nullptr;
            smp.canvas_model = g.coin(80) ? ptr(8u) : nullptr;
            smp.frame_width = fw(); smp.min_fw = fw(); smp.max_fw = fw();
            smp.scroll_x = g.coin(80) ? g.range(-100, 100000) : static_cast<int32_t>(g.u32());
            smp.scroll_y = g.coin(80) ? g.range(-100, 100000) : static_cast<int32_t>(g.u32());
            smp.valid = g.coin(92);
            TimelineViewRestorePlan plan{};
            const uint32_t k = g.below(100u);
            if (k < 15u) { core.begin_model_change(smp); ++depth; }
            else if (k < 32u) { plan = core.end_model_change(smp); if (depth > 0) --depth; }
            else if (k < 80u) plan = core.on_live_activity(smp, g.coin(60));
            else if (k < 84u) { core.enter_restore(); ++rdepth; }
            else if (k < 89u) { core.leave_restore(); if (rdepth > 0) --rdepth; }
            else if (k < 93u) core.purge(g.coin(50) ? ptr(8u) : nullptr, g.coin(50) ? ptr(50u) : nullptr, g.coin(50) ? ptr(200u) : nullptr);
            else if (k < 97u) core.set_enabled(g.coin(70));
            else core.reset(), depth = 0, rdepth = 0;
            FZ_CHECK(r, core.slot_count() <= TimelineViewMemoryCore::kMaxSlots, seed, "op %u: %zu slots above the cap", op, core.slot_count());
            FZ_CHECK(r, core.is_in_transition() == (depth > 0 || rdepth > 0), seed, "op %u: transition depth mismatch", op);
            if (plan.should_restore) {
                FZ_CHECK(r, TimelineViewMemoryCore::is_valid_fw(plan.target_fw) && plan.target_sx >= 0 && plan.target_sy >= 0, seed,
                         "op %u: restore plan fw %.17g sx %d sy %d invalid", op, plan.target_fw, plan.target_sx, plan.target_sy);
                if (TimelineViewMemoryCore::is_valid_fw(smp.min_fw) && TimelineViewMemoryCore::is_valid_fw(smp.max_fw) && smp.max_fw >= smp.min_fw) {
                    FZ_CHECK(r, plan.target_fw >= smp.min_fw && plan.target_fw <= smp.max_fw, seed, "op %u: restore fw outside [min,max]", op);
                }
            }
            TimelineViewSlot sl{};
            if (smp.track_list && smp.tl && core.lookup_slot(smp.track_list, smp.tl, sl)) {
                FZ_CHECK(r, TimelineViewMemoryCore::is_valid_fw(sl.frame_width) && sl.scroll_x >= 0 && sl.scroll_y >= 0, seed, "op %u: invalid saved slot", op);
            }
        }
    }

    // ---- 6d. workspace dockplacement blob codec / sanitizer ----
    {
        using namespace vpanel_codec;
        using namespace vpanel_codec::detail;
        auto str = [](const char* s) { PwValue v; v.tag = kTagString; v.raw.assign(s, s + std::strlen(s)); return v; };
        auto mkdict = [&](const char* type) {
            PwValue v; v.tag = kTagDict; v.dict = std::make_unique<PwDict>();
            if (type) v.dict->attrs.emplace_back("typename", str(type));
            return v;
        };
        auto mklist = []() { PwValue v; v.tag = kTagList; v.list = std::make_unique<PwList>(); return v; };
        auto mkint = [](int64_t x) { PwValue v; write_pw_int_value(v, x); return v; };
        auto place = [&](int32_t w, int32_t h) {
            PwValue p = mkdict(nullptr);
            PwValue bs = mkdict(nullptr);
            bs.dict->entries.emplace_back("width", mkint(w));
            bs.dict->entries.emplace_back("height", mkint(h));
            p.dict->entries.emplace_back("dockplacebasesize", std::move(bs));
            return p;
        };
        auto booth = [&](std::initializer_list<const char*> kinds) {
            PwValue b = mkdict("PWBooth");
            PwValue sv = mklist();
            for (const char* k : kinds) sv.list->items.push_back(mkdict(k));
            b.dict->entries.emplace_back("subviews", std::move(sv));
            return b;
        };
        auto cmdbar_booth = [&]() {
            PwValue b = mkdict("PWBooth");
            PwValue sv = mklist();
            sv.list->items.push_back(mkdict(""));
            b.dict->entries.emplace_back("subviews", std::move(sv));
            return b;
        };
        auto dock = [&](std::vector<PwValue> kids, bool with_places) {
            PwValue d = mkdict("PWDock");
            PwValue sv = mklist(), dp = mklist();
            for (auto& k : kids) { sv.list->items.push_back(std::move(k)); dp.list->items.push_back(place(200, 120)); }
            d.dict->entries.emplace_back("subviews", std::move(sv));
            if (with_places) d.dict->entries.emplace_back("dockplaces", std::move(dp));
            return d;
        };
        auto count_booths = [](const PwDict& root) {
            struct W { static size_t go(const PwValue& v, uint32_t depth) {
                if (depth > 200u) return 0u;
                size_t n = 0u;
                if (v.tag == kTagDict && v.dict) {
                    if (v.dict->type_name() == "PWBooth") ++n;
                    for (const auto& e : v.dict->entries) n += go(e.second, depth + 1u);
                } else if (v.tag == kTagList && v.list) {
                    for (const auto& it : v.list->items) n += go(it, depth + 1u);
                }
                return n; } };
            size_t n = 0u;
            for (const auto& e : root.entries) n += W::go(e.second, 0u);
            return n;
        };
        auto serialize = [](const PwDict& d) { std::vector<uint8_t> b; serialize_pw_dict_blob(d, b); return b; };
        // root: PWDock { PWDockContainer { PWDock{...} }, center PWDock{...} }
        auto make_root = [&](PwValue column_dock, PwValue center_dock) {
            PwDict root;
            root.attrs.emplace_back("typename", str("PWDock"));
            PwValue sv = mklist();
            PwValue cont = mkdict("PWDockContainer");
            PwValue csv = mklist();
            csv.list->items.push_back(std::move(column_dock));
            cont.dict->entries.emplace_back("subviews", std::move(csv));
            sv.list->items.push_back(std::move(cont));
            sv.list->items.push_back(std::move(center_dock));
            root.entries.emplace_back("subviews", std::move(sv));
            return root;
        };
        auto sanitize_twice = [&](const std::vector<uint8_t>& in, const char* what, uint64_t seed, bool expect_mod) {
            std::vector<uint8_t> out, out2;
            std::vector<ExtractedSplitSpec> sp, sp2;
            bool mod = false, mod2 = false;
            bool ok = false;
            try { ok = sanitize_and_extract_dockplacement_blob(in.data(), in.size(), out, sp, mod); }
            catch (...) { r.fail(seed, "%s: sanitizer threw (would terminate CSP from a noexcept hook)", what); return; }
            FZ_CHECK(r, ok, seed, "%s: sanitizer rejected a well-formed blob", what);
            if (!ok) return;
            if (expect_mod) FZ_CHECK(r, mod && !out.empty(), seed, "%s: nested dock not flattened", what);
            if (!mod) return;
            ok = sanitize_and_extract_dockplacement_blob(out.data(), out.size(), out2, sp2, mod2);
            FZ_CHECK(r, ok && !mod2, seed, "%s: sanitizer output is not stock-valid: a second pass modifies it again (not idempotent)", what);
            PwDict a, b;
            if (parse_pw_dict_blob(in.data(), in.size(), a) && parse_pw_dict_blob(out.data(), out.size(), b)) {
                FZ_CHECK(r, count_booths(a) == count_booths(b), seed, "%s: sanitizer changed the PWBooth count %zu -> %zu (palettes lost)", what,
                         count_booths(a), count_booths(b));
            }
        };
        // (i) center dock: a legacy split row nests the Command Bar booth next to a palette booth
        {
            std::vector<PwValue> inner; inner.push_back(cmdbar_booth()); inner.push_back(booth({ "palettekindlayer" }));
            std::vector<PwValue> center; center.push_back(dock(std::move(inner), true)); center.push_back(booth({ "palettekindnavigator" }));
            std::vector<PwValue> col; col.push_back(booth({ "palettekindtool" }));
            const PwDict root = make_root(dock(std::move(col), true), dock(std::move(center), true));
            sanitize_twice(serialize(root), "center dock nested Command Bar", 0x6D01ULL, true);
        }
        // (ii) side column: nested PWDocks 9 levels deep must flatten losslessly; 24 levels exceed kMaxParseDepth and
        //      must be rejected cleanly (false, no output) so the caller hands CSP the original blob
        for (const int levels : { 9, 24 }) {
            PwValue deep = dock({}, true);
            {
                std::vector<PwValue> k0; k0.push_back(booth({ "palettekindcolor" })); k0.push_back(booth({ "palettekindsub" }));
                deep = dock(std::move(k0), true);
            }
            for (int lvl = 0; lvl < levels; ++lvl) {
                std::vector<PwValue> k; k.push_back(std::move(deep)); k.push_back(booth({ (lvl & 1) ? "palettekinda" : "palettekindb" }));
                deep = dock(std::move(k), true);
            }
            std::vector<PwValue> col; col.push_back(std::move(deep));
            std::vector<PwValue> center; center.push_back(booth({ "palettekindnavigator" }));
            const PwDict root = make_root(dock(std::move(col), true), dock(std::move(center), true));
            if (levels <= 9) {
                sanitize_twice(serialize(root), "9-level nested side column", 0x6D02ULL, true);
            } else {
                const std::vector<uint8_t> blob = serialize(root);
                std::vector<uint8_t> out;
                std::vector<ExtractedSplitSpec> sp;
                bool mod = true;
                bool ok = true;
                try { ok = sanitize_and_extract_dockplacement_blob(blob.data(), blob.size(), out, sp, mod); }
                catch (...) { r.fail(0x6D04ULL, "24-level blob: sanitizer threw"); }
                FZ_CHECK(r, !ok && out.empty() && !mod, 0x6D04ULL, "24-level blob beyond kMaxParseDepth not rejected cleanly");
            }
        }
        // (iii) a nested PWDock without a subviews list
        {
            PwValue empty_nested = mkdict("PWDock");
            std::vector<PwValue> col; col.push_back(booth({ "palettekindtool" })); col.push_back(std::move(empty_nested));
            std::vector<PwValue> outer; outer.push_back(dock(std::move(col), true));
            std::vector<PwValue> center; center.push_back(booth({ "palettekindnavigator" }));
            const PwDict root = make_root(dock(std::move(outer), true), dock(std::move(center), true));
            sanitize_twice(serialize(root), "nested PWDock without subviews", 0x6D03ULL, true);
        }
        // (iv) random structured trees, serialized, then mutated
        const uint32_t nblobs = 2000u * mult;
        for (uint32_t i = 0; i < nblobs; ++i) {
            const uint64_t seed = fz_seed(master, 0x63, i);
            SplitMix64 g(seed);
            struct Gen {
                SplitMix64& g;
                decltype(str)& s;
                PwValue node(int depth) {
                    const uint32_t k = g.below(100u);
                    if (depth > 6 || k < 30u) {
                        PwValue v;
                        const uint8_t tags[] = { kTagString, kTagBytes, kTagInt16, kTagInt32, kTagInt64, kTagFloat, 0x02u, 0x17u, 0x25u, 0x41u };
                        v.tag = g.pick(tags);
                        const size_t n = (v.tag == kTagInt16) ? 2u : (v.tag == kTagFloat ? (g.coin(50) ? 4u : 8u) : g.below(12u));
                        for (size_t q = 0; q < n; ++q) v.raw.push_back(static_cast<uint8_t>(g.u32()));
                        return v;
                    }
                    if (k < 70u) {
                        PwValue v; v.tag = kTagDict; v.dict = std::make_unique<PwDict>();
                        const char* types[] = { "PWDock", "PWDockContainer", "PWBooth", "", "palettekindlayer", "palettekindtool", "Other" };
                        if (g.coin(85)) v.dict->attrs.emplace_back("typename", s(types[g.below(7u)]));
                        const char* keys[] = { "subviews", "dockplaces", "tenants", "dockplacebasesize", "width", "height", "toolbarreordertype", "x" };
                        const uint32_t ne = g.below(5u);
                        for (uint32_t e = 0; e < ne; ++e) v.dict->entries.emplace_back(keys[g.below(8u)], node(depth + 1));
                        return v;
                    }
                    PwValue v; v.tag = kTagList; v.list = std::make_unique<PwList>();
                    const uint32_t ni = g.below(5u);
                    for (uint32_t e = 0; e < ni; ++e) v.list->items.push_back(node(depth + 1));
                    return v;
                }
            } gen{ g, str };
            PwDict root;
            root.attrs.emplace_back("typename", str(g.coin(80) ? "PWDock" : "PWDockContainer"));
            const uint32_t ne = 1u + g.below(4u);
            for (uint32_t e = 0; e < ne; ++e) root.entries.emplace_back(g.coin(70) ? "subviews" : "dockplaces", gen.node(0));
            std::vector<uint8_t> blob = serialize(root);
            // structured round trip on the unmutated blob
            {
                PwDict a;
                if (parse_pw_dict_blob(blob.data(), blob.size(), a)) {
                    std::vector<uint8_t> b1 = serialize(a);
                    PwDict b;
                    FZ_CHECK(r, parse_pw_dict_blob(b1.data(), b1.size(), b) && serialize(b) == b1, seed, "parse/serialize round trip not a fixpoint");
                } else {
                    r.fail(seed, "serialized well-formed tree failed to parse (%zu bytes)", blob.size());
                }
                bool mod = false;
                std::vector<uint8_t> out, out2;
                std::vector<ExtractedSplitSpec> sp;
                bool ok = false;
                try { ok = sanitize_and_extract_dockplacement_blob(blob.data(), blob.size(), out, sp, mod); }
                catch (...) { r.fail(seed, "sanitizer threw on a structured tree"); }
                if (ok && mod) {
                    bool mod2 = false;
                    const bool ok2 = sanitize_and_extract_dockplacement_blob(out.data(), out.size(), out2, sp, mod2);
                    FZ_CHECK(r, ok2 && !mod2, seed, "structured tree: sanitizer output not idempotent");
                }
            }
            // mutations
            const uint32_t muts = 1u + g.below(6u);
            for (uint32_t m = 0; m < muts && !blob.empty(); ++m) {
                switch (g.below(6u)) {
                case 0: blob[g.below(static_cast<uint32_t>(blob.size()))] ^= static_cast<uint8_t>(1u << g.below(8u)); break;
                case 1: blob.resize(g.below(static_cast<uint32_t>(blob.size()) + 1u)); break;
                case 2: blob.insert(blob.begin() + g.below(static_cast<uint32_t>(blob.size())), static_cast<uint8_t>(g.u32())); break;
                case 3: { const size_t p = g.below(static_cast<uint32_t>(blob.size())); for (size_t q = p; q < std::min(blob.size(), p + 4u); ++q) blob[q] = 0xFFu; } break;
                case 4: blob[g.below(static_cast<uint32_t>(blob.size()))] = g.pick({ 0x88u, 0x89u, 0x08u, 0x49u, 0x48u, 0x40u, 0x7Fu }); break;
                default: blob.erase(blob.begin() + g.below(static_cast<uint32_t>(blob.size()))); break;
                }
            }
            if (g.coin(5)) { blob.clear(); }
            if (g.coin(5)) { blob.assign(g.below(4096u), 0u); for (auto& b : blob) b = static_cast<uint8_t>(g.u32()); }
            const auto t0 = std::chrono::steady_clock::now();
            try {
                std::vector<uint8_t> out;
                std::vector<ExtractedSplitSpec> sp;
                bool mod = false;
                std::string ini;
                const bool ok = sanitize_and_extract_dockplacement_blob(blob.empty() ? nullptr : blob.data(), blob.size(), out, sp, mod, &ini);
                if (ok && mod) {
                    PwDict chk;
                    FZ_CHECK(r, parse_pw_dict_blob(out.data(), out.size(), chk), seed, "sanitizer produced an unparseable blob");
                }
                if (!ok) FZ_CHECK(r, out.empty() && !mod, seed, "rejected blob still produced output");
                std::vector<uint8_t> out2;
                bool mod2 = false;
                sanitize_and_stamp_dockplacement_blob(blob.empty() ? nullptr : blob.data(), blob.size(), g.coin(50) ? std::string("v3\nrow=a") : std::string(), out2, mod2);
            } catch (...) {
                r.fail(seed, "sanitizer threw on a corrupted %zu-byte blob", blob.size());
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            FZ_CHECK(r, ms < 250.0, seed, "sanitizer took %.1f ms on a %zu-byte blob (UI freeze)", ms, blob.size());
        }
        // hostile length fields
        {
            const uint8_t evil1[] = { 0x00u, 0x01u, 0x00u, 0x49u, 0xFFu, 0xFFu, 0xFFu, 0xFFu };          // dict value claims 4 GB
            const uint8_t evil2[] = { 0x00u, 0x02u, 0x40u, 0x00u };                                        // 16384 entries, no data
            const uint8_t evil3[] = { 0x88u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u }; // "negative" huge attr count
            const uint8_t* evils[] = { evil1, evil2, evil3 };
            const size_t lens[] = { sizeof(evil1), sizeof(evil2), sizeof(evil3) };
            for (int i = 0; i < 3; ++i) {
                PwDict d;
                bool ok = true;
                try { ok = parse_pw_dict_blob(evils[i], lens[i], d); } catch (...) { r.fail(0x6E00ULL + i, "parser threw on hostile length field"); }
                FZ_CHECK(r, !ok, 0x6E00ULL + i, "hostile length blob %d accepted", i);
            }
            // a nesting bomb: 70 nested dicts must be rejected by depth, never by stack overflow
            std::vector<uint8_t> bomb;
            {
                BinWriter w;
                PwValue v; v.tag = kTagString; v.raw = { 'x' };
                std::vector<uint8_t> inner;
                for (int lvl = 0; lvl < 70; ++lvl) {
                    BinWriter dw;
                    dw.write_pw_int(0);   // attrs
                    if (inner.empty()) { dw.write_pw_int(0); }
                    else { dw.write_pw_int(1); dw.write_pw_string("k"); dw.write_u8(kTagDict); dw.write_u32_be(static_cast<uint32_t>(inner.size())); dw.write_bytes(inner.data(), inner.size()); }
                    inner = dw.buf;
                }
                bomb = inner;
            }
            PwDict d;
            bool ok = true;
            try { ok = parse_pw_dict_blob(bomb.data(), bomb.size(), d); } catch (...) { r.fail(0x6E10ULL, "parser threw on a nesting bomb"); }
            FZ_CHECK(r, !ok, 0x6E10ULL, "70-level nesting bomb accepted beyond kMaxParseDepth");
        }
    }
    return r.done();
}

// ============================================================================
// 7. INI loader: hostile files, clamping, save -> load round trip
// ============================================================================
static const char* const kFzIniKeys[] = {
    "enabled", "accel_normal", "accel_layer_color", "accel_grayscale", "accel_copy_mode30", "accel_zoomout", "accel_alpha_only",
    "accel_multiply", "accel_template_modes", "accel_timeline_timer", "playback_timer_ms", "accel_ui_d2d_cache",
    "accel_sqlite_turbo", "sqlite_cache_kb", "sqlite_mmap_mb", "sqlite_tool_sync_normal", "sqlite_tool_wal",
    "sqlite_clip_exclusive", "accel_dyncast_cache", "accel_viewport_bilinear", "accel_gdi_text_cache", "accel_gdi_measure_cache",
    "accel_win32_ui_guards", "accel_descendant_dfs", "accel_parallel_for", "parallel_for_threads", "accel_composite_cache",
    "composite_cache_mb", "composite_cache_lz4", "composite_cache_3d_scrub", "accel_line_alpha_zero", "accel_screen_blit_batch",
    "playback_vsync", "playback_vsync_min_px", "playback_vsync_coalesce_ms", "playback_vsync_guard_ms", "accel_bilinear4_helper",
    "accel_sqlite_winaccess", "sqlite_winaccess_ttl_ms", "accel_invalidate_coalesce", "invalidate_burst_thresh",
    "invalidate_window_ms", "accel_tooltip_storm_guard", "tooltip_max_per_window", "tooltip_burst_limit_100ms",
    "accel_pref_cache", "pref_cache_ttl_ms", "accel_schema_cache", "accel_symbol_id", "accel_find_layer_item",
    "accel_spinlock_ttas", "spinlock_pause_spins", "accel_direct_renderer", "accel_viewport_nearest", "accel_tile_slab_pool",
    "tile_slab_pool_mb", "feature_turbo_prefs_ui", "feature_auto_tool_switch", "auto_tool_switch_mode", "feature_smart_fill",
    "smart_fill_mode", "smart_fill_gap", "smart_fill_use_csp_sliders", "feature_file_history", "history_debounce_ms",
    "history_checkpoint_idle_sec", "history_budget_mb", "history_retention_days", "history_atomic_save", "history_crash_prompt",
    "history_replace_stock_autorecovery", "history_dir", "accel_fast_inflate", "accel_avx2_adler32", "accel_seq_file_io",
    "accel_startup_font_skip", "accel_startup_prefetch", "accel_gl_state_shadow", "accel_gl_readpixels_flush",
    "accel_gl_unpremul_avx2", "accel_3d_macro_tile", "macro_tile_3d_max_dim", "accel_extchunk_cache", "accel_area_resample",
    "accel_ancestor_flag_walk", "accel_bounds_scan_avx2", "accel_uniform_tile_avx2", "accel_ui_tree_visible",
    "accel_alpha_only_to_rgb", "accel_toolopt_coalesce", "features_panel_dock", "features_panel_width",
    "features_panel_open_on_start", "features_panel_vk", "smooth_zoom_rotate", "smooth_zoom_speed", "rotate_from_drag_start",
    "accel_clear_rect_mt", "accel_overlay_pixel_fast", "accel_composite_rect_mt", "accel_fill_rect_mt", "accel_prop_bag_int_fast",
    "accel_copy_rect_mt", "accel_overlay_line_fast", "accel_screen_blit_mt", "startup_title_tag", "hotkey_beep",
    "enable_hotkey_toggle", "profile_vk", "profile_hotspots", "profile_ring_enabled", "profile_auto_write",
    "profile_duration_sec", "profile_ring_interval_ms", "worker_threads", "mt_min_pixels", "enable_stats",
    "stats_flush_interval_sec", "verify_host_sha256", "auto_hot_reload", "feature_playback_scrub", "playback_scrub_mode",
    "playback_scrub_kf_kind", "playback_scrub_trigger", "playback_scrub_quick_switch", "playback_scrub_on_release",
    "playback_scrub_edge", "playback_scrub_px_per_step", "playback_scrub_hud", "playback_scrub_mute_audio",
    "playback_scrub_invert", "feature_redo_recovery", "redo_recovery_action", "redo_recovery_multi_mode",
    "redo_recovery_max_branches", "redo_recovery_max_steps", "redo_recovery_hud", "redo_recovery_panel", "redo_recovery_beep",
    "redo_recovery_hotkey", "exp_brush_draw_turbo", "playback_lmb_action", "playback_lmb_drag_scrub", "playback_alt_click_resume",
    "playback_click_deadzone_px", "playback_rmb_action", "playback_click_hud", "feature_temp_loop", "temp_loop_init_mode",
    "temp_loop_snap_mode", "temp_loop_scrub_mode", "temp_loop_default_radius", "temp_loop_drag_band", "temp_loop_hotkey",
    "playback_scrub_modifier", "refresh_canvas_hotkey", "turbo_toggle_hotkey", "exp_render3d_tile_cache", "exp_fast_clip_save",
    "feature_expanded_actions", "expanded_actions_toast", "feature_timeline_folder_click", "exp_swap_fast_zlib",
    "exp_brush_engine_avx2", "exp_mipmap_avx2", "exp_timeline_ui_turbo", "exp_color_math_avx2", "exp_timeline_cel_cache",
    "exp_viewport_bilinear_scanline", "exp_timeline_layer_sel_parity", "exp_viewport_120fps_pacer",
    "exp_viewport_areabox_scanline", "exp_viewport_fast_blit", "exp_viewport_d3d11_flip", "exp_guide_layer_cache",
    "exp_wt_prox_stale_ms", "exp_smart_fill_retro_unfill", "panel_open_sections_mask", "tool_sounds_enabled",
    "redo_recovery_max_children", "exp_layer_select_popup", "layer_select_popup_pos", "layer_select_popup_cursor_side",
    "layer_select_popup_fade_speed", "exp_command_bar_groups", "cmdbar_group_pill_pos", "cmdbar_group_next_hotkey",
    "cmdbar_group_menu_hotkey", "exp_shift_line_pressure", "shift_line_min_pressure_pct", "shift_line_max_pressure_pct",
    "smart_fill_max_gap_px", "exp_brush_size_lock", "brush_size_lock_hotkey", "exp_vertical_panel_dock",
    "vertical_panel_dock_min_width", "exp_bicubic_resample_avx2", "exp_gpu_bicubic_resample", "gpu_resample_vram_mb",
    "gpu_resample_adapter_idx", "exp_smart_fill_quick_unfill", "smart_fill_unfill_mode", "smart_fill_gap_suggestions",
    "exp_gpu_playback", "gpu_playback_vram_mb", "gpu_playback_first_frame_ms", "gpu_playback_feature_mask",
    "gpu_playback_mat_budget_ms", "gpu_playback_lut_vram_mb", "gpu_playback_memo_share_pct", "exp_gpu_playback_pose3d",
    "gpu_playback_pose3d_vram_pct", "gpu_playback_pose3d_max_poses", "gpu_playback_pose3d_audit_every", "exp_dim_empty_layer_eye",
    "shift_line_angle_snap", "shift_line_snap_mod", "shift_line_snap_deg_x10", "exp_gpu_timeline", "gpu_timeline_vram_mb",
    "gpu_timeline_settle_ms", "gpu_timeline_kind_mask", "gpu_timeline_parity_every", "gpu_timeline_watchdog_ms",
    "gpu_timeline_idle_release_ms", "exp_remember_timeline_view", "exp_fps_render_details", "fps_details_refresh_ms",
    "exp_rotate_double_tap_reset", "rotate_double_tap_radius_px", "rotate_double_tap_window_ms", "exp_double_tap_header_collapse",
    "exp_disable_alt_menu", "smart_fill_freehand_dam", "double_tap_header_collapse_mode",
};

inline bool fz_write_file(const std::wstring& path, const std::string& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    const BOOL ok = bytes.empty() ? TRUE : WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr);
    CloseHandle(h);
    return ok && wr == bytes.size();
}

struct FzCfgPair {
    alignas(16) uint8_t cfg[sizeof(TurboConfig)];
    alignas(16) uint8_t ext[sizeof(TurboConfigExt)];
};

// Named members of TurboConfig / TurboConfigExt (generated from config_and_stats.hpp). Padding and reserved
// headroom are never compared: their bytes are indeterminate copies of stack garbage.
struct FzCfgField { const char* name; size_t off; size_t size; };
static const FzCfgField kFzCfgFields[] = {
    { "TurboConfig.enabled", offsetof(TurboConfig, enabled), sizeof(TurboConfig::enabled) },
    { "TurboConfig.accel_normal", offsetof(TurboConfig, accel_normal), sizeof(TurboConfig::accel_normal) },
    { "TurboConfig.accel_layer_color", offsetof(TurboConfig, accel_layer_color), sizeof(TurboConfig::accel_layer_color) },
    { "TurboConfig.accel_grayscale", offsetof(TurboConfig, accel_grayscale), sizeof(TurboConfig::accel_grayscale) },
    { "TurboConfig.accel_copy_mode30", offsetof(TurboConfig, accel_copy_mode30), sizeof(TurboConfig::accel_copy_mode30) },
    { "TurboConfig.accel_zoomout", offsetof(TurboConfig, accel_zoomout), sizeof(TurboConfig::accel_zoomout) },
    { "TurboConfig.accel_alpha_only", offsetof(TurboConfig, accel_alpha_only), sizeof(TurboConfig::accel_alpha_only) },
    { "TurboConfig.accel_multiply", offsetof(TurboConfig, accel_multiply), sizeof(TurboConfig::accel_multiply) },
    { "TurboConfig.accel_template_modes", offsetof(TurboConfig, accel_template_modes), sizeof(TurboConfig::accel_template_modes) },
    { "TurboConfig.accel_swap_lz4", offsetof(TurboConfig, accel_swap_lz4), sizeof(TurboConfig::accel_swap_lz4) },
    { "TurboConfig.accel_timeline_timer", offsetof(TurboConfig, accel_timeline_timer), sizeof(TurboConfig::accel_timeline_timer) },
    { "TurboConfig.playback_timer_ms", offsetof(TurboConfig, playback_timer_ms), sizeof(TurboConfig::playback_timer_ms) },
    { "TurboConfig.accel_ui_d2d_cache", offsetof(TurboConfig, accel_ui_d2d_cache), sizeof(TurboConfig::accel_ui_d2d_cache) },
    { "TurboConfig.accel_sqlite_turbo", offsetof(TurboConfig, accel_sqlite_turbo), sizeof(TurboConfig::accel_sqlite_turbo) },
    { "TurboConfig.sqlite_cache_kb", offsetof(TurboConfig, sqlite_cache_kb), sizeof(TurboConfig::sqlite_cache_kb) },
    { "TurboConfig.sqlite_mmap_mb", offsetof(TurboConfig, sqlite_mmap_mb), sizeof(TurboConfig::sqlite_mmap_mb) },
    { "TurboConfig.sqlite_tool_sync_normal", offsetof(TurboConfig, sqlite_tool_sync_normal), sizeof(TurboConfig::sqlite_tool_sync_normal) },
    { "TurboConfig.sqlite_tool_wal", offsetof(TurboConfig, sqlite_tool_wal), sizeof(TurboConfig::sqlite_tool_wal) },
    { "TurboConfig.sqlite_clip_exclusive", offsetof(TurboConfig, sqlite_clip_exclusive), sizeof(TurboConfig::sqlite_clip_exclusive) },
    { "TurboConfig.accel_dyncast_cache", offsetof(TurboConfig, accel_dyncast_cache), sizeof(TurboConfig::accel_dyncast_cache) },
    { "TurboConfig.accel_viewport_bilinear", offsetof(TurboConfig, accel_viewport_bilinear), sizeof(TurboConfig::accel_viewport_bilinear) },
    { "TurboConfig.accel_gdi_text_cache", offsetof(TurboConfig, accel_gdi_text_cache), sizeof(TurboConfig::accel_gdi_text_cache) },
    { "TurboConfig.accel_gdi_measure_cache", offsetof(TurboConfig, accel_gdi_measure_cache), sizeof(TurboConfig::accel_gdi_measure_cache) },
    { "TurboConfig.accel_win32_ui_guards", offsetof(TurboConfig, accel_win32_ui_guards), sizeof(TurboConfig::accel_win32_ui_guards) },
    { "TurboConfig.accel_descendant_dfs", offsetof(TurboConfig, accel_descendant_dfs), sizeof(TurboConfig::accel_descendant_dfs) },
    { "TurboConfig.accel_parallel_for", offsetof(TurboConfig, accel_parallel_for), sizeof(TurboConfig::accel_parallel_for) },
    { "TurboConfig.parallel_for_threads", offsetof(TurboConfig, parallel_for_threads), sizeof(TurboConfig::parallel_for_threads) },
    { "TurboConfig.accel_composite_cache", offsetof(TurboConfig, accel_composite_cache), sizeof(TurboConfig::accel_composite_cache) },
    { "TurboConfig.composite_cache_mb", offsetof(TurboConfig, composite_cache_mb), sizeof(TurboConfig::composite_cache_mb) },
    { "TurboConfig.composite_cache_lz4", offsetof(TurboConfig, composite_cache_lz4), sizeof(TurboConfig::composite_cache_lz4) },
    { "TurboConfig.composite_cache_3d_scrub", offsetof(TurboConfig, composite_cache_3d_scrub), sizeof(TurboConfig::composite_cache_3d_scrub) },
    { "TurboConfig.accel_line_alpha_zero", offsetof(TurboConfig, accel_line_alpha_zero), sizeof(TurboConfig::accel_line_alpha_zero) },
    { "TurboConfig.accel_screen_blit_batch", offsetof(TurboConfig, accel_screen_blit_batch), sizeof(TurboConfig::accel_screen_blit_batch) },
    { "TurboConfig.playback_vsync", offsetof(TurboConfig, playback_vsync), sizeof(TurboConfig::playback_vsync) },
    { "TurboConfig.playback_vsync_min_px", offsetof(TurboConfig, playback_vsync_min_px), sizeof(TurboConfig::playback_vsync_min_px) },
    { "TurboConfig.playback_vsync_coalesce_ms", offsetof(TurboConfig, playback_vsync_coalesce_ms), sizeof(TurboConfig::playback_vsync_coalesce_ms) },
    { "TurboConfig.playback_vsync_guard_ms", offsetof(TurboConfig, playback_vsync_guard_ms), sizeof(TurboConfig::playback_vsync_guard_ms) },
    { "TurboConfig.accel_bilinear4_helper", offsetof(TurboConfig, accel_bilinear4_helper), sizeof(TurboConfig::accel_bilinear4_helper) },
    { "TurboConfig.accel_sqlite_winaccess", offsetof(TurboConfig, accel_sqlite_winaccess), sizeof(TurboConfig::accel_sqlite_winaccess) },
    { "TurboConfig.sqlite_winaccess_ttl_ms", offsetof(TurboConfig, sqlite_winaccess_ttl_ms), sizeof(TurboConfig::sqlite_winaccess_ttl_ms) },
    { "TurboConfig.accel_invalidate_coalesce", offsetof(TurboConfig, accel_invalidate_coalesce), sizeof(TurboConfig::accel_invalidate_coalesce) },
    { "TurboConfig.invalidate_burst_thresh", offsetof(TurboConfig, invalidate_burst_thresh), sizeof(TurboConfig::invalidate_burst_thresh) },
    { "TurboConfig.invalidate_window_ms", offsetof(TurboConfig, invalidate_window_ms), sizeof(TurboConfig::invalidate_window_ms) },
    { "TurboConfig.accel_tooltip_storm_guard", offsetof(TurboConfig, accel_tooltip_storm_guard), sizeof(TurboConfig::accel_tooltip_storm_guard) },
    { "TurboConfig.tooltip_max_per_window", offsetof(TurboConfig, tooltip_max_per_window), sizeof(TurboConfig::tooltip_max_per_window) },
    { "TurboConfig.tooltip_burst_limit_100ms", offsetof(TurboConfig, tooltip_burst_limit_100ms), sizeof(TurboConfig::tooltip_burst_limit_100ms) },
    { "TurboConfig.accel_pref_cache", offsetof(TurboConfig, accel_pref_cache), sizeof(TurboConfig::accel_pref_cache) },
    { "TurboConfig.pref_cache_ttl_ms", offsetof(TurboConfig, pref_cache_ttl_ms), sizeof(TurboConfig::pref_cache_ttl_ms) },
    { "TurboConfig.accel_schema_cache", offsetof(TurboConfig, accel_schema_cache), sizeof(TurboConfig::accel_schema_cache) },
    { "TurboConfig.accel_symbol_id", offsetof(TurboConfig, accel_symbol_id), sizeof(TurboConfig::accel_symbol_id) },
    { "TurboConfig.accel_find_layer_item", offsetof(TurboConfig, accel_find_layer_item), sizeof(TurboConfig::accel_find_layer_item) },
    { "TurboConfig.accel_spinlock_ttas", offsetof(TurboConfig, accel_spinlock_ttas), sizeof(TurboConfig::accel_spinlock_ttas) },
    { "TurboConfig.spinlock_pause_spins", offsetof(TurboConfig, spinlock_pause_spins), sizeof(TurboConfig::spinlock_pause_spins) },
    { "TurboConfig.accel_direct_renderer", offsetof(TurboConfig, accel_direct_renderer), sizeof(TurboConfig::accel_direct_renderer) },
    { "TurboConfig.accel_viewport_nearest", offsetof(TurboConfig, accel_viewport_nearest), sizeof(TurboConfig::accel_viewport_nearest) },
    { "TurboConfig.accel_tile_slab_pool", offsetof(TurboConfig, accel_tile_slab_pool), sizeof(TurboConfig::accel_tile_slab_pool) },
    { "TurboConfig.tile_slab_pool_mb", offsetof(TurboConfig, tile_slab_pool_mb), sizeof(TurboConfig::tile_slab_pool_mb) },
    { "TurboConfig.feature_turbo_prefs_ui", offsetof(TurboConfig, feature_turbo_prefs_ui), sizeof(TurboConfig::feature_turbo_prefs_ui) },
    { "TurboConfig.feature_auto_tool_switch", offsetof(TurboConfig, feature_auto_tool_switch), sizeof(TurboConfig::feature_auto_tool_switch) },
    { "TurboConfig.auto_tool_switch_mode", offsetof(TurboConfig, auto_tool_switch_mode), sizeof(TurboConfig::auto_tool_switch_mode) },
    { "TurboConfig.feature_smart_fill", offsetof(TurboConfig, feature_smart_fill), sizeof(TurboConfig::feature_smart_fill) },
    { "TurboConfig.smart_fill_mode", offsetof(TurboConfig, smart_fill_mode), sizeof(TurboConfig::smart_fill_mode) },
    { "TurboConfig.smart_fill_gap", offsetof(TurboConfig, smart_fill_gap), sizeof(TurboConfig::smart_fill_gap) },
    { "TurboConfig.smart_fill_use_csp_sliders", offsetof(TurboConfig, smart_fill_use_csp_sliders), sizeof(TurboConfig::smart_fill_use_csp_sliders) },
    { "TurboConfig.feature_file_history", offsetof(TurboConfig, feature_file_history), sizeof(TurboConfig::feature_file_history) },
    { "TurboConfig.history_debounce_ms", offsetof(TurboConfig, history_debounce_ms), sizeof(TurboConfig::history_debounce_ms) },
    { "TurboConfig.history_checkpoint_idle_sec", offsetof(TurboConfig, history_checkpoint_idle_sec), sizeof(TurboConfig::history_checkpoint_idle_sec) },
    { "TurboConfig.history_budget_mb", offsetof(TurboConfig, history_budget_mb), sizeof(TurboConfig::history_budget_mb) },
    { "TurboConfig.history_retention_days", offsetof(TurboConfig, history_retention_days), sizeof(TurboConfig::history_retention_days) },
    { "TurboConfig.history_atomic_save", offsetof(TurboConfig, history_atomic_save), sizeof(TurboConfig::history_atomic_save) },
    { "TurboConfig.history_crash_prompt", offsetof(TurboConfig, history_crash_prompt), sizeof(TurboConfig::history_crash_prompt) },
    { "TurboConfig.history_replace_stock_autorecovery", offsetof(TurboConfig, history_replace_stock_autorecovery), sizeof(TurboConfig::history_replace_stock_autorecovery) },
    { "TurboConfig.history_dir", offsetof(TurboConfig, history_dir), sizeof(TurboConfig::history_dir) },
    { "TurboConfig.accel_fast_inflate", offsetof(TurboConfig, accel_fast_inflate), sizeof(TurboConfig::accel_fast_inflate) },
    { "TurboConfig.accel_avx2_adler32", offsetof(TurboConfig, accel_avx2_adler32), sizeof(TurboConfig::accel_avx2_adler32) },
    { "TurboConfig.accel_seq_file_io", offsetof(TurboConfig, accel_seq_file_io), sizeof(TurboConfig::accel_seq_file_io) },
    { "TurboConfig.accel_startup_font_skip", offsetof(TurboConfig, accel_startup_font_skip), sizeof(TurboConfig::accel_startup_font_skip) },
    { "TurboConfig.accel_startup_prefetch", offsetof(TurboConfig, accel_startup_prefetch), sizeof(TurboConfig::accel_startup_prefetch) },
    { "TurboConfig.accel_gl_state_shadow", offsetof(TurboConfig, accel_gl_state_shadow), sizeof(TurboConfig::accel_gl_state_shadow) },
    { "TurboConfig.accel_gl_readpixels_flush", offsetof(TurboConfig, accel_gl_readpixels_flush), sizeof(TurboConfig::accel_gl_readpixels_flush) },
    { "TurboConfig.accel_gl_unpremul_avx2", offsetof(TurboConfig, accel_gl_unpremul_avx2), sizeof(TurboConfig::accel_gl_unpremul_avx2) },
    { "TurboConfig.accel_3d_macro_tile", offsetof(TurboConfig, accel_3d_macro_tile), sizeof(TurboConfig::accel_3d_macro_tile) },
    { "TurboConfig.macro_tile_3d_max_dim", offsetof(TurboConfig, macro_tile_3d_max_dim), sizeof(TurboConfig::macro_tile_3d_max_dim) },
    { "TurboConfig.accel_extchunk_cache", offsetof(TurboConfig, accel_extchunk_cache), sizeof(TurboConfig::accel_extchunk_cache) },
    { "TurboConfig.accel_area_resample", offsetof(TurboConfig, accel_area_resample), sizeof(TurboConfig::accel_area_resample) },
    { "TurboConfig.accel_ancestor_flag_walk", offsetof(TurboConfig, accel_ancestor_flag_walk), sizeof(TurboConfig::accel_ancestor_flag_walk) },
    { "TurboConfig.accel_bounds_scan_avx2", offsetof(TurboConfig, accel_bounds_scan_avx2), sizeof(TurboConfig::accel_bounds_scan_avx2) },
    { "TurboConfig.accel_uniform_tile_avx2", offsetof(TurboConfig, accel_uniform_tile_avx2), sizeof(TurboConfig::accel_uniform_tile_avx2) },
    { "TurboConfig.accel_ui_tree_visible", offsetof(TurboConfig, accel_ui_tree_visible), sizeof(TurboConfig::accel_ui_tree_visible) },
    { "TurboConfig.accel_alpha_only_to_rgb", offsetof(TurboConfig, accel_alpha_only_to_rgb), sizeof(TurboConfig::accel_alpha_only_to_rgb) },
    { "TurboConfig.accel_toolopt_coalesce", offsetof(TurboConfig, accel_toolopt_coalesce), sizeof(TurboConfig::accel_toolopt_coalesce) },
    { "TurboConfig.features_panel_dock", offsetof(TurboConfig, features_panel_dock), sizeof(TurboConfig::features_panel_dock) },
    { "TurboConfig.features_panel_width", offsetof(TurboConfig, features_panel_width), sizeof(TurboConfig::features_panel_width) },
    { "TurboConfig.features_panel_open_on_start", offsetof(TurboConfig, features_panel_open_on_start), sizeof(TurboConfig::features_panel_open_on_start) },
    { "TurboConfig.features_panel_vk", offsetof(TurboConfig, features_panel_vk), sizeof(TurboConfig::features_panel_vk) },
    { "TurboConfig.smooth_zoom_rotate", offsetof(TurboConfig, smooth_zoom_rotate), sizeof(TurboConfig::smooth_zoom_rotate) },
    { "TurboConfig.smooth_zoom_speed", offsetof(TurboConfig, smooth_zoom_speed), sizeof(TurboConfig::smooth_zoom_speed) },
    { "TurboConfig.rotate_from_drag_start", offsetof(TurboConfig, rotate_from_drag_start), sizeof(TurboConfig::rotate_from_drag_start) },
    { "TurboConfig.accel_clear_rect_mt", offsetof(TurboConfig, accel_clear_rect_mt), sizeof(TurboConfig::accel_clear_rect_mt) },
    { "TurboConfig.accel_overlay_pixel_fast", offsetof(TurboConfig, accel_overlay_pixel_fast), sizeof(TurboConfig::accel_overlay_pixel_fast) },
    { "TurboConfig.accel_composite_rect_mt", offsetof(TurboConfig, accel_composite_rect_mt), sizeof(TurboConfig::accel_composite_rect_mt) },
    { "TurboConfig.accel_fill_rect_mt", offsetof(TurboConfig, accel_fill_rect_mt), sizeof(TurboConfig::accel_fill_rect_mt) },
    { "TurboConfig.accel_prop_bag_int_fast", offsetof(TurboConfig, accel_prop_bag_int_fast), sizeof(TurboConfig::accel_prop_bag_int_fast) },
    { "TurboConfig.accel_copy_rect_mt", offsetof(TurboConfig, accel_copy_rect_mt), sizeof(TurboConfig::accel_copy_rect_mt) },
    { "TurboConfig.accel_overlay_line_fast", offsetof(TurboConfig, accel_overlay_line_fast), sizeof(TurboConfig::accel_overlay_line_fast) },
    { "TurboConfig.accel_screen_blit_mt", offsetof(TurboConfig, accel_screen_blit_mt), sizeof(TurboConfig::accel_screen_blit_mt) },
    { "TurboConfig.startup_title_tag", offsetof(TurboConfig, startup_title_tag), sizeof(TurboConfig::startup_title_tag) },
    { "TurboConfig.hotkey_beep", offsetof(TurboConfig, hotkey_beep), sizeof(TurboConfig::hotkey_beep) },
    { "TurboConfig.enable_hotkey_toggle", offsetof(TurboConfig, enable_hotkey_toggle), sizeof(TurboConfig::enable_hotkey_toggle) },
    { "TurboConfig.toggle_vk", offsetof(TurboConfig, toggle_vk), sizeof(TurboConfig::toggle_vk) },
    { "TurboConfig.profile_vk", offsetof(TurboConfig, profile_vk), sizeof(TurboConfig::profile_vk) },
    { "TurboConfig.profile_hotspots", offsetof(TurboConfig, profile_hotspots), sizeof(TurboConfig::profile_hotspots) },
    { "TurboConfig.profile_ring_enabled", offsetof(TurboConfig, profile_ring_enabled), sizeof(TurboConfig::profile_ring_enabled) },
    { "TurboConfig.profile_auto_write", offsetof(TurboConfig, profile_auto_write), sizeof(TurboConfig::profile_auto_write) },
    { "TurboConfig.profile_duration_sec", offsetof(TurboConfig, profile_duration_sec), sizeof(TurboConfig::profile_duration_sec) },
    { "TurboConfig.profile_ring_interval_ms", offsetof(TurboConfig, profile_ring_interval_ms), sizeof(TurboConfig::profile_ring_interval_ms) },
    { "TurboConfig.worker_threads", offsetof(TurboConfig, worker_threads), sizeof(TurboConfig::worker_threads) },
    { "TurboConfig.mt_min_pixels", offsetof(TurboConfig, mt_min_pixels), sizeof(TurboConfig::mt_min_pixels) },
    { "TurboConfig.enable_stats", offsetof(TurboConfig, enable_stats), sizeof(TurboConfig::enable_stats) },
    { "TurboConfig.stats_flush_interval_sec", offsetof(TurboConfig, stats_flush_interval_sec), sizeof(TurboConfig::stats_flush_interval_sec) },
    { "TurboConfig.verify_host_sha256", offsetof(TurboConfig, verify_host_sha256), sizeof(TurboConfig::verify_host_sha256) },
    { "TurboConfig.auto_hot_reload", offsetof(TurboConfig, auto_hot_reload), sizeof(TurboConfig::auto_hot_reload) },
    { "TurboConfig.exp_panning_folder_cache", offsetof(TurboConfig, exp_panning_folder_cache), sizeof(TurboConfig::exp_panning_folder_cache) },
    { "TurboConfig.exp_mark_rect_dirty_fast", offsetof(TurboConfig, exp_mark_rect_dirty_fast), sizeof(TurboConfig::exp_mark_rect_dirty_fast) },
    { "TurboConfig.feature_playback_scrub", offsetof(TurboConfig, feature_playback_scrub), sizeof(TurboConfig::feature_playback_scrub) },
    { "TurboConfig.playback_scrub_mode", offsetof(TurboConfig, playback_scrub_mode), sizeof(TurboConfig::playback_scrub_mode) },
    { "TurboConfig.playback_scrub_kf_kind", offsetof(TurboConfig, playback_scrub_kf_kind), sizeof(TurboConfig::playback_scrub_kf_kind) },
    { "TurboConfig.playback_scrub_trigger", offsetof(TurboConfig, playback_scrub_trigger), sizeof(TurboConfig::playback_scrub_trigger) },
    { "TurboConfig.playback_scrub_quick_switch", offsetof(TurboConfig, playback_scrub_quick_switch), sizeof(TurboConfig::playback_scrub_quick_switch) },
    { "TurboConfig.playback_scrub_on_release", offsetof(TurboConfig, playback_scrub_on_release), sizeof(TurboConfig::playback_scrub_on_release) },
    { "TurboConfig.playback_scrub_edge", offsetof(TurboConfig, playback_scrub_edge), sizeof(TurboConfig::playback_scrub_edge) },
    { "TurboConfig.playback_scrub_px_per_step", offsetof(TurboConfig, playback_scrub_px_per_step), sizeof(TurboConfig::playback_scrub_px_per_step) },
    { "TurboConfig.playback_scrub_hud", offsetof(TurboConfig, playback_scrub_hud), sizeof(TurboConfig::playback_scrub_hud) },
    { "TurboConfig.playback_scrub_mute_audio", offsetof(TurboConfig, playback_scrub_mute_audio), sizeof(TurboConfig::playback_scrub_mute_audio) },
    { "TurboConfig.playback_scrub_invert", offsetof(TurboConfig, playback_scrub_invert), sizeof(TurboConfig::playback_scrub_invert) },
    { "TurboConfigExt.magic", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, magic), sizeof(TurboConfigExt::magic) },
    { "TurboConfigExt.struct_size", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, struct_size), sizeof(TurboConfigExt::struct_size) },
    { "TurboConfigExt.feature_redo_recovery", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, feature_redo_recovery), sizeof(TurboConfigExt::feature_redo_recovery) },
    { "TurboConfigExt.redo_recovery_action", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_action), sizeof(TurboConfigExt::redo_recovery_action) },
    { "TurboConfigExt.redo_recovery_multi_mode", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_multi_mode), sizeof(TurboConfigExt::redo_recovery_multi_mode) },
    { "TurboConfigExt.redo_recovery_max_branches", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_max_branches), sizeof(TurboConfigExt::redo_recovery_max_branches) },
    { "TurboConfigExt.redo_recovery_max_steps", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_max_steps), sizeof(TurboConfigExt::redo_recovery_max_steps) },
    { "TurboConfigExt.redo_recovery_hud", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_hud), sizeof(TurboConfigExt::redo_recovery_hud) },
    { "TurboConfigExt.redo_recovery_panel", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_panel), sizeof(TurboConfigExt::redo_recovery_panel) },
    { "TurboConfigExt.redo_recovery_beep", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_beep), sizeof(TurboConfigExt::redo_recovery_beep) },
    { "TurboConfigExt.redo_recovery_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_hotkey), sizeof(TurboConfigExt::redo_recovery_hotkey) },
    { "TurboConfigExt.exp_brush_draw_turbo", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_brush_draw_turbo), sizeof(TurboConfigExt::exp_brush_draw_turbo) },
    { "TurboConfigExt.playback_lmb_action", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_lmb_action), sizeof(TurboConfigExt::playback_lmb_action) },
    { "TurboConfigExt.playback_lmb_drag_scrub", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_lmb_drag_scrub), sizeof(TurboConfigExt::playback_lmb_drag_scrub) },
    { "TurboConfigExt.playback_alt_click_resume", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_alt_click_resume), sizeof(TurboConfigExt::playback_alt_click_resume) },
    { "TurboConfigExt.playback_click_deadzone_px", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_click_deadzone_px), sizeof(TurboConfigExt::playback_click_deadzone_px) },
    { "TurboConfigExt.playback_rmb_action", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_rmb_action), sizeof(TurboConfigExt::playback_rmb_action) },
    { "TurboConfigExt.playback_click_hud", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_click_hud), sizeof(TurboConfigExt::playback_click_hud) },
    { "TurboConfigExt.feature_temp_loop", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, feature_temp_loop), sizeof(TurboConfigExt::feature_temp_loop) },
    { "TurboConfigExt.temp_loop_btn_loc", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_btn_loc), sizeof(TurboConfigExt::temp_loop_btn_loc) },
    { "TurboConfigExt.temp_loop_init_mode", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_init_mode), sizeof(TurboConfigExt::temp_loop_init_mode) },
    { "TurboConfigExt.temp_loop_snap_mode", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_snap_mode), sizeof(TurboConfigExt::temp_loop_snap_mode) },
    { "TurboConfigExt.temp_loop_scrub_mode", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_scrub_mode), sizeof(TurboConfigExt::temp_loop_scrub_mode) },
    { "TurboConfigExt.temp_loop_default_radius", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_default_radius), sizeof(TurboConfigExt::temp_loop_default_radius) },
    { "TurboConfigExt.temp_loop_drag_band", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_drag_band), sizeof(TurboConfigExt::temp_loop_drag_band) },
    { "TurboConfigExt.temp_loop_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, temp_loop_hotkey), sizeof(TurboConfigExt::temp_loop_hotkey) },
    { "TurboConfigExt.playback_scrub_modifier", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, playback_scrub_modifier), sizeof(TurboConfigExt::playback_scrub_modifier) },
    { "TurboConfigExt.refresh_canvas_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, refresh_canvas_hotkey), sizeof(TurboConfigExt::refresh_canvas_hotkey) },
    { "TurboConfigExt.turbo_toggle_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, turbo_toggle_hotkey), sizeof(TurboConfigExt::turbo_toggle_hotkey) },
    { "TurboConfigExt.exp_render3d_tile_cache", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_render3d_tile_cache), sizeof(TurboConfigExt::exp_render3d_tile_cache) },
    { "TurboConfigExt.exp_fast_clip_save", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_fast_clip_save), sizeof(TurboConfigExt::exp_fast_clip_save) },
    { "TurboConfigExt.exp_fast_folder_paste", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_fast_folder_paste), sizeof(TurboConfigExt::exp_fast_folder_paste) },
    { "TurboConfigExt.feature_expanded_actions", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, feature_expanded_actions), sizeof(TurboConfigExt::feature_expanded_actions) },
    { "TurboConfigExt.expanded_actions_toast", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, expanded_actions_toast), sizeof(TurboConfigExt::expanded_actions_toast) },
    { "TurboConfigExt.feature_timeline_folder_click", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, feature_timeline_folder_click), sizeof(TurboConfigExt::feature_timeline_folder_click) },
    { "TurboConfigExt.exp_swap_fast_zlib", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_swap_fast_zlib), sizeof(TurboConfigExt::exp_swap_fast_zlib) },
    { "TurboConfigExt.exp_brush_engine_avx2", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_brush_engine_avx2), sizeof(TurboConfigExt::exp_brush_engine_avx2) },
    { "TurboConfigExt.exp_mipmap_avx2", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_mipmap_avx2), sizeof(TurboConfigExt::exp_mipmap_avx2) },
    { "TurboConfigExt.exp_timeline_ui_turbo", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_timeline_ui_turbo), sizeof(TurboConfigExt::exp_timeline_ui_turbo) },
    { "TurboConfigExt.exp_color_math_avx2", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_color_math_avx2), sizeof(TurboConfigExt::exp_color_math_avx2) },
    { "TurboConfigExt.exp_timeline_cel_cache", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_timeline_cel_cache), sizeof(TurboConfigExt::exp_timeline_cel_cache) },
    { "TurboConfigExt.exp_viewport_bilinear_scanline", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_viewport_bilinear_scanline), sizeof(TurboConfigExt::exp_viewport_bilinear_scanline) },
    { "TurboConfigExt.exp_timeline_layer_sel_parity", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_timeline_layer_sel_parity), sizeof(TurboConfigExt::exp_timeline_layer_sel_parity) },
    { "TurboConfigExt.exp_viewport_120fps_pacer", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_viewport_120fps_pacer), sizeof(TurboConfigExt::exp_viewport_120fps_pacer) },
    { "TurboConfigExt.exp_viewport_areabox_scanline", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_viewport_areabox_scanline), sizeof(TurboConfigExt::exp_viewport_areabox_scanline) },
    { "TurboConfigExt.exp_viewport_fast_blit", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_viewport_fast_blit), sizeof(TurboConfigExt::exp_viewport_fast_blit) },
    { "TurboConfigExt.exp_viewport_d3d11_flip", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_viewport_d3d11_flip), sizeof(TurboConfigExt::exp_viewport_d3d11_flip) },
    { "TurboConfigExt.exp_guide_layer_cache", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_guide_layer_cache), sizeof(TurboConfigExt::exp_guide_layer_cache) },
    { "TurboConfigExt.exp_wt_prox_stale_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_wt_prox_stale_ms), sizeof(TurboConfigExt::exp_wt_prox_stale_ms) },
    { "TurboConfigExt.exp_smart_fill_retro_unfill", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_smart_fill_retro_unfill), sizeof(TurboConfigExt::exp_smart_fill_retro_unfill) },
    { "TurboConfigExt.panel_open_sections_mask", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, panel_open_sections_mask), sizeof(TurboConfigExt::panel_open_sections_mask) },
    { "TurboConfigExt.tool_sounds_enabled", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, tool_sounds_enabled), sizeof(TurboConfigExt::tool_sounds_enabled) },
    { "TurboConfigExt.redo_recovery_max_children", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, redo_recovery_max_children), sizeof(TurboConfigExt::redo_recovery_max_children) },
    { "TurboConfigExt.exp_layer_select_popup", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_layer_select_popup), sizeof(TurboConfigExt::exp_layer_select_popup) },
    { "TurboConfigExt.layer_select_popup_pos", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, layer_select_popup_pos), sizeof(TurboConfigExt::layer_select_popup_pos) },
    { "TurboConfigExt.exp_command_bar_groups", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_command_bar_groups), sizeof(TurboConfigExt::exp_command_bar_groups) },
    { "TurboConfigExt.cmdbar_group_pill_pos", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, cmdbar_group_pill_pos), sizeof(TurboConfigExt::cmdbar_group_pill_pos) },
    { "TurboConfigExt.cmdbar_group_next_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, cmdbar_group_next_hotkey), sizeof(TurboConfigExt::cmdbar_group_next_hotkey) },
    { "TurboConfigExt.cmdbar_group_menu_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, cmdbar_group_menu_hotkey), sizeof(TurboConfigExt::cmdbar_group_menu_hotkey) },
    { "TurboConfigExt.exp_shift_line_pressure", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_shift_line_pressure), sizeof(TurboConfigExt::exp_shift_line_pressure) },
    { "TurboConfigExt.exp_brush_size_lock", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_brush_size_lock), sizeof(TurboConfigExt::exp_brush_size_lock) },
    { "TurboConfigExt.brush_size_lock_hotkey", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, brush_size_lock_hotkey), sizeof(TurboConfigExt::brush_size_lock_hotkey) },
    { "TurboConfigExt.exp_vertical_panel_dock", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_vertical_panel_dock), sizeof(TurboConfigExt::exp_vertical_panel_dock) },
    { "TurboConfigExt.vertical_panel_dock_min_width", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, vertical_panel_dock_min_width), sizeof(TurboConfigExt::vertical_panel_dock_min_width) },
    { "TurboConfigExt.layer_select_popup_cursor_side", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, layer_select_popup_cursor_side), sizeof(TurboConfigExt::layer_select_popup_cursor_side) },
    { "TurboConfigExt.layer_select_popup_fade_speed", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, layer_select_popup_fade_speed), sizeof(TurboConfigExt::layer_select_popup_fade_speed) },
    { "TurboConfigExt.shift_line_min_pressure_pct", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, shift_line_min_pressure_pct), sizeof(TurboConfigExt::shift_line_min_pressure_pct) },
    { "TurboConfigExt.shift_line_max_pressure_pct", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, shift_line_max_pressure_pct), sizeof(TurboConfigExt::shift_line_max_pressure_pct) },
    { "TurboConfigExt.smart_fill_max_gap_px", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, smart_fill_max_gap_px), sizeof(TurboConfigExt::smart_fill_max_gap_px) },
    { "TurboConfigExt.exp_bicubic_resample_avx2", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_bicubic_resample_avx2), sizeof(TurboConfigExt::exp_bicubic_resample_avx2) },
    { "TurboConfigExt.exp_gpu_bicubic_resample", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_gpu_bicubic_resample), sizeof(TurboConfigExt::exp_gpu_bicubic_resample) },
    { "TurboConfigExt.gpu_resample_vram_mb", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_resample_vram_mb), sizeof(TurboConfigExt::gpu_resample_vram_mb) },
    { "TurboConfigExt.gpu_resample_adapter_idx", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_resample_adapter_idx), sizeof(TurboConfigExt::gpu_resample_adapter_idx) },
    { "TurboConfigExt.exp_smart_fill_quick_unfill", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_smart_fill_quick_unfill), sizeof(TurboConfigExt::exp_smart_fill_quick_unfill) },
    { "TurboConfigExt.smart_fill_unfill_mode", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, smart_fill_unfill_mode), sizeof(TurboConfigExt::smart_fill_unfill_mode) },
    { "TurboConfigExt.smart_fill_gap_suggestions", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, smart_fill_gap_suggestions), sizeof(TurboConfigExt::smart_fill_gap_suggestions) },
    { "TurboConfigExt.exp_gpu_playback", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_gpu_playback), sizeof(TurboConfigExt::exp_gpu_playback) },
    { "TurboConfigExt.gpu_playback_vram_mb", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_vram_mb), sizeof(TurboConfigExt::gpu_playback_vram_mb) },
    { "TurboConfigExt.gpu_playback_first_frame_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_first_frame_ms), sizeof(TurboConfigExt::gpu_playback_first_frame_ms) },
    { "TurboConfigExt.gpu_playback_feature_mask", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_feature_mask), sizeof(TurboConfigExt::gpu_playback_feature_mask) },
    { "TurboConfigExt.gpu_playback_mat_budget_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_mat_budget_ms), sizeof(TurboConfigExt::gpu_playback_mat_budget_ms) },
    { "TurboConfigExt.gpu_playback_lut_vram_mb", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_lut_vram_mb), sizeof(TurboConfigExt::gpu_playback_lut_vram_mb) },
    { "TurboConfigExt.exp_dim_empty_layer_eye", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_dim_empty_layer_eye), sizeof(TurboConfigExt::exp_dim_empty_layer_eye) },
    { "TurboConfigExt.shift_line_angle_snap", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, shift_line_angle_snap), sizeof(TurboConfigExt::shift_line_angle_snap) },
    { "TurboConfigExt.shift_line_snap_mod", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, shift_line_snap_mod), sizeof(TurboConfigExt::shift_line_snap_mod) },
    { "TurboConfigExt.shift_line_snap_deg_x10", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, shift_line_snap_deg_x10), sizeof(TurboConfigExt::shift_line_snap_deg_x10) },
    { "TurboConfigExt.exp_gpu_timeline", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_gpu_timeline), sizeof(TurboConfigExt::exp_gpu_timeline) },
    { "TurboConfigExt.gpu_timeline_vram_mb", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_timeline_vram_mb), sizeof(TurboConfigExt::gpu_timeline_vram_mb) },
    { "TurboConfigExt.gpu_timeline_settle_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_timeline_settle_ms), sizeof(TurboConfigExt::gpu_timeline_settle_ms) },
    { "TurboConfigExt.gpu_timeline_kind_mask", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_timeline_kind_mask), sizeof(TurboConfigExt::gpu_timeline_kind_mask) },
    { "TurboConfigExt.gpu_timeline_parity_every", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_timeline_parity_every), sizeof(TurboConfigExt::gpu_timeline_parity_every) },
    { "TurboConfigExt.gpu_timeline_watchdog_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_timeline_watchdog_ms), sizeof(TurboConfigExt::gpu_timeline_watchdog_ms) },
    { "TurboConfigExt.gpu_timeline_idle_release_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_timeline_idle_release_ms), sizeof(TurboConfigExt::gpu_timeline_idle_release_ms) },
    { "TurboConfigExt.exp_remember_timeline_view", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_remember_timeline_view), sizeof(TurboConfigExt::exp_remember_timeline_view) },
    { "TurboConfigExt.exp_fps_render_details", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_fps_render_details), sizeof(TurboConfigExt::exp_fps_render_details) },
    { "TurboConfigExt.fps_details_refresh_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, fps_details_refresh_ms), sizeof(TurboConfigExt::fps_details_refresh_ms) },
    { "TurboConfigExt.exp_rotate_double_tap_reset", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_rotate_double_tap_reset), sizeof(TurboConfigExt::exp_rotate_double_tap_reset) },
    { "TurboConfigExt.rotate_double_tap_radius_px", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, rotate_double_tap_radius_px), sizeof(TurboConfigExt::rotate_double_tap_radius_px) },
    { "TurboConfigExt.rotate_double_tap_window_ms", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, rotate_double_tap_window_ms), sizeof(TurboConfigExt::rotate_double_tap_window_ms) },
    { "TurboConfigExt.exp_double_tap_header_collapse", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_double_tap_header_collapse), sizeof(TurboConfigExt::exp_double_tap_header_collapse) },
    { "TurboConfigExt.gpu_playback_memo_share_pct", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_memo_share_pct), sizeof(TurboConfigExt::gpu_playback_memo_share_pct) },
    { "TurboConfigExt.exp_gpu_playback_pose3d", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_gpu_playback_pose3d), sizeof(TurboConfigExt::exp_gpu_playback_pose3d) },
    { "TurboConfigExt.gpu_playback_pose3d_vram_pct", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_pose3d_vram_pct), sizeof(TurboConfigExt::gpu_playback_pose3d_vram_pct) },
    { "TurboConfigExt.gpu_playback_pose3d_max_poses", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_pose3d_max_poses), sizeof(TurboConfigExt::gpu_playback_pose3d_max_poses) },
    { "TurboConfigExt.gpu_playback_pose3d_audit_every", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, gpu_playback_pose3d_audit_every), sizeof(TurboConfigExt::gpu_playback_pose3d_audit_every) },
    { "TurboConfigExt.exp_disable_alt_menu", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, exp_disable_alt_menu), sizeof(TurboConfigExt::exp_disable_alt_menu) },
    { "TurboConfigExt.smart_fill_freehand_dam", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, smart_fill_freehand_dam), sizeof(TurboConfigExt::smart_fill_freehand_dam) },
    { "TurboConfigExt.double_tap_header_collapse_mode", offsetof(FzCfgPair, ext) + offsetof(TurboConfigExt, double_tap_header_collapse_mode), sizeof(TurboConfigExt::double_tap_header_collapse_mode) },
};

inline bool& fz_ini_flush() { static bool v = [] { char b[8]{}; size_t n = 0; getenv_s(&n, b, sizeof(b), "FZ_INI_FLUSH"); return n != 0; }(); return v; }

__declspec(noinline) inline void fz_scribble_stack(uint8_t v) {
    volatile uint8_t buf[96 * 1024];
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = v;
}

__declspec(noinline) inline FzCfgPair fz_load_pair(const std::wstring& path, uint8_t scribble) {
    fz_scribble_stack(scribble);
    if (fz_ini_flush()) WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());   // drop the profile cache
    FzCfgPair p{};
    std::memset(&p, scribble, sizeof(p));
    const TurboConfig c = load_config(path.c_str());
    const TurboConfigExt e = load_config_ext(path.c_str());
    std::memcpy(p.cfg, &c, sizeof(c));
    std::memcpy(p.ext, &e, sizeof(e));
    return p;
}

inline int fz_ini(uint64_t master, uint32_t mult) {
    Rep r("INI loader: hostile files / clamping / save->load round trip");
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    wchar_t sub[64]{};
    std::swprintf(sub, 64, L"csp_turbo_fuzz_%lu", GetCurrentProcessId());
    const std::wstring dir = std::wstring(tmp) + sub;
    CreateDirectoryW(dir.c_str(), nullptr);
    const std::wstring path = dir + L"\\fuzz.ini";
    const std::wstring path2 = dir + L"\\fuzz_rt.ini";

    // compare only named members (padding / reserved headroom bytes are indeterminate)
    fz_write_file(path, "");
    const FzCfgPair b0 = fz_load_pair(path, 0xAAu);
    const uint8_t* p0 = reinterpret_cast<const uint8_t*>(&b0);
    std::vector<uint8_t> mask(sizeof(FzCfgPair), 0u);
    size_t named = 0;
    for (const FzCfgField& f : kFzCfgFields) for (size_t i = 0; i < f.size; ++i) { mask[f.off + i] = 1u; ++named; }
    const size_t pad = sizeof(FzCfgPair) - named;
    auto field_at = [&](size_t off) -> const char* {
        for (const FzCfgField& f : kFzCfgFields) if (off >= f.off && off < f.off + f.size) return f.name;
        return "?";
    };
    auto diff = [&](const FzCfgPair& a, const FzCfgPair& b, size_t* first = nullptr) {
        const uint8_t* x = reinterpret_cast<const uint8_t*>(&a);
        const uint8_t* y = reinterpret_cast<const uint8_t*>(&b);
        size_t n = 0;
        for (size_t i = 0; i < sizeof(FzCfgPair); ++i) if (mask[i] && x[i] != y[i]) { if (!n && first) *first = i; ++n; }
        return n;
    };
    const size_t nkeys = sizeof(kFzIniKeys) / sizeof(kFzIniKeys[0]);

    // round trip helper: save(load(x)) back INTO a copy of x (as the panel / Stock Mode save does: keys the saver
    // does not manage keep their file lines), then load again: every named member must be identical.
    auto round_trip = [&](const FzCfgPair& a, uint64_t seed, const char* what) {
        DeleteFileW(path2.c_str());
        CopyFileW(path.c_str(), path2.c_str(), FALSE);
        TurboConfig c; TurboConfigExt e;
        std::memcpy(&c, a.cfg, sizeof(c));
        std::memcpy(&e, a.ext, sizeof(e));
        save_config_to_ini(c, path2.c_str(), &e);
        const FzCfgPair b = fz_load_pair(path2, 0xAAu);
        size_t first = 0;
        const size_t nd = diff(a, b, &first);
        if (nd) {
            std::string fields;
            int listed = 0;
            const uint8_t* x = reinterpret_cast<const uint8_t*>(&a);
            const uint8_t* y = reinterpret_cast<const uint8_t*>(&b);
            for (const FzCfgField& f : kFzCfgFields) {
                if (std::memcmp(x + f.off, y + f.off, f.size) == 0) continue;
                if (++listed > 6) { fields += " ..."; break; }
                uint64_t va = 0, vb = 0;
                std::memcpy(&va, x + f.off, std::min<size_t>(f.size, 8u));
                std::memcpy(&vb, y + f.off, std::min<size_t>(f.size, 8u));
                char one[160];
                std::snprintf(one, sizeof(one), " %s %llu->%llu", f.name, static_cast<unsigned long long>(va), static_cast<unsigned long long>(vb));
                fields += one;
            }
            r.fail(seed, "%s: save->load round trip changed %zu bytes:%s", what, nd, fields.c_str());
        }
        // and a second save of the reloaded config is byte-stable on disk
        save_config_to_ini(c, path2.c_str(), &e);
        const FzCfgPair b2 = fz_load_pair(path2, 0x55u);
        FZ_CHECK(r, diff(b, b2) == 0u, seed, "%s: second save changed the loaded config", what);
    };

    round_trip(b0, 0x7000ULL, "defaults");

    // ---- 7a. every key set to the same hostile value at once ----
    const char* hostile_vals[] = { "999999999999999", "-2147483648", "2147483647", "-1", "4294967295", "0", "0x7FFFFFFF", "abc", "",
                                   "   12   ", "12abc", "1e9", "+5", "--5", "0xFFFFFFFF", "18446744073709551616", "\t-0" };
    for (size_t vi = 0; vi < sizeof(hostile_vals) / sizeof(hostile_vals[0]); vi += (mult > 1u) ? 1u : 3u) {   // fast pass: every 3rd value
        std::string ini = "[csp_turbo]\r\n";
        for (size_t k = 0; k < nkeys; ++k) { ini += kFzIniKeys[k]; ini += "="; ini += hostile_vals[vi]; ini += "\r\n"; }
        fz_write_file(path, ini);
        const FzCfgPair a = fz_load_pair(path, 0xAAu);
        const FzCfgPair a2 = fz_load_pair(path, 0x55u);
        { size_t fi = 0; FZ_CHECK(r, diff(a, a2, &fi) == 0u, 0x7100ULL + vi, "all keys = '%s': two loads disagree in %s (uninitialized member)", hostile_vals[vi], field_at(fi)); }
        char what[96];
        std::snprintf(what, sizeof(what), "all keys = '%s'", hostile_vals[vi]);
        round_trip(a, 0x7100ULL + vi, what);
    }

    // ---- 7b. per-key sweep: which numeric settings pass hostile values through unclamped ----
    if (mult > 1u) {
        int unclamped = 0;
        for (size_t k = 0; k < nkeys; ++k) {
            const std::string key = kFzIniKeys[k];
            int raw_hits = 0;
            std::string worst;
            for (const char* hv : { "-1", "2147483647", "-2147483648", "999999999" }) {
                std::string ini = "[csp_turbo]\r\n" + key + "=" + hv + "\r\n";
                fz_write_file(path, ini);
                const FzCfgPair a = fz_load_pair(path, 0xAAu);
                const uint8_t* x = reinterpret_cast<const uint8_t*>(&a);
                const uint32_t want = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", std::wstring(key.begin(), key.end()).c_str(), 0, path.c_str()));
                if (want <= 1u) continue;
                for (size_t i = 0; i + 4u <= sizeof(FzCfgPair); i += 4u) {
                    if (!mask[i]) continue;
                    uint32_t v = 0u, v0 = 0u;
                    std::memcpy(&v, x + i, 4u);
                    std::memcpy(&v0, p0 + i, 4u);
                    if (v == want && v != v0) { ++raw_hits; worst = hv; break; }
                }
            }
            if (raw_hits > 0) {
                ++unclamped;
                r.note("key '%s' stores hostile value '%s' unclamped", key.c_str(), worst.c_str());
            }
        }
        r.note("%d of %zu INI keys pass at least one hostile numeric value through unclamped", unclamped, nkeys);
    }

    // ---- 7c. random hostile files ----
    const uint32_t nfiles = (mult > 1u) ? 40u * mult : 12u;   // the profile API reparses the file per key: keep the fast pass ~1 s
    for (uint32_t i = 0; i < nfiles; ++i) {
        const uint64_t seed = fz_seed(master, 0x72, i);
        SplitMix64 g(seed);
        std::string ini;
        const bool lf = g.coin(30);
        const char* nl = lf ? "\n" : "\r\n";
        if (g.coin(15)) ini += "\xEF\xBB\xBF";
        if (g.coin(85)) { ini += "[csp_turbo]"; ini += nl; }
        const uint32_t lines = g.below(120u);
        for (uint32_t l = 0; l < lines; ++l) {
            const uint32_t k = g.below(100u);
            if (k < 70u) {
                ini += kFzIniKeys[g.below(static_cast<uint32_t>(nkeys))];
                if (g.coin(95)) ini += "=";
                ini += g.coin(70) ? hostile_vals[g.below(static_cast<uint32_t>(sizeof(hostile_vals) / sizeof(hostile_vals[0])))] : std::to_string(static_cast<int64_t>(g.next()));
            } else if (k < 75u) {
                ini += std::string(10240u, 'A');
            } else if (k < 80u) {
                ini += "enabled=1"; ini.push_back('\0'); ini += "garbage";
            } else if (k < 85u) {
                ini += "[other_section]";
            } else if (k < 90u) {
                ini += "; comment = 5";
            } else {
                for (uint32_t q = 0; q < g.below(40u); ++q) ini.push_back(static_cast<char>(g.range(1, 255)));
            }
            ini += nl;
        }
        fz_write_file(path, ini);
        if (ini.find('\0') != std::string::npos) {
            const FzCfgPair z = fz_load_pair(path, 0xAAu);
            TurboConfig zc; TurboConfigExt ze;
            std::memcpy(&zc, z.cfg, sizeof(zc));
            std::memcpy(&ze, z.ext, sizeof(ze));
            save_config_to_ini(zc, path.c_str(), &ze);   // first save repairs the NUL-poisoned file
        }
        const FzCfgPair a = fz_load_pair(path, 0xAAu);
        const FzCfgPair a2 = fz_load_pair(path, 0x55u);
        { size_t fi = 0; FZ_CHECK(r, diff(a, a2, &fi) == 0u, seed, "hostile file: two loads disagree in %s (uninitialized member)", field_at(fi)); }
        round_trip(a, seed, "hostile file");
        if (seed == fz_trace_seed()) {   // keep both files for inspection
            CopyFileW(path.c_str(), (dir + L"_trace_src.ini").c_str(), FALSE);
            CopyFileW(path2.c_str(), (dir + L"_trace_saved.ini").c_str(), FALSE);
            std::wprintf(L"    [TRACE] kept %ls_trace_src.ini / _trace_saved.ini\n", dir.c_str());
        }
    }

    // ---- 7d. targeted: non-ASCII history_dir and UTF-8 BOM files ----
    {
        DeleteFileW(path2.c_str());
        TurboConfig c; TurboConfigExt e;
        std::memcpy(&c, b0.cfg, sizeof(c));
        std::memcpy(&e, b0.ext, sizeof(e));
        const wchar_t* jp = L"C:\\Temp\\\x5C65\x6B74\\\x00E9t\x00E9";
        wcsncpy_s(c.history_dir, jp, _TRUNCATE);
        save_config_to_ini(c, path2.c_str(), &e);
        const TurboConfig back = load_config(path2.c_str());
        FZ_CHECK(r, std::wcscmp(back.history_dir, c.history_dir) == 0, 0x7D01ULL,
                 "non-ASCII history_dir does not survive save->load (saved as UTF-8, read back through the ANSI code page)");
    }
    {
        const std::string bom_ini = std::string("\xEF\xBB\xBF") + "[csp_turbo]\r\nenabled=0\r\nplayback_timer_ms=7\r\n";
        fz_write_file(path, bom_ini);
        const TurboConfig before = load_config(path.c_str());
        TurboConfig c = before;
        c.enabled = !before.enabled;
        c.playback_timer_ms = (before.playback_timer_ms == 3u) ? 4u : 3u;
        TurboConfigExt e = load_config_ext(path.c_str());
        save_config_to_ini(c, path.c_str(), &e);
        const TurboConfig after = load_config(path.c_str());
        FZ_CHECK(r, after.enabled == c.enabled && after.playback_timer_ms == c.playback_timer_ms, 0x7D02ULL,
                 "UTF-8 BOM ini: saved settings do not persist (enabled %d->%d want %d, timer %u->%u want %u)", before.enabled, after.enabled,
                 c.enabled, before.playback_timer_ms, after.playback_timer_ms, c.playback_timer_ms);
    }
    {
        // Recorded fuzz case (seed 0x343658C0B469274E): one NUL byte at this alignment makes the profile API sniff the
        // whole BOM-less file as UTF-16, so EVERY key (here playback_timer_ms=7) silently reads as its default.
        std::string tail_ini = "[csp_turbo]\nprofile_ring_interval_ms=-5153940753862777074\nexp_fps_render_details=12abc\n"
                               "auto_hot_reload=-8096807025741241829\naccel_avx2_adler32=-2147483648\n"
                               "gpu_playback_mat_budget_ms=-7024682227767867701\nenabled=12abc\nlayer_select_popup_pos=+5\n"
                               "exp_viewport_d3d11_flip=8368578767069927828\nplayback_timer_ms=7\nzz_unmanaged=1";
        tail_ini.push_back('\0');
        tail_ini += "garbage\nsmooth_zoom_speed=--5\n";
        fz_write_file(path, tail_ini);
        const TurboConfig before = load_config(path.c_str());
        FZ_CHECK(r, before.playback_timer_ms == 7u, 0x7D03ULL,
                 "one NUL byte made the whole ini read as defaults (playback_timer_ms read %u, file says 7)", before.playback_timer_ms);
        TurboConfig c = before;
        c.playback_timer_ms = 3u;
        TurboConfigExt e = load_config_ext(path.c_str());
        save_config_to_ini(c, path.c_str(), &e);
        const TurboConfig after = load_config(path.c_str());
        FZ_CHECK(r, after.playback_timer_ms == 3u, 0x7D03ULL,
                 "NUL-tailed ini: saved settings never read back (playback_timer_ms saved 3, read %u): settings silently stuck at defaults",
                 after.playback_timer_ms);
    }
    DeleteFileW(path.c_str());
    DeleteFileW(path2.c_str());
    std::wstring tmpf = path2 + L".tmp";
    DeleteFileW(tmpf.c_str());
    tmpf = path + L".tmp";
    DeleteFileW(tmpf.c_str());
    RemoveDirectoryW(dir.c_str());
    std::printf("  [INFO] FUZZ INI: %zu keys, %zu named config bytes compared, %zu padding / reserved bytes skipped\n", nkeys, named, pad);
    return r.done();
}

// ============================================================================
// 8. E51v4 ShardedCompositeLRU
// ============================================================================
inline CachedCompositeTile fz_tile(size_t cap) {
    CachedCompositeTile t{};
    t.w = 256; t.h = 256; t.rgb_bpp = 4; t.alpha_bpp = 1; t.alpha_kind = 2;
    t.rgb.reserve(cap);
    t.rgb.resize(std::min<size_t>(cap, 16u));
    return t;
}

inline int fz_lru(uint64_t master, uint32_t mult) {
    Rep r("E51v4 ShardedCompositeLRU accounting (shrink / grow / trim / threads)");
    auto verify = [&](ShardedCompositeLRU& lru, const std::vector<CompositeKey128>& keys, uint64_t seed, const char* when) {
        size_t bytes = 0, entries = 0;
        for (const auto& k : keys) {
            if (!lru.contains_key(k)) continue;
            ++entries;
            lru.with_cached(k, [&](const CachedCompositeTile& t) { bytes += t.mem_bytes(); return true; });
        }
        FZ_CHECK(r, lru.total_entries() == entries, seed, "%s: total_entries %zu but %zu keys present", when, lru.total_entries(), entries);
        FZ_CHECK(r, lru.total_bytes() == bytes, seed, "%s: total_bytes %zu but entries hold %zu", when, lru.total_bytes(), bytes);
    };
    const uint32_t runs = 12u * mult;
    for (uint32_t run = 0; run < runs; ++run) {
        const uint64_t seed = fz_seed(master, 0x80, run);
        SplitMix64 g(seed);
        auto lru = std::make_unique<ShardedCompositeLRU>();
        lru->set_budget_mb(g.coin(50) ? 64u : g.pick({ 0u, 1u, 63u, 65u, 128u, 5000u }));
        FZ_CHECK(r, lru->budget_bytes() >= 64ULL << 20 && lru->budget_bytes() <= 4096ULL << 20, seed, "budget not clamped");
        std::vector<CompositeKey128> keys;
        const uint32_t nkeys = 200u + g.below(3000u);
        for (uint32_t i = 0; i < nkeys; ++i) keys.push_back(CompositeKey128{ g.next(), g.next() });
        const uint32_t ops = 4000u * mult;
        for (uint32_t op = 0; op < ops; ++op) {
            const uint32_t k = g.below(100u);
            const CompositeKey128& key = keys[g.below(nkeys)];
            if (k < 50u) {
                const size_t sb = lru->effective_budget_bytes() / ShardedCompositeLRU::kNumShards;
                const size_t cap = g.coin(3) ? sb + 1u + g.below(4096u) : g.below(static_cast<uint32_t>(std::min<size_t>(sb, 300000u)) + 1u);
                const bool existed = lru->contains_key(key);
                CachedCompositeTile t = fz_tile(cap);
                const size_t nb = t.mem_bytes();
                lru->put(key, std::move(t));
                if (nb > sb && !existed) FZ_CHECK(r, !lru->contains_key(key), seed, "op %u: oversized tile (%zu > shard %zu) inserted", op, nb, sb);
            } else if (k < 80u) {
                lru->with_cached(key, [](const CachedCompositeTile& t) { return t.w == 256; });
            } else if (k < 88u) {
                const size_t base = lru->budget_bytes();
                const size_t want = g.coin(20) ? 0u : (g.coin(20) ? SIZE_MAX : static_cast<size_t>(g.unit() * 2.0 * static_cast<double>(base)));
                lru->set_effective_budget_bytes(want);
                const size_t eff = lru->effective_budget_bytes();
                FZ_CHECK(r, eff <= base && eff + ShardedCompositeLRU::kNumShards > std::min(base, ShardedCompositeLRU::kMinEffectiveBudgetBytes), seed,
                         "op %u: effective budget %zu outside [min, base %zu]", op, eff, base);
            } else if (k < 95u) {
                const size_t target = g.coin(10) ? 0u : g.below(static_cast<uint32_t>(std::min<size_t>(lru->total_bytes() + 1u, 0x7FFFFFFFu)));
                lru->trim_to_bytes(target);
                if (target == 0u) FZ_CHECK(r, lru->total_bytes() == 0u && lru->total_entries() == 0u, seed, "op %u: trim_to_bytes(0) left entries", op);
                else FZ_CHECK(r, lru->total_bytes() <= target, seed, "op %u: trim_to_bytes(%zu) left %zu bytes", op, target, lru->total_bytes());
            } else if (k < 97u) {
                lru->clear();
                FZ_CHECK(r, lru->total_bytes() == 0u && lru->total_entries() == 0u, seed, "op %u: clear left entries", op);
            } else {
                verify(*lru, keys, seed, "checkpoint");
            }
        }
        verify(*lru, keys, seed, "end of run");

        // loop replay: a working set far below budget must hit 100% from the second loop on
        lru->clear();
        lru->set_effective_budget_bytes(SIZE_MAX);
        std::vector<CompositeKey128> loop;
        for (uint32_t i = 0; i < 640u; ++i) loop.push_back(CompositeKey128{ g.next(), g.next() });
        for (int pass = 0; pass < 3; ++pass) {
            uint32_t hits = 0u;
            for (const auto& k : loop) {
                if (lru->with_cached(k, [](const CachedCompositeTile&) { return true; })) ++hits;
                else lru->put(k, fz_tile(8192u));
            }
            if (pass > 0) FZ_CHECK(r, hits == loop.size(), seed, "loop replay pass %d: %u / %zu hits on a working set at ~8%% of budget", pass, hits, loop.size());
        }
    }
    // concurrency: 4 workers put / hit / trim / shrink on overlapping keys, accounting exact at quiescence
    {
        const uint64_t seed = fz_seed(master, 0x81);
        auto lru = std::make_unique<ShardedCompositeLRU>();
        lru->set_budget_mb(64u);
        std::vector<CompositeKey128> keys;
        SplitMix64 g(seed);
        for (uint32_t i = 0; i < 4000u; ++i) keys.push_back(CompositeKey128{ g.next(), g.next() });
        std::vector<std::thread> th;
        for (int t = 0; t < 4; ++t) {
            th.emplace_back([&, t]() {
                SplitMix64 lg(seed ^ (0x1234ULL * (t + 1)));
                const uint32_t n = 30000u * mult;
                for (uint32_t i = 0; i < n; ++i) {
                    const CompositeKey128& k = keys[lg.below(4000u)];
                    const uint32_t a = lg.below(100u);
                    if (a < 55u) lru->put(k, fz_tile(lg.below(200000u)));
                    else if (a < 95u) lru->with_cached(k, [](const CachedCompositeTile& c) { return c.h == 256; });
                    else if (a < 98u) lru->set_effective_budget_bytes(static_cast<size_t>(lg.unit() * static_cast<double>(lru->budget_bytes())));
                    else lru->trim_to_bytes(lg.below(64u << 20));
                }
            });
        }
        for (auto& x : th) x.join();
        verify(*lru, keys, seed, "after 4-thread chaos");
    }
    return r.done();
}

// ============================================================================
// Driver
// ============================================================================
inline int run_fuzz_edge_tests(uint32_t mult, uint64_t master = 0xC5B7F00DD15EA5EULL) {
    std::printf("=== FUZZ / EDGE-CASE SUITE (x%u, master seed 0x%016llX) ===\n", mult, static_cast<unsigned long long>(master));
    const auto t0 = std::chrono::steady_clock::now();
    int fails = 0;
    auto timed = [&](const char* name, int (*fn)(uint64_t, uint32_t)) {
        const auto s = std::chrono::steady_clock::now();
        const int f = fn(master, mult);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s).count();
        std::printf("  [TIME] %-22s %8.1f ms\n", name, ms);
        fails += f;
    };
    char only[8]{};
    size_t only_n = 0;
    getenv_s(&only_n, only, sizeof(only), "FZ_ONLY");
    const int sel = only_n ? std::atoi(only) : 0;
    auto timed_sel = [&](int idx, const char* name, int (*fn)(uint64_t, uint32_t)) { if (sel == 0 || sel == idx) timed(name, fn); };
    timed_sel(1, "1 e82_pure", &fz_e82_pure);
    timed_sel(2, "2 e82_pagepool", &fz_e82_pagepool);
    timed_sel(3, "3 e83_timeline", &fz_e83_timeline);
    timed_sel(4, "4 composition_host", &fz_composition_host);
    timed_sel(5, "5 redo_picker", &fz_redo_picker);
    timed_sel(6, "6 input_ui", &fz_input_ui);
    timed_sel(7, "7 ini", &fz_ini);
    timed_sel(8, "8 lru", &fz_lru);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  FUZZ suite: %d failure(s) in %.0f ms\n", fails, ms);
    return fails;
}

} // namespace fuzz_edge
