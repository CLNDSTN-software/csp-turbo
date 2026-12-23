#pragma once
// Pen dynamics of a tool setting: what the small button beside brush size, density, opacity and so on opens. Pen
// pressure, tilt and velocity each have a curve, random has none.
//
// Actions+ stores them as "fx:1:" and the hex of the bytes CSP 5.2.1.0 itself saves in the BrushSizeEffector,
// BrushFlowEffector, ... columns of a sub tool file. Hex, because a value goes through the script's expressions, where
// the + / = of base64 mean something. The layout is PWBrushEffectorSettings::ToBlob 0x2E57FD0 and FromBlob 0x2E56D00,
// checked against every such blob in the tool files CSP ships with. All numbers are big-endian:
//   int32 x 12: header size (48; 44 without the last one), sources the setting offers, sources switched on,
//               minimum of pressure / tilt / velocity / random, 0, bytes of pressure curve, bytes of tilt curve,
//               maximum of tilt, bytes of velocity curve
//   curves, in that order: int32 12, point count, 16; then x and y of each point as doubles from 0 to 1

#include "csp_tool_prop_names.hpp"

#include <cstdint>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

namespace csp_turbo {

inline constexpr uint32_t kFxPressure = 0x10u, kFxTilt = 0x20u, kFxVelocity = 0x40u, kFxRandom = 0x80u;
inline constexpr uint32_t kFxAllSources = 0xF0u;
inline constexpr int      kFxMaxCurvePoints = 16; // the room CSP's curve object has
inline constexpr const wchar_t* kFxTag = L"fx:1:";

struct ToolFxCurve {
    int32_t count = 0;                   // 0: CSP has not made this curve
    double  xy[kFxMaxCurvePoints][2]{};
};

struct ToolFx {
    uint32_t offered      = kFxAllSources;
    uint32_t on           = 0;
    int32_t  pressure_min = 0;
    int32_t  tilt_min     = 100;
    int32_t  tilt_max     = 500;
    int32_t  velocity_min = 0;
    int32_t  random_min   = 0;           // down to -100 for hue, saturation and luminosity
    ToolFxCurve curve[3];                // pressure, tilt, velocity

