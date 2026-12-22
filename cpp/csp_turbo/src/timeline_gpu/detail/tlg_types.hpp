#pragma once
// Engine 83 (GPU Timeline) — plain data types shared by the pure scene/lease code, the CSP reader and the renderer.
// INTERNAL: include only from cpp/csp_turbo/src/timeline_gpu/.

#include "tlg_units.hpp"
#include "../../composition_host.hpp"

#include <atomic>
#include <cstdint>

namespace csp_turbo::tlg {

enum class Paint  : uint8_t { Run = 0, Skip = 1 };
enum class View   : uint8_t { Ruler = 0, Clip = 1, Title = 2 };
enum class Change : uint8_t { View = 0, Model = 1, Host = 2 };

// Lane kinds for the PR 3 procedural rung (gpu_timeline_kind_mask bit per kind). In PR 2 every lane kind is
// served by the Strip rung (harvested Body), so the mask is parsed and reported but gates nothing yet.
#define TLG_LANE_KINDS(X) \
    X(Cel,      0)        \
    X(Folder,   1)        \
    X(Keyframe, 2)        \
    X(Audio,    3)        \
    X(Camera2D, 4)
enum class LaneKind : uint8_t {
#define TLG_X(name, bit) name = bit,
    TLG_LANE_KINDS(TLG_X)
#undef TLG_X
};

// UpdateDirtyFlags mask bits (Gate Q2 / grounding 3.2). 0x01/0x10/0x100 are playhead-only, 0x02 is the Title
// sync, 0x04 clears the Body cache and 0x08 updates the select-cut popup.
inline constexpr uint32_t kDirtyPlayheadClear = 0x001u;
inline constexpr uint32_t kDirtyTitle         = 0x002u;
inline constexpr uint32_t kDirtyBody          = 0x004u;
inline constexpr uint32_t kDirtySelectCut     = 0x008u;
inline constexpr uint32_t kDirtyPlayhead      = 0x010u;
inline constexpr uint32_t kDirtyFrameBox      = 0x100u;
inline constexpr uint32_t kDirtyCursorMask    = kDirtyPlayheadClear | kDirtyPlayhead | kDirtyFrameBox;
inline constexpr uint32_t kDirtyContentMask   = kDirtyBody | kDirtySelectCut;
// Scrub / playback cel-switch notifications (0x04, 0x06, 0x0E — always without 0x01 kDirtyPlayheadClear):
// CSP fires these on every animation folder whose active cel changes during SetFrame (~12x/frame in live scenes)
// even though zero Timeline Body pixels change (Gate Q2 / live Gen #16-17 0.000% max=0 diff).
// The same masks also announce real edits (a track expanded, a cel renamed) that can land during playback, so only
// a mask that arrives inside SetFrame's own cel switch is dropped (TimelineGpu::note_set_frame).
inline constexpr uint32_t kDirtyScrubCelMask  = kDirtyTitle | kDirtyBody | kDirtySelectCut | kDirtyPlayhead | kDirtyFrameBox;
inline constexpr uint32_t kDirtyActiveCelSync = kDirtyTitle | kDirtyBody | kDirtySelectCut;
// Pure: the part of an UpdateDirtyFlags mask that says something about the retained GPU sources.
inline constexpr uint32_t strip_cel_switch(uint32_t mask, bool in_cel_switch) noexcept {
    return (in_cel_switch && (mask & ~kDirtyScrubCelMask) == 0u) ? (mask & ~kDirtyBody) : mask;
}

// Stock gates (audit P0-5 / P1-10 / P1-15). Any set bit forces CSP's own drawing for that paint.
enum StockGate : uint32_t {
    kGateNone          = 0u,
    kGateDisabled      = 1u << 0,   // exp off, Turbo off / Stock Mode, old generation deactivated
    kGateGraphEditor   = 1u << 1,   // URFunctionCurveView visible
    kGateDragMode      = 1u << 2,   // PWTrackClipView drag_mode != 0
    kGateSplitter      = 1u << 3,   // PWTrackListView drag_active with drag_kind == 2
    kGatePanDrag       = 1u << 4,   // retired in PR 3 (pan drag leases); bit kept so recorded gate masks still decode
    kGateTextFocus     = 1u << 5,   // inline rename / focused text child / caret
    kGateSizeMove      = 1u << 6,   // WM_ENTERSIZEMOVE .. WM_EXITSIZEMOVE
    kGateIconic        = 1u << 7,   // minimized window
    kGateHidden        = 1u << 8,   // Timeline views hidden / suppressed
    kGateFloating      = 1u << 9,   // floating Timeline palette (WS_EX_LAYERED risk, P1-10)
    kGateViewportFlip  = 1u << 10,  // Engine 72 full-window ViewportFlip owns the HWND
    kGateNoSource      = 1u << 11,  // missing / invalid / size-mismatched backing cache
    kGateVram          = 1u << 12,  // VRAM plan over budget
    kGateDevice        = 1u << 13,  // no D3D11 device / composition disabled
    kGateDemoted       = 1u << 14,  // ParityProbe demoted Engine 83 for this session
    kGateGeometry      = 1u << 15,  // view tree / rects not readable or degenerate
    kGateScroll        = 1u << 16,  // retired in PR 3 (pan / zoom / v-scroll lease on the GPU); bit kept for decoding
    kGateBadThread     = 1u << 17,  // not the UI (canvas blit) thread
    kGateLayered       = 1u << 18,  // host HWND is WS_EX_LAYERED
};

// PR 3: the logical window a harvested source covers. A viewport-only harvest (pad 0) covers exactly one (sx, sy);
// an overscan harvest covers [base_sx, base_sx + ov_lw) x [base_sy, base_sy + ov_lh), so panning inside it only
// moves the shader's sample offset (0 CPU draws, 0 uploads).
struct OverscanRegion {
    int32_t base_sx = 0, base_sy = 0;   // logical origin of the harvested texture
    int32_t ov_lw = 0, ov_lh = 0;       // logical extent of the harvested texture
    int32_t src_cw = 0, src_ch = 0;     // harvested device px (texture dims)
    int32_t vp_cw = 0, vp_ch = 0;       // viewport device px at harvest time (what CSP's own cache would be)
    int32_t pad_l = 0, pad_t = 0;       // logical padding the harvest used (0 = viewport-only)
    bool overscan() const noexcept { return ov_lw > 0 && (src_cw != vp_cw || src_ch != vp_ch || pad_l != 0 || pad_t != 0); }
    bool covers_x(int32_t sx, int32_t lw) const noexcept {
        return ov_lw > 0 && sx >= base_sx && static_cast<int64_t>(sx) + lw <= static_cast<int64_t>(base_sx) + ov_lw;
    }
    bool covers_y(int32_t sy, int32_t lh) const noexcept {
        return ov_lh > 0 && sy >= base_sy && static_cast<int64_t>(sy) + lh <= static_cast<int64_t>(base_sy) + ov_lh;
    }
};

// Identity of a harvested Body whose CSP slot Engine 83 cleared after an overscan harvest: never a real pointer,
// so any non-null cache CSP builds afterwards (hover, selection, edit) mismatches and forces a re-harvest.
inline const void* const kClearedSlotCache = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x1u));

