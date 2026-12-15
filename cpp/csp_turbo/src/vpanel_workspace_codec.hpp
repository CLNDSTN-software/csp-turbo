#pragma once
// ============================================================================
// CSP-Turbo: Clip Studio Paint Workspace DockPlacement Binary Codec & Sanitizer
// ============================================================================
// Pure, standalone, bounds-checked C++17 parser/writer/sanitizer for Clip Studio
// Paint 5.2.1.0's binary PWDictionary/PWList dockplacement stream (used by both
// Placement\dock and WorkSpace\*.spws).
//
// Wire format verified byte-for-byte against CLIPStudioPaint.exe 5.2.1.0:
//   - PWDictionary::Serialize   @ RVA 0x1C0E7E0 / Deserialize @ RVA 0x1C0EE10
//   - PWList::Deserialize       @ RVA 0x1C1C9F0
//   - BinaryWriter::WriteInt    @ RVA 0x1E54740 / ReadInt     @ RVA 0x1E55A60
//   - BinaryWriter::WriteString @ RVA 0x1E55140 / ReadString  @ RVA 0x1E564A0
//   - BinaryWriter::WriteValue  @ RVA 0x1E54870 / ReadValue   @ RVA 0x1E55B60
//   - PWDock::OnSerialize       @ RVA 0x1C78C60 / OnDeserialize @ RVA 0x1C785BA
//   - DeserializeDock           @ RVA 0x1C517C0 (rejects child != "PWBooth")
//   - ApplyDockPlacement        @ RVA 0x1C53780 (center PWDock drops non-PWBooth)
//
// Purpose (Issue #115):
//   1. Never allow nested "PWDock" entries inside side PWDockContainer columns
//      or inside the center PWDock to be written to Placement\dock or .spws, so
//      all saved layouts are 100% stock-CSP-valid (even if CSP-Turbo is disabled
//      or uninstalled).
//   2. On workspace load (URApp::ApplyWorkspace), transparently flatten legacy
//      .spws / Placement\dock blobs that contain nested "PWDock"s so stock CSP
//      never triggers its factory-default workspace reset, while extracting the
//      split tree keyed by stable palettekind* tenant identifiers so CSP-Turbo
//      can reconstruct the splits right after ApplyWorkspace completes.
// ============================================================================

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace csp_turbo::vpanel_codec {

static constexpr uint8_t  kTagString       = 0x06u;
static constexpr uint8_t  kTagBytes        = 0x07u;
static constexpr uint8_t  kTagInt16        = 0x12u;
static constexpr uint8_t  kTagInt32        = 0x13u;
static constexpr uint8_t  kTagInt64        = 0x14u;
static constexpr uint8_t  kTagFloat        = 0x15u;
static constexpr uint8_t  kTagList         = 0x48u;
static constexpr uint8_t  kTagDict         = 0x49u;

static constexpr uint32_t kMaxParseDepth   = 64u;
static constexpr uint32_t kMaxParseNodes   = 65536u;
static constexpr uint32_t kMaxFlattenDepth = 16u;
static constexpr const char* kEmbeddedSplitsKey = "cspturbo_vpanel_splits";

enum class ExtractedOrient : uint8_t {
    Horizontal = 1,
    Vertical   = 2,
};

enum class ExtractedHostKind : uint8_t {
    SideColumn  = 0,
    BottomDock  = 1,
    NestedSplit = 2,
};

struct ExtractedSplitSpec {
    std::string              row_key;
    std::vector<std::string> pane_keys; // "pk_<tenant1>[+<tenant2>...]" or "splitref_<child_row_key>"
    std::vector<float>       ratios;
    ExtractedOrient          orient          = ExtractedOrient::Horizontal;
    std::string              parent_key;
    ExtractedHostKind        host_kind       = ExtractedHostKind::SideColumn;
    int32_t                  outer_extent_px = 0; // Outer split height (in V parent) or width (in H parent)
};

struct PwDict;
struct PwList;

struct PwValue {
    uint8_t                  tag = 0;
    std::vector<uint8_t>     raw;  // Used for all non-container tags (verbatim round-trip)
    std::unique_ptr<PwDict>  dict; // Used when tag == kTagDict (0x49)
    std::unique_ptr<PwList>  list; // Used when tag == kTagList (0x48)

    PwValue() = default;
    PwValue(PwValue&&) noexcept = default;
    PwValue& operator=(PwValue&&) noexcept = default;
    PwValue(const PwValue& o);
    PwValue& operator=(const PwValue& o);

    std::string as_string() const {
        if (tag != kTagString) return {};
        return std::string(reinterpret_cast<const char*>(raw.data()), raw.size());
    }
};

struct PwDict {
    std::vector<std::pair<std::string, PwValue>> attrs;
    std::vector<std::pair<std::string, PwValue>> entries;

    std::string type_name() const {
        for (const auto& kv : attrs) {
            if (kv.first == "typename" && kv.second.tag == kTagString) {
                return kv.second.as_string();
            }
        }
        return {};
    }

    const PwValue* find_entry(const char* key) const noexcept {
        for (const auto& kv : entries) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }

    PwValue* find_entry_mut(const char* key) noexcept {
        for (auto& kv : entries) {
            if (kv.first == key) return &kv.second;
        }
        return nullptr;
    }
};

struct PwList {
    std::vector<std::pair<std::string, PwValue>> attrs;
    std::vector<PwValue>                         items;
};

inline PwValue::PwValue(const PwValue& o)
    : tag(o.tag), raw(o.raw) {
    if (o.dict) dict = std::make_unique<PwDict>(*o.dict);
    if (o.list) list = std::make_unique<PwList>(*o.list);
}

inline PwValue& PwValue::operator=(const PwValue& o) {
    if (this == &o) return *this;
    tag = o.tag;
    raw = o.raw;
    dict = o.dict ? std::make_unique<PwDict>(*o.dict) : nullptr;
    list = o.list ? std::make_unique<PwList>(*o.list) : nullptr;
    return *this;
}

// ============================================================================
// Low-level CSP Binary Reader / Writer (matches 0x1E54740..0x1E564F9)
// ============================================================================

struct BinReader {
    const uint8_t* ptr   = nullptr;
    size_t         size  = 0;
    size_t         pos   = 0;
    uint32_t       nodes = 0;

    size_t remaining() const noexcept { return (pos <= size) ? (size - pos) : 0u; }

    bool read_u8(uint8_t& out) noexcept {
        if (remaining() < 1u) return false;
        out = ptr[pos++];
        return true;
    }

    bool read_u16_be(uint16_t& out) noexcept {
        if (remaining() < 2u) return false;
        out = static_cast<uint16_t>((static_cast<uint16_t>(ptr[pos]) << 8) | ptr[pos + 1]);
        pos += 2u;
        return true;
    }

    bool read_u32_be(uint32_t& out) noexcept {
        if (remaining() < 4u) return false;
        out = (static_cast<uint32_t>(ptr[pos]) << 24) |
              (static_cast<uint32_t>(ptr[pos + 1]) << 16) |
              (static_cast<uint32_t>(ptr[pos + 2]) << 8) |
              static_cast<uint32_t>(ptr[pos + 3]);
        pos += 4u;
        return true;
    }

    // Matches BinaryReader::ReadInt @ 0x1E55A60
    bool read_pw_int(int64_t& out) noexcept {
        uint8_t hdr = 0;
        if (!read_u8(hdr)) return false;
        const bool    neg = (hdr & 0x80u) != 0u;
        const uint8_t n   = static_cast<uint8_t>(hdr & 0x7Fu);
        if (n > 8u || remaining() < n) return false;
        uint64_t mag = 0;
        for (uint8_t i = 0; i < n; ++i) {
            mag = (mag << 8) | static_cast<uint64_t>(ptr[pos++]);
        }
        if (neg) {
            if (mag == 0x8000000000000000ULL) {
                out = INT64_MIN;
            } else {
                out = -static_cast<int64_t>(mag);
            }
        } else {
            out = static_cast<int64_t>(mag);
        }
        return true;
    }

    // Matches BinaryReader::ReadString @ 0x1E564A0
    bool read_pw_string(std::string& out) {
        int64_t len = 0;
        if (!read_pw_int(len) || len < 0 || static_cast<uint64_t>(len) > remaining()) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(ptr + pos), static_cast<size_t>(len));
        pos += static_cast<size_t>(len);
        return true;
    }
};

