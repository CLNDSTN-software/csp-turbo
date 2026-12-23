#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"
#include "ui_turbo_engines.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 2 (v3.2): Rule-Based + Learned Auto-Switch Tool by Selected Layer
//
// Verified against CLIPStudioPaint.exe (SHA-256 6a80a8ff...):
//   Hooks (3 total, all 15B branch-free & RIP-free):
//     1. URLayerOrderView::SetCachedCurrentLayer @ RVA 0xAF63D0  (Layer Palette + Timeline + Tab switch!)
//     2. PWLayerManager::SetCurrentLayer         @ RVA 0x22B0B50 (UI-thread fallback)
//     3. PWToolManager::SelectSubTool            @ RVA 0x2A93DF0 (Tracks manual tool switches + switch API)
//
//   Zero-call PWLayer metadata extraction:
//     - Layer Name (+0x130 PWString: heap +0x08 / SSO +0x20 / len +0x18)
//     - Layer Kind (17 kinds via +0x1BC, +0x160, +0x68 RB-tree)
//     - Layer Palette Color Tag (+0x1A8 enabled, RGB @ [+0x1AF, +0x1B3, +0x1B7])
//     - Blend Mode (+0x1A4 LayerComposite)
//     - Expression Color (ext-prop 0x5DD -> 0=Color, 1=Gray, 2=Mono; fallback mipmap +0xB8)
//     - Layer Toggles: Reference (0x28), Draft (0x2E==1), Clipped (+0x178&1),
//       Lock Transparent (+0x174&0x10), Lock Layer (+0x174&1), Layer Color Effect (0x0C),
//       Has Mask (+0x98), Inside Animation Folder (parent walk +0x1C0)
//
//   Zero-call PWToolVariantManager sub-tool tree enumeration:
//     - [toolMgr + 0x40] -> [+0xA0] root_node -> recursive children (+0x08..+0x10)
//     - Selectable leaf: [+0x20] != null && [+0xE8] == 0 && [+0xEC] == 0
//     - Sub-tool UUID (+0x80, 16B) & Display Name (+0x90, PWString)
//     - Persistent rules saved to csp_turbo_tool_rules.ini, resolved on startup!
// ============================================================================

using SetCachedCurLayerFn = void(__fastcall*)(void* view, BoostSharedPtr* layer_byval);
using LayerMgrSetCurFn    = void(__fastcall*)(void* lm, BoostSharedPtr* layer_byval, uint32_t clear_others, uint32_t* out_changed);
using SelectSubToolFn     = int32_t(__fastcall*)(void* toolMgr, BoostSharedPtr* node_byval);

enum class CspLayerKind : uint8_t {
    Unknown         = 0,
    Raster          = 1,
    Vector          = 2,
    Layer3D         = 3,
    Text            = 4,
    Folder          = 5,
    AnimationFolder = 6,
    FrameBorder     = 7,
    Camera2D        = 8,
    Correction      = 9,
    Gradient        = 10,
    Paper           = 11,
    SolidFill       = 12,
    SpeedLine       = 13,
    FileObject      = 14,
    ImageMaterial   = 15,
    Selection       = 16,
    Audio           = 17,
};

enum class LayerColorTag : uint8_t {
    Any    = 0, // wildcard for rule matching only
    None   = 1,
    Red    = 2, // #FF5A5A
    Orange = 3, // #FFAA82
    Yellow = 4, // #FFFF82
    Green  = 5, // #96FF96
    Blue   = 6, // #7878FF
    Purple = 7, // #C878FF
    Custom = 8, // any non-preset enabled palette color
    AnySet = 9, // rule wildcard: any palette color enabled (tag != None)
};

enum class LayerExprColor : uint8_t {
    Color      = 0,
    Gray       = 1,
    Monochrome = 2,
    Unknown    = 3,
};

enum LayerToggleBits : uint32_t {
    kToggleNone             = 0,
    kToggleReference        = 1u << 0, // Lighthouse icon (ext-prop 0x28 != 0)
    kToggleDraft            = 1u << 1, // Blue pencil icon (ext-prop 0x2E == 1)
    kToggleClipped          = 1u << 2, // Clip to Layer Below (+0x178 & 1)
    kToggleLockTransparent  = 1u << 3, // Lock Transparent Pixels (+0x174 & 0x10)
    kToggleLockLayer        = 1u << 4, // Lock Layer (+0x174 & 1)
    kToggleLayerColorEffect = 1u << 5, // Layer Color Effect enabled (ext-prop 0x0C != 0)
    kToggleHasMask          = 1u << 6, // Layer Mask present (+0x98 != nullptr)
    kToggleInsideAnimFolder = 1u << 7, // Ancestor is AnimationFolder
};

enum class NameMatchMode : uint8_t {
    Any        = 0,
    Contains   = 1,
    StartsWith = 2,
    Exact      = 3,
    EndsWith   = 4,
};

struct LayerUuidKey {
    uint64_t lo = 0;
    uint64_t hi = 0;

    bool valid() const noexcept { return (lo | hi) != 0; }
    bool operator==(const LayerUuidKey& o) const noexcept { return lo == o.lo && hi == o.hi; }
    bool operator!=(const LayerUuidKey& o) const noexcept { return !(*this == o); }
};

struct LayerUuidKeyHash {
    size_t operator()(const LayerUuidKey& k) const noexcept {
        uint64_t x = k.lo ^ (k.hi * 0x9E3779B97F4A7C15ULL);
        x ^= x >> 30;
        x *= 0xBF58476D1CE4E5B9ULL;
        x ^= x >> 27;
        return static_cast<size_t>(x);
    }
};

struct LayerSnapshot {
    LayerUuidKey   uuid{};
    std::wstring   name;
    CspLayerKind   kind         = CspLayerKind::Unknown;
    LayerColorTag  color_tag    = LayerColorTag::None;
    LayerExprColor expr_color   = LayerExprColor::Unknown;
    int32_t        blend_mode   = 0;
    uint32_t       toggle_flags = 0;
    uint32_t       color_tag_rgb = 0;   // 0xRRGGBB, for LayerColorTag::Custom
};

struct ToolAssignmentRule {
    bool          enabled       = true;
    NameMatchMode name_mode     = NameMatchMode::Any;
    std::wstring  name_pattern;                    // case-insensitive match
    int32_t       layer_kind    = -1;              // -1 = Any, else static_cast<int>(CspLayerKind)
    LayerColorTag color_tag     = LayerColorTag::Any;
    int32_t       blend_mode    = -1;              // -1 = Any, else CSP LayerComposite enum (0,2,8,11,12,14...)
    int32_t       expr_color    = -1;              // -1 = Any, 0=Color, 1=Gray, 2=Monochrome
    uint32_t      req_toggles   = 0;               // ALL bits here must be ON in layer.toggle_flags
    std::wstring  tool_uuid_hex;                   // 32 hex chars (16B PWUuid) for exact persistent match
    std::wstring  tool_name;                       // Display name fallback & UI label
};

// Safe RAII boost::weak_ptr<PWToolVariantNode> matching CSP's exact sp_counted_base layout!
struct WeakSubToolRef {
    void*    px = nullptr;
    uint8_t* pn = nullptr;

    WeakSubToolRef() noexcept = default;
    WeakSubToolRef(void* p, uint8_t* ctrl) noexcept : px(p), pn(ctrl) {
        if (pn) _InterlockedIncrement(reinterpret_cast<volatile long*>(pn + 0x0C));
    }
    WeakSubToolRef(const WeakSubToolRef& o) noexcept : px(o.px), pn(o.pn) {
        if (pn) _InterlockedIncrement(reinterpret_cast<volatile long*>(pn + 0x0C));
    }
    WeakSubToolRef(WeakSubToolRef&& o) noexcept : px(o.px), pn(o.pn) {
        o.px = nullptr;
        o.pn = nullptr;
    }
    WeakSubToolRef& operator=(const WeakSubToolRef& o) noexcept {
        if (this != &o) {
            reset();
            px = o.px;
            pn = o.pn;
            if (pn) _InterlockedIncrement(reinterpret_cast<volatile long*>(pn + 0x0C));
        }
        return *this;
    }
    WeakSubToolRef& operator=(WeakSubToolRef&& o) noexcept {
        if (this != &o) {
            reset();
            px = o.px;
            pn = o.pn;
            o.px = nullptr;
            o.pn = nullptr;
        }
        return *this;
    }
    ~WeakSubToolRef() noexcept { reset(); }

    void reset() noexcept {
        if (pn) {
            if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x0C)) == 0) {
                using VFn = void(__fastcall*)(void*);
                void** vt = *reinterpret_cast<void***>(pn);
                reinterpret_cast<VFn>(vt[2])(pn); // sp_counted_base::destroy()
            }
            pn = nullptr;
        }
        px = nullptr;
    }

    bool empty() const noexcept { return px == nullptr || pn == nullptr; }

    bool is_alive_seh() const noexcept {
        if (!px || !pn || reinterpret_cast<uintptr_t>(pn) < 0x10000ULL) return false;
        __try {
            return (*reinterpret_cast<const volatile long*>(pn + 0x08)) > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool try_lock(BoostSharedPtr& out) const noexcept {
        out.ptr  = nullptr;
        out.ctrl = nullptr;
        if (!px || !pn) return false;
        volatile long* uses = reinterpret_cast<volatile long*>(pn + 0x08);
        for (;;) {
            long c = *uses;
            if (c <= 0) return false;
            if (_InterlockedCompareExchange(uses, c + 1, c) == c) {
                out.ptr  = px;
                out.ctrl = pn;
                return true;
            }
        }
    }
};

struct SubToolEntry {
    std::wstring   uuid_hex;
    std::wstring   name;
    std::wstring   group_name;
    std::wstring   tool_name;
    std::wstring   display_label; // e.g. "Pen / G-pen"
    WeakSubToolRef ref;
};

// ============================================================================
// Pure Zero-Call Helpers (100% unit-testable!)
// ============================================================================
inline std::wstring to_lower_w(const std::wstring& s) {
    std::wstring r = s;
    for (wchar_t& c : r) c = static_cast<wchar_t>(std::towlower(c));
    return r;
}

inline std::wstring uuid16_to_hex(const uint8_t* bytes16) {
    static constexpr wchar_t kHex[] = L"0123456789ABCDEF";
    std::wstring out;
    out.resize(32);
    for (int i = 0; i < 16; ++i) {
        out[i * 2 + 0] = kHex[(bytes16[i] >> 4) & 0xFu];
        out[i * 2 + 1] = kHex[bytes16[i] & 0xFu];
    }
    return out;
}

inline bool read_pwstring_pod_seh(const uint8_t* pwstr, wchar_t* dst, size_t cap, size_t& out_len) noexcept {
    out_len = 0;
    if (cap > 0 && dst) dst[0] = L'\0';
    if (!pwstr || !dst || cap == 0 || reinterpret_cast<uintptr_t>(pwstr) < 0x10000ULL) return false;
    __try {
        const int32_t len = *reinterpret_cast<const int32_t*>(pwstr + 0x18);
        if (len == 0) {
            out_len = 0;
            dst[0] = L'\0';
            return true;
        }
        if (len < 0 || len > 1024) return false;
        const auto* heap = *reinterpret_cast<const wchar_t* const*>(pwstr + 0x08);
        const wchar_t* data = heap ? heap : reinterpret_cast<const wchar_t*>(pwstr + 0x20);
        if (!data || reinterpret_cast<uintptr_t>(data) < 0x10000ULL) return false;
        const size_t copy_n = (static_cast<size_t>(len) < (cap - 1)) ? static_cast<size_t>(len) : (cap - 1);
        for (size_t i = 0; i < copy_n; ++i) {
            dst[i] = data[i];
        }
        dst[copy_n] = L'\0';
        out_len = copy_n;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_len = 0;
        dst[0] = L'\0';
        return false;
    }
}

inline bool read_pwstring_safe(const uint8_t* pwstr, std::wstring& out) {
    out.clear();
    wchar_t buf[256]{};
    size_t len = 0;
    if (!read_pwstring_pod_seh(pwstr, buf, 256, len)) return false;
    if (len > 0) out.assign(buf, len);
    return true;
}

inline const uint8_t* pw_layer_find_ext_holder(const uint8_t* layer, uint32_t prop_id) noexcept {
    if (!layer) return nullptr;
    const auto* head = *reinterpret_cast<const uint8_t* const*>(layer + 0x68);
    if (!head) return nullptr;
    const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x08); // root
    int guard = 0;
    while (cur && cur[0x19] == 0 && guard < 64) { // +0x19 = _Isnil
        const uint32_t key = *reinterpret_cast<const uint32_t*>(cur + 0x20);
        if (prop_id < key) {
            cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x00);
        } else if (prop_id > key) {
            cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
        } else {
            return *reinterpret_cast<const uint8_t* const*>(cur + 0x28); // boost::any::holder*
        }
        ++guard;
    }
    return nullptr;
}

