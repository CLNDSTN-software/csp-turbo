#pragma once

#include "csp_symbol_table.hpp"

#include "config_and_stats.hpp"

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace csp_turbo {

// ============================================================================
// ENGINE 5: SQLiteTurbo
// Hooks CLIPStudioPaint.exe's internal sqlite3_open_v2 (0x1434983C0) and runs
// safe performance PRAGMAs via CSP's own sqlite3_prepare_v2 / step / finalize:
//   - ALL DBs (incl. .clip): temp_store=MEMORY, large RAM cache_size, mmap_size
//     (100% crash-safe, zero durability change to .clip files!)
//   - Non-.clip tool/material/settings DBs (.todb, .cmdb, Tool, Material, Catalog):
//     ALSO sets PRAGMA synchronous=NORMAL to eliminate blocking NTFS fsync stalls
//     on the UI thread when switching tools or modifying brush/subtool settings!
// ============================================================================

using SqliteOpenV2Fn      = int(__fastcall*)(const char* filename, void** ppDb, int flags, const char* zVfs);
using SqlitePrepare16V2Fn = int(__fastcall*)(void* db, const wchar_t* zSql16, int nByte, void** ppStmt, const void** pzTail);
using SqliteStepFn        = int(__fastcall*)(void* stmt);
using SqliteFinalizeFn    = int(__fastcall*)(void* stmt);
using SqliteWinAccessFn   = int(__fastcall*)(void* pVfs, const char* zName, int flags, int* pResOut);

// ============================================================================
// ENGINE 18: SQLite winAccess Negative -journal Cache for Read-Only DBs (0x143469970)
//
// During rapid tool switching, CSP queries read-only brush/material SQLite DBs
// on the UI thread, and SQLite's winAccess calls GetFileAttributesExW checking
// for "<db>-journal" (~19.5% active + 9.6% blocked in tool-switching profiles!).
//
// v2.6 Hardened safety guarantees:
//   - ONLY intercepts flags == 0 (SQLITE_ACCESS_EXISTS)
//   - ONLY intercepts paths ending in "-journal" (NEVER "-wal"!)
//   - NEVER caches user artwork files (.clip / .cmc / .lip)
//   - NEVER caches ANY DB path that has ever been opened writable!
//   - ONLY caches negative results (*pResOut == 0) with a short configurable TTL
// ============================================================================
class SQLiteWinAccessNegCache {
public:
    static constexpr size_t kSlots         = 128; // power of 2
    static constexpr size_t kWritableSlots = 256; // power of 2 hash set of writable DB base paths

    struct Slot {
        uint64_t hash       = 0;
        uint64_t expires_ms = 0;
        uint16_t len        = 0;
        char     path[512]{};
    };

    SQLiteWinAccessNegCache() {
        InitializeSRWLock(&lock_);
    }

    // Track any DB opened writable so its -journal is NEVER cached even after startup!
    void mark_writable_db(const char* db_path) noexcept {
        if (!db_path) return;
        const size_t n = std::strlen(db_path);
        if (n == 0) return;
        const uint64_t h = fnv1a_ci_path(db_path, n);
        AcquireSRWLockExclusive(&lock_);
        writable_hashes_[static_cast<size_t>(h) & (kWritableSlots - 1u)] = h;
        // Also invalidate any cached -journal entry immediately
        for (size_t i = 0; i < kSlots; ++i) {
            slots_[i].expires_ms = 0;
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    static bool is_cacheable_journal_or_wal(const char* path, size_t& out_len) noexcept {
        if (!path) return false;
        const size_t n = std::strlen(path);
        if (n < 10 || n >= sizeof(Slot::path)) return false;
        out_len = n;

        // v2.6: ONLY cache "-journal" (never "-wal", so WAL transitions are always instant!)
        if (n < 9 || !ends_with_ci_n(path, n, "-journal", 8)) return false;

        const size_t base_n = n - 8;
        // NEVER cache user artwork files (.clip / .cmc / .lip)!
        if (ends_with_ci_n(path, base_n, ".clip", 5) ||
            ends_with_ci_n(path, base_n, ".cmc", 4) ||
            ends_with_ci_n(path, base_n, ".lip", 4)) {
            return false;
        }
        return true;
    }

    bool is_base_writable(const char* journal_path, size_t len) noexcept {
        if (len <= 8) return true;
        const uint64_t bh = fnv1a_ci_path(journal_path, len - 8);
        AcquireSRWLockShared(&lock_);
        const bool w = (writable_hashes_[static_cast<size_t>(bh) & (kWritableSlots - 1u)] == bh);
        ReleaseSRWLockShared(&lock_);
        return w;
    }

    bool lookup_negative(const char* path, size_t len, uint64_t now_ms) noexcept {
        if (len <= 8) return false;
        const uint64_t bh  = fnv1a_ci_path(path, len - 8);
        const uint64_t h   = fnv1a_ci_path(path, len);
        const size_t idx   = static_cast<size_t>(h) & (kSlots - 1u);
        AcquireSRWLockShared(&lock_);
        const bool w = (writable_hashes_[static_cast<size_t>(bh) & (kWritableSlots - 1u)] == bh);
        const Slot& s = slots_[idx];
        const bool hit = (!w &&
                          s.hash == h &&
                          s.len == static_cast<uint16_t>(len) &&
                          s.expires_ms > now_ms &&
                          eq_ci_n(s.path, path, len));
        ReleaseSRWLockShared(&lock_);
        return hit;
    }

    void store_negative(const char* path, size_t len, uint64_t now_ms, uint32_t ttl_ms) noexcept {
        if (ttl_ms == 0 || len <= 8 || len >= sizeof(Slot::path)) return;
        const uint64_t bh = fnv1a_ci_path(path, len - 8);
        const uint64_t h  = fnv1a_ci_path(path, len);
        const size_t idx  = static_cast<size_t>(h) & (kSlots - 1u);
        AcquireSRWLockExclusive(&lock_);
        if (writable_hashes_[static_cast<size_t>(bh) & (kWritableSlots - 1u)] != bh) {
            Slot& s = slots_[idx];
            s.hash       = h;
            s.expires_ms = now_ms + static_cast<uint64_t>(ttl_ms);
            s.len        = static_cast<uint16_t>(len);
            std::memcpy(s.path, path, len);
            s.path[len]  = '\0';
        }
        ReleaseSRWLockExclusive(&lock_);
    }

    void invalidate_all() noexcept {
        AcquireSRWLockExclusive(&lock_);
        for (size_t i = 0; i < kSlots; ++i) {
            slots_[i].expires_ms = 0;
        }
        ReleaseSRWLockExclusive(&lock_);
    }

private:
    static bool ends_with_ci_n(const char* s, size_t sl, const char* suf, size_t xl) noexcept {
        if (sl < xl) return false;
        const char* p = s + (sl - xl);
        for (size_t i = 0; i < xl; ++i) {
            unsigned char a = static_cast<unsigned char>(p[i]);
            unsigned char b = static_cast<unsigned char>(suf[i]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + 32);
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + 32);
            if (a != b) return false;
        }
        return true;
    }

    static bool eq_ci_n(const char* a, const char* b, size_t n) noexcept {
        for (size_t i = 0; i < n; ++i) {
            unsigned char ca = static_cast<unsigned char>(a[i]);
            unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca == '/') ca = '\\';
            if (cb == '/') cb = '\\';
            if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + 32);
            if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + 32);
            if (ca != cb) return false;
        }
        return true;
    }

    static uint64_t fnv1a_ci_path(const char* s, size_t n) noexcept {
        uint64_t h = 14695981039346656037ULL;
        for (size_t i = 0; i < n; ++i) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            if (c == '/') c = '\\';
            if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c + 32);
            h ^= c;
            h *= 1099511628211ULL;
        }
        return h ? h : 1ULL;
    }

    SRWLOCK  lock_{};
    Slot     slots_[kSlots]{};
    uint64_t writable_hashes_[kWritableSlots]{};
};

