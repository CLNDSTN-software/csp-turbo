#pragma once

// ============================================================================
// CSP-Turbo Feature 16 (Experimental): Per-Tool Brush Size Lock
//
// Prevents accidental resizing of locked brushes/tools across ALL Clip Studio
// Paint mutation paths (Tool Property & Sub Tool Detail sliders/readouts,
// '[' / ']' shortcuts, Ctrl+Alt+Drag interactive resize gesture, Brush Size
// preset palette, tablet ring/wheel, and linked-size cascades) while allowing
// free switching between tools and per-subtool lock persistence across tool
// switches, hot-reloads, and restarts.
//
// Native-painted UI architecture (zero floating button HWNDs):
//   - Resolves CSP's live Tool Property palette ("palettekindtooloption" ->
//     URToolOptionView -> PWScrollView viewport -> URToolOptionInnerView ->
//     PWVault std::map<int, shared_ptr<PWView>> -> PWToolOptionControl for
//     Brush Size prop IDs 0x03E8 / 0x1914 / 0x2080) cleanly & language-
//     independently across every locale and display mode (Indicator & Slider).
//   - Renders a crisp 4x4-supersampled anti-aliased vector padlock directly
//     inside ScreenBlitOffscreenToHDC (both GDI and D3D11 flip paths),
//     strictly clipped to Intersect(blit_rc, viewport_clip_rc) with native
//     CSP dark/light theme colors (csp_theme.hpp) and per-monitor DPI scaling.
//   - Automatically hides and disables hit-testing when Tool Property is
//     closed, collapsed, tabbed behind another palette, minimized, or scrolled
//     out of view.
//   - Zero-overhead fast paths: 0-lock atomic check in SetParamSLength when no
//     tools are locked, and 0-syscall spatial reject on canvas blits & strokes.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push, 3)
#endif
#include "csp_symbol_table.hpp"
#include "csp_theme.hpp"
#include "turbo_paths.hpp"
#include "turbo_sounds.hpp"
#include "ui_turbo_engines.hpp"
#include "crash_shield.hpp"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace csp_turbo {

// ============================================================================
// PART 1: Pure, Unit-Testable Types, State Store, Layout & Vector Icon Logic
// ============================================================================

namespace brush_lock_util {

// Verified CSP 5.2.1.0 SLength property IDs representing Brush Size:
static constexpr int32_t kPropIdBrushSize        = 0x03E8; // 1000: Standard Brush Size (Pen/Pencil/Brush/Eraser/Airbrush/Blend/Decoration/Selection)
static constexpr int32_t kPropIdVectorBrushSize  = 0x1914; // 6420: Vector / Figure / Frame Border / Speech Balloon Brush Size
static constexpr int32_t kPropIdLiquifyBrushSize = 0x2080; // 8320: Liquify / Correct Line Width Brush Size

inline constexpr bool is_brush_size_prop_id(int32_t prop_id) noexcept {
    return prop_id == kPropIdBrushSize ||
           prop_id == kPropIdVectorBrushSize ||
           prop_id == kPropIdLiquifyBrushSize;
}

// 16-byte SubTool UUID matching [PWToolVariantNode + 0x80].
struct SubToolUuidKey {
    uint64_t lo = 0;
    uint64_t hi = 0;

    constexpr bool valid() const noexcept { return (lo | hi) != 0ULL; }
    constexpr bool operator==(const SubToolUuidKey& o) const noexcept { return lo == o.lo && hi == o.hi; }
    constexpr bool operator!=(const SubToolUuidKey& o) const noexcept { return !(*this == o); }
    constexpr bool operator<(const SubToolUuidKey& o) const noexcept {
        return (lo != o.lo) ? (lo < o.lo) : (hi < o.hi);
    }
};

struct SubToolUuidKeyHash {
    size_t operator()(const SubToolUuidKey& k) const noexcept {
        uint64_t x = k.lo ^ (k.hi * 0x9E3779B97F4A7C15ULL);
        x ^= x >> 30;
        x *= 0xBF58476D1CE4E5B9ULL;
        x ^= x >> 27;
        return static_cast<size_t>(x);
    }
};

inline std::string format_uuid_hex(const SubToolUuidKey& k) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    uint8_t raw[16]{};
    std::memcpy(raw, &k.lo, 8);
    std::memcpy(raw + 8, &k.hi, 8);
    std::string out(32, '0');
    for (size_t i = 0; i < 16; ++i) {
        out[i * 2 + 0] = kHex[(raw[i] >> 4) & 0xFu];
        out[i * 2 + 1] = kHex[raw[i] & 0xFu];
    }
    return out;
}

