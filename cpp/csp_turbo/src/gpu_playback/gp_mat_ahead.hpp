#pragma once

// Engine 82 PR 4: Materialize-Ahead (bounded, UI thread).
//
// During playback, when the current frame finished cleanly with leftover budget (0 deferred lazy tiles and
// < kAheadCleanUs spent materializing), at most ONE coalesced EnsureRendered micro-batch (<= kAheadMaxTiles x
// kAheadMaxTiles window tiles) pre-warms the [layer+0xB8] cache of a STATIC CspLazy layer that sits on an
// inactive animation cel, so its first appearance on a later frame hits the lock-free clean fast path.
//
// Invariants (T13-4):
//   I-AHEAD-STATIC : only static CspLazy content (LazyStatic3D / LazyVectorText / LazyFillLayer) with no own,
//                    inherited or 2D-camera keyframes is ever touched. CSP's EnsureRendered bakes keyframes for
//                    the ACTIVE frame, so a frame-dependent cel is never pre-materialized (that would bake the
//                    wrong frame); CSP's active frame / active cel / layer state is never written by us.
//   I-AHEAD-BUDGET : one call per kick, a fixed tile cap per call, and an exponential-free backoff of
//                    kAheadBackoffFrames kicks whenever a call overran kAheadCapUs.
//   I-AHEAD-SANDBOX: never runs while the I-SEH-LATCH is tripped, without a UI token, on census scenes, or when
//                    the policy disables it; every call goes through CspSandbox (ScopedCspMaterializeOp, SEH).
//   I-UI-ORDER     : callers run it strictly between wait_preplan_done() and the next kick_async_preplan().

#include "gp_csp_sandbox.hpp"

#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace csp_turbo::gp {

static constexpr uint32_t kAheadMaxCandidates = 16u;    // per scene build
static constexpr uint32_t kAheadCapUs         = 1000u;  // <= 1.0 ms per kick (overrun -> backoff)
static constexpr uint32_t kAheadCleanUs       = 500u;   // current frame must have spent < 0.5 ms materializing
static constexpr int32_t  kAheadMaxTiles      = 4;      // <= 4 x 4 window tiles (1024 x 1024 px at the LOD) per call
static constexpr uint32_t kAheadBackoffFrames = 8u;
static constexpr size_t   kAheadDoneCap       = 512u;

struct AheadCandidate {
    uintptr_t layer_ptr       = 0u;
    uintptr_t layer_ctrl      = 0u;
    uintptr_t cache_key       = 0u;    // [layer+0xB8] mipmap pointer (surface_cache_ eviction key)
    FeatureId feature         = FeatureId::None;
    bool      frame_dependent = false; // own / inherited keyframes, 2D camera, animated 3D, 0x083F
};

// I-AHEAD-STATIC
constexpr bool ahead_candidate_static(const AheadCandidate& c) noexcept {
    return !c.frame_dependent && c.layer_ptr != 0u && c.layer_ctrl != 0u &&
           (c.feature == FeatureId::LazyStatic3D || c.feature == FeatureId::LazyVectorText ||
            c.feature == FeatureId::LazyFillLayer);
}

enum class AheadSkip : uint8_t {
    None = 0u, Disabled = 1u, NotPlaying = 2u, SandboxTripped = 3u, NoToken = 4u, Census = 5u,
    FrameDirty = 6u, FrameBusy = 7u, Backoff = 8u, NoCandidate = 9u, Refused = 10u, Faulted = 11u,
};

struct AheadGate {
    bool     policy_enabled  = false; // FeaturePolicy::materialize_ahead_enabled()
    bool     playing         = false; // SessionPhase::Playing
    bool     sandbox_tripped = false; // CspSandbox::tripped()
    bool     has_token       = false; // try_ui_token()
    bool     census          = false;
    uint32_t cur_deferred    = 0u;    // lazy tiles deferred by the current frame's materialize
    uint32_t cur_mat_us      = 0u;    // UI time the current frame spent materializing
};

constexpr AheadSkip ahead_gate(const AheadGate& g, uint32_t backoff_left) noexcept {
    if (!g.policy_enabled)     return AheadSkip::Disabled;
    if (g.sandbox_tripped)     return AheadSkip::SandboxTripped;
    if (!g.playing)            return AheadSkip::NotPlaying;
    if (g.census)              return AheadSkip::Census;
    if (!g.has_token)          return AheadSkip::NoToken;
    if (g.cur_deferred != 0u)  return AheadSkip::FrameDirty;
    if (g.cur_mat_us >= kAheadCleanUs) return AheadSkip::FrameBusy;
    if (backoff_left != 0u)    return AheadSkip::Backoff;
    return AheadSkip::None;
}

struct AheadState {
    uint32_t              cursor  = 0u;
    uint32_t              backoff = 0u;
    std::vector<uint64_t> done;   // ahead_key()s already warmed this session
    void reset() noexcept { cursor = 0u; backoff = 0u; done.clear(); }
};

inline uint64_t ahead_key(uintptr_t layer, uint8_t lod, int32_t bx, int32_t by) noexcept {
    uint64_t h = static_cast<uint64_t>(layer) * 0x9E3779B97F4A7C15ULL;
    h ^= (static_cast<uint64_t>(lod) << 56) ^ (static_cast<uint64_t>(static_cast<uint16_t>(bx)) << 16) ^
         static_cast<uint64_t>(static_cast<uint16_t>(by));
    return h * 0xBF58476D1CE4E5B9ULL;
}