    bool is_on(uint32_t source) const noexcept { return (on & offered & source) != 0u; }
};

inline constexpr uint32_t kFxCurveSource[3] = { kFxPressure, kFxTilt, kFxVelocity };

// "fx:", a version number and ":". A layer that happens to be called "fx: glow" is not one.
inline bool is_tool_fx_value(const std::wstring& v) noexcept {
    size_t at = v.find_first_not_of(L" \t\"");
    if (at == std::wstring::npos || v.compare(at, 3, L"fx:") != 0) return false;
    const size_t digits = at += 3;
    while (at < v.size() && v[at] >= L'0' && v[at] <= L'9') ++at;
    return at > digits && at < v.size() && v[at] == L':';
}

// The ranges are the ones CSP's own setters keep to (0x2E585B0, 0x2E58570). Null when the values are fine.
inline const wchar_t* tool_fx_problem(const ToolFx& f) noexcept {
    const auto in = [](int32_t v, int32_t lo, int32_t hi) { return v >= lo && v <= hi; };
    if ((f.offered | f.on) & ~0xFFFu) return L"unknown pen dynamics";
    if (!in(f.pressure_min, 0, 100) || !in(f.tilt_min, 0, 100) || !in(f.velocity_min, 0, 100) ||
        !in(f.random_min, -100, 100) || !in(f.tilt_max, 100, 1000)) {
        return L"a minimum or maximum is out of range";
    }
    for (int i = 0; i < 3; ++i) {
        const ToolFxCurve& c = f.curve[i];
        if (c.count == 0) {
            if (f.is_on(kFxCurveSource[i])) return L"a curve is missing";
            continue;
        }
        if (!in(c.count, 2, kFxMaxCurvePoints)) return L"a curve has too few or too many points";
        for (int p = 0; p < c.count; ++p) {
            for (const double v : c.xy[p]) {
                if (!(v >= -1e-6 && v <= 1.0 + 1e-6)) return L"a curve point is out of range"; // also catches NaN
            }
            if (p > 0 && c.xy[p][0] < c.xy[p - 1][0]) return L"the curve points are not in order";
        }
    }
    return nullptr;
}

inline std::vector<uint8_t> tool_fx_to_bytes(const ToolFx& f) {
    std::vector<uint8_t> out;
    const auto put32 = [&](int32_t v) {
        for (int s = 24; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>(static_cast<uint32_t>(v) >> s));
    };
    const auto put_dbl = [&](double d) {
        uint64_t u = 0;
        std::memcpy(&u, &d, sizeof(u));
        for (int s = 56; s >= 0; s -= 8) out.push_back(static_cast<uint8_t>(u >> s));
    };
    const auto size_of = [](const ToolFxCurve& c) { return c.count > 0 ? 12 + 16 * c.count : 0; };
    for (const int32_t v : { 48, static_cast<int32_t>(f.offered), static_cast<int32_t>(f.on), f.pressure_min, f.tilt_min,
                             f.velocity_min, f.random_min, 0, size_of(f.curve[0]), size_of(f.curve[1]), f.tilt_max,
                             size_of(f.curve[2]) }) {
        put32(v);
    }
    for (const ToolFxCurve& c : f.curve) {
        if (c.count <= 0) continue;
        put32(12); put32(c.count); put32(16);
        for (int p = 0; p < c.count; ++p) { put_dbl(c.xy[p][0]); put_dbl(c.xy[p][1]); }
    }
    return out;
}

// Empty when `f` holds something CSP would not have saved.
inline std::wstring encode_tool_fx(const ToolFx& f) {
    if (tool_fx_problem(f)) return {};
    std::wstring out = kFxTag;
    for (const uint8_t b : tool_fx_to_bytes(f)) {
        out.push_back(L"0123456789abcdef"[b >> 4]);
        out.push_back(L"0123456789abcdef"[b & 15]);
    }
    return out;
}

// Null on success, otherwise why the text is refused. Nothing here reaches CSP unless every length, count and number holds.
inline const wchar_t* decode_tool_fx(const std::wstring& text, ToolFx& out) {
    out = {};
    size_t b = 0, e = text.size();
    while (b < e && (text[b] == L' ' || text[b] == L'\t' || text[b] == L'"')) ++b;
    while (e > b && (text[e - 1] == L' ' || text[e - 1] == L'\t' || text[e - 1] == L'"')) --e;
    if (!is_tool_fx_value(text)) return L"these are not saved pen dynamics";
    const size_t tag = std::wcslen(kFxTag);
    if (e - b < tag || text.compare(b, tag, kFxTag) != 0) return L"saved by a newer CSP Turbo";
    b += tag;

    constexpr size_t kMaxBytes = 48u + 3u * (12u + 16u * kFxMaxCurvePoints);
    if (((e - b) & 1u) != 0u || (e - b) / 2 < 44u) return L"the saved pen dynamics are cut off";
    if ((e - b) / 2 > kMaxBytes) return L"the saved pen dynamics are too long";
    std::vector<uint8_t> raw;
    raw.reserve((e - b) / 2);
    const auto nibble = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
    };
    for (size_t i = b; i < e; i += 2) {
        const int hi = nibble(text[i]), lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0) return L"the saved pen dynamics are damaged";
        raw.push_back(static_cast<uint8_t>(hi * 16 + lo));
    }
    const auto get32 = [&](size_t at) {
        return static_cast<int32_t>((static_cast<uint32_t>(raw[at]) << 24) | (static_cast<uint32_t>(raw[at + 1]) << 16) |
                                    (static_cast<uint32_t>(raw[at + 2]) << 8) | raw[at + 3]);
    };
    const int32_t header = get32(0);
    if ((header != 44 && header != 48) || raw.size() < static_cast<size_t>(header)) return L"the saved pen dynamics are damaged";
    ToolFx f{};
    f.offered      = static_cast<uint32_t>(get32(4));
    f.on           = static_cast<uint32_t>(get32(8));
    f.pressure_min = get32(12);
    f.tilt_min     = get32(16);
    f.velocity_min = get32(20);
    f.random_min   = get32(24);
    f.tilt_max     = get32(40);
    const int32_t bytes[3] = { get32(32), get32(36), header == 48 ? get32(44) : 0 };
    size_t at = static_cast<size_t>(header);
    for (int i = 0; i < 3; ++i) {
        if (bytes[i] == 0) continue;
        if (bytes[i] < 12 || raw.size() - at < static_cast<size_t>(bytes[i])) return L"the saved pen dynamics are cut off";
        const int32_t n = get32(at + 4);
        if (get32(at) != 12 || get32(at + 8) != 16 || n < 2 || n > kFxMaxCurvePoints || bytes[i] != 12 + 16 * n) {
            return L"a saved curve is damaged";
        }
        f.curve[i].count = n;
        for (int p = 0; p < n * 2; ++p) {
            uint64_t u = 0;
            for (int k = 0; k < 8; ++k) u = (u << 8) | raw[at + 12u + static_cast<size_t>(p) * 8u + static_cast<size_t>(k)];
            std::memcpy(&f.curve[i].xy[p / 2][p % 2], &u, sizeof(u));
        }
        at += static_cast<size_t>(bytes[i]);
    }
    if (at != raw.size()) return L"the saved pen dynamics have extra data";
    if (const wchar_t* why = tool_fx_problem(f)) return why;
    out = f;
    return nullptr;
}