inline int hex_nibble_char(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

inline bool parse_uuid_hex(const char* s, size_t len, SubToolUuidKey& out) noexcept {
    out = SubToolUuidKey{};
    if (!s || len != 32u) return false;
    uint8_t raw[16]{};
    for (size_t i = 0; i < 16u; ++i) {
        const int hi = hex_nibble_char(s[i * 2u]);
        const int lo = hex_nibble_char(s[i * 2u + 1u]);
        if (hi < 0 || lo < 0) return false;
        raw[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    std::memcpy(&out.lo, raw, 8);
    std::memcpy(&out.hi, raw + 8, 8);
    return out.valid();
}

inline std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int need = WideCharToMultiByte(
        CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
    return out;
}

inline std::wstring utf8_to_wide(const char* s, size_t len) {
    if (!s || len == 0u) return {};
    const int need = MultiByteToWideChar(
        CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, s, static_cast<int>(len), out.data(), need);
    return out;
}

inline const wchar_t* slength_unit_suffix(int32_t unit) noexcept {
    switch (unit) {
        case 0:  return L"px";
        case 1:  return L"mm";
        case 2:  return L"cm";
        case 3:  return L"in";
        case 4:  return L"pt";
        case 5:  return L"Q";
        default: return L"px";
    }
}

inline std::wstring format_brush_size_label(double size_val, int32_t unit) {
    if (!std::isfinite(size_val) || size_val <= 0.0) return {};
    wchar_t buf[48]{};
    const wchar_t* suf = slength_unit_suffix(unit);
    if (size_val >= 100.0) {
        std::swprintf(buf, 48, L"%.0f %ls", size_val, suf);
    } else if (size_val < 1.0) {
        std::swprintf(buf, 48, L"%.2f %ls", size_val, suf);
    } else {
        std::swprintf(buf, 48, L"%.1f %ls", size_val, suf);
    }
    return std::wstring(buf);
}

struct LockedBrushEntry {
    SubToolUuidKey uuid{};
    double         locked_size = 0.0;
    int32_t        locked_unit = 0;
    std::wstring   tool_name;
};

// Thread-safe per-subtool lock registry with 0-lock atomic fast-path and UTF-8 INI persistence.
class BrushSizeLockStore {
public:
    bool is_locked(const SubToolUuidKey& uuid) const noexcept {
        if (!uuid.valid()) return false;
        if (count_.load(std::memory_order_acquire) == 0u) return false;
        std::lock_guard<std::mutex> lk(mu_);
        return entries_.find(uuid) != entries_.end();
    }

    bool try_get(const SubToolUuidKey& uuid, LockedBrushEntry& out) const {
        out = LockedBrushEntry{};
        if (!uuid.valid() || count_.load(std::memory_order_acquire) == 0u) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(uuid);
        if (it == entries_.end()) return false;
        out = it->second;
        return true;
    }

    bool lock(
        const SubToolUuidKey& uuid,
        double                size_val,
        int32_t               unit,
        const std::wstring&   tool_name
    ) {
        if (!uuid.valid()) return false;
        LockedBrushEntry e{};
        e.uuid        = uuid;
        e.locked_size = (std::isfinite(size_val) && size_val > 0.0) ? size_val : 0.0;
        e.locked_unit = unit;
        e.tool_name   = sanitize_name(tool_name);
        std::lock_guard<std::mutex> lk(mu_);
        entries_[uuid] = std::move(e);
        count_.store(static_cast<uint32_t>(entries_.size()), std::memory_order_release);
        return true;
    }

    bool unlock(const SubToolUuidKey& uuid) {
        if (!uuid.valid()) return false;
        std::lock_guard<std::mutex> lk(mu_);
        const size_t erased = entries_.erase(uuid);
        count_.store(static_cast<uint32_t>(entries_.size()), std::memory_order_release);
        return erased > 0u;
    }

    // Returns true if the tool is now LOCKED, false if now UNLOCKED.
    bool toggle(
        const SubToolUuidKey& uuid,
        double                size_val,
        int32_t               unit,
        const std::wstring&   tool_name
    ) {
        if (!uuid.valid()) return false;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = entries_.find(uuid);
        if (it != entries_.end()) {
            entries_.erase(it);
            count_.store(static_cast<uint32_t>(entries_.size()), std::memory_order_release);
            return false;
        }
        LockedBrushEntry e{};
        e.uuid        = uuid;
        e.locked_size = (std::isfinite(size_val) && size_val > 0.0) ? size_val : 0.0;
        e.locked_unit = unit;
        e.tool_name   = sanitize_name(tool_name);
        entries_.emplace(uuid, std::move(e));
        count_.store(static_cast<uint32_t>(entries_.size()), std::memory_order_release);
        return true;
    }

    size_t clear_all() {
        std::lock_guard<std::mutex> lk(mu_);
        const size_t n = entries_.size();
        entries_.clear();
        count_.store(0u, std::memory_order_release);
        return n;
    }

    size_t locked_count() const noexcept {
        return static_cast<size_t>(count_.load(std::memory_order_acquire));
    }

    std::string serialize_locks_utf8() const {
        std::vector<LockedBrushEntry> sorted;
        {
            std::lock_guard<std::mutex> lk(mu_);
            sorted.reserve(entries_.size());
            for (const auto& kv : entries_) {
                sorted.push_back(kv.second);
            }
        }
        std::sort(sorted.begin(), sorted.end(), [](const LockedBrushEntry& a, const LockedBrushEntry& b) {
            return a.uuid < b.uuid;
        });

        std::string out;
        out.reserve(96u + sorted.size() * 72u);
        out.append("; CSP-Turbo Per-Tool Brush Size Locks (auto-managed)\r\n");
        out.append("[brush_size_locks]\r\n");
        for (const auto& e : sorted) {
            out.append(format_uuid_hex(e.uuid));
            out.push_back('=');
            char num[64]{};
            const double sz = (std::isfinite(e.locked_size) && e.locked_size > 0.0) ? e.locked_size : 0.0;
            std::snprintf(num, sizeof(num), "%.4f|%d|", sz, static_cast<int>(e.locked_unit));
            out.append(num);
            out.append(wide_to_utf8(sanitize_name(e.tool_name)));
            out.append("\r\n");
        }
        return out;
    }

    size_t deserialize_locks_utf8(const char* data, size_t len) {
        std::unordered_map<SubToolUuidKey, LockedBrushEntry, SubToolUuidKeyHash> loaded;
        if (data && len > 0u) {
            size_t pos = 0u;
            // Strip UTF-8 BOM if present
            if (len >= 3u &&
                static_cast<unsigned char>(data[0]) == 0xEFu &&
                static_cast<unsigned char>(data[1]) == 0xBBu &&
                static_cast<unsigned char>(data[2]) == 0xBFu) {
                pos = 3u;
            }
            bool in_section = false;
            while (pos < len) {
                size_t nl = pos;
                while (nl < len && data[nl] != '\n') ++nl;
                size_t end = nl;
                if (end > pos && data[end - 1u] == '\r') --end;
                size_t beg = pos;
                while (beg < end && (data[beg] == ' ' || data[beg] == '\t')) ++beg;
                while (end > beg && (data[end - 1u] == ' ' || data[end - 1u] == '\t')) --end;
                pos = (nl < len) ? (nl + 1u) : len;

                if (beg >= end || data[beg] == ';' || data[beg] == '#') continue;
                if (data[beg] == '[' && data[end - 1u] == ']') {
                    const std::string sec(data + beg + 1u, end - beg - 2u);
                    in_section = (_stricmp(sec.c_str(), "brush_size_locks") == 0);
                    continue;
                }
                if (!in_section) continue;

                const char* eq = static_cast<const char*>(std::memchr(data + beg, '=', end - beg));
                if (!eq) continue;
                size_t k_end = static_cast<size_t>(eq - data);
                while (k_end > beg && (data[k_end - 1u] == ' ' || data[k_end - 1u] == '\t')) --k_end;

                SubToolUuidKey uuid{};
                if (!parse_uuid_hex(data + beg, k_end - beg, uuid)) continue;

                size_t v_beg = static_cast<size_t>(eq - data) + 1u;
                while (v_beg < end && (data[v_beg] == ' ' || data[v_beg] == '\t')) ++v_beg;
                const std::string val(data + v_beg, end - v_beg);

                LockedBrushEntry e{};
                e.uuid = uuid;
                const size_t p1 = val.find('|');
                if (p1 == std::string::npos) {
                    char* ep = nullptr;
                    const double parsed = std::strtod(val.c_str(), &ep);
                    if (ep != val.c_str() && std::isfinite(parsed) && parsed > 0.0) {
                        e.locked_size = parsed;
                    }
                } else {
                    const std::string s_sz = val.substr(0, p1);
                    char* ep = nullptr;
                    const double parsed = std::strtod(s_sz.c_str(), &ep);
                    if (ep != s_sz.c_str() && std::isfinite(parsed) && parsed > 0.0) {
                        e.locked_size = parsed;
                    }
                    const size_t p2 = val.find('|', p1 + 1u);
                    if (p2 == std::string::npos) {
                        e.locked_unit = std::atoi(val.substr(p1 + 1u).c_str());
                    } else {
                        e.locked_unit = std::atoi(val.substr(p1 + 1u, p2 - (p1 + 1u)).c_str());
                        if (p2 + 1u < val.size()) {
                            e.tool_name = sanitize_name(utf8_to_wide(val.data() + p2 + 1u, val.size() - (p2 + 1u)));
                        }
                    }
                }
                loaded[uuid] = std::move(e);
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        entries_ = std::move(loaded);
        count_.store(static_cast<uint32_t>(entries_.size()), std::memory_order_release);
        return entries_.size();
    }

private:
    static std::wstring sanitize_name(const std::wstring& s) {
        std::wstring out;
        out.reserve(std::min<size_t>(s.size(), 96u));
        for (wchar_t c : s) {
            if (out.size() >= 96u) break;
            if (c == L'\r' || c == L'\n' || c == L'|') continue;
            out.push_back(c);
        }
        return out;
    }

    mutable std::mutex mu_;
    std::unordered_map<SubToolUuidKey, LockedBrushEntry, SubToolUuidKeyHash> entries_;
    std::atomic<uint32_t> count_{0u};
};

// Pure mutation interception decision gate (used by SetParamSLength, SetParamSLengthOnVData,
// and PWBrushSizeChange::MouseDrag).
inline bool should_block_size_mutation(
    bool                      feature_enabled,
    bool                      bypass_active,
    int32_t                   prop_id,
    const SubToolUuidKey&     target_uuid,
    const BrushSizeLockStore& store
) noexcept {
    if (!feature_enabled || bypass_active) return false;
    if (!is_brush_size_prop_id(prop_id)) return false;
    if (!target_uuid.valid()) return false;
    return store.is_locked(target_uuid);
}

// Self-contained hotkey parser & matcher (blank string = hotkey disabled).
struct ParsedHotkey {
    bool     valid = false;
    bool     ctrl  = false;
    bool     shift = false;
    bool     alt   = false;
    uint32_t vk    = 0u;
};

inline ParsedHotkey parse_hotkey(const wchar_t* s) noexcept {
    ParsedHotkey hk{};
    if (!s || !s[0]) return hk;

    bool has_ctrl  = false;
    bool has_shift = false;
    bool has_alt   = false;
    uint32_t vk    = 0u;

    std::wstring cur;
    auto flush_tok = [&]() {
        size_t b = 0u;
        while (b < cur.size() && cur[b] == L' ') ++b;
        size_t e = cur.size();
        while (e > b && cur[e - 1u] == L' ') --e;
        if (e <= b) {
            cur.clear();
            return;
        }
        std::wstring t = cur.substr(b, e - b);
        for (wchar_t& ch : t) {
            if (ch >= L'a' && ch <= L'z') {
                ch = static_cast<wchar_t>(ch - L'a' + L'A');
            }
        }
        if (t == L"CTRL" || t == L"CONTROL")       has_ctrl  = true;
        else if (t == L"SHIFT")                    has_shift = true;
        else if (t == L"ALT" || t == L"MENU")      has_alt   = true;
        else if (t.size() == 1u && t[0] >= L'A' && t[0] <= L'Z') vk = static_cast<uint32_t>(t[0]);
        else if (t.size() == 1u && t[0] >= L'0' && t[0] <= L'9') vk = static_cast<uint32_t>(t[0]);
        else if (t.size() >= 2u && t[0] == L'F') {
            const int fn = _wtoi(t.c_str() + 1);
            if (fn >= 1 && fn <= 24) vk = static_cast<uint32_t>(VK_F1 + fn - 1);
        } else if (t == L"INSERT" || t == L"INS")      vk = VK_INSERT;
        else if (t == L"DELETE" || t == L"DEL")        vk = VK_DELETE;
        else if (t == L"HOME")                         vk = VK_HOME;
        else if (t == L"END")                          vk = VK_END;
        else if (t == L"PGUP" || t == L"PAGEUP")       vk = VK_PRIOR;
        else if (t == L"PGDN" || t == L"PAGEDOWN")     vk = VK_NEXT;
        else if (t == L"BACKSPACE" || t == L"BS")      vk = VK_BACK;
        else if (t == L"SPACE")                        vk = VK_SPACE;
        else if (t == L"[")                            vk = VK_OEM_4;
        else if (t == L"]")                            vk = VK_OEM_6;
        else if (t == L"\\")                           vk = VK_OEM_5;
        else if (t == L";")                            vk = VK_OEM_1;
        else if (t == L"'")                            vk = VK_OEM_7;
        else if (t == L",")                            vk = VK_OEM_COMMA;
        else if (t == L".")                            vk = VK_OEM_PERIOD;
        else if (t == L"/")                            vk = VK_OEM_2;
        cur.clear();
    };

    for (const wchar_t* p = s; *p; ++p) {
        if (*p == L'+') flush_tok();
        else cur.push_back(*p);
    }
    flush_tok();

    if (vk != 0u) {
        hk.valid = true;
        hk.ctrl  = has_ctrl;
        hk.shift = has_shift;
        hk.alt   = has_alt;
        hk.vk    = vk;
    }
    return hk;
}

inline bool matches_hotkey_key(
    const ParsedHotkey& hk,
    uint32_t            vk,
    bool                ctrl_down,
    bool                shift_down,
    bool                alt_down
) noexcept {
    if (!hk.valid || hk.vk == 0u) return false;
    return vk == hk.vk && ctrl_down == hk.ctrl && shift_down == hk.shift && alt_down == hk.alt;
}

inline std::wstring format_lock_tooltip(
    bool           is_locked,
    double         brush_size,
    int32_t        brush_unit,
    const wchar_t* hotkey_str = nullptr
) {
    const std::wstring sz = format_brush_size_label(brush_size, brush_unit);
    std::wstring text;
    if (is_locked) {
        if (!sz.empty()) {
            text = L"Brush size locked (" + sz + L") \u2014 Click to unlock";
        } else {
            text = L"Brush size locked \u2014 Click to unlock";
        }
    } else {
        if (!sz.empty()) {
            text = L"Lock brush size (" + sz + L")";
        } else {
            text = L"Lock brush size";
        }
    }
    if (hotkey_str && hotkey_str[0] != L'\0') {
        text.append(L"  [");
        text.append(hotkey_str);
        text.push_back(L']');
    }
    return text;
}

// ----------------------------------------------------------------------------
// Pure Geometry, Clamping, Clipping & Hit-Testing for the Padlock Icon
// ----------------------------------------------------------------------------

enum class BrushLockPlacement : uint8_t {
    Hidden                  = 0,
    LeftGutter              = 1, // Fallback 1: left expander gutter when RightOfSlider cannot fit & no [+] expander exists
    RightOfSlider           = 2, // Primary: consistent right-of-PWSliderSet slot across ALL Brush Size rows (0 overlap)
    RightOfLabel            = 3, // Fallback 2: clean gap between label & slider
    RightEdge               = 4, // Fallback 3: spare space right of Dynamics button inside viewport
    AboveSliderRightOfLabel = 5, // Safety fallback: stacked Slider mode right of label if DoLayout slot unavailable
};

struct ExpandableSliderSlotInput {
    bool    has_left_gutter_child     = false;
    bool    has_slider_set            = false;
    bool    has_dynamics_btn          = false;
    bool    has_reserved_dynamics_col = false; // flags244 & 0x40000: CSP reserved right Dynamics column
    int32_t dpi                       = 96;
    RECT    row_local_rc{};      // {0, 0, row_w, row_h} in PWToolOptionControl child coords
    RECT    slider_local_rc{};   // PWSliderSet rect in PWToolOptionControl child coords
    RECT    dynamics_local_rc{}; // Dynamics PWPushButton rect in PWToolOptionControl child coords
};

struct ExpandableSliderSlotPlan {
    bool should_adjust = false;
    RECT new_slider_local_rc{};
};

inline bool rect_non_empty(const RECT& r) noexcept;

// Pure, strictly idempotent native layout plan for ALL Tool Property Brush Size rows
// (both expandable flags244 & 0x100 and non-expandable rows).
// Reserves a consistent right-of-slider padlock slot immediately left of Dynamics (or the
// reserved Dynamics column) without overlapping [+], label, slider thumb, numeric readout,
// spin arrows, or Dynamics button.
inline ExpandableSliderSlotPlan compute_expandable_slider_slot(const ExpandableSliderSlotInput& in) noexcept {
    ExpandableSliderSlotPlan plan{};
    if (!in.has_slider_set ||
        !rect_non_empty(in.row_local_rc) || !rect_non_empty(in.slider_local_rc)) {
        return plan;
    }

    const int32_t eff_dpi = std::clamp<int32_t>(in.dpi > 0 ? in.dpi : 96, 72, 384);
    const float   scale   = static_cast<float>(eff_dpi) / 96.0f;
    auto sc = [&](float px) noexcept -> int32_t {
        return std::max<int32_t>(1, static_cast<int32_t>(std::lround(px * scale)));
    };

    const int32_t min_btn_w    = std::max<int32_t>(12, sc(13.0f));
    const int32_t pref_btn_w   = std::max<int32_t>(14, sc(15.0f));
    const int32_t gap_px       = sc(1.0f);
    const int32_t min_slider_w = std::max<int32_t>(56, sc(68.0f));

    int32_t right_edge = in.row_local_rc.right;
    if (in.has_dynamics_btn && rect_non_empty(in.dynamics_local_rc)) {
        right_edge = in.dynamics_local_rc.left;
    } else if (in.has_reserved_dynamics_col &&
               (in.row_local_rc.right - in.slider_local_rc.right) >= sc(12.0f)) {
        // Align non-Dynamics rows that reserve CSP's Dynamics column to the exact same X column.
        right_edge = in.row_local_rc.right - pref_btn_w;
    }

    // Fast exit if the row already has enough free space between PWSliderSet and right_edge
    // (e.g. already adjusted on a prior pass).
    const int32_t existing_gap = (right_edge - gap_px) - (in.slider_local_rc.right + gap_px);
    if (existing_gap >= min_btn_w) {
        return plan;
    }

    int32_t target_right = right_edge - pref_btn_w - (2 * gap_px);
    if ((target_right - in.slider_local_rc.left) < min_slider_w) {
        target_right = right_edge - min_btn_w - (2 * gap_px);
        if ((target_right - in.slider_local_rc.left) < min_slider_w) {
            return plan;
        }
    }
    if (in.slider_local_rc.right <= target_right) {
        return plan;
    }

    plan.should_adjust             = true;
    plan.new_slider_local_rc       = in.slider_local_rc;
    plan.new_slider_local_rc.right = target_right;
    return plan;
}

struct BrushLockLayoutInput {
    bool    palette_resolved          = false;
    bool    tree_visible              = false;
    bool    pw_window_shown           = false;
    bool    hwnd_visible              = false;
    bool    row_found                 = false;
    bool    row_visible               = false;
    bool    has_left_gutter_child     = false; // flags244 & 0x100 or visible child inside left gutter
    bool    has_label                 = false;
    bool    has_slider_set            = false;
    bool    has_dynamics_btn          = false;
    bool    has_reserved_dynamics_col = false; // flags244 & 0x40000: CSP reserved right Dynamics column
    int32_t dpi                       = 96;
    RECT    viewport_clip_rc{};                // Ancestor-clipped scroll viewport rect (host client coords)
    RECT    row_rc{};                          // PWToolOptionControl window-client rect
    RECT    row_clip_rc{};                     // Ancestor-clipped PWToolOptionControl rect
    RECT    label_rc{};                        // PWStaticText ("Brush Size") window-client rect
    RECT    slider_set_rc{};                   // PWSliderSet window-client rect
    RECT    dynamics_rc{};                     // PWPushButton (Dynamics) window-client rect
};

struct BrushLockLayoutResult {
    bool               visible   = false;
    BrushLockPlacement placement = BrushLockPlacement::Hidden;
    RECT               icon_rc{};         // Target padlock rect in host client coords
    RECT               clip_rc{};         // Effective clip rect = Intersect(row_clip_rc, viewport_clip_rc)
    RECT               visible_rc{};      // Clipped padlock rect = Intersect(icon_rc, clip_rc)
    RECT               slider_block_rc{}; // Clipped slider area blocked while locked (excludes icon & Dynamics)
};

inline RECT intersect_rect_pod(const RECT& a, const RECT& b) noexcept {
    RECT r{};
    r.left   = std::max(a.left, b.left);
    r.top    = std::max(a.top, b.top);
    r.right  = std::min(a.right, b.right);
    r.bottom = std::min(a.bottom, b.bottom);
    if (r.right <= r.left || r.bottom <= r.top) {
        return RECT{ 0, 0, 0, 0 };
    }
    return r;
}

inline bool rect_non_empty(const RECT& r) noexcept {
    return r.right > r.left && r.bottom > r.top;
}

inline BrushLockLayoutResult compute_brush_lock_geometry(const BrushLockLayoutInput& in) noexcept {
    BrushLockLayoutResult out{};
    if (!in.palette_resolved || !in.tree_visible || !in.pw_window_shown ||
        !in.hwnd_visible || !in.row_found || !in.row_visible) {
        return out;
    }

    const RECT clip = intersect_rect_pod(in.row_clip_rc, in.viewport_clip_rc);
    if ((clip.right - clip.left) < 24 || (clip.bottom - clip.top) < 12) {
        return out;
    }
    if (!rect_non_empty(in.row_rc)) {
        return out;
    }

    const int32_t eff_dpi = std::clamp<int32_t>(in.dpi > 0 ? in.dpi : 96, 72, 384);
    const float   scale   = static_cast<float>(eff_dpi) / 96.0f;
    auto sc = [&](float px) noexcept -> int32_t {
        return std::max<int32_t>(1, static_cast<int32_t>(std::lround(px * scale)));
    };

    const int32_t min_btn_w   = std::max<int32_t>(12, sc(13.0f));
    const int32_t pref_btn_w  = std::max<int32_t>(14, sc(15.0f));
    const int32_t max_btn_w   = std::max<int32_t>(16, sc(18.0f));
    const int32_t pref_btn_h  = std::max<int32_t>(16, sc(18.0f));
    const int32_t min_vis_dim = std::max<int32_t>(8,  sc(9.0f));
    const int32_t row_h       = in.row_rc.bottom - in.row_rc.top;

    // Anchor vertically to PWSliderSet when available so the padlock aligns tightly with the slider bar.
    int32_t anchor_top = in.row_rc.top;
    int32_t anchor_bot = in.row_rc.bottom;
    if (in.has_slider_set && rect_non_empty(in.slider_set_rc)) {
        anchor_top = in.slider_set_rc.top;
        anchor_bot = in.slider_set_rc.bottom;
    }
    const int32_t anchor_h = std::max<int32_t>(1, anchor_bot - anchor_top);
    int32_t btn_h = std::clamp<int32_t>(anchor_h, min_btn_w, pref_btn_h);
    if (btn_h > row_h) btn_h = row_h;
    int32_t btn_y0 = anchor_top + (anchor_h - btn_h) / 2;
    if (btn_y0 < in.row_rc.top) btn_y0 = in.row_rc.top;
    if (btn_y0 + btn_h > in.row_rc.bottom) btn_y0 = std::max<int32_t>(in.row_rc.top, in.row_rc.bottom - btn_h);

    RECT cand{};
    BrushLockPlacement chosen = BrushLockPlacement::Hidden;

    // 1. Primary placement: right of PWSliderSet (unified consistent column across ALL
    //    Tool Property Brush Size rows, expandable and non-expandable alike, with 0 overlap).
    if (in.has_slider_set && rect_non_empty(in.slider_set_rc)) {
        int32_t right_lim = std::min<int32_t>(in.row_rc.right, in.viewport_clip_rc.right - 1);
        if (in.has_dynamics_btn && rect_non_empty(in.dynamics_rc)) {
            right_lim = in.dynamics_rc.left - 1;
        } else if (in.has_reserved_dynamics_col &&
                   (in.row_rc.right - in.slider_set_rc.right) >= (pref_btn_w + min_btn_w)) {
            right_lim = std::min<int32_t>(in.row_rc.right - pref_btn_w, in.viewport_clip_rc.right) - 1;
        }
        const int32_t avail_l = in.slider_set_rc.right + 1;
        const int32_t avail_w = right_lim - avail_l;
        if (avail_w >= min_btn_w) {
            const int32_t btn_w = std::clamp<int32_t>(avail_w, min_btn_w, pref_btn_w);
            const int32_t bx0   = avail_l + (avail_w - btn_w) / 2;
            cand   = RECT{ bx0, btn_y0, bx0 + btn_w, btn_y0 + btn_h };
            chosen = BrushLockPlacement::RightOfSlider;
        }
    }

    // 2. Fallback 1: CSP's reserved left expander gutter (only on ultra-narrow docks or unhooked
    //    builds where PWSliderSet could not reserve a RightOfSlider slot and no [+] expander exists).
    if (chosen == BrushLockPlacement::Hidden && !in.has_left_gutter_child) {
        const int32_t gutter_l = std::max<int32_t>(
            in.viewport_clip_rc.left + 1,
            in.row_rc.left - sc(2.0f)
        );
        int32_t content_l = in.row_rc.right;
        if (in.has_label && rect_non_empty(in.label_rc)) {
            content_l = std::min<int32_t>(content_l, in.label_rc.left);
        }
        if (in.has_slider_set && rect_non_empty(in.slider_set_rc)) {
            content_l = std::min<int32_t>(content_l, in.slider_set_rc.left);
        }
        if (content_l == in.row_rc.right) {
            content_l = in.row_rc.left + pref_btn_w + 1;
        }
        const int32_t gutter_r = content_l - 1;
        const int32_t gutter_w = gutter_r - gutter_l;
        if (gutter_w >= min_btn_w) {
            const int32_t btn_w = std::clamp<int32_t>(gutter_w, min_btn_w, max_btn_w);
            const int32_t bx0   = gutter_l + (gutter_w - btn_w) / 2;
            cand   = RECT{ bx0, btn_y0, bx0 + btn_w, btn_y0 + btn_h };
            chosen = BrushLockPlacement::LeftGutter;
        }
    }

    // 3. Fallback 2: clean horizontal gap immediately right of the "Brush Size" label before the slider
    if (chosen == BrushLockPlacement::Hidden &&
        in.has_label && rect_non_empty(in.label_rc) &&
        in.has_slider_set && rect_non_empty(in.slider_set_rc)) {
        const int32_t gap_l = in.label_rc.right + 2;
        const int32_t gap_r = in.slider_set_rc.left - 2;
        const int32_t gap_w = gap_r - gap_l;
        if (gap_w >= min_btn_w) {
            const int32_t btn_w = std::clamp<int32_t>(gap_w, min_btn_w, pref_btn_w);
            cand   = RECT{ gap_l, btn_y0, gap_l + btn_w, btn_y0 + btn_h };
            chosen = BrushLockPlacement::RightOfLabel;
        }
    }

    // 4. Fallback 3: spare margin right of Dynamics button inside viewport
    if (chosen == BrushLockPlacement::Hidden && in.has_dynamics_btn && rect_non_empty(in.dynamics_rc)) {
        const int32_t gap_l = in.dynamics_rc.right + 1;
        const int32_t gap_r = in.viewport_clip_rc.right - 1;
        const int32_t gap_w = gap_r - gap_l;
        if (gap_w >= min_btn_w) {
            const int32_t btn_w = std::clamp<int32_t>(gap_w, min_btn_w, pref_btn_w);
            cand   = RECT{ gap_l, btn_y0, gap_l + btn_w, btn_y0 + btn_h };
            chosen = BrushLockPlacement::RightEdge;
        }
    }

    // 5. Fallback 4 (Safety): stacked Slider mode right of "Brush Size" label if dock is too narrow
    //    to shrink PWSliderSet or on an unhooked CSP build where DoLayout wasn't intercepted.
    if (chosen == BrushLockPlacement::Hidden &&
        in.has_label && rect_non_empty(in.label_rc) &&
        in.has_slider_set && rect_non_empty(in.slider_set_rc)) {
        const int32_t lbl_h = in.label_rc.bottom - in.label_rc.top;
        if (lbl_h > 0 && lbl_h <= (row_h * 2) / 3) {
            const int32_t gap_l = in.label_rc.right + sc(3.0f);
            const int32_t gap_r = in.slider_set_rc.right - sc(54.0f); // stay strictly clear of readout + spin
            const int32_t gap_w = gap_r - gap_l;
            if (gap_w >= min_btn_w) {
                const int32_t btn_w = std::clamp<int32_t>(gap_w, min_btn_w, pref_btn_w);
                const int32_t sh    = std::clamp<int32_t>(lbl_h, min_btn_w, pref_btn_h);
                int32_t sy0         = in.label_rc.top + (lbl_h - sh) / 2;
                if (sy0 < in.row_rc.top) sy0 = in.row_rc.top;
                if (sy0 + sh > in.row_rc.bottom) sy0 = std::max<int32_t>(in.row_rc.top, in.row_rc.bottom - sh);
                cand   = RECT{ gap_l, sy0, gap_l + btn_w, sy0 + sh };
                chosen = BrushLockPlacement::AboveSliderRightOfLabel;
            }
        }
    }

    if (chosen == BrushLockPlacement::Hidden) {
        return out;
    }

    const RECT vis = intersect_rect_pod(cand, clip);
    if ((vis.right - vis.left) < min_vis_dim || (vis.bottom - vis.top) < min_vis_dim) {
        return out;
    }

    out.visible    = true;
    out.placement  = chosen;
    out.icon_rc    = cand;
    out.clip_rc    = clip;
    out.visible_rc = vis;

    // Compute clipped slider rect where clicks/wheel are blocked while locked
    // (strictly excludes both icon_rc and dynamics_rc so Dynamics stays clickable!).
    if (in.has_slider_set && rect_non_empty(in.slider_set_rc)) {
        RECT sb = intersect_rect_pod(in.slider_set_rc, clip);
        if (in.has_dynamics_btn && rect_non_empty(in.dynamics_rc)) {
            sb.right = std::min<LONG>(sb.right, in.dynamics_rc.left);
        }
        if (chosen == BrushLockPlacement::LeftGutter || chosen == BrushLockPlacement::RightOfLabel) {
            sb.left = std::max<LONG>(sb.left, cand.right);
        } else if (chosen == BrushLockPlacement::RightOfSlider) {
            sb.right = std::min<LONG>(sb.right, cand.left);
        }
        if (rect_non_empty(sb)) {
            out.slider_block_rc = sb;
        }
    }

    return out;
}

inline bool hit_test_icon(const BrushLockLayoutResult& lay, POINT client_pt) noexcept {
    if (!lay.visible || !rect_non_empty(lay.visible_rc)) return false;
    // +1px forgiveness horizontally inside clip_rc (never intruding on slider_block_rc)
    RECT hit = lay.visible_rc;
    hit.left  = std::max<LONG>(lay.clip_rc.left,  hit.left - 1);
    hit.right = std::min<LONG>(lay.clip_rc.right, hit.right + 1);
    if (lay.placement != BrushLockPlacement::AboveSliderRightOfLabel &&
        rect_non_empty(lay.slider_block_rc)) {
        if (hit.left < lay.slider_block_rc.left && hit.right > lay.slider_block_rc.left) {
            hit.right = lay.slider_block_rc.left;
        }
        if (hit.right > lay.slider_block_rc.right && hit.left < lay.slider_block_rc.right) {
            hit.left = lay.slider_block_rc.right;
        }
    }
    return client_pt.x >= hit.left && client_pt.x < hit.right &&
           client_pt.y >= hit.top  && client_pt.y < hit.bottom;
}

inline bool hit_test_locked_slider(
    const BrushLockLayoutResult& lay,
    POINT                        client_pt,
    bool                         is_locked
) noexcept {
    if (!is_locked || !lay.visible || !rect_non_empty(lay.slider_block_rc)) return false;
    if (hit_test_icon(lay, client_pt)) return false;
    return client_pt.x >= lay.slider_block_rc.left && client_pt.x < lay.slider_block_rc.right &&
           client_pt.y >= lay.slider_block_rc.top  && client_pt.y < lay.slider_block_rc.bottom;
}

// ----------------------------------------------------------------------------
// 4x4 Supersampled Anti-Aliased Vector Padlock Renderer (Premultiplied BGRA)
// ----------------------------------------------------------------------------

struct PadlockRenderParams {
    int32_t         width       = 14;
    int32_t         height      = 18;
    bool            locked      = false;
    bool            hovered     = false;
    float           pulse_t     = 0.0f; // 0..1 blocked-resize highlight pulse
    CspThemePalette theme{};
};

inline float sdf_rounded_box(float px, float py, float cx, float cy, float hx, float hy, float r) noexcept {
    const float qx = std::fabs(px - cx) - std::max(0.0f, hx - r);
    const float qy = std::fabs(py - cy) - std::max(0.0f, hy - r);
    const float ox = std::max(qx, 0.0f);
    const float oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

inline float sdf_segment(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float abx = bx - ax;
    const float aby = by - ay;
    const float ab2 = abx * abx + aby * aby;
    float t = 0.0f;
    if (ab2 > 1e-6f) {
        t = std::clamp(((px - ax) * abx + (py - ay) * aby) / ab2, 0.0f, 1.0f);
    }
    const float dx = px - (ax + t * abx);
    const float dy = py - (ay + t * aby);
    return std::sqrt(dx * dx + dy * dy);
}

// Distance to upper semicircular arch centered at (cx, cy) with radius R (y <= cy),
// covering angles from left_ang to right_ang (in radians where -pi = left, -pi/2 = top, 0 = right).
inline float sdf_upper_arch(float px, float py, float cx, float cy, float rad, float a0, float a1) noexcept {
    const float dx = px - cx;
    const float dy = py - cy;
    float ang = std::atan2(dy, dx);
    // Normalize positive angles near pi (bottom-left) cleanly
    if (ang > 0.5f * 3.14159265f) ang -= 6.28318530f;
    if (ang >= a0 && ang <= a1) {
        return std::fabs(std::sqrt(dx * dx + dy * dy) - rad);
    }
    const float x0 = cx + rad * std::cos(a0);
    const float y0 = cy + rad * std::sin(a0);
    const float x1 = cx + rad * std::cos(a1);
    const float y1 = cy + rad * std::sin(a1);
    const float d0 = std::hypot(px - x0, py - y0);
    const float d1 = std::hypot(px - x1, py - y1);
    return std::min(d0, d1);
}

inline void blend_over_rgba(
    float& dst_r, float& dst_g, float& dst_b, float& dst_a,
    float  src_r, float  src_g, float  src_b, float  src_a
) noexcept {
    if (src_a <= 0.0f) return;
    const float inv = 1.0f - src_a;
    dst_r = src_r * src_a + dst_r * inv;
    dst_g = src_g * src_a + dst_g * inv;
    dst_b = src_b * src_a + dst_b * inv;
    dst_a = src_a + dst_a * inv;
}

// Renders a crisp CSP-native vector padlock into premultiplied 32-bit BGRA pixels (row-major, top-down).
inline bool render_padlock_icon_bgra(
    const PadlockRenderParams& params,
    std::vector<uint32_t>&     out_bgra
) {
    const int32_t w = params.width;
    const int32_t h = params.height;
    out_bgra.clear();
    if (w <= 0 || h <= 0 || w > 128 || h > 128) return false;

    out_bgra.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);

    const CspThemePalette& th = params.theme;
    const float pulse = std::clamp(params.pulse_t, 0.0f, 1.0f);

    // Choose native CSP colors for pill background, pill border, and padlock glyph.
    auto col_to_f = [](COLORREF c, float& r, float& g, float& b) noexcept {
        r = static_cast<float>(GetRValue(c)) / 255.0f;
        g = static_cast<float>(GetGValue(c)) / 255.0f;
        b = static_cast<float>(GetBValue(c)) / 255.0f;
    };

    float bg_r = 0.0f, bg_g = 0.0f, bg_b = 0.0f, bg_a = 0.0f;
    float bdr_r = 0.0f, bdr_g = 0.0f, bdr_b = 0.0f, bdr_a = 0.0f;
    float ico_r = 1.0f, ico_g = 1.0f, ico_b = 1.0f, ico_a = 1.0f;

    if (params.locked) {
        COLORREF fill_c = params.hovered ? th.accent_hover : th.accent;
        COLORREF ring_c = th.accent_bdr;
        if (pulse > 0.01f) {
            const int pw = static_cast<int>(std::lround(pulse * 180.0f));
            fill_c = detail::mix_rgb(th.exp_tag, fill_c, pw);
            ring_c = detail::mix_rgb(th.exp_tag, RGB(255, 224, 168), 160);
        }
        col_to_f(fill_c, bg_r, bg_g, bg_b);
        bg_a = 0.96f;
        col_to_f(ring_c, bdr_r, bdr_g, bdr_b);
        bdr_a = (pulse > 0.01f) ? (0.72f + 0.28f * pulse) : 0.70f;
        col_to_f(th.accent_text, ico_r, ico_g, ico_b);
        ico_a = 1.0f;
    } else if (params.hovered) {
        if (th.is_dark) {
            bg_r = 1.0f; bg_g = 1.0f; bg_b = 1.0f; bg_a = 0.13f;
            bdr_r = 1.0f; bdr_g = 1.0f; bdr_b = 1.0f; bdr_a = 0.22f;
        } else {
            bg_r = 0.0f; bg_g = 0.0f; bg_b = 0.0f; bg_a = 0.09f;
            bdr_r = 0.0f; bdr_g = 0.0f; bdr_b = 0.0f; bdr_a = 0.18f;
        }
        col_to_f(th.text, ico_r, ico_g, ico_b);
        ico_a = 0.96f;
    } else {
        // Unlocked & idle: zero background box so it blends seamlessly with CSP's palette!
        bg_a  = 0.0f;
        bdr_a = 0.0f;
        const COLORREF muted_c = th.is_dark
            ? detail::mix_rgb(th.muted, th.text, 195)
            : detail::mix_rgb(th.muted, th.text, 180);
        col_to_f(muted_c, ico_r, ico_g, ico_b);
        ico_a = th.is_dark ? 0.85f : 0.82f;
    }

    // Geometry in pixel coordinates, preserving aspect ratio for sharp vector lines at any DPI.
    const float fw = static_cast<float>(w);
    const float fh = static_cast<float>(h);
    const float cx = fw * 0.5f;
    const float cy = fh * 0.5f;

    // Pill container (inset 0.5px so AA edges stay strictly inside [0..w, 0..h])
    const float pill_hx = std::max(1.0f, fw * 0.5f - 0.5f);
    const float pill_hy = std::max(1.0f, fh * 0.5f - 0.5f);
    const float pill_r  = std::clamp(std::min(fw, fh) * 0.20f, 2.0f, 5.0f);
    const float bdr_th  = (pulse > 0.01f) ? std::max(1.1f, std::min(fw, fh) * 0.085f) : 0.95f;

    // Padlock proportions scaled to inner glyph square (fits cleanly inside 14x18 up to 36x44)
    const float glyph_s   = std::min(fw - 3.0f, fh - 4.0f);
    const float body_hx   = std::max(2.6f, glyph_s * 0.42f);
    const float body_hy   = std::max(2.0f, glyph_s * 0.29f);
    const float body_cy   = cy + glyph_s * 0.21f;
    const float body_r    = std::max(0.8f, glyph_s * 0.11f);
    const float stroke_hw = std::max(0.58f, glyph_s * 0.068f);

    const float sh_rad    = std::max(1.7f, body_hx * 0.60f);
    const float sh_top_cy = body_cy - body_hy - glyph_s * 0.14f;
    const float body_top  = body_cy - body_hy;

    // Keyhole cutout inside solid locked body
    const float kh_cy     = body_cy - body_hy * 0.12f;
    const float kh_r      = std::max(0.65f, glyph_s * 0.082f);
    const float kh_stem_y = body_cy + body_hy * 0.44f;
    const float kh_stem_w = std::max(0.38f, glyph_s * 0.045f);

    // 4x4 stratified supersampling
    static constexpr float kPi = 3.14159265358979323846f;

    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;

            for (int sy = 0; sy < 4; ++sy) {
                const float py = static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f;
                for (int sx = 0; sx < 4; ++sx) {
                    const float px = static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f;

                    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;

                    // 1. Background pill & subtle border (only when locked or hovered)
                    if (bg_a > 0.0f || bdr_a > 0.0f) {
                        const float dp = sdf_rounded_box(px, py, cx, cy, pill_hx, pill_hy, pill_r);
                        if (dp <= 0.0f) {
                            blend_over_rgba(sr, sg, sb, sa, bg_r, bg_g, bg_b, bg_a);
                            if (bdr_a > 0.0f && dp >= -bdr_th) {
                                blend_over_rgba(sr, sg, sb, sa, bdr_r, bdr_g, bdr_b, bdr_a);
                            }
                        }
                    }

                    // 2. Padlock glyph SDF (solid closed padlock when locked; outline open padlock when unlocked)
                    bool inside_ico = false;
                    if (params.locked) {
                        const float d_body = sdf_rounded_box(px, py, cx, body_cy, body_hx, body_hy, body_r);
                        // Closed symmetrical shackle: upper arch + left & right vertical legs into body top
                        const float d_arch = sdf_upper_arch(px, py, cx, sh_top_cy, sh_rad, -kPi, 0.0f) - stroke_hw;
                        const float d_legL = sdf_segment(px, py, cx - sh_rad, sh_top_cy, cx - sh_rad, body_top + 0.5f) - stroke_hw;
                        const float d_legR = sdf_segment(px, py, cx + sh_rad, sh_top_cy, cx + sh_rad, body_top + 0.5f) - stroke_hw;
                        const float d_sh   = std::min({ d_arch, d_legL, d_legR });

                        // Punch subtle keyhole cutout inside body
                        const float d_kh_dot  = std::hypot(px - cx, py - kh_cy) - kh_r;
                        const float d_kh_stem = sdf_segment(px, py, cx, kh_cy, cx, kh_stem_y) - kh_stem_w;
                        const float d_kh      = std::min(d_kh_dot, d_kh_stem);

                        const bool in_body = (d_body <= 0.0f) && (d_kh > 0.0f);
                        const bool in_sh   = (d_sh <= 0.0f) && (d_body > 0.0f);
                        inside_ico = in_body || in_sh;
                    } else {
                        // Crisp thin outline body + lifted open shackle (right leg stops cleanly above body!)
                        const float d_body_raw = sdf_rounded_box(px, py, cx, body_cy, body_hx, body_hy, body_r);
                        const float d_body_out = std::fabs(d_body_raw + stroke_hw * 0.55f) - stroke_hw * 0.96f;

                        // Open shackle shifted slightly up so the open gap on the right reads unmistakably at 14px!
                        const float open_lift = glyph_s * 0.09f;
                        const float o_cy      = sh_top_cy - open_lift;
                        const float d_arch    = sdf_upper_arch(px, py, cx, o_cy, sh_rad, -kPi, -0.18f) - stroke_hw * 0.96f;
                        const float d_legL    = sdf_segment(px, py, cx - sh_rad, o_cy, cx - sh_rad, body_top + 0.4f) - stroke_hw * 0.96f;
                        const float d_sh      = std::min(d_arch, d_legL);

                        inside_ico = (d_body_out <= 0.0f) || (d_sh <= 0.0f && d_body_raw > 0.0f);
                    }

                    if (inside_ico) {
                        blend_over_rgba(sr, sg, sb, sa, ico_r, ico_g, ico_b, ico_a);
                    }

                    // Accumulate premultiplied sample
                    acc_r += sr * sa;
                    acc_g += sg * sa;
                    acc_b += sb * sa;
                    acc_a += sa;
                }
            }

            constexpr float kInv16 = 1.0f / 16.0f;
            const uint32_t out_a = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_a * kInv16 * 255.0f)), 0, 255));
            uint32_t out_r = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_r * kInv16 * 255.0f)), 0, 255));
            uint32_t out_g = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_g * kInv16 * 255.0f)), 0, 255));
            uint32_t out_b = static_cast<uint32_t>(std::clamp(static_cast<int>(std::lround(acc_b * kInv16 * 255.0f)), 0, 255));
            // Enforce valid premultiplied invariant (C <= A) for GdiAlphaBlend
            if (out_r > out_a) out_r = out_a;
            if (out_g > out_a) out_g = out_a;
            if (out_b > out_a) out_b = out_a;

            out_bgra[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)] =
                out_b | (out_g << 8) | (out_r << 16) | (out_a << 24);
        }
    }

    return true;
}

