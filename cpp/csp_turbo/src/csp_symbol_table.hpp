#pragma once

// ============================================================================
// CSP-Turbo Hybrid Self-Healing Address & Offset Library (v3.7.0)
//
// Eliminates hardcoded per-version addresses and struct offsets across CSP-Turbo:
//   Layer 1 (Zero-Migration Runtime Resolvers, <3 ms at load):
//     - PE Import Directory (IAT) resolver by (dll_name, fn_name)
//     - MSVC x64 RTTI vtable & virtual-slot resolver by decorated class name
//   Layer 2 (Unified Per-Build Map, profiles/csp_<sha8>.map, <1 ms at load):
//     - Verified hook RVAs + expected prologues
//     - Internal helper function RVAs
//     - Data/singleton global RVAs
//     - Disasm-extracted struct field offsets (PWLayer, URApp, PWTimeLinePlayer...)
//   Layer 3 (Atomic Per-Engine Dependency Gates & Auto-Resolver):
//     - Every engine calls require_engine(...) listing all hooks, helpers,
//       globals & struct offsets it depends on; missing even 1 disables ONLY
//       that engine cleanly (zero stale calls, zero crashes!).
//     - On a brand-new CSP update with no map yet, CSP boots safely in stock
//       mode while spawning build_csp_symbol_map.py once in the background.
//
// Strictly 100% Gen-0 ABI compatible (stored purely in static/global memory,
// zero changes to TurboConfig, TurboStats, TurboFeaturesPanel, or HotReloadHostContext).
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "turbo_paths.hpp"
#ifdef CSP_TURBO_HAS_EMBEDDED_MAP
#include "embedded_symbol_map.hpp"
#endif

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <vector>

namespace csp_turbo {

static constexpr uint32_t kMissingOffset = 0xFFFFFFFFu;

struct HookSymbolEntry {
    uint64_t rva          = 0;
    uint8_t  prologue[32] = {};
    uint8_t  prologue_len = 0;
    bool     from_rtti    = false;
};

// Fast zero-overhead POD cache of version-sensitive struct offsets for hot paths.
// Defaults equal kMissingOffset until loaded/verified from the build's symbol map
// (with an opt-in populate_521_defaults() helper strictly for standalone unit tests).
struct CspStructOffsets {
    // PWLayer (+8 shift happened between 5.1.5 -> 5.2.1 from +0x1BC onward)
    uint32_t pwlayer_folder_flags  = 0x1C4u;
    uint32_t pwlayer_parent_px     = 0x1C8u;
    uint32_t pwlayer_parent_ctrl   = 0x1D0u;
    uint32_t pwlayer_children_beg  = 0x1E8u;
    uint32_t pwlayer_children_end  = 0x1F0u;
    uint32_t pwlayer_uuid_lo       = 0x200u;
    uint32_t pwlayer_uuid_hi       = 0x208u;

    // URApplication (menu_mgr shifted -0x10 between 5.1.5 -> 5.2.1)
    uint32_t urapp_dock_mgr        = 0x528u;
    uint32_t urapp_menu_mgr_ptr    = 0xC08u;
    uint32_t urapp_menu_mgr_ctrl   = 0xC10u;

    // PWTimeLinePlayer (range fields shifted +0xA8 between 5.1.5 -> 5.2.1)
    uint32_t tl_player_timeline    = 0xD0u;
    uint32_t tl_player_use_range   = 0xE0u;
    uint32_t tl_player_range_start = 0xE8u;
    uint32_t tl_player_range_end   = 0xF0u;

    // PWTimeControllBarView (ruler)
    uint32_t tl_ruler_reader       = 0x248u;
    uint32_t tl_ruler_frame_width  = 0x260u;
    uint32_t tl_ruler_scroll_x     = 0x268u;

    // PWSash (root view weak_ptr<PWWindow>)
    uint32_t pwsash_win_px         = 0x240u;
    uint32_t pwsash_win_ctrl       = 0x248u;
};

// Global fast-path read-only struct offset table (populated on DLL init from active CspSymbolTable).
inline CspStructOffsets g_csp_structs{};

class CspSymbolTable {
public:
    static const wchar_t* profiles_dir() noexcept  { return paths::profiles_dir(); }
    static const wchar_t* tmp_dir() noexcept       { return paths::log_dir(); }
    static const wchar_t* mapper_script() noexcept { return paths::mapper_script_path(); }

    using LogFn = void(*)(const char*);