// Everything the lease decisions need from one CSP sample (a POD so the reducer is pure and testable).
struct BodyKey {
    const void* cache = nullptr;    // [clip+0x3A8].ptr: CSP's own Body cache identity
    int32_t sx = 0, sy = 0;
    double  fw = 0.0;
    int32_t drag_mode = 0;
    int32_t lw = 0, lh = 0;         // logical view size (detects resize even when cache == nullptr)
    int32_t cw = 0, ch = 0;         // cache dimensions (device px)
    const void* reader = nullptr;   // [clip+0x248]: the timeline model this Body was drawn from
    uint32_t theme_sig = 0u;
    bool    null_ok = false;        // harvested key only: a cel switch emptied CSP's slot since, pixels unchanged
    bool operator==(const BodyKey& o) const noexcept {
        return cache == o.cache && sx == o.sx && sy == o.sy && same_content(o) && cw == o.cw && ch == o.ch;
    }
    // Everything but the scroll position and CSP's cache identity.
    bool same_content(const BodyKey& o) const noexcept {
        return fw == o.fw && drag_mode == o.drag_mode && lw == o.lw && lh == o.lh && reader == o.reader &&
               theme_sig == o.theme_sig;
    }
    // CSP's cache against the harvested one. An empty slot is a hit only when we know who emptied it: Engine 83
    // itself (overscan harvest) or a cel switch. Anything else that clears [clip+0x3A8] changed the tracks.
    bool cache_matches(const BodyKey& harvested) const noexcept {
        if (cache == nullptr) return harvested.null_ok || harvested.cache == kClearedSlotCache;
        return cache == harvested.cache && cw == harvested.cw && ch == harvested.ch;
    }
    // Matches a previously harvested BodyKey while the GPU Body RT is still valid; any new non-null cache pointer
    // forces a re-harvest.
    bool matches_harvested(const BodyKey& harvested) const noexcept {
        return sx == harvested.sx && sy == harvested.sy && same_content(harvested) && cache_matches(harvested);
    }
    // PR 3: same, but (sx, sy) only has to lie inside the harvested overscan window. A region that was never set
    // (ov_lw == 0) falls back to the exact PR 2 match.
    bool matches_harvested(const BodyKey& harvested, const OverscanRegion& ov) const noexcept {
        if (ov.ov_lw <= 0 || ov.ov_lh <= 0) return matches_harvested(harvested);
        return same_content(harvested) && ov.covers_x(sx, lw) && ov.covers_y(sy, lh) && cache_matches(harvested);
    }
};
struct RulerKey {
    int32_t  sx = 0;
    double   fw = 0.0;
    int32_t  ruler_h = 0;
    int32_t  lw = 0, lh = 0;         // logical view size
    double   start = 0.0, end = 0.0; // playback range (dimming + brackets)
    int32_t  range_drag[4]{};        // [+0x2A0..+0x2B8] range-preview drag state
    uint32_t theme_sig = 0u;
    const void* reader = nullptr;    // [bar+0x248]: the timeline model this ruler was drawn from
    bool operator==(const RulerKey& o) const noexcept {
        return sx == o.sx && same_content(o);
    }
    // Everything but the scroll position (the ruler never scrolls vertically).
    bool same_content(const RulerKey& o) const noexcept {
        return fw == o.fw && ruler_h == o.ruler_h && lw == o.lw && lh == o.lh &&
               start == o.start && end == o.end && theme_sig == o.theme_sig && reader == o.reader &&
               range_drag[0] == o.range_drag[0] && range_drag[1] == o.range_drag[1] &&
               range_drag[2] == o.range_drag[2] && range_drag[3] == o.range_drag[3];
    }
    // PR 3: covered by a harvested overscan ruler (horizontal window only).
    bool matches_harvested(const RulerKey& harvested, const OverscanRegion& ov) const noexcept {
        if (ov.ov_lw <= 0) return *this == harvested;
        return same_content(harvested) && ov.covers_x(sx, lw);
    }
};

