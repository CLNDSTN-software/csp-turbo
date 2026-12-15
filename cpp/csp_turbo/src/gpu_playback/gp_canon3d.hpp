#pragma once

// Engine 82 canonical-space 3D cache: per-frame strip orchestration (canonical design Sections 3.4, 3.6, 3.9, 3.10).
//
// One canonical layer per CanonLayerRef of the scene. Each paint tests the coverage of the window's need rect N; only the
// uncovered parts are mapped back to level-k cache tiles, merged into at most 4 tile rects, invalidated (I-CANON-FRESH),
// rendered by CSP (phase-locked through the Cam3DExtract2DSimilarity camera seam when the self-test honoured it), read
// back clean, committed into the PagePool canonical slots (pinned for the whole paint), and invalidated again when an
// offset was applied (I-CANON-NOLIE). Overlap / sentinel / call
// count audits latch a layer off on any mismatch. The CSP side is behind CanonBackend (renderer: CspSandbox +
// CspTileDataSource; headless tests: a mock film), so the orchestration itself runs in csp_turbo_tests.exe.
//
// Threading: UI thread only, between wait_preplan_done() and the next kick_async_preplan() (I-CANON-UI).

#include "gp_csp_sandbox.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace csp_turbo::gp {

enum class CanonSnapState : uint8_t { Unknown = 0u, Honored = 1u, Unsupported = 2u };
struct CanonSnapCal {
    CanonSnapState state  = CanonSnapState::Unknown;
    int8_t         sign_x = 0, sign_y = 0;
    uint8_t        tries  = 0u;  // probes of a textured tile that were inconclusive / unreadable
    uint8_t        waits  = 0u;  // paints with no clean textured tile to probe yet (never burns tries)
};
static constexpr uint8_t  kCanonSnapMaxTries = 8u;
static constexpr uint8_t  kCanonSnapMaxWaits = 64u;  // paints without any textured tile -> Unsupported (phase classes)
static constexpr uint32_t kCanonProbeScan    = 16u;  // legacy cap (no longer applied: every visible clean tile is scanned)
static constexpr uint32_t kCanonAuditWarmStreak = 8u; // passing overlap audits of a family before audit_every 1 thins out
static constexpr uint32_t kCanonAuditWarmEvery  = 8u; // then: one overlap audit every 8th strip
static constexpr uint32_t kCanonRefMaxTiles  = 16u;
static constexpr uint8_t  kCanonStockLatch   = 3u;

enum CanonLatchReason : uint8_t {
    kCanonLatchNone = 0u, kCanonLatchAudit = 1u, kCanonLatchSentinel = 2u, kCanonLatchStock = 3u, kCanonLatchSnapCalls = 4u,
};

// One packed cache tile of a strip, placed in canonical local px (overlap audit, Section 3.9).
struct CanonRefTile {
    int32_t lx = 0, ly = 0, w = 0, h = 0; // local rect of the valid pixels
    int32_t sx = 0, sy = 0;               // top-left of those pixels inside px (stride 256)
    std::vector<uint32_t> px;
};
struct CanonRefStrip {
    uint64_t     space_key    = 0ULL;
    bool         phase_locked = true;
    uint32_t     n            = 0u;
    CanonRefTile tiles[kCanonRefMaxTiles];
};

// One fully covered canonical tile kept on the CPU (first paint after each session arm re-renders and compares it).
struct CanonSentinel {
    bool                  ready     = false;
    bool                  due       = false;
    bool                  chosen    = false;
    uint64_t              space_key = 0ULL;
    TileXY                ctile{};
    CanonCover            cov{};
    std::vector<uint32_t> px;
};

struct CanonLayerState {
    uint64_t              family_key = 0ULL;
    uint64_t              space_key  = 0ULL;
    uint64_t              page_key   = 0ULL;
    std::vector<uint64_t> pages;              // MRU page keys of this layer's spaces (phase-class keeps up to 1 + Q^2)
    CanonSnapCal          cal{};
    bool                  latched      = false;
    uint8_t               latch_reason = kCanonLatchNone;
    uint8_t               stock_streak = 0u;
    CanonRefStrip         ref[2];
    uint8_t               ref_cur      = 0u;
    uint32_t              strip_commits = 0u;
    uint32_t              audit_ok_streak = 0u; // passing overlap audits (with compared pixels) since the family began
    uint32_t              audit_fail_streak = 0u; // consecutive failed audits (kCanonAuditFailLatch latches the layer)
    CanonSentinel         sentinel{};
    uintptr_t             layer_ptr = 0u, layer_ctrl = 0u;
    uint64_t              real_key  = 0ULL;
    bool                  presented = false; // E82 presented this layer since the last settle (I-CANON-SETTLE)
};

struct CanonConfig {
    bool     enabled     = true;
    bool     subpixel    = true;   // fractional phase-locked frames displayed at U = t (Keys)
    bool     snap        = true;   // phase-locked rendering when the self-test honours offset_xy
    uint8_t  phase_div   = 4u;     // classes per axis in phase-class mode
    uint32_t audit_every = 1u;     // overlap audit every N strip commits (0 = sentinel only)
    uint32_t audit_lsb   = 2u;     // per-channel tolerance
};

