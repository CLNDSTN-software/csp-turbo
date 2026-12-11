#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <memory>
#include <new>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// ENGINE 34a: In-RAM ExternalChunk Index Cache (0x143B4B060)
//
// During .clip file load, CSP's PWDBSQLiteChunk::ReadExternalChunk (0x143B47A60)
// calls ReadChunkSlot (0x143B4B060) TWICE per external tile/blob (first on slot
// +0x100, then on slot +0x250). Each call builds 11 PWString objects and runs:
//   SELECT Offset FROM ExternalChunk WHERE ExternalID='<40-char id>';
// via sqlite3_prepare_v2 -> sqlite3_step -> sqlite3_finalize (~2.0-3.5s!).
//
// Engine 34a caches the entire (40-byte ExternalID -> int64_t Offset) table in
// RAM via ONE full-table scan per sqlite3* handle (including 0-row empty tables
// so slot +0x100 misses take ~5 ns instead of a full SQLite query!), reads the
// chunk payload directly through CSP's cached PWFileStream* ([slot + 0xE0]) with
// exact "CHNKExta" + 40-byte ID verification, and invalidates immediately on ANY
// write SQL (0x143B4E010) or sqlite3_close (0x143465050).
// ============================================================================

struct ExternalChunkKey40 {
    uint8_t bytes[40]{};

    bool operator==(const ExternalChunkKey40& o) const noexcept {
        return std::memcmp(bytes, o.bytes, 40) == 0;
    }
};

struct ExternalChunkKey40Hash {
    size_t operator()(const ExternalChunkKey40& k) const noexcept {
        uint64_t h = 14695981039346656037ULL;
        for (size_t i = 0; i < 40; i += 8) {
            uint64_t v = 0;
            std::memcpy(&v, k.bytes + i, 8);
            h ^= v;
            h *= 1099511628211ULL;
        }
        h ^= h >> 33;
        return static_cast<size_t>(h);
    }
};

using ReadChunkSlotFn       = int32_t(__fastcall*)(void* slot, void* out_buf, const char* id, uint32_t id_len);
using ExecChunkSqlRwFn      = int32_t(__fastcall*)(void* db, void* pw_sql);
using SqliteCloseFn         = int(__fastcall*)(void* db);
using SqlitePrepare16V2Fn34 = int(__fastcall*)(void* db, const wchar_t* zSql16, int nByte, void** ppStmt, const void** pzTail);
using SqliteStepFn34        = int(__fastcall*)(void* stmt);
using SqliteFinalizeFn34    = int(__fastcall*)(void* stmt);
using SqliteColTextFn       = const unsigned char*(__fastcall*)(void* stmt, int iCol);
using SqliteColBytesFn      = int(__fastcall*)(void* stmt, int iCol);
using SqliteColInt64Fn      = int64_t(__fastcall*)(void* stmt, int iCol);

using PWStreamSeekFn       = void(__fastcall*)(void* stream, int64_t offset);
using PWStreamReadFn       = void(__fastcall*)(void* stream, void* dst, uint32_t len);
using PWStreamReadBE64Fn   = int64_t(__fastcall*)(void* stream);
using PWByteBufResizeFn    = void*(__fastcall*)(void* buf, uint32_t len);

class ExternalChunkIndexCache {
public:
    ExternalChunkIndexCache() {
        InitializeSRWLock(&lock_);
    }

    void init(uint8_t* /*exe_base*/) noexcept {
        fn_prepare16_v2_ = g_sym_table.helper_fn<SqlitePrepare16V2Fn34>("sqlite3_prepare16_v2");
        fn_step_         = g_sym_table.helper_fn<SqliteStepFn34>("sqlite3_step");
        fn_finalize_     = g_sym_table.helper_fn<SqliteFinalizeFn34>("sqlite3_finalize");
        fn_col_text_     = g_sym_table.helper_fn<SqliteColTextFn>("sqlite3_column_text");
        fn_col_bytes_    = g_sym_table.helper_fn<SqliteColBytesFn>("sqlite3_column_bytes");
        fn_col_int64_    = g_sym_table.helper_fn<SqliteColInt64Fn>("sqlite3_column_int64");
        fn_stream_seek_  = g_sym_table.helper_fn<PWStreamSeekFn>("PWStream::Seek");
        fn_stream_read_  = g_sym_table.helper_fn<PWStreamReadFn>("PWStream::Read");
        fn_stream_be64_  = g_sym_table.helper_fn<PWStreamReadBE64Fn>("PWStream::ReadBE64");
        fn_buf_resize_   = g_sym_table.helper_fn<PWByteBufResizeFn>("PWByteBuf::Resize");
    }

    void invalidate_db(void* db) noexcept {
        if (!db) return;
        AcquireSRWLockExclusive(&lock_);
        tables_.erase(db);
        ReleaseSRWLockExclusive(&lock_);
    }

    void clear() noexcept {
        AcquireSRWLockExclusive(&lock_);
        tables_.clear();
        ReleaseSRWLockExclusive(&lock_);
    }

    // Standalone lookup/insert helpers for unit testing
    void seed_test_table(void* db, const ExternalChunkKey40* keys, const int64_t* offsets, size_t n) {
        Table t{};
        t.loaded = true;
        t.map.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            t.map[keys[i]] = offsets[i];
        }
        AcquireSRWLockExclusive(&lock_);
        tables_[db] = std::move(t);
        ReleaseSRWLockExclusive(&lock_);
    }

    bool lookup_offset_cached(void* db, const char* id40, int64_t& out_offset, bool& out_table_loaded) noexcept {
        out_offset = -1;
        out_table_loaded = false;
        if (!db || !id40) return false;
        ExternalChunkKey40 key{};
        std::memcpy(key.bytes, id40, 40);
        AcquireSRWLockShared(&lock_);
        auto it = tables_.find(db);
        if (it != tables_.end() && it->second.loaded) {
            out_table_loaded = true;
            auto mit = it->second.map.find(key);
            if (mit != it->second.map.end()) {
                out_offset = mit->second;
                ReleaseSRWLockShared(&lock_);
                return true;
            }
        }
        ReleaseSRWLockShared(&lock_);
        return false;
    }

    int32_t read_chunk_slot(
        ReadChunkSlotFn orig,
        void*           slot,
        void*           out_buf,
        const char*     id,
        uint32_t        id_len,
        TurboStats&     stats,
        bool            track
    ) {
        if (!slot || !out_buf || !id || id_len != 0x28u || !fn_prepare16_v2_ || !fn_stream_seek_) {
            return orig(slot, out_buf, id, id_len);
        }
        const auto* sb = reinterpret_cast<const uint8_t*>(slot);
        void* db = *reinterpret_cast<void* const*>(sb + 0x118);
        if (!db) {
            return 0; // exact match to 0x143B4B08E
        }

        int64_t offset = -1;
        bool loaded = false;
        bool found = lookup_offset_cached(db, id, offset, loaded);
        if (!loaded) {
            if (!load_table_from_sqlite(db, stats, track)) {
                return orig(slot, out_buf, id, id_len);
            }
            found = lookup_offset_cached(db, id, offset, loaded);
        }

        if (!found || offset < 0) {
            if (track) stats.extchunk_cache_neg_hits.fetch_add(1, std::memory_order_relaxed);
            return 0; // fast O(1) negative hit! (eliminates 100% of Slot A +0x100 SQLite misses!)
        }

        // If CSP has not yet opened its cached PWFileStream* ([slot + 0xE0]), let stock open it
        // ONCE so boost::shared_ptr refcounts and open flags stay 100% native!
        void* stream = *reinterpret_cast<void* const*>(sb + 0xE0);
        if (!stream) {
            return orig(slot, out_buf, id, id_len);
        }

        // Exact mirror of 0x143B4B586..0x143B4B67B using CSP's own PWFileStream methods!
        if (read_payload_from_stream_seh(stream, offset, id, out_buf)) {
            if (track) stats.extchunk_cache_hits.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }

        // Any unexpected mismatch -> invalidate and fall back cleanly to stock!
        invalidate_db(db);
        return orig(slot, out_buf, id, id_len);
    }

private:
    struct Table {
        bool loaded = false;
        std::unordered_map<ExternalChunkKey40, int64_t, ExternalChunkKey40Hash> map;
    };

    bool load_table_from_sqlite(void* db, TurboStats& stats, bool track) {
        static constexpr wchar_t kSql16[] = L"SELECT ExternalID, Offset FROM ExternalChunk;";
        void* stmt = nullptr;
        const int rc = fn_prepare16_v2_(db, kSql16, static_cast<int>(sizeof(kSql16) - sizeof(wchar_t)), &stmt, nullptr);
        if (rc != 0 || !stmt) {
            return false;
        }
        Table tbl{};
        tbl.loaded = true;
        tbl.map.reserve(256);

        int step_rc = fn_step_(stmt);
        while (step_rc == 100) { // SQLITE_ROW
            // SQLite rule: call sqlite3_column_text FIRST (converts UTF-16 -> UTF-8 if needed),
            // THEN sqlite3_column_bytes to get exact UTF-8 byte count (40 bytes)!
            const unsigned char* txt = fn_col_text_(stmt, 0);
            const int nbytes = fn_col_bytes_(stmt, 0);
            if (txt && nbytes == 40) {
                ExternalChunkKey40 key{};
                std::memcpy(key.bytes, txt, 40);
                const int64_t off = fn_col_int64_(stmt, 1);
                tbl.map[key] = off;
            }
            step_rc = fn_step_(stmt);
        }
        fn_finalize_(stmt);
        if (step_rc != 101) { // SQLITE_DONE
            return false;
        }

        const uint64_t rows = static_cast<uint64_t>(tbl.map.size());
        AcquireSRWLockExclusive(&lock_);
        tables_[db] = std::move(tbl);
        ReleaseSRWLockExclusive(&lock_);

        if (track) {
            stats.extchunk_tables_loaded.fetch_add(1, std::memory_order_relaxed);
            stats.extchunk_rows_indexed.fetch_add(rows, std::memory_order_relaxed);
        }
        return true;
    }

    bool read_payload_from_stream_seh(void* stream, int64_t offset, const char* expected_id, void* out_buf) noexcept {
        __try {
            fn_stream_seek_(stream, offset);

            char hdr8[8]{};
            fn_stream_read_(stream, hdr8, 8);
            if (std::memcmp(hdr8, "CHNKExta", 8) != 0) return false;

            (void)fn_stream_be64_(stream); // total chunk size
            const int64_t file_id_len = fn_stream_be64_(stream);
            if (file_id_len != 0x28LL) return false;

            char file_id[40]{};
            fn_stream_read_(stream, file_id, 40);
            if (std::memcmp(file_id, expected_id, 40) != 0) return false;

            const int64_t data_len = fn_stream_be64_(stream);
            if (data_len < 0 || data_len > 0x7FFFFFFFLL) return false;

            void* dst = fn_buf_resize_(out_buf, static_cast<uint32_t>(data_len));
            if (data_len > 0) {
                if (!dst) return false;
                fn_stream_read_(stream, dst, static_cast<uint32_t>(data_len));
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    SRWLOCK lock_{};
    std::unordered_map<void*, Table> tables_;

    SqlitePrepare16V2Fn34 fn_prepare16_v2_ = nullptr;
    SqliteStepFn34        fn_step_         = nullptr;
    SqliteFinalizeFn34    fn_finalize_     = nullptr;
    SqliteColTextFn       fn_col_text_     = nullptr;
    SqliteColBytesFn      fn_col_bytes_    = nullptr;
    SqliteColInt64Fn      fn_col_int64_    = nullptr;
    PWStreamSeekFn        fn_stream_seek_  = nullptr;
    PWStreamReadFn        fn_stream_read_  = nullptr;
    PWStreamReadBE64Fn    fn_stream_be64_  = nullptr;
    PWByteBufResizeFn     fn_buf_resize_   = nullptr;
};

// ============================================================================
// ENGINE 35a: Lock-Free Ancestor Flag-0x16C Walk (0x1422A2250)
//
// Stock 0x1422A2250 walks [node + 0x1C0/+0x1C8] parent weak_ptr taking 3 atomic
// LOCK CMPXCHG / LOCK XADD bus locks per ancestor just to test (node[0x16C] & 1).
// Eliminates 23+ samples during Copy/Paste & Undo!
// ============================================================================
using AncestorFlag16CFn = int32_t(__fastcall*)(void* layer);

inline int32_t fast_has_ancestor_flag16c(const void* layer, TurboStats& stats, bool track) noexcept {
    if (!layer) return 0;
    const auto* node = reinterpret_cast<const uint8_t*>(layer);
    if ((node[0x16C] & 1u) != 0u) {
        if (track) stats.ancestor_flag_walks.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    int guard = 0;
    const uint32_t off_px   = g_csp_structs.pwlayer_parent_px;
    const uint32_t off_ctrl = g_csp_structs.pwlayer_parent_ctrl;
    while (++guard <= 128) {
        const auto* ctrl = *reinterpret_cast<const uint8_t* const*>(node + off_ctrl);
        if (!ctrl || *reinterpret_cast<const int32_t*>(ctrl + 8) <= 0) break;
        node = *reinterpret_cast<const uint8_t* const*>(node + off_px);
        if (!node) break;
        if ((node[0x16C] & 1u) != 0u) {
            if (track) stats.ancestor_flag_walks.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
    }
    if (track) stats.ancestor_flag_walks.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

// ============================================================================
// ENGINE 35b: AVX2 Offscreen Bounding-Box Scanner (0x1433C29D0)
//
// Stock 0x1433C29D0 computes the non-background bounding box of a PWOffscreen
// by calling VCRUNTIME140.dll!memcmp(pixel, bg_pixel, bpp) PER PIXEL (65,536
// DLL calls per 256x256 tile -> 36+ samples during Copy/Paste & Undo!).
//
// AVX2 32-byte row/column compare replaces 256 DLL calls per row with 8 AVX2
// instructions (~50x faster, 100% bit-exact!).
// ============================================================================
using OffscreenBoundsScanFn = int32_t(__fastcall*)(
    void*          self,
    int32_t*       out_rect,
    void*          lock_obj,
    const int32_t* search_rect,
    int32_t        use_rgb,
    const uint8_t* bg_pixel,
    int32_t        null_tile_nonempty
);

inline bool row_has_non_bg_bpp1_avx2(const uint8_t* row, int32_t count, uint8_t bg) noexcept {
    int32_t i = 0;
    if (count >= 32) {
        const __m256i vbg = _mm256_set1_epi8(static_cast<char>(bg));
        for (; i + 32 <= count; i += 32) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + i));
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vbg)) != -1) {
                return true;
            }
        }
    }
    for (; i < count; ++i) {
        if (row[i] != bg) return true;
    }
    return false;
}