// ----------------------------------------------------------------------------
// SEH-Guarded CSP Struct Readers (Verified Against CSP 5.2.1.0 Live Memory)
// ----------------------------------------------------------------------------

// Reads CSP PWString (heap ptr @ +0x08, int32 len @ +0x18, inline SSO UTF-16 @ +0x20).
inline bool read_pwstring_seh(const uint8_t* pwstr, wchar_t* out_buf, size_t cap, size_t& out_len) noexcept {
    out_len = 0u;
    if (!pwstr || !out_buf || cap == 0u || reinterpret_cast<uintptr_t>(pwstr) < 0x10000ULL) {
        return false;
    }
    out_buf[0] = L'\0';
    __try {
        const int32_t len = *reinterpret_cast<const int32_t*>(pwstr + 0x18);
        if (len < 0 || len > 512) return false;
        if (len == 0) {
            out_len = 0u;
            return true;
        }
        const auto* heap_ptr = *reinterpret_cast<const wchar_t* const*>(pwstr + 0x08);
        const wchar_t* src = nullptr;
        if (heap_ptr && reinterpret_cast<uintptr_t>(heap_ptr) >= 0x10000ULL) {
            src = heap_ptr;
        } else {
            if (len > 16) return false;
            src = reinterpret_cast<const wchar_t*>(pwstr + 0x20);
        }
        const size_t n = std::min<size_t>(static_cast<size_t>(len), cap - 1u);
        std::memcpy(out_buf, src, n * sizeof(wchar_t));
        out_buf[n] = L'\0';
        out_len = n;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_buf[0] = L'\0';
        out_len = 0u;
        return false;
    }
}

// Windows Ink / stylus single-tap deduplication state for padlock clicks.
struct PadlockClickDedupState {
    uint64_t last_toggle_ms       = 0ULL;
    uint64_t last_pointer_down_ms = 0ULL;
    uint64_t last_pointer_up_ms   = 0ULL;
};

// Returns true if an icon-down message should toggle the lock state; suppresses Windows Ink
// synthesized WM_LBUTTONDOWN / WM_LBUTTONDBLCLK duplicates emitted alongside WM_POINTERDOWN
// as well as immediate (< 80 ms) hardware bounce, while preserving intentional mouse double-clicks.
inline bool should_toggle_on_icon_down(
    PadlockClickDedupState& st,
    UINT                    msg,
    uint64_t                now_ms,
    uintptr_t               extra_info
) noexcept {
    constexpr uintptr_t kPenSigMask = 0xFFFFFF00ULL;
    constexpr uintptr_t kPenSigVal  = 0xFF515700ULL; // MI_WP_SIGNATURE (pen/touch synthesized mouse)
    const bool is_pen_synth_mouse = ((extra_info & kPenSigMask) == kPenSigVal);

    if (msg == 0x0246u /*WM_POINTERDOWN*/) {
        if (st.last_toggle_ms != 0ULL && now_ms >= st.last_toggle_ms &&
            (now_ms - st.last_toggle_ms) < 80ULL) {
            st.last_pointer_down_ms = now_ms;
            return false;
        }
        st.last_pointer_down_ms = now_ms;
        st.last_toggle_ms       = now_ms;
        return true;
    }

    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
        if (st.last_pointer_down_ms != 0ULL && now_ms >= st.last_pointer_down_ms) {
            const uint64_t dt_pd = now_ms - st.last_pointer_down_ms;
            if (dt_pd < 350ULL || (is_pen_synth_mouse && dt_pd < 1000ULL)) {
                return false;
            }
        }
        if (st.last_pointer_up_ms != 0ULL && now_ms >= st.last_pointer_up_ms) {
            const uint64_t dt_pu = now_ms - st.last_pointer_up_ms;
            if (dt_pu < 250ULL || (is_pen_synth_mouse && dt_pu < 800ULL)) {
                return false;
            }
        }
        if (st.last_toggle_ms != 0ULL && now_ms >= st.last_toggle_ms &&
            (now_ms - st.last_toggle_ms) < 80ULL) {
            return false;
        }
        st.last_toggle_ms = now_ms;
        return true;
    }
    return false;
}

