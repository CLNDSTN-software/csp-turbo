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
// Real structural/range/undo edits include bit 0x01 (0x01 / 0x05 / 0x101 / 0x105) or occur outside a gesture.
inline constexpr uint32_t kDirtyScrubCelMask  = kDirtyTitle | kDirtyBody | kDirtySelectCut | kDirtyPlayhead | kDirtyFrameBox;
inline constexpr uint32_t kDirtyActiveCelSync = kDirtyTitle | kDirtyBody | kDirtySelectCut;

// Stock gates (audit P0-5 / P1-10 / P1-15). Any set bit forces CSP's own drawing for that paint.
enum StockGate : uint32_t {
    kGateNone          = 0u,
    kGateDisabled      = 1u << 0,   // exp off, Turbo off / Stock Mode, old generation deactivated
    kGateGraphEditor   = 1u << 1,   // URFunctionCurveView visible
    kGateDragMode      = 1u << 2,   // PWTrackClipView drag_mode != 0
    kGateSplitter      = 1u << 3,   // PWTrackListView drag_active with drag_kind == 2
    kGatePanDrag       = 1u << 4,   // PWTrackListView drag_active pan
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
    kGateScroll        = 1u << 16,  // pan / zoom / vertical scroll in flight (Stock in PR 2, P0-5)
    kGateBadThread     = 1u << 17,  // not the UI (canvas blit) thread
    kGateLayered       = 1u << 18,  // host HWND is WS_EX_LAYERED
};

// Everything the lease decisions need from one CSP sample (a POD so the reducer is pure and testable).
struct BodyKey {
    const void* cache = nullptr;    // [clip+0x3A8].ptr: CSP's own Body cache identity
    int32_t sx = 0, sy = 0;
    double  fw = 0.0;
    int32_t drag_mode = 0;
    int32_t lw = 0, lh = 0;         // logical view size (detects resize even when cache == nullptr)
    int32_t cw = 0, ch = 0;         // cache dimensions (device px)
    bool operator==(const BodyKey& o) const noexcept {
        return cache == o.cache && sx == o.sx && sy == o.sy && fw == o.fw && drag_mode == o.drag_mode &&
               lw == o.lw && lh == o.lh && cw == o.cw && ch == o.ch;
    }
    // Matches a previously harvested BodyKey while the GPU Body RT is still valid: a null cache (CSP cleared
    // [clip+0x3A8] during an active-cel scrub sync) keeps reusing the GPU Body RT as long as view geometry &
    // scroll/zoom/drag state did not change; any new non-null cache pointer forces a re-harvest.
    bool matches_harvested(const BodyKey& harvested) const noexcept {
        if (sx != harvested.sx || sy != harvested.sy || fw != harvested.fw || drag_mode != harvested.drag_mode ||
            lw != harvested.lw || lh != harvested.lh) {
            return false;
        }
        if (cache == nullptr) return true;
        return cache == harvested.cache && cw == harvested.cw && ch == harvested.ch;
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
    bool operator==(const RulerKey& o) const noexcept {
        return sx == o.sx && fw == o.fw && ruler_h == o.ruler_h && lw == o.lw && lh == o.lh &&
               start == o.start && end == o.end && theme_sig == o.theme_sig &&
               range_drag[0] == o.range_drag[0] && range_drag[1] == o.range_drag[1] &&
               range_drag[2] == o.range_drag[2] && range_drag[3] == o.range_drag[3];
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
    Cursor    cursor{};
    uint32_t  gates = 0u;                // StockGate bits detected while sampling
};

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
};

} // namespace csp_turbo::tlg
