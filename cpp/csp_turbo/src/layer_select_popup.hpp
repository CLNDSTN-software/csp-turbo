#pragma once

// ============================================================================
// CSP-Turbo Quick Layer Selection Preview Popup (v3.8.3, Experimental)
//
// Displays a crisp, subtle, CSP-theme-matched floating preview card whenever
// the active layer changes while Clip Studio Paint's Layer palette is hidden
// (closed, collapsed to icon/edge strip, shaded/rolled-up, tabbed behind
// another palette, minimized/off-screen, or Tab-hidden).
//
// Key invariants:
//   - Strictly non-intrusive: WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST
//     | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE — never steals focus or blocks
//     mouse/stylus input on the canvas.
//   - Zero-flicker rapid switching: single persistent layered HWND + cached
//     32-bit premultiplied BGRA DIB + cached GDI fonts; updates in place on
//     rapid Alt+[ / Alt+] layer-switch hotkeys with zero HWND recreation.
//   - Accurate real CSP visibility probe: resolves "palettekindlayerorder"
//     (URLayerOrderView) from URApp.dock_mgr and verifies tree visibility
//     ([node+0xCC]), clipped ancestor bounds ([node+0xB0]), PWWindow shown
//     state, Win32 HWND visibility, and on-screen monitor overlap.
//   - Fast SEH-guarded metadata & optional compact mipmap thumbnail (<0.1ms):
//     reads UTF-16 name, folder breadcrumb, layer kind, opacity, blend mode,
//     visibility, mask/clip/lock/ref/draft toggles, exact palette color tag,
//     Paper/Fill color swatch, and 1-tile compact mipmap preview if clean.
//   - Strict Gen-0 ABI safety & clean hot-reload teardown via shutdown().
// ============================================================================

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "auto_tool_switch.hpp"
#include "csp_theme.hpp"
#include "crash_shield.hpp"

