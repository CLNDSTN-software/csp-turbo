#pragma once

#include "config_and_stats.hpp"
#include "ui_turbo_engines.hpp"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <new>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// ENGINE 21a: GetSlateDeviceUseScaling (0x140A22F60) Zero-Arg Pref Cache
//
// Live 30s flight-recorder captures of Copy/Paste and Undo revealed that
// 0x1411A4DB0 (timeline/layer row layout) calls 0x140A22F60() on EVERY row of
// EVERY track, and 0x140A22F60() allocates a brand-new temporary PrefDB object
// for "Config.sqlite", queries table "Interface" key "SlateDeviceUseScaling",
// runs `SELECT * FROM 'Interface'` on SQLite, allocates/frees dozens of heap
// blocks, and discards the PrefDB (~65-75% of the entire 25s freeze!).
//
// Caches the int32_t return value with a configurable TTL (default 1000 ms)
// and invalidates IMMEDIATELY whenever PrefDB write/drop (0x141BDCF20 or
// 0x141BDD4D0) executes.
// ============================================================================
using GetSlateScalingFn = int32_t(__fastcall*)();
using PrefDbDropOrWriteFn = void(__fastcall*)(void* pref_db, void* table_name);
using PrefDbWrite2Fn      = void(__fastcall*)(void* pref_db, void* table_obj, void* table_name, int32_t mark_dirty);

class PrefSlateScalingCache {
public:
    void invalidate() noexcept {
        gen_.fetch_add(1, std::memory_order_release);
    }

    int32_t get_or_call(
        GetSlateScalingFn orig,
        uint32_t          ttl_ms,
        TurboStats&       stats,
        bool              track
    ) noexcept {
        const uint64_t now_ms = GetTickCount64();
        const uint64_t g      = gen_.load(std::memory_order_acquire);

        thread_local uint64_t tl_gen      = 0;
        thread_local uint64_t tl_stamp_ms = 0;
        thread_local int32_t  tl_val      = 0;
        thread_local bool     tl_valid    = false;

        if (tl_valid && tl_gen == g && (now_ms - tl_stamp_ms) < static_cast<uint64_t>(ttl_ms)) {
            if (track) stats.pref_slate_hits.fetch_add(1, std::memory_order_relaxed);
            return tl_val;
        }

        const int32_t val = orig();
        // Only cache if no invalidation occurred concurrently during orig()
        if (gen_.load(std::memory_order_acquire) == g) {
            tl_val      = val;
            tl_gen      = g;
            tl_stamp_ms = GetTickCount64();
            tl_valid    = true;
        }
        if (track) stats.pref_slate_misses.fetch_add(1, std::memory_order_relaxed);
        return val;
    }

private:
    std::atomic<uint64_t> gen_{1};
};

// ============================================================================
// ENGINE 21b: SQLiteConn::EnsureTableColumnsCached Bug Fix (0x143418CD0)
//
// Celsys bug in 0x143418CD0(conn, table_name, col_name):
// When col_name == nullptr (called by 0x1433ECAC0 for ALL 1,488 callers of
// PreferenceDB::GetValue 0x141BDD160!), 0x143418CD0 unconditionally runs
// `SELECT * FROM 'table_name'` via conn->vtable[0xE0] (0x14341E330) FIRST,
// and THEN linearly scans `[conn + 0x08..0x10]` (std::vector of 32-byte
// {shared_ptr<PWString> table, shared_ptr<PWString> col}) comparing UTF-16
// strings, only to find every column was ALREADY cached!
//
// Safe live-proof O(1) skip:
//   - Only applies when col_name == nullptr.
//   - On miss, calls original 0x143418CD0, then locates an entry index `idx`
//     in `[conn + 0x08..0x10]` whose live `table_str` matches `table_name`.
//   - On hit, checks:
//       1) `ddl_gen` unchanged (bumped on col_name != nullptr, PrefDB writes,
//          or any DDL),
//       2) `idx < count` in the live `[conn + 0x08..0x10]` vector,
//       3) `entry[idx].table_str` STILL has identical UTF-16 length + chars.
//     If all 3 hold, it is 100% proven this live `conn` already has `table_name`
//     populated (immune to ABA/reused pointers/cleared vectors!).
// ============================================================================
using EnsureTableColsFn = void(__fastcall*)(void* conn, void* table_name, void* col_name);

class SQLiteSchemaCacheFastSkip {
public:
    using Int1Fn  = int32_t(__fastcall*)(void*);
    using WStr1Fn = const wchar_t*(__fastcall*)(void*);