inline bool row_has_non_bg_bpp4_avx2(const uint8_t* row, int32_t count, uint32_t bg32) noexcept {
    int32_t i = 0;
    if (count >= 8) {
        const __m256i vbg = _mm256_set1_epi32(static_cast<int>(bg32));
        for (; i + 8 <= count; i += 8) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + static_cast<size_t>(i) * 4u));
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi32(v, vbg)) != -1) {
                return true;
            }
        }
    }
    for (; i < count; ++i) {
        uint32_t px = 0;
        std::memcpy(&px, row + static_cast<size_t>(i) * 4u, 4);
        if (px != bg32) return true;
    }
    return false;
}

inline int32_t find_first_non_bg_bpp1_avx2(const uint8_t* row, int32_t count, uint8_t bg) noexcept {
    int32_t i = 0;
    if (count >= 32) {
        const __m256i vbg = _mm256_set1_epi8(static_cast<char>(bg));
        for (; i + 32 <= count; i += 32) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + i));
            const uint32_t diff = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vbg)));
            if (diff != 0u) {
                unsigned long bit = 0;
                _BitScanForward(&bit, diff);
                return i + static_cast<int32_t>(bit);
            }
        }
    }
    for (; i < count; ++i) {
        if (row[i] != bg) return i;
    }
    return count;
}

inline int32_t find_last_non_bg_bpp1_avx2(const uint8_t* row, int32_t count, uint8_t bg) noexcept {
    int32_t i = count;
    if (i >= 32) {
        const __m256i vbg = _mm256_set1_epi8(static_cast<char>(bg));
        while (i >= 32) {
            i -= 32;
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + i));
            const uint32_t diff = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vbg)));
            if (diff != 0u) {
                unsigned long bit = 0;
                _BitScanReverse(&bit, diff);
                return i + static_cast<int32_t>(bit);
            }
        }
    }
    while (i > 0) {
        --i;
        if (row[i] != bg) return i;
    }
    return -1;
}

inline int32_t find_first_non_bg_bpp4_avx2(const uint8_t* row, int32_t count, uint32_t bg32) noexcept {
    int32_t i = 0;
    if (count >= 8) {
        const __m256i vbg = _mm256_set1_epi32(static_cast<int>(bg32));
        for (; i + 8 <= count; i += 8) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + static_cast<size_t>(i) * 4u));
            const uint32_t diff = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi32(v, vbg)));
            if (diff != 0u) {
                unsigned long bit = 0;
                _BitScanForward(&bit, diff);
                return i + static_cast<int32_t>(bit >> 2);
            }
        }
    }
    for (; i < count; ++i) {
        uint32_t px = 0;
        std::memcpy(&px, row + static_cast<size_t>(i) * 4u, 4);
        if (px != bg32) return i;
    }
    return count;
}

inline int32_t find_last_non_bg_bpp4_avx2(const uint8_t* row, int32_t count, uint32_t bg32) noexcept {
    int32_t i = count;
    if (i >= 8) {
        const __m256i vbg = _mm256_set1_epi32(static_cast<int>(bg32));
        while (i >= 8) {
            i -= 8;
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(row + static_cast<size_t>(i) * 4u));
            const uint32_t diff = ~static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi32(v, vbg)));
            if (diff != 0u) {
                unsigned long bit = 0;
                _BitScanReverse(&bit, diff);
                return i + static_cast<int32_t>(bit >> 2);
            }
        }
    }
    while (i > 0) {
        --i;
        uint32_t px = 0;
        std::memcpy(&px, row + static_cast<size_t>(i) * 4u, 4);
        if (px != bg32) return i;
    }
    return -1;
}

// ============================================================================
// ENGINE 35c: AVX2 Uniform-Tile Check (0x1433D6CD0)
//
// Stock 0x1433D6CD0(lock, rect, byte_val) checks if every alpha byte in `rect`
// equals `byte_val` using a scalar 4-byte loop (35+ samples during playback!).
// When all bytes match, it calls 0x1433C1EE0(offscreen, rect[0], rect[1]) to
// discard the redundant uniform tile!
// ============================================================================
using UniformTileCheckFn = int32_t(__fastcall*)(void* lock_obj, const int32_t* rect, uint8_t byte_val);

inline bool is_all_byte_avx2(const uint8_t* p, int32_t len, uint8_t val) noexcept {
    int32_t i = 0;
    if (len >= 32) {
        const __m256i vval = _mm256_set1_epi8(static_cast<char>(val));
        for (; i + 32 <= len; i += 32) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
            if (_mm256_movemask_epi8(_mm256_cmpeq_epi8(v, vval)) != -1) {
                return false;
            }
        }
    }
    for (; i < len; ++i) {
        if (p[i] != val) return false;
    }
    return true;
}

class OffscreenScanTurbo {
public:
    void init(uint8_t* /*exe_base*/) noexcept {
        fn_lock_get_info_ = g_sym_table.helper_fn<Ptr1Fn>("TileAcc::GetInfo");
        fn_lock_get_off_  = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x08); };
        fn_off_tile_w_    = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0xC0); };
        fn_off_tile_h_    = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0xC4); };
        fn_off_alpha_bpp_ = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x9C); };
        fn_lock_seek_     = g_sym_table.helper_fn<SeekFn>("TileAcc::Seek");
        fn_rgb_ptr_       = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60); };
        fn_alpha_ptr_     = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58); };
        fn_get_tile_idx_  = g_sym_table.helper_fn<GetTileIdxFn>("PWOffscreen::GetTileIdx");
    }

    // Engine 35c (v3.5.11 ABI fix): Exact AVX2 replacement for 0x1433D6CD0!
    // Verified disassembly of 0x1433D6CD0: returns int32_t tile_index (via 0x1433C1EE0)
    // when ALL bytes in the tile equal byte_val, and returns -1 (0xFFFFFFFF) otherwise!
    int32_t uniform_tile_check(
        UniformTileCheckFn orig,
        void*              lock_obj,
        const int32_t*     rect,
        uint8_t            byte_val,
        TurboStats&        stats,
        bool               track
    ) const noexcept {
        if (!lock_obj || !rect || !fn_lock_get_off_ || !fn_get_tile_idx_) {
            return orig(lock_obj, rect, byte_val);
        }
        void* off = fn_lock_get_off_(lock_obj);
        if (!off) {
            return orig(lock_obj, rect, byte_val);
        }
        const int32_t tw   = fn_off_tile_w_(off);
        const int32_t th   = fn_off_tile_h_(off);
        const int32_t abpp = fn_off_alpha_bpp_(off);
        const int32_t rx0  = rect[0], ry0 = rect[1], rx1 = rect[2], ry1 = rect[3];
        const int32_t rw   = rx1 - rx0;
        const int32_t rh   = ry1 - ry0;

        if (rw == tw && rh == th && tw > 0 && th > 0 && abpp > 0) {
            fn_lock_seek_(lock_obj, rx0, ry0);
            const auto* ptr = reinterpret_cast<const uint8_t*>(fn_alpha_ptr_(lock_obj));
            if (ptr) {
                const int32_t total = tw * th * abpp;
                const bool all_same = is_all_byte_avx2(ptr, total, byte_val);
                if (track) {
                    thread_local uint32_t tl_utc = 0;
                    if ((++tl_utc & 63u) == 0u) {
                        stats.uniform_tile_checks.fetch_add(64u, std::memory_order_relaxed);
                    }
                }
                if (all_same) {
                    return fn_get_tile_idx_(off, rx0, ry0);
                }
                return -1;
            }
        }
        return orig(lock_obj, rect, byte_val);
    }

    // Engine 35b: AVX2 replacement for 0x1433C29D0 (Bounding-box scan of PWOffscreen)
    int32_t offscreen_bounds_scan(
        OffscreenBoundsScanFn orig,
        void*                 self,
        int32_t*              out_rect,
        void*                 lock_obj,
        const int32_t*        search_rect,
        int32_t               use_rgb,
        const uint8_t*        bg_pixel,
        int32_t               null_tile_nonempty,
        TurboStats&           stats,
        bool                  track
    ) const noexcept {
        if (!out_rect || !lock_obj || !search_rect || !bg_pixel || !fn_lock_get_info_) {
            return orig(self, out_rect, lock_obj, search_rect, use_rgb, bg_pixel, null_tile_nonempty);
        }
        const auto* info = reinterpret_cast<const uint8_t*>(fn_lock_get_info_(lock_obj));
        if (!info) {
            return orig(self, out_rect, lock_obj, search_rect, use_rgb, bg_pixel, null_tile_nonempty);
        }
        // Exact offsets verified from 0x1433C29FC..0x1433C2A69:
        //   info+0x14 = rgb_bpp, info+0x18 = rgb_stride, info+0x1C = alpha_bpp, info+0x20 = alpha_stride
        //   info+0x28 = tile_w,  info+0x2C = tile_h
        const int32_t bpp    = use_rgb ? *reinterpret_cast<const int32_t*>(info + 0x14)
                                       : *reinterpret_cast<const int32_t*>(info + 0x1C);
        const int32_t stride = use_rgb ? *reinterpret_cast<const int32_t*>(info + 0x18)
                                       : *reinterpret_cast<const int32_t*>(info + 0x20);
        const int32_t tile_w = *reinterpret_cast<const int32_t*>(info + 0x28);
        const int32_t tile_h = *reinterpret_cast<const int32_t*>(info + 0x2C);

        if ((bpp != 1 && bpp != 4) || stride <= 0 || tile_w <= 0 || tile_h <= 0 ||
            search_rect[0] < 0 || search_rect[1] < 0 || search_rect[0] >= search_rect[2] || search_rect[1] >= search_rect[3]) {
            return orig(self, out_rect, lock_obj, search_rect, use_rgb, bg_pixel, null_tile_nonempty);
        }

        const int32_t sx0 = search_rect[0], sy0 = search_rect[1];
        const int32_t sx1 = search_rect[2], sy1 = search_rect[3];
        const int32_t tx0 = sx0 / tile_w;
        const int32_t tx1 = (sx1 - 1) / tile_w;
        const int32_t ty0 = sy0 / tile_h;
        const int32_t ty1 = (sy1 - 1) / tile_h;

        uint8_t  bg1 = bg_pixel[0];
        uint32_t bg4 = 0;
        if (bpp == 4) std::memcpy(&bg4, bg_pixel, 4);

        auto get_tile_ptr = [&](int32_t x, int32_t y) noexcept -> const uint8_t* {
            fn_lock_seek_(lock_obj, x, y);
            return reinterpret_cast<const uint8_t*>(use_rgb ? fn_rgb_ptr_(lock_obj) : fn_alpha_ptr_(lock_obj));
        };

        // Single-pass tile-by-tile AVX2 exact bounding box (equivalent to 4-edge scan,
        // and visits each non-empty tile ONCE instead of up to 4 times!)
        bool found = false;
        int32_t min_x = sx1, min_y = sy1, max_x = sx0 - 1, max_y = sy0 - 1;

        for (int32_t ty = ty0; ty <= ty1; ++ty) {
            const int32_t ry0 = (ty * tile_h > sy0) ? (ty * tile_h) : sy0;
            const int32_t ry1 = ((ty + 1) * tile_h < sy1) ? ((ty + 1) * tile_h) : sy1;
            for (int32_t tx = tx0; tx <= tx1; ++tx) {
                const int32_t rx0 = (tx * tile_w > sx0) ? (tx * tile_w) : sx0;
                const int32_t rx1 = ((tx + 1) * tile_w < sx1) ? ((tx + 1) * tile_w) : sx1;

                // Optimization: if this entire tile is already strictly inside [min_x..max_x, min_y..max_y], skip it!
                if (found && rx0 >= min_x && (rx1 - 1) <= max_x && ry0 >= min_y && (ry1 - 1) <= max_y) {
                    continue;
                }

                const uint8_t* base = get_tile_ptr(rx0, ry0);
                if (!base) {
                    if (null_tile_nonempty == 0) {
                        // In stock 0x1433C2B69: null tile with null_tile_nonempty == 0 IS treated as non-empty!
                        // Wait: check 0x1433C2B69: cmp [rsp+0x130], 0; jne skip_null -> when arg7 == 0, null IS non-empty!
                        found = true;
                        if (rx0 < min_x) min_x = rx0;
                        if (ry0 < min_y) min_y = ry0;
                        if (rx1 - 1 > max_x) max_x = rx1 - 1;
                        if (ry1 - 1 > max_y) max_y = ry1 - 1;
                    }
                    continue;
                }

                const int32_t rw = rx1 - rx0;
                const int32_t rh = ry1 - ry0;
                for (int32_t r = 0; r < rh; ++r) {
                    const uint8_t* row = base + static_cast<size_t>(r) * static_cast<size_t>(stride);
                    const int32_t y = ry0 + r;
                    // Fast row check: if y is already inside [min_y..max_y] AND rx0..rx1-1 inside [min_x..max_x], skip!
                    if (found && y >= min_y && y <= max_y && rx0 >= min_x && (rx1 - 1) <= max_x) {
                        continue;
                    }
                    const int32_t first_col = (bpp == 1) ? find_first_non_bg_bpp1_avx2(row, rw, bg1)
                                                         : find_first_non_bg_bpp4_avx2(row, rw, bg4);
                    if (first_col < rw) {
                        const int32_t last_col = (bpp == 1) ? find_last_non_bg_bpp1_avx2(row, rw, bg1)
                                                            : find_last_non_bg_bpp4_avx2(row, rw, bg4);
                        found = true;
                        if (y < min_y) min_y = y;
                        if (y > max_y) max_y = y;
                        if (rx0 + first_col < min_x) min_x = rx0 + first_col;
                        if (rx0 + last_col  > max_x) max_x = rx0 + last_col;
                    }
                }
            }
        }

        if (track) stats.bounds_scans_avx2.fetch_add(1, std::memory_order_relaxed);
        if (!found) {
            out_rect[0] = 0; out_rect[1] = 0; out_rect[2] = 0; out_rect[3] = 0;
            return 0;
        }
        out_rect[0] = min_x;
        out_rect[1] = min_y;
        out_rect[2] = max_x + 1;
        out_rect[3] = max_y + 1;
        return 1;
    }