// Next (candidate, window block) not yet warmed, round-robin from state.cursor. Blocks are kAheadMaxTiles^2
// window tiles; out_rect is the canvas rect at win.lod (clamped to the canvas), what EnsureRendered takes.
inline bool ahead_pick(std::span<const AheadCandidate> cands, const ViewWindow& win, int32_t canvas_w, int32_t canvas_h,
                       const AheadState& st, uint32_t& out_cand, int32_t out_rect[4], uint64_t& out_key) noexcept {
    if (cands.empty() || win.empty()) return false;
    const uint8_t lod = win.lod.k;
    const int32_t cw = std::max<int32_t>(1, (canvas_w + (1 << lod) - 1) >> lod);
    const int32_t ch = std::max<int32_t>(1, (canvas_h + (1 << lod) - 1) >> lod);
    const int32_t wtx = static_cast<int32_t>(win.t1.x) - static_cast<int32_t>(win.t0.x);
    const int32_t wty = static_cast<int32_t>(win.t1.y) - static_cast<int32_t>(win.t0.y);
    if (wtx <= 0 || wty <= 0) return false;
    const int32_t nbx = (wtx + kAheadMaxTiles - 1) / kAheadMaxTiles;
    const int32_t nby = (wty + kAheadMaxTiles - 1) / kAheadMaxTiles;
    const uint32_t n = static_cast<uint32_t>(cands.size());
    for (uint32_t k = 0u; k < n; ++k) {
        const uint32_t ci = (st.cursor + k) % n;
        const AheadCandidate& c = cands[ci];
        if (!ahead_candidate_static(c)) continue; // I-AHEAD-STATIC
        for (int32_t by = 0; by < nby; ++by) {
            for (int32_t bx = 0; bx < nbx; ++bx) {
                const uint64_t key = ahead_key(c.layer_ptr, lod, bx, by);
                if (std::find(st.done.begin(), st.done.end(), key) != st.done.end()) continue;
                const int32_t tx0 = win.t0.x + bx * kAheadMaxTiles, ty0 = win.t0.y + by * kAheadMaxTiles;
                const int32_t tx1 = std::min<int32_t>(win.t1.x, tx0 + kAheadMaxTiles);
                const int32_t ty1 = std::min<int32_t>(win.t1.y, ty0 + kAheadMaxTiles);
                out_rect[0] = std::clamp<int32_t>(tx0 * kTileSize, 0, cw);
                out_rect[1] = std::clamp<int32_t>(ty0 * kTileSize, 0, ch);
                out_rect[2] = std::clamp<int32_t>(tx1 * kTileSize, 0, cw);
                out_rect[3] = std::clamp<int32_t>(ty1 * kTileSize, 0, ch);
                if (out_rect[2] <= out_rect[0] || out_rect[3] <= out_rect[1]) continue;
                out_cand = ci;
                out_key  = key;
                return true;
            }
        }
    }
    return false;
}

struct AheadResult {
    AheadSkip skip       = AheadSkip::None;
    bool      ran        = false;
    uint32_t  calls      = 0u;
    uint32_t  elapsed_us = 0u;
    uint32_t  cand       = 0u;
    uintptr_t cache_key  = 0u;
    int32_t   rect[4]{};
};

// One bounded kick. `ensure(cand, rect, lod)` performs the CspSandbox call and returns its Status (tests pass a
// fake; the renderer passes CspSandbox::ensure_rendered). Decrements the backoff on every gated kick.
template <typename EnsureFn, typename NowUsFn>
inline AheadResult run_materialize_ahead(std::span<const AheadCandidate> cands, const ViewWindow& win,
                                         int32_t canvas_w, int32_t canvas_h, const AheadGate& gate,
                                         AheadState& st, EnsureFn&& ensure, NowUsFn&& now_us) noexcept {
    AheadResult r{};
    r.skip = ahead_gate(gate, st.backoff);
    if (r.skip == AheadSkip::Backoff) { --st.backoff; return r; }
    if (r.skip != AheadSkip::None) return r;
    uint64_t key = 0u;
    if (!ahead_pick(cands, win, canvas_w, canvas_h, st, r.cand, r.rect, key)) { r.skip = AheadSkip::NoCandidate; return r; }
    const AheadCandidate& c = cands[r.cand];
    const uint64_t t0 = now_us();
    const CspSandbox::Status s = ensure(c, r.rect, static_cast<int32_t>(win.lod.k));
    const uint64_t el = now_us() - t0;
    r.elapsed_us = static_cast<uint32_t>(std::min<uint64_t>(el, 0xFFFFFFFFULL));
    st.cursor = (r.cand + 1u) % static_cast<uint32_t>(cands.size());
    if (s == CspSandbox::Status::Faulted) { r.skip = AheadSkip::Faulted; r.calls = 1u; return r; }
    if (s == CspSandbox::Status::Refused) { r.skip = AheadSkip::Refused; return r; }
    r.ran       = true;
    r.calls     = 1u;
    r.cache_key = c.cache_key;
    if (st.done.size() >= kAheadDoneCap) st.done.erase(st.done.begin(), st.done.begin() + static_cast<ptrdiff_t>(kAheadDoneCap / 2u));
    st.done.push_back(key);
    if (r.elapsed_us > kAheadCapUs) st.backoff = kAheadBackoffFrames; // I-AHEAD-BUDGET
    return r;
}

} // namespace csp_turbo::gp
