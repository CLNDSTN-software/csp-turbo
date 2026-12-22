#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// Dynamic Runtime Loaders for zlib.dll (CSP's own / fallback) & winsqlite3.dll
// Zero compile-time link dependencies; 100% isolated from CSP's internal SQLite!
// ============================================================================

struct ZlibApi {
    using Compress2Fn     = int(__cdecl*)(uint8_t* dest, unsigned long* destLen, const uint8_t* source, unsigned long sourceLen, int level);
    using CompressBoundFn = unsigned long(__cdecl*)(unsigned long sourceLen);
    using UncompressFn    = int(__cdecl*)(uint8_t* dest, unsigned long* destLen, const uint8_t* source, unsigned long sourceLen);
    using Adler32Fn       = unsigned long(__cdecl*)(unsigned long adler, const uint8_t* buf, unsigned int len);

    HMODULE         mod            = nullptr;
    Compress2Fn     compress2      = nullptr;
    CompressBoundFn compressBound  = nullptr;
    UncompressFn    uncompress     = nullptr;
    Adler32Fn       adler32        = nullptr;

    static const ZlibApi& get() noexcept {
        static ZlibApi api;
        static std::atomic<int> inited{0};
        if (inited.load(std::memory_order_acquire) == 0) {
            HMODULE hm = GetModuleHandleW(L"zlib.dll");
            if (!hm) hm = LoadLibraryW(L"C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\zlib.dll");
            if (!hm) hm = LoadLibraryW(L"zlib.dll");
            if (hm) {
                api.mod           = hm;
                api.compress2     = reinterpret_cast<Compress2Fn>(GetProcAddress(hm, "compress2"));
                api.compressBound = reinterpret_cast<CompressBoundFn>(GetProcAddress(hm, "compressBound"));
                api.uncompress    = reinterpret_cast<UncompressFn>(GetProcAddress(hm, "uncompress"));
                api.adler32       = reinterpret_cast<Adler32Fn>(GetProcAddress(hm, "adler32"));
            }
            inited.store(1, std::memory_order_release);
        }
        return api;
    }

    bool ready() const noexcept {
        return compress2 && compressBound && uncompress && adler32;
    }

    // Pure-C fallback Adler-32 (RFC 1950) if zlib.dll isn't loaded
    static uint32_t adler32_fallback(const uint8_t* data, size_t len) noexcept {
        uint32_t a = 1u, b = 0u;
        constexpr uint32_t kMod = 65521u;
        size_t i = 0;
        while (i < len) {
            const size_t chunk = (len - i > 5552u) ? 5552u : (len - i);
            for (size_t j = 0; j < chunk; ++j) {
                a += data[i + j];
                b += a;
            }
            a %= kMod;
            b %= kMod;
            i += chunk;
        }
        return (b << 16) | a;
    }

    uint32_t calc_adler32(const uint8_t* data, size_t len) const noexcept {
        if (!data || len == 0) return 1u;
        if (adler32 && len <= 0xFFFFFFFFu) {
            return static_cast<uint32_t>(adler32(1u, data, static_cast<unsigned int>(len)));
        }
        return adler32_fallback(data, len);
    }
};

struct WinSqlite3Api {
    static constexpr int kOk         = 0;
    static constexpr int kRow        = 100;
    static constexpr int kDone       = 101;
    static constexpr int kOpenRO     = 0x00000001;
    static constexpr int kOpenRW     = 0x00000002;
    static constexpr int kOpenCreate = 0x00000004;
    static constexpr int kOpenFullMtx = 0x00010000;
    static constexpr int kTypeBlob   = 4;
    static constexpr int kTypeNull   = 5;

    using OpenV2Fn      = int(__cdecl*)(const char* filename, void** ppDb, int flags, const char* zVfs);
    using CloseV2Fn     = int(__cdecl*)(void* db);
    using ExecFn        = int(__cdecl*)(void* db, const char* sql, void* cb, void* arg, char** errmsg);
    using FreeFn        = void(__cdecl*)(void* ptr);
    using PrepareV2Fn   = int(__cdecl*)(void* db, const char* zSql, int nByte, void** ppStmt, const char** pzTail);
    using StepFn        = int(__cdecl*)(void* stmt);
    using FinalizeFn    = int(__cdecl*)(void* stmt);
    using ResetFn       = int(__cdecl*)(void* stmt);
    using ClearBindFn   = int(__cdecl*)(void* stmt);
    using BindIntFn     = int(__cdecl*)(void* stmt, int idx, int val);
    using BindInt64Fn   = int(__cdecl*)(void* stmt, int idx, int64_t val);
    using BindTextFn    = int(__cdecl*)(void* stmt, int idx, const char* val, int n, void(*dtor)(void*));
    using BindBlobFn    = int(__cdecl*)(void* stmt, int idx, const void* val, int n, void(*dtor)(void*));
    using BindNullFn    = int(__cdecl*)(void* stmt, int idx);
    using ColIntFn      = int(__cdecl*)(void* stmt, int col);
    using ColInt64Fn    = int64_t(__cdecl*)(void* stmt, int col);
    using ColTextFn     = const unsigned char*(__cdecl*)(void* stmt, int col);
    using ColBlobFn     = const void*(__cdecl*)(void* stmt, int col);
    using ColBytesFn    = int(__cdecl*)(void* stmt, int col);
    using ColTypeFn     = int(__cdecl*)(void* stmt, int col);
    using BusyTimeoutFn = int(__cdecl*)(void* db, int ms);
    using LastRowIdFn   = int64_t(__cdecl*)(void* db);
    using ChangesFn     = int(__cdecl*)(void* db);
    using ErrMsgFn      = const char*(__cdecl*)(void* db);

    HMODULE       mod              = nullptr;
    OpenV2Fn      open_v2          = nullptr;
    CloseV2Fn     close_v2         = nullptr;
    ExecFn        exec             = nullptr;
    FreeFn        sqlite_free      = nullptr;
    PrepareV2Fn   prepare_v2       = nullptr;
    StepFn        step             = nullptr;
    FinalizeFn    finalize         = nullptr;
    ResetFn       reset            = nullptr;
    ClearBindFn   clear_bindings   = nullptr;
    BindIntFn     bind_int         = nullptr;
    BindInt64Fn   bind_int64       = nullptr;
    BindTextFn    bind_text        = nullptr;
    BindBlobFn    bind_blob        = nullptr;
    BindNullFn    bind_null        = nullptr;
    ColIntFn      column_int       = nullptr;
    ColInt64Fn    column_int64     = nullptr;
    ColTextFn     column_text      = nullptr;
    ColBlobFn     column_blob      = nullptr;
    ColBytesFn    column_bytes     = nullptr;
    ColTypeFn     column_type      = nullptr;
    BusyTimeoutFn busy_timeout     = nullptr;
    LastRowIdFn   last_insert_rowid = nullptr;
    ChangesFn     changes          = nullptr;
    ErrMsgFn      errmsg           = nullptr;

    using DtorFn = void(__cdecl*)(void*);
    static DtorFn transient_dtor() noexcept {
        return reinterpret_cast<DtorFn>(static_cast<intptr_t>(-1));
    }

    static const WinSqlite3Api& get() noexcept {
        static WinSqlite3Api api;
        static std::atomic<int> inited{0};
        if (inited.load(std::memory_order_acquire) == 0) {
            HMODULE hm = LoadLibraryW(L"winsqlite3.dll");
            if (!hm) hm = LoadLibraryW(L"C:\\Windows\\System32\\winsqlite3.dll");
            if (hm) {
                api.mod               = hm;
                api.open_v2           = reinterpret_cast<OpenV2Fn>(GetProcAddress(hm, "sqlite3_open_v2"));
                api.close_v2          = reinterpret_cast<CloseV2Fn>(GetProcAddress(hm, "sqlite3_close_v2"));
                if (!api.close_v2) api.close_v2 = reinterpret_cast<CloseV2Fn>(GetProcAddress(hm, "sqlite3_close"));
                api.exec              = reinterpret_cast<ExecFn>(GetProcAddress(hm, "sqlite3_exec"));
                api.sqlite_free       = reinterpret_cast<FreeFn>(GetProcAddress(hm, "sqlite3_free"));
                api.prepare_v2        = reinterpret_cast<PrepareV2Fn>(GetProcAddress(hm, "sqlite3_prepare_v2"));
                api.step              = reinterpret_cast<StepFn>(GetProcAddress(hm, "sqlite3_step"));
                api.finalize          = reinterpret_cast<FinalizeFn>(GetProcAddress(hm, "sqlite3_finalize"));
                api.reset             = reinterpret_cast<ResetFn>(GetProcAddress(hm, "sqlite3_reset"));
                api.clear_bindings    = reinterpret_cast<ClearBindFn>(GetProcAddress(hm, "sqlite3_clear_bindings"));
                api.bind_int          = reinterpret_cast<BindIntFn>(GetProcAddress(hm, "sqlite3_bind_int"));
                api.bind_int64        = reinterpret_cast<BindInt64Fn>(GetProcAddress(hm, "sqlite3_bind_int64"));
                api.bind_text         = reinterpret_cast<BindTextFn>(GetProcAddress(hm, "sqlite3_bind_text"));
                api.bind_blob         = reinterpret_cast<BindBlobFn>(GetProcAddress(hm, "sqlite3_bind_blob"));
                api.bind_null         = reinterpret_cast<BindNullFn>(GetProcAddress(hm, "sqlite3_bind_null"));
                api.column_int        = reinterpret_cast<ColIntFn>(GetProcAddress(hm, "sqlite3_column_int"));
                api.column_int64      = reinterpret_cast<ColInt64Fn>(GetProcAddress(hm, "sqlite3_column_int64"));
                api.column_text       = reinterpret_cast<ColTextFn>(GetProcAddress(hm, "sqlite3_column_text"));
                api.column_blob       = reinterpret_cast<ColBlobFn>(GetProcAddress(hm, "sqlite3_column_blob"));
                api.column_bytes      = reinterpret_cast<ColBytesFn>(GetProcAddress(hm, "sqlite3_column_bytes"));
                api.column_type       = reinterpret_cast<ColTypeFn>(GetProcAddress(hm, "sqlite3_column_type"));
                api.busy_timeout      = reinterpret_cast<BusyTimeoutFn>(GetProcAddress(hm, "sqlite3_busy_timeout"));
                api.last_insert_rowid = reinterpret_cast<LastRowIdFn>(GetProcAddress(hm, "sqlite3_last_insert_rowid"));
                api.changes           = reinterpret_cast<ChangesFn>(GetProcAddress(hm, "sqlite3_changes"));
                api.errmsg            = reinterpret_cast<ErrMsgFn>(GetProcAddress(hm, "sqlite3_errmsg"));
            }
            inited.store(1, std::memory_order_release);
        }
        return api;
    }

    bool ready() const noexcept {
        return open_v2 && close_v2 && exec && prepare_v2 && step && finalize &&
               bind_int && bind_int64 && bind_text && bind_blob &&
               column_int && column_int64 && column_text && column_blob && column_bytes;
    }
};

// ============================================================================
// UTF-8 <-> UTF-16 helpers (Windows file paths for SQLite)
// ============================================================================
inline std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// ============================================================================
// Big-Endian .clip Binary Helpers (Verified against CLIPStudioPaint.exe)
// ============================================================================
namespace clip_be {

inline uint16_t read16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t read32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
            static_cast<uint32_t>(p[3]);
}
inline uint64_t read64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(read32(p)) << 32) | static_cast<uint64_t>(read32(p + 4));
}

inline void append16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}
inline void append32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
}
inline void append64(std::vector<uint8_t>& out, uint64_t v) {
    append32(out, static_cast<uint32_t>(v >> 32));
    append32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}
inline void write32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}
inline void write64(uint8_t* p, uint64_t v) noexcept {
    write32(p,     static_cast<uint32_t>(v >> 32));
    write32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFu));
}

inline void append_utf16be_str(std::vector<uint8_t>& out, const char* ascii) {
    const uint32_t n = static_cast<uint32_t>(std::strlen(ascii));
    append32(out, n);
    for (uint32_t i = 0; i < n; ++i) {
        out.push_back(0);
        out.push_back(static_cast<uint8_t>(ascii[i]));
    }
}

inline bool match_utf16be_str(const uint8_t* p, size_t avail, const char* ascii, size_t& consumed) noexcept {
    const uint32_t expected_len = static_cast<uint32_t>(std::strlen(ascii));
    const size_t total = 4u + static_cast<size_t>(expected_len) * 2u;
    if (avail < total) return false;
    if (read32(p) != expected_len) return false;
    for (uint32_t i = 0; i < expected_len; ++i) {
        if (p[4u + i * 2u] != 0 || p[4u + i * 2u + 1u] != static_cast<uint8_t>(ascii[i])) return false;
    }
    consumed = total;
    return true;
}

} // namespace clip_be

// ============================================================================
// .clip Offscreen.BlockData Tile Record + Splicer
// ============================================================================

struct ClipTileOverride {
    uint32_t             tile_index = 0;
    uint32_t             width      = 256;
    uint32_t             height     = 256;
    uint32_t             raw_len    = 0;
    bool                 is_empty   = false;
    std::vector<uint8_t> raw_pixels; // uncompressed tile buffer (Alpha + Image planes)
};

struct ClipParsedTile {
    uint32_t             tile_index = 0;
    uint32_t             raw_len    = 0;
    uint32_t             width      = 256;
    uint32_t             height     = 256;
    uint32_t             has_data   = 0;
    std::vector<uint8_t> compressed_blob; // [4B BE zlib_len + zlib_stream]
};

struct ClipBlockData {
    std::vector<ClipParsedTile> tiles;
    std::vector<uint32_t>       block_status;
    std::vector<uint32_t>       block_checksum;
};

struct ClipLayerExternalMap {
    std::string layer_uuid_hex;   // 32 uppercase hex chars
    std::string render_ext_id;    // 40B ASCII "extrnlid..." (or empty)
    std::string mask_ext_id;      // 40B ASCII "extrnlid..." (or empty)
    uint32_t    render_tx     = 0u;
    uint32_t    render_ty     = 0u;
    int32_t     render_off_ox = 0;
    int32_t     render_off_oy = 0;
    uint32_t    mask_tx       = 0u;
    uint32_t    mask_ty       = 0u;
    int32_t     mask_off_ox   = 0;
    int32_t     mask_off_oy   = 0;
};

// ============================================================================
// Synthetic Live-Layer External Keys (for newly created or resized layers)
// Format: "live:<32HEX>:<r|m>:<tx>x<ty>[@<ox>,<oy>]" (distinct from 40B "extrnlid...")
// ============================================================================
struct LiveLayerExternalKey {
    std::string uuid_hex; // 32 uppercase hex chars
    bool        is_mask    = false;
    uint32_t    tiles_x    = 0;
    uint32_t    tiles_y    = 0;
    int32_t     off_ox     = 0;
    int32_t     off_oy     = 0;
    bool        has_origin = false;
};

inline std::string make_live_layer_external_key(
    const std::string& uuid_hex, bool is_mask, uint32_t tiles_x, uint32_t tiles_y,
    int32_t off_ox = 0, int32_t off_oy = 0, bool has_origin = false
) {
    char buf[128]{};
    if (has_origin || off_ox != 0 || off_oy != 0) {
        std::snprintf(buf, sizeof(buf), "live:%.32s:%c:%ux%u@%d,%d",
                      uuid_hex.c_str(), is_mask ? 'm' : 'r',
                      static_cast<unsigned>(tiles_x), static_cast<unsigned>(tiles_y),
                      off_ox, off_oy);
    } else {
        std::snprintf(buf, sizeof(buf), "live:%.32s:%c:%ux%u",
                      uuid_hex.c_str(), is_mask ? 'm' : 'r',
                      static_cast<unsigned>(tiles_x), static_cast<unsigned>(tiles_y));
    }
    return std::string(buf);
}

inline bool parse_live_layer_external_key(const std::string& key, LiveLayerExternalKey& out) {
    out = {};
    if (key.size() < 39u || key.compare(0, 5, "live:") != 0) return false;
    if (key[37] != ':') return false;
    const char kind = key[38];
    if (kind != 'r' && kind != 'm') return false;
    std::string hex;
    hex.reserve(32u);
    for (size_t i = 5u; i < 37u; ++i) {
        char c = key[i];
        if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 32);
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
        hex.push_back(c);
    }
    out.uuid_hex = std::move(hex);
    out.is_mask  = (kind == 'm');
    if (key.size() > 39u && key[39] == ':') {
        const size_t x_pos = key.find('x', 40u);
        if (x_pos != std::string::npos && x_pos > 40u && x_pos + 1u < key.size()) {
            out.tiles_x = static_cast<uint32_t>(std::strtoul(key.c_str() + 40u, nullptr, 10));
            char* end_y = nullptr;
            out.tiles_y = static_cast<uint32_t>(std::strtoul(key.c_str() + x_pos + 1u, &end_y, 10));
            if (end_y && *end_y == '@') {
                char* end_ox = nullptr;
                const long ox = std::strtol(end_y + 1, &end_ox, 10);
                if (end_ox && *end_ox == ',') {
                    const long oy = std::strtol(end_ox + 1, nullptr, 10);
                    out.off_ox     = static_cast<int32_t>(ox);
                    out.off_oy     = static_cast<int32_t>(oy);
                    out.has_origin = true;
                }
            }
        }
    }
    return true;
}

// ============================================================================
// Compact Binary Layer-Tree Snapshot ('CTLT' v1) for Full Recovery Parity
// ============================================================================
enum ClipLayerNodeKind : uint8_t {
    kClipNodeUnknown        = 0u,
    kClipNodeRaster         = 1u,
    kClipNodeFolder         = 2u,
    kClipNodeAnimFolder     = 3u,
    kClipNodePaper          = 4u,
    kClipNodeVector         = 5u,
    kClipNodeLayer3D        = 6u,
    kClipNodeText           = 7u,
    kClipNodeOtherNonRaster = 8u
};

inline constexpr uint8_t kClipNodeFlagHasRenderOs  = 1u << 0;
inline constexpr uint8_t kClipNodeFlagHasMaskOs    = 1u << 1;
inline constexpr uint8_t kClipNodeFlagHasDrawColor = 1u << 2;
inline constexpr uint8_t kClipNodeFlagHas5dd       = 1u << 3;
inline constexpr uint8_t kClipNodeFlagIsDraft      = 1u << 4;
inline constexpr uint8_t kClipNodeFlagIs1BitMono   = 1u << 5;

struct ClipLayerTreeNode {
    std::string uuid_hex; // 32 uppercase hex chars
    int32_t     parent_idx        = -1; // -1 for CanvasRootFolder
    uint8_t     kind              = kClipNodeUnknown;
    uint8_t     flags             = 0u;
    uint32_t    layer_type        = 1u;
    uint32_t    layer_folder      = 0u;
    uint32_t    layer_visibility  = 1u;
    uint32_t    layer_lock        = 0u;
    uint32_t    layer_clip        = 0u;
    uint32_t    layer_masking     = 0u;
    int32_t     opacity           = 256;
    int32_t     blend_mode        = 0;
    int32_t     offset_x          = 0;
    int32_t     offset_y          = 0;
    int32_t     render_off_x      = 0;
    int32_t     render_off_y      = 0;
    int32_t     mask_off_x        = 0;
    int32_t     mask_off_y        = 0;
    int32_t     mask_offscr_x     = 0;
    int32_t     mask_offscr_y     = 0;
    uint32_t    use_palette_color = 0u;
    uint32_t    pal_r             = 0u;
    uint32_t    pal_g             = 0u;
    uint32_t    pal_b             = 0u;
    uint32_t    draw_color_enable = 0u;
    uint32_t    draw_main_r       = 0u;
    uint32_t    draw_main_g       = 0u;
    uint32_t    draw_main_b       = 0u;
    uint32_t    draw_sub_r        = 0u;
    uint32_t    draw_sub_g        = 0u;
    uint32_t    draw_sub_b        = 0u;
    int32_t     expr_index        = 0;
    int32_t     expr_black        = 1;
    int32_t     expr_white        = 1;
    uint32_t    r_w               = 0u;
    uint32_t    r_h               = 0u;
    uint32_t    r_tx              = 0u;
    uint32_t    r_ty              = 0u;
    uint32_t    r_raw_len         = 0u;
    uint32_t    r_tw              = 256u;
    uint32_t    r_th              = 256u;
    uint32_t    m_w               = 0u;
    uint32_t    m_h               = 0u;
    uint32_t    m_tx              = 0u;
    uint32_t    m_ty              = 0u;
    uint32_t    m_raw_len         = 0u;
    uint32_t    m_tw              = 256u;
    uint32_t    m_th              = 256u;
    std::string name_utf8;
};

struct ClipLayerTreeSnapshot {
    uint32_t                       canvas_w = 0u;
    uint32_t                       canvas_h = 0u;
    std::string                    current_layer_uuid; // 32 uppercase hex or empty
    std::vector<ClipLayerTreeNode> nodes;
};

namespace clip_tree_le {
inline void append_u8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }
inline void append_u16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}
inline void append_u32(std::vector<uint8_t>& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFFu));
}
inline void append_i32(std::vector<uint8_t>& out, int32_t v) { append_u32(out, static_cast<uint32_t>(v)); }
inline bool read_u8(const uint8_t* p, size_t len, size_t& pos, uint8_t& v) noexcept {
    if (pos + 1u > len) return false;
    v = p[pos++]; return true;
}
inline bool read_u16(const uint8_t* p, size_t len, size_t& pos, uint16_t& v) noexcept {
    if (pos + 2u > len) return false;
    v = static_cast<uint16_t>(p[pos]) | (static_cast<uint16_t>(p[pos + 1u]) << 8);
    pos += 2u; return true;
}
inline bool read_u32(const uint8_t* p, size_t len, size_t& pos, uint32_t& v) noexcept {
    if (pos + 4u > len) return false;
    v = static_cast<uint32_t>(p[pos])
      | (static_cast<uint32_t>(p[pos + 1u]) << 8)
      | (static_cast<uint32_t>(p[pos + 2u]) << 16)
      | (static_cast<uint32_t>(p[pos + 3u]) << 24);
    pos += 4u; return true;
}
inline bool read_i32(const uint8_t* p, size_t len, size_t& pos, int32_t& v) noexcept {
    uint32_t u = 0u;
    if (!read_u32(p, len, pos, u)) return false;
    v = static_cast<int32_t>(u); return true;
}
} // namespace clip_tree_le

inline void serialize_layer_tree_snapshot(const ClipLayerTreeSnapshot& snap, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(32u + snap.nodes.size() * 192u);
    static constexpr uint32_t kMagic = 0x544C5443u; // 'CTLT'
    static constexpr uint32_t kVer   = 1u;
    clip_tree_le::append_u32(out, kMagic);
    clip_tree_le::append_u32(out, kVer);
    clip_tree_le::append_u32(out, snap.canvas_w);
    clip_tree_le::append_u32(out, snap.canvas_h);
    const uint16_t cur_len = static_cast<uint16_t>(std::min<size_t>(snap.current_layer_uuid.size(), 64u));
    clip_tree_le::append_u16(out, cur_len);
    out.insert(out.end(), snap.current_layer_uuid.begin(), snap.current_layer_uuid.begin() + cur_len);
    const uint32_t ncnt = static_cast<uint32_t>(std::min<size_t>(snap.nodes.size(), 8192u));
    clip_tree_le::append_u32(out, ncnt);
    for (uint32_t i = 0u; i < ncnt; ++i) {
        const auto& n = snap.nodes[i];
        const uint8_t ulen = static_cast<uint8_t>(std::min<size_t>(n.uuid_hex.size(), 64u));
        clip_tree_le::append_u8(out, ulen);
        out.insert(out.end(), n.uuid_hex.begin(), n.uuid_hex.begin() + ulen);
        clip_tree_le::append_i32(out, n.parent_idx);
        clip_tree_le::append_u8(out, n.kind);
        clip_tree_le::append_u8(out, n.flags);
        clip_tree_le::append_u32(out, n.layer_type);
        clip_tree_le::append_u32(out, n.layer_folder);
        clip_tree_le::append_u32(out, n.layer_visibility);
        clip_tree_le::append_u32(out, n.layer_lock);
        clip_tree_le::append_u32(out, n.layer_clip);
        clip_tree_le::append_u32(out, n.layer_masking);
        clip_tree_le::append_i32(out, n.opacity);
        clip_tree_le::append_i32(out, n.blend_mode);
        clip_tree_le::append_i32(out, n.offset_x);
        clip_tree_le::append_i32(out, n.offset_y);
        clip_tree_le::append_i32(out, n.render_off_x);
        clip_tree_le::append_i32(out, n.render_off_y);
        clip_tree_le::append_i32(out, n.mask_off_x);
        clip_tree_le::append_i32(out, n.mask_off_y);
        clip_tree_le::append_i32(out, n.mask_offscr_x);
        clip_tree_le::append_i32(out, n.mask_offscr_y);
        clip_tree_le::append_u32(out, n.use_palette_color);
        clip_tree_le::append_u32(out, n.pal_r);
        clip_tree_le::append_u32(out, n.pal_g);
        clip_tree_le::append_u32(out, n.pal_b);
        clip_tree_le::append_u32(out, n.draw_color_enable);
        clip_tree_le::append_u32(out, n.draw_main_r);
        clip_tree_le::append_u32(out, n.draw_main_g);
        clip_tree_le::append_u32(out, n.draw_main_b);
        clip_tree_le::append_u32(out, n.draw_sub_r);
        clip_tree_le::append_u32(out, n.draw_sub_g);
        clip_tree_le::append_u32(out, n.draw_sub_b);
        clip_tree_le::append_i32(out, n.expr_index);
        clip_tree_le::append_i32(out, n.expr_black);
        clip_tree_le::append_i32(out, n.expr_white);
        clip_tree_le::append_u32(out, n.r_w);
        clip_tree_le::append_u32(out, n.r_h);
        clip_tree_le::append_u32(out, n.r_tx);
        clip_tree_le::append_u32(out, n.r_ty);
        clip_tree_le::append_u32(out, n.r_raw_len);
        clip_tree_le::append_u32(out, n.r_tw);
        clip_tree_le::append_u32(out, n.r_th);
        clip_tree_le::append_u32(out, n.m_w);
        clip_tree_le::append_u32(out, n.m_h);
        clip_tree_le::append_u32(out, n.m_tx);
        clip_tree_le::append_u32(out, n.m_ty);
        clip_tree_le::append_u32(out, n.m_raw_len);
        clip_tree_le::append_u32(out, n.m_tw);
        clip_tree_le::append_u32(out, n.m_th);
        const uint16_t nlen = static_cast<uint16_t>(std::min<size_t>(n.name_utf8.size(), 512u));
        clip_tree_le::append_u16(out, nlen);
        out.insert(out.end(), n.name_utf8.begin(), n.name_utf8.begin() + nlen);
    }
}

inline bool deserialize_layer_tree_snapshot(const uint8_t* data, size_t len, ClipLayerTreeSnapshot& out) {
    out = {};
    if (!data || len < 22u) return false;
    size_t pos = 0u;
    uint32_t magic = 0u, ver = 0u, ncnt = 0u;
    uint16_t cur_len = 0u;
    if (!clip_tree_le::read_u32(data, len, pos, magic) || magic != 0x544C5443u) return false;
    if (!clip_tree_le::read_u32(data, len, pos, ver) || ver != 1u) return false;
    if (!clip_tree_le::read_u32(data, len, pos, out.canvas_w)) return false;
    if (!clip_tree_le::read_u32(data, len, pos, out.canvas_h)) return false;
    if (!clip_tree_le::read_u16(data, len, pos, cur_len) || cur_len > 64u || pos + cur_len > len) return false;
    if (cur_len > 0u) {
        out.current_layer_uuid.assign(reinterpret_cast<const char*>(data + pos), cur_len);
        pos += cur_len;
    }
    if (!clip_tree_le::read_u32(data, len, pos, ncnt) || ncnt > 8192u) return false;
    out.nodes.resize(ncnt);
    for (uint32_t i = 0u; i < ncnt; ++i) {
        auto& n = out.nodes[i];
        uint8_t ulen = 0u;
        uint16_t nlen = 0u;
        if (!clip_tree_le::read_u8(data, len, pos, ulen) || ulen > 64u || pos + ulen > len) return false;
        n.uuid_hex.assign(reinterpret_cast<const char*>(data + pos), ulen);
        pos += ulen;
        if (!clip_tree_le::read_i32(data, len, pos, n.parent_idx) ||
            !clip_tree_le::read_u8(data, len, pos, n.kind) ||
            !clip_tree_le::read_u8(data, len, pos, n.flags) ||
            !clip_tree_le::read_u32(data, len, pos, n.layer_type) ||
            !clip_tree_le::read_u32(data, len, pos, n.layer_folder) ||
            !clip_tree_le::read_u32(data, len, pos, n.layer_visibility) ||
            !clip_tree_le::read_u32(data, len, pos, n.layer_lock) ||
            !clip_tree_le::read_u32(data, len, pos, n.layer_clip) ||
            !clip_tree_le::read_u32(data, len, pos, n.layer_masking) ||
            !clip_tree_le::read_i32(data, len, pos, n.opacity) ||
            !clip_tree_le::read_i32(data, len, pos, n.blend_mode) ||
            !clip_tree_le::read_i32(data, len, pos, n.offset_x) ||
            !clip_tree_le::read_i32(data, len, pos, n.offset_y) ||
            !clip_tree_le::read_i32(data, len, pos, n.render_off_x) ||
            !clip_tree_le::read_i32(data, len, pos, n.render_off_y) ||
            !clip_tree_le::read_i32(data, len, pos, n.mask_off_x) ||
            !clip_tree_le::read_i32(data, len, pos, n.mask_off_y) ||
            !clip_tree_le::read_i32(data, len, pos, n.mask_offscr_x) ||
            !clip_tree_le::read_i32(data, len, pos, n.mask_offscr_y) ||
            !clip_tree_le::read_u32(data, len, pos, n.use_palette_color) ||
            !clip_tree_le::read_u32(data, len, pos, n.pal_r) ||
            !clip_tree_le::read_u32(data, len, pos, n.pal_g) ||
            !clip_tree_le::read_u32(data, len, pos, n.pal_b) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_color_enable) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_main_r) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_main_g) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_main_b) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_sub_r) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_sub_g) ||
            !clip_tree_le::read_u32(data, len, pos, n.draw_sub_b) ||
            !clip_tree_le::read_i32(data, len, pos, n.expr_index) ||
            !clip_tree_le::read_i32(data, len, pos, n.expr_black) ||
            !clip_tree_le::read_i32(data, len, pos, n.expr_white) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_w) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_h) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_tx) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_ty) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_raw_len) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_tw) ||
            !clip_tree_le::read_u32(data, len, pos, n.r_th) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_w) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_h) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_tx) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_ty) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_raw_len) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_tw) ||
            !clip_tree_le::read_u32(data, len, pos, n.m_th) ||
            !clip_tree_le::read_u16(data, len, pos, nlen) ||
            nlen > 512u || pos + nlen > len) {
            out = {};
            return false;
        }
        if (nlen > 0u) {
            n.name_utf8.assign(reinterpret_cast<const char*>(data + pos), nlen);
            pos += nlen;
        }
        if (n.parent_idx >= static_cast<int32_t>(i)) {
            out = {};
            return false;
        }
    }
    return true;
}

// Format 32-char hex UUID into CSP's exact 36-char lowercase LayerUuid (10-4-4-4-10)
inline std::string format_csp_layer_uuid(const std::string& uuid_hex) {
    if (uuid_hex.size() != 32u) return uuid_hex;
    std::string lo;
    lo.reserve(32u);
    for (char c : uuid_hex) {
        lo.push_back((c >= 'A' && c <= 'F') ? static_cast<char>(c + 32) : c);
    }
    std::string out;
    out.reserve(36u);
    out.append(lo, 0, 10); out.push_back('-');
    out.append(lo, 10, 4); out.push_back('-');
    out.append(lo, 14, 4); out.push_back('-');
    out.append(lo, 18, 4); out.push_back('-');
    out.append(lo, 22, 10);
    return out;
}

// Deterministic 40-char .clip ExternalID ("extrnlid<32HEX>") for newly synthesized layers
inline std::string make_deterministic_clip_external_id(
    const std::string& uuid_hex, bool is_mask, uint32_t salt = 0u
) {
    auto mix64 = [](uint64_t z) noexcept -> uint64_t {
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    };
    uint64_t h1 = 0xCBF29CE484222325ULL ^ (static_cast<uint64_t>(salt) * 0x9E3779B97F4A7C15ULL);
    uint64_t h2 = 0x84222325CBF29CE4ULL ^ (is_mask ? 0xD6E8FEB86659FD93ULL : 0xA0761D6478BD642FULL);
    for (unsigned char c : uuid_hex) {
        h1 = (h1 ^ c) * 0x100000001B3ULL;
        h2 = (h2 ^ (c + 0x5Au)) * 0x100000001B3ULL;
    }
    h1 = mix64(h1 ^ (static_cast<uint64_t>(salt) << 1));
    h2 = mix64(h2 ^ h1 ^ 0x517CC1B727220A95ULL);
    char buf[48]{};
    std::snprintf(buf, sizeof(buf), "extrnlid%016llX%016llX",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return std::string(buf, 40u);
}

struct ClipSpliceStats {
    uint32_t bpp_repaired          = 0u;
    uint32_t blksize_patched       = 0u;
    uint32_t mips_rebuilt          = 0u;
    uint32_t raw_len_rejected      = 0u;
    uint32_t synth_layers_created  = 0u;
    uint32_t tree_applied          = 0u;
    uint32_t tree_skipped_gate     = 0u;
    uint32_t layers_updated        = 0u;
    uint32_t synth_folders_created = 0u;
    uint32_t synth_masks_created   = 0u;
    uint32_t deleted_removed       = 0u;
    uint32_t dropped_not_in_tree   = 0u;
    uint32_t dropped_all_empty     = 0u;
    uint32_t tiles_oob_direct      = 0u;
    uint32_t tiles_oob_synth       = 0u;
    uint32_t relink_rollbacks      = 0u;
    uint32_t layer_fks_repaired    = 0u;
    uint32_t elem_scheme_synced    = 0u;
    uint32_t dup_main_ids_repaired = 0u;
};

// Dynamic PropBag FK / ruler columns in CSP's Layer table (ParamScheme _PW_ID >= 122 + RulerRange).
// SQLite NULL omits the property from PWLayer's PropBag RB-tree; integer 0 inserts a dangling/null
// property entry (e.g. SpecialRulerManager=0 -> prop 0x259={0,0} -> crash at +0x248D7CB on ruler drag).
// Fixed core columns (_PW_ID 91..121, including LayerLayerMaskMipmap/Thumbnail, LayerNextIndex,
// LayerFirstChildIndex, LayerFolder, LayerSelect) legitimately use 0 when absent in stock CSP.
inline constexpr const char* kNullableDynamicLayerFkCols[] = {
    "SpecialRulerManager", "RulerVectorIndex", "FirstLayerObject",
    "VectorNormalStrokeIndex", "VectorNormalFillIndex", "VectorNormalBalloonIndex",
    "ResizableOriginalMipmap", "ComicFrameLineMipmap", "Manager3D", "Manager3DOd",
    "StreamLineIndex", "VoiceSpeakParam",
    "TimeLineOriginalMipmap", "TimeLineOriginalMaskMipmap",
    "RulerRange"
};

// Stock 15-byte empty LightTableInfo blob observed on clean CSP raster/folder Layer rows.
inline constexpr uint8_t kEmptyLightTableInfo[15] = {
    0x01, 0x01, 0x01, 0x08, 't', 'y', 'p', 'e', 'n', 'a', 'm', 'e', 0x06, 0x00, 0x00
};

struct ClipOffscreenAttrInfo {
    uint32_t             off_w               = 0u;
    uint32_t             off_h               = 0u;
    uint32_t             tiles_x             = 0u;
    uint32_t             tiles_y             = 0u;
    uint32_t             format_flags        = 0u;
    uint32_t             bpc                 = 0u;
    uint32_t             color_ch            = 0u;
    uint32_t             total_bpp           = 0u;
    uint32_t             tile_w              = 0u;
    uint32_t             tile_h              = 0u;
    uint32_t             is_1bit_mono        = 0u;
    uint32_t             expected_tile_bytes = 0u;
    std::vector<uint8_t> init_sec;
    std::vector<uint32_t> block_sizes;
    bool                 valid               = false;
};

inline uint32_t clip_log2_u32(uint32_t v) noexcept {
    uint32_t lg = 0u;
    while (v > 1u) { v >>= 1u; ++lg; }
    return lg;
}

inline bool parse_clip_offscreen_attribute(
    const uint8_t* attr,
    size_t len,
    ClipOffscreenAttrInfo& out
) {
    out = {};
    if (!attr || len < 16u + 102u) return false;
    const uint32_t h0 = clip_be::read32(attr + 0u);
    const uint32_t h1 = clip_be::read32(attr + 4u);
    const uint32_t h2 = clip_be::read32(attr + 8u);
    const uint32_t h3 = clip_be::read32(attr + 12u);
    if (h0 != 16u || h1 < 102u || static_cast<size_t>(16u) + h1 + h2 + h3 > len) return false;

    const uint8_t* psec = attr + 16u;
    size_t mlen = 0u;
    if (!clip_be::match_utf16be_str(psec, h1, "Parameter", mlen) || mlen != 22u) return false;

    out.off_w        = clip_be::read32(psec + 22u + 0u * 4u);
    out.off_h        = clip_be::read32(psec + 22u + 1u * 4u);
    out.tiles_x      = clip_be::read32(psec + 22u + 2u * 4u);
    out.tiles_y      = clip_be::read32(psec + 22u + 3u * 4u);
    out.format_flags = clip_be::read32(psec + 22u + 4u * 4u);
    out.bpc          = clip_be::read32(psec + 22u + 5u * 4u);
    out.color_ch     = clip_be::read32(psec + 22u + 6u * 4u);
    out.total_bpp    = clip_be::read32(psec + 22u + 7u * 4u);
    out.tile_w       = clip_be::read32(psec + 22u + 14u * 4u);
    out.tile_h       = clip_be::read32(psec + 22u + 15u * 4u);
    out.is_1bit_mono = clip_be::read32(psec + 22u + 18u * 4u);

    if (out.tile_w == 0u || out.tile_h == 0u || out.total_bpp == 0u) return false;
    const uint32_t eff_bpc = (out.bpc > 0u) ? out.bpc : 1u;
    const uint64_t exp64 = (out.is_1bit_mono != 0u)
        ? (static_cast<uint64_t>((out.tile_w + 7u) / 8u) * out.tile_h * out.total_bpp)
        : (static_cast<uint64_t>(out.tile_w) * out.tile_h * out.total_bpp * eff_bpc);
    if (exp64 == 0ULL || exp64 > 64ULL * 1024ULL * 1024ULL) return false;
    out.expected_tile_bytes = static_cast<uint32_t>(exp64);

    if (h2 >= 22u) {
        const uint8_t* isec = psec + h1;
        out.init_sec.assign(isec, isec + h2);
    }

    if (h3 >= 22u + 12u) {
        const uint8_t* bsec = psec + h1 + h2;
        size_t bmlen = 0u;
        if (!clip_be::match_utf16be_str(bsec, h3, "BlockSize", bmlen) || bmlen != 22u) return false;
        const uint32_t bhdr   = clip_be::read32(bsec + 22u);
        const uint32_t bcnt   = clip_be::read32(bsec + 26u);
        const uint32_t bestsz = clip_be::read32(bsec + 30u);
        if (bhdr != 12u || bestsz != 4u || static_cast<size_t>(34u) + static_cast<size_t>(bcnt) * 4u > h3) {
            return false;
        }
        out.block_sizes.resize(bcnt);
        for (uint32_t i = 0u; i < bcnt; ++i) {
            out.block_sizes[i] = clip_be::read32(bsec + 34u + static_cast<size_t>(i) * 4u);
        }
    }

    out.valid = true;
    return true;
}

// Build exact CSP Offscreen.Attribute binary blob (16B header + Parameter + InitColor + BlockSize)
// matching the true per-tile byte layout (`raw_tile_bytes`).
inline std::vector<uint8_t> build_clip_offscreen_attribute(
    uint32_t off_w, uint32_t off_h, uint32_t tiles_x, uint32_t tiles_y,
    const std::vector<uint32_t>& block_sizes,
    const std::vector<uint8_t>* template_attr = nullptr,
    uint32_t raw_tile_bytes = 0u,
    uint32_t tile_w = 256u,
    uint32_t tile_h = 256u,
    uint32_t is_1bit_mono = 0u
) {
    if (tile_w == 0u) tile_w = 256u;
    if (tile_h == 0u) tile_h = 256u;
    const uint32_t px_count   = tile_w * tile_h;
    const uint32_t mono_row   = (tile_w + 7u) / 8u;
    const uint32_t mono_plane = mono_row * tile_h;
    uint32_t target_raw = raw_tile_bytes;
    if (target_raw == 0u) {
        target_raw = (is_1bit_mono != 0u) ? mono_plane : (px_count * 5u);
    }
    const bool raw_is_1bit_1ch = (mono_plane > 0u && mono_plane != px_count && target_raw == mono_plane * 1u);
    const bool raw_is_1bit_2ch = (mono_plane > 0u && mono_plane != px_count && target_raw == mono_plane * 2u);
    const uint32_t eff_is_1bit = (raw_is_1bit_1ch || raw_is_1bit_2ch) ? 1u : 0u;

    std::vector<uint8_t> param_sec;
    std::vector<uint8_t> init_sec;
    bool cloned_param = false;
    if (template_attr && !template_attr->empty()) {
        ClipOffscreenAttrInfo tpl{};
        if (parse_clip_offscreen_attribute(template_attr->data(), template_attr->size(), tpl) && tpl.valid) {
            if (!tpl.init_sec.empty()) init_sec = std::move(tpl.init_sec);
            if (tpl.expected_tile_bytes == target_raw && tpl.tile_w == tile_w && tpl.tile_h == tile_h &&
                tpl.is_1bit_mono == eff_is_1bit) {
                const uint32_t h1 = clip_be::read32(template_attr->data() + 4u);
                param_sec.assign(template_attr->begin() + 16, template_attr->begin() + 16 + h1);
                clip_be::write32(param_sec.data() + 22u, off_w);
                clip_be::write32(param_sec.data() + 26u, off_h);
                clip_be::write32(param_sec.data() + 30u, tiles_x);
                clip_be::write32(param_sec.data() + 34u, tiles_y);
                cloned_param = true;
            }
        }
    }
    if (!cloned_param) {
        clip_be::append_utf16be_str(param_sec, "Parameter");
        clip_be::append32(param_sec, off_w);
        clip_be::append32(param_sec, off_h);
        clip_be::append32(param_sec, tiles_x);
        clip_be::append32(param_sec, tiles_y);
        const uint32_t lg_w = clip_log2_u32(tile_w);
        const uint32_t lg_h = clip_log2_u32(tile_h);
        if (raw_is_1bit_1ch) {
            // Verified CSP 5.2 1-bit 1-plane Monochrome layout (8,192 B for 256x256, row_stride=32)
            clip_be::append32(param_sec, 1u);       // format_flags (0x01)
            clip_be::append32(param_sec, 1u);       // bpc
            clip_be::append32(param_sec, 0u);       // color_ch
            clip_be::append32(param_sec, 1u);       // total_bpp
            clip_be::append32(param_sec, 0u);       // color_plane_off
            clip_be::append32(param_sec, 0u);       // color_px_stride
            clip_be::append32(param_sec, 0u);       // color_row_stride
            clip_be::append32(param_sec, 1u);       // alpha_px_stride
            clip_be::append32(param_sec, mono_row); // alpha_row_stride (32 for 256px)
            clip_be::append32(param_sec, 0u);       // alpha_plane_sz
        } else if (raw_is_1bit_2ch) {
            // Verified CSP 5.2 1-bit 2-plane Monochrome Black+White layout (16,384 B for 256x256)
            clip_be::append32(param_sec, 17u);        // format_flags (0x11)
            clip_be::append32(param_sec, 1u);         // bpc
            clip_be::append32(param_sec, 1u);         // color_ch
            clip_be::append32(param_sec, 2u);         // total_bpp
            clip_be::append32(param_sec, mono_plane); // color_plane_off
            clip_be::append32(param_sec, 1u);         // color_px_stride
            clip_be::append32(param_sec, mono_row);   // color_row_stride
            clip_be::append32(param_sec, 1u);         // alpha_px_stride
            clip_be::append32(param_sec, mono_row);   // alpha_row_stride
            clip_be::append32(param_sec, mono_plane); // alpha_plane_sz
        } else if (target_raw == px_count * 1u) {
            // Verified CSP 5.2 1-bpp Alpha/Grayscale layout (65,536 B for 256x256)
            clip_be::append32(param_sec, 1u);     // format_flags (0x01)
            clip_be::append32(param_sec, 1u);     // bpc
            clip_be::append32(param_sec, 0u);     // color_ch
            clip_be::append32(param_sec, 1u);     // total_bpp
            clip_be::append32(param_sec, 0u);     // color_plane_off
            clip_be::append32(param_sec, 0u);     // color_px_stride
            clip_be::append32(param_sec, 0u);     // color_row_stride
            clip_be::append32(param_sec, 1u);     // alpha_px_stride
            clip_be::append32(param_sec, tile_w); // alpha_row_stride
            clip_be::append32(param_sec, 0u);     // alpha_plane_sz
        } else if (target_raw == px_count * 2u) {
            // Verified CSP 5.2 2-bpp Gray + Alpha layout (131,072 B for 256x256)
            clip_be::append32(param_sec, 17u);      // format_flags (0x11)
            clip_be::append32(param_sec, 1u);       // bpc
            clip_be::append32(param_sec, 1u);       // color_ch
            clip_be::append32(param_sec, 2u);       // total_bpp
            clip_be::append32(param_sec, px_count); // color_plane_off
            clip_be::append32(param_sec, 1u);       // color_px_stride
            clip_be::append32(param_sec, tile_w);   // color_row_stride
            clip_be::append32(param_sec, 1u);       // alpha_px_stride
            clip_be::append32(param_sec, tile_w);   // alpha_row_stride
            clip_be::append32(param_sec, px_count); // alpha_plane_sz
        } else {
            // Verified CSP 5.2 5-bpp BGRA + Alpha layout (327,680 B for 256x256)
            clip_be::append32(param_sec, 33u);          // format_flags (0x21)
            clip_be::append32(param_sec, 1u);           // bpc
            clip_be::append32(param_sec, 4u);           // color_ch
            clip_be::append32(param_sec, 5u);           // total_bpp
            clip_be::append32(param_sec, px_count);     // color_plane_off
            clip_be::append32(param_sec, 4u);           // color_px_stride
            clip_be::append32(param_sec, tile_w * 4u);  // color_row_stride
            clip_be::append32(param_sec, 1u);           // alpha_px_stride
            clip_be::append32(param_sec, tile_w);       // alpha_row_stride
            clip_be::append32(param_sec, px_count);     // alpha_plane_sz
        }
        clip_be::append32(param_sec, tile_w);
        clip_be::append32(param_sec, tile_h);
        clip_be::append32(param_sec, lg_w);
        clip_be::append32(param_sec, lg_h);
        clip_be::append32(param_sec, eff_is_1bit); // is_1bit_mono (always consistent with target_raw!)
        clip_be::append32(param_sec, 0u); // reserved
    }

    if (init_sec.empty()) {
        // Transparent zero InitColor section (42 bytes)
        clip_be::append_utf16be_str(init_sec, "InitColor");
        clip_be::append32(init_sec, 0x14u);
        clip_be::append32(init_sec, 0u);
        clip_be::append32(init_sec, 0u);
        clip_be::append32(init_sec, 0u);
        clip_be::append32(init_sec, 4u);
    }

    // Exact BlockSize section (22 + 12 + 4 * num_tiles bytes)
    std::vector<uint8_t> blk_sec;
    clip_be::append_utf16be_str(blk_sec, "BlockSize");
    clip_be::append32(blk_sec, 12u);
    clip_be::append32(blk_sec, static_cast<uint32_t>(block_sizes.size()));
    clip_be::append32(blk_sec, 4u);
    for (uint32_t sz : block_sizes) {
        clip_be::append32(blk_sec, sz);
    }

    std::vector<uint8_t> out;
    out.reserve(16u + param_sec.size() + init_sec.size() + blk_sec.size());
    clip_be::append32(out, 16u);
    clip_be::append32(out, static_cast<uint32_t>(param_sec.size()));
    clip_be::append32(out, static_cast<uint32_t>(init_sec.size()));
    clip_be::append32(out, static_cast<uint32_t>(blk_sec.size()));
    out.insert(out.end(), param_sec.begin(), param_sec.end());
    out.insert(out.end(), init_sec.begin(), init_sec.end());
    out.insert(out.end(), blk_sec.begin(), blk_sec.end());
    return out;
}

inline std::vector<uint32_t> compute_clip_block_sizes(const ClipBlockData& bd) {
    std::vector<uint32_t> blk(bd.tiles.size(), 104u);
    for (size_t i = 0u; i < bd.tiles.size(); ++i) {
        const auto& t = bd.tiles[i];
        const bool has = (t.has_data != 0u && !t.compressed_blob.empty());
        blk[i] = 4u + 42u + 20u + (has ? (4u + static_cast<uint32_t>(t.compressed_blob.size())) : 0u) + 38u;
    }
    return blk;
}

inline bool infer_block_data_tile_format(
    const ClipBlockData& bd,
    uint32_t& out_tw,
    uint32_t& out_th,
    uint32_t& out_raw_len,
    bool& out_uniform_raw
) {
    out_tw = 0u;
    out_th = 0u;
    out_raw_len = 0u;
    out_uniform_raw = true;
    if (bd.tiles.empty()) return false;
    bool seen = false;
    // Prefer non-empty tiles first in case an empty header differs
    for (int pass = 0; pass < 2; ++pass) {
        for (const auto& t : bd.tiles) {
            if (pass == 0 && t.has_data == 0u) continue;
            if (t.width == 0u || t.height == 0u || t.raw_len == 0u) continue;
            if (!seen) {
                out_tw = t.width;
                out_th = t.height;
                out_raw_len = t.raw_len;
                seen = true;
            } else if (t.raw_len != out_raw_len || t.width != out_tw || t.height != out_th) {
                out_uniform_raw = false;
            }
        }
    }
    return seen;
}

// Parse Offscreen.BlockData payload from a CHNKExta chunk
inline bool parse_offscreen_block_data(const uint8_t* data, size_t len, ClipBlockData& out, std::string& err) {
    out = {};
    size_t pos = 0;

    // 1. Read all BlockDataBeginChunk .. BlockDataEndChunk records
    while (pos + 4 <= len) {
        size_t marker_len = 0;
        if (clip_be::match_utf16be_str(data + pos, len - pos, "BlockStatus", marker_len)) {
            break;
        }
        const uint32_t rec_total = clip_be::read32(data + pos);
        if (rec_total < 4u + 42u + 20u + 38u || pos + rec_total > len) {
            err = "Invalid BlockData tile record length";
            return false;
        }
        size_t rpos = pos + 4u;
        const size_t rend = pos + rec_total;

        if (!clip_be::match_utf16be_str(data + rpos, rend - rpos, "BlockDataBeginChunk", marker_len)) {
            err = "Missing BlockDataBeginChunk marker";
            return false;
        }
        rpos += marker_len;

        if (rpos + 20u > rend) {
            err = "Truncated tile header";
            return false;
        }
        ClipParsedTile t{};
        t.tile_index = clip_be::read32(data + rpos + 0);
        t.raw_len    = clip_be::read32(data + rpos + 4);
        t.width      = clip_be::read32(data + rpos + 8);
        t.height     = clip_be::read32(data + rpos + 12);
        t.has_data   = clip_be::read32(data + rpos + 16);
        rpos += 20u;

        if (t.has_data != 0) {
            if (rpos + 4u > rend) {
                err = "Truncated tile compressed_blob_len";
                return false;
            }
            const uint32_t blob_len = clip_be::read32(data + rpos);
            rpos += 4u;
            if (rpos + blob_len > rend) {
                err = "Truncated tile compressed_blob";
                return false;
            }
            t.compressed_blob.assign(data + rpos, data + rpos + blob_len);
            rpos += blob_len;
        }

        if (!clip_be::match_utf16be_str(data + rpos, rend - rpos, "BlockDataEndChunk", marker_len)) {
            err = "Missing BlockDataEndChunk marker";
            return false;
        }
        rpos += marker_len;
        if (rpos != rend) {
            err = "Tile record trailing bytes mismatch";
            return false;
        }

        out.tiles.push_back(std::move(t));
        pos = rend;
    }

    const size_t num_tiles = out.tiles.size();

    // 2. Parse BlockStatus trailer
    {
        size_t mlen = 0;
        if (!clip_be::match_utf16be_str(data + pos, len - pos, "BlockStatus", mlen)) {
            err = "Missing BlockStatus trailer";
            return false;
        }
        pos += mlen;
        if (pos + 12u > len) { err = "Truncated BlockStatus header"; return false; }
        const uint32_t hdr_len = clip_be::read32(data + pos + 0);
        const uint32_t cnt     = clip_be::read32(data + pos + 4);
        const uint32_t stride  = clip_be::read32(data + pos + 8);
        if (hdr_len != 12u || stride != 4u || cnt != num_tiles) {
            err = "BlockStatus header mismatch";
            return false;
        }
        pos += 12u;
        if (pos + static_cast<size_t>(cnt) * 4u > len) { err = "Truncated BlockStatus entries"; return false; }
        out.block_status.resize(cnt);
        for (uint32_t i = 0; i < cnt; ++i) {
            out.block_status[i] = clip_be::read32(data + pos + i * 4u);
        }
        pos += static_cast<size_t>(cnt) * 4u;
    }

    // 3. Parse BlockCheckSum trailer (present in all modern .clip files)
    if (pos < len) {
        size_t mlen = 0;
        if (clip_be::match_utf16be_str(data + pos, len - pos, "BlockCheckSum", mlen)) {
            pos += mlen;
            if (pos + 12u > len) { err = "Truncated BlockCheckSum header"; return false; }
            const uint32_t hdr_len = clip_be::read32(data + pos + 0);
            const uint32_t cnt     = clip_be::read32(data + pos + 4);
            const uint32_t stride  = clip_be::read32(data + pos + 8);
            if (hdr_len != 12u || stride != 4u || cnt != num_tiles) {
                err = "BlockCheckSum header mismatch";
                return false;
            }
            pos += 12u;
            if (pos + static_cast<size_t>(cnt) * 4u > len) { err = "Truncated BlockCheckSum entries"; return false; }
            out.block_checksum.resize(cnt);
            for (uint32_t i = 0; i < cnt; ++i) {
                out.block_checksum[i] = clip_be::read32(data + pos + i * 4u);
            }
            pos += static_cast<size_t>(cnt) * 4u;
        }
    }

    return true;
}

// Serialize ClipBlockData back into exact .clip Offscreen.BlockData payload bytes
inline bool serialize_offscreen_block_data(const ClipBlockData& bd, std::vector<uint8_t>& out) {
    out.clear();
    const auto& zapi = ZlibApi::get();
    const uint32_t num_tiles = static_cast<uint32_t>(bd.tiles.size());

    std::vector<uint32_t> statuses(num_tiles, 0u);
    std::vector<uint32_t> checksums(num_tiles, 0u);

    for (uint32_t i = 0; i < num_tiles; ++i) {
        const auto& t = bd.tiles[i];
        const bool has = (t.has_data != 0 && !t.compressed_blob.empty());
        statuses[i]  = has ? 1u : 0u;
        checksums[i] = has ? zapi.calc_adler32(t.compressed_blob.data(), t.compressed_blob.size()) : 0u;

        // Exact record size: 4 (rec_total) + 42 (Begin) + 20 (fields) + (has ? 4 + blob : 0) + 38 (End)
        const uint32_t rec_total = 4u + 42u + 20u + (has ? (4u + static_cast<uint32_t>(t.compressed_blob.size())) : 0u) + 38u;
        clip_be::append32(out, rec_total);
        clip_be::append_utf16be_str(out, "BlockDataBeginChunk");
        clip_be::append32(out, t.tile_index);
        clip_be::append32(out, t.raw_len);
        clip_be::append32(out, t.width);
        clip_be::append32(out, t.height);
        clip_be::append32(out, has ? 1u : 0u);
        if (has) {
            clip_be::append32(out, static_cast<uint32_t>(t.compressed_blob.size()));
            out.insert(out.end(), t.compressed_blob.begin(), t.compressed_blob.end());
        }
        clip_be::append_utf16be_str(out, "BlockDataEndChunk");
    }

    // BlockStatus
    clip_be::append_utf16be_str(out, "BlockStatus");
    clip_be::append32(out, 12u);
    clip_be::append32(out, num_tiles);
    clip_be::append32(out, 4u);
    for (uint32_t s : statuses) clip_be::append32(out, s);

    // BlockCheckSum
    clip_be::append_utf16be_str(out, "BlockCheckSum");
    clip_be::append32(out, 12u);
    clip_be::append32(out, num_tiles);
    clip_be::append32(out, 4u);
    for (uint32_t c : checksums) clip_be::append32(out, c);

    return true;
}

// Compress uncompressed tile bytes into CSP's exact [4B BE zlib_len + standard zlib stream] blob
inline bool encode_tile_zlib_blob(const uint8_t* raw, size_t raw_len, std::vector<uint8_t>& out_blob, std::string& err) {
    const auto& zapi = ZlibApi::get();
    if (!zapi.ready()) {
        err = "zlib.dll not available";
        return false;
    }
    const unsigned long bound = zapi.compressBound(static_cast<unsigned long>(raw_len));
    out_blob.resize(4u + bound);
    unsigned long comp_len = bound;
    // Level 1 matches CSP's fast deflate (standard RFC 1950 0x78 0x01 header, ~3x faster than level 6!)
    const int rc = zapi.compress2(out_blob.data() + 4u, &comp_len, raw, static_cast<unsigned long>(raw_len), 1);
    if (rc != 0) {
        err = "zlib compress2 failed";
        return false;
    }
    clip_be::write32(out_blob.data(), static_cast<uint32_t>(comp_len));
    out_blob.resize(4u + comp_len);
    return true;
}

// Decode a CSP [4B BE zlib_len + zlib_stream] blob back to raw pixels (for verification & tests)
inline bool decode_tile_zlib_blob(const std::vector<uint8_t>& blob, size_t expected_raw_len, std::vector<uint8_t>& out_raw, std::string& err) {
    const auto& zapi = ZlibApi::get();
    if (!zapi.ready()) { err = "zlib.dll not available"; return false; }
    if (blob.size() < 6u) { err = "Compressed tile blob too short"; return false; }
    const uint32_t zlen = clip_be::read32(blob.data());
    if (4u + zlen != blob.size()) { err = "Tile 4B BE zlib length mismatch"; return false; }
    out_raw.resize(expected_raw_len);
    unsigned long dst_len = static_cast<unsigned long>(expected_raw_len);
    const int rc = zapi.uncompress(out_raw.data(), &dst_len, blob.data() + 4u, zlen);
    if (rc != 0 || dst_len != expected_raw_len) {
        err = "zlib uncompress failed or length mismatch";
        return false;
    }
    return true;
}

// Low-level file read/write helpers
inline bool read_file_bytes(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (2LL << 30)) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t off = 0;
    while (off < out.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - off, 16u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + off, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        off += got;
    }
    CloseHandle(h);
    return true;
}

inline bool write_file_bytes(const std::wstring& path, const uint8_t* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    while (off < len) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - off, 16u * 1024u * 1024u));
        DWORD put = 0;
        if (!WriteFile(h, data + off, chunk, &put, nullptr) || put != chunk) {
            CloseHandle(h);
            return false;
        }
        off += put;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
    return true;
}

inline bool downsample_clip_block_data_2x(
    const ClipBlockData& src_bd,
    uint32_t src_w, uint32_t src_h,
    uint32_t src_tx, uint32_t src_ty,
    uint32_t tw, uint32_t th, uint32_t raw_len,
    ClipBlockData& dst_bd,
    uint32_t& dst_w, uint32_t& dst_h,
    uint32_t& dst_tx, uint32_t& dst_ty,
    std::string& err
) {
    dst_bd = {};
    if (tw == 0u || th == 0u || src_tx == 0u || src_ty == 0u || raw_len == 0u) {
        err = "Invalid dimensions for mipmap downsample";
        return false;
    }
    const uint32_t px_count = tw * th;
    const uint32_t bpp = (px_count > 0u && raw_len % px_count == 0u) ? (raw_len / px_count) : 0u;
    dst_w  = (src_w > 1u) ? ((src_w + 1u) / 2u) : 1u;
    dst_h  = (src_h > 1u) ? ((src_h + 1u) / 2u) : 1u;
    dst_tx = (dst_w + tw - 1u) / tw;
    dst_ty = (dst_h + th - 1u) / th;
    if (dst_tx == 0u) dst_tx = 1u;
    if (dst_ty == 0u) dst_ty = 1u;
    const uint64_t total64 = static_cast<uint64_t>(dst_tx) * static_cast<uint64_t>(dst_ty);
    if (total64 == 0ULL || total64 > 65536ULL) {
        err = "Mipmap tile grid out of range";
        return false;
    }
    const uint32_t dst_count = static_cast<uint32_t>(total64);
    dst_bd.tiles.resize(dst_count);
    for (uint32_t ti = 0u; ti < dst_count; ++ti) {
        dst_bd.tiles[ti].tile_index = ti;
        dst_bd.tiles[ti].raw_len    = raw_len;
        dst_bd.tiles[ti].width      = tw;
        dst_bd.tiles[ti].height     = th;
        dst_bd.tiles[ti].has_data   = 0u;
    }
    if ((bpp != 1u && bpp != 2u && bpp != 5u) || (tw & 1u) != 0u || (th & 1u) != 0u) {
        return true; // unsupported layout: keep clean empty lower mip tiles
    }

    const uint32_t half_w = tw / 2u;
    const uint32_t half_h = th / 2u;
    std::vector<uint8_t> src_raw;
    std::vector<uint8_t> dst_raw;

    for (uint32_t dy = 0u; dy < dst_ty; ++dy) {
        for (uint32_t dx = 0u; dx < dst_tx; ++dx) {
            bool any_src = false;
            for (uint32_t qy = 0u; qy < 2u && !any_src; ++qy) {
                const uint32_t sy_t = dy * 2u + qy;
                if (sy_t >= src_ty) continue;
                for (uint32_t qx = 0u; qx < 2u; ++qx) {
                    const uint32_t sx_t = dx * 2u + qx;
                    if (sx_t >= src_tx) continue;
                    const size_t sidx = static_cast<size_t>(sy_t) * src_tx + sx_t;
                    if (sidx < src_bd.tiles.size() &&
                        src_bd.tiles[sidx].has_data != 0u &&
                        !src_bd.tiles[sidx].compressed_blob.empty()) {
                        any_src = true;
                        break;
                    }
                }
            }
            if (!any_src) continue;

            dst_raw.assign(raw_len, 0u);
            bool wrote_any = false;
            for (uint32_t qy = 0u; qy < 2u; ++qy) {
                const uint32_t sy_t = dy * 2u + qy;
                if (sy_t >= src_ty) continue;
                for (uint32_t qx = 0u; qx < 2u; ++qx) {
                    const uint32_t sx_t = dx * 2u + qx;
                    if (sx_t >= src_tx) continue;
                    const size_t sidx = static_cast<size_t>(sy_t) * src_tx + sx_t;
                    if (sidx >= src_bd.tiles.size() ||
                        src_bd.tiles[sidx].has_data == 0u ||
                        src_bd.tiles[sidx].compressed_blob.empty()) {
                        continue;
                    }
                    if (!decode_tile_zlib_blob(src_bd.tiles[sidx].compressed_blob, raw_len, src_raw, err)) {
                        return false;
                    }
                    wrote_any = true;
                    const uint32_t dst_ox = qx * half_w;
                    const uint32_t dst_oy = qy * half_h;
                    // Plane 0: 1-byte alpha/gray
                    for (uint32_t y = 0u; y < half_h; ++y) {
                        const uint32_t srow0 = (y * 2u) * tw;
                        const uint32_t srow1 = srow0 + tw;
                        const uint32_t drow  = (dst_oy + y) * tw + dst_ox;
                        for (uint32_t x = 0u; x < half_w; ++x) {
                            const uint32_t sx = x * 2u;
                            const uint32_t sum =
                                static_cast<uint32_t>(src_raw[srow0 + sx]) +
                                static_cast<uint32_t>(src_raw[srow0 + sx + 1u]) +
                                static_cast<uint32_t>(src_raw[srow1 + sx]) +
                                static_cast<uint32_t>(src_raw[srow1 + sx + 1u]);
                            dst_raw[drow + x] = static_cast<uint8_t>((sum + 2u) >> 2u);
                        }
                    }
                    if (bpp == 2u) {
                        const uint8_t* sp1 = src_raw.data() + px_count;
                        uint8_t* dp1 = dst_raw.data() + px_count;
                        for (uint32_t y = 0u; y < half_h; ++y) {
                            const uint32_t srow0 = (y * 2u) * tw;
                            const uint32_t srow1 = srow0 + tw;
                            const uint32_t drow  = (dst_oy + y) * tw + dst_ox;
                            for (uint32_t x = 0u; x < half_w; ++x) {
                                const uint32_t sx = x * 2u;
                                const uint32_t sum =
                                    static_cast<uint32_t>(sp1[srow0 + sx]) +
                                    static_cast<uint32_t>(sp1[srow0 + sx + 1u]) +
                                    static_cast<uint32_t>(sp1[srow1 + sx]) +
                                    static_cast<uint32_t>(sp1[srow1 + sx + 1u]);
                                dp1[drow + x] = static_cast<uint8_t>((sum + 2u) >> 2u);
                            }
                        }
                    } else if (bpp == 5u) {
                        const uint8_t* sp1 = src_raw.data() + px_count;
                        uint8_t* dp1 = dst_raw.data() + px_count;
                        for (uint32_t y = 0u; y < half_h; ++y) {
                            const uint32_t srow0 = (y * 2u) * tw * 4u;
                            const uint32_t srow1 = srow0 + tw * 4u;
                            const uint32_t drow  = ((dst_oy + y) * tw + dst_ox) * 4u;
                            for (uint32_t x = 0u; x < half_w; ++x) {
                                const uint32_t sx = x * 8u;
                                const uint32_t dx4 = drow + x * 4u;
                                for (uint32_t ch = 0u; ch < 4u; ++ch) {
                                    const uint32_t sum =
                                        static_cast<uint32_t>(sp1[srow0 + sx + ch]) +
                                        static_cast<uint32_t>(sp1[srow0 + sx + 4u + ch]) +
                                        static_cast<uint32_t>(sp1[srow1 + sx + ch]) +
                                        static_cast<uint32_t>(sp1[srow1 + sx + 4u + ch]);
                                    dp1[dx4 + ch] = static_cast<uint8_t>((sum + 2u) >> 2u);
                                }
                            }
                        }
                    }
                }
            }
            if (wrote_any) {
                auto& dt = dst_bd.tiles[static_cast<size_t>(dy) * dst_tx + dx];
                dt.has_data = 1u;
                dt.raw_len  = raw_len;
                if (!encode_tile_zlib_blob(dst_raw.data(), dst_raw.size(), dt.compressed_blob, err)) {
                    return false;
                }
            }
        }
    }
    return true;
}

// Downsample 1-bit monochrome L0 tiles (8,192 B or 16,384 B for 256x256) into stock CSP's
// 8-bit grayscale L1 lower mipmap format (65,536 B or 131,072 B, is_1bit_mono=0).
inline bool downsample_clip_block_data_2x_from_1bit(
    const ClipBlockData& src_bd,
    uint32_t src_w, uint32_t src_h,
    uint32_t src_tx, uint32_t src_ty,
    uint32_t tw, uint32_t th, uint32_t src_raw_len,
    ClipBlockData& dst_bd,
    uint32_t& dst_w, uint32_t& dst_h,
    uint32_t& dst_tx, uint32_t& dst_ty,
    uint32_t& dst_raw_len,
    std::string& err
) {
    dst_bd = {};
    dst_raw_len = 0u;
    if (tw == 0u || th == 0u || src_tx == 0u || src_ty == 0u || src_raw_len == 0u) {
        err = "Invalid dimensions for 1-bit mipmap downsample";
        return false;
    }
    const uint32_t mono_row   = (tw + 7u) / 8u;
    const uint32_t mono_plane = mono_row * th;
    const uint32_t planes     = (mono_plane > 0u && src_raw_len % mono_plane == 0u) ? (src_raw_len / mono_plane) : 1u;
    const uint32_t eff_planes = (planes == 2u) ? 2u : 1u;
    const uint32_t px_count   = tw * th;
    dst_raw_len = px_count * eff_planes;

    dst_w  = (src_w > 1u) ? ((src_w + 1u) / 2u) : 1u;
    dst_h  = (src_h > 1u) ? ((src_h + 1u) / 2u) : 1u;
    dst_tx = std::max<uint32_t>(1u, (dst_w + tw - 1u) / tw);
    dst_ty = std::max<uint32_t>(1u, (dst_h + th - 1u) / th);
    const uint64_t total64 = static_cast<uint64_t>(dst_tx) * static_cast<uint64_t>(dst_ty);
    if (total64 == 0ULL || total64 > 65536ULL) {
        err = "1-bit mipmap tile grid out of range";
        return false;
    }
    const uint32_t dst_count = static_cast<uint32_t>(total64);
    dst_bd.tiles.resize(dst_count);
    for (uint32_t ti = 0u; ti < dst_count; ++ti) {
        dst_bd.tiles[ti].tile_index = ti;
        dst_bd.tiles[ti].raw_len    = dst_raw_len;
        dst_bd.tiles[ti].width      = tw;
        dst_bd.tiles[ti].height     = th;
        dst_bd.tiles[ti].has_data   = 0u;
    }
    if ((tw & 1u) != 0u || (th & 1u) != 0u || src_raw_len != mono_plane * eff_planes) {
        return true;
    }

    const uint32_t half_w = tw / 2u;
    const uint32_t half_h = th / 2u;
    std::vector<uint8_t> src_raw;
    std::vector<uint8_t> dst_raw;
    for (uint32_t dy = 0u; dy < dst_ty; ++dy) {
        for (uint32_t dx = 0u; dx < dst_tx; ++dx) {
            bool any_src = false;
            for (uint32_t qy = 0u; qy < 2u && !any_src; ++qy) {
                const uint32_t sy_t = dy * 2u + qy;
                if (sy_t >= src_ty) continue;
                for (uint32_t qx = 0u; qx < 2u; ++qx) {
                    const uint32_t sx_t = dx * 2u + qx;
                    if (sx_t >= src_tx) continue;
                    const size_t sidx = static_cast<size_t>(sy_t) * src_tx + sx_t;
                    if (sidx < src_bd.tiles.size() &&
                        src_bd.tiles[sidx].has_data != 0u &&
                        !src_bd.tiles[sidx].compressed_blob.empty()) {
                        any_src = true;
                        break;
                    }
                }
            }
            if (!any_src) continue;
            dst_raw.assign(dst_raw_len, 0u);
            bool wrote_any = false;
            for (uint32_t qy = 0u; qy < 2u; ++qy) {
                const uint32_t sy_t = dy * 2u + qy;
                if (sy_t >= src_ty) continue;
                for (uint32_t qx = 0u; qx < 2u; ++qx) {
                    const uint32_t sx_t = dx * 2u + qx;
                    if (sx_t >= src_tx) continue;
                    const size_t sidx = static_cast<size_t>(sy_t) * src_tx + sx_t;
                    if (sidx >= src_bd.tiles.size() ||
                        src_bd.tiles[sidx].has_data == 0u ||
                        src_bd.tiles[sidx].compressed_blob.empty()) {
                        continue;
                    }
                    if (!decode_tile_zlib_blob(src_bd.tiles[sidx].compressed_blob, src_raw_len, src_raw, err)) {
                        return false;
                    }
                    wrote_any = true;
                    const uint32_t dst_ox = qx * half_w;
                    const uint32_t dst_oy = qy * half_h;
                    for (uint32_t pl = 0u; pl < eff_planes; ++pl) {
                        const uint8_t* sp = src_raw.data() + pl * mono_plane;
                        uint8_t*       dp = dst_raw.data() + pl * px_count;
                        for (uint32_t y = 0u; y < half_h; ++y) {
                            const uint8_t* r0 = sp + (y * 2u) * mono_row;
                            const uint8_t* r1 = r0 + mono_row;
                            uint8_t*       dr = dp + (dst_oy + y) * tw + dst_ox;
                            for (uint32_t x = 0u; x < half_w; ++x) {
                                const uint32_t sx = x * 2u;
                                const uint32_t bidx = sx >> 3u;
                                const uint32_t sh0 = 7u - (sx & 7u);
                                const uint32_t sh1 = sh0 - 1u;
                                const uint32_t s =
                                    ((r0[bidx] >> sh0) & 1u) + ((r0[bidx] >> sh1) & 1u) +
                                    ((r1[bidx] >> sh0) & 1u) + ((r1[bidx] >> sh1) & 1u);
                                dr[x] = static_cast<uint8_t>((s * 255u + 2u) >> 2u);
                            }
                        }
                    }
                }
            }
            if (wrote_any) {
                auto& dt = dst_bd.tiles[static_cast<size_t>(dy) * dst_tx + dx];
                dt.has_data = 1u;
                dt.raw_len  = dst_raw_len;
                if (!encode_tile_zlib_blob(dst_raw.data(), dst_raw.size(), dt.compressed_blob, err)) {
                    return false;
                }
            }
        }
    }
    return true;
}

struct ClipMipLevelPlan {
    double               scale   = 100.0;
    uint32_t             off_w   = 256u;
    uint32_t             off_h   = 256u;
    uint32_t             tiles_x = 1u;
    uint32_t             tiles_y = 1u;
    std::string          ext_id;
    std::vector<uint8_t> chunk_pay;
    std::vector<uint8_t> attr_blob;
};

inline bool build_mip_pyramid_plans(
    const ClipBlockData& l0_bd,
    uint32_t l0_w, uint32_t l0_h,
    uint32_t l0_tx, uint32_t l0_ty,
    uint32_t tw, uint32_t th, uint32_t raw_len,
    const std::string& uuid_hex,
    const std::vector<uint8_t>* tpl_attr,
    std::unordered_map<std::string, uint64_t>& existing_ext_ids,
    std::vector<ClipMipLevelPlan>& out_levels,
    std::string& err,
    uint32_t is_1bit_mono = 0u
) {
    out_levels.clear();
    if (l0_tx <= 1u && l0_ty <= 1u) return true;
    const ClipBlockData* cur_bd = &l0_bd;
    ClipBlockData prev_storage;
    uint32_t cur_w = l0_w, cur_h = l0_h, cur_tx = l0_tx, cur_ty = l0_ty;
    uint32_t cur_raw_len = raw_len;
    const uint32_t mono_plane = ((tw + 7u) / 8u) * th;
    bool cur_is_1bit = (is_1bit_mono != 0u) && (mono_plane > 0u) && (mono_plane != tw * th) &&
                       (raw_len == mono_plane || raw_len == mono_plane * 2u);
    double cur_scale = 100.0;
    for (uint32_t lv = 1u; lv <= 6u; ++lv) {
        if (cur_tx == 1u && cur_ty == 1u && cur_w <= 128u && cur_h <= 128u) break;
        ClipBlockData next_bd;
        uint32_t nw = 0u, nh = 0u, ntx = 0u, nty = 0u;
        uint32_t next_raw_len = cur_raw_len;
        if (cur_is_1bit) {
            // Stock CSP stores L1..L6 lower mips of 1-bit monochrome layers as 8-bit grayscale (is_1bit_mono=0).
            if (!downsample_clip_block_data_2x_from_1bit(*cur_bd, cur_w, cur_h, cur_tx, cur_ty, tw, th, cur_raw_len,
                                                         next_bd, nw, nh, ntx, nty, next_raw_len, err)) {
                return false;
            }
            cur_is_1bit = false;
        } else {
            if (!downsample_clip_block_data_2x(*cur_bd, cur_w, cur_h, cur_tx, cur_ty, tw, th, cur_raw_len,
                                               next_bd, nw, nh, ntx, nty, err)) {
                return false;
            }
        }
        cur_scale *= 0.5;
        ClipMipLevelPlan mp{};
        mp.scale   = cur_scale;
        mp.off_w   = nw;
        mp.off_h   = nh;
        mp.tiles_x = ntx;
        mp.tiles_y = nty;
        const uint32_t base_salt = 0x2000u + lv * 0x400u;
        for (uint32_t s = 0u; s < 0x3FFu; ++s) {
            std::string cand = make_deterministic_clip_external_id(uuid_hex, false, base_salt + s);
            if (existing_ext_ids.find(cand) == existing_ext_ids.end()) {
                mp.ext_id = std::move(cand);
                existing_ext_ids[mp.ext_id] = 1u;
                break;
            }
        }
        if (mp.ext_id.size() != 40u) {
            err = "Exhausted ExternalID salts for synthesized mipmap level";
            return false;
        }
        const auto blk = compute_clip_block_sizes(next_bd);
        serialize_offscreen_block_data(next_bd, mp.chunk_pay);
        const std::vector<uint8_t>* mip_tpl = (is_1bit_mono != 0u) ? nullptr : tpl_attr;
        mp.attr_blob = build_clip_offscreen_attribute(nw, nh, ntx, nty, blk, mip_tpl, next_raw_len, tw, th, 0u);
        out_levels.push_back(std::move(mp));
        prev_storage = std::move(next_bd);
        cur_bd = &prev_storage;
        cur_w = nw; cur_h = nh; cur_tx = ntx; cur_ty = nty;
        cur_raw_len = next_raw_len;
    }
    return true;
}

// ============================================================================
// Full .clip Container Verification (Header + CHNKHead + CHNKExta Adler-32 + SQLite)
// ============================================================================
inline bool verify_clip_file(const std::wstring& clip_path, std::string& err, bool check_sqlite = true, bool check_dup_ids = true) {
    std::vector<uint8_t> buf;
    if (!read_file_bytes(clip_path, buf)) {
        err = "Failed to read .clip file";
        return false;
    }
    if (buf.size() < 24u + 56u + 16u) {
        err = ".clip file too small";
        return false;
    }
    if (std::memcmp(buf.data(), "CSFCHUNK", 8) != 0) {
        err = "Invalid CSFCHUNK magic";
        return false;
    }
    const uint64_t hdr_total = clip_be::read64(buf.data() + 8);
    const uint64_t first_off = clip_be::read64(buf.data() + 16);
    if (hdr_total != buf.size() || first_off != 24u) {
        err = "CSFCHUNK total_file_size or first_chunk_offset mismatch";
        return false;
    }
    if (std::memcmp(buf.data() + 24, "CHNKHead", 8) != 0) {
        err = "Missing CHNKHead at 0x18";
        return false;
    }
    const uint64_t head_body = clip_be::read64(buf.data() + 32);
    if (head_body < 40u || 24u + 16u + head_body > buf.size()) {
        err = "Invalid CHNKHead body size";
        return false;
    }
    const uint64_t sqli_off = clip_be::read64(buf.data() + 48); // file offset 0x30
    if (sqli_off + 16u > buf.size() || std::memcmp(buf.data() + sqli_off, "CHNKSQLi", 8) != 0) {
        err = "CHNKHead chnk_sqli_offset does not point to CHNKSQLi";
        return false;
    }

    const auto& zapi = ZlibApi::get();
    struct ExtaVerifyInfo {
        uint32_t              tile_count  = 0u;
        uint32_t              tw          = 0u;
        uint32_t              th          = 0u;
        uint32_t              raw_len     = 0u;
        bool                  uniform_raw = false;
        std::vector<uint32_t> blk_sizes;
    };
    std::unordered_map<std::string, uint64_t> exta_offsets;
    std::unordered_map<std::string, ExtaVerifyInfo> exta_verify;
    uint64_t pos = 24u;
    bool saw_sqli = false;
    bool saw_foot = false;
    uint64_t sqli_data_off = 0, sqli_data_len = 0;

    while (pos + 16u <= buf.size()) {
        const char* tag = reinterpret_cast<const char*>(buf.data() + pos);
        const uint64_t body_len = clip_be::read64(buf.data() + pos + 8);
        if (pos + 16u + body_len > buf.size()) {
            err = "Chunk extends past EOF";
            return false;
        }
        if (std::memcmp(tag, "CHNKExta", 8) == 0) {
            if (body_len < 56u) { err = "CHNKExta body too short"; return false; }
            const uint64_t id_len = clip_be::read64(buf.data() + pos + 16);
            if (id_len != 40u) { err = "CHNKExta ExternalID length != 40"; return false; }
            std::string ext_id(reinterpret_cast<const char*>(buf.data() + pos + 24), 40u);
            const uint64_t pay_len = clip_be::read64(buf.data() + pos + 64);
            if (pay_len + 56u != body_len) { err = "CHNKExta payload_len mismatch"; return false; }
            exta_offsets[ext_id] = pos;

            // If this CHNKExta is an Offscreen.BlockData payload, verify every BlockCheckSum!
            const uint8_t* pay = buf.data() + pos + 72;
            size_t dummy_m = 0;
            if (pay_len >= 46u && clip_be::match_utf16be_str(pay + 4, static_cast<size_t>(pay_len - 4), "BlockDataBeginChunk", dummy_m)) {
                ClipBlockData bd;
                if (!parse_offscreen_block_data(pay, static_cast<size_t>(pay_len), bd, err)) {
                    return false;
                }
                if (bd.block_checksum.size() == bd.tiles.size()) {
                    for (size_t i = 0; i < bd.tiles.size(); ++i) {
                        const uint32_t expect = (bd.tiles[i].has_data != 0 && !bd.tiles[i].compressed_blob.empty())
                            ? zapi.calc_adler32(bd.tiles[i].compressed_blob.data(), bd.tiles[i].compressed_blob.size())
                            : 0u;
                        if (bd.block_checksum[i] != expect) {
                            err = "BlockCheckSum Adler-32 mismatch in CHNKExta " + ext_id;
                            return false;
                        }
                    }
                }
                ExtaVerifyInfo ev{};
                ev.tile_count = static_cast<uint32_t>(bd.tiles.size());
                infer_block_data_tile_format(bd, ev.tw, ev.th, ev.raw_len, ev.uniform_raw);
                ev.blk_sizes = compute_clip_block_sizes(bd);
                exta_verify[ext_id] = std::move(ev);
            }
        } else if (std::memcmp(tag, "CHNKSQLi", 8) == 0) {
            if (pos != sqli_off) { err = "CHNKSQLi offset mismatch with CHNKHead"; return false; }
            saw_sqli = true;
            sqli_data_off = pos + 16u;
            sqli_data_len = body_len;
        } else if (std::memcmp(tag, "CHNKFoot", 8) == 0) {
            if (body_len != 0) { err = "CHNKFoot non-zero body"; return false; }
            saw_foot = true;
            pos += 16u;
            break;
        }
        pos += 16u + body_len;
    }

    if (!saw_sqli || !saw_foot || pos != buf.size()) {
        err = "Missing CHNKSQLi/CHNKFoot or trailing bytes after CHNKFoot";
        return false;
    }

    if (check_sqlite && sqli_data_len >= 100u) {
        const auto& sq = WinSqlite3Api::get();
        if (sq.ready()) {
            const std::wstring tmp_db = clip_path + L".vfy.sqlite";
            if (!write_file_bytes(tmp_db, buf.data() + sqli_data_off, static_cast<size_t>(sqli_data_len))) {
                err = "Failed to extract temp SQLite for verification";
                return false;
            }
            void* db = nullptr;
            const std::string tmp_u8 = wide_to_utf8(tmp_db);
            bool ok = false;
            if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db) {
                ok = true;
                // 1. PRAGMA quick_check
                void* st = nullptr;
                if (sq.prepare_v2(db, "PRAGMA quick_check;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    if (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* txt = sq.column_text(st, 0);
                        if (!txt || std::strcmp(reinterpret_cast<const char*>(txt), "ok") != 0) {
                            err = "CHNKSQLi PRAGMA quick_check failed";
                            ok = false;
                        }
                    }
                    sq.finalize(st);
                }
                // 2. Verify every ExternalChunk.Offset matches actual CHNKExta chunk offset!
                if (ok && sq.prepare_v2(db, "SELECT CAST(ExternalID AS TEXT), Offset FROM ExternalChunk;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* idp = sq.column_text(st, 0);
                        const int64_t off = sq.column_int64(st, 1);
                        if (idp) {
                            std::string eid(reinterpret_cast<const char*>(idp));
                            auto it = exta_offsets.find(eid);
                            if (it == exta_offsets.end() || static_cast<int64_t>(it->second) != off) {
                                err = "ExternalChunk.Offset mismatch for " + eid;
                                ok = false;
                                break;
                            }
                        }
                    }
                    sq.finalize(st);
                }
                // 3. Verify Offscreen.Attribute Parameter/expected_tile_bytes/BlockSize match CHNKExta BlockData
                if (ok) {
                    bool has_attr = false, has_bd = false;
                    void* ti = nullptr;
                    if (sq.prepare_v2(db, "PRAGMA table_info(Offscreen);", -1, &ti, nullptr) == WinSqlite3Api::kOk && ti) {
                        while (sq.step(ti) == WinSqlite3Api::kRow) {
                            const auto* cn = sq.column_text(ti, 1);
                            if (!cn) continue;
                            if (std::strcmp(reinterpret_cast<const char*>(cn), "Attribute") == 0) has_attr = true;
                            if (std::strcmp(reinterpret_cast<const char*>(cn), "BlockData") == 0) has_bd = true;
                        }
                        sq.finalize(ti);
                    }
                    if (has_attr && has_bd &&
                        sq.prepare_v2(db, "SELECT CAST(BlockData AS TEXT), Attribute FROM Offscreen WHERE length(Attribute) >= 160;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                        while (sq.step(st) == WinSqlite3Api::kRow) {
                            const auto* idp = sq.column_text(st, 0);
                            const auto* ab  = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 1));
                            const int   an  = sq.column_bytes(st, 1);
                            if (!idp || !ab || an < 160) continue;
                            std::string eid(reinterpret_cast<const char*>(idp));
                            auto vit = exta_verify.find(eid);
                            if (vit == exta_verify.end()) continue;
                            const auto& info = vit->second;
                            ClipOffscreenAttrInfo attr{};
                            if (!parse_clip_offscreen_attribute(ab, static_cast<size_t>(an), attr) || !attr.valid) {
                                err = "Invalid Offscreen.Attribute for " + eid;
                                ok = false;
                                break;
                            }
                            if (static_cast<uint64_t>(attr.tiles_x) * attr.tiles_y != info.tile_count) {
                                err = "Offscreen.Attribute tile grid mismatch for " + eid;
                                ok = false;
                                break;
                            }
                            if (!info.uniform_raw || info.raw_len == 0u || attr.expected_tile_bytes != info.raw_len) {
                                err = "Offscreen.Attribute tile byte size mismatch for " + eid;
                                ok = false;
                                break;
                            }
                            if (attr.block_sizes != info.blk_sizes) {
                                err = "Offscreen.Attribute BlockSize mismatch for " + eid;
                                ok = false;
                                break;
                            }
                        }
                        sq.finalize(st);
                    }
                }
                // 4. Verify dynamic PropBag FK/ruler columns have no invalid non-positive values,
                //    no dangling SpecialRulerManager FK, and ElemScheme.MaxIndex >= MAX(MainId).
                if (ok) {
                    std::unordered_set<std::string> v_tables;
                    void* ts = nullptr;
                    if (sq.prepare_v2(db, "SELECT name FROM sqlite_master WHERE type='table';", -1, &ts, nullptr) == WinSqlite3Api::kOk && ts) {
                        while (sq.step(ts) == WinSqlite3Api::kRow) {
                            if (const auto* nm = sq.column_text(ts, 0)) v_tables.emplace(reinterpret_cast<const char*>(nm));
                        }
                        sq.finalize(ts);
                    }
                    auto v_get_cols = [&](const char* tbl) -> std::unordered_set<std::string> {
                        std::unordered_set<std::string> cols;
                        if (v_tables.find(tbl) == v_tables.end()) return cols;
                        std::string q = std::string("PRAGMA table_info(") + tbl + ");";
                        void* ti = nullptr;
                        if (sq.prepare_v2(db, q.c_str(), -1, &ti, nullptr) == WinSqlite3Api::kOk && ti) {
                            while (sq.step(ti) == WinSqlite3Api::kRow) {
                                if (const auto* cn = sq.column_text(ti, 1)) cols.emplace(reinterpret_cast<const char*>(cn));
                            }
                            sq.finalize(ti);
                        }
                        return cols;
                    };
                    auto v_query_i64 = [&](const std::string& q, int64_t& out_v) -> bool {
                        out_v = 0;
                        void* qs = nullptr;
                        if (sq.prepare_v2(db, q.c_str(), -1, &qs, nullptr) != WinSqlite3Api::kOk || !qs) return false;
                        const bool got = (sq.step(qs) == WinSqlite3Api::kRow);
                        if (got) out_v = sq.column_int64(qs, 0);
                        sq.finalize(qs);
                        return got;
                    };
                    const auto v_layer_cols = v_get_cols("Layer");
                    if (!v_layer_cols.empty()) {
                        for (const char* col : kNullableDynamicLayerFkCols) {
                            if (v_layer_cols.find(col) == v_layer_cols.end()) continue;
                            int64_t bad_cnt = 0;
                            std::string q = std::string("SELECT COUNT(*) FROM Layer WHERE ") + col + " IS NOT NULL AND " + col + " <= 0;";
                            if (v_query_i64(q, bad_cnt) && bad_cnt > 0) {
                                err = std::string("Layer has invalid non-positive dynamic FK/ruler column: ") + col;
                                ok = false;
                                break;
                            }
                        }
                    }
                    if (ok && v_layer_cols.find("SpecialRulerManager") != v_layer_cols.end()) {
                        const auto v_srm_cols = v_get_cols("SpecialRulerManager");
                        if (v_srm_cols.find("MainId") != v_srm_cols.end()) {
                            int64_t dang_cnt = 0;
                            if (v_query_i64("SELECT COUNT(*) FROM Layer WHERE SpecialRulerManager IS NOT NULL AND SpecialRulerManager NOT IN (SELECT MainId FROM SpecialRulerManager);", dang_cnt) && dang_cnt > 0) {
                                err = "Layer has dangling SpecialRulerManager FK";
                                ok = false;
                            }
                        }
                    }
                    if (ok && check_dup_ids) {
                        for (const char* tbl : { "Layer", "Mipmap", "MipmapInfo", "Offscreen", "LayerThumbnail" }) {
                            const auto tcols = v_get_cols(tbl);
                            if (tcols.find("MainId") == tcols.end()) continue;
                            int64_t dup_cnt = 0;
                            const std::string dq = std::string("SELECT COUNT(*) FROM (SELECT MainId FROM ") + tbl +
                                " WHERE MainId IS NOT NULL GROUP BY MainId HAVING COUNT(*) > 1);";
                            if (v_query_i64(dq, dup_cnt) && dup_cnt > 0) {
                                err = std::string("Duplicate MainId in ") + tbl;
                                ok = false;
                                break;
                            }
                        }
                    }
                    if (ok) {
                        const auto v_es_cols = v_get_cols("ElemScheme");
                        if (v_es_cols.find("TableName") != v_es_cols.end() && v_es_cols.find("MaxIndex") != v_es_cols.end()) {
                            for (const char* tbl : { "Layer", "Mipmap", "MipmapInfo", "Offscreen", "LayerThumbnail" }) {
                                const auto tcols = v_get_cols(tbl);
                                if (tcols.find("MainId") == tcols.end()) continue;
                                int64_t mx = 0, es = 0;
                                if (!v_query_i64(std::string("SELECT COALESCE(MAX(MainId), 0) FROM ") + tbl + ";", mx) || mx <= 0) continue;
                                std::string eq = std::string("SELECT COALESCE(MaxIndex, 0) FROM ElemScheme WHERE TableName = '") + tbl + "';";
                                if (v_query_i64(eq, es) && es < mx) {
                                    err = std::string("ElemScheme.MaxIndex behind MAX(MainId) for ") + tbl;
                                    ok = false;
                                    break;
                                }
                            }
                        }
                    }
                }
                sq.close_v2(db);
            } else {
                err = "Failed to open extracted CHNKSQLi with winsqlite3";
            }
            DeleteFileW(tmp_db.c_str());
            if (!ok) return false;
        }
    }
    return true;
}

// ============================================================================
// Bottom-Up Duplicate MainId Self-Repair (runs on extracted tmp_sq BEFORE Pre-Scans)
// Repairs legacy pre-ElemScheme-sync .clip checkpoints where CSP allocated colliding
// MainIds across Offscreen / LayerThumbnail / MipmapInfo / Mipmap / Layer.
// Zero writes on clean .clip files (read-only fast probe).
// ============================================================================
inline bool repair_duplicate_main_ids_in_db(
    const std::wstring& tmp_sq,
    const WinSqlite3Api& sq,
    const std::unordered_map<std::string, size_t>& chunk_by_ext_id,
    uint32_t* out_repaired
) {
    const std::string tmp_u8 = wide_to_utf8(tmp_sq);
    static constexpr const char* kFiveTables[5] = {
        "Offscreen", "LayerThumbnail", "MipmapInfo", "Mipmap", "Layer"
    };

    // Fast read-only probe: exit with zero writes if no table has duplicate MainIds.
    bool any_dup = false;
    {
        void* db_ro = nullptr;
        if (sq.open_v2(tmp_u8.c_str(), &db_ro, WinSqlite3Api::kOpenRO, nullptr) != WinSqlite3Api::kOk || !db_ro) {
            return true;
        }
        auto has_col_ro = [&](const char* tbl, const char* col) -> bool {
            void* st = nullptr;
            bool found = false;
            const std::string q = std::string("PRAGMA table_info(") + tbl + ");";
            if (sq.prepare_v2(db_ro, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    if (const auto* nm = sq.column_text(st, 1)) {
                        if (std::strcmp(reinterpret_cast<const char*>(nm), col) == 0) { found = true; break; }
                    }
                }
                sq.finalize(st);
            }
            return found;
        };
        for (const char* tbl : kFiveTables) {
            if (!has_col_ro(tbl, "MainId")) continue;
            void* st = nullptr;
            const std::string q = std::string("SELECT 1 FROM ") + tbl +
                " WHERE MainId IS NOT NULL GROUP BY MainId HAVING COUNT(*) > 1 LIMIT 1;";
            if (sq.prepare_v2(db_ro, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                if (sq.step(st) == WinSqlite3Api::kRow) any_dup = true;
                sq.finalize(st);
            }
            if (any_dup) break;
        }
        sq.close_v2(db_ro);
    }
    if (!any_dup) return true;

    void* db = nullptr;
    if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRW, nullptr) != WinSqlite3Api::kOk || !db) {
        return false;
    }
    sq.exec(db, "PRAGMA journal_mode=DELETE; BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
    bool sql_ok = true;
    uint32_t repaired = 0u;

    auto get_cols = [&](const char* tbl) -> std::vector<std::string> {
        std::vector<std::string> cols;
        void* st = nullptr;
        const std::string q = std::string("PRAGMA table_info(") + tbl + ");";
        if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            while (sq.step(st) == WinSqlite3Api::kRow) {
                if (const auto* nm = sq.column_text(st, 1)) cols.emplace_back(reinterpret_cast<const char*>(nm));
            }
            sq.finalize(st);
        }
        return cols;
    };
    auto has_c = [](const std::vector<std::string>& cols, const char* name) -> bool {
        for (const auto& c : cols) if (c == name) return true;
        return false;
    };

    const auto off_cols = get_cols("Offscreen");
    const auto th_cols  = get_cols("LayerThumbnail");
    const auto mi_cols  = get_cols("MipmapInfo");
    const auto mm_cols  = get_cols("Mipmap");
    const auto lay_cols = get_cols("Layer");
    const auto es_cols  = get_cols("ElemScheme");

    // Global monotonic next_main_id above all 5 tables + ElemScheme.MaxIndex
    int64_t next_id = 1;
    auto bump_tbl = [&](const char* tbl, const std::vector<std::string>& cols) {
        if (!has_c(cols, "MainId")) return;
        void* st = nullptr;
        const std::string q = std::string("SELECT COALESCE(MAX(MainId), 0) FROM ") + tbl + ";";
        if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            if (sq.step(st) == WinSqlite3Api::kRow) {
                const int64_t mx = sq.column_int64(st, 0);
                if (mx + 1 > next_id) next_id = mx + 1;
            }
            sq.finalize(st);
        }
    };
    bump_tbl("Layer", lay_cols);
    bump_tbl("Mipmap", mm_cols);
    bump_tbl("MipmapInfo", mi_cols);
    bump_tbl("Offscreen", off_cols);
    bump_tbl("LayerThumbnail", th_cols);
    if (has_c(es_cols, "TableName") && has_c(es_cols, "MaxIndex")) {
        void* st = nullptr;
        if (sq.prepare_v2(db, "SELECT COALESCE(MAX(MaxIndex), 0) FROM ElemScheme WHERE TableName IN ('Layer','Mipmap','MipmapInfo','Offscreen','LayerThumbnail');", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            if (sq.step(st) == WinSqlite3Api::kRow) {
                const int64_t mx = sq.column_int64(st, 0);
                if (mx + 1 > next_id) next_id = mx + 1;
            }
            sq.finalize(st);
        }
    }

    auto list_dup_mids = [&](const char* tbl) -> std::vector<int64_t> {
        std::vector<int64_t> mids;
        void* st = nullptr;
        const std::string q = std::string("SELECT MainId FROM ") + tbl +
            " WHERE MainId IS NOT NULL GROUP BY MainId HAVING COUNT(*) > 1 ORDER BY MainId ASC;";
        if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            while (sq.step(st) == WinSqlite3Api::kRow) mids.push_back(sq.column_int64(st, 0));
            sq.finalize(st);
        }
        return mids;
    };

    auto exec_update_id_by_rowid = [&](const char* tbl, const char* col, int64_t new_val, int64_t rowid_val) -> bool {
        const std::string uq = std::string("UPDATE ") + tbl + " SET " + col + " = " + std::to_string(new_val) +
            " WHERE rowid = " + std::to_string(rowid_val) + ";";
        return sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) == WinSqlite3Api::kOk;
    };

    auto mark_thumb_need_refresh = [&](int64_t th_rowid) {
        std::string sets;
        for (const auto& c : th_cols) {
            if (c.find("NeedRefresh") != std::string::npos) {
                if (!sets.empty()) sets += ",";
                sets += c; sets += "=5";
            }
        }
        if (!sets.empty()) {
            const std::string uq = "UPDATE LayerThumbnail SET " + sets + " WHERE rowid = " + std::to_string(th_rowid) + ";";
            sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
        }
    };

    // Build set of mask MipmapInfo rowids (for same-LayerId render vs mask Offscreen disambiguation)
    std::unordered_set<int64_t> mask_mi_rowids;
    const char* msk_mm_col = has_c(lay_cols, "LayerLayerMaskMipmap") ? "LayerLayerMaskMipmap"
                           : (has_c(lay_cols, "LayerMaskMipmap") ? "LayerMaskMipmap" : nullptr);
    if (msk_mm_col && has_c(mm_cols, "MainId") && has_c(mm_cols, "BaseMipmapInfo") &&
        has_c(mi_cols, "MainId") && has_c(mi_cols, "NextIndex")) {
        std::vector<std::pair<int64_t, int64_t>> start_mis; // (mi_mid, layer_id)
        {
            const bool mm_has_lid = has_c(mm_cols, "LayerId") && has_c(lay_cols, "MainId");
            std::string q = std::string("SELECT m.BaseMipmapInfo, ") +
                (has_c(lay_cols, "MainId") ? "COALESCE(l.MainId, 0)" : "0") +
                " FROM Layer l JOIN Mipmap m ON m.MainId = l." + msk_mm_col +
                (mm_has_lid ? " AND (m.LayerId IS NULL OR m.LayerId = 0 OR m.LayerId = l.MainId)" : "") +
                " WHERE COALESCE(l." + msk_mm_col + ", 0) > 0;";
            void* st = nullptr;
            if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    start_mis.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1) });
                }
                sq.finalize(st);
            }
        }
        const bool mi_has_lid = has_c(mi_cols, "LayerId");
        for (const auto& sm : start_mis) {
            int64_t cur = sm.first;
            for (int guard = 0; guard < 16 && cur > 0; ++guard) {
                std::string q = std::string("SELECT rowid, COALESCE(NextIndex, 0) FROM MipmapInfo WHERE MainId = ") +
                    std::to_string(cur) +
                    (mi_has_lid && sm.second > 0 ? (" AND (LayerId IS NULL OR LayerId = 0 OR LayerId = " + std::to_string(sm.second) + ")") : "") +
                    " ORDER BY rowid ASC LIMIT 1;";
                void* st = nullptr;
                int64_t nxt = 0;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    if (sq.step(st) == WinSqlite3Api::kRow) {
                        mask_mi_rowids.insert(sq.column_int64(st, 0));
                        nxt = sq.column_int64(st, 1);
                    }
                    sq.finalize(st);
                }
                if (nxt <= 0 || nxt == cur) break;
                cur = nxt;
            }
        }
    }

    // ---- Stage 1: Offscreen ----
    if (sql_ok && has_c(off_cols, "MainId")) {
        const bool off_has_lid  = has_c(off_cols, "LayerId");
        const bool off_has_attr = has_c(off_cols, "Attribute");
        const bool off_has_bd   = has_c(off_cols, "BlockData");
        const bool mi_has_off   = has_c(mi_cols, "Offscreen");
        const bool mi_has_lid   = has_c(mi_cols, "LayerId");
        const bool mi_has_sc    = has_c(mi_cols, "ThisScale");
        const bool th_has_off   = has_c(th_cols, "ThumbnailOffscreen");
        const bool th_has_lid   = has_c(th_cols, "LayerId");

        for (int64_t old_mid : list_dup_mids("Offscreen")) {
            if (!sql_ok) break;
            struct OffCand {
                int64_t  rowid    = 0;
                int64_t  layer_id = 0;
                int64_t  final_mid = 0;
                uint32_t off_w    = 0u;
                uint32_t off_h    = 0u;
                uint32_t tx       = 0u;
                uint32_t ty       = 0u;
                uint32_t bpp      = 0u;
                bool     exta_ok  = false;
                bool     assigned = false;
            };
            std::vector<OffCand> cands;
            {
                std::string q = std::string("SELECT rowid, ") +
                    (off_has_lid ? "COALESCE(LayerId, 0)" : "0") + ", " +
                    (off_has_attr ? "Attribute" : "NULL") + ", " +
                    (off_has_bd ? "CAST(BlockData AS TEXT)" : "NULL") +
                    " FROM Offscreen WHERE MainId = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        OffCand oc{};
                        oc.rowid     = sq.column_int64(st, 0);
                        oc.layer_id  = sq.column_int64(st, 1);
                        oc.final_mid = old_mid;
                        if (const auto* ab = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 2))) {
                            const int an = sq.column_bytes(st, 2);
                            ClipOffscreenAttrInfo ai{};
                            if (an >= 160 && parse_clip_offscreen_attribute(ab, static_cast<size_t>(an), ai) && ai.valid) {
                                oc.off_w = ai.off_w; oc.off_h = ai.off_h;
                                oc.tx = ai.tiles_x; oc.ty = ai.tiles_y;
                                oc.bpp = ai.total_bpp;
                            }
                        }
                        if (const auto* bp = sq.column_text(st, 3)) {
                            oc.exta_ok = (chunk_by_ext_id.find(reinterpret_cast<const char*>(bp)) != chunk_by_ext_id.end());
                        }
                        cands.push_back(oc);
                    }
                    sq.finalize(st);
                }
            }
            if (cands.size() < 2u) continue;
            for (size_t k = 1u; k < cands.size(); ++k) {
                cands[k].final_mid = next_id++;
                if (!exec_update_id_by_rowid("Offscreen", "MainId", cands[k].final_mid, cands[k].rowid)) {
                    sql_ok = false; break;
                }
                ++repaired;
            }
            if (!sql_ok) break;

            struct MiRef { int64_t rowid = 0; int64_t layer_id = 0; double scale = 100.0; bool is_mask = false; };
            struct ThRef { int64_t rowid = 0; int64_t layer_id = 0; };
            std::vector<MiRef> mi_refs;
            std::vector<ThRef> th_refs;
            if (mi_has_off) {
                std::string q = std::string("SELECT rowid, ") +
                    (mi_has_lid ? "COALESCE(LayerId, 0)" : "0") + ", " +
                    (mi_has_sc ? "COALESCE(ThisScale, 100.0)" : "100.0") +
                    " FROM MipmapInfo WHERE Offscreen = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        MiRef r{};
                        r.rowid    = sq.column_int64(st, 0);
                        r.layer_id = sq.column_int64(st, 1);
                        if (mi_has_sc) {
                            if (const auto* stxt = sq.column_text(st, 2)) r.scale = std::atof(reinterpret_cast<const char*>(stxt));
                        }
                        r.is_mask = (mask_mi_rowids.find(r.rowid) != mask_mi_rowids.end());
                        mi_refs.push_back(r);
                    }
                    sq.finalize(st);
                }
            }
            if (th_has_off) {
                std::string q = std::string("SELECT rowid, ") +
                    (th_has_lid ? "COALESCE(LayerId, 0)" : "0") +
                    " FROM LayerThumbnail WHERE ThumbnailOffscreen = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        th_refs.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1) });
                    }
                    sq.finalize(st);
                }
            }

            if (off_has_lid) {
                // Partition candidate indices by LayerId
                std::unordered_map<int64_t, std::vector<size_t>> cands_by_lid;
                for (size_t i = 0u; i < cands.size(); ++i) cands_by_lid[cands[i].layer_id].push_back(i);

                // Sort MipmapInfo refs: non-mask first, highest scale first, then rowid ASC
                std::sort(mi_refs.begin(), mi_refs.end(), [](const MiRef& a, const MiRef& b) {
                    if (a.is_mask != b.is_mask) return !a.is_mask;
                    if (a.scale != b.scale) return a.scale > b.scale;
                    return a.rowid < b.rowid;
                });

                for (const auto& mr : mi_refs) {
                    if (!mi_has_lid) break;
                    auto it = cands_by_lid.find(mr.layer_id);
                    if (it == cands_by_lid.end() || it->second.empty()) continue;
                    size_t chosen = it->second[0];
                    if (it->second.size() > 1u) {
                        bool has_non_1bpp = false, has_1bpp = false, has_small_thumb = false;
                        for (size_t idx : it->second) {
                            if (cands[idx].bpp == 1u) has_1bpp = true;
                            else if (cands[idx].bpp > 1u) has_non_1bpp = true;
                            if (cands[idx].tx <= 1u && cands[idx].ty <= 1u && cands[idx].off_w <= 256u && cands[idx].off_h <= 256u) {
                                has_small_thumb = true;
                            }
                        }
                        int64_t best_score = INT64_MIN;
                        for (size_t idx : it->second) {
                            if (cands[idx].assigned) continue;
                            const auto& c = cands[idx];
                            int64_t sc = 0;
                            if (c.exta_ok) sc += 1000;
                            if (has_1bpp && has_non_1bpp) {
                                if (mr.is_mask && c.bpp == 1u) sc += 500;
                                else if (!mr.is_mask && c.bpp > 1u) sc += 500;
                            }
                            const bool is_multi = (c.tx > 1u || c.ty > 1u || c.off_w > 256u || c.off_h > 256u);
                            if (mr.scale >= 99.0 && has_small_thumb && is_multi) sc += 200;
                            sc += static_cast<int64_t>(std::min<uint64_t>(100u, (static_cast<uint64_t>(c.off_w) * c.off_h) / 65536u));
                            const int64_t dist = (mr.rowid > c.rowid) ? (mr.rowid - c.rowid) : (c.rowid - mr.rowid);
                            sc -= std::min<int64_t>(dist, 50);
                            if (sc > best_score) { best_score = sc; chosen = idx; }
                        }
                        cands[chosen].assigned = true;
                    }
                    if (cands[chosen].final_mid != old_mid) {
                        if (!exec_update_id_by_rowid("MipmapInfo", "Offscreen", cands[chosen].final_mid, mr.rowid)) {
                            sql_ok = false; break;
                        }
                    }
                }
                if (!sql_ok) break;

                for (const auto& tr : th_refs) {
                    if (!th_has_lid) break;
                    auto it = cands_by_lid.find(tr.layer_id);
                    if (it == cands_by_lid.end() || it->second.empty()) continue;
                    size_t chosen = it->second[0];
                    const bool same_lid_collision = (it->second.size() > 1u);
                    if (same_lid_collision) {
                        int64_t best_score = INT64_MIN;
                        for (size_t idx : it->second) {
                            const auto& c = cands[idx];
                            int64_t sc = c.assigned ? -2000 : 0;
                            if (c.exta_ok) sc += 1000;
                            if (c.tx <= 1u && c.ty <= 1u && c.off_w <= 256u && c.off_h <= 256u) sc += 400;
                            const int64_t dist = (tr.rowid > c.rowid) ? (tr.rowid - c.rowid) : (c.rowid - tr.rowid);
                            sc -= std::min<int64_t>(dist, 50);
                            if (sc > best_score) { best_score = sc; chosen = idx; }
                        }
                        cands[chosen].assigned = true;
                    }
                    if (cands[chosen].final_mid != old_mid) {
                        if (!exec_update_id_by_rowid("LayerThumbnail", "ThumbnailOffscreen", cands[chosen].final_mid, tr.rowid)) {
                            sql_ok = false; break;
                        }
                    }
                    if (same_lid_collision) {
                        mark_thumb_need_refresh(tr.rowid);
                    }
                }
            }
        }
    }

    // ---- Stage 2: LayerThumbnail ----
    if (sql_ok && has_c(th_cols, "MainId")) {
        const bool th_has_lid   = has_c(th_cols, "LayerId");
        const bool th_has_ct    = has_c(th_cols, "ThumbnailColorTypeIndex");
        const bool lay_has_mid  = has_c(lay_cols, "MainId");
        const bool lay_has_rth  = has_c(lay_cols, "LayerRenderThumbnail");
        const bool lay_has_mth  = has_c(lay_cols, "LayerLayerMaskThumbnail");

        for (int64_t old_mid : list_dup_mids("LayerThumbnail")) {
            if (!sql_ok) break;
            struct ThCand { int64_t rowid = 0; int64_t layer_id = 0; int64_t final_mid = 0; int ctype = 0; };
            std::vector<ThCand> cands;
            {
                std::string q = std::string("SELECT rowid, ") +
                    (th_has_lid ? "COALESCE(LayerId, 0)" : "0") + ", " +
                    (th_has_ct ? "COALESCE(ThumbnailColorTypeIndex, 0)" : "0") +
                    " FROM LayerThumbnail WHERE MainId = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        cands.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1), old_mid, sq.column_int(st, 2) });
                    }
                    sq.finalize(st);
                }
            }
            if (cands.size() < 2u) continue;
            for (size_t k = 1u; k < cands.size(); ++k) {
                cands[k].final_mid = next_id++;
                if (!exec_update_id_by_rowid("LayerThumbnail", "MainId", cands[k].final_mid, cands[k].rowid)) {
                    sql_ok = false; break;
                }
                ++repaired;
            }
            if (sql_ok && th_has_lid && lay_has_mid && (lay_has_rth || lay_has_mth)) {
                std::unordered_map<int64_t, std::vector<size_t>> by_lid;
                for (size_t i = 0u; i < cands.size(); ++i) by_lid[cands[i].layer_id].push_back(i);
                for (const auto& kv : by_lid) {
                    const int64_t lid = kv.first;
                    if (lid <= 0) continue;
                    std::string q = std::string("SELECT rowid, ") +
                        (lay_has_rth ? "COALESCE(LayerRenderThumbnail, 0)" : "0") + ", " +
                        (lay_has_mth ? "COALESCE(LayerLayerMaskThumbnail, 0)" : "0") +
                        " FROM Layer WHERE MainId = " + std::to_string(lid) + " ORDER BY rowid ASC;";
                    struct LayTh { int64_t rowid; int64_t rth; int64_t mth; };
                    std::vector<LayTh> lrows;
                    void* st = nullptr;
                    if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                        while (sq.step(st) == WinSqlite3Api::kRow) {
                            lrows.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1), sq.column_int64(st, 2) });
                        }
                        sq.finalize(st);
                    }
                    for (const auto& lr : lrows) {
                        if (kv.second.size() == 1u) {
                            const int64_t fmid = cands[kv.second[0]].final_mid;
                            if (fmid != old_mid) {
                                if (lay_has_rth && lr.rth == old_mid && !exec_update_id_by_rowid("Layer", "LayerRenderThumbnail", fmid, lr.rowid)) { sql_ok = false; break; }
                                if (lay_has_mth && lr.mth == old_mid && !exec_update_id_by_rowid("Layer", "LayerLayerMaskThumbnail", fmid, lr.rowid)) { sql_ok = false; break; }
                            }
                        } else if (kv.second.size() >= 2u) {
                            size_t r_idx = kv.second[0], m_idx = kv.second[1];
                            if (cands[kv.second[0]].ctype == 1 && cands[kv.second[1]].ctype != 1) {
                                m_idx = kv.second[0]; r_idx = kv.second[1];
                            }
                            if (lay_has_rth && lr.rth == old_mid && cands[r_idx].final_mid != old_mid) {
                                if (!exec_update_id_by_rowid("Layer", "LayerRenderThumbnail", cands[r_idx].final_mid, lr.rowid)) { sql_ok = false; break; }
                            }
                            if (lay_has_mth && lr.mth == old_mid && cands[m_idx].final_mid != old_mid) {
                                if (!exec_update_id_by_rowid("Layer", "LayerLayerMaskThumbnail", cands[m_idx].final_mid, lr.rowid)) { sql_ok = false; break; }
                            }
                            for (size_t idx : kv.second) mark_thumb_need_refresh(cands[idx].rowid);
                        }
                    }
                    if (!sql_ok) break;
                }
            }
        }
    }

    // ---- Stage 3: MipmapInfo ----
    if (sql_ok && has_c(mi_cols, "MainId")) {
        const bool mi_has_lid = has_c(mi_cols, "LayerId");
        const bool mi_has_sc  = has_c(mi_cols, "ThisScale");
        const bool mi_has_nxt = has_c(mi_cols, "NextIndex");
        const bool mm_has_bmi = has_c(mm_cols, "BaseMipmapInfo");
        const bool mm_has_lid = has_c(mm_cols, "LayerId");

        const auto dup_mi_mids = list_dup_mids("MipmapInfo");
        struct MiCand { int64_t rowid = 0; int64_t layer_id = 0; double scale = 100.0; int64_t final_mid = 0; };
        struct MiGroup {
            int64_t old_mid = 0;
            std::vector<MiCand> cands;
            std::vector<std::pair<int64_t, int64_t>> mm_refs; // (mm.rowid, mm.LayerId)
            std::vector<std::tuple<int64_t, int64_t, double>> nxt_refs; // (mi.rowid, mi.LayerId, mi.ThisScale)
        };
        std::vector<MiGroup> groups;
        for (int64_t old_mid : dup_mi_mids) {
            MiGroup g{};
            g.old_mid = old_mid;
            {
                std::string q = std::string("SELECT rowid, ") +
                    (mi_has_lid ? "COALESCE(LayerId, 0)" : "0") + ", " +
                    (mi_has_sc ? "COALESCE(ThisScale, 100.0)" : "100.0") +
                    " FROM MipmapInfo WHERE MainId = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        double sc = 100.0;
                        if (mi_has_sc) { if (const auto* s = sq.column_text(st, 2)) sc = std::atof(reinterpret_cast<const char*>(s)); }
                        g.cands.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1), sc, old_mid });
                    }
                    sq.finalize(st);
                }
            }
            if (g.cands.size() < 2u) continue;
            if (mm_has_bmi) {
                std::string q = std::string("SELECT rowid, ") + (mm_has_lid ? "COALESCE(LayerId, 0)" : "0") +
                    " FROM Mipmap WHERE BaseMipmapInfo = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) g.mm_refs.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1) });
                    sq.finalize(st);
                }
            }
            if (mi_has_nxt) {
                std::string q = std::string("SELECT rowid, ") +
                    (mi_has_lid ? "COALESCE(LayerId, 0)" : "0") + ", " +
                    (mi_has_sc ? "COALESCE(ThisScale, 100.0)" : "100.0") +
                    " FROM MipmapInfo WHERE NextIndex = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        double sc = 100.0;
                        if (mi_has_sc) { if (const auto* s = sq.column_text(st, 2)) sc = std::atof(reinterpret_cast<const char*>(s)); }
                        g.nxt_refs.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1), sc });
                    }
                    sq.finalize(st);
                }
            }
            groups.push_back(std::move(g));
        }
        for (auto& g : groups) {
            if (!sql_ok) break;
            for (size_t k = 1u; k < g.cands.size(); ++k) {
                g.cands[k].final_mid = next_id++;
                if (!exec_update_id_by_rowid("MipmapInfo", "MainId", g.cands[k].final_mid, g.cands[k].rowid)) {
                    sql_ok = false; break;
                }
                ++repaired;
            }
            if (!sql_ok || !mi_has_lid) continue;
            std::unordered_map<int64_t, std::vector<size_t>> by_lid;
            for (size_t i = 0u; i < g.cands.size(); ++i) by_lid[g.cands[i].layer_id].push_back(i);
            for (const auto& mr : g.mm_refs) {
                auto it = by_lid.find(mr.second);
                if (it == by_lid.end() || it->second.empty()) continue;
                size_t best = it->second[0];
                for (size_t idx : it->second) {
                    if (g.cands[idx].scale > g.cands[best].scale) best = idx;
                }
                if (g.cands[best].final_mid != g.old_mid) {
                    if (!exec_update_id_by_rowid("Mipmap", "BaseMipmapInfo", g.cands[best].final_mid, mr.first)) {
                        sql_ok = false; break;
                    }
                }
            }
            if (!sql_ok) break;
            for (const auto& nr : g.nxt_refs) {
                const int64_t ref_rowid = std::get<0>(nr);
                const int64_t ref_lid   = std::get<1>(nr);
                const double  ref_sc    = std::get<2>(nr);
                auto it = by_lid.find(ref_lid);
                if (it == by_lid.end() || it->second.empty()) continue;
                size_t best = it->second[0];
                double best_err = 1e18;
                const double target_sc = ref_sc * 0.5;
                for (size_t idx : it->second) {
                    if (g.cands[idx].rowid == ref_rowid) continue;
                    const double diff = std::abs(g.cands[idx].scale - target_sc) + ((g.cands[idx].scale >= ref_sc) ? 1000.0 : 0.0);
                    if (diff < best_err) { best_err = diff; best = idx; }
                }
                if (g.cands[best].final_mid != g.old_mid) {
                    if (!exec_update_id_by_rowid("MipmapInfo", "NextIndex", g.cands[best].final_mid, ref_rowid)) {
                        sql_ok = false; break;
                    }
                }
            }
        }
    }

    // ---- Stage 4: Mipmap ----
    if (sql_ok && has_c(mm_cols, "MainId")) {
        const bool mm_has_lid = has_c(mm_cols, "LayerId");
        const bool mm_has_bmi = has_c(mm_cols, "BaseMipmapInfo");
        const bool lay_has_mid = has_c(lay_cols, "MainId");
        static constexpr const char* kLayMmCols[] = {
            "LayerRenderMipmap", "LayerLayerMaskMipmap", "LayerMaskMipmap",
            "ResizableOriginalMipmap", "ComicFrameLineMipmap",
            "TimeLineOriginalMipmap", "TimeLineOriginalMaskMipmap"
        };
        std::vector<const char*> present_lay_mm_cols;
        for (const char* cn : kLayMmCols) {
            if (has_c(lay_cols, cn)) present_lay_mm_cols.push_back(cn);
        }

        for (int64_t old_mid : list_dup_mids("Mipmap")) {
            if (!sql_ok) break;
            struct MmCand { int64_t rowid = 0; int64_t layer_id = 0; int64_t bmi = 0; int64_t final_mid = 0; uint32_t bpp = 0u; };
            std::vector<MmCand> cands;
            {
                std::string q = std::string("SELECT rowid, ") +
                    (mm_has_lid ? "COALESCE(LayerId, 0)" : "0") + ", " +
                    (mm_has_bmi ? "COALESCE(BaseMipmapInfo, 0)" : "0") +
                    " FROM Mipmap WHERE MainId = " + std::to_string(old_mid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        cands.push_back({ sq.column_int64(st, 0), sq.column_int64(st, 1), sq.column_int64(st, 2), old_mid, 0u });
                    }
                    sq.finalize(st);
                }
            }
            if (cands.size() < 2u) continue;
            for (size_t k = 1u; k < cands.size(); ++k) {
                cands[k].final_mid = next_id++;
                if (!exec_update_id_by_rowid("Mipmap", "MainId", cands[k].final_mid, cands[k].rowid)) {
                    sql_ok = false; break;
                }
                ++repaired;
            }
            if (sql_ok && mm_has_lid && lay_has_mid && !present_lay_mm_cols.empty()) {
                // Probe bpp for disambiguating same-LayerId render vs mask mipmap collisions
                if (has_c(mi_cols, "MainId") && has_c(mi_cols, "Offscreen") && has_c(off_cols, "MainId") && has_c(off_cols, "Attribute")) {
                    for (auto& c : cands) {
                        if (c.bmi <= 0) continue;
                        std::string bq = "SELECT o.Attribute FROM MipmapInfo mi JOIN Offscreen o ON o.MainId = mi.Offscreen WHERE mi.MainId = " +
                            std::to_string(c.bmi) + " LIMIT 1;";
                        void* bst = nullptr;
                        if (sq.prepare_v2(db, bq.c_str(), -1, &bst, nullptr) == WinSqlite3Api::kOk && bst) {
                            if (sq.step(bst) == WinSqlite3Api::kRow) {
                                if (const auto* ab = reinterpret_cast<const uint8_t*>(sq.column_blob(bst, 0))) {
                                    ClipOffscreenAttrInfo ai{};
                                    if (parse_clip_offscreen_attribute(ab, static_cast<size_t>(sq.column_bytes(bst, 0)), ai) && ai.valid) {
                                        c.bpp = ai.total_bpp;
                                    }
                                }
                            }
                            sq.finalize(bst);
                        }
                    }
                }
                std::unordered_map<int64_t, std::vector<size_t>> by_lid;
                for (size_t i = 0u; i < cands.size(); ++i) by_lid[cands[i].layer_id].push_back(i);
                for (const auto& kv : by_lid) {
                    if (kv.first <= 0) continue;
                    for (const char* cn : present_lay_mm_cols) {
                        const bool is_mask_col = (std::strcmp(cn, "LayerLayerMaskMipmap") == 0 || std::strcmp(cn, "LayerMaskMipmap") == 0);
                        size_t chosen = kv.second[0];
                        if (kv.second.size() > 1u) {
                            for (size_t idx : kv.second) {
                                if (is_mask_col && cands[idx].bpp == 1u) { chosen = idx; break; }
                                if (!is_mask_col && cands[idx].bpp > 1u) { chosen = idx; break; }
                            }
                        }
                        if (cands[chosen].final_mid == old_mid) continue;
                        std::string q = std::string("SELECT rowid FROM Layer WHERE MainId = ") + std::to_string(kv.first) +
                            " AND " + cn + " = " + std::to_string(old_mid) + ";";
                        std::vector<int64_t> lrowids;
                        void* st = nullptr;
                        if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                            while (sq.step(st) == WinSqlite3Api::kRow) lrowids.push_back(sq.column_int64(st, 0));
                            sq.finalize(st);
                        }
                        for (int64_t lr : lrowids) {
                            if (!exec_update_id_by_rowid("Layer", cn, cands[chosen].final_mid, lr)) { sql_ok = false; break; }
                        }
                        if (!sql_ok) break;
                    }
                    if (!sql_ok) break;
                }
            }
        }
    }

    // ---- Stage 5: Layer ----
    if (sql_ok && has_c(lay_cols, "MainId")) {
        int64_t root_id = 0;
        const auto cv_cols = get_cols("Canvas");
        if (has_c(cv_cols, "CanvasRootFolder")) {
            void* st = nullptr;
            if (sq.prepare_v2(db, "SELECT COALESCE(CanvasRootFolder, 0) FROM Canvas LIMIT 1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                if (sq.step(st) == WinSqlite3Api::kRow) root_id = sq.column_int64(st, 0);
                sq.finalize(st);
            }
        }
        const bool has_lt  = has_c(lay_cols, "LayerType");
        const bool has_rmm = has_c(lay_cols, "LayerRenderMipmap");
        const bool has_rth = has_c(lay_cols, "LayerRenderThumbnail");
        const bool has_mth = has_c(lay_cols, "LayerLayerMaskThumbnail");

        for (int64_t old_lid : list_dup_mids("Layer")) {
            if (!sql_ok) break;
            struct LayCand { int64_t rowid = 0; int ltype = 0; int64_t rmm = 0; int64_t mmm = 0; int64_t rth = 0; int64_t mth = 0; };
            std::vector<LayCand> cands;
            {
                std::string q = std::string("SELECT rowid, ") +
                    (has_lt ? "COALESCE(LayerType, 0)" : "0") + ", " +
                    (has_rmm ? "COALESCE(LayerRenderMipmap, 0)" : "0") + ", " +
                    (msk_mm_col ? (std::string("COALESCE(") + msk_mm_col + ", 0)") : "0") + ", " +
                    (has_rth ? "COALESCE(LayerRenderThumbnail, 0)" : "0") + ", " +
                    (has_mth ? "COALESCE(LayerLayerMaskThumbnail, 0)" : "0") +
                    " FROM Layer WHERE MainId = " + std::to_string(old_lid) + " ORDER BY rowid ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        cands.push_back({ sq.column_int64(st, 0), sq.column_int(st, 1),
                                          sq.column_int64(st, 2), sq.column_int64(st, 3),
                                          sq.column_int64(st, 4), sq.column_int64(st, 5) });
                    }
                    sq.finalize(st);
                }
            }
            if (cands.size() < 2u) continue;
            // Ensure CanvasRootFolder / LayerType==256 stays at index 0 (keeps old_lid)
            if (old_lid == root_id || has_lt) {
                for (size_t i = 1u; i < cands.size(); ++i) {
                    if (cands[i].ltype == 256 && cands[0].ltype != 256) { std::swap(cands[0], cands[i]); break; }
                }
            }
            std::unordered_set<int64_t> row0_mms, row0_ths;
            if (cands[0].rmm > 0) row0_mms.insert(cands[0].rmm);
            if (cands[0].mmm > 0) row0_mms.insert(cands[0].mmm);
            if (cands[0].rth > 0) row0_ths.insert(cands[0].rth);
            if (cands[0].mth > 0) row0_ths.insert(cands[0].mth);

            for (size_t k = 1u; k < cands.size(); ++k) {
                const int64_t new_lid = next_id++;
                if (!exec_update_id_by_rowid("Layer", "MainId", new_lid, cands[k].rowid)) { sql_ok = false; break; }
                ++repaired;

                // Update LayerId on row k's exclusively-owned Mipmaps, MipmapInfos, Offscreens, and LayerThumbnails
                auto repoint_mm = [&](int64_t mm_id) {
                    if (mm_id <= 0 || row0_mms.count(mm_id) || !has_c(mm_cols, "MainId")) return;
                    if (has_c(mm_cols, "LayerId")) {
                        std::string uq = "UPDATE Mipmap SET LayerId = " + std::to_string(new_lid) + " WHERE MainId = " + std::to_string(mm_id) + ";";
                        sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                    }
                    if (has_c(mm_cols, "BaseMipmapInfo") && has_c(mi_cols, "MainId")) {
                        int64_t bmi = 0;
                        void* st = nullptr;
                        std::string q = "SELECT COALESCE(BaseMipmapInfo, 0) FROM Mipmap WHERE MainId = " + std::to_string(mm_id) + " LIMIT 1;";
                        if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                            if (sq.step(st) == WinSqlite3Api::kRow) bmi = sq.column_int64(st, 0);
                            sq.finalize(st);
                        }
                        int64_t cur = bmi;
                        for (int g = 0; g < 16 && cur > 0; ++g) {
                            int64_t oid = 0, nxt = 0;
                            void* mst = nullptr;
                            std::string mq = "SELECT COALESCE(Offscreen, 0), COALESCE(NextIndex, 0) FROM MipmapInfo WHERE MainId = " + std::to_string(cur) + " LIMIT 1;";
                            if (sq.prepare_v2(db, mq.c_str(), -1, &mst, nullptr) == WinSqlite3Api::kOk && mst) {
                                if (sq.step(mst) == WinSqlite3Api::kRow) { oid = sq.column_int64(mst, 0); nxt = sq.column_int64(mst, 1); }
                                sq.finalize(mst);
                            }
                            if (has_c(mi_cols, "LayerId")) {
                                std::string uq = "UPDATE MipmapInfo SET LayerId = " + std::to_string(new_lid) + " WHERE MainId = " + std::to_string(cur) + ";";
                                sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                            }
                            if (oid > 0 && has_c(off_cols, "MainId") && has_c(off_cols, "LayerId")) {
                                std::string uq = "UPDATE Offscreen SET LayerId = " + std::to_string(new_lid) + " WHERE MainId = " + std::to_string(oid) + ";";
                                sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                            }
                            if (nxt <= 0 || nxt == cur) break;
                            cur = nxt;
                        }
                    }
                };
                auto repoint_th = [&](int64_t th_id) {
                    if (th_id <= 0 || row0_ths.count(th_id) || !has_c(th_cols, "MainId")) return;
                    int64_t toid = 0;
                    if (has_c(th_cols, "ThumbnailOffscreen")) {
                        void* st = nullptr;
                        std::string q = "SELECT COALESCE(ThumbnailOffscreen, 0) FROM LayerThumbnail WHERE MainId = " + std::to_string(th_id) + " LIMIT 1;";
                        if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                            if (sq.step(st) == WinSqlite3Api::kRow) toid = sq.column_int64(st, 0);
                            sq.finalize(st);
                        }
                    }
                    if (has_c(th_cols, "LayerId")) {
                        std::string uq = "UPDATE LayerThumbnail SET LayerId = " + std::to_string(new_lid) + " WHERE MainId = " + std::to_string(th_id) + ";";
                        sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                    }
                    if (toid > 0 && has_c(off_cols, "MainId") && has_c(off_cols, "LayerId")) {
                        std::string uq = "UPDATE Offscreen SET LayerId = " + std::to_string(new_lid) + " WHERE MainId = " + std::to_string(toid) + ";";
                        sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                    }
                };
                repoint_mm(cands[k].rmm);
                repoint_mm(cands[k].mmm);
                repoint_th(cands[k].rth);
                repoint_th(cands[k].mth);
            }
        }
    }

    if (sql_ok) {
        sql_ok = (sq.exec(db, "COMMIT;", nullptr, nullptr, nullptr) == WinSqlite3Api::kOk);
    } else {
        sq.exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    }
    sq.close_v2(db);
    if (sql_ok && out_repaired) *out_repaired += repaired;
    return sql_ok;
}

// ============================================================================
// Splice Updated 256x256 Tiles into a Base .clip -> Non-Destructive Output .clip
// ============================================================================
inline bool splice_clip_tiles(
    const std::wstring& base_clip_path,
    const std::wstring& out_clip_path,
    const std::unordered_map<std::string, std::vector<ClipTileOverride>>& overrides_by_ext_id,
    std::string& err,
    const std::vector<uint8_t>* override_preview_png = nullptr,
    int32_t override_preview_w = 0,
    int32_t override_preview_h = 0,
    ClipSpliceStats* out_stats = nullptr,
    const ClipLayerTreeSnapshot* target_tree = nullptr
) {
    if (out_stats) *out_stats = ClipSpliceStats{};
    const auto& sq = WinSqlite3Api::get();
    if (!sq.ready()) { err = "winsqlite3.dll not available"; return false; }

    std::vector<uint8_t> src;
    if (!read_file_bytes(base_clip_path, src)) {
        err = "Failed to read base .clip checkpoint";
        return false;
    }
    if (src.size() < 96u || std::memcmp(src.data(), "CSFCHUNK", 8) != 0 || std::memcmp(src.data() + 24, "CHNKHead", 8) != 0) {
        err = "Base file is not a valid CSFCHUNK .clip";
        return false;
    }

    const bool has_preview_override = (override_preview_png != nullptr && override_preview_png->size() >= 16u);

    // Fast path: no tile overrides and no preview update -> clean copy ONLY if base passes strict verification;
    // otherwise fall through into the full self-repair pass (fixes legacy CP 597..608 format/BlockSize/mip bugs!).
    if (overrides_by_ext_id.empty() && !has_preview_override && target_tree == nullptr) {
        std::string v_err;
        if (verify_clip_file(base_clip_path, v_err, true)) {
            const std::wstring tmp_out = out_clip_path + L".tmp";
            if (!write_file_bytes(tmp_out, src.data(), src.size())) {
                err = "Failed to write copied .clip";
                return false;
            }
            if (!MoveFileExW(tmp_out.c_str(), out_clip_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                DeleteFileW(tmp_out.c_str());
                err = "Failed to rename output .clip";
                return false;
            }
            return true;
        }
    }

    // Parse all chunks in order
    struct RawChunk {
        char     tag[8]{};
        uint64_t src_off  = 0;
        uint64_t body_len = 0;
        std::string ext_id;
    };
    std::vector<RawChunk> chunks;
    uint64_t pos = 24u;
    int sqli_idx = -1;
    while (pos + 16u <= src.size()) {
        RawChunk c{};
        std::memcpy(c.tag, src.data() + pos, 8);
        c.src_off  = pos;
        c.body_len = clip_be::read64(src.data() + pos + 8);
        if (pos + 16u + c.body_len > src.size()) {
            err = "Corrupt chunk framing in base .clip";
            return false;
        }
        if (std::memcmp(c.tag, "CHNKExta", 8) == 0 && c.body_len >= 56u && clip_be::read64(src.data() + pos + 16) == 40u) {
            c.ext_id.assign(reinterpret_cast<const char*>(src.data() + pos + 24), 40u);
        } else if (std::memcmp(c.tag, "CHNKSQLi", 8) == 0) {
            sqli_idx = static_cast<int>(chunks.size());
        }
        chunks.push_back(c);
        pos += 16u + c.body_len;
        if (std::memcmp(c.tag, "CHNKFoot", 8) == 0) break;
    }
    if (sqli_idx < 0) {
        err = "Base .clip missing CHNKSQLi";
        return false;
    }

    // Partition overrides into direct 40-char ExternalID overrides vs synthetic "live:<UUID>:<r|m>:<tx>x<ty>" layers
    struct LiveTileEntry {
        uint32_t         src_x      = 0u;
        uint32_t         src_y      = 0u;
        int32_t          entry_ox   = 0;
        int32_t          entry_oy   = 0;
        bool             has_xy     = false;
        bool             has_origin = false;
        ClipTileOverride ov;
    };
    struct LiveLayerBuildGroup {
        std::string                uuid_hex;
        bool                       is_mask    = false;
        uint32_t                   tiles_x    = 0;
        uint32_t                   tiles_y    = 0;
        int32_t                    off_ox     = 0;
        int32_t                    off_oy     = 0;
        bool                       has_origin = false;
        std::vector<LiveTileEntry> tiles;
    };
    std::unordered_map<std::string, std::vector<ClipTileOverride>> direct_overrides;
    std::vector<LiveLayerBuildGroup> live_groups;
    {
        std::unordered_map<std::string, size_t> live_idx;
        for (const auto& kv : overrides_by_ext_id) {
            if (kv.second.empty()) continue;
            LiveLayerExternalKey lk{};
            if (parse_live_layer_external_key(kv.first, lk)) {
                const std::string gkey = lk.uuid_hex + (lk.is_mask ? ":m" : ":r");
                auto git = live_idx.find(gkey);
                LiveLayerBuildGroup* gp = nullptr;
                if (git == live_idx.end()) {
                    live_idx[gkey] = live_groups.size();
                    LiveLayerBuildGroup g{};
                    g.uuid_hex = lk.uuid_hex;
                    g.is_mask  = lk.is_mask;
                    g.tiles_x    = lk.tiles_x;
                    g.tiles_y    = lk.tiles_y;
                    g.off_ox     = lk.off_ox;
                    g.off_oy     = lk.off_oy;
                    g.has_origin = lk.has_origin;
                    live_groups.push_back(std::move(g));
                    gp = &live_groups.back();
                } else {
                    gp = &live_groups[git->second];
                    if (lk.tiles_x > gp->tiles_x) gp->tiles_x = lk.tiles_x;
                    if (lk.tiles_y > gp->tiles_y) gp->tiles_y = lk.tiles_y;
                    if (lk.has_origin) {
                        if (!gp->has_origin || lk.off_ox < gp->off_ox) gp->off_ox = lk.off_ox;
                        if (!gp->has_origin || lk.off_oy < gp->off_oy) gp->off_oy = lk.off_oy;
                        gp->has_origin = true;
                    }
                }
                for (const auto& ov : kv.second) {
                    LiveTileEntry le{};
                    if (lk.tiles_x > 0u) {
                        le.src_x  = ov.tile_index % lk.tiles_x;
                        le.src_y  = ov.tile_index / lk.tiles_x;
                        le.has_xy = true;
                        if (le.src_x + 1u > gp->tiles_x) gp->tiles_x = le.src_x + 1u;
                        if (le.src_y + 1u > gp->tiles_y) gp->tiles_y = le.src_y + 1u;
                    }
                    le.entry_ox   = lk.off_ox;
                    le.entry_oy   = lk.off_oy;
                    le.has_origin = lk.has_origin;
                    le.ov = ov;
                    gp->tiles.push_back(std::move(le));
                }
            } else {
                auto& dst = direct_overrides[kv.first];
                dst.insert(dst.end(), kv.second.begin(), kv.second.end());
            }
        }
    }

    // Extract CHNKSQLi to a temp file up front so live-layer auto-promotion & template lookup
    // can run BEFORE writing CHNKExta chunks!
    const auto& sq_chunk = chunks[static_cast<size_t>(sqli_idx)];
    const std::wstring tmp_sq = out_clip_path + L".sqli.tmp";
    if (!write_file_bytes(tmp_sq, src.data() + sq_chunk.src_off + 16u, static_cast<size_t>(sq_chunk.body_len))) {
        err = "Failed to extract CHNKSQLi temp DB";
        return false;
    }

    // Track existing ExternalIDs and CHNKExta chunk indices up front so pre-scan duplicate MainId
    // self-repair can verify BlockData chunks before Pre-Scan #1 / #2 and Sections A-D read tmp_sq.
    std::unordered_map<std::string, uint64_t> existing_ext_ids;
    std::unordered_map<std::string, size_t> chunk_by_ext_id;
    for (size_t ci = 0u; ci < chunks.size(); ++ci) {
        const auto& c = chunks[ci];
        if (!c.ext_id.empty()) {
            existing_ext_ids[c.ext_id] = c.src_off;
            if (std::memcmp(c.tag, "CHNKExta", 8) == 0) {
                chunk_by_ext_id[c.ext_id] = ci;
            }
        }
    }

    if (!repair_duplicate_main_ids_in_db(tmp_sq, sq, chunk_by_ext_id, out_stats ? &out_stats->dup_main_ids_repaired : nullptr)) {
        DeleteFileW(tmp_sq.c_str());
        err = "Failed repairing duplicate MainId rows in CHNKSQLi";
        return false;
    }

    struct SynthLayerPlan {
        std::string                   uuid_hex;
        std::string                   ext_id;
        std::string                   thumb_ext_id;
        int32_t                       tree_node_idx = -1;
        uint32_t                      off_w         = 256u;
        uint32_t                      off_h         = 256u;
        uint32_t                      tiles_x       = 1u;
        uint32_t                      tiles_y       = 1u;
        uint32_t                      raw_len       = 256u * 256u * 5u;
        uint32_t                      bpp           = 5u;
        uint32_t                      is_1bit_mono  = 0u;
        std::vector<uint8_t>          chunk_pay;
        std::vector<uint8_t>          attr_blob;
        std::vector<uint8_t>          thumb_pay;
        std::vector<uint8_t>          thumb_attr;
        std::vector<ClipMipLevelPlan> lower_mips;
    };
    struct SynthFolderPlan {
        std::string                   uuid_hex;
        std::string                   ext_id;
        std::string                   thumb_ext_id;
        int32_t                       tree_node_idx = -1;
        uint32_t                      off_w         = 256u;
        uint32_t                      off_h         = 256u;
        uint32_t                      tiles_x       = 1u;
        uint32_t                      tiles_y       = 1u;
        std::vector<uint8_t>          chunk_pay;
        std::vector<uint8_t>          attr_blob;
        std::vector<uint8_t>          thumb_pay;
        std::vector<uint8_t>          thumb_attr;
        std::vector<ClipMipLevelPlan> lower_mips;
    };
    struct SynthMaskPlan {
        std::string                   uuid_hex;
        int64_t                       target_layer_id = 0; // >0 if attaching to existing base layer
        std::string                   ext_id;
        std::string                   thumb_ext_id;
        uint32_t                      off_w   = 256u;
        uint32_t                      off_h   = 256u;
        uint32_t                      tiles_x = 1u;
        uint32_t                      tiles_y = 1u;
        std::vector<uint8_t>          chunk_pay;
        std::vector<uint8_t>          attr_blob;
        std::vector<uint8_t>          thumb_pay;
        std::vector<uint8_t>          thumb_attr;
        std::vector<ClipMipLevelPlan> lower_mips;
    };
    struct ExtraMipAttachPlan {
        int64_t                       mipmap_id     = 0;
        int64_t                       base_mi_id    = 0;
        int64_t                       mipmap_rowid  = 0;
        int64_t                       base_mi_rowid = 0;
        int64_t                       layer_id      = 0;
        int64_t                       canvas_id     = 1;
        std::vector<ClipMipLevelPlan> lower_mips;
    };
    struct ReplaceMipChainPlan {
        int64_t                       mipmap_id      = 0;
        int64_t                       base_mi_id     = 0;
        int64_t                       base_off_id    = 0;
        int64_t                       mipmap_rowid   = 0;
        int64_t                       base_mi_rowid  = 0;
        int64_t                       base_off_rowid = 0;
        int64_t                       layer_id       = 0;
        int64_t                       canvas_id      = 1;
        bool                          is_mask        = false;
        bool                          has_origin     = false;
        int32_t                       final_ox       = 0;
        int32_t                       final_oy       = 0;
        uint32_t                      new_bpp        = 0u;
        uint32_t                      new_is_1bit    = 0u;
        bool                          bpp_changed    = false;
        std::vector<uint8_t>          base_attr_blob;
        std::vector<ClipMipLevelPlan> lower_mips;
    };
    struct RewrittenExtaInfo {
        uint32_t              tw          = 256u;
        uint32_t              th          = 256u;
        uint32_t              raw_len     = 0u;
        bool                  uniform_raw = true;
        uint32_t              tile_count  = 0u;
        std::vector<uint32_t> blk_sizes;
        std::vector<uint8_t>  new_pay;
        ClipBlockData         bd;
    };
    struct BaseLayerMeta {
        int64_t     main_id          = 0;
        int64_t     pw_id            = 0;
        std::string uuid_hex;
        int32_t     layer_type       = 0;
        int32_t     layer_folder     = 0;
        int64_t     render_mm        = 0;
        int64_t     render_bmi       = 0;
        int64_t     render_off_id    = 0;
        int64_t     render_mm_rowid  = 0;
        int64_t     render_bmi_rowid = 0;
        int64_t     render_off_rowid = 0;
        int64_t     mask_mm          = 0;
        int64_t     mask_bmi         = 0;
        int64_t     mask_off_id      = 0;
        int64_t     mask_mm_rowid    = 0;
        int64_t     mask_bmi_rowid   = 0;
        int64_t     mask_off_rowid   = 0;
        int64_t     first_child      = 0;
        int64_t     next_idx         = 0;
        int64_t     parent_id        = 0;
        std::string render_ext_id;
        std::string mask_ext_id;
        uint32_t    render_w = 0u, render_h = 0u, render_tx = 0u, render_ty = 0u, render_raw = 0u, render_tw = 256u, render_th = 256u;
        uint32_t    mask_w   = 0u, mask_h   = 0u, mask_tx   = 0u, mask_ty   = 0u, mask_raw   = 0u, mask_tw   = 256u, mask_th   = 256u;
        int32_t     render_off_ox = 0, render_off_oy = 0;
        int32_t     mask_off_ox   = 0, mask_off_oy   = 0;
        uint32_t    render_bpp    = 0u;
    };

    std::vector<SynthLayerPlan>      synth_layers;
    std::vector<SynthFolderPlan>     synth_folders;
    std::vector<SynthMaskPlan>       synth_masks;
    std::vector<ExtraMipAttachPlan>  extra_mip_attaches;
    std::vector<ReplaceMipChainPlan> replace_mip_chains;
    std::unordered_map<std::string, RewrittenExtaInfo> rewritten_extas;
    std::unordered_map<std::string, uint8_t> replaced_chain_extas;
    auto try_parse_src_exta = [&](const std::string& eid, ClipBlockData& out_bd) -> bool {
        auto it = chunk_by_ext_id.find(eid);
        if (it == chunk_by_ext_id.end()) return false;
        const auto& c = chunks[it->second];
        if (c.body_len < 56u) return false;
        const uint64_t pay_len = clip_be::read64(src.data() + c.src_off + 64u);
        if (pay_len < 46u || pay_len + 56u != c.body_len) return false;
        const uint8_t* pay_ptr = src.data() + c.src_off + 72u;
        size_t dummy_m = 0u;
        if (!clip_be::match_utf16be_str(pay_ptr + 4u, static_cast<size_t>(pay_len - 4u), "BlockDataBeginChunk", dummy_m)) {
            return false;
        }
        std::string perr;
        return parse_offscreen_block_data(pay_ptr, static_cast<size_t>(pay_len), out_bd, perr);
    };

    // Always inspect base CHNKSQLi read-only when live_groups or target_tree is present
    const ClipLayerTreeSnapshot* eff_tree = nullptr;
    std::unordered_map<std::string, int32_t> tree_idx_by_uuid;
    std::unordered_map<int64_t, BaseLayerMeta> base_layers_by_id;
    std::unordered_map<std::string, int64_t> base_uuid_to_id;
    std::unordered_map<std::string, std::pair<std::string, std::string>> clip_uuid_map;
    uint32_t canvas_w = 0u, canvas_h = 0u;
    int64_t  base_root_id = 0;
    std::vector<uint8_t> tpl_attr_1bpp, tpl_attr_2bpp, tpl_attr_5bpp, tpl_attr_1bit, tpl_attr_mask;
    bool has_thumb_table = false;

    auto norm_uuid_32 = [](const char* s) -> std::string {
        std::string uhex;
        if (!s) return uhex;
        for (const char* p = s; *p; ++p) {
            if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                uhex.push_back(static_cast<char>((*p >= 'a' && *p <= 'f') ? (*p - 32) : *p));
            }
        }
        return uhex;
    };

    if (!live_groups.empty() || target_tree != nullptr) {
        void* db_ro = nullptr;
        const std::string tmp_u8 = wide_to_utf8(tmp_sq);
        if (sq.open_v2(tmp_u8.c_str(), &db_ro, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db_ro) {
            auto has_col = [&](const char* tbl, const char* col) -> bool {
                std::string q = std::string("PRAGMA table_info(") + tbl + ");";
                void* st = nullptr;
                bool found = false;
                if (sq.prepare_v2(db_ro, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* nm = sq.column_text(st, 1);
                        if (nm && std::strcmp(reinterpret_cast<const char*>(nm), col) == 0) { found = true; break; }
                    }
                    sq.finalize(st);
                }
                return found;
            };

            if (has_col("Canvas", "CanvasWidth") && has_col("Canvas", "CanvasHeight")) {
                std::string cq = std::string("SELECT CAST(CanvasWidth AS INTEGER), CAST(CanvasHeight AS INTEGER), ") +
                    (has_col("Canvas", "CanvasRootFolder") ? "COALESCE(CanvasRootFolder, 0)" : "0") + " FROM Canvas LIMIT 1;";
                void* st = nullptr;
                if (sq.prepare_v2(db_ro, cq.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    if (sq.step(st) == WinSqlite3Api::kRow) {
                        const int cw = sq.column_int(st, 0);
                        const int ch = sq.column_int(st, 1);
                        if (cw > 0 && cw <= 65536) canvas_w = static_cast<uint32_t>(cw);
                        if (ch > 0 && ch <= 65536) canvas_h = static_cast<uint32_t>(ch);
                        base_root_id = sq.column_int64(st, 2);
                    }
                    sq.finalize(st);
                }
            }
            has_thumb_table = has_col("LayerThumbnail", "_PW_ID");

            const char* lay_id = has_col("Layer", "MainId")      ? "MainId" : (has_col("Layer", "_PW_ID")      ? "_PW_ID" : nullptr);
            const char* mip_id = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
            const char* mi_id  = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
            const char* off_id = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
            const char* msk_col = has_col("Layer", "LayerLayerMaskMipmap") ? "LayerLayerMaskMipmap"
                                : (has_col("Layer", "LayerMaskMipmap") ? "LayerMaskMipmap" : nullptr);
            const bool has_attr_c = has_col("Offscreen", "Attribute");

            const bool has_mm_lid  = has_col("Mipmap", "LayerId");
            const bool has_mi_lid  = has_col("MipmapInfo", "LayerId");
            const bool has_off_lid = has_col("Offscreen", "LayerId");
            const auto lid_cond = [&](const char* alias, bool has_lid) -> std::string {
                if (!has_lid || !lay_id) return std::string();
                return std::string(" AND (") + alias + ".LayerId IS NULL OR " + alias + ".LayerId = 0 OR " + alias + ".LayerId = l." + lay_id + ")";
            };

            if (lay_id && mip_id && mi_id && off_id &&
                has_col("Layer", "LayerUuid") && has_col("Layer", "LayerRenderMipmap") &&
                has_col("Mipmap", "BaseMipmapInfo") && has_col("Offscreen", "BlockData")) {
                std::string sql =
                    std::string("SELECT l.") + lay_id + ", " +
                    (has_col("Layer", "_PW_ID") ? "l._PW_ID, " : (std::string("l.") + lay_id + ", ")) +
                    "l.LayerUuid, " +
                    (has_col("Layer", "LayerType") ? "COALESCE(l.LayerType,0), " : "1, ") +
                    (has_col("Layer", "LayerFolder") ? "COALESCE(l.LayerFolder,0), " : "0, ") +
                    "COALESCE(l.LayerRenderMipmap,0), " +
                    (msk_col ? (std::string("COALESCE(l.") + msk_col + ",0), ") : "0, ") +
                    "COALESCE(mr.BaseMipmapInfo,0), " +
                    (msk_col ? "COALESCE(mm.BaseMipmapInfo,0), " : "0, ") +
                    "COALESCE(mir.Offscreen,0), " +
                    (msk_col ? "COALESCE(mim.Offscreen,0), " : "0, ") +
                    (has_col("Layer", "LayerFirstChildIndex") ? "COALESCE(l.LayerFirstChildIndex,0), " : "0, ") +
                    (has_col("Layer", "LayerNextIndex") ? "COALESCE(l.LayerNextIndex,0), " : "0, ") +
                    "CAST(or1.BlockData AS TEXT), " +
                    (msk_col ? "CAST(om1.BlockData AS TEXT), " : "NULL, ") +
                    (has_attr_c ? "or1.Attribute, " : "NULL, ") +
                    ((msk_col && has_attr_c) ? "om1.Attribute, " : "NULL, ") +
                    (has_col("Layer", "LayerRenderOffscrOffsetX") ? "COALESCE(l.LayerRenderOffscrOffsetX,0), " : "0, ") +
                    (has_col("Layer", "LayerRenderOffscrOffsetY") ? "COALESCE(l.LayerRenderOffscrOffsetY,0), " : "0, ") +
                    (has_col("Layer", "LayerMaskOffscrOffsetX") ? "COALESCE(l.LayerMaskOffscrOffsetX,0), " : "0, ") +
                    (has_col("Layer", "LayerMaskOffscrOffsetY") ? "COALESCE(l.LayerMaskOffscrOffsetY,0), " : "0, ") +
                    "COALESCE(mr.rowid,0), COALESCE(mir.rowid,0), COALESCE(or1.rowid,0), " +
                    (msk_col ? "COALESCE(mm.rowid,0), COALESCE(mim.rowid,0), COALESCE(om1.rowid,0), " : "0, 0, 0, ") +
                    "l.rowid "
                    "FROM Layer l "
                    "LEFT JOIN Mipmap mr ON mr." + mip_id + " = l.LayerRenderMipmap" + lid_cond("mr", has_mm_lid) + " "
                    "LEFT JOIN MipmapInfo mir ON mir." + mi_id + " = mr.BaseMipmapInfo" + lid_cond("mir", has_mi_lid) + " "
                    "LEFT JOIN Offscreen or1 ON or1." + off_id + " = mir.Offscreen" + lid_cond("or1", has_off_lid) + " ";
                if (msk_col) {
                    sql += std::string("LEFT JOIN Mipmap mm ON mm.") + mip_id + " = l." + msk_col + lid_cond("mm", has_mm_lid) + " "
                           "LEFT JOIN MipmapInfo mim ON mim." + mi_id + " = mm.BaseMipmapInfo" + lid_cond("mim", has_mi_lid) + " "
                           "LEFT JOIN Offscreen om1 ON om1." + off_id + " = mim.Offscreen" + lid_cond("om1", has_off_lid) + " ";
                }
                sql += "ORDER BY l.rowid ASC, or1.rowid ASC";
                if (msk_col) sql += ", om1.rowid ASC";
                sql += ";";

                void* st = nullptr;
                if (sq.prepare_v2(db_ro, sql.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    static constexpr char kHex[] = "0123456789ABCDEF";
                    std::unordered_set<int64_t> seen_lrowids;
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        const int64_t l_rowid = sq.column_int64(st, 27);
                        if (!seen_lrowids.insert(l_rowid).second) continue;
                        BaseLayerMeta bm{};
                        bm.main_id      = sq.column_int64(st, 0);
                        bm.pw_id        = sq.column_int64(st, 1);
                        const int t2    = sq.column_type ? sq.column_type(st, 2) : WinSqlite3Api::kTypeBlob;
                        if (t2 == WinSqlite3Api::kTypeBlob) {
                            const auto* b = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 2));
                            const int bn  = sq.column_bytes(st, 2);
                            if (b && bn == 16) {
                                bm.uuid_hex.reserve(32u);
                                for (int i = 0; i < 16; ++i) {
                                    bm.uuid_hex.push_back(kHex[(b[i] >> 4) & 0xFu]);
                                    bm.uuid_hex.push_back(kHex[b[i] & 0xFu]);
                                }
                            }
                        } else if (t2 != WinSqlite3Api::kTypeNull) {
                            bm.uuid_hex = norm_uuid_32(reinterpret_cast<const char*>(sq.column_text(st, 2)));
                        }
                        bm.layer_type    = sq.column_int(st, 3);
                        bm.layer_folder  = sq.column_int(st, 4);
                        bm.render_mm     = sq.column_int64(st, 5);
                        bm.mask_mm       = sq.column_int64(st, 6);
                        bm.render_bmi    = sq.column_int64(st, 7);
                        bm.mask_bmi      = sq.column_int64(st, 8);
                        bm.render_off_id = sq.column_int64(st, 9);
                        bm.mask_off_id   = sq.column_int64(st, 10);
                        bm.first_child   = sq.column_int64(st, 11);
                        bm.next_idx      = sq.column_int64(st, 12);
                        if (const auto* re = sq.column_text(st, 13)) {
                            if (std::strlen(reinterpret_cast<const char*>(re)) == 40u) bm.render_ext_id = reinterpret_cast<const char*>(re);
                        }
                        if (const auto* me = sq.column_text(st, 14)) {
                            if (std::strlen(reinterpret_cast<const char*>(me)) == 40u) bm.mask_ext_id = reinterpret_cast<const char*>(me);
                        }
                        if (const auto* ra = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 15))) {
                            const int rn = sq.column_bytes(st, 15);
                            ClipOffscreenAttrInfo ai{};
                            if (rn >= 160 && parse_clip_offscreen_attribute(ra, static_cast<size_t>(rn), ai) && ai.valid) {
                                bm.render_w = ai.off_w; bm.render_h = ai.off_h;
                                bm.render_tx = ai.tiles_x; bm.render_ty = ai.tiles_y;
                                bm.render_tw = ai.tile_w; bm.render_th = ai.tile_h;
                                bm.render_raw = ai.expected_tile_bytes;
                                bm.render_bpp = ai.total_bpp;
                                if (bm.layer_type == 1 && bm.layer_folder == 0) {
                                    if (ai.is_1bit_mono != 0u && ai.total_bpp == 1u && tpl_attr_1bit.empty()) tpl_attr_1bit.assign(ra, ra + static_cast<size_t>(rn));
                                    else if (ai.is_1bit_mono == 0u && ai.total_bpp == 1u && tpl_attr_1bpp.empty()) tpl_attr_1bpp.assign(ra, ra + static_cast<size_t>(rn));
                                    else if (ai.is_1bit_mono == 0u && ai.total_bpp == 2u && tpl_attr_2bpp.empty()) tpl_attr_2bpp.assign(ra, ra + static_cast<size_t>(rn));
                                    else if (ai.is_1bit_mono == 0u && ai.total_bpp == 5u && tpl_attr_5bpp.empty()) tpl_attr_5bpp.assign(ra, ra + static_cast<size_t>(rn));
                                }
                            }
                        }
                        if (const auto* ma = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 16))) {
                            const int mn = sq.column_bytes(st, 16);
                            ClipOffscreenAttrInfo ai{};
                            if (mn >= 160 && parse_clip_offscreen_attribute(ma, static_cast<size_t>(mn), ai) && ai.valid) {
                                bm.mask_w = ai.off_w; bm.mask_h = ai.off_h;
                                bm.mask_tx = ai.tiles_x; bm.mask_ty = ai.tiles_y;
                                bm.mask_tw = ai.tile_w; bm.mask_th = ai.tile_h;
                                bm.mask_raw = ai.expected_tile_bytes;
                                if (ai.is_1bit_mono == 0u && ai.total_bpp == 1u && tpl_attr_mask.empty()) tpl_attr_mask.assign(ma, ma + static_cast<size_t>(mn));
                            }
                        }
                        bm.render_off_ox    = sq.column_int(st, 17);
                        bm.render_off_oy    = sq.column_int(st, 18);
                        bm.mask_off_ox      = sq.column_int(st, 19);
                        bm.mask_off_oy      = sq.column_int(st, 20);
                        bm.render_mm_rowid  = sq.column_int64(st, 21);
                        bm.render_bmi_rowid = sq.column_int64(st, 22);
                        bm.render_off_rowid = sq.column_int64(st, 23);
                        bm.mask_mm_rowid    = sq.column_int64(st, 24);
                        bm.mask_bmi_rowid   = sq.column_int64(st, 25);
                        bm.mask_off_rowid   = sq.column_int64(st, 26);
                        if (bm.uuid_hex.size() == 32u) {
                            base_uuid_to_id[bm.uuid_hex] = bm.main_id;
                            if (!bm.render_ext_id.empty() || !bm.mask_ext_id.empty()) {
                                clip_uuid_map[bm.uuid_hex] = { bm.render_ext_id, bm.mask_ext_id };
                            }
                        }
                        base_layers_by_id[bm.main_id] = std::move(bm);
                    }
                    sq.finalize(st);
                }
                if (base_root_id == 0) {
                    for (const auto& kv : base_layers_by_id) {
                        if (kv.second.layer_type == 256) { base_root_id = kv.first; break; }
                    }
                }
                for (const auto& kv : base_layers_by_id) {
                    if (kv.second.first_child > 0) {
                        int64_t ch = kv.second.first_child;
                        for (int g = 0; g < 16384 && ch > 0; ++g) {
                            auto cit = base_layers_by_id.find(ch);
                            if (cit == base_layers_by_id.end()) break;
                            cit->second.parent_id = kv.first;
                            const int64_t nxt = cit->second.next_idx;
                            if (nxt == ch) break;
                            ch = nxt;
                        }
                    }
                }
            }
            sq.close_v2(db_ro);
        }
    }

    // Validate document-mismatch gate on target_tree
    if (target_tree != nullptr) {
        bool gate_ok = false;
        if (!target_tree->nodes.empty() && target_tree->nodes[0].parent_idx == -1 && target_tree->nodes[0].uuid_hex.size() == 32u) {
            std::unordered_set<std::string> tree_uuids;
            tree_uuids.reserve(target_tree->nodes.size() * 2u);
            for (const auto& nd : target_tree->nodes) {
                if (nd.uuid_hex.size() == 32u) tree_uuids.insert(nd.uuid_hex);
            }
            bool root_match = false;
            if (base_root_id > 0 && target_tree->nodes[0].uuid_hex != "00000000000000000000000000000000") {
                auto rit = base_layers_by_id.find(base_root_id);
                if (rit != base_layers_by_id.end() && rit->second.uuid_hex == target_tree->nodes[0].uuid_hex) {
                    root_match = true;
                }
            }
            size_t base_rasters = 0u, matched_rasters = 0u;
            for (const auto& kv : base_layers_by_id) {
                const auto& bm = kv.second;
                if (bm.main_id == base_root_id || bm.layer_type != 1 || bm.layer_folder != 0) continue;
                ++base_rasters;
                if (tree_uuids.find(bm.uuid_hex) != tree_uuids.end()) ++matched_rasters;
            }
            gate_ok = root_match || (base_rasters == 0u) || (matched_rasters * 2u >= base_rasters);
        }
        if (gate_ok) {
            eff_tree = target_tree;
            for (size_t ti = 0u; ti < eff_tree->nodes.size(); ++ti) {
                if (eff_tree->nodes[ti].uuid_hex.size() == 32u) {
                    tree_idx_by_uuid[eff_tree->nodes[ti].uuid_hex] = static_cast<int32_t>(ti);
                }
            }
        } else {
            eff_tree = nullptr;
            if (out_stats) ++out_stats->tree_skipped_gate;
        }
    }

    auto make_empty_thumb = [&](const std::string& uuid_hex, bool is_mask_t, uint32_t salt_base,
                                std::string& out_tid, std::vector<uint8_t>& out_pay, std::vector<uint8_t>& out_attr) {
        if (!has_thumb_table) return;
        for (uint32_t salt = salt_base; salt < salt_base + 0x400u; ++salt) {
            std::string cand = make_deterministic_clip_external_id(uuid_hex, is_mask_t, salt);
            if (existing_ext_ids.find(cand) == existing_ext_ids.end()) {
                out_tid = std::move(cand);
                existing_ext_ids[out_tid] = 1u;
                break;
            }
        }
        if (out_tid.size() == 40u) {
            ClipBlockData tbd{};
            tbd.tiles.resize(1u);
            tbd.tiles[0].tile_index = 0u;
            tbd.tiles[0].raw_len    = 256u * 256u * 5u;
            tbd.tiles[0].width      = 256u;
            tbd.tiles[0].height     = 256u;
            tbd.tiles[0].has_data   = 0u;
            serialize_offscreen_block_data(tbd, out_pay);
            const std::vector<uint32_t> tbs{ 104u };
            out_attr = build_clip_offscreen_attribute(
                256u, 256u, 1u, 1u, tbs, tpl_attr_5bpp.empty() ? nullptr : &tpl_attr_5bpp,
                256u * 256u * 5u, 256u, 256u);
        }
    };

    auto build_mask_plan_from_bd = [&](const std::string& uuid_hex, int64_t target_lid,
                                       uint32_t off_w, uint32_t off_h, uint32_t tx, uint32_t ty,
                                       uint32_t tw, uint32_t th, uint32_t def_raw, const ClipBlockData& bd,
                                       SynthMaskPlan& out_mp) -> bool {
        out_mp = {};
        out_mp.uuid_hex        = uuid_hex;
        out_mp.target_layer_id = target_lid;
        out_mp.off_w           = off_w;
        out_mp.off_h           = off_h;
        out_mp.tiles_x         = tx;
        out_mp.tiles_y         = ty;
        for (uint32_t salt = 0x5000u; salt < 0x5400u; ++salt) {
            std::string cand = make_deterministic_clip_external_id(uuid_hex, true, salt);
            if (existing_ext_ids.find(cand) == existing_ext_ids.end()) {
                out_mp.ext_id = std::move(cand);
                existing_ext_ids[out_mp.ext_id] = 1u;
                break;
            }
        }
        if (out_mp.ext_id.size() != 40u) return false;
        const std::vector<uint8_t>* tpl_m = !tpl_attr_mask.empty() ? &tpl_attr_mask
                                          : (!tpl_attr_1bpp.empty() ? &tpl_attr_1bpp : nullptr);
        const auto blk_sizes = compute_clip_block_sizes(bd);
        serialize_offscreen_block_data(bd, out_mp.chunk_pay);
        out_mp.attr_blob = build_clip_offscreen_attribute(off_w, off_h, tx, ty, blk_sizes, tpl_m, def_raw, tw, th, 0u);
        if (!build_mip_pyramid_plans(bd, off_w, off_h, tx, ty, tw, th, def_raw,
                                     uuid_hex, tpl_m, existing_ext_ids, out_mp.lower_mips, err, 0u)) {
            return false;
        }
        if (out_stats) {
            ++out_stats->synth_masks_created;
            out_stats->mips_rebuilt += static_cast<uint32_t>(out_mp.lower_mips.size());
        }
        make_empty_thumb(uuid_hex, true, 0x5800u, out_mp.thumb_ext_id, out_mp.thumb_pay, out_mp.thumb_attr);
        return true;
    };

    std::unordered_set<std::string> synth_render_uuids;
    std::unordered_set<std::string> synth_mask_uuids;

    // Resolve each live group: filter deleted/transient/non-raster, handle masks, grid resizes, bpp changes & synthesis!
    for (auto& g : live_groups) {
        const ClipLayerTreeNode* tnode = nullptr;
        int32_t tnode_idx = -1;
        if (eff_tree != nullptr) {
            auto tit = tree_idx_by_uuid.find(g.uuid_hex);
            if (tit == tree_idx_by_uuid.end()) {
                if (out_stats) ++out_stats->dropped_not_in_tree;
                continue;
            }
            tnode_idx = tit->second;
            tnode = &eff_tree->nodes[static_cast<size_t>(tnode_idx)];
            if (!g.is_mask && tnode->kind != kClipNodeRaster) {
                continue;
            }
            if (g.is_mask && !(tnode->flags & kClipNodeFlagHasMaskOs)) {
                if (out_stats) ++out_stats->dropped_not_in_tree;
                continue;
            }
        } else {
            if (!g.is_mask) {
                bool any_non_empty = false;
                for (const auto& le : g.tiles) {
                    if (!le.ov.is_empty && !le.ov.raw_pixels.empty()) { any_non_empty = true; break; }
                }
                if (!any_non_empty) {
                    if (out_stats) ++out_stats->dropped_all_empty;
                    continue;
                }
            }
        }

        uint32_t tw = 256u, th = 256u, def_raw = 0u, max_tidx = 0u, is_1bit = 0u;
        bool has_live_pixels = false;
        if (tnode != nullptr) {
            if (!g.is_mask) {
                if (tnode->r_tw > 0u) tw = tnode->r_tw;
                if (tnode->r_th > 0u) th = tnode->r_th;
                if (tnode->r_raw_len > 0u) def_raw = tnode->r_raw_len;
                if (tnode->flags & kClipNodeFlagIs1BitMono) is_1bit = 1u;
            } else {
                if (tnode->m_tw > 0u) tw = tnode->m_tw;
                if (tnode->m_th > 0u) th = tnode->m_th;
                if (tnode->m_raw_len > 0u) def_raw = tnode->m_raw_len;
            }
        }
        for (const auto& le : g.tiles) {
            if (le.ov.width > 0u && le.ov.height > 0u) { tw = le.ov.width; th = le.ov.height; }
            if (!le.ov.raw_pixels.empty()) {
                def_raw = static_cast<uint32_t>(le.ov.raw_pixels.size());
                has_live_pixels = true;
            } else if (def_raw == 0u && le.ov.raw_len > 0u) {
                def_raw = le.ov.raw_len;
            }
            if (le.ov.tile_index > max_tidx) max_tidx = le.ov.tile_index;
        }
        if (tw == 0u) tw = 256u;
        if (th == 0u) th = 256u;
        const uint32_t px_count   = tw * th;
        const uint32_t mono_plane = ((tw + 7u) / 8u) * th;
        if (!has_live_pixels && !g.is_mask && is_1bit != 0u && mono_plane > 0u && mono_plane != px_count) {
            if (def_raw == 0u) {
                const uint32_t planes = (tnode && (tnode->flags & kClipNodeFlagHas5dd) && tnode->expr_black && tnode->expr_white) ? 2u : 1u;
                def_raw = mono_plane * planes;
            } else if (def_raw == px_count * 1u) {
                def_raw = mono_plane * 1u; // normalize legacy CTLT 8-bit size for 1-bit monochrome
            } else if (def_raw == px_count * 2u) {
                def_raw = mono_plane * 2u; // normalize legacy CTLT 8-bit size for 2-plane 1-bit monochrome
            }
        }
        if (def_raw == 0u) def_raw = g.is_mask ? (px_count * 1u) : (px_count * 5u);
        is_1bit = (!g.is_mask && mono_plane > 0u && mono_plane != px_count &&
                   (def_raw == mono_plane * 1u || def_raw == mono_plane * 2u)) ? 1u : 0u;
        const uint32_t bpp = (is_1bit != 0u)
            ? ((mono_plane > 0u && def_raw % mono_plane == 0u) ? (def_raw / mono_plane) : 1u)
            : ((px_count > 0u && def_raw % px_count == 0u) ? (def_raw / px_count) : 5u);

        uint32_t tx = g.tiles_x, ty = g.tiles_y;
        int32_t final_ox = g.off_ox, final_oy = g.off_oy;
        bool has_final_origin = g.has_origin;
        if (tnode != nullptr) {
            if (!g.is_mask && tnode->r_tx > 0u && tnode->r_ty > 0u) {
                tx = tnode->r_tx; ty = tnode->r_ty;
                final_ox = tnode->render_off_x; final_oy = tnode->render_off_y;
                has_final_origin = true;
            } else if (g.is_mask && tnode->m_tx > 0u && tnode->m_ty > 0u) {
                tx = tnode->m_tx; ty = tnode->m_ty;
                final_ox = tnode->mask_offscr_x; final_oy = tnode->mask_offscr_y;
                has_final_origin = true;
            }
        }
        if (tx == 0u) tx = (canvas_w > 0u) ? ((canvas_w + tw - 1u) / tw) : 1u;
        if (ty == 0u) ty = (canvas_h > 0u) ? ((canvas_h + th - 1u) / th) : 1u;
        if (tx == 0u) tx = 1u;
        if (ty == 0u) ty = 1u;
        bool any_xy = false;
        for (const auto& le : g.tiles) { if (le.has_xy) { any_xy = true; break; } }
        if (!any_xy && (max_tidx / tx) + 1u > ty) ty = (max_tidx / tx) + 1u;
        const uint64_t total_tiles_64 = static_cast<uint64_t>(tx) * static_cast<uint64_t>(ty);
        if (total_tiles_64 == 0ULL || total_tiles_64 > 65536ULL) continue;
        const uint32_t num_tiles = static_cast<uint32_t>(total_tiles_64);

        uint32_t off_w = (canvas_w > 0u && tx * tw >= canvas_w && (tx - 1u) * tw < canvas_w) ? canvas_w : (tx * tw);
        uint32_t off_h = (canvas_h > 0u && ty * th >= canvas_h && (ty - 1u) * th < canvas_h) ? canvas_h : (ty * th);
        if (tnode != nullptr) {
            if (!g.is_mask && tnode->r_w > 0u && tnode->r_h > 0u) { off_w = tnode->r_w; off_h = tnode->r_h; }
            else if (g.is_mask && tnode->m_w > 0u && tnode->m_h > 0u) { off_w = tnode->m_w; off_h = tnode->m_h; }
        }

        auto compute_dst_idx = [&](const LiveTileEntry& le, uint32_t& out_idx) -> bool {
            if (!le.has_xy) {
                if (le.ov.tile_index >= num_tiles) return false;
                out_idx = le.ov.tile_index;
                return true;
            }
            int64_t dx = static_cast<int64_t>(le.src_x);
            int64_t dy = static_cast<int64_t>(le.src_y);
            if (has_final_origin || le.has_origin) {
                const int64_t dpx = static_cast<int64_t>(le.entry_ox) - static_cast<int64_t>(final_ox);
                const int64_t dpy = static_cast<int64_t>(le.entry_oy) - static_cast<int64_t>(final_oy);
                if (tw > 0u && (dpx % static_cast<int64_t>(tw)) == 0 &&
                    th > 0u && (dpy % static_cast<int64_t>(th)) == 0) {
                    dx += dpx / static_cast<int64_t>(tw);
                    dy += dpy / static_cast<int64_t>(th);
                }
            }
            if (dx < 0 || dy < 0 || dx >= static_cast<int64_t>(tx) || dy >= static_cast<int64_t>(ty)) {
                return false;
            }
            out_idx = static_cast<uint32_t>(dy * static_cast<int64_t>(tx) + dx);
            return true;
        };

        auto bit = base_uuid_to_id.find(g.uuid_hex);
        if (bit != base_uuid_to_id.end()) {
            const auto& bm = base_layers_by_id[bit->second];
            const std::string& real_eid = g.is_mask ? bm.mask_ext_id : bm.render_ext_id;
            if (real_eid.size() == 40u) {
                const uint32_t b_tx  = g.is_mask ? bm.mask_tx : bm.render_tx;
                const uint32_t b_ty  = g.is_mask ? bm.mask_ty : bm.render_ty;
                const uint32_t b_raw = g.is_mask ? bm.mask_raw : bm.render_raw;
                const int32_t  b_ox  = g.is_mask ? bm.mask_off_ox : bm.render_off_ox;
                const int32_t  b_oy  = g.is_mask ? bm.mask_off_oy : bm.render_off_oy;
                const bool same_grid = (((b_tx == 0u && b_ty == 0u) || (b_tx == tx && b_ty == ty)) && (b_raw == 0u || b_raw == def_raw) &&
                                        (!has_final_origin || (b_ox == final_ox && b_oy == final_oy)));
                if (same_grid) {
                    auto& dst = direct_overrides[real_eid];
                    for (auto& le : g.tiles) {
                        uint32_t di = 0u;
                        if (!compute_dst_idx(le, di)) {
                            if (out_stats) ++out_stats->tiles_oob_direct;
                            continue;
                        }
                        le.ov.tile_index = di;
                        dst.push_back(std::move(le.ov));
                    }
                    continue;
                }
                ClipBlockData bd{};
                bd.tiles.resize(num_tiles);
                for (uint32_t ti = 0u; ti < num_tiles; ++ti) {
                    bd.tiles[ti].tile_index = ti; bd.tiles[ti].raw_len = def_raw;
                    bd.tiles[ti].width = tw; bd.tiles[ti].height = th; bd.tiles[ti].has_data = 0u;
                }
                if (b_raw == def_raw && b_tx > 0u && b_ty > 0u) {
                    ClipBlockData src_bd{};
                    if (try_parse_src_exta(real_eid, src_bd)) {
                        const int64_t shift_x = has_final_origin ? ((static_cast<int64_t>(b_ox) - static_cast<int64_t>(final_ox)) / static_cast<int64_t>(tw)) : 0;
                        const int64_t shift_y = has_final_origin ? ((static_cast<int64_t>(b_oy) - static_cast<int64_t>(final_oy)) / static_cast<int64_t>(th)) : 0;
                        for (size_t si = 0u; si < src_bd.tiles.size(); ++si) {
                            const auto& st = src_bd.tiles[si];
                            if (st.has_data == 0u || st.compressed_blob.empty()) continue;
                            const int64_t sx = static_cast<int64_t>(si % b_tx) + shift_x;
                            const int64_t sy = static_cast<int64_t>(si / b_tx) + shift_y;
                            if (sx < 0 || sy < 0 || sx >= static_cast<int64_t>(tx) || sy >= static_cast<int64_t>(ty)) continue;
                            const uint32_t di = static_cast<uint32_t>(sy * static_cast<int64_t>(tx) + sx);
                            bd.tiles[di] = st;
                            bd.tiles[di].tile_index = di;
                        }
                    }
                }
                // F2: Replay pre-resize direct overrides onto the resized grid before post-resize live tiles,
                // and remove them from direct_overrides so the direct loop never clobbers rewritten_extas[real_eid].
                if (auto dit = direct_overrides.find(real_eid); dit != direct_overrides.end()) {
                    if (b_tx > 0u && b_ty > 0u) {
                        const int64_t shift_x = has_final_origin ? ((static_cast<int64_t>(b_ox) - static_cast<int64_t>(final_ox)) / static_cast<int64_t>(tw)) : 0;
                        const int64_t shift_y = has_final_origin ? ((static_cast<int64_t>(b_oy) - static_cast<int64_t>(final_oy)) / static_cast<int64_t>(th)) : 0;
                        for (const auto& ov : dit->second) {
                            const int64_t sx = static_cast<int64_t>(ov.tile_index % b_tx) + shift_x;
                            const int64_t sy = static_cast<int64_t>(ov.tile_index / b_tx) + shift_y;
                            if (sx < 0 || sy < 0 || sx >= static_cast<int64_t>(tx) || sy >= static_cast<int64_t>(ty)) continue;
                            if (!ov.is_empty && !ov.raw_pixels.empty() && ov.raw_pixels.size() != def_raw) {
                                if (out_stats) ++out_stats->raw_len_rejected;
                                continue;
                            }
                            const uint32_t di = static_cast<uint32_t>(sy * static_cast<int64_t>(tx) + sx);
                            auto& dt = bd.tiles[di];
                            dt.tile_index = di; dt.width = tw; dt.height = th; dt.raw_len = def_raw;
                            if (ov.is_empty || ov.raw_pixels.empty()) {
                                dt.has_data = 0u; dt.compressed_blob.clear();
                            } else {
                                dt.has_data = 1u;
                                if (!encode_tile_zlib_blob(ov.raw_pixels.data(), ov.raw_pixels.size(), dt.compressed_blob, err)) {
                                    DeleteFileW(tmp_sq.c_str()); return false;
                                }
                            }
                        }
                    }
                    direct_overrides.erase(dit);
                }
                for (const auto& le : g.tiles) {
                    uint32_t di = 0u;
                    if (!compute_dst_idx(le, di)) { if (out_stats) ++out_stats->tiles_oob_direct; continue; }
                    if (!le.ov.is_empty && !le.ov.raw_pixels.empty() && le.ov.raw_pixels.size() != def_raw) {
                        if (out_stats) ++out_stats->raw_len_rejected; continue;
                    }
                    auto& dt = bd.tiles[di];
                    dt.tile_index = di; dt.width = tw; dt.height = th; dt.raw_len = def_raw;
                    if (le.ov.is_empty || le.ov.raw_pixels.empty()) {
                        dt.has_data = 0u; dt.compressed_blob.clear();
                    } else {
                        dt.has_data = 1u;
                        if (!encode_tile_zlib_blob(le.ov.raw_pixels.data(), le.ov.raw_pixels.size(), dt.compressed_blob, err)) {
                            DeleteFileW(tmp_sq.c_str()); return false;
                        }
                    }
                }
                RewrittenExtaInfo ri{};
                ri.tw = tw; ri.th = th; ri.raw_len = def_raw; ri.uniform_raw = true;
                ri.tile_count = num_tiles;
                ri.blk_sizes = compute_clip_block_sizes(bd);
                serialize_offscreen_block_data(bd, ri.new_pay);
                ri.bd = bd;
                rewritten_extas[real_eid] = std::move(ri);
                replaced_chain_extas[real_eid] = 1u;

                const std::vector<uint8_t>* tpl_match = g.is_mask
                    ? (!tpl_attr_mask.empty() ? &tpl_attr_mask : (tpl_attr_1bpp.empty() ? nullptr : &tpl_attr_1bpp))
                    : ((is_1bit != 0u) ? ((bpp == 1u && !tpl_attr_1bit.empty()) ? &tpl_attr_1bit : nullptr) :
                       (bpp == 1u && !tpl_attr_1bpp.empty()) ? &tpl_attr_1bpp :
                       (bpp == 2u && !tpl_attr_2bpp.empty()) ? &tpl_attr_2bpp :
                       (bpp == 5u && !tpl_attr_5bpp.empty()) ? &tpl_attr_5bpp : nullptr);
                ReplaceMipChainPlan rcp{};
                rcp.mipmap_id      = g.is_mask ? bm.mask_mm : bm.render_mm;
                rcp.base_mi_id     = g.is_mask ? bm.mask_bmi : bm.render_bmi;
                rcp.base_off_id    = g.is_mask ? bm.mask_off_id : bm.render_off_id;
                rcp.mipmap_rowid   = g.is_mask ? bm.mask_mm_rowid : bm.render_mm_rowid;
                rcp.base_mi_rowid  = g.is_mask ? bm.mask_bmi_rowid : bm.render_bmi_rowid;
                rcp.base_off_rowid = g.is_mask ? bm.mask_off_rowid : bm.render_off_rowid;
                rcp.layer_id       = bm.main_id;
                rcp.canvas_id   = 1;
                rcp.is_mask     = g.is_mask;
                rcp.has_origin  = has_final_origin;
                rcp.final_ox    = final_ox;
                rcp.final_oy    = final_oy;
                rcp.new_bpp     = bpp;
                rcp.new_is_1bit = is_1bit;
                rcp.bpp_changed = (b_raw != 0u && b_raw != def_raw);
                rcp.base_attr_blob = build_clip_offscreen_attribute(off_w, off_h, tx, ty, compute_clip_block_sizes(bd), tpl_match, def_raw, tw, th, is_1bit);
                if (!build_mip_pyramid_plans(bd, off_w, off_h, tx, ty, tw, th, def_raw,
                                             g.uuid_hex, tpl_match, existing_ext_ids, rcp.lower_mips, err, is_1bit)) {
                    DeleteFileW(tmp_sq.c_str()); return false;
                }
                if (out_stats) {
                    if (b_raw != def_raw) ++out_stats->bpp_repaired;
                    out_stats->mips_rebuilt += static_cast<uint32_t>(rcp.lower_mips.size());
                }
                replace_mip_chains.push_back(std::move(rcp));
                continue;
            } else if (g.is_mask) {
                ClipBlockData bd{};
                bd.tiles.resize(num_tiles);
                for (uint32_t ti = 0u; ti < num_tiles; ++ti) {
                    bd.tiles[ti].tile_index = ti; bd.tiles[ti].raw_len = def_raw;
                    bd.tiles[ti].width = tw; bd.tiles[ti].height = th; bd.tiles[ti].has_data = 0u;
                }
                for (const auto& le : g.tiles) {
                    uint32_t di = 0u;
                    if (!compute_dst_idx(le, di)) { if (out_stats) ++out_stats->tiles_oob_synth; continue; }
                    if (!le.ov.is_empty && !le.ov.raw_pixels.empty() && le.ov.raw_pixels.size() != def_raw) {
                        if (out_stats) ++out_stats->raw_len_rejected; continue;
                    }
                    auto& dt = bd.tiles[di];
                    dt.tile_index = di; dt.width = tw; dt.height = th; dt.raw_len = def_raw;
                    if (le.ov.is_empty || le.ov.raw_pixels.empty()) {
                        dt.has_data = 0u; dt.compressed_blob.clear();
                    } else {
                        dt.has_data = 1u;
                        if (!encode_tile_zlib_blob(le.ov.raw_pixels.data(), le.ov.raw_pixels.size(), dt.compressed_blob, err)) {
                            DeleteFileW(tmp_sq.c_str()); return false;
                        }
                    }
                }
                SynthMaskPlan mp{};
                if (!build_mask_plan_from_bd(g.uuid_hex, bm.main_id, off_w, off_h, tx, ty, tw, th, def_raw, bd, mp)) {
                    DeleteFileW(tmp_sq.c_str()); return false;
                }
                synth_mask_uuids.insert(g.uuid_hex);
                synth_masks.push_back(std::move(mp));
                continue;
            }
        }

        ClipBlockData bd{};
        bd.tiles.resize(num_tiles);
        for (uint32_t ti = 0u; ti < num_tiles; ++ti) {
            bd.tiles[ti].tile_index = ti; bd.tiles[ti].raw_len = def_raw;
            bd.tiles[ti].width = tw; bd.tiles[ti].height = th; bd.tiles[ti].has_data = 0u;
        }
        for (const auto& le : g.tiles) {
            uint32_t di = 0u;
            if (!compute_dst_idx(le, di)) { if (out_stats) ++out_stats->tiles_oob_synth; continue; }
            if (!le.ov.is_empty && !le.ov.raw_pixels.empty() && le.ov.raw_pixels.size() != def_raw) {
                if (out_stats) ++out_stats->raw_len_rejected; continue;
            }
            auto& dt = bd.tiles[di];
            dt.tile_index = di; dt.width = tw; dt.height = th; dt.raw_len = def_raw;
            if (le.ov.is_empty || le.ov.raw_pixels.empty()) {
                dt.has_data = 0u; dt.compressed_blob.clear();
            } else {
                dt.has_data = 1u;
                if (!encode_tile_zlib_blob(le.ov.raw_pixels.data(), le.ov.raw_pixels.size(), dt.compressed_blob, err)) {
                    DeleteFileW(tmp_sq.c_str()); return false;
                }
            }
        }

        if (g.is_mask) {
            SynthMaskPlan mp{};
            if (!build_mask_plan_from_bd(g.uuid_hex, 0, off_w, off_h, tx, ty, tw, th, def_raw, bd, mp)) {
                DeleteFileW(tmp_sq.c_str()); return false;
            }
            synth_mask_uuids.insert(g.uuid_hex);
            synth_masks.push_back(std::move(mp));
            continue;
        }

        SynthLayerPlan plan{};
        plan.uuid_hex      = g.uuid_hex;
        plan.tree_node_idx = tnode_idx;
        plan.off_w         = off_w;
        plan.off_h         = off_h;
        plan.tiles_x       = tx;
        plan.tiles_y       = ty;
        plan.raw_len       = def_raw;
        plan.bpp           = bpp;
        plan.is_1bit_mono  = is_1bit;
        for (uint32_t salt = 0u; salt < 1024u; ++salt) {
            std::string cand = make_deterministic_clip_external_id(g.uuid_hex, false, salt);
            if (existing_ext_ids.find(cand) == existing_ext_ids.end()) {
                plan.ext_id = std::move(cand);
                existing_ext_ids[plan.ext_id] = 1u;
                break;
            }
        }
        if (plan.ext_id.size() != 40u) continue;
        const std::vector<uint8_t>* tpl_match =
            (is_1bit != 0u) ? ((bpp == 1u && !tpl_attr_1bit.empty()) ? &tpl_attr_1bit : nullptr) :
            (bpp == 1u && !tpl_attr_1bpp.empty()) ? &tpl_attr_1bpp :
            (bpp == 2u && !tpl_attr_2bpp.empty()) ? &tpl_attr_2bpp :
            (bpp == 5u && !tpl_attr_5bpp.empty()) ? &tpl_attr_5bpp : nullptr;
        const auto blk_sizes = compute_clip_block_sizes(bd);
        serialize_offscreen_block_data(bd, plan.chunk_pay);
        plan.attr_blob = build_clip_offscreen_attribute(off_w, off_h, tx, ty, blk_sizes, tpl_match, def_raw, tw, th, is_1bit);
        if (!build_mip_pyramid_plans(bd, off_w, off_h, tx, ty, tw, th, def_raw,
                                     g.uuid_hex, tpl_match, existing_ext_ids, plan.lower_mips, err, is_1bit)) {
            DeleteFileW(tmp_sq.c_str()); return false;
        }
        if (out_stats) {
            ++out_stats->synth_layers_created;
            out_stats->mips_rebuilt += static_cast<uint32_t>(plan.lower_mips.size());
        }
        make_empty_thumb(g.uuid_hex, true, 0x1000u, plan.thumb_ext_id, plan.thumb_pay, plan.thumb_attr);
        synth_render_uuids.insert(g.uuid_hex);
        synth_layers.push_back(std::move(plan));
    }

    // Synthesize intentional empty new raster layers, new folders & new empty masks present in eff_tree!
    if (eff_tree != nullptr) {
        std::vector<uint8_t> has_raster_desc(eff_tree->nodes.size(), 0u);
        for (size_t i = 0u; i < eff_tree->nodes.size(); ++i) {
            if (eff_tree->nodes[i].kind != kClipNodeRaster) continue;
            int32_t p = eff_tree->nodes[i].parent_idx;
            for (int g = 0; g < 32 && p >= 0 && static_cast<size_t>(p) < eff_tree->nodes.size(); ++g) {
                has_raster_desc[static_cast<size_t>(p)] = 1u;
                p = eff_tree->nodes[static_cast<size_t>(p)].parent_idx;
            }
        }
        for (size_t i = 0u; i < eff_tree->nodes.size(); ++i) {
            const auto& nd = eff_tree->nodes[i];
            if (nd.parent_idx < 0 || nd.uuid_hex.size() != 32u) continue;
            const bool in_base = (base_uuid_to_id.find(nd.uuid_hex) != base_uuid_to_id.end());
            if (!in_base && nd.kind == kClipNodeRaster && synth_render_uuids.find(nd.uuid_hex) == synth_render_uuids.end()) {
                const uint32_t tw = nd.r_tw ? nd.r_tw : 256u;
                const uint32_t th = nd.r_th ? nd.r_th : 256u;
                const uint32_t px_count   = tw * th;
                const uint32_t mono_plane = ((tw + 7u) / 8u) * th;
                const uint32_t raw_flag_1bit = (nd.flags & kClipNodeFlagIs1BitMono) ? 1u : 0u;
                uint32_t def_raw = nd.r_raw_len;
                if (raw_flag_1bit != 0u && mono_plane > 0u && mono_plane != px_count) {
                    if (def_raw == 0u) {
                        const uint32_t planes = ((nd.flags & kClipNodeFlagHas5dd) && nd.expr_black && nd.expr_white) ? 2u : 1u;
                        def_raw = mono_plane * planes;
                    } else if (def_raw == px_count * 1u) {
                        def_raw = mono_plane * 1u; // normalize legacy CTLT 8-bit size for 1-bit monochrome
                    } else if (def_raw == px_count * 2u) {
                        def_raw = mono_plane * 2u; // normalize legacy CTLT 8-bit size for 2-plane 1-bit monochrome
                    }
                } else if (def_raw == 0u) {
                    def_raw = px_count * ((nd.expr_index == 1) ? 1u : 5u);
                }
                const uint32_t is_1bit = (mono_plane > 0u && mono_plane != px_count &&
                                          (def_raw == mono_plane * 1u || def_raw == mono_plane * 2u)) ? 1u : 0u;
                const uint32_t tx = nd.r_tx ? nd.r_tx : ((canvas_w > 0u) ? ((canvas_w + tw - 1u) / tw) : 1u);
                const uint32_t ty = nd.r_ty ? nd.r_ty : ((canvas_h > 0u) ? ((canvas_h + th - 1u) / th) : 1u);
                const uint32_t off_w = nd.r_w ? nd.r_w : (canvas_w ? canvas_w : tx * tw);
                const uint32_t off_h = nd.r_h ? nd.r_h : (canvas_h ? canvas_h : ty * th);
                const uint64_t ntot = static_cast<uint64_t>(tx) * ty;
                if (ntot > 0ULL && ntot <= 65536ULL) {
                    ClipBlockData bd{};
                    bd.tiles.resize(static_cast<size_t>(ntot));
                    for (uint32_t ti = 0u; ti < static_cast<uint32_t>(ntot); ++ti) {
                        bd.tiles[ti].tile_index = ti; bd.tiles[ti].raw_len = def_raw;
                        bd.tiles[ti].width = tw; bd.tiles[ti].height = th; bd.tiles[ti].has_data = 0u;
                    }
                    SynthLayerPlan plan{};
                    plan.uuid_hex = nd.uuid_hex;
                    plan.tree_node_idx = static_cast<int32_t>(i);
                    plan.off_w = off_w; plan.off_h = off_h; plan.tiles_x = tx; plan.tiles_y = ty;
                    plan.raw_len = def_raw;
                    plan.bpp = (is_1bit != 0u)
                        ? ((mono_plane > 0u && def_raw % mono_plane == 0u) ? (def_raw / mono_plane) : 1u)
                        : ((px_count > 0u && def_raw % px_count == 0u) ? (def_raw / px_count) : 5u);
                    plan.is_1bit_mono = is_1bit;
                    for (uint32_t salt = 0u; salt < 1024u; ++salt) {
                        std::string cand = make_deterministic_clip_external_id(nd.uuid_hex, false, salt);
                        if (existing_ext_ids.find(cand) == existing_ext_ids.end()) {
                            plan.ext_id = std::move(cand); existing_ext_ids[plan.ext_id] = 1u; break;
                        }
                    }
                    if (plan.ext_id.size() == 40u) {
                        const std::vector<uint8_t>* tpl_match =
                            (is_1bit != 0u) ? ((plan.bpp == 1u && !tpl_attr_1bit.empty()) ? &tpl_attr_1bit : nullptr) :
                            (plan.bpp == 1u && !tpl_attr_1bpp.empty()) ? &tpl_attr_1bpp :
                            (plan.bpp == 2u && !tpl_attr_2bpp.empty()) ? &tpl_attr_2bpp :
                            (plan.bpp == 5u && !tpl_attr_5bpp.empty()) ? &tpl_attr_5bpp : nullptr;
                        serialize_offscreen_block_data(bd, plan.chunk_pay);
                        plan.attr_blob = build_clip_offscreen_attribute(off_w, off_h, tx, ty, compute_clip_block_sizes(bd), tpl_match, def_raw, tw, th, is_1bit);
                        if (!build_mip_pyramid_plans(bd, off_w, off_h, tx, ty, tw, th, def_raw, nd.uuid_hex, tpl_match, existing_ext_ids, plan.lower_mips, err, is_1bit)) {
                            DeleteFileW(tmp_sq.c_str()); return false;
                        }
                        if (out_stats) { ++out_stats->synth_layers_created; out_stats->mips_rebuilt += static_cast<uint32_t>(plan.lower_mips.size()); }
                        make_empty_thumb(nd.uuid_hex, true, 0x1000u, plan.thumb_ext_id, plan.thumb_pay, plan.thumb_attr);
                        synth_render_uuids.insert(nd.uuid_hex);
                        synth_layers.push_back(std::move(plan));
                    }
                }
            } else if (!in_base && (nd.kind == kClipNodeFolder || (nd.kind == kClipNodeAnimFolder && has_raster_desc[i]))) {
                const uint32_t tw = 256u, th = 256u, def_raw = tw * th * 5u;
                const uint32_t tx = (canvas_w > 0u) ? std::max<uint32_t>(1u, (canvas_w + tw - 1u) / tw) : 1u;
                const uint32_t ty = (canvas_h > 0u) ? std::max<uint32_t>(1u, (canvas_h + th - 1u) / th) : 1u;
                const uint32_t off_w = canvas_w ? canvas_w : tx * tw;
                const uint32_t off_h = canvas_h ? canvas_h : ty * th;
                const uint64_t ntot = static_cast<uint64_t>(tx) * ty;
                if (ntot > 0ULL && ntot <= 65536ULL) {
                    ClipBlockData bd{};
                    bd.tiles.resize(static_cast<size_t>(ntot));
                    for (uint32_t ti = 0u; ti < static_cast<uint32_t>(ntot); ++ti) {
                        bd.tiles[ti].tile_index = ti; bd.tiles[ti].raw_len = def_raw;
                        bd.tiles[ti].width = tw; bd.tiles[ti].height = th; bd.tiles[ti].has_data = 0u;
                    }
                    SynthFolderPlan fp{};
                    fp.uuid_hex = nd.uuid_hex; fp.tree_node_idx = static_cast<int32_t>(i);
                    fp.off_w = off_w; fp.off_h = off_h; fp.tiles_x = tx; fp.tiles_y = ty;
                    for (uint32_t salt = 0x7000u; salt < 0x7400u; ++salt) {
                        std::string cand = make_deterministic_clip_external_id(nd.uuid_hex, false, salt);
                        if (existing_ext_ids.find(cand) == existing_ext_ids.end()) {
                            fp.ext_id = std::move(cand); existing_ext_ids[fp.ext_id] = 1u; break;
                        }
                    }
                    if (fp.ext_id.size() == 40u) {
                        const std::vector<uint8_t>* tpl5 = tpl_attr_5bpp.empty() ? nullptr : &tpl_attr_5bpp;
                        serialize_offscreen_block_data(bd, fp.chunk_pay);
                        fp.attr_blob = build_clip_offscreen_attribute(off_w, off_h, tx, ty, compute_clip_block_sizes(bd), tpl5, def_raw, tw, th, 0u);
                        if (!build_mip_pyramid_plans(bd, off_w, off_h, tx, ty, tw, th, def_raw, nd.uuid_hex, tpl5, existing_ext_ids, fp.lower_mips, err, 0u)) {
                            DeleteFileW(tmp_sq.c_str()); return false;
                        }
                        if (out_stats) ++out_stats->synth_folders_created;
                        make_empty_thumb(nd.uuid_hex, true, 0x7400u, fp.thumb_ext_id, fp.thumb_pay, fp.thumb_attr);
                        synth_folders.push_back(std::move(fp));
                    }
                }
            }
            if ((nd.flags & kClipNodeFlagHasMaskOs) && synth_mask_uuids.find(nd.uuid_hex) == synth_mask_uuids.end()) {
                int64_t existing_lid = 0;
                if (in_base) {
                    const auto& bm = base_layers_by_id[base_uuid_to_id[nd.uuid_hex]];
                    if (bm.mask_mm > 0) continue;
                    existing_lid = bm.main_id;
                }
                const uint32_t mtw = nd.m_tw ? nd.m_tw : 256u;
                const uint32_t mth = nd.m_th ? nd.m_th : 256u;
                const uint32_t mtx = nd.m_tx ? nd.m_tx : ((canvas_w > 0u) ? std::max<uint32_t>(1u, (canvas_w + mtw - 1u) / mtw) : 1u);
                const uint32_t mty = nd.m_ty ? nd.m_ty : ((canvas_h > 0u) ? std::max<uint32_t>(1u, (canvas_h + mth - 1u) / mth) : 1u);
                const uint32_t mw  = nd.m_w  ? nd.m_w  : (canvas_w ? canvas_w : mtx * mtw);
                const uint32_t mh  = nd.m_h  ? nd.m_h  : (canvas_h ? canvas_h : mty * mth);
                const uint32_t mraw = nd.m_raw_len ? nd.m_raw_len : (mtw * mth);
                const uint64_t mntot = static_cast<uint64_t>(mtx) * mty;
                if (mntot > 0ULL && mntot <= 65536ULL) {
                    ClipBlockData mbd{};
                    mbd.tiles.resize(static_cast<size_t>(mntot));
                    for (uint32_t ti = 0u; ti < static_cast<uint32_t>(mntot); ++ti) {
                        mbd.tiles[ti].tile_index = ti; mbd.tiles[ti].raw_len = mraw;
                        mbd.tiles[ti].width = mtw; mbd.tiles[ti].height = mth; mbd.tiles[ti].has_data = 0u;
                    }
                    SynthMaskPlan mp{};
                    if (build_mask_plan_from_bd(nd.uuid_hex, existing_lid, mw, mh, mtx, mty, mtw, mth, mraw, mbd, mp)) {
                        synth_mask_uuids.insert(nd.uuid_hex);
                        synth_masks.push_back(std::move(mp));
                    }
                }
            }
        }
    }

    // Apply direct_overrides with strict raw_len validation and build rewritten_extas
    for (const auto& okv : direct_overrides) {
        if (okv.second.empty() || replaced_chain_extas.find(okv.first) != replaced_chain_extas.end()) continue;
        auto cit = chunk_by_ext_id.find(okv.first);
        if (cit == chunk_by_ext_id.end()) continue;
        const auto& c = chunks[cit->second];
        if (c.body_len < 56u) continue;
        const uint64_t pay_len = clip_be::read64(src.data() + c.src_off + 64u);
        const uint8_t* pay_ptr = src.data() + c.src_off + 72u;
        ClipBlockData bd;
        if (!parse_offscreen_block_data(pay_ptr, static_cast<size_t>(pay_len), bd, err)) {
            DeleteFileW(tmp_sq.c_str());
            return false;
        }
        uint32_t base_tw = 256u, base_th = 256u, base_raw = 0u;
        bool base_uniform = true;
        infer_block_data_tile_format(bd, base_tw, base_th, base_raw, base_uniform);
        bool touched = false;
        for (const auto& ov : okv.second) {
            if (ov.tile_index >= bd.tiles.size()) continue;
            if (!ov.is_empty && !ov.raw_pixels.empty() && base_raw > 0u && ov.raw_pixels.size() != base_raw) {
                if (out_stats) ++out_stats->raw_len_rejected;
                continue;
            }
            auto& dst_t = bd.tiles[ov.tile_index];
            dst_t.tile_index = ov.tile_index;
            if (ov.width > 0u && base_tw == 0u)   dst_t.width  = ov.width;
            if (ov.height > 0u && base_th == 0u)  dst_t.height = ov.height;
            if (ov.is_empty || ov.raw_pixels.empty()) {
                dst_t.has_data = 0u;
                dst_t.compressed_blob.clear();
            } else {
                dst_t.has_data = 1u;
                dst_t.raw_len  = static_cast<uint32_t>(ov.raw_pixels.size());
                if (base_raw == 0u) base_raw = dst_t.raw_len;
                if (!encode_tile_zlib_blob(ov.raw_pixels.data(), ov.raw_pixels.size(), dst_t.compressed_blob, err)) {
                    DeleteFileW(tmp_sq.c_str());
                    return false;
                }
            }
            touched = true;
        }
        if (!touched) continue;
        RewrittenExtaInfo ri{};
        infer_block_data_tile_format(bd, ri.tw, ri.th, ri.raw_len, ri.uniform_raw);
        ri.tile_count = static_cast<uint32_t>(bd.tiles.size());
        ri.blk_sizes  = compute_clip_block_sizes(bd);
        serialize_offscreen_block_data(bd, ri.new_pay);
        ri.bd = std::move(bd);
        rewritten_extas[okv.first] = std::move(ri);
    }

    // Regenerate lower mipmap levels for rewritten existing layers AND attach missing mips for legacy single-mip layers!
    {
        void* db_ro = nullptr;
        const std::string tmp_u8 = wide_to_utf8(tmp_sq);
        if (sq.open_v2(tmp_u8.c_str(), &db_ro, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db_ro) {
            auto has_col = [&](const char* tbl, const char* col) -> bool {
                std::string q = std::string("PRAGMA table_info(") + tbl + ");";
                void* st = nullptr;
                bool found = false;
                if (sq.prepare_v2(db_ro, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    while (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* nm = sq.column_text(st, 1);
                        if (nm && std::strcmp(reinterpret_cast<const char*>(nm), col) == 0) { found = true; break; }
                    }
                    sq.finalize(st);
                }
                return found;
            };
            const char* mip_id = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
            const char* mi_id  = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
            const char* off_id = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
            const bool has_off_lid_2 = has_col("Offscreen", "LayerId");
            const bool has_mi_lid_2  = has_col("MipmapInfo", "LayerId");
            const bool has_mm_lid_2  = has_col("Mipmap", "LayerId");
            if (mip_id && mi_id && off_id &&
                has_col("Mipmap", "BaseMipmapInfo") && has_col("MipmapInfo", "Offscreen") &&
                has_col("MipmapInfo", "NextIndex") && has_col("Offscreen", "BlockData") && has_col("Offscreen", "Attribute")) {
                auto read_off_attr = [&](int64_t off_key, int64_t want_lid, std::vector<uint8_t>& out_attr, std::string& out_eid) -> bool {
                    out_attr.clear(); out_eid.clear();
                    std::string q = std::string("SELECT CAST(BlockData AS TEXT), Attribute FROM Offscreen WHERE ") + off_id + " = ?1";
                    if (has_off_lid_2 && want_lid > 0) q += " ORDER BY CASE WHEN LayerId = ?2 THEN 0 ELSE 1 END, rowid ASC LIMIT 1;";
                    else q += " ORDER BY rowid ASC LIMIT 1;";
                    void* st = nullptr;
                    bool got = false;
                    if (sq.prepare_v2(db_ro, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                        sq.bind_int64(st, 1, off_key);
                        if (has_off_lid_2 && want_lid > 0) sq.bind_int64(st, 2, want_lid);
                        if (sq.step(st) == WinSqlite3Api::kRow) {
                            const auto* idp = sq.column_text(st, 0);
                            const auto* ab  = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 1));
                            const int   an  = sq.column_bytes(st, 1);
                            if (idp) out_eid = reinterpret_cast<const char*>(idp);
                            if (ab && an > 0) out_attr.assign(ab, ab + static_cast<size_t>(an));
                            got = !out_eid.empty();
                        }
                        sq.finalize(st);
                    }
                    return got;
                };

                if (!rewritten_extas.empty()) {
                    std::vector<std::string> base_keys;
                    base_keys.reserve(rewritten_extas.size());
                    for (const auto& kv : rewritten_extas) base_keys.push_back(kv.first);

                    for (const auto& bkey : base_keys) {
                        if (replaced_chain_extas.find(bkey) != replaced_chain_extas.end()) continue;
                        int64_t next_mi = 0, owner_lid = 0;
                        std::vector<uint8_t> base_attr;
                        std::string q = std::string("SELECT COALESCE(mi.NextIndex, 0), o.Attribute, ") +
                            (has_off_lid_2 ? "COALESCE(o.LayerId, 0)" : "0") +
                            " FROM Offscreen o "
                            "JOIN MipmapInfo mi ON mi.Offscreen = o." + off_id +
                            ((has_off_lid_2 && has_mi_lid_2) ? " AND (mi.LayerId IS NULL OR mi.LayerId = 0 OR mi.LayerId = o.LayerId)" : "") +
                            " WHERE CAST(o.BlockData AS TEXT) = ?1 LIMIT 1;";
                        void* st = nullptr;
                        if (sq.prepare_v2(db_ro, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                            sq.bind_text(st, 1, bkey.c_str(), static_cast<int>(bkey.size()), WinSqlite3Api::transient_dtor());
                            if (sq.step(st) == WinSqlite3Api::kRow) {
                                next_mi = sq.column_int64(st, 0);
                                const auto* ab = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 1));
                                const int   an = sq.column_bytes(st, 1);
                                if (ab && an > 0) base_attr.assign(ab, ab + static_cast<size_t>(an));
                                owner_lid = sq.column_int64(st, 2);
                            }
                            sq.finalize(st);
                        }
                        if (next_mi <= 0) continue;
                        const auto& base_ri = rewritten_extas[bkey];
                        ClipOffscreenAttrInfo ba{};
                        if (!parse_clip_offscreen_attribute(base_attr.data(), base_attr.size(), ba) || !ba.valid) continue;
                        if (base_ri.tw == 0u || base_ri.th == 0u || base_ri.raw_len == 0u) continue;

                        ClipBlockData cur_bd = base_ri.bd;
                        uint32_t cur_w = ba.off_w, cur_h = ba.off_h, cur_tx = ba.tiles_x, cur_ty = ba.tiles_y;
                        uint32_t cur_raw_len = base_ri.raw_len;
                        const uint32_t b_mono_plane = ((base_ri.tw + 7u) / 8u) * base_ri.th;
                        bool cur_is_1bit = (ba.is_1bit_mono != 0u) && (b_mono_plane > 0u) &&
                                           (b_mono_plane != base_ri.tw * base_ri.th) &&
                                           (base_ri.raw_len == b_mono_plane || base_ri.raw_len == b_mono_plane * 2u);
                        int64_t walk = next_mi;
                        for (int guard = 0; guard < 12 && walk > 0; ++guard) {
                            int64_t mip_off_key = 0, nxt = 0;
                            std::string mq = std::string("SELECT Offscreen, COALESCE(NextIndex, 0) FROM MipmapInfo WHERE ") + mi_id + " = ?1";
                            if (has_mi_lid_2 && owner_lid > 0) mq += " ORDER BY CASE WHEN LayerId = ?2 THEN 0 ELSE 1 END, rowid ASC LIMIT 1;";
                            else mq += " ORDER BY rowid ASC LIMIT 1;";
                            void* mst = nullptr;
                            if (sq.prepare_v2(db_ro, mq.c_str(), -1, &mst, nullptr) == WinSqlite3Api::kOk && mst) {
                                sq.bind_int64(mst, 1, walk);
                                if (has_mi_lid_2 && owner_lid > 0) sq.bind_int64(mst, 2, owner_lid);
                                if (sq.step(mst) == WinSqlite3Api::kRow) {
                                    mip_off_key = sq.column_int64(mst, 0);
                                    nxt         = sq.column_int64(mst, 1);
                                }
                                sq.finalize(mst);
                            }
                            if (mip_off_key <= 0) break;
                            std::vector<uint8_t> m_attr;
                            std::string m_eid;
                            if (!read_off_attr(mip_off_key, owner_lid, m_attr, m_eid)) break;
                            if (chunk_by_ext_id.find(m_eid) == chunk_by_ext_id.end()) break;

                            ClipBlockData down_bd;
                            uint32_t dw = 0u, dh = 0u, dtx = 0u, dty = 0u;
                            uint32_t next_raw_len = cur_raw_len;
                            std::string derr;
                            if (cur_is_1bit) {
                                if (!downsample_clip_block_data_2x_from_1bit(cur_bd, cur_w, cur_h, cur_tx, cur_ty,
                                                                             base_ri.tw, base_ri.th, cur_raw_len,
                                                                             down_bd, dw, dh, dtx, dty, next_raw_len, derr)) {
                                    break;
                                }
                                cur_is_1bit = false;
                            } else {
                                if (!downsample_clip_block_data_2x(cur_bd, cur_w, cur_h, cur_tx, cur_ty,
                                                                   base_ri.tw, base_ri.th, cur_raw_len,
                                                                   down_bd, dw, dh, dtx, dty, derr)) {
                                    break;
                                }
                            }
                            ClipOffscreenAttrInfo ma{};
                            if (parse_clip_offscreen_attribute(m_attr.data(), m_attr.size(), ma) && ma.valid &&
                                (ma.tiles_x != dtx || ma.tiles_y != dty || ma.expected_tile_bytes != next_raw_len)) {
                                break;
                            }
                            RewrittenExtaInfo mri{};
                            mri.tw          = base_ri.tw;
                            mri.th          = base_ri.th;
                            mri.raw_len     = next_raw_len;
                            mri.uniform_raw = true;
                            mri.tile_count  = static_cast<uint32_t>(down_bd.tiles.size());
                            mri.blk_sizes   = compute_clip_block_sizes(down_bd);
                            serialize_offscreen_block_data(down_bd, mri.new_pay);
                            cur_bd = std::move(down_bd);
                            cur_w = dw; cur_h = dh; cur_tx = dtx; cur_ty = dty;
                            cur_raw_len = next_raw_len;
                            rewritten_extas[m_eid] = std::move(mri);
                            if (out_stats) ++out_stats->mips_rebuilt;
                            if (nxt <= 0 || nxt == walk) break;
                            walk = nxt;
                        }
                    }
                }

                if (has_col("Layer", "LayerType") && has_col("Layer", "LayerRenderMipmap") &&
                    has_col("Mipmap", "MipmapCount")) {
                    const bool has_l_canvas = has_col("Layer", "CanvasId");
                    const bool has_l_uuid   = has_col("Layer", "LayerUuid");
                    const char* lay_id_2 = has_col("Layer", "MainId") ? "MainId" : "_PW_ID";
                    std::string sq_m =
                        std::string("SELECT m.") + mip_id + ", m.BaseMipmapInfo, l." + lay_id_2 + ", " +
                        (has_l_canvas ? "COALESCE(l.CanvasId, 1)" : "1") + ", " +
                        (has_l_uuid ? "l.LayerUuid" : "NULL") + ", " +
                        "CAST(o.BlockData AS TEXT), o.Attribute, m.rowid, mi.rowid "
                        "FROM Layer l "
                        "JOIN Mipmap m ON m." + mip_id + " = l.LayerRenderMipmap" +
                        (has_mm_lid_2 ? (std::string(" AND (m.LayerId IS NULL OR m.LayerId = 0 OR m.LayerId = l.") + lay_id_2 + ")") : "") + " "
                        "JOIN MipmapInfo mi ON mi." + mi_id + " = m.BaseMipmapInfo" +
                        (has_mi_lid_2 ? (std::string(" AND (mi.LayerId IS NULL OR mi.LayerId = 0 OR mi.LayerId = l.") + lay_id_2 + ")") : "") + " "
                        "JOIN Offscreen o ON o." + off_id + " = mi.Offscreen" +
                        (has_off_lid_2 ? (std::string(" AND (o.LayerId IS NULL OR o.LayerId = 0 OR o.LayerId = l.") + lay_id_2 + ")") : "") + " "
                        "WHERE l.LayerType = 1 AND m.MipmapCount = 1 AND COALESCE(mi.NextIndex, 0) = 0;";
                    void* mst = nullptr;
                    if (sq.prepare_v2(db_ro, sq_m.c_str(), -1, &mst, nullptr) == WinSqlite3Api::kOk && mst) {
                        while (sq.step(mst) == WinSqlite3Api::kRow) {
                            const int64_t mm_k   = sq.column_int64(mst, 0);
                            const int64_t bi_k   = sq.column_int64(mst, 1);
                            const int64_t l_k    = sq.column_int64(mst, 2);
                            const int64_t cv_k   = sq.column_int64(mst, 3);
                            const auto* eidp     = sq.column_text(mst, 5);
                            const auto* ab       = reinterpret_cast<const uint8_t*>(sq.column_blob(mst, 6));
                            const int   an       = sq.column_bytes(mst, 6);
                            const int64_t mm_rid = sq.column_int64(mst, 7);
                            const int64_t bi_rid = sq.column_int64(mst, 8);
                            if (!eidp) continue;
                            std::string eid(reinterpret_cast<const char*>(eidp));
                            std::string uhex = eid;
                            if (const auto* ut = sq.column_text(mst, 4)) {
                                std::string clean;
                                for (const char* p = reinterpret_cast<const char*>(ut); *p; ++p) {
                                    if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                                        clean.push_back(static_cast<char>((*p >= 'a' && *p <= 'f') ? (*p - 32) : *p));
                                    }
                                }
                                if (clean.size() == 32u) uhex = std::move(clean);
                            }

                            ClipBlockData l0_bd;
                            uint32_t tw = 256u, th = 256u, raw_len = 0u;
                            bool uniform = true;
                            auto rit = rewritten_extas.find(eid);
                            if (rit != rewritten_extas.end() && !rit->second.bd.tiles.empty()) {
                                l0_bd   = rit->second.bd;
                                tw      = rit->second.tw;
                                th      = rit->second.th;
                                raw_len = rit->second.raw_len;
                                uniform = rit->second.uniform_raw;
                            } else {
                                if (!try_parse_src_exta(eid, l0_bd)) continue;
                                infer_block_data_tile_format(l0_bd, tw, th, raw_len, uniform);
                            }
                            if (!uniform || tw == 0u || th == 0u || raw_len == 0u) continue;
                            uint32_t off_w = tw, off_h = th, tx = 1u, ty = 1u;
                            std::vector<uint8_t> orig_attr;
                            if (ab && an > 0) orig_attr.assign(ab, ab + static_cast<size_t>(an));
                            ClipOffscreenAttrInfo ai{};
                            if (parse_clip_offscreen_attribute(orig_attr.data(), orig_attr.size(), ai) && ai.valid &&
                                static_cast<uint64_t>(ai.tiles_x) * ai.tiles_y == l0_bd.tiles.size()) {
                                off_w = ai.off_w; off_h = ai.off_h; tx = ai.tiles_x; ty = ai.tiles_y;
                            } else {
                                tx = static_cast<uint32_t>(l0_bd.tiles.size());
                                ty = 1u;
                                off_w = tx * tw;
                                off_h = ty * th;
                            }
                            if (tx <= 1u && ty <= 1u) continue;
                            if (replaced_chain_extas.find(eid) != replaced_chain_extas.end()) continue;
                            ExtraMipAttachPlan emp{};
                            emp.mipmap_id     = mm_k;
                            emp.base_mi_id    = bi_k;
                            emp.mipmap_rowid  = mm_rid;
                            emp.base_mi_rowid = bi_rid;
                            emp.layer_id      = l_k;
                            emp.canvas_id     = cv_k;
                            std::string perr;
                            const std::vector<uint8_t>* pass_tpl = orig_attr.empty() ? nullptr : &orig_attr;
                            const uint32_t emp_is_1bit = ai.valid ? ai.is_1bit_mono : 0u;
                            if (build_mip_pyramid_plans(l0_bd, off_w, off_h, tx, ty, tw, th, raw_len,
                                                        uhex, pass_tpl, existing_ext_ids, emp.lower_mips, perr, emp_is_1bit) &&
                                !emp.lower_mips.empty()) {
                                if (out_stats) out_stats->mips_rebuilt += static_cast<uint32_t>(emp.lower_mips.size());
                                extra_mip_attaches.push_back(std::move(emp));
                            }
                        }
                        sq.finalize(mst);
                    }
                }
            }
            sq.close_v2(db_ro);
        }
    }

    // Assemble output buffer: CSFCHUNK header (24B) + CHNKHead + CHNKExta(s) + new CHNKExta(s) + updated CHNKSQLi + CHNKFoot
    std::vector<uint8_t> out;
    out.reserve(src.size() + 256u * 1024u);
    out.insert(out.end(), src.begin(), src.begin() + 24); // CSFCHUNK (total_file_size backpatched at end)

    std::unordered_map<std::string, uint64_t> new_exta_offsets;
    for (size_t ci = 0; ci < chunks.size(); ++ci) {
        const auto& c = chunks[ci];
        if (std::memcmp(c.tag, "CHNKSQLi", 8) == 0 || std::memcmp(c.tag, "CHNKFoot", 8) == 0) {
            continue; // written at end after ExternalChunk.Offset updates
        }

        const uint64_t new_chunk_off = out.size();
        if (std::memcmp(c.tag, "CHNKExta", 8) == 0 && !c.ext_id.empty()) {
            new_exta_offsets[c.ext_id] = new_chunk_off;
            auto rit = rewritten_extas.find(c.ext_id);
            if (rit != rewritten_extas.end()) {
                const auto& new_pay = rit->second.new_pay;
                out.insert(out.end(), c.tag, c.tag + 8);
                clip_be::append64(out, static_cast<uint64_t>(new_pay.size()) + 56u);
                clip_be::append64(out, 40u);
                out.insert(out.end(), c.ext_id.begin(), c.ext_id.end());
                clip_be::append64(out, static_cast<uint64_t>(new_pay.size()));
                out.insert(out.end(), new_pay.begin(), new_pay.end());
                continue;
            }
        }

        // Copy untouched chunk verbatim
        out.insert(out.end(), src.begin() + static_cast<ptrdiff_t>(c.src_off),
                   src.begin() + static_cast<ptrdiff_t>(c.src_off + 16u + c.body_len));
    }

    // Append synthesized CHNKExta chunks for any newly created live layers!
    static constexpr char kExtaTag[8] = { 'C','H','N','K','E','x','t','a' };
    auto append_new_exta = [&](const std::string& eid, const std::vector<uint8_t>& pay) {
        const uint64_t off_pos = out.size();
        new_exta_offsets[eid] = off_pos;
        out.insert(out.end(), kExtaTag, kExtaTag + 8);
        clip_be::append64(out, static_cast<uint64_t>(pay.size()) + 56u);
        clip_be::append64(out, 40u);
        out.insert(out.end(), eid.begin(), eid.end());
        clip_be::append64(out, static_cast<uint64_t>(pay.size()));
        out.insert(out.end(), pay.begin(), pay.end());
    };
    for (const auto& sl : synth_layers) {
        append_new_exta(sl.ext_id, sl.chunk_pay);
        for (const auto& mp : sl.lower_mips) append_new_exta(mp.ext_id, mp.chunk_pay);
        if (!sl.thumb_ext_id.empty() && !sl.thumb_pay.empty()) append_new_exta(sl.thumb_ext_id, sl.thumb_pay);
    }
    for (const auto& sf : synth_folders) {
        append_new_exta(sf.ext_id, sf.chunk_pay);
        for (const auto& mp : sf.lower_mips) append_new_exta(mp.ext_id, mp.chunk_pay);
        if (!sf.thumb_ext_id.empty() && !sf.thumb_pay.empty()) append_new_exta(sf.thumb_ext_id, sf.thumb_pay);
    }
    for (const auto& sm : synth_masks) {
        append_new_exta(sm.ext_id, sm.chunk_pay);
        for (const auto& mp : sm.lower_mips) append_new_exta(mp.ext_id, mp.chunk_pay);
        if (!sm.thumb_ext_id.empty() && !sm.thumb_pay.empty()) append_new_exta(sm.thumb_ext_id, sm.thumb_pay);
    }
    for (const auto& rc : replace_mip_chains) {
        for (const auto& mp : rc.lower_mips) append_new_exta(mp.ext_id, mp.chunk_pay);
    }
    for (const auto& emp : extra_mip_attaches) {
        for (const auto& mp : emp.lower_mips) {
            append_new_exta(mp.ext_id, mp.chunk_pay);
        }
    }

    // Update ExternalChunk.Offset + insert synthesized Layer/Mipmap/Offscreen rows + update CanvasPreview in CHNKSQLi!
    {
        void* db = nullptr;
        const std::string tmp_u8 = wide_to_utf8(tmp_sq);
        if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRW, nullptr) != WinSqlite3Api::kOk || !db) {
            DeleteFileW(tmp_sq.c_str());
            err = "Failed to open extracted CHNKSQLi for Offset update";
            return false;
        }
        sq.exec(db, "PRAGMA journal_mode=DELETE; BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
        void* st = nullptr;
        bool sql_ok = (sq.prepare_v2(db, "UPDATE ExternalChunk SET Offset = ?1 WHERE CAST(ExternalID AS TEXT) = ?2;", -1, &st, nullptr) == WinSqlite3Api::kOk && st);
        if (sql_ok) {
            for (const auto& kv : new_exta_offsets) {
                sq.reset(st);
                if (sq.clear_bindings) sq.clear_bindings(st);
                sq.bind_int64(st, 1, static_cast<int64_t>(kv.second));
                sq.bind_text(st, 2, kv.first.c_str(), static_cast<int>(kv.first.size()), WinSqlite3Api::transient_dtor());
                if (sq.step(st) != WinSqlite3Api::kDone) {
                    sql_ok = false;
                    break;
                }
            }
            sq.finalize(st);
        }

        // Repair Offscreen.Attribute (format + BlockSize) + Layer color type, attach missing mips, and insert synth layers!
        if (sql_ok) {
            auto get_cols = [&](const char* tbl) -> std::vector<std::string> {
                std::vector<std::string> cols;
                std::string q = std::string("PRAGMA table_info(") + tbl + ");";
                void* qst = nullptr;
                if (sq.prepare_v2(db, q.c_str(), -1, &qst, nullptr) == WinSqlite3Api::kOk && qst) {
                    while (sq.step(qst) == WinSqlite3Api::kRow) {
                        if (const auto* nm = sq.column_text(qst, 1)) cols.emplace_back(reinterpret_cast<const char*>(nm));
                    }
                    sq.finalize(qst);
                }
                return cols;
            };
            auto has_c = [](const std::vector<std::string>& cols, const char* name) -> bool {
                for (const auto& c : cols) if (c == name) return true;
                return false;
            };

            const auto layer_cols = get_cols("Layer");
            const auto mip_cols   = get_cols("Mipmap");
            const auto mi_cols    = get_cols("MipmapInfo");
            const auto off_cols   = get_cols("Offscreen");
            const auto th_cols    = get_cols("LayerThumbnail");
            const auto cv_cols    = get_cols("Canvas");
            const bool use_main_id = has_c(layer_cols, "MainId") && has_c(mip_cols, "MainId") &&
                                     has_c(mi_cols, "MainId") && has_c(off_cols, "MainId");
            const char* off_pk = has_c(off_cols, "MainId") ? "MainId" : (has_c(off_cols, "_PW_ID") ? "_PW_ID" : nullptr);
            const char* mi_pk  = has_c(mi_cols, "MainId")  ? "MainId" : (has_c(mi_cols, "_PW_ID")  ? "_PW_ID" : nullptr);
            const char* mip_pk = has_c(mip_cols, "MainId") ? "MainId" : (has_c(mip_cols, "_PW_ID") ? "_PW_ID" : nullptr);
            const char* lay_pk = has_c(layer_cols, "MainId") ? "MainId" : (has_c(layer_cols, "_PW_ID") ? "_PW_ID" : nullptr);

            // A) Self-repair & BlockSize patch ALL Offscreen rows whose BlockData is a BlockDataBeginChunk CHNKExta
            //    Always target by SQLite rowid so even colliding MainIds can never clobber sibling rows!
            if (off_pk && has_c(off_cols, "Attribute") && has_c(off_cols, "BlockData")) {
                struct AttrFix {
                    int64_t              off_rowid = 0;
                    int64_t              layer_id  = 0;
                    uint32_t             new_bpp   = 0u;
                    bool                 is_1bit   = false;
                    bool                 bpp_chg   = false;
                    bool                 is_mask_o = false;
                    std::vector<uint8_t> new_attr;
                };
                std::unordered_set<std::string> mask_ext_ids;
                for (const auto& kv : base_layers_by_id) {
                    if (!kv.second.mask_ext_id.empty()) mask_ext_ids.insert(kv.second.mask_ext_id);
                }
                for (const auto& sm : synth_masks) {
                    if (!sm.ext_id.empty()) mask_ext_ids.insert(sm.ext_id);
                }
                // F11: Also collect ALL lower mask mip levels (L0..L6) by walking LayerLayerMaskMipmap chains!
                const auto mm_cols_f11 = get_cols("Mipmap");
                const auto mmi_cols_f11 = get_cols("MipmapInfo");
                if (has_c(layer_cols, "LayerLayerMaskMipmap") && has_c(mm_cols_f11, "BaseMipmapInfo") &&
                    has_c(mmi_cols_f11, "Offscreen") && has_c(mmi_cols_f11, "NextIndex")) {
                    void* mst = nullptr;
                    const char* mq =
                        "SELECT l.MainId, m.BaseMipmapInfo FROM Layer l "
                        "JOIN Mipmap m ON m.MainId = l.LayerLayerMaskMipmap "
                        "WHERE l.LayerLayerMaskMipmap IS NOT NULL AND l.LayerLayerMaskMipmap > 0;";
                    std::vector<std::pair<int64_t, int64_t>> mask_roots;
                    if (sq.prepare_v2(db, mq, -1, &mst, nullptr) == WinSqlite3Api::kOk && mst) {
                        while (sq.step(mst) == WinSqlite3Api::kRow) {
                            mask_roots.emplace_back(sq.column_int64(mst, 0), sq.column_int64(mst, 1));
                        }
                        sq.finalize(mst);
                    }
                    void* wst = nullptr;
                    const char* wq =
                        "SELECT mi.NextIndex, CAST(o.BlockData AS TEXT) FROM MipmapInfo mi "
                        "JOIN Offscreen o ON o.MainId = mi.Offscreen AND (o.LayerId = ?2 OR o.LayerId IS NULL) "
                        "WHERE mi.MainId = ?1 AND (mi.LayerId = ?2 OR mi.LayerId IS NULL) LIMIT 1;";
                    if (!mask_roots.empty() && sq.prepare_v2(db, wq, -1, &wst, nullptr) == WinSqlite3Api::kOk && wst) {
                        for (const auto& mr : mask_roots) {
                            int64_t cur_mi = mr.second;
                            for (int lv = 0; lv < 16 && cur_mi > 0; ++lv) {
                                sq.reset(wst);
                                if (sq.clear_bindings) sq.clear_bindings(wst);
                                sq.bind_int64(wst, 1, cur_mi);
                                sq.bind_int64(wst, 2, mr.first);
                                if (sq.step(wst) != WinSqlite3Api::kRow) break;
                                const int64_t nxt = sq.column_int64(wst, 0);
                                const auto* mp = sq.column_text(wst, 1);
                                if (mp && mp[0]) mask_ext_ids.insert(reinterpret_cast<const char*>(mp));
                                if (nxt <= 0 || nxt == cur_mi) break;
                                cur_mi = nxt;
                            }
                        }
                        sq.finalize(wst);
                    }
                }
                std::vector<AttrFix> attr_fixes;
                const bool has_off_lid = has_c(off_cols, "LayerId");
                std::string aq = std::string("SELECT rowid, ") +
                    (has_off_lid ? "COALESCE(LayerId, 0)" : "0") +
                    ", CAST(BlockData AS TEXT), Attribute FROM Offscreen WHERE length(Attribute) >= 160;";
                void* ast = nullptr;
                if (sq.prepare_v2(db, aq.c_str(), -1, &ast, nullptr) == WinSqlite3Api::kOk && ast) {
                    while (sq.step(ast) == WinSqlite3Api::kRow) {
                        const int64_t ok_rid = sq.column_int64(ast, 0);
                        const int64_t lid    = sq.column_int64(ast, 1);
                        const auto* idp      = sq.column_text(ast, 2);
                        const auto* ab       = reinterpret_cast<const uint8_t*>(sq.column_blob(ast, 3));
                        const int   an       = sq.column_bytes(ast, 3);
                        if (!idp || !ab || an < 160) continue;
                        std::string eid(reinterpret_cast<const char*>(idp));

                        uint32_t tw = 0u, th = 0u, raw_len = 0u, tile_cnt = 0u;
                        bool uniform = true;
                        std::vector<uint32_t> blk_sizes;
                        auto rit = rewritten_extas.find(eid);
                        if (rit != rewritten_extas.end()) {
                            tw        = rit->second.tw;
                            th        = rit->second.th;
                            raw_len   = rit->second.raw_len;
                            uniform   = rit->second.uniform_raw;
                            tile_cnt  = rit->second.tile_count;
                            blk_sizes = rit->second.blk_sizes;
                        } else {
                            ClipBlockData src_bd;
                            if (!try_parse_src_exta(eid, src_bd)) continue;
                            infer_block_data_tile_format(src_bd, tw, th, raw_len, uniform);
                            tile_cnt  = static_cast<uint32_t>(src_bd.tiles.size());
                            blk_sizes = compute_clip_block_sizes(src_bd);
                        }
                        if (replaced_chain_extas.find(eid) != replaced_chain_extas.end()) continue;
                        if (!uniform || tw == 0u || th == 0u || raw_len == 0u || tile_cnt == 0u) continue;

                        std::vector<uint8_t> orig_attr(ab, ab + static_cast<size_t>(an));
                        ClipOffscreenAttrInfo ai{};
                        const bool parsed_ok = parse_clip_offscreen_attribute(orig_attr.data(), orig_attr.size(), ai) && ai.valid;
                        const bool grid_bad  = !parsed_ok || (static_cast<uint64_t>(ai.tiles_x) * ai.tiles_y != tile_cnt);
                        const bool bpp_bad   = !parsed_ok || (ai.expected_tile_bytes != raw_len);
                        const bool blk_bad   = !parsed_ok || (ai.block_sizes != blk_sizes);
                        if (!grid_bad && !bpp_bad && !blk_bad) continue;

                        uint32_t eff_tx = (!grid_bad && ai.tiles_x > 0u) ? ai.tiles_x : tile_cnt;
                        uint32_t eff_ty = (!grid_bad && ai.tiles_y > 0u) ? ai.tiles_y : 1u;
                        uint32_t eff_w  = (!grid_bad && ai.off_w > 0u)   ? ai.off_w   : (eff_tx * tw);
                        uint32_t eff_h  = (!grid_bad && ai.off_h > 0u)   ? ai.off_h   : (eff_ty * th);

                        AttrFix fx{};
                        fx.off_rowid = ok_rid;
                        fx.layer_id  = lid;
                        const uint32_t px_cnt    = tw * th;
                        const uint32_t mono_pln  = ((tw + 7u) / 8u) * th;
                        fx.is_1bit   = (mono_pln > 0u && mono_pln != px_cnt &&
                                        (raw_len == mono_pln * 1u || raw_len == mono_pln * 2u));
                        fx.new_bpp   = fx.is_1bit
                            ? ((mono_pln > 0u && raw_len % mono_pln == 0u) ? (raw_len / mono_pln) : 1u)
                            : ((px_cnt > 0u && raw_len % px_cnt == 0u) ? (raw_len / px_cnt) : 5u);
                        fx.bpp_chg   = bpp_bad;
                        fx.is_mask_o = (mask_ext_ids.find(eid) != mask_ext_ids.end());
                        fx.new_attr  = build_clip_offscreen_attribute(eff_w, eff_h, eff_tx, eff_ty, blk_sizes, &orig_attr, raw_len, tw, th, fx.is_1bit ? 1u : 0u);
                        attr_fixes.push_back(std::move(fx));
                        if (out_stats) {
                            if (bpp_bad) ++out_stats->bpp_repaired;
                            if (blk_bad && !bpp_bad) ++out_stats->blksize_patched;
                        }
                    }
                    sq.finalize(ast);
                }
                if (!attr_fixes.empty()) {
                    void* ust = nullptr;
                    if (sq.prepare_v2(db, "UPDATE Offscreen SET Attribute = ?1 WHERE rowid = ?2;", -1, &ust, nullptr) == WinSqlite3Api::kOk && ust) {
                        for (const auto& fx : attr_fixes) {
                            sq.reset(ust);
                            if (sq.clear_bindings) sq.clear_bindings(ust);
                            sq.bind_blob(ust, 1, fx.new_attr.data(), static_cast<int>(fx.new_attr.size()), WinSqlite3Api::transient_dtor());
                            sq.bind_int64(ust, 2, fx.off_rowid);
                            if (sq.step(ust) != WinSqlite3Api::kDone) { sql_ok = false; break; }
                        }
                        sq.finalize(ust);
                    } else {
                        sql_ok = false;
                    }
                    if (sql_ok && lay_pk && has_c(layer_cols, "LayerColorTypeIndex")) {
                        const bool has_wc = has_c(layer_cols, "LayerColorTypeWhiteChecked");
                        for (const auto& fx : attr_fixes) {
                            if (!fx.bpp_chg || fx.is_mask_o || fx.layer_id <= 0) continue;
                            const int ctype = fx.is_1bit ? 2 : ((fx.new_bpp == 1u || fx.new_bpp == 2u) ? 1 : 0);
                            const int wchk  = (fx.new_bpp == 1u) ? 0 : 1;
                            std::string lq = std::string("UPDATE Layer SET LayerColorTypeIndex = ") + std::to_string(ctype) +
                                (has_wc ? (", LayerColorTypeWhiteChecked = " + std::to_string(wchk)) : "") +
                                " WHERE " + lay_pk + " = " + std::to_string(fx.layer_id) + ";";
                            sq.exec(db, lq.c_str(), nullptr, nullptr, nullptr);
                        }
                    }
                }
            }

            // A2) Unconditional self-repair for invalid non-positive dynamic PropBag FK/ruler columns
            //     and dangling SpecialRulerManager FKs (fixes already-recovered .clip files cleanly).
            if (sql_ok && !layer_cols.empty()) {
                auto a2_count = [&](const std::string& q) -> int64_t {
                    int64_t cnt = 0;
                    void* qs = nullptr;
                    if (sq.prepare_v2(db, q.c_str(), -1, &qs, nullptr) == WinSqlite3Api::kOk && qs) {
                        if (sq.step(qs) == WinSqlite3Api::kRow) cnt = sq.column_int64(qs, 0);
                        sq.finalize(qs);
                    }
                    return cnt;
                };
                for (const char* col : kNullableDynamicLayerFkCols) {
                    if (!sql_ok || !has_c(layer_cols, col)) continue;
                    const std::string where = std::string(col) + " IS NOT NULL AND " + col + " <= 0;";
                    const int64_t cnt = a2_count(std::string("SELECT COUNT(*) FROM Layer WHERE ") + where);
                    if (cnt > 0) {
                        const std::string uq = std::string("UPDATE Layer SET ") + col + " = NULL WHERE " + where;
                        if (sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
                            sql_ok = false;
                            break;
                        }
                        if (out_stats) out_stats->layer_fks_repaired += static_cast<uint32_t>(cnt);
                    }
                }
                if (sql_ok && has_c(layer_cols, "SpecialRulerManager")) {
                    const auto srm_cols = get_cols("SpecialRulerManager");
                    if (has_c(srm_cols, "MainId")) {
                        static constexpr const char* kDangWhere =
                            "SpecialRulerManager IS NOT NULL AND SpecialRulerManager NOT IN (SELECT MainId FROM SpecialRulerManager);";
                        const int64_t cnt = a2_count(std::string("SELECT COUNT(*) FROM Layer WHERE ") + kDangWhere);
                        if (cnt > 0) {
                            const std::string uq = std::string("UPDATE Layer SET SpecialRulerManager = NULL WHERE ") + kDangWhere;
                            if (sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
                                sql_ok = false;
                            } else if (out_stats) {
                                out_stats->layer_fks_repaired += static_cast<uint32_t>(cnt);
                            }
                        }
                    }
                }
            }

            if (sql_ok && (!synth_layers.empty() || !synth_folders.empty() || !synth_masks.empty() || !extra_mip_attaches.empty() || !replace_mip_chains.empty() || eff_tree != nullptr)) {
                int64_t next_main_id = 1;
                auto bump_max = [&](const char* tbl, const char* col) {
                    std::string q = std::string("SELECT COALESCE(MAX(") + col + "), 0) FROM " + tbl + ";";
                    void* qst = nullptr;
                    if (sq.prepare_v2(db, q.c_str(), -1, &qst, nullptr) == WinSqlite3Api::kOk && qst) {
                        if (sq.step(qst) == WinSqlite3Api::kRow) {
                            const int64_t mx = sq.column_int64(qst, 0);
                            if (mx + 1 > next_main_id) next_main_id = mx + 1;
                        }
                        sq.finalize(qst);
                    }
                };
                if (use_main_id) {
                    bump_max("Layer", "MainId");
                    bump_max("Mipmap", "MainId");
                    bump_max("MipmapInfo", "MainId");
                    bump_max("Offscreen", "MainId");
                    if (has_c(th_cols, "MainId")) bump_max("LayerThumbnail", "MainId");
                    const auto es_cols = get_cols("ElemScheme");
                    if (has_c(es_cols, "TableName") && has_c(es_cols, "MaxIndex")) {
                        void* est = nullptr;
                        if (sq.prepare_v2(db, "SELECT COALESCE(MAX(MaxIndex), 0) FROM ElemScheme WHERE TableName IN ('Layer','Mipmap','MipmapInfo','Offscreen','LayerThumbnail');", -1, &est, nullptr) == WinSqlite3Api::kOk && est) {
                            if (sq.step(est) == WinSqlite3Api::kRow) {
                                const int64_t mx = sq.column_int64(est, 0);
                                if (mx + 1 > next_main_id) next_main_id = mx + 1;
                            }
                            sq.finalize(est);
                        }
                    }
                } else {
                    bump_max("Layer", "_PW_ID");
                    bump_max("Mipmap", "_PW_ID");
                    bump_max("MipmapInfo", "_PW_ID");
                    bump_max("Offscreen", "_PW_ID");
                }

                int64_t canvas_id = 1, root_folder_id = 0;
                if (!cv_cols.empty()) {
                    std::string cq = std::string("SELECT ") +
                        (has_c(cv_cols, "MainId") ? "COALESCE(MainId, 1)" : "1") + ", " +
                        (has_c(cv_cols, "CanvasRootFolder") ? "COALESCE(CanvasRootFolder, 0)" : "0") +
                        " FROM Canvas LIMIT 1;";
                    void* cst = nullptr;
                    if (sq.prepare_v2(db, cq.c_str(), -1, &cst, nullptr) == WinSqlite3Api::kOk && cst) {
                        if (sq.step(cst) == WinSqlite3Api::kRow) {
                            canvas_id      = sq.column_int64(cst, 0);
                            root_folder_id = sq.column_int64(cst, 1);
                        }
                        sq.finalize(cst);
                    }
                }

                int64_t tpl_thumb_pwid = 0;
                if (has_c(th_cols, "_PW_ID")) {
                    if (has_c(th_cols, "ThumbnailUseDrawColor")) {
                        void* tst = nullptr;
                        if (sq.prepare_v2(db, "SELECT _PW_ID FROM LayerThumbnail WHERE COALESCE(ThumbnailUseDrawColor, 0) = 0 LIMIT 1;", -1, &tst, nullptr) == WinSqlite3Api::kOk && tst) {
                            if (sq.step(tst) == WinSqlite3Api::kRow) tpl_thumb_pwid = sq.column_int64(tst, 0);
                            sq.finalize(tst);
                        }
                    }
                    if (tpl_thumb_pwid == 0) {
                        void* tst = nullptr;
                        if (sq.prepare_v2(db, "SELECT _PW_ID FROM LayerThumbnail LIMIT 1;", -1, &tst, nullptr) == WinSqlite3Api::kOk && tst) {
                            if (sq.step(tst) == WinSqlite3Api::kRow) tpl_thumb_pwid = sq.column_int64(tst, 0);
                            sq.finalize(tst);
                        }
                    }
                }
                auto build_thumb_insert_sql = [&](int64_t t_id, int64_t l_id, int64_t t_off_id,
                                                  bool use_dc, uint32_t dmr, uint32_t dmg, uint32_t dmb,
                                                  uint32_t dsr, uint32_t dsg, uint32_t dsb,
                                                  int ctype, int cblk, int cwht) -> std::string {
                    std::string ins_c, sel_c;
                    for (const auto& c : th_cols) {
                        if (c == "_PW_ID") continue;
                        if (!ins_c.empty()) { ins_c += ","; sel_c += ","; }
                        ins_c += c;
                        if (c == "MainId")                              sel_c += std::to_string(t_id);
                        else if (c == "CanvasId")                       sel_c += std::to_string(canvas_id);
                        else if (c == "LayerId")                        sel_c += std::to_string(l_id);
                        else if (c == "ThumbnailOffscreen")             sel_c += std::to_string(t_off_id);
                        else if (c.find("NeedRefresh") != std::string::npos) sel_c += "5";
                        else if (c == "ThumbnailFixMode")               sel_c += "-1";
                        else if (c == "ThumbnailUseDrawColor")          sel_c += (use_dc ? "1" : "0");
                        else if (c == "ThumbnailMainColorRed")          sel_c += (use_dc ? std::to_string(dmr) : "0");
                        else if (c == "ThumbnailMainColorGreen")        sel_c += (use_dc ? std::to_string(dmg) : "0");
                        else if (c == "ThumbnailMainColorBlue")         sel_c += (use_dc ? std::to_string(dmb) : "0");
                        else if (c == "ThumbnailSubColorRed")           sel_c += (use_dc ? std::to_string(dsr) : "0");
                        else if (c == "ThumbnailSubColorGreen")         sel_c += (use_dc ? std::to_string(dsg) : "0");
                        else if (c == "ThumbnailSubColorBlue")          sel_c += (use_dc ? std::to_string(dsb) : "0");
                        else if (c == "ThumbnailColorTypeIndex")        sel_c += std::to_string(ctype);
                        else if (c == "ThumbnailColorTypeBlack")        sel_c += std::to_string(cblk);
                        else if (c == "ThumbnailColorTypeWhite")        sel_c += std::to_string(cwht);
                        else sel_c += c;
                    }
                    return "INSERT INTO LayerThumbnail(" + ins_c + ") SELECT " + sel_c +
                           " FROM LayerThumbnail WHERE _PW_ID = " + std::to_string(tpl_thumb_pwid) + ";";
                };

                auto insert_external_chunk = [&](const std::string& eid) -> bool {
                    auto oit = new_exta_offsets.find(eid);
                    if (oit == new_exta_offsets.end()) return false;
                    void* est = nullptr;
                    if (sq.prepare_v2(db, "INSERT INTO ExternalChunk(ExternalID, Offset) VALUES(?1, ?2);", -1, &est, nullptr) != WinSqlite3Api::kOk || !est) {
                        return false;
                    }
                    sq.bind_blob(est, 1, eid.data(), static_cast<int>(eid.size()), WinSqlite3Api::transient_dtor());
                    sq.bind_int64(est, 2, static_cast<int64_t>(oit->second));
                    const bool ok_i = (sq.step(est) == WinSqlite3Api::kDone);
                    sq.finalize(est);
                    return ok_i;
                };

                auto insert_offscreen = [&](int64_t id_val, int64_t cv_id, int64_t layer_id, const std::vector<uint8_t>& attr, const std::string& eid) -> bool {
                    std::string cols_s, vals_s;
                    int b_attr = 0, b_bd = 0, next_b = 1;
                    auto add_lit = [&](const char* cn, const std::string& expr) {
                        if (!cols_s.empty()) { cols_s += ","; vals_s += ","; }
                        cols_s += cn; vals_s += expr;
                    };
                    if (use_main_id) add_lit("MainId", std::to_string(id_val));
                    else if (has_c(off_cols, "_PW_ID")) add_lit("_PW_ID", std::to_string(id_val));
                    if (has_c(off_cols, "CanvasId")) add_lit("CanvasId", std::to_string(cv_id));
                    if (has_c(off_cols, "LayerId"))  add_lit("LayerId",  std::to_string(layer_id));
                    if (has_c(off_cols, "Attribute")) { b_attr = next_b++; add_lit("Attribute", "?" + std::to_string(b_attr)); }
                    if (has_c(off_cols, "BlockData")) { b_bd   = next_b++; add_lit("BlockData", "?" + std::to_string(b_bd)); }
                    std::string sql = "INSERT INTO Offscreen(" + cols_s + ") VALUES(" + vals_s + ");";
                    void* ost = nullptr;
                    if (sq.prepare_v2(db, sql.c_str(), -1, &ost, nullptr) != WinSqlite3Api::kOk || !ost) return false;
                    if (b_attr > 0) sq.bind_blob(ost, b_attr, attr.data(), static_cast<int>(attr.size()), WinSqlite3Api::transient_dtor());
                    if (b_bd > 0)   sq.bind_blob(ost, b_bd,   eid.data(),  static_cast<int>(eid.size()),  WinSqlite3Api::transient_dtor());
                    const bool ok_i = (sq.step(ost) == WinSqlite3Api::kDone);
                    sq.finalize(ost);
                    return ok_i;
                };

                auto insert_mipmap_info = [&](int64_t mi_val, int64_t cv_id, int64_t layer_id, double scale, int64_t off_val, int64_t next_val) -> bool {
                    std::string cols_s, vals_s;
                    auto add_lit = [&](const char* cn, const std::string& expr) {
                        if (!cols_s.empty()) { cols_s += ","; vals_s += ","; }
                        cols_s += cn; vals_s += expr;
                    };
                    if (use_main_id) add_lit("MainId", std::to_string(mi_val));
                    else if (has_c(mi_cols, "_PW_ID")) add_lit("_PW_ID", std::to_string(mi_val));
                    if (has_c(mi_cols, "CanvasId"))  add_lit("CanvasId",  std::to_string(cv_id));
                    if (has_c(mi_cols, "LayerId"))   add_lit("LayerId",   std::to_string(layer_id));
                    char sbuf[32]{};
                    std::snprintf(sbuf, sizeof(sbuf), "%.6g", scale);
                    if (has_c(mi_cols, "ThisScale")) add_lit("ThisScale", sbuf);
                    if (has_c(mi_cols, "Offscreen")) add_lit("Offscreen", std::to_string(off_val));
                    if (has_c(mi_cols, "NextIndex")) add_lit("NextIndex", std::to_string(next_val));
                    std::string sql = "INSERT INTO MipmapInfo(" + cols_s + ") VALUES(" + vals_s + ");";
                    return sq.exec(db, sql.c_str(), nullptr, nullptr, nullptr) == WinSqlite3Api::kOk;
                };

                // B) Attach rebuilt lower mipmap levels onto legacy single-mip layers
                for (const auto& emp : extra_mip_attaches) {
                    if (emp.lower_mips.empty() || !mi_pk || !mip_pk) continue;
                    std::vector<int64_t> mi_ids, off_ids;
                    mi_ids.reserve(emp.lower_mips.size());
                    off_ids.reserve(emp.lower_mips.size());
                    for (size_t li = 0u; li < emp.lower_mips.size(); ++li) {
                        mi_ids.push_back(next_main_id++);
                        off_ids.push_back(next_main_id++);
                    }
                    for (size_t li = 0u; li < emp.lower_mips.size(); ++li) {
                        const auto& mp = emp.lower_mips[li];
                        const int64_t nxt = (li + 1u < mi_ids.size()) ? mi_ids[li + 1u] : 0;
                        if (!insert_external_chunk(mp.ext_id) ||
                            !insert_offscreen(off_ids[li], emp.canvas_id, emp.layer_id, mp.attr_blob, mp.ext_id) ||
                            !insert_mipmap_info(mi_ids[li], emp.canvas_id, emp.layer_id, mp.scale, off_ids[li], nxt)) {
                            sql_ok = false; break;
                        }
                    }
                    if (!sql_ok) break;
                    std::string umi = std::string("UPDATE MipmapInfo SET NextIndex = ") + std::to_string(mi_ids[0]) +
                                      (emp.base_mi_rowid > 0 ? (" WHERE rowid = " + std::to_string(emp.base_mi_rowid) + ";")
                                                             : (" WHERE " + std::string(mi_pk) + " = " + std::to_string(emp.base_mi_id) + ";"));
                    std::string umm = std::string("UPDATE Mipmap SET MipmapCount = ") + std::to_string(1u + emp.lower_mips.size()) +
                                      (emp.mipmap_rowid > 0 ? (" WHERE rowid = " + std::to_string(emp.mipmap_rowid) + ";")
                                                            : (" WHERE " + std::string(mip_pk) + " = " + std::to_string(emp.mipmap_id) + ";"));
                    if (sq.exec(db, umi.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk ||
                        sq.exec(db, umm.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
                        sql_ok = false; break;
                    }
                }

                std::unordered_map<std::string, int64_t> final_uuid_to_id = base_uuid_to_id;

                // B2) Rebuild mipmap chains for resized/origin-shifted/bpp-changed existing layers
                for (const auto& rc : replace_mip_chains) {
                    if (!sql_ok || !mi_pk || !mip_pk || !off_pk || rc.base_off_id <= 0 || rc.base_mi_id <= 0 || rc.mipmap_id <= 0) continue;
                    if (has_c(off_cols, "Attribute")) {
                        std::string uq = (rc.base_off_rowid > 0)
                            ? "UPDATE Offscreen SET Attribute = ?1 WHERE rowid = ?2;"
                            : (std::string("UPDATE Offscreen SET Attribute = ?1 WHERE ") + off_pk + " = ?2;");
                        void* ust = nullptr;
                        if (sq.prepare_v2(db, uq.c_str(), -1, &ust, nullptr) == WinSqlite3Api::kOk && ust) {
                            sq.bind_blob(ust, 1, rc.base_attr_blob.data(), static_cast<int>(rc.base_attr_blob.size()), WinSqlite3Api::transient_dtor());
                            sq.bind_int64(ust, 2, (rc.base_off_rowid > 0) ? rc.base_off_rowid : rc.base_off_id);
                            if (sq.step(ust) != WinSqlite3Api::kDone) sql_ok = false;
                            sq.finalize(ust);
                        } else sql_ok = false;
                    }
                    if (!sql_ok) break;
                    std::vector<int64_t> mi_ids, off_ids;
                    for (size_t li = 0u; li < rc.lower_mips.size(); ++li) {
                        mi_ids.push_back(next_main_id++);
                        off_ids.push_back(next_main_id++);
                    }
                    for (size_t li = 0u; li < rc.lower_mips.size(); ++li) {
                        const auto& mp = rc.lower_mips[li];
                        const int64_t nxt = (li + 1u < mi_ids.size()) ? mi_ids[li + 1u] : 0;
                        if (!insert_external_chunk(mp.ext_id) ||
                            !insert_offscreen(off_ids[li], rc.canvas_id, rc.layer_id, mp.attr_blob, mp.ext_id) ||
                            !insert_mipmap_info(mi_ids[li], rc.canvas_id, rc.layer_id, mp.scale, off_ids[li], nxt)) {
                            sql_ok = false; break;
                        }
                    }
                    if (!sql_ok) break;
                    const int64_t first_nxt = mi_ids.empty() ? 0 : mi_ids[0];
                    if (has_c(mi_cols, "NextIndex")) {
                        std::string umi = std::string("UPDATE MipmapInfo SET NextIndex = ") + std::to_string(first_nxt) +
                                          (rc.base_mi_rowid > 0 ? (" WHERE rowid = " + std::to_string(rc.base_mi_rowid) + ";")
                                                                : (" WHERE " + std::string(mi_pk) + " = " + std::to_string(rc.base_mi_id) + ";"));
                        if (sq.exec(db, umi.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }
                    if (has_c(mip_cols, "MipmapCount")) {
                        std::string umm = std::string("UPDATE Mipmap SET MipmapCount = ") + std::to_string(1u + rc.lower_mips.size()) +
                                          (rc.mipmap_rowid > 0 ? (" WHERE rowid = " + std::to_string(rc.mipmap_rowid) + ";")
                                                               : (" WHERE " + std::string(mip_pk) + " = " + std::to_string(rc.mipmap_id) + ";"));
                        if (sq.exec(db, umm.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }
                    if (lay_pk && rc.layer_id > 0) {
                        std::string lsets;
                        auto add_lset = [&](const char* cn, const std::string& val) {
                            if (!has_c(layer_cols, cn)) return;
                            if (!lsets.empty()) lsets += ",";
                            lsets += cn; lsets += "="; lsets += val;
                        };
                        if (rc.has_origin) {
                            if (rc.is_mask) {
                                add_lset("LayerMaskOffscrOffsetX", std::to_string(rc.final_ox));
                                add_lset("LayerMaskOffscrOffsetY", std::to_string(rc.final_oy));
                            } else {
                                add_lset("LayerRenderOffscrOffsetX", std::to_string(rc.final_ox));
                                add_lset("LayerRenderOffscrOffsetY", std::to_string(rc.final_oy));
                            }
                        }
                        if (!rc.is_mask && rc.bpp_changed) {
                            add_lset("LayerColorTypeIndex", rc.new_is_1bit ? "2" : ((rc.new_bpp == 5u) ? "0" : "1"));
                            add_lset("LayerColorTypeWhiteChecked", (rc.new_bpp == 1u) ? "0" : "1");
                        }
                        if (!lsets.empty()) {
                            std::string ul = std::string("UPDATE Layer SET ") + lsets + " WHERE " + lay_pk + " = " + std::to_string(rc.layer_id) + ";";
                            if (sq.exec(db, ul.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                        }
                    }
                }

                // C) Insert synthesized new raster layers with whitelisted core columns & zero template leakage!
                for (const auto& sl : synth_layers) {
                    if (!sql_ok) break;
                    const int64_t layer_id = next_main_id++;
                    const int64_t mm_id    = next_main_id++;
                    const int64_t mi_id    = next_main_id++;
                    const int64_t off_id   = next_main_id++;
                    int64_t thumb_id       = 0;
                    int64_t thumb_off_id   = 0;

                    std::vector<int64_t> lmi_ids, loff_ids;
                    lmi_ids.reserve(sl.lower_mips.size());
                    loff_ids.reserve(sl.lower_mips.size());
                    for (size_t li = 0u; li < sl.lower_mips.size(); ++li) {
                        lmi_ids.push_back(next_main_id++);
                        loff_ids.push_back(next_main_id++);
                    }

                    const int64_t first_nxt = lmi_ids.empty() ? 0 : lmi_ids[0];
                    if (!insert_external_chunk(sl.ext_id) ||
                        !insert_offscreen(off_id, canvas_id, layer_id, sl.attr_blob, sl.ext_id) ||
                        !insert_mipmap_info(mi_id, canvas_id, layer_id, 100.0, off_id, first_nxt)) {
                        sql_ok = false; break;
                    }
                    for (size_t li = 0u; li < sl.lower_mips.size(); ++li) {
                        const auto& mp = sl.lower_mips[li];
                        const int64_t nxt = (li + 1u < lmi_ids.size()) ? lmi_ids[li + 1u] : 0;
                        if (!insert_external_chunk(mp.ext_id) ||
                            !insert_offscreen(loff_ids[li], canvas_id, layer_id, mp.attr_blob, mp.ext_id) ||
                            !insert_mipmap_info(lmi_ids[li], canvas_id, layer_id, mp.scale, loff_ids[li], nxt)) {
                            sql_ok = false; break;
                        }
                    }
                    if (!sql_ok) break;

                    // Mipmap row (full pyramid count!)
                    {
                        std::string cols_s, vals_s;
                        auto add_lit = [&](const char* cn, const std::string& expr) {
                            if (!cols_s.empty()) { cols_s += ","; vals_s += ","; }
                            cols_s += cn; vals_s += expr;
                        };
                        if (use_main_id) add_lit("MainId", std::to_string(mm_id));
                        else if (has_c(mip_cols, "_PW_ID")) add_lit("_PW_ID", std::to_string(mm_id));
                        if (has_c(mip_cols, "CanvasId"))       add_lit("CanvasId",       std::to_string(canvas_id));
                        if (has_c(mip_cols, "LayerId"))        add_lit("LayerId",        std::to_string(layer_id));
                        if (has_c(mip_cols, "MipmapCount"))    add_lit("MipmapCount",    std::to_string(1u + sl.lower_mips.size()));
                        if (has_c(mip_cols, "BaseMipmapInfo")) add_lit("BaseMipmapInfo", std::to_string(mi_id));
                        std::string sql = "INSERT INTO Mipmap(" + cols_s + ") VALUES(" + vals_s + ");";
                        if (sq.exec(db, sql.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }

                    const ClipLayerTreeNode* nd = (eff_tree && sl.tree_node_idx >= 0 && static_cast<size_t>(sl.tree_node_idx) < eff_tree->nodes.size())
                        ? &eff_tree->nodes[static_cast<size_t>(sl.tree_node_idx)] : nullptr;
                    const bool is_gray = (sl.bpp == 1u || sl.bpp == 2u);
                    const std::string layer_name = (nd && !nd->name_utf8.empty()) ? nd->name_utf8 : ("[Recovered] " + sl.uuid_hex.substr(0, 8));
                    const std::string csp_uuid   = format_csp_layer_uuid(sl.uuid_hex);
                    const uint32_t l_vis   = nd ? nd->layer_visibility : 1u;
                    const uint32_t l_lock  = nd ? nd->layer_lock       : 0u;
                    const uint32_t l_clip  = nd ? nd->layer_clip       : 0u;
                    const uint32_t l_msk   = nd ? nd->layer_masking    : 0u;
                    const int32_t  l_op    = nd ? nd->opacity          : 256;
                    const int32_t  l_blend = nd ? nd->blend_mode       : 0;
                    const int32_t  l_ox    = nd ? nd->offset_x         : 0;
                    const int32_t  l_oy    = nd ? nd->offset_y         : 0;
                    const int32_t  l_rox   = nd ? nd->render_off_x     : 0;
                    const int32_t  l_roy   = nd ? nd->render_off_y     : 0;
                    const int32_t  l_mox   = nd ? nd->mask_off_x       : 0;
                    const int32_t  l_moy   = nd ? nd->mask_off_y       : 0;
                    const int32_t  l_msox  = nd ? nd->mask_offscr_x    : 0;
                    const int32_t  l_msoy  = nd ? nd->mask_offscr_y    : 0;
                    const uint32_t l_upal  = nd ? nd->use_palette_color : 0u;
                    const uint32_t l_pr    = nd ? nd->pal_r : 0u;
                    const uint32_t l_pg    = nd ? nd->pal_g : 0u;
                    const uint32_t l_pb    = nd ? nd->pal_b : 0u;
                    const uint32_t l_dcen  = nd ? nd->draw_color_enable : 0u;
                    const uint32_t l_dmr   = nd ? nd->draw_main_r : 0u;
                    const uint32_t l_dmg   = nd ? nd->draw_main_g : 0u;
                    const uint32_t l_dmb   = nd ? nd->draw_main_b : 0u;
                    const uint32_t l_dsr   = nd ? nd->draw_sub_r : 0u;
                    const uint32_t l_dsg   = nd ? nd->draw_sub_g : 0u;
                    const uint32_t l_dsb   = nd ? nd->draw_sub_b : 0u;
                    const int32_t  l_draft = (nd && (nd->flags & kClipNodeFlagIsDraft)) ? 1 : 0;
                    const int32_t  l_ctype = (nd && (nd->flags & kClipNodeFlagHas5dd) &&
                                              ((nd->expr_index == 0 && sl.is_1bit_mono == 0u && sl.bpp == 5u) ||
                                               (nd->expr_index == 1 && sl.is_1bit_mono == 0u && (sl.bpp == 1u || sl.bpp == 2u)) ||
                                               (nd->expr_index == 2 && sl.is_1bit_mono != 0u && (sl.bpp == 1u || sl.bpp == 2u))))
                        ? nd->expr_index : (sl.is_1bit_mono ? 2 : (is_gray ? 1 : 0));
                    const int32_t  l_cblk  = (nd && (nd->flags & kClipNodeFlagHas5dd)) ? nd->expr_black : 1;
                    const int32_t  l_cwht  = (nd && (nd->flags & kClipNodeFlagHas5dd)) ? nd->expr_white : ((sl.bpp == 1u) ? 0 : 1);

                    // Optional LayerThumbnail row (NeedRefresh=5, zero tinted/Paper draw-color leakage!)
                    if (!sl.thumb_ext_id.empty() && tpl_thumb_pwid > 0 && !th_cols.empty()) {
                        thumb_id     = next_main_id++;
                        thumb_off_id = next_main_id++;
                        if (!insert_external_chunk(sl.thumb_ext_id) ||
                            !insert_offscreen(thumb_off_id, canvas_id, layer_id, sl.thumb_attr, sl.thumb_ext_id)) {
                            sql_ok = false; break;
                        }
                        const std::string tsql = build_thumb_insert_sql(
                            thumb_id, layer_id, thumb_off_id,
                            l_dcen != 0u, l_dmr, l_dmg, l_dmb, l_dsr, l_dsg, l_dsb,
                            l_ctype, l_cblk, l_cwht);
                        if (sq.exec(db, tsql.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }

                    {
                        std::string ins_c, sel_c;
                        int b_idx = 1, b_name = 0, b_uuid = 0, b_lt = 0;
                        auto add_kv = [&](const char* cn, const std::string& expr) {
                            if (!has_c(layer_cols, cn)) return;
                            if (!ins_c.empty()) { ins_c += ","; sel_c += ","; }
                            ins_c += cn;
                            sel_c += expr;
                        };
                        if (use_main_id) add_kv("MainId", std::to_string(layer_id));
                        else add_kv("_PW_ID", std::to_string(layer_id));
                        add_kv("CanvasId", std::to_string(canvas_id));
                        if (has_c(layer_cols, "LayerName")) { b_name = b_idx++; add_kv("LayerName", "?" + std::to_string(b_name)); }
                        if (has_c(layer_cols, "LayerUuid")) { b_uuid = b_idx++; add_kv("LayerUuid", "?" + std::to_string(b_uuid)); }
                        add_kv("LayerType",                   "1");
                        add_kv("LayerLock",                   std::to_string(l_lock));
                        add_kv("LayerClip",                   std::to_string(l_clip));
                        add_kv("LayerMasking",                std::to_string(l_msk));
                        add_kv("LayerOffsetX",                std::to_string(l_ox));
                        add_kv("LayerOffsetY",                std::to_string(l_oy));
                        add_kv("LayerRenderOffscrOffsetX",    std::to_string(l_rox));
                        add_kv("LayerRenderOffscrOffsetY",    std::to_string(l_roy));
                        add_kv("LayerMaskOffsetX",            std::to_string(l_mox));
                        add_kv("LayerMaskOffsetY",            std::to_string(l_moy));
                        add_kv("LayerMaskOffscrOffsetX",      std::to_string(l_msox));
                        add_kv("LayerMaskOffscrOffsetY",      std::to_string(l_msoy));
                        add_kv("LayerOpacity",                std::to_string(l_op));
                        add_kv("LayerComposite",              std::to_string(l_blend));
                        add_kv("LayerUsePaletteColor",        std::to_string(l_upal));
                        add_kv("LayerNoticeablePaletteColor", "0");
                        add_kv("LayerPaletteRed",             std::to_string(l_pr));
                        add_kv("LayerPaletteGreen",           std::to_string(l_pg));
                        add_kv("LayerPaletteBlue",            std::to_string(l_pb));
                        add_kv("LayerFolder",                 "0");
                        add_kv("LayerVisibility",             std::to_string(l_vis));
                        add_kv("LayerSelect",                 "0");
                        add_kv("LayerNextIndex",              "0");
                        add_kv("LayerFirstChildIndex",        "0");
                        add_kv("LayerRenderMipmap",           std::to_string(mm_id));
                        add_kv("LayerLayerMaskMipmap",        "0");
                        add_kv("LayerRenderThumbnail",        std::to_string(thumb_id));
                        add_kv("LayerLayerMaskThumbnail",     "0");
                        add_kv("LayerColorTypeIndex",         std::to_string(l_ctype));
                        add_kv("LayerColorTypeBlackChecked",  std::to_string(l_cblk));
                        add_kv("LayerColorTypeWhiteChecked",  std::to_string(l_cwht));
                        if (has_c(layer_cols, "LightTableInfo")) { b_lt = b_idx++; add_kv("LightTableInfo", "?" + std::to_string(b_lt)); }
                        if (l_draft != 0) {
                            add_kv("DraftLayer", "1");
                        }
                        if (l_dcen != 0u) {
                            add_kv("DrawColorEnable",    "1");
                            add_kv("DrawColorMainRed",   std::to_string(l_dmr));
                            add_kv("DrawColorMainGreen", std::to_string(l_dmg));
                            add_kv("DrawColorMainBlue",  std::to_string(l_dmb));
                            add_kv("DrawColorSubRed",    std::to_string(l_dsr));
                            add_kv("DrawColorSubGreen",  std::to_string(l_dsg));
                            add_kv("DrawColorSubBlue",   std::to_string(l_dsb));
                        }
                        // All other dynamic PropBag columns (SpecialRulerManager, RulerRange, GuideMove,
                        // RulerVectorIndex, effects, previews, timeline, 3D, vector, etc.) default to NULL.
                        const std::string lsql = "INSERT INTO Layer(" + ins_c + ") VALUES(" + sel_c + ");";
                        void* lst = nullptr;
                        if (sq.prepare_v2(db, lsql.c_str(), -1, &lst, nullptr) != WinSqlite3Api::kOk || !lst) { sql_ok = false; break; }
                        if (b_name > 0) sq.bind_text(lst, b_name, layer_name.c_str(), static_cast<int>(layer_name.size()), WinSqlite3Api::transient_dtor());
                        if (b_uuid > 0) sq.bind_text(lst, b_uuid, csp_uuid.c_str(),   static_cast<int>(csp_uuid.size()),   WinSqlite3Api::transient_dtor());
                        if (b_lt > 0)   sq.bind_blob(lst, b_lt,   kEmptyLightTableInfo, static_cast<int>(sizeof(kEmptyLightTableInfo)), WinSqlite3Api::transient_dtor());
                        const bool ok_i = (sq.step(lst) == WinSqlite3Api::kDone);
                        sq.finalize(lst);
                        if (!ok_i) { sql_ok = false; break; }
                    }
                    final_uuid_to_id[sl.uuid_hex] = layer_id;

                    if (eff_tree == nullptr && use_main_id && root_folder_id > 0 &&
                        has_c(layer_cols, "LayerFirstChildIndex") && has_c(layer_cols, "LayerNextIndex")) {
                        int64_t first_child = 0;
                        {
                            void* fst = nullptr;
                            if (sq.prepare_v2(db, "SELECT COALESCE(LayerFirstChildIndex, 0) FROM Layer WHERE MainId = ?1;", -1, &fst, nullptr) == WinSqlite3Api::kOk && fst) {
                                sq.bind_int64(fst, 1, root_folder_id);
                                if (sq.step(fst) == WinSqlite3Api::kRow) first_child = sq.column_int64(fst, 0);
                                sq.finalize(fst);
                            }
                        }
                        if (first_child <= 0) {
                            std::string uq = "UPDATE Layer SET LayerFirstChildIndex = " + std::to_string(layer_id) +
                                             " WHERE MainId = " + std::to_string(root_folder_id) + ";";
                            sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                        } else {
                            int64_t cur = first_child, tail = first_child;
                            void* nst = nullptr;
                            if (sq.prepare_v2(db, "SELECT COALESCE(LayerNextIndex, 0) FROM Layer WHERE MainId = ?1;", -1, &nst, nullptr) == WinSqlite3Api::kOk && nst) {
                                for (int guard = 0; guard < 10000 && cur > 0; ++guard) {
                                    tail = cur;
                                    sq.reset(nst);
                                    if (sq.clear_bindings) sq.clear_bindings(nst);
                                    sq.bind_int64(nst, 1, cur);
                                    if (sq.step(nst) != WinSqlite3Api::kRow) break;
                                    const int64_t nxt = sq.column_int64(nst, 0);
                                    if (nxt <= 0 || nxt == cur) break;
                                    cur = nxt;
                                }
                                sq.finalize(nst);
                            }
                            if (tail > 0 && tail != layer_id) {
                                std::string uq = "UPDATE Layer SET LayerNextIndex = " + std::to_string(layer_id) +
                                                 " WHERE MainId = " + std::to_string(tail) + ";";
                                sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr);
                            }
                        }
                    }
                }

                // C2) Insert synthesized new Folders (LayerType=0, LayerFolder!=0, LayerMasking|=32)
                for (const auto& sf : synth_folders) {
                    if (!sql_ok) break;
                    const ClipLayerTreeNode* nd = (eff_tree && sf.tree_node_idx >= 0 && static_cast<size_t>(sf.tree_node_idx) < eff_tree->nodes.size())
                        ? &eff_tree->nodes[static_cast<size_t>(sf.tree_node_idx)] : nullptr;
                    const int64_t layer_id = next_main_id++;
                    const int64_t mm_id    = next_main_id++;
                    const int64_t mi_id    = next_main_id++;
                    const int64_t off_id   = next_main_id++;
                    int64_t thumb_id = 0, thumb_off_id = 0;
                    std::vector<int64_t> lmi_ids, loff_ids;
                    for (size_t li = 0u; li < sf.lower_mips.size(); ++li) { lmi_ids.push_back(next_main_id++); loff_ids.push_back(next_main_id++); }
                    const int64_t first_nxt = lmi_ids.empty() ? 0 : lmi_ids[0];
                    if (!insert_external_chunk(sf.ext_id) ||
                        !insert_offscreen(off_id, canvas_id, layer_id, sf.attr_blob, sf.ext_id) ||
                        !insert_mipmap_info(mi_id, canvas_id, layer_id, 100.0, off_id, first_nxt)) { sql_ok = false; break; }
                    for (size_t li = 0u; li < sf.lower_mips.size(); ++li) {
                        const auto& mp = sf.lower_mips[li];
                        const int64_t nxt = (li + 1u < lmi_ids.size()) ? lmi_ids[li + 1u] : 0;
                        if (!insert_external_chunk(mp.ext_id) ||
                            !insert_offscreen(loff_ids[li], canvas_id, layer_id, mp.attr_blob, mp.ext_id) ||
                            !insert_mipmap_info(lmi_ids[li], canvas_id, layer_id, mp.scale, loff_ids[li], nxt)) { sql_ok = false; break; }
                    }
                    if (!sql_ok) break;
                    {
                        std::string cols_s, vals_s;
                        auto add_lit = [&](const char* cn, const std::string& expr) {
                            if (!cols_s.empty()) { cols_s += ","; vals_s += ","; }
                            cols_s += cn; vals_s += expr;
                        };
                        if (use_main_id) add_lit("MainId", std::to_string(mm_id));
                        else if (has_c(mip_cols, "_PW_ID")) add_lit("_PW_ID", std::to_string(mm_id));
                        if (has_c(mip_cols, "CanvasId")) add_lit("CanvasId", std::to_string(canvas_id));
                        if (has_c(mip_cols, "LayerId")) add_lit("LayerId", std::to_string(layer_id));
                        if (has_c(mip_cols, "MipmapCount")) add_lit("MipmapCount", std::to_string(1u + sf.lower_mips.size()));
                        if (has_c(mip_cols, "BaseMipmapInfo")) add_lit("BaseMipmapInfo", std::to_string(mi_id));
                        if (sq.exec(db, ("INSERT INTO Mipmap(" + cols_s + ") VALUES(" + vals_s + ");").c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }
                    const uint32_t f_dcen = nd ? nd->draw_color_enable : 0u;
                    const uint32_t f_dmr  = nd ? nd->draw_main_r : 0u;
                    const uint32_t f_dmg  = nd ? nd->draw_main_g : 0u;
                    const uint32_t f_dmb  = nd ? nd->draw_main_b : 0u;
                    const uint32_t f_dsr  = nd ? nd->draw_sub_r  : 0u;
                    const uint32_t f_dsg  = nd ? nd->draw_sub_g  : 0u;
                    const uint32_t f_dsb  = nd ? nd->draw_sub_b  : 0u;
                    if (!sf.thumb_ext_id.empty() && tpl_thumb_pwid > 0 && !th_cols.empty()) {
                        thumb_id = next_main_id++; thumb_off_id = next_main_id++;
                        if (!insert_external_chunk(sf.thumb_ext_id) || !insert_offscreen(thumb_off_id, canvas_id, layer_id, sf.thumb_attr, sf.thumb_ext_id)) { sql_ok = false; break; }
                        const std::string tsql = build_thumb_insert_sql(
                            thumb_id, layer_id, thumb_off_id,
                            f_dcen != 0u, f_dmr, f_dmg, f_dmb, f_dsr, f_dsg, f_dsb,
                            0, 1, 1);
                        if (sq.exec(db, tsql.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }
                    const std::string fname = (nd && !nd->name_utf8.empty()) ? nd->name_utf8 : ("[Recovered Folder] " + sf.uuid_hex.substr(0, 8));
                    const std::string fuuid = format_csp_layer_uuid(sf.uuid_hex);
                    const uint32_t f_fld = (nd && nd->layer_folder != 0u) ? nd->layer_folder : 17u;
                    const uint32_t f_msk = (nd ? nd->layer_masking : 0u) | 32u;
                    {
                        std::string ins_c, sel_c;
                        int b_idx = 1, b_name = 0, b_uuid = 0, b_lt = 0;
                        auto add_fv = [&](const char* cn, const std::string& expr) {
                            if (!has_c(layer_cols, cn)) return;
                            if (!ins_c.empty()) { ins_c += ","; sel_c += ","; }
                            ins_c += cn;
                            sel_c += expr;
                        };
                        if (use_main_id) add_fv("MainId", std::to_string(layer_id));
                        else add_fv("_PW_ID", std::to_string(layer_id));
                        add_fv("CanvasId", std::to_string(canvas_id));
                        if (has_c(layer_cols, "LayerName")) { b_name = b_idx++; add_fv("LayerName", "?" + std::to_string(b_name)); }
                        if (has_c(layer_cols, "LayerUuid")) { b_uuid = b_idx++; add_fv("LayerUuid", "?" + std::to_string(b_uuid)); }
                        add_fv("LayerType",                   "0");
                        add_fv("LayerLock",                   std::to_string(nd ? nd->layer_lock : 0u));
                        add_fv("LayerClip",                   std::to_string(nd ? nd->layer_clip : 0u));
                        add_fv("LayerMasking",                std::to_string(f_msk));
                        add_fv("LayerOffsetX",                "0");
                        add_fv("LayerOffsetY",                "0");
                        add_fv("LayerRenderOffscrOffsetX",    "0");
                        add_fv("LayerRenderOffscrOffsetY",    "0");
                        add_fv("LayerMaskOffsetX",            "0");
                        add_fv("LayerMaskOffsetY",            "0");
                        add_fv("LayerMaskOffscrOffsetX",      "0");
                        add_fv("LayerMaskOffscrOffsetY",      "0");
                        add_fv("LayerOpacity",                std::to_string(nd ? nd->opacity : 256));
                        add_fv("LayerComposite",              std::to_string(nd ? nd->blend_mode : 0));
                        add_fv("LayerUsePaletteColor",        std::to_string(nd ? nd->use_palette_color : 0u));
                        add_fv("LayerNoticeablePaletteColor", "0");
                        add_fv("LayerPaletteRed",             std::to_string(nd ? nd->pal_r : 0u));
                        add_fv("LayerPaletteGreen",           std::to_string(nd ? nd->pal_g : 0u));
                        add_fv("LayerPaletteBlue",            std::to_string(nd ? nd->pal_b : 0u));
                        add_fv("LayerFolder",                 std::to_string(f_fld));
                        add_fv("LayerVisibility",             std::to_string(nd ? nd->layer_visibility : 1u));
                        add_fv("LayerSelect",                 "0");
                        add_fv("LayerNextIndex",              "0");
                        add_fv("LayerFirstChildIndex",        "0");
                        add_fv("LayerRenderMipmap",           std::to_string(mm_id));
                        add_fv("LayerLayerMaskMipmap",        "0");
                        add_fv("LayerRenderThumbnail",        std::to_string(thumb_id));
                        add_fv("LayerLayerMaskThumbnail",     "0");
                        if (has_c(layer_cols, "LightTableInfo")) { b_lt = b_idx++; add_fv("LightTableInfo", "?" + std::to_string(b_lt)); }
                        if (nd && (nd->flags & kClipNodeFlagIsDraft)) {
                            add_fv("DraftLayer", "1");
                        }
                        if (f_dcen != 0u) {
                            add_fv("DrawColorEnable",    "1");
                            add_fv("DrawColorMainRed",   std::to_string(f_dmr));
                            add_fv("DrawColorMainGreen", std::to_string(f_dmg));
                            add_fv("DrawColorMainBlue",  std::to_string(f_dmb));
                            add_fv("DrawColorSubRed",    std::to_string(f_dsr));
                            add_fv("DrawColorSubGreen",  std::to_string(f_dsg));
                            add_fv("DrawColorSubBlue",   std::to_string(f_dsb));
                        }
                        if (nd && nd->kind == kClipNodeAnimFolder) {
                            add_fv("AnimationFolder", "1");
                        }
                        // LayerColorType* and all other dynamic PropBag columns default to NULL on folders.
                        const std::string lsql = "INSERT INTO Layer(" + ins_c + ") VALUES(" + sel_c + ");";
                        void* lst = nullptr;
                        if (sq.prepare_v2(db, lsql.c_str(), -1, &lst, nullptr) != WinSqlite3Api::kOk || !lst) { sql_ok = false; break; }
                        if (b_name > 0) sq.bind_text(lst, b_name, fname.c_str(), static_cast<int>(fname.size()), WinSqlite3Api::transient_dtor());
                        if (b_uuid > 0) sq.bind_text(lst, b_uuid, fuuid.c_str(), static_cast<int>(fuuid.size()), WinSqlite3Api::transient_dtor());
                        if (b_lt > 0)   sq.bind_blob(lst, b_lt,   kEmptyLightTableInfo, static_cast<int>(sizeof(kEmptyLightTableInfo)), WinSqlite3Api::transient_dtor());
                        const bool ok_i = (sq.step(lst) == WinSqlite3Api::kDone);
                        sq.finalize(lst);
                        if (!ok_i) { sql_ok = false; break; }
                    }
                    final_uuid_to_id[sf.uuid_hex] = layer_id;
                }

                // C3) Insert synthesized Layer Masks and bind LayerLayerMaskMipmap on existing or new layers/folders
                if (sql_ok && lay_pk && has_c(layer_cols, "LayerLayerMaskMipmap")) {
                    for (const auto& sm : synth_masks) {
                        int64_t tgt_lid = sm.target_layer_id;
                        if (tgt_lid <= 0) {
                            auto fit = final_uuid_to_id.find(sm.uuid_hex);
                            if (fit != final_uuid_to_id.end()) tgt_lid = fit->second;
                        }
                        if (tgt_lid <= 0) continue;
                        const int64_t mm_id  = next_main_id++;
                        const int64_t mi_id  = next_main_id++;
                        const int64_t off_id = next_main_id++;
                        int64_t thumb_id = 0, thumb_off_id = 0;
                        std::vector<int64_t> lmi_ids, loff_ids;
                        for (size_t li = 0u; li < sm.lower_mips.size(); ++li) { lmi_ids.push_back(next_main_id++); loff_ids.push_back(next_main_id++); }
                        const int64_t first_nxt = lmi_ids.empty() ? 0 : lmi_ids[0];
                        if (!insert_external_chunk(sm.ext_id) ||
                            !insert_offscreen(off_id, canvas_id, tgt_lid, sm.attr_blob, sm.ext_id) ||
                            !insert_mipmap_info(mi_id, canvas_id, tgt_lid, 100.0, off_id, first_nxt)) { sql_ok = false; break; }
                        for (size_t li = 0u; li < sm.lower_mips.size(); ++li) {
                            const auto& mp = sm.lower_mips[li];
                            const int64_t nxt = (li + 1u < lmi_ids.size()) ? lmi_ids[li + 1u] : 0;
                            if (!insert_external_chunk(mp.ext_id) ||
                                !insert_offscreen(loff_ids[li], canvas_id, tgt_lid, mp.attr_blob, mp.ext_id) ||
                                !insert_mipmap_info(lmi_ids[li], canvas_id, tgt_lid, mp.scale, loff_ids[li], nxt)) { sql_ok = false; break; }
                        }
                        if (!sql_ok) break;
                        {
                            std::string cols_s, vals_s;
                            auto add_lit = [&](const char* cn, const std::string& expr) {
                                if (!cols_s.empty()) { cols_s += ","; vals_s += ","; }
                                cols_s += cn; vals_s += expr;
                            };
                            if (use_main_id) add_lit("MainId", std::to_string(mm_id));
                            else if (has_c(mip_cols, "_PW_ID")) add_lit("_PW_ID", std::to_string(mm_id));
                            if (has_c(mip_cols, "CanvasId")) add_lit("CanvasId", std::to_string(canvas_id));
                            if (has_c(mip_cols, "LayerId")) add_lit("LayerId", std::to_string(tgt_lid));
                            if (has_c(mip_cols, "MipmapCount")) add_lit("MipmapCount", std::to_string(1u + sm.lower_mips.size()));
                            if (has_c(mip_cols, "BaseMipmapInfo")) add_lit("BaseMipmapInfo", std::to_string(mi_id));
                            if (sq.exec(db, ("INSERT INTO Mipmap(" + cols_s + ") VALUES(" + vals_s + ");").c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                        }
                        if (!sm.thumb_ext_id.empty() && tpl_thumb_pwid > 0 && !th_cols.empty()) {
                            thumb_id = next_main_id++; thumb_off_id = next_main_id++;
                            if (!insert_external_chunk(sm.thumb_ext_id) || !insert_offscreen(thumb_off_id, canvas_id, tgt_lid, sm.thumb_attr, sm.thumb_ext_id)) { sql_ok = false; break; }
                            const std::string tsql = build_thumb_insert_sql(
                                thumb_id, tgt_lid, thumb_off_id,
                                false, 0u, 0u, 0u, 0u, 0u, 0u,
                                1, 1, 0);
                            if (sq.exec(db, tsql.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                        }
                        std::string uq = std::string("UPDATE Layer SET LayerLayerMaskMipmap = ") + std::to_string(mm_id) +
                            (has_c(layer_cols, "LayerLayerMaskThumbnail") && thumb_id > 0 ? (", LayerLayerMaskThumbnail = " + std::to_string(thumb_id)) : "") +
                            " WHERE " + lay_pk + " = " + std::to_string(tgt_lid) + ";";
                        if (sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                    }
                }

                // D) Full Layer-Tree Reconciliation under SAVEPOINT tree (existing metadata, hierarchy, z-order, deletions!)
                if (sql_ok && eff_tree != nullptr && lay_pk && use_main_id && root_folder_id > 0 &&
                    has_c(layer_cols, "LayerFirstChildIndex") && has_c(layer_cols, "LayerNextIndex")) {
                    sq.exec(db, "SAVEPOINT tree;", nullptr, nullptr, nullptr);
                    bool sp_ok = true;

                    for (const auto& nd : eff_tree->nodes) {
                        if (nd.parent_idx < 0 || nd.uuid_hex.size() != 32u) continue;
                        auto bit = base_uuid_to_id.find(nd.uuid_hex);
                        if (bit == base_uuid_to_id.end()) continue;
                        const int64_t lid = bit->second;
                        if (lid == root_folder_id) continue;
                        const auto& bm = base_layers_by_id[lid];
                        std::string sets;
                        int b_idx = 1;
                        int b_name = 0;
                        auto add_set = [&](const char* cn, const std::string& expr) {
                            if (!has_c(layer_cols, cn)) return;
                            if (!sets.empty()) sets += ",";
                            sets += cn; sets += "="; sets += expr;
                        };
                        if (has_c(layer_cols, "LayerName") && !nd.name_utf8.empty()) { b_name = b_idx++; add_set("LayerName", "?" + std::to_string(b_name)); }
                        add_set("LayerVisibility", std::to_string(nd.layer_visibility));
                        add_set("LayerLock", std::to_string(nd.layer_lock));
                        add_set("LayerClip", std::to_string(nd.layer_clip));
                        add_set("LayerMasking", std::to_string(nd.layer_masking));
                        add_set("LayerOffsetX", std::to_string(nd.offset_x));
                        add_set("LayerOffsetY", std::to_string(nd.offset_y));
                        add_set("LayerRenderOffscrOffsetX", std::to_string(nd.render_off_x));
                        add_set("LayerRenderOffscrOffsetY", std::to_string(nd.render_off_y));
                        add_set("LayerMaskOffsetX", std::to_string(nd.mask_off_x));
                        add_set("LayerMaskOffsetY", std::to_string(nd.mask_off_y));
                        add_set("LayerMaskOffscrOffsetX", std::to_string(nd.mask_offscr_x));
                        add_set("LayerMaskOffscrOffsetY", std::to_string(nd.mask_offscr_y));
                        add_set("LayerOpacity", std::to_string(nd.opacity));
                        add_set("LayerComposite", std::to_string(nd.blend_mode));
                        add_set("LayerUsePaletteColor", std::to_string(nd.use_palette_color));
                        add_set("LayerPaletteRed", std::to_string(nd.pal_r));
                        add_set("LayerPaletteGreen", std::to_string(nd.pal_g));
                        add_set("LayerPaletteBlue", std::to_string(nd.pal_b));
                        add_set("DrawColorEnable", nd.draw_color_enable ? "1" : "NULL");
                        if (nd.flags & kClipNodeFlagHasDrawColor) {
                            add_set("DrawColorMainRed", std::to_string(nd.draw_main_r));
                            add_set("DrawColorMainGreen", std::to_string(nd.draw_main_g));
                            add_set("DrawColorMainBlue", std::to_string(nd.draw_main_b));
                            add_set("DrawColorSubRed", std::to_string(nd.draw_sub_r));
                            add_set("DrawColorSubGreen", std::to_string(nd.draw_sub_g));
                            add_set("DrawColorSubBlue", std::to_string(nd.draw_sub_b));
                        }
                        add_set("DraftLayer", (nd.flags & kClipNodeFlagIsDraft) ? "1" : "NULL");
                        if (bm.layer_folder != 0 && nd.layer_folder != 0u) {
                            add_set("LayerFolder", std::to_string(nd.layer_folder));
                        }
                        if (!(nd.flags & kClipNodeFlagHasMaskOs) && bm.mask_mm > 0) {
                            add_set("LayerLayerMaskMipmap", "0");
                            add_set("LayerLayerMaskThumbnail", "0");
                        }
                        if ((nd.flags & kClipNodeFlagHas5dd) && bm.layer_type == 1 && bm.layer_folder == 0) {
                            uint32_t eff_bpp = bm.render_bpp;
                            auto rit = rewritten_extas.find(bm.render_ext_id);
                            if (rit != rewritten_extas.end() && rit->second.tw * rit->second.th > 0u) {
                                eff_bpp = rit->second.raw_len / (rit->second.tw * rit->second.th);
                            }
                            const bool bpp_ok = (nd.expr_index == 0 && eff_bpp == 5u) ||
                                                (nd.expr_index == 1 && (eff_bpp == 1u || eff_bpp == 2u)) ||
                                                (nd.expr_index == 2 && eff_bpp == 1u);
                            if (bpp_ok) {
                                add_set("LayerColorTypeIndex", std::to_string(nd.expr_index));
                                add_set("LayerColorTypeBlackChecked", std::to_string(nd.expr_black));
                                add_set("LayerColorTypeWhiteChecked", std::to_string(nd.expr_white));
                            }
                        }
                        if (sets.empty()) continue;
                        std::string usql = "UPDATE Layer SET " + sets + " WHERE MainId = " + std::to_string(lid) + ";";
                        void* ust = nullptr;
                        if (sq.prepare_v2(db, usql.c_str(), -1, &ust, nullptr) != WinSqlite3Api::kOk || !ust) { sp_ok = false; break; }
                        if (b_name > 0) sq.bind_text(ust, b_name, nd.name_utf8.c_str(), static_cast<int>(nd.name_utf8.size()), WinSqlite3Api::transient_dtor());
                        if (sq.step(ust) != WinSqlite3Api::kDone) sp_ok = false;
                        sq.finalize(ust);
                        if (!sp_ok) break;
                        if (out_stats) ++out_stats->layers_updated;
                    }

                    std::unordered_set<int64_t> protected_ids;
                    protected_ids.insert(root_folder_id);
                    for (const auto& kv : base_layers_by_id) {
                        const auto& bm = kv.second;
                        const bool is_paper = (bm.layer_type == 1584) || ((bm.layer_type & 0x200) != 0);
                        const bool is_plain_raster = (bm.layer_type == 1 && bm.layer_folder == 0);
                        const bool is_normal_folder = (bm.layer_type == 0 && bm.layer_folder != 0);
                        if (is_paper || (!is_plain_raster && !is_normal_folder)) {
                            protected_ids.insert(bm.main_id);
                        }
                    }
                    for (const char* tbl : { "AnimationCutBank", "TimeLine", "Track", "TrackItem", "LayerComp" }) {
                        const auto tcols = get_cols(tbl);
                        for (const auto& tc : tcols) {
                            if (tc.find("Layer") == std::string::npos) continue;
                            std::string q = std::string("SELECT DISTINCT CAST(") + tc + " AS INTEGER) FROM " + tbl + " WHERE " + tc + " IS NOT NULL;";
                            void* rst = nullptr;
                            if (sq.prepare_v2(db, q.c_str(), -1, &rst, nullptr) == WinSqlite3Api::kOk && rst) {
                                while (sq.step(rst) == WinSqlite3Api::kRow) {
                                    const int64_t ref_id = sq.column_int64(rst, 0);
                                    if (ref_id > 0 && base_layers_by_id.find(ref_id) != base_layers_by_id.end()) {
                                        protected_ids.insert(ref_id);
                                    }
                                }
                                sq.finalize(rst);
                            }
                        }
                    }
                    std::vector<int64_t> anc_q(protected_ids.begin(), protected_ids.end());
                    while (!anc_q.empty()) {
                        const int64_t cur = anc_q.back(); anc_q.pop_back();
                        auto it = base_layers_by_id.find(cur);
                        if (it != base_layers_by_id.end() && it->second.parent_id > 0) {
                            if (protected_ids.insert(it->second.parent_id).second) anc_q.push_back(it->second.parent_id);
                        }
                    }

                    if (sp_ok) {
                        std::vector<int64_t> node_ids(eff_tree->nodes.size(), 0);
                        node_ids[0] = root_folder_id;
                        for (size_t i = 1u; i < eff_tree->nodes.size(); ++i) {
                            auto fit = final_uuid_to_id.find(eff_tree->nodes[i].uuid_hex);
                            if (fit != final_uuid_to_id.end()) node_ids[i] = fit->second;
                        }
                        std::unordered_map<int64_t, std::vector<int64_t>> new_children;
                        std::unordered_set<int64_t> placed;
                        placed.insert(root_folder_id);
                        for (size_t i = 1u; i < eff_tree->nodes.size(); ++i) {
                            const int64_t cid = node_ids[i];
                            if (cid <= 0 || placed.find(cid) != placed.end()) continue;
                            int32_t pidx = eff_tree->nodes[i].parent_idx;
                            int64_t pid = 0;
                            size_t hops = 0u;
                            while (pidx >= 0 && static_cast<size_t>(pidx) < node_ids.size() && hops++ < node_ids.size()) {
                                if (node_ids[static_cast<size_t>(pidx)] > 0) { pid = node_ids[static_cast<size_t>(pidx)]; break; }
                                pidx = eff_tree->nodes[static_cast<size_t>(pidx)].parent_idx;
                            }
                            if (hops >= node_ids.size() && pid == 0) { sp_ok = false; break; }
                            if (pid <= 0) pid = root_folder_id;
                            new_children[pid].push_back(cid);
                            placed.insert(cid);
                        }
                        std::vector<int64_t> prot_sorted(protected_ids.begin(), protected_ids.end());
                        std::sort(prot_sorted.begin(), prot_sorted.end());
                        auto place_protected = [&](auto&& self, int64_t pr_id, int depth) -> void {
                            if (placed.find(pr_id) != placed.end()) return;
                            auto bit = base_layers_by_id.find(pr_id);
                            if (depth < 32 && bit != base_layers_by_id.end() && bit->second.parent_id > 0 &&
                                protected_ids.find(bit->second.parent_id) != protected_ids.end() &&
                                placed.find(bit->second.parent_id) == placed.end()) {
                                self(self, bit->second.parent_id, depth + 1);
                            }
                            int64_t pid = root_folder_id;
                            if (bit != base_layers_by_id.end() && bit->second.parent_id > 0 && placed.find(bit->second.parent_id) != placed.end()) {
                                pid = bit->second.parent_id;
                            }
                            new_children[pid].push_back(pr_id);
                            placed.insert(pr_id);
                        };
                        for (int64_t pr_id : prot_sorted) {
                            place_protected(place_protected, pr_id, 0);
                        }
                        for (int64_t pid : placed) {
                            std::string cq = "UPDATE Layer SET LayerFirstChildIndex = 0, LayerNextIndex = 0 WHERE MainId = " + std::to_string(pid) + ";";
                            if (sq.exec(db, cq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sp_ok = false; break; }
                        }
                        if (sp_ok) {
                            for (const auto& kv : new_children) {
                                const auto& chs = kv.second;
                                if (chs.empty()) continue;
                                std::string fq = "UPDATE Layer SET LayerFirstChildIndex = " + std::to_string(chs[0]) + " WHERE MainId = " + std::to_string(kv.first) + ";";
                                if (sq.exec(db, fq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sp_ok = false; break; }
                                for (size_t ci = 0u; ci + 1u < chs.size(); ++ci) {
                                    std::string nq = "UPDATE Layer SET LayerNextIndex = " + std::to_string(chs[ci + 1u]) + " WHERE MainId = " + std::to_string(chs[ci]) + ";";
                                    if (sq.exec(db, nq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sp_ok = false; break; }
                                }
                                if (!sp_ok) break;
                            }
                        }

                        std::unordered_set<int64_t> deleted_ids;
                        if (sp_ok) {
                            for (const auto& kv : base_layers_by_id) {
                                const int64_t lid = kv.first;
                                if (placed.find(lid) != placed.end() || protected_ids.find(lid) != protected_ids.end()) continue;
                                const auto& bm = kv.second;
                                const bool plain_raster  = (bm.layer_type == 1 && bm.layer_folder == 0);
                                const bool normal_folder = (bm.layer_type == 0 && bm.layer_folder != 0);
                                if (!plain_raster && !normal_folder) continue;
                                std::string dq = "DELETE FROM Layer WHERE MainId = " + std::to_string(lid) + ";";
                                if (sq.exec(db, dq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sp_ok = false; break; }
                                deleted_ids.insert(lid);
                                if (out_stats) ++out_stats->deleted_removed;
                            }
                        }

                        if (sp_ok && has_c(cv_cols, "CanvasCurrentLayer")) {
                            int64_t cur_lid = 0;
                            if (!eff_tree->current_layer_uuid.empty()) {
                                auto fit = final_uuid_to_id.find(eff_tree->current_layer_uuid);
                                if (fit != final_uuid_to_id.end() && deleted_ids.find(fit->second) == deleted_ids.end() && placed.find(fit->second) != placed.end()) {
                                    cur_lid = fit->second;
                                }
                            }
                            if (cur_lid == 0) {
                                void* rst = nullptr;
                                if (sq.prepare_v2(db, "SELECT COALESCE(CanvasCurrentLayer,0) FROM Canvas LIMIT 1;", -1, &rst, nullptr) == WinSqlite3Api::kOk && rst) {
                                    if (sq.step(rst) == WinSqlite3Api::kRow) cur_lid = sq.column_int64(rst, 0);
                                    sq.finalize(rst);
                                }
                                if (cur_lid <= 0 || deleted_ids.find(cur_lid) != deleted_ids.end() || placed.find(cur_lid) == placed.end()) {
                                    auto rit = new_children.find(root_folder_id);
                                    cur_lid = (rit != new_children.end() && !rit->second.empty()) ? rit->second.back() : root_folder_id;
                                }
                            }
                            sq.exec(db, ("UPDATE Canvas SET CanvasCurrentLayer = " + std::to_string(cur_lid) + ";").c_str(), nullptr, nullptr, nullptr);
                        }

                        if (sp_ok) {
                            std::unordered_map<int64_t, std::pair<int64_t, int64_t>> links;
                            void* lst = nullptr;
                            if (sq.prepare_v2(db, "SELECT MainId, COALESCE(LayerFirstChildIndex,0), COALESCE(LayerNextIndex,0) FROM Layer;", -1, &lst, nullptr) == WinSqlite3Api::kOk && lst) {
                                while (sq.step(lst) == WinSqlite3Api::kRow) {
                                    links[sq.column_int64(lst, 0)] = { sq.column_int64(lst, 1), sq.column_int64(lst, 2) };
                                }
                                sq.finalize(lst);
                            }
                            std::unordered_set<int64_t> visited;
                            std::vector<int64_t> stk;
                            stk.push_back(root_folder_id);
                            bool tree_ok = (links.find(root_folder_id) != links.end());
                            while (tree_ok && !stk.empty()) {
                                const int64_t cur = stk.back(); stk.pop_back();
                                if (!visited.insert(cur).second) { tree_ok = false; break; }
                                const auto lit = links.find(cur);
                                if (lit == links.end()) { tree_ok = false; break; }
                                int64_t ch = lit->second.first;
                                std::unordered_set<int64_t> sib_seen;
                                while (ch > 0) {
                                    if (!sib_seen.insert(ch).second || links.find(ch) == links.end()) { tree_ok = false; break; }
                                    stk.push_back(ch);
                                    ch = links[ch].second;
                                }
                            }
                            if (tree_ok) {
                                for (int64_t pr_id : protected_ids) {
                                    if (visited.find(pr_id) == visited.end()) { tree_ok = false; break; }
                                }
                            }
                            if (tree_ok) {
                                for (int64_t pid : placed) {
                                    if (visited.find(pid) == visited.end()) { tree_ok = false; break; }
                                }
                            }
                            if (!tree_ok) sp_ok = false;
                        }
                    }

                    if (sp_ok) {
                        if (sq.exec(db, "RELEASE SAVEPOINT tree;", nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
                            sql_ok = false;
                        } else if (out_stats) {
                            ++out_stats->tree_applied;
                        }
                    } else {
                        if (sq.exec(db, "ROLLBACK TO SAVEPOINT tree; RELEASE SAVEPOINT tree;", nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
                            sql_ok = false;
                        }
                        if (out_stats) ++out_stats->relink_rollbacks;
                        // F13: Link synthesized layers under root_folder_id so rollback never orphans newly synthesized artwork!
                        if (sql_ok && use_main_id && root_folder_id > 0 &&
                            has_c(layer_cols, "LayerFirstChildIndex") && has_c(layer_cols, "LayerNextIndex")) {
                            for (const auto& sl : synth_layers) {
                                auto fit = final_uuid_to_id.find(sl.uuid_hex);
                                if (fit == final_uuid_to_id.end() || fit->second <= 0) continue;
                                const int64_t layer_id = fit->second;
                                int64_t first_child = 0;
                                bool got_fc = false;
                                {
                                    void* fst = nullptr;
                                    if (sq.prepare_v2(db, "SELECT COALESCE(LayerFirstChildIndex, 0) FROM Layer WHERE MainId = ?1;", -1, &fst, nullptr) == WinSqlite3Api::kOk && fst) {
                                        sq.bind_int64(fst, 1, root_folder_id);
                                        if (sq.step(fst) == WinSqlite3Api::kRow) {
                                            first_child = sq.column_int64(fst, 0);
                                            got_fc = true;
                                        }
                                        sq.finalize(fst);
                                    }
                                }
                                if (!got_fc) { sql_ok = false; break; }
                                if (first_child <= 0) {
                                    std::string uq = "UPDATE Layer SET LayerFirstChildIndex = " + std::to_string(layer_id) +
                                                     " WHERE MainId = " + std::to_string(root_folder_id) + ";";
                                    if (sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                                } else {
                                    int64_t cur = first_child, tail = first_child;
                                    bool already_linked = false;
                                    bool walk_ok = false;
                                    void* nst = nullptr;
                                    if (sq.prepare_v2(db, "SELECT COALESCE(LayerNextIndex, 0) FROM Layer WHERE MainId = ?1;", -1, &nst, nullptr) == WinSqlite3Api::kOk && nst) {
                                        for (int guard = 0; guard < 10000 && cur > 0; ++guard) {
                                            if (cur == layer_id) { already_linked = true; walk_ok = true; break; }
                                            tail = cur;
                                            sq.reset(nst);
                                            if (sq.clear_bindings) sq.clear_bindings(nst);
                                            sq.bind_int64(nst, 1, cur);
                                            if (sq.step(nst) != WinSqlite3Api::kRow) break;
                                            const int64_t nxt = sq.column_int64(nst, 0);
                                            if (nxt <= 0) { walk_ok = true; break; }
                                            if (nxt == cur) break;
                                            cur = nxt;
                                        }
                                        sq.finalize(nst);
                                    }
                                    if (!walk_ok) { sql_ok = false; break; }
                                    if (!already_linked && tail > 0 && tail != layer_id) {
                                        std::string uq = "UPDATE Layer SET LayerNextIndex = " + std::to_string(layer_id) +
                                                         " WHERE MainId = " + std::to_string(tail) + ";";
                                        if (sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) { sql_ok = false; break; }
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // Unconditional ElemScheme.MaxIndex sync so CSP never allocates colliding MainIds on reopen.
            if (sql_ok && use_main_id) {
                const auto es_cols = get_cols("ElemScheme");
                if (has_c(es_cols, "TableName") && has_c(es_cols, "MaxIndex")) {
                    for (const char* tbl : { "Layer", "Mipmap", "MipmapInfo", "Offscreen", "LayerThumbnail" }) {
                        const auto tcols = get_cols(tbl);
                        if (!has_c(tcols, "MainId")) continue;
                        int64_t mx = 0;
                        {
                            void* qst = nullptr;
                            const std::string q = std::string("SELECT COALESCE(MAX(MainId), 0) FROM ") + tbl + ";";
                            if (sq.prepare_v2(db, q.c_str(), -1, &qst, nullptr) == WinSqlite3Api::kOk && qst) {
                                if (sq.step(qst) == WinSqlite3Api::kRow) mx = sq.column_int64(qst, 0);
                                sq.finalize(qst);
                            }
                        }
                        if (mx <= 0) continue;
                        bool has_row = false;
                        int64_t es_val = 0;
                        {
                            void* est = nullptr;
                            const std::string eq = std::string("SELECT COALESCE(MaxIndex, 0) FROM ElemScheme WHERE TableName = '") + tbl + "';";
                            if (sq.prepare_v2(db, eq.c_str(), -1, &est, nullptr) == WinSqlite3Api::kOk && est) {
                                if (sq.step(est) == WinSqlite3Api::kRow) {
                                    has_row = true;
                                    es_val = sq.column_int64(est, 0);
                                }
                                sq.finalize(est);
                            }
                        }
                        if (has_row && es_val < mx) {
                            const std::string uq = std::string("UPDATE ElemScheme SET MaxIndex = ") + std::to_string(mx) +
                                " WHERE TableName = '" + tbl + "' AND COALESCE(MaxIndex, 0) < " + std::to_string(mx) + ";";
                            if (sq.exec(db, uq.c_str(), nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
                                sql_ok = false;
                                break;
                            }
                            if (out_stats) ++out_stats->elem_scheme_synced;
                        }
                    }
                }
            }
        }
        if (sql_ok && has_preview_override) {
            bool has_img_data = false, has_img_w = false, has_img_h = false;
            void* ti = nullptr;
            if (sq.prepare_v2(db, "PRAGMA table_info(CanvasPreview);", -1, &ti, nullptr) == WinSqlite3Api::kOk && ti) {
                while (sq.step(ti) == WinSqlite3Api::kRow) {
                    const auto* cname = sq.column_text(ti, 1);
                    if (!cname) continue;
                    const char* cs = reinterpret_cast<const char*>(cname);
                    if (std::strcmp(cs, "ImageData") == 0)   has_img_data = true;
                    if (std::strcmp(cs, "ImageWidth") == 0)  has_img_w    = true;
                    if (std::strcmp(cs, "ImageHeight") == 0) has_img_h    = true;
                }
                sq.finalize(ti);
            }
            if (has_img_data) {
                void* pst = nullptr;
                const bool set_dims = (has_img_w && has_img_h && override_preview_w > 0 && override_preview_h > 0);
                const char* psql = set_dims
                    ? "UPDATE CanvasPreview SET ImageWidth = ?1, ImageHeight = ?2, ImageData = ?3;"
                    : "UPDATE CanvasPreview SET ImageData = ?1;";
                if (sq.prepare_v2(db, psql, -1, &pst, nullptr) == WinSqlite3Api::kOk && pst) {
                    if (set_dims) {
                        sq.bind_int(pst, 1, override_preview_w);
                        sq.bind_int(pst, 2, override_preview_h);
                        sq.bind_blob(pst, 3, override_preview_png->data(), static_cast<int>(override_preview_png->size()), WinSqlite3Api::transient_dtor());
                    } else {
                        sq.bind_blob(pst, 1, override_preview_png->data(), static_cast<int>(override_preview_png->size()), WinSqlite3Api::transient_dtor());
                    }
                    if (sq.step(pst) != WinSqlite3Api::kDone) {
                        sql_ok = false;
                    }
                    sq.finalize(pst);
                }
            }
        }
        if (sql_ok) {
            sql_ok = (sq.exec(db, "COMMIT;", nullptr, nullptr, nullptr) == WinSqlite3Api::kOk);
        } else {
            sq.exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
        sq.close_v2(db);
        if (!sql_ok) {
            DeleteFileW(tmp_sq.c_str());
            err = "Failed updating ExternalChunk.Offset in CHNKSQLi";
            return false;
        }
    }

    std::vector<uint8_t> updated_sqli;
    const bool read_sq_ok = read_file_bytes(tmp_sq, updated_sqli);
    DeleteFileW(tmp_sq.c_str());
    DeleteFileW((tmp_sq + L"-journal").c_str());
    DeleteFileW((tmp_sq + L"-wal").c_str());
    DeleteFileW((tmp_sq + L"-shm").c_str());
    if (!read_sq_ok || updated_sqli.size() < 100u) {
        err = "Failed reading updated CHNKSQLi bytes";
        return false;
    }

    // Append CHNKSQLi + CHNKFoot
    const uint64_t new_sqli_off = out.size();
    const char sqli_tag[8] = { 'C','H','N','K','S','Q','L','i' };
    out.insert(out.end(), sqli_tag, sqli_tag + 8);
    clip_be::append64(out, static_cast<uint64_t>(updated_sqli.size()));
    out.insert(out.end(), updated_sqli.begin(), updated_sqli.end());

    const char foot_tag[8] = { 'C','H','N','K','F','o','o','t' };
    out.insert(out.end(), foot_tag, foot_tag + 8);
    clip_be::append64(out, 0u);

    // Backpatch CHNKHead+0x18 (file offset 0x30 = chnk_sqli_offset) and CSFCHUNK+0x08 (total_file_size)
    clip_be::write64(out.data() + 0x30, new_sqli_off);
    clip_be::write64(out.data() + 0x08, static_cast<uint64_t>(out.size()));

    // Write atomically to .tmp -> verify -> atomic rename!
    const std::wstring tmp_out = out_clip_path + L".tmp";
    if (!write_file_bytes(tmp_out, out.data(), out.size())) {
        err = "Failed writing spliced .clip temp file";
        return false;
    }
    if (!verify_clip_file(tmp_out, err, true)) {
        DeleteFileW(tmp_out.c_str());
        return false;
    }
    if (!MoveFileExW(tmp_out.c_str(), out_clip_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_out.c_str());
        err = "Failed moving verified .clip into place";
        return false;
    }
    return true;
}

// ============================================================================
// Extract (LayerUuid -> Render ExternalID, Mask ExternalID) from a .clip file
// ============================================================================
inline std::vector<ClipLayerExternalMap> extract_layer_external_ids_from_clip(const std::wstring& clip_path) {
    std::vector<ClipLayerExternalMap> res;
    const auto& sq = WinSqlite3Api::get();
    if (!sq.ready()) return res;

    // Stream only CHNKHead (80B) -> seek straight to CHNKSQLi (never reads multi-100MB CHNKExta!)
    HANDLE h = CreateFileW(clip_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return res;

    uint8_t hdr[80]{};
    DWORD got = 0;
    if (!ReadFile(h, hdr, sizeof(hdr), &got, nullptr) || got < 64u ||
        std::memcmp(hdr, "CSFCHUNK", 8) != 0 || std::memcmp(hdr + 24, "CHNKHead", 8) != 0) {
        CloseHandle(h);
        return res;
    }
    const uint64_t sqli_off = clip_be::read64(hdr + 0x30);
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(sqli_off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) { CloseHandle(h); return res; }

    uint8_t sq_hdr[16]{};
    if (!ReadFile(h, sq_hdr, 16, &got, nullptr) || got != 16 || std::memcmp(sq_hdr, "CHNKSQLi", 8) != 0) {
        CloseHandle(h);
        return res;
    }
    const uint64_t sq_len = clip_be::read64(sq_hdr + 8);
    if (sq_len < 100u || sq_len > (256ULL << 20)) { CloseHandle(h); return res; }

    std::vector<uint8_t> sq_bytes(static_cast<size_t>(sq_len));
    size_t off = 0;
    while (off < sq_bytes.size()) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(sq_bytes.size() - off, 8u * 1024u * 1024u));
        if (!ReadFile(h, sq_bytes.data() + off, want, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return res;
        }
        off += got;
    }
    CloseHandle(h);

    const std::wstring tmp_db = clip_path + L".map.tmp.sqlite";
    if (!write_file_bytes(tmp_db, sq_bytes.data(), sq_bytes.size())) return res;

    void* db = nullptr;
    const std::string tmp_u8 = wide_to_utf8(tmp_db);
    if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db) {
        auto has_col = [&](const char* tbl, const char* col) -> bool {
            std::string q = std::string("PRAGMA table_info(") + tbl + ");";
            void* st = nullptr;
            bool found = false;
            if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    const auto* name = sq.column_text(st, 1);
                    if (name && std::strcmp(reinterpret_cast<const char*>(name), col) == 0) {
                        found = true;
                        break;
                    }
                }
                sq.finalize(st);
            }
            return found;
        };

        const char* lay_id  = has_col("Layer", "MainId")      ? "MainId" : (has_col("Layer", "_PW_ID")      ? "_PW_ID" : nullptr);
        const char* mip_id  = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
        const char* mi_id   = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
        const char* off_id  = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
        const char* msk_col = has_col("Layer", "LayerLayerMaskMipmap") ? "LayerLayerMaskMipmap"
                            : (has_col("Layer", "LayerMaskMipmap") ? "LayerMaskMipmap" : nullptr);
        const bool has_attr_c = has_col("Offscreen", "Attribute");
        const bool has_rox_c  = has_col("Layer", "LayerRenderOffscrOffsetX") && has_col("Layer", "LayerRenderOffscrOffsetY");
        const bool has_mox_c  = has_col("Layer", "LayerMaskOffscrOffsetX") && has_col("Layer", "LayerMaskOffscrOffsetY");
        const bool has_mm_lid = has_col("Mipmap", "LayerId");
        const bool has_mi_lid = has_col("MipmapInfo", "LayerId");
        const bool has_of_lid = has_col("Offscreen", "LayerId");
        const auto lid_cond = [&](const char* alias, bool has_lid) -> std::string {
            if (!has_lid || !lay_id) return std::string();
            return std::string(" AND (") + alias + ".LayerId IS NULL OR " + alias + ".LayerId = 0 OR " + alias + ".LayerId = l." + lay_id + ")";
        };

        if (mip_id && mi_id && off_id &&
            has_col("Layer", "LayerUuid") && has_col("Layer", "LayerRenderMipmap") &&
            has_col("Mipmap", "BaseMipmapInfo") && has_col("Offscreen", "BlockData")) {
            std::string sql =
                std::string("SELECT l.LayerUuid, CAST(or1.BlockData AS TEXT), ") +
                (msk_col ? "CAST(om1.BlockData AS TEXT), " : "NULL, ") +
                (has_attr_c ? "or1.Attribute, " : "NULL, ") +
                ((msk_col && has_attr_c) ? "om1.Attribute, " : "NULL, ") +
                (has_rox_c ? "COALESCE(l.LayerRenderOffscrOffsetX,0), COALESCE(l.LayerRenderOffscrOffsetY,0), " : "0, 0, ") +
                (has_mox_c ? "COALESCE(l.LayerMaskOffscrOffsetX,0), COALESCE(l.LayerMaskOffscrOffsetY,0), " : "0, 0, ") +
                "l.rowid "
                "FROM Layer l "
                "LEFT JOIN Mipmap mr ON mr." + mip_id + " = l.LayerRenderMipmap" + lid_cond("mr", has_mm_lid) + " "
                "LEFT JOIN MipmapInfo mir ON mir." + mi_id + " = mr.BaseMipmapInfo" + lid_cond("mir", has_mi_lid) + " "
                "LEFT JOIN Offscreen or1 ON or1." + off_id + " = mir.Offscreen" + lid_cond("or1", has_of_lid) + " ";
            if (msk_col) {
                sql += std::string("LEFT JOIN Mipmap mm ON mm.") + mip_id + " = l." + msk_col + lid_cond("mm", has_mm_lid) + " "
                       "LEFT JOIN MipmapInfo mim ON mim." + mi_id + " = mm.BaseMipmapInfo" + lid_cond("mim", has_mi_lid) + " "
                       "LEFT JOIN Offscreen om1 ON om1." + off_id + " = mim.Offscreen" + lid_cond("om1", has_of_lid) + " ";
            }
            sql += "ORDER BY l.rowid ASC, or1.rowid ASC";
            if (msk_col) sql += ", om1.rowid ASC";
            sql += ";";

            void* st = nullptr;
            if (sq.prepare_v2(db, sql.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                static constexpr char kHex[] = "0123456789ABCDEF";
                std::unordered_set<int64_t> seen_lrowids;
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    if (!seen_lrowids.insert(sq.column_int64(st, 9)).second) continue;
                    ClipLayerExternalMap row{};
                    const int t0 = sq.column_type ? sq.column_type(st, 0) : WinSqlite3Api::kTypeBlob;
                    if (t0 == WinSqlite3Api::kTypeBlob) {
                        const auto* b = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 0));
                        const int bn  = sq.column_bytes(st, 0);
                        if (b && bn == 16) {
                            row.layer_uuid_hex.reserve(32);
                            for (int i = 0; i < 16; ++i) {
                                row.layer_uuid_hex.push_back(kHex[(b[i] >> 4) & 0xFu]);
                                row.layer_uuid_hex.push_back(kHex[b[i] & 0xFu]);
                            }
                        }
                    } else if (t0 != WinSqlite3Api::kTypeNull) {
                        const auto* s = sq.column_text(st, 0);
                        if (s) {
                            for (const char* p = reinterpret_cast<const char*>(s); *p; ++p) {
                                if ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                                    row.layer_uuid_hex.push_back(static_cast<char>((*p >= 'a' && *p <= 'f') ? (*p - 32) : *p));
                                }
                            }
                        }
                    }
                    const auto* r_ext = sq.column_text(st, 1);
                    if (r_ext && std::strlen(reinterpret_cast<const char*>(r_ext)) == 40u) {
                        row.render_ext_id = reinterpret_cast<const char*>(r_ext);
                    }
                    const auto* m_ext = sq.column_text(st, 2);
                    if (m_ext && std::strlen(reinterpret_cast<const char*>(m_ext)) == 40u) {
                        row.mask_ext_id = reinterpret_cast<const char*>(m_ext);
                    }
                    if (const auto* ra = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 3))) {
                        const int rn = sq.column_bytes(st, 3);
                        ClipOffscreenAttrInfo ai{};
                        if (rn >= 160 && parse_clip_offscreen_attribute(ra, static_cast<size_t>(rn), ai) && ai.valid) {
                            row.render_tx = ai.tiles_x;
                            row.render_ty = ai.tiles_y;
                        }
                    }
                    if (const auto* ma = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 4))) {
                        const int mn = sq.column_bytes(st, 4);
                        ClipOffscreenAttrInfo ai{};
                        if (mn >= 160 && parse_clip_offscreen_attribute(ma, static_cast<size_t>(mn), ai) && ai.valid) {
                            row.mask_tx = ai.tiles_x;
                            row.mask_ty = ai.tiles_y;
                        }
                    }
                    row.render_off_ox = sq.column_int(st, 5);
                    row.render_off_oy = sq.column_int(st, 6);
                    row.mask_off_ox   = sq.column_int(st, 7);
                    row.mask_off_oy   = sq.column_int(st, 8);
                    if (!row.layer_uuid_hex.empty() && (!row.render_ext_id.empty() || !row.mask_ext_id.empty())) {
                        res.push_back(std::move(row));
                    }
                }
                sq.finalize(st);
            }
        }
        sq.close_v2(db);
    }
    DeleteFileW(tmp_db.c_str());
    return res;
}

// ============================================================================
// Extract Embedded CanvasPreview PNG from a .clip file (Fast O(1) CHNKSQLi Seek)
// Never reads multi-100MB CHNKExta pixel chunks; safe read-only extraction.
// ============================================================================
inline bool extract_canvas_preview_png_from_clip(const std::wstring& clip_path, std::vector<uint8_t>& out_png) {
    out_png.clear();
    const auto& sq = WinSqlite3Api::get();
    if (!sq.ready() || clip_path.empty()) return false;

    HANDLE h = CreateFileW(clip_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    uint8_t hdr[80]{};
    DWORD got = 0;
    if (!ReadFile(h, hdr, sizeof(hdr), &got, nullptr) || got < 64u ||
        std::memcmp(hdr, "CSFCHUNK", 8) != 0 || std::memcmp(hdr + 24, "CHNKHead", 8) != 0) {
        CloseHandle(h);
        return false;
    }
    const uint64_t sqli_off = clip_be::read64(hdr + 0x30);
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(sqli_off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) { CloseHandle(h); return false; }

    uint8_t sq_hdr[16]{};
    if (!ReadFile(h, sq_hdr, 16, &got, nullptr) || got != 16 || std::memcmp(sq_hdr, "CHNKSQLi", 8) != 0) {
        CloseHandle(h);
        return false;
    }
    const uint64_t sq_len = clip_be::read64(sq_hdr + 8);
    if (sq_len < 100u || sq_len > (64ULL << 20)) { CloseHandle(h); return false; }

    std::vector<uint8_t> sq_bytes(static_cast<size_t>(sq_len));
    size_t off = 0;
    while (off < sq_bytes.size()) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(sq_bytes.size() - off, 8u * 1024u * 1024u));
        if (!ReadFile(h, sq_bytes.data() + off, want, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        off += got;
    }
    CloseHandle(h);

    wchar_t tmp_dir[MAX_PATH]{};
    const DWORD td_len = GetTempPathW(MAX_PATH, tmp_dir);
    static std::atomic<uint32_t> s_prev_seq{1};
    wchar_t tmp_db[MAX_PATH + 64]{};
    std::swprintf(tmp_db, MAX_PATH + 64, L"%scspturbo_prev_%u_%u.sqlite",
                  (td_len > 0 && td_len < MAX_PATH) ? tmp_dir : L"",
                  static_cast<unsigned>(GetCurrentProcessId()),
                  static_cast<unsigned>(s_prev_seq.fetch_add(1, std::memory_order_relaxed)));

    if (!write_file_bytes(tmp_db, sq_bytes.data(), sq_bytes.size())) return false;

    bool found = false;
    void* db = nullptr;
    const std::string tmp_u8 = wide_to_utf8(tmp_db);
    if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db) {
        void* st = nullptr;
        if (sq.prepare_v2(db, "SELECT ImageData FROM CanvasPreview LIMIT 1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            if (sq.step(st) == WinSqlite3Api::kRow) {
                const auto* blob = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 0));
                const int   blen = sq.column_bytes(st, 0);
                static constexpr uint8_t kPngSig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
                if (blob && blen >= 16 && std::memcmp(blob, kPngSig, 8) == 0) {
                    out_png.assign(blob, blob + static_cast<size_t>(blen));
                    found = true;
                }
            }
            sq.finalize(st);
        }
        sq.close_v2(db);
    }
    DeleteFileW(tmp_db);
    return found;
}

// ============================================================================
// Extract Canvas Dimensions, Embedded Preview PNG & Layer Tile Grids from .clip
// Used strictly for legacy fallback preview synthesis (commits with NULL preview_hash).
// ============================================================================
struct ClipPreviewLayerGrid {
    int32_t off_w      = 0;
    int32_t off_h      = 0;
    int32_t tiles_x    = 0;
    int32_t tiles_y    = 0;
    int32_t offset_x   = 0;
    int32_t offset_y   = 0;
    int32_t opacity    = 256;
    bool    visible    = true;
    bool    is_mask    = false;
};

struct ClipPreviewLayout {
    int32_t                                               canvas_w = 0;
    int32_t                                               canvas_h = 0;
    std::vector<uint8_t>                                  preview_png;
    std::unordered_map<std::string, ClipPreviewLayerGrid> ext_grids;
};

// Exact Offscreen.Attribute binary Parameter header parser verified on live CSP 5.2.1.0 .clip files:
//   00000009 "Parameter" ... [u32_be w @ +38] [u32_be h @ +42] [u32_be tiles_x @ +46] [u32_be tiles_y @ +50]
inline bool parse_offscreen_attribute_dims(
    const uint8_t* ab,
    int            al,
    int32_t&       out_w,
    int32_t&       out_h,
    int32_t&       out_tx,
    int32_t&       out_ty
) noexcept {
    if (!ab || al < 54) return false;
    const uint32_t ow = clip_be::read32(ab + 38);
    const uint32_t oh = clip_be::read32(ab + 42);
    const uint32_t tx = clip_be::read32(ab + 46);
    const uint32_t ty = clip_be::read32(ab + 50);
    if (ow == 0 || ow > 65536 || oh == 0 || oh > 65536 || tx == 0 || tx > 512 || ty == 0 || ty > 512) {
        return false;
    }
    out_w  = static_cast<int32_t>(ow);
    out_h  = static_cast<int32_t>(oh);
    out_tx = static_cast<int32_t>(tx);
    out_ty = static_cast<int32_t>(ty);
    return true;
}

inline bool extract_clip_preview_layout(const std::wstring& clip_path, ClipPreviewLayout& out) {
    out = {};
    const auto& sq = WinSqlite3Api::get();
    if (!sq.ready() || clip_path.empty()) return false;

    HANDLE h = CreateFileW(clip_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    uint8_t hdr[80]{};
    DWORD got = 0;
    if (!ReadFile(h, hdr, sizeof(hdr), &got, nullptr) || got < 64u ||
        std::memcmp(hdr, "CSFCHUNK", 8) != 0 || std::memcmp(hdr + 24, "CHNKHead", 8) != 0) {
        CloseHandle(h);
        return false;
    }
    const uint64_t sqli_off = clip_be::read64(hdr + 0x30);
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(sqli_off);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) { CloseHandle(h); return false; }

    uint8_t sq_hdr[16]{};
    if (!ReadFile(h, sq_hdr, 16, &got, nullptr) || got != 16 || std::memcmp(sq_hdr, "CHNKSQLi", 8) != 0) {
        CloseHandle(h);
        return false;
    }
    const uint64_t sq_len = clip_be::read64(sq_hdr + 8);
    if (sq_len < 100u || sq_len > (64ULL << 20)) { CloseHandle(h); return false; }

    std::vector<uint8_t> sq_bytes(static_cast<size_t>(sq_len));
    size_t off = 0;
    while (off < sq_bytes.size()) {
        const DWORD want = static_cast<DWORD>(std::min<size_t>(sq_bytes.size() - off, 8u * 1024u * 1024u));
        if (!ReadFile(h, sq_bytes.data() + off, want, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        off += got;
    }
    CloseHandle(h);

    wchar_t tmp_dir[MAX_PATH]{};
    const DWORD td_len = GetTempPathW(MAX_PATH, tmp_dir);
    static std::atomic<uint32_t> s_lay_seq{1};
    wchar_t tmp_db[MAX_PATH + 64]{};
    std::swprintf(tmp_db, MAX_PATH + 64, L"%scspturbo_play_%u_%u.sqlite",
                  (td_len > 0 && td_len < MAX_PATH) ? tmp_dir : L"",
                  static_cast<unsigned>(GetCurrentProcessId()),
                  static_cast<unsigned>(s_lay_seq.fetch_add(1, std::memory_order_relaxed)));

    if (!write_file_bytes(tmp_db, sq_bytes.data(), sq_bytes.size())) return false;

    bool opened = false;
    void* db = nullptr;
    const std::string tmp_u8 = wide_to_utf8(tmp_db);
    if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRO, nullptr) == WinSqlite3Api::kOk && db) {
        opened = true;
        auto has_col = [&](const char* tbl, const char* col) -> bool {
            std::string q = std::string("PRAGMA table_info(") + tbl + ");";
            void* st = nullptr;
            bool f = false;
            if (sq.prepare_v2(db, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    const auto* n = sq.column_text(st, 1);
                    if (n && std::strcmp(reinterpret_cast<const char*>(n), col) == 0) { f = true; break; }
                }
                sq.finalize(st);
            }
            return f;
        };

        // 1. CanvasPreview PNG
        if (has_col("CanvasPreview", "ImageData")) {
            void* st = nullptr;
            if (sq.prepare_v2(db, "SELECT ImageData FROM CanvasPreview LIMIT 1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                if (sq.step(st) == WinSqlite3Api::kRow) {
                    const auto* blob = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 0));
                    const int   blen = sq.column_bytes(st, 0);
                    static constexpr uint8_t kPngSig[8] = { 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
                    if (blob && blen >= 16 && std::memcmp(blob, kPngSig, 8) == 0) {
                        out.preview_png.assign(blob, blob + static_cast<size_t>(blen));
                    }
                }
                sq.finalize(st);
            }
        }

        // 2. CanvasWidth / CanvasHeight
        if (has_col("Canvas", "CanvasWidth") && has_col("Canvas", "CanvasHeight")) {
            void* st = nullptr;
            if (sq.prepare_v2(db, "SELECT CAST(CanvasWidth AS INTEGER), CAST(CanvasHeight AS INTEGER) FROM Canvas LIMIT 1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                if (sq.step(st) == WinSqlite3Api::kRow) {
                    out.canvas_w = sq.column_int(st, 0);
                    out.canvas_h = sq.column_int(st, 1);
                }
                sq.finalize(st);
            }
        }

        // 3. Offscreen -> Layer grid geometry (width/height/tiles_x/tiles_y/offsets/visibility/opacity)
        const char* lay_id = has_col("Layer", "MainId")      ? "MainId" : (has_col("Layer", "_PW_ID")      ? "_PW_ID" : nullptr);
        const char* mip_id = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
        const char* mi_id  = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
        const char* off_id = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
        const bool  has_attr   = has_col("Offscreen", "Attribute");
        const bool  has_mm_lid = has_col("Mipmap", "LayerId");
        const bool  has_mi_lid = has_col("MipmapInfo", "LayerId");
        const bool  has_of_lid = has_col("Offscreen", "LayerId");
        const auto  lid_cond   = [&](const char* alias, bool has_lid) -> std::string {
            if (!has_lid || !lay_id) return std::string();
            return std::string(" AND (") + alias + ".LayerId IS NULL OR " + alias + ".LayerId = 0 OR " + alias + ".LayerId = l." + lay_id + ")";
        };
        if (mip_id && mi_id && off_id && has_col("Offscreen", "BlockData") && has_col("Layer", "LayerRenderMipmap")) {
            const bool has_off_xy = has_col("Layer", "LayerOffsetX") && has_col("Layer", "LayerOffsetY");
            const bool has_rof_xy = has_col("Layer", "LayerRenderOffscrOffsetX") && has_col("Layer", "LayerRenderOffscrOffsetY");
            const bool has_vis    = has_col("Layer", "LayerVisibility");
            const bool has_op     = has_col("Layer", "LayerOpacity");
            std::string sql =
                std::string("SELECT CAST(o.BlockData AS TEXT), ") +
                (has_attr ? "o.Attribute, " : "NULL, ") +
                (has_off_xy ? "COALESCE(l.LayerOffsetX,0), COALESCE(l.LayerOffsetY,0), " : "0, 0, ") +
                (has_rof_xy ? "COALESCE(l.LayerRenderOffscrOffsetX,0), COALESCE(l.LayerRenderOffscrOffsetY,0), " : "0, 0, ") +
                (has_vis ? "COALESCE(l.LayerVisibility,1), " : "1, ") +
                (has_op  ? "COALESCE(l.LayerOpacity,256) " : "256 ") +
                "FROM Layer l "
                "JOIN Mipmap m ON m." + mip_id + " = l.LayerRenderMipmap" + lid_cond("m", has_mm_lid) + " "
                "JOIN MipmapInfo mi ON mi." + mi_id + " = m.BaseMipmapInfo" + lid_cond("mi", has_mi_lid) + " "
                "JOIN Offscreen o ON o." + off_id + " = mi.Offscreen" + lid_cond("o", has_of_lid) + " "
                "ORDER BY l.rowid ASC, o.rowid ASC;";
            void* st = nullptr;
            if (sq.prepare_v2(db, sql.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    const auto* extp = sq.column_text(st, 0);
                    if (!extp || std::strlen(reinterpret_cast<const char*>(extp)) != 40u) continue;
                    ClipPreviewLayerGrid g{};
                    g.offset_x = sq.column_int(st, 2) + sq.column_int(st, 4);
                    g.offset_y = sq.column_int(st, 3) + sq.column_int(st, 5);
                    g.visible  = (sq.column_int(st, 6) != 0);
                    g.opacity  = std::clamp(sq.column_int(st, 7), 0, 256);
                    g.is_mask  = false;
                    const auto* ab = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 1));
                    const int   al = sq.column_bytes(st, 1);
                    (void)parse_offscreen_attribute_dims(ab, al, g.off_w, g.off_h, g.tiles_x, g.tiles_y);
                    if (g.off_w <= 0 || g.tiles_x <= 0) {
                        g.off_w   = (out.canvas_w > 0) ? out.canvas_w : 256;
                        g.off_h   = (out.canvas_h > 0) ? out.canvas_h : 256;
                        g.tiles_x = std::max(1, (g.off_w + 255) / 256);
                        g.tiles_y = std::max(1, (g.off_h + 255) / 256);
                    }
                    out.ext_grids[reinterpret_cast<const char*>(extp)] = g;
                }
                sq.finalize(st);
            }
            // Also record every layer mask ExternalID with is_mask = true so legacy fallback
            // synthesis skips masks instead of painting solid gray blocks over artwork!
            if (has_col("Layer", "LayerLayerMaskMipmap")) {
                std::string msql =
                    "SELECT CAST(o.BlockData AS TEXT) "
                    "FROM Layer l "
                    "JOIN Mipmap m ON m." + std::string(mip_id) + " = l.LayerLayerMaskMipmap" + lid_cond("m", has_mm_lid) + " "
                    "JOIN MipmapInfo mi ON mi." + std::string(mi_id) + " = m.BaseMipmapInfo" + lid_cond("mi", has_mi_lid) + " "
                    "JOIN Offscreen o ON o." + std::string(off_id) + " = mi.Offscreen" + lid_cond("o", has_of_lid) + " "
                    "ORDER BY l.rowid ASC, o.rowid ASC;";
                void* mst = nullptr;
                if (sq.prepare_v2(db, msql.c_str(), -1, &mst, nullptr) == WinSqlite3Api::kOk && mst) {
                    while (sq.step(mst) == WinSqlite3Api::kRow) {
                        const auto* extp = sq.column_text(mst, 0);
                        if (!extp || std::strlen(reinterpret_cast<const char*>(extp)) != 40u) continue;
                        ClipPreviewLayerGrid mg{};
                        mg.visible = false;
                        mg.is_mask = true;
                        out.ext_grids[reinterpret_cast<const char*>(extp)] = mg;
                    }
                    sq.finalize(mst);
                }
            }
        }
        sq.close_v2(db);
    }
    DeleteFileW(tmp_db);
    return opened && (!out.preview_png.empty() || out.canvas_w > 0);
}

// ============================================================================
// Synthetic Spec-Compliant .clip Builder (for Offline Unit & Round-Trip Tests)
// ============================================================================
inline bool build_synthetic_test_clip(
    const std::wstring& out_path,
    const std::string&  ext_id_40,
    const std::vector<std::vector<uint8_t>>& tile_raw_buffers,
    uint32_t tile_w,
    uint32_t tile_h,
    std::string& err,
    const std::vector<uint8_t>* preview_png = nullptr
) {
    const auto& sq = WinSqlite3Api::get();
    if (!sq.ready()) { err = "winsqlite3.dll not available"; return false; }
    if (ext_id_40.size() != 40u) { err = "ext_id must be 40 ASCII bytes"; return false; }

    ClipBlockData bd;
    bd.tiles.resize(tile_raw_buffers.size());
    for (size_t i = 0; i < tile_raw_buffers.size(); ++i) {
        auto& t = bd.tiles[i];
        t.tile_index = static_cast<uint32_t>(i);
        t.width      = tile_w;
        t.height     = tile_h;
        if (tile_raw_buffers[i].empty()) {
            t.raw_len  = tile_w * tile_h * 5u;
            t.has_data = 0;
        } else {
            t.raw_len  = static_cast<uint32_t>(tile_raw_buffers[i].size());
            t.has_data = 1;
            if (!encode_tile_zlib_blob(tile_raw_buffers[i].data(), tile_raw_buffers[i].size(), t.compressed_blob, err)) {
                return false;
            }
        }
    }
    std::vector<uint8_t> pay;
    serialize_offscreen_block_data(bd, pay);

    std::vector<uint8_t> out;
    // CSFCHUNK header (24B)
    const char csf[8] = { 'C','S','F','C','H','U','N','K' };
    out.insert(out.end(), csf, csf + 8);
    clip_be::append64(out, 0u);  // backpatched
    clip_be::append64(out, 24u); // first_chunk_offset

    // CHNKHead (56B)
    const char hd[8] = { 'C','H','N','K','H','e','a','d' };
    out.insert(out.end(), hd, hd + 8);
    clip_be::append64(out, 40u);
    clip_be::append64(out, 0x100u);
    clip_be::append64(out, 0u); // chnk_sqli_offset backpatched at 0x30
    clip_be::append64(out, 16u);
    out.insert(out.end(), 16u, 0u);

    // CHNKExta at offset 0x50
    const uint64_t exta_off = out.size();
    const char ex[8] = { 'C','H','N','K','E','x','t','a' };
    out.insert(out.end(), ex, ex + 8);
    clip_be::append64(out, static_cast<uint64_t>(pay.size()) + 56u);
    clip_be::append64(out, 40u);
    out.insert(out.end(), ext_id_40.begin(), ext_id_40.end());
    clip_be::append64(out, static_cast<uint64_t>(pay.size()));
    out.insert(out.end(), pay.begin(), pay.end());

    // Build minimal real SQLite DB matching CSP's ExternalChunk + Layer + Mipmap + MipmapInfo + Offscreen schema
    const std::wstring tmp_db = out_path + L".syn.sqlite";
    DeleteFileW(tmp_db.c_str());
    void* db = nullptr;
    const std::string tmp_u8 = wide_to_utf8(tmp_db);
    if (sq.open_v2(tmp_u8.c_str(), &db, WinSqlite3Api::kOpenRW | WinSqlite3Api::kOpenCreate, nullptr) != WinSqlite3Api::kOk || !db) {
        err = "Failed creating synthetic SQLite DB";
        return false;
    }
    const char* ddl =
        "CREATE TABLE ExternalChunk(ExternalID BLOB, Offset INTEGER);"
        "CREATE TABLE Offscreen(_PW_ID INTEGER PRIMARY KEY, BlockData BLOB);"
        "CREATE TABLE MipmapInfo(_PW_ID INTEGER PRIMARY KEY, Offscreen INTEGER);"
        "CREATE TABLE Mipmap(_PW_ID INTEGER PRIMARY KEY, BaseMipmapInfo INTEGER);"
        "CREATE TABLE Layer(_PW_ID INTEGER PRIMARY KEY, LayerUuid BLOB, LayerRenderMipmap INTEGER, LayerLayerMaskMipmap INTEGER);";
    sq.exec(db, ddl, nullptr, nullptr, nullptr);
    {
        std::string ins = "INSERT INTO ExternalChunk VALUES('" + ext_id_40 + "'," + std::to_string(exta_off) + ");"
                          "INSERT INTO Offscreen VALUES(1, '" + ext_id_40 + "');"
                          "INSERT INTO MipmapInfo VALUES(1, 1);"
                          "INSERT INTO Mipmap VALUES(1, 1);"
                          "INSERT INTO Layer VALUES(1, X'0102030405060708090A0B0C0D0E0F10', 1, NULL);";
        sq.exec(db, ins.c_str(), nullptr, nullptr, nullptr);
        if (preview_png && !preview_png->empty()) {
            sq.exec(db, "CREATE TABLE CanvasPreview(_PW_ID INTEGER PRIMARY KEY, ImageData BLOB);", nullptr, nullptr, nullptr);
            void* pst = nullptr;
            if (sq.prepare_v2(db, "INSERT INTO CanvasPreview(_PW_ID, ImageData) VALUES(1, ?1);", -1, &pst, nullptr) == WinSqlite3Api::kOk && pst) {
                sq.bind_blob(pst, 1, preview_png->data(), static_cast<int>(preview_png->size()), WinSqlite3Api::transient_dtor());
                sq.step(pst);
                sq.finalize(pst);
            }
        }
    }
    sq.close_v2(db);

    std::vector<uint8_t> sq_bytes;
    const bool r_ok = read_file_bytes(tmp_db, sq_bytes);
    DeleteFileW(tmp_db.c_str());
    if (!r_ok) { err = "Failed reading synthetic SQLite DB"; return false; }

    const uint64_t sqli_off = out.size();
    const char sqt[8] = { 'C','H','N','K','S','Q','L','i' };
    out.insert(out.end(), sqt, sqt + 8);
    clip_be::append64(out, static_cast<uint64_t>(sq_bytes.size()));
    out.insert(out.end(), sq_bytes.begin(), sq_bytes.end());

    const char ft[8] = { 'C','H','N','K','F','o','o','t' };
    out.insert(out.end(), ft, ft + 8);
    clip_be::append64(out, 0u);

    clip_be::write64(out.data() + 0x30, sqli_off);
    clip_be::write64(out.data() + 0x08, static_cast<uint64_t>(out.size()));

    if (!write_file_bytes(out_path, out.data(), out.size())) {
        err = "Failed writing synthetic .clip";
        return false;
    }
    return true;
}

} // namespace csp_turbo