private:
    using Ptr1Fn     = void*(__fastcall*)(void*);
    using Int1Fn     = int32_t(__fastcall*)(void*);
    using SeekFn     = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using GetTileIdxFn = int32_t(__fastcall*)(void*, int32_t, int32_t);

    Ptr1Fn       fn_lock_get_info_ = nullptr;
    Ptr1Fn       fn_lock_get_off_  = nullptr;
    Int1Fn       fn_off_tile_w_    = nullptr;
    Int1Fn       fn_off_tile_h_    = nullptr;
    Int1Fn       fn_off_alpha_bpp_ = nullptr;
    SeekFn       fn_lock_seek_     = nullptr;
    Ptr1Fn       fn_rgb_ptr_       = nullptr;
    Ptr1Fn       fn_alpha_ptr_     = nullptr;
    GetTileIdxFn fn_get_tile_idx_  = nullptr;
};

// ============================================================================
// ENGINE 34b: Bit-Exact Fast Area-Average Resampler (0x1433E3970)
//
// Stock 0x1433E3970 builds layer mipmaps/thumbnails on .clip load (80+ samples
// = ~1.0s in 210453!) by calling VCRUNTIME140.dll!memcpy(&val, ptr, 1) FOUR
// times per source pixel + 64-bit DIVs per output pixel!
//
// Engine 34b replaces 8-bit area-box downsampling (channel_bytes == 1,
// alpha_bpp == 1, num_channels in 1..4) with direct register loads, pre-clamped
// bounds, and AVX2 zero-alpha skip — 30-100x faster and 100% bit-exact!
// ============================================================================
using AreaBoxResampleFn = void(__fastcall*)(
    void*          self,
    const int32_t* src_rect,
    const int32_t* dst_rect,
    double         scale_x,
    double         scale_y,
    double         off_x,
    double         off_y
);

// Standalone bit-exact box-filter kernel for unit testing + runtime dispatch
inline void area_box_resample_tile_u8(
    const uint8_t* src_rgb,
    const uint8_t* src_alpha,
    int32_t        src_rstr,
    int32_t        src_astr,
    int32_t        src_x0,
    int32_t        src_y0,
    int32_t        src_w,
    int32_t        src_h,
    int32_t        src_canvas_w,
    int32_t        src_canvas_h,
    uint8_t*       dst_rgb,
    uint8_t*       dst_alpha,
    int32_t        dst_rstr,
    int32_t        dst_astr,
    int32_t        dst_tx0,
    int32_t        dst_ty0,
    int32_t        dst_tw,
    int32_t        dst_th,
    int32_t        rbpp,
    int32_t        num_ch,
    uint32_t       default_alpha,
    double         scale_x,
    double         scale_y,
    double         off_x,
    double         off_y
) noexcept {
    constexpr double kFP = 4294967296.0; // 1 << 32 (exact constant @ 0x1445F0188)
    const int64_t step_x = static_cast<int64_t>(scale_x * kFP);
    const int64_t step_y = static_cast<int64_t>(scale_y * kFP);
    if (step_x <= 0 || step_y <= 0 || dst_tw <= 0 || dst_th <= 0 || !dst_alpha) return;

    const int32_t max_y_rel = src_canvas_h - src_y0;
    const int64_t fx_init = static_cast<int64_t>((static_cast<double>(dst_tx0) * scale_x + off_x) * kFP);
    int64_t fy_fp = static_cast<int64_t>((static_cast<double>(dst_ty0) * scale_y + off_y) * kFP);
    int32_t prev_sy = static_cast<int32_t>(fy_fp >> 32) - src_y0;

    uint8_t* da_row = dst_alpha;
    uint8_t* dr_row = dst_rgb;

    for (int32_t dy = 0; dy < dst_th; ++dy) {
        const int64_t fy_next = fy_fp + step_y;
        const int32_t sy_raw  = static_cast<int32_t>(fy_next >> 32) - src_y0;

        if (!((prev_sy < 0 && sy_raw < 0) || (prev_sy >= src_h && sy_raw >= src_h))) {
            const int32_t sy0 = prev_sy;
            int32_t sy1 = (sy_raw == prev_sy) ? (sy_raw + 1) : sy_raw;
            if (sy1 == max_y_rel - 1) sy1 += 1; // exact match to 0x1433E3C57..0x1433E3C62

            const int32_t cy0 = (sy0 > 0) ? sy0 : 0;
            const int32_t cy1 = (sy1 < src_h) ? sy1 : src_h;
            const int32_t box_h = sy1 - sy0;

            if (box_h > 0 && cy0 < cy1) {
                int64_t fx_fp = fx_init;
                int32_t prev_sx = static_cast<int32_t>(fx_fp >> 32) - src_x0;
                uint8_t* da_p = da_row;
                uint8_t* dr_p = dr_row;

                for (int32_t dx = 0; dx < dst_tw; ++dx) {
                    const int64_t fx_next = fx_fp + step_x;
                    const int32_t sx_raw  = static_cast<int32_t>(fx_next >> 32) - src_x0;

                    const int32_t sx0 = prev_sx;
                    int32_t sx1 = (sx_raw == prev_sx) ? (sx_raw + 1) : sx_raw;
                    if (sx1 == src_canvas_w - 1) sx1 += 1; // exact match to 0x1433E3D00..0x1433E3D0B

                    const int32_t cx0 = (sx0 > 0) ? sx0 : 0;
                    const int32_t cx1 = (sx1 < src_w) ? sx1 : src_w;
                    const int32_t box_w = sx1 - sx0;

                    if (box_w > 0 && cx0 < cx1) {
                        const uint64_t area = static_cast<uint64_t>(static_cast<int64_t>(box_w) * static_cast<int64_t>(box_h));
                        uint64_t a_sum = 0;
                        uint64_t nz    = 0;
                        uint64_t c0 = 0, c1 = 0, c2 = 0, c3 = 0;

                        if (src_alpha) {
                            const uint8_t* sa_line = src_alpha + static_cast<ptrdiff_t>(cy0) * src_astr;
                            const uint8_t* sr_line = src_rgb ? (src_rgb + static_cast<ptrdiff_t>(cy0) * src_rstr) : nullptr;
                            const int32_t span = cx1 - cx0;

                            if (dr_p && sr_line) {
                                if (num_ch == 3 && rbpp == 4) {
                                    for (int32_t y = cy0; y < cy1; ++y) {
                                        const uint8_t* sa = sa_line + cx0;
                                        // AVX2 fast skip for all-zero transparent spans (80%+ of animation cels!)
                                        bool row_nz = true;
                                        if (span >= 32) {
                                            __m256i vor = _mm256_setzero_si256();
                                            int32_t k = 0;
                                            for (; k + 32 <= span; k += 32) {
                                                vor = _mm256_or_si256(vor, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sa + k)));
                                            }
                                            if (_mm256_testz_si256(vor, vor)) {
                                                row_nz = false;
                                                for (; k < span; ++k) {
                                                    if (sa[k] != 0) { row_nz = true; break; }
                                                }
                                            }
                                        }
                                        if (row_nz) {
                                            const uint8_t* sr = sr_line + static_cast<ptrdiff_t>(cx0) * 4;
                                            for (int32_t k = 0; k < span; ++k) {
                                                const uint32_t a = sa[k];
                                                if (a) {
                                                    a_sum += a;
                                                    ++nz;
                                                    c0 += sr[k * 4 + 0];
                                                    c1 += sr[k * 4 + 1];
                                                    c2 += sr[k * 4 + 2];
                                                }
                                            }
                                        }
                                        sa_line += src_astr;
                                        sr_line += src_rstr;
                                    }
                                } else {
                                    for (int32_t y = cy0; y < cy1; ++y) {
                                        const uint8_t* sa = sa_line + cx0;
                                        const uint8_t* sr = sr_line + static_cast<ptrdiff_t>(cx0) * rbpp;
                                        for (int32_t k = 0; k < span; ++k) {
                                            const uint32_t a = sa[k];
                                            if (a) {
                                                a_sum += a;
                                                ++nz;
                                                const uint8_t* p = sr + static_cast<ptrdiff_t>(k) * rbpp;
                                                if (num_ch >= 1) c0 += p[0];
                                                if (num_ch >= 2) c1 += p[1];
                                                if (num_ch >= 3) c2 += p[2];
                                                if (num_ch >= 4) c3 += p[3];
                                            }
                                        }
                                        sa_line += src_astr;
                                        sr_line += src_rstr;
                                    }
                                }
                            } else {
                                // dst_rgb == nullptr OR src_rgb == nullptr (adds 0xFF per non-zero alpha pixel)
                                for (int32_t y = cy0; y < cy1; ++y) {
                                    const uint8_t* sa = sa_line + cx0;
                                    for (int32_t k = 0; k < span; ++k) {
                                        const uint32_t a = sa[k];
                                        if (a) {
                                            a_sum += a;
                                            ++nz;
                                        }
                                    }
                                    sa_line += src_astr;
                                }
                                if (dr_p && !sr_line && nz > 0) {
                                    const uint64_t ff = nz * 255ULL;
                                    c0 = ff; c1 = ff; c2 = ff; c3 = ff;
                                }
                            }
                        } else if (default_alpha != 0) {
                            const uint64_t cnt = static_cast<uint64_t>(cy1 - cy0) * static_cast<uint64_t>(cx1 - cx0);
                            a_sum = cnt * static_cast<uint64_t>(default_alpha);
                            nz    = cnt;
                            if (dr_p) {
                                if (src_rgb) {
                                    const uint8_t* sr_line = src_rgb + static_cast<ptrdiff_t>(cy0) * src_rstr;
                                    const int32_t span = cx1 - cx0;
                                    for (int32_t y = cy0; y < cy1; ++y) {
                                        const uint8_t* sr = sr_line + static_cast<ptrdiff_t>(cx0) * rbpp;
                                        for (int32_t k = 0; k < span; ++k) {
                                            const uint8_t* p = sr + static_cast<ptrdiff_t>(k) * rbpp;
                                            if (num_ch >= 1) c0 += p[0];
                                            if (num_ch >= 2) c1 += p[1];
                                            if (num_ch >= 3) c2 += p[2];
                                            if (num_ch >= 4) c3 += p[3];
                                        }
                                        sr_line += src_rstr;
                                    }
                                } else {
                                    const uint64_t ff = cnt * 255ULL;
                                    c0 = ff; c1 = ff; c2 = ff; c3 = ff;
                                }
                            }
                        }

                        if (a_sum != 0 && area != 0) {
                            const uint64_t out_a = a_sum / area;
                            const uint64_t cur_a = *da_p;
                            if (cur_a == 0) {
                                *da_p = static_cast<uint8_t>(out_a);
                                if (dr_p && nz > 0) {
                                    if (num_ch >= 1) dr_p[0] = static_cast<uint8_t>(c0 / nz);
                                    if (num_ch >= 2) dr_p[1] = static_cast<uint8_t>(c1 / nz);
                                    if (num_ch >= 3) dr_p[2] = static_cast<uint8_t>(c2 / nz);
                                    if (num_ch >= 4) dr_p[3] = static_cast<uint8_t>(c3 / nz);
                                }
                            } else {
                                const uint64_t new_a = out_a + cur_a;
                                if (dr_p && nz > 0) {
                                    auto blend_ch = [&](uint64_t sum, uint8_t cur) noexcept -> uint8_t {
                                        const uint64_t avg = sum / nz;
                                        uint64_t v = (avg * out_a + static_cast<uint64_t>(cur) * cur_a) / new_a;
                                        return static_cast<uint8_t>(v > 255ULL ? 255ULL : v);
                                    };
                                    if (num_ch >= 1) dr_p[0] = blend_ch(c0, dr_p[0]);
                                    if (num_ch >= 2) dr_p[1] = blend_ch(c1, dr_p[1]);
                                    if (num_ch >= 3) dr_p[2] = blend_ch(c2, dr_p[2]);
                                    if (num_ch >= 4) dr_p[3] = blend_ch(c3, dr_p[3]);
                                }
                                *da_p = static_cast<uint8_t>(new_a > 255ULL ? 255ULL : new_a);
                            }
                        }
                    }

                    fx_fp   = fx_next;
                    prev_sx = sx_raw;
                    ++da_p;
                    if (dr_p) dr_p += rbpp;
                }
            }
        }

        fy_fp   = fy_next;
        prev_sy = sy_raw;
        da_row += dst_astr;
        if (dr_row) dr_row += dst_rstr;
    }
}