inline bool pw_layer_has_ext_prop(const uint8_t* layer, uint32_t prop_id) noexcept {
    return pw_layer_find_ext_holder(layer, prop_id) != nullptr;
}

inline bool pw_layer_get_ext_int32(const uint8_t* layer, uint32_t prop_id, int32_t& out_val) noexcept {
    const uint8_t* holder = pw_layer_find_ext_holder(layer, prop_id);
    if (!holder) return false;
    out_val = *reinterpret_cast<const int32_t*>(holder + 0x08);
    return true;
}

// Canonical CSP 5.2.1.0 PWLightTableReferUtility::IsLightTableLayer (0x1424E2B70):
//   (HasExtProp(0x0708) || HasExtProp(0x0709)) && (GetExtInt32(0x07DA) != 0)
// Light Table proxy layers are real PWLayer nodes appended under doc_root (PWLayerManager+0x08)
// carrying the referenced layer's exact name (e.g. "Black").
inline bool is_pw_layer_light_table(const uint8_t* layer) noexcept {
    if (!layer) return false;
    if (!pw_layer_has_ext_prop(layer, 0x0708u) && !pw_layer_has_ext_prop(layer, 0x0709u)) {
        return false;
    }
    int32_t flag = 0;
    return pw_layer_get_ext_int32(layer, 0x07DAu, flag) && (flag != 0);
}

inline CspLayerKind classify_pw_layer_kind(const uint8_t* layer) noexcept {
    if (!layer) return CspLayerKind::Unknown;
    // Dynamic PWLayer folder_flags offset from CspSymbolTable (0x1C4 on CSP 5.2.1.0)
    const uint32_t folder_flags = *reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags);
    const auto* ext_head = *reinterpret_cast<const uint8_t* const*>(layer + 0x68);
    if ((folder_flags & 1u) != 0u) {
        if (!ext_head) return CspLayerKind::Folder;
        if (pw_layer_has_ext_prop(layer, 0x07D0u)) return CspLayerKind::AnimationFolder;
        if (pw_layer_has_ext_prop(layer, 0x044Cu)) return CspLayerKind::FrameBorder;
        if (pw_layer_has_ext_prop(layer, 0x0A8Cu)) return CspLayerKind::Camera2D;
        return CspLayerKind::Folder;
    }
    if (!ext_head) return CspLayerKind::Raster;
    if (pw_layer_has_ext_prop(layer, 0x0191u) || pw_layer_has_ext_prop(layer, 0x0190u)) return CspLayerKind::Layer3D;
    if (pw_layer_has_ext_prop(layer, 0x00C8u)) return CspLayerKind::Text;
    if (pw_layer_has_ext_prop(layer, 0x02BCu)) return CspLayerKind::Correction;
    if (pw_layer_has_ext_prop(layer, 0x0320u)) return CspLayerKind::Gradient;
    if (pw_layer_has_ext_prop(layer, 0x0384u)) {
        const uint32_t ltype = *reinterpret_cast<const uint32_t*>(layer + 0x160);
        return ((ltype & 0x200u) != 0u) ? CspLayerKind::Paper : CspLayerKind::SolidFill;
    }
    if (pw_layer_has_ext_prop(layer, 0x0014u)) return CspLayerKind::Vector;
    if (pw_layer_has_ext_prop(layer, 0x06A4u)) return CspLayerKind::SpeedLine;
    if (pw_layer_has_ext_prop(layer, 0x0708u)) return CspLayerKind::FileObject;
    if (pw_layer_has_ext_prop(layer, 0x0064u)) return CspLayerKind::ImageMaterial;
    if (pw_layer_has_ext_prop(layer, 0x04B0u)) return CspLayerKind::Selection;
    if (pw_layer_has_ext_prop(layer, 0x08FCu)) return CspLayerKind::Audio;
    return CspLayerKind::Raster;
}

inline LayerColorTag classify_palette_color_rgb(uint32_t enabled, uint8_t r, uint8_t g, uint8_t b) noexcept {
    if (enabled == 0u) return LayerColorTag::None;
    struct Preset { LayerColorTag tag; int r, g, b; };
    static constexpr Preset kPresets[6] = {
        { LayerColorTag::Red,    255,  90,  90 }, // #FF5A5A
        { LayerColorTag::Orange, 255, 170, 130 }, // #FFAA82
        { LayerColorTag::Yellow, 255, 255, 130 }, // #FFFF82
        { LayerColorTag::Green,  150, 255, 150 }, // #96FF96
        { LayerColorTag::Blue,   120, 120, 255 }, // #7878FF
        { LayerColorTag::Purple, 200, 120, 255 }, // #C878FF
    };
    for (const auto& p : kPresets) {
        const int dr = static_cast<int>(r) - p.r;
        const int dg = static_cast<int>(g) - p.g;
        const int db = static_cast<int>(b) - p.b;
        if (dr * dr + dg * dg + db * db <= 16 * 16) {
            return p.tag;
        }
    }
    return LayerColorTag::Custom;
}

inline bool matches_tool_rule(const ToolAssignmentRule& rule, const LayerSnapshot& snap) {
    if (!rule.enabled) return false;

    // 1. Layer Name criterion
    if (rule.name_mode != NameMatchMode::Any && !rule.name_pattern.empty()) {
        const std::wstring lname = to_lower_w(snap.name);
        const std::wstring pat   = to_lower_w(rule.name_pattern);
        if (rule.name_mode == NameMatchMode::Contains) {
            if (lname.find(pat) == std::wstring::npos) return false;
        } else if (rule.name_mode == NameMatchMode::StartsWith) {
            if (lname.size() < pat.size() || lname.compare(0, pat.size(), pat) != 0) return false;
        } else if (rule.name_mode == NameMatchMode::Exact) {
            if (lname != pat) return false;
        } else if (rule.name_mode == NameMatchMode::EndsWith) {
            if (lname.size() < pat.size() || lname.compare(lname.size() - pat.size(), pat.size(), pat) != 0) return false;
        }
    }

    // 2. Layer Kind criterion
    if (rule.layer_kind >= 0 && static_cast<int32_t>(snap.kind) != rule.layer_kind) {
        return false;
    }

    // 3. Layer Palette Color Tag criterion
    if (rule.color_tag == LayerColorTag::AnySet) {
        if (snap.color_tag == LayerColorTag::None) return false;
    } else if (rule.color_tag != LayerColorTag::Any) {
        if (snap.color_tag != rule.color_tag) return false;
    }

    // 4. Blend Mode criterion
    if (rule.blend_mode >= 0 && snap.blend_mode != rule.blend_mode) {
        return false;
    }

    // 5. Expression Color criterion
    if (rule.expr_color >= 0 && static_cast<int32_t>(snap.expr_color) != rule.expr_color) {
        return false;
    }

    // 6. Layer Settings / Toggles bitmask (all requested toggles must be set)
    if (rule.req_toggles != 0u && ((snap.toggle_flags & rule.req_toggles) != rule.req_toggles)) {
        return false;
    }

    return true;
}

inline const wchar_t* layer_kind_label(int32_t kind) noexcept {
    switch (kind) {
        case -1: return L"Any Type";
        case static_cast<int32_t>(CspLayerKind::Raster):          return L"Raster";
        case static_cast<int32_t>(CspLayerKind::Vector):          return L"Vector";
        case static_cast<int32_t>(CspLayerKind::Layer3D):         return L"3D";
        case static_cast<int32_t>(CspLayerKind::Text):            return L"Text";
        case static_cast<int32_t>(CspLayerKind::Folder):          return L"Folder";
        case static_cast<int32_t>(CspLayerKind::AnimationFolder): return L"Anim Folder";
        case static_cast<int32_t>(CspLayerKind::FrameBorder):     return L"Frame Border";
        case static_cast<int32_t>(CspLayerKind::Camera2D):        return L"2D Camera";
        case static_cast<int32_t>(CspLayerKind::Correction):      return L"Correction";
        case static_cast<int32_t>(CspLayerKind::Gradient):        return L"Gradient";
        case static_cast<int32_t>(CspLayerKind::Paper):           return L"Paper";
        case static_cast<int32_t>(CspLayerKind::SolidFill):       return L"Solid Fill";
        default:                                                 return L"Other";
    }
}

inline const wchar_t* color_tag_label(LayerColorTag t) noexcept {
    switch (t) {
        case LayerColorTag::Any:    return L"Any Color";
        case LayerColorTag::None:   return L"No Tag";
        case LayerColorTag::Red:    return L"Red";
        case LayerColorTag::Orange: return L"Orange";
        case LayerColorTag::Yellow: return L"Yellow";
        case LayerColorTag::Green:  return L"Green";
        case LayerColorTag::Blue:   return L"Blue";
        case LayerColorTag::Purple: return L"Purple";
        case LayerColorTag::Custom: return L"Custom Color";
        case LayerColorTag::AnySet: return L"Any Colored Tag";
        default:                    return L"Any";
    }
}

