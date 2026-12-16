#pragma once

// ============================================================================
// CSP-Turbo Command Bar Groups (Experimental)
//
// Adds named Command Bar groups to Clip Studio Paint's top Command Bar so
// artists can maintain multiple distinct sets of pinned items (separators,
// menu commands, subtools, auto-actions, drawing colors, stacked dropdown
// groups, and custom user icons) and switch between them instantaneously via:
//   1. A native CSP-themed compact group switcher pill rendered directly on
//      the top Command Bar (zero floating child HWNDs, zero focus steal),
//      opening a crisp native-themed dropdown menu for switching & managing
//      groups (Create Empty, Duplicate, Rename, Reorder, Delete).
//   2. Configurable hotkeys (Cycle Next Group, default Ctrl+Alt+G; plus
//      optional Open Group Menu hotkey) and mouse-wheel over the pill.
//
// Verified CSP 5.2.1.0 Architecture (SHA-256 7bc7853a...):
//   - URApp + 0x4E8       -> boost::shared_ptr<URToolBarController> (kind=1)
//   - Controller + 0x68/70-> boost::weak_ptr<URToolBarModel> (model_kind=0)
//   - Controller + 0x38   -> PWScrollView -> PWView -> URToolBarView
//   - URToolBarView::PlaceButtons (RVA 0x1142690) reserves left-side pill
//     space cleanly with zero overlap on pinned buttons and native scrolling.
//   - URToolBarModel::SaveToDB (0x1139E10) & LoadFromDB (0x1135000) persist
//     per-group snapshots into <data_dir>\csp_turbo_command_bar_groups.db
//     via CSP's own PWPrefDB::OpenByPath (0x1BE7EC0), leaving default.tlbr's
//     toolbariconinfo untouched so custom user icons stay intact everywhere.
//   - URToolBarModel::NotifyChanged (0x1138120) & SaveDefault (0x11378F0)
//     auto-capture live Command Bar edits into the active group and keep
//     default.tlbr synchronized so disabling/uninstalling never loses work.
// ============================================================================

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <functional>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>

#include "csp_symbol_table.hpp"
#include "csp_theme.hpp"
#include "turbo_paths.hpp"
#include "crash_shield.hpp"