    void init(uint8_t* /*exe_base*/) noexcept {
        // Zero-RVA inline PWString getters (verified identical across CSP 5.1.5.0 & 5.2.1.0):
        //   +0x08: heap wchar_t* (nullptr when SSO active)
        //   +0x18: int32_t length
        //   +0x20: inline SSO wchar_t[8] buffer
        fn_str_len_  = +[](void* s) -> int32_t {
            if (!s) return 0;
            return *reinterpret_cast<const int32_t*>(reinterpret_cast<const uint8_t*>(s) + 0x18);
        };
        fn_str_data_ = +[](void* s) -> const wchar_t* {
            if (!s) return L"";
            const auto* p = reinterpret_cast<const uint8_t*>(s);
            const auto* heap = *reinterpret_cast<const wchar_t* const*>(p + 0x08);
            return heap ? heap : reinterpret_cast<const wchar_t*>(p + 0x20);
        };
    }

    void init_custom(Int1Fn len_fn, WStr1Fn data_fn) noexcept {
        fn_str_len_  = len_fn;
        fn_str_data_ = data_fn;
    }

    void invalidate() noexcept {
        ddl_gen_.fetch_add(1, std::memory_order_release);
    }

    void run(
        EnsureTableColsFn orig,
        void*             conn,
        void*             table_name,
        void*             col_name,
        TurboStats&       stats,
        bool              track
    ) noexcept {
        if (!conn || !table_name || !fn_str_len_ || !fn_str_data_) {
            orig(conn, table_name, col_name);
            return;
        }
        // Single-column add (e.g. ALTER TABLE ADD COLUMN) -> bump gen & run stock!
        if (col_name != nullptr) {
            ddl_gen_.fetch_add(1, std::memory_order_release);
            orig(conn, table_name, col_name);
            return;
        }

        const int32_t tlen = fn_str_len_(table_name);
        const wchar_t* tdata = (tlen > 0 && tlen <= 128) ? fn_str_data_(table_name) : nullptr;
        if (!tdata) {
            orig(conn, table_name, col_name);
            return;
        }

        const uint64_t thash = hash_wstr(tdata, tlen);
        const uint64_t gen   = ddl_gen_.load(std::memory_order_acquire);

        // Read live vector [conn + 0x08 .. conn + 0x10] of 32-byte entries:
        //   entry + 0x00: PWString* table_ptr
        //   entry + 0x08: sp_ctrl*  table_ctrl
        //   entry + 0x10: PWString* col_ptr
        //   entry + 0x18: sp_ctrl*  col_ctrl
        const auto* cbytes = reinterpret_cast<const uint8_t*>(conn);
        const uint8_t* vec_beg = *reinterpret_cast<const uint8_t* const*>(cbytes + 0x08);
        const uint8_t* vec_end = *reinterpret_cast<const uint8_t* const*>(cbytes + 0x10);
        const size_t count = (vec_beg && vec_end > vec_beg)
            ? static_cast<size_t>(vec_end - vec_beg) / 32u
            : 0u;

        struct Slot {
            void*    conn      = nullptr;
            uint64_t hash      = 0;
            uint64_t gen       = 0;
            size_t   entry_idx = 0;
            int32_t  len       = 0;
        };
        static constexpr size_t kSlots = 64;
        static thread_local std::unique_ptr<Slot[]> slots_ptr;
        if (!slots_ptr) {
            slots_ptr.reset(new (std::nothrow) Slot[kSlots]{});
            if (!slots_ptr) {
                orig(conn, table_name, col_name);
                return;
            }
        }
        Slot* const slots = slots_ptr.get();
        thread_local size_t next_evict = 0;

        if (count > 0) {
            for (size_t i = 0; i < kSlots; ++i) {
                const Slot& s = slots[i];
                if (s.conn == conn && s.hash == thash && s.len == tlen && s.gen == gen && s.entry_idx < count) {
                    void* live_tbl_str = *reinterpret_cast<void* const*>(vec_beg + s.entry_idx * 32u);
                    if (live_tbl_str && pwstr_equals_raw(live_tbl_str, tdata, tlen)) {
                        if (track) stats.schema_cache_hits.fetch_add(1, std::memory_order_relaxed);
                        return; // 100% proven already populated in this live SQLiteConn!
                    }
                }
            }
        }

        // Miss -> run stock 0x143418CD0, then record proof index in live vector
        orig(conn, table_name, col_name);
        if (track) stats.schema_cache_misses.fetch_add(1, std::memory_order_relaxed);

        const uint8_t* post_beg = *reinterpret_cast<const uint8_t* const*>(cbytes + 0x08);
        const uint8_t* post_end = *reinterpret_cast<const uint8_t* const*>(cbytes + 0x10);
        const size_t post_count = (post_beg && post_end > post_beg)
            ? static_cast<size_t>(post_end - post_beg) / 32u
            : 0u;
        if (post_count == 0) return;

        // Find any entry whose table string matches tdata (scan backward first: newly added tables are at the end!)
        size_t found_idx = static_cast<size_t>(-1);
        for (size_t i = post_count; i-- > 0;) {
            void* live_tbl_str = *reinterpret_cast<void* const*>(post_beg + i * 32u);
            if (live_tbl_str && pwstr_equals_raw(live_tbl_str, tdata, tlen)) {
                found_idx = i;
                break;
            }
        }
        if (found_idx == static_cast<size_t>(-1)) return;

        // Update existing slot or insert into ring
        for (size_t i = 0; i < kSlots; ++i) {
            if (slots[i].conn == conn && slots[i].hash == thash && slots[i].len == tlen) {
                slots[i].gen       = ddl_gen_.load(std::memory_order_acquire);
                slots[i].entry_idx = found_idx;
                return;
            }
        }
        Slot& dst = slots[next_evict & (kSlots - 1u)];
        ++next_evict;
        dst.conn      = conn;
        dst.hash      = thash;
        dst.gen       = ddl_gen_.load(std::memory_order_acquire);
        dst.entry_idx = found_idx;
        dst.len       = tlen;
    }

private:
    static uint64_t hash_wstr(const wchar_t* s, int32_t len) noexcept {
        uint64_t h = 14695981039346656037ULL;
        const auto* p = reinterpret_cast<const uint8_t*>(s);
        const size_t n = static_cast<size_t>(len) * sizeof(wchar_t);
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    }