namespace csp_turbo {

// ============================================================================
// PART 1: Pure Unit-Testable Data Types & Formatting / Gate / Layout Logic
// ============================================================================

enum class LayerPopupAnchor : uint32_t {
    CanvasTopCenter = 0, // Centered near top edge of active canvas (default: steady, unobtrusive)
    CanvasTopLeft   = 1, // Top-left corner of active canvas
    CanvasTopRight  = 2, // Top-right corner of active canvas
    CanvasBottomLeft= 3, // Bottom-left corner of active canvas
    NearCursor      = 4, // Offset cleanly beside cursor (configurable side: Right/Left/Above/Below)
};

enum class LayerPopupCursorSide : uint32_t {
    Right = 0, // Vertically centered to the right of cursor (flips Left at right edge)
    Left  = 1, // Vertically centered to the left of cursor (flips Right at left edge)
    Above = 2, // Horizontally centered above cursor (flips Below at top edge)
    Below = 3, // Horizontally centered below cursor (flips Above at bottom edge)
};

enum class LayerPopupFadeSpeed : uint32_t {
    VeryFast = 0, // Crisp ~0.4s hold + 140ms fade (0.54s total)
    Fast     = 1, // Brisk ~0.7s hold + 200ms fade (0.90s total)
    Normal   = 2, // Balanced ~1.2s hold + 260ms fade (1.46s total; default)
    Slow     = 3, // Relaxed ~2.0s hold + 400ms fade (2.40s total)
};

struct LayerPopupFadeTiming {
    uint32_t hold_ms = 1200u;
    uint32_t fade_ms = 260u;
};

struct LayerSelectPopupConfig {
    LayerPopupAnchor     anchor      = LayerPopupAnchor::CanvasTopCenter;
    LayerPopupCursorSide cursor_side = LayerPopupCursorSide::Right;
    LayerPopupFadeSpeed  fade_speed  = LayerPopupFadeSpeed::Normal;
};

struct LayerPopupInfo {
    LayerUuidKey              uuid{};
    std::wstring              name;                      // Selected layer UTF-16 name
    std::vector<std::wstring> ancestors;                 // Top-down folder chain [outermost .. immediate parent]
    CspLayerKind              kind            = CspLayerKind::Unknown;
    int32_t                   opacity_pct     = 100;     // 0..100
    int32_t                   blend_mode      = 0;       // CSP LayerComposite enum (0 = Normal)
    bool                      visible         = true;    // Own visibility eye
    bool                      effective_vis   = true;    // Own + ancestor folder visibility
    bool                      has_palette_col = false;   // Palette color tag enabled
    COLORREF                  palette_color   = 0;       // Exact RGB of palette color tag
    LayerColorTag             color_tag       = LayerColorTag::None;
    uint32_t                  toggle_flags    = 0;       // LayerToggleBits
    bool                      editing_mask    = false;   // Currently editing layer mask
    bool                      mask_enabled    = false;   // Layer mask enabled
    bool                      is_folder       = false;
    bool                      has_paper_rgb   = false;   // Paper / SolidFill exact RGB swatch
    COLORREF                  paper_rgb       = RGB(255, 255, 255);
    // Optional compact straight-BGRA thumbnail (max 34x34, aspect-preserving)
    bool                      has_thumb       = false;
    int32_t                   thumb_w         = 0;
    int32_t                   thumb_h         = 0;
    std::vector<uint32_t>     thumb_bgra;                // B | (G<<8) | (R<<16) | (A<<24)
};

struct LayerPanelVisibilityState {
    bool    resolved_palette = false; // Found "palettekindlayerorder" in DockWindowManager
    bool    tree_visible     = false; // Every PWView ancestor up to root has [node+0xCC] != 0
    bool    pw_window_shown  = false; // Root PWSash -> PWWindow [+0x18] != 0
    bool    hwnd_visible     = false; // IsWindowVisible(host_hwnd) && !IsIconic(host_hwnd)
    int32_t local_w          = 0;     // URLayerOrderView local width
    int32_t local_h          = 0;     // URLayerOrderView local height
    int32_t clipped_w        = 0;     // Width clipped through ancestor PWDock / PWDockContainer chain
    int32_t clipped_h        = 0;     // Height clipped through ancestor PWDock / PWDockContainer chain
    bool    on_screen        = false; // Clipped screen rect intersects at least one visible monitor
};

struct LayerChangeDedupState {
    const void*  last_layer_ptr    = nullptr;
    LayerUuidKey last_uuid{};
    bool         last_editing_mask = false;
    bool         initialized       = false;
};

namespace layer_popup_util {

static constexpr int32_t  kMinVisiblePanelDimPx = 48;    // Rejects 14px collapse strips & 0px shaded bars
static constexpr uint32_t kDefaultHoldMs        = 1200u; // Crisp 1.2s display before fade
static constexpr uint32_t kDefaultFadeMs        = 260u;  // Smooth ~250ms ease-out fade
static constexpr int32_t  kMaxThumbDimPx        = 34;
static constexpr int32_t  kCursorGapX           = 22;    // Horizontal clearance from cursor hot spot
static constexpr int32_t  kCursorGapAbove       = 18;    // Vertical clearance above cursor hot spot
static constexpr int32_t  kCursorGapBelow       = 24;    // Vertical clearance below cursor (clears pointer tail)

inline constexpr LayerPopupAnchor clamp_popup_anchor(uint32_t raw) noexcept {
    return static_cast<LayerPopupAnchor>(raw <= 4u ? raw : 0u);
}

inline constexpr LayerPopupCursorSide clamp_cursor_side(uint32_t raw) noexcept {
    return static_cast<LayerPopupCursorSide>(raw <= 3u ? raw : 0u);
}

inline constexpr LayerPopupFadeSpeed clamp_fade_speed(uint32_t raw) noexcept {
    return static_cast<LayerPopupFadeSpeed>(
        raw <= 3u ? raw : static_cast<uint32_t>(LayerPopupFadeSpeed::Normal));
}

inline constexpr LayerSelectPopupConfig make_popup_config(
    uint32_t anchor_raw,
    uint32_t cursor_side_raw = 0u,
    uint32_t fade_speed_raw  = static_cast<uint32_t>(LayerPopupFadeSpeed::Normal)
) noexcept {
    return LayerSelectPopupConfig{
        clamp_popup_anchor(anchor_raw),
        clamp_cursor_side(cursor_side_raw),
        clamp_fade_speed(fade_speed_raw)
    };
}

inline constexpr LayerPopupFadeTiming resolve_popup_fade_timing(LayerPopupFadeSpeed speed) noexcept {
    switch (speed) {
        case LayerPopupFadeSpeed::VeryFast: return LayerPopupFadeTiming{ 400u,  140u };
        case LayerPopupFadeSpeed::Fast:     return LayerPopupFadeTiming{ 700u,  200u };
        case LayerPopupFadeSpeed::Normal:   return LayerPopupFadeTiming{ kDefaultHoldMs, kDefaultFadeMs };
        case LayerPopupFadeSpeed::Slow:     return LayerPopupFadeTiming{ 2000u, 400u };
        default:                            return LayerPopupFadeTiming{ kDefaultHoldMs, kDefaultFadeMs };
    }
}

inline const wchar_t* popup_layer_kind_label(CspLayerKind kind) noexcept {
    switch (kind) {
        case CspLayerKind::Raster:          return L"Raster";
        case CspLayerKind::Vector:          return L"Vector";
        case CspLayerKind::Layer3D:         return L"3D";
        case CspLayerKind::Text:            return L"Text";
        case CspLayerKind::Folder:          return L"Folder";
        case CspLayerKind::AnimationFolder: return L"Anim Folder";
        case CspLayerKind::FrameBorder:     return L"Frame Border";
        case CspLayerKind::Camera2D:        return L"2D Camera";
        case CspLayerKind::Correction:      return L"Correction";
        case CspLayerKind::Gradient:        return L"Gradient";
        case CspLayerKind::Paper:           return L"Paper";
        case CspLayerKind::SolidFill:       return L"Solid Fill";
        case CspLayerKind::SpeedLine:       return L"Speed Line";
        case CspLayerKind::FileObject:      return L"File Object";
        case CspLayerKind::ImageMaterial:   return L"Image";
        case CspLayerKind::Selection:       return L"Selection";
        case CspLayerKind::Audio:           return L"Audio";
        case CspLayerKind::Unknown:
        default:                            return L"Layer";
    }
}

inline const wchar_t* popup_blend_mode_label(int32_t bm) noexcept {
    switch (bm) {
        case 0:  return L"Normal";
        case 1:  return L"Darken";
        case 2:  return L"Multiply";
        case 3:  return L"Color Burn";
        case 4:  return L"Linear Burn";
        case 5:  return L"Subtract";
        case 6:  return L"Darker Color";
        case 7:  return L"Lighten";
        case 8:  return L"Screen";
        case 9:  return L"Color Dodge";
        case 10: return L"Glow Dodge";
        case 11: return L"Add";
        case 12: return L"Add (Glow)";
        case 13: return L"Lighter Color";
        case 14: return L"Overlay";
        case 15: return L"Soft Light";
        case 16: return L"Hard Light";
        case 17: return L"Vivid Light";
        case 18: return L"Linear Light";
        case 19: return L"Pin Light";
        case 20: return L"Hard Mix";
        case 21: return L"Difference";
        case 22: return L"Exclusion";
        case 23: return L"Hue";
        case 24: return L"Saturation";
        case 25: return L"Color";
        case 26: return L"Brightness";
        case 27: return L"Behind";
        case 29: return L"Behind";
        case 30: return L"Through";
        case 36: return L"Divide";
        default: return L"Custom Blend";
    }
}

inline std::wstring truncate_layer_name(const std::wstring& name, size_t max_chars = 36u) {
    if (max_chars < 4u) max_chars = 4u;
    if (name.size() <= max_chars) return name;
    return name.substr(0, max_chars - 1u) + L"\u2026";
}

// Formats top-down ancestor folder names into a compact breadcrumb (e.g. "LO / RG / A").
// Preserves immediate parent folders first and left-elides distant ancestors with "… / "
// when the chain exceeds max_segments or max_chars.
inline std::wstring format_layer_breadcrumb(
    const std::vector<std::wstring>& ancestors,
    size_t                           max_chars    = 44u,
    size_t                           max_segments = 4u
) {
    if (ancestors.empty() || max_segments == 0u) return {};
    if (max_chars < 8u) max_chars = 8u;

    // Filter out empty segments while preserving order
    std::vector<std::wstring> clean;
    clean.reserve(ancestors.size());
    for (const auto& seg : ancestors) {
        if (!seg.empty()) clean.push_back(seg);
    }
    if (clean.empty()) return {};

    static constexpr wchar_t kSep[]   = L" / ";
    static constexpr size_t  kSepLen  = 3u;
    static constexpr wchar_t kElide[] = L"\u2026 / ";
    static constexpr size_t  kElideLen= 4u;

    // Collect from the immediate parent backward so the nearest folders always stay visible
    std::vector<std::wstring> kept;
    kept.reserve(std::min(clean.size(), max_segments));
    bool elided = false;
    size_t used = 0u;

    for (size_t rev = 0; rev < clean.size(); ++rev) {
        const size_t idx = clean.size() - 1u - rev;
        const std::wstring& seg = clean[idx];
        const bool more_left = (idx > 0u);

        if (kept.size() >= max_segments) {
            elided = true;
            break;
        }

        const size_t add_len = (kept.empty() ? 0u : kSepLen) + seg.size();
        const size_t reserve_elide = more_left ? kElideLen : 0u;

        if (!kept.empty() && (used + add_len + reserve_elide > max_chars)) {
            elided = true;
            break;
        }

        if (kept.empty() && (seg.size() + reserve_elide > max_chars)) {
            const size_t budget = (max_chars > reserve_elide + 3u) ? (max_chars - reserve_elide) : max_chars;
            kept.push_back(truncate_layer_name(seg, budget));
            used = kept.back().size();
            if (more_left) elided = true;
            break;
        }

        kept.push_back(seg);
        used += add_len;
    }

    std::wstring out;
    if (elided) out.append(kElide);
    for (size_t i = kept.size(); i > 0u; --i) {
        if (i < kept.size()) out.append(kSep);
        out.append(kept[i - 1u]);
    }
    return out;
}

// Formats the concise metadata line under the layer name, e.g.:
//   "Raster"
//   "Raster · Multiply · 65% · Clipped"
//   "Vector · Hidden · Editing Mask"
inline std::wstring format_layer_meta_line(const LayerPopupInfo& info) {
    std::wstring out = popup_layer_kind_label(info.kind);
    auto add = [&](const wchar_t* part) {
        if (!part || !part[0]) return;
        out.append(L" \u00B7 ");
        out.append(part);
    };

    if (info.blend_mode != 0) {
        add(popup_blend_mode_label(info.blend_mode));
    }

    const int32_t op = std::clamp(info.opacity_pct, 0, 100);
    if (op < 100) {
        wchar_t op_buf[16]{};
        std::swprintf(op_buf, 16, L"%d%%", op);
        add(op_buf);
    }

    if (!info.visible || !info.effective_vis) {
        add(L"Hidden");
    }

    if (info.editing_mask) {
        add(L"Editing Mask");
    } else if ((info.toggle_flags & kToggleHasMask) != 0u) {
        add(L"Mask");
    }

    if ((info.toggle_flags & kToggleClipped) != 0u) {
        add(L"Clipped");
    }
    if ((info.toggle_flags & kToggleLockLayer) != 0u) {
        add(L"Locked");
    } else if ((info.toggle_flags & kToggleLockTransparent) != 0u) {
        add(L"Lock \u03B1");
    }
    if ((info.toggle_flags & kToggleReference) != 0u) {
        add(L"Ref");
    }
    if ((info.toggle_flags & kToggleDraft) != 0u) {
        add(L"Draft");
    }
    return out;
}

// Pure visibility gate: true ONLY when CSP's Layer palette is genuinely visible on screen.
inline bool is_layer_panel_actually_visible(const LayerPanelVisibilityState& s) noexcept {
    return s.resolved_palette &&
           s.tree_visible &&
           s.pw_window_shown &&
           s.hwnd_visible &&
           s.local_w >= kMinVisiblePanelDimPx &&
           s.local_h >= kMinVisiblePanelDimPx &&
           s.clipped_w >= kMinVisiblePanelDimPx &&
           s.clipped_h >= kMinVisiblePanelDimPx &&
           s.on_screen;
}

// Pure popup trigger gate: requires resolved Layer palette state AND palette currently hidden.
// When resolved_palette == false (e.g. early startup before workspace applies), stays silent
// rather than falsely firing over a visible Layer palette.
inline bool should_show_layer_popup(
    const LayerPanelVisibilityState& s,
    bool                             feature_enabled,
    bool                             live_enabled
) noexcept {
    if (!feature_enabled || !live_enabled) return false;
    if (!s.resolved_palette) return false;
    return !is_layer_panel_actually_visible(s);
}

// Pure deduplication state machine for SetCurrentLayer callbacks.
// Suppresses:
//   - Initial observation on startup/attach (records baseline without popping)
//   - Duplicate callbacks for the same switch (PWCanvasModel::SetCurrentLayer -> PWLayerManager::SetCurrentLayer)
//   - Redundant re-selection of the exact same layer & mask edit state
// Fires on:
//   - Switching to any different layer (by UUID, or pointer fallback if UUID is zero)
//   - Toggling between layer pixels and layer mask on the active layer
inline bool eval_layer_change_dedup(
    LayerChangeDedupState& state,
    const void*            layer_ptr,
    const LayerUuidKey&    uuid,
    bool                   editing_mask
) noexcept {
    if (!layer_ptr) return false;
    if (!state.initialized) {
        state.last_layer_ptr    = layer_ptr;
        state.last_uuid         = uuid;
        state.last_editing_mask = editing_mask;
        state.initialized       = true;
        return false;
    }

    bool changed = false;
    if (uuid.valid() && state.last_uuid.valid()) {
        changed = (uuid != state.last_uuid) || (editing_mask != state.last_editing_mask);
    } else {
        changed = (layer_ptr != state.last_layer_ptr) || (editing_mask != state.last_editing_mask);
    }

    state.last_layer_ptr    = layer_ptr;
    state.last_uuid         = uuid;
    state.last_editing_mask = editing_mask;
    return changed;
}

// Smooth display + quadratic ease-out fade alpha curve in [0..255].
inline uint8_t compute_popup_alpha(
    uint64_t elapsed_ms,
    uint32_t hold_ms = kDefaultHoldMs,
    uint32_t fade_ms = kDefaultFadeMs
) noexcept {
    if (elapsed_ms < static_cast<uint64_t>(hold_ms)) return 255u;
    if (fade_ms == 0u) return 0u;
    const uint64_t fade_elapsed = elapsed_ms - static_cast<uint64_t>(hold_ms);
    if (fade_elapsed >= static_cast<uint64_t>(fade_ms)) return 0u;
    const double u = 1.0 - (static_cast<double>(fade_elapsed) / static_cast<double>(fade_ms));
    const double eased = u * u;
    const int a = static_cast<int>(std::lround(eased * 255.0));
    return static_cast<uint8_t>(std::clamp(a, 0, 255));
}

inline uint8_t compute_popup_alpha(
    uint64_t            elapsed_ms,
    LayerPopupFadeSpeed speed
) noexcept {
    const LayerPopupFadeTiming t = resolve_popup_fade_timing(speed);
    return compute_popup_alpha(elapsed_ms, t.hold_ms, t.fade_ms);
}

// Pure popup placement + monitor work-area clamping.
// Positions the popup cleanly inside the active canvas viewport without blocking
// the user's drawing point (nudges neatly if the cursor sits directly inside the
// anchor zone; flips gracefully to the opposite side when NearCursor clips an edge)
// and clamps strictly inside monitor_work with an 8px margin.
inline RECT compute_popup_rect(
    int32_t              popup_w,
    int32_t              popup_h,
    const RECT&          canvas_screen_rc,
    bool                 has_canvas_rect,
    const POINT&         cursor_pt,
    bool                 has_cursor_pt,
    const RECT&          monitor_work,
    LayerPopupAnchor     anchor      = LayerPopupAnchor::CanvasTopCenter,
    LayerPopupCursorSide cursor_side = LayerPopupCursorSide::Right
) noexcept {
    const int32_t w = std::max<int32_t>(1, popup_w);
    const int32_t h = std::max<int32_t>(1, popup_h);
    constexpr int32_t kEdgePad  = 16;
    constexpr int32_t kClampPad = 8;

    const int32_t min_x = monitor_work.left + kClampPad;
    const int32_t min_y = monitor_work.top + kClampPad;
    const int32_t max_x = std::max<int32_t>(min_x, monitor_work.right - w - kClampPad);
    const int32_t max_y = std::max<int32_t>(min_y, monitor_work.bottom - h - kClampPad);

    const RECT ref = (has_canvas_rect &&
                      (canvas_screen_rc.right - canvas_screen_rc.left) >= 120 &&
                      (canvas_screen_rc.bottom - canvas_screen_rc.top) >= 80)
        ? canvas_screen_rc
        : monitor_work;

    int32_t x = ref.left + kEdgePad;
    int32_t y = ref.top + kEdgePad;

    switch (anchor) {
        case LayerPopupAnchor::CanvasTopCenter: {
            x = ref.left + ((ref.right - ref.left) - w) / 2;
            y = ref.top + kEdgePad;
            // If cursor happens to sit directly inside/near the top-center pill,
            // shift horizontally to the opposite clear third of the canvas so the
            // card never sits under the pen tip.
            if (has_cursor_pt &&
                cursor_pt.x >= x - 24 && cursor_pt.x <= x + w + 24 &&
                cursor_pt.y >= y - 24 && cursor_pt.y <= y + h + 24) {
                const int32_t ref_mid_x = ref.left + (ref.right - ref.left) / 2;
                if (cursor_pt.x >= ref_mid_x) {
                    x = ref.left + kEdgePad;
                } else {
                    x = ref.right - w - kEdgePad;
                }
            }
            break;
        }
        case LayerPopupAnchor::CanvasTopLeft:
            x = ref.left + kEdgePad;
            y = ref.top + kEdgePad;
            break;
        case LayerPopupAnchor::CanvasTopRight:
            x = ref.right - w - kEdgePad;
            y = ref.top + kEdgePad;
            break;
        case LayerPopupAnchor::CanvasBottomLeft:
            x = ref.left + kEdgePad;
            y = ref.bottom - h - kEdgePad;
            break;
        case LayerPopupAnchor::NearCursor: {
            if (has_cursor_pt) {
                switch (cursor_side) {
                    case LayerPopupCursorSide::Right:
                    default: {
                        x = cursor_pt.x + kCursorGapX;
                        y = cursor_pt.y - h / 2;
                        if (x > max_x) {
                            const int32_t alt_x = cursor_pt.x - w - kCursorGapX;
                            if (alt_x >= min_x ||
                                (cursor_pt.x - monitor_work.left) > (monitor_work.right - cursor_pt.x)) {
                                x = alt_x;
                            }
                        }
                        break;
                    }
                    case LayerPopupCursorSide::Left: {
                        x = cursor_pt.x - w - kCursorGapX;
                        y = cursor_pt.y - h / 2;
                        if (x < min_x) {
                            const int32_t alt_x = cursor_pt.x + kCursorGapX;
                            if (alt_x <= max_x ||
                                (monitor_work.right - cursor_pt.x) > (cursor_pt.x - monitor_work.left)) {
                                x = alt_x;
                            }
                        }
                        break;
                    }
                    case LayerPopupCursorSide::Above: {
                        x = cursor_pt.x - w / 2;
                        y = cursor_pt.y - h - kCursorGapAbove;
                        if (y < min_y) {
                            const int32_t alt_y = cursor_pt.y + kCursorGapBelow;
                            if (alt_y <= max_y ||
                                (monitor_work.bottom - cursor_pt.y) > (cursor_pt.y - monitor_work.top)) {
                                y = alt_y;
                            }
                        }
                        break;
                    }
                    case LayerPopupCursorSide::Below: {
                        x = cursor_pt.x - w / 2;
                        y = cursor_pt.y + kCursorGapBelow;
                        if (y > max_y) {
                            const int32_t alt_y = cursor_pt.y - h - kCursorGapAbove;
                            if (alt_y >= min_y ||
                                (cursor_pt.y - monitor_work.top) > (monitor_work.bottom - cursor_pt.y)) {
                                y = alt_y;
                            }
                        }
                        break;
                    }
                }
            }
            break;
        }
        default:
            break;
    }

    x = std::clamp(x, min_x, max_x);
    y = std::clamp(y, min_y, max_y);

    return RECT{ x, y, x + w, y + h };
}

inline RECT compute_popup_rect(
    int32_t                       popup_w,
    int32_t                       popup_h,
    const RECT&                   canvas_screen_rc,
    bool                          has_canvas_rect,
    const POINT&                  cursor_pt,
    bool                          has_cursor_pt,
    const RECT&                   monitor_work,
    const LayerSelectPopupConfig& cfg
) noexcept {
    return compute_popup_rect(
        popup_w, popup_h, canvas_screen_rc, has_canvas_rect,
        cursor_pt, has_cursor_pt, monitor_work, cfg.anchor, cfg.cursor_side
    );
}

// Pure aspect-preserving area-box downsampler from CSP's straight BGRX/Gray + Alpha
// planes into a compact straight-BGRA thumbnail buffer (max_dim x max_dim).
// Returns true iff at least one non-transparent pixel was found.
inline bool downsample_planes_to_thumb(
    const uint8_t*         rgb_plane,
    int32_t                rgb_stride,
    int32_t                rgb_bpp,    // 4 (BGRX) or 1 (Gray)
    const uint8_t*         alpha_plane,
    int32_t                alpha_stride,
    int32_t                alpha_bpp,  // 1 or 0 (opaque)
    int32_t                src_w,
    int32_t                src_h,
    int32_t                max_dim,
    int32_t&               out_w,
    int32_t&               out_h,
    std::vector<uint32_t>& out_bgra
) {
    out_w = 0;
    out_h = 0;
    out_bgra.clear();
    if (!rgb_plane || src_w <= 0 || src_h <= 0 || max_dim <= 0) return false;
    if (rgb_bpp != 4 && rgb_bpp != 1) return false;
    if (alpha_bpp != 0 && (alpha_bpp != 1 || !alpha_plane)) return false;

    if (src_w >= src_h) {
        out_w = std::min(src_w, max_dim);
        out_h = std::max<int32_t>(1, (out_w * src_h + src_w / 2) / src_w);
    } else {
        out_h = std::min(src_h, max_dim);
        out_w = std::max<int32_t>(1, (out_h * src_w + src_h / 2) / src_h);
    }

    out_bgra.resize(static_cast<size_t>(out_w) * static_cast<size_t>(out_h), 0u);
    bool any_visible = false;

    for (int32_t dy = 0; dy < out_h; ++dy) {
        const int32_t sy0 = (dy * src_h) / out_h;
        const int32_t sy1 = std::max<int32_t>(sy0 + 1, ((dy + 1) * src_h) / out_h);
        for (int32_t dx = 0; dx < out_w; ++dx) {
            const int32_t sx0 = (dx * src_w) / out_w;
            const int32_t sx1 = std::max<int32_t>(sx0 + 1, ((dx + 1) * src_w) / out_w);

            uint64_t sum_b = 0, sum_g = 0, sum_r = 0, sum_a = 0;
            uint32_t cnt = 0;
            for (int32_t sy = sy0; sy < sy1; ++sy) {
                const uint8_t* rrow = rgb_plane + static_cast<int64_t>(sy) * rgb_stride;
                const uint8_t* arow = (alpha_bpp == 1) ? (alpha_plane + static_cast<int64_t>(sy) * alpha_stride) : nullptr;
                for (int32_t sx = sx0; sx < sx1; ++sx) {
                    const uint32_t a = arow ? static_cast<uint32_t>(arow[sx]) : 255u;
                    sum_a += a;
                    if (a > 0u) {
                        uint32_t b = 0, g = 0, r = 0;
                        if (rgb_bpp == 4) {
                            b = rrow[sx * 4 + 0];
                            g = rrow[sx * 4 + 1];
                            r = rrow[sx * 4 + 2];
                        } else {
                            b = g = r = rrow[sx];
                        }
                        // Premultiplied accumulation prevents black/white halos around ink edges
                        sum_b += b * a;
                        sum_g += g * a;
                        sum_r += r * a;
                    }
                    ++cnt;
                }
            }
            if (cnt == 0u) continue;
            const uint32_t avg_a = static_cast<uint32_t>((sum_a + cnt / 2u) / cnt);
            if (avg_a > 0u) {
                any_visible = true;
                const uint32_t out_b = static_cast<uint32_t>(std::min<uint64_t>(255ULL, (sum_b + sum_a / 2ULL) / sum_a));
                const uint32_t out_g = static_cast<uint32_t>(std::min<uint64_t>(255ULL, (sum_g + sum_a / 2ULL) / sum_a));
                const uint32_t out_r = static_cast<uint32_t>(std::min<uint64_t>(255ULL, (sum_r + sum_a / 2ULL) / sum_a));
                out_bgra[static_cast<size_t>(dy) * static_cast<size_t>(out_w) + static_cast<size_t>(dx)] =
                    out_b | (out_g << 8) | (out_r << 16) | (avg_a << 24);
            }
        }
    }

    if (!any_visible) {
        out_w = 0;
        out_h = 0;
        out_bgra.clear();
        return false;
    }
    return true;
}

} // namespace layer_popup_util

// ============================================================================
// PART 2: Live CSP Layer Selection Quick-Preview Popup Engine
// ============================================================================

class LayerSelectPopup {
public:
    struct StatsSnapshot {
        uint64_t popups_shown             = 0;
        uint64_t suppressed_panel_visible = 0;
        uint64_t suppressed_same_layer    = 0;
        uint64_t suppressed_unfocused     = 0;
        uint64_t thumbs_rendered          = 0;
        uint64_t icons_rendered           = 0;
        bool     last_panel_visible       = false;
        // v3.8.4 diagnostic counters (appended; existing fields unchanged)
        uint64_t suppressed_unresolved    = 0;
        uint64_t suppressed_disabled      = 0;
        uint64_t probe_id_failed          = 0;
        uint64_t read_info_failed         = 0;
        uint64_t present_failed           = 0;
        bool     last_resolved_palette    = false;
    };

    static constexpr size_t kTileAccBufBytes = 0x180u; // CSP 5.2.1.0 TileAcc::Ctor writes through +0x138

