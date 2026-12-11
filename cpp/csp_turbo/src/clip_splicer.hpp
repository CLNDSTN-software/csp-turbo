#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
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
};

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

// ============================================================================
// Full .clip Container Verification (Header + CHNKHead + CHNKExta Adler-32 + SQLite)
// ============================================================================
inline bool verify_clip_file(const std::wstring& clip_path, std::string& err, bool check_sqlite = true) {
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
    std::unordered_map<std::string, uint64_t> exta_offsets;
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
// Splice Updated 256x256 Tiles into a Base .clip -> Non-Destructive Output .clip
// ============================================================================
inline bool splice_clip_tiles(
    const std::wstring& base_clip_path,
    const std::wstring& out_clip_path,
    const std::unordered_map<std::string, std::vector<ClipTileOverride>>& overrides_by_ext_id,
    std::string& err,
    const std::vector<uint8_t>* override_preview_png = nullptr,
    int32_t override_preview_w = 0,
    int32_t override_preview_h = 0
) {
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

    // Fast path: no tile overrides and no preview update -> clean copy & verify
    if (overrides_by_ext_id.empty() && !has_preview_override) {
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

    // Assemble output buffer: CSFCHUNK header (24B) + CHNKHead + CHNKExta(s) + updated CHNKSQLi + CHNKFoot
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
            auto oit = overrides_by_ext_id.find(c.ext_id);
            if (oit != overrides_by_ext_id.end() && !oit->second.empty()) {
                // Parse existing Offscreen.BlockData, patch modified tile(s), re-serialize!
                const uint64_t pay_len = clip_be::read64(src.data() + c.src_off + 64);
                const uint8_t* pay_ptr = src.data() + c.src_off + 72;
                ClipBlockData bd;
                if (!parse_offscreen_block_data(pay_ptr, static_cast<size_t>(pay_len), bd, err)) {
                    return false;
                }
                for (const auto& ov : oit->second) {
                    if (ov.tile_index >= bd.tiles.size()) continue;
                    auto& dst_t = bd.tiles[ov.tile_index];
                    dst_t.tile_index = ov.tile_index;
                    if (ov.width > 0)   dst_t.width   = ov.width;
                    if (ov.height > 0)  dst_t.height  = ov.height;
                    if (ov.raw_len > 0) dst_t.raw_len = ov.raw_len;
                    if (ov.is_empty || ov.raw_pixels.empty()) {
                        dst_t.has_data = 0;
                        dst_t.compressed_blob.clear();
                    } else {
                        dst_t.has_data = 1;
                        dst_t.raw_len  = static_cast<uint32_t>(ov.raw_pixels.size());
                        if (!encode_tile_zlib_blob(ov.raw_pixels.data(), ov.raw_pixels.size(), dst_t.compressed_blob, err)) {
                            return false;
                        }
                    }
                }
                std::vector<uint8_t> new_pay;
                serialize_offscreen_block_data(bd, new_pay);

                // Emit rebuilt CHNKExta framing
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

    // Extract CHNKSQLi to a temp file, update ExternalChunk.Offset for all CHNKExta chunks, read back!
    const auto& sq_chunk = chunks[static_cast<size_t>(sqli_idx)];
    const std::wstring tmp_sq = out_clip_path + L".sqli.tmp";
    if (!write_file_bytes(tmp_sq, src.data() + sq_chunk.src_off + 16u, static_cast<size_t>(sq_chunk.body_len))) {
        err = "Failed to extract CHNKSQLi temp DB";
        return false;
    }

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

        const char* mip_id  = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
        const char* mi_id   = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
        const char* off_id  = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
        const char* msk_col = has_col("Layer", "LayerLayerMaskMipmap") ? "LayerLayerMaskMipmap"
                            : (has_col("Layer", "LayerMaskMipmap") ? "LayerMaskMipmap" : nullptr);

        if (mip_id && mi_id && off_id &&
            has_col("Layer", "LayerUuid") && has_col("Layer", "LayerRenderMipmap") &&
            has_col("Mipmap", "BaseMipmapInfo") && has_col("Offscreen", "BlockData")) {
            std::string sql =
                std::string("SELECT l.LayerUuid, CAST(or1.BlockData AS TEXT), ") +
                (msk_col ? "CAST(om1.BlockData AS TEXT) " : "NULL ") +
                "FROM Layer l "
                "LEFT JOIN Mipmap mr ON mr." + mip_id + " = l.LayerRenderMipmap "
                "LEFT JOIN MipmapInfo mir ON mir." + mi_id + " = mr.BaseMipmapInfo "
                "LEFT JOIN Offscreen or1 ON or1." + off_id + " = mir.Offscreen ";
            if (msk_col) {
                sql += std::string("LEFT JOIN Mipmap mm ON mm.") + mip_id + " = l." + msk_col + " "
                       "LEFT JOIN MipmapInfo mim ON mim." + mi_id + " = mm.BaseMipmapInfo "
                       "LEFT JOIN Offscreen om1 ON om1." + off_id + " = mim.Offscreen ";
            }
            sql += ";";

            void* st = nullptr;
            if (sq.prepare_v2(db, sql.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                static constexpr char kHex[] = "0123456789ABCDEF";
                while (sq.step(st) == WinSqlite3Api::kRow) {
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
        const char* mip_id = has_col("Mipmap", "MainId")     ? "MainId" : (has_col("Mipmap", "_PW_ID")     ? "_PW_ID" : nullptr);
        const char* mi_id  = has_col("MipmapInfo", "MainId") ? "MainId" : (has_col("MipmapInfo", "_PW_ID") ? "_PW_ID" : nullptr);
        const char* off_id = has_col("Offscreen", "MainId")  ? "MainId" : (has_col("Offscreen", "_PW_ID")  ? "_PW_ID" : nullptr);
        const bool  has_attr = has_col("Offscreen", "Attribute");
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
                "JOIN Mipmap m ON m." + mip_id + " = l.LayerRenderMipmap "
                "JOIN MipmapInfo mi ON mi." + mi_id + " = m.BaseMipmapInfo "
                "JOIN Offscreen o ON o." + off_id + " = mi.Offscreen;";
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
                    // Offscreen.Attribute fixed-16.16 header verified on CSP 5.2.1.0:
                    //   u32_be[10]>>16 = off_w, u32_be[11]>>16 = off_h, u32_be[12]>>16 = tiles_x, u32_be[13]>>16 = tiles_y
                    if (ab && al >= 56) {
                        const uint32_t ow = clip_be::read32(ab + 40) >> 16;
                        const uint32_t oh = clip_be::read32(ab + 44) >> 16;
                        const uint32_t tx = clip_be::read32(ab + 48) >> 16;
                        const uint32_t ty = clip_be::read32(ab + 52) >> 16;
                        if (ow > 0 && ow <= 65536 && oh > 0 && oh <= 65536 && tx > 0 && tx <= 512 && ty > 0 && ty <= 512) {
                            g.off_w   = static_cast<int32_t>(ow);
                            g.off_h   = static_cast<int32_t>(oh);
                            g.tiles_x = static_cast<int32_t>(tx);
                            g.tiles_y = static_cast<int32_t>(ty);
                        }
                    }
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