class AreaResampleTurbo {
public:
    void init(uint8_t* /*exe_base*/) noexcept {
        fn_lock_seek_    = g_sym_table.helper_fn<SeekFn>("TileAcc::Seek");
        fn_alpha_ptr_    = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58); };
        fn_rgb_ptr_      = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60); };
        fn_alpha_stride_ = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0xA0); };
        fn_rgb_stride_   = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x98); };
        fn_alpha_bpp_    = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x9C); };
        fn_rgb_bpp_      = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x94); };
        fn_lock_get_off_ = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x08); };
        fn_off_w_        = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x60); };
        fn_off_h_        = +[](void* o) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(o) + 0x64); };
        fn_iter_ctor_    = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorRect");
        fn_iter_next_    = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
    }

    void resample(
        AreaBoxResampleFn orig,
        void*             self,
        const int32_t*    src_rect,
        const int32_t*    dst_rect,
        double            scale_x,
        double            scale_y,
        double            off_x,
        double            off_y,
        TurboStats&       stats,
        bool              track
    ) const noexcept {
        if (!self || !src_rect || !dst_rect || !fn_lock_seek_ || !fn_iter_ctor_ || !fn_iter_next_) {
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }
        const auto* sb = reinterpret_cast<const uint8_t*>(self);
        const int32_t ch_bytes = *reinterpret_cast<const int32_t*>(sb + 0x290);
        const int32_t num_ch   = *reinterpret_cast<const int32_t*>(sb + 0x294);
        const uint32_t def_a   = *reinterpret_cast<const uint32_t*>(sb + 0x298);

        if (ch_bytes != 1 || num_ch < 0 || num_ch > 4 || scale_x <= 0.0 || scale_y <= 0.0) {
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }

        auto* src_lock = reinterpret_cast<uint8_t*>(self) + 0x08;
        auto* dst_lock = reinterpret_cast<uint8_t*>(self) + 0x140;
        const int32_t abpp = fn_alpha_bpp_(dst_lock);
        const int32_t rbpp = fn_rgb_bpp_(dst_lock);
        if (abpp != 1 || rbpp < num_ch || rbpp > 8) {
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }

        fn_lock_seek_(src_lock, src_rect[0], src_rect[1]);
        const auto* src_alpha = reinterpret_cast<const uint8_t*>(fn_alpha_ptr_(src_lock));
        const auto* src_rgb   = reinterpret_cast<const uint8_t*>(fn_rgb_ptr_(src_lock));
        const int32_t src_astr = fn_alpha_stride_(src_lock);
        const int32_t src_rstr = fn_rgb_stride_(src_lock);
        const int32_t src_w    = src_rect[2] - src_rect[0];
        const int32_t src_h    = src_rect[3] - src_rect[1];

        void* src_off = fn_lock_get_off_(src_lock);
        if (!src_off) {
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }
        const int32_t src_cw = fn_off_w_(src_off);
        const int32_t src_ch = fn_off_h_(src_off);

        const int32_t dst_astr = fn_alpha_stride_(dst_lock);
        const int32_t dst_rstr = fn_rgb_stride_(dst_lock);

        alignas(16) uint8_t iter_buf[128]{};
        fn_iter_ctor_(iter_buf, dst_lock, dst_rect, 1);

        int32_t tr[4]{};
        uint64_t total_dst_px = 0;
        while (fn_iter_next_(iter_buf, tr) != 0) {
            fn_lock_seek_(dst_lock, tr[0], tr[1]);
            auto* dst_alpha = reinterpret_cast<uint8_t*>(fn_alpha_ptr_(dst_lock));
            auto* dst_rgb   = reinterpret_cast<uint8_t*>(fn_rgb_ptr_(dst_lock));
            if (!dst_alpha) continue;
            const int32_t tw = tr[2] - tr[0];
            const int32_t th = tr[3] - tr[1];
            if (tw <= 0 || th <= 0) continue;

            area_box_resample_tile_u8(
                src_rgb, src_alpha, src_rstr, src_astr,
                src_rect[0], src_rect[1], src_w, src_h, src_cw, src_ch,
                dst_rgb, dst_alpha, dst_rstr, dst_astr,
                tr[0], tr[1], tw, th,
                rbpp, num_ch, def_a,
                scale_x, scale_y, off_x, off_y
            );
            total_dst_px += static_cast<uint64_t>(tw) * static_cast<uint64_t>(th);
        }

        if (track) {
            stats.area_resample_calls.fetch_add(1, std::memory_order_relaxed);
            stats.area_resample_pixels.fetch_add(total_dst_px, std::memory_order_relaxed);
        }
    }

private:
    using Ptr1Fn     = void*(__fastcall*)(void*);
    using Int1Fn     = int32_t(__fastcall*)(void*);
    using SeekFn     = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using IterCtorFn = void(__fastcall*)(void*, void*, const int32_t*, int32_t);
    using IterNextFn = int32_t(__fastcall*)(void*, int32_t*);

    SeekFn     fn_lock_seek_    = nullptr;
    Ptr1Fn     fn_alpha_ptr_    = nullptr;
    Ptr1Fn     fn_rgb_ptr_      = nullptr;
    Int1Fn     fn_alpha_stride_ = nullptr;
    Int1Fn     fn_rgb_stride_   = nullptr;
    Int1Fn     fn_alpha_bpp_    = nullptr;
    Int1Fn     fn_rgb_bpp_      = nullptr;
    Ptr1Fn     fn_lock_get_off_ = nullptr;
    Int1Fn     fn_off_w_        = nullptr;
    Int1Fn     fn_off_h_        = nullptr;
    IterCtorFn fn_iter_ctor_    = nullptr;
    IterNextFn fn_iter_next_    = nullptr;
};

// ============================================================================
// ENGINE 35d: Lock-Free UIWidget::IsTreeVisible (0x1419CFD90)
//
// Stock 0x1419CFD90 checks [w+0xCC] != 0, then locks weak_this [w+0x18/+0x20]
// and walks parent weak_ptr [node+0x28/+0x30] doing 5 atomic LOCK CMPXCHG /
// LOCK XADD bus locks PER ANCESTOR (~85 samples = ~1.0s in Copy/Paste/Undo!).
//
// Pure read-only UI-thread walk checking weak_ptr control block strong_count > 0
// eliminates 100% of atomic bus locks with exact identical return value!
// ============================================================================
using UIWidgetTreeVisibleFn = int32_t(__fastcall*)(const void* widget);

inline int32_t fast_ui_widget_tree_visible(const void* widget, TurboStats& stats, bool track) noexcept {
    if (!widget) return 0;
    auto bump_vis = [&]() noexcept {
        if (!track) return;
        thread_local uint32_t tl_vis_walks = 0;
        if ((++tl_vis_walks & 255u) == 0u) {
            stats.ui_widget_vis_walks.fetch_add(256u, std::memory_order_relaxed);
        }
    };
    const auto* w = reinterpret_cast<const uint8_t*>(widget);
    if (*reinterpret_cast<const int32_t*>(w + 0xCC) == 0) {
        bump_vis();
        return 0;
    }
    const auto* self_ctrl = *reinterpret_cast<const uint8_t* const*>(w + 0x20);
    if (!self_ctrl || *reinterpret_cast<const int32_t*>(self_ctrl + 8) <= 0) {
        bump_vis();
        return 0;
    }
    const auto* cur = *reinterpret_cast<const uint8_t* const*>(w + 0x18);
    if (!cur) {
        bump_vis();
        return 0;
    }
    int guard = 0;
    while (++guard <= 128) {
        const auto* pctrl = *reinterpret_cast<const uint8_t* const*>(cur + 0x30);
        if (!pctrl || *reinterpret_cast<const int32_t*>(pctrl + 8) <= 0) break;
        const auto* par = *reinterpret_cast<const uint8_t* const*>(cur + 0x28);
        if (!par) break;
        if (*reinterpret_cast<const int32_t*>(par + 0xCC) == 0) {
            bump_vis();
            return 0;
        }
        cur = par;
    }
    bump_vis();
    return 1;
}

// ============================================================================
// ENGINE 34c: Fast Bit-Exact 8-bit Bilinear Alpha+Color Resampler (0x1433E1860)
//
// Live profiles showed 0x1433E1860 eating:
//   - 108 samples in Render Preview (223642)
//   -  84 samples in Scrubbing (220432)
//   -  21 samples in File Open (222045)
// Stock 0x1433E1860 calls memset(dst, 0xFF, ch) PER TRANSPARENT PIXEL and runs
// 3-4 hardware 32-bit `div` instructions PER NON-TRANSPARENT PIXEL!
//
// Engine 34c is 100% mathematically bit-exact with stock 0x1433E1860:
//   - Fast Path 0 (all 4 alphas == 0): direct inline 0xFF fill (ZERO memset calls!)
//   - Fast Path 1 (all 4 alphas equal A > 0): A cancels cleanly from numerator &
//     denominator -> exact `>> 16` shift with ZERO division instructions!
//   - Fast Path 2 (mixed semi-transparent edge): single double reciprocal + exact
//     integer verify (1 vdivsd instead of 3-4 hardware 32-bit divs!).
// ============================================================================
using BilinearResampleFn = void(__fastcall*)(
    void*          self,
    const int32_t* src_rect,
    const int32_t* dst_rect,
    double         scale_x,
    double         scale_y,
    double         off_x,
    double         off_y
);

inline bool is_alpha_span_all_zero_avx2(const uint8_t* p, int32_t len) noexcept {
    int32_t i = 0;
    for (; i + 32 <= len; i += 32) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
        if (!_mm256_testz_si256(v, v)) return false;
    }
    for (; i + 8 <= len; i += 8) {
        uint64_t q = 0;
        std::memcpy(&q, p + i, 8);
        if (q != 0ULL) return false;
    }
    for (; i < len; ++i) {
        if (p[i] != 0) return false;
    }
    return true;
}