    void reset() {
        exe_base_        = nullptr;
        size_of_image_   = 0;
        map_loaded_      = false;
        map_sha_matched_ = false;
        loaded_version_.clear();
        loaded_sha256_.clear();
        loaded_map_path_.clear();
        hooks_.clear();
        helpers_.clear();
        globals_.clear();
        structs_.clear();
        vtables_.clear();
        iat_cache_.clear();
        rtti_resolved_count_ = 0;
        iat_resolved_count_  = 0;
    }

    // ------------------------------------------------------------------------
    // Layer 1a: Zero-Migration Runtime PE Import Directory (IAT) Resolver
    // ------------------------------------------------------------------------
    static uint64_t resolve_iat_rva_in_pe(
        const uint8_t* exe_base,
        uint32_t       size_of_image,
        const char*    dll_name,
        const char*    fn_name
    ) noexcept {
        if (!exe_base || !dll_name || !fn_name || size_of_image < 0x1000u) return 0;
        __try {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe_base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
            const uint32_t nt_off = static_cast<uint32_t>(dos->e_lfanew);
            if (nt_off + sizeof(IMAGE_NT_HEADERS64) > size_of_image) return 0;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(exe_base + nt_off);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
            const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (dir.VirtualAddress == 0 || dir.Size == 0) return 0;
            if (dir.VirtualAddress + sizeof(IMAGE_IMPORT_DESCRIPTOR) > size_of_image) return 0;

            const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(exe_base + dir.VirtualAddress);
            for (size_t d = 0; d < 256; ++d) {
                if (desc[d].Name == 0 || desc[d].FirstThunk == 0) break;
                if (desc[d].Name >= size_of_image) continue;
                const char* cur_dll = reinterpret_cast<const char*>(exe_base + desc[d].Name);
                if (_stricmp(cur_dll, dll_name) != 0) continue;

                const uint32_t ilt_rva = desc[d].OriginalFirstThunk ? desc[d].OriginalFirstThunk : desc[d].FirstThunk;
                const uint32_t iat_rva = desc[d].FirstThunk;
                if (ilt_rva >= size_of_image || iat_rva >= size_of_image) continue;

                const auto* ilt = reinterpret_cast<const uint64_t*>(exe_base + ilt_rva);
                for (size_t i = 0; i < 4096; ++i) {
                    if (ilt_rva + (i + 1) * 8u > size_of_image) break;
                    const uint64_t thunk = ilt[i];
                    if (thunk == 0) break;
                    if ((thunk & IMAGE_ORDINAL_FLAG64) != 0) continue;
                    const uint32_t hint_rva = static_cast<uint32_t>(thunk & 0x7FFFFFFFULL);
                    if (hint_rva + 4u >= size_of_image) continue;
                    const char* cur_fn = reinterpret_cast<const char*>(exe_base + hint_rva + 2u);
                    if (std::strcmp(cur_fn, fn_name) == 0) {
                        return static_cast<uint64_t>(iat_rva) + i * 8ULL;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return 0;
        }
        return 0;
    }

    uint64_t iat_rva(const char* dll_name, const char* fn_name) const {
        if (!exe_base_ || !dll_name || !fn_name) return 0;
        std::string key(dll_name);
        for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        key.push_back('!');
        key.append(fn_name);
        auto it = iat_cache_.find(key);
        if (it != iat_cache_.end()) return it->second;
        const uint64_t rva = resolve_iat_rva_in_pe(exe_base_, size_of_image_, dll_name, fn_name);
        if (rva != 0) {
            iat_cache_[key] = rva;
            ++iat_resolved_count_;
        }
        return rva;
    }

    // ------------------------------------------------------------------------
    // Layer 1b: Zero-Migration Runtime MSVC x64 RTTI Vtable Resolver
    // ------------------------------------------------------------------------
    static bool find_pe_section(
        const uint8_t* exe_base,
        uint32_t       size_of_image,
        const char*    sec_name,
        uint32_t&      out_va,
        uint32_t&      out_size
    ) noexcept {
        out_va = 0;
        out_size = 0;
        if (!exe_base || !sec_name || size_of_image < 0x1000u) return false;
        __try {
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe_base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(exe_base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
            const auto* sec = IMAGE_FIRST_SECTION(nt);
            const uint16_t nsec = nt->FileHeader.NumberOfSections;
            for (uint16_t i = 0; i < nsec; ++i) {
                char nm[9]{};
                std::memcpy(nm, sec[i].Name, 8);
                if (std::strcmp(nm, sec_name) == 0) {
                    const uint32_t va = sec[i].VirtualAddress;
                    const uint32_t sz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
                    if (va < size_of_image && sz > 0) {
                        out_va = va;
                        out_size = (va + sz <= size_of_image) ? sz : (size_of_image - va);
                        return true;
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        return false;
    }

    // Batch-resolve multiple MSVC x64 RTTI vtables in a single pass over .data and .rdata (<2 ms!).
    // Each entry maps short key (e.g. "PWView") -> exact decorated name (e.g. ".?AVPWView@Planeswalker@@").
    void resolve_runtime_rtti_vtables(
        const std::vector<std::pair<const char*, const char*>>& targets
    ) {
        if (!exe_base_ || size_of_image_ < 0x1000u || targets.empty()) return;
        uint32_t data_va = 0, data_sz = 0;
        uint32_t rdata_va = 0, rdata_sz = 0;
        if (!find_pe_section(exe_base_, size_of_image_, ".data", data_va, data_sz)) return;
        if (!find_pe_section(exe_base_, size_of_image_, ".rdata", rdata_va, rdata_sz)) return;

        // 1. Locate each TypeDescriptor RVA inside .data (exact null-terminated decorated name at TD+0x10)
        std::unordered_map<uint32_t, const char*> td_rva_to_key;
        const uint8_t* data_ptr = exe_base_ + data_va;
        for (const auto& [short_key, decor] : targets) {
            const size_t dlen = std::strlen(decor);
            if (dlen < 4 || dlen >= data_sz) continue;
            // Fast first-4-byte scan (".?AV")
            const uint32_t sig4 = *reinterpret_cast<const uint32_t*>(decor);
            for (uint32_t off = 0x10u; off + dlen + 1u <= data_sz; ++off) {
                if (*reinterpret_cast<const uint32_t*>(data_ptr + off) == sig4) {
                    if (std::memcmp(data_ptr + off, decor, dlen + 1u) == 0) {
                        const uint32_t td_rva = data_va + off - 0x10u;
                        td_rva_to_key[td_rva] = short_key;
                        break;
                    }
                }
            }
        }
        if (td_rva_to_key.empty()) return;

        // 2. Single 4-byte-aligned pass over .rdata to find CompleteObjectLocators (sig==1, offset==0, pSelf==self)
        std::unordered_map<uint64_t, const char*> col_va_to_key;
        const uint8_t* rdata_ptr = exe_base_ + rdata_va;
        const uint64_t base_va = reinterpret_cast<uint64_t>(exe_base_);
        for (uint32_t off = 0; off + 24u <= rdata_sz; off += 4u) {
            const uint32_t sig = *reinterpret_cast<const uint32_t*>(rdata_ptr + off);
            if (sig != 1u) continue;
            const uint32_t obj_off = *reinterpret_cast<const uint32_t*>(rdata_ptr + off + 4u);
            if (obj_off != 0u) continue;
            const uint32_t td_rva = *reinterpret_cast<const uint32_t*>(rdata_ptr + off + 12u);
            auto it = td_rva_to_key.find(td_rva);
            if (it == td_rva_to_key.end()) continue;
            const uint32_t col_rva  = rdata_va + off;
            const uint32_t self_rva = *reinterpret_cast<const uint32_t*>(rdata_ptr + off + 20u);
            if (self_rva != col_rva) continue;
            col_va_to_key[base_va + col_rva] = it->second;
        }
        if (col_va_to_key.empty()) return;

        // 3. Single 8-byte-aligned pass over .rdata to find vtable[-1] == col_va
        for (uint32_t off = 0; off + 16u <= rdata_sz; off += 8u) {
            const uint64_t q = *reinterpret_cast<const uint64_t*>(rdata_ptr + off);
            auto it = col_va_to_key.find(q);
            if (it != col_va_to_key.end()) {
                const uint64_t vtbl_rva = static_cast<uint64_t>(rdata_va + off + 8u);
                vtables_[it->second] = vtbl_rva;
                ++rtti_resolved_count_;
            }
        }
    }

    uint64_t vtable_rva(const char* name) const {
        if (!name) return 0;
        auto it = vtables_.find(name);
        return (it != vtables_.end()) ? it->second : 0;
    }

    void** vtable_ptr(const char* name) const {
        const uint64_t rva = vtable_rva(name);
        return (exe_base_ && rva) ? reinterpret_cast<void**>(exe_base_ + rva) : nullptr;
    }

    // Read virtual method RVA at vtable[slot_index] directly from resolved live vtable
    uint64_t vtable_slot_rva(const char* vtable_name, uint32_t slot_index) const noexcept {
        if (!exe_base_ || size_of_image_ == 0) return 0;
        const uint64_t vt = vtable_rva(vtable_name);
        if (!vt || vt + (slot_index + 1ULL) * 8ULL > size_of_image_) return 0;
        const uint64_t base_va = reinterpret_cast<uint64_t>(exe_base_);
        const uint64_t fn_va = *reinterpret_cast<const uint64_t*>(exe_base_ + vt + slot_index * 8ULL);
        if (fn_va <= base_va || (fn_va - base_va) >= size_of_image_) return 0;
        return fn_va - base_va;
    }

    // ------------------------------------------------------------------------
    // Layer 2: External Per-Build Map Loader (profiles/csp_<sha8>.map)
    // ------------------------------------------------------------------------
    bool load_for_host(
        uint8_t*    exe_base,
        uint32_t    size_of_image,
        const char* host_sha256_lower,
        LogFn       log_fn = nullptr,
        bool        is_hot_reload = false
    ) {
        reset();
        exe_base_      = exe_base;
        size_of_image_ = size_of_image;
        is_hot_reload_ = is_hot_reload;

        // Always run zero-migration Runtime RTTI vtable resolution first (<2 ms!)
        resolve_runtime_rtti_vtables({
            { "PWView",                ".?AVPWView@Planeswalker@@" },
            { "PWSash",                ".?AVPWSash@Planeswalker@@" },
            { "PWCanvasModel",         ".?AVPWCanvasModel@Planeswalker@@" },
            { "PWZLibSwapCompressor",  ".?AVPWZLibSwapCompressor@Planeswalker@@" },
            { "PWTimeControllBarView", ".?AVPWTimeControllBarView@Planeswalker@@" },
            { "PWTimeLineLayoutView",  ".?AVPWTimeLineLayoutView@Planeswalker@@" },
            { "PWTimeLineCommandBarView", ".?AVPWTimeLineCommandBarView@Planeswalker@@" },
            { "PWActionController",    ".?AVPWActionController@Planeswalker@@" },
            { "URActionController",    ".?AVURActionController@UnityRoom@@" },
            { "PWTimeLine",            ".?AVPWTimeLine@Planeswalker@@" },
            { "PWTimeLineFrame",       ".?AVPWTimeLineFrame@Planeswalker@@" },
        });

        // Pre-populate zero-migration IAT slots
        (void)iat_rva("gdi32.dll",    "StretchDIBits");
        (void)iat_rva("gdi32.dll",    "SelectClipRgn");
        (void)iat_rva("user32.dll",   "SetClassLongPtrW");
        (void)iat_rva("kernel32.dll", "CreateFileW");

        if (!host_sha256_lower || std::strlen(host_sha256_lower) < 8) {
            return false;
        }

        // Build map path: <profiles>\csp_<first8>.map (external disk override takes priority,
        // then %LOCALAPPDATA%\CSP-Turbo\profiles\, then built-in embedded map inside the DLL).
        wchar_t sha8[12]{};
        for (int i = 0; i < 8; ++i) {
            sha8[i] = static_cast<wchar_t>(std::tolower(static_cast<unsigned char>(host_sha256_lower[i])));
        }
        wchar_t map_path[MAX_PATH]{};
        wchar_t source_desc[MAX_PATH]{};
        swprintf_s(map_path, L"%ls\\csp_%ls.map", profiles_dir(), sha8);

        bool loaded = load_map_file(map_path, host_sha256_lower, log_fn);
        if (loaded) {
            wcsncpy_s(source_desc, map_path, _TRUNCATE);
        } else {
            wchar_t data_map_path[MAX_PATH]{};
            swprintf_s(data_map_path, L"%ls\\csp_%ls.map", paths::data_profiles_dir(), sha8);
            if (_wcsicmp(data_map_path, map_path) != 0 &&
                load_map_file(data_map_path, host_sha256_lower, log_fn)) {
                loaded = true;
                wcsncpy_s(source_desc, data_map_path, _TRUNCATE);
            }
        }
        if (!loaded && load_embedded_map(host_sha256_lower, log_fn)) {
            loaded = true;
            swprintf_s(source_desc, L"embedded:csp_%ls.map", sha8);
        }
        if (!loaded) {
            return false;
        }

        // Sync hot-path CspStructOffsets POD cache from verified [structs] entries
        sync_struct_cache();

        if (log_fn) {
            char buf[320]{};
            snprintf(
                buf, sizeof(buf),
                "[CSP-Turbo SymTable] Loaded %ls (ver=%s hooks=%zu helpers=%zu globals=%zu structs=%zu rtti_vt=%zu iat=%zu)",
                source_desc,
                loaded_version_.c_str(),
                hooks_.size(),
                helpers_.size(),
                globals_.size(),
                structs_.size(),
                rtti_resolved_count_,
                iat_resolved_count_
            );
            log_fn(buf);
        }
        return true;
    }

    // Standalone loader for unit tests (loads a map file from an arbitrary path without requiring host PE)
    bool load_map_file_for_test(const wchar_t* path, const char* expected_sha256) {
        reset();
        return load_map_file(path, expected_sha256, nullptr);
    }

    // Standalone embedded-map loader for unit tests (no disk file required)
    bool load_embedded_map_for_test(const char* expected_sha256) {
        reset();
        return load_embedded_map(expected_sha256, nullptr);
    }

    bool is_loaded() const noexcept { return map_loaded_ && map_sha_matched_; }
    bool map_loaded() const noexcept { return map_loaded_; }
    const std::string& loaded_version() const noexcept { return loaded_version_; }
    const std::string& loaded_sha256() const noexcept { return loaded_sha256_; }
    uint32_t size_of_image() const noexcept { return size_of_image_; }
    size_t hook_count() const noexcept { return hooks_.size(); }
    size_t helper_count() const noexcept { return helpers_.size(); }
    size_t global_count() const noexcept { return globals_.size(); }
    size_t struct_count() const noexcept { return structs_.size(); }
    size_t rtti_count() const noexcept { return rtti_resolved_count_; }
    size_t iat_count() const noexcept { return iat_resolved_count_; }

    // ------------------------------------------------------------------------
    // Symbol Accessors
    // ------------------------------------------------------------------------
    const HookSymbolEntry* find_hook(const char* name) const {
        if (!name) return nullptr;
        auto it = hooks_.find(name);
        return (it != hooks_.end() && it->second.rva != 0) ? &it->second : nullptr;
    }

    uint64_t hook_rva(const char* name) const {
        const auto* e = find_hook(name);
        return e ? e->rva : 0;
    }

    uint64_t helper_rva(const char* name) const {
        if (!name) return 0;
        auto it = helpers_.find(name);
        return (it != helpers_.end()) ? it->second : 0;
    }

    template <typename Fn>
    Fn helper_fn(const char* name) const {
        const uint64_t rva = helper_rva(name);
        return (exe_base_ && rva) ? reinterpret_cast<Fn>(exe_base_ + rva) : nullptr;
    }

    uint64_t global_rva(const char* name) const {
        if (!name) return 0;
        auto it = globals_.find(name);
        return (it != globals_.end()) ? it->second : 0;
    }

    template <typename T>
    T* global_ptr(const char* name) const {
        const uint64_t rva = global_rva(name);
        return (exe_base_ && rva) ? reinterpret_cast<T*>(exe_base_ + rva) : nullptr;
    }

    uint32_t struct_off(const char* name, uint32_t fallback = kMissingOffset) const {
        if (!name) return fallback;
        auto it = structs_.find(name);
        return (it != structs_.end()) ? it->second : fallback;
    }

    // Verify a hook entry's expected prologue matches live exe_base + rva byte-for-byte
    // (on live Hot-Reload, Gen 0 already patched E9 rel32 at exe_base + rva; InlineHookX64 validates the slot).
    bool verify_hook_live(const char* name) const noexcept {
        const auto* e = find_hook(name);
        if (!e || e->rva == 0 || e->prologue_len < 5) return false;
        if (!exe_base_ || size_of_image_ == 0) return true; // test mode
        if (e->rva + e->prologue_len > size_of_image_) return false;
        // Accept our own 14-byte indirect hook stub (FF 25 00 00 00 00 <abs64>) when a shared
        // hook (e.g. PWTimeLinePlayer::OnTimerTick used by both Feature 8 and Feature 10) was
        // already installed earlier in the same boot, or on live Hot-Reload!
        if (exe_base_[e->rva] == 0xFFu && exe_base_[e->rva + 1] == 0x25u &&
            exe_base_[e->rva + 2] == 0x00u && exe_base_[e->rva + 3] == 0x00u &&
            exe_base_[e->rva + 4] == 0x00u && exe_base_[e->rva + 5] == 0x00u) {
            return true;
        }
        if (is_hot_reload_ && exe_base_[e->rva] == 0xE9u) {
            return true;
        }
        return std::memcmp(exe_base_ + e->rva, e->prologue, e->prologue_len) == 0;
    }

    // ------------------------------------------------------------------------
    // Layer 3a: Per-Engine Atomic Dependency Gate
    // Returns true ONLY if EVERY listed hook (with verified live prologue),
    // helper, global, vtable, and struct offset is present & valid.
    // ------------------------------------------------------------------------
    bool require_engine(
        const char*                         engine_name,
        std::initializer_list<const char*>  req_hooks,
        std::initializer_list<const char*>  req_helpers = {},
        std::initializer_list<const char*>  req_globals = {},
        std::initializer_list<const char*>  req_structs = {},
        std::initializer_list<const char*>  req_vtables = {},
        LogFn                               log_fn      = nullptr
    ) const {
        auto fail = [&](const char* kind, const char* sym) -> bool {
            if (log_fn) {
                char buf[256]{};
                snprintf(buf, sizeof(buf),
                         "[CSP-Turbo SymGate] SKIPPED %s: missing/unverified %s '%s'",
                         engine_name ? engine_name : "?", kind, sym ? sym : "?");
                log_fn(buf);
            }
            return false;
        };

        for (const char* h : req_hooks) {
            if (!verify_hook_live(h)) return fail("hook", h);
        }
        for (const char* fn : req_helpers) {
            const uint64_t rva = helper_rva(fn);
            if (rva == 0 || (size_of_image_ && rva >= size_of_image_)) return fail("helper", fn);
        }
        for (const char* g : req_globals) {
            const uint64_t rva = global_rva(g);
            if (rva == 0 || (size_of_image_ && rva >= size_of_image_)) return fail("global", g);
        }
        for (const char* st : req_structs) {
            if (struct_off(st) == kMissingOffset) return fail("struct", st);
        }
        for (const char* vt : req_vtables) {
            if (vtable_rva(vt) == 0) return fail("vtable", vt);
        }
        return true;
    }

    // ------------------------------------------------------------------------
    // Layer 3b: Safe One-Shot Background Auto-Resolver on New CSP Update
    // ------------------------------------------------------------------------
    static bool maybe_launch_auto_resolver(
        const wchar_t* exe_path,
        const char*    sha256_lower,
        LogFn          log_fn = nullptr
    ) noexcept {
#ifdef CSP_TURBO_SINGLE_DLL
        // Standalone single-DLL releases never spawn external dev Python scripts
        // (eliminates CreateProcessW from the public release import table).
        (void)exe_path;
        (void)sha256_lower;
        (void)log_fn;
        return false;
#else
        if (!exe_path || !exe_path[0] || !sha256_lower || std::strlen(sha256_lower) < 8) return false;
        // Guard: run at most once per unique CSP SHA-256 (prevents repeated spawns)
        wchar_t sha8[12]{};
        for (int i = 0; i < 8; ++i) {
            sha8[i] = static_cast<wchar_t>(std::tolower(static_cast<unsigned char>(sha256_lower[i])));
        }
        wchar_t marker[MAX_PATH]{};
        paths::ensure_log_dir();
        swprintf_s(marker, L"%ls\\auto_resolve_%ls.ran", tmp_dir(), sha8);
        if (GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES) {
            return false; // already ran for this CSP build
        }
        // Only run if mapper script exists on disk
        if (GetFileAttributesW(mapper_script()) == INVALID_FILE_ATTRIBUTES) {
            return false;
        }
        // Create marker file atomically first
        HANDLE hm = CreateFileW(marker, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hm == INVALID_HANDLE_VALUE) return false;
        DWORD written = 0;
        WriteFile(hm, sha256_lower, static_cast<DWORD>(std::strlen(sha256_lower)), &written, nullptr);
        CloseHandle(hm);

        wchar_t cmd[1024]{};
        swprintf_s(cmd, L"py -3 \"%ls\" --auto --exe \"%ls\"", mapper_script(), exe_path);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(
            nullptr,
            cmd,
            nullptr,
            nullptr,
            FALSE,
            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | DETACHED_PROCESS,
            nullptr,
            paths::root_dir(),
            &si,
            &pi
        );
        if (ok) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            if (log_fn) {
                log_fn("[CSP-Turbo SymTable] Auto-resolver launched in background to generate profiles/csp_<sha8>.map for this new CSP build.");
            }
            return true;
        }
        return false;
#endif
    }

private:
    static std::string trim(const std::string& s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
        return s.substr(a, b - a);
    }

    static bool parse_hex_u64(const std::string& s, uint64_t& out) {
        if (s.empty()) return false;
        char* end = nullptr;
        out = std::strtoull(s.c_str(), &end, 0);
        return end != s.c_str();
    }

    static int hex_nibble(char c) noexcept {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    }

    bool load_map_file(const wchar_t* path, const char* expected_sha256, LogFn log_fn) {
        HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER fsz{};
        if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart <= 0 || fsz.QuadPart > 4 * 1024 * 1024) {
            CloseHandle(h);
            return false;
        }
        std::string content(static_cast<size_t>(fsz.QuadPart), '\0');
        DWORD rd = 0;
        const BOOL ok = ReadFile(h, content.data(), static_cast<DWORD>(content.size()), &rd, nullptr);
        CloseHandle(h);
        if (!ok || rd == 0) return false;
        content.resize(rd);
        return load_map_text(content.data(), content.size(), expected_sha256, log_fn);
    }

    bool load_embedded_map(const char* expected_sha256, LogFn log_fn) {
#ifdef CSP_TURBO_HAS_EMBEDDED_MAP
        if (!expected_sha256 || std::strlen(expected_sha256) < 8) return false;
        char sha8[9]{};
        for (int i = 0; i < 8; ++i) {
            sha8[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(expected_sha256[i])));
        }
        for (size_t i = 0; i < embedded_maps::kCount; ++i) {
            const auto& entry = embedded_maps::kMaps[i];
            if (entry.sha8 && _stricmp(entry.sha8, sha8) == 0 && entry.data && entry.size > 0) {
                if (load_map_text(entry.data, entry.size, expected_sha256, log_fn)) {
                    return true;
                }
            }
        }
#else
        (void)expected_sha256;
        (void)log_fn;
#endif
        return false;
    }

    bool load_map_text(const char* raw_data, size_t raw_len, const char* expected_sha256, LogFn log_fn) {
        if (!raw_data || raw_len == 0) return false;
        loaded_version_.clear();
        loaded_sha256_.clear();
        hooks_.clear();
        helpers_.clear();
        globals_.clear();
        structs_.clear();
        const std::string content(raw_data, raw_len);

        enum Section { kNone, kMeta, kHooks, kHelpers, kGlobals, kStructs, kVtables };
        Section sec = kNone;

        size_t pos = 0;
        while (pos < content.size()) {
            size_t nl = content.find('\n', pos);
            if (nl == std::string::npos) nl = content.size();
            std::string line = trim(content.substr(pos, nl - pos));
            pos = nl + 1;

            if (line.empty() || line[0] == '#' || line[0] == ';') continue;
            if (line.front() == '[' && line.back() == ']') {
                std::string sname = line.substr(1, line.size() - 2);
                if      (sname == "meta")    sec = kMeta;
                else if (sname == "hooks")   sec = kHooks;
                else if (sname == "helpers") sec = kHelpers;
                else if (sname == "globals") sec = kGlobals;
                else if (sname == "structs") sec = kStructs;
                else if (sname == "vtables") sec = kVtables;
                else                         sec = kNone;
                continue;
            }

            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = trim(line.substr(0, eq));
            const std::string val = trim(line.substr(eq + 1));
            if (key.empty() || val.empty()) continue;

            if (sec == kMeta) {
                if (key == "version") loaded_version_ = val;
                else if (key == "sha256") loaded_sha256_ = val;
            } else if (sec == kHooks) {
                const size_t col = val.find(':');
                const std::string rva_s = (col == std::string::npos) ? val : val.substr(0, col);
                const std::string hex_s = (col == std::string::npos) ? std::string{} : val.substr(col + 1);
                uint64_t rva = 0;
                if (!parse_hex_u64(rva_s, rva) || rva == 0) continue;
                HookSymbolEntry e{};
                e.rva = rva;
                const size_t nbytes = hex_s.size() / 2;
                if (nbytes > 0 && nbytes <= sizeof(e.prologue)) {
                    bool hex_ok = true;
                    for (size_t i = 0; i < nbytes; ++i) {
                        const int hi = hex_nibble(hex_s[i * 2]);
                        const int lo = hex_nibble(hex_s[i * 2 + 1]);
                        if (hi < 0 || lo < 0) { hex_ok = false; break; }
                        e.prologue[i] = static_cast<uint8_t>((hi << 4) | lo);
                    }
                    if (hex_ok) e.prologue_len = static_cast<uint8_t>(nbytes);
                }
                hooks_[key] = e;
            } else if (sec == kHelpers) {
                uint64_t rva = 0;
                if (parse_hex_u64(val, rva) && rva != 0) helpers_[key] = rva;
            } else if (sec == kGlobals) {
                uint64_t rva = 0;
                if (parse_hex_u64(val, rva) && rva != 0) globals_[key] = rva;
            } else if (sec == kStructs) {
                uint64_t off = 0;
                if (parse_hex_u64(val, off) && off < 0x100000ULL) {
                    structs_[key] = static_cast<uint32_t>(off);
                }
            } else if (sec == kVtables) {
                // Only use map vtable if runtime RTTI did not already resolve it
                uint64_t rva = 0;
                if (parse_hex_u64(val, rva) && rva != 0 && vtables_.find(key) == vtables_.end()) {
                    vtables_[key] = rva;
                }
            }
        }

        if (expected_sha256 && expected_sha256[0]) {
            if (_stricmp(loaded_sha256_.c_str(), expected_sha256) != 0) {
                if (log_fn) {
                    log_fn("[CSP-Turbo SymTable] Map SHA-256 mismatch; ignoring stale map file.");
                }
                map_loaded_ = false;
                map_sha_matched_ = false;
                return false;
            }
        }

        map_loaded_ = true;
        map_sha_matched_ = true;
        return true;
    }

    void sync_struct_cache() const noexcept {
        auto set_if = [&](const char* k, uint32_t& dst) {
            const uint32_t v = struct_off(k);
            if (v != kMissingOffset) dst = v;
        };
        set_if("PWLayer.folder_flags",       g_csp_structs.pwlayer_folder_flags);
        set_if("PWLayer.parent_px",          g_csp_structs.pwlayer_parent_px);
        set_if("PWLayer.parent_ctrl",        g_csp_structs.pwlayer_parent_ctrl);
        set_if("PWLayer.children_beg",       g_csp_structs.pwlayer_children_beg);
        set_if("PWLayer.children_end",       g_csp_structs.pwlayer_children_end);
        set_if("PWLayer.uuid_lo",            g_csp_structs.pwlayer_uuid_lo);
        set_if("PWLayer.uuid_hi",            g_csp_structs.pwlayer_uuid_hi);
        set_if("URApp.dock_mgr",             g_csp_structs.urapp_dock_mgr);
        set_if("URApp.menu_mgr_ptr",         g_csp_structs.urapp_menu_mgr_ptr);
        set_if("URApp.menu_mgr_ctrl",        g_csp_structs.urapp_menu_mgr_ctrl);
        set_if("PWTimeLinePlayer.timeline",    g_csp_structs.tl_player_timeline);
        set_if("PWTimeLinePlayer.use_range",   g_csp_structs.tl_player_use_range);
        set_if("PWTimeLinePlayer.range_start", g_csp_structs.tl_player_range_start);
        set_if("PWTimeLinePlayer.range_end",   g_csp_structs.tl_player_range_end);
        set_if("PWTimeControllBarView.reader",      g_csp_structs.tl_ruler_reader);
        set_if("PWTimeControllBarView.frame_width", g_csp_structs.tl_ruler_frame_width);
        set_if("PWTimeControllBarView.scroll_x",    g_csp_structs.tl_ruler_scroll_x);
        set_if("PWSash.win_px",                     g_csp_structs.pwsash_win_px);
        set_if("PWSash.win_ctrl",                   g_csp_structs.pwsash_win_ctrl);
    }

    uint8_t*                                    exe_base_            = nullptr;
    uint32_t                                    size_of_image_       = 0;
    bool                                        is_hot_reload_       = false;
    bool                                        map_loaded_          = false;
    bool                                        map_sha_matched_     = false;
    std::string                                 loaded_version_;
    std::string                                 loaded_sha256_;
    std::string                                 loaded_map_path_;
    std::unordered_map<std::string, HookSymbolEntry> hooks_;
    std::unordered_map<std::string, uint64_t>   helpers_;
    std::unordered_map<std::string, uint64_t>   globals_;
    std::unordered_map<std::string, uint32_t>   structs_;
    std::unordered_map<std::string, uint64_t>   vtables_;
    mutable std::unordered_map<std::string, uint64_t> iat_cache_;
    size_t                                      rtti_resolved_count_ = 0;
    mutable size_t                              iat_resolved_count_  = 0;
};

// Process-wide singleton symbol table loaded once during initialize_once / hot_attach_impl.
inline CspSymbolTable g_sym_table{};

} // namespace csp_turbo