    void init(uint8_t* exe_base) noexcept {
        shutting_down_.store(false, std::memory_order_release);
        active_hold_ms_.store(layer_popup_util::kDefaultHoldMs, std::memory_order_relaxed);
        active_fade_ms_.store(layer_popup_util::kDefaultFadeMs, std::memory_order_relaxed);
        exe_base_ = exe_base;
        rebind_symbols();
        sync_theme();
        std::lock_guard<std::mutex> lk(dedup_mu_);
        dedup_ = LayerChangeDedupState{};
    }

    void rebind_symbols() noexcept {
        fn_sp_dtor_        = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
        fn_pwstr_ctor_     = g_sym_table.helper_fn<PWStrCtorFn>("PWString::CtorAscii");
        fn_pwstr_dtor_     = g_sym_table.helper_fn<Void1Fn>("PWString::Dtor");
        fn_dock_find_      = g_sym_table.helper_fn<DockFindEntryFn>("DockWindowManager::FindEntry");
        fn_view_is_vis_    = g_sym_table.helper_fn<PWViewIsVisFn>("PWView::IsTreeVisible");
        fn_view_get_root_  = g_sym_table.helper_fn<PWViewGetRootFn>("PWView::GetRootView");
        fn_view_loc_rect_  = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
        fn_view_conv_win_  = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");
        fn_is_passthrough_ = g_sym_table.helper_fn<LayerIsPassFn>("PWLayer::IsPassthrough");
        fn_get_prop_color_ = g_sym_table.helper_fn<GetPropColorFn>("PropBag::GetColor");
        fn_lock_ctor_      = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_      = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_rect_      = g_sym_table.helper_fn<LockRectFn>("TileAcc::LockRect");
        fn_lock_seek_      = g_sym_table.helper_fn<LockSeekFn>("TileAcc::Seek");
        fn_rgb_ptr_        = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetRgbPtr");
        fn_alpha_ptr_      = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetAlphaPtr");
        fn_rgb_stride_     = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbStride");
        fn_alpha_stride_   = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaStride");
        fn_rgb_bpp_        = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetRgbBpp");
        fn_alpha_bpp_      = g_sym_table.helper_fn<Int1Fn>("TileAcc::GetAlphaBpp");
    }

    void sync_theme() noexcept {
        if (!exe_base_) return;
        const CspThemePalette nt = query_csp_theme(exe_base_);
        std::lock_guard<std::mutex> lk(ui_mu_);
        theme_ = nt;
    }

    // Track active canvas window & viewport client rect (called cheaply on large canvas blits).
    void note_canvas_viewport(HWND blit_hwnd, int32_t x, int32_t y, int32_t w, int32_t h) noexcept {
        if (!blit_hwnd || w < 120 || h < 80) return;
        canvas_hwnd_.store(blit_hwnd, std::memory_order_relaxed);
        canvas_vx_.store(x, std::memory_order_relaxed);
        canvas_vy_.store(y, std::memory_order_relaxed);
        canvas_vw_.store(w, std::memory_order_relaxed);
        canvas_vh_.store(h, std::memory_order_relaxed);
        has_canvas_vp_.store(true, std::memory_order_release);
    }

    void note_owner_hwnd(HWND owner) noexcept {
        if (owner && IsWindow(owner)) {
            owner_hwnd_.store(owner, std::memory_order_relaxed);
        }
    }

    // Immediately cancel pending show & hide floating popup (safe from any thread!)
    void hide_now(DWORD ui_tid = 0) noexcept {
        {
            std::lock_guard<std::mutex> lk(pending_mu_);
            has_pending_ = false;
        }
        hide_if_visible_safe(ui_tid);
    }

    bool is_popup_visible() const noexcept {
        return is_visible_.load(std::memory_order_acquire);
    }

    // Main entry point wired into PWCanvasModel::SetCurrentLayer & PWLayerManager::SetCurrentLayer
    // (called AFTER original CSP SetCurrentLayer completes so selection/mask flags are up to date).
    void on_layer_selected(
        const void*                   pw_layer,
        DWORD                         ui_tid,
        bool                          feature_enabled,
        bool                          live_enabled,
        const LayerSelectPopupConfig& cfg
    ) noexcept {
        if (!pw_layer || shutting_down_.load(std::memory_order_acquire) ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::LayerPopup)) {
            return;
        }
        (void)crash_shield_call(ShieldEngine::LayerPopup, "layer_popup_select", [&]() {
            on_layer_selected_impl(pw_layer, ui_tid, feature_enabled, live_enabled, cfg);
        });
    }

    void on_layer_selected_impl(
        const void*                   pw_layer,
        DWORD                         ui_tid,
        bool                          feature_enabled,
        bool                          live_enabled,
        const LayerSelectPopupConfig& cfg
    ) {
        if (!pw_layer || shutting_down_.load(std::memory_order_acquire)) return;

        // 1. Read lightweight layer identity + mask edit state first (even when panel is visible,
        //    so dedup tracks the true current layer and won't spuriously pop on later state changes).
        LayerUuidKey uuid{};
        bool editing_mask = false;
        bool is_doc_root  = false;
        if (!probe_layer_identity_seh(reinterpret_cast<const uint8_t*>(pw_layer), uuid, editing_mask, is_doc_root)) {
            stat_probe_id_failed_.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }
        if (is_doc_root) return;

        bool changed = false;
        {
            std::lock_guard<std::mutex> lk(dedup_mu_);
            changed = layer_popup_util::eval_layer_change_dedup(dedup_, pw_layer, uuid, editing_mask);
        }
        if (!changed) {
            stat_suppressed_same_.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }

        if (!feature_enabled || !live_enabled) {
            stat_suppressed_disabled_.fetch_add(1ULL, std::memory_order_relaxed);
            hide_now(ui_tid);
            return;
        }

        // 2. Only show while Clip Studio Paint is the active foreground process.
        if (!is_csp_foreground()) {
            stat_suppressed_unfocused_.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }

        // 3. Probe CSP's real Layer palette ("palettekindlayerorder") visibility state.
        const LayerPanelVisibilityState vis_state = probe_layer_panel_visibility();
        last_resolved_palette_.store(vis_state.resolved_palette, std::memory_order_relaxed);
        last_panel_visible_.store(layer_popup_util::is_layer_panel_actually_visible(vis_state),
                                  std::memory_order_relaxed);

        if (!layer_popup_util::should_show_layer_popup(vis_state, feature_enabled, live_enabled)) {
            if (vis_state.resolved_palette) {
                stat_suppressed_panel_vis_.fetch_add(1ULL, std::memory_order_relaxed);
            } else {
                stat_suppressed_unresolved_.fetch_add(1ULL, std::memory_order_relaxed);
            }
            // If the popup was currently fading out and the user just reopened the Layer panel, hide it cleanly.
            hide_if_visible_safe(ui_tid);
            return;
        }

        // 4. Extract full layer metadata + compact mipmap thumbnail (<0.1ms, SEH-guarded).
        LayerPopupInfo info{};
        if (!read_layer_popup_info_safe(reinterpret_cast<const uint8_t*>(pw_layer), info)) {
            stat_read_info_failed_.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }

        // Record diagnostic UTF-8 layer name
        {
            char u8[128]{};
            if (!info.name.empty()) {
                WideCharToMultiByte(CP_UTF8, 0, info.name.c_str(), -1, u8, static_cast<int>(sizeof(u8)), nullptr, nullptr);
            }
            std::lock_guard<std::mutex> lk(diag_mu_);
            std::memcpy(last_layer_utf8_, u8, sizeof(u8));
        }

        // 5. Display / update in-place on UI thread (zero focus steal, zero flicker).
        const DWORD cur_tid = GetCurrentThreadId();
        if (ui_tid == 0 || cur_tid == ui_tid) {
            present_popup_on_ui_thread(std::move(info), cfg);
        } else {
            HWND h = popup_hwnd_.load(std::memory_order_acquire);
            if (h && IsWindow(h)) {
                {
                    std::lock_guard<std::mutex> lk(pending_mu_);
                    pending_info_ = std::move(info);
                    pending_cfg_  = cfg;
                    has_pending_  = true;
                }
                PostMessageW(h, kMsgShowPending, 0, 0);
            } else {
                stat_present_failed_.fetch_add(1ULL, std::memory_order_relaxed);
            }
        }
    }

    // Backward-compatible overload accepting individual placement/fade arguments.
    void on_layer_selected(
        const void*          pw_layer,
        DWORD                ui_tid,
        bool                 feature_enabled,
        bool                 live_enabled,
        LayerPopupAnchor     anchor      = LayerPopupAnchor::CanvasTopCenter,
        LayerPopupCursorSide cursor_side = LayerPopupCursorSide::Right,
        LayerPopupFadeSpeed  fade_speed  = LayerPopupFadeSpeed::Normal
    ) noexcept {
        LayerSelectPopupConfig cfg{};
        cfg.anchor      = anchor;
        cfg.cursor_side = cursor_side;
        cfg.fade_speed  = fade_speed;
        on_layer_selected(pw_layer, ui_tid, feature_enabled, live_enabled, cfg);
    }

    // Safe live probe exposed for diagnostics / verification.
    LayerPanelVisibilityState probe_layer_panel_visibility() const noexcept {
        LayerPanelVisibilityState out{};
        if (!exe_base_) return out;

        void* ur_app = get_ur_app_seh();
        if (!ur_app) return out;

        void* layer_view = find_layer_palette_view_seh(ur_app);
        if (!layer_view) return out;

        HWND host_hwnd = nullptr;
        int32_t win_rc[4]{ 0, 0, 0, 0 };
        int32_t clipped_rc[4]{ 0, 0, 0, 0 };
        bool tree_vis = false;
        bool pw_win_vis = false;
        int32_t loc_w = 0, loc_h = 0;

        if (!query_palette_view_state_seh(layer_view, host_hwnd, loc_w, loc_h, win_rc, clipped_rc, tree_vis, pw_win_vis)) {
            return out;
        }
        out.resolved_palette = true;

        out.tree_visible    = tree_vis;
        out.pw_window_shown = pw_win_vis;
        out.local_w         = loc_w;
        out.local_h         = loc_h;
        out.clipped_w       = std::max<int32_t>(0, clipped_rc[2] - clipped_rc[0]);
        out.clipped_h       = std::max<int32_t>(0, clipped_rc[3] - clipped_rc[1]);

        if (host_hwnd && IsWindow(host_hwnd)) {
            out.hwnd_visible = (IsWindowVisible(host_hwnd) != FALSE) && (IsIconic(host_hwnd) == FALSE);
            if (out.hwnd_visible) {
                RECT wr{};
                if (GetWindowRect(host_hwnd, &wr) &&
                    (wr.right - wr.left) >= 32 && (wr.bottom - wr.top) >= 32) {
                    POINT tl{ clipped_rc[0], clipped_rc[1] };
                    POINT br{ clipped_rc[2], clipped_rc[3] };
                    ClientToScreen(host_hwnd, &tl);
                    ClientToScreen(host_hwnd, &br);
                    RECT screen_rc{ tl.x, tl.y, br.x, br.y };
                    if (screen_rc.right > screen_rc.left && screen_rc.bottom > screen_rc.top) {
                        out.on_screen = (MonitorFromRect(&screen_rc, MONITOR_DEFAULTTONULL) != nullptr);
                    }
                }
            }
        }
        return out;
    }

    // Clean teardown for hot-reload deactivate & DLL_PROCESS_DETACH.
    void shutdown(bool process_terminating = false) noexcept {
        shutting_down_.store(true, std::memory_order_release);
        if (process_terminating) {
            popup_hwnd_.store(nullptr, std::memory_order_release);
            return;
        }

        HWND h = popup_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (h && IsWindow(h)) {
            const DWORD wtid = GetWindowThreadProcessId(h, nullptr);
            if (wtid == GetCurrentThreadId()) {
                KillTimer(h, kFadeTimerId);
                DestroyWindow(h);
            } else {
                DWORD_PTR dummy = 0;
                SendMessageTimeoutW(h, kMsgDestroySelf, 0, 0,
                                    SMTO_ABORTIFHUNG | SMTO_NORMAL, 250, &dummy);
            }
        }

        {
            std::lock_guard<std::mutex> lk(ui_mu_);
            release_gdi_resources_locked();
            if (cls_registered_ && cls_name_[0] && cls_hmod_) {
                UnregisterClassW(cls_name_, cls_hmod_);
                cls_registered_ = false;
            }
        }

        is_visible_.store(false, std::memory_order_release);
    }

    StatsSnapshot stats() const noexcept {
        StatsSnapshot s{};
        s.popups_shown             = stat_popups_shown_.load(std::memory_order_relaxed);
        s.suppressed_panel_visible = stat_suppressed_panel_vis_.load(std::memory_order_relaxed);
        s.suppressed_same_layer    = stat_suppressed_same_.load(std::memory_order_relaxed);
        s.suppressed_unfocused     = stat_suppressed_unfocused_.load(std::memory_order_relaxed);
        s.thumbs_rendered          = stat_thumbs_rendered_.load(std::memory_order_relaxed);
        s.icons_rendered           = stat_icons_rendered_.load(std::memory_order_relaxed);
        s.last_panel_visible       = last_panel_visible_.load(std::memory_order_relaxed);
        s.suppressed_unresolved    = stat_suppressed_unresolved_.load(std::memory_order_relaxed);
        s.suppressed_disabled      = stat_suppressed_disabled_.load(std::memory_order_relaxed);
        s.probe_id_failed          = stat_probe_id_failed_.load(std::memory_order_relaxed);
        s.read_info_failed         = stat_read_info_failed_.load(std::memory_order_relaxed);
        s.present_failed           = stat_present_failed_.load(std::memory_order_relaxed);
        s.last_resolved_palette    = last_resolved_palette_.load(std::memory_order_relaxed);
        return s;
    }

    void copy_last_layer_utf8(char* dst, size_t cap) const noexcept {
        if (!dst || cap == 0) return;
        std::lock_guard<std::mutex> lk(diag_mu_);
        strncpy_s(dst, cap, last_layer_utf8_, _TRUNCATE);
    }

    uint32_t active_hold_ms() const noexcept { return active_hold_ms_.load(std::memory_order_relaxed); }
    uint32_t active_fade_ms() const noexcept { return active_fade_ms_.load(std::memory_order_relaxed); }

    // Pure offscreen DIB render smoke-test helper (creates ZERO windows; safe for headless unit tests).
    bool test_render_card_offscreen(
        const LayerPopupInfo&  info,
        const CspThemePalette& theme,
        int32_t&               out_w,
        int32_t&               out_h,
        uint8_t&               out_interior_alpha,
        uint8_t&               out_corner_alpha,
        uint32_t&              out_accent_pixel
    ) noexcept {
        out_w = out_h = 0;
        out_interior_alpha = 0u;
        out_corner_alpha   = 255u;
        out_accent_pixel   = 0u;
        std::lock_guard<std::mutex> lk(ui_mu_);
        theme_ = theme;
        if (!render_card_to_dib_locked(info, out_w, out_h) || !dib_bits_ || out_w <= 0 || out_h <= 0) {
            return false;
        }
        const int32_t mid_x = out_w / 2;
        const int32_t mid_y = out_h / 2;
        out_interior_alpha = static_cast<uint8_t>((dib_bits_[static_cast<size_t>(mid_y) * static_cast<size_t>(dib_w_) + static_cast<size_t>(mid_x)] >> 24) & 0xFFu);
        out_corner_alpha   = static_cast<uint8_t>((dib_bits_[0] >> 24) & 0xFFu);
        const int32_t ax   = kShadowPad + 3;
        const int32_t ay   = kShadowPad + 12;
        if (ax < out_w && ay < out_h) {
            out_accent_pixel = dib_bits_[static_cast<size_t>(ay) * static_cast<size_t>(dib_w_) + static_cast<size_t>(ax)];
        }
        return true;
    }

private:
    static constexpr UINT     kFadeTimerId    = 0x7351u;
    static constexpr UINT     kFadeTickMs     = 16u;
    static constexpr UINT     kMsgShowPending = WM_APP + 0x51u;
    static constexpr UINT     kMsgHideSelf    = WM_APP + 0x52u;
    static constexpr UINT     kMsgDestroySelf = WM_APP + 0x53u;