inline const wchar_t* blend_mode_label(int32_t bm) noexcept {
    switch (bm) {
        case -1: return L"Any Blend";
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
        case 30: return L"Through";
        case 36: return L"Divide";
        // Tools only (CSP's command table 0x11D3AA0: toolcompositeerase = 27, ...)
        case 27: return L"Erase";
        case 29: return L"Background";
        case 31: return L"Replace alpha";
        case 32: return L"Black burn";
        case 33: return L"White dodge";
        case 34: return L"Compare density";
        case 35: return L"Erase (compare)";
        default: return L"Custom Blend";
    }
}

inline std::wstring format_rule_summary(const ToolAssignmentRule& r) {
    std::wstring s;
    auto add = [&](const std::wstring& part) {
        if (!s.empty()) s += L" + ";
        s += part;
    };
    if (r.name_mode != NameMatchMode::Any && !r.name_pattern.empty()) {
        const wchar_t* op = (r.name_mode == NameMatchMode::Exact) ? L"="
                          : (r.name_mode == NameMatchMode::StartsWith) ? L"starts:"
                          : (r.name_mode == NameMatchMode::EndsWith) ? L"ends:" : L"~";
        add(std::wstring(L"Name") + op + L"\"" + r.name_pattern + L"\"");
    }
    if (r.layer_kind >= 0) add(layer_kind_label(r.layer_kind));
    if (r.color_tag != LayerColorTag::Any) add(std::wstring(L"Tag:") + color_tag_label(r.color_tag));
    if (r.blend_mode >= 0) add(std::wstring(L"Blend:") + blend_mode_label(r.blend_mode));
    if (r.expr_color == 0) add(L"Expr:Color");
    else if (r.expr_color == 1) add(L"Expr:Gray");
    else if (r.expr_color == 2) add(L"Expr:Mono");
    if (r.req_toggles & kToggleReference)        add(L"Ref");
    if (r.req_toggles & kToggleDraft)            add(L"Draft");
    if (r.req_toggles & kToggleClipped)          add(L"Clipped");
    if (r.req_toggles & kToggleLockTransparent)  add(L"LockAlpha");
    if (r.req_toggles & kToggleLockLayer)        add(L"Locked");
    if (r.req_toggles & kToggleLayerColorEffect) add(L"LayerColor");
    if (r.req_toggles & kToggleHasMask)          add(L"Masked");
    if (r.req_toggles & kToggleInsideAnimFolder) add(L"InAnimFolder");
    if (s.empty()) s = L"(Any Layer)";
    s += L"  ->  ";
    s += r.tool_name.empty() ? r.tool_uuid_hex : r.tool_name;
    return s;
}

inline std::vector<ToolAssignmentRule> load_tool_rules_from_ini(const wchar_t* ini_path) {
    std::vector<ToolAssignmentRule> out;
    if (!ini_path || GetFileAttributesW(ini_path) == INVALID_FILE_ATTRIBUTES) return out;

    const int count = static_cast<int>(GetPrivateProfileIntW(L"meta", L"count", 0, ini_path));
    if (count <= 0 || count > 256) return out;

    for (int i = 0; i < count; ++i) {
        wchar_t sec[32]{};
        std::swprintf(sec, 32, L"rule_%d", i);

        ToolAssignmentRule r;
        r.enabled    = GetPrivateProfileIntW(sec, L"enabled", 1, ini_path) != 0;
        r.name_mode  = static_cast<NameMatchMode>(GetPrivateProfileIntW(sec, L"name_mode", 0, ini_path));
        r.layer_kind = static_cast<int32_t>(GetPrivateProfileIntW(sec, L"layer_kind", -1, ini_path));
        r.color_tag  = static_cast<LayerColorTag>(GetPrivateProfileIntW(sec, L"color_tag", 0, ini_path));
        r.blend_mode = static_cast<int32_t>(GetPrivateProfileIntW(sec, L"blend_mode", -1, ini_path));
        r.expr_color = static_cast<int32_t>(GetPrivateProfileIntW(sec, L"expr_color", -1, ini_path));
        r.req_toggles = static_cast<uint32_t>(GetPrivateProfileIntW(sec, L"req_toggles", 0, ini_path));

        wchar_t buf[256]{};
        GetPrivateProfileStringW(sec, L"name_pattern", L"", buf, 256, ini_path);
        r.name_pattern = buf;
        GetPrivateProfileStringW(sec, L"tool_uuid", L"", buf, 256, ini_path);
        r.tool_uuid_hex = buf;
        GetPrivateProfileStringW(sec, L"tool_name", L"", buf, 256, ini_path);
        r.tool_name = buf;

        if (!r.tool_uuid_hex.empty() || !r.tool_name.empty()) {
            out.push_back(std::move(r));
        }
    }
    return out;
}

inline void save_tool_rules_to_ini(const std::vector<ToolAssignmentRule>& rules, const wchar_t* ini_path) {
    if (!ini_path) return;
    // Clear previous file cleanly so stale rule_N sections never linger
    FILE* f = nullptr;
    if (_wfopen_s(&f, ini_path, L"wb") == 0 && f) {
        // UTF-16LE BOM so GetPrivateProfileStringW handles Unicode Japanese/English layer & tool names cleanly!
        const uint16_t bom = 0xFEFFu;
        std::fwrite(&bom, sizeof(bom), 1, f);
        std::fclose(f);
    }
    wchar_t buf[32]{};
    std::swprintf(buf, 32, L"%u", static_cast<unsigned>(rules.size()));
    WritePrivateProfileStringW(L"meta", L"count", buf, ini_path);

    for (size_t i = 0; i < rules.size(); ++i) {
        const auto& r = rules[i];
        wchar_t sec[32]{};
        std::swprintf(sec, 32, L"rule_%u", static_cast<unsigned>(i));

        auto w_int = [&](const wchar_t* k, int32_t v) {
            std::swprintf(buf, 32, L"%d", v);
            WritePrivateProfileStringW(sec, k, buf, ini_path);
        };
        auto w_u32 = [&](const wchar_t* k, uint32_t v) {
            std::swprintf(buf, 32, L"%u", v);
            WritePrivateProfileStringW(sec, k, buf, ini_path);
        };
        w_int(L"enabled",    r.enabled ? 1 : 0);
        w_int(L"name_mode",  static_cast<int32_t>(r.name_mode));
        WritePrivateProfileStringW(sec, L"name_pattern", r.name_pattern.c_str(), ini_path);
        w_int(L"layer_kind", r.layer_kind);
        w_int(L"color_tag",  static_cast<int32_t>(r.color_tag));
        w_int(L"blend_mode", r.blend_mode);
        w_int(L"expr_color", r.expr_color);
        w_u32(L"req_toggles", r.req_toggles);
        WritePrivateProfileStringW(sec, L"tool_uuid", r.tool_uuid_hex.c_str(), ini_path);
        WritePrivateProfileStringW(sec, L"tool_name", r.tool_name.c_str(), ini_path);
    }
}

class AutoToolSwitcher {
public:
    static constexpr UINT     kMsgDoAutoSwitch = WM_APP + 0x51;
    static constexpr UINT_PTR kTimerRetry      = 1;
    static constexpr uint32_t kRetryIntervalMs = 20;
    static constexpr uint32_t kMaxRetries      = 75; // 1.5s max wait for mouse-up / modifier release

    void init(uint8_t* exe_base, SelectSubToolFn* orig_select_ptr,
              const wchar_t* rules_primary, const wchar_t* rules_mirror) noexcept {
        fn_is_busy_      = nullptr; // 5.2.1.0: mouse-up + disabled-flag guard handles busy state safely without RVA drift
        bind_native_apis(exe_base);
        orig_select_ptr_ = orig_select_ptr;
        rules_primary_   = rules_primary ? rules_primary : L"";
        rules_mirror_    = rules_mirror  ? rules_mirror  : L"";

        std::vector<ToolAssignmentRule> loaded;
        if (!rules_primary_.empty() && GetFileAttributesW(rules_primary_.c_str()) != INVALID_FILE_ATTRIBUTES) {
            loaded = load_tool_rules_from_ini(rules_primary_.c_str());
        } else if (!rules_mirror_.empty() && GetFileAttributesW(rules_mirror_.c_str()) != INVALID_FILE_ATTRIBUTES) {
            loaded = load_tool_rules_from_ini(rules_mirror_.c_str());
        }
        std::lock_guard<std::mutex> lk(mtx_);
        rules_ = std::move(loaded);
    }