namespace csp_turbo {

// ============================================================================
// PART 1: Pure Unit-Testable Data Model, JSON Manifest, Hotkey & Layout Core
// ============================================================================

struct CommandBarGroupsConfig {
    bool           enabled             = true;
    uint32_t       pill_pos            = 0u;   // 0 = Left of Command Bar (shifts buttons), 1 = Right edge of Command Bar
    const wchar_t* next_hotkey         = L"Ctrl+Alt+G";
    const wchar_t* menu_hotkey         = L"";
    bool           tool_sounds_enabled = true;
};

struct CommandBarGroupMeta {
    std::string  id;                 // Stable SQLite-safe identifier, e.g. "g1"
    std::wstring name;               // User-visible display name, e.g. L"Group 1"
    int32_t      item_count = 0;     // Cached live item count for dropdown badge
    bool         seeded     = false; // True once persisted to DB (or confirmed empty)
    bool         is_empty   = false; // True if intentionally saved with 0 items
};

struct ParsedCmdBarHotkey {
    uint32_t vk    = 0;
    bool     ctrl  = false;
    bool     shift = false;
    bool     alt   = false;
    bool     valid = false;
};

enum class CmdBarDropdownAction : uint8_t {
    None            = 0,
    SelectGroup     = 1,
    NewEmptyGroup   = 2,
    DuplicateActive = 3,
    RenameActive    = 4,
    MoveActiveUp    = 5,
    MoveActiveDown  = 6,
    DeleteActive    = 7,
};

struct CmdBarDropdownRow {
    CmdBarDropdownAction action      = CmdBarDropdownAction::None;
    int32_t              group_index = -1;
    std::wstring         label;
    std::wstring         right_hint;
    bool                 is_active   = false;
    bool                 enabled     = true;
    bool                 separator_before = false;
    RECT                 rect{};
};

struct CmdBarDropdownLayout {
    int32_t                        width    = 0;
    int32_t                        height   = 0;
    int32_t                        header_h = 0;
    std::vector<CmdBarDropdownRow> rows;
};

struct CmdBarPillPlacement {
    bool    visible         = false;
    RECT    pill_rc{};          // Pill hit/draw rectangle in host window client coords
    RECT    sep_rc{};           // Optional hairline vertical divider beside pill
    RECT    clip_rc{};          // Command Bar viewport clip rect
    int32_t reserved_left_w = 0;// Width reserved on the left when pill_pos == 0
    bool    needs_backdrop  = false; // True in Right mode when bar buttons may sit near the right edge
};

namespace cmdbar_groups_util {

static constexpr size_t  kMaxGroups        = 32u;
static constexpr size_t  kMaxGroupNameLen  = 40u;
static constexpr int32_t kMinPillWBase     = 84;
static constexpr int32_t kMaxPillWBase     = 144;
static constexpr int32_t kDefaultPillWBase = 110;
static constexpr int32_t kMinBarWidthForReserve = 220;

inline std::wstring trim_ws(const std::wstring& s) {
    size_t b = 0;
    while (b < s.size() && std::iswspace(s[b])) ++b;
    size_t e = s.size();
    while (e > b && std::iswspace(s[e - 1])) --e;
    return s.substr(b, e - b);
}

inline std::wstring sanitize_group_name(const std::wstring& raw, const wchar_t* fallback = L"Group") {
    std::wstring cleaned;
    cleaned.reserve(std::min(raw.size(), kMaxGroupNameLen));
    for (wchar_t ch : raw) {
        if (ch < 0x20 || ch == 0x7F) continue;
        cleaned.push_back(ch);
        if (cleaned.size() >= kMaxGroupNameLen) break;
    }
    cleaned = trim_ws(cleaned);
    if (cleaned.empty()) {
        return fallback ? std::wstring(fallback) : std::wstring(L"Group");
    }
    return cleaned;
}

inline bool is_valid_group_id(const std::string& id) noexcept {
    if (id.empty() || id.size() > 32u) return false;
    if (!std::isalpha(static_cast<unsigned char>(id[0]))) return false;
    for (char c : id) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (!std::isalnum(uc) && uc != '_') return false;
    }
    return true;
}

inline std::string item_table_name(const std::string& group_id) {
    return "cbg_" + group_id + "_item";
}

inline std::string mode_table_name(const std::string& group_id) {
    return "cbg_" + group_id + "_mode";
}

inline bool iequals_w(const std::wstring& a, const std::wstring& b) noexcept {
    if (a.size() != b.size()) return false;
    return _wcsicmp(a.c_str(), b.c_str()) == 0;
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

inline std::wstring utf8_to_wide(const std::string& u8) {
    if (u8.empty()) return {};
    const int need = MultiByteToWideChar(
        CP_UTF8, 0, u8.c_str(), static_cast<int>(u8.size()), nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, u8.c_str(), static_cast<int>(u8.size()), out.data(), need);
    return out;
}

inline std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20u) {
                    char buf[8]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

inline bool parse_hex4(const std::string& s, size_t pos, uint32_t& out) noexcept {
    if (pos + 4u > s.size()) return false;
    uint32_t v = 0;
    for (size_t i = 0; i < 4u; ++i) {
        const char c = s[pos + i];
        v <<= 4;
        if (c >= '0' && c <= '9')      v |= static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
        else return false;
    }
    out = v;
    return true;
}

inline void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

// Minimal, strict, crash-proof JSON reader helpers
struct JsonCursor {
    const std::string& src;
    size_t             pos = 0;

    void skip_ws() noexcept {
        while (pos < src.size()) {
            const char c = src[pos];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++pos;
            else break;
        }
    }

    bool consume(char ch) noexcept {
        skip_ws();
        if (pos < src.size() && src[pos] == ch) {
            ++pos;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (pos >= src.size() || src[pos] != '"') return false;
        ++pos;
        out.clear();
        while (pos < src.size()) {
            const char c = src[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= src.size()) return false;
                const char e = src[pos++];
                switch (e) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(src, pos, cp)) return false;
                        pos += 4u;
                        if (cp >= 0xD800u && cp <= 0xDBFFu &&
                            pos + 6u <= src.size() && src[pos] == '\\' && src[pos + 1] == 'u') {
                            uint32_t lo = 0;
                            if (parse_hex4(src, pos + 2u, lo) && lo >= 0xDC00u && lo <= 0xDFFFu) {
                                pos += 6u;
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (lo - 0xDC00u));
                            }
                        }
                        append_utf8_codepoint(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_int64(int64_t& out) noexcept {
        skip_ws();
        if (pos >= src.size()) return false;
        bool neg = false;
        if (src[pos] == '-') {
            neg = true;
            ++pos;
        }
        if (pos >= src.size() || !std::isdigit(static_cast<unsigned char>(src[pos]))) return false;
        int64_t v = 0;
        while (pos < src.size() && std::isdigit(static_cast<unsigned char>(src[pos]))) {
            const int d = src[pos++] - '0';
            if (v <= 900000000000000000LL) v = v * 10 + d;
        }
        out = neg ? -v : v;
        return true;
    }

    bool parse_bool(bool& out) noexcept {
        skip_ws();
        if (src.compare(pos, 4u, "true") == 0) {
            pos += 4u;
            out = true;
            return true;
        }
        if (src.compare(pos, 5u, "false") == 0) {
            pos += 5u;
            out = false;
            return true;
        }
        return false;
    }

    bool skip_value(int depth = 0) {
        if (depth > 16) return false;
        skip_ws();
        if (pos >= src.size()) return false;
        const char c = src[pos];
        if (c == '"') {
            std::string dummy;
            return parse_string(dummy);
        }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            for (;;) {
                std::string k;
                if (!parse_string(k) || !consume(':') || !skip_value(depth + 1)) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            for (;;) {
                if (!skip_value(depth + 1)) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        if (src.compare(pos, 4u, "true") == 0)  { pos += 4u; return true; }
        if (src.compare(pos, 5u, "false") == 0) { pos += 5u; return true; }
        if (src.compare(pos, 4u, "null") == 0)  { pos += 4u; return true; }
        // Number
        size_t start = pos;
        if (src[pos] == '-') ++pos;
        while (pos < src.size() && (std::isdigit(static_cast<unsigned char>(src[pos])) ||
                                    src[pos] == '.' || src[pos] == 'e' || src[pos] == 'E' ||
                                    src[pos] == '+' || src[pos] == '-')) {
            ++pos;
        }
        return pos > start;
    }
};

// Hotkey parser matching CSP-Turbo's standard format (e.g. "Ctrl+Alt+G", "Ctrl+Shift+F5")
inline ParsedCmdBarHotkey parse_cmdbar_hotkey(const wchar_t* text) noexcept {
    ParsedCmdBarHotkey hk{};
    if (!text || !text[0]) return hk;

    std::wstring s(text);
    size_t i = 0;
    while (i < s.size()) {
        size_t plus = s.find(L'+', i);
        std::wstring tok = (plus == std::wstring::npos) ? s.substr(i) : s.substr(i, plus - i);
        tok = trim_ws(tok);
        i = (plus == std::wstring::npos) ? s.size() : (plus + 1u);
        if (tok.empty()) continue;

        if (_wcsicmp(tok.c_str(), L"Ctrl") == 0 || _wcsicmp(tok.c_str(), L"Control") == 0) {
            hk.ctrl = true;
        } else if (_wcsicmp(tok.c_str(), L"Shift") == 0) {
            hk.shift = true;
        } else if (_wcsicmp(tok.c_str(), L"Alt") == 0) {
            hk.alt = true;
        } else if (tok.size() == 1u) {
            const wchar_t c = static_cast<wchar_t>(towupper(tok[0]));
            if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9')) {
                hk.vk = static_cast<uint32_t>(c);
            } else if (c == L'[') {
                hk.vk = VK_OEM_4;
            } else if (c == L']') {
                hk.vk = VK_OEM_6;
            } else if (c == L'`' || c == L'~') {
                hk.vk = VK_OEM_3;
            }
        } else if ((tok[0] == L'F' || tok[0] == L'f') && tok.size() <= 3u) {
            const int fn = _wtoi(tok.c_str() + 1);
            if (fn >= 1 && fn <= 24) {
                hk.vk = static_cast<uint32_t>(VK_F1 + fn - 1);
            }
        } else if (_wcsicmp(tok.c_str(), L"Home") == 0)      { hk.vk = VK_HOME; }
        else if (_wcsicmp(tok.c_str(), L"End") == 0)         { hk.vk = VK_END; }
        else if (_wcsicmp(tok.c_str(), L"Insert") == 0)      { hk.vk = VK_INSERT; }
        else if (_wcsicmp(tok.c_str(), L"PgUp") == 0)        { hk.vk = VK_PRIOR; }
        else if (_wcsicmp(tok.c_str(), L"PgDn") == 0)        { hk.vk = VK_NEXT; }
        else if (_wcsicmp(tok.c_str(), L"Backspace") == 0)   { hk.vk = VK_BACK; }
        else if (_wcsicmp(tok.c_str(), L"Tab") == 0)         { hk.vk = VK_TAB; }
    }

    hk.valid = (hk.vk != 0);
    return hk;
}

inline bool match_cmdbar_hotkey(
    const ParsedCmdBarHotkey& hk,
    uint32_t                  vk,
    bool                      ctrl,
    bool                      shift,
    bool                      alt
) noexcept {
    return hk.valid && vk == hk.vk && ctrl == hk.ctrl && shift == hk.shift && alt == hk.alt;
}

inline int32_t scale_px(int32_t px, uint32_t dpi) noexcept {
    if (dpi == 0u || dpi == 96u) return px;
    return static_cast<int32_t>(std::lround(static_cast<double>(px) * static_cast<double>(dpi) / 96.0));
}

inline int32_t compute_pill_width(const std::wstring& active_name, uint32_t dpi) noexcept {
    // Compact estimation in logical px so PlaceButtons reserve width is deterministic without needing an HDC
    const int32_t chars = static_cast<int32_t>(std::min<size_t>(active_name.size(), 18u));
    const int32_t logical_w = std::clamp(38 + chars * 7, kMinPillWBase, kMaxPillWBase);
    return scale_px(logical_w, dpi);
}

inline int32_t compute_left_reserve_width(const std::wstring& active_name, uint32_t dpi) noexcept {
    return compute_pill_width(active_name, dpi) + scale_px(10, dpi);
}

// Pure geometry solver for the native Command Bar group switcher pill.
inline CmdBarPillPlacement compute_cmdbar_pill_placement(
    const RECT&         bar_rc,
    const RECT&         viewport_rc,
    int32_t             last_btn_right_client,
    const std::wstring& active_name,
    uint32_t            pill_pos,
    uint32_t            dpi,
    bool                bar_visible
) noexcept {
    CmdBarPillPlacement out{};
    if (!bar_visible) return out;

    RECT clip{};
    if (!IntersectRect(&clip, &bar_rc, &viewport_rc)) return out;
    const int32_t bar_w = clip.right - clip.left;
    const int32_t bar_h = clip.bottom - clip.top;
    if (bar_w < scale_px(100, dpi) || bar_h < scale_px(18, dpi)) return out;

    out.clip_rc = clip;
    const int32_t pad_x = scale_px(3, dpi);
    const int32_t pad_y = std::max<int32_t>(2, (bar_h - scale_px(24, dpi)) / 2);
    const int32_t pill_h = std::max<int32_t>(16, bar_h - pad_y * 2);
    int32_t pill_w = compute_pill_width(active_name, dpi);
    const int32_t max_allowed_w = std::max<int32_t>(scale_px(64, dpi), bar_w / 3);
    if (pill_w > max_allowed_w) pill_w = max_allowed_w;

    const int32_t top = clip.top + (bar_h - pill_h) / 2;
    const int32_t bot = top + pill_h;

    if (pill_pos == 0u) {
        // Left-anchored directly inside URToolBarView's reserved left slot (bar_rc.left..bar_rc.left+reserved)
        const int32_t left  = bar_rc.left + pad_x;
        const int32_t right = left + pill_w;
        out.pill_rc         = RECT{ left, top, right, bot };
        const int32_t sep_x = right + scale_px(4, dpi);
        out.sep_rc          = RECT{ sep_x, clip.top + scale_px(5, dpi), sep_x + 1, clip.bottom - scale_px(5, dpi) };
        out.reserved_left_w = pill_w + scale_px(10, dpi);
        out.needs_backdrop  = false;
        RECT vis_check{};
        out.visible = (IntersectRect(&vis_check, &out.pill_rc, &clip) != FALSE) &&
                      ((vis_check.right - vis_check.left) >= scale_px(28, dpi));
    } else {
        // Right-aligned on Command Bar viewport (or neatly after last button if there is ample empty room)
        const int32_t right_edge_left = clip.right - pad_x - pill_w;
        int32_t left = right_edge_left;
        if (last_btn_right_client > clip.left &&
            (last_btn_right_client + scale_px(8, dpi) + pill_w + pad_x) <= clip.right) {
            // Sit cleanly flush on the right edge with no overlap
            left = right_edge_left;
            out.needs_backdrop = false;
        } else {
            out.needs_backdrop = true;
        }
        out.pill_rc = RECT{ left, top, left + pill_w, bot };
        const int32_t sep_x = left - scale_px(4, dpi);
        out.sep_rc  = RECT{ sep_x, clip.top + scale_px(5, dpi), sep_x + 1, clip.bottom - scale_px(5, dpi) };
        out.reserved_left_w = 0;
        out.visible = (out.pill_rc.left >= clip.left && out.pill_rc.right <= clip.right);
    }
    return out;
}

inline CmdBarDropdownLayout compute_dropdown_layout(
    const std::vector<CommandBarGroupMeta>& groups,
    int32_t                                 active_index,
    const std::wstring&                     next_hotkey_label,
    uint32_t                                dpi
) {
    CmdBarDropdownLayout lay{};
    const int32_t pad_x     = scale_px(6, dpi);
    const int32_t header_h  = scale_px(24, dpi);
    const int32_t row_h     = scale_px(26, dpi);
    const int32_t action_h  = scale_px(24, dpi);
    const int32_t sep_gap   = scale_px(7, dpi);
    const int32_t bot_pad   = scale_px(6, dpi);

    int32_t max_chars = 16;
    for (const auto& g : groups) {
        max_chars = std::max<int32_t>(max_chars, static_cast<int32_t>(g.name.size()));
    }
    const int32_t width = scale_px(std::clamp(132 + max_chars * 6, 224, 300), dpi);
    lay.width    = width;
    lay.header_h = header_h;

    int32_t y = header_h + scale_px(3, dpi);
    for (size_t i = 0; i < groups.size(); ++i) {
        CmdBarDropdownRow r{};
        r.action      = CmdBarDropdownAction::SelectGroup;
        r.group_index = static_cast<int32_t>(i);
        r.label       = groups[i].name;
        if (groups[i].is_empty) {
            r.right_hint = L"Empty";
        } else if (groups[i].item_count > 0) {
            r.right_hint = std::to_wstring(groups[i].item_count);
        } else if (groups[i].id == "g1") {
            r.right_hint = L"Stock";
        } else if (groups[i].seeded) {
            r.right_hint = L"Empty";
        }
        r.is_active = (static_cast<int32_t>(i) == active_index);
        r.enabled   = true;
        r.rect      = RECT{ pad_x, y, width - pad_x, y + row_h };
        lay.rows.push_back(std::move(r));
        y += row_h;
    }

    auto add_action = [&](CmdBarDropdownAction act, const wchar_t* lbl, const wchar_t* hint, bool en, bool sep_before) {
        if (sep_before) y += sep_gap;
        CmdBarDropdownRow r{};
        r.action           = act;
        r.label            = lbl;
        r.right_hint       = hint ? hint : L"";
        r.enabled          = en;
        r.separator_before = sep_before;
        r.rect             = RECT{ pad_x, y, width - pad_x, y + action_h };
        lay.rows.push_back(std::move(r));
        y += action_h;
    };

    const bool can_add        = groups.size() < kMaxGroups;
    const bool multi          = groups.size() > 1u;
    const bool can_up         = multi && active_index > 0;
    const bool can_down       = multi && active_index >= 0 && (active_index + 1) < static_cast<int32_t>(groups.size());
    const bool active_is_stock = (active_index >= 0 &&
                                  static_cast<size_t>(active_index) < groups.size() &&
                                  groups[static_cast<size_t>(active_index)].id == "g1");
    const bool can_delete     = multi && !active_is_stock;

    (void)next_hotkey_label;
    add_action(CmdBarDropdownAction::NewEmptyGroup,   L"New Empty Group\x2026",     L"", can_add,  true);
    add_action(CmdBarDropdownAction::DuplicateActive, L"Duplicate Current\x2026",   L"", can_add,  false);
    add_action(CmdBarDropdownAction::RenameActive,    L"Rename Current\x2026",      L"", !groups.empty(), false);
    if (multi) {
        add_action(CmdBarDropdownAction::MoveActiveUp,   L"Move Current Up",   L"", can_up,   true);
        add_action(CmdBarDropdownAction::MoveActiveDown, L"Move Current Down", L"", can_down, false);
    }
    add_action(CmdBarDropdownAction::DeleteActive, L"Delete Current", active_is_stock ? L"Stock" : L"", can_delete, true);

    lay.height = y + bot_pad;
    return lay;
}

inline int32_t hit_test_dropdown_row(const CmdBarDropdownLayout& lay, int32_t x, int32_t y) noexcept {
    POINT pt{ x, y };
    for (size_t i = 0; i < lay.rows.size(); ++i) {
        if (PtInRect(&lay.rows[i].rect, pt)) {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

inline RECT clamp_popup_rect_to_work_area(int32_t desired_x, int32_t desired_y, int32_t w, int32_t h, const RECT& work) noexcept {
    int32_t x = desired_x;
    int32_t y = desired_y;
    if (x + w > work.right - 4)  x = work.right - 4 - w;
    if (x < work.left + 4)       x = work.left + 4;
    if (y + h > work.bottom - 4) y = work.bottom - 4 - h;
    if (y < work.top + 4)        y = work.top + 4;
    return RECT{ x, y, x + w, y + h };
}

static constexpr const char* kStockBackupItemTable = "cbg_stock_default_item";
static constexpr const char* kStockBackupModeTable = "cbg_stock_default_mode";

// Pure read-only SQLite schema probe: checks whether an existing SQLite DB buffer/file
// contains a CREATE TABLE entry for `table_name` in sqlite_master without write access.
inline bool sqlite_buffer_has_table_schema(const std::string& bytes, const char* table_name) noexcept {
    if (!table_name || !table_name[0]) return false;
    if (bytes.size() < 100u || std::memcmp(bytes.data(), "SQLite format 3\0", 16u) != 0) {
        return false;
    }
    const std::string t(table_name);
    const std::string pats[5] = {
        "CREATE TABLE " + t + "(",
        "CREATE TABLE " + t + " (",
        "CREATE TABLE \"" + t + "\"(",
        "CREATE TABLE \"" + t + "\" (",
        "CREATE TABLE [" + t + "]("
    };
    for (const auto& pat : pats) {
        if (bytes.find(pat) != std::string::npos) return true;
    }
    return false;
}

inline bool sqlite_file_has_table_schema(const std::wstring& db_path, const char* table_name) noexcept {
    if (db_path.empty() || !table_name || !table_name[0]) return false;
    HANDLE h = CreateFileW(
        db_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 100LL) {
        CloseHandle(h);
        return false;
    }
    const DWORD to_read = static_cast<DWORD>(std::min<int64_t>(sz.QuadPart, 512LL * 1024LL));
    std::string buf(to_read, '\0');
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf.data(), to_read, &got, nullptr);
    CloseHandle(h);
    if (!ok || got < 100u) return false;
    buf.resize(got);
    return sqlite_buffer_has_table_schema(buf, table_name);
}

enum class CmdBarPromptFocus : uint8_t {
    Edit   = 0,
    Ok     = 1,
    Cancel = 2,
};

enum class CmdBarPromptHit : int8_t {
    None       = -1,
    Ok         = 0,
    Cancel     = 1,
    CloseX     = 2,
    EditBox    = 3,
    TitleDrag  = 4,
    OkDisabled = 5,
};

struct CmdBarPromptLayout {
    int32_t cw       = 0;
    int32_t ch       = 0;
    int32_t title_h  = 0;
    int32_t footer_h = 0;
    int32_t x_btn_w  = 0;
    RECT    rc_titlebar{};
    RECT    rc_title_text{};
    RECT    rc_close{};
    RECT    rc_label{};
    RECT    rc_edit_box{};
    RECT    rc_edit_ctrl{};
    RECT    rc_hint{};
    RECT    rc_footer{};
    RECT    rc_ok{};
    RECT    rc_cancel{};
};

inline SIZE compute_name_prompt_size(uint32_t dpi) noexcept {
    return SIZE{ scale_px(364, dpi), scale_px(164, dpi) };
}

inline CmdBarPromptLayout compute_name_prompt_layout(
    int32_t  cw,
    int32_t  ch,
    int32_t  text_h,
    uint32_t dpi
) noexcept {
    CmdBarPromptLayout lay{};
    lay.cw       = std::max<int32_t>(1, cw);
    lay.ch       = std::max<int32_t>(1, ch);
    lay.title_h  = scale_px(26, dpi);
    lay.footer_h = scale_px(44, dpi);
    lay.x_btn_w  = scale_px(28, dpi);

    lay.rc_titlebar   = RECT{ 1, 1, lay.cw - 1, lay.title_h };
    lay.rc_close      = RECT{ lay.cw - lay.x_btn_w, 1, lay.cw - 1, lay.title_h };
    lay.rc_title_text = RECT{ scale_px(10, dpi), 1, std::max<int32_t>(scale_px(20, dpi), lay.rc_close.left - scale_px(6, dpi)), lay.title_h };

    const int32_t pad_x  = scale_px(16, dpi);
    const int32_t lbl_y  = lay.title_h + scale_px(13, dpi);
    const int32_t lbl_h  = scale_px(18, dpi);
    lay.rc_label         = RECT{ pad_x, lbl_y, lay.cw - pad_x, lbl_y + lbl_h };

    const int32_t box_y  = lay.rc_label.bottom + scale_px(6, dpi);
    const int32_t box_h  = scale_px(26, dpi);
    lay.rc_edit_box      = RECT{ pad_x, box_y, lay.cw - pad_x, box_y + box_h };

    const int32_t h_pad  = scale_px(7, dpi);
    const int32_t inner_h = std::max<int32_t>(10, box_h - 4);
    const int32_t eff_th = std::clamp<int32_t>(text_h > 0 ? text_h : scale_px(15, dpi), scale_px(11, dpi), inner_h);
    const int32_t ctrl_y = lay.rc_edit_box.top + (box_h - eff_th) / 2;
    lay.rc_edit_ctrl     = RECT{
        lay.rc_edit_box.left + h_pad,
        ctrl_y,
        std::max<int32_t>(lay.rc_edit_box.left + h_pad + 16, lay.rc_edit_box.right - h_pad),
        ctrl_y + eff_th
    };

    const int32_t hint_y = lay.rc_edit_box.bottom + scale_px(5, dpi);
    const int32_t hint_h = scale_px(16, dpi);
    lay.rc_hint          = RECT{ pad_x, hint_y, lay.cw - pad_x, hint_y + hint_h };

    lay.rc_footer        = RECT{ 1, lay.ch - lay.footer_h, lay.cw - 1, lay.ch - 1 };

    const int32_t bw     = scale_px(78, dpi);
    const int32_t bh     = scale_px(26, dpi);
    const int32_t bgap   = scale_px(8, dpi);
    const int32_t rpad   = scale_px(14, dpi);
    const int32_t by     = lay.ch - lay.footer_h + (lay.footer_h - bh) / 2;
    lay.rc_cancel        = RECT{ lay.cw - rpad - bw, by, lay.cw - rpad, by + bh };
    lay.rc_ok            = RECT{ lay.rc_cancel.left - bgap - bw, by, lay.rc_cancel.left - bgap, by + bh };
    return lay;
}

inline RECT compute_centered_dialog_rect(
    const RECT& owner_rc,
    int32_t     dlg_w,
    int32_t     dlg_h,
    const RECT& work_rc
) noexcept {
    const int32_t cx = (owner_rc.left + owner_rc.right) / 2;
    const int32_t cy = (owner_rc.top + owner_rc.bottom) / 2;
    const int32_t margin = 12;
    const int32_t min_x = work_rc.left + margin;
    const int32_t max_x = std::max<int32_t>(min_x, work_rc.right - dlg_w - margin);
    const int32_t min_y = work_rc.top + margin;
    const int32_t max_y = std::max<int32_t>(min_y, work_rc.bottom - dlg_h - margin);
    const int32_t x = std::clamp<int32_t>(cx - dlg_w / 2, min_x, max_x);
    const int32_t y = std::clamp<int32_t>(cy - dlg_h / 2, min_y, max_y);
    return RECT{ x, y, x + dlg_w, y + dlg_h };
}

inline CmdBarPromptFocus cycle_prompt_focus(
    CmdBarPromptFocus cur,
    int32_t           dir,
    bool              can_accept
) noexcept {
    if (dir >= 0) {
        switch (cur) {
            case CmdBarPromptFocus::Edit:   return can_accept ? CmdBarPromptFocus::Ok : CmdBarPromptFocus::Cancel;
            case CmdBarPromptFocus::Ok:     return CmdBarPromptFocus::Cancel;
            case CmdBarPromptFocus::Cancel: return CmdBarPromptFocus::Edit;
        }
    } else {
        switch (cur) {
            case CmdBarPromptFocus::Edit:   return CmdBarPromptFocus::Cancel;
            case CmdBarPromptFocus::Cancel: return can_accept ? CmdBarPromptFocus::Ok : CmdBarPromptFocus::Edit;
            case CmdBarPromptFocus::Ok:     return CmdBarPromptFocus::Edit;
        }
    }
    return CmdBarPromptFocus::Edit;
}

inline CmdBarPromptHit hit_test_name_prompt(
    const CmdBarPromptLayout& lay,
    int32_t                   x,
    int32_t                   y,
    bool                      can_accept
) noexcept {
    POINT pt{ x, y };
    if (PtInRect(&lay.rc_close, pt)) return CmdBarPromptHit::CloseX;
    if (PtInRect(&lay.rc_titlebar, pt)) return CmdBarPromptHit::TitleDrag;
    if (PtInRect(&lay.rc_ok, pt)) return can_accept ? CmdBarPromptHit::Ok : CmdBarPromptHit::OkDisabled;
    if (PtInRect(&lay.rc_cancel, pt)) return CmdBarPromptHit::Cancel;
    if (PtInRect(&lay.rc_edit_box, pt)) return CmdBarPromptHit::EditBox;
    return CmdBarPromptHit::None;
}

struct CmdBarCtrlBackspaceRange {
    uint32_t start = 0;
    uint32_t end   = 0;
};

inline CmdBarCtrlBackspaceRange compute_ctrl_backspace_range(
    const std::wstring& text,
    uint32_t            caret
) noexcept {
    const uint32_t end = std::min<uint32_t>(caret, static_cast<uint32_t>(text.size()));
    uint32_t pos = end;
    while (pos > 0u && std::iswspace(text[pos - 1u])) --pos;
    if (pos > 0u) {
        const bool is_word = std::iswalnum(text[pos - 1u]) != 0 || text[pos - 1u] == L'_';
        while (pos > 0u) {
            const wchar_t c = text[pos - 1u];
            if (std::iswspace(c)) break;
            const bool cw = std::iswalnum(c) != 0 || c == L'_';
            if (cw != is_word) break;
            --pos;
        }
    }
    return CmdBarCtrlBackspaceRange{ pos, end };
}

struct CmdBarPromptValidation {
    bool         can_accept   = false;
    bool         is_error     = false;
    bool         is_duplicate = false;
    std::wstring sanitized;
    std::wstring hint;
};

} // namespace cmdbar_groups_util

// ============================================================================
// Pure In-Memory & Manifest Group Store (100% Unit-Testable Without CSP)
// ============================================================================
class CommandBarGroupStore {
public:
    void clear() {
        groups_.clear();
        active_index_  = -1;
        next_group_id_ = 1u;
        dirty_         = false;
        suspended_active_id_.clear();
    }

    const std::string& suspended_active_id() const noexcept { return suspended_active_id_; }
    void set_suspended_active_id(const std::string& id) {
        if (suspended_active_id_ != id) {
            suspended_active_id_ = id;
            dirty_ = true;
        }
    }
    void clear_suspended_active_id() {
        if (!suspended_active_id_.empty()) {
            suspended_active_id_.clear();
            dirty_ = true;
        }
    }

    static bool is_stock_default_id(const std::string& id) noexcept {
        return id == "g1";
    }

    bool is_stock_default_index(int32_t index) const noexcept {
        if (index < 0 || static_cast<size_t>(index) >= groups_.size()) return false;
        return is_stock_default_id(groups_[static_cast<size_t>(index)].id);
    }

    // Re-inserts Stock Default ("g1") at index 0 if missing from the manifest,
    // shifting active_index_ by +1 so the active user group stays selected until switch/Stock toggle.
    // Pass item_count < 0 when recovered from DB before counting rows (keeps is_empty=false).
    bool insert_stock_default_at_front(
        const std::wstring& name       = L"Default",
        int32_t             item_count = -1,
        bool                seeded     = true
    ) {
        if (find_index_by_id("g1") >= 0) return false;
        if (groups_.size() >= cmdbar_groups_util::kMaxGroups) return false;
        CommandBarGroupMeta g{};
        g.id         = "g1";
        g.name       = make_unique_name(name.empty() ? L"Default" : name);
        g.item_count = (item_count > 0) ? item_count : 0;
        g.seeded     = seeded;
        g.is_empty   = (item_count == 0);
        groups_.insert(groups_.begin(), std::move(g));
        if (active_index_ >= 0) ++active_index_;
        else active_index_ = 0;
        if (next_group_id_ <= 1u) next_group_id_ = 2u;
        dirty_ = true;
        return true;
    }

    int32_t find_stock_default_index() const noexcept {
        if (groups_.empty()) return -1;
        const int32_t g1 = find_index_by_id("g1");
        if (g1 >= 0) return g1;
        for (size_t i = 0; i < groups_.size(); ++i) {
            if (cmdbar_groups_util::iequals_w(groups_[i].name, L"Default") ||
                cmdbar_groups_util::iequals_w(groups_[i].name, L"Group 1")) {
                return static_cast<int32_t>(i);
            }
        }
        return 0;
    }

    const std::vector<CommandBarGroupMeta>& groups() const noexcept { return groups_; }
    size_t count() const noexcept { return groups_.size(); }
    int32_t active_index() const noexcept { return active_index_; }
    uint32_t next_group_id() const noexcept { return next_group_id_; }
    bool is_dirty() const noexcept { return dirty_; }
    void clear_dirty() noexcept { dirty_ = false; }

    const CommandBarGroupMeta* active_group() const noexcept {
        if (active_index_ < 0 || static_cast<size_t>(active_index_) >= groups_.size()) return nullptr;
        return &groups_[static_cast<size_t>(active_index_)];
    }

    CommandBarGroupMeta* active_group_mut() noexcept {
        if (active_index_ < 0 || static_cast<size_t>(active_index_) >= groups_.size()) return nullptr;
        return &groups_[static_cast<size_t>(active_index_)];
    }

    int32_t find_index_by_id(const std::string& id) const noexcept {
        for (size_t i = 0; i < groups_.size(); ++i) {
            if (groups_[i].id == id) return static_cast<int32_t>(i);
        }
        return -1;
    }

    bool name_exists(const std::wstring& name, int32_t exclude_index = -1) const noexcept {
        for (size_t i = 0; i < groups_.size(); ++i) {
            if (static_cast<int32_t>(i) == exclude_index) continue;
            if (cmdbar_groups_util::iequals_w(groups_[i].name, name)) return true;
        }
        return false;
    }

    std::wstring make_unique_name(const std::wstring& base_raw, int32_t exclude_index = -1) const {
        const std::wstring base = cmdbar_groups_util::sanitize_group_name(base_raw, L"Group");
        if (!name_exists(base, exclude_index)) return base;
        for (int n = 2; n <= 999; ++n) {
            const std::wstring suffix = L" (" + std::to_wstring(n) + L")";
            std::wstring stem = base;
            if (stem.size() + suffix.size() > cmdbar_groups_util::kMaxGroupNameLen) {
                stem.resize(cmdbar_groups_util::kMaxGroupNameLen - suffix.size());
                stem = cmdbar_groups_util::trim_ws(stem);
            }
            const std::wstring cand = stem + suffix;
            if (!name_exists(cand, exclude_index)) return cand;
        }
        return base;
    }

    std::string allocate_next_id() {
        for (uint32_t guard = 0; guard < 10000u; ++guard) {
            const std::string cand = "g" + std::to_string(next_group_id_++);
            if (find_index_by_id(cand) < 0) return cand;
        }
        return "g_extra";
    }

    // Ensures at least one default group exists (auto-seeded from live Command Bar on first run).
    bool ensure_default_group(int32_t live_item_count, const wchar_t* default_name = L"Group 1") {
        if (!groups_.empty()) {
            if (active_index_ < 0 || static_cast<size_t>(active_index_) >= groups_.size()) {
                active_index_ = 0;
                dirty_ = true;
            }
            return false;
        }
        CommandBarGroupMeta g{};
        g.id         = allocate_next_id();
        g.name       = make_unique_name(default_name ? default_name : L"Group 1");
        g.item_count = std::max<int32_t>(0, live_item_count);
        g.seeded     = false;
        g.is_empty   = (live_item_count == 0);
        groups_.push_back(std::move(g));
        active_index_ = 0;
        dirty_ = true;
        return true;
    }

    int32_t add_group(const std::wstring& requested_name, int32_t item_count, bool is_empty, bool seeded) {
        if (groups_.size() >= cmdbar_groups_util::kMaxGroups) return -1;
        CommandBarGroupMeta g{};
        g.id         = allocate_next_id();
        g.name       = make_unique_name(requested_name);
        g.item_count = std::max<int32_t>(0, item_count);
        g.seeded     = seeded;
        g.is_empty   = is_empty;
        groups_.push_back(std::move(g));
        if (active_index_ < 0) active_index_ = 0;
        dirty_ = true;
        return static_cast<int32_t>(groups_.size() - 1u);
    }

    bool rename_group(int32_t index, const std::wstring& requested_name) {
        if (index < 0 || static_cast<size_t>(index) >= groups_.size()) return false;
        const std::wstring uniq = make_unique_name(requested_name, index);
        if (groups_[static_cast<size_t>(index)].name == uniq) return true;
        groups_[static_cast<size_t>(index)].name = uniq;
        dirty_ = true;
        return true;
    }

    bool delete_group(int32_t index, std::string* out_deleted_id = nullptr) {
        if (groups_.size() <= 1u) return false; // Never delete the final remaining group
        if (index < 0 || static_cast<size_t>(index) >= groups_.size()) return false;
        if (is_stock_default_index(index)) return false; // Never delete Stock Default (g1)
        if (out_deleted_id) *out_deleted_id = groups_[static_cast<size_t>(index)].id;
        if (groups_[static_cast<size_t>(index)].id == suspended_active_id_) {
            suspended_active_id_.clear();
        }
        groups_.erase(groups_.begin() + index);
        if (active_index_ == index) {
            active_index_ = std::min<int32_t>(index, static_cast<int32_t>(groups_.size() - 1u));
        } else if (active_index_ > index) {
            --active_index_;
        }
        dirty_ = true;
        return true;
    }

    bool move_group(int32_t index, int32_t delta) {
        if (index < 0 || static_cast<size_t>(index) >= groups_.size()) return false;
        const int32_t dst = index + delta;
        if (dst < 0 || static_cast<size_t>(dst) >= groups_.size() || dst == index) return false;
        std::swap(groups_[static_cast<size_t>(index)], groups_[static_cast<size_t>(dst)]);
        if (active_index_ == index)      active_index_ = dst;
        else if (active_index_ == dst)   active_index_ = index;
        dirty_ = true;
        return true;
    }

    bool set_active_index(int32_t index) noexcept {
        if (index < 0 || static_cast<size_t>(index) >= groups_.size()) return false;
        if (active_index_ != index) {
            active_index_ = index;
            dirty_ = true;
        }
        return true;
    }

    int32_t next_cycle_index(int32_t delta = 1) const noexcept {
        if (groups_.empty()) return -1;
        const int32_t n = static_cast<int32_t>(groups_.size());
        const int32_t cur = (active_index_ >= 0 && active_index_ < n) ? active_index_ : 0;
        int32_t nxt = (cur + delta) % n;
        if (nxt < 0) nxt += n;
        return nxt;
    }

    void update_active_meta(int32_t item_count, bool seeded) noexcept {
        if (auto* g = active_group_mut()) {
            const int32_t clamped = std::max<int32_t>(0, item_count);
            const bool empty_now  = (clamped == 0);
            if (g->item_count != clamped || g->seeded != seeded || g->is_empty != empty_now) {
                g->item_count = clamped;
                g->seeded     = seeded;
                g->is_empty   = empty_now;
                dirty_        = true;
            }
        }
    }

    std::string serialize_json() const {
        std::string out;
        out.reserve(256u + groups_.size() * 96u);
        const std::string active_id = active_group() ? active_group()->id : "";
        out += "{\n";
        out += "  \"version\": 1,\n";
        out += "  \"next_group_id\": " + std::to_string(next_group_id_) + ",\n";
        out += "  \"active_id\": \"" + cmdbar_groups_util::json_escape(active_id) + "\",\n";
        if (!suspended_active_id_.empty()) {
            out += "  \"suspended_active_id\": \"" + cmdbar_groups_util::json_escape(suspended_active_id_) + "\",\n";
        }
        out += "  \"groups\": [\n";
        for (size_t i = 0; i < groups_.size(); ++i) {
            const auto& g = groups_[i];
            out += "    { \"id\": \"" + cmdbar_groups_util::json_escape(g.id) +
                   "\", \"name\": \"" + cmdbar_groups_util::json_escape(cmdbar_groups_util::wide_to_utf8(g.name)) +
                   "\", \"item_count\": " + std::to_string(g.item_count) +
                   ", \"seeded\": " + (g.seeded ? "true" : "false") +
                   ", \"is_empty\": " + (g.is_empty ? "true" : "false") + " }";
            if (i + 1u < groups_.size()) out += ",";
            out += "\n";
        }
        out += "  ]\n";
        out += "}\n";
        return out;
    }

    bool deserialize_json(const std::string& json) {
        cmdbar_groups_util::JsonCursor cur{ json, 0 };
        if (!cur.consume('{')) return false;

        uint32_t                         parsed_next_id = 1u;
        std::string                      parsed_active_id;
        std::string                      parsed_suspended_id;
        std::vector<CommandBarGroupMeta> parsed_groups;
        bool                             saw_groups_field = false;

        if (!cur.consume('}')) {
            for (;;) {
                std::string key;
                if (!cur.parse_string(key) || !cur.consume(':')) return false;

                if (key == "next_group_id") {
                    int64_t v = 1;
                    if (!cur.parse_int64(v)) return false;
                    if (v >= 1 && v <= 1000000) parsed_next_id = static_cast<uint32_t>(v);
                } else if (key == "active_id") {
                    if (!cur.parse_string(parsed_active_id)) return false;
                } else if (key == "suspended_active_id") {
                    if (!cur.parse_string(parsed_suspended_id)) return false;
                } else if (key == "groups") {
                    saw_groups_field = true;
                    if (!cur.consume('[')) return false;
                    if (!cur.consume(']')) {
                        for (;;) {
                            if (!cur.consume('{')) return false;
                            CommandBarGroupMeta g{};
                            if (!cur.consume('}')) {
                                for (;;) {
                                    std::string gk;
                                    if (!cur.parse_string(gk) || !cur.consume(':')) return false;
                                    if (gk == "id") {
                                        if (!cur.parse_string(g.id)) return false;
                                    } else if (gk == "name") {
                                        std::string u8;
                                        if (!cur.parse_string(u8)) return false;
                                        g.name = cmdbar_groups_util::utf8_to_wide(u8);
                                    } else if (gk == "item_count") {
                                        int64_t v = 0;
                                        if (!cur.parse_int64(v)) return false;
                                        g.item_count = static_cast<int32_t>(std::clamp<int64_t>(v, 0, 10000));
                                    } else if (gk == "seeded") {
                                        if (!cur.parse_bool(g.seeded)) return false;
                                    } else if (gk == "is_empty") {
                                        if (!cur.parse_bool(g.is_empty)) return false;
                                    } else {
                                        if (!cur.skip_value()) return false;
                                    }
                                    if (cur.consume('}')) break;
                                    if (!cur.consume(',')) return false;
                                }
                            }
                            if (cmdbar_groups_util::is_valid_group_id(g.id) &&
                                parsed_groups.size() < cmdbar_groups_util::kMaxGroups) {
                                bool dup_id = false;
                                for (const auto& ex : parsed_groups) {
                                    if (ex.id == g.id) { dup_id = true; break; }
                                }
                                if (!dup_id) {
                                    g.name = cmdbar_groups_util::sanitize_group_name(g.name, L"Group");
                                    parsed_groups.push_back(std::move(g));
                                }
                            }
                            if (cur.consume(']')) break;
                            if (!cur.consume(',')) return false;
                        }
                    }
                } else {
                    if (!cur.skip_value()) return false;
                }

                if (cur.consume('}')) break;
                if (!cur.consume(',')) return false;
            }
        }

        if (!saw_groups_field || parsed_groups.empty()) return false;

        // Deduplicate display names & ensure next_group_id stays strictly above any existing g<N>
        groups_.clear();
        next_group_id_ = parsed_next_id;
        for (auto& g : parsed_groups) {
            if (g.id.size() > 1u && g.id[0] == 'g') {
                bool all_digits = true;
                for (size_t k = 1u; k < g.id.size(); ++k) {
                    if (!std::isdigit(static_cast<unsigned char>(g.id[k]))) { all_digits = false; break; }
                }
                if (all_digits) {
                    const uint32_t num = static_cast<uint32_t>(std::strtoul(g.id.c_str() + 1, nullptr, 10));
                    if (num >= next_group_id_) next_group_id_ = num + 1u;
                }
            }
            g.name = make_unique_name(g.name);
            groups_.push_back(std::move(g));
        }

        active_index_ = find_index_by_id(parsed_active_id);
        if (active_index_ < 0) active_index_ = 0;
        suspended_active_id_.clear();
        if (!parsed_suspended_id.empty() && find_index_by_id(parsed_suspended_id) >= 0) {
            suspended_active_id_ = parsed_suspended_id;
        }
        dirty_ = false;
        return true;
    }

    bool save_manifest_file(const std::wstring& path) noexcept {
        if (path.empty()) return false;
        const std::string body = serialize_json();
        const std::wstring tmp = path + L".tmp";

        HANDLE h = CreateFileW(
            tmp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        DWORD written = 0;
        const BOOL ok = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
        CloseHandle(h);

        if (!ok || written != static_cast<DWORD>(body.size())) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        if (!MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            DeleteFileW(tmp.c_str());
            return false;
        }
        dirty_ = false;
        return true;
    }

    bool load_manifest_file(const std::wstring& path) {
        if (path.empty()) return false;
        HANDLE h = CreateFileW(
            path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (1LL << 20)) {
            CloseHandle(h);
            return false;
        }
        std::string buf(static_cast<size_t>(sz.QuadPart), '\0');
        DWORD nread = 0;
        const BOOL ok = ReadFile(h, buf.data(), static_cast<DWORD>(buf.size()), &nread, nullptr);
        CloseHandle(h);
        if (!ok || nread != static_cast<DWORD>(buf.size())) return false;
        return deserialize_json(buf);
    }

private:
    std::vector<CommandBarGroupMeta> groups_;
    int32_t                          active_index_  = -1;
    uint32_t                         next_group_id_ = 1u;
    bool                             dirty_         = false;
    std::string                      suspended_active_id_;
};

namespace cmdbar_groups_util {

inline CmdBarPromptValidation validate_group_name_input(
    const std::wstring&         raw,
    const CommandBarGroupStore* store         = nullptr,
    int32_t                     exclude_index = -1
) {
    CmdBarPromptValidation out{};
    std::wstring stripped;
    stripped.reserve(std::min(raw.size(), kMaxGroupNameLen));
    for (wchar_t ch : raw) {
        if (ch < 0x20 || ch == 0x7F) continue;
        stripped.push_back(ch);
        if (stripped.size() >= kMaxGroupNameLen) break;
    }
    stripped = trim_ws(stripped);
    if (stripped.empty()) {
        out.can_accept = false;
        out.is_error   = true;
        out.hint       = L"Enter a group name.";
        return out;
    }

    out.can_accept = true;
    out.sanitized  = stripped;
    if (store && store->name_exists(stripped, exclude_index)) {
        out.is_duplicate = true;
        const std::wstring resolved = store->make_unique_name(stripped, exclude_index);
        out.hint = L"Name in use \x2014 will save as \"" + resolved + L"\"";
    }
    return out;
}

} // namespace cmdbar_groups_util

// ============================================================================
// PART 2: Live CSP 5.2.1.0 Command Bar Groups Engine & Native-Themed UI
// ============================================================================

struct CmdBarBoostSharedPtr {
    void*    ptr  = nullptr;
    uint8_t* ctrl = nullptr;
};

// Exact CSP 5.2.1.0 hook function signatures
using ToolBarPlaceButtonsFn = int32_t*(__fastcall*)(
    void*          view,
    int32_t*       out_size,
    const int32_t* layout_rc,
    int32_t        btn_w,
    int32_t        btn_h,
    int32_t        apply,
    int32_t        arg6
);
using ToolBarModelNotifyChangedFn = void(__fastcall*)(void* model, int32_t flag, int32_t set_idx);
using ToolBarModelSaveDefaultFn   = void(__fastcall*)(void* model, int32_t only_if_dirty);

class CommandBarGroupsEngine {
public:
    using HudToastFn        = void(*)(const wchar_t* text, uint64_t duration_ms);
    using SoundChimeFn      = void(*)(bool is_switch);
    using RawSetClassLongFn = ULONG_PTR(WINAPI*)(HWND, int, LONG_PTR);

    using PWViewGetWinFn      = CmdBarBoostSharedPtr*(__fastcall*)(void* view, CmdBarBoostSharedPtr* out_sp);
    using PWViewLocRectFn     = void(__fastcall*)(void* view, int32_t* out_rect);
    using PWViewConvWinFn     = void(__fastcall*)(void* view, int32_t* out_win_rect, const int32_t* in_local_rect);
    using PWViewIsVisFn       = int32_t(__fastcall*)(void* view);
    using SpDtorFn            = void(__fastcall*)(CmdBarBoostSharedPtr* sp);
    using PWStrDefFn          = void*(__fastcall*)(void* s);
    using PWStrAsciiFn        = void*(__fastcall*)(void* s, const char* ascii);
    using PWStrUtf16Fn        = void*(__fastcall*)(void* s, const wchar_t* utf16, int32_t len);
    using PWStrDtorFn         = void(__fastcall*)(void* s);
    using PrefDbOpenPathFn    = CmdBarBoostSharedPtr*(__fastcall*)(CmdBarBoostSharedPtr* out_sp_db, const void* path_pwstr);
    using ModelLoadFromDbFn   = int32_t(__fastcall*)(void* model, CmdBarBoostSharedPtr* sp_db_byval, const void* item_tbl, const void* mode_tbl);
    using ModelSaveToDbFn     = void(__fastcall*)(void* model, CmdBarBoostSharedPtr* sp_db_byval, const void* item_tbl, const void* mode_tbl);
    using ModelClearSetsFn    = void(__fastcall*)(void* m_sets_vec);
    using ViewLayoutImplFn    = void(__fastcall*)(void* raw_view, int32_t flag);

    // Per-generation unique Win32 class names bound to THIS DLL generation's WndProc pointers.
    // Prevents hot-reloaded generations from inheriting an earlier generation's WndProc (which
    // would dereference shifted struct offsets and crash with 0xC0000005 on menu/prompt paint).
    static const wchar_t* menu_class_name() noexcept {
        static wchar_t s_cls[64]{};
        if (s_cls[0] == L'\0') {
            std::swprintf(s_cls, 64, L"CSPTurboCmdBarGroupMenu_%p",
                          reinterpret_cast<const void*>(&CommandBarGroupsEngine::menu_wnd_proc_static));
        }
        return s_cls;
    }

    static const wchar_t* prompt_class_name() noexcept {
        static wchar_t s_cls[64]{};
        if (s_cls[0] == L'\0') {
            std::swprintf(s_cls, 64, L"CSPTurboCmdBarNameDlg_%p",
                          reinterpret_cast<const void*>(&CommandBarGroupsEngine::prompt_wnd_proc_static));
        }
        return s_cls;
    }

    void init(uint8_t* exe_base) noexcept {
        exe_base_      = exe_base;
        shutting_down_.store(false, std::memory_order_release);
        cur_hand_      = LoadCursorA(nullptr, IDC_HAND);

        // Paths inside CSP-Turbo's writable data directory (skip in headless exe_base==nullptr tests
        // so unit tests can NEVER read or overwrite the user's live Command Bar Groups manifest/DB!)
        manifest_path_.clear();
        db_path_.clear();
        if (exe_base) {
            std::wstring ddir = paths::data_dir();
            if (!ddir.empty()) {
                CreateDirectoryW(ddir.c_str(), nullptr);
                manifest_path_ = ddir + L"\\csp_turbo_command_bar_groups.json";
                db_path_       = ddir + L"\\csp_turbo_command_bar_groups.db";
            }
        }

        if (exe_base) {
            fn_view_get_win_    = g_sym_table.helper_fn<PWViewGetWinFn>("PWView::GetRootView");
            fn_view_loc_rect_   = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
            fn_view_conv_win_   = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");
            fn_view_is_vis_     = g_sym_table.helper_fn<PWViewIsVisFn>("PWView::IsTreeVisible");
            fn_sp_dtor_         = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
            fn_pwstr_def_       = g_sym_table.helper_fn<PWStrDefFn>("PWString::CtorDefault");
            fn_pwstr_ascii_     = g_sym_table.helper_fn<PWStrAsciiFn>("PWString::CtorAscii");
            fn_pwstr_utf16_     = g_sym_table.helper_fn<PWStrUtf16Fn>("PWString::AssignUtf16");
            fn_pwstr_dtor_      = g_sym_table.helper_fn<PWStrDtorFn>("PWString::Dtor");

            fn_prefdb_open_     = g_sym_table.helper_fn<PrefDbOpenPathFn>("PWPrefDB::OpenByPath");
            fn_model_load_db_   = g_sym_table.helper_fn<ModelLoadFromDbFn>("URToolBarModel::LoadFromDB");
            fn_model_save_db_   = g_sym_table.helper_fn<ModelSaveToDbFn>("URToolBarModel::SaveToDB");
            fn_model_clear_     = g_sym_table.helper_fn<ModelClearSetsFn>("URToolBarModel::ClearSets");
            fn_view_layout_     = g_sym_table.helper_fn<ViewLayoutImplFn>("URToolBarView::LayoutButtonsImpl");

            vtbl_ctrl_          = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("URToolBarController"));
            vtbl_model_         = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("URToolBarModel"));
            vtbl_view_          = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("URToolBarView"));

            urapp_cmdbar_off_   = g_sym_table.struct_off("URApp.cmdbar_ctrl", 0x4E8u);
        }

        // Load existing manifest if present (live auto-seeding completes on first UI-thread resolve)
        if (!manifest_path_.empty()) {
            store_.load_manifest_file(manifest_path_);
            try_recover_missing_stock_default_from_db_file();
        }

        ensure_window_classes_registered();
    }

    void bind_trampolines(
        ToolBarModelNotifyChangedFn orig_notify_changed,
        ToolBarModelSaveDefaultFn   orig_save_default
    ) noexcept {
        fn_orig_notify_changed_ = orig_notify_changed;
        fn_orig_save_default_   = orig_save_default;
    }

    void bind_callbacks(
        HudToastFn        on_hud_toast,
        SoundChimeFn      on_sound_chime,
        RawSetClassLongFn raw_set_class_long
    ) noexcept {
        on_hud_toast_          = on_hud_toast;
        on_sound_chime_        = on_sound_chime;
        fn_raw_set_class_long_ = raw_set_class_long;
    }

    void shutdown() noexcept {
        shutting_down_.store(true, std::memory_order_release);
        close_menu();
        restore_hover_cursor();
        pill_hover_ = false;

        // Flush manifest if dirty
        if (store_.is_dirty() && !manifest_path_.empty()) {
            store_.save_manifest_file(manifest_path_);
        }

        // Restore unshifted Command Bar button layout cleanly before unload
        void* view = live_view_.load(std::memory_order_acquire);
        HWND  host = host_hwnd_.load(std::memory_order_acquire);
        const bool had_reserve = (last_reserved_left_w_.load(std::memory_order_relaxed) > 0);
        last_reserved_left_w_.store(0, std::memory_order_release);
        pill_valid_.store(false, std::memory_order_release);
        screen_bar_valid_.store(false, std::memory_order_release);

        if (had_reserve && view && fn_view_layout_) {
            trigger_view_relayout_seh(view);
        }
        if (host && IsWindow(host)) {
            InvalidateRect(host, &bar_rect_, FALSE);
        }

        release_db_handle_seh();
        destroy_cached_fonts();

        HINSTANCE hi = GetModuleHandleW(nullptr);
        UnregisterClassW(menu_class_name(), hi);
        UnregisterClassW(prompt_class_name(), hi);

        live_ctrl_.store(nullptr, std::memory_order_release);
        live_model_.store(nullptr, std::memory_order_release);
        live_view_.store(nullptr, std::memory_order_release);
        live_viewport_.store(nullptr, std::memory_order_release);
        host_hwnd_.store(nullptr, std::memory_order_release);
    }

    bool is_menu_open() const noexcept {
        return menu_hwnd_ != nullptr && IsWindow(menu_hwnd_);
    }

    // Status string for Window -> CSP Turbo Tools tab
    void get_status_text(wchar_t* out_buf, size_t cap) const noexcept {
        if (!out_buf || cap == 0u) return;
        const auto* g = store_.active_group();
        if (!g) {
            wcsncpy_s(out_buf, cap, L"Active: waiting for Command Bar", _TRUNCATE);
            return;
        }
        std::swprintf(
            out_buf, cap, L"Active: %ls (%d/%zu \x00B7 %d items)",
            g->name.c_str(),
            static_cast<int>(store_.active_index() + 1),
            store_.count(),
            static_cast<int>(g->item_count));
    }

    bool is_pill_valid() const noexcept { return pill_valid_.load(std::memory_order_acquire); }
    bool is_pill_hovered() const noexcept { return pill_hover_; }
    int32_t last_reserved_left_w() const noexcept { return last_reserved_left_w_.load(std::memory_order_acquire); }
    bool is_stock_reverted() const noexcept { return stock_reverted_; }
    const CommandBarGroupStore& store() const noexcept { return store_; }

    // Headless unit-test harness (zero CSP dependency)
    void test_bind_mock_csp(
        void*                       fake_view,
        void*                       fake_model,
        ViewLayoutImplFn            fn_layout,
        ModelLoadFromDbFn           fn_load_db,
        ModelSaveToDbFn             fn_save_db,
        ToolBarModelNotifyChangedFn fn_notify,
        ToolBarModelSaveDefaultFn   fn_save_def,
        PWStrAsciiFn                fn_pw_ascii,
        PWStrDtorFn                 fn_pw_dtor
    ) noexcept {
        manifest_path_.clear();
        db_path_.clear();
        live_view_.store(fake_view, std::memory_order_release);
        live_model_.store(fake_model, std::memory_order_release);
        vtbl_view_  = 0;
        vtbl_model_ = 0;
        fn_view_layout_         = fn_layout;
        fn_model_load_db_       = fn_load_db;
        fn_model_save_db_       = fn_save_db;
        fn_orig_notify_changed_ = fn_notify;
        fn_orig_save_default_   = fn_save_def;
        fn_pwstr_ascii_         = fn_pw_ascii;
        fn_pwstr_dtor_          = fn_pw_dtor;
        static uint8_t s_mock_ctrl[16]{};
        db_sp_.ptr  = reinterpret_cast<void*>(0x1234);
        db_sp_.ctrl = s_mock_ctrl;
    }
    CommandBarGroupStore& test_store_mut() noexcept { return store_; }
    void test_set_pill_active_for_test(bool valid, bool hovered) noexcept {
        pill_valid_.store(valid, std::memory_order_release);
        pill_hover_ = hovered;
    }
    void test_set_db_paths(const std::wstring& manifest_path, const std::wstring& db_path) {
        manifest_path_ = manifest_path;
        db_path_       = db_path;
        stock_backup_ensured_ = false;
    }
    bool test_try_recover_stock_from_db_file() noexcept {
        return try_recover_missing_stock_default_from_db_file();
    }
    using TestPromptReadyFn = void(*)(HWND dlg, HWND edit, const cmdbar_groups_util::CmdBarPromptLayout& lay, void* ctx);
    bool test_show_name_prompt_with_hook(
        HWND                owner,
        const wchar_t*      title,
        const wchar_t*      prompt_label,
        const std::wstring& initial_text,
        int32_t             exclude_index,
        std::wstring&       out_text,
        TestPromptReadyFn   on_ready,
        void*               on_ready_ctx,
        bool                headless_no_show = true
    ) noexcept {
        return show_name_prompt_dialog_impl(
            owner, title, prompt_label, initial_text, exclude_index, out_text,
            on_ready, on_ready_ctx, headless_no_show);
    }

    // Called when Turbo ON/OFF or Command Bar Groups settings change (must run on UI thread!)
    void on_settings_changed(const CommandBarGroupsConfig& cfg) noexcept {
        const bool     prev_enabled  = last_cfg_enabled_.exchange(cfg.enabled, std::memory_order_acq_rel);
        const uint32_t prev_pill_pos = last_cfg_pill_pos_.exchange(cfg.pill_pos, std::memory_order_acq_rel);

        if (!cfg.enabled) {
            close_menu();
            pill_hover_          = false;
            pill_click_consumed_ = false;
            restore_hover_cursor();

            void* view  = live_view_.load(std::memory_order_acquire);
            void* model = live_model_.load(std::memory_order_acquire);
            if (!view || !model) {
                resolve_live_objects_seh();
                view  = live_view_.load(std::memory_order_acquire);
                model = live_model_.load(std::memory_order_acquire);
            }

            // Capture bar host + rect BEFORE clearing pill_valid_ so repaint never silently no-ops
            HWND inv_host = host_hwnd_.load(std::memory_order_acquire);
            RECT inv_rc   = bar_rect_;
            if (view && (!inv_host || inv_rc.right <= inv_rc.left || inv_rc.bottom <= inv_rc.top)) {
                HWND qh = nullptr; RECT qrc{}; bool qvis = false;
                if (query_view_rect_seh(view, vtbl_view_, qh, qrc, qvis) && qh) {
                    inv_host = qh;
                    inv_rc   = qrc;
                    host_hwnd_.store(qh, std::memory_order_release);
                    bar_rect_ = qrc;
                }
            }

            const bool had_reserve = (last_reserved_left_w_.exchange(0, std::memory_order_acq_rel) > 0);
            pill_valid_.store(false, std::memory_order_release);
            screen_bar_valid_.store(false, std::memory_order_release);
            initial_relayout_done_      = false;
            last_relayout_want_reserve_ = 0;

            bool did_rebuild = false;
            const bool entering_stock = prev_enabled || !stock_reverted_;
            if (entering_stock && model && store_.count() > 0u) {
                if (prev_enabled) {
                    ensure_seeded_from_live_seh();
                    capture_live_to_active_group_seh(false);
                }

                int32_t stock_idx = store_.find_index_by_id("g1");
                const int32_t cur_idx = store_.active_index();

                if (stock_idx < 0) {
                    // Stock Default ("g1") was missing from manifest: recover directly from DB
                    // ("cbg_g1_item" or immutable "cbg_stock_default_item") and restore into live CSP!
                    const std::string outgoing_id = (cur_idx >= 0 && static_cast<size_t>(cur_idx) < store_.count())
                        ? store_.groups()[static_cast<size_t>(cur_idx)].id
                        : std::string();
                    if (recover_stock_default_from_db_into_live_seh(model)) {
                        const int32_t cnt = count_live_model_items_seh(model);
                        store_.insert_stock_default_at_front(L"Default", cnt, true);
                        if (!outgoing_id.empty() && outgoing_id != "g1") {
                            store_.set_suspended_active_id(outgoing_id);
                        }
                        store_.set_active_index(0);
                        store_.update_active_meta(cnt, true);
                        save_manifest_safe();
                        did_rebuild = true;
                        stock_idx = 0;
                    } else {
                        stock_idx = store_.find_stock_default_index();
                    }
                }

                if (!did_rebuild && stock_idx >= 0 && cur_idx >= 0 && cur_idx != stock_idx) {
                    const std::string outgoing_id = store_.groups()[static_cast<size_t>(cur_idx)].id;
                    const CommandBarGroupMeta stock_copy = store_.groups()[static_cast<size_t>(stock_idx)];
                    bool restored = apply_group_to_live_seh(stock_copy);
                    if (!restored && stock_copy.id == "g1") {
                        restored = recover_stock_default_from_db_into_live_seh(model);
                    }
                    if (restored) {
                        store_.set_suspended_active_id(outgoing_id);
                        store_.set_active_index(stock_idx);
                        const int32_t cnt = count_live_model_items_seh(model);
                        store_.update_active_meta(cnt, true);
                        ensure_stock_backup_saved_seh(model, cnt);
                        save_manifest_safe();
                        did_rebuild = true;
                    }
                } else if (!did_rebuild) {
                    if (store_.is_dirty()) save_manifest_safe();
                    // Already on Default group: still rebuild toolbar view so buttons slide back to x=0
                    // AND CSP's PWView offscreen background is marked completely dirty!
                    if (fn_orig_notify_changed_) {
                        did_rebuild = trigger_model_rebuild_only_seh(model);
                    }
                }
                stock_reverted_ = true;
            }

            if (view && fn_view_layout_ && (!did_rebuild || had_reserve)) {
                trigger_view_relayout_seh(view);
            }
            invalidate_bar_now(inv_host, inv_rc);
            return;
        }

        // cfg.enabled == true
        const bool re_enabling = !prev_enabled || stock_reverted_ || !store_.suspended_active_id().empty();
        const bool pos_changed = (prev_pill_pos != cfg.pill_pos);
        if (!re_enabling && !pos_changed) {
            return;
        }

        void* view  = live_view_.load(std::memory_order_acquire);
        void* model = live_model_.load(std::memory_order_acquire);
        if (!view || !model) {
            resolve_live_objects_seh();
            view  = live_view_.load(std::memory_order_acquire);
            model = live_model_.load(std::memory_order_acquire);
        }

        ensure_seeded_from_live_seh();

        if (re_enabling) {
            stock_reverted_ = false;
            if (!store_.suspended_active_id().empty()) {
                // Preserve any edits made to the Stock/Default Command Bar while Turbo was OFF!
                capture_live_to_active_group_seh(false);
                const int32_t resume_idx = store_.find_index_by_id(store_.suspended_active_id());
                store_.clear_suspended_active_id();
                if (resume_idx >= 0 && resume_idx != store_.active_index()) {
                    const CommandBarGroupMeta resume_copy = store_.groups()[static_cast<size_t>(resume_idx)];
                    if (apply_group_to_live_seh(resume_copy)) {
                        store_.set_active_index(resume_idx);
                        const int32_t cnt = count_live_model_items_seh(model);
                        store_.update_active_meta(cnt, true);
                    }
                }
                save_manifest_safe();
            }
        }

        initial_relayout_done_      = false;
        last_relayout_want_reserve_ = 0;

        if (pos_changed && model && fn_orig_notify_changed_) {
            trigger_model_rebuild_only_seh(model);
        }
        if (view && fn_view_layout_) {
            trigger_view_relayout_seh(view);
        }
        refresh_live_geometry(cfg);
        invalidate_bar_now(host_hwnd_.load(std::memory_order_acquire), bar_rect_);
    }

    // Called after URApp::ApplyWorkspace completes
    void on_workspace_applied(const CommandBarGroupsConfig& cfg) noexcept {
        try {
            (void)crash_shield_call(ShieldEngine::CommandBar, "cmdbar_workspace", [&]() {
                on_workspace_applied_impl(cfg);
            });
        } catch (...) {}
    }

    void on_workspace_applied_impl(const CommandBarGroupsConfig& cfg) noexcept {
        close_menu();
        screen_bar_valid_.store(false, std::memory_order_release);
        resolve_live_objects_seh();
        ensure_seeded_from_live_seh();
        if (cfg.enabled) {
            if (void* view = live_view_.load(std::memory_order_acquire)) {
                trigger_view_relayout_seh(view);
            }
        }
        invalidate_bar();
    }

    void invalidate_screen_rect() noexcept {
        screen_bar_valid_.store(false, std::memory_order_release);
    }

    // ------------------------------------------------------------------------
    // Hook 1: URToolBarView::PlaceButtons (RVA 0x1142690)
    // Reserves crisp left-side space for the Group Switcher pill when Mode == 0.
    // ------------------------------------------------------------------------
    static bool read_rect4_pod_seh(const int32_t* rc, int32_t out[4]) noexcept {
        if (!rc) return false;
        __try {
            out[0] = rc[0];
            out[1] = rc[1];
            out[2] = rc[2];
            out[3] = rc[3];
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void add_out_width_pod_seh(int32_t* out_size, int32_t delta) noexcept {
        if (!out_size) return;
        __try {
            out_size[0] += delta;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    int32_t* on_place_buttons(
        ToolBarPlaceButtonsFn         orig_fn,
        void*                         view,
        int32_t*                      out_size,
        const int32_t*                layout_rc,
        int32_t                       btn_w,
        int32_t                       btn_h,
        int32_t                       apply,
        int32_t                       arg6,
        const CommandBarGroupsConfig& cfg
    ) noexcept {
        // NOTE: Do NOT write last_cfg_enabled_ / last_cfg_pill_pos_ here! Those belong strictly
        // to on_settings_changed() so a pre-sync PlaceButtons call never clobbers prev_enabled!
        if (shutting_down_.load(std::memory_order_acquire) || !cfg.enabled || cfg.pill_pos != 0u ||
            !view || !layout_rc || CrashShieldRegistry::get().is_tripped(ShieldEngine::CommandBar)) {
            if (view && view == live_view_.load(std::memory_order_acquire)) {
                last_reserved_left_w_.store(0, std::memory_order_release);
            }
            return orig_fn(view, out_size, layout_rc, btn_w, btn_h, apply, arg6);
        }

        try {
            void* cmd_view = live_view_.load(std::memory_order_acquire);
            if (!cmd_view) {
                resolve_live_objects_seh();
                cmd_view = live_view_.load(std::memory_order_acquire);
            }

            if (view != cmd_view) {
                return orig_fn(view, out_size, layout_rc, btn_w, btn_h, apply, arg6);
            }

            ensure_seeded_from_live_seh();

            int32_t rc_copy[4]{};
            if (!read_rect4_pod_seh(layout_rc, rc_copy)) {
                return orig_fn(view, out_size, layout_rc, btn_w, btn_h, apply, arg6);
            }
            const int32_t rc_w = rc_copy[2] - rc_copy[0];
            const int32_t rc_h = rc_copy[3] - rc_copy[1];
            const uint32_t dpi = query_host_dpi();
            const int32_t min_bar_w = cmdbar_groups_util::scale_px(cmdbar_groups_util::kMinBarWidthForReserve, dpi);

            // Only reserve horizontal space on a wide horizontal top Command Bar
            if (rc_w < min_bar_w || rc_w <= rc_h) {
                last_reserved_left_w_.store(0, std::memory_order_release);
                return orig_fn(view, out_size, layout_rc, btn_w, btn_h, apply, arg6);
            }

            const std::wstring active_name = store_.active_group() ? store_.active_group()->name : std::wstring(L"Group 1");
            int32_t reserve_w = cmdbar_groups_util::compute_left_reserve_width(active_name, dpi);
            const int32_t max_reserve = rc_w / 3;
            if (reserve_w > max_reserve) reserve_w = max_reserve;

            int32_t shifted[4] = {
                rc_copy[0] + reserve_w,
                rc_copy[1],
                rc_copy[2],
                rc_copy[3]
            };

            int32_t* ret = orig_fn(view, out_size, shifted, btn_w, btn_h, apply, arg6);
            add_out_width_pod_seh(out_size, reserve_w);
            last_reserved_left_w_.store(reserve_w, std::memory_order_release);
            return ret;
        } catch (...) {
            return orig_fn(view, out_size, layout_rc, btn_w, btn_h, apply, arg6);
        }
    }

    // ------------------------------------------------------------------------
    // Hook 2: URToolBarModel::NotifyChanged (RVA 0x1138120) — post-call
    // Auto-captures live user edits to the Command Bar!
    // ------------------------------------------------------------------------
    void on_model_notify_changed_post(void* model, const CommandBarGroupsConfig& cfg) noexcept {
        if (!model || !cfg.enabled || shutting_down_.load(std::memory_order_acquire)) return;
        if (in_programmatic_switch_.load(std::memory_order_acquire)) return;

        void* cmd_model = live_model_.load(std::memory_order_acquire);
        if (!cmd_model) {
            resolve_live_objects_seh();
            cmd_model = live_model_.load(std::memory_order_acquire);
        }
        if (model != cmd_model) return;

        // Live user edit detected on the Command Bar: capture right into the active group!
        if (ensure_seeded_from_live_seh()) {
            capture_live_to_active_group_seh(true);
        }
        invalidate_bar();
    }

    // ------------------------------------------------------------------------
    // Hook 3: URToolBarModel::SaveDefault (RVA 0x11378F0) — post-call
    // Keeps active group snapshot in sync whenever CSP saves default.tlbr!
    // ------------------------------------------------------------------------
    void on_model_save_default_post(void* model, const CommandBarGroupsConfig& cfg) noexcept {
        if (!model || !cfg.enabled || shutting_down_.load(std::memory_order_acquire)) return;
        if (in_programmatic_switch_.load(std::memory_order_acquire)) return;

        void* cmd_model = live_model_.load(std::memory_order_acquire);
        if (!cmd_model) {
            resolve_live_objects_seh();
            cmd_model = live_model_.load(std::memory_order_acquire);
        }
        if (model != cmd_model) return;

        if (ensure_seeded_from_live_seh()) {
            capture_live_to_active_group_seh(false);
        }
    }

    // ------------------------------------------------------------------------
    // Cursor Override Integration (for iat_SetClassLongPtrW & iat_SetCursor)
    // ------------------------------------------------------------------------
    HCURSOR desired_cursor_for_hwnd(HWND hwnd, const POINT* opt_spt = nullptr) const noexcept {
        if (!last_cfg_enabled_.load(std::memory_order_acquire) ||
            shutting_down_.load(std::memory_order_acquire) ||
            !pill_valid_.load(std::memory_order_acquire)) return nullptr;
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host || (hwnd && hwnd != host && !IsChild(host, hwnd))) return nullptr;
        POINT spt{};
        if (opt_spt) spt = *opt_spt;
        else if (!GetCursorPos(&spt)) return nullptr;
        if (screen_bar_valid_.load(std::memory_order_acquire) && !is_screen_pt_near_bar(spt, 24)) {
            return nullptr;
        }
        if (is_cursor_on_host(host, spt)) {
            POINT cpt = spt;
            if (ScreenToClient(host, &cpt) && PtInRect(&pill_rc_, cpt)) {
                return cur_hand_;
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------------------
    // Fast 0-Syscall Spatial Blit Gate (for ScreenBlitOffscreenToHDC)
    // ------------------------------------------------------------------------
    bool needs_overlay_in_rect(
        HWND                          blit_hwnd,
        const RECT*                   blit_rc,
        const CommandBarGroupsConfig& cfg
    ) const noexcept {
        if (!blit_hwnd || !cfg.enabled || shutting_down_.load(std::memory_order_acquire)) return false;
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host) {
            // Allow first-time bootstrap paint to run draw_overlay once and discover live_view_
            return true;
        }
        if (blit_hwnd != host) return false;
        if (!pill_valid_.load(std::memory_order_acquire)) return true;
        if (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top) {
            RECT hit{};
            return IntersectRect(&hit, blit_rc, &bar_rect_) != FALSE;
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Native Command Bar Group Switcher Pill Paint Pass
    // Painted directly inside ScreenBlitOffscreenToHDC, clipped to Command Bar!
    // ------------------------------------------------------------------------
    void draw_overlay(
        HDC                           hdc,
        HWND                          blit_hwnd,
        const RECT*                   blit_rc,
        const CommandBarGroupsConfig& cfg
    ) noexcept {
        if (!hdc || !blit_hwnd || !cfg.enabled || shutting_down_.load(std::memory_order_acquire)) return;

        // Fast reject on non-host windows once host_hwnd_ is discovered
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (host && blit_hwnd != host) return;

        // 0-syscall spatial reject on canvas brush-dab blits that don't intersect the Command Bar!
        if (host && pill_valid_.load(std::memory_order_acquire) &&
            blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top) {
            RECT hit{};
            if (!IntersectRect(&hit, blit_rc, &bar_rect_)) return;
        }

        refresh_live_geometry(cfg);

        host = host_hwnd_.load(std::memory_order_acquire);
        if (!host || blit_hwnd != host || !pill_valid_.load(std::memory_order_acquire)) return;

        RECT eff_blit{};
        if (blit_rc && blit_rc->right > blit_rc->left && blit_rc->bottom > blit_rc->top) {
            eff_blit = *blit_rc;
        } else {
            GetClientRect(blit_hwnd, &eff_blit);
        }
        if (eff_blit.right <= eff_blit.left || eff_blit.bottom <= eff_blit.top) return;

        RECT clip{};
        if (!IntersectRect(&clip, &eff_blit, &pill_clip_rc_)) return;

        // Check whether pill or separator intersects clip
        RECT dirty_union{};
        UnionRect(&dirty_union, &pill_rc_, &sep_rc_);
        RECT hit{};
        if (!IntersectRect(&hit, &clip, &dirty_union)) return;

        draw_native_pill(hdc, clip);
    }

    // ------------------------------------------------------------------------
    // Input & Hotkey Handler (called from PreTranslateMessage on UI thread)
    // ------------------------------------------------------------------------
    bool handle_pretranslate_msg(
        MSG*                          msg,
        const CommandBarGroupsConfig& cfg,
        bool                          csp_modal_key_blocked
    ) noexcept {
        if (!msg || !cfg.enabled || shutting_down_.load(std::memory_order_acquire) ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::CommandBar)) {
            if (is_menu_open()) close_menu();
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_bar();
            }
            return false;
        }
        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::CommandBar, "cmdbar_pretranslate", [&]() {
            consumed = handle_pretranslate_msg_impl(msg, cfg, csp_modal_key_blocked);
        });
        return consumed;
    }

    bool handle_pretranslate_msg_impl(
        MSG*                          msg,
        const CommandBarGroupsConfig& cfg,
        bool                          csp_modal_key_blocked
    ) noexcept {
        if (!msg || !cfg.enabled || shutting_down_.load(std::memory_order_acquire)) {
            if (is_menu_open()) close_menu();
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_bar();
            }
            return false;
        }

        const UINT m = msg->message;

        // 1. Keyboard navigation when our dropdown menu is open
        if (is_menu_open()) {
            if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
                const uint32_t vk = static_cast<uint32_t>(msg->wParam);
                if (vk == VK_ESCAPE) {
                    close_menu();
                    return true;
                }
                if (vk == VK_UP) {
                    move_menu_highlight(-1);
                    return true;
                }
                if (vk == VK_DOWN) {
                    move_menu_highlight(+1);
                    return true;
                }
                if (vk == VK_RETURN) {
                    const int32_t idx = menu_hover_row_;
                    if (idx >= 0 && static_cast<size_t>(idx) < menu_layout_.rows.size()) {
                        execute_dropdown_row(idx, cfg);
                    } else {
                        close_menu();
                    }
                    return true;
                }
                if (vk >= '1' && vk <= '9') {
                    const int32_t gidx = static_cast<int32_t>(vk - '1');
                    if (gidx < static_cast<int32_t>(store_.count())) {
                        close_menu();
                        switch_to_group_index(gidx, cfg, true);
                        return true;
                    }
                }
            }
            // Clicking outside our popup menu closes it cleanly
            if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN ||
                m == WM_NCLBUTTONDOWN || m == 0x0246u /*WM_POINTERDOWN*/) {
                if (msg->hwnd != menu_hwnd_) {
                    // If clicking the pill itself, close and consume so it acts as a clean toggle
                    HWND host = host_hwnd_.load(std::memory_order_acquire);
                    bool on_pill = false;
                    if (host && pill_valid_.load(std::memory_order_acquire)) {
                        POINT cpt{};
                        if (!GetCursorPos(&cpt)) cpt = msg->pt;
                        ScreenToClient(host, &cpt);
                        on_pill = (PtInRect(&pill_rc_, cpt) != FALSE);
                    }
                    close_menu();
                    if (on_pill) {
                        pill_click_consumed_ = true;
                        last_pill_toggle_ms_ = GetTickCount64();
                        return true;
                    }
                }
            }
            if (m == 0x7FF0u /*WT_PACKET*/) {
                HWND host = host_hwnd_.load(std::memory_order_acquire);
                POINT spt{};
                if (GetCursorPos(&spt)) {
                    HWND under = WindowFromPoint(spt);
                    if (under && (under == menu_hwnd_ || IsChild(menu_hwnd_, under))) {
                        return true; // Prevent stray canvas marks when tapping dropdown rows with a Wintab stylus
                    }
                    if (host && pill_valid_.load(std::memory_order_acquire)) {
                        POINT cpt = spt;
                        ScreenToClient(host, &cpt);
                        if (PtInRect(&pill_rc_, cpt)) return true;
                    }
                }
            }
        }

        // 2. Configured Hotkeys (Cycle Next Group & optional Open Group Menu)
        // CRITICAL: Short-circuit non-key messages & empty hotkeys BEFORE GetFocus()/GetClassNameW()
        // so mouse/stylus/paint/timer messages incur ZERO Win32 kernel syscalls!
        if ((m == WM_KEYDOWN || m == WM_SYSKEYDOWN) && ((msg->lParam & (1LL << 30)) == 0) &&
            !csp_modal_key_blocked &&
            ((cfg.next_hotkey && cfg.next_hotkey[0] != L'\0') ||
             (cfg.menu_hotkey && cfg.menu_hotkey[0] != L'\0')) &&
            !is_csp_turbo_text_input_hwnd(GetFocus())) {
            const uint32_t vk = static_cast<uint32_t>(msg->wParam);
            const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
            const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;

            if (cfg.next_hotkey && cfg.next_hotkey[0] != L'\0') {
                const ParsedCmdBarHotkey hk = cmdbar_groups_util::parse_cmdbar_hotkey(cfg.next_hotkey);
                if (cmdbar_groups_util::match_cmdbar_hotkey(hk, vk, ctrl, shift, alt)) {
                    resolve_live_objects_seh();
                    ensure_seeded_from_live_seh();
                    if (store_.count() >= 2u) {
                        cycle_group(+1, cfg, true);
                    } else {
                        // Single group so far: open the menu so the user can immediately add a second group!
                        refresh_live_geometry(cfg);
                        toggle_menu(cfg);
                    }
                    return true;
                }
            }

            if (cfg.menu_hotkey && cfg.menu_hotkey[0] != L'\0') {
                const ParsedCmdBarHotkey hk = cmdbar_groups_util::parse_cmdbar_hotkey(cfg.menu_hotkey);
                if (cmdbar_groups_util::match_cmdbar_hotkey(hk, vk, ctrl, shift, alt)) {
                    resolve_live_objects_seh();
                    ensure_seeded_from_live_seh();
                    refresh_live_geometry(cfg);
                    toggle_menu(cfg);
                    return true;
                }
            }
        }

        // 3. Mouse & Stylus Hover / Click / Wheel directly on the Command Bar pill
        if (m == WM_LBUTTONUP || m == 0x0247u /*WM_POINTERUP*/) {
            if (pill_click_consumed_) {
                pill_click_consumed_ = false;
                return true;
            }
            return false;
        }

        if (m == WM_MOUSELEAVE) {
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_pill();
            }
            return false;
        }

        const bool is_wintab_pkt = (m == 0x7FF0u /*WT_PACKET*/);
        const bool is_move = (m == WM_MOUSEMOVE || m == 0x0245u /*WM_POINTERUPDATE*/ || is_wintab_pkt);
        const bool is_down = (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDOWN || m == 0x0246u /*WM_POINTERDOWN*/);
        if (!is_move && !is_down && m != WM_MOUSEWHEEL) {
            return false;
        }

        // Zero overhead while dragging/drawing with mouse/pen button held
        if (m == WM_MOUSEMOVE && (msg->wParam & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON)) != 0) {
            return false;
        }

        // 0-syscall screen-space proximity reject during canvas drawing/hover
        const bool have_msg_pt = (msg->pt.x != 0 || msg->pt.y != 0);
        if (screen_bar_valid_.load(std::memory_order_acquire) && have_msg_pt &&
            !is_screen_pt_near_bar(msg->pt, is_wintab_pkt ? 48 : 24)) {
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_pill();
            }
            return false;
        }

        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (!host || !pill_valid_.load(std::memory_order_acquire)) {
            const uint64_t now_boot = GetTickCount64();
            if ((now_boot - last_boot_probe_ms_) >= 250ULL) {
                last_boot_probe_ms_ = now_boot;
                refresh_live_geometry(cfg);
                host = host_hwnd_.load(std::memory_order_acquire);
            }
            if (!host || !pill_valid_.load(std::memory_order_acquire)) return false;
        }
        if (!is_wintab_pkt && msg->hwnd != host && !(IsWindow(host) && IsChild(host, msg->hwnd))) {
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_pill();
            }
            return false;
        }

        POINT spt{};
        if (!GetCursorPos(&spt)) spt = msg->pt;
        if (!is_cursor_on_host(host, spt)) {
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_pill();
            }
            return false;
        }

        POINT cpt = spt;
        ScreenToClient(host, &cpt);
        if (!PtInRect(&pill_rc_, cpt)) {
            if (pill_hover_) {
                pill_hover_ = false;
                restore_hover_cursor();
                invalidate_pill();
            }
            return false;
        }

        // Cursor is directly over our native Command Bar Group Switcher pill!
        if (is_move) {
            if (!pill_hover_) {
                pill_hover_ = true;
                invalidate_pill();
            }
            if (cur_hand_) {
                apply_hover_cursor(is_wintab_pkt ? host : msg->hwnd, cur_hand_);
                if (GetCursor() != cur_hand_) SetCursor(cur_hand_);
            }
            return true;
        }

        if (is_down) {
            const uint64_t now_t = GetTickCount64();
            pill_click_consumed_ = true;
            if (m != WM_LBUTTONDOWN || (now_t - last_pill_toggle_ms_) >= 40ULL) {
                last_pill_toggle_ms_ = now_t;
                refresh_live_geometry(cfg);
                toggle_menu(cfg);
            }
            return true;
        }

        if (m == WM_MOUSEWHEEL) {
            if (store_.count() >= 2u) {
                const int16_t delta = GET_WHEEL_DELTA_WPARAM(msg->wParam);
                cycle_group(delta > 0 ? -1 : +1, cfg, true);
                return true;
            }
            return true;
        }

        return false;
    }