inline void bilinear_resample_tile_u8(
    const uint8_t* __restrict src_rgb,
    const uint8_t* __restrict src_alpha,
    int32_t                   src_rstr,
    int32_t                   src_astr,
    const uint8_t* __restrict right_c,
    const uint8_t* __restrict right_a,
    const uint8_t* __restrict bot_c,
    const uint8_t* __restrict bot_a,
    int32_t                   src_x0,
    int32_t                   src_y0,
    int32_t                   src_w,
    int32_t                   src_h,
    uint8_t* __restrict       dst_rgb,
    uint8_t* __restrict       dst_alpha,
    int32_t                   dst_rstr,
    int32_t                   dst_astr,
    int32_t                   dst_x0,
    int32_t                   dst_y0,
    int32_t                   dst_w,
    int32_t                   dst_h,
    int32_t                   rbpp,
    int32_t                   num_ch,
    bool                      clip_en,
    int32_t                   cx_min,
    int32_t                   cx_max,
    int32_t                   cy_min,
    int32_t                   cy_max,
    double                    scale_x,
    double                    scale_y,
    double                    off_x,
    double                    off_y
) noexcept {
    if (dst_w <= 0 || dst_h <= 0 || src_w <= 0 || src_h <= 0) return;

    constexpr double kFP32 = 4294967296.0;
    const int64_t dx_fp      = static_cast<int64_t>(scale_x * kFP32);
    const int64_t dy_fp      = static_cast<int64_t>(scale_y * kFP32);
    const int64_t x_start_fp = static_cast<int64_t>((static_cast<double>(dst_x0) * scale_x + off_x) * kFP32);
    int64_t       y_fp       = static_cast<int64_t>((static_cast<double>(dst_y0) * scale_y + off_y) * kFP32);

    // Precompute X coordinate table ONCE per tile (invariant across all dst_h rows!)
    alignas(32) int32_t s_col_sx[264];
    alignas(32) int32_t s_col_fx[264];
    static thread_local std::vector<int32_t> tl_col_sx, tl_col_fx;
    int32_t* col_sx = s_col_sx;
    int32_t* col_fx = s_col_fx;
    if (dst_w > 256) {
        const size_t n = static_cast<size_t>(dst_w) + 8u;
        if (tl_col_sx.size() < n) tl_col_sx.resize(n);
        if (tl_col_fx.size() < n) tl_col_fx.resize(n);
        col_sx = tl_col_sx.data();
        col_fx = tl_col_fx.data();
    }

    int32_t min_sx = src_w;
    int32_t max_sx = -1;
    bool    all_x_valid = true;
    int32_t in_beg = -1;
    int32_t in_end = -1;
    bool    contiguous_interior = true;

    {
        int64_t x_fp = x_start_fp;
        for (int32_t dx = 0; dx < dst_w; ++dx) {
            int32_t sx = static_cast<int32_t>(x_fp >> 32) - src_x0;
            int32_t fx = static_cast<int32_t>((x_fp >> 24) & 0xFFLL);
            if (clip_en) {
                if (sx < cx_min)  { sx = cx_min; fx = 0; }
                if (sx >= cx_max) { sx = cx_max; fx = 0; }
            }
            if (sx >= 0 && sx < src_w) {
                col_sx[dx] = sx;
                col_fx[dx] = fx;
                if (sx < min_sx) min_sx = sx;
                if (sx > max_sx) max_sx = sx;
                if (sx < src_w - 1) {
                    if (in_beg < 0) in_beg = dx;
                    else if (in_end >= 0) contiguous_interior = false;
                } else {
                    if (in_beg >= 0 && in_end < 0) in_end = dx;
                }
            } else {
                col_sx[dx] = -1;
                col_fx[dx] = 0;
                all_x_valid = false;
                if (in_beg >= 0 && in_end < 0) in_end = dx;
            }
            x_fp += dx_fp;
        }
        if (in_beg >= 0 && in_end < 0) in_end = dst_w;
    }

    if (max_sx < min_sx) return; // no valid X pixels in tile

    const int32_t span_hi  = (max_sx < src_w - 1) ? (max_sx + 1) : (src_w - 1);
    const int32_t span_len = span_hi - min_sx + 1;
    const bool    uses_right_edge = (max_sx == src_w - 1);
    const bool    do_rgb_tile = (src_rgb != nullptr && dst_rgb != nullptr && num_ch > 0 && rbpp >= num_ch);
    const bool    can_avx2_rgb4 = do_rgb_tile && rbpp == 4 && (num_ch == 4 || num_ch == 3);
    const bool    is_1to1_x = contiguous_interior && in_beg >= 0 && (in_end - in_beg) >= 8 &&
                              (dx_fp == (1LL << 32)) && !clip_en &&
                              (col_sx[in_end - 1] - col_sx[in_beg] == (in_end - 1 - in_beg));
    const int32_t sx_base_in = is_1to1_x ? col_sx[in_beg] : 0;
    const uint32_t fx_const  = is_1to1_x ? static_cast<uint32_t>(col_fx[in_beg]) : 0u;
    const uint32_t ifx_const = 256u - fx_const;

    const __m256i v_256      = _mm256_set1_epi32(256);
    const __m256i v_ff32     = _mm256_set1_epi32(0xFF);
    const __m256i v_1_32     = _mm256_set1_epi32(1);
    const __m256i v_all_ff   = _mm256_set1_epi8(-1);
    const __m256i v_00ffffff = _mm256_set1_epi32(0x00FFFFFF);
    const __m256i v_ff000000 = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
    const __m256i v_zero256  = _mm256_setzero_si256();
    const __m128i v_zero128  = _mm_setzero_si128();
    const __m128i v_00ff16   = _mm_set1_epi16(0x00FF);

    uint8_t* da_row = dst_alpha;
    uint8_t* dr_row = dst_rgb;

    // Fast Path T0 (v3.5.22): Whole-tile sparse-transparent early-out!
    // When src_alpha is constant zero (src_astr == 0 && src_alpha[0] == 0) and boundary strips are zero,
    // fill every valid destination row directly without per-row alpha scans!
    if (all_x_valid && src_astr == 0 && src_alpha[0] == 0 &&
        is_alpha_span_all_zero_avx2(bot_a + min_sx, span_len) &&
        (!uses_right_edge || is_alpha_span_all_zero_avx2(right_a, src_h + 1))) {
        for (int32_t dy = 0; dy < dst_h; ++dy) {
            int32_t sy = static_cast<int32_t>(y_fp >> 32) - src_y0;
            if (clip_en) {
                if (sy < cy_min)  sy = cy_min;
                if (sy >= cy_max) sy = cy_max;
            }
            if (sy >= 0 && sy < src_h) {
                std::memset(da_row, 0, static_cast<size_t>(dst_w));
                if (do_rgb_tile) {
                    if (num_ch == rbpp) {
                        std::memset(dr_row, 0xFF, static_cast<size_t>(dst_w) * static_cast<size_t>(rbpp));
                    } else if (num_ch == 3 && rbpp == 4) {
                        int32_t dx = 0;
                        for (; dx + 8 <= dst_w; dx += 8) {
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_loadu_si256(dp32), v_00ffffff));
                        }
                        for (; dx < dst_w; ++dx) {
                            uint8_t* dp = dr_row + static_cast<size_t>(dx) * 4u;
                            dp[0] = 0xFF; dp[1] = 0xFF; dp[2] = 0xFF;
                        }
                    } else {
                        for (int32_t dx = 0; dx < dst_w; ++dx) {
                            uint8_t* dp = dr_row + static_cast<size_t>(dx) * static_cast<size_t>(rbpp);
                            for (int32_t c = 0; c < num_ch; ++c) dp[c] = 0xFF;
                        }
                    }
                }
            }
            y_fp   += dy_fp;
            da_row += dst_astr;
            if (dr_row) dr_row += dst_rstr;
        }
        return;
    }

    for (int32_t dy = 0; dy < dst_h; ++dy) {
        int32_t  sy = static_cast<int32_t>(y_fp >> 32) - src_y0;
        uint32_t fy = static_cast<uint32_t>((y_fp >> 24) & 0xFFLL);
        if (clip_en) {
            if (sy < cy_min)  { sy = cy_min; fy = 0; }
            if (sy >= cy_max) { sy = cy_max; fy = 0; }
        }

        if (sy >= 0 && sy < src_h) {
            const uint32_t inv_fy = 256u - fy;
            const uint8_t* sa_r0  = src_alpha + static_cast<int64_t>(sy) * src_astr;
            const uint8_t* sc_r0  = do_rgb_tile ? (src_rgb + static_cast<int64_t>(sy) * src_rstr) : nullptr;
            const uint8_t* sa_r1  = (sy < src_h - 1) ? (sa_r0 + src_astr) : bot_a;
            const uint8_t* sc_r1  = do_rgb_tile ? ((sy < src_h - 1) ? (sc_r0 + src_rstr) : bot_c) : nullptr;

            const uint8_t  ra0    = right_a[sy];
            const uint8_t  ra1    = right_a[sy + 1];
            const uint8_t* rc0    = (do_rgb_tile && right_c) ? (right_c + static_cast<int64_t>(sy) * rbpp) : nullptr;
            const uint8_t* rc1    = (do_rgb_tile && right_c) ? (right_c + static_cast<int64_t>(sy + 1) * rbpp) : nullptr;

            // Fast Path R0: Whole-row transparent skip (~8ns for sparse 2D animation cels!)
            if (all_x_valid && (!uses_right_edge || (ra0 | ra1) == 0) &&
                is_alpha_span_all_zero_avx2(sa_r0 + min_sx, span_len) &&
                is_alpha_span_all_zero_avx2(sa_r1 + min_sx, span_len)) {
                std::memset(da_row, 0, static_cast<size_t>(dst_w));
                if (do_rgb_tile) {
                    if (num_ch == rbpp) {
                        std::memset(dr_row, 0xFF, static_cast<size_t>(dst_w) * static_cast<size_t>(rbpp));
                    } else if (num_ch == 3 && rbpp == 4) {
                        int32_t dx = 0;
                        for (; dx + 8 <= dst_w; dx += 8) {
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_loadu_si256(dp32), v_00ffffff));
                        }
                        for (; dx < dst_w; ++dx) {
                            uint8_t* dp = dr_row + static_cast<size_t>(dx) * 4u;
                            dp[0] = 0xFF; dp[1] = 0xFF; dp[2] = 0xFF;
                        }
                    } else {
                        for (int32_t dx = 0; dx < dst_w; ++dx) {
                            uint8_t* dp = dr_row + static_cast<size_t>(dx) * static_cast<size_t>(rbpp);
                            for (int32_t c = 0; c < num_ch; ++c) dp[c] = 0xFF;
                        }
                    }
                }
                y_fp   += dy_fp;
                da_row += dst_astr;
                if (dr_row) dr_row += dst_rstr;
                continue;
            }

            // Scalar exact single-pixel helper (used for boundary/tail/mixed-edge pixels)
            auto do_scalar = [&](int32_t dx) noexcept {
                const int32_t sx = col_sx[dx];
                if (sx < 0) return;
                const uint32_t fx     = static_cast<uint32_t>(col_fx[dx]);
                const uint32_t inv_fx = 256u - fx;
                const bool     at_rx  = (sx == src_w - 1);

                const uint32_t a00 = sa_r0[sx];
                const uint32_t a10 = at_rx ? ra0 : sa_r0[sx + 1];
                const uint32_t a01 = sa_r1[sx];
                const uint32_t a11 = at_rx ? ra1 : sa_r1[sx + 1];

                uint8_t* da_p = da_row + dx;
                uint8_t* dr_p = do_rgb_tile ? (dr_row + static_cast<int64_t>(dx) * rbpp) : nullptr;

                const uint32_t a_or = a00 | a10 | a01 | a11;
                if (a_or == 0) {
                    *da_p = 0;
                    if (dr_p) {
                        if (num_ch == 4) {
                            uint32_t ff = 0xFFFFFFFFu;
                            std::memcpy(dr_p, &ff, 4);
                        } else if (num_ch == 3) {
                            dr_p[0] = 0xFF; dr_p[1] = 0xFF; dr_p[2] = 0xFF;
                        } else {
                            for (int32_t c = 0; c < num_ch; ++c) dr_p[c] = 0xFF;
                        }
                    }
                } else if (a00 == a10 && a00 == a01 && a00 == a11) {
                    *da_p = static_cast<uint8_t>(a00);
                    if (dr_p) {
                        const uint32_t k00 = inv_fx * inv_fy;
                        const uint32_t k10 = fx * inv_fy;
                        const uint32_t k01 = inv_fx * fy;
                        const uint32_t k11 = fx * fy;
                        const uint8_t* p00 = sc_r0 + static_cast<int64_t>(sx) * rbpp;
                        const uint8_t* p10 = at_rx ? rc0 : (p00 + rbpp);
                        const uint8_t* p01 = sc_r1 + static_cast<int64_t>(sx) * rbpp;
                        const uint8_t* p11 = at_rx ? rc1 : (p01 + rbpp);
                        for (int32_t c = 0; c < num_ch; ++c) {
                            const uint32_t acc = p00[c] * k00 + p10[c] * k10 + p01[c] * k01 + p11[c] * k11;
                            dr_p[c] = static_cast<uint8_t>(acc >> 16);
                        }
                    }
                } else {
                    const uint32_t w00   = a00 * inv_fx * inv_fy;
                    const uint32_t w10   = a10 * fx     * inv_fy;
                    const uint32_t w01   = a01 * inv_fx * fy;
                    const uint32_t w11   = a11 * fx     * fy;
                    const uint32_t sum_a = w00 + w10 + w01 + w11;
                    if (sum_a == 0) {
                        *da_p = 0;
                        if (dr_p) {
                            if (num_ch == 4) {
                                uint32_t ff = 0xFFFFFFFFu;
                                std::memcpy(dr_p, &ff, 4);
                            } else if (num_ch == 3) {
                                dr_p[0] = 0xFF; dr_p[1] = 0xFF; dr_p[2] = 0xFF;
                            } else {
                                for (int32_t c = 0; c < num_ch; ++c) dr_p[c] = 0xFF;
                            }
                        }
                    } else {
                        *da_p = static_cast<uint8_t>(sum_a >> 16);
                        if (dr_p) {
                            const uint8_t* p00 = sc_r0 + static_cast<int64_t>(sx) * rbpp;
                            const uint8_t* p10 = at_rx ? rc0 : (p00 + rbpp);
                            const uint8_t* p01 = sc_r1 + static_cast<int64_t>(sx) * rbpp;
                            const uint8_t* p11 = at_rx ? rc1 : (p01 + rbpp);
                            const double inv_sum = 1.0 / static_cast<double>(sum_a);
                            for (int32_t c = 0; c < num_ch; ++c) {
                                const uint32_t num = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                                uint32_t q = static_cast<uint32_t>(static_cast<double>(num) * inv_sum);
                                if (static_cast<uint64_t>(q + 1u) * sum_a <= num) ++q;
                                else if (static_cast<uint64_t>(q) * sum_a > num)  --q;
                                dr_p[c] = static_cast<uint8_t>(q);
                            }
                        }
                    }
                }
            };

            if (is_1to1_x && (!do_rgb_tile || can_avx2_rgb4)) {
                // Fast Path P1 (v3.5.22): Contiguous 1:1 Pan / Translation (sx=1.0, rot=0.0)!
                // Zero vpgatherdd gathers, zero stack memcpy arrays, bit-exact 16-bit AVX2!
                for (int32_t dx = 0; dx < in_beg; ++dx) do_scalar(dx);

                int32_t dx = in_beg;
                if (fy == 0 && fx_const == 0) {
                    if (!do_rgb_tile) {
                        std::memcpy(da_row + in_beg, sa_r0 + sx_base_in, static_cast<size_t>(in_end - in_beg));
                        dx = in_end;
                    } else {
                        for (; dx + 8 <= in_end; dx += 8) {
                            const int32_t sx = sx_base_in + (dx - in_beg);
                            const __m128i a0_8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx));
                            _mm_storel_epi64(reinterpret_cast<__m128i*>(da_row + dx), a0_8);
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            if (_mm_testz_si128(a0_8, a0_8)) {
                                if (num_ch == 4) _mm256_storeu_si256(dp32, v_all_ff);
                                else             _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_loadu_si256(dp32), v_00ffffff));
                            } else {
                                __m256i out_px = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r0 + static_cast<size_t>(sx) * 4u));
                                const __m128i z8 = _mm_cmpeq_epi8(a0_8, v_zero128);
                                if (!_mm_testz_si128(z8, z8)) {
                                    const __m256i z32 = _mm256_cvtepi8_epi32(z8);
                                    out_px = _mm256_or_si256(out_px, z32);
                                }
                                if (num_ch == 3) {
                                    out_px = _mm256_or_si256(
                                        _mm256_and_si256(out_px, v_00ffffff),
                                        _mm256_and_si256(_mm256_loadu_si256(dp32), v_ff000000)
                                    );
                                }
                                _mm256_storeu_si256(dp32, out_px);
                            }
                        }
                    }
                } else if (fy == 0) {
                    const __m256i v_fx16  = _mm256_set1_epi16(static_cast<short>(fx_const));
                    const __m256i v_ifx16 = _mm256_set1_epi16(static_cast<short>(ifx_const));
                    if (!do_rgb_tile) {
                        for (; dx + 16 <= in_end; dx += 16) {
                            const int32_t sx = sx_base_in + (dx - in_beg);
                            const __m128i a0_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sa_r0 + sx));
                            const __m128i a1_b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(sa_r0 + sx + 1));
                            const __m128i a_or = _mm_or_si128(a0_b, a1_b);
                            if (_mm_testz_si128(a_or, a_or)) {
                                _mm_storeu_si128(reinterpret_cast<__m128i*>(da_row + dx), v_zero128);
                                continue;
                            }
                            const __m256i a0_16 = _mm256_cvtepu8_epi16(a0_b);
                            const __m256i a1_16 = _mm256_cvtepu8_epi16(a1_b);
                            const __m256i o16   = _mm256_srli_epi16(
                                _mm256_add_epi16(_mm256_mullo_epi16(a0_16, v_ifx16), _mm256_mullo_epi16(a1_16, v_fx16)), 8);
                            const __m128i p8    = _mm_packus_epi16(_mm256_castsi256_si128(o16), _mm256_extracti128_si256(o16, 1));
                            _mm_storeu_si128(reinterpret_cast<__m128i*>(da_row + dx), p8);
                        }
                    } else {
                        for (; dx + 8 <= in_end; dx += 8) {
                            const int32_t sx = sx_base_in + (dx - in_beg);
                            const __m128i a0_8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx));
                            const __m128i a1_8 = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx + 1));
                            const __m128i a_or = _mm_or_si128(a0_8, a1_8);
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            if (_mm_testz_si128(a_or, a_or)) {
                                const uint64_t z64 = 0ULL;
                                std::memcpy(da_row + dx, &z64, 8);
                                if (num_ch == 4) _mm256_storeu_si256(dp32, v_all_ff);
                                else             _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_loadu_si256(dp32), v_00ffffff));
                                continue;
                            }
                            const __m128i same_nz = _mm_andnot_si128(_mm_cmpeq_epi8(a0_8, v_zero128), _mm_cmpeq_epi8(a0_8, a1_8));
                            if ((_mm_movemask_epi8(same_nz) & 0xFF) == 0xFF) {
                                _mm_storel_epi64(reinterpret_cast<__m128i*>(da_row + dx), a0_8);
                                const __m256i p0   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r0 + static_cast<size_t>(sx) * 4u));
                                const __m256i p1   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r0 + static_cast<size_t>(sx + 1) * 4u));
                                const __m256i p0lo = _mm256_unpacklo_epi8(p0, v_zero256);
                                const __m256i p1lo = _mm256_unpacklo_epi8(p1, v_zero256);
                                const __m256i p0hi = _mm256_unpackhi_epi8(p0, v_zero256);
                                const __m256i p1hi = _mm256_unpackhi_epi8(p1, v_zero256);
                                const __m256i olo  = _mm256_srli_epi16(
                                    _mm256_add_epi16(_mm256_mullo_epi16(p0lo, v_ifx16), _mm256_mullo_epi16(p1lo, v_fx16)), 8);
                                const __m256i ohi  = _mm256_srli_epi16(
                                    _mm256_add_epi16(_mm256_mullo_epi16(p0hi, v_ifx16), _mm256_mullo_epi16(p1hi, v_fx16)), 8);
                                __m256i out_px = _mm256_packus_epi16(olo, ohi);
                                if (num_ch == 3) {
                                    out_px = _mm256_or_si256(
                                        _mm256_and_si256(out_px, v_00ffffff),
                                        _mm256_and_si256(_mm256_loadu_si256(dp32), v_ff000000)
                                    );
                                }
                                _mm256_storeu_si256(dp32, out_px);
                                continue;
                            }
                            for (int k = 0; k < 8; ++k) do_scalar(dx + k);
                        }
                    }
                } else {
                    // Contiguous 2D sub-pixel pan (dx_fp == 1.0, fy != 0): zero vpgatherdd!
                    // v3.5.44: Bit-exact signed-128 vpmaddwd 4-channel AVX2 kernel (~3.5x fewer instructions
                    // than 16x 32-bit vpmulld!): q = p^0x80 (-128..127), top = q00*ifx + q10*fx (exact i16),
                    // ((vpmaddwd([top,bot], [inv_fy,fy]) >> 16) + 128) == (S >> 16) bit-for-bit!
                    const __m256i v_k00 = _mm256_set1_epi32(static_cast<int>(ifx_const * inv_fy));
                    const __m256i v_k10 = _mm256_set1_epi32(static_cast<int>(fx_const  * inv_fy));
                    const __m256i v_k01 = _mm256_set1_epi32(static_cast<int>(ifx_const * fy));
                    const __m256i v_k11 = _mm256_set1_epi32(static_cast<int>(fx_const  * fy));
                    const __m256i v_fx16    = _mm256_set1_epi16(static_cast<short>(fx_const));
                    const __m256i v_ifx16   = _mm256_set1_epi16(static_cast<short>(ifx_const));
                    const __m256i v_fy_pair = _mm256_set1_epi32((static_cast<int>(fy) << 16) | static_cast<int>(inv_fy));
                    const __m256i v_80      = _mm256_set1_epi8(static_cast<char>(0x80));
                    const __m256i v_128_16  = _mm256_set1_epi16(128);
                    if (!do_rgb_tile) {
                        for (; dx + 8 <= in_end; dx += 8) {
                            const int32_t sx = sx_base_in + (dx - in_beg);
                            const __m128i a00_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx));
                            const __m128i a10_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx + 1));
                            const __m128i a01_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r1 + sx));
                            const __m128i a11_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r1 + sx + 1));
                            const __m128i a_or  = _mm_or_si128(_mm_or_si128(a00_b, a10_b), _mm_or_si128(a01_b, a11_b));
                            if (_mm_testz_si128(a_or, a_or)) {
                                const uint64_t z64 = 0ULL;
                                std::memcpy(da_row + dx, &z64, 8);
                                continue;
                            }
                            const __m256i s0 = _mm256_add_epi32(
                                _mm256_mullo_epi32(_mm256_cvtepu8_epi32(a00_b), v_k00),
                                _mm256_mullo_epi32(_mm256_cvtepu8_epi32(a10_b), v_k10));
                            const __m256i s1 = _mm256_add_epi32(
                                _mm256_mullo_epi32(_mm256_cvtepu8_epi32(a01_b), v_k01),
                                _mm256_mullo_epi32(_mm256_cvtepu8_epi32(a11_b), v_k11));
                            const __m256i o32 = _mm256_srli_epi32(_mm256_add_epi32(s0, s1), 16);
                            const __m128i p16 = _mm_packus_epi32(_mm256_castsi256_si128(o32), _mm256_extracti128_si256(o32, 1));
                            _mm_storel_epi64(reinterpret_cast<__m128i*>(da_row + dx), _mm_packus_epi16(p16, v_zero128));
                        }
                    } else {
                        for (; dx + 8 <= in_end; dx += 8) {
                            const int32_t sx = sx_base_in + (dx - in_beg);
                            const __m128i a00_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx));
                            const __m128i a10_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r0 + sx + 1));
                            const __m128i a01_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r1 + sx));
                            const __m128i a11_b = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(sa_r1 + sx + 1));
                            const __m128i a_or  = _mm_or_si128(_mm_or_si128(a00_b, a10_b), _mm_or_si128(a01_b, a11_b));
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            if (_mm_testz_si128(a_or, a_or)) {
                                const uint64_t z64 = 0ULL;
                                std::memcpy(da_row + dx, &z64, 8);
                                if (num_ch == 4) _mm256_storeu_si256(dp32, v_all_ff);
                                else             _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_loadu_si256(dp32), v_00ffffff));
                                continue;
                            }
                            const __m128i eq_all = _mm_and_si128(
                                _mm_and_si128(_mm_cmpeq_epi8(a00_b, a10_b), _mm_cmpeq_epi8(a00_b, a01_b)),
                                _mm_andnot_si128(_mm_cmpeq_epi8(a00_b, v_zero128), _mm_cmpeq_epi8(a00_b, a11_b)));
                            if ((_mm_movemask_epi8(eq_all) & 0xFF) == 0xFF) {
                                _mm_storel_epi64(reinterpret_cast<__m128i*>(da_row + dx), a00_b);
                                const __m256i q00 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r0 + static_cast<size_t>(sx) * 4u)), v_80);
                                const __m256i q10 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r0 + static_cast<size_t>(sx + 1) * 4u)), v_80);
                                const __m256i q01 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r1 + static_cast<size_t>(sx) * 4u)), v_80);
                                const __m256i q11 = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(sc_r1 + static_cast<size_t>(sx + 1) * 4u)), v_80);

                                auto blend_half = [&](__m128i a00_h, __m128i a10_h, __m128i a01_h, __m128i a11_h) noexcept -> __m256i {
                                    const __m256i top = _mm256_add_epi16(
                                        _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a00_h), v_ifx16),
                                        _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a10_h), v_fx16));
                                    const __m256i bot = _mm256_add_epi16(
                                        _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a01_h), v_ifx16),
                                        _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a11_h), v_fx16));
                                    const __m256i o0 = _mm256_srai_epi32(_mm256_madd_epi16(_mm256_unpacklo_epi16(top, bot), v_fy_pair), 16);
                                    const __m256i o1 = _mm256_srai_epi32(_mm256_madd_epi16(_mm256_unpackhi_epi16(top, bot), v_fy_pair), 16);
                                    return _mm256_add_epi16(_mm256_packs_epi32(o0, o1), v_128_16);
                                };

                                const __m256i p16_lo = blend_half(
                                    _mm256_castsi256_si128(q00), _mm256_castsi256_si128(q10),
                                    _mm256_castsi256_si128(q01), _mm256_castsi256_si128(q11));
                                const __m256i p16_hi = blend_half(
                                    _mm256_extracti128_si256(q00, 1), _mm256_extracti128_si256(q10, 1),
                                    _mm256_extracti128_si256(q01, 1), _mm256_extracti128_si256(q11, 1));
                                __m256i out_px = _mm256_permute4x64_epi64(_mm256_packus_epi16(p16_lo, p16_hi), _MM_SHUFFLE(3, 1, 2, 0));
                                if (num_ch == 3) {
                                    out_px = _mm256_or_si256(
                                        _mm256_and_si256(out_px, v_00ffffff),
                                        _mm256_and_si256(_mm256_loadu_si256(dp32), v_ff000000));
                                }
                                _mm256_storeu_si256(dp32, out_px);
                                continue;
                            }
                            for (int k = 0; k < 8; ++k) do_scalar(dx + k);
                        }
                    }
                }
                for (; dx < dst_w; ++dx) do_scalar(dx);
            } else if (contiguous_interior && in_beg >= 0 && (in_end - in_beg) >= 8 && (!do_rgb_tile || can_avx2_rgb4)) {
                for (int32_t dx = 0; dx < in_beg; ++dx) do_scalar(dx);

                const __m256i v_fy     = _mm256_set1_epi32(static_cast<int>(fy));
                const __m256i v_inv_fy = _mm256_set1_epi32(static_cast<int>(inv_fy));

                auto load_u16_s = [](const uint8_t* p) noexcept -> int16_t {
                    uint16_t v;
                    std::memcpy(&v, p, 2);
                    return static_cast<int16_t>(v);
                };
                auto load_u64_s = [](const uint8_t* p) noexcept -> int64_t {
                    int64_t v;
                    std::memcpy(&v, p, 8);
                    return v;
                };

                int32_t dx = in_beg;
                if (!do_rgb_tile) {
                    // Branchless 8-pixel AVX2 alpha-only bilinear (ZERO stack store-forwarding stalls!)
                    for (; dx + 8 <= in_end; dx += 8) {
                        const int32_t sx0 = col_sx[dx + 0], sx1 = col_sx[dx + 1], sx2 = col_sx[dx + 2], sx3 = col_sx[dx + 3];
                        const int32_t sx4 = col_sx[dx + 4], sx5 = col_sx[dx + 5], sx6 = col_sx[dx + 6], sx7 = col_sx[dx + 7];
                        const __m128i vr0 = _mm_setr_epi16(
                            load_u16_s(sa_r0 + sx0), load_u16_s(sa_r0 + sx1), load_u16_s(sa_r0 + sx2), load_u16_s(sa_r0 + sx3),
                            load_u16_s(sa_r0 + sx4), load_u16_s(sa_r0 + sx5), load_u16_s(sa_r0 + sx6), load_u16_s(sa_r0 + sx7));
                        const __m128i vr1 = _mm_setr_epi16(
                            load_u16_s(sa_r1 + sx0), load_u16_s(sa_r1 + sx1), load_u16_s(sa_r1 + sx2), load_u16_s(sa_r1 + sx3),
                            load_u16_s(sa_r1 + sx4), load_u16_s(sa_r1 + sx5), load_u16_s(sa_r1 + sx6), load_u16_s(sa_r1 + sx7));
                        const __m128i vor = _mm_or_si128(vr0, vr1);
                        if (_mm_testz_si128(vor, vor)) {
                            const uint64_t z64 = 0ULL;
                            std::memcpy(da_row + dx, &z64, 8);
                            continue;
                        }
                        const __m256i r0_32  = _mm256_cvtepu16_epi32(vr0);
                        const __m256i r1_32  = _mm256_cvtepu16_epi32(vr1);
                        const __m256i a00    = _mm256_and_si256(r0_32, v_ff32);
                        const __m256i a10    = _mm256_srli_epi32(r0_32, 8);
                        const __m256i a01    = _mm256_and_si256(r1_32, v_ff32);
                        const __m256i a11    = _mm256_srli_epi32(r1_32, 8);
                        const __m256i v_fx   = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(col_fx + dx));
                        const __m256i v_ifx  = _mm256_sub_epi32(v_256, v_fx);
                        const __m256i top    = _mm256_add_epi32(_mm256_mullo_epi32(a00, v_ifx), _mm256_mullo_epi32(a10, v_fx));
                        const __m256i bot    = _mm256_add_epi32(_mm256_mullo_epi32(a01, v_ifx), _mm256_mullo_epi32(a11, v_fx));
                        const __m256i sum_a  = _mm256_add_epi32(_mm256_mullo_epi32(top, v_inv_fy), _mm256_mullo_epi32(bot, v_fy));
                        const __m256i out32  = _mm256_srli_epi32(sum_a, 16);
                        const __m128i lo128  = _mm256_castsi256_si128(out32);
                        const __m128i hi128  = _mm256_extracti128_si256(out32, 1);
                        const __m128i p16    = _mm_packus_epi32(lo128, hi128);
                        const __m128i p8     = _mm_packus_epi16(p16, v_zero128);
                        _mm_storel_epi64(reinterpret_cast<__m128i*>(da_row + dx), p8);
                    }
                } else {
                    // 8-pixel AVX2 RGB4 (num_ch == 4 or 3) transparent & uniform-alpha fast paths!
                    // v3.5.44: Bit-exact signed-128 vpmaddwd 4-channel vertical+horizontal AVX2 kernel!
                    const auto* sc_r0_i32 = reinterpret_cast<const int*>(sc_r0);
                    const auto* sc_r1_i32 = reinterpret_cast<const int*>(sc_r1);
                    const __m256i v_fy_pair = _mm256_set1_epi32((static_cast<int>(fy) << 16) | static_cast<int>(inv_fy));
                    const __m256i v_80      = _mm256_set1_epi8(static_cast<char>(0x80));
                    const __m256i v_128_16  = _mm256_set1_epi16(128);
                    const __m256i v_shuf_fx = _mm256_setr_epi8(
                        0,1, 0,1, 0,1, 0,1,  2,3, 2,3, 2,3, 2,3,
                        4,5, 4,5, 4,5, 4,5,  6,7, 6,7, 6,7, 6,7
                    );
                    const __m256i v_256_16  = _mm256_set1_epi16(256);
                    for (; dx + 8 <= in_end; dx += 8) {
                        const int32_t sx0 = col_sx[dx + 0], sx1 = col_sx[dx + 1], sx2 = col_sx[dx + 2], sx3 = col_sx[dx + 3];
                        const int32_t sx4 = col_sx[dx + 4], sx5 = col_sx[dx + 5], sx6 = col_sx[dx + 6], sx7 = col_sx[dx + 7];
                        const __m128i vr0 = _mm_setr_epi16(
                            load_u16_s(sa_r0 + sx0), load_u16_s(sa_r0 + sx1), load_u16_s(sa_r0 + sx2), load_u16_s(sa_r0 + sx3),
                            load_u16_s(sa_r0 + sx4), load_u16_s(sa_r0 + sx5), load_u16_s(sa_r0 + sx6), load_u16_s(sa_r0 + sx7));
                        const __m128i vr1 = _mm_setr_epi16(
                            load_u16_s(sa_r1 + sx0), load_u16_s(sa_r1 + sx1), load_u16_s(sa_r1 + sx2), load_u16_s(sa_r1 + sx3),
                            load_u16_s(sa_r1 + sx4), load_u16_s(sa_r1 + sx5), load_u16_s(sa_r1 + sx6), load_u16_s(sa_r1 + sx7));
                        const __m128i vor = _mm_or_si128(vr0, vr1);

                        if (_mm_testz_si128(vor, vor)) {
                            const uint64_t z64 = 0ULL;
                            std::memcpy(da_row + dx, &z64, 8);
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            if (num_ch == 4) {
                                _mm256_storeu_si256(dp32, v_all_ff);
                            } else {
                                _mm256_storeu_si256(dp32, _mm256_or_si256(_mm256_loadu_si256(dp32), v_00ffffff));
                            }
                            continue;
                        }

                        // Check if all 8 pixels have uniform non-zero alpha (a00 == a10 == a01 == a11 != 0)
                        const __m128i same_tb = _mm_cmpeq_epi16(vr0, vr1);
                        const __m128i swapped = _mm_or_si128(_mm_slli_epi16(vr0, 8), _mm_srli_epi16(vr0, 8));
                        const __m128i same_lr = _mm_cmpeq_epi16(vr0, swapped);
                        const __m128i a00_16  = _mm_and_si128(vr0, v_00ff16);
                        const __m128i nz_a00  = _mm_cmpgt_epi16(a00_16, v_zero128);
                        if (_mm_movemask_epi8(_mm_and_si128(_mm_and_si128(same_tb, same_lr), nz_a00)) == 0xFFFF) {
                            _mm_storel_epi64(reinterpret_cast<__m128i*>(da_row + dx), _mm_packus_epi16(a00_16, v_zero128));

                            const __m256i v_fx32 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(col_fx + dx));
                            const __m128i fx16_8 = _mm_packs_epi32(_mm256_castsi256_si128(v_fx32), _mm256_extracti128_si256(v_fx32, 1));
                            const __m256i fx_lo  = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(fx16_8), v_shuf_fx);
                            const __m256i ifx_lo = _mm256_sub_epi16(v_256_16, fx_lo);
                            const __m256i fx_hi  = _mm256_shuffle_epi8(_mm256_broadcastsi128_si256(_mm_srli_si128(fx16_8, 8)), v_shuf_fx);
                            const __m256i ifx_hi = _mm256_sub_epi16(v_256_16, fx_hi);

                            // Load adjacent (p00, p10) as 8x 64-bit QWORD pairs -> zero vpgatherdd microcode stalls!
                            auto load_row_pairs = [&](const uint8_t* row, __m256i& out0, __m256i& out1) noexcept {
                                const __m256i lo = _mm256_set_m128i(
                                    _mm_set_epi64x(load_u64_s(row + static_cast<size_t>(sx3) * 4u), load_u64_s(row + static_cast<size_t>(sx2) * 4u)),
                                    _mm_set_epi64x(load_u64_s(row + static_cast<size_t>(sx1) * 4u), load_u64_s(row + static_cast<size_t>(sx0) * 4u)));
                                const __m256i hi = _mm256_set_m128i(
                                    _mm_set_epi64x(load_u64_s(row + static_cast<size_t>(sx7) * 4u), load_u64_s(row + static_cast<size_t>(sx6) * 4u)),
                                    _mm_set_epi64x(load_u64_s(row + static_cast<size_t>(sx5) * 4u), load_u64_s(row + static_cast<size_t>(sx4) * 4u)));
                                const __m256 lof = _mm256_castsi256_ps(lo);
                                const __m256 hif = _mm256_castsi256_ps(hi);
                                out0 = _mm256_xor_si256(_mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(lof, hif, 0x88)), _MM_SHUFFLE(3, 1, 2, 0)), v_80);
                                out1 = _mm256_xor_si256(_mm256_permute4x64_epi64(_mm256_castps_si256(_mm256_shuffle_ps(lof, hif, 0xDD)), _MM_SHUFFLE(3, 1, 2, 0)), v_80);
                            };
                            __m256i q00, q10, q01, q11;
                            load_row_pairs(sc_r0, q00, q10);
                            load_row_pairs(sc_r1, q01, q11);
                            (void)sc_r0_i32;
                            (void)sc_r1_i32;

                            auto blend_half_v = [&](__m128i a00_h, __m128i a10_h, __m128i a01_h, __m128i a11_h, __m256i vfx, __m256i vifx) noexcept -> __m256i {
                                const __m256i top = _mm256_add_epi16(
                                    _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a00_h), vifx),
                                    _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a10_h), vfx));
                                const __m256i bot = _mm256_add_epi16(
                                    _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a01_h), vifx),
                                    _mm256_mullo_epi16(_mm256_cvtepi8_epi16(a11_h), vfx));
                                const __m256i o0 = _mm256_srai_epi32(_mm256_madd_epi16(_mm256_unpacklo_epi16(top, bot), v_fy_pair), 16);
                                const __m256i o1 = _mm256_srai_epi32(_mm256_madd_epi16(_mm256_unpackhi_epi16(top, bot), v_fy_pair), 16);
                                return _mm256_add_epi16(_mm256_packs_epi32(o0, o1), v_128_16);
                            };

                            const __m256i p16_lo = blend_half_v(
                                _mm256_castsi256_si128(q00), _mm256_castsi256_si128(q10),
                                _mm256_castsi256_si128(q01), _mm256_castsi256_si128(q11), fx_lo, ifx_lo);
                            const __m256i p16_hi = blend_half_v(
                                _mm256_extracti128_si256(q00, 1), _mm256_extracti128_si256(q10, 1),
                                _mm256_extracti128_si256(q01, 1), _mm256_extracti128_si256(q11, 1), fx_hi, ifx_hi);
                            __m256i out_px = _mm256_permute4x64_epi64(_mm256_packus_epi16(p16_lo, p16_hi), _MM_SHUFFLE(3, 1, 2, 0));
                            auto* dp32 = reinterpret_cast<__m256i*>(dr_row + static_cast<size_t>(dx) * 4u);
                            if (num_ch == 3) {
                                out_px = _mm256_or_si256(
                                    _mm256_and_si256(out_px, v_00ffffff),
                                    _mm256_and_si256(_mm256_loadu_si256(dp32), v_ff000000));
                            }
                            _mm256_storeu_si256(dp32, out_px);
                            continue;
                        }

                        // Mixed semi-transparent edge chunk: exact scalar fallback
                        for (int k = 0; k < 8; ++k) do_scalar(dx + k);
                    }
                }

                for (; dx < dst_w; ++dx) do_scalar(dx);
            } else {
                for (int32_t dx = 0; dx < dst_w; ++dx) do_scalar(dx);
            }
        }

        y_fp   += dy_fp;
        da_row += dst_astr;
        if (dr_row) dr_row += dst_rstr;
    }
}