    static constexpr int32_t  kShadowPad      = 5;
    static constexpr int32_t  kCardRadius     = 4;
    static constexpr int32_t  kAccentBarW     = 3;
    static constexpr int32_t  kPreviewBox     = 36;
    static constexpr int32_t  kMinCardW       = 196;
    static constexpr int32_t  kMaxCardW       = 364;

    using Void1Fn         = void(__fastcall*)(void*);
    using Int1Fn          = int32_t(__fastcall*)(void*);
    using Ptr1Fn          = uint8_t*(__fastcall*)(void*);
    using PWStrCtorFn     = void*(__fastcall*)(void* pwstr, const char* ascii);
    using DockFindEntryFn = void**(__fastcall*)(void* dock_mgr, void* out_iter, const void* key_pwstr);
    using PWViewIsVisFn   = int32_t(__fastcall*)(void* view);
    using PWViewGetRootFn = BoostSharedPtr*(__fastcall*)(void* view, BoostSharedPtr* out_root);
    using PWViewLocRectFn = void(__fastcall*)(void* view, int32_t out_rc[4]);
    using PWViewConvWinFn = void(__fastcall*)(void* view, int32_t out_rc[4], const int32_t in_rc[4]);
    using LayerIsPassFn   = int32_t(__fastcall*)(void* layer);
    using GetPropColorFn  = void(__fastcall*)(void* layer, uint32_t prop_id, uint32_t out_rgb[3]);
    using LockCtorFn      = void(__fastcall*)(void* acc, void* offscreen);
    using LockRectFn      = int32_t(__fastcall*)(void* acc, int32_t mode, const int32_t rect[4]);
    using LockSeekFn      = int32_t(__fastcall*)(void* acc, int32_t x, int32_t y);

    static bool is_csp_foreground() noexcept {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        return pid == GetCurrentProcessId();
    }