    // ------------------------------------------------------------------------
    // Public Group Operations (callable from UI, Hotkeys, or Actions+)
    // ------------------------------------------------------------------------
    bool cycle_group(int32_t delta, const CommandBarGroupsConfig& cfg, bool show_toast) noexcept {
        if (store_.count() < 2u) return false;
        const int32_t next_idx = store_.next_cycle_index(delta);
        if (next_idx < 0 || next_idx == store_.active_index()) return false;
        return switch_to_group_index(next_idx, cfg, show_toast);
    }

    bool switch_to_group_index(int32_t target_index, const CommandBarGroupsConfig& cfg, bool show_toast) noexcept {
        if (target_index < 0 || static_cast<size_t>(target_index) >= store_.count()) return false;
        if (target_index == store_.active_index()) return true;
        if (!resolve_live_objects_seh()) return false;
        ensure_seeded_from_live_seh();

        // 1. Capture any uncommitted edits from the live Command Bar into the outgoing active group first!
        if (!capture_live_to_active_group_seh(true)) {
            return false;
        }

        // 2. Apply target group snapshot into live URToolBarModel & rebuild Command Bar view
        const CommandBarGroupMeta target_copy = store_.groups()[static_cast<size_t>(target_index)];
        if (!apply_group_to_live_seh(target_copy)) {
            return false;
        }

        // 3. Commit new active index, refresh exact item count, persist manifest
        store_.set_active_index(target_index);
        void* cur_model = live_model_.load(std::memory_order_acquire);
        const int32_t loaded_count = count_live_model_items_seh(cur_model);
        store_.update_active_meta(loaded_count, true);
        if (target_copy.id == "g1" && loaded_count > 0) {
            ensure_stock_backup_saved_seh(cur_model, loaded_count);
        }
        save_manifest_safe();

        // 4. Relayout buttons (pill width may change for longer/shorter group name) & repaint
        if (cfg.enabled && cfg.pill_pos == 0u) {
            if (void* view = live_view_.load(std::memory_order_acquire)) {
                trigger_view_relayout_seh(view);
            }
        }
        invalidate_bar();

        if (show_toast) {
            emit_switch_feedback(cfg);
        }
        return true;
    }