class BilinearResampleTurbo {
public:
    void init(uint8_t* /*exe_base*/) noexcept {
        fn_lock_seek_    = g_sym_table.helper_fn<SeekFn>("TileAcc::Seek");
        fn_alpha_ptr_    = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x58); };
        fn_rgb_ptr_      = +[](void* a) -> void* { return *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(a) + 0x60); };
        fn_alpha_stride_ = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0xA0); };
        fn_rgb_stride_   = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x98); };
        fn_alpha_bpp_    = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x9C); };
        fn_rgb_bpp_      = +[](void* a) -> int32_t { return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(a) + 0x94); };
        fn_iter_ctor_    = g_sym_table.helper_fn<IterCtorFn>("TileIter::CtorRect");
        fn_iter_next_    = g_sym_table.helper_fn<IterNextFn>("TileIter::Next");
        fn_read_col_     = g_sym_table.helper_fn<ReadRightColFn>("Resample::ReadRightCol");
        fn_read_row_     = g_sym_table.helper_fn<ReadBotRowFn>("Resample::ReadBotRow");
    }

    void resample(
        BilinearResampleFn orig,
        void*              self,
        const int32_t*     src_rect,
        const int32_t*     dst_rect,
        double             scale_x,
        double             scale_y,
        double             off_x,
        double             off_y,
        TurboStats&        stats,
        bool               track
    ) const noexcept {
        if (!self || !src_rect || !dst_rect || !fn_lock_seek_ || !fn_iter_ctor_ ||
            !fn_iter_next_ || !fn_read_col_ || !fn_read_row_) {
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }
        const auto* sb       = reinterpret_cast<const uint8_t*>(self);
        const int32_t ch_b   = *reinterpret_cast<const int32_t*>(sb + 0x290);
        const int32_t num_ch = *reinterpret_cast<const int32_t*>(sb + 0x294);
        const int32_t src_w  = src_rect[2] - src_rect[0];
        const int32_t src_h  = src_rect[3] - src_rect[1];

        auto note_fb = [&](uint32_t bit) noexcept {
            if (track) {
                stats.bilinear_resample_fallbacks.fetch_add(1, std::memory_order_relaxed);
                stats.bilinear_fallback_mask.fetch_or(bit, std::memory_order_relaxed);
            }
        };

        // v3.4.3: Also support num_ch == 0 (alpha-only / monochrome ink & mask layers!) and src_w/h up to 2048!
        if (ch_b != 1 || num_ch < 0 || num_ch > 4 || src_w <= 0 || src_w > 2048 || src_h <= 0 || src_h > 2048) {
            note_fb((ch_b != 1 ? 1u : 0u) | ((num_ch < 0 || num_ch > 4) ? 2u : 0u) |
                    ((src_w <= 0 || src_w > 2048 || src_h <= 0 || src_h > 2048) ? 4u : 0u));
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }

        auto* src_lock = reinterpret_cast<uint8_t*>(self) + 0x08;
        auto* dst_lock = reinterpret_cast<uint8_t*>(self) + 0x140;
        const int32_t abpp = fn_alpha_bpp_(dst_lock);
        const int32_t rbpp = fn_rgb_bpp_(dst_lock);
        if (abpp != 1 || (num_ch > 0 && (rbpp < num_ch || rbpp > 4)) || (num_ch == 0 && (rbpp < 0 || rbpp > 4))) {
            note_fb((abpp != 1 ? 8u : 0u) | 16u);
            orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
            return;
        }

        const int32_t orig_src_astr = fn_alpha_stride_(src_lock);
        const int32_t orig_src_rstr = fn_rgb_stride_(src_lock);
        int32_t src_astr = orig_src_astr;
        int32_t src_rstr = orig_src_rstr;
        const int32_t dst_astr = fn_alpha_stride_(dst_lock);
        const int32_t dst_rstr = fn_rgb_stride_(dst_lock);

        fn_lock_seek_(src_lock, src_rect[0], src_rect[1]);
        const auto* src_alpha = reinterpret_cast<const uint8_t*>(fn_alpha_ptr_(src_lock));
        const auto* src_rgb   = reinterpret_cast<const uint8_t*>(fn_rgb_ptr_(src_lock));
        int32_t eff_num_ch = (src_rgb && rbpp > 0) ? num_ch : 0;
        int32_t eff_rbpp   = (eff_num_ch > 0) ? rbpp : 0;

        // v3.5.0 (E34c v3): Handle sparse tiles where src_alpha == nullptr using def_a @ [self+0x298]
        // (eliminates 8,836 fb_mask=0x20 fallbacks on sparse animation/drawing layers!).
        alignas(32) static const uint8_t kZeroAlphaRow[2048]{};
        alignas(32) static const uint8_t kZeroRgbRow[2048 * 4]{};
        static thread_local std::unique_ptr<uint8_t[]> tl_const_alpha_ptr;
        static thread_local uint8_t tl_const_alpha_val = 0;
        if (!src_alpha) {
            const uint8_t def_a = static_cast<uint8_t>(*reinterpret_cast<const int32_t*>(sb + 0x298) & 0xFF);
            if (def_a == 0) {
                src_alpha = kZeroAlphaRow;
                src_astr  = 0;
                if (num_ch > 0 && rbpp > 0) {
                    // Boundary strips (right_a / bot_a) may still have non-zero alpha + RGB!
                    eff_num_ch = num_ch;
                    eff_rbpp   = rbpp;
                    if (!src_rgb) {
                        src_rgb  = kZeroRgbRow;
                        src_rstr = 0;
                    }
                }
            } else if (src_rgb || num_ch == 0) {
                if (!tl_const_alpha_ptr) {
                    tl_const_alpha_ptr.reset(new (std::nothrow) uint8_t[2048]);
                    tl_const_alpha_val = 0;
                }
                if (!tl_const_alpha_ptr) {
                    note_fb(32u);
                    orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
                    return;
                }
                if (tl_const_alpha_val != def_a) {
                    std::memset(tl_const_alpha_ptr.get(), def_a, 2048u);
                    tl_const_alpha_val = def_a;
                }
                src_alpha = tl_const_alpha_ptr.get();
                src_astr  = 0;
            } else {
                note_fb(32u);
                orig(self, src_rect, dst_rect, scale_x, scale_y, off_x, off_y);
                return;
            }
        }

        // Populate exact 1-pixel right/bottom/corner boundary strips via CSP's helpers
        alignas(16) uint8_t s_right_a[264]{};
        alignas(16) uint8_t s_right_c[264 * 4]{};
        alignas(16) uint8_t s_bot_a[264]{};
        alignas(16) uint8_t s_bot_c[264 * 4]{};

        static thread_local std::vector<uint8_t> tl_right_a, tl_right_c, tl_bot_a, tl_bot_c;
        uint8_t* right_a = s_right_a;
        uint8_t* right_c = s_right_c;
        uint8_t* bot_a   = s_bot_a;
        uint8_t* bot_c   = s_bot_c;
        if (src_w > 256 || src_h > 256) {
            const size_t ha = static_cast<size_t>(src_h) + 8u;
            const size_t wa = static_cast<size_t>(src_w) + 8u;
            if (tl_right_a.size() < ha) tl_right_a.assign(ha, 0);
            if (tl_right_c.size() < ha * 4u) tl_right_c.assign(ha * 4u, 0);
            if (tl_bot_a.size() < wa) tl_bot_a.assign(wa, 0);
            if (tl_bot_c.size() < wa * 4u) tl_bot_c.assign(wa * 4u, 0);
            right_a = tl_right_a.data();
            right_c = tl_right_c.data();
            bot_a   = tl_bot_a.data();
            bot_c   = tl_bot_c.data();
        }
        fn_read_col_(self, right_a, right_c, src_rect[2], src_rect[1], src_h, orig_src_astr, orig_src_rstr, 1, eff_rbpp);
        fn_read_row_(self, bot_a, bot_c, src_rect[0], src_rect[3], src_w, 1, eff_rbpp);
        fn_read_row_(self, right_a + src_h, right_c + static_cast<size_t>(src_h) * eff_rbpp, src_rect[2], src_rect[3], 1, 1, eff_rbpp);

        const bool clip_en = (*reinterpret_cast<const int32_t*>(sb + 0x29C) != 0) &&
                             (*reinterpret_cast<const int32_t*>(sb + 0x28C) == 0);
        const int32_t cx_min = clip_en ? (*reinterpret_cast<const int32_t*>(sb + 0x278) - src_rect[0]) : 0;
        const int32_t cx_max = clip_en ? (*reinterpret_cast<const int32_t*>(sb + 0x280) - src_rect[0] - 1) : 0;
        const int32_t cy_min = clip_en ? (*reinterpret_cast<const int32_t*>(sb + 0x27C) - src_rect[1]) : 0;
        const int32_t cy_max = clip_en ? (*reinterpret_cast<const int32_t*>(sb + 0x284) - src_rect[1] - 1) : 0;

        alignas(16) uint8_t iter_buf[128]{};
        fn_iter_ctor_(iter_buf, dst_lock, dst_rect, 1);

        int32_t  tr[4]{};
        uint64_t total_px = 0;
        while (fn_iter_next_(iter_buf, tr) != 0) {
            fn_lock_seek_(dst_lock, tr[0], tr[1]);
            auto* dst_alpha = reinterpret_cast<uint8_t*>(fn_alpha_ptr_(dst_lock));
            auto* dst_rgb   = eff_num_ch > 0 ? reinterpret_cast<uint8_t*>(fn_rgb_ptr_(dst_lock)) : nullptr;
            if (!dst_alpha) continue;
            const int32_t tw = tr[2] - tr[0];
            const int32_t th = tr[3] - tr[1];
            if (tw <= 0 || th <= 0) continue;

            bilinear_resample_tile_u8(
                eff_num_ch > 0 ? src_rgb : nullptr, src_alpha, src_rstr, src_astr,
                eff_num_ch > 0 ? right_c : nullptr, right_a, eff_num_ch > 0 ? bot_c : nullptr, bot_a,
                src_rect[0], src_rect[1], src_w, src_h,
                dst_rgb, dst_alpha, dst_rstr, dst_astr,
                tr[0], tr[1], tw, th,
                eff_rbpp, eff_num_ch,
                clip_en, cx_min, cx_max, cy_min, cy_max,
                scale_x, scale_y, off_x, off_y
            );
            total_px += static_cast<uint64_t>(tw) * static_cast<uint64_t>(th);
        }

        if (track) {
            stats.bilinear_resample_calls.fetch_add(1, std::memory_order_relaxed);
            stats.bilinear_resample_pixels.fetch_add(total_px, std::memory_order_relaxed);
        }
    }