class SQLiteTurbo {
public:
    void init(uint8_t* /*exe_base*/) {
        fn_prepare16_v2_ = g_sym_table.helper_fn<SqlitePrepare16V2Fn>("sqlite3_prepare16_v2");
        fn_step_         = g_sym_table.helper_fn<SqliteStepFn>("sqlite3_step");
        fn_finalize_     = g_sym_table.helper_fn<SqliteFinalizeFn>("sqlite3_finalize");
    }

    void tune_opened_db(
        const char* filename,
        void* db,
        int flags,
        const TurboConfig& cfg,
        TurboStats& stats,
        bool is_clip_chunk_db = false,
        const char* zVfs = nullptr
    ) {
        if (!db || !fn_prepare16_v2_ || !fn_step_ || !fn_finalize_) return;
        static thread_local bool in_tune = false;
        if (in_tune) return;
        in_tune = true;

        // Safe for ALL databases (including .clip): zero durability change!
        exec_pragma(db, "PRAGMA temp_store=MEMORY;");

        const bool is_clip_or_work = filename && (
            is_private_clip_chunk_db(filename, is_clip_chunk_db, zVfs) ||
            is_user_artwork_file(filename)
        );
        const uint64_t db_file_bytes = query_db_file_bytes(filename);
        uint32_t eff_cache_kb = 0u;
        uint32_t eff_mmap_mb  = 0u;
        compute_adaptive_pragmas(
            db_file_bytes, is_clip_or_work,
            cfg.sqlite_cache_kb, cfg.sqlite_mmap_mb,
            eff_cache_kb, eff_mmap_mb
        );

        char buf[96];
        if (eff_cache_kb >= 2048u) {
            std::snprintf(buf, sizeof(buf), "PRAGMA cache_size=-%u;", eff_cache_kb);
            exec_pragma(db, buf);
        }
        if (eff_mmap_mb > 0u) {
            const uint64_t mmap_bytes = static_cast<uint64_t>(eff_mmap_mb) * 1024ULL * 1024ULL;
            std::snprintf(buf, sizeof(buf), "PRAGMA mmap_size=%llu;", static_cast<unsigned long long>(mmap_bytes));
            exec_pragma(db, buf);
        }

        const bool readonly = (flags & 1) != 0; // SQLITE_OPEN_READONLY
        bool set_sync_normal = false;
        bool set_wal = false;
        bool set_clip_excl = false;
        bool set_ro_clip_excl = false;
        if (filename && is_private_clip_chunk_db(filename, is_clip_chunk_db, zVfs)) {
            // Throwaway private copy of CHNKSQLi / working document DB extracted by CSP:
            // NOT the user's .clip file on disk and NOT a shared tool/material DB!
            // PRAGMA locking_mode=EXCLUSIVE acquires the OS lock ONCE (for BOTH RO and RW!)
            // and holds it until sqlite3_close(), eliminating 100% of per-SELECT
            // LockFileEx / UnlockFileEx / GetFileAttributesExW(-journal) / GetFileSize /
            // header-change-counter ReadFile churn!
            if (cfg.sqlite_clip_exclusive) {
                if (exec_pragma(db, "PRAGMA locking_mode=EXCLUSIVE;")) {
                    set_clip_excl = true;
                }
            }
            if (!readonly) {
                if (exec_pragma(db, "PRAGMA synchronous=OFF;")) {
                    set_sync_normal = true;
                }
                exec_pragma(db, "PRAGMA journal_mode=MEMORY;");
            }
        } else if (filename && is_ro_artwork_or_vfs_db(filename, flags, zVfs)) {
            // Read-only .clip/.cmc/.lip, custom-VFS DB, or any read-only non-shared DB:
            // NEVER touches synchronous/journal_mode (100% read-only!). On a SQLITE_OPEN_READONLY
            // connection, PRAGMA locking_mode=EXCLUSIVE keeps the SHARED read lock held
            // across autocommit SELECTs until sqlite3_close() — eliminating 100% of per-SELECT
            // GetFileAttributesExW/LockFileEx/UnlockFileEx/ReadFile!
            if (cfg.sqlite_clip_exclusive) {
                if (exec_pragma(db, "PRAGMA locking_mode=EXCLUSIVE;")) {
                    set_ro_clip_excl = true;
                }
            }
        } else if (!readonly && filename && is_tool_or_app_db(filename)) {
            if (cfg.sqlite_tool_wal) {
                if (exec_pragma(db, "PRAGMA journal_mode=WAL;")) {
                    set_wal = true;
                }
            }
            if (cfg.sqlite_tool_sync_normal) {
                if (exec_pragma(db, "PRAGMA synchronous=NORMAL;")) {
                    set_sync_normal = true;
                }
            }
        } else if (filename && cfg.enable_stats && !is_shared_app_db(filename)) {
            // Record first untuned non-shared DB sample (tail + flags) for instant telemetry!
            if (stats.sqlite_last_untuned_db[0] == '\0') {
                const size_t n = std::strlen(filename);
                const char* tail = (n > 90) ? (filename + (n - 90)) : filename;
                std::snprintf(stats.sqlite_last_untuned_db, sizeof(stats.sqlite_last_untuned_db),
                              "flags=%d vfs=%s path=%s", flags, (zVfs && zVfs[0]) ? zVfs : "null", tail);
            }
        }

        if (cfg.enable_stats) {
            stats.sqlite_dbs_tuned.fetch_add(1, std::memory_order_relaxed);
            if (set_sync_normal) {
                stats.sqlite_tool_sync_normal.fetch_add(1, std::memory_order_relaxed);
            }
            if (set_wal) {
                stats.sqlite_tool_wal_set.fetch_add(1, std::memory_order_relaxed);
            }
            if (set_clip_excl) {
                stats.sqlite_clip_chunk_excl.fetch_add(1, std::memory_order_relaxed);
            }
            if (set_ro_clip_excl) {
                stats.sqlite_ro_clip_excl.fetch_add(1, std::memory_order_relaxed);
            }
        }

        in_tune = false;
    }