struct BinWriter {
    std::vector<uint8_t> buf;

    void write_u8(uint8_t v) { buf.push_back(v); }

    void write_u16_be(uint16_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    }

    void write_u32_be(uint32_t v) {
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
        buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    }

    void write_bytes(const void* data, size_t n) {
        if (n == 0) return;
        const auto* p = static_cast<const uint8_t*>(data);
        buf.insert(buf.end(), p, p + n);
    }

    // Matches BinaryWriter::WriteInt @ 0x1E54740
    void write_pw_int(int64_t val) {
        if (val == 0) {
            write_u8(0u);
            return;
        }
        const bool neg = (val < 0);
        uint64_t mag = neg
            ? (static_cast<uint64_t>(-(val + 1)) + 1ULL)
            : static_cast<uint64_t>(val);
        uint8_t n = 1;
        while (n < 8u && (mag >> (n * 8u)) != 0ULL) {
            ++n;
        }
        write_u8(static_cast<uint8_t>((neg ? 0x80u : 0x00u) | n));
        for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
            write_u8(static_cast<uint8_t>((mag >> (static_cast<unsigned>(i) * 8u)) & 0xFFu));
        }
    }

    // Matches BinaryWriter::WriteString @ 0x1E55140
    void write_pw_string(const std::string& s) {
        write_pw_int(static_cast<int64_t>(s.size()));
        write_bytes(s.data(), s.size());
    }
};

inline bool parse_pw_dict(BinReader& r, PwDict& out, uint32_t depth);
inline bool parse_pw_list(BinReader& r, PwList& out, uint32_t depth);
inline bool write_pw_dict(BinWriter& w, const PwDict& d, uint32_t depth);
inline bool write_pw_list(BinWriter& w, const PwList& l, uint32_t depth);

// Matches BinaryReader::ReadValue @ 0x1E55B60
inline bool parse_pw_value(BinReader& r, PwValue& out, uint32_t depth) {
    if (depth > kMaxParseDepth || ++r.nodes > kMaxParseNodes) return false;
    uint8_t tag = 0;
    if (!r.read_u8(tag)) return false;

    const uint8_t hi = static_cast<uint8_t>(tag & 0xF0u);
    uint64_t byte_len = 0;
    if (hi == 0x00u) {
        int64_t v = 0;
        if (!r.read_pw_int(v) || v < 0) return false;
        byte_len = static_cast<uint64_t>(v);
    } else if (hi == 0x10u) {
        uint8_t b = 0;
        if (!r.read_u8(b)) return false;
        const int8_t sb = static_cast<int8_t>(b);
        if (sb < 0) return false;
        byte_len = static_cast<uint64_t>(sb);
    } else if (hi == 0x20u) {
        uint16_t u16 = 0;
        if (!r.read_u16_be(u16)) return false;
        const int16_t s16 = static_cast<int16_t>(u16);
        if (s16 < 0) return false;
        byte_len = static_cast<uint64_t>(s16);
    } else if (hi == 0x40u) {
        uint32_t u32 = 0;
        if (!r.read_u32_be(u32)) return false;
        byte_len = static_cast<uint64_t>(u32);
    } else {
        return false;
    }

    if (byte_len > r.remaining()) return false;
    const uint8_t* sub_ptr = r.ptr + r.pos;
    const size_t   sub_len = static_cast<size_t>(byte_len);
    r.pos += sub_len;

    out.tag = tag;
    out.raw.clear();
    out.dict.reset();
    out.list.reset();

    if (tag == kTagDict) {
        BinReader sub{ sub_ptr, sub_len, 0u, r.nodes };
        auto d = std::make_unique<PwDict>();
        if (!parse_pw_dict(sub, *d, depth + 1u) || sub.remaining() != 0u) {
            return false;
        }
        r.nodes = sub.nodes;
        out.dict = std::move(d);
    } else if (tag == kTagList) {
        BinReader sub{ sub_ptr, sub_len, 0u, r.nodes };
        auto l = std::make_unique<PwList>();
        if (!parse_pw_list(sub, *l, depth + 1u) || sub.remaining() != 0u) {
            return false;
        }
        r.nodes = sub.nodes;
        out.list = std::move(l);
    } else {
        out.raw.assign(sub_ptr, sub_ptr + sub_len);
    }
    return true;
}