    bool pwstr_equals_raw(void* pw_str, const wchar_t* raw, int32_t len) const noexcept {
        if (fn_str_len_(pw_str) != len) return false;
        const wchar_t* p = fn_str_data_(pw_str);
        return p && (std::memcmp(p, raw, static_cast<size_t>(len) * sizeof(wchar_t)) == 0);
    }

    std::atomic<uint64_t> ddl_gen_{1};
    Int1Fn  fn_str_len_  = nullptr;
    WStr1Fn fn_str_data_ = nullptr;
};

// ============================================================================
// ENGINE 22: Lock-Free boost::call_once Symbol ID Fast Path
// (0x1419E58F0 Get, 0x1419E5870 Eq, 0x1419E58B0 Neq)
//
// Stock CSP runs boost::call_once (0x1419E5630) + stack cookie + DLL import
// call to boost_thread.dll!~handle_manager() on EVERY single event ID check
// (called 15-30 times per event dispatch across all Boost.Signals2 slots!).
//
// Layout verified in 0x1419E5630 / 0x1419E58F0:
//   [sym + 0x18] = uint32_t boost::once_flag (0xC15730E2u == initialized,
//                  published via `xchg` AFTER init completes!)
//   [sym + 0x20] = uint32_t immutable symbol ID!
// ============================================================================
static constexpr uint32_t kBoostOnceInitialized = 0xC15730E2u;

using SymIdGetFn = uint32_t(__fastcall*)(void* sym_obj);
using SymIdCmpFn = uint8_t(__fastcall*)(void* sym_obj, uint32_t id);

inline uint32_t fast_sym_id_get(void* sym_obj, SymIdGetFn orig) noexcept {
    if (sym_obj) {
        const auto* base = reinterpret_cast<const uint8_t*>(sym_obj);
        const uint32_t flag = reinterpret_cast<const std::atomic<uint32_t>*>(base + 0x18)
                                  ->load(std::memory_order_acquire);
        if (flag == kBoostOnceInitialized) {
            return *reinterpret_cast<const uint32_t*>(base + 0x20);
        }
    }
    return orig(sym_obj);
}

inline uint8_t fast_sym_id_eq(void* sym_obj, uint32_t id, SymIdCmpFn orig) noexcept {
    if (sym_obj) {
        const auto* base = reinterpret_cast<const uint8_t*>(sym_obj);
        const uint32_t flag = reinterpret_cast<const std::atomic<uint32_t>*>(base + 0x18)
                                  ->load(std::memory_order_acquire);
        if (flag == kBoostOnceInitialized) {
            return (*reinterpret_cast<const uint32_t*>(base + 0x20) == id) ? 1u : 0u;
        }
    }
    return orig(sym_obj, id);
}