struct CanonStats {
    uint64_t frames_hit = 0u, frames_strip = 0u, frames_full = 0u, frames_stock = 0u;
    uint64_t tiles_er = 0u, commit_rects = 0u, snap_calls = 0u, inval = 0u;
    uint64_t disp_int = 0u, disp_frac = 0u;
    uint64_t audit_ok = 0u, audit_bad = 0u, sentinel_ok = 0u, sentinel_bad = 0u;
    uint64_t probes = 0u, renders = 0u;
    uint64_t refresh_fail = 0u;  // CSP cache moved under a canonical call (paint Stock / probe retried)
    uint64_t cam_hits = 0u;      // camera translations shifted by the Cam3DExtract2DSimilarity seam (renderer)
    uint64_t probe_waits = 0u;   // paints that found no clean textured tile to probe
    uint64_t audit_skipped = 0u; // strips not overlap-audited (audit_every > 1, or thinned once warm with audit_every 1)
    uint64_t audit_inconclusive = 0u; // flat / transparent / 1D overlaps (never count toward a latch)
    uint64_t audit_isolated = 0u;     // failed audits below kCanonAuditFailLatch: the space was dropped, no latch
    uint64_t raw_calls = 0u;          // Render3D calls seen under phase-locked renders (renderer)
    uint64_t probe_post = 0u;         // self-tests run after this paint's own strip render (clean LOD tiles)
};

enum class CanonFrameResult : uint8_t { Hit = 0u, Strip = 1u, Stock = 2u, Faulted = 3u };

// CSP side of one canonical layer (UI thread). Tile rects are level-k cache tiles of the layer's real cache.
class CanonBackend {
public:
    virtual ~CanonBackend() = default;
    virtual bool can_invalidate() const noexcept = 0;
    // TileEntry::Invalidate on every tile of `r` (I-CANON-FRESH / I-CANON-NOLIE). false = refused.
    virtual bool invalidate_rect(const CanonLayerRef& ref, const CanonTileRect& r) noexcept = 0;
    // EnsureRendered over `r`; snapped = phase-locked: the 3D camera translation shifted by (off_x, off_y) destination px
    // of level k. out_calls (snapped only) = 1 when exactly one Render3D call of the layer ran with its camera shifted
    // once; anything else (0 = no shift applied, > 1 = several renders) breaks the phase-locked contract.
    virtual CspSandbox::Status render_rect(const CanonLayerRef& ref, const CanonTileRect& r, bool snapped,
                                           double off_x, double off_y, uint32_t& out_calls) noexcept = 0;
    // Re-reads the real cache's level tables after a CSP call. false = the cache moved (paint goes Stock).
    virtual bool refresh(const CanonLayerRef& ref) noexcept = 0;
    // Clean native level-k tile, packed 256 x 256 BGRA. false = not clean (not committed).
    virtual bool read_tile(const CanonLayerRef& ref, TileXY t, uint32_t* px, bool& out_opaque) noexcept = 0;
    virtual bool tile_clean(const CanonLayerRef& ref, TileXY t) noexcept = 0;
    // I-CANON-SETTLE: invalidates every level of the layer's cache (layer identified by ptr / ctrl / real cache key).
    virtual void invalidate_all(uintptr_t layer_ptr, uintptr_t layer_ctrl, uint64_t real_key) noexcept = 0;
};

class CanonDriver {
public:
    CanonLayerState&       state(uint64_t real_key) { return layers_[real_key]; }
    const CanonLayerState* find(uint64_t real_key) const noexcept {
        auto it = layers_.find(real_key);
        return (it != layers_.end()) ? &it->second : nullptr;
    }
    bool is_latched(uint64_t real_key) const noexcept { const auto* s = find(real_key); return s && s->latched; }
    bool snap_honored(uint64_t real_key) const noexcept {
        const auto* s = find(real_key);
        return s && s->cal.state == CanonSnapState::Honored;
    }
    CanonSnapState snap_state(uint64_t real_key) const noexcept {
        const auto* s = find(real_key);
        return s ? s->cal.state : CanonSnapState::Unknown;
    }
    size_t   layers() const noexcept { return layers_.size(); }
    const std::unordered_map<uint64_t, CanonLayerState>& debug_layers() const noexcept { return layers_; }
    uint32_t latched_count() const noexcept {
        uint32_t n = 0u;
        for (const auto& kv : layers_) n += kv.second.latched ? 1u : 0u;
        return n;
    }
    // Salt bump / setting off / Stock Mode: every space unreachable, calibration and latches start over.
    void clear() noexcept { layers_.clear(); }
    // Session arm: the sentinel audit runs on the first paint that shows its tile.
    void arm_session() noexcept { for (auto& kv : layers_) kv.second.sentinel.due = kv.second.sentinel.ready; }
    // Forces the self-test result (gpu_playback_canon3d_snap=0 -> Unsupported for every layer).
    void force_snap_unsupported(uint64_t real_key) { state(real_key).cal.state = CanonSnapState::Unsupported; }