inline bool parse_pw_dict(BinReader& r, PwDict& out, uint32_t depth) {
    if (depth > kMaxParseDepth || ++r.nodes > kMaxParseNodes) return false;
    int64_t attr_count = 0;
    if (!r.read_pw_int(attr_count) || attr_count < 0 || attr_count > 1024) return false;
    out.attrs.clear();
    out.attrs.reserve(static_cast<size_t>(attr_count));
    for (int64_t i = 0; i < attr_count; ++i) {
        std::string k;
        PwValue v;
        if (!r.read_pw_string(k) || !parse_pw_value(r, v, depth + 1u)) return false;
        out.attrs.emplace_back(std::move(k), std::move(v));
    }

    int64_t entry_count = 0;
    if (!r.read_pw_int(entry_count) || entry_count < 0 || entry_count > 16384) return false;
    out.entries.clear();
    out.entries.reserve(static_cast<size_t>(entry_count));
    for (int64_t i = 0; i < entry_count; ++i) {
        std::string k;
        PwValue v;
        if (!r.read_pw_string(k) || !parse_pw_value(r, v, depth + 1u)) return false;
        out.entries.emplace_back(std::move(k), std::move(v));
    }
    return true;
}

inline bool parse_pw_list(BinReader& r, PwList& out, uint32_t depth) {
    if (depth > kMaxParseDepth || ++r.nodes > kMaxParseNodes) return false;
    int64_t attr_count = 0;
    if (!r.read_pw_int(attr_count) || attr_count < 0 || attr_count > 1024) return false;
    out.attrs.clear();
    out.attrs.reserve(static_cast<size_t>(attr_count));
    for (int64_t i = 0; i < attr_count; ++i) {
        std::string k;
        PwValue v;
        if (!r.read_pw_string(k) || !parse_pw_value(r, v, depth + 1u)) return false;
        out.attrs.emplace_back(std::move(k), std::move(v));
    }

    int64_t elem_count = 0;
    if (!r.read_pw_int(elem_count) || elem_count < 0 || elem_count > 16384) return false;
    out.items.clear();
    out.items.reserve(static_cast<size_t>(elem_count));
    for (int64_t i = 0; i < elem_count; ++i) {
        PwValue v;
        if (!parse_pw_value(r, v, depth + 1u)) return false;
        out.items.push_back(std::move(v));
    }
    return true;
}

inline bool write_pw_value(BinWriter& w, const PwValue& v, uint32_t depth) {
    if (depth > kMaxParseDepth) return false;
    const uint8_t hi = static_cast<uint8_t>(v.tag & 0xF0u);

    if (v.tag == kTagDict) {
        if (!v.dict) return false;
        BinWriter sub;
        if (!write_pw_dict(sub, *v.dict, depth + 1u)) return false;
        if (sub.buf.size() > 0x7FFFFFFFu) return false;
        w.write_u8(kTagDict);
        w.write_u32_be(static_cast<uint32_t>(sub.buf.size()));
        w.write_bytes(sub.buf.data(), sub.buf.size());
        return true;
    }
    if (v.tag == kTagList) {
        if (!v.list) return false;
        BinWriter sub;
        if (!write_pw_list(sub, *v.list, depth + 1u)) return false;
        if (sub.buf.size() > 0x7FFFFFFFu) return false;
        w.write_u8(kTagList);
        w.write_u32_be(static_cast<uint32_t>(sub.buf.size()));
        w.write_bytes(sub.buf.data(), sub.buf.size());
        return true;
    }

    w.write_u8(v.tag);
    if (hi == 0x00u) {
        w.write_pw_int(static_cast<int64_t>(v.raw.size()));
    } else if (hi == 0x10u) {
        if (v.raw.size() > 127u) return false;
        w.write_u8(static_cast<uint8_t>(v.raw.size()));
    } else if (hi == 0x20u) {
        if (v.raw.size() > 32767u) return false;
        w.write_u16_be(static_cast<uint16_t>(v.raw.size()));
    } else if (hi == 0x40u) {
        if (v.raw.size() > 0x7FFFFFFFu) return false;
        w.write_u32_be(static_cast<uint32_t>(v.raw.size()));
    } else {
        return false;
    }
    w.write_bytes(v.raw.data(), v.raw.size());
    return true;
}

inline bool write_pw_dict(BinWriter& w, const PwDict& d, uint32_t depth) {
    if (depth > kMaxParseDepth) return false;
    w.write_pw_int(static_cast<int64_t>(d.attrs.size()));
    for (const auto& kv : d.attrs) {
        w.write_pw_string(kv.first);
        if (!write_pw_value(w, kv.second, depth + 1u)) return false;
    }
    w.write_pw_int(static_cast<int64_t>(d.entries.size()));
    for (const auto& kv : d.entries) {
        w.write_pw_string(kv.first);
        if (!write_pw_value(w, kv.second, depth + 1u)) return false;
    }
    return true;
}