inline uint8_t fast_sym_id_neq(void* sym_obj, uint32_t id, SymIdCmpFn orig) noexcept {
    if (sym_obj) {
        const auto* base = reinterpret_cast<const uint8_t*>(sym_obj);
        const uint32_t flag = reinterpret_cast<const std::atomic<uint32_t>*>(base + 0x18)
                                  ->load(std::memory_order_acquire);
        if (flag == kBoostOnceInitialized) {
            return (*reinterpret_cast<const uint32_t*>(base + 0x20) != id) ? 1u : 0u;
        }
    }
    return orig(sym_obj, id);
}

// ============================================================================
// ENGINE 23 v2: O(1) Hash-Indexed + Zero-Atomic FindLayerItem (0x143723840)
//
// Stock 0x143723840(self, out_sp, target_sp_byval) linearly scans [self+0x50..0x58]
// taking 6 atomic LOCK XADD / LOCK CMPXCHG ops per item. On large documents during
// Copy/Paste & Undo, CSP calls this 1.44M+ times scanning 113M+ items (O(N^2)!).
//
// v2 keeps a tiny thread-local open-addressed pointer hash table for vectors with
// count >= 16, validated on every probe via (self, beg, end, spot-checks) PLUS
// live 4-instruction verification of beg[idx] (p1 == target_ptr && p2 == nullptr).
// If any item mutated in place, it transparently falls back to the linear scan!
// ============================================================================
using FindLayerItemFn = BoostSharedPtr*(__fastcall*)(void* self, BoostSharedPtr* out_sp, BoostSharedPtr* target_sp);

inline bool find_layer_item_matches_slot(const void* item, const void* target_ptr) noexcept {
    if (!item) return false;
    const auto* ib = reinterpret_cast<const uint8_t*>(item);
    const auto* rep1 = *reinterpret_cast<const uint8_t* const*>(ib + 0x110);
    const void* p1 = (rep1 && *reinterpret_cast<const int32_t*>(rep1 + 8) > 0)
        ? *reinterpret_cast<void* const*>(ib + 0x108)
        : nullptr;
    if (p1 != target_ptr) return false;
    const auto* rep2 = *reinterpret_cast<const uint8_t* const*>(ib + 0x120);
    const void* p2 = (rep2 && *reinterpret_cast<const int32_t*>(rep2 + 8) > 0)
        ? *reinterpret_cast<void* const*>(ib + 0x118)
        : nullptr;
    return p2 == nullptr;
}

struct FindLayerItemSlot {
    const void* key;
    int32_t     idx;
    uint32_t    gen;
};

struct FindLayerItemIndex {
    static constexpr size_t kCap = 16384u; // power of 2 (>= 2x max 8192!)
    const void*           self_ptr = nullptr;
    const BoostSharedPtr* beg_ptr  = nullptr;
    const BoostSharedPtr* end_ptr  = nullptr;
    const void*           s0       = nullptr;
    const void*           sm       = nullptr;
    const void*           sl       = nullptr;
    uint32_t              gen      = 0;
    FindLayerItemSlot     slots[kCap]{};
};