    bool open_dropdown_menu(const CommandBarGroupsConfig& cfg) noexcept {
        resolve_live_objects_seh();
        ensure_seeded_from_live_seh();
        refresh_live_geometry(cfg);
        if (!is_menu_open()) {
            show_menu(cfg);
        }
        return is_menu_open();
    }

private:
    // ------------------------------------------------------------------------
    // SEH-Guarded CSP 5.2.1.0 Live Object & DB Resolution
    // ------------------------------------------------------------------------
    static void sp_addref(uint8_t* ctrl) noexcept {
        if (ctrl) {
            InterlockedIncrement(reinterpret_cast<volatile LONG*>(ctrl + 8));
        }
    }

    void* get_ur_app_seh() const noexcept {
        if (!exe_base_) return nullptr;
        __try {
            const uint64_t rva = g_sym_table.global_rva("PWAppContextPtr");
            if (!rva) return nullptr;
            void* const* ctx_slot = reinterpret_cast<void* const*>(exe_base_ + rva);
            void* const app_ctx = ctx_slot ? *ctx_slot : nullptr;
            if (!app_ctx || reinterpret_cast<uintptr_t>(app_ctx) < 0x10000ULL) return nullptr;
            void* const ur_app = *reinterpret_cast<void* const*>(app_ctx);
            if (!ur_app || reinterpret_cast<uintptr_t>(ur_app) < 0x10000ULL) return nullptr;
            return ur_app;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    void* find_view_by_vtbl_seh(void* view, uint64_t target_vtbl, int depth, void** out_parent_viewport) const noexcept {
        if (!view || !target_vtbl || depth > 5) return nullptr;
        __try {
            if (*reinterpret_cast<const uint64_t*>(view) == target_vtbl) return view;
            const auto* vb   = reinterpret_cast<const uint8_t*>(view);
            const auto* head = *reinterpret_cast<const uint8_t* const*>(vb + 0x38);
            if (!head) return nullptr;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
            int guard = 0;
            while (cur && cur != head && guard < 64) {
                ++guard;
                void* child = *reinterpret_cast<void* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child) continue;
                if (*reinterpret_cast<const uint64_t*>(child) == target_vtbl) {
                    if (out_parent_viewport) *out_parent_viewport = view;
                    return child;
                }
                if (void* nested = find_view_by_vtbl_seh(child, target_vtbl, depth + 1, out_parent_viewport)) {
                    return nested;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return nullptr;
    }

    bool resolve_live_objects_seh() noexcept {
        void* ur_app = get_ur_app_seh();
        if (!ur_app || !vtbl_ctrl_ || !vtbl_model_ || !vtbl_view_) return false;

        __try {
            const auto* app_b = reinterpret_cast<const uint8_t*>(ur_app);
            void* ctrl = *reinterpret_cast<void* const*>(app_b + urapp_cmdbar_off_);
            if (!ctrl || reinterpret_cast<uintptr_t>(ctrl) < 0x10000ULL) return false;
            if (*reinterpret_cast<const uint64_t*>(ctrl) != vtbl_ctrl_) return false;
            if (*reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x78) != 1) return false; // 1 = Command Bar

            // weak_ptr<URToolBarModel> at [ctrl + 0x68/+0x70]
            void*       model_px = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x68);
            const auto* model_pn = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x70);
            if (!model_px || !model_pn || *reinterpret_cast<const int32_t*>(model_pn + 8) <= 0) return false;
            if (*reinterpret_cast<const uint64_t*>(model_px) != vtbl_model_) return false;
            if (*reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(model_px) + 0xA8) != 0) return false; // 0 = Command Bar

            // PWScrollView at [ctrl + 0x38] -> child viewport PWView -> URToolBarView
            void* scroll_view = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(ctrl) + 0x38);
            void* viewport    = nullptr;
            void* bar_view    = scroll_view ? find_view_by_vtbl_seh(scroll_view, vtbl_view_, 0, &viewport) : nullptr;
            if (!bar_view) return false;

            live_ctrl_.store(ctrl, std::memory_order_release);
            live_model_.store(model_px, std::memory_order_release);
            live_view_.store(bar_view, std::memory_order_release);
            live_viewport_.store(viewport ? viewport : bar_view, std::memory_order_release);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    int32_t count_live_model_items_seh(void* model) const noexcept {
        if (!model) return 0;
        __try {
            const auto* mb = reinterpret_cast<const uint8_t*>(model);
            if (vtbl_model_ && *reinterpret_cast<const uint64_t*>(mb) != vtbl_model_) return 0;
            const auto* sets_beg = *reinterpret_cast<const uint8_t* const*>(mb + 0x58);
            const auto* sets_end = *reinterpret_cast<const uint8_t* const*>(mb + 0x60);
            if (!sets_beg || !sets_end || sets_end <= sets_beg) return 0;
            // SetEntry[0]: [+0x00..+0x08] vector<CategoryEntry> (stride 0x18)
            const auto* cat_beg = *reinterpret_cast<const uint8_t* const*>(sets_beg + 0x00);
            const auto* cat_end = *reinterpret_cast<const uint8_t* const*>(sets_beg + 0x08);
            if (!cat_beg || !cat_end || cat_end <= cat_beg) return 0;
            const size_t n_cats = std::min<size_t>(static_cast<size_t>(cat_end - cat_beg) / 0x18u, 256u);
            int32_t total = 0;
            for (size_t ci = 0; ci < n_cats; ++ci) {
                const uint8_t* cat = cat_beg + ci * 0x18u;
                const auto* grp_beg = *reinterpret_cast<const uint8_t* const*>(cat + 0x00);
                const auto* grp_end = *reinterpret_cast<const uint8_t* const*>(cat + 0x08);
                if (!grp_beg || !grp_end || grp_end <= grp_beg) continue;
                const size_t n_grps = std::min<size_t>(static_cast<size_t>(grp_end - grp_beg) / 0x18u, 512u);
                for (size_t gi = 0; gi < n_grps; ++gi) {
                    const uint8_t* grp = grp_beg + gi * 0x18u;
                    const auto* it_beg = *reinterpret_cast<const uint8_t* const*>(grp + 0x00);
                    const auto* it_end = *reinterpret_cast<const uint8_t* const*>(grp + 0x08);
                    if (!it_beg || !it_end || it_end <= it_beg) continue;
                    total += static_cast<int32_t>(std::min<size_t>(static_cast<size_t>(it_end - it_beg) / 0x50u, 256u));
                }
            }
            return total;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
    }

    bool ensure_db_open_seh() noexcept {
        if (db_sp_.ptr && db_sp_.ctrl) return true;
        if (db_path_.empty() || !fn_prefdb_open_ || !fn_pwstr_def_ || !fn_pwstr_utf16_ || !fn_pwstr_dtor_) {
            return false;
        }
        __try {
            alignas(16) uint8_t path_pwstr[0x40]{};
            fn_pwstr_def_(path_pwstr);
            fn_pwstr_utf16_(path_pwstr, db_path_.c_str(), static_cast<int32_t>(db_path_.size()));
            CmdBarBoostSharedPtr out_sp{};
            fn_prefdb_open_(&out_sp, path_pwstr);
            fn_pwstr_dtor_(path_pwstr);
            if (!out_sp.ptr || !out_sp.ctrl) {
                if (out_sp.ptr || out_sp.ctrl) {
                    if (fn_sp_dtor_) fn_sp_dtor_(&out_sp);
                }
                return false;
            }
            db_sp_ = out_sp;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void release_db_handle_seh() noexcept {
        if (!db_sp_.ptr && !db_sp_.ctrl) return;
        __try {
            if (fn_sp_dtor_) fn_sp_dtor_(&db_sp_);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        db_sp_ = {};
    }

    bool save_model_to_tables_raw_seh(void* model, const char* itbl, const char* mtbl) noexcept {
        __try {
            alignas(16) uint8_t item_pw[0x40]{};
            alignas(16) uint8_t mode_pw[0x40]{};
            fn_pwstr_ascii_(item_pw, itbl);
            fn_pwstr_ascii_(mode_pw, mtbl);

            // SaveToDB consumes its BoostSharedPtr* argument -> pass an addref'd copy
            CmdBarBoostSharedPtr db_copy = db_sp_;
            sp_addref(db_copy.ctrl);
            fn_model_save_db_(model, &db_copy, item_pw, mode_pw);

            fn_pwstr_dtor_(mode_pw);
            fn_pwstr_dtor_(item_pw);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool save_model_to_group_tables_seh(void* model, const std::string& group_id) noexcept {
        if (!model || !cmdbar_groups_util::is_valid_group_id(group_id)) return false;
        if (!fn_model_save_db_ || !fn_pwstr_ascii_ || !fn_pwstr_dtor_) return false;
        if (!ensure_db_open_seh()) return false;

        const std::string itbl = cmdbar_groups_util::item_table_name(group_id);
        const std::string mtbl = cmdbar_groups_util::mode_table_name(group_id);
        return save_model_to_tables_raw_seh(model, itbl.c_str(), mtbl.c_str());
    }

    bool load_model_from_tables_raw_seh(void* model, const char* itbl, const char* mtbl, bool allow_empty_fallback) noexcept {
        __try {
            alignas(16) uint8_t item_pw[0x40]{};
            alignas(16) uint8_t mode_pw[0x40]{};
            fn_pwstr_ascii_(item_pw, itbl);
            fn_pwstr_ascii_(mode_pw, mtbl);

            CmdBarBoostSharedPtr db_copy = db_sp_;
            sp_addref(db_copy.ctrl);
            const int32_t ok = fn_model_load_db_(model, &db_copy, item_pw, mode_pw);

            fn_pwstr_dtor_(mode_pw);
            fn_pwstr_dtor_(item_pw);

            if (ok != 0) return true;

            // Missing table recovery: if group was marked intentionally empty, clear sets cleanly
            if (allow_empty_fallback && fn_model_clear_) {
                fn_model_clear_(reinterpret_cast<uint8_t*>(model) + 0x58);
                return true;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool try_recover_missing_stock_default_from_db_file() noexcept {
        if (store_.count() == 0u || store_.find_index_by_id("g1") >= 0) return false;
        if (db_path_.empty()) return false;
        if (cmdbar_groups_util::sqlite_file_has_table_schema(db_path_, "cbg_g1_item") ||
            cmdbar_groups_util::sqlite_file_has_table_schema(db_path_, cmdbar_groups_util::kStockBackupItemTable)) {
            if (store_.insert_stock_default_at_front(L"Default", -1, true)) {
                save_manifest_safe();
                return true;
            }
        }
        return false;
    }

    // Saves an immutable Stock Command Bar backup once (only from non-empty g1, never overwritten).
    void ensure_stock_backup_saved_seh(void* model, int32_t live_cnt) noexcept {
        if (stock_backup_ensured_ || live_cnt <= 0 || !model ||
            !fn_model_save_db_ || !fn_pwstr_ascii_ || !fn_pwstr_dtor_) {
            return;
        }
        if (!db_path_.empty() &&
            cmdbar_groups_util::sqlite_file_has_table_schema(db_path_, cmdbar_groups_util::kStockBackupItemTable)) {
            stock_backup_ensured_ = true;
            return;
        }
        const auto* cur = store_.active_group();
        if (!cur || cur->id != "g1") return;
        if (!ensure_db_open_seh()) return;
        if (save_model_to_tables_raw_seh(
                model,
                cmdbar_groups_util::kStockBackupItemTable,
                cmdbar_groups_util::kStockBackupModeTable)) {
            stock_backup_ensured_ = true;
        }
    }

    bool recover_stock_default_from_db_into_live_seh(void* model) noexcept {
        if (!model || !fn_model_load_db_ || !fn_pwstr_ascii_ || !fn_pwstr_dtor_) return false;
        if (!ensure_db_open_seh()) return false;

        in_programmatic_switch_.store(true, std::memory_order_release);
        bool loaded = load_model_from_tables_raw_seh(
            model,
            cmdbar_groups_util::item_table_name("g1").c_str(),
            cmdbar_groups_util::mode_table_name("g1").c_str(),
            false /* never clear sets when recovering Stock Default */);
        bool loaded_from_backup = false;
        if (!loaded) {
            loaded = load_model_from_tables_raw_seh(
                model,
                cmdbar_groups_util::kStockBackupItemTable,
                cmdbar_groups_util::kStockBackupModeTable,
                false);
            loaded_from_backup = loaded;
        }
        bool ok = false;
        if (loaded) {
            if (loaded_from_backup && fn_model_save_db_) {
                save_model_to_group_tables_seh(model, "g1");
            } else if (!stock_backup_ensured_ && fn_model_save_db_) {
                const int32_t cnt = count_live_model_items_seh(model);
                if (cnt > 0 && save_model_to_tables_raw_seh(
                        model,
                        cmdbar_groups_util::kStockBackupItemTable,
                        cmdbar_groups_util::kStockBackupModeTable)) {
                    stock_backup_ensured_ = true;
                }
            }
            ok = commit_live_model_to_csp_seh(model);
        }
        in_programmatic_switch_.store(false, std::memory_order_release);
        return ok;
    }

    bool load_model_from_group_tables_seh(void* model, const CommandBarGroupMeta& grp) noexcept {
        if (!model || !cmdbar_groups_util::is_valid_group_id(grp.id)) return false;
        if (!fn_model_load_db_ || !fn_pwstr_ascii_ || !fn_pwstr_dtor_) return false;
        if (!ensure_db_open_seh()) return false;

        const std::string itbl = cmdbar_groups_util::item_table_name(grp.id);
        const std::string mtbl = cmdbar_groups_util::mode_table_name(grp.id);
        if (grp.id == "g1") {
            if (load_model_from_tables_raw_seh(model, itbl.c_str(), mtbl.c_str(), false)) {
                return true;
            }
            // Fallback to immutable Stock backup before ever clearing g1
            if (load_model_from_tables_raw_seh(
                    model,
                    cmdbar_groups_util::kStockBackupItemTable,
                    cmdbar_groups_util::kStockBackupModeTable,
                    false)) {
                return true;
            }
            return load_model_from_tables_raw_seh(model, itbl.c_str(), mtbl.c_str(), grp.is_empty);
        }
        return load_model_from_tables_raw_seh(model, itbl.c_str(), mtbl.c_str(), grp.is_empty);
    }

    bool commit_live_model_to_csp_seh(void* model) noexcept {
        if (!model) return false;
        __try {
            // Keep default.tlbr synchronized so CSP restarts/uninstalls preserve the active group!
            if (fn_orig_save_default_) {
                fn_orig_save_default_(model, 0 /* always save even if dirty_count == 0 */);
            }
            // Emit NotifyChanged(model, 1, -1) -> triggers URToolBarController::RebuildToolBarView natively!
            if (fn_orig_notify_changed_) {
                fn_orig_notify_changed_(model, 1, -1);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool trigger_view_relayout_seh(void* view) const noexcept {
        if (!view || !fn_view_layout_) return false;
        __try {
            if (vtbl_view_ && *reinterpret_cast<const uint64_t*>(view) != vtbl_view_) return false;
            fn_view_layout_(view, 0);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool ensure_seeded_from_live_seh() noexcept {
        try_recover_missing_stock_default_from_db_file();
        void* model = live_model_.load(std::memory_order_acquire);
        if (!model) return false;

        const int32_t live_cnt = count_live_model_items_seh(model);
        const bool created_default = store_.ensure_default_group(live_cnt, L"Default");
        const auto* cur = store_.active_group();
        if (!cur) return false;

        if (cur->id == "g1" && live_cnt > 0) {
            ensure_stock_backup_saved_seh(model, live_cnt);
        }
        if (created_default || !cur->seeded) {
            if (save_model_to_group_tables_seh(model, cur->id)) {
                store_.update_active_meta(live_cnt, true);
                save_manifest_safe();
            }
        }
        return true;
    }

    bool capture_live_to_active_group_seh(bool save_manifest_now) noexcept {
        void* model = live_model_.load(std::memory_order_acquire);
        const auto* cur = store_.active_group();
        if (!model || !cur) return false;

        const int32_t live_cnt = count_live_model_items_seh(model);
        if (cur->id == "g1" && live_cnt > 0) {
            // Write immutable stock backup BEFORE saving g1 so g1 remains the final write
            ensure_stock_backup_saved_seh(model, live_cnt);
        }
        if (!save_model_to_group_tables_seh(model, cur->id)) return false;
        store_.update_active_meta(live_cnt, true);
        if (save_manifest_now || store_.is_dirty()) {
            save_manifest_safe();
        }
        return true;
    }

    bool apply_group_to_live_seh(const CommandBarGroupMeta& grp) noexcept {
        void* model = live_model_.load(std::memory_order_acquire);
        if (!model) return false;

        in_programmatic_switch_.store(true, std::memory_order_release);
        const bool loaded = load_model_from_group_tables_seh(model, grp);
        bool ok = false;
        if (loaded) {
            ok = commit_live_model_to_csp_seh(model);
        }
        in_programmatic_switch_.store(false, std::memory_order_release);
        return ok;
    }

    bool clear_model_sets_raw_seh(void* model) const noexcept {
        if (!model || !fn_model_clear_) return false;
        __try {
            fn_model_clear_(reinterpret_cast<uint8_t*>(model) + 0x58);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool create_empty_group_live(const std::wstring& name, const CommandBarGroupsConfig& cfg) noexcept {
        if (!resolve_live_objects_seh() || !fn_model_clear_) return false;
        ensure_seeded_from_live_seh();
        if (!capture_live_to_active_group_seh(true)) return false;

        const int32_t new_idx = store_.add_group(name, 0, true, false);
        if (new_idx < 0) return false;
        const std::string new_id = store_.groups()[static_cast<size_t>(new_idx)].id;

        void* model = live_model_.load(std::memory_order_acquire);
        in_programmatic_switch_.store(true, std::memory_order_release);
        bool ok = false;
        if (clear_model_sets_raw_seh(model) && save_model_to_group_tables_seh(model, new_id)) {
            ok = commit_live_model_to_csp_seh(model);
        }
        in_programmatic_switch_.store(false, std::memory_order_release);

        if (!ok) {
            store_.delete_group(new_idx);
            return false;
        }

        store_.set_active_index(new_idx);
        store_.update_active_meta(0, true);
        save_manifest_safe();

        if (cfg.enabled && cfg.pill_pos == 0u) {
            if (void* view = live_view_.load(std::memory_order_acquire)) {
                trigger_view_relayout_seh(view);
            }
        }
        invalidate_bar();
        emit_switch_feedback(cfg);
        return true;
    }

    bool duplicate_active_group_live(const std::wstring& name, const CommandBarGroupsConfig& cfg) noexcept {
        if (!resolve_live_objects_seh()) return false;
        ensure_seeded_from_live_seh();
        if (!capture_live_to_active_group_seh(true)) return false;

        void* model = live_model_.load(std::memory_order_acquire);
        const int32_t live_cnt = count_live_model_items_seh(model);
        const int32_t new_idx  = store_.add_group(name, live_cnt, live_cnt == 0, false);
        if (new_idx < 0) return false;

        const std::string new_id = store_.groups()[static_cast<size_t>(new_idx)].id;
        if (!save_model_to_group_tables_seh(model, new_id)) {
            store_.delete_group(new_idx);
            return false;
        }

        store_.set_active_index(new_idx);
        store_.update_active_meta(live_cnt, true);
        save_manifest_safe();

        if (cfg.enabled && cfg.pill_pos == 0u) {
            if (void* view = live_view_.load(std::memory_order_acquire)) {
                trigger_view_relayout_seh(view);
            }
        }
        invalidate_bar();
        emit_switch_feedback(cfg);
        return true;
    }

    bool rename_active_group_live(const std::wstring& new_name, const CommandBarGroupsConfig& cfg) noexcept {
        if (store_.active_index() < 0) return false;
        if (!store_.rename_group(store_.active_index(), new_name)) return false;
        save_manifest_safe();
        if (cfg.enabled && cfg.pill_pos == 0u) {
            if (void* view = live_view_.load(std::memory_order_acquire)) {
                trigger_view_relayout_seh(view);
            }
        }
        invalidate_bar();
        return true;
    }

    bool delete_active_group_live(const CommandBarGroupsConfig& cfg) noexcept {
        if (store_.count() <= 1u || store_.active_index() < 0) return false;
        if (store_.is_stock_default_index(store_.active_index())) return false; // Never delete Stock Default (g1)
        const int32_t del_idx = store_.active_index();
        const int32_t fallback_idx = (del_idx > 0) ? (del_idx - 1) : 1;

        // Switch to adjacent group FIRST so live CSP state is safely loaded before removal
        if (!switch_to_group_index(fallback_idx, cfg, false)) return false;

        // Locate original deleted index (unchanged since fallback switch doesn't mutate order)
        if (!store_.delete_group(del_idx)) return false;
        save_manifest_safe();

        if (cfg.enabled && cfg.pill_pos == 0u) {
            if (void* view = live_view_.load(std::memory_order_acquire)) {
                trigger_view_relayout_seh(view);
            }
        }
        invalidate_bar();
        emit_switch_feedback(cfg);
        return true;
    }

    void save_manifest_safe() noexcept {
        if (!manifest_path_.empty()) {
            store_.save_manifest_file(manifest_path_);
        }
    }

    void emit_switch_feedback(const CommandBarGroupsConfig& cfg) const noexcept {
        if (on_hud_toast_) {
            if (const auto* g = store_.active_group()) {
                wchar_t msg[128]{};
                std::swprintf(
                    msg, 128, L"Command Bar: %ls (%d/%zu)",
                    g->name.c_str(),
                    static_cast<int>(store_.active_index() + 1),
                    store_.count());
                on_hud_toast_(msg, 1150ULL);
            }
        }
        if (cfg.tool_sounds_enabled && on_sound_chime_) {
            on_sound_chime_(true);
        }
    }

    // ------------------------------------------------------------------------
    // Live PWView Geometry Resolution
    // ------------------------------------------------------------------------
    bool query_view_rect_seh(void* view, uint64_t expected_vtbl, HWND& out_hwnd, RECT& out_rc, bool& out_vis) const noexcept {
        out_hwnd = nullptr;
        out_rc   = {};
        out_vis  = false;
        if (!view || !fn_view_get_win_ || !fn_view_loc_rect_ || !fn_view_conv_win_ || !fn_view_is_vis_ || !fn_sp_dtor_) {
            return false;
        }
        __try {
            if (expected_vtbl != 0 && *reinterpret_cast<const uint64_t*>(view) != expected_vtbl) {
                return false;
            }
            const auto* vb = reinterpret_cast<const uint8_t*>(view);
            if (*reinterpret_cast<const int32_t*>(vb + 0xCC) == 0 ||
                *reinterpret_cast<const int32_t*>(vb + 0x4C) != 0) {
                return true;
            }
            out_vis = (fn_view_is_vis_(view) != 0);
            CmdBarBoostSharedPtr root_sp{};
            fn_view_get_win_(view, &root_sp);
            if (root_sp.ptr) {
                const auto* rv      = reinterpret_cast<const uint8_t*>(root_sp.ptr);
                const auto* pw_win  = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_px);
                const auto* pw_ctrl = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_ctrl);
                if (pw_win && pw_ctrl && *reinterpret_cast<const int32_t*>(pw_ctrl + 8) > 0) {
                    if (*reinterpret_cast<const int32_t*>(pw_win + 0x18) != 0) {
                        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + 0x20);
                        if (os_win) out_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
                    }
                }
            }
            if (root_sp.ptr || root_sp.ctrl) fn_sp_dtor_(&root_sp);

            if (out_vis && out_hwnd && IsWindow(out_hwnd)) {
                if (!IsWindowVisible(out_hwnd) || IsIconic(out_hwnd)) {
                    out_vis = false;
                } else {
                    int32_t loc[4]{};
                    int32_t win[4]{};
                    fn_view_loc_rect_(view, loc);
                    fn_view_conv_win_(view, win, loc);
                    out_rc = RECT{ win[0], win[1], win[2], win[3] };
                    RECT hcr{};
                    GetClientRect(out_hwnd, &hcr);
                    RECT inter{};
                    if (!IntersectRect(&inter, &out_rc, &hcr) ||
                        (inter.right - inter.left) < 16 || (inter.bottom - inter.top) < 14) {
                        out_vis = false;
                    }
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    int32_t find_last_button_right_seh(void* bar_view, const RECT& bar_rc) const noexcept {
        if (!bar_view) return bar_rc.left;
        __try {
            const auto* vb   = reinterpret_cast<const uint8_t*>(bar_view);
            const auto* head = *reinterpret_cast<const uint8_t* const*>(vb + 0x38);
            if (!head) return bar_rc.left;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head);
            int32_t max_r = 0;
            int guard = 0;
            while (cur && cur != head && guard < 256) {
                ++guard;
                const auto* child = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
                cur = *reinterpret_cast<const uint8_t* const*>(cur);
                if (!child) continue;
                if (*reinterpret_cast<const int32_t*>(child + 0xCC) == 0) continue;
                const int32_t cr = *reinterpret_cast<const int32_t*>(child + 0xB8); // local rect.right
                if (cr > max_r) max_r = cr;
            }
            return bar_rc.left + max_r;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return bar_rc.left;
        }
    }

    static uint32_t query_hwnd_dpi(HWND hwnd) noexcept {
        if (hwnd && IsWindow(hwnd)) {
            using GetDpiForWinFn = UINT(WINAPI*)(HWND);
            static auto s_fn = []() noexcept -> GetDpiForWinFn {
                if (HMODULE u = GetModuleHandleW(L"user32.dll")) {
                    return reinterpret_cast<GetDpiForWinFn>(GetProcAddress(u, "GetDpiForWindow"));
                }
                return nullptr;
            }();
            if (s_fn) {
                const UINT d = s_fn(hwnd);
                if (d >= 72u && d <= 480u) return d;
            }
        }
        return 96u;
    }

    uint32_t query_host_dpi() const noexcept {
        return query_hwnd_dpi(host_hwnd_.load(std::memory_order_acquire));
    }

    static HWND resolve_modal_owner_hwnd(HWND preferred) noexcept {
        if (preferred && IsWindow(preferred)) {
            HWND root = GetAncestor(preferred, GA_ROOT);
            return (root && IsWindow(root)) ? root : preferred;
        }
        HWND act = GetActiveWindow();
        if (act && IsWindow(act)) {
            HWND root = GetAncestor(act, GA_ROOT);
            return (root && IsWindow(root)) ? root : act;
        }
        HWND fg = GetForegroundWindow();
        if (fg && IsWindow(fg)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            if (pid == GetCurrentProcessId()) {
                HWND root = GetAncestor(fg, GA_ROOT);
                return (root && IsWindow(root)) ? root : fg;
            }
        }
        return nullptr;
    }

    void refresh_live_geometry(const CommandBarGroupsConfig& cfg) noexcept {
        if (!cfg.enabled || shutting_down_.load(std::memory_order_acquire)) {
            pill_valid_.store(false, std::memory_order_release);
            return;
        }

        void* view = live_view_.load(std::memory_order_acquire);
        if (!view) {
            if (!resolve_live_objects_seh()) {
                pill_valid_.store(false, std::memory_order_release);
                return;
            }
            view = live_view_.load(std::memory_order_acquire);
        }

        ensure_seeded_from_live_seh();

        // Re-trigger relayout once whenever Left-mode reserve width changes (first attach, DPI change, or rename)
        if (cfg.pill_pos == 0u) {
            const uint32_t dpi_now = query_host_dpi();
            const std::wstring name_now = store_.active_group() ? store_.active_group()->name : std::wstring(L"Group 1");
            const int32_t want_res = cmdbar_groups_util::compute_left_reserve_width(name_now, dpi_now);
            const int32_t cur_res  = last_reserved_left_w_.load(std::memory_order_acquire);
            if (!initial_relayout_done_ || (want_res != last_relayout_want_reserve_ && std::abs(want_res - cur_res) > 1)) {
                initial_relayout_done_      = true;
                last_relayout_want_reserve_ = want_res;
                trigger_view_relayout_seh(view);
            }
        } else {
            last_relayout_want_reserve_ = 0;
        }

        HWND host = nullptr;
        RECT bar_rc{};
        bool bar_vis = false;
        if (!query_view_rect_seh(view, vtbl_view_, host, bar_rc, bar_vis) || !bar_vis || !host) {
            pill_valid_.store(false, std::memory_order_release);
            screen_bar_valid_.store(false, std::memory_order_release);
            return;
        }

        RECT vp_rc = bar_rc;
        if (void* vp = live_viewport_.load(std::memory_order_acquire)) {
            HWND vp_host = nullptr;
            RECT tmp_vp{};
            bool vp_vis = false;
            if (query_view_rect_seh(vp, 0, vp_host, tmp_vp, vp_vis) && vp_vis && vp_host == host) {
                vp_rc = tmp_vp;
            }
        }

        host_hwnd_.store(host, std::memory_order_release);
        const uint32_t dpi = query_host_dpi();
        const int32_t last_btn_r = (cfg.pill_pos == 1u) ? find_last_button_right_seh(view, bar_rc) : bar_rc.left;
        const std::wstring active_name = store_.active_group() ? store_.active_group()->name : std::wstring(L"Group 1");

        const CmdBarPillPlacement pl = cmdbar_groups_util::compute_cmdbar_pill_placement(
            bar_rc, vp_rc, last_btn_r, active_name, cfg.pill_pos, dpi, bar_vis);

        bar_rect_            = pl.clip_rc;
        pill_rc_             = pl.pill_rc;
        sep_rc_              = pl.sep_rc;
        pill_clip_rc_        = pl.clip_rc;
        pill_needs_backdrop_ = pl.needs_backdrop;
        pill_valid_.store(pl.visible, std::memory_order_release);

        // Cache screen-space Command Bar rect for 0-syscall PreTranslateMessage rejection
        POINT tl{ bar_rect_.left, bar_rect_.top };
        POINT br{ bar_rect_.right, bar_rect_.bottom };
        if (ClientToScreen(host, &tl) && ClientToScreen(host, &br)) {
            screen_bar_rc_ = RECT{ tl.x, tl.y, br.x, br.y };
            screen_bar_valid_.store(true, std::memory_order_release);
        }
    }

    bool is_screen_pt_near_bar(POINT spt, int32_t pad) const noexcept {
        return spt.x >= (screen_bar_rc_.left - pad) && spt.x <= (screen_bar_rc_.right + pad) &&
               spt.y >= (screen_bar_rc_.top  - pad) && spt.y <= (screen_bar_rc_.bottom + pad);
    }

    static bool is_cursor_on_host(HWND host, POINT screen_pt) noexcept {
        if (!host || !IsWindow(host)) return false;
        HWND top = WindowFromPoint(screen_pt);
        return (top != nullptr) && (top == host || IsChild(host, top));
    }

    void invalidate_pill() const noexcept {
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && pill_valid_.load(std::memory_order_acquire)) {
            RECT r = pill_rc_;
            InflateRect(&r, 2, 2);
            InvalidateRect(host, &r, FALSE);
        }
    }

    void invalidate_bar() const noexcept {
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && bar_rect_.right > bar_rect_.left && bar_rect_.bottom > bar_rect_.top) {
            InvalidateRect(host, &bar_rect_, FALSE);
        }
    }

    bool trigger_model_rebuild_only_seh(void* model) noexcept {
        if (!model || !fn_orig_notify_changed_) return false;
        in_programmatic_switch_.store(true, std::memory_order_release);
        bool ok = false;
        __try {
            fn_orig_notify_changed_(model, 1, -1);
            ok = true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        in_programmatic_switch_.store(false, std::memory_order_release);
        return ok;
    }

    void invalidate_bar_now(HWND host, const RECT& rc) const noexcept {
        if (!host || !IsWindow(host)) return;
        const bool valid_rc = (rc.right > rc.left && rc.bottom > rc.top);
        RedrawWindow(host, valid_rc ? &rc : nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    }

    void apply_hover_cursor(HWND hwnd, HCURSOR cur) noexcept {
        if (!hwnd || !cur || !IsWindow(hwnd)) return;
        auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
        if (hover_cursor_hwnd_ != hwnd) {
            restore_hover_cursor();
            hover_cursor_orig_ = reinterpret_cast<HCURSOR>(GetClassLongPtrW(hwnd, GCLP_HCURSOR));
            hover_cursor_hwnd_ = hwnd;
        }
        set_cls(hwnd, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(cur));
        notify_csp_cursor_changed();
    }

    void restore_hover_cursor() noexcept {
        if (!hover_cursor_hwnd_) return;
        HWND h = hover_cursor_hwnd_;
        HCURSOR orig = hover_cursor_orig_;
        hover_cursor_hwnd_ = nullptr;
        hover_cursor_orig_ = nullptr;
        if (IsWindow(h)) {
            auto set_cls = fn_raw_set_class_long_ ? fn_raw_set_class_long_ : &SetClassLongPtrW;
            set_cls(h, GCLP_HCURSOR, reinterpret_cast<LONG_PTR>(orig));
            notify_csp_cursor_changed();
            if (orig && GetCursor() != orig) SetCursor(orig);
        }
    }

    // ------------------------------------------------------------------------
    // Native CSP-Themed Pill Rendering (Inside ScreenBlitOffscreenToHDC)
    // ------------------------------------------------------------------------
    void ensure_fonts(uint32_t dpi) noexcept {
        if (fonts_dpi_ == dpi && font_pill_ && font_menu_ && font_menu_bold_ && font_menu_hdr_) return;
        destroy_cached_fonts();
        fonts_dpi_ = dpi;
        const int h_pill = -cmdbar_groups_util::scale_px(11, dpi);
        const int h_menu = -cmdbar_groups_util::scale_px(12, dpi);
        const int h_hdr  = -cmdbar_groups_util::scale_px(10, dpi);
        font_pill_      = CreateFontW(h_pill, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_menu_      = CreateFontW(h_menu, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_menu_bold_ = CreateFontW(h_menu, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        font_menu_hdr_  = CreateFontW(h_hdr,  0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }

    void destroy_cached_fonts() noexcept {
        if (font_pill_)      { DeleteObject(font_pill_);      font_pill_      = nullptr; }
        if (font_menu_)      { DeleteObject(font_menu_);      font_menu_      = nullptr; }
        if (font_menu_bold_) { DeleteObject(font_menu_bold_); font_menu_bold_ = nullptr; }
        if (font_menu_hdr_)  { DeleteObject(font_menu_hdr_);  font_menu_hdr_  = nullptr; }
        fonts_dpi_ = 0u;
    }

    void draw_native_pill(HDC hdc, const RECT& clip_rc) noexcept {
        const int saved = SaveDC(hdc);
        if (!saved) return;
        IntersectClipRect(hdc, clip_rc.left, clip_rc.top, clip_rc.right, clip_rc.bottom);

        const uint32_t dpi = query_host_dpi();
        ensure_fonts(dpi);
        const CspThemePalette theme = query_csp_theme(exe_base_);

        const RECT rc = pill_rc_;
        const bool open = is_menu_open();
        const bool hov  = pill_hover_;

        // If right-aligned over a packed bar, paint solid native bar surface behind the pill + separator
        if (pill_needs_backdrop_) {
            RECT back_rc{ std::min(rc.left, sep_rc_.left) - 2, clip_rc.top, clip_rc.right, clip_rc.bottom };
            HBRUSH bbr = CreateSolidBrush(theme.bg);
            FillRect(hdc, &back_rc, bbr);
            DeleteObject(bbr);
        }

        // Pill fill & border matching native CSP combo controls
        const COLORREF fill_col = open
            ? theme.subtab_active
            : (hov ? theme.ctrl_hover : detail::mix_rgb(theme.ctrl_fill, theme.bg, 150));
        const COLORREF bdr_col = open
            ? theme.accent_bdr
            : (hov ? theme.ctrl_border : theme.subtab_border);

        HBRUSH bg_br = CreateSolidBrush(fill_col);
        HPEN   bg_pn = CreatePen(PS_SOLID, 1, bdr_col);
        HGDIOBJ ob = SelectObject(hdc, bg_br);
        HGDIOBJ op = SelectObject(hdc, bg_pn);
        const int rad = cmdbar_groups_util::scale_px(3, dpi);
        RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, rad * 2, rad * 2);
        SelectObject(hdc, ob);
        SelectObject(hdc, op);
        DeleteObject(bg_br);
        DeleteObject(bg_pn);

        // Crisp 2x2 grid group glyph on the left (matching CSP's monochrome command bar icon weight)
        const COLORREF ico_col = open
            ? theme.accent_text
            : (hov ? theme.text : (theme.is_dark ? RGB(0xBC, 0xBC, 0xBC) : RGB(0x40, 0x40, 0x40)));
        const int sq  = std::max(2, cmdbar_groups_util::scale_px(3, dpi));
        const int gap = std::max(1, cmdbar_groups_util::scale_px(2, dpi));
        const int gx  = rc.left + cmdbar_groups_util::scale_px(6, dpi);
        const int gy  = (rc.top + rc.bottom - (sq * 2 + gap)) / 2;
        HBRUSH ibr = CreateSolidBrush(ico_col);
        RECT q0{ gx,            gy,            gx + sq,            gy + sq };
        RECT q1{ gx + sq + gap, gy,            gx + sq * 2 + gap,  gy + sq };
        RECT q2{ gx,            gy + sq + gap, gx + sq,            gy + sq * 2 + gap };
        RECT q3{ gx + sq + gap, gy + sq + gap, gx + sq * 2 + gap,  gy + sq * 2 + gap };
        FillRect(hdc, &q0, ibr);
        FillRect(hdc, &q1, ibr);
        FillRect(hdc, &q2, ibr);
        FillRect(hdc, &q3, ibr);
        DeleteObject(ibr);

        // Downward chevron on the right
        const int chev_cx = rc.right - cmdbar_groups_util::scale_px(9, dpi);
        const int chev_cy = (rc.top + rc.bottom) / 2;
        const int chev_hw = std::max(2, cmdbar_groups_util::scale_px(3, dpi));
        HPEN cpn = CreatePen(PS_SOLID, 1, ico_col);
        HGDIOBJ ocp = SelectObject(hdc, cpn);
        MoveToEx(hdc, chev_cx - chev_hw, chev_cy - 1, nullptr);
        LineTo(hdc, chev_cx, chev_cy + chev_hw - 1);
        LineTo(hdc, chev_cx + chev_hw + 1, chev_cy - 2);
        SelectObject(hdc, ocp);
        DeleteObject(cpn);

        // Active group name label
        const std::wstring active_name = store_.active_group() ? store_.active_group()->name : std::wstring(L"Group 1");
        if (font_pill_) SelectObject(hdc, font_pill_);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, open ? theme.accent_text : theme.text);
        RECT trc{
            gx + sq * 2 + gap + cmdbar_groups_util::scale_px(5, dpi),
            rc.top,
            chev_cx - chev_hw - cmdbar_groups_util::scale_px(3, dpi),
            rc.bottom
        };
        if (trc.right > trc.left + 8) {
            DrawTextW(hdc, active_name.c_str(), -1, &trc,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        }

        // Subtle vertical hairline divider matching native PWToolBarSeparator
        if (sep_rc_.right > sep_rc_.left && sep_rc_.bottom > sep_rc_.top) {
            const COLORREF sep_col = theme.is_dark ? RGB(0x5A, 0x5A, 0x5E) : RGB(0xB2, 0xB2, 0xB8);
            HBRUSH sbr = CreateSolidBrush(sep_col);
            FillRect(hdc, &sep_rc_, sbr);
            DeleteObject(sbr);
        }

        RestoreDC(hdc, saved);
    }

    // ------------------------------------------------------------------------
    // Native CSP-Themed Dropdown Menu Popup Window (Zero Focus Steal)
    // ------------------------------------------------------------------------
    static void ensure_window_classes_registered() noexcept {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        const wchar_t* menu_cls   = menu_class_name();
        const wchar_t* prompt_cls = prompt_class_name();
        WNDCLASSW wc{};
        if (!GetClassInfoW(hi, menu_cls, &wc)) {
            wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
            wc.lpfnWndProc   = &CommandBarGroupsEngine::menu_wnd_proc_static;
            wc.hInstance     = hi;
            wc.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
            wc.lpszClassName = menu_cls;
            RegisterClassW(&wc);
        }
        WNDCLASSW wc2{};
        if (!GetClassInfoW(hi, prompt_cls, &wc2)) {
            wc2.style         = CS_HREDRAW | CS_VREDRAW | CS_DROPSHADOW;
            wc2.lpfnWndProc   = &CommandBarGroupsEngine::prompt_wnd_proc_static;
            wc2.hInstance     = hi;
            wc2.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
            wc2.lpszClassName = prompt_cls;
            RegisterClassW(&wc2);
        }
    }

    void toggle_menu(const CommandBarGroupsConfig& cfg) noexcept {
        if (is_menu_open()) {
            close_menu();
        } else {
            show_menu(cfg);
        }
    }

    void close_menu() noexcept {
        if (menu_hwnd_ && IsWindow(menu_hwnd_)) {
            DestroyWindow(menu_hwnd_);
        }
        menu_hwnd_      = nullptr;
        menu_hover_row_ = -1;
        menu_press_row_ = -1;
        invalidate_pill();
    }

    void show_menu(const CommandBarGroupsConfig& cfg) noexcept {
        close_menu();
        ensure_window_classes_registered();

        // Snapshot latest live item count before displaying dropdown
        if (void* model = live_model_.load(std::memory_order_acquire)) {
            const int32_t live_cnt = count_live_model_items_seh(model);
            if (auto* g = store_.active_group_mut()) {
                g->item_count = live_cnt;
                g->is_empty   = (live_cnt == 0);
            }
        }

        const uint32_t dpi = query_host_dpi();
        ensure_fonts(dpi);
        menu_cfg_snapshot_ = cfg;
        if (cfg.next_hotkey) {
            menu_next_hk_copy_ = cfg.next_hotkey;
            menu_cfg_snapshot_.next_hotkey = menu_next_hk_copy_.c_str();
        } else {
            menu_next_hk_copy_.clear();
            menu_cfg_snapshot_.next_hotkey = L"";
        }
        if (cfg.menu_hotkey) {
            menu_open_hk_copy_ = cfg.menu_hotkey;
            menu_cfg_snapshot_.menu_hotkey = menu_open_hk_copy_.c_str();
        } else {
            menu_open_hk_copy_.clear();
            menu_cfg_snapshot_.menu_hotkey = L"";
        }

        menu_layout_    = cmdbar_groups_util::compute_dropdown_layout(
            store_.groups(), store_.active_index(), menu_next_hk_copy_, dpi);
        menu_hover_row_ = store_.active_index();
        menu_press_row_ = -1;

        // Anchor directly below the Command Bar pill (or at cursor if bar hidden)
        POINT anchor{ 100, 100 };
        HWND host = host_hwnd_.load(std::memory_order_acquire);
        if (host && IsWindow(host) && pill_valid_.load(std::memory_order_acquire)) {
            anchor.x = (cfg.pill_pos == 1u) ? (pill_rc_.right - menu_layout_.width) : pill_rc_.left;
            anchor.y = pill_rc_.bottom + 2;
            ClientToScreen(host, &anchor);
        } else {
            GetCursorPos(&anchor);
        }

        RECT work{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        if (HMONITOR hm = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST)) {
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) work = mi.rcWork;
        }
        const RECT prc = cmdbar_groups_util::clamp_popup_rect_to_work_area(
            anchor.x, anchor.y, menu_layout_.width, menu_layout_.height, work);

        HINSTANCE hi = GetModuleHandleW(nullptr);
        menu_hwnd_ = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            menu_class_name(),
            L"",
            WS_POPUP,
            prc.left, prc.top, prc.right - prc.left, prc.bottom - prc.top,
            host,
            nullptr,
            hi,
            this);
        if (menu_hwnd_) {
            apply_csp_window_chrome(menu_hwnd_, query_csp_theme(exe_base_));
            SetTimer(menu_hwnd_, 1u, 150u, nullptr);
            ShowWindow(menu_hwnd_, SW_SHOWNOACTIVATE);
            UpdateWindow(menu_hwnd_);
            invalidate_pill();
        }
    }

    void move_menu_highlight(int32_t dir) noexcept {
        if (menu_layout_.rows.empty()) return;
        const int32_t n = static_cast<int32_t>(menu_layout_.rows.size());
        int32_t cur = menu_hover_row_;
        for (int32_t step = 0; step < n; ++step) {
            cur = (cur + dir + n) % n;
            if (menu_layout_.rows[static_cast<size_t>(cur)].enabled) {
                menu_hover_row_ = cur;
                if (menu_hwnd_ && IsWindow(menu_hwnd_)) InvalidateRect(menu_hwnd_, nullptr, FALSE);
                return;
            }
        }
    }

    void execute_dropdown_row(int32_t row_idx, const CommandBarGroupsConfig& cfg) noexcept {
        if (row_idx < 0 || static_cast<size_t>(row_idx) >= menu_layout_.rows.size()) return;
        const CmdBarDropdownRow row = menu_layout_.rows[static_cast<size_t>(row_idx)];
        if (!row.enabled) return;

        // Close popup first before running switch or modal prompt
        close_menu();
        HWND owner = resolve_modal_owner_hwnd(host_hwnd_.load(std::memory_order_acquire));

        switch (row.action) {
            case CmdBarDropdownAction::SelectGroup:
                switch_to_group_index(row.group_index, cfg, true);
                break;

            case CmdBarDropdownAction::NewEmptyGroup: {
                const std::wstring sug = store_.make_unique_name(
                    L"Group " + std::to_wstring(store_.count() + 1u));
                std::wstring chosen;
                if (show_name_prompt_dialog(owner, L"New Command Bar Group", L"Group name:", sug, -1, chosen)) {
                    create_empty_group_live(chosen, cfg);
                }
                break;
            }

            case CmdBarDropdownAction::DuplicateActive: {
                const std::wstring base = store_.active_group()
                    ? (store_.active_group()->name + L" Copy")
                    : std::wstring(L"Group Copy");
                const std::wstring sug = store_.make_unique_name(base);
                std::wstring chosen;
                if (show_name_prompt_dialog(owner, L"Duplicate Command Bar Group", L"New group name:", sug, -1, chosen)) {
                    duplicate_active_group_live(chosen, cfg);
                }
                break;
            }

            case CmdBarDropdownAction::RenameActive: {
                const std::wstring cur = store_.active_group() ? store_.active_group()->name : std::wstring(L"Default");
                std::wstring chosen;
                if (show_name_prompt_dialog(owner, L"Rename Command Bar Group", L"New name:", cur, store_.active_index(), chosen)) {
                    rename_active_group_live(chosen, cfg);
                }
                break;
            }

            case CmdBarDropdownAction::MoveActiveUp:
                if (store_.move_group(store_.active_index(), -1)) {
                    save_manifest_safe();
                    invalidate_pill();
                }
                break;

            case CmdBarDropdownAction::MoveActiveDown:
                if (store_.move_group(store_.active_index(), +1)) {
                    save_manifest_safe();
                    invalidate_pill();
                }
                break;

            case CmdBarDropdownAction::DeleteActive: {
                if (store_.count() <= 1u || !store_.active_group() ||
                    store_.is_stock_default_index(store_.active_index())) break;
                const std::wstring cur_name = store_.active_group()->name;
                CspModalDialogDesc d{};
                d.title   = L"Delete Command Bar Group";
                d.heading = L"Delete \"" + cur_name + L"\"?";
                d.body    = L"This removes the group from CSP-Turbo. Your other Command Bar groups will remain untouched.";
                d.icon    = CspDialogIcon::Warning;
                d.btn1    = L"Delete";
                d.btn2    = L"Cancel";
                if (show_csp_modal_dialog(owner, query_csp_theme(exe_base_), d) == 1) {
                    delete_active_group_live(cfg);
                }
                break;
            }

            case CmdBarDropdownAction::None:
            default:
                break;
        }
    }

    void paint_menu_window(HWND hwnd, HDC hdc) noexcept {
        RECT cr{};
        GetClientRect(hwnd, &cr);
        const int cw = std::max<int>(1, cr.right - cr.left);
        const int ch = std::max<int>(1, cr.bottom - cr.top);

        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP mbmp = CreateCompatibleBitmap(hdc, cw, ch);
        HGDIOBJ mold = SelectObject(mem, mbmp);

        const uint32_t dpi = query_host_dpi();
        ensure_fonts(dpi);
        const CspThemePalette theme = query_csp_theme(exe_base_);

        auto fill_r = [&](const RECT& r, COLORREF c) {
            if (r.right <= r.left || r.bottom <= r.top) return;
            HBRUSH br = CreateSolidBrush(c);
            FillRect(mem, &r, br);
            DeleteObject(br);
        };

        // Background
        fill_r(RECT{ 0, 0, cw, ch }, theme.bg);

        // Header strip
        const int hdr_h = menu_layout_.header_h;
        fill_r(RECT{ 1, 1, cw - 1, hdr_h }, theme.header_bg);
        fill_r(RECT{ 1, hdr_h, cw - 1, hdr_h + 1 }, theme.subtab_border);

        SetBkMode(mem, TRANSPARENT);
        if (font_menu_hdr_) SelectObject(mem, font_menu_hdr_);
        SetTextColor(mem, theme.muted);
        RECT hrc{ cmdbar_groups_util::scale_px(10, dpi), 1, cw - cmdbar_groups_util::scale_px(10, dpi), hdr_h };
        DrawTextW(mem, L"COMMAND BAR GROUPS", -1, &hrc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (!menu_next_hk_copy_.empty()) {
            DrawTextW(mem, menu_next_hk_copy_.c_str(), -1, &hrc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        const COLORREF sep_col = theme.is_dark ? RGB(0x55, 0x55, 0x59) : RGB(0xC6, 0xC6, 0xCC);
        for (size_t i = 0; i < menu_layout_.rows.size(); ++i) {
            const auto& r = menu_layout_.rows[i];
            if (r.separator_before) {
                const int sy = r.rect.top - cmdbar_groups_util::scale_px(4, dpi);
                fill_r(RECT{ cmdbar_groups_util::scale_px(8, dpi), sy, cw - cmdbar_groups_util::scale_px(8, dpi), sy + 1 }, sep_col);
            }

            const bool hov = (static_cast<int32_t>(i) == menu_hover_row_) && r.enabled;
            const bool prs = (static_cast<int32_t>(i) == menu_press_row_) && hov;
            COLORREF row_bg = theme.bg;
            if (hov) {
                const COLORREF base_bg = r.is_active ? theme.accent : theme.popup_sel_bg;
                row_bg = prs ? detail::shift_rgb(base_bg, theme.is_dark ? -10 : -14) : base_bg;
                fill_r(r.rect, row_bg);
            } else if (r.is_active) {
                row_bg = detail::mix_rgb(theme.subtab_active, theme.bg, 190);
                fill_r(r.rect, row_bg);
            }
            const COLORREF hov_fg = (detail::color_luma(row_bg) >= 155) ? RGB(0x18, 0x18, 0x18) : RGB(0xF5, 0xF5, 0xF5);

            const int left_pad = cmdbar_groups_util::scale_px(8, dpi);
            const int text_x = r.rect.left + ((r.action == CmdBarDropdownAction::SelectGroup)
                                                  ? cmdbar_groups_util::scale_px(22, dpi)
                                                  : left_pad);

            // Active group checkmark
            if (r.action == CmdBarDropdownAction::SelectGroup && r.is_active) {
                const COLORREF ck_col = hov ? hov_fg : theme.accent_bdr;
                HPEN cp = CreatePen(PS_SOLID, std::max(1, cmdbar_groups_util::scale_px(2, dpi)), ck_col);
                HGDIOBJ ocp = SelectObject(mem, cp);
                const int cx = r.rect.left + cmdbar_groups_util::scale_px(10, dpi);
                const int cy = (r.rect.top + r.rect.bottom) / 2;
                MoveToEx(mem, cx - 3, cy, nullptr);
                LineTo(mem, cx - 1, cy + 3);
                LineTo(mem, cx + 4, cy - 3);
                SelectObject(mem, ocp);
                DeleteObject(cp);
            }

            // Label text
            SelectObject(mem, r.is_active ? font_menu_bold_ : font_menu_);
            const COLORREF txt_col = !r.enabled
                ? theme.muted
                : (hov ? hov_fg : (r.action == CmdBarDropdownAction::DeleteActive && r.enabled
                                       ? (theme.is_dark ? RGB(0xE8, 0x8A, 0x8A) : RGB(0xB8, 0x34, 0x38))
                                       : theme.text));
            SetTextColor(mem, txt_col);

            const int hint_w = r.right_hint.empty() ? 0 : cmdbar_groups_util::scale_px(44, dpi);
            RECT tr{ text_x, r.rect.top, r.rect.right - left_pad - hint_w, r.rect.bottom };
            DrawTextW(mem, r.label.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

            // Right-aligned item count badge / hint
            if (!r.right_hint.empty()) {
                SelectObject(mem, font_menu_hdr_);
                SetTextColor(mem, hov ? hov_fg : theme.muted);
                RECT hr{ r.rect.right - left_pad - hint_w, r.rect.top, r.rect.right - left_pad, r.rect.bottom };
                DrawTextW(mem, r.right_hint.c_str(), -1, &hr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }
        }

        // Outer 1px CSP frame
        HBRUSH fbr = CreateSolidBrush(theme.group_border);
        RECT outer{ 0, 0, cw, ch };
        FrameRect(mem, &outer, fbr);
        DeleteObject(fbr);

        BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
        SelectObject(mem, mold);
        DeleteObject(mbmp);
        DeleteDC(mem);
    }

    static LRESULT CALLBACK menu_wnd_proc_static(HWND h, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return menu_wnd_proc_static_impl(h, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(h, msg, wp, lp);
        }
    }

    static LRESULT menu_wnd_proc_static_impl(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* self = reinterpret_cast<CommandBarGroupsEngine*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!self) return DefWindowProcW(h, msg, wp, lp);

        auto is_row_enabled = [&](int32_t idx) noexcept -> bool {
            return idx >= 0 &&
                   static_cast<size_t>(idx) < self->menu_layout_.rows.size() &&
                   self->menu_layout_.rows[static_cast<size_t>(idx)].enabled;
        };

        switch (msg) {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;

            case WM_SETCURSOR: {
                if (LOWORD(lp) == HTCLIENT) {
                    SetCursor(is_row_enabled(self->menu_hover_row_) ? csp_hand_cursor() : csp_arrow_cursor());
                    notify_csp_cursor_changed();
                    return TRUE;
                }
                break;
            }

            case WM_MOUSEMOVE: {
                TRACKMOUSEEVENT tme{};
                tme.cbSize    = sizeof(tme);
                tme.dwFlags   = TME_LEAVE;
                tme.hwndTrack = h;
                TrackMouseEvent(&tme);

                const int32_t hit = cmdbar_groups_util::hit_test_dropdown_row(
                    self->menu_layout_, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (hit != self->menu_hover_row_) {
                    self->menu_hover_row_ = hit;
                    InvalidateRect(h, nullptr, FALSE);
                    sync_hosted_hover_cursor(h, is_row_enabled(hit));
                }
                return 0;
            }

            case WM_MOUSELEAVE:
                notify_csp_cursor_changed();
                if (self->menu_hover_row_ != -1 || self->menu_press_row_ != -1) {
                    self->menu_hover_row_ = -1;
                    self->menu_press_row_ = -1;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;

            case WM_LBUTTONDOWN: {
                const int32_t hit = cmdbar_groups_util::hit_test_dropdown_row(
                    self->menu_layout_, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                self->menu_hover_row_ = hit;
                self->menu_press_row_ = is_row_enabled(hit) ? hit : -1;
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }

            case WM_LBUTTONUP: {
                const int32_t prs = self->menu_press_row_;
                self->menu_press_row_ = -1;
                const int32_t hit = cmdbar_groups_util::hit_test_dropdown_row(
                    self->menu_layout_, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
                if (hit >= 0) {
                    if (is_row_enabled(hit) && (prs == -1 || prs == hit)) {
                        const CommandBarGroupsConfig cfg_copy = self->menu_cfg_snapshot_;
                        self->execute_dropdown_row(hit, cfg_copy);
                    } else {
                        InvalidateRect(h, nullptr, FALSE);
                    }
                } else {
                    self->close_menu();
                }
                return 0;
            }

            case WM_RBUTTONUP:
                self->close_menu();
                return 0;

            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                self->paint_menu_window(h, hdc);
                EndPaint(h, &ps);
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;

            case WM_TIMER:
                if (wp == 1u) {
                    HWND host = self->host_hwnd_.load(std::memory_order_acquire);
                    HWND fg   = GetForegroundWindow();
                    DWORD fg_pid = 0;
                    if (fg) GetWindowThreadProcessId(fg, &fg_pid);
                    if ((host && (!IsWindow(host) || !IsWindowVisible(host) || IsIconic(host))) ||
                        (fg && fg_pid != GetCurrentProcessId())) {
                        self->close_menu();
                    }
                }
                return 0;

            case WM_DESTROY:
                KillTimer(h, 1u);
                if (self->menu_hwnd_ == h) self->menu_hwnd_ = nullptr;
                return 0;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    // ------------------------------------------------------------------------
    // Native CSP-Themed Name Prompt Modal Dialog (CSPTurboCmdBarNameDlg)
    // Class name begins with "CSPTurbo" so is_csp_turbo_text_input_hwnd()
    // automatically shields typing from CSP shortcuts!
    // Matches Clip Studio Paint's live dark/light theme & native modal UX:
    //   - Borderless flat CSP header bar (26px scaled, draggable, red-hover X),
    //     1px CSP outer border, DWM sharp square corners + dark/light chrome
    //     (zero classic Win32 WS_EX_DLGMODALFRAME white bevel!).
    //   - Recessed CSP input container (theme.list_bg) with vertically centered
    //     EDIT control, live accent focus ring, inline validation, Ctrl+A,
    //     Ctrl+Backspace, and zero Return/Esc/Tab beeps.
    //   - Native CSP flat OK (primary accent, auto-disabled when empty) and
    //     Cancel buttons with distinct hover/pressed/focus states, IDC_HAND
    //     cursor, full Tab/Shift+Tab/Arrow/Space/Enter/Esc keyboard support,
    //     and owner re-enabled BEFORE DestroyWindow so CSP never drops behind!
    // ------------------------------------------------------------------------
    static constexpr int kPromptEditId = 101;

    struct NamePromptState {
        const uint8_t*                            exe_base           = nullptr;
        const CommandBarGroupStore*               store              = nullptr;
        int32_t                                   exclude_index      = -1;
        CspThemePalette                           theme{};
        std::wstring                              title;
        std::wstring                              prompt_label;
        std::wstring                              initial_text;
        std::wstring                              result_text;
        cmdbar_groups_util::CmdBarPromptValidation validation{};
        cmdbar_groups_util::CmdBarPromptLayout    layout{};
        HWND                                      edit_hwnd          = nullptr;
        HBRUSH                                    edit_brush         = nullptr;
        HFONT                                     font_title         = nullptr;
        HFONT                                     font_body          = nullptr;
        HFONT                                     font_bold          = nullptr;
        HFONT                                     font_hint          = nullptr;
        uint32_t                                  dpi                = 96u;
        int                                       hover_btn          = -1; // 0=OK, 1=Cancel, 99=CloseX, 3=EditBox
        int                                       press_btn          = -1; // 0=OK, 1=Cancel, 99=CloseX
        cmdbar_groups_util::CmdBarPromptFocus     focus_id           = cmdbar_groups_util::CmdBarPromptFocus::Edit;
        bool                                      edit_focused       = true;
        bool                                      is_active          = true;
        bool                                      show_empty_error   = false;
        bool                                      suppress_en_change = false;
        bool                                      accepted           = false;
        bool                                      done               = false;
    };

    static void destroy_prompt_fonts(NamePromptState* s) noexcept {
        if (!s) return;
        if (s->font_title) { DeleteObject(s->font_title); s->font_title = nullptr; }
        if (s->font_body)  { DeleteObject(s->font_body);  s->font_body  = nullptr; }
        if (s->font_bold)  { DeleteObject(s->font_bold);  s->font_bold  = nullptr; }
        if (s->font_hint)  { DeleteObject(s->font_hint);  s->font_hint  = nullptr; }
    }

    static void create_prompt_fonts(NamePromptState* s, uint32_t dpi) noexcept {
        if (!s) return;
        destroy_prompt_fonts(s);
        s->dpi = dpi;
        const int h_12 = -cmdbar_groups_util::scale_px(12, dpi);
        const int h_11 = -cmdbar_groups_util::scale_px(11, dpi);
        s->font_title = CreateFontW(h_12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        s->font_body  = CreateFontW(h_12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        s->font_bold  = CreateFontW(h_12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        s->font_hint  = CreateFontW(h_11, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }

    static int32_t measure_prompt_font_height(HWND h, HFONT font, uint32_t dpi) noexcept {
        int32_t text_h = cmdbar_groups_util::scale_px(15, dpi);
        HDC dc = GetDC(h);
        if (dc) {
            HGDIOBJ of = font ? SelectObject(dc, font) : nullptr;
            TEXTMETRICW tm{};
            if (GetTextMetricsW(dc, &tm) && tm.tmHeight > 0) {
                text_h = static_cast<int32_t>(tm.tmHeight);
            }
            if (of) SelectObject(dc, of);
            ReleaseDC(h, dc);
        }
        return text_h;
    }

    static void layout_prompt_controls(HWND h, NamePromptState* s) noexcept {
        if (!s || !h || !IsWindow(h)) return;
        RECT cr{};
        GetClientRect(h, &cr);
        const int32_t cw = std::max<int32_t>(1, cr.right - cr.left);
        const int32_t ch = std::max<int32_t>(1, cr.bottom - cr.top);
        const int32_t th = measure_prompt_font_height(h, s->font_body, s->dpi);
        s->layout = cmdbar_groups_util::compute_name_prompt_layout(cw, ch, th, s->dpi);
        if (s->edit_hwnd && IsWindow(s->edit_hwnd)) {
            SendMessageW(s->edit_hwnd, WM_SETFONT, reinterpret_cast<WPARAM>(s->font_body), FALSE);
            const RECT& ec = s->layout.rc_edit_ctrl;
            MoveWindow(s->edit_hwnd, ec.left, ec.top,
                       std::max<int>(8, ec.right - ec.left),
                       std::max<int>(10, ec.bottom - ec.top), TRUE);
            SendMessageW(s->edit_hwnd, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(1, 1));
        }
    }

    static void refresh_prompt_validation(NamePromptState* s, bool from_user_edit) noexcept {
        if (!s) return;
        wchar_t buf[128]{};
        if (s->edit_hwnd && IsWindow(s->edit_hwnd)) {
            GetWindowTextW(s->edit_hwnd, buf, 128);
        }
        s->validation = cmdbar_groups_util::validate_group_name_input(buf, s->store, s->exclude_index);
        if (s->validation.can_accept) {
            s->show_empty_error = false;
        } else if (from_user_edit) {
            s->show_empty_error = true;
        }
        if (!s->validation.can_accept && s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Ok) {
            s->focus_id = cmdbar_groups_util::CmdBarPromptFocus::Edit;
        }
    }

    static LRESULT CALLBACK prompt_edit_subclass_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return prompt_edit_subclass_proc_impl(h, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(h, msg, wp, lp);
        }
    }

    static LRESULT prompt_edit_subclass_proc_impl(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* orig = reinterpret_cast<WNDPROC>(GetPropW(h, L"CspTurboOrigEditProc"));
        if (msg == WM_NCDESTROY) {
            RemovePropW(h, L"CspTurboOrigEditProc");
            if (orig) {
                SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(orig));
                return CallWindowProcW(orig, h, msg, wp, lp);
            }
            return DefWindowProcW(h, msg, wp, lp);
        }
        if (msg == WM_GETDLGCODE) {
            return DLGC_WANTCHARS | DLGC_WANTARROWS;
        }
        if (msg == WM_KEYDOWN) {
            const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
            const bool alt   = (GetKeyState(VK_MENU)    & 0x8000) != 0;
            HWND parent = GetParent(h);
            if (wp == VK_RETURN) {
                if (parent && IsWindow(parent)) PostMessageW(parent, WM_APP + 1, 1, 0);
                return 0;
            }
            if (wp == VK_ESCAPE) {
                if (parent && IsWindow(parent)) PostMessageW(parent, WM_APP + 1, 0, 0);
                return 0;
            }
            if (wp == VK_TAB && !ctrl && !alt) {
                if (parent && IsWindow(parent)) PostMessageW(parent, WM_APP + 2, shift ? 1 : 0, 0);
                return 0;
            }
            if (ctrl && !alt && !shift && (wp == 'A' || wp == 'a')) {
                SendMessageW(h, EM_SETSEL, 0, -1);
                return 0;
            }
            if (ctrl && !alt && wp == VK_BACK) {
                DWORD sel_s = 0, sel_e = 0;
                SendMessageW(h, EM_GETSEL, reinterpret_cast<WPARAM>(&sel_s), reinterpret_cast<LPARAM>(&sel_e));
                if (sel_s != sel_e) {
                    SendMessageW(h, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
                } else if (sel_s > 0u) {
                    wchar_t buf[128]{};
                    GetWindowTextW(h, buf, 128);
                    const auto rng = cmdbar_groups_util::compute_ctrl_backspace_range(buf, sel_s);
                    if (rng.start < rng.end) {
                        SendMessageW(h, EM_SETSEL, static_cast<WPARAM>(rng.start), static_cast<LPARAM>(rng.end));
                        SendMessageW(h, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
                    }
                }
                return 0;
            }
        }
        if (msg == WM_CHAR) {
            // Suppress single-line EDIT control error beeps on Return, Esc, Tab, Ctrl+A, Ctrl+Backspace
            if (wp == L'\r' || wp == L'\n' || wp == 0x1Bu || wp == L'\t' || wp == 0x01u || wp == 0x7Fu) {
                return 0;
            }
        }
        return orig ? CallWindowProcW(orig, h, msg, wp, lp) : DefWindowProcW(h, msg, wp, lp);
    }

    static LRESULT CALLBACK prompt_wnd_proc_static(HWND h, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return prompt_wnd_proc_static_impl(h, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(h, msg, wp, lp);
        }
    }

    static LRESULT prompt_wnd_proc_static_impl(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* s = reinterpret_cast<NamePromptState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (!s) return DefWindowProcW(h, msg, wp, lp);

        auto accept_now = [&]() {
            refresh_prompt_validation(s, false);
            if (!s->validation.can_accept) {
                s->show_empty_error = true;
                s->focus_id         = cmdbar_groups_util::CmdBarPromptFocus::Edit;
                if (s->edit_hwnd && IsWindow(s->edit_hwnd)) SetFocus(s->edit_hwnd);
                InvalidateRect(h, nullptr, FALSE);
                return;
            }
            s->result_text = s->validation.sanitized;
            s->accepted    = true;
            s->done        = true;
            PostMessageW(h, WM_NULL, 0, 0);
        };

        auto cancel_now = [&]() {
            s->accepted = false;
            s->done     = true;
            PostMessageW(h, WM_NULL, 0, 0);
        };

        auto apply_focus_target = [&](cmdbar_groups_util::CmdBarPromptFocus target) {
            if (target == cmdbar_groups_util::CmdBarPromptFocus::Ok && !s->validation.can_accept) {
                target = cmdbar_groups_util::CmdBarPromptFocus::Edit;
            }
            s->focus_id = target;
            if (target == cmdbar_groups_util::CmdBarPromptFocus::Edit) {
                s->edit_focused = true;
                if (s->edit_hwnd && IsWindow(s->edit_hwnd)) {
                    SetFocus(s->edit_hwnd);
                    SendMessageW(s->edit_hwnd, EM_SETSEL, 0, -1);
                }
            } else {
                s->edit_focused = false;
                SetFocus(h);
            }
            InvalidateRect(h, nullptr, FALSE);
        };

        switch (msg) {
            case WM_CREATE: {
                s->edit_brush = CreateSolidBrush(s->theme.list_bg);
                s->suppress_en_change = true;
                s->edit_hwnd = CreateWindowExW(
                    0, L"EDIT", s->initial_text.c_str(),
                    WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                    0, 0, 100, 16,
                    h, reinterpret_cast<HMENU>(static_cast<intptr_t>(kPromptEditId)),
                    GetModuleHandleW(nullptr), nullptr);
                if (s->edit_hwnd) {
                    SendMessageW(s->edit_hwnd, EM_SETLIMITTEXT, static_cast<WPARAM>(cmdbar_groups_util::kMaxGroupNameLen), 0);
                    enable_csp_dark_scrollbars(s->edit_hwnd, s->theme.is_dark);
                    auto orig = reinterpret_cast<WNDPROC>(
                        SetWindowLongPtrW(s->edit_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&prompt_edit_subclass_proc)));
                    if (orig) SetPropW(s->edit_hwnd, L"CspTurboOrigEditProc", reinterpret_cast<HANDLE>(orig));
                }
                s->suppress_en_change = false;
                layout_prompt_controls(h, s);
                refresh_prompt_validation(s, false);
                return 0;
            }

            case WM_APP + 1:
                if (wp == 1) {
                    if (s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Cancel) {
                        cancel_now();
                    } else {
                        accept_now();
                    }
                } else {
                    cancel_now();
                }
                return 0;

            case WM_APP + 2: {
                const int32_t dir = (wp != 0) ? -1 : +1;
                const auto next = cmdbar_groups_util::cycle_prompt_focus(
                    s->focus_id, dir, s->validation.can_accept);
                apply_focus_target(next);
                return 0;
            }

            case WM_COMMAND: {
                if (LOWORD(wp) == kPromptEditId) {
                    const UINT code = HIWORD(wp);
                    if (code == EN_CHANGE && !s->suppress_en_change) {
                        refresh_prompt_validation(s, true);
                        InvalidateRect(h, nullptr, FALSE);
                    } else if (code == EN_SETFOCUS) {
                        s->edit_focused = true;
                        s->focus_id     = cmdbar_groups_util::CmdBarPromptFocus::Edit;
                        InvalidateRect(h, nullptr, FALSE);
                    } else if (code == EN_KILLFOCUS) {
                        s->edit_focused = false;
                        InvalidateRect(h, nullptr, FALSE);
                    }
                    return 0;
                }
                break;
            }

            case WM_CTLCOLOREDIT:
            case WM_CTLCOLORSTATIC: {
                HDC ehdc = reinterpret_cast<HDC>(wp);
                SetTextColor(ehdc, s->theme.text);
                SetBkColor(ehdc, s->theme.list_bg);
                return reinterpret_cast<LRESULT>(s->edit_brush);
            }

            case WM_ACTIVATE: {
                const bool active = (LOWORD(wp) != WA_INACTIVE);
                s->is_active = active;
                if (active && s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Edit &&
                    s->edit_hwnd && IsWindow(s->edit_hwnd)) {
                    SetFocus(s->edit_hwnd);
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }

            case WM_NCACTIVATE: {
                s->is_active = (wp != FALSE);
                InvalidateRect(h, nullptr, FALSE);
                return TRUE;
            }

            case WM_NCLBUTTONDBLCLK: {
                if (wp == HTCAPTION) return 0; // Fixed-size modal dialog never maximizes on titlebar double-click
                break;
            }

            case WM_SETCURSOR: {
                LRESULT cres = 0;
                HWND target = reinterpret_cast<HWND>(wp);
                if (target == h && LOWORD(lp) == HTCLIENT) {
                    POINT pt{};
                    GetCursorPos(&pt);
                    ScreenToClient(h, &pt);
                    const auto hit = cmdbar_groups_util::hit_test_name_prompt(
                        s->layout, pt.x, pt.y, s->validation.can_accept);
                    HCURSOR want = csp_arrow_cursor();
                    if (hit == cmdbar_groups_util::CmdBarPromptHit::Ok ||
                        hit == cmdbar_groups_util::CmdBarPromptHit::Cancel ||
                        hit == cmdbar_groups_util::CmdBarPromptHit::CloseX) {
                        want = csp_hand_cursor();
                    } else if (hit == cmdbar_groups_util::CmdBarPromptHit::EditBox) {
                        static HCURSOR s_ibeam = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_IBEAM));
                        want = s_ibeam ? s_ibeam : csp_arrow_cursor();
                    }
                    if (handle_csp_hosted_setcursor(h, wp, lp, cres, want)) return cres;
                } else if (handle_csp_hosted_setcursor(h, wp, lp, cres, csp_arrow_cursor())) {
                    return cres;
                }
                break;
            }

            case WM_NCHITTEST: {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                ScreenToClient(h, &pt);
                const auto hit = cmdbar_groups_util::hit_test_name_prompt(
                    s->layout, pt.x, pt.y, s->validation.can_accept);
                if (hit == cmdbar_groups_util::CmdBarPromptHit::TitleDrag) {
                    return HTCAPTION;
                }
                return HTCLIENT;
            }

            case WM_MOUSEMOVE: {
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 };
                TrackMouseEvent(&tme);

                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                const auto hit = cmdbar_groups_util::hit_test_name_prompt(
                    s->layout, pt.x, pt.y, s->validation.can_accept);
                int hov = -1;
                if (hit == cmdbar_groups_util::CmdBarPromptHit::CloseX)       hov = 99;
                else if (hit == cmdbar_groups_util::CmdBarPromptHit::Ok)      hov = 0;
                else if (hit == cmdbar_groups_util::CmdBarPromptHit::Cancel)  hov = 1;
                else if (hit == cmdbar_groups_util::CmdBarPromptHit::EditBox) hov = 3;
                if (hov != s->hover_btn) {
                    s->hover_btn = hov;
                    InvalidateRect(h, nullptr, FALSE);
                    if (hov == 0 || hov == 1 || hov == 99) {
                        sync_hosted_hover_cursor(h, true);
                    } else if (hov == 3) {
                        static HCURSOR s_ibeam = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_IBEAM));
                        sync_hosted_hover_cursor(h, false, s_ibeam);
                    } else {
                        sync_hosted_hover_cursor(h, false);
                    }
                }
                return 0;
            }

            case WM_MOUSELEAVE:
                notify_csp_cursor_changed();
                if (s->hover_btn != -1) {
                    s->hover_btn = -1;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;

            case WM_CAPTURECHANGED:
                if (s->press_btn != -1) {
                    s->press_btn = -1;
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;

            case WM_LBUTTONDBLCLK:
            case WM_LBUTTONDOWN: {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                const auto hit = cmdbar_groups_util::hit_test_name_prompt(
                    s->layout, pt.x, pt.y, s->validation.can_accept);
                s->press_btn = -1;
                if (hit == cmdbar_groups_util::CmdBarPromptHit::CloseX) {
                    s->press_btn = 99;
                    s->hover_btn = 99;
                } else if (hit == cmdbar_groups_util::CmdBarPromptHit::Ok) {
                    s->press_btn = 0;
                    s->hover_btn = 0;
                } else if (hit == cmdbar_groups_util::CmdBarPromptHit::Cancel) {
                    s->press_btn = 1;
                    s->hover_btn = 1;
                } else if (hit == cmdbar_groups_util::CmdBarPromptHit::OkDisabled) {
                    s->show_empty_error = true;
                    s->focus_id         = cmdbar_groups_util::CmdBarPromptFocus::Edit;
                    if (s->edit_hwnd && IsWindow(s->edit_hwnd)) SetFocus(s->edit_hwnd);
                    InvalidateRect(h, nullptr, FALSE);
                    return 0;
                } else if (hit == cmdbar_groups_util::CmdBarPromptHit::EditBox) {
                    s->focus_id     = cmdbar_groups_util::CmdBarPromptFocus::Edit;
                    s->edit_focused = true;
                    if (s->edit_hwnd && IsWindow(s->edit_hwnd)) {
                        SetFocus(s->edit_hwnd);
                        const int pos = (pt.x < s->layout.rc_edit_ctrl.left) ? 0 : -1;
                        SendMessageW(s->edit_hwnd, EM_SETSEL, static_cast<WPARAM>(pos), static_cast<LPARAM>(pos));
                    }
                    InvalidateRect(h, nullptr, FALSE);
                    return 0;
                }
                if (s->press_btn != -1) {
                    SetCapture(h);
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }

            case WM_LBUTTONUP: {
                // CRITICAL: Save & clear press_btn BEFORE ReleaseCapture()!
                // ReleaseCapture() synchronously dispatches WM_CAPTURECHANGED which clears press_btn.
                const int p = s->press_btn;
                s->press_btn = -1;
                if (GetCapture() == h) ReleaseCapture();

                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                const auto hit = cmdbar_groups_util::hit_test_name_prompt(
                    s->layout, pt.x, pt.y, s->validation.can_accept);
                if (p == 99 && hit == cmdbar_groups_util::CmdBarPromptHit::CloseX) {
                    cancel_now();
                } else if (p == 0 && hit == cmdbar_groups_util::CmdBarPromptHit::Ok) {
                    accept_now();
                } else if (p == 1 && hit == cmdbar_groups_util::CmdBarPromptHit::Cancel) {
                    cancel_now();
                } else {
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }

            case WM_KEYDOWN: {
                if (wp == VK_RETURN) {
                    if (s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Cancel) cancel_now();
                    else accept_now();
                    return 0;
                }
                if (wp == VK_ESCAPE) {
                    cancel_now();
                    return 0;
                }
                if (wp == VK_SPACE) {
                    if (s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Ok) accept_now();
                    else if (s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Cancel) cancel_now();
                    return 0;
                }
                if (wp == VK_TAB) {
                    const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    const auto next = cmdbar_groups_util::cycle_prompt_focus(
                        s->focus_id, shift ? -1 : +1, s->validation.can_accept);
                    apply_focus_target(next);
                    return 0;
                }
                if ((wp == VK_LEFT || wp == VK_RIGHT) &&
                    s->focus_id != cmdbar_groups_util::CmdBarPromptFocus::Edit) {
                    if (s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Ok) {
                        apply_focus_target(cmdbar_groups_util::CmdBarPromptFocus::Cancel);
                    } else if (s->validation.can_accept) {
                        apply_focus_target(cmdbar_groups_util::CmdBarPromptFocus::Ok);
                    }
                    return 0;
                }
                return 0;
            }

            case 0x02E0u /*WM_DPICHANGED*/: {
                const uint32_t new_dpi = LOWORD(wp);
                if (new_dpi >= 72u && new_dpi <= 480u && new_dpi != s->dpi) {
                    create_prompt_fonts(s, new_dpi);
                    if (const auto* sug = reinterpret_cast<const RECT*>(lp)) {
                        SetWindowPos(h, nullptr, sug->left, sug->top,
                                     sug->right - sug->left, sug->bottom - sug->top,
                                     SWP_NOZORDER | SWP_NOACTIVATE);
                    }
                    layout_prompt_controls(h, s);
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }

            case WM_CLOSE:
                cancel_now();
                return 0;

            case WM_DESTROY:
                if (s->edit_brush) { DeleteObject(s->edit_brush); s->edit_brush = nullptr; }
                return 0;

            case WM_PAINT: {
                // Live theme sync if CSP switches Dark/Light while dialog is open
                if (s->exe_base) {
                    const CspThemePalette nt = query_csp_theme(s->exe_base);
                    if (nt.signature != s->theme.signature) {
                        s->theme = nt;
                        if (s->edit_brush) DeleteObject(s->edit_brush);
                        s->edit_brush = CreateSolidBrush(s->theme.list_bg);
                        apply_csp_window_chrome(h, s->theme);
                        if (s->edit_hwnd && IsWindow(s->edit_hwnd)) {
                            enable_csp_dark_scrollbars(s->edit_hwnd, s->theme.is_dark);
                            InvalidateRect(s->edit_hwnd, nullptr, TRUE);
                        }
                    }
                }

                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                RECT cr{};
                GetClientRect(h, &cr);
                const int cw = std::max<int>(1, cr.right - cr.left);
                const int ch = std::max<int>(1, cr.bottom - cr.top);
                if (cw != s->layout.cw || ch != s->layout.ch) {
                    layout_prompt_controls(h, s);
                }

                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP mbmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ mold = SelectObject(mem, mbmp);

                auto fill_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    HBRUSH br = CreateSolidBrush(c);
                    FillRect(mem, &r, br);
                    DeleteObject(br);
                };
                auto frame_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    HBRUSH br = CreateSolidBrush(c);
                    FrameRect(mem, &r, br);
                    DeleteObject(br);
                };

                const auto& lay = s->layout;
                SetBkMode(mem, TRANSPARENT);
                fill_r(RECT{ 0, 0, cw, ch }, s->theme.bg);

                // Flat CSP Header Strip (matching show_csp_modal_dialog & native CSP dialogs)
                fill_r(lay.rc_titlebar, s->theme.header_bg);
                fill_r(RECT{ 1, lay.title_h, cw - 1, lay.title_h + 1 }, s->theme.group_border);
                if (s->font_title) SelectObject(mem, s->font_title);
                SetTextColor(mem, s->is_active ? s->theme.group_title : s->theme.muted);
                RECT tr = lay.rc_title_text;
                DrawTextW(mem, s->title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                // Close X button
                const bool x_hov = (s->hover_btn == 99);
                const bool x_prs = (s->press_btn == 99) && x_hov;
                if (x_prs)      fill_r(lay.rc_close, RGB(0x9A, 0x2E, 0x2E));
                else if (x_hov) fill_r(lay.rc_close, RGB(0xB8, 0x3A, 0x3A));
                const COLORREF x_col = (x_hov || x_prs)
                    ? RGB(0xFF, 0xFF, 0xFF)
                    : (s->is_active ? s->theme.text : s->theme.muted);
                HPEN xpn = CreatePen(PS_SOLID, 1, x_col);
                HGDIOBJ oxp = SelectObject(mem, xpn);
                const int xcx  = (lay.rc_close.left + lay.rc_close.right) / 2;
                const int xcy  = (lay.rc_close.top  + lay.rc_close.bottom) / 2;
                const int xrad = cmdbar_groups_util::scale_px(4, s->dpi);
                MoveToEx(mem, xcx - xrad, xcy - xrad, nullptr); LineTo(mem, xcx + xrad + 1, xcy + xrad + 1);
                MoveToEx(mem, xcx + xrad, xcy - xrad, nullptr); LineTo(mem, xcx - xrad - 1, xcy + xrad + 1);
                SelectObject(mem, oxp);
                DeleteObject(xpn);

                // Prompt label
                if (s->font_body) SelectObject(mem, s->font_body);
                SetTextColor(mem, s->theme.text);
                RECT lr = lay.rc_label;
                DrawTextW(mem, s->prompt_label.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                // Recessed CSP input container (seamless list_bg fill + dynamic focus/error border)
                fill_r(lay.rc_edit_box, s->theme.list_bg);
                const COLORREF eb_col = (s->show_empty_error && !s->validation.can_accept)
                    ? s->theme.caveat
                    : (s->edit_focused
                           ? s->theme.accent_bdr
                           : (s->hover_btn == 3
                                  ? detail::mix_rgb(s->theme.accent_bdr, s->theme.ctrl_border, 120)
                                  : s->theme.ctrl_border));
                frame_r(lay.rc_edit_box, eb_col);

                // Subtle inline validation / duplicate preview note (never a Win32 MessageBoxW!)
                if (!s->validation.hint.empty() && (s->show_empty_error || !s->validation.is_error)) {
                    if (s->font_hint) SelectObject(mem, s->font_hint);
                    SetTextColor(mem, s->validation.is_error ? s->theme.caveat : s->theme.muted);
                    RECT hr = lay.rc_hint;
                    DrawTextW(mem, s->validation.hint.c_str(), -1, &hr,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }

                // Footer bar + native CSP flat OK / Cancel buttons
                fill_r(lay.rc_footer, s->theme.header_bg);
                fill_r(RECT{ 1, ch - lay.footer_h, cw - 1, ch - lay.footer_h + 1 }, s->theme.group_border);

                auto draw_btn = [&](const RECT& r, const wchar_t* lbl, bool primary, int id, bool enabled, bool focused) {
                    const bool hov = enabled && (s->hover_btn == id);
                    const bool prs = enabled && (s->press_btn == id) && hov;
                    COLORREF bg{}, bd{}, fg{};
                    if (!enabled) {
                        bg = detail::mix_rgb(s->theme.ctrl_fill, s->theme.bg, 110);
                        bd = s->theme.subtab_border;
                        fg = s->theme.muted;
                    } else if (primary) {
                        bg = prs ? detail::shift_rgb(s->theme.accent, s->theme.is_dark ? -12 : -18)
                                 : (hov ? s->theme.accent_hover : s->theme.accent);
                        bd = s->theme.accent_bdr;
                        fg = s->theme.accent_text;
                    } else {
                        bg = prs ? detail::shift_rgb(s->theme.ctrl_fill, s->theme.is_dark ? -10 : -14)
                                 : (hov ? s->theme.ctrl_hover : s->theme.ctrl_fill);
                        bd = (hov || prs || focused) ? s->theme.accent_bdr : s->theme.ctrl_border;
                        fg = s->theme.text;
                    }
                    fill_r(r, bg);
                    frame_r(r, bd);
                    if (focused && enabled) {
                        RECT fr = r;
                        InflateRect(&fr, -2, -2);
                        const COLORREF fcol = primary
                            ? detail::mix_rgb(s->theme.accent_text, s->theme.accent, 185)
                            : detail::mix_rgb(s->theme.accent_bdr, s->theme.ctrl_fill, 190);
                        frame_r(fr, fcol);
                    }
                    SelectObject(mem, (primary && enabled) ? s->font_bold : s->font_body);
                    SetTextColor(mem, fg);
                    RECT br = r;
                    DrawTextW(mem, lbl, -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                };
                draw_btn(lay.rc_ok,     L"OK",     true,  0, s->validation.can_accept,
                         s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Ok);
                draw_btn(lay.rc_cancel, L"Cancel", false, 1, true,
                         s->focus_id == cmdbar_groups_util::CmdBarPromptFocus::Cancel);

                // Crisp 1px outer CSP frame
                frame_r(RECT{ 0, 0, cw, ch }, s->is_active ? s->theme.group_border : s->theme.subtab_border);

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, mold);
                DeleteObject(mbmp);
                DeleteDC(mem);
                EndPaint(h, &ps);
                return 0;
            }

            case WM_ERASEBKGND:
                return 1;
        }
        return DefWindowProcW(h, msg, wp, lp);
    }

    bool show_name_prompt_dialog(
        HWND                owner,
        const wchar_t*      title,
        const wchar_t*      prompt_label,
        const std::wstring& initial_text,
        int32_t             exclude_index,
        std::wstring&       out_text
    ) noexcept {
        return show_name_prompt_dialog_impl(
            owner, title, prompt_label, initial_text, exclude_index, out_text,
            nullptr, nullptr, false);
    }

    bool show_name_prompt_dialog_impl(
        HWND                owner,
        const wchar_t*      title,
        const wchar_t*      prompt_label,
        const std::wstring& initial_text,
        int32_t             exclude_index,
        std::wstring&       out_text,
        TestPromptReadyFn   on_ready,
        void*               on_ready_ctx,
        bool                headless_no_show
    ) noexcept {
        ensure_window_classes_registered();
        HWND root_owner = resolve_modal_owner_hwnd(owner);
        const uint32_t dpi = query_hwnd_dpi(root_owner ? root_owner : host_hwnd_.load(std::memory_order_acquire));

        NamePromptState st{};
        st.exe_base      = exe_base_;
        st.store         = &store_;
        st.exclude_index = exclude_index;
        st.theme         = query_csp_theme(exe_base_);
        st.title         = title ? title : L"Command Bar Group";
        st.prompt_label  = prompt_label ? prompt_label : L"Group name:";
        st.initial_text  = initial_text;
        create_prompt_fonts(&st, dpi);

        const SIZE dlg_sz = cmdbar_groups_util::compute_name_prompt_size(dpi);
        RECT ref_rc{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        if (root_owner && IsWindow(root_owner)) {
            GetWindowRect(root_owner, &ref_rc);
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &ref_rc, 0);
        }
        POINT ctr{ (ref_rc.left + ref_rc.right) / 2, (ref_rc.top + ref_rc.bottom) / 2 };
        RECT work = ref_rc;
        if (HMONITOR hm = MonitorFromPoint(ctr, MONITOR_DEFAULTTONEAREST)) {
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(hm, &mi)) work = mi.rcWork;
        }
        const RECT drc = cmdbar_groups_util::compute_centered_dialog_rect(ref_rc, dlg_sz.cx, dlg_sz.cy, work);

        const bool owner_was_enabled = (root_owner && IsWindow(root_owner) && IsWindowEnabled(root_owner));
        if (owner_was_enabled) EnableWindow(root_owner, FALSE);

        // Owned WS_POPUP stays cleanly above CSP without covering other apps on Alt+Tab,
        // and omits WS_EX_DLGMODALFRAME so Windows never draws a bright 3D OS border!
        const DWORD ex_style = root_owner ? WS_EX_TOOLWINDOW : (WS_EX_TOPMOST | WS_EX_TOOLWINDOW);
        HWND dlg = CreateWindowExW(
            ex_style,
            prompt_class_name(),
            st.title.c_str(),
            WS_POPUP | WS_CLIPCHILDREN,
            drc.left, drc.top, drc.right - drc.left, drc.bottom - drc.top,
            root_owner,
            nullptr,
            GetModuleHandleW(nullptr),
            &st);
        if (dlg) {
            apply_csp_window_chrome(dlg, st.theme);
            SetWindowPos(dlg, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
            if (!headless_no_show) {
                ShowWindow(dlg, SW_SHOW);
                SetForegroundWindow(dlg);
                if (st.edit_hwnd && IsWindow(st.edit_hwnd)) {
                    SetFocus(st.edit_hwnd);
                    SendMessageW(st.edit_hwnd, EM_SETSEL, 0, -1);
                }
            } else if (st.edit_hwnd && IsWindow(st.edit_hwnd)) {
                SendMessageW(st.edit_hwnd, EM_SETSEL, 0, -1);
            }

            if (on_ready) {
                on_ready(dlg, st.edit_hwnd, st.layout, on_ready_ctx);
            }

            MSG msg{};
            while (!st.done && IsWindow(dlg)) {
                const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
                if (r < 0) break;
                if (r == 0) {
                    PostQuitMessage(static_cast<int>(msg.wParam));
                    break;
                }
                const bool for_dlg = (msg.hwnd == dlg) || (msg.hwnd && IsChild(dlg, msg.hwnd));
                if (for_dlg && msg.message == WM_KEYDOWN) {
                    if (msg.wParam == VK_ESCAPE) {
                        SendMessageW(dlg, WM_APP + 1, 0, 0);
                        continue;
                    }
                    if (msg.wParam == VK_RETURN) {
                        SendMessageW(dlg, WM_APP + 1, 1, 0);
                        continue;
                    }
                    if (msg.wParam == VK_TAB) {
                        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                        SendMessageW(dlg, WM_APP + 2, shift ? 1 : 0, 0);
                        continue;
                    }
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        // CRITICAL Win32 modal order: re-enable owner BEFORE destroying dialog so CSP never
        // loses focus or drops behind other open applications!
        if (owner_was_enabled && IsWindow(root_owner)) {
            EnableWindow(root_owner, TRUE);
        }
        if (dlg && IsWindow(dlg)) {
            DestroyWindow(dlg);
        }
        if (!headless_no_show && root_owner && IsWindow(root_owner)) {
            SetForegroundWindow(root_owner);
        }
        destroy_prompt_fonts(&st);

        if (st.accepted) {
            out_text = st.result_text;
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------
    // Members
    // ------------------------------------------------------------------------
    uint8_t* exe_base_ = nullptr;
    std::wstring manifest_path_;
    std::wstring db_path_;

    CommandBarGroupStore store_{};

    // Resolved CSP symbols
    PWViewGetWinFn              fn_view_get_win_        = nullptr;
    PWViewLocRectFn             fn_view_loc_rect_       = nullptr;
    PWViewConvWinFn             fn_view_conv_win_       = nullptr;
    PWViewIsVisFn               fn_view_is_vis_         = nullptr;
    SpDtorFn                    fn_sp_dtor_             = nullptr;
    PWStrDefFn                  fn_pwstr_def_           = nullptr;
    PWStrAsciiFn                fn_pwstr_ascii_         = nullptr;
    PWStrUtf16Fn                fn_pwstr_utf16_         = nullptr;
    PWStrDtorFn                 fn_pwstr_dtor_          = nullptr;
    PrefDbOpenPathFn            fn_prefdb_open_         = nullptr;
    ModelLoadFromDbFn           fn_model_load_db_       = nullptr;
    ModelSaveToDbFn             fn_model_save_db_       = nullptr;
    ModelClearSetsFn            fn_model_clear_         = nullptr;
    ViewLayoutImplFn            fn_view_layout_         = nullptr;
    ToolBarModelNotifyChangedFn fn_orig_notify_changed_ = nullptr;
    ToolBarModelSaveDefaultFn   fn_orig_save_default_   = nullptr;
    HudToastFn                  on_hud_toast_           = nullptr;
    SoundChimeFn                on_sound_chime_         = nullptr;
    RawSetClassLongFn           fn_raw_set_class_long_  = nullptr;

    uint64_t vtbl_ctrl_        = 0;
    uint64_t vtbl_model_       = 0;
    uint64_t vtbl_view_        = 0;
    uint32_t urapp_cmdbar_off_ = 0x4E8u;

    // Live CSP object pointers
    std::atomic<void*> live_ctrl_{nullptr};
    std::atomic<void*> live_model_{nullptr};
    std::atomic<void*> live_view_{nullptr};
    std::atomic<void*> live_viewport_{nullptr};
    std::atomic<HWND>  host_hwnd_{nullptr};

    CmdBarBoostSharedPtr db_sp_{};

    // State & concurrency guards
    std::atomic<bool>     shutting_down_{false};
    std::atomic<bool>     in_programmatic_switch_{false};
    std::atomic<bool>     last_cfg_enabled_{true};
    std::atomic<uint32_t> last_cfg_pill_pos_{0u};
    std::atomic<int32_t>  last_reserved_left_w_{0};
    int32_t               last_relayout_want_reserve_ = 0;
    bool                  initial_relayout_done_      = false;
    bool                  stock_reverted_             = false;
    bool                  stock_backup_ensured_       = false;

    // Live geometry (host client coords + screen coords)
    std::atomic<bool> pill_valid_{false};
    std::atomic<bool> screen_bar_valid_{false};
    RECT              bar_rect_{};
    RECT              pill_rc_{};
    RECT              sep_rc_{};
    RECT              pill_clip_rc_{};
    RECT              screen_bar_rc_{};
    bool              pill_needs_backdrop_ = false;
    bool              pill_hover_          = false;
    bool              pill_click_consumed_ = false;
    uint64_t          last_pill_toggle_ms_ = 0ULL;
    uint64_t          last_boot_probe_ms_  = 0ULL;

    // Hover cursor override
    HCURSOR cur_hand_          = nullptr;
    HWND    hover_cursor_hwnd_ = nullptr;
    HCURSOR hover_cursor_orig_ = nullptr;

    // Cached GDI fonts
    uint32_t fonts_dpi_      = 0u;
    HFONT    font_pill_      = nullptr;
    HFONT    font_menu_      = nullptr;
    HFONT    font_menu_bold_ = nullptr;
    HFONT    font_menu_hdr_  = nullptr;

    // Open dropdown popup state
    HWND                   menu_hwnd_      = nullptr;
    int32_t                menu_hover_row_ = -1;
    int32_t                menu_press_row_ = -1;
    CmdBarDropdownLayout   menu_layout_{};
    CommandBarGroupsConfig menu_cfg_snapshot_{};
    std::wstring           menu_next_hk_copy_;
    std::wstring           menu_open_hk_copy_;
};

} // namespace csp_turbo