inline bool write_pw_list(BinWriter& w, const PwList& l, uint32_t depth) {
    if (depth > kMaxParseDepth) return false;
    w.write_pw_int(static_cast<int64_t>(l.attrs.size()));
    for (const auto& kv : l.attrs) {
        w.write_pw_string(kv.first);
        if (!write_pw_value(w, kv.second, depth + 1u)) return false;
    }
    w.write_pw_int(static_cast<int64_t>(l.items.size()));
    for (const auto& item : l.items) {
        if (!write_pw_value(w, item, depth + 1u)) return false;
    }
    return true;
}

inline bool parse_pw_dict_blob(const uint8_t* data, size_t size, PwDict& out) {
    if (!data || size == 0) return false;
    BinReader r{ data, size, 0u, 0u };
    return parse_pw_dict(r, out, 0u) && (r.remaining() == 0u);
}

inline bool serialize_pw_dict_blob(const PwDict& dict, std::vector<uint8_t>& out_bytes) {
    BinWriter w;
    w.buf.reserve(4096u);
    if (!write_pw_dict(w, dict, 0u)) return false;
    out_bytes.swap(w.buf);
    return true;
}

// ============================================================================
// Stable PWBooth Tenant Key Helpers (Shared by Codec & Live Engine)
// ============================================================================

inline std::string sanitize_palette_kind_token(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
            (u >= '0' && u <= '9') || u == '_' || u == '-' || u == '.') {
            out.push_back(static_cast<char>((u >= 'A' && u <= 'Z') ? (u + 32u) : u));
        }
    }
    if (out.size() > 64u) out.resize(64u);
    return out;
}

// Canonical stable booth key: "pk_<sorted_unique_palettekinds joined by '+'>"
// Example: "pk_palettekindlayer+palettekindlayerproperty"
inline std::string make_stable_booth_key(std::vector<std::string> palette_kinds) {
    std::vector<std::string> clean;
    clean.reserve(palette_kinds.size());
    for (const auto& s : palette_kinds) {
        std::string t = sanitize_palette_kind_token(s);
        if (!t.empty()) clean.push_back(std::move(t));
    }
    if (clean.empty()) return {};
    std::sort(clean.begin(), clean.end());
    clean.erase(std::unique(clean.begin(), clean.end()), clean.end());

    std::string key = "pk_";
    for (size_t i = 0; i < clean.size(); ++i) {
        if (key.size() + 1u + clean[i].size() > 240u) break;
        if (i > 0u) key.push_back('+');
        key += clean[i];
    }
    return key;
}

inline std::vector<std::string> split_stable_booth_key_kinds(const std::string& pk) {
    std::vector<std::string> out;
    if (pk.rfind("pk_", 0) != 0 || pk.size() <= 3u) return out;
    size_t start = 3u;
    while (start < pk.size()) {
        size_t plus = pk.find('+', start);
        if (plus == std::string::npos) plus = pk.size();
        if (plus > start) {
            out.push_back(pk.substr(start, plus - start));
        }
        start = (plus < pk.size()) ? (plus + 1u) : pk.size();
    }
    return out;
}

inline bool is_stable_pane_key(const std::string& pk) noexcept {
    return (pk.rfind("pk_", 0) == 0 && pk.size() > 3u) ||
           (pk.rfind("splitref_", 0) == 0 && pk.size() > 9u);
}

inline std::vector<std::string> extract_booth_palette_kinds(const PwDict& booth) {
    std::vector<std::string> kinds;
    // Verified in CSP 5.2.1.0 CollectPaletteKindsFromDock (0x1C52CE2 -> 0x5B7CB18 = "subviews"):
    // PWBooth serializes its docked palette children under "subviews" (falling back to "tenants").
    const PwValue* list_val = booth.find_entry("subviews");
    if (!list_val || list_val->tag != kTagList || !list_val->list) {
        list_val = booth.find_entry("tenants");
    }
    if (!list_val || list_val->tag != kTagList || !list_val->list) return kinds;
    for (const auto& item : list_val->list->items) {
        if (item.tag == kTagDict && item.dict) {
            std::string tn = item.dict->type_name();
            if (!tn.empty()) {
                kinds.push_back(std::move(tn));
            }
        }
    }
    return kinds;
}

// ============================================================================
// DockPlacement Sanitizer & Legacy Split Extractor
// ============================================================================