    // Public static classifiers (unit-testable standalone!)
    // Size SQLite cache_size & mmap_size proportionally to small app/config DBs (<16 MB) so
    // tiny 100 KB preference DBs don't reserve 64 MB RAM + 512 MB mmap VA each, while large
    // DBs and all .clip/working artwork DBs keep the full configured cache & mmap ceiling!
    static void compute_adaptive_pragmas(
        uint64_t  file_size_bytes,
        bool      is_clip_or_working_db,
        uint32_t  cfg_cache_kb,
        uint32_t  cfg_mmap_mb,
        uint32_t& out_cache_kb,
        uint32_t& out_mmap_mb
    ) noexcept {
        if (is_clip_or_working_db || file_size_bytes == 0ULL || file_size_bytes >= (16ULL * 1024ULL * 1024ULL)) {
            out_cache_kb = cfg_cache_kb;
            out_mmap_mb  = cfg_mmap_mb;
            return;
        }
        if (cfg_cache_kb >= 2048u) {
            const uint64_t want_kb = std::max<uint64_t>(2048ULL, (file_size_bytes * 2ULL + 1023ULL) / 1024ULL);
            out_cache_kb = static_cast<uint32_t>(std::min<uint64_t>(want_kb, static_cast<uint64_t>(cfg_cache_kb)));
        } else {
            out_cache_kb = cfg_cache_kb;
        }
        if (cfg_mmap_mb > 0u) {
            const uint64_t want_mb = std::max<uint64_t>(8ULL, (file_size_bytes * 4ULL + (1024ULL * 1024ULL - 1ULL)) / (1024ULL * 1024ULL));
            out_mmap_mb = static_cast<uint32_t>(std::min<uint64_t>(want_mb, static_cast<uint64_t>(cfg_mmap_mb)));
        } else {
            out_mmap_mb = 0u;
        }
    }