// Reads SubTool 16B UUID (+0x80) and display name (+0x90, localized fallback +0x118) from PWToolVariantData* ([vd + 0x30] -> node).
inline bool read_subtool_identity_from_vdata_seh(
    const void*     vd_ptr,
    SubToolUuidKey& out_uuid,
    std::wstring*   out_name = nullptr
) noexcept {
    out_uuid = SubToolUuidKey{};
    if (out_name) out_name->clear();
    if (!vd_ptr || reinterpret_cast<uintptr_t>(vd_ptr) < 0x10000ULL) return false;

    wchar_t name_buf[128]{};
    size_t  name_len = 0u;
    bool    ok       = false;

    __try {
        const auto* vd   = reinterpret_cast<const uint8_t*>(vd_ptr);
        const auto* node = *reinterpret_cast<const uint8_t* const*>(vd + 0x30);
        const auto* pn   = *reinterpret_cast<const uint8_t* const*>(vd + 0x38);
        if (!node || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) return false;
        if (pn && reinterpret_cast<uintptr_t>(pn) >= 0x10000ULL) {
            if (*reinterpret_cast<const int32_t*>(pn + 0x08) <= 0) return false;
        }
        out_uuid.lo = *reinterpret_cast<const uint64_t*>(node + 0x80);
        out_uuid.hi = *reinterpret_cast<const uint64_t*>(node + 0x88);
        ok = out_uuid.valid();
        if (ok && out_name) {
            if (!read_pwstring_seh(node + 0x90, name_buf, 128u, name_len) || name_len == 0u) {
                if (*reinterpret_cast<const int32_t*>(node + 0x110) != 0) {
                    read_pwstring_seh(node + 0x118, name_buf, 128u, name_len);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out_uuid = SubToolUuidKey{};
        return false;
    }

    if (ok && out_name && name_len > 0u) {
        out_name->assign(name_buf, name_len);
    }
    return ok;
}

// Searches PWToolVariantData's RB-tree ([vd + 0x08] head -> [+0x08] root, +0x19 _Isnil, +0x20 uint32 prop_id, +0x28 holder*).
inline const uint8_t* find_vdata_prop_holder_seh(const void* vd_ptr, uint32_t prop_id) noexcept {
    if (!vd_ptr || prop_id == 0u || reinterpret_cast<uintptr_t>(vd_ptr) < 0x10000ULL) return nullptr;
    __try {
        const auto* vd   = reinterpret_cast<const uint8_t*>(vd_ptr);
        const auto* head = *reinterpret_cast<const uint8_t* const*>(vd + 0x08);
        if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return nullptr;
        const auto* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
        int guard = 0;
        while (cur && cur != head && reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL && ++guard <= 256) {
            if (*(cur + 0x19) != 0) break;
            const uint32_t key = *reinterpret_cast<const uint32_t*>(cur + 0x20);
            if (prop_id == key) {
                const auto* holder = *reinterpret_cast<const uint8_t* const*>(cur + 0x28);
                return (holder && reinterpret_cast<uintptr_t>(holder) >= 0x10000ULL) ? holder : nullptr;
            }
            cur = *reinterpret_cast<const uint8_t* const*>(cur + (prop_id < key ? 0x00 : 0x10));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// Reads SLength { double val @ +0x08; int32_t unit @ +0x10 } from PWToolVariantData for any brush size prop ID.
inline bool read_brush_size_from_vdata_seh(
    const void* vd_ptr,
    double&     out_size,
    int32_t&    out_unit,
    int32_t*    out_prop_id = nullptr
) noexcept {
    out_size = 0.0;
    out_unit = 0;
    if (out_prop_id) *out_prop_id = 0;
    if (!vd_ptr) return false;

    static constexpr int32_t kIds[3] = {
        kPropIdBrushSize, kPropIdVectorBrushSize, kPropIdLiquifyBrushSize
    };
    for (int32_t pid : kIds) {
        const uint8_t* holder = find_vdata_prop_holder_seh(vd_ptr, static_cast<uint32_t>(pid));
        if (!holder) continue;
        __try {
            const double  v = *reinterpret_cast<const double*>(holder + 0x08);
            const int32_t u = *reinterpret_cast<const int32_t*>(holder + 0x10);
            if (std::isfinite(v) && v > 0.0 && v <= 100000.0 && u >= 0 && u <= 16) {
                out_size = v;
                out_unit = u;
                if (out_prop_id) *out_prop_id = pid;
                return true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return false;
}

// BST lookup inside MSVC std::map<int, boost::shared_ptr<PWView>> (head @ +0x00, size @ +0x08;
// node: _Left @ +0x00, _Right @ +0x10, _Isnil @ +0x19, int32 key @ +0x20, void* px @ +0x28, ctrl @ +0x30).
inline void* find_view_in_int_view_map_seh(const uint8_t* map_ptr, int32_t target_prop_id) noexcept {
    if (!map_ptr || reinterpret_cast<uintptr_t>(map_ptr) < 0x10000ULL) return nullptr;
    __try {
        const auto*    head = *reinterpret_cast<const uint8_t* const*>(map_ptr + 0x00);
        const uint64_t sz   = *reinterpret_cast<const uint64_t*>(map_ptr + 0x08);
        if (!head || sz == 0ULL || sz > 2048ULL || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) {
            return nullptr;
        }
        const auto* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
        int guard = 0;
        while (cur && cur != head && reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL && ++guard <= 256) {
            if (*(cur + 0x19) != 0) break;
            const int32_t key = *reinterpret_cast<const int32_t*>(cur + 0x20);
            if (target_prop_id == key) {
                void*       vpx   = *reinterpret_cast<void* const*>(cur + 0x28);
                const auto* vctrl = *reinterpret_cast<const uint8_t* const*>(cur + 0x30);
                if (vpx && reinterpret_cast<uintptr_t>(vpx) >= 0x10000ULL) {
                    if (!vctrl || (reinterpret_cast<uintptr_t>(vctrl) >= 0x10000ULL &&
                                   *reinterpret_cast<const int32_t*>(vctrl + 0x08) > 0)) {
                        return vpx;
                    }
                }
                return nullptr;
            }
            cur = *reinterpret_cast<const uint8_t* const*>(cur + (target_prop_id < key ? 0x00 : 0x10));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// Walks PWView parent weak_ptr chain ([view + 0x28/+0x30]) up to max_hops to verify ownership under inner_view.
inline bool view_is_descendant_of_seh(const void* view, const void* expected_ancestor, int max_hops = 4) noexcept {
    if (!view || !expected_ancestor) return false;
    __try {
        const auto* cur = reinterpret_cast<const uint8_t*>(view);
        for (int hop = 0; hop < max_hops && cur; ++hop) {
            const auto* ppx   = *reinterpret_cast<const uint8_t* const*>(cur + 0x28);
            const auto* pctrl = *reinterpret_cast<const uint8_t* const*>(cur + 0x30);
            if (!ppx || reinterpret_cast<uintptr_t>(ppx) < 0x10000ULL) return false;
            if (pctrl && reinterpret_cast<uintptr_t>(pctrl) >= 0x10000ULL) {
                if (*reinterpret_cast<const int32_t*>(pctrl + 0x08) <= 0) return false;
            }
            if (ppx == expected_ancestor) return true;
            cur = ppx;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// Scans URToolOptionInnerView's PWVault ([inner + 0x1B0], RB-tree head @ +0x10, count @ +0x18)
// for ALL boost::any holders matching PropViewMapHolder vtable (double-buffered maps), looks up
// Brush Size prop IDs {0x03E8, 0x1914, 0x2080}, and returns the live attached PWToolOptionControl*.
inline void* find_active_brush_size_row_in_vault_seh(
    const void* inner_view,
    uint64_t    vtbl_prop_view_map_holder,
    int32_t&    out_prop_id
) noexcept {
    out_prop_id = 0;
    if (!inner_view || !vtbl_prop_view_map_holder ||
        reinterpret_cast<uintptr_t>(inner_view) < 0x10000ULL) {
        return nullptr;
    }

    static constexpr int32_t kIds[3] = {
        kPropIdBrushSize, kPropIdVectorBrushSize, kPropIdLiquifyBrushSize
    };

    __try {
        const auto* iv    = reinterpret_cast<const uint8_t*>(inner_view);
        const auto* vault = *reinterpret_cast<const uint8_t* const*>(iv + 0x1B0);
        if (!vault || reinterpret_cast<uintptr_t>(vault) < 0x10000ULL) return nullptr;
        const auto*    head  = *reinterpret_cast<const uint8_t* const*>(vault + 0x10);
        const uint64_t count = *reinterpret_cast<const uint64_t*>(vault + 0x18);
        if (!head || count == 0ULL || count > 1024ULL || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) {
            return nullptr;
        }
        const auto* root = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
        if (!root || root == head || reinterpret_cast<uintptr_t>(root) < 0x10000ULL) return nullptr;

        // Iterative DFS with bounded fixed stack (zero heap allocations on hot paint path!)
        const uint8_t* stack[64]{};
        int sp = 0;
        stack[sp++] = root;
        int visited = 0;

        while (sp > 0 && visited < 512) {
            const uint8_t* node = stack[--sp];
            if (!node || node == head || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) continue;
            if (*(node + 0x19) != 0) continue;
            ++visited;

            const auto* left  = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
            const auto* right = *reinterpret_cast<const uint8_t* const*>(node + 0x10);
            if (right && right != head && sp < 64) stack[sp++] = right;
            if (left  && left  != head && sp < 64) stack[sp++] = left;

            const auto* holder = *reinterpret_cast<const uint8_t* const*>(node + 0x28);
            if (!holder || reinterpret_cast<uintptr_t>(holder) < 0x10000ULL) continue;
            if (*reinterpret_cast<const uint64_t*>(holder) != vtbl_prop_view_map_holder) continue;

            const auto* map_ptr  = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
            const auto* map_ctrl = *reinterpret_cast<const uint8_t* const*>(holder + 0x10);
            if (!map_ptr || reinterpret_cast<uintptr_t>(map_ptr) < 0x10000ULL) continue;
            if (map_ctrl && reinterpret_cast<uintptr_t>(map_ctrl) >= 0x10000ULL &&
                *reinterpret_cast<const int32_t*>(map_ctrl + 0x08) <= 0) {
                continue;
            }

            for (int32_t pid : kIds) {
                void* ctrl = find_view_in_int_view_map_seh(map_ptr, pid);
                if (!ctrl) continue;
                const auto* cb = reinterpret_cast<const uint8_t*>(ctrl);
                // Active double-buffer check: attached under inner_view & visible!
                if (*reinterpret_cast<const int32_t*>(cb + 0xCC) == 0) continue;
                if (*reinterpret_cast<const int32_t*>(cb + 0x4C) != 0) continue;
                if (!view_is_descendant_of_seh(ctrl, inner_view, 4)) continue;
                out_prop_id = pid;
                return ctrl;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return nullptr;
}

// Collects all Brush Size PWToolOptionControl rows across URToolOptionInnerView's double-buffered PWVault
// so Stock Mode / teardown cleanly restores every cached row (even inactive buffers) back to stock width.
inline size_t collect_all_brush_size_rows_in_vault_seh(
    const void* inner_view,
    uint64_t    vtbl_prop_view_map_holder,
    void**      out_rows,
    size_t      max_rows
) noexcept {
    size_t out_n = 0u;
    if (!inner_view || !vtbl_prop_view_map_holder || !out_rows || max_rows == 0u ||
        reinterpret_cast<uintptr_t>(inner_view) < 0x10000ULL) {
        return 0u;
    }

    static constexpr int32_t kIds[3] = {
        kPropIdBrushSize, kPropIdVectorBrushSize, kPropIdLiquifyBrushSize
    };

    __try {
        const auto* iv    = reinterpret_cast<const uint8_t*>(inner_view);
        const auto* vault = *reinterpret_cast<const uint8_t* const*>(iv + 0x1B0);
        if (!vault || reinterpret_cast<uintptr_t>(vault) < 0x10000ULL) return 0u;
        const auto*    head  = *reinterpret_cast<const uint8_t* const*>(vault + 0x10);
        const uint64_t count = *reinterpret_cast<const uint64_t*>(vault + 0x18);
        if (!head || count == 0ULL || count > 1024ULL || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) {
            return 0u;
        }
        const auto* root = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
        if (!root || root == head || reinterpret_cast<uintptr_t>(root) < 0x10000ULL) return 0u;

        const uint8_t* stack[64]{};
        int sp = 0;
        stack[sp++] = root;
        int visited = 0;

        while (sp > 0 && visited < 512 && out_n < max_rows) {
            const uint8_t* node = stack[--sp];
            if (!node || node == head || reinterpret_cast<uintptr_t>(node) < 0x10000ULL) continue;
            if (*(node + 0x19) != 0) continue;
            ++visited;

            const auto* left  = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
            const auto* right = *reinterpret_cast<const uint8_t* const*>(node + 0x10);
            if (right && right != head && sp < 64) stack[sp++] = right;
            if (left  && left  != head && sp < 64) stack[sp++] = left;

            const auto* holder = *reinterpret_cast<const uint8_t* const*>(node + 0x28);
            if (!holder || reinterpret_cast<uintptr_t>(holder) < 0x10000ULL) continue;
            if (*reinterpret_cast<const uint64_t*>(holder) != vtbl_prop_view_map_holder) continue;

            const auto* map_ptr  = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
            const auto* map_ctrl = *reinterpret_cast<const uint8_t* const*>(holder + 0x10);
            if (!map_ptr || reinterpret_cast<uintptr_t>(map_ptr) < 0x10000ULL) continue;
            if (map_ctrl && reinterpret_cast<uintptr_t>(map_ctrl) >= 0x10000ULL &&
                *reinterpret_cast<const int32_t*>(map_ctrl + 0x08) <= 0) {
                continue;
            }

            for (int32_t pid : kIds) {
                void* ctrl = find_view_in_int_view_map_seh(map_ptr, pid);
                if (!ctrl) continue;
                const auto* cb = reinterpret_cast<const uint8_t*>(ctrl);
                if ((*reinterpret_cast<const uint32_t*>(cb + 0x244) & 0x400u) != 0u) continue;
                bool dup = false;
                for (size_t j = 0u; j < out_n; ++j) {
                    if (out_rows[j] == ctrl) { dup = true; break; }
                }
                if (!dup && out_n < max_rows) {
                    out_rows[out_n++] = ctrl;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return out_n;
}

} // namespace brush_lock_util

// ============================================================================
// PART 2: Live CSP Hook Signatures & Per-Tool Brush Size Lock Engine
// ============================================================================

using SetParamSLengthFn       = void(__fastcall*)(void* tm, int32_t prop_id, int32_t shift_flag, const void* slength_ptr);
using SetParamSLengthOnVDataFn= void(__fastcall*)(void* tm, int32_t prop_id, BoostSharedPtr* vd_byval, const void* slength_ptr);
using BrushSizeChangeDragFn   = void(__fastcall*)(void* self, void* ctx, int32_t* out_done);
using NotifyVariantPropFn     = void(__fastcall*)(void* tm, int32_t prop_id, BoostSharedPtr* vd_byval);
using ToolOptCtrlDoLayoutFn   = void(__fastcall*)(void* self);

class BrushSizeLockEngine {
public:
    // CRITICAL x64 ABI: PWToolManager::GetMainToolMgr (0x142B11380) returns boost::shared_ptr<PWToolManager>
    // BY VALUE via hidden sret pointer in RCX (writes {ptr, ctrl} to *out_tm_sp and returns out_tm_sp).
    using GetMainToolMgrFn  = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_tm_sp);
    using GetActiveVDataFn  = BoostSharedPtr*(__fastcall*)(void* tm, BoostSharedPtr* out_vd, int32_t shift_flag);
    using Void1Fn           = void(__fastcall*)(void*);
    using PWStrCtorFn       = void*(__fastcall*)(void* pwstr, const char* ascii);
    using DockFindEntryFn   = void**(__fastcall*)(void* dock_mgr, void* out_iter, const void* key_pwstr);
    using PWViewIsVisFn     = int32_t(__fastcall*)(void* view);
    using PWViewGetRootFn   = BoostSharedPtr*(__fastcall*)(void* view, BoostSharedPtr* out_root);
    using PWViewLocRectFn   = void(__fastcall*)(void* view, int32_t out_rc[4]);
    using PWViewConvWinFn   = void(__fastcall*)(void* view, int32_t out_rc[4], const int32_t in_rc[4]);
    using PWViewSetRectFn   = void(__fastcall*)(void* view, const int32_t in_rc[4]);
    using GdiAlphaBlendFn   = BOOL(WINAPI*)(HDC, int, int, int, int, HDC, int, int, int, int, BLENDFUNCTION);
    using RawSetClassLongFn = ULONG_PTR(WINAPI*)(HWND, int, LONG_PTR);
    using GetDpiForWinFn    = UINT(WINAPI*)(HWND);

    struct StatsSnapshot {
        uint64_t blocked_resizes      = 0;
        uint64_t blocked_drags        = 0;
        uint64_t blocked_slider_input = 0;
        uint64_t toggles              = 0;
        uint64_t icon_paints          = 0;
        uint32_t locked_tools_count   = 0;
        bool     active_tool_locked   = false;
        bool     icon_visible         = false;
    };

    void init(uint8_t* exe_base) noexcept {
        shutting_down_.store(false, std::memory_order_release);
        exe_base_ = exe_base;
        if (!exe_base_) {
            // Headless / test isolation: never read or write live data_dir() unless explicitly overridden.
            state_ini_override_.clear();
            fn_get_main_tm_    = nullptr;
            fn_get_active_vd_  = nullptr;
            fn_notify_prop_    = nullptr;
            fn_sp_dtor_        = nullptr;
            fn_orig_do_layout_ = nullptr;
            adjusted_expandable_row_.store(false, std::memory_order_relaxed);
            last_row_rc_       = RECT{};
        }
        cur_hand_ = LoadCursorW(nullptr, MAKEINTRESOURCEW(32649) /* IDC_HAND */);
        if (HMODULE gdi = GetModuleHandleW(L"gdi32.dll")) {
            fn_alpha_blend_ = reinterpret_cast<GdiAlphaBlendFn>(GetProcAddress(gdi, "GdiAlphaBlend"));
        }
        if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
            fn_get_dpi_for_win_ = reinterpret_cast<GetDpiForWinFn>(GetProcAddress(u32, "GetDpiForWindow"));
        }
        if (exe_base_) {
            rebind_symbols();
            load_locks_from_ini();
            refresh_active_tool_state();
        }
    }

    void rebind_symbols() noexcept {
        fn_get_main_tm_    = g_sym_table.helper_fn<GetMainToolMgrFn>("PWToolManager::GetMainToolMgr");
        fn_get_active_vd_  = g_sym_table.helper_fn<GetActiveVDataFn>("PWToolManager::GetActiveVData");
        fn_notify_prop_    = g_sym_table.helper_fn<NotifyVariantPropFn>("PWToolManager::NotifyVariantPropChanged");
        fn_sp_dtor_        = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
        fn_pwstr_ctor_     = g_sym_table.helper_fn<PWStrCtorFn>("PWString::CtorAscii");
        fn_pwstr_dtor_     = g_sym_table.helper_fn<Void1Fn>("PWString::Dtor");
        fn_dock_find_      = g_sym_table.helper_fn<DockFindEntryFn>("DockWindowManager::FindEntry");
        fn_view_is_vis_    = g_sym_table.helper_fn<PWViewIsVisFn>("PWView::IsTreeVisible");
        fn_view_get_root_  = g_sym_table.helper_fn<PWViewGetRootFn>("PWView::GetRootView");
        fn_view_loc_rect_  = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
        fn_view_conv_win_  = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");

        // Zero-migration runtime MSVC x64 RTTI vtable resolution (works across future CSP updates!).
        if (exe_base_) {
            g_sym_table.resolve_runtime_rtti_vtables({
                { "URToolOptionView",      ".?AVURToolOptionView@Urza@Planeswalker@@" },
                { "URToolOptionInnerView", ".?AVURToolOptionInnerView@Urza@Planeswalker@@" },
                { "PWToolOptionControl",   ".?AVPWToolOptionControl@Planeswalker@@" },
                { "PWSliderSet",           ".?AVPWSliderSet@Planeswalker@@" },
                { "PWStaticText",          ".?AVPWStaticText@Planeswalker@@" },
                { "PWPushButton",          ".?AVPWPushButton@Planeswalker@@" },
                { "PWDisclosure",          ".?AVPWDisclosure@Planeswalker@@" },
                { "PWPropViewMapHolder",   ".?AV?$holder@V?$shared_ptr@V?$map@HV?$shared_ptr@VPWView@Planeswalker@@@boost@@U?$less@H@std@@V?$allocator@U?$pair@$$CBHV?$shared_ptr@VPWView@Planeswalker@@@boost@@@std@@@4@@std@@@boost@@@any@boost@@" },
            });
        }

        vtbl_tool_opt_view_  = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("URToolOptionView"));
        vtbl_tool_opt_inner_ = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("URToolOptionInnerView"));
        vtbl_tool_opt_ctrl_  = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWToolOptionControl"));
        vtbl_slider_set_     = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWSliderSet"));
        vtbl_static_text_    = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWStaticText"));
        vtbl_push_button_    = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWPushButton"));
        vtbl_disclosure_     = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWDisclosure"));
        vtbl_prop_map_holder_= reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWPropViewMapHolder"));
    }

    void bind_do_layout_trampoline(ToolOptCtrlDoLayoutFn fn) noexcept {
        fn_orig_do_layout_ = fn;
    }

    // Test-only vtable bindings so unit tests can directly exercise on_tool_opt_ctrl_do_layout,
    // PWSliderSet::SetRect (vtbl[8]), Sub Tool Detail exclusion, and Stock Mode restore.
    void bind_layout_vtables_for_test(
        uint64_t vtbl_tool_opt_inner,
        uint64_t vtbl_slider_set,
        uint64_t vtbl_push_button,
        uint64_t vtbl_disclosure,
        uint64_t vtbl_prop_map_holder
    ) noexcept {
        vtbl_tool_opt_inner_  = vtbl_tool_opt_inner;
        vtbl_slider_set_      = vtbl_slider_set;
        vtbl_push_button_     = vtbl_push_button;
        vtbl_disclosure_      = vtbl_disclosure;
        vtbl_prop_map_holder_ = vtbl_prop_map_holder;
    }

    bool was_expandable_row_adjusted_for_test() const noexcept {
        return adjusted_expandable_row_.load(std::memory_order_acquire);
    }

    void bind_raw_set_class_long_ptr(RawSetClassLongFn fn) noexcept {
        fn_raw_set_class_long_ = fn;
    }

    // Test-only hooks so unit tests can directly exercise the real x64 sret GetMainToolMgr ABI,
    // GetActiveVData, SharedPtr::Dtor, and %TEMP%-isolated INI persistence without touching live state.
    void bind_tool_apis_for_test(
        GetMainToolMgrFn fn_get_main_tm,
        GetActiveVDataFn fn_get_active_vd,
        Void1Fn          fn_sp_dtor
    ) noexcept {
        fn_get_main_tm_   = fn_get_main_tm;
        fn_get_active_vd_ = fn_get_active_vd;
        fn_sp_dtor_       = fn_sp_dtor;
    }

    void set_state_ini_path_for_test(const std::wstring& path) {
        state_ini_override_ = path;
    }

    void reload_locks_for_test() noexcept {
        store_.clear_all();
        load_locks_from_ini();
        refresh_active_tool_state();
    }

    void refresh_active_tool_state_for_test() noexcept {
        refresh_active_tool_state();
    }

    // Queried by BOTH iat_SetClassLongPtrW(GCLP_HCURSOR) and iat_SetCursor so CSP never resets
    // IDC_HAND while hovering the padlock (including first-frame WM_SETCURSOR before WM_MOUSEMOVE!).
    HCURSOR desired_cursor_for_hwnd(HWND hwnd, const POINT* opt_spt = nullptr) const noexcept {
        if (!layout_valid_.load(std::memory_order_acquire)) return nullptr;
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host || (hwnd && hwnd != host && !IsChild(host, hwnd))) return nullptr;
        POINT spt{};
        if (opt_spt) spt = *opt_spt;
        else if (!GetCursorPos(&spt)) return nullptr;
        if (screen_palette_valid_.load(std::memory_order_acquire) && !is_screen_pt_near_palette(spt, 24)) {
            return nullptr;
        }
        if (is_cursor_on_host(host, spt)) {
            POINT cpt = spt;
            if (ScreenToClient(host, &cpt) && brush_lock_util::hit_test_icon(layout_, cpt)) {
                return cur_hand_;
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------------------
    // Hook 1: PWToolManager::SetParamSLength (0x04A8190)
    // Covers Tool Property & Sub Tool Detail sliders/edits, Ctrl+Alt+Drag,
    // '[' / ']' shortcuts, Brush Size preset palette, wheel/dial/expression.
    // ------------------------------------------------------------------------
    void on_set_param_slength(
        SetParamSLengthFn   orig_fn,
        NotifyVariantPropFn orig_notify,
        void*               tm,
        int32_t             prop_id,
        int32_t             shift_flag,
        const void*         slength_ptr,
        bool                enabled
    ) noexcept {
        if (!orig_fn) return;
        if (!enabled ||
            !brush_lock_util::is_brush_size_prop_id(prop_id) ||
            t_bypass_depth_ > 0 ||
            store_.locked_count() == 0u) {
            orig_fn(tm, prop_id, shift_flag, slength_ptr);
            return;
        }

        BoostSharedPtr owned_vd{};
        const void* vd_ptr = resolve_target_vdata(tm, shift_flag, owned_vd);
        brush_lock_util::SubToolUuidKey uuid{};
        bool have_uuid = vd_ptr &&
            brush_lock_util::read_subtool_identity_from_vdata_seh(vd_ptr, uuid, nullptr);
        if (!have_uuid && tm && vd_ptr && is_common_vdata_seh(tm, vd_ptr)) {
            if (const void* cur_vd = read_cur_vdata_nonowning_seh(tm)) {
                have_uuid = brush_lock_util::read_subtool_identity_from_vdata_seh(cur_vd, uuid, nullptr);
            }
        }
        if (have_uuid &&
            brush_lock_util::should_block_size_mutation(true, false, prop_id, uuid, store_)) {
            stat_blocked_resizes_.fetch_add(1ULL, std::memory_order_relaxed);
            trigger_blocked_pulse();

            // Re-sync UI sliders & preset selection back to the locked value (never mutating size!).
            NotifyVariantPropFn notify_fn = orig_notify ? orig_notify : fn_notify_prop_;
            if (notify_fn && owned_vd.ptr && owned_vd.ctrl && !t_in_lock_notify_) {
                t_in_lock_notify_ = true;
                __try {
                    // NotifyVariantPropChanged takes vd_byval BY VALUE and destroys owned_vd!
                    notify_fn(tm, prop_id, &owned_vd);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
                t_in_lock_notify_ = false;
                owned_vd = BoostSharedPtr{};
            } else {
                release_sp_seh(owned_vd);
            }
            return;
        }

        release_sp_seh(owned_vd);
        orig_fn(tm, prop_id, shift_flag, slength_ptr);
    }

    // ------------------------------------------------------------------------
    // Hook 2: PWToolManager::SetParamSLengthOnVData (0x04A83B0)
    // CRITICAL x64 ABI: vd_byval (r8) is passed BY VALUE — callee owns & destroys it!
    // ------------------------------------------------------------------------
    void on_set_param_slength_on_vdata(
        SetParamSLengthOnVDataFn orig_fn,
        NotifyVariantPropFn      orig_notify,
        void*                    tm,
        int32_t                  prop_id,
        BoostSharedPtr*          vd_byval,
        const void*              slength_ptr,
        bool                     enabled
    ) noexcept {
        if (!orig_fn) return;
        if (!enabled ||
            !vd_byval ||
            !brush_lock_util::is_brush_size_prop_id(prop_id) ||
            t_bypass_depth_ > 0 ||
            store_.locked_count() == 0u) {
            orig_fn(tm, prop_id, vd_byval, slength_ptr);
            return;
        }

        brush_lock_util::SubToolUuidKey uuid{};
        bool have_uuid = vd_byval->ptr &&
            brush_lock_util::read_subtool_identity_from_vdata_seh(vd_byval->ptr, uuid, nullptr);
        // If CSP targets the shared common variant ([vm + 0xB0], which has no subtool node at +0x30),
        // check the active subtool's lock state so common-brush-size tools cannot bypass the lock.
        if (!have_uuid && tm && vd_byval->ptr && is_common_vdata_seh(tm, vd_byval->ptr)) {
            BoostSharedPtr active_vd{};
            if (const void* avd = resolve_target_vdata(tm, 0, active_vd)) {
                have_uuid = brush_lock_util::read_subtool_identity_from_vdata_seh(avd, uuid, nullptr);
            }
            release_sp_seh(active_vd);
        }
        if (have_uuid &&
            brush_lock_util::should_block_size_mutation(true, false, prop_id, uuid, store_)) {
            NotifyVariantPropFn notify_fn = orig_notify ? orig_notify : fn_notify_prop_;
            // Safety invariant: vd_byval is passed BY VALUE; never swallow unless we can destroy it cleanly!
            if (!notify_fn && !fn_sp_dtor_) {
                orig_fn(tm, prop_id, vd_byval, slength_ptr);
                return;
            }
            stat_blocked_resizes_.fetch_add(1ULL, std::memory_order_relaxed);
            trigger_blocked_pulse();

            if (notify_fn && !t_in_lock_notify_) {
                t_in_lock_notify_ = true;
                __try {
                    // Forwarding vd_byval both snaps UI sliders back AND destroys vd_byval!
                    notify_fn(tm, prop_id, vd_byval);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
                t_in_lock_notify_ = false;
            } else {
                release_sp_seh(*vd_byval);
            }
            return;
        }

        orig_fn(tm, prop_id, vd_byval, slength_ptr);
    }

    // ------------------------------------------------------------------------
    // Hook 3: PWBrushSizeChange::MouseDrag (0x30F3CE0)
    // Suppresses Ctrl+Alt+Drag resizing AND the misleading expanding/shrinking
    // red preview circle while the active tool is locked.
    // ------------------------------------------------------------------------
    void on_brush_size_change_drag(
        BrushSizeChangeDragFn orig_fn,
        void*                 self,
        void*                 ctx,
        int32_t*              out_done,
        bool                  enabled
    ) noexcept {
        if (!orig_fn) return;
        if (!enabled || !self || !ctx || t_bypass_depth_ > 0 || store_.locked_count() == 0u) {
            orig_fn(self, ctx, out_done);
            return;
        }

        int32_t prop_id = 0;
        void*   tm      = nullptr;
        if (read_drag_context_seh(self, ctx, prop_id, tm) &&
            brush_lock_util::is_brush_size_prop_id(prop_id) && tm) {
            BoostSharedPtr owned_vd{};
            // PWBrushSizeChange::MouseDrag passes shift_flag = 1 to SetParamSLength
            const void* vd_ptr = resolve_target_vdata(tm, 1, owned_vd);
            brush_lock_util::SubToolUuidKey uuid{};
            bool have_uuid = vd_ptr &&
                brush_lock_util::read_subtool_identity_from_vdata_seh(vd_ptr, uuid, nullptr);
            if (!have_uuid && tm) {
                BoostSharedPtr alt_vd{};
                if (const void* avd = resolve_target_vdata(tm, 0, alt_vd)) {
                    have_uuid = brush_lock_util::read_subtool_identity_from_vdata_seh(avd, uuid, nullptr);
                }
                release_sp_seh(alt_vd);
            }
            const bool blocked = have_uuid &&
                brush_lock_util::should_block_size_mutation(true, false, prop_id, uuid, store_);
            release_sp_seh(owned_vd);
            if (blocked) {
                stat_blocked_drags_.fetch_add(1ULL, std::memory_order_relaxed);
                trigger_blocked_pulse();
                return;
            }
        }

        orig_fn(self, ctx, out_done);
    }

    // ------------------------------------------------------------------------
    // Hook 4: PWToolOptionControl::DoLayout (0x2E60CA0)
    // Reserves a clean right-of-slider padlock slot on expandable Tool Property
    // Brush Size rows (flags244 & 0x100, excluding Sub Tool Detail flags244 & 0x400).
    // ------------------------------------------------------------------------
    void on_tool_opt_ctrl_do_layout(
        ToolOptCtrlDoLayoutFn orig_fn,
        void*                 self,
        bool                  enabled
    ) noexcept {
        if (!orig_fn) return;
        orig_fn(self);
        if (!enabled || shutting_down_.load(std::memory_order_acquire) ||
            t_in_layout_adjust_ || !self || reinterpret_cast<uintptr_t>(self) < 0x10000ULL) {
            return;
        }
        if (is_expandable_tool_prop_brush_size_row_seh(self)) {
            int32_t dpi = 96;
            HWND host = host_hwnd_.load(std::memory_order_acquire);
            if (host && IsWindow(host) && fn_get_dpi_for_win_) {
                const UINT d = fn_get_dpi_for_win_(host);
                if (d >= 72u && d <= 384u) dpi = static_cast<int32_t>(d);
            }
            if (apply_expandable_slider_slot_seh(self, dpi)) {
                adjusted_expandable_row_.store(true, std::memory_order_release);
                last_geom_scan_ms_ = 0ULL;
            }
        }
    }

    // ------------------------------------------------------------------------
    // Tool Switch & Tool Property Rebuild Notifications
    // ------------------------------------------------------------------------
    void on_subtool_selected(bool enabled = true) noexcept {
        hide_tooltip();
        refresh_active_tool_state();
        if (enabled && !shutting_down_.load(std::memory_order_acquire)) {
            sync_expandable_row_slot_ui_thread(true);
        } else if (adjusted_expandable_row_.load(std::memory_order_acquire)) {
            restore_expandable_row_slot_ui_thread();
        }
        last_geom_scan_ms_ = 0ULL;
        invalidate_row_or_icon_rect();
    }

    void on_tool_prop_rebuilt(bool enabled = true) noexcept {
        hide_tooltip();
        last_geom_scan_ms_ = 0ULL;
        palette_rect_valid_.store(false, std::memory_order_release);
        screen_palette_valid_.store(false, std::memory_order_release);
        if (enabled && !shutting_down_.load(std::memory_order_acquire)) {
            sync_expandable_row_slot_ui_thread(true);
            refresh_live_geometry(true);
            invalidate_row_or_icon_rect();
        } else if (adjusted_expandable_row_.load(std::memory_order_acquire)) {
            restore_expandable_row_slot_ui_thread();
        }
    }

    void invalidate_screen_rect() noexcept {
        palette_rect_valid_.store(false, std::memory_order_release);
        screen_palette_valid_.store(false, std::memory_order_release);
        last_geom_scan_ms_ = 0ULL;
    }

    void on_settings_changed(bool active) noexcept {
        if (!active) {
            clear_hover_and_tooltip();
            icon_click_consumed_ = false;
            click_dedup_ = {};
            pulse_start_ms_.store(0ULL, std::memory_order_relaxed);

            const HWND host = host_hwnd_.load(std::memory_order_acquire);
            RECT inv_rc = brush_lock_util::rect_non_empty(last_row_rc_) ? last_row_rc_ : layout_.icon_rc;
            const bool had_icon = layout_valid_.exchange(false, std::memory_order_acq_rel);
            const bool restored = restore_expandable_row_slot_ui_thread();
            palette_rect_valid_.store(false, std::memory_order_release);
            screen_palette_valid_.store(false, std::memory_order_release);
            last_row_rc_ = RECT{};

            if ((had_icon || restored) && host && IsWindow(host) && brush_lock_util::rect_non_empty(inv_rc)) {
                InflateRect(&inv_rc, 6, 6);
                RedrawWindow(host, &inv_rc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            }
            return;
        }

        palette_rect_valid_.store(false, std::memory_order_release);
        screen_palette_valid_.store(false, std::memory_order_release);
        last_geom_scan_ms_ = 0ULL;
        sync_expandable_row_slot_ui_thread(true);
        refresh_live_geometry(true);
        const HWND host = host_hwnd_.load(std::memory_order_acquire);
        RECT inv_rc = brush_lock_util::rect_non_empty(last_row_rc_) ? last_row_rc_ : layout_.icon_rc;
        if (layout_valid_.load(std::memory_order_acquire) && host && IsWindow(host) &&
            brush_lock_util::rect_non_empty(inv_rc)) {
            InflateRect(&inv_rc, 4, 4);
            RedrawWindow(host, &inv_rc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }
    }

    bool has_visible_overlay_state() const noexcept {
        return layout_valid_.load(std::memory_order_acquire) ||
               icon_hovered_.load(std::memory_order_acquire) ||
               tooltip_visible_;
    }

    // ------------------------------------------------------------------------
    // Public API (for Hotkey, Icon Click, and CSP Turbo Panel Controls)
    // ------------------------------------------------------------------------
    bool toggle_active_tool_lock(bool sounds_enabled) noexcept {
        brush_lock_util::SubToolUuidKey uuid{};
        std::wstring name;
        double sz = 0.0;
        int32_t unit = 0;
        if (!query_active_tool_info(uuid, name, sz, unit) || !uuid.valid()) {
            return false;
        }
        const bool now_locked = store_.toggle(uuid, sz, unit, name);
        active_uuid_lo_.store(uuid.lo, std::memory_order_relaxed);
        active_uuid_hi_.store(uuid.hi, std::memory_order_relaxed);
        active_locked_.store(now_locked, std::memory_order_release);
        active_brush_size_.store(sz, std::memory_order_relaxed);
        active_brush_unit_.store(unit, std::memory_order_relaxed);
        pulse_start_ms_.store(0ULL, std::memory_order_relaxed);
        stat_toggles_.fetch_add(1ULL, std::memory_order_relaxed);

        save_locks_to_ini();
        hide_tooltip();
        invalidate_icon_rect();

        if (sounds_enabled) {
            play_turbo_sound_async(now_locked ? TurboSoundId::TempLoopOn : TurboSoundId::TempLoopOff);
        }
        return now_locked;
    }

    size_t unlock_all() noexcept {
        const size_t n = store_.clear_all();
        active_locked_.store(false, std::memory_order_release);
        pulse_start_ms_.store(0ULL, std::memory_order_relaxed);
        if (n > 0u) {
            save_locks_to_ini();
            hide_tooltip();
            invalidate_icon_rect();
        }
        return n;
    }

    bool is_active_tool_locked() const noexcept {
        return active_locked_.load(std::memory_order_acquire);
    }

    void get_status_text(wchar_t* out_buf, size_t cap) const noexcept {
        if (!out_buf || cap == 0u) return;
        const size_t n = store_.locked_count();
        const bool cur = active_locked_.load(std::memory_order_acquire);
        if (n == 0u) {
            wcsncpy_s(out_buf, cap, L"No tools locked (click the lock icon beside Brush Size)", _TRUNCATE);
        } else if (cur) {
            const std::wstring sz = brush_lock_util::format_brush_size_label(
                active_brush_size_.load(std::memory_order_relaxed),
                active_brush_unit_.load(std::memory_order_relaxed));
            if (!sz.empty()) {
                std::swprintf(out_buf, cap, L"Current tool LOCKED (%ls) \u00B7 %zu tool%ls locked",
                              sz.c_str(), n, (n == 1u ? L"" : L"s"));
            } else {
                std::swprintf(out_buf, cap, L"Current tool LOCKED \u00B7 %zu tool%ls locked",
                              n, (n == 1u ? L"" : L"s"));
            }
        } else {
            std::swprintf(out_buf, cap, L"Current tool unlocked \u00B7 %zu other tool%ls locked",
                          n, (n == 1u ? L"" : L"s"));
        }
    }

    StatsSnapshot stats() const noexcept {
        StatsSnapshot s{};
        s.blocked_resizes      = stat_blocked_resizes_.load(std::memory_order_relaxed);
        s.blocked_drags        = stat_blocked_drags_.load(std::memory_order_relaxed);
        s.blocked_slider_input = stat_blocked_slider_input_.load(std::memory_order_relaxed);
        s.toggles              = stat_toggles_.load(std::memory_order_relaxed);
        s.icon_paints          = stat_icon_paints_.load(std::memory_order_relaxed);
        s.locked_tools_count   = static_cast<uint32_t>(store_.locked_count());
        s.active_tool_locked   = active_locked_.load(std::memory_order_acquire);
        s.icon_visible         = layout_valid_.load(std::memory_order_acquire);
        return s;
    }

    // Scoped bypass helper for programmatic operations that intentionally modify brush size.
    struct ScopedBypass {
        ScopedBypass() noexcept { ++t_bypass_depth_; }
        ~ScopedBypass() noexcept { --t_bypass_depth_; }
        ScopedBypass(const ScopedBypass&) = delete;
        ScopedBypass& operator=(const ScopedBypass&) = delete;
    };

    // ------------------------------------------------------------------------
    // Native ScreenBlit Integration (GDI & D3D11 Flip-Model)
    // ------------------------------------------------------------------------
    bool needs_overlay_in_rect(HWND blit_hwnd, const RECT* blit_rc, bool enabled) const noexcept {
        if (!enabled || !blit_hwnd || shutting_down_.load(std::memory_order_acquire)) return false;
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host) {
            // Allow first-time bootstrap paint (including D3D11 flip mode) to resolve host_hwnd_ once.
            return true;
        }
        if (blit_hwnd != host) return false;
        if (!layout_valid_.load(std::memory_order_acquire)) return false;
        if (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top) {
            const RECT hit = brush_lock_util::intersect_rect_pod(*blit_rc, layout_.visible_rc);
            return brush_lock_util::rect_non_empty(hit);
        }
        return true;
    }

    void draw_overlay(HDC hdc, HWND blit_hwnd, const RECT* blit_rc, bool enabled) noexcept {
        if (!enabled || !hdc || !blit_hwnd || shutting_down_.load(std::memory_order_acquire)) return;

        // Ultra-fast 0-syscall spatial reject on canvas brush-dab blits inside main_hwnd!
        HWND known_host = host_hwnd_.load(std::memory_order_acquire);
        if (known_host && blit_hwnd != known_host) {
            // Only re-probe occasionally in case Tool Property was undocked to a new floating HWND.
            const uint64_t now = GetTickCount64();
            if ((now - last_host_reprobe_ms_) < 450ULL) return;
            last_host_reprobe_ms_ = now;
            refresh_live_geometry(true);
            known_host = host_hwnd_.load(std::memory_order_acquire);
            if (blit_hwnd != known_host) return;
        }

        const bool has_rc = (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top);
        if (known_host && has_rc && palette_rect_valid_.load(std::memory_order_acquire)) {
            if (!rects_near(*blit_rc, palette_client_rc_, 16)) {
                return;
            }
        }

        // Refresh live PWView coordinates & active tool state when blitting the Tool Property area.
        refresh_live_geometry(false);
        if (!layout_valid_.load(std::memory_order_acquire)) return;
        if (host_hwnd_.load(std::memory_order_acquire) != blit_hwnd) return;

        RECT eff_blit{};
        if (has_rc) {
            eff_blit = *blit_rc;
        } else {
            GetClientRect(blit_hwnd, &eff_blit);
        }
        const RECT clip = brush_lock_util::intersect_rect_pod(eff_blit, layout_.clip_rc);
        const RECT vis  = brush_lock_util::intersect_rect_pod(layout_.icon_rc, clip);
        if (!brush_lock_util::rect_non_empty(vis)) return;

        // Active pulse progress (340ms smooth ease-out glow on blocked resize attempt)
        float pulse_t = 0.0f;
        const uint64_t ps = pulse_start_ms_.load(std::memory_order_relaxed);
        if (ps != 0ULL) {
            const uint64_t now = GetTickCount64();
            if (now >= ps && (now - ps) < kPulseDurationMs) {
                const float u = 1.0f - static_cast<float>(now - ps) / static_cast<float>(kPulseDurationMs);
                pulse_t = u * u;
            } else {
                pulse_start_ms_.store(0ULL, std::memory_order_relaxed);
            }
        }

        draw_padlock_icon_gdi(hdc, layout_.icon_rc, clip,
                              active_locked_.load(std::memory_order_acquire),
                              icon_hovered_.load(std::memory_order_acquire),
                              pulse_t);
        stat_icon_paints_.fetch_add(1ULL, std::memory_order_relaxed);
    }

    // ------------------------------------------------------------------------
    // PreTranslateMessage Input Handler (0-syscall reject during canvas work)
    // ------------------------------------------------------------------------
    bool handle_pretranslate_msg(
        MSG*           msg,
        bool           enabled,
        bool           sounds_enabled,
        const wchar_t* hotkey_str
    ) noexcept {
        if (!msg || !enabled || shutting_down_.load(std::memory_order_acquire) ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::BrushSizeLock)) {
            clear_hover_and_tooltip();
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::BrushSizeLock, "brush_lock_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, enabled, sounds_enabled, hotkey_str);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(
        MSG*           msg,
        bool           enabled,
        bool           sounds_enabled,
        const wchar_t* hotkey_str
    ) noexcept {

        const UINT m = msg->message;

        // 1. Optional toggle hotkey (only when configured, non-repeat keydown)
        if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && ((msg->lParam & (1LL << 30)) == 0)) {
            if (hotkey_str && hotkey_str[0] != L'\0') {
                const brush_lock_util::ParsedHotkey hk = brush_lock_util::parse_hotkey(hotkey_str);
                if (hk.valid && static_cast<uint32_t>(msg->wParam) == hk.vk) {
                    const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
                    const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
                    const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
                    if (brush_lock_util::matches_hotkey_key(hk, static_cast<uint32_t>(msg->wParam), ctrl, shift, alt)) {
                        toggle_active_tool_lock(sounds_enabled);
                        return true;
                    }
                }
            }
        }

        // Advance pulse decay smoothly if pulsing
        tick_pulse_invalidation();

        if (m == WM_MOUSELEAVE) {
            clear_hover_and_tooltip();
            return false;
        }

        const bool is_wintab_pkt = (m == 0x7FF0u /*WT_PACKET*/);
        const bool is_move = (m == WM_MOUSEMOVE || m == 0x0245u /*WM_POINTERUPDATE*/ || is_wintab_pkt);
        const bool is_down = (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == 0x0246u /*WM_POINTERDOWN*/);
        const bool is_up   = (m == WM_LBUTTONUP || m == 0x0247u /*WM_POINTERUP*/);
        if (!is_move && !is_down && !is_up && m != WM_MOUSEWHEEL) {
            return false;
        }

        // Consume matching mouse/pointer up immediately if we consumed the padlock click-down!
        if (is_up && icon_click_consumed_) {
            if (m == 0x0247u /*WM_POINTERUP*/) {
                click_dedup_.last_pointer_up_ms = GetTickCount64();
            }
            icon_click_consumed_ = false;
            palette_rect_valid_.store(false, std::memory_order_release);
            last_geom_scan_ms_ = 0ULL;
            return true;
        }

        // Zero overhead during active canvas pan/zoom/brush strokes!
        if (m == WM_MOUSEMOVE && (msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) != 0) {
            if (icon_hovered_.load(std::memory_order_acquire)) {
                clear_hover_and_tooltip();
            }
            return false;
        }

        // Re-check palette bounds once after any mouse-up (e.g. sash drag, dock collapse, tab switch, scrollbar)
        // with zero overhead during active mousemove/drawing!
        if (is_up) {
            palette_rect_valid_.store(false, std::memory_order_release);
            last_geom_scan_ms_ = 0ULL;
        }

        // 0-syscall screen-space proximity reject using MSG::pt!
        const bool have_msg_pt = (msg->pt.x != 0 || msg->pt.y != 0);
        if (screen_palette_valid_.load(std::memory_order_acquire) && have_msg_pt &&
            !is_screen_pt_near_palette(msg->pt, is_wintab_pkt ? 48 : 24)) {
            if (icon_hovered_.load(std::memory_order_acquire)) {
                clear_hover_and_tooltip();
            }
            return false;
        }

        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host || !IsWindow(host)) {
            const uint64_t now_boot = GetTickCount64();
            if ((now_boot - last_boot_probe_ms_) >= 250ULL) {
                last_boot_probe_ms_ = now_boot;
                refresh_live_geometry(false);
                host = host_hwnd_.load(std::memory_order_acquire);
            }
            if (!host || !IsWindow(host)) {
                return false;
            }
        }
        if (!is_wintab_pkt && msg->hwnd != host && !IsChild(host, msg->hwnd)) {
            if (icon_hovered_.load(std::memory_order_acquire)) {
                clear_hover_and_tooltip();
            }
            return false;
        }

        // Refresh geometry if stale so hit-testing never uses outdated scrolled/resized rects.
        refresh_live_geometry(false);
        host = host_hwnd_.load(std::memory_order_acquire);
        if (!layout_valid_.load(std::memory_order_acquire) || !host || !IsWindow(host)) {
            clear_hover_and_tooltip();
            return false;
        }

        POINT spt{};
        if (!GetCursorPos(&spt)) spt = msg->pt;
        if (!is_cursor_on_host(host, spt)) {
            clear_hover_and_tooltip();
            return false;
        }

        POINT cpt = spt;
        ScreenToClient(host, &cpt);

        // 2. Padlock button hover & click (mouse + Wintab stylus + Windows Ink)
        if (brush_lock_util::hit_test_icon(layout_, cpt)) {
            if (is_move) {
                const uint64_t now = GetTickCount64();
                if (!icon_hovered_.exchange(true, std::memory_order_acq_rel)) {
                    hover_enter_ms_ = now;
                    invalidate_icon_rect();
                } else if (!tooltip_visible_ && hover_enter_ms_ != 0ULL &&
                           (now - hover_enter_ms_) >= kTooltipDelayMs) {
                    show_tooltip_for_icon(host, hotkey_str);
                }
                if (cur_hand_) {
                    apply_hover_cursor(is_wintab_pkt ? host : msg->hwnd, cur_hand_);
                    if (GetCursor() != cur_hand_) SetCursor(cur_hand_);
                }
                return true;
            }
            if (is_down) {
                const uint64_t now_t = GetTickCount64();
                const uintptr_t extra = static_cast<uintptr_t>(GetMessageExtraInfo());
                icon_click_consumed_ = true;
                if (brush_lock_util::should_toggle_on_icon_down(click_dedup_, m, now_t, extra)) {
                    toggle_active_tool_lock(sounds_enabled);
                }
                return true;
            }
            if (is_up) {
                if (m == 0x0247u /*WM_POINTERUP*/) {
                    click_dedup_.last_pointer_up_ms = GetTickCount64();
                }
                icon_click_consumed_ = false;
                return true;
            }
        } else if (icon_hovered_.load(std::memory_order_acquire)) {
            clear_hover_and_tooltip();
        }

        // 3. When locked, block direct click / double-click / scroll-wheel / stylus tap on the Brush Size slider
        //    (strictly excluding the Dynamics button!) so the slider never twitches or enters text edit.
        const bool locked = active_locked_.load(std::memory_order_acquire);
        if (locked && (is_down || m == WM_MOUSEWHEEL || is_wintab_pkt)) {
            if (brush_lock_util::hit_test_locked_slider(layout_, cpt, true)) {
                if (!is_wintab_pkt) {
                    stat_blocked_slider_input_.fetch_add(1ULL, std::memory_order_relaxed);
                    trigger_blocked_pulse();
                }
                return true;
            }
        }

        return false;
    }

    // ------------------------------------------------------------------------
    // Clean Teardown (Hot-Reload & DLL_PROCESS_DETACH)
    // ------------------------------------------------------------------------
    void shutdown(bool process_terminating = false) noexcept {
        shutting_down_.store(true, std::memory_order_release);
        if (process_terminating) {
            tooltip_hwnd_.store(nullptr, std::memory_order_release);
            return;
        }
        clear_hover_and_tooltip();
        icon_click_consumed_ = false;
        click_dedup_ = {};
        restore_expandable_row_slot_ui_thread();
        destroy_tooltip_window();
        release_icon_cache();
        invalidate_row_or_icon_rect();
        layout_valid_.store(false, std::memory_order_release);
        palette_rect_valid_.store(false, std::memory_order_release);
        screen_palette_valid_.store(false, std::memory_order_release);
        host_hwnd_.store(nullptr, std::memory_order_release);
        last_row_rc_ = RECT{};
    }

    // Public read-only access to the underlying lock store (useful for diagnostics & unit tests).
    const brush_lock_util::BrushSizeLockStore& store() const noexcept { return store_; }

private:
    static constexpr uint64_t kPulseDurationMs   = 340ULL;
    static constexpr uint64_t kTooltipDelayMs    = 360ULL;
    static constexpr uint64_t kGeomScanMinMs     = 50ULL;
    static constexpr UINT     kMsgDestroyTip     = WM_APP + 0x62u;

    static inline thread_local int  t_bypass_depth_     = 0;
    static inline thread_local bool t_in_lock_notify_   = false;
    static inline thread_local bool t_in_layout_adjust_ = false;

    std::wstring state_ini_path() const {
        if (!state_ini_override_.empty()) {
            return state_ini_override_;
        }
        if (!exe_base_) {
            return {};
        }
        std::wstring p(paths::data_dir());
        if (!p.empty() && p.back() != L'\\') p.push_back(L'\\');
        p.append(L"csp_turbo_brush_size_lock.ini");
        return p;
    }

    void load_locks_from_ini() noexcept {
        try {
            const std::wstring ini = state_ini_path();
            if (ini.empty()) return;
            HANDLE h = CreateFileW(ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            LARGE_INTEGER fsz{};
            if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart <= 0 || fsz.QuadPart > 1024 * 1024) {
                CloseHandle(h);
                return;
            }
            std::string buf(static_cast<size_t>(fsz.QuadPart), '\0');
            DWORD rd = 0;
            const BOOL ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &rd, nullptr);
            CloseHandle(h);
            if (ok && rd > 0) {
                store_.deserialize_locks_utf8(buf.data(), static_cast<size_t>(rd));
            }
        } catch (...) {
        }
    }

    void save_locks_to_ini() const noexcept {
        try {
            const std::wstring ini = state_ini_path();
            if (ini.empty()) return;
            const std::wstring tmp = ini + L".tmp";
            const std::string body = store_.serialize_locks_utf8();
            HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) return;
            DWORD written = 0;
            const BOOL ok = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
            CloseHandle(h);
            if (ok && written == static_cast<DWORD>(body.size())) {
                MoveFileExW(tmp.c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
            } else {
                DeleteFileW(tmp.c_str());
            }
        } catch (...) {
        }
    }

    void release_sp_seh(BoostSharedPtr& sp) const noexcept {
        if (sp.ptr || sp.ctrl) {
            if (fn_sp_dtor_) {
                __try {
                    fn_sp_dtor_(&sp);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            } else if (sp.ctrl && reinterpret_cast<uintptr_t>(sp.ctrl) >= 0x10000ULL) {
                // Exact fallback matching CSP's boost::detail::sp_counted_base release
                // (use_count @ +0x08, weak_count @ +0x0C, dispose = vt[1], destroy = vt[2]).
                uint8_t* pn = sp.ctrl;
                __try {
                    if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x08)) == 0) {
                        using VFn = void(__fastcall*)(void*);
                        void** vt = *reinterpret_cast<void***>(pn);
                        if (vt && reinterpret_cast<uintptr_t>(vt) >= 0x10000ULL && vt[1]) {
                            reinterpret_cast<VFn>(vt[1])(pn);
                        }
                        if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x0C)) == 0) {
                            if (vt && reinterpret_cast<uintptr_t>(vt) >= 0x10000ULL && vt[2]) {
                                reinterpret_cast<VFn>(vt[2])(pn);
                            }
                        }
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
        }
        sp = BoostSharedPtr{};
    }

    bool acquire_main_tool_mgr_seh(BoostSharedPtr& out_tm_sp) const noexcept {
        out_tm_sp = BoostSharedPtr{};
        if (!fn_get_main_tm_) return false;
        bool ok = false;
        __try {
            fn_get_main_tm_(&out_tm_sp);
            ok = (out_tm_sp.ptr != nullptr && reinterpret_cast<uintptr_t>(out_tm_sp.ptr) >= 0x10000ULL);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_tm_sp = BoostSharedPtr{};
            return false;
        }
        if (!ok) {
            release_sp_seh(out_tm_sp);
        }
        return ok;
    }

    static const void* read_cur_vdata_nonowning_seh(void* tm) noexcept {
        if (!tm || reinterpret_cast<uintptr_t>(tm) < 0x10000ULL) return nullptr;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm) + 0x40);
            if (vm && reinterpret_cast<uintptr_t>(vm) >= 0x10000ULL) {
                const void* cur_vd = *reinterpret_cast<const void* const*>(vm + 0xC0);
                if (cur_vd && reinterpret_cast<uintptr_t>(cur_vd) >= 0x10000ULL) {
                    return cur_vd;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return nullptr;
    }

    static bool is_common_vdata_seh(void* tm, const void* vd_ptr) noexcept {
        if (!tm || !vd_ptr || reinterpret_cast<uintptr_t>(tm) < 0x10000ULL) return false;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm) + 0x40);
            if (!vm || reinterpret_cast<uintptr_t>(vm) < 0x10000ULL) return false;
            const void* com_vd = *reinterpret_cast<const void* const*>(vm + 0xB0);
            return com_vd != nullptr && com_vd == vd_ptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    const void* resolve_target_vdata(void* tm, int32_t shift_flag, BoostSharedPtr& out_owned_sp) const noexcept {
        out_owned_sp = BoostSharedPtr{};
        if (!tm || reinterpret_cast<uintptr_t>(tm) < 0x10000ULL) return nullptr;
        if (fn_get_active_vd_ && fn_sp_dtor_) {
            __try {
                fn_get_active_vd_(tm, &out_owned_sp, shift_flag);
                if (out_owned_sp.ptr && reinterpret_cast<uintptr_t>(out_owned_sp.ptr) >= 0x10000ULL) {
                    return out_owned_sp.ptr;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                out_owned_sp = BoostSharedPtr{};
            }
        }
        // Fallback: read [tm + 0x40] -> [+0xC0] (current PWToolVariantData*, non-owning)
        return read_cur_vdata_nonowning_seh(tm);
    }

    static bool read_drag_context_seh(void* self, void* ctx, int32_t& out_prop_id, void*& out_tm) noexcept {
        out_prop_id = 0;
        out_tm      = nullptr;
        __try {
            out_prop_id = *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(self) + 0x60);
            out_tm      = *reinterpret_cast<void* const*>(ctx);
            return out_tm != nullptr && reinterpret_cast<uintptr_t>(out_tm) >= 0x10000ULL;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_prop_id = 0;
            out_tm      = nullptr;
            return false;
        }
    }

    bool query_active_tool_info(
        brush_lock_util::SubToolUuidKey& out_uuid,
        std::wstring&                    out_name,
        double&                          out_size,
        int32_t&                         out_unit
    ) const noexcept {
        out_uuid = brush_lock_util::SubToolUuidKey{};
        out_name.clear();
        out_size = 0.0;
        out_unit = 0;

        BoostSharedPtr tm_sp{};
        if (!acquire_main_tool_mgr_seh(tm_sp)) return false;
        void* const tm = tm_sp.ptr;

        BoostSharedPtr owned_vd{};
        const void* vd = resolve_target_vdata(tm, 0, owned_vd);
        bool ok = false;
        if (vd) {
            ok = brush_lock_util::read_subtool_identity_from_vdata_seh(vd, out_uuid, &out_name);
        }
        if (!ok) {
            if (const void* cur_vd = read_cur_vdata_nonowning_seh(tm)) {
                if (cur_vd != vd) {
                    vd = cur_vd;
                    ok = brush_lock_util::read_subtool_identity_from_vdata_seh(vd, out_uuid, &out_name);
                }
            }
        }
        if (ok && vd) {
            if (!brush_lock_util::read_brush_size_from_vdata_seh(vd, out_size, out_unit)) {
                // Check common vdata fallback ([vm + 0xB0]) if brush size is stored on common variant
                __try {
                    const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm) + 0x40);
                    if (vm && reinterpret_cast<uintptr_t>(vm) >= 0x10000ULL) {
                        const void* com_vd = *reinterpret_cast<const void* const*>(vm + 0xB0);
                        if (com_vd) {
                            brush_lock_util::read_brush_size_from_vdata_seh(com_vd, out_size, out_unit);
                        }
                    }
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                }
            }
        }
        release_sp_seh(owned_vd);
        release_sp_seh(tm_sp);
        return ok;
    }

    void refresh_active_tool_state() noexcept {
        brush_lock_util::SubToolUuidKey uuid{};
        std::wstring name;
        double sz = 0.0;
        int32_t unit = 0;
        if (!query_active_tool_info(uuid, name, sz, unit)) {
            return;
        }
        const bool locked = store_.is_locked(uuid);
        const bool prev_locked = active_locked_.exchange(locked, std::memory_order_acq_rel);
        const uint64_t prev_lo = active_uuid_lo_.exchange(uuid.lo, std::memory_order_relaxed);
        const uint64_t prev_hi = active_uuid_hi_.exchange(uuid.hi, std::memory_order_relaxed);
        active_brush_size_.store(sz, std::memory_order_relaxed);
        active_brush_unit_.store(unit, std::memory_order_relaxed);

        if (prev_locked != locked || prev_lo != uuid.lo || prev_hi != uuid.hi) {
            pulse_start_ms_.store(0ULL, std::memory_order_relaxed);
        }
    }

    void trigger_blocked_pulse() noexcept {
        const uint64_t now = GetTickCount64();
        const uint64_t prev = pulse_start_ms_.load(std::memory_order_relaxed);
        if (prev != 0ULL && now >= prev && (now - prev) < 120ULL) {
            return; // Avoid spamming invalidates during continuous drag/scroll
        }
        pulse_start_ms_.store(now, std::memory_order_relaxed);
        last_pulse_inv_ms_.store(now, std::memory_order_relaxed);
        invalidate_icon_rect();
    }

    void tick_pulse_invalidation() noexcept {
        const uint64_t ps = pulse_start_ms_.load(std::memory_order_relaxed);
        if (ps == 0ULL) return;
        const uint64_t now = GetTickCount64();
        if (now >= ps + kPulseDurationMs) {
            pulse_start_ms_.store(0ULL, std::memory_order_relaxed);
            invalidate_icon_rect();
        } else if ((now - last_pulse_inv_ms_.load(std::memory_order_relaxed)) >= 32ULL) {
            last_pulse_inv_ms_.store(now, std::memory_order_relaxed);
            invalidate_icon_rect();
        }
    }

    // ------------------------------------------------------------------------
    // Live CSP Tool Property Palette & Brush Size Row Discovery
    // ------------------------------------------------------------------------
    void* get_ur_app_seh() const noexcept {
        if (!exe_base_) return nullptr;
        void* ur_app = nullptr;
        __try {
            const uint64_t rva = g_sym_table.global_rva("PWAppContextPtr");
            if (!rva) return nullptr;
            const auto* ctx_slot = reinterpret_cast<void* const*>(exe_base_ + rva);
            void* const app_ctx  = ctx_slot ? *ctx_slot : nullptr;
            if (app_ctx && reinterpret_cast<uintptr_t>(app_ctx) >= 0x10000ULL) {
                void* const cand = *reinterpret_cast<void* const*>(app_ctx);
                if (cand && reinterpret_cast<uintptr_t>(cand) >= 0x10000ULL) {
                    ur_app = cand;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ur_app = nullptr;
        }
        return ur_app;
    }

    void* find_tool_option_palette_view_seh(void* ur_app) const noexcept {
        if (!ur_app || g_csp_structs.urapp_dock_mgr == kMissingOffset) return nullptr;
        void* dock_mgr = reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_dock_mgr;

        if (fn_dock_find_ && fn_pwstr_ctor_ && fn_pwstr_dtor_) {
            void* view = nullptr;
            __try {
                alignas(16) uint8_t key_str[0x40]{};
                fn_pwstr_ctor_(key_str, "palettekindtooloption");
                alignas(8) uint8_t iter_buf[0x28]{};
                void** res = fn_dock_find_(dock_mgr, iter_buf, key_str);
                fn_pwstr_dtor_(key_str);

                const auto* entry = (res && *res) ? reinterpret_cast<const uint8_t*>(*res) : nullptr;
                if (entry && reinterpret_cast<uintptr_t>(entry) >= 0x10000ULL) {
                    wchar_t verify_key[64]{};
                    size_t vklen = 0u;
                    if (brush_lock_util::read_pwstring_seh(entry + 0x08, verify_key, 64u, vklen) &&
                        vklen == 21u && std::wcscmp(verify_key, L"palettekindtooloption") == 0) {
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
            if (!buckets || nbuckets == 0ULL || nbuckets > 1024ULL) return nullptr;

            wchar_t key_buf[64]{};
            for (uint64_t bi = 0ULL; bi < nbuckets; ++bi) {
                const uint8_t* node = buckets[bi];
                int guard = 0;
                while (node && reinterpret_cast<uintptr_t>(node) >= 0x10000ULL && ++guard <= 64) {
                    size_t klen = 0u;
                    if (brush_lock_util::read_pwstring_seh(node + 0x08, key_buf, 64u, klen) &&
                        klen == 21u && std::wcscmp(key_buf, L"palettekindtooloption") == 0) {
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

    // Walks any PWView up to root PWSash, computing exact tree visibility, ancestor-clipped client rect,
    // exact window-client rect, PWWindow shown flag, and Win32 HWND.
    bool query_view_clipped_state_seh(
        void*  view,
        HWND&  out_host_hwnd,
        RECT&  out_win_rc,
        RECT&  out_clipped_rc,
        bool&  out_tree_vis,
        bool&  out_pw_win_vis
    ) const noexcept {
        out_host_hwnd  = nullptr;
        out_win_rc     = {};
        out_clipped_rc = {};
        out_tree_vis   = false;
        out_pw_win_vis = false;
        if (!view || reinterpret_cast<uintptr_t>(view) < 0x10000ULL) return false;

        bool ok = false;
        BoostSharedPtr root_sp{};
        __try {
            const auto* v = reinterpret_cast<const uint8_t*>(view);

            int32_t loc_rc[4]{ 0, 0, 0, 0 };
            int32_t loc_w = 0, loc_h = 0;
            if (fn_view_loc_rect_) {
                fn_view_loc_rect_(view, loc_rc);
                loc_w = loc_rc[2] - loc_rc[0];
                loc_h = loc_rc[3] - loc_rc[1];
            } else {
                const auto* b0 = reinterpret_cast<const int32_t*>(v + 0xB0);
                loc_w = b0[2] - b0[0];
                loc_h = b0[3] - b0[1];
                loc_rc[2] = loc_w;
                loc_rc[3] = loc_h;
            }

            bool tree_vis = fn_view_is_vis_ ? (fn_view_is_vis_(view) != 0)
                                            : (*reinterpret_cast<const int32_t*>(v + 0xCC) != 0);

            bool clipped_empty = (loc_w <= 0 || loc_h <= 0);
            int32_t cl = 0, ct = 0, cr = clipped_empty ? 0 : loc_w, cb = clipped_empty ? 0 : loc_h;
            const uint8_t* cur  = v;
            const uint8_t* root = v;

            for (int depth = 0; depth < 32 && cur; ++depth) {
                if (*reinterpret_cast<const int32_t*>(cur + 0xCC) == 0 ||
                    *reinterpret_cast<const int32_t*>(cur + 0x4C) != 0) {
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

                const auto* ppx   = *reinterpret_cast<const uint8_t* const*>(cur + 0x28);
                const auto* pctrl = *reinterpret_cast<const uint8_t* const*>(cur + 0x30);
                if (!ppx || !pctrl ||
                    reinterpret_cast<uintptr_t>(ppx) < 0x10000ULL ||
                    reinterpret_cast<uintptr_t>(pctrl) < 0x10000ULL) {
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

            int32_t win_rc[4]{ cl, ct, cr, cb };
            if (fn_view_conv_win_) {
                fn_view_conv_win_(view, win_rc, loc_rc);
            }
            out_win_rc     = RECT{ win_rc[0], win_rc[1], win_rc[2], win_rc[3] };
            out_clipped_rc = RECT{ cl, ct, cr, cb };
            out_tree_vis   = tree_vis;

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
        release_sp_seh(root_sp);
        return ok;
    }

    void* find_inner_view_seh(void* view, int depth, int& budget, void*& out_parent) const noexcept {
        if (!view || !vtbl_tool_opt_inner_ || depth > 6 || budget <= 0) return nullptr;
        __try {
            if (*reinterpret_cast<const uint64_t*>(view) == vtbl_tool_opt_inner_) {
                return view;
            }
            const auto* v    = reinterpret_cast<const uint8_t*>(view);
            const auto* head = *reinterpret_cast<const uint8_t* const*>(v + 0x38);
            if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return nullptr;
            const auto* cur = *reinterpret_cast<const uint8_t* const*>(head);
            int guard = 0;
            while (cur && cur != head && guard < 128 && budget > 0 &&
                   reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL) {
                ++guard;
                --budget;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child || reinterpret_cast<uintptr_t>(child) < 0x10000ULL) continue;
                if (*reinterpret_cast<const uint64_t*>(child) == vtbl_tool_opt_inner_) {
                    out_parent = view;
                    return child;
                }
                void* sub_parent = nullptr;
                if (void* found = find_inner_view_seh(child, depth + 1, budget, sub_parent)) {
                    out_parent = sub_parent;
                    return found;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return nullptr;
    }

    void inspect_row_children_seh(
        void*                                  row_ctrl,
        const RECT&                            row_rc,
        brush_lock_util::BrushLockLayoutInput& io_in
    ) const noexcept {
        if (!row_ctrl || reinterpret_cast<uintptr_t>(row_ctrl) < 0x10000ULL) return;
        __try {
            const auto* rb = reinterpret_cast<const uint8_t*>(row_ctrl);
            // Verified in PWToolOptionControl::DoLayout (0x2E60CA0):
            //   bit 0x100   = left expander widget ([+] PWDisclosure)
            //   bit 0x40000 = reserved right Dynamics column
            const uint32_t flags244 = *reinterpret_cast<const uint32_t*>(rb + 0x244);
            if ((flags244 & 0x100u) != 0u) {
                io_in.has_left_gutter_child = true;
            }
            if ((flags244 & 0x40000u) != 0u) {
                io_in.has_reserved_dynamics_col = true;
            }

            const auto* head = *reinterpret_cast<const uint8_t* const*>(rb + 0x38);
            if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return;
            const auto* cur = *reinterpret_cast<const uint8_t* const*>(head);
            const int32_t row_w = row_rc.right - row_rc.left;
            int guard = 0;

            const int32_t eff_dpi = std::clamp<int32_t>(io_in.dpi > 0 ? io_in.dpi : 96, 72, 384);
            const float   scale   = static_cast<float>(eff_dpi) / 96.0f;
            auto sc = [&](float px) noexcept -> int32_t {
                return std::max<int32_t>(1, static_cast<int32_t>(std::lround(px * scale)));
            };
            const int32_t left_btn_max_r  = sc(22.0f);
            const int32_t left_gen_max_l  = sc(14.0f);
            const int32_t left_gen_max_r  = sc(24.0f);

            while (cur && cur != head && guard < 32 && reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL) {
                ++guard;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child || reinterpret_cast<uintptr_t>(child) < 0x10000ULL) continue;

                const auto* cb = reinterpret_cast<const uint8_t*>(child);
                if (*reinterpret_cast<const int32_t*>(cb + 0xCC) == 0) continue;
                if (*reinterpret_cast<const int32_t*>(cb + 0x4C) != 0) continue;

                // Convert child local rect to window client coords (or offset directly by row_rc!)
                RECT crc{};
                if (fn_view_loc_rect_ && fn_view_conv_win_) {
                    int32_t lr[4]{}, wr[4]{};
                    fn_view_loc_rect_(child, lr);
                    fn_view_conv_win_(child, wr, lr);
                    crc = RECT{ wr[0], wr[1], wr[2], wr[3] };
                } else {
                    const auto* lb = reinterpret_cast<const int32_t*>(cb + 0xB0);
                    crc = RECT{
                        row_rc.left + lb[0], row_rc.top + lb[1],
                        row_rc.left + lb[2], row_rc.top + lb[3]
                    };
                }
                if (!brush_lock_util::rect_non_empty(crc)) continue;

                const uint64_t cvt = *reinterpret_cast<const uint64_t*>(child);
                const int32_t  cw  = crc.right - crc.left;

                if (vtbl_disclosure_ && cvt == vtbl_disclosure_) {
                    io_in.has_left_gutter_child = true;
                } else if (vtbl_slider_set_ && cvt == vtbl_slider_set_) {
                    io_in.has_slider_set = true;
                    io_in.slider_set_rc  = crc;
                } else if (vtbl_static_text_ && cvt == vtbl_static_text_) {
                    if (!io_in.has_label || crc.left < io_in.label_rc.left) {
                        io_in.has_label = true;
                        io_in.label_rc  = crc;
                    }
                } else if (vtbl_push_button_ && cvt == vtbl_push_button_) {
                    if (crc.left >= row_rc.left + (row_w * 2) / 3) {
                        io_in.has_dynamics_btn = true;
                        io_in.dynamics_rc      = crc;
                    } else if (crc.right <= row_rc.left + left_btn_max_r) {
                        io_in.has_left_gutter_child = true;
                    }
                } else {
                    // Generic child guard: protects any subclassed [+] expander or slider set
                    if (crc.left < row_rc.left + left_gen_max_l && crc.right <= row_rc.left + left_gen_max_r) {
                        io_in.has_left_gutter_child = true;
                    } else if (!io_in.has_slider_set && row_w > 40 && cw >= (row_w * 4) / 10) {
                        io_in.has_slider_set = true;
                        io_in.slider_set_rc  = crc;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool is_expandable_tool_prop_brush_size_row_seh(void* row_ctrl) const noexcept {
        if (!row_ctrl || !vtbl_tool_opt_inner_ || !vtbl_prop_map_holder_ ||
            reinterpret_cast<uintptr_t>(row_ctrl) < 0x10000ULL) {
            return false;
        }
        __try {
            const auto* rb = reinterpret_cast<const uint8_t*>(row_ctrl);
            const uint32_t flags244 = *reinterpret_cast<const uint32_t*>(rb + 0x244);
            // Strictly exclude Sub Tool Detail (0x400); match ALL Tool Property Brush Size rows
            // (both expandable flags244 & 0x100 and non-expandable) for one consistent icon column!
            if ((flags244 & 0x400u) != 0u) return false;
            if (*reinterpret_cast<const int32_t*>(rb + 0xCC) == 0) return false;
            if (*reinterpret_cast<const int32_t*>(rb + 0x4C) != 0) return false;

            const auto* ppx   = *reinterpret_cast<const uint8_t* const*>(rb + 0x28);
            const auto* pctrl = *reinterpret_cast<const uint8_t* const*>(rb + 0x30);
            if (!ppx || reinterpret_cast<uintptr_t>(ppx) < 0x10000ULL) return false;
            if (pctrl && reinterpret_cast<uintptr_t>(pctrl) >= 0x10000ULL &&
                *reinterpret_cast<const int32_t*>(pctrl + 0x08) <= 0) {
                return false;
            }
            if (*reinterpret_cast<const uint64_t*>(ppx) != vtbl_tool_opt_inner_) return false;

            int32_t pid = 0;
            return brush_lock_util::find_active_brush_size_row_in_vault_seh(ppx, vtbl_prop_map_holder_, pid) == row_ctrl;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool apply_expandable_slider_slot_seh(void* row_ctrl, int32_t dpi) noexcept {
        if (!row_ctrl || reinterpret_cast<uintptr_t>(row_ctrl) < 0x10000ULL) return false;
        __try {
            const auto* rb = reinterpret_cast<const uint8_t*>(row_ctrl);
            const uint32_t flags244 = *reinterpret_cast<const uint32_t*>(rb + 0x244);
            if ((flags244 & 0x400u) != 0u) return false;

            const auto* row_b0 = reinterpret_cast<const int32_t*>(rb + 0xB0);
            const int32_t row_w = row_b0[2] - row_b0[0];
            const int32_t row_h = row_b0[3] - row_b0[1];
            if (row_w <= 40 || row_h <= 8) return false;

            brush_lock_util::ExpandableSliderSlotInput in{};
            in.dpi                       = dpi;
            in.has_left_gutter_child     = ((flags244 & 0x100u) != 0u);
            in.has_reserved_dynamics_col = ((flags244 & 0x40000u) != 0u);
            in.row_local_rc              = RECT{ 0, 0, row_w, row_h };

            const auto* head = *reinterpret_cast<const uint8_t* const*>(rb + 0x38);
            if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return false;
            const auto* cur = *reinterpret_cast<const uint8_t* const*>(head);
            void* slider_child = nullptr;
            int guard = 0;

            const int32_t eff_dpi = std::clamp<int32_t>(dpi > 0 ? dpi : 96, 72, 384);
            const float   scale   = static_cast<float>(eff_dpi) / 96.0f;
            auto sc = [&](float px) noexcept -> int32_t {
                return std::max<int32_t>(1, static_cast<int32_t>(std::lround(px * scale)));
            };
            const int32_t left_btn_max_r = sc(22.0f);
            const int32_t left_gen_max_l = sc(14.0f);
            const int32_t left_gen_max_r = sc(24.0f);

            while (cur && cur != head && guard < 32 && reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL) {
                ++guard;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child || reinterpret_cast<uintptr_t>(child) < 0x10000ULL) continue;

                const auto* cb = reinterpret_cast<const uint8_t*>(child);
                if (*reinterpret_cast<const int32_t*>(cb + 0xCC) == 0) continue;
                if (*reinterpret_cast<const int32_t*>(cb + 0x4C) != 0) continue;

                const auto* lb = reinterpret_cast<const int32_t*>(cb + 0xB0);
                const RECT crc{ lb[0], lb[1], lb[2], lb[3] };
                if (!brush_lock_util::rect_non_empty(crc)) continue;

                const uint64_t cvt = *reinterpret_cast<const uint64_t*>(child);
                const int32_t  cw  = crc.right - crc.left;

                if (vtbl_disclosure_ && cvt == vtbl_disclosure_) {
                    in.has_left_gutter_child = true;
                } else if (vtbl_slider_set_ && cvt == vtbl_slider_set_) {
                    in.has_slider_set  = true;
                    in.slider_local_rc = crc;
                    slider_child       = child;
                } else if (vtbl_push_button_ && cvt == vtbl_push_button_) {
                    if (crc.left >= (row_w * 2) / 3) {
                        in.has_dynamics_btn  = true;
                        in.dynamics_local_rc = crc;
                    } else if (crc.right <= left_btn_max_r) {
                        in.has_left_gutter_child = true;
                    }
                } else if (crc.left < left_gen_max_l && crc.right <= left_gen_max_r) {
                    in.has_left_gutter_child = true;
                } else if (!in.has_slider_set && cw >= (row_w * 4) / 10) {
                    in.has_slider_set  = true;
                    in.slider_local_rc = crc;
                    slider_child       = child;
                }
            }

            if (!slider_child) return false;
            const brush_lock_util::ExpandableSliderSlotPlan plan =
                brush_lock_util::compute_expandable_slider_slot(in);
            if (!plan.should_adjust) return false;

            void** svtbl = *reinterpret_cast<void***>(slider_child);
            if (!svtbl || reinterpret_cast<uintptr_t>(svtbl) < 0x10000ULL) return false;
            auto fn_set_rect = reinterpret_cast<PWViewSetRectFn>(svtbl[8]);
            if (!fn_set_rect || reinterpret_cast<uintptr_t>(fn_set_rect) < 0x10000ULL) return false;

            const int32_t new_rc[4] = {
                plan.new_slider_local_rc.left,
                plan.new_slider_local_rc.top,
                plan.new_slider_local_rc.right,
                plan.new_slider_local_rc.bottom
            };
            t_in_layout_adjust_ = true;
            fn_set_rect(slider_child, new_rc);
            t_in_layout_adjust_ = false;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            t_in_layout_adjust_ = false;
            return false;
        }
    }

    void* resolve_live_brush_size_row_ui_thread(HWND& out_host) const noexcept {
        out_host = nullptr;
        void* ur_app   = get_ur_app_seh();
        void* opt_view = ur_app ? find_tool_option_palette_view_seh(ur_app) : nullptr;
        if (!opt_view) return nullptr;
        RECT opt_win{}, opt_clip{};
        bool opt_tvis = false, opt_wvis = false;
        if (!query_view_clipped_state_seh(opt_view, out_host, opt_win, opt_clip, opt_tvis, opt_wvis)) {
            return nullptr;
        }
        int budget = 160;
        void* viewport_view = nullptr;
        void* inner_view    = find_inner_view_seh(opt_view, 0, budget, viewport_view);
        if (!inner_view) return nullptr;
        int32_t row_prop_id = 0;
        return brush_lock_util::find_active_brush_size_row_in_vault_seh(
            inner_view, vtbl_prop_map_holder_, row_prop_id);
    }

    bool sync_expandable_row_slot_ui_thread(bool enabled) noexcept {
        if (!enabled || shutting_down_.load(std::memory_order_acquire) || t_in_layout_adjust_) return false;
        HWND host = nullptr;
        void* row_ctrl = resolve_live_brush_size_row_ui_thread(host);
        if (!row_ctrl) return false;
        int32_t dpi = 96;
        if (host && IsWindow(host) && fn_get_dpi_for_win_) {
            const UINT d = fn_get_dpi_for_win_(host);
            if (d >= 72u && d <= 384u) dpi = static_cast<int32_t>(d);
        }
        if (apply_expandable_slider_slot_seh(row_ctrl, dpi)) {
            adjusted_expandable_row_.store(true, std::memory_order_release);
            return true;
        }
        return false;
    }

    bool restore_expandable_row_slot_ui_thread() noexcept {
        if (!adjusted_expandable_row_.exchange(false, std::memory_order_acq_rel)) return false;
        if (t_in_layout_adjust_) return false;

        void* rows[8]{};
        size_t n_rows = 0u;
        void* ur_app   = get_ur_app_seh();
        void* opt_view = ur_app ? find_tool_option_palette_view_seh(ur_app) : nullptr;
        if (opt_view) {
            int budget = 160;
            void* viewport_view = nullptr;
            void* inner_view    = find_inner_view_seh(opt_view, 0, budget, viewport_view);
            if (inner_view) {
                n_rows = brush_lock_util::collect_all_brush_size_rows_in_vault_seh(
                    inner_view, vtbl_prop_map_holder_, rows, 8u);
            }
        }
        if (n_rows == 0u) return false;

        bool any_restored = false;
        for (size_t i = 0u; i < n_rows; ++i) {
            void* row_ctrl = rows[i];
            if (!row_ctrl || reinterpret_cast<uintptr_t>(row_ctrl) < 0x10000ULL) continue;
            __try {
                if (vtbl_tool_opt_ctrl_ != 0ULL &&
                    *reinterpret_cast<const uint64_t*>(row_ctrl) != vtbl_tool_opt_ctrl_) {
                    continue;
                }
                if (fn_orig_do_layout_) {
                    t_in_layout_adjust_ = true;
                    fn_orig_do_layout_(row_ctrl);
                    t_in_layout_adjust_ = false;
                    any_restored = true;
                    continue;
                }
                // Fallback if DoLayout hook wasn't installed: re-apply current row rect via PWView::SetRect (vtbl[8]).
                void** rvtbl = *reinterpret_cast<void***>(row_ctrl);
                if (rvtbl && reinterpret_cast<uintptr_t>(rvtbl) >= 0x10000ULL && rvtbl[8]) {
                    const auto* rb = reinterpret_cast<const uint8_t*>(row_ctrl);
                    const auto* b0 = reinterpret_cast<const int32_t*>(rb + 0xB0);
                    const int32_t cur_rc[4] = { b0[0], b0[1], b0[2], b0[3] };
                    t_in_layout_adjust_ = true;
                    reinterpret_cast<PWViewSetRectFn>(rvtbl[8])(row_ctrl, cur_rc);
                    t_in_layout_adjust_ = false;
                    any_restored = true;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                t_in_layout_adjust_ = false;
            }
        }
        return any_restored;
    }

    void invalidate_row_or_icon_rect() noexcept {
        const HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host || !IsWindow(host)) return;
        RECT irc = brush_lock_util::rect_non_empty(last_row_rc_) ? last_row_rc_ : layout_.icon_rc;
        if (brush_lock_util::rect_non_empty(irc)) {
            InflateRect(&irc, 4, 4);
            InvalidateRect(host, &irc, FALSE);
        }
    }

    void refresh_live_geometry(bool force) noexcept {
        const uint64_t now = GetTickCount64();
        if (!force && last_geom_scan_ms_ != 0ULL && (now - last_geom_scan_ms_) < kGeomScanMinMs) {
            return;
        }
        last_geom_scan_ms_ = now;

        refresh_active_tool_state();

        brush_lock_util::BrushLockLayoutInput in{};
        HWND host = nullptr;

        void* ur_app   = get_ur_app_seh();
        void* opt_view = ur_app ? find_tool_option_palette_view_seh(ur_app) : nullptr;
        if (opt_view) {
            RECT opt_win{}, opt_clip{};
            bool opt_tvis = false, opt_wvis = false;
            if (query_view_clipped_state_seh(opt_view, host, opt_win, opt_clip, opt_tvis, opt_wvis)) {
                in.palette_resolved = true;
                in.tree_visible     = opt_tvis;
                in.pw_window_shown  = opt_wvis;
                if (host && IsWindow(host)) {
                    in.hwnd_visible = (IsWindowVisible(host) != FALSE) && (IsIconic(host) == FALSE);
                }

                // Cache palette client & screen bounds for 0-syscall canvas reject!
                if (in.tree_visible && in.pw_window_shown && in.hwnd_visible &&
                    brush_lock_util::rect_non_empty(opt_clip)) {
                    palette_client_rc_ = opt_clip;
                    palette_rect_valid_.store(true, std::memory_order_release);
                    POINT p0{ opt_clip.left, opt_clip.top };
                    POINT p1{ opt_clip.right, opt_clip.bottom };
                    if (ClientToScreen(host, &p0) && ClientToScreen(host, &p1)) {
                        screen_palette_rc_ = RECT{ p0.x, p0.y, p1.x, p1.y };
                        screen_palette_valid_.store(true, std::memory_order_release);
                    }
                } else {
                    palette_rect_valid_.store(false, std::memory_order_release);
                    screen_palette_valid_.store(false, std::memory_order_release);
                }

                if (in.tree_visible && in.pw_window_shown && in.hwnd_visible) {
                    int budget = 160;
                    void* viewport_view = nullptr;
                    void* inner_view    = find_inner_view_seh(opt_view, 0, budget, viewport_view);
                    if (inner_view) {
                        void* clip_anchor = viewport_view ? viewport_view : opt_view;
                        HWND vp_hwnd = nullptr;
                        RECT vp_win{}, vp_clip{};
                        bool vp_tvis = false, vp_wvis = false;
                        if (query_view_clipped_state_seh(clip_anchor, vp_hwnd, vp_win, vp_clip, vp_tvis, vp_wvis)) {
                            in.viewport_clip_rc = vp_clip;
                        } else {
                            in.viewport_clip_rc = opt_clip;
                        }

                        int32_t row_prop_id = 0;
                        void* row_ctrl = brush_lock_util::find_active_brush_size_row_in_vault_seh(
                            inner_view, vtbl_prop_map_holder_, row_prop_id);
                        if (row_ctrl) {
                            HWND r_hwnd = nullptr;
                            RECT r_win{}, r_clip{};
                            bool r_tvis = false, r_wvis = false;
                            if (query_view_clipped_state_seh(row_ctrl, r_hwnd, r_win, r_clip, r_tvis, r_wvis)) {
                                in.row_found   = true;
                                in.row_visible = r_tvis && r_wvis;
                                in.row_rc      = r_win;
                                in.row_clip_rc = r_clip;
                                if (r_hwnd && IsWindow(r_hwnd)) host = r_hwnd;
                                if (host && IsWindow(host) && fn_get_dpi_for_win_) {
                                    const UINT d = fn_get_dpi_for_win_(host);
                                    if (d >= 72u && d <= 384u) in.dpi = static_cast<int32_t>(d);
                                }
                                if (in.row_visible) {
                                    inspect_row_children_seh(row_ctrl, r_win, in);
                                }
                            }
                        }
                    }
                }
            }
        }

        if (in.dpi == 96 && host && IsWindow(host) && fn_get_dpi_for_win_) {
            const UINT d = fn_get_dpi_for_win_(host);
            if (d >= 72u && d <= 384u) in.dpi = static_cast<int32_t>(d);
        }

        const brush_lock_util::BrushLockLayoutResult res = brush_lock_util::compute_brush_lock_geometry(in);
        host_hwnd_.store(host, std::memory_order_release);
        layout_      = res;
        last_row_rc_ = in.row_found ? in.row_rc : RECT{};
        layout_valid_.store(res.visible && host != nullptr, std::memory_order_release);
    }

    // ------------------------------------------------------------------------
    // Cached Premultiplied BGRA Icon Blit
    // ------------------------------------------------------------------------
    void draw_padlock_icon_gdi(
        HDC         hdc,
        const RECT& icon_rc,
        const RECT& clip_rc,
        bool        locked,
        bool        hovered,
        float       pulse_t
    ) noexcept {
        const int32_t w = icon_rc.right - icon_rc.left;
        const int32_t h = icon_rc.bottom - icon_rc.top;
        if (w <= 0 || h <= 0 || !fn_alpha_blend_) return;

        const CspThemePalette theme = query_csp_theme(exe_base_);
        const int32_t pulse_q = static_cast<int32_t>(std::lround(std::clamp(pulse_t, 0.0f, 1.0f) * 16.0f));

        const bool cache_miss =
            !icon_dib_ || !icon_dc_ || !icon_bits_ ||
            icon_cache_w_ != w || icon_cache_h_ != h ||
            icon_cache_locked_ != locked || icon_cache_hovered_ != hovered ||
            icon_cache_pulse_q_ != pulse_q || icon_cache_theme_sig_ != theme.signature;

        if (cache_miss) {
            if (!ensure_icon_dib(hdc, w, h)) return;
            brush_lock_util::PadlockRenderParams rp{};
            rp.width   = w;
            rp.height  = h;
            rp.locked  = locked;
            rp.hovered = hovered;
            rp.pulse_t = static_cast<float>(pulse_q) / 16.0f;
            rp.theme   = theme;
            std::vector<uint32_t> px;
            if (!brush_lock_util::render_padlock_icon_bgra(rp, px) ||
                px.size() != static_cast<size_t>(w) * static_cast<size_t>(h)) {
                return;
            }
            std::memcpy(icon_bits_, px.data(), px.size() * sizeof(uint32_t));
            icon_cache_w_         = w;
            icon_cache_h_         = h;
            icon_cache_locked_    = locked;
            icon_cache_hovered_   = hovered;
            icon_cache_pulse_q_   = pulse_q;
            icon_cache_theme_sig_ = theme.signature;
        }

        const int saved = SaveDC(hdc);
        if (!saved) return;
        IntersectClipRect(hdc, clip_rc.left, clip_rc.top, clip_rc.right, clip_rc.bottom);

        BLENDFUNCTION bf{};
        bf.BlendOp             = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat         = AC_SRC_ALPHA;
        fn_alpha_blend_(hdc, icon_rc.left, icon_rc.top, w, h, icon_dc_, 0, 0, w, h, bf);

        RestoreDC(hdc, saved);
    }

    bool ensure_icon_dib(HDC ref_hdc, int32_t w, int32_t h) noexcept {
        if (icon_dib_ && icon_dc_ && icon_bits_ && icon_dib_w_ == w && icon_dib_h_ == h) {
            return true;
        }
        release_icon_cache();
        icon_dc_ = CreateCompatibleDC(ref_hdc);
        if (!icon_dc_) return false;
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = w;
        bmi.bmiHeader.biHeight      = -h; // top-down
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        icon_dib_ = CreateDIBSection(icon_dc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!icon_dib_ || !bits) {
            release_icon_cache();
            return false;
        }
        icon_old_bmp_ = SelectObject(icon_dc_, icon_dib_);
        icon_bits_    = static_cast<uint32_t*>(bits);
        icon_dib_w_   = w;
        icon_dib_h_   = h;
        return true;
    }

    void release_icon_cache() noexcept {
        if (icon_dc_ && icon_old_bmp_) {
            SelectObject(icon_dc_, icon_old_bmp_);
            icon_old_bmp_ = nullptr;
        }
        if (icon_dib_) {
            DeleteObject(icon_dib_);
            icon_dib_ = nullptr;
        }
        if (icon_dc_) {
            DeleteDC(icon_dc_);
            icon_dc_ = nullptr;
        }
        icon_bits_  = nullptr;
        icon_dib_w_ = 0;
        icon_dib_h_ = 0;
        icon_cache_w_ = 0;
        icon_cache_h_ = 0;
    }

    // ------------------------------------------------------------------------
    // Non-Activating Native CSP-Themed Hover Tooltip
    // ------------------------------------------------------------------------
    static LRESULT CALLBACK tooltip_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            if (msg == kMsgDestroyTip) {
                DestroyWindow(hwnd);
                return 0;
            }
            if (msg == WM_NCHITTEST) return HTTRANSPARENT;
            if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
            return DefWindowProcW(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    HWND ensure_tooltip_window() noexcept {
        HWND h = tooltip_hwnd_.load(std::memory_order_acquire);
        if (h && IsWindow(h)) return h;
        if (shutting_down_.load(std::memory_order_acquire)) return nullptr;

        if (!tip_cls_registered_) {
            tip_hmod_ = GetModuleHandleW(nullptr);
            std::swprintf(tip_cls_name_, 64, L"CspTurboBrushLockTip_%lu_%llX",
                          GetCurrentProcessId(),
                          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &BrushSizeLockEngine::tooltip_wnd_proc;
            wc.hInstance     = tip_hmod_;
            wc.lpszClassName = tip_cls_name_;
            if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
                tip_cls_registered_ = true;
            } else {
                return nullptr;
            }
        }

        h = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            tip_cls_name_,
            L"",
            WS_POPUP,
            0, 0, 1, 1,
            nullptr, nullptr, tip_hmod_, nullptr
        );
        if (h) {
            tooltip_hwnd_.store(h, std::memory_order_release);
        }
        return h;
    }

    void show_tooltip_for_icon(HWND host, const wchar_t* hotkey_str) noexcept {
        try {
            show_tooltip_for_icon_impl(host, hotkey_str);
        } catch (...) {}
    }

    void show_tooltip_for_icon_impl(HWND host, const wchar_t* hotkey_str) {
        if (!host || !IsWindow(host) || !layout_valid_.load(std::memory_order_acquire)) return;
        HWND fg = GetForegroundWindow();
        if (fg) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            if (pid != GetCurrentProcessId()) return;
        }

        HWND tip = ensure_tooltip_window();
        if (!tip) return;

        const std::wstring text = brush_lock_util::format_lock_tooltip(
            active_locked_.load(std::memory_order_acquire),
            active_brush_size_.load(std::memory_order_relaxed),
            active_brush_unit_.load(std::memory_order_relaxed),
            hotkey_str);
        if (text.empty()) return;

        const CspThemePalette th = query_csp_theme(exe_base_);
        const int32_t dpi = fn_get_dpi_for_win_ ? static_cast<int32_t>(std::clamp<UINT>(fn_get_dpi_for_win_(host), 72u, 384u)) : 96;
        const int32_t font_h = -MulDiv(11, dpi, 96);
        const int32_t pad_x  = MulDiv(8, dpi, 96);
        const int32_t pad_y  = MulDiv(4, dpi, 96);

        HDC scr_dc = GetDC(nullptr);
        if (!scr_dc) return;
        HDC mem_dc = CreateCompatibleDC(scr_dc);
        if (!mem_dc) {
            ReleaseDC(nullptr, scr_dc);
            return;
        }

        HFONT font = CreateFontW(font_h, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        HGDIOBJ old_f = font ? SelectObject(mem_dc, font) : nullptr;
        SIZE tsz{};
        GetTextExtentPoint32W(mem_dc, text.c_str(), static_cast<int>(text.size()), &tsz);

        const int32_t tw = std::clamp<int32_t>(tsz.cx + pad_x * 2 + 2, 48, 420);
        const int32_t th_px = std::clamp<int32_t>(tsz.cy + pad_y * 2 + 2, 20, 64);

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth       = tw;
        bmi.bmiHeader.biHeight      = -th_px;
        bmi.bmiHeader.biPlanes      = 1;
        bmi.bmiHeader.biBitCount    = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        uint32_t* bits = nullptr;
        HBITMAP dib = CreateDIBSection(mem_dc, &bmi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits), nullptr, 0);
        if (dib && bits) {
            HGDIOBJ old_b = SelectObject(mem_dc, dib);

            const COLORREF bg_col  = th.is_dark ? th.header_bg : th.ctrl_fill;
            const COLORREF bdr_col = th.group_border;
            HBRUSH bg_br  = CreateSolidBrush(bg_col);
            HBRUSH bdr_br = CreateSolidBrush(bdr_col);
            RECT full_rc{ 0, 0, tw, th_px };
            FillRect(mem_dc, &full_rc, bg_br);
            FrameRect(mem_dc, &full_rc, bdr_br);
            DeleteObject(bg_br);
            DeleteObject(bdr_br);

            SetBkMode(mem_dc, TRANSPARENT);
            SetTextColor(mem_dc, th.text);
            RECT text_rc{ pad_x + 1, pad_y + 1, tw - pad_x - 1, th_px - pad_y - 1 };
            DrawTextW(mem_dc, text.c_str(), static_cast<int>(text.size()), &text_rc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            // Force opaque alpha = 246 across the crisp tooltip rectangle (GDI DrawText leaves alpha 0!)
            const uint32_t total = static_cast<uint32_t>(tw) * static_cast<uint32_t>(th_px);
            constexpr uint32_t kAlpha = 246u;
            for (uint32_t i = 0; i < total; ++i) {
                const uint32_t p = bits[i];
                const uint32_t b = ((p & 0xFFu) * kAlpha) / 255u;
                const uint32_t g = (((p >> 8) & 0xFFu) * kAlpha) / 255u;
                const uint32_t r = (((p >> 16) & 0xFFu) * kAlpha) / 255u;
                bits[i] = b | (g << 8) | (r << 16) | (kAlpha << 24);
            }

            // Position neatly below-right of the padlock icon, clamped to monitor work area.
            POINT anchor{ layout_.icon_rc.left, layout_.icon_rc.bottom + 5 };
            ClientToScreen(host, &anchor);
            HMONITOR mon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi)) {
                if (anchor.x + tw > mi.rcWork.right - 6) anchor.x = mi.rcWork.right - tw - 6;
                if (anchor.x < mi.rcWork.left + 6) anchor.x = mi.rcWork.left + 6;
                if (anchor.y + th_px > mi.rcWork.bottom - 6) {
                    POINT top_pt{ layout_.icon_rc.left, layout_.icon_rc.top - th_px - 5 };
                    ClientToScreen(host, &top_pt);
                    anchor.y = std::max<LONG>(mi.rcWork.top + 6, top_pt.y);
                }
            }

            POINT src_pt{ 0, 0 };
            SIZE  wnd_sz{ tw, th_px };
            BLENDFUNCTION bf{};
            bf.BlendOp             = AC_SRC_OVER;
            bf.SourceConstantAlpha = 255;
            bf.AlphaFormat         = AC_SRC_ALPHA;
            UpdateLayeredWindow(tip, scr_dc, &anchor, &wnd_sz, mem_dc, &src_pt, 0, &bf, ULW_ALPHA);
            ShowWindow(tip, SW_SHOWNOACTIVATE);
            tooltip_visible_ = true;

            SelectObject(mem_dc, old_b);
            DeleteObject(dib);
        }

        if (old_f) SelectObject(mem_dc, old_f);
        if (font) DeleteObject(font);
        DeleteDC(mem_dc);
        ReleaseDC(nullptr, scr_dc);
    }

    void hide_tooltip() noexcept {
        if (!tooltip_visible_) return;
        tooltip_visible_ = false;
        HWND tip = tooltip_hwnd_.load(std::memory_order_acquire);
        if (tip && IsWindow(tip)) {
            ShowWindow(tip, SW_HIDE);
        }
    }

    void destroy_tooltip_window() noexcept {
        tooltip_visible_ = false;
        HWND tip = tooltip_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (tip && IsWindow(tip)) {
            const DWORD wtid = GetWindowThreadProcessId(tip, nullptr);
            if (wtid == GetCurrentThreadId()) {
                DestroyWindow(tip);
            } else {
                DWORD_PTR dummy = 0;
                SendMessageTimeoutW(tip, kMsgDestroyTip, 0, 0, SMTO_ABORTIFHUNG | SMTO_NORMAL, 200, &dummy);
            }
        }
        if (tip_cls_registered_ && tip_cls_name_[0] && tip_hmod_) {
            UnregisterClassW(tip_cls_name_, tip_hmod_);
            tip_cls_registered_ = false;
        }
    }

    // ------------------------------------------------------------------------
    // Hover Cursor & Invalidation Helpers
    // ------------------------------------------------------------------------
    void clear_hover_and_tooltip() noexcept {
        hide_tooltip();
        hover_enter_ms_ = 0ULL;
        if (icon_hovered_.exchange(false, std::memory_order_acq_rel)) {
            restore_hover_cursor();
            invalidate_icon_rect();
        }
    }

    void apply_hover_cursor(HWND target, HCURSOR want) noexcept {
        if (!target || !want || !IsWindow(target)) return;
        if (cursor_override_hwnd_ == target && active_override_cursor_ == want) return;
        if (cursor_override_hwnd_ && cursor_override_hwnd_ != target) {
            restore_hover_cursor();
        }
        auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
        if (!cursor_override_hwnd_) {
            saved_class_cursor_   = reinterpret_cast<HCURSOR>(GetClassLongPtrW(target, GCLP_HCURSOR));
            cursor_override_hwnd_ = target;
        }
        set_cls(target, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(want));
        active_override_cursor_ = want;
        notify_csp_cursor_changed();
    }

    void restore_hover_cursor() noexcept {
        if (!cursor_override_hwnd_) return;
        HWND h       = cursor_override_hwnd_;
        HCURSOR orig = saved_class_cursor_;
        cursor_override_hwnd_   = nullptr;
        saved_class_cursor_     = nullptr;
        active_override_cursor_ = nullptr;
        if (IsWindow(h)) {
            auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
            set_cls(h, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(orig));
            notify_csp_cursor_changed();
            if (orig && GetCursor() != orig) SetCursor(orig);
        }
    }

    void invalidate_icon_rect() const noexcept {
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && layout_valid_.load(std::memory_order_acquire)) {
            RECT r = layout_.visible_rc;
            if (brush_lock_util::rect_non_empty(r)) {
                InflateRect(&r, 2, 2);
                InvalidateRect(host, &r, FALSE);
            }
        }
    }

    static bool is_cursor_on_host(HWND host, POINT spt) noexcept {
        if (!host || !IsWindow(host)) return false;
        HWND top = WindowFromPoint(spt);
        return (top != nullptr) && (top == host || IsChild(host, top));
    }

    bool is_screen_pt_near_palette(POINT spt, int32_t pad) const noexcept {
        return spt.x >= (screen_palette_rc_.left - pad) && spt.x <= (screen_palette_rc_.right + pad) &&
               spt.y >= (screen_palette_rc_.top  - pad) && spt.y <= (screen_palette_rc_.bottom + pad);
    }

    static bool rects_near(const RECT& a, const RECT& b, int32_t pad) noexcept {
        return a.left < (b.right + pad) && a.right > (b.left - pad) &&
               a.top  < (b.bottom + pad) && a.bottom > (b.top - pad);
    }

    // ------------------------------------------------------------------------
    // Members
    // ------------------------------------------------------------------------
    uint8_t*             exe_base_             = nullptr;
    std::atomic<bool>    shutting_down_{false};

    GetMainToolMgrFn     fn_get_main_tm_       = nullptr;
    GetActiveVDataFn     fn_get_active_vd_     = nullptr;
    NotifyVariantPropFn  fn_notify_prop_       = nullptr;
    Void1Fn              fn_sp_dtor_           = nullptr;
    PWStrCtorFn          fn_pwstr_ctor_        = nullptr;
    Void1Fn              fn_pwstr_dtor_        = nullptr;
    DockFindEntryFn      fn_dock_find_         = nullptr;
    PWViewIsVisFn        fn_view_is_vis_       = nullptr;
    PWViewGetRootFn      fn_view_get_root_     = nullptr;
    PWViewLocRectFn      fn_view_loc_rect_     = nullptr;
    PWViewConvWinFn      fn_view_conv_win_     = nullptr;
    GdiAlphaBlendFn       fn_alpha_blend_       = nullptr;
    RawSetClassLongFn     fn_raw_set_class_long_= nullptr;
    GetDpiForWinFn        fn_get_dpi_for_win_   = nullptr;
    ToolOptCtrlDoLayoutFn fn_orig_do_layout_    = nullptr;

    uint64_t             vtbl_tool_opt_view_   = 0ULL;
    uint64_t             vtbl_tool_opt_inner_  = 0ULL;
    uint64_t             vtbl_tool_opt_ctrl_   = 0ULL;
    uint64_t             vtbl_slider_set_      = 0ULL;
    uint64_t             vtbl_static_text_     = 0ULL;
    uint64_t             vtbl_push_button_     = 0ULL;
    uint64_t             vtbl_disclosure_      = 0ULL;
    uint64_t             vtbl_prop_map_holder_ = 0ULL;

    brush_lock_util::BrushSizeLockStore store_{};

    std::atomic<uint64_t> active_uuid_lo_{0ULL};
    std::atomic<uint64_t> active_uuid_hi_{0ULL};
    std::atomic<bool>     active_locked_{false};
    std::atomic<double>   active_brush_size_{0.0};
    std::atomic<int32_t>  active_brush_unit_{0};

    std::atomic<HWND>     host_hwnd_{nullptr};
    std::atomic<bool>     layout_valid_{false};
    std::atomic<bool>     palette_rect_valid_{false};
    std::atomic<bool>     screen_palette_valid_{false};
    RECT                  palette_client_rc_{};
    RECT                  screen_palette_rc_{};
    RECT                  last_row_rc_{};
    std::atomic<bool>     adjusted_expandable_row_{false};
    brush_lock_util::BrushLockLayoutResult layout_{};
    uint64_t              last_geom_scan_ms_    = 0ULL;
    uint64_t              last_host_reprobe_ms_ = 0ULL;

    std::atomic<bool>     icon_hovered_{false};
    bool                  icon_click_consumed_  = false;
    brush_lock_util::PadlockClickDedupState click_dedup_{};
    uint64_t              last_boot_probe_ms_   = 0ULL;
    std::wstring          state_ini_override_{};
    uint64_t              hover_enter_ms_       = 0ULL;
    std::atomic<uint64_t> pulse_start_ms_{0ULL};
    std::atomic<uint64_t> last_pulse_inv_ms_{0ULL};

    // Cached 32-bit premultiplied BGRA padlock icon DIB
    HDC                   icon_dc_              = nullptr;
    HBITMAP               icon_dib_             = nullptr;
    HGDIOBJ               icon_old_bmp_         = nullptr;
    uint32_t*             icon_bits_            = nullptr;
    int32_t               icon_dib_w_           = 0;
    int32_t               icon_dib_h_           = 0;
    int32_t               icon_cache_w_         = 0;
    int32_t               icon_cache_h_         = 0;
    bool                  icon_cache_locked_    = false;
    bool                  icon_cache_hovered_   = false;
    int32_t               icon_cache_pulse_q_   = -1;
    uint32_t              icon_cache_theme_sig_ = 0u;

    // Hover cursor override
    HCURSOR               cur_hand_               = nullptr;
    HWND                  cursor_override_hwnd_   = nullptr;
    HCURSOR               saved_class_cursor_     = nullptr;
    HCURSOR               active_override_cursor_ = nullptr;

    // Non-activating native CSP-themed tooltip HWND
    std::atomic<HWND>     tooltip_hwnd_{nullptr};
    bool                  tooltip_visible_     = false;
    bool                  tip_cls_registered_  = false;
    HMODULE               tip_hmod_            = nullptr;
    wchar_t               tip_cls_name_[64]{};

    // Telemetry counters
    std::atomic<uint64_t> stat_blocked_resizes_{0ULL};
    std::atomic<uint64_t> stat_blocked_drags_{0ULL};
    std::atomic<uint64_t> stat_blocked_slider_input_{0ULL};
    std::atomic<uint64_t> stat_toggles_{0ULL};
    std::atomic<uint64_t> stat_icon_paints_{0ULL};
};

} // namespace csp_turbo