namespace detail {

// Matches CSP 5.2.1.0 BinaryWriter::WriteValue (0x1E54B40) / ReadValue (0x1E55B60):
//   0x13 = non-negative var-len BE integer (0..8 bytes; 0 -> 0 bytes, 1..255 -> 1 byte, ...)
//   0x14 = negative var-len BE integer (magnitude in 0..8 BE bytes)
//   0x12 = 2-byte BE int16
//   0x15 = 4-byte BE float / 8-byte BE double
inline bool read_pw_int_value(const PwValue& v, int64_t& out) noexcept {
    out = 0;
    if (v.tag == kTagInt32) {
        if (v.raw.size() > 8u) return false;
        uint64_t mag = 0;
        for (uint8_t b : v.raw) mag = (mag << 8) | static_cast<uint64_t>(b);
        if (mag > static_cast<uint64_t>(INT64_MAX)) return false;
        out = static_cast<int64_t>(mag);
        return true;
    }
    if (v.tag == kTagInt64) {
        if (v.raw.size() > 8u) return false;
        uint64_t mag = 0;
        for (uint8_t b : v.raw) mag = (mag << 8) | static_cast<uint64_t>(b);
        if (mag == 0x8000000000000000ULL) { out = INT64_MIN; return true; }
        if (mag > static_cast<uint64_t>(INT64_MAX)) return false;
        out = -static_cast<int64_t>(mag);
        return true;
    }
    if (v.tag == kTagInt16 && v.raw.size() == 2u) {
        out = static_cast<int16_t>((static_cast<uint16_t>(v.raw[0]) << 8) | v.raw[1]);
        return true;
    }
    if (v.tag == kTagFloat) {
        if (v.raw.size() == 4u) {
            const uint32_t bits =
                (static_cast<uint32_t>(v.raw[0]) << 24) |
                (static_cast<uint32_t>(v.raw[1]) << 16) |
                (static_cast<uint32_t>(v.raw[2]) << 8) |
                static_cast<uint32_t>(v.raw[3]);
            float f = 0.0f;
            std::memcpy(&f, &bits, sizeof(f));
            if (std::isfinite(f) && f >= -1e12f && f <= 1e12f) {
                out = static_cast<int64_t>(std::llround(f));
                return true;
            }
        } else if (v.raw.size() == 8u) {
            uint64_t bits = 0;
            for (size_t i = 0; i < 8u; ++i) bits = (bits << 8) | v.raw[i];
            double d = 0.0;
            std::memcpy(&d, &bits, sizeof(d));
            if (std::isfinite(d) && d >= -1e12 && d <= 1e12) {
                out = static_cast<int64_t>(std::llround(d));
                return true;
            }
        }
    }
    return false;
}

inline void write_pw_int_value(PwValue& v, int64_t val) {
    v.dict.reset();
    v.list.reset();
    v.raw.clear();
    if (val == 0) {
        v.tag = kTagInt32;
        return;
    }
    const bool neg = (val < 0);
    v.tag = neg ? kTagInt64 : kTagInt32;
    uint64_t mag = neg
        ? (static_cast<uint64_t>(-(val + 1)) + 1ULL)
        : static_cast<uint64_t>(val);
    uint8_t n = 1u;
    while (n < 8u && (mag >> (n * 8u)) != 0ULL) ++n;
    v.raw.resize(n);
    for (uint8_t i = 0; i < n; ++i) {
        v.raw[i] = static_cast<uint8_t>((mag >> (static_cast<unsigned>(n - 1u - i) * 8u)) & 0xFFu);
    }
}

inline float extract_positive_numeric_hint(const PwValue& v, uint32_t depth = 0u) noexcept {
    if (depth > 4u) return 0.0f;
    int64_t iv = 0;
    if (read_pw_int_value(v, iv) && iv > 0 && iv <= 32768) {
        return static_cast<float>(iv);
    }
    if (v.tag == kTagDict && v.dict) {
        for (const auto& kv : v.dict->entries) {
            const float h = extract_positive_numeric_hint(kv.second, depth + 1u);
            if (h > 0.0f) return h;
        }
    }
    return 0.0f;
}

// Reads width or height from place["dockplacebasesize"] (CSP serializes width & height
// as var-len 0x13/0x14 entries inside dockplacebasesize dict).
inline int32_t read_dockplace_dim(const PwValue* place_val, bool want_height) noexcept {
    if (!place_val || place_val->tag != kTagDict || !place_val->dict) return 0;
    const PwValue* base_sz = place_val->dict->find_entry("dockplacebasesize");
    if (!base_sz) return 0;
    if (base_sz->tag == kTagDict && base_sz->dict) {
        const char* key = want_height ? "height" : "width";
        if (const PwValue* dim = base_sz->dict->find_entry(key)) {
            int64_t iv = 0;
            if (read_pw_int_value(*dim, iv) && iv > 0 && iv <= 32768) {
                return static_cast<int32_t>(iv);
            }
        }
    }
    return 0;
}

inline bool write_dockplace_dim(PwValue& place_val, bool write_height, int32_t px) {
    if (px <= 0 || place_val.tag != kTagDict || !place_val.dict) return false;
    PwValue* base_sz = place_val.dict->find_entry_mut("dockplacebasesize");
    if (!base_sz || base_sz->tag != kTagDict || !base_sz->dict) return false;
    const char* key = write_height ? "height" : "width";
    PwValue* dim = base_sz->dict->find_entry_mut(key);
    if (!dim) return false;
    if (dim->tag == kTagFloat) {
        const float f = static_cast<float>(px);
        uint32_t bits = 0;
        std::memcpy(&bits, &f, sizeof(bits));
        dim->raw = {
            static_cast<uint8_t>((bits >> 24) & 0xFFu),
            static_cast<uint8_t>((bits >> 16) & 0xFFu),
            static_cast<uint8_t>((bits >> 8) & 0xFFu),
            static_cast<uint8_t>(bits & 0xFFu)
        };
        return true;
    }
    write_pw_int_value(*dim, static_cast<int64_t>(px));
    return true;
}

inline float extract_dockplace_weight(const PwValue* place_val, ExtractedOrient orient) noexcept {
    const int32_t dim = read_dockplace_dim(place_val, orient == ExtractedOrient::Vertical);
    if (dim > 0) return static_cast<float>(dim);
    if (!place_val || place_val->tag != kTagDict || !place_val->dict) return 1.0f;
    if (const PwValue* base_sz = place_val->dict->find_entry("dockplacebasesize")) {
        const float w = extract_positive_numeric_hint(*base_sz);
        if (w > 0.0f) return w;
    }
    return 1.0f;
}

inline bool is_pwdock_value(const PwValue& v) noexcept {
    return v.tag == kTagDict && v.dict && v.dict->type_name() == "PWDock";
}

inline bool is_pwdock_container_value(const PwValue& v) noexcept {
    return v.tag == kTagDict && v.dict && v.dict->type_name() == "PWDockContainer";
}

inline bool is_pwbooth_value(const PwValue& v) noexcept {
    return v.tag == kTagDict && v.dict && v.dict->type_name() == "PWBooth";
}

// Stock CSP 5.2.1.0 stores the Command Bar inside center_dock.subviews[0] as a 1-child
// PWDock wrapping a PWBooth whose sole subview has empty typename ("") and/or a tenant
// carrying "toolbarreordertype" (zero palettekind* children). We MUST preserve this stock
// PWDock wrapper untouched, and auto-repair any previously unwrapped bare Command Bar PWBooth
// so ApplyDockPlacement (0x1C544B9) never creates a phantom duplicate booth that causes
// center_dock's PWDock::OnDeserialize (0x1C785BA) to bail out!
inline bool is_command_bar_pwbooth(const PwDict& booth) noexcept {
    if (booth.type_name() != "PWBooth") return false;
    if (!extract_booth_palette_kinds(booth).empty()) return false;
    if (const PwValue* sv = booth.find_entry("subviews"); sv && sv->tag == kTagList && sv->list) {
        if (!sv->list->items.empty()) {
            const auto& first = sv->list->items[0];
            if (first.tag == kTagDict && first.dict && first.dict->type_name().empty()) {
                return true;
            }
        }
    }
    if (const PwValue* tn = booth.find_entry("tenants"); tn && tn->tag == kTagList && tn->list) {
        for (const auto& item : tn->list->items) {
            if (item.tag == kTagDict && item.dict && item.dict->find_entry("toolbarreordertype") != nullptr) {
                return true;
            }
        }
    }
    return false;
}

inline bool is_stock_command_bar_pwdock(const PwDict& dock) noexcept {
    if (dock.type_name() != "PWDock") return false;
    const PwValue* sv = dock.find_entry("subviews");
    if (!sv || sv->tag != kTagList || !sv->list || sv->list->items.size() != 1u) return false;
    const auto& only = sv->list->items[0];
    return is_pwbooth_value(only) && is_command_bar_pwbooth(*only.dict);
}

inline PwValue wrap_command_bar_booth_in_stock_pwdock(const PwValue& cmd_booth, const PwValue* slot_place) {
    auto d = std::make_unique<PwDict>();
    {
        PwValue tn;
        tn.tag = kTagString;
        const char* s = "PWDock";
        tn.raw.assign(s, s + 6);
        d->attrs.emplace_back("typename", std::move(tn));
    }
    {
        PwValue sv;
        sv.tag = kTagList;
        sv.list = std::make_unique<PwList>();
        sv.list->items.push_back(cmd_booth);
        d->entries.emplace_back("subviews", std::move(sv));
    }
    if (slot_place) {
        PwValue dp;
        dp.tag = kTagList;
        dp.list = std::make_unique<PwList>();
        dp.list->items.push_back(*slot_place);
        d->entries.emplace_back("dockplaces", std::move(dp));
    }
    PwValue out;
    out.tag = kTagDict;
    out.dict = std::move(d);
    return out;
}

inline bool dock_needs_sanitization(const PwDict& dock, bool is_center_dock) noexcept {
    const PwValue* sv = dock.find_entry("subviews");
    if (!sv || sv->tag != kTagList || !sv->list) return false;
    for (const auto& item : sv->list->items) {
        if (is_pwdock_value(item)) {
            if (is_center_dock && is_stock_command_bar_pwdock(*item.dict)) {
                continue; // Stock CSP Command Bar wrapper — MUST stay untouched!
            }
            return true;
        }
        if (is_center_dock && is_pwbooth_value(item) && is_command_bar_pwbooth(*item.dict)) {
            return true; // Previously unwrapped bare Command Bar PWBooth — auto-repair!
        }
    }
    return false;
}

inline bool dock_has_container_child(const PwDict& dock) noexcept {
    const PwValue* sv = dock.find_entry("subviews");
    if (!sv || sv->tag != kTagList || !sv->list) return false;
    for (const auto& item : sv->list->items) {
        if (is_pwdock_container_value(item)) return true;
    }
    return false;
}

inline void flatten_nested_pwdock_recursive(
    const PwDict& nested_dock,
    const PwValue* fallback_place,
    ExtractedOrient orient,
    ExtractedHostKind host_kind,
    const std::string& parent_key,
    uint32_t& next_split_idx,
    uint32_t depth,
    std::vector<PwValue>& out_leaf_views,
    std::vector<PwValue>& out_leaf_places,
    bool collect_places,
    std::vector<ExtractedSplitSpec>& out_splits,
    std::string& out_this_row_key
) {
    out_this_row_key.clear();
    if (depth > kMaxFlattenDepth) return;

    const PwValue* sv_val = nested_dock.find_entry("subviews");
    if (!sv_val || sv_val->tag != kTagList || !sv_val->list) return;
    const PwList& sv_list = *sv_val->list;

    const PwValue* dp_val = nested_dock.find_entry("dockplaces");
    const PwList*  dp_list = (dp_val && dp_val->tag == kTagList && dp_val->list) ? dp_val->list.get() : nullptr;

    const std::string my_key = "legacy_" + std::to_string(next_split_idx++);
    ExtractedSplitSpec spec{};
    spec.row_key    = my_key;
    spec.orient     = orient;
    spec.host_kind  = host_kind;
    spec.parent_key = parent_key;
    if (host_kind != ExtractedHostKind::NestedSplit && fallback_place) {
        spec.outer_extent_px = read_dockplace_dim(fallback_place, true /* height in V host */);
    }

    const ExtractedOrient child_orient =
        (orient == ExtractedOrient::Horizontal) ? ExtractedOrient::Vertical : ExtractedOrient::Horizontal;

    for (size_t i = 0; i < sv_list.items.size(); ++i) {
        const PwValue& child = sv_list.items[i];
        const PwValue* child_place = (dp_list && i < dp_list->items.size())
            ? &dp_list->items[i]
            : fallback_place;
        const float weight = extract_dockplace_weight(child_place, orient);

        if (is_pwdock_value(child)) {
            std::string sub_key;
            flatten_nested_pwdock_recursive(
                *child.dict,
                child_place,
                child_orient,
                ExtractedHostKind::NestedSplit,
                my_key,
                next_split_idx,
                depth + 1u,
                out_leaf_views,
                out_leaf_places,
                collect_places,
                out_splits,
                sub_key
            );
            if (!sub_key.empty()) {
                spec.pane_keys.push_back("splitref_" + sub_key);
                spec.ratios.push_back(weight);
            }
        } else {
            if (is_pwbooth_value(child)) {
                const std::string pk = make_stable_booth_key(extract_booth_palette_kinds(*child.dict));
                if (!pk.empty()) {
                    spec.pane_keys.push_back(pk);
                    spec.ratios.push_back(weight);
                }
            }
            out_leaf_views.push_back(child);
            if (collect_places && child_place) {
                out_leaf_places.push_back(*child_place);
            }
        }
    }

    if (spec.pane_keys.size() >= 2u && spec.pane_keys.size() == spec.ratios.size()) {
        double sum = 0.0;
        for (float r : spec.ratios) {
            if (r > 0.0f && std::isfinite(r)) sum += static_cast<double>(r);
        }
        if (sum > 1e-6) {
            for (float& r : spec.ratios) {
                r = static_cast<float>(static_cast<double>(r) / sum);
            }
        } else {
            const float eq = 1.0f / static_cast<float>(spec.ratios.size());
            for (float& r : spec.ratios) r = eq;
        }
        out_splits.push_back(std::move(spec));
        out_this_row_key = my_key;
    }
}

inline bool flatten_stock_host_dock(
    PwDict& host_dock,
    ExtractedHostKind root_host_kind,
    uint32_t& next_split_idx,
    std::vector<ExtractedSplitSpec>& out_splits
) {
    const bool is_center_dock = (root_host_kind == ExtractedHostKind::BottomDock);
    if (!dock_needs_sanitization(host_dock, is_center_dock)) return false;

    PwValue* sv_val = host_dock.find_entry_mut("subviews");
    if (!sv_val || sv_val->tag != kTagList || !sv_val->list) return false;
    PwList& sv_list = *sv_val->list;

    PwValue* dp_val = host_dock.find_entry_mut("dockplaces");
    PwList*  dp_list = (dp_val && dp_val->tag == kTagList && dp_val->list) ? dp_val->list.get() : nullptr;
    const bool has_places = (dp_list != nullptr && dp_list->items.size() == sv_list.items.size());

    std::vector<PwValue> new_views;
    std::vector<PwValue> new_places;
    new_views.reserve(sv_list.items.size() + 8u);
    if (has_places) new_places.reserve(dp_list->items.size() + 8u);

    for (size_t i = 0; i < sv_list.items.size(); ++i) {
        const PwValue& item = sv_list.items[i];
        const PwValue* place = has_places ? &dp_list->items[i] : nullptr;

        if (is_center_dock && is_pwbooth_value(item) && is_command_bar_pwbooth(*item.dict)) {
            // Self-heal previously unwrapped bare Command Bar PWBooth back into stock PWDock!
            new_views.push_back(wrap_command_bar_booth_in_stock_pwdock(item, place));
            if (has_places && place) {
                new_places.push_back(*place);
            }
            continue;
        }

        if (is_pwdock_value(item)) {
            if (is_center_dock && is_stock_command_bar_pwdock(*item.dict)) {
                // Preserve stock CSP Command Bar PWDock verbatim!
                new_views.push_back(item);
                if (has_places && place) {
                    new_places.push_back(*place);
                }
                continue;
            }

            const size_t places_before = new_places.size();
            const size_t views_before  = new_views.size();
            std::string root_row_key;
            flatten_nested_pwdock_recursive(
                *item.dict,
                place,
                ExtractedOrient::Horizontal, // Both side-column and bottom-dock top splits are Horizontal
                root_host_kind,
                std::string{},
                next_split_idx,
                0u,
                new_views,
                new_places,
                has_places,
                out_splits,
                root_row_key
            );

            // A legacy split row in the center dock may have nested the Command Bar booth: flattening lifts it out
            // bare, which is exactly the phantom-duplicate-booth layout PWDock::OnDeserialize bails on. Re-wrap it
            // in the stock 1-child PWDock so one pass yields a stock-valid (and idempotent) blob.
            if (is_center_dock) {
                for (size_t j = views_before; j < new_views.size(); ++j) {
                    PwValue& v = new_views[j];
                    if (is_pwbooth_value(v) && is_command_bar_pwbooth(*v.dict)) {
                        const size_t pj = places_before + (j - views_before);
                        const PwValue* slot_place = (has_places && pj < new_places.size()) ? &new_places[pj] : nullptr;
                        v = wrap_command_bar_booth_in_stock_pwdock(v, slot_place);
                    }
                }
            }

            // Distribute the outer split's true height H_row cleanly across its K flattened
            // booths so their vertical heights sum to H_row instead of leaking stale inner
            // horizontal-split heights (118 / 128 / 42 px) and squashing sibling docks!
            if (has_places && place && new_places.size() > places_before) {
                const int32_t outer_h = read_dockplace_dim(place, true /* height */);
                const int32_t outer_w = read_dockplace_dim(place, false /* width */);
                const size_t  k_leaf  = new_places.size() - places_before;
                if (outer_h > 0 && k_leaf > 0u) {
                    const int32_t per = std::max<int32_t>(16, outer_h / static_cast<int32_t>(k_leaf));
                    int32_t rem = outer_h - per * static_cast<int32_t>(k_leaf);
                    for (size_t j = 0; j < k_leaf; ++j) {
                        int32_t hj = per;
                        if (j + 1u == k_leaf && rem > 0) hj += rem;
                        write_dockplace_dim(new_places[places_before + j], true /* height */, hj);
                        if (outer_w > 0) {
                            write_dockplace_dim(new_places[places_before + j], false /* width */, outer_w);
                        }
                    }
                }
            }
        } else {
            new_views.push_back(item);
            if (has_places && place) {
                new_places.push_back(*place);
            }
        }
    }

    // Strict PWDock::OnDeserialize invariant (0x1C785BA): verify BEFORE swapping subviews!
    if (has_places && new_places.size() != new_views.size()) {
        return false;
    }
    sv_list.items.swap(new_views);
    if (has_places) {
        dp_list->items.swap(new_places);
    }
    return true;
}

inline void walk_and_sanitize_dict(
    PwDict& dict,
    uint32_t& next_split_idx,
    std::vector<ExtractedSplitSpec>& out_splits,
    bool& out_modified,
    uint32_t depth
) {
    if (depth > kMaxParseDepth) return;
    const std::string tn = dict.type_name();

    if (tn == "PWDockContainer") {
        // Every column PWDock inside a PWDockContainer must contain only PWBooth children.
        if (PwValue* sv = dict.find_entry_mut("subviews"); sv && sv->tag == kTagList && sv->list) {
            for (auto& item : sv->list->items) {
                if (is_pwdock_value(item)) {
                    if (flatten_stock_host_dock(*item.dict, ExtractedHostKind::SideColumn, next_split_idx, out_splits)) {
                        out_modified = true;
                    }
                }
            }
        }
        return;
    }

    if (tn == "PWDock" && dock_has_container_child(dict)) {
        // Mainframe root PWDock: its children are side PWDockContainers and the center PWDock.
        if (PwValue* sv = dict.find_entry_mut("subviews"); sv && sv->tag == kTagList && sv->list) {
            for (auto& item : sv->list->items) {
                if (is_pwdock_container_value(item)) {
                    walk_and_sanitize_dict(*item.dict, next_split_idx, out_splits, out_modified, depth + 1u);
                } else if (is_pwdock_value(item)) {
                    // Center PWDock (top/bottom booths + canvas separator): must contain NO nested PWDock.
                    if (flatten_stock_host_dock(*item.dict, ExtractedHostKind::BottomDock, next_split_idx, out_splits)) {
                        out_modified = true;
                    }
                }
            }
        }
        return;
    }

    for (auto& kv : dict.entries) {
        if (kv.second.tag == kTagDict && kv.second.dict) {
            walk_and_sanitize_dict(*kv.second.dict, next_split_idx, out_splits, out_modified, depth + 1u);
        } else if (kv.second.tag == kTagList && kv.second.list) {
            for (auto& item : kv.second.list->items) {
                if (item.tag == kTagDict && item.dict) {
                    walk_and_sanitize_dict(*item.dict, next_split_idx, out_splits, out_modified, depth + 1u);
                }
            }
        }
    }
}

} // namespace detail