private:
    using Ptr1Fn         = void*(__fastcall*)(void*);
    using Int1Fn         = int32_t(__fastcall*)(void*);
    using SeekFn         = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using IterCtorFn     = void(__fastcall*)(void*, void*, const int32_t*, int32_t);
    using IterNextFn     = int32_t(__fastcall*)(void*, int32_t*);
    using ReadRightColFn = void(__fastcall*)(void*, uint8_t*, uint8_t*, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t);
    using ReadBotRowFn   = void(__fastcall*)(void*, uint8_t*, uint8_t*, int32_t, int32_t, int32_t, int32_t, int32_t);

    SeekFn         fn_lock_seek_    = nullptr;
    Ptr1Fn         fn_alpha_ptr_    = nullptr;
    Ptr1Fn         fn_rgb_ptr_      = nullptr;
    Int1Fn         fn_alpha_stride_ = nullptr;
    Int1Fn         fn_rgb_stride_   = nullptr;
    Int1Fn         fn_alpha_bpp_    = nullptr;
    Int1Fn         fn_rgb_bpp_      = nullptr;
    IterCtorFn     fn_iter_ctor_    = nullptr;
    IterNextFn     fn_iter_next_    = nullptr;
    ReadRightColFn fn_read_col_     = nullptr;
    ReadBotRowFn   fn_read_row_     = nullptr;
};