    // I-CANON-SETTLE: play stop, lease release, Stock paint. Invalidates every layer E82 presented since the last settle.
    uint32_t settle_all(CanonBackend& be, CanonStats& st) noexcept {
        uint32_t n = 0u;
        for (auto& kv : layers_) {
            CanonLayerState& ls = kv.second;
            if (!ls.presented || ls.layer_ptr == 0u) continue;
            be.invalidate_all(ls.layer_ptr, ls.layer_ctrl, ls.real_key);
            ls.presented = false;
            ++st.inval;
            ++n;
        }
        return n;
    }

    // One paint (Section 3.6). Hit: every canonical layer covered, no CSP call. Strip: strips rendered and committed.
    // Stock: this paint must be a Stock frame (I-CANON-COVER); the layer caches were invalidated (I-CANON-SETTLE).
    CanonFrameResult run(GpuPlaybackEngine& eng, const FrameScene& sc, const SurfaceTable& surfaces, const ViewWindow& win,
                         CanonBackend& be, const CanonConfig& cfg, CanonStats& st) {
        CanonFrameResult worst = CanonFrameResult::Hit;
        if (!sc.canon.empty()) eng.begin_canon_paint(); // Bug B: this paint's pins replace the previous paint's
        for (const CanonLayerRef& ref : sc.canon) {
            const CanonFrameResult r = run_layer(eng, ref, surfaces, win, be, cfg, st);
            if (r == CanonFrameResult::Faulted) return r;
            if (r == CanonFrameResult::Stock) worst = CanonFrameResult::Stock;
            else if (r == CanonFrameResult::Strip && worst == CanonFrameResult::Hit) worst = CanonFrameResult::Strip;
        }
        return worst;
    }

private:
    void latch(GpuPlaybackEngine& eng, CanonLayerState& ls, uint8_t reason) noexcept {
        ls.latched      = true;
        ls.latch_reason = reason;
        for (const uint64_t pk : ls.pages) eng.evict_canon_space(pk);
        ls.pages.clear();
        ls.page_key = ls.space_key = ls.family_key = 0ULL;
        ls.ref[0].n = ls.ref[1].n = 0u;
        ls.audit_ok_streak = 0u;
        ls.audit_fail_streak = 0u;
        ls.sentinel = CanonSentinel{};
    }

    // Space bookkeeping: a family change (epoch / salt / shape) evicts every old space at once; phase-class mode keeps
    // up to 1 + Q^2 recent spaces of one family per layer.
    void note_space(GpuPlaybackEngine& eng, CanonLayerState& ls, const CanonLayerRef& ref, uint64_t page_key, uint8_t q) {
        if (ls.family_key != ref.family_key) {
            for (const uint64_t pk : ls.pages) if (pk != page_key) eng.evict_canon_space(pk);
            ls.pages.clear();
            ls.ref[0].n = ls.ref[1].n = 0u;
            ls.audit_ok_streak = 0u;
            ls.sentinel = CanonSentinel{};
            ls.family_key = ref.family_key;
        }
        auto it = std::find(ls.pages.begin(), ls.pages.end(), page_key);
        if (it != ls.pages.end()) ls.pages.erase(it);
        ls.pages.insert(ls.pages.begin(), page_key);
        const size_t cap = 1u + static_cast<size_t>(q) * static_cast<size_t>(q);
        while (ls.pages.size() > cap) {
            eng.evict_canon_space(ls.pages.back());
            ls.pages.pop_back();
        }
        ls.space_key = ref.space_key;
        ls.page_key  = page_key;
    }

    static void tile_local_rect(const CanonLayerRef& ref, TileXY t, int32_t& lx, int32_t& ly, int32_t& w, int32_t& h) noexcept {
        const uint8_t k = ref.lod_k;
        const int32_t B = kCanonBias0 >> k;
        const int32_t x0 = t.x * kTileSize, y0 = t.y * kTileSize;
        w  = std::max<int32_t>(0, std::min<int32_t>(x0 + kTileSize, ref.cache_w_lod) - x0);
        h  = std::max<int32_t>(0, std::min<int32_t>(y0 + kTileSize, ref.cache_h_lod) - y0);
        lx = x0 + floor_div_pow2(ref.cache_ox, k) - ref.split.dx + B;
        ly = y0 + floor_div_pow2(ref.cache_oy, k) - ref.split.dy + B;
    }