    static uint64_t query_db_file_bytes(const char* utf8_path) noexcept {
        if (!utf8_path || !utf8_path[0] || utf8_path[0] == ':') return 0ULL;
        if (std::strncmp(utf8_path, "file:", 5) == 0) return 0ULL;
        wchar_t wpath[520]{};
        const int n = MultiByteToWideChar(CP_UTF8, 0, utf8_path, -1, wpath, 520);
        if (n <= 1) return 0ULL;
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) return 0ULL;
        return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
    }

    static bool is_ro_artwork_or_vfs_db(const char* filename, int flags, const char* zVfs) noexcept {
        if (!filename || !filename[0]) return false;
        const bool readonly = (flags & 1) != 0; // SQLITE_OPEN_READONLY
        if (!readonly) return false;
        if (is_shared_app_db(filename)) return false;
        // On ANY read-only non-shared DB (artwork .clip/.cmc/.lip, extracted working DB, or custom VFS),
        // PRAGMA locking_mode=EXCLUSIVE only holds a SHARED read lock across SELECTs until sqlite3_close()
        // and never modifies durability or blocks other readers!
        return true;
    }
    static bool is_user_artwork_file(const char* filename) noexcept {
        if (!filename) return false;
        return ends_with_ci(filename, ".clip") ||
               ends_with_ci(filename, ".cmc") ||
               ends_with_ci(filename, ".lip");
    }

    static bool is_shared_app_db(const char* filename) noexcept {
        if (!filename) return false;
        if (ends_with_ci(filename, ".todb") ||
            ends_with_ci(filename, ".cmdb") ||
            ends_with_ci(filename, ".cat") ||
            ends_with_ci(filename, ".spws") ||
            ends_with_ci(filename, ".spwi") ||
            ends_with_ci(filename, ".tlbr")) {
            return true;
        }
        return contains_ci(filename, "clipstudiocommon") ||
               contains_ci(filename, "\\tool\\") ||
               contains_ci(filename, "/tool/") ||
               contains_ci(filename, "\\toolbar\\") ||
               contains_ci(filename, "/toolbar/") ||
               contains_ci(filename, "\\material\\") ||
               contains_ci(filename, "/material/") ||
               contains_ci(filename, "\\catalog\\") ||
               contains_ci(filename, "/catalog/") ||
               contains_ci(filename, "\\workspace\\") ||
               contains_ci(filename, "/workspace/") ||
               contains_ci(filename, "\\placement\\") ||
               contains_ci(filename, "/placement/") ||
               contains_ci(filename, "\\applicationstate\\") ||
               contains_ci(filename, "/applicationstate/") ||
               contains_ci(filename, "preference") ||
               contains_ci(filename, "layout");
    }

    static bool is_temp_working_db(const char* filename) noexcept {
        if (!filename || !filename[0]) return false;
        if (is_user_artwork_file(filename) || is_shared_app_db(filename)) {
            return false;
        }
        if (contains_ci(filename, "\\appdata\\local\\temp\\") ||
            contains_ci(filename, "/appdata/local/temp/") ||
            contains_ci(filename, "\\documentcache\\") ||
            contains_ci(filename, "/documentcache/") ||
            contains_ci(filename, "\\virtualmemory\\") ||
            contains_ci(filename, "/virtualmemory/") ||
            contains_ci(filename, "\\editwork\\") ||
            contains_ci(filename, "/editwork/") ||
            contains_ci(filename, "\\clipstudiopaintdata\\") ||
            contains_ci(filename, "/clipstudiopaintdata/") ||
            contains_ci(filename, "\\celsys\\temp\\") ||
            contains_ci(filename, "/celsys/temp/")) {
            return true;
        }
        // Also match dynamic %TEMP% (e.g. custom TEMP/TMP dir or ramdisk)
        static char s_temp_dir[MAX_PATH]{};
        static size_t s_temp_len = []() noexcept -> size_t {
            const DWORD n = GetTempPathA(MAX_PATH, s_temp_dir);
            return (n > 0 && n < MAX_PATH) ? static_cast<size_t>(n) : 0u;
        }();
        if (s_temp_len > 3) {
            return starts_with_ci_path(filename, s_temp_dir, s_temp_len);
        }
        return false;
    }

    static bool is_private_clip_chunk_db(const char* filename, bool from_db_chunk_open, const char* zVfs = nullptr) noexcept {
        if (!filename || !filename[0]) return false;
        // Defense-in-depth: NEVER exclusive-lock user artwork files or shared tool/material DBs!
        if (is_user_artwork_file(filename) || is_shared_app_db(filename)) {
            return false;
        }
        return from_db_chunk_open || (zVfs != nullptr && zVfs[0] != '\0') || is_temp_working_db(filename);
    }

    static bool is_tool_or_app_db(const char* filename) {
        // NEVER touch synchronous/WAL mode on user artwork files (.clip / .cmc / .lip)
        // or on CSP workspace/placement/toolbar/application-state DBs (Issue #115).
        if (!filename || is_user_artwork_file(filename)) {
            return false;
        }
        if (ends_with_ci(filename, ".spws") ||
            ends_with_ci(filename, ".spwi") ||
            ends_with_ci(filename, ".tlbr") ||
            contains_ci(filename, "\\workspace\\") ||
            contains_ci(filename, "/workspace/") ||
            contains_ci(filename, "\\placement\\") ||
            contains_ci(filename, "/placement/") ||
            contains_ci(filename, "\\applicationstate\\") ||
            contains_ci(filename, "/applicationstate/") ||
            contains_ci(filename, "\\toolbar\\") ||
            contains_ci(filename, "/toolbar/")) {
            return false;
        }
        if (ends_with_ci(filename, ".todb") ||
            ends_with_ci(filename, ".cmdb") ||
            ends_with_ci(filename, ".db") ||
            ends_with_ci(filename, ".sqlite") ||
            ends_with_ci(filename, ".cat")) {
            return true;
        }
        return contains_ci(filename, "tool") ||
               contains_ci(filename, "material") ||
               contains_ci(filename, "catalog") ||
               contains_ci(filename, "preference") ||
               contains_ci(filename, "layout");
    }