// Window-space rects of the Timeline views as PWView::ConvertToWindow reports them.
struct ViewRects {
    RECT list{}, ruler{}, clip{}, title{}, hscroll{}, vscroll{}, corner{}, parent{};
};

// Cursor = everything that changes on scrub / playback / Temp Loop drag (<= 12 instances).
struct TempLoopOverlay {
    bool    active   = false;
    int32_t in_f     = 0;
    int32_t out_f    = 0;
    bool    band_hot = false;
    bool    in_hot   = false;
    bool    out_hot  = false;
};
struct Cursor {
    double   frame           = 0.0;
    int32_t  indicator_mode  = 0;      // GetFrameIndicatorMode 0x2E36BC0 (1 = band + line)
    uint32_t band_rgb        = 0u;     // theme 0x4B (0x00RRGGBB)
    uint32_t line_rgb        = 0u;     // theme 0x4C
    TempLoopOverlay loop{};
    bool operator==(const Cursor& o) const noexcept {
        return frame == o.frame && indicator_mode == o.indicator_mode && band_rgb == o.band_rgb &&
               line_rgb == o.line_rgb && loop.active == o.loop.active && loop.in_f == o.loop.in_f &&
               loop.out_f == o.loop.out_f && loop.band_hot == o.loop.band_hot && loop.in_hot == o.loop.in_hot &&
               loop.out_hot == o.loop.out_hot;
    }
};