    // Overlap audit of the strip just committed against the previous strip of the same space. Phase-class strips are
    // judged on SADs and texture energy aggregated over EVERY overlapping tile pair (canon_audit_phase_verdict): one
    // transparent / flat pair can no longer fail the strip. Pass also when there is nothing to compare.
    CanonAuditVerdict audit_overlap(const CanonRefStrip& cur, const CanonRefStrip& prev, uint32_t lsb, CanonStats& st) noexcept {
        if (prev.n == 0u || prev.space_key != cur.space_key) return CanonAuditVerdict::Pass;
        uint64_t compared = 0u, bad = 0u;
        CanonPhaseAudit acc{};
        bool any = false;
        for (uint32_t i = 0u; i < cur.n; ++i) {
            const CanonRefTile& a = cur.tiles[i];
            for (uint32_t j = 0u; j < prev.n; ++j) {
                const CanonRefTile& b = prev.tiles[j];
                const int32_t ix0 = std::max(a.lx, b.lx), iy0 = std::max(a.ly, b.ly);
                const int32_t ix1 = std::min(a.lx + a.w, b.lx + b.w), iy1 = std::min(a.ly + a.h, b.ly + b.h);
                if (ix1 <= ix0 || iy1 <= iy0) continue;
                any = true;
                const uint32_t* pa = a.px.data() + static_cast<size_t>(a.sy + iy0 - a.ly) * 256u + static_cast<size_t>(a.sx + ix0 - a.lx);
                const uint32_t* pb = b.px.data() + static_cast<size_t>(b.sy + iy0 - b.ly) * 256u + static_cast<size_t>(b.sx + ix0 - b.lx);
                if (cur.phase_locked) {
                    const CanonAuditResult r = canon_audit_overlap(pa, 256u, pb, 256u, ix1 - ix0, iy1 - iy0, lsb);
                    compared += r.compared;
                    bad      += r.bad;
                } else if (ix1 - ix0 > 2 && iy1 - iy0 > 2) {
                    // b window around the claimed position: one px of margin inside b's tile on every side.
                    canon_audit_phase_accumulate(acc, pa + 257u, 256u, pb, 256u, ix1 - ix0 - 2, iy1 - iy0 - 2);
                }
            }
        }
        if (!any) return CanonAuditVerdict::Pass;
        CanonAuditVerdict v = CanonAuditVerdict::Pass;
        if (cur.phase_locked) {
            if (compared == 0u) return CanonAuditVerdict::Pass;
            v = (bad * 1000u <= compared) ? CanonAuditVerdict::Pass : CanonAuditVerdict::Fail;
        } else {
            v = canon_audit_phase_verdict(acc);
        }
        if (v == CanonAuditVerdict::Pass)              ++st.audit_ok;
        else if (v == CanonAuditVerdict::Fail)         ++st.audit_bad;
        else                                           ++st.audit_inconclusive;
        return v;
    }