// ============================================================================
// ENGINE 37: O(1) SQLite Schema (Table, Column) Pair Lookup (0x143418360)
//
// Live File Open profile (csp_hotspot_profile_222045.log) proved that 149
// samples (~35% of the entire remaining File Open!) were spent inside
// 0x143418360 linearly scanning a vector of (PWString*, PWString*) pairs
// (stride 0x20 at [self+0x08..+0x10]) via PWString::Equals (0x1420F0F40).
//
// Exact PWString ABI verified at 0x1408A14C0 & 0x1420EB3F0:
//   len  = *(int32_t*)(pwstr + 0x18)         // UTF-16 code unit count
//   data = *(uint16_t**)(pwstr + 0x08) ? *(uint16_t**)(pwstr + 0x08)
//                                      : (const uint16_t*)(pwstr + 0x20)
//
// Engine 37 replaces O(N^2) linear scans with a lock-free thread-local open-
// addressing hash index (plus inlined zero-call direct UTF-16 memcmp for tiny
// vectors <12 items), re-verifying exact live PWString contents on every hit!
// ============================================================================
using SqlSchemaPairFindFn = int32_t(__fastcall*)(const void* self, const void* str1, const void* str2);

struct SqlSchemaPairHashCache {
    static inline void pwstr_view(const void* s, const uint16_t*& data, int32_t& len) noexcept {
        if (!s) { data = nullptr; len = 0; return; }
        const auto* b = reinterpret_cast<const uint8_t*>(s);
        len = *reinterpret_cast<const int32_t*>(b + 0x18);
        const auto* heap = *reinterpret_cast<const uint16_t* const*>(b + 0x08);
        data = heap ? heap : reinterpret_cast<const uint16_t*>(b + 0x20);
    }

    static inline bool pwstr_eq(const uint16_t* d1, int32_t l1, const uint16_t* d2, int32_t l2) noexcept {
        if (l1 != l2) return false;
        if (l1 <= 0) return true;
        return std::memcmp(d1, d2, static_cast<size_t>(l1) * 2u) == 0;
    }

    static inline uint64_t hash_pair(const uint16_t* d1, int32_t l1, const uint16_t* d2, int32_t l2) noexcept {
        uint64_t h = 14695981039346656037ULL;
        const auto* p1 = reinterpret_cast<const uint8_t*>(d1);
        const size_t n1 = (l1 > 0) ? (static_cast<size_t>(l1) * 2u) : 0u;
        for (size_t i = 0; i < n1; ++i) { h ^= p1[i]; h *= 1099511628211ULL; }
        h ^= 0xFFULL; h *= 1099511628211ULL;
        const auto* p2 = reinterpret_cast<const uint8_t*>(d2);
        const size_t n2 = (l2 > 0) ? (static_cast<size_t>(l2) * 2u) : 0u;
        for (size_t i = 0; i < n2; ++i) { h ^= p2[i]; h *= 1099511628211ULL; }
        h ^= h >> 33;
        return h ? h : 1ULL;
    }

    struct Slot {
        uint64_t hash = 0;
        uint32_t idx  = 0;
    };

    struct CachedVec {
        const uint8_t*    beg      = nullptr;
        const uint8_t*    end      = nullptr;
        const void*       first_s1 = nullptr;
        const void*       first_s2 = nullptr;
        const void*       last_s1  = nullptr;
        const void*       last_s2  = nullptr;
        uint32_t          mask     = 0;
        std::vector<Slot> table;
    };

    static int32_t find_fast(
        const void* self,
        const void* str1,
        const void* str2,
        TurboStats* stats,
        bool        track
    ) noexcept {
        if (!self || !str1 || !str2) return 0;
        const auto* sb  = reinterpret_cast<const uint8_t*>(self);
        const auto* beg = *reinterpret_cast<const uint8_t* const*>(sb + 0x08);
        const auto* end = *reinterpret_cast<const uint8_t* const*>(sb + 0x10);
        auto bump_sql_hit = [&]() noexcept {
            if (!track || !stats) return;
            thread_local uint32_t tl_sql_hits = 0;
            if ((++tl_sql_hits & 255u) == 0u) {
                stats->sql_schema_pair_hits.fetch_add(256u, std::memory_order_relaxed);
            }
        };
        if (!beg || end <= beg) {
            bump_sql_hit();
            return 0;
        }
        const size_t bytes = static_cast<size_t>(end - beg);
        const size_t count = bytes >> 5; // 32 bytes per entry
        if (count == 0) return 0;

        const uint16_t* qd1 = nullptr; int32_t ql1 = 0;
        const uint16_t* qd2 = nullptr; int32_t ql2 = 0;
        pwstr_view(str1, qd1, ql1);
        pwstr_view(str2, qd2, ql2);

        // Fast direct inline scan for tiny vectors (< 12 entries)
        if (count < 12) {
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* e = beg + (i << 5);
                const void* es1 = *reinterpret_cast<const void* const*>(e + 0x00);
                const uint16_t* d1 = nullptr; int32_t l1 = 0;
                pwstr_view(es1, d1, l1);
                if (!pwstr_eq(d1, l1, qd1, ql1)) continue;
                const void* es2 = *reinterpret_cast<const void* const*>(e + 0x10);
                const uint16_t* d2 = nullptr; int32_t l2 = 0;
                pwstr_view(es2, d2, l2);
                if (pwstr_eq(d2, l2, qd2, ql2)) {
                    bump_sql_hit();
                    return 1;
                }
            }
            bump_sql_hit();
            return 0;
        }

        // Thread-local 4-entry LRU of open-addressing hash tables (ZERO locks!)
        static thread_local CachedVec t_cache[4];
        static thread_local uint32_t  t_rr = 0;

        const void* f1 = *reinterpret_cast<const void* const*>(beg + 0x00);
        const void* f2 = *reinterpret_cast<const void* const*>(beg + 0x10);
        const uint8_t* last_e = beg + ((count - 1) << 5);
        const void* l1 = *reinterpret_cast<const void* const*>(last_e + 0x00);
        const void* l2 = *reinterpret_cast<const void* const*>(last_e + 0x10);

        CachedVec* cv = nullptr;
        for (int s = 0; s < 4; ++s) {
            if (t_cache[s].beg == beg && t_cache[s].end == end &&
                t_cache[s].first_s1 == f1 && t_cache[s].first_s2 == f2 &&
                t_cache[s].last_s1  == l1 && t_cache[s].last_s2  == l2 &&
                t_cache[s].mask != 0) {
                cv = &t_cache[s];
                break;
            }
        }

        if (!cv) {
            cv = &t_cache[(t_rr++) & 3u];
            size_t cap = 32;
            while (cap < count * 2u && cap < (1u << 20)) cap <<= 1;
            cv->table.assign(cap, Slot{ 0ULL, 0u });
            cv->mask     = static_cast<uint32_t>(cap - 1u);
            cv->beg      = beg;
            cv->end      = end;
            cv->first_s1 = f1;
            cv->first_s2 = f2;
            cv->last_s1  = l1;
            cv->last_s2  = l2;

            for (size_t i = 0; i < count; ++i) {
                const uint8_t* e = beg + (i << 5);
                const void* es1 = *reinterpret_cast<const void* const*>(e + 0x00);
                const void* es2 = *reinterpret_cast<const void* const*>(e + 0x10);
                const uint16_t* ed1 = nullptr; int32_t el1 = 0;
                const uint16_t* ed2 = nullptr; int32_t el2 = 0;
                pwstr_view(es1, ed1, el1);
                pwstr_view(es2, ed2, el2);
                const uint64_t hh = hash_pair(ed1, el1, ed2, el2);
                uint32_t pos = static_cast<uint32_t>(hh) & cv->mask;
                while (cv->table[pos].hash != 0) {
                    pos = (pos + 1u) & cv->mask;
                }
                cv->table[pos].hash = hh;
                cv->table[pos].idx  = static_cast<uint32_t>(i);
            }
            if (track && stats) stats->sql_schema_pair_misses.fetch_add(1, std::memory_order_relaxed);
        } else {
            bump_sql_hit();
        }

        const uint64_t qh = hash_pair(qd1, ql1, qd2, ql2);
        uint32_t pos = static_cast<uint32_t>(qh) & cv->mask;
        while (cv->table[pos].hash != 0) {
            if (cv->table[pos].hash == qh) {
                const uint8_t* e = beg + (static_cast<size_t>(cv->table[pos].idx) << 5);
                const void* es1 = *reinterpret_cast<const void* const*>(e + 0x00);
                const void* es2 = *reinterpret_cast<const void* const*>(e + 0x10);
                const uint16_t* ed1 = nullptr; int32_t el1 = 0;
                const uint16_t* ed2 = nullptr; int32_t el2 = 0;
                pwstr_view(es1, ed1, el1);
                if (pwstr_eq(ed1, el1, qd1, ql1)) {
                    pwstr_view(es2, ed2, el2);
                    if (pwstr_eq(ed2, el2, qd2, ql2)) {
                        return 1;
                    }
                }
            }
            pos = (pos + 1u) & cv->mask;
        }
        return 0;
    }
};

} // namespace csp_turbo