// One live sample of the Timeline view tree (filled by tlg_csp_reader.hpp under SEH; synthetic in tests).
struct LiveSample {
    bool      valid      = false;
    void*     list       = nullptr;
    void*     ruler      = nullptr;
    void*     clip       = nullptr;
    void*     title      = nullptr;
    HWND      hwnd       = nullptr;
    ViewRects rects{};
    RECT      client{};
    DpiScale  dpi{};
    BodyKey   body{};
    RulerKey  ruler_key{};
    const void* ruler_cache = nullptr;   // [bar+0x318].ptr
    int32_t   ruler_cw = 0, ruler_ch = 0;
    int32_t   list_sx = 0, list_sy = 0;
    int32_t   title_w = 0;
    int32_t   drag_active = 0, drag_kind = 0;
    bool      pan_drag   = false;        // PR 3: drag_active with drag_kind != 2 (hand / middle-button pan) leases
    Cursor    cursor{};
    uint32_t  gates = 0u;                // StockGate bits detected while sampling
};

// Drag state -> gates (pure; the reader calls it after sampling). A cel drag (drag_mode != 0) and the splitter
// (drag_kind == 2) stay Stock; PR 3: every other list drag is a pan and leases the GPU.
inline void apply_drag_state(LiveSample& s) noexcept {
    if (s.body.drag_mode != 0) s.gates |= kGateDragMode;
    s.pan_drag = false;
    if (s.drag_active != 0) {
        if (s.drag_kind == 2) s.gates |= kGateSplitter;
        else                  s.pan_drag = true;
    }
}

// Engine 83 telemetry: module-local (Engine 82 pattern) so TurboStats / HotReloadHostContext stay Gen-0 frozen.
struct TimelineGpuStats {
    std::atomic<uint64_t> leases{0}, presents{0}, overlay_presents{0};
    std::atomic<uint64_t> skips_ruler{0}, skips_clip{0}, runs_ruler{0}, runs_clip{0};
    std::atomic<uint64_t> harvests_body{0}, harvests_ruler{0}, harvest_drops{0};
    std::atomic<uint64_t> body_uploads{0}, ruler_uploads{0};
    std::atomic<uint64_t> settles{0}, handoff_finishes{0}, handoff_resumes{0}, watchdog_fires{0}, teardowns{0};
    std::atomic<uint64_t> notify_scroll{0}, notify_dirty{0}, notify_queued{0}, notify_offthread{0};
    std::atomic<uint64_t> parity_checks{0}, parity_gross{0}, parity_demotions{0}, parity_retries{0};
    std::atomic<uint64_t> parity_mismatch_px{0};   // last probe
    std::atomic<uint64_t> budget_refusals{0}, device_rebuilds{0}, present_fails{0};
    std::atomic<uint64_t> gdi_px_saved{0}, idle_releases{0};
    std::atomic<uint64_t> vram_bytes{0};
    std::atomic<uint64_t> present_us_last{0}, present_us_max{0};
    std::atomic<uint32_t> last_gates{0}, coord_model{0};
    std::atomic<uint32_t> dirty_leased_or{0};
    std::atomic<uint64_t> dirty_0e{0}, dirty_other4{0};
    std::atomic<uint64_t> inv_dirty{0}, inv_rkey{0}, inv_bkey{0}, inv_bcache{0};
    // PR 3: GPU pan / zoom.
    std::atomic<uint64_t> pan_presents{0}, pan_ov_hits{0}, pan_ov_rebuilds{0}, zoom_rebuilds{0};
    std::atomic<uint64_t> ov_harvests{0}, ov_mismatch{0}, ov_slot_clears{0};
    std::atomic<uint64_t> present_busy_skips{0};
    // Cross-engine present coordination (external Present1 limiter) + reversal-tolerant overscan.
    std::atomic<uint64_t> present_coord_defers{0}, present_coord_starved{0}, pan_reversals{0};
    // Reliability: cel-switch masks dropped / Body masks kept during a gesture (edits), draws of other Timeline
    // views ignored during a lease, and demotions to the CPU after repeated present or handoff failures.
    std::atomic<uint64_t> cel_strips{0}, gesture_body_edits{0}, foreign_draws{0}, fault_demotions{0};
};

} // namespace csp_turbo::tlg