// Parses a CSP dockplacement binary blob, checks for any non-stock nested PWDock
// inside side PWDockContainers or the center PWDock, flattens them into 100%
// stock-CSP-valid PWBooth + dockplaces lists, and extracts BOTH any embedded
// per-workspace "cspturbo_vpanel_splits" metadata (UTF-8 INI v3) AND any legacy
// nested-PWDock split topology keyed by stable palettekind* tenant signatures.
//
// Returns false ONLY on malformed/unparseable binary input (caller must pass
// original blob unchanged). When returns true and out_modified == false, the
// input blob is already 100% stock-valid and out_bytes is left empty.
inline bool sanitize_and_extract_dockplacement_blob(
    const uint8_t* data,
    size_t size,
    std::vector<uint8_t>& out_bytes,
    std::vector<ExtractedSplitSpec>& out_splits,
    bool& out_modified,
    std::string* out_embedded_ini = nullptr
) {
    out_bytes.clear();
    out_splits.clear();
    out_modified = false;
    if (out_embedded_ini) out_embedded_ini->clear();

    PwDict root;
    if (!parse_pw_dict_blob(data, size, root)) {
        return false;
    }

    if (out_embedded_ini) {
        if (const PwValue* emb = root.find_entry(kEmbeddedSplitsKey); emb && emb->tag == kTagString) {
            *out_embedded_ini = emb->as_string();
        }
    }

    uint32_t next_split_idx = 0u;
    detail::walk_and_sanitize_dict(root, next_split_idx, out_splits, out_modified, 0u);
    if (!out_modified) {
        return true;
    }

    if (!serialize_pw_dict_blob(root, out_bytes)) {
        out_bytes.clear();
        out_splits.clear();
        out_modified = false;
        return false;
    }
    return true;
}