    void* get_ur_app_seh() const noexcept {
        if (!exe_base_) return nullptr;
        void* ur_app = nullptr;
        __try {
            const uint64_t rva = g_sym_table.global_rva("PWAppContextPtr");
            if (!rva) return nullptr;
            // PWAppContextPtr is a global pointer slot holding PWAppContext*; [PWAppContext* + 0] is URApplication*.
            // (Same 2-deref chain as csp_native_palette_host.hpp & expanded_auto_actions.hpp — NOT 3 derefs!)
            const auto* ctx_slot = reinterpret_cast<void* const*>(exe_base_ + rva);
            void* const app_ctx  = ctx_slot ? *ctx_slot : nullptr;
            if (app_ctx && reinterpret_cast<uintptr_t>(app_ctx) >= 0x10000ULL) {
                void* const candidate = *reinterpret_cast<void* const*>(app_ctx);
                if (candidate && reinterpret_cast<uintptr_t>(candidate) >= 0x10000ULL) {
                    ur_app = candidate;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ur_app = nullptr;
        }
        return ur_app;
    }

    // Resolves URLayerOrderView* ("palettekindlayerorder") from URApp.dock_mgr.
    // Primary path uses DockWindowManager::FindEntry; fallback scans the dock_mgr
    // hash buckets directly (verified on CSP 5.2.1.0: nbuckets @ +0x28, buckets @ +0x30).
    void* find_layer_palette_view_seh(void* ur_app) const noexcept {
        if (!ur_app || g_csp_structs.urapp_dock_mgr == kMissingOffset) return nullptr;
        void* dock_mgr = reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_dock_mgr;

        if (fn_dock_find_ && fn_pwstr_ctor_ && fn_pwstr_dtor_) {
            void* view = nullptr;
            __try {
                alignas(16) uint8_t key_str[0x40]{};
                fn_pwstr_ctor_(key_str, "palettekindlayerorder");
                alignas(8) uint8_t iter_buf[0x28]{};
                void** res = fn_dock_find_(dock_mgr, iter_buf, key_str);
                fn_pwstr_dtor_(key_str);

                const auto* entry = (res && *res) ? reinterpret_cast<const uint8_t*>(*res) : nullptr;
                if (entry && reinterpret_cast<uintptr_t>(entry) >= 0x10000ULL) {
                    wchar_t verify_key[64]{};
                    size_t vklen = 0;
                    if (read_pwstring_pod_seh(entry + 0x08, verify_key, 64, vklen) &&
                        vklen == 21u && std::wcscmp(verify_key, L"palettekindlayerorder") == 0) {
                        void* vpx = *reinterpret_cast<void* const*>(entry + 0x38);
                        const auto* vctrl = *reinterpret_cast<const uint8_t* const*>(entry + 0x40);
                        if (vpx && vctrl &&
                            reinterpret_cast<uintptr_t>(vpx) >= 0x10000ULL &&
                            reinterpret_cast<uintptr_t>(vctrl) >= 0x10000ULL &&
                            *reinterpret_cast<const int32_t*>(vctrl + 0x08) > 0) {
                            view = vpx;
                        }
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                view = nullptr;
            }
            if (view) return view;
        }

        // Pure read-only fallback bucket scan (zero CSP function calls)
        void* view = nullptr;
        __try {
            const auto* dm = reinterpret_cast<const uint8_t*>(dock_mgr);
            const uint64_t nbuckets = *reinterpret_cast<const uint64_t*>(dm + 0x28);
            const auto* buckets = *reinterpret_cast<const uint8_t* const* const*>(dm + 0x30);
            if (!buckets || nbuckets == 0 || nbuckets > 1024) return nullptr;

            wchar_t key_buf[64]{};
            for (uint64_t bi = 0; bi < nbuckets; ++bi) {
                const uint8_t* node = buckets[bi];
                int guard = 0;
                while (node && reinterpret_cast<uintptr_t>(node) >= 0x10000ULL && ++guard <= 64) {
                    size_t klen = 0;
                    if (read_pwstring_pod_seh(node + 0x08, key_buf, 64, klen) &&
                        klen == 21u && std::wcscmp(key_buf, L"palettekindlayerorder") == 0) {
                        void* vpx = *reinterpret_cast<void* const*>(node + 0x38);
                        const auto* vctrl = *reinterpret_cast<const uint8_t* const*>(node + 0x40);
                        if (vpx && vctrl && *reinterpret_cast<const int32_t*>(vctrl + 0x08) > 0) {
                            view = vpx;
                        }
                        break;
                    }
                    node = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
                }
                if (view) break;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            view = nullptr;
        }
        return view;
    }

    // Walks URLayerOrderView up through PWModalModeView -> PWBooth -> PWDock ->
    // PWDockContainer -> ... -> PWSash -> PWWindow -> HWND, computing BOTH exact
    // tree visibility AND ancestor-clipped client rect (catches collapsed 14px strips
    // and 0px rolled-up floating palettes even when [view+0xCC] == 1!).
    bool query_palette_view_state_seh(
        void*    view,
        HWND&    out_host_hwnd,
        int32_t& out_local_w,
        int32_t& out_local_h,
        int32_t  out_win_rc[4],
        int32_t  out_clipped_rc[4],
        bool&    out_tree_vis,
        bool&    out_pw_win_vis
    ) const noexcept {
        out_host_hwnd  = nullptr;
        out_local_w    = 0;
        out_local_h    = 0;
        out_tree_vis   = false;
        out_pw_win_vis = false;
        for (int i = 0; i < 4; ++i) {
            out_win_rc[i]     = 0;
            out_clipped_rc[i] = 0;
        }
        if (!view || reinterpret_cast<uintptr_t>(view) < 0x10000ULL) return false;

        bool ok = false;
        BoostSharedPtr root_sp{};
        __try {
            const auto* v = reinterpret_cast<const uint8_t*>(view);

            // 1. Read view local rect via official PWView::GetLocalRect if bound, else [view+0xB0]
            int32_t loc_rc[4]{ 0, 0, 0, 0 };
            if (fn_view_loc_rect_) {
                fn_view_loc_rect_(view, loc_rc);
                out_local_w = loc_rc[2] - loc_rc[0];
                out_local_h = loc_rc[3] - loc_rc[1];
            } else {
                const auto* b0 = reinterpret_cast<const int32_t*>(v + 0xB0);
                out_local_w = b0[2] - b0[0];
                out_local_h = b0[3] - b0[1];
                loc_rc[2] = out_local_w;
                loc_rc[3] = out_local_h;
            }

            // 2. Tree visibility via PWView::IsTreeVisible (or lock-free [cur+0xCC] walk below)
            bool tree_vis = fn_view_is_vis_ ? (fn_view_is_vis_(view) != 0)
                                            : (*reinterpret_cast<const int32_t*>(v + 0xCC) != 0);

            // 3. Walk parent PWView chain up to root PWSash, clipping bounds at EVERY container!
            //    This catches collapsed dock bars (e.g. PWDockContainer width=14px) and shaded
            //    floating titlebars (height=0px) even when PWView::IsTreeVisible returns 1!
            bool clipped_empty = (out_local_w <= 0 || out_local_h <= 0);
            int32_t cl = 0, ct = 0, cr = clipped_empty ? 0 : out_local_w, cb = clipped_empty ? 0 : out_local_h;
            const uint8_t* cur  = v;
            const uint8_t* root = v;
            for (int depth = 0; depth < 32 && cur; ++depth) {
                if (*reinterpret_cast<const int32_t*>(cur + 0xCC) == 0) {
                    tree_vis = false;
                }
                if (!clipped_empty) {
                    const auto* rc = reinterpret_cast<const int32_t*>(cur + 0xB0);
                    cl += rc[0];
                    cr += rc[0];
                    ct += rc[1];
                    cb += rc[1];
                }
                root = cur;

                const auto* pctrl = *reinterpret_cast<const uint8_t* const*>(cur + 0x30);
                const auto* ppx   = *reinterpret_cast<const uint8_t* const*>(cur + 0x28);
                if (!pctrl || !ppx || reinterpret_cast<uintptr_t>(pctrl) < 0x10000ULL ||
                    reinterpret_cast<uintptr_t>(ppx) < 0x10000ULL) {
                    break;
                }
                if (*reinterpret_cast<const int32_t*>(pctrl + 0x08) <= 0) break;

                if (!clipped_empty) {
                    const auto* prc = reinterpret_cast<const int32_t*>(ppx + 0xB0);
                    const int32_t pw = prc[2] - prc[0];
                    const int32_t ph = prc[3] - prc[1];
                    if (cl < 0)  cl = 0;
                    if (ct < 0)  ct = 0;
                    if (cr > pw) cr = pw;
                    if (cb > ph) cb = ph;
                    if (cl >= cr || ct >= cb) {
                        clipped_empty = true;
                        cl = cr = ct = cb = 0;
                    }
                }
                cur = ppx;
            }

            if (fn_view_conv_win_) {
                fn_view_conv_win_(view, out_win_rc, loc_rc);
            } else {
                out_win_rc[0] = cl;
                out_win_rc[1] = ct;
                out_win_rc[2] = cr;
                out_win_rc[3] = cb;
            }
            out_clipped_rc[0] = cl;
            out_clipped_rc[1] = ct;
            out_clipped_rc[2] = cr;
            out_clipped_rc[3] = cb;
            out_tree_vis      = tree_vis;

            // 4. Resolve root PWSash -> PWWindow -> OSWindow -> Win32 HWND
            //    Guard with PWSash vtable when known so a detached palette never reads +0x240 on a non-PWSash!
            const uint8_t* rv = root;
            if (fn_view_get_root_ && fn_sp_dtor_) {
                fn_view_get_root_(view, &root_sp);
                if (root_sp.ptr) {
                    rv = reinterpret_cast<const uint8_t*>(root_sp.ptr);
                }
            }
            const uint64_t sash_vt_rva = g_sym_table.vtable_rva("PWSash");
            const void* const sash_vt  = (exe_base_ && sash_vt_rva)
                ? static_cast<const void*>(exe_base_ + sash_vt_rva)
                : nullptr;
            const bool is_sash = rv && reinterpret_cast<uintptr_t>(rv) >= 0x10000ULL &&
                (!sash_vt || *reinterpret_cast<const void* const*>(rv) == sash_vt);
            if (is_sash && g_csp_structs.pwsash_win_px != kMissingOffset &&
                g_csp_structs.pwsash_win_ctrl != kMissingOffset) {
                const auto* pw_win  = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_px);
                const auto* pw_ctrl = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_ctrl);
                if (pw_win && pw_ctrl &&
                    reinterpret_cast<uintptr_t>(pw_win) >= 0x10000ULL &&
                    reinterpret_cast<uintptr_t>(pw_ctrl) >= 0x10000ULL &&
                    *reinterpret_cast<const int32_t*>(pw_ctrl + 0x08) > 0) {
                    out_pw_win_vis = (*reinterpret_cast<const int32_t*>(pw_win + 0x18) != 0);
                    const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + 0x20);
                    if (os_win && reinterpret_cast<uintptr_t>(os_win) >= 0x10000ULL) {
                        out_host_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
                    }
                }
            }
            ok = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        if ((root_sp.ptr || root_sp.ctrl) && fn_sp_dtor_) {
            __try { fn_sp_dtor_(&root_sp); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return ok;
    }

    static bool probe_layer_identity_seh(
        const uint8_t* layer,
        LayerUuidKey&  out_uuid,
        bool&          out_editing_mask,
        bool&          out_is_doc_root
    ) noexcept {
        out_uuid         = LayerUuidKey{};
        out_editing_mask = false;
        out_is_doc_root  = false;
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        if (g_csp_structs.pwlayer_uuid_lo == kMissingOffset ||
            g_csp_structs.pwlayer_uuid_hi == kMissingOffset ||
            g_csp_structs.pwlayer_folder_flags == kMissingOffset ||
            g_csp_structs.pwlayer_parent_px == kMissingOffset ||
            g_csp_structs.pwlayer_parent_ctrl == kMissingOffset) {
            return false;
        }
        __try {
            out_uuid.lo = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_lo);
            out_uuid.hi = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_hi);
            const bool has_mask = (*reinterpret_cast<const void* const*>(layer + 0x98) != nullptr);
            const uint32_t sel_bits = *reinterpret_cast<const uint32_t*>(layer + 0x16C);
            out_editing_mask = has_mask && ((sel_bits & 0x02u) != 0u);

            // Detect internal document root layer: folder with no parent and empty name
            const bool is_fld = ((*reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags) & 1u) != 0u);
            const auto* ppn = *reinterpret_cast<const uint8_t* const*>(layer + g_csp_structs.pwlayer_parent_ctrl);
            const auto* ppx = *reinterpret_cast<const uint8_t* const*>(layer + g_csp_structs.pwlayer_parent_px);
            const bool has_parent = (ppn && ppx &&
                                     reinterpret_cast<uintptr_t>(ppn) >= 0x10000ULL &&
                                     reinterpret_cast<uintptr_t>(ppx) >= 0x10000ULL &&
                                     *reinterpret_cast<const int32_t*>(ppn + 0x08) > 0);
            if (!has_parent && is_fld) {
                const int32_t name_len = *reinterpret_cast<const int32_t*>(layer + 0x130 + 0x18);
                if (name_len == 0) {
                    out_is_doc_root = true;
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    struct RawLayerPopupPod {
        LayerUuidKey  uuid{};
        wchar_t       name_buf[160]{};
        size_t        name_len = 0;
        static constexpr int kMaxAnc = 10;
        wchar_t       anc_buf[kMaxAnc][96]{};
        size_t        anc_len[kMaxAnc]{};
        int           anc_count = 0;
        CspLayerKind  kind            = CspLayerKind::Unknown;
        int32_t       opacity_pct     = 100;
        int32_t       blend_mode      = 0;
        bool          visible         = true;
        bool          effective_vis   = true;
        bool          has_palette_col = false;
        COLORREF      palette_color   = 0;
        LayerColorTag color_tag       = LayerColorTag::None;
        uint32_t      toggle_flags    = 0;
        bool          editing_mask    = false;
        bool          mask_enabled    = false;
        bool          is_folder       = false;
        bool          has_paper_rgb   = false;
        COLORREF      paper_rgb       = RGB(255, 255, 255);
        const uint8_t* compact_off    = nullptr; // Optional 1-tile clean mipmap PWOffscreen
        int32_t        compact_w      = 0;
        int32_t        compact_h      = 0;
    };

    bool read_layer_popup_pod_seh(const uint8_t* layer, RawLayerPopupPod& out) const noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        if (g_csp_structs.pwlayer_uuid_lo == kMissingOffset ||
            g_csp_structs.pwlayer_uuid_hi == kMissingOffset ||
            g_csp_structs.pwlayer_folder_flags < 0x14u ||
            g_csp_structs.pwlayer_folder_flags == kMissingOffset ||
            g_csp_structs.pwlayer_parent_px == kMissingOffset ||
            g_csp_structs.pwlayer_parent_ctrl == kMissingOffset) {
            return false;
        }
        __try {
            out.uuid.lo = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_lo);
            out.uuid.hi = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_hi);
            out.kind    = classify_pw_layer_kind(layer);
            read_pwstring_pod_seh(layer + 0x130, out.name_buf, 160, out.name_len);

            const uint32_t vis_bits  = *reinterpret_cast<const uint32_t*>(layer + 0x170);
            const uint32_t sel_bits  = *reinterpret_cast<const uint32_t*>(layer + 0x16C);
            const uint32_t lock_bits = *reinterpret_cast<const uint32_t*>(layer + 0x174);
            const uint32_t clip_bits = *reinterpret_cast<const uint32_t*>(layer + 0x178);
            const int32_t  raw_op    = std::clamp(*reinterpret_cast<const int32_t*>(layer + 0x1A0), 0, 256);

            out.opacity_pct   = (raw_op * 100 + 128) / 256;
            out.visible       = (vis_bits & 0x01u) != 0u;
            out.effective_vis = out.visible;
            out.is_folder     = ((*reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags) & 1u) != 0u);
            out.blend_mode    = *reinterpret_cast<const int32_t*>(layer + 0x1A4);
            if (out.is_folder && out.blend_mode == 0 && fn_is_passthrough_) {
                if (fn_is_passthrough_(const_cast<uint8_t*>(layer)) != 0) {
                    out.blend_mode = 30; // Through
                }
            }

            // Verified 5.2.1.0 palette color offset (folder_flags - 0x14 -> 0x1B0; RGB high bytes +7/+B/+F)
            const uint32_t pal_off = g_csp_structs.pwlayer_folder_flags - 0x14u;
            const uint32_t pal_en  = *reinterpret_cast<const uint32_t*>(layer + pal_off);
            const uint8_t  pal_r   = layer[pal_off + 0x07u];
            const uint8_t  pal_g   = layer[pal_off + 0x0Bu];
            const uint8_t  pal_b   = layer[pal_off + 0x0Fu];
            out.has_palette_col    = (pal_en != 0u);
            out.palette_color      = RGB(pal_r, pal_g, pal_b);
            out.color_tag          = classify_palette_color_rgb(pal_en, pal_r, pal_g, pal_b);

            uint32_t t = 0;
            int32_t iv = 0;
            if (pw_layer_get_ext_int32(layer, 0x28u, iv) && iv != 0) t |= kToggleReference;
            if (pw_layer_get_ext_int32(layer, 0x2Eu, iv) && iv == 1) t |= kToggleDraft;
            if (pw_layer_get_ext_int32(layer, 0x0Cu, iv) && iv != 0) t |= kToggleLayerColorEffect;
            if ((lock_bits & 0x01u) != 0u) t |= kToggleLockLayer;
            if ((lock_bits & 0x10u) != 0u) t |= kToggleLockTransparent;
            if ((clip_bits & 0x01u) != 0u) t |= kToggleClipped;

            const bool has_mask = (*reinterpret_cast<const void* const*>(layer + 0x98) != nullptr);
            if (has_mask) t |= kToggleHasMask;
            out.mask_enabled = has_mask && ((vis_bits & 0x02u) != 0u);
            out.editing_mask = has_mask && ((sel_bits & 0x02u) != 0u);

            // Walk ancestor folders upward (excluding document root, which has no parent)
            auto get_parent = [](const uint8_t* node) -> const uint8_t* {
                const auto* ppn = *reinterpret_cast<const uint8_t* const*>(node + g_csp_structs.pwlayer_parent_ctrl);
                const auto* ppx = *reinterpret_cast<const uint8_t* const*>(node + g_csp_structs.pwlayer_parent_px);
                if (!ppn || !ppx ||
                    reinterpret_cast<uintptr_t>(ppn) < 0x10000ULL ||
                    reinterpret_cast<uintptr_t>(ppx) < 0x10000ULL) {
                    return nullptr;
                }
                if (*reinterpret_cast<const int32_t*>(ppn + 0x08) <= 0) return nullptr;
                return ppx;
            };

            const uint8_t* anc = get_parent(layer);
            for (int d = 0; d < RawLayerPopupPod::kMaxAnc && anc; ++d) {
                const uint8_t* next_anc = get_parent(anc);
                if (!next_anc) {
                    // anc has no parent -> anc is the internal document root; stop here!
                    break;
                }
                if (classify_pw_layer_kind(anc) == CspLayerKind::AnimationFolder) {
                    t |= kToggleInsideAnimFolder;
                }
                if ((*reinterpret_cast<const uint32_t*>(anc + 0x170) & 0x01u) == 0u) {
                    out.effective_vis = false;
                }
                size_t alen = 0;
                if (read_pwstring_pod_seh(anc + 0x130, out.anc_buf[out.anc_count], 96, alen) && alen > 0) {
                    out.anc_len[out.anc_count] = alen;
                    ++out.anc_count;
                }
                anc = next_anc;
            }
            out.toggle_flags = t;

            // Paper / SolidFill exact RGB color swatch via PropBag::GetColor (prop 0x0A)
            if ((out.kind == CspLayerKind::Paper || out.kind == CspLayerKind::SolidFill) && fn_get_prop_color_) {
                uint32_t raw_col[3]{ 0u, 0u, 0u };
                fn_get_prop_color_(const_cast<uint8_t*>(layer), 0x0Au, raw_col);
                out.paper_rgb = RGB(
                    static_cast<uint8_t>(raw_col[0] >> 24),
                    static_cast<uint8_t>(raw_col[1] >> 24),
                    static_cast<uint8_t>(raw_col[2] >> 24)
                );
                out.has_paper_rgb = true;
            }

            // Optional ultra-fast (<0.05ms) 1-tile clean mipmap probe for non-folder drawable layers
            if (!out.is_folder && !out.has_paper_rgb &&
                out.kind != CspLayerKind::Correction &&
                out.kind != CspLayerKind::Audio &&
                out.kind != CspLayerKind::Camera2D) {
                const auto* mip = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
                if (mip && reinterpret_cast<uintptr_t>(mip) >= 0x10000ULL) {
                    const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x68);
                    const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x70);
                    const ptrdiff_t nlvls = (beg && end > beg) ? (end - beg) : 0;
                    // Search from smallest mipmap level upward for a clean, single-tile (<=256x256) level
                    for (ptrdiff_t i = nlvls - 1; i >= 0 && nlvls <= 16; --i) {
                        if (!beg[i].ptr) continue;
                        const auto* lvl = reinterpret_cast<const uint8_t*>(beg[i].ptr);
                        const auto* off = *reinterpret_cast<const uint8_t* const*>(lvl + 0x68);
                        if (!off || reinterpret_cast<uintptr_t>(off) < 0x10000ULL) continue;
                        const int32_t ow   = *reinterpret_cast<const int32_t*>(off + 0x60);
                        const int32_t oh   = *reinterpret_cast<const int32_t*>(off + 0x64);
                        const int32_t tx   = *reinterpret_cast<const int32_t*>(off + 0x90);
                        const int32_t ty   = *reinterpret_cast<const int32_t*>(off + 0x94);
                        const int32_t rbpp = *reinterpret_cast<const int32_t*>(off + 0xA0);
                        const int32_t abpp = *reinterpret_cast<const int32_t*>(off + 0x9C);
                        if (ow <= 0 || oh <= 0 || ow > 256 || oh > 256) continue;
                        if (tx != 1 || ty != 1) continue;
                        if ((rbpp != 4 && rbpp != 1) || (abpp != 1 && abpp != 0)) continue;

                        const auto* tb = *reinterpret_cast<const uint8_t* const*>(off + 0x100);
                        const auto* te = *reinterpret_cast<const uint8_t* const*>(off + 0x108);
                        if (!tb || !te || (te - tb) < 0x48) continue;

                        const uint32_t tflags = *reinterpret_cast<const uint32_t*>(tb + 0x14);
                        const int32_t  dx0    = *reinterpret_cast<const int32_t*>(tb + 0x18);
                        const int32_t  dy0    = *reinterpret_cast<const int32_t*>(tb + 0x1C);
                        const int32_t  dx1    = *reinterpret_cast<const int32_t*>(tb + 0x20);
                        const int32_t  dy1    = *reinterpret_cast<const int32_t*>(tb + 0x24);
                        const void*    blk    = *reinterpret_cast<const void* const*>(tb + 0x38);
                        const bool     clean  = !(dx0 < dx1 && dy0 < dy1);
                        const bool     valid  = ((tflags >> 28) & 1u) != 0u;
                        if (blk && clean && valid) {
                            out.compact_off = off;
                            out.compact_w   = ow;
                            out.compact_h   = oh;
                            break;
                        }
                    }
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Locks a single clean <=256x256 mipmap tile read-only via CSP's TileAcc and copies
    // into a tiny scratch buffer inside SEH (no C++ objects with destructors in __try!).
    bool extract_compact_thumb_seh(
        const uint8_t* off,
        int32_t        w,
        int32_t        h,
        uint8_t*       scratch_rgb,
        size_t         scratch_rgb_cap,
        uint8_t*       scratch_alpha,
        size_t         scratch_alpha_cap,
        int32_t&       out_rbpp,
        int32_t&       out_abpp
    ) const noexcept {
        out_rbpp = 0;
        out_abpp = 0;
        if (!off || w <= 0 || h <= 0 || w > 256 || h > 256) return false;
        if (!fn_lock_ctor_ || !fn_lock_dtor_ || !fn_lock_rect_ || !fn_lock_seek_ ||
            !fn_rgb_ptr_ || !fn_alpha_ptr_ || !fn_rgb_stride_ || !fn_alpha_stride_ ||
            !fn_rgb_bpp_ || !fn_alpha_bpp_) {
            return false;
        }

        bool ok = false;
        // CRITICAL: CSP 5.2.1.0 TileAcc::Ctor writes through +0x138 ([rdi+0x120..0x130]); must be >= 0x180!
        alignas(16) uint8_t lock_buf[kTileAccBufBytes]{};
        bool constructed = false;
        __try {
            fn_lock_ctor_(lock_buf, const_cast<uint8_t*>(off));
            constructed = true;
            const int32_t rc[4] = { 0, 0, w, h };
            if (fn_lock_rect_(lock_buf, 0, rc) && fn_lock_seek_(lock_buf, 0, 0)) {
                const uint8_t* rptr = fn_rgb_ptr_(lock_buf);
                const uint8_t* aptr = fn_alpha_ptr_(lock_buf);
                const int32_t  rstr = fn_rgb_stride_(lock_buf);
                const int32_t  astr = fn_alpha_stride_(lock_buf);
                const int32_t  rbpp = fn_rgb_bpp_(lock_buf);
                const int32_t  abpp = fn_alpha_bpp_(lock_buf);
                if (rptr && (rbpp == 4 || rbpp == 1) && (abpp == 0 || (abpp == 1 && aptr))) {
                    const size_t rrow_bytes = static_cast<size_t>(w) * static_cast<size_t>(rbpp);
                    const size_t arow_bytes = static_cast<size_t>(w);
                    if (rstr >= static_cast<int32_t>(rrow_bytes) &&
                        (abpp == 0 || astr >= static_cast<int32_t>(arow_bytes)) &&
                        rrow_bytes * static_cast<size_t>(h) <= scratch_rgb_cap &&
                        (abpp == 0 || arow_bytes * static_cast<size_t>(h) <= scratch_alpha_cap)) {
                        for (int32_t y = 0; y < h; ++y) {
                            std::memcpy(scratch_rgb + static_cast<size_t>(y) * rrow_bytes,
                                        rptr + static_cast<int64_t>(y) * rstr,
                                        rrow_bytes);
                            if (abpp == 1) {
                                std::memcpy(scratch_alpha + static_cast<size_t>(y) * arow_bytes,
                                            aptr + static_cast<int64_t>(y) * astr,
                                            arow_bytes);
                            }
                        }
                        out_rbpp = rbpp;
                        out_abpp = abpp;
                        ok = true;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        if (constructed) {
            __try { fn_lock_dtor_(lock_buf); } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        return ok;
    }

    bool read_layer_popup_info_safe(const uint8_t* layer, LayerPopupInfo& out) const {
        RawLayerPopupPod pod{};
        if (!read_layer_popup_pod_seh(layer, pod)) return false;

        out.uuid            = pod.uuid;
        out.name.assign(pod.name_buf, pod.name_len);
        if (out.name.empty()) {
            out.name = layer_popup_util::popup_layer_kind_label(pod.kind);
        }
        out.ancestors.clear();
        out.ancestors.reserve(static_cast<size_t>(pod.anc_count));
        // Reverse from bottom-up walk to top-down [outermost .. immediate parent]
        for (int i = pod.anc_count - 1; i >= 0; --i) {
            out.ancestors.emplace_back(pod.anc_buf[i], pod.anc_len[i]);
        }
        out.kind            = pod.kind;
        out.opacity_pct     = pod.opacity_pct;
        out.blend_mode      = pod.blend_mode;
        out.visible         = pod.visible;
        out.effective_vis   = pod.effective_vis;
        out.has_palette_col = pod.has_palette_col;
        out.palette_color   = pod.palette_color;
        out.color_tag       = pod.color_tag;
        out.toggle_flags    = pod.toggle_flags;
        out.editing_mask    = pod.editing_mask;
        out.mask_enabled    = pod.mask_enabled;
        out.is_folder       = pod.is_folder;
        out.has_paper_rgb   = pod.has_paper_rgb;
        out.paper_rgb       = pod.paper_rgb;

        if (pod.compact_off && pod.compact_w > 0 && pod.compact_h > 0) {
            // Static thread-local scratch avoids heap allocations on rapid layer switching
            thread_local std::vector<uint8_t> tl_rgb(256u * 256u * 4u);
            thread_local std::vector<uint8_t> tl_alp(256u * 256u);
            int32_t rbpp = 0, abpp = 0;
            if (extract_compact_thumb_seh(pod.compact_off, pod.compact_w, pod.compact_h,
                                          tl_rgb.data(), tl_rgb.size(),
                                          tl_alp.data(), tl_alp.size(),
                                          rbpp, abpp)) {
                out.has_thumb = layer_popup_util::downsample_planes_to_thumb(
                    tl_rgb.data(), pod.compact_w * rbpp, rbpp,
                    (abpp == 1) ? tl_alp.data() : nullptr, pod.compact_w, abpp,
                    pod.compact_w, pod.compact_h,
                    layer_popup_util::kMaxThumbDimPx,
                    out.thumb_w, out.thumb_h, out.thumb_bgra
                );
            }
        }
        return true;
    }

    void hide_if_visible_safe(DWORD ui_tid) noexcept {
        if (!is_visible_.load(std::memory_order_acquire)) return;
        HWND h = popup_hwnd_.load(std::memory_order_acquire);
        if (!h || !IsWindow(h)) return;
        if (ui_tid == 0 || GetCurrentThreadId() == ui_tid) {
            hide_popup_on_ui_thread(h);
        } else {
            PostMessageW(h, kMsgHideSelf, 0, 0);
        }
    }

    void hide_popup_on_ui_thread(HWND h) noexcept {
        if (!h || !IsWindow(h)) return;
        KillTimer(h, kFadeTimerId);
        if (IsWindowVisible(h)) {
            ShowWindow(h, SW_HIDE);
        }
        is_visible_.store(false, std::memory_order_release);
    }

    HWND ensure_popup_hwnd_on_ui_thread() noexcept {
        HWND h = popup_hwnd_.load(std::memory_order_acquire);
        if (h && IsWindow(h)) return h;

        std::lock_guard<std::mutex> lk(ui_mu_);
        h = popup_hwnd_.load(std::memory_order_acquire);
        if (h && IsWindow(h)) return h;

        if (!cls_registered_) {
            GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&LayerSelectPopup::wnd_proc),
                &cls_hmod_
            );
            std::swprintf(cls_name_, 64, L"CSPTurboLayerPopup_%p",
                          reinterpret_cast<const void*>(&LayerSelectPopup::wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &LayerSelectPopup::wnd_proc;
            wc.hInstance     = cls_hmod_;
            wc.lpszClassName = cls_name_;
            if (RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
                cls_registered_ = true;
            } else {
                return nullptr;
            }
        }

        // WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE:
        // Zero focus stealing, 100% click/stylus pass-through, never appears in taskbar or Alt-Tab.
        HWND owner = owner_hwnd_.load(std::memory_order_relaxed);
        if (owner && !IsWindow(owner)) owner = nullptr;
        h = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            cls_name_, L"",
            WS_POPUP,
            0, 0, 1, 1,
            owner, nullptr, cls_hmod_, this
        );
        if (!h) return nullptr;
        popup_hwnd_.store(h, std::memory_order_release);
        return h;
    }

    void ensure_fonts_locked() noexcept {
        if (!font_name_) {
            font_name_ = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        }
        if (!font_crumb_) {
            font_crumb_ = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                      OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                      DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        }
        if (!font_meta_) {
            font_meta_ = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        }
    }

    bool ensure_dib_locked(int32_t w, int32_t h) noexcept {
        if (w <= 0 || h <= 0) return false;
        if (dib_dc_ && dib_bmp_ && dib_bits_ && dib_w_ >= w && dib_h_ >= h) {
            return true;
        }
        const int32_t alloc_w = std::max<int32_t>(dib_w_, std::max<int32_t>(256, (w + 63) & ~63));
        const int32_t alloc_h = std::max<int32_t>(dib_h_, std::max<int32_t>(80,  (h + 31) & ~31));

        if (dib_dc_ && dib_old_) {
            SelectObject(dib_dc_, dib_old_);
            dib_old_ = nullptr;
        }
        if (dib_bmp_) {
            DeleteObject(dib_bmp_);
            dib_bmp_ = nullptr;
        }
        if (!dib_dc_) {
            HDC screen_dc = GetDC(nullptr);
            dib_dc_ = CreateCompatibleDC(screen_dc);
            if (screen_dc) ReleaseDC(nullptr, screen_dc);
        }
        if (!dib_dc_) return false;

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = alloc_w;
        bmi.bmiHeader.biHeight      = -alloc_h; // top-down DIB
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        dib_bmp_ = CreateDIBSection(dib_dc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib_bmp_ || !bits) {
            if (dib_bmp_) { DeleteObject(dib_bmp_); dib_bmp_ = nullptr; }
            dib_bits_ = nullptr;
            dib_w_ = dib_h_ = 0;
            return false;
        }
        dib_old_  = SelectObject(dib_dc_, dib_bmp_);
        dib_bits_ = reinterpret_cast<uint32_t*>(bits);
        dib_w_    = alloc_w;
        dib_h_    = alloc_h;
        return true;
    }

    void release_gdi_resources_locked() noexcept {
        if (dib_dc_ && dib_old_) {
            SelectObject(dib_dc_, dib_old_);
            dib_old_ = nullptr;
        }
        if (dib_bmp_) { DeleteObject(dib_bmp_); dib_bmp_ = nullptr; }
        if (dib_dc_)  { DeleteDC(dib_dc_);      dib_dc_  = nullptr; }
        dib_bits_ = nullptr;
        dib_w_ = dib_h_ = 0;

        if (font_name_)  { DeleteObject(font_name_);  font_name_  = nullptr; }
        if (font_crumb_) { DeleteObject(font_crumb_); font_crumb_ = nullptr; }
        if (font_meta_)  { DeleteObject(font_meta_);  font_meta_  = nullptr; }
    }

    // 4x4 supersampled SDF vector icons for every CSP layer kind (clean flat studio glyphs).
    static float eval_layer_icon_sdf(CspLayerKind kind, float x, float y) noexcept {
        auto sd_box = [](float px, float py, float cx, float cy, float hx, float hy) noexcept -> float {
            const float dx = std::fabs(px - cx) - hx;
            const float dy = std::fabs(py - cy) - hy;
            const float ox = std::max(dx, 0.0f);
            const float oy = std::max(dy, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f);
        };
        auto sd_seg = [](float px, float py, float ax, float ay, float bx, float by, float r) noexcept -> float {
            const float abx = bx - ax, aby = by - ay;
            const float ab2 = abx * abx + aby * aby;
            float t = (ab2 > 1e-6f) ? (((px - ax) * abx + (py - ay) * aby) / ab2) : 0.0f;
            t = std::clamp(t, 0.0f, 1.0f);
            return std::hypot(px - (ax + t * abx), py - (ay + t * aby)) - r;
        };

        switch (kind) {
            case CspLayerKind::Folder: {
                // Classic CSP folder outline: tab top-left + main body
                const float body = sd_box(x, y, 0.0f, 0.10f, 0.62f, 0.42f);
                const float tab  = sd_box(x, y, -0.32f, -0.36f, 0.30f, 0.14f);
                const float u = std::min(body, tab);
                const float inner = sd_box(x, y, 0.0f, 0.14f, 0.48f, 0.27f);
                return std::max(u, -inner);
            }
            case CspLayerKind::AnimationFolder: {
                // Folder silhouette with crisp center play triangle
                const float body = sd_box(x, y, 0.0f, 0.10f, 0.64f, 0.44f);
                const float tab  = sd_box(x, y, -0.34f, -0.38f, 0.30f, 0.13f);
                const float frame = std::max(std::min(body, tab), -sd_box(x, y, 0.0f, 0.12f, 0.50f, 0.30f));
                const float p0 = sd_seg(x, y, -0.14f, -0.06f, -0.14f,  0.30f, 0.065f);
                const float p1 = sd_seg(x, y, -0.14f, -0.06f,  0.22f,  0.12f, 0.065f);
                const float p2 = sd_seg(x, y, -0.14f,  0.30f,  0.22f,  0.12f, 0.065f);
                return std::min({ frame, p0, p1, p2 });
            }
            case CspLayerKind::Vector: {
                // Crisp diagonal curve + two square control-point handles
                const float c1 = sd_seg(x, y, -0.50f, 0.42f, -0.05f, -0.15f, 0.065f);
                const float c2 = sd_seg(x, y, -0.05f, -0.15f, 0.50f, -0.42f, 0.065f);
                const float h0 = sd_box(x, y, -0.50f,  0.42f, 0.15f, 0.15f);
                const float h1 = sd_box(x, y,  0.50f, -0.42f, 0.15f, 0.15f);
                const float h2 = sd_box(x, y, -0.05f, -0.15f, 0.13f, 0.13f);
                return std::min({ c1, c2, h0, h1, h2 });
            }
            case CspLayerKind::Layer3D: {
                // Isometric 3D wireframe cube
                const float t  = -0.62f, b = 0.62f, ml = -0.54f, mr = 0.54f;
                const float mt = -0.30f, mb = 0.30f, r = 0.062f;
                float d = sd_seg(x, y, 0.0f, t,  mr, mt, r);
                d = std::min(d, sd_seg(x, y, mr, mt, 0.0f, 0.0f, r));
                d = std::min(d, sd_seg(x, y, 0.0f, 0.0f, ml, mt, r));
                d = std::min(d, sd_seg(x, y, ml, mt, 0.0f, t, r));
                d = std::min(d, sd_seg(x, y, ml, mt, ml, mb, r));
                d = std::min(d, sd_seg(x, y, mr, mt, mr, mb, r));
                d = std::min(d, sd_seg(x, y, 0.0f, 0.0f, 0.0f, b, r));
                d = std::min(d, sd_seg(x, y, ml, mb, 0.0f, b, r));
                d = std::min(d, sd_seg(x, y, mr, mb, 0.0f, b, r));
                return d;
            }
            case CspLayerKind::Text: {
                // Crisp serif-style T glyph
                const float bar  = sd_box(x, y, 0.0f, -0.46f, 0.54f, 0.10f);
                const float stem = sd_box(x, y, 0.0f,  0.04f, 0.11f, 0.52f);
                const float foot = sd_box(x, y, 0.0f,  0.54f, 0.26f, 0.07f);
                const float sl   = sd_box(x, y, -0.48f, -0.34f, 0.06f, 0.12f);
                const float sr   = sd_box(x, y,  0.48f, -0.34f, 0.06f, 0.12f);
                return std::min({ bar, stem, foot, sl, sr });
            }
            case CspLayerKind::Correction: {
                // Half-filled contrast circle
                const float dist = std::hypot(x, y);
                const float ring = std::fabs(dist - 0.54f) - 0.075f;
                const float half = std::max(dist - 0.54f, -x);
                return std::min(ring, half);
            }
            case CspLayerKind::FrameBorder: {
                // Split manga panel frame
                const float outer = std::max(sd_box(x, y, 0.0f, 0.0f, 0.58f, 0.56f),
                                             -sd_box(x, y, 0.0f, 0.0f, 0.44f, 0.42f));
                const float hdiv  = sd_box(x, y, 0.0f, -0.04f, 0.52f, 0.065f);
                const float vdiv  = sd_box(x, y, -0.06f, 0.24f, 0.065f, 0.28f);
                return std::min({ outer, hdiv, vdiv });
            }
            case CspLayerKind::Camera2D: {
                // Viewfinder corners + center lens ring
                const float r = 0.065f;
                float d = sd_seg(x, y, -0.56f, -0.44f, -0.26f, -0.44f, r);
                d = std::min(d, sd_seg(x, y, -0.56f, -0.44f, -0.56f, -0.16f, r));
                d = std::min(d, sd_seg(x, y,  0.56f, -0.44f,  0.26f, -0.44f, r));
                d = std::min(d, sd_seg(x, y,  0.56f, -0.44f,  0.56f, -0.16f, r));
                d = std::min(d, sd_seg(x, y, -0.56f,  0.44f, -0.26f,  0.44f, r));
                d = std::min(d, sd_seg(x, y, -0.56f,  0.44f, -0.56f,  0.16f, r));
                d = std::min(d, sd_seg(x, y,  0.56f,  0.44f,  0.26f,  0.44f, r));
                d = std::min(d, sd_seg(x, y,  0.56f,  0.44f,  0.56f,  0.16f, r));
                d = std::min(d, std::fabs(std::hypot(x, y) - 0.20f) - 0.055f);
                return d;
            }
            case CspLayerKind::Audio: {
                // Clean waveform bars
                const float b0 = sd_box(x, y, -0.44f, 0.0f, 0.07f, 0.22f);
                const float b1 = sd_box(x, y, -0.15f, 0.0f, 0.07f, 0.48f);
                const float b2 = sd_box(x, y,  0.15f, 0.0f, 0.07f, 0.34f);
                const float b3 = sd_box(x, y,  0.44f, 0.0f, 0.07f, 0.18f);
                return std::min({ b0, b1, b2, b3 });
            }
            case CspLayerKind::Selection: {
                // Dashed selection frame
                const float f = std::max(sd_box(x, y, 0.0f, 0.0f, 0.54f, 0.48f),
                                         -sd_box(x, y, 0.0f, 0.0f, 0.40f, 0.34f));
                const bool gap = (std::fabs(x) < 0.14f) || (std::fabs(y) < 0.12f);
                return gap ? 1.0f : f;
            }
            case CspLayerKind::Raster:
            default: {
                // Clean CSP canvas sheet with subtle brush stroke diagonal inside
                const float sheet = std::max(sd_box(x, y, 0.0f, 0.0f, 0.56f, 0.52f),
                                             -sd_box(x, y, 0.0f, 0.0f, 0.43f, 0.39f));
                const float s1 = sd_seg(x, y, -0.26f, 0.18f, -0.02f, -0.14f, 0.065f);
                const float s2 = sd_seg(x, y, -0.02f, -0.14f, 0.26f,  0.14f, 0.065f);
                return std::min({ sheet, s1, s2 });
            }
        }
    }

    static inline uint32_t pack_premul_bgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a) noexcept {
        if (a == 255u) {
            return static_cast<uint32_t>(b) |
                   (static_cast<uint32_t>(g) << 8) |
                   (static_cast<uint32_t>(r) << 16) |
                   0xFF000000u;
        }
        if (a == 0u) return 0u;
        const uint32_t pb = (static_cast<uint32_t>(b) * a + 127u) / 255u;
        const uint32_t pg = (static_cast<uint32_t>(g) * a + 127u) / 255u;
        const uint32_t pr = (static_cast<uint32_t>(r) * a + 127u) / 255u;
        return pb | (pg << 8) | (pr << 16) | (static_cast<uint32_t>(a) << 24);
    }

    static inline COLORREF blend_rgb(COLORREF dst, COLORREF src, uint8_t a) noexcept {
        if (a == 0u) return dst;
        if (a == 255u) return src;
        const uint32_t ia = 255u - a;
        const uint8_t r = static_cast<uint8_t>((GetRValue(src) * a + GetRValue(dst) * ia + 127u) / 255u);
        const uint8_t g = static_cast<uint8_t>((GetGValue(src) * a + GetGValue(dst) * ia + 127u) / 255u);
        const uint8_t b = static_cast<uint8_t>((GetBValue(src) * a + GetBValue(dst) * ia + 127u) / 255u);
        return RGB(r, g, b);
    }

    // Renders the complete popup card into the cached 32-bit premultiplied BGRA DIB.
    // Strategy for razor-sharp ClearType text + anti-aliased rounded corners & soft shadow:
    //   1. Fill opaque card interior in DIB, draw ClearType Segoe UI text & crisp borders via GDI.
    //   2. Paint left color accent bar + 36x36 preview tile (live raster thumbnail on light
    //      checkerboard, Paper/Fill color swatch, Gradient ramp, or 4x4 supersampled vector icon).
    //   3. Apply analytical rounded-rect alpha & subtle premultiplied drop-shadow mask pass
    //      (every interior pixel gets A=255 so ClearType subpixel RGB is preserved losslessly!).
    bool render_card_to_dib_locked(
        const LayerPopupInfo& info,
        int32_t&              out_win_w,
        int32_t&              out_win_h
    ) noexcept {
        ensure_fonts_locked();
        if (!dib_dc_) {
            if (!ensure_dib_locked(320, 80)) return false;
        }

        const std::wstring crumb = layer_popup_util::format_layer_breadcrumb(info.ancestors, 44u, 4u);
        const std::wstring name  = layer_popup_util::truncate_layer_name(info.name, 38u);
        const std::wstring meta  = layer_popup_util::format_layer_meta_line(info);
        const bool has_crumb     = !crumb.empty();

        // Measure text widths cleanly with cached fonts
        auto measure_w = [&](HFONT f, const std::wstring& s) -> int32_t {
            if (s.empty() || !f) return 0;
            HGDIOBJ old = SelectObject(dib_dc_, f);
            SIZE sz{};
            GetTextExtentPoint32W(dib_dc_, s.c_str(), static_cast<int>(s.size()), &sz);
            SelectObject(dib_dc_, old);
            return static_cast<int32_t>(sz.cx);
        };

        const int32_t text_w = std::max({
            measure_w(font_crumb_, crumb),
            measure_w(font_name_,  name),
            measure_w(font_meta_,  meta)
        });

        constexpr int32_t kLeftPad  = 11; // after accent bar
        constexpr int32_t kGapThumb = 10;
        constexpr int32_t kRightPad = 14;
        const int32_t content_x     = kAccentBarW + kLeftPad + kPreviewBox + kGapThumb;
        const int32_t card_w        = std::clamp<int32_t>(content_x + text_w + kRightPad, kMinCardW, kMaxCardW);
        const int32_t card_h        = has_crumb ? 58 : 48;

        out_win_w = card_w + kShadowPad * 2;
        out_win_h = card_h + kShadowPad * 2;

        if (!ensure_dib_locked(out_win_w, out_win_h)) return false;

        // Clear working rectangle to 0
        for (int32_t y = 0; y < out_win_h; ++y) {
            std::memset(dib_bits_ + static_cast<size_t>(y) * static_cast<size_t>(dib_w_),
                        0, static_cast<size_t>(out_win_w) * sizeof(uint32_t));
        }

        // Theme-matched CSP studio surface palette
        const COLORREF card_bg  = theme_.is_dark
            ? detail::shift_rgb(theme_.bg, -11)
            : detail::shift_rgb(theme_.bg, +14);
        const COLORREF card_bdr = theme_.is_dark
            ? detail::shift_rgb(theme_.group_border, +6)
            : detail::shift_rgb(theme_.group_border, -8);
        const bool is_hidden    = (!info.visible || !info.effective_vis);
        const COLORREF name_col = is_hidden ? theme_.muted : theme_.text;
        const COLORREF meta_col = theme_.muted;
        const COLORREF accent_c = info.has_palette_col
            ? info.palette_color
            : (is_hidden ? theme_.muted : theme_.accent);

        const int32_t cx0 = kShadowPad;
        const int32_t cy0 = kShadowPad;
        const int32_t cx1 = cx0 + card_w;
        const int32_t cy1 = cy0 + card_h;

        // 1. Fill opaque card interior (GDI draws ClearType text cleanly onto opaque RGB)
        HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
        SetDCBrushColor(dib_dc_, card_bg);
        RECT card_rc{ cx0, cy0, cx1, cy1 };
        FillRect(dib_dc_, &card_rc, dc_br);

        // 2. Draw text column via GDI ClearType
        SetBkMode(dib_dc_, TRANSPARENT);
        const int32_t tx0 = cx0 + content_x;
        const int32_t tx1 = cx1 - kRightPad;

        if (has_crumb) {
            HGDIOBJ of = SelectObject(dib_dc_, font_crumb_);
            SetTextColor(dib_dc_, theme_.muted);
            RECT r_cr{ tx0, cy0 + 6, tx1, cy0 + 20 };
            DrawTextW(dib_dc_, crumb.c_str(), static_cast<int>(crumb.size()), &r_cr,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

            SelectObject(dib_dc_, font_name_);
            SetTextColor(dib_dc_, name_col);
            RECT r_nm{ tx0, cy0 + 19, tx1, cy0 + 38 };
            DrawTextW(dib_dc_, name.c_str(), static_cast<int>(name.size()), &r_nm,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

            SelectObject(dib_dc_, font_meta_);
            SetTextColor(dib_dc_, is_hidden ? theme_.caveat : (info.editing_mask ? theme_.accent_bdr : meta_col));
            RECT r_mt{ tx0, cy0 + 38, tx1, cy0 + 53 };
            DrawTextW(dib_dc_, meta.c_str(), static_cast<int>(meta.size()), &r_mt,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(dib_dc_, of);
        } else {
            HGDIOBJ of = SelectObject(dib_dc_, font_name_);
            SetTextColor(dib_dc_, name_col);
            RECT r_nm{ tx0, cy0 + 8, tx1, cy0 + 28 };
            DrawTextW(dib_dc_, name.c_str(), static_cast<int>(name.size()), &r_nm,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

            SelectObject(dib_dc_, font_meta_);
            SetTextColor(dib_dc_, is_hidden ? theme_.caveat : (info.editing_mask ? theme_.accent_bdr : meta_col));
            RECT r_mt{ tx0, cy0 + 28, tx1, cy0 + 43 };
            DrawTextW(dib_dc_, meta.c_str(), static_cast<int>(meta.size()), &r_mt,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            SelectObject(dib_dc_, of);
        }

        // Flush GDI before direct DIB pixel composition
        GdiFlush();

        auto put_opaque = [&](int32_t px, int32_t py, COLORREF c) noexcept {
            if (px < 0 || py < 0 || px >= out_win_w || py >= out_win_h) return;
            dib_bits_[static_cast<size_t>(py) * static_cast<size_t>(dib_w_) + static_cast<size_t>(px)] =
                pack_premul_bgra(GetRValue(c), GetGValue(c), GetBValue(c), 255u);
        };

        // 3. Draw left color-tag / accent bar (inset cleanly inside card border)
        for (int32_t py = cy0 + 4; py < cy1 - 4; ++py) {
            for (int32_t px = cx0 + 2; px < cx0 + 2 + kAccentBarW; ++px) {
                put_opaque(px, py, accent_c);
            }
        }

        // 4. Draw 36x36 left preview tile (thumbnail / Paper swatch / Gradient / 4x4 SDF vector icon)
        const int32_t bx0 = cx0 + kAccentBarW + kLeftPad;
        const int32_t by0 = cy0 + (card_h - kPreviewBox) / 2;
        const int32_t bx1 = bx0 + kPreviewBox;
        const int32_t by1 = by0 + kPreviewBox;
        const COLORREF box_bdr = info.editing_mask ? theme_.accent_bdr : theme_.ctrl_border;

        if (info.has_thumb && info.thumb_w > 0 && info.thumb_h > 0 &&
            info.thumb_bgra.size() == static_cast<size_t>(info.thumb_w) * static_cast<size_t>(info.thumb_h)) {
            stat_thumbs_rendered_.fetch_add(1ULL, std::memory_order_relaxed);
            // Light CSP-style checkerboard so black ink lineart is crisp & unmistakable
            const COLORREF ck_a = is_hidden ? RGB(0xB8, 0xB8, 0xB8) : RGB(0xEA, 0xEA, 0xEA);
            const COLORREF ck_b = is_hidden ? RGB(0xA0, 0xA0, 0xA0) : RGB(0xCE, 0xCE, 0xCE);
            const int32_t inner_x0 = bx0 + 1, inner_y0 = by0 + 1;
            const int32_t inner_s  = kPreviewBox - 2; // 34x34
            const int32_t off_x    = (inner_s - info.thumb_w) / 2;
            const int32_t off_y    = (inner_s - info.thumb_h) / 2;

            for (int32_t iy = 0; iy < inner_s; ++iy) {
                for (int32_t ix = 0; ix < inner_s; ++ix) {
                    const bool odd = (((ix / 5) ^ (iy / 5)) & 1) != 0;
                    COLORREF c = odd ? ck_b : ck_a;
                    const int32_t tx = ix - off_x;
                    const int32_t ty = iy - off_y;
                    if (tx >= 0 && tx < info.thumb_w && ty >= 0 && ty < info.thumb_h) {
                        const uint32_t px = info.thumb_bgra[static_cast<size_t>(ty) * static_cast<size_t>(info.thumb_w) + static_cast<size_t>(tx)];
                        const uint8_t pb = static_cast<uint8_t>(px & 0xFFu);
                        const uint8_t pg = static_cast<uint8_t>((px >> 8) & 0xFFu);
                        const uint8_t pr = static_cast<uint8_t>((px >> 16) & 0xFFu);
                        uint8_t pa       = static_cast<uint8_t>((px >> 24) & 0xFFu);
                        if (is_hidden) pa = static_cast<uint8_t>((static_cast<uint32_t>(pa) * 150u) / 255u);
                        c = blend_rgb(c, RGB(pr, pg, pb), pa);
                    }
                    put_opaque(inner_x0 + ix, inner_y0 + iy, c);
                }
            }
        } else if (info.has_paper_rgb) {
            stat_icons_rendered_.fetch_add(1ULL, std::memory_order_relaxed);
            const COLORREF sw = is_hidden ? detail::mix_rgb(info.paper_rgb, card_bg, 140) : info.paper_rgb;
            for (int32_t py = by0 + 1; py < by1 - 1; ++py) {
                for (int32_t px = bx0 + 1; px < bx1 - 1; ++px) {
                    put_opaque(px, py, sw);
                }
            }
        } else if (info.kind == CspLayerKind::Gradient) {
            stat_icons_rendered_.fetch_add(1ULL, std::memory_order_relaxed);
            const COLORREF g0 = theme_.is_dark ? RGB(0x28, 0x28, 0x28) : RGB(0x40, 0x40, 0x40);
            const COLORREF g1 = theme_.is_dark ? RGB(0xE2, 0xE2, 0xE2) : RGB(0xF6, 0xF6, 0xF6);
            const int32_t inner_s = kPreviewBox - 2;
            for (int32_t iy = 0; iy < inner_s; ++iy) {
                for (int32_t ix = 0; ix < inner_s; ++ix) {
                    const int w_a = (ix * 255) / std::max<int32_t>(1, inner_s - 1);
                    put_opaque(bx0 + 1 + ix, by0 + 1 + iy, detail::mix_rgb(g1, g0, w_a));
                }
            }
        } else {
            stat_icons_rendered_.fetch_add(1ULL, std::memory_order_relaxed);
            const COLORREF tile_bg = theme_.list_bg;
            const COLORREF glyph_c = is_hidden ? theme_.muted
                                               : (info.has_palette_col ? detail::mix_rgb(info.palette_color, theme_.text, 90)
                                                                       : theme_.group_title);
            const int32_t inner_s = kPreviewBox - 2;
            const float inv_s = 2.0f / static_cast<float>(inner_s);
            for (int32_t iy = 0; iy < inner_s; ++iy) {
                for (int32_t ix = 0; ix < inner_s; ++ix) {
                    float cov = 0.0f;
                    for (int sy = 0; sy < 4; ++sy) {
                        const float ny = (static_cast<float>(iy) + (static_cast<float>(sy) + 0.5f) * 0.25f) * inv_s - 1.0f;
                        for (int sx = 0; sx < 4; ++sx) {
                            const float nx = (static_cast<float>(ix) + (static_cast<float>(sx) + 0.5f) * 0.25f) * inv_s - 1.0f;
                            if (eval_layer_icon_sdf(info.kind, nx, ny) <= 0.0f) cov += 1.0f;
                        }
                    }
                    const uint8_t a = static_cast<uint8_t>(std::clamp(static_cast<int>(cov * (255.0f / 16.0f) + 0.5f), 0, 255));
                    put_opaque(bx0 + 1 + ix, by0 + 1 + iy, blend_rgb(tile_bg, glyph_c, a));
                }
            }
        }

        // Crisp 1px preview frame border (2px accent border when editing layer mask)
        for (int32_t px = bx0; px < bx1; ++px) {
            put_opaque(px, by0,     box_bdr);
            put_opaque(px, by1 - 1, box_bdr);
        }
        for (int32_t py = by0; py < by1; ++py) {
            put_opaque(bx0,     py, box_bdr);
            put_opaque(bx1 - 1, py, box_bdr);
        }
        if (info.editing_mask) {
            for (int32_t px = bx0 + 1; px < bx1 - 1; ++px) {
                put_opaque(px, by0 + 1, box_bdr);
                put_opaque(px, by1 - 2, box_bdr);
            }
            for (int32_t py = by0 + 1; py < by1 - 1; ++py) {
                put_opaque(bx0 + 1, py, box_bdr);
                put_opaque(bx1 - 2, py, box_bdr);
            }
        }

        // 5. Analytical rounded-rect border, crisp interior A=255 fixup (preserves ClearType!),
        //    and subtle premultiplied drop-shadow outside the card.
        const float half_w = 0.5f * static_cast<float>(card_w);
        const float half_h = 0.5f * static_cast<float>(card_h);
        const float mid_x  = static_cast<float>(cx0) + half_w;
        const float mid_y  = static_cast<float>(cy0) + half_h;
        const float rad    = static_cast<float>(kCardRadius);

        for (int32_t py = 0; py < out_win_h; ++py) {
            uint32_t* row = dib_bits_ + static_cast<size_t>(py) * static_cast<size_t>(dib_w_);
            const float fy = (static_cast<float>(py) + 0.5f) - mid_y;
            const float dy = std::fabs(fy) - (half_h - rad);
            const float sy = (static_cast<float>(py) + 0.5f) - (mid_y + 1.2f);
            const float sdy = std::fabs(sy) - (half_h - rad);

            for (int32_t px = 0; px < out_win_w; ++px) {
                const float fx = (static_cast<float>(px) + 0.5f) - mid_x;
                const float dx = std::fabs(fx) - (half_w - rad);
                const float ox = std::max(dx, 0.0f);
                const float oy = std::max(dy, 0.0f);
                const float sd = std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f) - rad;

                if (sd <= -1.0f) {
                    // Strictly inside card: force alpha = 255 so GDI ClearType text pixels stay opaque!
                    row[px] |= 0xFF000000u;
                } else {
                    // Compute soft premultiplied drop shadow (offset +1.2px downward)
                    const float sdx = std::fabs(fx) - (half_w - rad);
                    const float sox = std::max(sdx, 0.0f);
                    const float soy = std::max(sdy, 0.0f);
                    const float ssd = std::sqrt(sox * sox + soy * soy) + std::min(std::max(sdx, sdy), 0.0f) - rad;
                    uint8_t sh_a = 0u;
                    if (ssd < static_cast<float>(kShadowPad)) {
                        const float t = 1.0f - std::clamp(std::max(0.0f, ssd) / static_cast<float>(kShadowPad), 0.0f, 1.0f);
                        const float max_sh = theme_.is_dark ? 68.0f : 42.0f;
                        sh_a = static_cast<uint8_t>(std::lround(t * t * max_sh));
                    }

                    if (sd < 0.5f) {
                        // Crisp 1px anti-aliased rounded border composited cleanly over drop shadow
                        const float cov = std::clamp(0.5f - sd, 0.0f, 1.0f);
                        const uint32_t ba = static_cast<uint32_t>(std::lround(cov * 255.0f));
                        const uint32_t out_a = ba + ((static_cast<uint32_t>(sh_a) * (255u - ba) + 127u) / 255u);
                        const uint32_t pr = (static_cast<uint32_t>(GetRValue(card_bdr)) * ba + 127u) / 255u;
                        const uint32_t pg = (static_cast<uint32_t>(GetGValue(card_bdr)) * ba + 127u) / 255u;
                        const uint32_t pb = (static_cast<uint32_t>(GetBValue(card_bdr)) * ba + 127u) / 255u;
                        row[px] = pb | (pg << 8) | (pr << 16) | (std::min<uint32_t>(255u, out_a) << 24);
                    } else {
                        row[px] = pack_premul_bgra(0u, 0u, 0u, sh_a);
                    }
                }
            }
        }
        return true;
    }

    bool resolve_anchor_rects(
        LayerPopupAnchor anchor,
        RECT&            out_canvas_rc,
        bool&            out_has_canvas,
        POINT&           out_cursor,
        bool&            out_has_cursor,
        RECT&            out_mon_work
    ) const noexcept {
        out_has_canvas = false;
        out_has_cursor = (GetCursorPos(&out_cursor) != FALSE);
        out_canvas_rc  = RECT{ 0, 0, 0, 0 };

        HWND ch = canvas_hwnd_.load(std::memory_order_relaxed);
        if (has_canvas_vp_.load(std::memory_order_acquire) && ch && IsWindow(ch) && IsWindowVisible(ch)) {
            POINT tl{ canvas_vx_.load(std::memory_order_relaxed), canvas_vy_.load(std::memory_order_relaxed) };
            const int32_t vw = canvas_vw_.load(std::memory_order_relaxed);
            const int32_t vh = canvas_vh_.load(std::memory_order_relaxed);
            if (vw >= 120 && vh >= 80) {
                ClientToScreen(ch, &tl);
                out_canvas_rc  = RECT{ tl.x, tl.y, tl.x + vw, tl.y + vh };
                out_has_canvas = true;
            }
        }
        if (!out_has_canvas) {
            HWND ow = owner_hwnd_.load(std::memory_order_relaxed);
            if (!ow || !IsWindow(ow)) ow = GetForegroundWindow();
            if (ow && IsWindow(ow)) {
                RECT wr{};
                if (GetWindowRect(ow, &wr) && (wr.right - wr.left) >= 240 && (wr.bottom - wr.top) >= 160) {
                    out_canvas_rc  = RECT{ wr.left + 16, wr.top + 84, wr.right - 16, wr.bottom - 32 };
                    out_has_canvas = true;
                }
            }
        }

        HMONITOR hmon = nullptr;
        if (anchor == LayerPopupAnchor::NearCursor && out_has_cursor) {
            hmon = MonitorFromPoint(out_cursor, MONITOR_DEFAULTTONEAREST);
        } else if (out_has_canvas) {
            hmon = MonitorFromRect(&out_canvas_rc, MONITOR_DEFAULTTONEAREST);
        } else if (out_has_cursor) {
            hmon = MonitorFromPoint(out_cursor, MONITOR_DEFAULTTONEAREST);
        }
        MONITORINFO mi{ sizeof(mi) };
        if (hmon && GetMonitorInfoW(hmon, &mi)) {
            out_mon_work = mi.rcWork;
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &out_mon_work, 0);
        }
        return true;
    }

    void present_popup_on_ui_thread(LayerPopupInfo&& info, const LayerSelectPopupConfig& cfg) noexcept {
        if (shutting_down_.load(std::memory_order_acquire)) return;
        HWND h = ensure_popup_hwnd_on_ui_thread();
        if (!h) {
            stat_present_failed_.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }

        // Refresh CSP live theme cheaply (handles user switching Light <-> Dark live!)
        if (exe_base_) {
            const CspThemePalette nt = query_csp_theme(exe_base_);
            std::lock_guard<std::mutex> lk(ui_mu_);
            if (nt.signature != theme_.signature) theme_ = nt;
        }

        int32_t win_w = 0, win_h = 0;
        {
            std::lock_guard<std::mutex> lk(ui_mu_);
            if (!render_card_to_dib_locked(info, win_w, win_h)) {
                stat_present_failed_.fetch_add(1ULL, std::memory_order_relaxed);
                return;
            }
            cur_win_w_ = win_w;
            cur_win_h_ = win_h;
        }

        RECT canvas_rc{}, mon_work{};
        POINT cursor_pt{};
        bool has_canvas = false, has_cursor = false;
        resolve_anchor_rects(cfg.anchor, canvas_rc, has_canvas, cursor_pt, has_cursor, mon_work);

        const RECT rc = layer_popup_util::compute_popup_rect(
            win_w, win_h, canvas_rc, has_canvas, cursor_pt, has_cursor, mon_work, cfg
        );

        POINT pt_dst{ rc.left, rc.top };
        SIZE  sz_wnd{ rc.right - rc.left, rc.bottom - rc.top };
        POINT pt_src{ 0, 0 };
        BLENDFUNCTION bf{};
        bf.BlendOp             = AC_SRC_OVER;
        bf.BlendFlags          = 0;
        bf.SourceConstantAlpha = 255u;
        bf.AlphaFormat         = AC_SRC_ALPHA;

        BOOL ulw_ok = FALSE;
        {
            std::lock_guard<std::mutex> lk(ui_mu_);
            cur_pos_ = pt_dst;
            if (!dib_dc_) {
                stat_present_failed_.fetch_add(1ULL, std::memory_order_relaxed);
                return;
            }
            HDC screen_dc = GetDC(nullptr);
            ulw_ok = UpdateLayeredWindow(h, screen_dc, &pt_dst, &sz_wnd, dib_dc_, &pt_src, 0, &bf, ULW_ALPHA);
            if (screen_dc) ReleaseDC(nullptr, screen_dc);
        }
        if (!ulw_ok) {
            stat_present_failed_.fetch_add(1ULL, std::memory_order_relaxed);
            return;
        }

        if (!IsWindowVisible(h)) {
            SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        const LayerPopupFadeTiming timing = layer_popup_util::resolve_popup_fade_timing(cfg.fade_speed);
        active_hold_ms_.store(timing.hold_ms, std::memory_order_relaxed);
        active_fade_ms_.store(timing.fade_ms, std::memory_order_relaxed);
        is_visible_.store(true, std::memory_order_release);
        show_start_ms_.store(GetTickCount64(), std::memory_order_release);
        last_alpha_.store(255u, std::memory_order_relaxed);
        SetTimer(h, kFadeTimerId, kFadeTickMs, nullptr);
        stat_popups_shown_.fetch_add(1ULL, std::memory_order_relaxed);
    }

    void on_fade_timer_tick(HWND h) noexcept {
        if (shutting_down_.load(std::memory_order_acquire) || !is_csp_foreground()) {
            hide_popup_on_ui_thread(h);
            return;
        }
        const uint64_t now     = GetTickCount64();
        const uint64_t start   = show_start_ms_.load(std::memory_order_acquire);
        const uint32_t hold_ms = active_hold_ms_.load(std::memory_order_relaxed);
        const uint32_t fade_ms = active_fade_ms_.load(std::memory_order_relaxed);
        const uint64_t elap    = (now >= start) ? (now - start) : 0ULL;
        const uint8_t  alpha   = layer_popup_util::compute_popup_alpha(elap, hold_ms, fade_ms);
        if (alpha == 0u) {
            hide_popup_on_ui_thread(h);
            return;
        }
        if (alpha == last_alpha_.load(std::memory_order_relaxed)) {
            return; // Still in full-opacity hold period -> zero syscalls!
        }
        last_alpha_.store(alpha, std::memory_order_relaxed);

        BLENDFUNCTION bf{};
        bf.BlendOp             = AC_SRC_OVER;
        bf.BlendFlags          = 0;
        bf.SourceConstantAlpha = alpha;
        bf.AlphaFormat         = AC_SRC_ALPHA;

        // Fast GPU-only alpha update (zero DIB re-rendering!)
        UpdateLayeredWindow(h, nullptr, nullptr, nullptr, nullptr, nullptr, 0, &bf, ULW_ALPHA);
    }

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        LayerSelectPopup* self = reinterpret_cast<LayerSelectPopup*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
            self = reinterpret_cast<LayerSelectPopup*>(cs ? cs->lpCreateParams : nullptr);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return TRUE;
        }
        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_NCHITTEST:
                return HTTRANSPARENT;
            case WM_ERASEBKGND:
                return 1;
            case WM_TIMER:
                if (self && wp == kFadeTimerId) {
                    self->on_fade_timer_tick(hwnd);
                    return 0;
                }
                break;
            case kMsgShowPending:
                if (self) {
                    LayerPopupInfo info{};
                    LayerSelectPopupConfig cfg{};
                    bool have = false;
                    {
                        std::lock_guard<std::mutex> lk(self->pending_mu_);
                        if (self->has_pending_) {
                            info = std::move(self->pending_info_);
                            cfg  = self->pending_cfg_;
                            self->has_pending_ = false;
                            have = true;
                        }
                    }
                    if (have) {
                        self->present_popup_on_ui_thread(std::move(info), cfg);
                    }
                    return 0;
                }
                break;
            case kMsgHideSelf:
                if (self) self->hide_popup_on_ui_thread(hwnd);
                return 0;
            case kMsgDestroySelf:
                KillTimer(hwnd, kFadeTimerId);
                DestroyWindow(hwnd);
                return 0;
            case WM_NCDESTROY:
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return 0;
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    uint8_t*        exe_base_          = nullptr;
    Void1Fn         fn_sp_dtor_        = nullptr;
    PWStrCtorFn     fn_pwstr_ctor_     = nullptr;
    Void1Fn         fn_pwstr_dtor_     = nullptr;
    DockFindEntryFn fn_dock_find_      = nullptr;
    PWViewIsVisFn   fn_view_is_vis_    = nullptr;
    PWViewGetRootFn fn_view_get_root_  = nullptr;
    PWViewLocRectFn fn_view_loc_rect_  = nullptr;
    PWViewConvWinFn fn_view_conv_win_  = nullptr;
    LayerIsPassFn   fn_is_passthrough_ = nullptr;
    GetPropColorFn  fn_get_prop_color_ = nullptr;
    LockCtorFn      fn_lock_ctor_      = nullptr;
    Void1Fn         fn_lock_dtor_      = nullptr;
    LockRectFn      fn_lock_rect_      = nullptr;
    LockSeekFn      fn_lock_seek_      = nullptr;
    Ptr1Fn          fn_rgb_ptr_        = nullptr;
    Ptr1Fn          fn_alpha_ptr_      = nullptr;
    Int1Fn          fn_rgb_stride_     = nullptr;
    Int1Fn          fn_alpha_stride_   = nullptr;
    Int1Fn          fn_rgb_bpp_        = nullptr;
    Int1Fn          fn_alpha_bpp_      = nullptr;

    std::atomic<bool>     shutting_down_{ false };
    std::atomic<HWND>     popup_hwnd_{ nullptr };
    std::atomic<HWND>     owner_hwnd_{ nullptr };
    std::atomic<HWND>     canvas_hwnd_{ nullptr };
    std::atomic<int32_t>  canvas_vx_{ 0 };
    std::atomic<int32_t>  canvas_vy_{ 0 };
    std::atomic<int32_t>  canvas_vw_{ 0 };
    std::atomic<int32_t>  canvas_vh_{ 0 };
    std::atomic<bool>     has_canvas_vp_{ false };
    std::atomic<bool>     is_visible_{ false };
    std::atomic<uint64_t> show_start_ms_{ 0ULL };
    std::atomic<uint32_t> active_hold_ms_{ layer_popup_util::kDefaultHoldMs };
    std::atomic<uint32_t> active_fade_ms_{ layer_popup_util::kDefaultFadeMs };
    std::atomic<uint8_t>  last_alpha_{ 0u };

    mutable std::mutex    dedup_mu_;
    LayerChangeDedupState dedup_{};

    mutable std::mutex     pending_mu_;
    LayerPopupInfo         pending_info_{};
    LayerSelectPopupConfig pending_cfg_{};
    bool                   has_pending_ = false;

    mutable std::mutex    ui_mu_;
    CspThemePalette       theme_{};
    wchar_t               cls_name_[64]{};
    HMODULE               cls_hmod_       = nullptr;
    bool                  cls_registered_ = false;
    HDC                   dib_dc_         = nullptr;
    HBITMAP               dib_bmp_        = nullptr;
    HGDIOBJ               dib_old_        = nullptr;
    uint32_t*             dib_bits_       = nullptr;
    int32_t               dib_w_          = 0;
    int32_t               dib_h_          = 0;
    int32_t               cur_win_w_      = 0;
    int32_t               cur_win_h_      = 0;
    POINT                 cur_pos_{ 0, 0 };
    HFONT                 font_name_      = nullptr;
    HFONT                 font_crumb_     = nullptr;
    HFONT                 font_meta_      = nullptr;

    std::atomic<uint64_t> stat_popups_shown_{ 0ULL };
    std::atomic<uint64_t> stat_suppressed_panel_vis_{ 0ULL };
    std::atomic<uint64_t> stat_suppressed_same_{ 0ULL };
    std::atomic<uint64_t> stat_suppressed_unfocused_{ 0ULL };
    std::atomic<uint64_t> stat_thumbs_rendered_{ 0ULL };
    std::atomic<uint64_t> stat_icons_rendered_{ 0ULL };
    std::atomic<bool>     last_panel_visible_{ false };
    std::atomic<uint64_t> stat_suppressed_unresolved_{ 0ULL };
    std::atomic<uint64_t> stat_suppressed_disabled_{ 0ULL };
    std::atomic<uint64_t> stat_probe_id_failed_{ 0ULL };
    std::atomic<uint64_t> stat_read_info_failed_{ 0ULL };
    std::atomic<uint64_t> stat_present_failed_{ 0ULL };
    std::atomic<bool>     last_resolved_palette_{ false };

    mutable std::mutex    diag_mu_;
    char                  last_layer_utf8_[128]{};
};

} // namespace csp_turbo