inline BoostSharedPtr* fast_find_layer_item(
    void*           self,
    BoostSharedPtr* out_sp,
    BoostSharedPtr* target_sp,
    TurboStats&     stats,
    bool            track
) noexcept {
    if (!out_sp) {
        if (target_sp && target_sp->ctrl) {
            RTDynamicCastVtableCache::sp_release(target_sp->ctrl);
        }
        return nullptr;
    }
    out_sp->ptr  = nullptr;
    out_sp->ctrl = nullptr;

    if (self && target_sp) {
        const void* target_ptr = target_sp->ptr;
        const auto* sbytes = reinterpret_cast<const uint8_t*>(self);
        const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(sbytes + 0x50);
        const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(sbytes + 0x58);
        uint64_t scanned = 0;
        if (beg && end > beg) {
            const ptrdiff_t count = end - beg;
            ptrdiff_t found_idx = -1;

            // O(1) thread-local index for non-trivial layer lists (count >= 16 && count <= 8192)
            if (target_ptr != nullptr && count >= 16 && count <= 8192) {
                static thread_local FindLayerItemIndex* t_idx = nullptr;
                if (!t_idx) {
                    t_idx = new (std::nothrow) FindLayerItemIndex();
                }
                if (t_idx) {
                    const void* cur_s0 = beg[0].ptr;
                    const void* cur_sm = beg[count >> 1].ptr;
                    const void* cur_sl = beg[count - 1].ptr;
                    const bool valid = (t_idx->self_ptr == self &&
                                        t_idx->beg_ptr  == beg  &&
                                        t_idx->end_ptr  == end  &&
                                        t_idx->s0       == cur_s0 &&
                                        t_idx->sm       == cur_sm &&
                                        t_idx->sl       == cur_sl &&
                                        t_idx->gen      != 0u);
                    if (!valid) {
                        uint32_t g = ++t_idx->gen;
                        if (g == 0u) {
                            std::memset(t_idx->slots, 0, sizeof(t_idx->slots));
                            g = ++t_idx->gen;
                        }
                        t_idx->self_ptr = self;
                        t_idx->beg_ptr  = beg;
                        t_idx->end_ptr  = end;
                        t_idx->s0       = cur_s0;
                        t_idx->sm       = cur_sm;
                        t_idx->sl       = cur_sl;
                        for (ptrdiff_t i = 0; i < count; ++i) {
                            ++scanned;
                            const void* item = beg[i].ptr;
                            if (!item) continue;
                            const auto* ib = reinterpret_cast<const uint8_t*>(item);
                            const auto* rep2 = *reinterpret_cast<const uint8_t* const*>(ib + 0x120);
                            if (rep2 && *reinterpret_cast<const int32_t*>(rep2 + 8) > 0 &&
                                *reinterpret_cast<void* const*>(ib + 0x118) != nullptr) {
                                continue;
                            }
                            const auto* rep1 = *reinterpret_cast<const uint8_t* const*>(ib + 0x110);
                            const void* p1 = (rep1 && *reinterpret_cast<const int32_t*>(rep1 + 8) > 0)
                                ? *reinterpret_cast<void* const*>(ib + 0x108)
                                : nullptr;
                            if (!p1) continue;
                            uint64_t h = (reinterpret_cast<uintptr_t>(p1) >> 4) * 0x9E3779B97F4A7C15ULL;
                            size_t pos = static_cast<size_t>(h >> 50) & (FindLayerItemIndex::kCap - 1u);
                            while (t_idx->slots[pos].gen == g) {
                                if (t_idx->slots[pos].key == p1) goto next_build_item; // keep first match!
                                pos = (pos + 1u) & (FindLayerItemIndex::kCap - 1u);
                            }
                            t_idx->slots[pos].key = p1;
                            t_idx->slots[pos].idx = static_cast<int32_t>(i);
                            t_idx->slots[pos].gen = g;
                        next_build_item:;
                        }
                    }

                    // O(1) probe + live verification
                    const uint32_t g = t_idx->gen;
                    uint64_t h = (reinterpret_cast<uintptr_t>(target_ptr) >> 4) * 0x9E3779B97F4A7C15ULL;
                    size_t pos = static_cast<size_t>(h >> 50) & (FindLayerItemIndex::kCap - 1u);
                    bool index_conclusive = true;
                    while (t_idx->slots[pos].gen == g) {
                        ++scanned;
                        if (t_idx->slots[pos].key == target_ptr) {
                            const int32_t cand = t_idx->slots[pos].idx;
                            if (cand >= 0 && cand < count && find_layer_item_matches_slot(beg[cand].ptr, target_ptr)) {
                                found_idx = cand;
                            } else {
                                // Item mutated in-place -> invalidate index and fall back to exact linear scan!
                                t_idx->self_ptr = nullptr;
                                index_conclusive = false;
                            }
                            break;
                        }
                        pos = (pos + 1u) & (FindLayerItemIndex::kCap - 1u);
                    }
                    if (index_conclusive) {
                        goto finish_find_layer_item;
                    }
                }
            }

            // Linear scan fallback (small lists < 16 items, target_ptr == nullptr, or mutated item)
            for (ptrdiff_t i = 0; i < count; ++i) {
                ++scanned;
                if (find_layer_item_matches_slot(beg[i].ptr, target_ptr)) {
                    found_idx = i;
                    break;
                }
            }

        finish_find_layer_item:
            if (found_idx >= 0) {
                out_sp->ptr  = beg[found_idx].ptr;
                out_sp->ctrl = beg[found_idx].ctrl;
                if (out_sp->ctrl) {
                    InterlockedIncrement(reinterpret_cast<volatile LONG*>(out_sp->ctrl + 8));
                }
            }
        }
        if (track) {
            stats.find_layer_item_calls.fetch_add(1, std::memory_order_relaxed);
            stats.find_layer_item_scanned.fetch_add(scanned, std::memory_order_relaxed);
        }
    }

    // Callee-owned by-value shared_ptr release (exact match to 0x143723A2D..0x143723A66)
    if (target_sp && target_sp->ctrl) {
        RTDynamicCastVtableCache::sp_release(target_sp->ctrl);
    }
    return out_sp;
}

} // namespace csp_turbo