// Save-side transform: flattens any nested PWDock entries inside `data` AND
// optionally embeds/updates `embedded_ini` under root["cspturbo_vpanel_splits"]
// (a harmless UTF-8 string key ignored by stock CSP, keeping splits strictly
// per-workspace across Window -> Workspace switches and cold restarts).
inline bool sanitize_and_stamp_dockplacement_blob(
    const uint8_t* data,
    size_t size,
    const std::string& embedded_ini,
    std::vector<uint8_t>& out_bytes,
    bool& out_modified
) {
    out_bytes.clear();
    out_modified = false;

    PwDict root;
    if (!parse_pw_dict_blob(data, size, root)) {
        return false;
    }

    uint32_t next_split_idx = 0u;
    std::vector<ExtractedSplitSpec> ignored;
    detail::walk_and_sanitize_dict(root, next_split_idx, ignored, out_modified, 0u);

    if (!embedded_ini.empty()) {
        PwValue v;
        v.tag = kTagString;
        v.raw.assign(embedded_ini.begin(), embedded_ini.end());
        if (PwValue* existing = root.find_entry_mut(kEmbeddedSplitsKey)) {
            if (existing->tag != kTagString || existing->raw != v.raw) {
                *existing = std::move(v);
                out_modified = true;
            }
        } else {
            root.entries.emplace_back(kEmbeddedSplitsKey, std::move(v));
            out_modified = true;
        }
    } else {
        // Remove stale embedded metadata when saving with zero active splits.
        auto it = std::remove_if(root.entries.begin(), root.entries.end(),
            [](const auto& kv) { return kv.first == kEmbeddedSplitsKey; });
        if (it != root.entries.end()) {
            root.entries.erase(it, root.entries.end());
            out_modified = true;
        }
    }

    if (!out_modified) {
        return true;
    }
    if (!serialize_pw_dict_blob(root, out_bytes)) {
        out_bytes.clear();
        out_modified = false;
        return false;
    }
    return true;
}

} // namespace csp_turbo::vpanel_codec