    // Live hot-upgrade of Gen-0 AutoToolSwitcher's hidden message window WndProc & function pointers
    // (0 bytes added to sizeof(AutoToolSwitcher) -> 100% Gen-0 ABI-compatible!)
    using DiagLogFn        = void(*)(const char*);
    using GetMainToolMgrFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_tm_sp);
    using GetVariantMgrFn  = BoostSharedPtr*(__fastcall*)(void* tm, BoostSharedPtr* out_vm_sp);
    using FindNodeByUuidFn = BoostSharedPtr*(__fastcall*)(void* vm, BoostSharedPtr* out_node_sp,
                                                          const uint8_t* uuid16, int32_t check_disabled);
    using NodeGetVDataFn   = BoostSharedPtr*(__fastcall*)(void* node, BoostSharedPtr* out_vdata_sp);

    static inline DiagLogFn        s_diag_log_fn          = nullptr;
    static inline GetMainToolMgrFn s_fn_get_main_tool_mgr = nullptr;
    static inline GetVariantMgrFn  s_fn_get_variant_mgr   = nullptr;
    static inline FindNodeByUuidFn s_fn_find_node_by_uuid = nullptr;
    static inline NodeGetVDataFn   s_fn_node_get_vdata    = nullptr;
    static inline std::atomic<uint32_t> s_diag_resolve_fails{0};
    static inline std::atomic<uint32_t> s_diag_switch_logs{0};

    static void bind_native_apis(uint8_t* exe_base) noexcept {
        if (!exe_base) return;
        s_fn_get_main_tool_mgr = g_sym_table.helper_fn<GetMainToolMgrFn>("PWToolManager::GetMainToolMgr");
        s_fn_get_variant_mgr   = g_sym_table.helper_fn<GetVariantMgrFn>("PWToolManager::GetVariantMgr");
        s_fn_find_node_by_uuid = g_sym_table.helper_fn<FindNodeByUuidFn>("PWToolManager::FindNodeByUuid");
        s_fn_node_get_vdata    = g_sym_table.helper_fn<NodeGetVDataFn>("SubToolNode::GetVData");
    }

    static void diag_log(const char* msg) noexcept {
        if (s_diag_log_fn && msg) s_diag_log_fn(msg);
    }

    void hot_upgrade_wndproc(uint8_t* exe_base, SelectSubToolFn* orig_select_ptr, DiagLogFn log_fn = nullptr) noexcept {
        if (exe_base) {
            fn_is_busy_ = nullptr;
            bind_native_apis(exe_base);
        }
        if (orig_select_ptr) orig_select_ptr_ = orig_select_ptr;
        if (log_fn)          s_diag_log_fn    = log_fn;
        s_diag_resolve_fails.store(0, std::memory_order_relaxed);
        s_diag_switch_logs.store(0, std::memory_order_relaxed);

        // Immediately repair cached tool_mgr_ to CSP's true main PWToolManager (0x142A83530)!
        ScopedBoostSp main_tm;
        if (acquire_main_tool_mgr_seh(main_tm.sp) && main_tm.sp.ptr) {
            tool_mgr_.store(main_tm.sp.ptr, std::memory_order_release);
        }

        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && IsWindow(mh)) {
            SetWindowLongPtrW(mh, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&AutoToolSwitcher::msg_wnd_proc));
        }
        // Reset cur_layer_uuid_ & prune any stale zombie entries from seen_tools_by_uuid_
        {
            std::lock_guard<std::mutex> lk(mtx_);
            cur_layer_uuid_ = {};
            for (auto it = seen_tools_by_uuid_.begin(); it != seen_tools_by_uuid_.end(); ) {
                if (!it->second.ref.is_alive_seh() || !has_live_node_seh(it->second.ref.px)) {
                    it = seen_tools_by_uuid_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        probe_and_log_rules_state();
    }

    void probe_and_log_rules_state() const noexcept {
        if (!s_diag_log_fn) return;
        void* cached_tm = tool_mgr_.load(std::memory_order_acquire);
        ScopedBoostSp main_tm;
        acquire_main_tool_mgr_seh(main_tm.sp);
        void* tm = main_tm.sp.ptr ? main_tm.sp.ptr : cached_tm;
        const uint8_t* root = nullptr;
        const bool has_root = tm ? get_root_node_pod_seh(tm, root) : false;
        std::vector<ToolAssignmentRule> rc;
        size_t seen_cnt = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            rc = rules_;
            seen_cnt = seen_tools_by_uuid_.size();
        }
        TreeSearchDiag td{};
        if (has_root && root) {
            find_subtool_in_tree_seh(root, nullptr, false, nullptr, nullptr, td);
        }
        char buf[384];
        std::snprintf(
            buf, sizeof(buf),
            "[AutoTool-Probe] main_tm=0x%llX cached_tm=0x%llX root=0x%llX visited=%u leaves=%u no_vdata_leaves=%u max_depth=%u seen=%zu rules=%zu",
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(main_tm.sp.ptr)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cached_tm)),
            static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(root)),
            td.visited, td.leaves, td.no_vdata_leaves, td.max_depth, seen_cnt, rc.size()
        );
        diag_log(buf);

        bool any_miss = false;
        for (size_t i = 0; i < rc.size() && i < 8; ++i) {
            TreeSearchDiag rd{};
            WeakSubToolRef found = resolve_subtool_ref_diag(rc[i].tool_uuid_hex, rc[i].tool_name, rd);
            if (found.empty()) any_miss = true;
            char rbuf[384];
            char tname_u8[96]{}, tuuid_u8[48]{};
            write_utf8_trunc(rc[i].tool_name, tname_u8, sizeof(tname_u8));
            write_utf8_trunc(rc[i].tool_uuid_hex, tuuid_u8, sizeof(tuuid_u8));
            std::snprintf(
                rbuf, sizeof(rbuf),
                "[AutoTool-Probe] rule[%zu] en=%d uuid=%s tool=\"%s\" -> %s (by=%s alive=%d node=%d dis=%d hid=%d no_vdata_hit=%u)",
                i, rc[i].enabled ? 1 : 0, tuuid_u8, tname_u8,
                found.empty() ? "NOT_FOUND" : "OK",
                rd.match_how ? rd.match_how : "none",
                found.is_alive_seh() ? 1 : 0,
                (!found.empty() && has_live_node_seh(found.px)) ? 1 : 0,
                rd.matched_disabled, rd.matched_hidden, rd.matched_no_vdata
            );
            diag_log(rbuf);
        }

        // If any rule missed, log the top-level children of root so we immediately see what tree main_tm holds
        if (any_miss && has_root && root) {
            const BoostSharedPtr* beg = nullptr;
            ptrdiff_t n = 0;
            if (read_node_children_pod_seh(root, beg, n)) {
                std::string sample;
                for (ptrdiff_t i = 0; i < n && i < 12; ++i) {
                    RawTreeChild raw{};
                    if (!read_tree_child_pod_seh(beg, i, raw)) continue;
                    char nm[64]{};
                    std::wstring ws(raw.info.name_buf, raw.info.name_len);
                    write_utf8_trunc(ws, nm, sizeof(nm));
                    if (!sample.empty()) sample += ", ";
                    char item[96]{};
                    std::snprintf(item, sizeof(item), "\"%s\"(ch=%d,vd=%d)", nm, raw.child_count, raw.vdata_sp.ptr ? 1 : 0);
                    sample += item;
                }
                char sbuf[512];
                std::snprintf(sbuf, sizeof(sbuf), "[AutoTool-Probe] root_children(n=%lld): %s",
                              static_cast<long long>(n), sample.c_str());
                diag_log(sbuf);
            }
        }
    }

    std::vector<ToolAssignmentRule> get_rules() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return rules_;
    }

    void set_rules_and_save(const std::vector<ToolAssignmentRule>& new_rules) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            rules_ = new_rules;
            // Allow immediate re-evaluation on the next layer click after editing rules!
            cur_layer_uuid_ = {};
        }
        if (!rules_primary_.empty()) save_tool_rules_to_ini(new_rules, rules_primary_.c_str());
        if (!rules_mirror_.empty())  save_tool_rules_to_ini(new_rules, rules_mirror_.c_str());
    }

    // Enumerate every selectable CSP sub-tool from main PWToolManager ([toolMgr + 0x40] -> [+0xA0])
    std::vector<SubToolEntry> enumerate_subtools() const {
        std::vector<SubToolEntry> list;
        ScopedBoostSp main_tm;
        acquire_main_tool_mgr_seh(main_tm.sp);
        void* tm = main_tm.sp.ptr ? main_tm.sp.ptr : tool_mgr_.load(std::memory_order_acquire);
        if (tm) {
            const uint8_t* root = nullptr;
            if (get_root_node_pod_seh(tm, root) && root) {
                walk_subtool_node_safe(root, L"", L"", 0, list);
            }
        }
        // Fallback: also include any live sub-tools seen via SelectSubTool if tree wasn't available yet
        if (list.empty()) {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto& kv : seen_tools_by_uuid_) {
                if (kv.second.ref.is_alive_seh() && has_live_node_seh(kv.second.ref.px)) {
                    list.push_back(kv.second);
                }
            }
        }
        return list;
    }

    bool get_current_subtool_info(std::wstring& out_uuid_hex, std::wstring& out_name) const {
        std::lock_guard<std::mutex> lk(mtx_);
        if (cur_tool_uuid_hex_.empty() && cur_tool_name_.empty()) return false;
        out_uuid_hex = cur_tool_uuid_hex_;
        out_name     = cur_tool_name_;
        return true;
    }

    // Called from PWToolManager::SelectSubTool detour (0x142A93DF0) on UI thread.
    // VERIFIED ABI (0x142A93E9E -> 0x142ABD630):
    //   `data_byval` is `boost::shared_ptr<PWToolVariantData>` (NOT PWToolVariantNode!).
    //   Its owning PWToolVariantNode is weak_ptr at `[PWToolVariantData + 0x30 / +0x38]`.
    void on_manual_tool_select(
        void*                 tool_mgr,
        const BoostSharedPtr* data_byval,
        DWORD                 ui_tid,
        TurboStats&           stats,
        bool                  track
    ) {
        if (!tool_mgr || !data_byval || !data_byval->ptr || !data_byval->ctrl) return;
        if (ui_tid != 0 && GetCurrentThreadId() != ui_tid) return;

        // Ignore secondary PWToolManager instances (e.g., Sub-View / dialog toolbars with ~10 tools)!
        // Only track CSP's one true main PWToolManager (0x142A83530).
        ScopedBoostSp main_tm;
        if (acquire_main_tool_mgr_seh(main_tm.sp) && main_tm.sp.ptr) {
            if (tool_mgr != main_tm.sp.ptr) {
                tool_mgr_.store(main_tm.sp.ptr, std::memory_order_release);
                return;
            }
        }

        void* vm = nullptr;
        if (!read_ptr_seh(reinterpret_cast<const uint8_t*>(tool_mgr) + 0x40, vm) || !vm) return;

        ensure_msg_window_on_ui_thread();
        tool_mgr_.store(tool_mgr, std::memory_order_release);

        // Safely resolve PWToolVariantData -> PWToolVariantNode (+0x30/+0x38) -> UUID (+0x80) & Name (+0x90/+0x118)
        RawSubToolInfo info{};
        const uint8_t* node_ptr = nullptr;
        std::wstring uuid_hex, name;
        if (lock_node_from_variant_data_pod_seh(reinterpret_cast<const uint8_t*>(data_byval->ptr), node_ptr) &&
            read_subtool_node_pod_seh(node_ptr, info)) {
            uuid_hex = uuid16_to_hex(info.uuid16);
            if (info.name_len > 0) name.assign(info.name_buf, info.name_len);
        }

        if (track && !name.empty()) {
            write_utf8_trunc(name, stats.auto_tool_last_tool_utf8, sizeof(stats.auto_tool_last_tool_utf8));
        }

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!uuid_hex.empty()) cur_tool_uuid_hex_ = uuid_hex;
            if (!name.empty())     cur_tool_name_     = name;
            if (!uuid_hex.empty()) {
                SubToolEntry e;
                e.uuid_hex      = uuid_hex;
                e.name          = name;
                e.display_label = name.empty() ? uuid_hex : name;
                e.ref           = WeakSubToolRef(data_byval->ptr, data_byval->ctrl);
                seen_tools_by_uuid_[uuid_hex] = std::move(e);
            }
        }

        if (in_auto_switch_.load(std::memory_order_relaxed)) {
            return; // ignore our own programmatic switch!
        }

        std::lock_guard<std::mutex> lk(mtx_);
        WeakSubToolRef ref(data_byval->ptr, data_byval->ctrl);
        if (cur_layer_uuid_.valid()) {
            const bool is_new = (layer_map_.find(cur_layer_uuid_) == layer_map_.end());
            layer_map_[cur_layer_uuid_] = ref;
            if (is_new && track) {
                stats.auto_tool_learned_layers.store(layer_map_.size(), std::memory_order_relaxed);
            }
        }
        if (cur_layer_kind_ != CspLayerKind::Unknown) {
            const bool is_new = (kind_map_.find(cur_layer_kind_) == kind_map_.end());
            kind_map_[cur_layer_kind_] = ref;
            if (is_new && track) {
                stats.auto_tool_learned_types.store(kind_map_.size(), std::memory_order_relaxed);
            }
        }
    }

    static bool read_sp_pod_seh(const BoostSharedPtr* sp, void*& out_ptr, void*& out_ctrl) noexcept {
        out_ptr = nullptr;
        out_ctrl = nullptr;
        if (!sp) return false;
        __try {
            out_ptr  = sp->ptr;
            out_ctrl = sp->ctrl;
            return out_ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_ptr = nullptr;
            out_ctrl = nullptr;
            return false;
        }
    }

    // Called from layer-selection hooks (0x140AF63D0 & 0x1422B0B50) on UI thread
    void on_layer_selected(
        const BoostSharedPtr* layer_byval,
        DWORD                 ui_tid,
        bool                  feature_enabled,
        uint32_t              mode,
        TurboStats*           stats,
        bool                  track
    ) noexcept {
        void* layer_ptr = nullptr;
        void* layer_ctrl = nullptr;
        if (!read_sp_pod_seh(layer_byval, layer_ptr, layer_ctrl)) return;
        if (ui_tid != 0 && GetCurrentThreadId() != ui_tid) return;
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::ExpandedActions)) return;

        try {
            on_layer_selected_impl(layer_ptr, feature_enabled, mode, stats, track);
        } catch (...) {}
    }

    void on_layer_selected_impl(
        void*       layer_ptr,
        bool        feature_enabled,
        uint32_t    mode,
        TurboStats* stats,
        bool        track
    ) {
        (void)mode;
        LayerSnapshot snap{};
        if (!read_layer_snapshot_safe(reinterpret_cast<const uint8_t*>(layer_ptr), snap)) {
            return;
        }
        if (!snap.uuid.valid()) return;

        ensure_msg_window_on_ui_thread();

        WeakSubToolRef chosen{};
        bool matched_rule = false;
        std::wstring rule_uuid, rule_name;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (snap.uuid == cur_layer_uuid_) return; // unchanged layer -> skip!
            cur_layer_uuid_ = snap.uuid;
            cur_layer_kind_ = snap.kind;

            if (!feature_enabled) return;

            // Priority 1: Explicit User-Defined Rules (name, color tag, toggles, blend mode, expr color, type!)
            for (const auto& r : rules_) {
                if (matches_tool_rule(r, snap)) {
                    matched_rule = true;
                    rule_uuid    = r.tool_uuid_hex;
                    rule_name    = r.tool_name;
                    break;
                }
            }

            if (!matched_rule && mode != 3) {
                // Priority 2: Learned per-layer / per-layer-type memory (skip zombie nodes!)
                if (mode == 0 || mode == 2) {
                    auto it = layer_map_.find(snap.uuid);
                    if (it != layer_map_.end() && it->second.is_alive_seh() && has_live_node_seh(it->second.px)) {
                        chosen = it->second;
                    }
                }
                if (chosen.empty() && (mode == 1 || mode == 2)) {
                    auto it = kind_map_.find(snap.kind);
                    if (it != kind_map_.end() && it->second.is_alive_seh() && has_live_node_seh(it->second.px)) {
                        chosen = it->second;
                    }
                }
            }
        }

        if (track && stats) {
            std::wstring dbg = snap.name + L" | kind=" + layer_kind_label(static_cast<int32_t>(snap.kind))
                             + L" tag=" + color_tag_label(snap.color_tag)
                             + L" blend=" + blend_mode_label(snap.blend_mode)
                             + L" rule=" + (matched_rule ? (L"MATCH->" + rule_name) : L"none");
            write_utf8_trunc(dbg, stats->auto_tool_last_layer_utf8, sizeof(stats->auto_tool_last_layer_utf8));
        }

        // Resolve matched rule's target sub-tool live from CSP's PWToolVariantManager tree (or seen cache)
        if (matched_rule) {
            TreeSearchDiag td{};
            chosen = resolve_subtool_ref_diag(rule_uuid, rule_name, td);
            if (!chosen.empty()) {
                if (track && stats) {
                    stats->auto_tool_rule_matches.fetch_add(1, std::memory_order_relaxed);
                }
            } else {
                if (track && stats) {
                    stats->auto_tool_drop_resolve.fetch_add(1, std::memory_order_relaxed);
                }
                if (s_diag_resolve_fails.fetch_add(1, std::memory_order_relaxed) < 5u) {
                    char buf[384], l_u8[64]{}, t_u8[64]{}, u_u8[48]{};
                    write_utf8_trunc(snap.name, l_u8, sizeof(l_u8));
                    write_utf8_trunc(rule_name, t_u8, sizeof(t_u8));
                    write_utf8_trunc(rule_uuid, u_u8, sizeof(u_u8));
                    std::snprintf(
                        buf, sizeof(buf),
                        "[AutoTool-ResolveMiss] layer=\"%s\" want uuid=%s tool=\"%s\" | tm=0x%llX visited=%u leaves=%u no_vdata_hit=%u",
                        l_u8, u_u8, t_u8,
                        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(tool_mgr_.load(std::memory_order_acquire))),
                        td.visited, td.leaves, td.matched_no_vdata
                    );
                    diag_log(buf);
                }
            }
        }

        if (chosen.empty()) return;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            pending_target_      = chosen;
            pending_target_name_ = rule_name;
            pending_stats_       = stats;
            pending_track_       = track;
            retry_count_         = 0;
        }

        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && !pending_posted_.exchange(true, std::memory_order_acq_rel)) {
            if (track && stats) stats->auto_tool_posts.fetch_add(1, std::memory_order_relaxed);
            PostMessageW(mh, kMsgDoAutoSwitch, 0, 0);
        }
    }

    void shutdown() noexcept {
        HWND mh = msg_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (mh && IsWindow(mh)) {
            KillTimer(mh, kTimerRetry);
            DestroyWindow(mh);
        }
        if (s_msg_cls_reg_ && s_msg_cls_[0]) {
            if (UnregisterClassW(s_msg_cls_, GetModuleHandleW(nullptr))) {
                s_msg_cls_reg_ = false;
            }
        }
        std::lock_guard<std::mutex> lk(mtx_);
        layer_map_.clear();
        kind_map_.clear();
        seen_tools_by_uuid_.clear();
        pending_target_.reset();
    }

    static bool select_for_mode(
        uint32_t mode,
        bool has_layer_entry, int layer_val,
        bool has_kind_entry,  int kind_val,
        int& out_val
    ) noexcept {
        if (mode == 3) return false;
        if ((mode == 0 || mode == 2) && has_layer_entry) {
            out_val = layer_val;
            return true;
        }
        if ((mode == 1 || mode == 2) && has_kind_entry) {
            out_val = kind_val;
            return true;
        }
        return false;
    }