// Null when `now`, read back from CSP, is what was asked for; otherwise what differs. Only the sources the tool offers
// count, and a curve only when it was asked for: CSP makes no curve for a source that was never on.
inline const wchar_t* tool_fx_difference(const ToolFx& want, const ToolFx& now) noexcept {
    const auto differs = [&](uint32_t source, int32_t a, int32_t b, int curve) {
        if ((now.offered & source) == 0u) return want.is_on(source);
        if (want.is_on(source) != now.is_on(source) || a != b) return true;
        if (curve < 0 || want.curve[curve].count == 0) return false;
        const ToolFxCurve& w = want.curve[curve];
        const ToolFxCurve& n = now.curve[curve];
        if (n.count == 0) return want.is_on(source);
        return w.count != n.count || std::memcmp(w.xy, n.xy, static_cast<size_t>(w.count) * sizeof(w.xy[0])) != 0;
    };
    if (differs(kFxPressure, want.pressure_min, now.pressure_min, 0)) return L"pen pressure";
    if (differs(kFxTilt, want.tilt_min, now.tilt_min, 1) ||
        ((now.offered & kFxTilt) != 0u && want.tilt_max != now.tilt_max)) {
        return L"tilt";
    }
    if (differs(kFxVelocity, want.velocity_min, now.velocity_min, 2)) return L"velocity";
    if (differs(kFxRandom, want.random_min, now.random_min, -1)) return L"random";
    return nullptr;
}

// "pen pressure = on, minimum 20%, curve with 4 points; random = on, minimum 10%"
inline std::wstring describe_tool_fx(const ToolFx& f) {
    std::wstring out;
    const auto add = [&](const wchar_t* name, uint32_t source, const std::wstring& range, const ToolFxCurve* c) {
        if (!f.is_on(source)) return;
        if (!out.empty()) out += L"; ";
        out += std::wstring(name) + L" = on, " + range;
        if (c) out += L", curve with " + std::to_wstring(c->count) + L" points";
    };
    const auto minimum = [](int32_t v) { return L"minimum " + std::to_wstring(v) + L"%"; };
    add(L"pen pressure", kFxPressure, minimum(f.pressure_min), &f.curve[0]);
    add(L"tilt",         kFxTilt,     minimum(f.tilt_min) + L", maximum " + std::to_wstring(f.tilt_max) + L"%", &f.curve[1]);
    add(L"velocity",     kFxVelocity, minimum(f.velocity_min), &f.curve[2]);
    add(L"random",       kFxRandom,   minimum(f.random_min), nullptr);
    return out.empty() ? std::wstring(L"pen dynamics = off") : out;
}

// What a person sees in place of a stored value; any other value stays as it is.
inline std::wstring shown_state_value(const std::wstring& v) {
    if (!is_tool_fx_value(v)) return v;
    ToolFx f{};
    return decode_tool_fx(v, f) ? std::wstring(L"pen pressure = saved curve") : describe_tool_fx(f);
}

// "brush density: pen pressure" -> "brush density"; the value names the sources itself.
inline std::wstring tool_fx_subject(const std::wstring& name) {
    static constexpr wchar_t kSuffix[] = L": pen pressure";
    const size_t n = std::size(kSuffix) - 1;
    return (name.size() > n && name.compare(name.size() - n, n, kSuffix) == 0) ? name.substr(0, name.size() - n) : name;
}

} // namespace csp_turbo