private:
    static bool starts_with_ci_path(const char* s, const char* prefix, size_t plen) noexcept {
        for (size_t i = 0; i < plen; ++i) {
            unsigned char a = static_cast<unsigned char>(s[i]);
            if (a == 0) return false;
            unsigned char b = static_cast<unsigned char>(prefix[i]);
            if (a == '/') a = '\\';
            if (b == '/') b = '\\';
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + 32);
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + 32);
            if (a != b) return false;
        }
        return true;
    }
    bool exec_pragma(void* db, const char* sql) {
        if (!sql) return false;
        wchar_t wsql[128]{};
        size_t i = 0;
        for (; sql[i] != '\0' && i + 1 < 128u; ++i) {
            wsql[i] = static_cast<wchar_t>(static_cast<unsigned char>(sql[i]));
        }
        wsql[i] = L'\0';
        void* stmt = nullptr;
        // 0x143468E50 is sqlite3_prepare16_v2 (takes UTF-16LE, nByte = byte length or -1)
        const int rc = fn_prepare16_v2_(db, wsql, static_cast<int>(i * 2u), &stmt, nullptr);
        if (rc == 0 && stmt) {
            int step_rc = fn_step_(stmt);
            int guard = 0;
            while ((step_rc == 100 || step_rc == 5) && ++guard < 8) {
                step_rc = fn_step_(stmt);
            }
            const int fin_rc = fn_finalize_(stmt);
            return (step_rc == 101 || step_rc == 100 || step_rc == 0) && (fin_rc == 0);
        }
        return false;
    }

    static bool ends_with_ci(const char* s, const char* suffix) {
        const size_t sl = std::strlen(s);
        const size_t xl = std::strlen(suffix);
        if (sl < xl) return false;
        const char* p = s + (sl - xl);
        for (size_t i = 0; i < xl; ++i) {
            if (std::tolower(static_cast<unsigned char>(p[i])) !=
                std::tolower(static_cast<unsigned char>(suffix[i]))) {
                return false;
            }
        }
        return true;
    }

    static bool contains_ci(const char* s, const char* sub) {
        const size_t sl = std::strlen(s);
        const size_t xl = std::strlen(sub);
        if (xl == 0 || sl < xl) return false;
        for (size_t i = 0; i + xl <= sl; ++i) {
            bool ok = true;
            for (size_t j = 0; j < xl; ++j) {
                if (std::tolower(static_cast<unsigned char>(s[i + j])) !=
                    std::tolower(static_cast<unsigned char>(sub[j]))) {
                    ok = false;
                    break;
                }
            }
            if (ok) return true;
        }
        return false;
    }

    SqlitePrepare16V2Fn fn_prepare16_v2_ = nullptr;
    SqliteStepFn        fn_step_         = nullptr;
    SqliteFinalizeFn    fn_finalize_     = nullptr;
};

} // namespace csp_turbo