private:
    inline static bool    s_msg_cls_reg_ = false;
    inline static wchar_t s_msg_cls_[64]{};
    struct RawSubToolInfo {
        uint8_t uuid16[16]{};
        wchar_t name_buf[256]{};
        size_t  name_len = 0;
    };

    struct RawTreeChild {
        const uint8_t* node_ptr     = nullptr;
        BoostSharedPtr vdata_sp{};
        int32_t        hidden       = 0;
        int32_t        disabled     = 0;
        int32_t        child_count  = 0;
        RawSubToolInfo info{};
    };

    struct RawLayerSnapshot {
        LayerUuidKey   uuid{};
        wchar_t        name_buf[256]{};
        size_t         name_len     = 0;
        CspLayerKind   kind         = CspLayerKind::Unknown;
        LayerColorTag  color_tag    = LayerColorTag::None;
        LayerExprColor expr_color   = LayerExprColor::Unknown;
        int32_t        blend_mode   = 0;
        uint32_t       toggle_flags = 0;
    };

    static void write_utf8_trunc(const std::wstring& ws, char* dst, size_t dst_cap) noexcept {
        if (!dst || dst_cap == 0) return;
        if (ws.empty()) { dst[0] = '\0'; return; }
        const int n = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()),
                                          dst, static_cast<int>(dst_cap - 1), nullptr, nullptr);
        dst[(n > 0 && static_cast<size_t>(n) < dst_cap) ? n : 0] = '\0';
    }

    static bool read_ptr_seh(const void* addr, void*& out) noexcept {
        out = nullptr;
        if (!addr || reinterpret_cast<uintptr_t>(addr) < 0x10000ULL) return false;
        __try {
            out = *reinterpret_cast<void* const*>(addr);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = nullptr;
            return false;
        }
    }

    // Exact match to CSP's sp_counted_base release (uses at +0x08, weaks at +0x0C, dispose=vt[1], destroy=vt[2])
    static void release_shared_ptr_seh(BoostSharedPtr& sp) noexcept {
        uint8_t* pn = sp.ctrl;
        sp.ptr  = nullptr;
        sp.ctrl = nullptr;
        if (!pn || reinterpret_cast<uintptr_t>(pn) < 0x10000ULL) return;
        __try {
            if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x08)) == 0) {
                using VFn = void(__fastcall*)(void*);
                void** vt = *reinterpret_cast<void***>(pn);
                reinterpret_cast<VFn>(vt[1])(pn); // sp_counted_base::dispose()
                if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x0C)) == 0) {
                    reinterpret_cast<VFn>(vt[2])(pn); // sp_counted_base::destroy()
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    struct ScopedBoostSp {
        BoostSharedPtr sp{ nullptr, nullptr };
        ScopedBoostSp() noexcept = default;
        ~ScopedBoostSp() noexcept { release_shared_ptr_seh(sp); }
        ScopedBoostSp(const ScopedBoostSp&) = delete;
        ScopedBoostSp& operator=(const ScopedBoostSp&) = delete;
    };

    static bool acquire_main_tool_mgr_seh(BoostSharedPtr& out_sp) noexcept {
        out_sp.ptr  = nullptr;
        out_sp.ctrl = nullptr;
        if (!s_fn_get_main_tool_mgr) return false;
        __try {
            s_fn_get_main_tool_mgr(&out_sp);
            return out_sp.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp.ptr  = nullptr;
            out_sp.ctrl = nullptr;
            return false;
        }
    }

    static bool call_csp_find_vdata_by_uuid_pod_seh(
        void*           main_tm,
        const uint8_t*  uuid16,
        BoostSharedPtr& out_vdata_sp,
        int32_t&        out_disabled,
        int32_t&        out_hidden
    ) noexcept {
        out_vdata_sp.ptr  = nullptr;
        out_vdata_sp.ctrl = nullptr;
        out_disabled = -1;
        out_hidden   = -1;
        if (!main_tm || !uuid16 || !s_fn_get_variant_mgr || !s_fn_find_node_by_uuid || !s_fn_node_get_vdata) {
            return false;
        }
        BoostSharedPtr vm_sp{ nullptr, nullptr };
        BoostSharedPtr node_sp{ nullptr, nullptr };
        bool ok = false;
        __try {
            s_fn_get_variant_mgr(main_tm, &vm_sp);
            if (vm_sp.ptr) {
                // check_disabled = 0 so tools transiently disabled during folder->raster switch still resolve!
                s_fn_find_node_by_uuid(vm_sp.ptr, &node_sp, uuid16, 0);
                if (node_sp.ptr) {
                    const auto* n = reinterpret_cast<const uint8_t*>(node_sp.ptr);
                    out_hidden   = *reinterpret_cast<const int32_t*>(n + 0xE8);
                    out_disabled = *reinterpret_cast<const int32_t*>(n + 0xEC);
                    s_fn_node_get_vdata(node_sp.ptr, &out_vdata_sp);
                    ok = (out_vdata_sp.ptr != nullptr && out_vdata_sp.ctrl != nullptr);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        release_shared_ptr_seh(node_sp);
        release_shared_ptr_seh(vm_sp);
        if (!ok) {
            release_shared_ptr_seh(out_vdata_sp);
        }
        return ok;
    }

    // Exact match to CSP 0x142ABD630: PWToolVariantData +0x30 (px) / +0x38 (pn) weak_ptr<PWToolVariantNode>
    static bool lock_node_from_variant_data_pod_seh(const uint8_t* vdata, const uint8_t*& out_node) noexcept {
        out_node = nullptr;
        if (!vdata || reinterpret_cast<uintptr_t>(vdata) < 0x10000ULL) return false;
        __try {
            const auto* pn = *reinterpret_cast<const uint8_t* const*>(vdata + 0x38);
            if (!pn || reinterpret_cast<uintptr_t>(pn) < 0x10000ULL) return false;
            if (*reinterpret_cast<const int32_t*>(pn + 0x08) <= 0) return false; // weak_ptr expired
            const auto* px = *reinterpret_cast<const uint8_t* const*>(vdata + 0x30);
            if (!px || reinterpret_cast<uintptr_t>(px) < 0x10000ULL) return false;
            out_node = px;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_node = nullptr;
            return false;
        }
    }

    static bool has_live_node_seh(const void* vdata_ptr) noexcept {
        const uint8_t* node = nullptr;
        return lock_node_from_variant_data_pod_seh(reinterpret_cast<const uint8_t*>(vdata_ptr), node) && node != nullptr;
    }

    static bool read_subtool_node_pod_seh(const uint8_t* node, RawSubToolInfo& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!node || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) return false;
        __try {
            std::memcpy(out.uuid16, node + 0x80, 16);
            size_t len = 0;
            if (!read_pwstring_pod_seh(node + 0x90, out.name_buf, 256, len) || len == 0) {
                if (*reinterpret_cast<const int32_t*>(node + 0x110) != 0) {
                    read_pwstring_pod_seh(node + 0x118, out.name_buf, 256, len);
                }
            }
            out.name_len = len;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    static bool get_root_node_pod_seh(void* tool_mgr, const uint8_t*& out_root) noexcept {
        out_root = nullptr;
        if (!tool_mgr || reinterpret_cast<uintptr_t>(tool_mgr) < 0x10000ULL) return false;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tool_mgr) + 0x40);
            if (!vm || reinterpret_cast<uintptr_t>(vm) < 0x10000ULL) return false;
            const auto* root = *reinterpret_cast<const uint8_t* const*>(vm + 0xA0);
            if (!root || reinterpret_cast<uintptr_t>(root) < 0x10000ULL) return false;
            out_root = root;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_root = nullptr;
            return false;
        }
    }

    static bool read_node_children_pod_seh(
        const uint8_t* node, const BoostSharedPtr*& out_beg, ptrdiff_t& out_cnt
    ) noexcept {
        out_beg = nullptr;
        out_cnt = 0;
        if (!node || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) return false;
        __try {
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(node + 0x08);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(node + 0x10);
            if (!beg || end <= beg || reinterpret_cast<uintptr_t>(beg) < 0x10000ULL) return false;
            const ptrdiff_t n = end - beg;
            if (n <= 0 || n > 8192) return false;
            out_beg = beg;
            out_cnt = n;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_beg = nullptr;
            out_cnt = 0;
            return false;
        }
    }

    static bool read_tree_child_pod_seh(const BoostSharedPtr* beg, ptrdiff_t idx, RawTreeChild& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!beg || idx < 0) return false;
        __try {
            const BoostSharedPtr sp = beg[idx];
            if (!sp.ptr || !sp.ctrl || reinterpret_cast<uintptr_t>(sp.ptr) < 0x10000ULL) return false;
            const auto* child = reinterpret_cast<const uint8_t*>(sp.ptr);
            out.node_ptr = child;
            // CRITICAL: [PWToolVariantNode + 0x20 / +0x28] is boost::shared_ptr<PWToolVariantData>!
            out.vdata_sp = *reinterpret_cast<const BoostSharedPtr*>(child + 0x20);
            out.hidden   = *reinterpret_cast<const int32_t*>(child + 0xE8);
            out.disabled = *reinterpret_cast<const int32_t*>(child + 0xEC);
            const auto* cbeg = *reinterpret_cast<const BoostSharedPtr* const*>(child + 0x08);
            const auto* cend = *reinterpret_cast<const BoostSharedPtr* const*>(child + 0x10);
            out.child_count  = (cbeg && cend > cbeg && (cend - cbeg) < 8192) ? static_cast<int32_t>(cend - cbeg) : 0;
            read_subtool_node_pod_seh(child, out.info);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    static void walk_subtool_node_safe(
        const uint8_t* node,
        const std::wstring& tool_name,
        const std::wstring& group_name,
        int depth,
        std::vector<SubToolEntry>& out
    ) {
        if (!node || depth > 12 || out.size() >= 16384) return;
        const BoostSharedPtr* beg = nullptr;
        ptrdiff_t n = 0;
        if (!read_node_children_pod_seh(node, beg, n)) return;

        for (ptrdiff_t i = 0; i < n; ++i) {
            RawTreeChild raw{};
            if (!read_tree_child_pod_seh(beg, i, raw)) continue;

            std::wstring cname;
            if (raw.info.name_len > 0) cname.assign(raw.info.name_buf, raw.info.name_len);

            if (raw.vdata_sp.ptr != nullptr && raw.vdata_sp.ctrl != nullptr) {
                if (raw.hidden == 0 && !cname.empty()) {
                    SubToolEntry e;
                    e.uuid_hex   = uuid16_to_hex(raw.info.uuid16);
                    e.name       = cname;
                    e.tool_name  = tool_name;
                    e.group_name = group_name;
                    if (!tool_name.empty()) {
                        e.display_label = tool_name + L" / " + cname;
                    } else if (!group_name.empty()) {
                        e.display_label = group_name + L" / " + cname;
                    } else {
                        e.display_label = cname;
                    }
                    // Store PWToolVariantData weak_ptr (exact type required by PWToolManager::SelectSubTool!)
                    e.ref = WeakSubToolRef(raw.vdata_sp.ptr, raw.vdata_sp.ctrl);
                    out.push_back(std::move(e));
                }
            }
            if (raw.child_count > 0) {
                const std::wstring next_tool  = (depth == 0) ? cname : tool_name;
                const std::wstring next_group = (depth == 1) ? cname : group_name;
                walk_subtool_node_safe(raw.node_ptr, next_tool, next_group, depth + 1, out);
            }
        }
    }

    struct TreeSearchDiag {
        uint32_t    visited          = 0;
        uint32_t    leaves           = 0;
        uint32_t    no_vdata_leaves  = 0;
        uint32_t    max_depth        = 0;
        uint32_t    matched_no_vdata = 0;
        int32_t     matched_disabled = -1;
        int32_t     matched_hidden   = -1;
        const char* match_how        = nullptr;
    };

    static bool hex_to_uuid16(const std::wstring& hex, uint8_t out16[16]) noexcept {
        if (hex.size() != 32) return false;
        auto nib = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
            if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
            return -1;
        };
        for (int i = 0; i < 16; ++i) {
            const int hi = nib(hex[i * 2]);
            const int lo = nib(hex[i * 2 + 1]);
            if (hi < 0 || lo < 0) return false;
            out16[i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        return true;
    }

    // Direct unbounded iterative DFS over PWToolVariantManager's root node ([vm + 0xA0]).
    // NEVER caps at 1024 tools, NEVER drops disabled/hidden nodes during rule lookup,
    // and avoids allocating std::wstring for every brush on every layer click!
    static WeakSubToolRef find_subtool_in_tree_seh(
        const uint8_t*      root,
        const uint8_t*      want_uuid16,
        bool                has_uuid,
        const std::wstring* want_name_l,
        const std::wstring* want_suffix_l,
        TreeSearchDiag&     diag
    ) {
        if (!root) return {};
        struct Frame {
            const uint8_t* node;
            uint32_t       depth;
        };
        std::vector<Frame> stack;
        stack.reserve(256);
        stack.push_back({ root, 0u });

        WeakSubToolRef name_fallback{};
        int32_t fb_dis = -1, fb_hid = -1;
        const char* fb_how = nullptr;

        while (!stack.empty() && diag.visited < 65536u) {
            const Frame fr = stack.back();
            stack.pop_back();
            if (!fr.node || fr.depth > 16u) continue;
            ++diag.visited;
            if (fr.depth > diag.max_depth) diag.max_depth = fr.depth;

            const BoostSharedPtr* beg = nullptr;
            ptrdiff_t n = 0;
            if (!read_node_children_pod_seh(fr.node, beg, n)) continue;

            for (ptrdiff_t i = 0; i < n; ++i) {
                RawTreeChild raw{};
                if (!read_tree_child_pod_seh(beg, i, raw)) continue;

                const bool has_vdata = (raw.vdata_sp.ptr != nullptr && raw.vdata_sp.ctrl != nullptr);
                if (has_vdata) {
                    ++diag.leaves;
                } else if (raw.child_count == 0) {
                    ++diag.no_vdata_leaves;
                }

                // 1. Exact 16-byte UUID match (instant win!)
                if (has_uuid && want_uuid16 && std::memcmp(raw.info.uuid16, want_uuid16, 16) == 0) {
                    if (has_vdata) {
                        WeakSubToolRef ref(raw.vdata_sp.ptr, raw.vdata_sp.ctrl);
                        if (ref.is_alive_seh() && has_live_node_seh(ref.px)) {
                            diag.matched_disabled = raw.disabled;
                            diag.matched_hidden   = raw.hidden;
                            diag.match_how        = "tree_uuid";
                            return ref;
                        }
                    } else {
                        ++diag.matched_no_vdata;
                    }
                }

                // 2. Exact name or suffix fallback match (only if we don't have one yet)
                if (name_fallback.empty() && raw.info.name_len > 0 && (want_name_l || want_suffix_l)) {
                    std::wstring cn_l(raw.info.name_buf, raw.info.name_len);
                    for (wchar_t& c : cn_l) c = static_cast<wchar_t>(std::towlower(c));
                    const bool m_full   = (want_name_l && !want_name_l->empty() && cn_l == *want_name_l);
                    const bool m_suffix = (!m_full && want_suffix_l && !want_suffix_l->empty() && cn_l == *want_suffix_l);
                    if (m_full || m_suffix) {
                        if (has_vdata) {
                            WeakSubToolRef ref(raw.vdata_sp.ptr, raw.vdata_sp.ctrl);
                            if (ref.is_alive_seh() && has_live_node_seh(ref.px)) {
                                name_fallback = std::move(ref);
                                fb_dis = raw.disabled;
                                fb_hid = raw.hidden;
                                fb_how = m_full ? "tree_name" : "tree_suffix";
                            }
                        } else {
                            ++diag.matched_no_vdata;
                        }
                    }
                }

                if (raw.child_count > 0) {
                    stack.push_back({ raw.node_ptr, fr.depth + 1u });
                }
            }
        }

        if (!name_fallback.empty()) {
            diag.matched_disabled = fb_dis;
            diag.matched_hidden   = fb_hid;
            diag.match_how        = fb_how;
            return name_fallback;
        }
        return {};
    }

    WeakSubToolRef resolve_subtool_ref_diag(
        const std::wstring& uuid_hex,
        const std::wstring& tool_name,
        TreeSearchDiag&     diag
    ) const {
        std::wstring target_l = to_lower_w(tool_name);
        std::wstring suffix_l;
        {
            const size_t sep = target_l.rfind(L" / ");
            if (sep != std::wstring::npos && sep + 3 < target_l.size()) {
                suffix_l = target_l.substr(sep + 3);
            }
        }

        uint8_t uuid16[16]{};
        const bool has_uuid = hex_to_uuid16(uuid_hex, uuid16);

        // Acquire CSP's ONE TRUE main PWToolManager (0x142A83530) first; fallback to cached tool_mgr_
        ScopedBoostSp main_tm;
        acquire_main_tool_mgr_seh(main_tm.sp);
        void* tm = main_tm.sp.ptr ? main_tm.sp.ptr : tool_mgr_.load(std::memory_order_acquire);

        // 1. Primary path: CSP's native PWToolVariantManager::FindNodeByUuid (0x142AFFDE0) -> GetVariantData (0x140B613B0)
        //    Exact same 4-call sequence used by CSP's own built-in sub-tool shortcut switcher (0x1407E416E)!
        if (tm && has_uuid) {
            ScopedBoostSp vdata_sp;
            int32_t dis = -1, hid = -1;
            if (call_csp_find_vdata_by_uuid_pod_seh(tm, uuid16, vdata_sp.sp, dis, hid) &&
                vdata_sp.sp.ptr && vdata_sp.sp.ctrl) {
                WeakSubToolRef ref(vdata_sp.sp.ptr, vdata_sp.sp.ctrl);
                if (ref.is_alive_seh() && has_live_node_seh(ref.px)) {
                    diag.matched_disabled = dis;
                    diag.matched_hidden   = hid;
                    diag.match_how        = "csp_find_uuid";
                    return ref;
                }
            }
        }

        // 2. Direct unbounded DFS over main PWToolManager's live PWToolVariantManager tree ([tm + 0x40] -> [+0xA0])
        const uint8_t* root = nullptr;
        if (tm && get_root_node_pod_seh(tm, root) && root) {
            WeakSubToolRef ref = find_subtool_in_tree_seh(
                root, uuid16, has_uuid,
                target_l.empty() ? nullptr : &target_l,
                suffix_l.empty() ? nullptr : &suffix_l,
                diag
            );
            if (!ref.empty()) return ref;
        }

        // 3. Fallback: seen_tools_by_uuid_ — ONLY if BOTH vdata AND its owning PWToolVariantNode are still alive!
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!uuid_hex.empty()) {
                auto it = seen_tools_by_uuid_.find(uuid_hex);
                if (it != seen_tools_by_uuid_.end() &&
                    it->second.ref.is_alive_seh() && has_live_node_seh(it->second.ref.px)) {
                    diag.match_how = "seen_uuid";
                    return it->second.ref;
                }
            }
            if (!target_l.empty()) {
                for (const auto& kv : seen_tools_by_uuid_) {
                    const std::wstring nm_l = to_lower_w(kv.second.name);
                    const std::wstring dl_l = to_lower_w(kv.second.display_label);
                    if ((nm_l == target_l || dl_l == target_l || (!suffix_l.empty() && nm_l == suffix_l)) &&
                        kv.second.ref.is_alive_seh() && has_live_node_seh(kv.second.ref.px)) {
                        diag.match_how = "seen_name";
                        return kv.second.ref;
                    }
                }
            }
        }
        return {};
    }

    WeakSubToolRef resolve_subtool_ref(const std::wstring& uuid_hex, const std::wstring& tool_name) const {
        TreeSearchDiag diag{};
        return resolve_subtool_ref_diag(uuid_hex, tool_name, diag);
    }

    static bool read_layer_snapshot_pod_seh(const uint8_t* layer, RawLayerSnapshot& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        __try {
            // Dynamic PWLayer UUID offset from CspSymbolTable (+0x200/+0x208 on CSP 5.2.1.0)
            out.uuid.lo = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_lo);
            out.uuid.hi = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_hi);
            out.kind    = classify_pw_layer_kind(layer);
            read_pwstring_pod_seh(layer + 0x130, out.name_buf, 256, out.name_len);

            out.blend_mode = *reinterpret_cast<const int32_t*>(layer + 0x1A4);

            // Verified on CSP 5.2.1.0 (0x2340D5F / 0x19055C0 / 0x2342810): palette color shifted +8 with folder_flags!
            // 4.x/5.1.5: folder_flags=0x1BC -> pal_en=0x1A8, RGB high bytes=0x1AF/0x1B3/0x1B7
            // 5.2.1.0:   folder_flags=0x1C4 -> pal_en=0x1B0, RGB high bytes=0x1B7/0x1BB/0x1BF
            const uint32_t pal_off = g_csp_structs.pwlayer_folder_flags - 0x14u;
            const uint32_t pal_en  = *reinterpret_cast<const uint32_t*>(layer + pal_off);
            const uint8_t  pal_r   = layer[pal_off + 0x07u];
            const uint8_t  pal_g   = layer[pal_off + 0x0Bu];
            const uint8_t  pal_b   = layer[pal_off + 0x0Fu];
            out.color_tag = classify_palette_color_rgb(pal_en, pal_r, pal_g, pal_b);

            uint32_t t = 0;
            int32_t iv = 0;
            if (pw_layer_get_ext_int32(layer, 0x28u, iv) && iv != 0) t |= kToggleReference;
            if (pw_layer_get_ext_int32(layer, 0x2Eu, iv) && iv == 1) t |= kToggleDraft;
            if (pw_layer_get_ext_int32(layer, 0x0Cu, iv) && iv != 0) t |= kToggleLayerColorEffect;

            const uint32_t lock_bits = *reinterpret_cast<const uint32_t*>(layer + 0x174);
            if ((lock_bits & 0x01u) != 0u) t |= kToggleLockLayer;
            if ((lock_bits & 0x10u) != 0u) t |= kToggleLockTransparent;

            const uint32_t clip_bits = *reinterpret_cast<const uint32_t*>(layer + 0x178);
            if ((clip_bits & 0x01u) != 0u) t |= kToggleClipped;

            if (*reinterpret_cast<const void* const*>(layer + 0x98) != nullptr) {
                t |= kToggleHasMask;
            }

            // Expression color: ext-prop 0x5DD -> fallback to mipmap offscreen (+0xB8)
            if (pw_layer_get_ext_int32(layer, 0x5DDu, iv) && iv >= 0 && iv <= 2) {
                out.expr_color = static_cast<LayerExprColor>(iv);
            } else {
                out.expr_color = LayerExprColor::Unknown;
                const auto* mip = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
                if (mip && reinterpret_cast<uintptr_t>(mip) >= 0x10000ULL) {
                    const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x68);
                    const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x70);
                    if (beg && end > beg && beg[0].ptr) {
                        const auto* off = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(beg[0].ptr) + 0x68);
                        if (off && reinterpret_cast<uintptr_t>(off) >= 0x10000ULL) {
                            if (*reinterpret_cast<const int32_t*>(off + 0xD0) != 0) {
                                out.expr_color = LayerExprColor::Monochrome;
                            } else if ((*reinterpret_cast<const uint32_t*>(off + 0x98) & 0x20u) != 0u) {
                                out.expr_color = LayerExprColor::Color;
                            } else {
                                out.expr_color = LayerExprColor::Gray;
                            }
                        }
                    }
                }
            }

            // Dynamic PWLayer ancestor weak_ptr offset from CspSymbolTable
            const uint8_t* cur = layer;
            for (int d = 0; d < 8 && cur; ++d) {
                const auto* par_pn = *reinterpret_cast<const uint8_t* const*>(cur + g_csp_structs.pwlayer_parent_ctrl);
                if (!par_pn || reinterpret_cast<uintptr_t>(par_pn) < 0x10000ULL) break;
                if (*reinterpret_cast<const int32_t*>(par_pn + 0x08) <= 0) break; // expired weak_ptr!
                const auto* par = *reinterpret_cast<const uint8_t* const*>(cur + g_csp_structs.pwlayer_parent_px);
                if (!par || reinterpret_cast<uintptr_t>(par) < 0x10000ULL) break;
                if (classify_pw_layer_kind(par) == CspLayerKind::AnimationFolder) {
                    t |= kToggleInsideAnimFolder;
                    break;
                }
                cur = par;
            }

            out.toggle_flags = t;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            std::memset(&out, 0, sizeof(out));
            return false;
        }
    }

    static bool read_layer_snapshot_safe(const uint8_t* layer, LayerSnapshot& out) {
        RawLayerSnapshot raw{};
        if (!read_layer_snapshot_pod_seh(layer, raw)) return false;
        out.uuid         = raw.uuid;
        out.name.assign(raw.name_buf, raw.name_len);
        out.kind         = raw.kind;
        out.color_tag    = raw.color_tag;
        out.expr_color   = raw.expr_color;
        out.blend_mode   = raw.blend_mode;
        out.toggle_flags = raw.toggle_flags;
        return true;
    }

    void ensure_msg_window_on_ui_thread() noexcept {
        if (msg_hwnd_.load(std::memory_order_acquire) != nullptr) return;
        if (!s_msg_cls_reg_) {
            std::swprintf(s_msg_cls_, 64, L"CSPTurboAutoToolMsgWnd_%p",
                          reinterpret_cast<const void*>(&AutoToolSwitcher::msg_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &AutoToolSwitcher::msg_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.lpszClassName = s_msg_cls_;
            const ATOM a = RegisterClassExW(&wc);
            s_msg_cls_reg_ = (a != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
            if (!s_msg_cls_reg_) return;
        }
        HWND h = CreateWindowExW(
            0, s_msg_cls_, L"", 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this
        );
        if (h) msg_hwnd_.store(h, std::memory_order_release);
    }

    static bool probe_vdata_state_seh(
        const void* vdata_ptr,
        bool&       out_has_node,
        int32_t&    out_disabled,
        int32_t&    out_loaded,
        int32_t&    out_children
    ) noexcept {
        out_has_node = false;
        out_disabled = -1;
        out_loaded   = -1;
        out_children = -1;
        if (!vdata_ptr || reinterpret_cast<uintptr_t>(vdata_ptr) < 0x10000ULL) return false;
        __try {
            const auto* vd = reinterpret_cast<const uint8_t*>(vdata_ptr);
            out_loaded = *reinterpret_cast<const int32_t*>(vd + 0x60);
            const uint8_t* node = nullptr;
            if (lock_node_from_variant_data_pod_seh(vd, node) && node) {
                out_has_node = true;
                out_disabled = *reinterpret_cast<const int32_t*>(node + 0xEC);
                const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(node + 0x08);
                const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(node + 0x10);
                out_children = (beg && end >= beg && (end - beg) < 4096) ? static_cast<int32_t>(end - beg) : -2;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void execute_deferred_switch() noexcept {
        pending_posted_.store(false, std::memory_order_release);
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);

        ScopedBoostSp main_tm;
        acquire_main_tool_mgr_seh(main_tm.sp);
        void* tm = main_tm.sp.ptr ? main_tm.sp.ptr : tool_mgr_.load(std::memory_order_acquire);
        if (!tm || !orig_select_ptr_ || !*orig_select_ptr_) {
            if (mh) KillTimer(mh, kTimerRetry);
            TurboStats* st = nullptr;
            bool tr = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                pending_target_.reset();
                st = pending_stats_;
                tr = pending_track_;
            }
            if (tr && st) st->auto_tool_drop_notm.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // Check if mouse/pen is still down, tool manager is busy, OR CSP hasn't finished
        // clearing the target sub-tool's disabled flag (+0xEC) after switching off a Folder/Hidden layer!
        WeakSubToolRef peek_target{};
        {
            std::lock_guard<std::mutex> lk(mtx_);
            peek_target = pending_target_;
        }
        bool has_node = false;
        int32_t node_dis = 0, vdata_ld = 0, node_ch = 0;
        if (!peek_target.empty()) {
            probe_vdata_state_seh(peek_target.px, has_node, node_dis, vdata_ld, node_ch);
        }

        const bool lbtn_down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        const bool busy      = (fn_is_busy_ && is_tool_busy_seh(tm));
        const bool wait_dis  = (has_node && node_dis != 0);
        if (lbtn_down || busy || wait_dis) {
            TurboStats* st = nullptr;
            bool tr = false;
            bool should_retry = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                st = pending_stats_;
                tr = pending_track_;
                if (!pending_target_.empty()) {
                    const uint32_t max_r = (lbtn_down || busy) ? kMaxRetries : 40u;
                    if (retry_count_ < max_r) {
                        ++retry_count_;
                        should_retry = true;
                    } else {
                        pending_target_.reset();
                        retry_count_ = 0;
                    }
                }
            }
            if (should_retry && mh) {
                if (tr && st) st->auto_tool_retries.fetch_add(1, std::memory_order_relaxed);
                SetTimer(mh, kTimerRetry, kRetryIntervalMs, nullptr);
            } else {
                if (mh) KillTimer(mh, kTimerRetry);
                if (tr && st) {
                    if (wait_dis) {
                        st->auto_tool_drop_rc0.fetch_add(1, std::memory_order_relaxed);
                        char msg[128]{};
                        std::snprintf(msg, sizeof(msg), "rc0_wait_dis(node=%d,dis=%d,ld=%d,ch=%d)",
                                      has_node ? 1 : 0, node_dis, vdata_ld, node_ch);
                        strncpy_s(st->auto_tool_last_layer_utf8, sizeof(st->auto_tool_last_layer_utf8), msg, _TRUNCATE);
                    } else {
                        st->auto_tool_drop_busy.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            return;
        }

        if (mh) KillTimer(mh, kTimerRetry);

        WeakSubToolRef target{};
        std::wstring target_name;
        TurboStats* stats = nullptr;
        bool track = false;
        uint32_t cur_retries = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            target      = pending_target_;
            target_name = pending_target_name_;
            pending_target_.reset();
            pending_target_name_.clear();
            cur_retries = retry_count_;
            retry_count_ = 0;
            stats  = pending_stats_;
            track  = pending_track_;
        }
        if (track && stats) stats->auto_tool_execs.fetch_add(1, std::memory_order_relaxed);
        if (target.empty()) {
            if (track && stats) stats->auto_tool_drop_empty.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        // Check if already active sub-tool ([vm + 0xC0] == PWToolVariantData*)
        void* cur_data = nullptr;
        if (get_current_data_seh(tm, cur_data) && cur_data == target.px) {
            if (track && stats) stats->auto_tool_drop_same.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        BoostSharedPtr locked{};
        if (!target.try_lock(locked)) {
            if (track && stats) stats->auto_tool_drop_expired.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        in_auto_switch_.store(true, std::memory_order_release);
        const int32_t rc = call_select_subtool_seh(*orig_select_ptr_, tm, &locked);
        in_auto_switch_.store(false, std::memory_order_release);

        if (rc > 0) {
            if (track && stats) {
                stats->auto_tool_switches.fetch_add(1, std::memory_order_relaxed);
                if (!target_name.empty()) {
                    write_utf8_trunc(target_name, stats->auto_tool_last_tool_utf8, sizeof(stats->auto_tool_last_tool_utf8));
                }
            }
            if (s_diag_switch_logs.fetch_add(1, std::memory_order_relaxed) < 10u) {
                char buf[256], tn[96]{};
                write_utf8_trunc(target_name, tn, sizeof(tn));
                std::snprintf(buf, sizeof(buf), "[AutoTool-Switch] OK -> \"%s\" (rc=%d retries=%u)", tn, rc, cur_retries);
                diag_log(buf);
            }
        } else if (rc < 0) {
            if (track && stats) stats->auto_tool_drop_seh.fetch_add(1, std::memory_order_relaxed);
            diag_log("[AutoTool-Switch] FAIL: SEH exception in SelectSubTool");
        } else {
            // If SelectSubTool returned 0 right after a layer change, retry up to 8 times (160ms)
            // in case CSP's variant/DB state was momentarily locked during the click!
            if (mh && cur_retries < 8u) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (pending_target_.empty()) {
                        pending_target_      = target;
                        pending_target_name_ = target_name;
                        retry_count_         = cur_retries + 1u;
                    }
                }
                if (track && stats) stats->auto_tool_retries.fetch_add(1, std::memory_order_relaxed);
                SetTimer(mh, kTimerRetry, kRetryIntervalMs, nullptr);
                return;
            }
            if (track && stats) {
                stats->auto_tool_drop_rc0.fetch_add(1, std::memory_order_relaxed);
                probe_vdata_state_seh(target.px, has_node, node_dis, vdata_ld, node_ch);
                char msg[128]{};
                std::snprintf(msg, sizeof(msg), "rc0_fail(node=%d,dis=%d,ld=%d,ch=%d)",
                              has_node ? 1 : 0, node_dis, vdata_ld, node_ch);
                strncpy_s(stats->auto_tool_last_layer_utf8, sizeof(stats->auto_tool_last_layer_utf8), msg, _TRUNCATE);
                char lbuf[256], tn[96]{};
                write_utf8_trunc(target_name, tn, sizeof(tn));
                std::snprintf(lbuf, sizeof(lbuf), "[AutoTool-Switch] FAIL rc=0 target=\"%s\" %s", tn, msg);
                diag_log(lbuf);
            }
        }
    }

    bool is_tool_busy_seh(void* tm) const noexcept {
        __try {
            return fn_is_busy_(tm) != 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return true;
        }
    }

    static bool get_current_data_seh(void* tm, void*& out_data) noexcept {
        out_data = nullptr;
        __try {
            auto* vm = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(tm) + 0x40);
            if (!vm || reinterpret_cast<uintptr_t>(vm) < 0x10000ULL) return false;
            out_data = *reinterpret_cast<void**>(vm + 0xC0);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_data = nullptr;
            return false;
        }
    }

    static int32_t call_select_subtool_seh(SelectSubToolFn fn, void* tm, BoostSharedPtr* locked_byval) noexcept {
        __try {
            return fn(tm, locked_byval);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return -1;
        }
    }

    static LRESULT CALLBACK msg_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return msg_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT msg_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<AutoToolSwitcher*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && (msg == kMsgDoAutoSwitch || (msg == WM_TIMER && wp == kTimerRetry))) {
            self->execute_deferred_switch();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    using IsBusyFn = uint8_t(__fastcall*)(void* toolMgr);

    IsBusyFn          fn_is_busy_      = nullptr;
    SelectSubToolFn*  orig_select_ptr_ = nullptr;
    std::wstring      rules_primary_;
    std::wstring      rules_mirror_;

    std::atomic<void*> tool_mgr_{ nullptr };
    std::atomic<HWND>  msg_hwnd_{ nullptr };
    std::atomic<bool>  pending_posted_{ false };
    std::atomic<bool>  in_auto_switch_{ false };

    mutable std::mutex mtx_;
    LayerUuidKey cur_layer_uuid_{};
    CspLayerKind cur_layer_kind_ = CspLayerKind::Unknown;
    std::wstring cur_tool_uuid_hex_;
    std::wstring cur_tool_name_;

    std::vector<ToolAssignmentRule> rules_;
    std::unordered_map<std::wstring, SubToolEntry>                seen_tools_by_uuid_;
    std::unordered_map<LayerUuidKey, WeakSubToolRef, LayerUuidKeyHash> layer_map_;
    std::unordered_map<CspLayerKind, WeakSubToolRef>              kind_map_;
    WeakSubToolRef pending_target_{};
    std::wstring   pending_target_name_;
    TurboStats*    pending_stats_ = nullptr;
    bool           pending_track_ = false;
    uint32_t       retry_count_   = 0;
};

} // namespace csp_turbo