    // Probe tile of the self-test: never a blind corner (an empty corner is flat -> Inconclusive, and burned 8 x 4 renders
    // per layer). Candidates are the cache tiles under the window's need rect, full tiles first, nearest its center first;
    // the first one CSP already holds clean whose pixels carry texture energy is chosen (CPU reads only, no OpenGL).
    bool pick_probe_tile(const CanonLayerRef& ref, const ViewWindow& win, CanonBackend& be, TileXY& out) {
        int32_t lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
        if (!canon_window_need(ref, win, lx0, ly0, lx1, ly1)) return false;
        const uint8_t k = ref.lod_k;
        const int32_t B = kCanonBias0 >> k;
        const int32_t cox = floor_div_pow2(ref.cache_ox, k), coy = floor_div_pow2(ref.cache_oy, k);
        const int32_t ctx_n = (ref.cache_w_lod + kTileSize - 1) / kTileSize, cty_n = (ref.cache_h_lod + kTileSize - 1) / kTileSize;
        const int32_t x0 = lx0 + ref.split.dx - B - cox, x1 = lx1 + ref.split.dx - B - cox; // local -> cache px
        const int32_t y0 = ly0 + ref.split.dy - B - coy, y1 = ly1 + ref.split.dy - B - coy;
        const int32_t tx0 = std::max<int32_t>(0, floor_div_pow2(x0, 8)), tx1 = std::min<int32_t>(ctx_n, floor_div_pow2(x1 - 1, 8) + 1);
        const int32_t ty0 = std::max<int32_t>(0, floor_div_pow2(y0, 8)), ty1 = std::min<int32_t>(cty_n, floor_div_pow2(y1 - 1, 8) + 1);
        if (tx1 <= tx0 || ty1 <= ty0) return false;
        const int64_t cx2 = static_cast<int64_t>(x0) + x1, cy2 = static_cast<int64_t>(y0) + y1; // 2 x center
        cand_.clear();
        for (int32_t ty = ty0; ty < ty1; ++ty) {
            for (int32_t tx = tx0; tx < tx1; ++tx) {
                const bool partial = (tx + 1) * kTileSize > ref.cache_w_lod || (ty + 1) * kTileSize > ref.cache_h_lod;
                const int64_t dx = static_cast<int64_t>(tx) * 512 + 256 - cx2, dy = static_cast<int64_t>(ty) * 512 + 256 - cy2;
                cand_.push_back(ProbeCand{ (partial ? (int64_t(1) << 62) : 0) + dx * dx + dy * dy,
                                           TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) } });
            }
        }
        std::sort(cand_.begin(), cand_.end(), [](const ProbeCand& a, const ProbeCand& b) {
            return a.key != b.key ? a.key < b.key : (a.t.y != b.t.y ? a.t.y < b.t.y : a.t.x < b.t.x);
        });
        probe_px_.resize(4u * 65536u);
        // Every visible clean tile is a candidate (nearest the center first): a sparse pose may only carry texture far
        // from the center, and the old 16-tile scan then waited forever at LOD 0.
        for (const ProbeCand& c : cand_) {
            if (!be.tile_clean(ref, c.t)) continue;
            bool opq = false;
            if (!be.read_tile(ref, c.t, probe_px_.data(), opq)) continue;
            if (canon_has_texture_energy(probe_px_.data())) { out = c.t; return true; }
        }
        return false;
    }

    // Self-test (Section 3.4): four single-tile renders of one textured cache tile with the camera shifted by
    // (0,0), (+1,0), (0,+1), (+0.5,0). A paint with no textured tile yet waits (ls.cal.waits) without burning tries.
    void run_probe(const CanonLayerRef& ref, const ViewWindow& win, CanonBackend& be, CanonLayerState& ls, CanonStats& st) {
        if (!be.can_invalidate()) { ls.cal.state = CanonSnapState::Unsupported; return; }
        TileXY t{};
        if (!pick_probe_tile(ref, win, be, t)) {
            ++st.probe_waits;
            if (++ls.cal.waits >= kCanonSnapMaxWaits) ls.cal.state = CanonSnapState::Unsupported;
            return;
        }
        ++st.probes;
        last_probe_tile_ = t;
        const CanonTileRect one{ t.x, t.y, t.x + 1, t.y + 1 };
        static const double kOff[4][2] = { { 0.0, 0.0 }, { 1.0, 0.0 }, { 0.0, 1.0 }, { 0.5, 0.0 } };
        probe_px_.resize(4u * 65536u);
        for (int i = 0; i < 4; ++i) {
            uint32_t calls = 0u;
            bool opq = false;
            if (!be.invalidate_rect(ref, one)) { ls.cal.state = CanonSnapState::Unsupported; return; }
            const CspSandbox::Status s = be.render_rect(ref, one, true, kOff[i][0], kOff[i][1], calls);
            ++st.renders;
            st.snap_calls += calls;
            bool read_ok = (s == CspSandbox::Status::Ok) && calls == 1u;
            if (read_ok && !be.refresh(ref)) { ++st.refresh_fail; read_ok = false; }
            read_ok = read_ok && be.read_tile(ref, t, probe_px_.data() + static_cast<size_t>(i) * 65536u, opq);
            (void)be.invalidate_rect(ref, one); // I-CANON-NOLIE: never leave shifted pixels marked valid
            ++st.inval;
            if (s == CspSandbox::Status::Faulted) { ls.cal.state = CanonSnapState::Unsupported; return; }
            if (!read_ok) {
                if (s == CspSandbox::Status::Ok && calls != 1u) ls.cal.state = CanonSnapState::Unsupported;
                else if (++ls.cal.tries >= kCanonSnapMaxTries) ls.cal.state = CanonSnapState::Unsupported;
                return;
            }
        }
        int8_t sx = 0, sy = 0;
        const SnapProbe pr = classify_snap_probe(probe_px_.data(), probe_px_.data() + 65536u, probe_px_.data() + 131072u,
                                                 probe_px_.data() + 196608u, sx, sy);
        if (pr == SnapProbe::Honored) {
            ls.cal.state = CanonSnapState::Honored; ls.cal.sign_x = sx; ls.cal.sign_y = sy;
        } else if (pr == SnapProbe::Unsupported) {
            ls.cal.state = CanonSnapState::Unsupported;
        } else if (++ls.cal.tries >= kCanonSnapMaxTries) {
            ls.cal.state = CanonSnapState::Unsupported;
        }
    }

    // Copies the pieces of one committed cache tile that land in the sentinel tile.
    static void feed_sentinel(CanonSentinel& sn, const CanonLayerRef& ref, TileXY t, const uint32_t* px) {
        if (!sn.chosen || sn.ready || sn.space_key != ref.space_key) return;
        CanonPiece pcs[4];
        const uint32_t n = canon_pieces(t.x, t.y, ref.cache_w_lod, ref.cache_h_lod, floor_div_pow2(ref.cache_ox, ref.lod_k),
                                        floor_div_pow2(ref.cache_oy, ref.lod_k), ref.split.dx, ref.split.dy, ref.lod_k, pcs);
        for (uint32_t i = 0u; i < n; ++i) {
            const CanonPiece& p = pcs[i];
            if (p.ctile.x != sn.ctile.x || p.ctile.y != sn.ctile.y) continue;
            if (sn.px.size() != 65536u) sn.px.assign(65536u, 0u);
            for (int32_t y = p.dy0; y < p.dy1; ++y) {
                std::memcpy(sn.px.data() + static_cast<size_t>(y) * 256u + p.dx0,
                            px + static_cast<size_t>(p.sy0 + y - p.dy0) * 256u + p.sx0, static_cast<size_t>(p.dx1 - p.dx0) * 4u);
            }
            canon_cover_add(sn.cov, CanonRect{ p.dx0, p.dy0, p.dx1, p.dy1 });
        }
        if (canon_cover_full(sn.cov)) sn.ready = true;
    }

    // Sentinel audit: re-renders the cache tiles of the sentinel's canonical tile and compares the overlapping pixels.
    bool verify_sentinel(const CanonLayerRef& ref, CanonBackend& be, CanonLayerState& ls, const CanonConfig& cfg,
                         bool snapped, double off_x, double off_y, CanonStats& st, bool& out_faulted) {
        out_faulted = false;
        CanonSentinel& sn = ls.sentinel;
        sn.due = false;
        if (!sn.ready || sn.space_key != ref.space_key) return true;
        const uint8_t k = ref.lod_k;
        const int32_t B = kCanonBias0 >> k;
        const int32_t cox = floor_div_pow2(ref.cache_ox, k), coy = floor_div_pow2(ref.cache_oy, k);
        const int32_t x0 = sn.ctile.x * 256 + ref.split.dx - B - cox, y0 = sn.ctile.y * 256 + ref.split.dy - B - coy;
        const int32_t ctx_n = (ref.cache_w_lod + kTileSize - 1) / kTileSize, cty_n = (ref.cache_h_lod + kTileSize - 1) / kTileSize;
        CanonTileRect r{ std::max<int32_t>(0, floor_div_pow2(x0, 8)), std::max<int32_t>(0, floor_div_pow2(y0, 8)),
                         std::min<int32_t>(ctx_n, floor_div_pow2(x0 + 255, 8) + 1), std::min<int32_t>(cty_n, floor_div_pow2(y0 + 255, 8) + 1) };
        if (r.tiles() == 0u) return true;
        if (!be.invalidate_rect(ref, r)) return true;
        ++st.inval;
        uint32_t calls = 0u;
        const CspSandbox::Status s = be.render_rect(ref, r, snapped, off_x, off_y, calls);
        ++st.renders;
        if (s == CspSandbox::Status::Faulted) { out_faulted = true; return true; }
        bool ok = true;
        uint64_t compared = 0u, bad = 0u;
        const bool sent_rendered = s == CspSandbox::Status::Ok && (!snapped || calls == 1u);
        if (sent_rendered && !be.refresh(ref)) ++st.refresh_fail;
        else if (sent_rendered) {
            std::vector<uint32_t> px(65536u);
            for (int32_t ty = r.ty0; ty < r.ty1; ++ty) {
                for (int32_t tx = r.tx0; tx < r.tx1; ++tx) {
                    const TileXY t{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                    bool opq = false;
                    if (!be.read_tile(ref, t, px.data(), opq)) continue;
                    CanonPiece pcs[4];
                    const uint32_t n = canon_pieces(tx, ty, ref.cache_w_lod, ref.cache_h_lod, cox, coy, ref.split.dx, ref.split.dy, k, pcs);
                    for (uint32_t i = 0u; i < n; ++i) {
                        const CanonPiece& p = pcs[i];
                        if (p.ctile.x != sn.ctile.x || p.ctile.y != sn.ctile.y) continue;
                        const CanonAuditResult ar = canon_audit_overlap(
                            px.data() + static_cast<size_t>(p.sy0) * 256u + p.sx0, 256u,
                            sn.px.data() + static_cast<size_t>(p.dy0) * 256u + p.dx0, 256u, p.dx1 - p.dx0, p.dy1 - p.dy0, cfg.audit_lsb);
                        compared += ar.compared;
                        bad      += ar.bad;
                    }
                }
            }
            ok = (bad * 1000u <= compared);
        }
        if (snapped) { (void)be.invalidate_rect(ref, r); ++st.inval; }
        if (compared > 0u) { if (ok) ++st.sentinel_ok; else ++st.sentinel_bad; }
        return ok;
    }

    CanonFrameResult run_layer(GpuPlaybackEngine& eng, const CanonLayerRef& ref, const SurfaceTable& surfaces,
                               const ViewWindow& win, CanonBackend& be, const CanonConfig& cfg, CanonStats& st) {
        const SurfaceDesc* csd = surfaces.get(ref.canon);
        if (!csd || !csd->is_canon() || ref.real_key == 0ULL) return CanonFrameResult::Stock;
        CanonLayerState& ls = state(ref.real_key);
        ls.layer_ptr = ref.layer_ptr; ls.layer_ctrl = ref.layer_ctrl; ls.real_key = ref.real_key;
        if (ls.latched) return CanonFrameResult::Stock; // the next build drops the layer from the canonical path
        const uint8_t q = static_cast<uint8_t>(std::clamp<uint32_t>(cfg.phase_div, 1u, 8u));
        const bool fresh_space = !eng.canon_space_known(csd->stable_key);
        note_space(eng, ls, ref, csd->stable_key, q);
        ls.presented = true;
        if (ref.subpixel_disp) ++st.disp_frac; else ++st.disp_int;

        const bool snapped = ref.phase_locked && !ref.split.exact();
        double off_x = 0.0, off_y = 0.0;
        if (snapped) {
            if (ls.cal.state != CanonSnapState::Honored || !be.can_invalidate()) {
                // Built phase-locked without a calibration (settings / latch race): never show unrendered phases.
                be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
                ++st.frames_stock;
                return CanonFrameResult::Stock;
            }
            off_x = static_cast<double>(ls.cal.sign_x) * -ref.split.rx;
            off_y = static_cast<double>(ls.cal.sign_y) * -ref.split.ry;
        }

        missing_.clear();
        const bool covered = eng.canon_missing_tiles_pin(*csd, ref, win, missing_); // Bug B: pins what it verified
        bool faulted = false;
        if (covered) {
            if (ls.sentinel.due && !verify_sentinel(ref, be, ls, cfg, snapped, off_x, off_y, st, faulted)) {
                latch(eng, ls, kCanonLatchSentinel);
                be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
                ++st.frames_stock;
                return CanonFrameResult::Stock;
            }
            if (faulted) return CanonFrameResult::Faulted;
            ++st.frames_hit;
            return CanonFrameResult::Hit;
        }

        CanonTileRect rects[kCanonMaxStripRects];
        const uint32_t nr = canon_merge_tile_rects(missing_.data(), missing_.size(), rects, kCanonMaxStripRects);
        if (nr == 0u) return CanonFrameResult::Stock;

        // Self-test on a strip with r != 0 while the calibration is unknown (this frame stays phase-class). It runs AFTER
        // this paint's render_rect() + refresh() + commit (below), so the probe always finds clean native tiles at the
        // paint's LOD on the very first fractional frame instead of waiting on CSP's still-dirty offscreen.
        const bool probe_due = cfg.snap && !ref.split.exact() && !ref.phase_locked && ls.cal.state == CanonSnapState::Unknown;

        const bool inval_ok = be.can_invalidate();
        uint32_t total_tiles = 0u;
        bool rect_bad[kCanonMaxStripRects]{};
        clean_before_.clear();
        for (uint32_t i = 0u; i < nr; ++i) {
            const CanonTileRect& r = rects[i];
            total_tiles += r.tiles();
            if (inval_ok) {
                if (!be.invalidate_rect(ref, r)) { rect_bad[i] = true; continue; }
                ++st.inval;
            } else {
                // Rule 1 fallback: skip the commit of any tile CSP already considered clean before the call.
                for (int32_t ty = r.ty0; ty < r.ty1; ++ty)
                    for (int32_t tx = r.tx0; tx < r.tx1; ++tx)
                        if (be.tile_clean(ref, TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) }))
                            clean_before_.push_back(TileXY{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) });
            }
            uint32_t calls = 0u;
            const CspSandbox::Status s = be.render_rect(ref, r, snapped, off_x, off_y, calls);
            ++st.renders;
            st.tiles_er += r.tiles();
            if (s == CspSandbox::Status::Faulted) return CanonFrameResult::Faulted;
            if (s == CspSandbox::Status::Refused) { rect_bad[i] = true; continue; }
            if (snapped) {
                st.snap_calls += calls;
                if (calls != 1u) { // the pixels are true-phase: never committed as phase-locked
                    rect_bad[i] = true;
                    ls.cal.state = CanonSnapState::Unsupported;
                }
            }
        }
        if (!be.refresh(ref)) {
            ++st.refresh_fail;
            if (snapped) for (uint32_t i = 0u; i < nr; ++i) (void)be.invalidate_rect(ref, rects[i]);
            be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
            ++st.frames_stock;
            return CanonFrameResult::Stock;
        }

        // Commit (Section 3.6 step 6) + overlap-audit staging (ping-pong strips). With audit_every 1, once the family has
        // kCanonAuditWarmStreak passing audits only every kCanonAuditWarmEvery-th strip is audited, and only that strip and
        // the one before it are staged (no 16 x 256 KB copy per strip). audit_every > 1 / 0 is the user's choice as is.
        uint32_t audit_every = cfg.audit_every;
        if (audit_every == 1u && ls.audit_ok_streak >= kCanonAuditWarmStreak) audit_every = kCanonAuditWarmEvery;
        const uint32_t next_commit = ls.strip_commits + 1u;
        const bool audit_now = audit_every != 0u && (next_commit % audit_every) == 0u;
        const bool stage_now = audit_every != 0u && (audit_now || ((next_commit + 1u) % audit_every) == 0u);
        CanonRefStrip& cur = ls.ref[ls.ref_cur];
        cur.space_key = ref.space_key;
        cur.phase_locked = ref.phase_locked;
        cur.n = 0u;
        if (!ls.sentinel.chosen) {
            int32_t lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
            if (canon_window_need(ref, win, lx0, ly0, lx1, ly1)) {
                ls.sentinel = CanonSentinel{};
                ls.sentinel.chosen = true;
                ls.sentinel.space_key = ref.space_key;
                ls.sentinel.ctile = TileXY{ static_cast<int16_t>(((lx0 + lx1) / 2) >> 8), static_cast<int16_t>(((ly0 + ly1) / 2) >> 8) };
            }
        }
        bool slot_fail = false;
        px_.resize(65536u);
        for (uint32_t i = 0u; i < nr && !slot_fail; ++i) {
            if (rect_bad[i]) continue;
            const CanonTileRect& r = rects[i];
            for (int32_t ty = r.ty0; ty < r.ty1 && !slot_fail; ++ty) {
                for (int32_t tx = r.tx0; tx < r.tx1; ++tx) {
                    const TileXY t{ static_cast<int16_t>(tx), static_cast<int16_t>(ty) };
                    if (std::find_if(clean_before_.begin(), clean_before_.end(),
                                     [&](const TileXY& e) { return e.x == t.x && e.y == t.y; }) != clean_before_.end()) continue;
                    bool opaque = false;
                    uint32_t* dst = px_.data();
                    CanonRefTile* rt = nullptr;
                    if (cur.n < kCanonRefMaxTiles && stage_now) {
                        rt = &cur.tiles[cur.n];
                        rt->px.resize(65536u);
                        dst = rt->px.data();
                    }
                    if (!be.read_tile(ref, t, dst, opaque)) continue; // not clean yet: re-tested below
                    if (rt) {
                        tile_local_rect(ref, t, rt->lx, rt->ly, rt->w, rt->h);
                        rt->sx = 0; rt->sy = 0;
                        ++cur.n;
                    }
                    uint32_t nrect = 0u;
                    // Bug C: aprons only serve the Keys resample of a phase-locked space; phase-class spaces are always
                    // displayed at an integer shift and never read beyond the cache edge.
                    const bool want_apron = ref.phase_locked && cfg.subpixel;
                    if (!eng.commit_canon_cache_tile(*surfaces.get(ref.canon), ref, t, dst, opaque, want_apron, &nrect)) {
                        slot_fail = true;
                        break;
                    }
                    st.commit_rects += nrect;
                    feed_sentinel(ls.sentinel, ref, t, dst);
                }
            }
        }
        if (snapped) { // I-CANON-NOLIE (rule 2)
            for (uint32_t i = 0u; i < nr; ++i) { (void)be.invalidate_rect(ref, rects[i]); ++st.inval; }
        }
        if (snapped && ls.cal.state == CanonSnapState::Unsupported) {
            latch(eng, ls, kCanonLatchSnapCalls); // calls != 1: the phase-locked space can no longer be trusted
            be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
            ++st.frames_stock;
            return CanonFrameResult::Stock;
        }

        // Overlap audit (every audit_every strip commits; thinned once warm, see above). Tri-state: Inconclusive never
        // counts; a Fail drops this space (its pixels are never shown: Stock frame, fresh re-render next paint) and only
        // kCanonAuditFailLatch consecutive Fails latch the layer off the canonical path.
        ++ls.strip_commits;
        if (audit_now) {
            const uint64_t ok0 = st.audit_ok;
            const CanonAuditVerdict v = audit_overlap(cur, ls.ref[ls.ref_cur ^ 1u], cfg.audit_lsb, st);
            if (v == CanonAuditVerdict::Fail) {
                ls.audit_ok_streak = 0u;
                if (++ls.audit_fail_streak >= kCanonAuditFailLatch) {
                    latch(eng, ls, kCanonLatchAudit);
                } else {
                    ++st.audit_isolated;
                    for (const uint64_t pk : ls.pages) eng.evict_canon_space(pk);
                    ls.pages.clear();
                    ls.page_key = ls.space_key = 0ULL;
                    ls.ref[0].n = ls.ref[1].n = 0u;
                    ls.sentinel = CanonSentinel{};
                }
                be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
                ++st.frames_stock;
                return CanonFrameResult::Stock;
            }
            if (v == CanonAuditVerdict::Pass && st.audit_ok > ok0) {
                ls.audit_fail_streak = 0u;
                ++ls.audit_ok_streak;
            }
        } else if (cfg.audit_every != 0u) {
            ++st.audit_skipped;
        }
        if (cur.n > 0u) ls.ref_cur ^= 1u;

        // Post-render self-test (see probe_due): clean tiles of this LOD exist now.
        if (probe_due && !slot_fail && ls.cal.state == CanonSnapState::Unknown) {
            const uint64_t probes0 = st.probes;
            run_probe(ref, win, be, ls, st);
            if (st.probes > probes0) ++st.probe_post;
            if (gp::CspSandbox::tripped()) return CanonFrameResult::Faulted;
        }

        // Re-test (Section 3.6 step 8): not covered -> Stock frame; three in a row latch the layer.
        missing_.clear();
        if (slot_fail || !eng.canon_missing_tiles_pin(*csd, ref, win, missing_)) {
            be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
            if (++ls.stock_streak >= kCanonStockLatch) latch(eng, ls, kCanonLatchStock);
            ++st.frames_stock;
            return CanonFrameResult::Stock;
        }
        ls.stock_streak = 0u;
        if (ls.sentinel.due && !verify_sentinel(ref, be, ls, cfg, snapped, off_x, off_y, st, faulted)) {
            latch(eng, ls, kCanonLatchSentinel);
            be.invalidate_all(ref.layer_ptr, ref.layer_ctrl, ref.real_key);
            ++st.frames_stock;
            return CanonFrameResult::Stock;
        }
        if (faulted) return CanonFrameResult::Faulted;
        (void)total_tiles;
        if (fresh_space) ++st.frames_full;
        else             ++st.frames_strip;
        return CanonFrameResult::Strip;
    }

public:
    // Test seam: cache tile of the last self-test probe.
    TileXY debug_last_probe_tile() const noexcept { return last_probe_tile_; }

private:
    struct ProbeCand { int64_t key; TileXY t; };
    std::unordered_map<uint64_t, CanonLayerState> layers_;
    std::vector<ProbeCand> cand_;
    TileXY                last_probe_tile_{ -1, -1 };
    std::vector<TileXY>   missing_;
    std::vector<TileXY>   clean_before_;
    std::vector<uint32_t> px_;
    std::vector<uint32_t> probe_px_;
};

} // namespace csp_turbo::gp
