#pragma once

// ============================================================================
// CSP-Turbo Multi-Version Handling, Hook Error Ledger & Crash/VEH Tracer
//
// Designed for safe migration across Clip Studio Paint updates:
//   1. Reads host CLIPStudioPaint.exe identity (FileVersion, ProductVersion,
//      PE TimeDateStamp, SizeOfImage, ImageBase, exact SHA-256).
//   2. Matches against known CspVersionProfile entries; on an unknown/newer
//      CSP release, skips incompatible hooks cleanly (CSP boots 100% stock!)
//      and writes structured diagnostics to:
//        - <logs>\csp_turbo_version_trace.log
//        - <logs>\pending_csp_update.json
//   3. Traces every InlineHookX64 install (pass + exact expected vs actual
//      prologue hex dump on mismatch) and supports INI-driven RVA blacklisting
//      (`migration_skip_rvas=0x...,0x...`) for fast per-engine isolation.
//   4. Registers a zero-allocation UnhandledExceptionFilter + fatal-fault VEH
//      that attributes crashes to module+RVA, matching hook/trampoline/detour,
//      register state, 24-frame stack trace, and thread-local hook breadcrumbs,
//      writing <logs>\csp_turbo_crash_trace.log and flagging boot
//      crash-loops automatically.
//
// Strictly 100% Gen-0 ABI compatible (zero changes to shared structs).
// ============================================================================

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <psapi.h>

#include "csp_symbol_table.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <exception>

#pragma comment(lib, "version.lib")
#pragma comment(lib, "bcrypt.lib")

namespace csp_turbo {

struct HostBinaryInfo {
    wchar_t  exe_path[MAX_PATH]{};
    char     exe_path_utf8[MAX_PATH * 2]{};
    char     sha256_lower[65]{};
    char     file_version[48]{};
    char     product_version[48]{};
    uint32_t pe_timestamp   = 0;
    uint32_t size_of_image  = 0;
    uint64_t image_base     = 0;
    bool     sha_ok         = false;
};

struct CspVersionProfile {
    const char* profile_id;      // e.g. "csp-5.1.5"
    const char* display_version; // e.g. "5.1.5.0"
    const char* sha256_lower;    // 64-char lowercase hex
    uint32_t    pe_timestamp;    // optional sanity check (0 = ignore)
    bool        hooks_verified;  // true = full RVA table verified for this build
};

// Known CSP binary profiles. Add each migrated release here so one DLL safely
// identifies exact builds and refuses mismatched binaries cleanly.
static constexpr CspVersionProfile kKnownCspProfiles[] = {
    {
        "csp-5.2.1",
        "5.2.1.0",
        "7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7",
        0x6B0FC145u,
        true
    },
};

struct MigrationConfig {
    bool     allow_unknown_version    = false; // if true, still tests prologues safely (skipping mismatches)
    bool     trace_verbose            = true;  // log hook install summary + every mismatch
    bool     enable_crash_tracer      = true;  // install fatal-fault VEH + UnhandledExceptionFilter
    bool     crash_loop_guard         = true;  // auto-skip hooks if previous run crashed within 15s of boot
    bool     auto_resolve_new_version = true;  // spawn build_csp_symbol_map.py once in background on new CSP update
    uint64_t skip_rvas[64]{};
    uint32_t skip_rva_count           = 0;
};

struct RegisteredHookEntry {
    uint64_t target_rva   = 0;
    uint64_t target_va    = 0;
    uint64_t detour_va    = 0;
    uint64_t tramp_va     = 0;
    uint32_t stolen_len   = 0;
    bool     ok           = false;
    bool     skipped      = false;
    char     label[48]{};
};

// Thread-local breadcrumb ring so a crash inside CSP (e.g. shifted struct offset
// in a new CSP update) immediately tells us which CSP-Turbo detour ran last!
struct ThreadHookBreadcrumbs {
    static constexpr uint32_t kCap = 16;
    const char* names[kCap]{};
    uint64_t    rvas[kCap]{};
    uint64_t    qpc[kCap]{};
    uint32_t    cursor = 0;

    void push(const char* name, uint64_t rva) noexcept {
        const uint32_t idx = cursor++ & (kCap - 1u);
        names[idx] = name;
        rvas[idx]  = rva;
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        qpc[idx] = static_cast<uint64_t>(li.QuadPart);
    }
};

inline thread_local ThreadHookBreadcrumbs tls_hook_breadcrumbs{};

struct ScopedHookBreadcrumb {
    explicit ScopedHookBreadcrumb(const char* name, uint64_t rva = 0) noexcept {
        tls_hook_breadcrumbs.push(name, rva);
    }
};

class VersionAndTraceManager {
public:
    static const wchar_t* version_trace_path() noexcept  { return paths::version_trace_path(); }
    static const wchar_t* crash_trace_path() noexcept    { return paths::crash_trace_path(); }
    static const wchar_t* pending_update_path() noexcept { return paths::pending_update_path(); }
    static const wchar_t* boot_guard_path() noexcept     { return paths::boot_guard_path(); }
    static constexpr size_t  kMaxTrackedHooks      = 256;

    static inline HostBinaryInfo           s_host{};
    static inline MigrationConfig          s_mcfg{};
    static inline const CspVersionProfile* s_matched_profile = nullptr;
    static inline char                     s_turbo_ver[32]   = "3.5.56";
    static inline uint32_t                 s_generation      = 0;
    static inline uint64_t                 s_init_tick_ms    = 0;
    static inline uint64_t                 s_dll_base        = 0;
    static inline uint64_t                 s_dll_end         = 0;
    static inline PVOID                    s_veh_handle      = nullptr;
    static inline LPTOP_LEVEL_EXCEPTION_FILTER s_prev_uef    = nullptr;
    static inline std::terminate_handler   s_prev_terminate  = nullptr;
    static inline _invalid_parameter_handler s_prev_invparam = nullptr;
    static inline _purecall_handler        s_prev_purecall   = nullptr;
    static inline bool                     s_crt_handlers_installed = false;
    static inline std::atomic<uint32_t>    s_crash_dump_lock{0};

    static inline RegisteredHookEntry      s_hooks[kMaxTrackedHooks]{};
    static inline std::atomic<uint32_t>    s_hook_count{0};
    static inline std::atomic<uint32_t>    s_hooks_ok{0};
    static inline std::atomic<uint32_t>    s_hooks_failed{0};
    static inline std::atomic<uint32_t>    s_hooks_skipped{0};

    static void format_utc_now(char* buf, size_t cap) noexcept {
        SYSTEMTIME st{};
        GetSystemTime(&st);
        std::snprintf(buf, cap, "%04u-%02u-%02uT%02u:%02u:%02uZ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    }

    static void append_trace_line(const wchar_t* path, const char* line) noexcept {
        if (!path || !line) return;
        paths::ensure_log_dir();
        HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        char utc[32]{};
        format_utc_now(utc, sizeof(utc));
        char prefix[64]{};
        const int plen = std::snprintf(prefix, sizeof(prefix), "[%s pid=%lu gen=%u] ",
                                       utc, static_cast<unsigned long>(GetCurrentProcessId()), s_generation);
        DWORD w = 0;
        if (plen > 0) WriteFile(h, prefix, static_cast<DWORD>(plen), &w, nullptr);
        WriteFile(h, line, static_cast<DWORD>(std::strlen(line)), &w, nullptr);
        WriteFile(h, "\r\n", 2, &w, nullptr);
        CloseHandle(h);
    }

    static void append_raw_crash(HANDLE h, const char* text) noexcept {
        if (h == INVALID_HANDLE_VALUE || !text) return;
        DWORD w = 0;
        WriteFile(h, text, static_cast<DWORD>(std::strlen(text)), &w, nullptr);
    }

    static void load_migration_config(const wchar_t* ini_path) noexcept {
        MigrationConfig mc{};
        if (ini_path && GetFileAttributesW(ini_path) != INVALID_FILE_ATTRIBUTES) {
            mc.allow_unknown_version    = GetPrivateProfileIntW(L"migration", L"allow_unknown_version", 0, ini_path) != 0;
            mc.trace_verbose            = GetPrivateProfileIntW(L"migration", L"trace_verbose", 1, ini_path) != 0;
            mc.enable_crash_tracer      = GetPrivateProfileIntW(L"migration", L"enable_crash_tracer", 1, ini_path) != 0;
            mc.crash_loop_guard         = GetPrivateProfileIntW(L"migration", L"crash_loop_guard", 1, ini_path) != 0;
#ifdef CSP_TURBO_SINGLE_DLL
            mc.auto_resolve_new_version = false;
#else
            mc.auto_resolve_new_version = GetPrivateProfileIntW(L"migration", L"auto_resolve_new_version", 1, ini_path) != 0;
#endif

            wchar_t raw[1024]{};
            GetPrivateProfileStringW(L"migration", L"skip_rvas", L"", raw, 1024, ini_path);
            const wchar_t* p = raw;
            while (*p && mc.skip_rva_count < 64) {
                while (*p == L' ' || *p == L',' || *p == L';' || *p == L'\t') ++p;
                if (!*p) break;
                wchar_t* end = nullptr;
                unsigned long long v = std::wcstoull(p, &end, 0);
                if (end == p) {
                    while (*p && *p != L',' && *p != L';') ++p;
                    continue;
                }
                if (v != 0) mc.skip_rvas[mc.skip_rva_count++] = static_cast<uint64_t>(v);
                p = end;
            }
        }
        s_mcfg = mc;
    }

    static bool is_rva_blacklisted(uint64_t rva) noexcept {
        for (uint32_t i = 0; i < s_mcfg.skip_rva_count; ++i) {
            if (s_mcfg.skip_rvas[i] == rva) return true;
        }
        return false;
    }

    static bool probe_host_binary(HostBinaryInfo& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        HMODULE hMain = GetModuleHandleW(nullptr);
        out.image_base = reinterpret_cast<uint64_t>(hMain);

        DWORD n = GetModuleFileNameW(nullptr, out.exe_path, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return false;
        WideCharToMultiByte(CP_UTF8, 0, out.exe_path, -1, out.exe_path_utf8,
                            static_cast<int>(sizeof(out.exe_path_utf8)), nullptr, nullptr);

        // 1. PE header timestamp & SizeOfImage
        if (hMain) {
            __try {
                const auto* base = reinterpret_cast<const uint8_t*>(hMain);
                const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
                if (dos->e_magic == IMAGE_DOS_SIGNATURE) {
                    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
                    if (nt->Signature == IMAGE_NT_SIGNATURE) {
                        out.pe_timestamp  = nt->FileHeader.TimeDateStamp;
                        out.size_of_image = nt->OptionalHeader.SizeOfImage;
                    }
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // 2. VS_FIXEDFILEINFO FileVersion & ProductVersion
        std::snprintf(out.file_version, sizeof(out.file_version), "unknown");
        std::snprintf(out.product_version, sizeof(out.product_version), "unknown");
        DWORD dummy = 0;
        DWORD vsz = GetFileVersionInfoSizeW(out.exe_path, &dummy);
        if (vsz > 0 && vsz < 262144) {
            void* vbuf = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, vsz);
            if (vbuf) {
                if (GetFileVersionInfoW(out.exe_path, 0, vsz, vbuf)) {
                    VS_FIXEDFILEINFO* ffi = nullptr;
                    UINT flen = 0;
                    if (VerQueryValueW(vbuf, L"\\", reinterpret_cast<void**>(&ffi), &flen) && ffi && flen >= sizeof(VS_FIXEDFILEINFO)) {
                        std::snprintf(out.file_version, sizeof(out.file_version), "%u.%u.%u.%u",
                                      HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                                      HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
                        std::snprintf(out.product_version, sizeof(out.product_version), "%u.%u.%u.%u",
                                      HIWORD(ffi->dwProductVersionMS), LOWORD(ffi->dwProductVersionMS),
                                      HIWORD(ffi->dwProductVersionLS), LOWORD(ffi->dwProductVersionLS));
                    }
                }
                HeapFree(GetProcessHeap(), 0, vbuf);
            }
        }

        // 3. Exact SHA-256 via Windows CNG
        HANDLE hFile = CreateFileW(out.exe_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            BCRYPT_ALG_HANDLE hAlg = nullptr;
            BCRYPT_HASH_HANDLE hHash = nullptr;
            if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
                if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) == 0) {
                    uint8_t buf[65536];
                    DWORD br = 0;
                    bool ok = true;
                    while (ReadFile(hFile, buf, sizeof(buf), &br, nullptr) && br > 0) {
                        if (BCryptHashData(hHash, buf, br, 0) != 0) { ok = false; break; }
                    }
                    uint8_t digest[32]{};
                    if (ok && BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0) {
                        static constexpr char kHex[] = "0123456789abcdef";
                        for (int i = 0; i < 32; ++i) {
                            out.sha256_lower[i * 2 + 0] = kHex[(digest[i] >> 4) & 0xFu];
                            out.sha256_lower[i * 2 + 1] = kHex[digest[i] & 0xFu];
                        }
                        out.sha256_lower[64] = '\0';
                        out.sha_ok = true;
                    }
                    BCryptDestroyHash(hHash);
                }
                BCryptCloseAlgorithmProvider(hAlg, 0);
            }
            CloseHandle(hFile);
        }
        return out.sha_ok;
    }

    static const CspVersionProfile* match_profile(const HostBinaryInfo& info) noexcept {
        if (!info.sha_ok) return nullptr;
        for (const auto& p : kKnownCspProfiles) {
            if (_stricmp(info.sha256_lower, p.sha256_lower) == 0) {
                return &p;
            }
        }
        return nullptr;
    }

    static void write_pending_update_json(const HostBinaryInfo& info) noexcept {
        paths::ensure_log_dir();
        FILE* f = nullptr;
        if (_wfopen_s(&f, pending_update_path(), L"wb") != 0 || !f) return;
        char utc[32]{};
        format_utc_now(utc, sizeof(utc));
        // Escape backslashes in exe_path_utf8
        char esc[MAX_PATH * 4]{};
        size_t o = 0;
        for (size_t i = 0; info.exe_path_utf8[i] && o + 2 < sizeof(esc); ++i) {
            char c = info.exe_path_utf8[i];
            if (c == '\\' || c == '"') esc[o++] = '\\';
            esc[o++] = c;
        }
        esc[o] = '\0';
        std::fprintf(
            f,
            "{\n"
            "  \"detected_utc\": \"%s\",\n"
            "  \"status\": \"UNSUPPORTED_CSP_VERSION\",\n"
            "  \"file_version\": \"%s\",\n"
            "  \"product_version\": \"%s\",\n"
            "  \"sha256\": \"%s\",\n"
            "  \"pe_timestamp\": \"0x%08X\",\n"
            "  \"size_of_image\": \"0x%08X\",\n"
            "  \"exe_path\": \"%s\",\n"
            "  \"next_step\": \"py -3 scripts/migrate_csp_version.py\"\n"
            "}\n",
            utc, info.file_version, info.product_version, info.sha256_lower,
            info.pe_timestamp, info.size_of_image, esc
        );
        std::fclose(f);
    }

    static bool is_csp_host_exe_path(const wchar_t* exe_path) noexcept {
        if (!exe_path || !exe_path[0]) return false;
        const wchar_t* base = exe_path;
        if (const wchar_t* b1 = std::wcsrchr(exe_path, L'\\'); b1 && (b1 + 1) > base) base = b1 + 1;
        if (const wchar_t* b2 = std::wcsrchr(exe_path, L'/');  b2 && (b2 + 1) > base) base = b2 + 1;
        return _wcsicmp(base, L"CLIPStudioPaint.exe") == 0;
    }

    static bool crash_handlers_installed() noexcept {
        return s_veh_handle != nullptr || s_prev_uef != nullptr;
    }

    // Call once during initialize_once() (or hot_attach_impl()).
    // Returns true if CSP-Turbo should proceed with installing hooks; false = safe stock passthrough!
    static bool begin_session(
        const char*    turbo_ver,
        uint32_t       generation,
        const wchar_t* ini_path,
        bool           verify_host_sha256,
        bool           is_hot_reload,
        void           (*log_init_fn)(const char*)
    ) noexcept {
        // Fast host-process gate: only attach when hosted by CLIPStudioPaint.exe!
        // Non-CSP processes (companion launchers, plugin scanners, LoadLibrary smoke tests) must bail
        // out silently BEFORE touching boot_guard, installing VEH/UEF crash handlers, overwriting
        // pending_csp_update.json, or writing spurious unknown-version entries to init/trace logs.
        wchar_t host_exe[MAX_PATH]{};
        const DWORD host_len = GetModuleFileNameW(nullptr, host_exe, MAX_PATH);
        if (host_len == 0 || host_len >= MAX_PATH || !is_csp_host_exe_path(host_exe)) {
            return false;
        }

        if (turbo_ver) {
            strncpy_s(s_turbo_ver, sizeof(s_turbo_ver), turbo_ver, _TRUNCATE);
        }
        s_generation   = generation;
        s_init_tick_ms = GetTickCount64();
        load_migration_config(ini_path);

        // Cache our own DLL range so crash tracer knows whether RIP / frames are inside CSP-Turbo-Core.dll
        HMODULE hSelf = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&VersionAndTraceManager::begin_session), &hSelf) && hSelf) {
            MODULEINFO mi{};
            if (GetModuleInformation(GetCurrentProcess(), hSelf, &mi, sizeof(mi))) {
                s_dll_base = reinterpret_cast<uint64_t>(mi.lpBaseOfDll);
                s_dll_end  = s_dll_base + mi.SizeOfImage;
            }
        }

        s_hook_count.store(0, std::memory_order_relaxed);
        s_hooks_ok.store(0, std::memory_order_relaxed);
        s_hooks_failed.store(0, std::memory_order_relaxed);
        s_hooks_skipped.store(0, std::memory_order_relaxed);

        probe_host_binary(s_host);
        s_matched_profile = match_profile(s_host);

        // Load Hybrid Self-Healing Symbol & Struct-Offset Map (profiles/csp_<sha8>.map + runtime IAT/RTTI)
        const bool sym_map_ok = g_sym_table.load_for_host(
            reinterpret_cast<uint8_t*>(s_host.image_base),
            s_host.size_of_image,
            s_host.sha_ok ? s_host.sha256_lower : nullptr,
            log_init_fn,
            is_hot_reload
        );

        char line[512]{};
        std::snprintf(
            line, sizeof(line),
            "SESSION_START turbo=v%s hot_reload=%d csp_file_ver=%s csp_prod_ver=%s pe_ts=0x%08X img_sz=0x%08X sha256=%s profile=%s sym_map=%d",
            s_turbo_ver, is_hot_reload ? 1 : 0,
            s_host.file_version, s_host.product_version,
            s_host.pe_timestamp, s_host.size_of_image,
            s_host.sha_ok ? s_host.sha256_lower : "ERR",
            s_matched_profile ? s_matched_profile->profile_id : (sym_map_ok ? "DYNAMIC_MAP" : "UNKNOWN"),
            sym_map_ok ? 1 : 0
        );
        append_trace_line(version_trace_path(), line);

        // Boot crash-loop protection (only on cold boot, never blocks hot-reload):
        // If previous run crashed inside CSP-Turbo within 15s of startup, abort safely once and clear the flag!
        if (!is_hot_reload && s_mcfg.crash_loop_guard &&
            GetFileAttributesW(boot_guard_path()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(boot_guard_path());
            append_trace_line(version_trace_path(),
                "SAFE_MODE_GUARD: Previous launch crashed within 15s of boot inside CSP-Turbo; skipping hooks for this session. Inspect csp_turbo_crash_trace.log!");
            if (log_init_fn) {
                log_init_fn("[CSP-Turbo] SAFE MODE: Boot crash-loop guard triggered (see csp_turbo_crash_trace.log); hooks skipped for this launch.");
            }
            return false;
        }

        const bool host_supported = sym_map_ok || (s_matched_profile != nullptr);
        if (verify_host_sha256 && !host_supported) {
            write_pending_update_json(s_host);
            if (!is_hot_reload && s_mcfg.auto_resolve_new_version && s_host.sha_ok) {
                CspSymbolTable::maybe_launch_auto_resolver(s_host.exe_path, s_host.sha256_lower, log_init_fn);
            }
            char msg[512]{};
            std::snprintf(
                msg, sizeof(msg),
                "[CSP-Turbo v%s] New/unknown CSP version detected (FileVer=%s ProdVer=%s SHA256=%.16s...). "
                "Hooks safely skipped! Wrote tmp/pending_csp_update.json -- map resolver %s.",
                s_turbo_ver, s_host.file_version, s_host.product_version,
                s_host.sha_ok ? s_host.sha256_lower : "unknown",
                s_mcfg.auto_resolve_new_version ? "auto-launched in background" : "ready (scripts/build_csp_symbol_map.py)"
            );
            append_trace_line(version_trace_path(), msg);
            if (log_init_fn) log_init_fn(msg);

            if (!s_mcfg.allow_unknown_version) {
                return false;
            }
            append_trace_line(version_trace_path(),
                "MIGRATION_PARTIAL_MODE: allow_unknown_version=1 -> proceeding with strict byte-for-byte prologue verification per hook.");
        } else {
            // Known or dynamically-mapped supported version: remove stale pending_csp_update.json if any
            DeleteFileW(pending_update_path());
        }

        // Install crash handlers only after confirming this CLIPStudioPaint.exe session will actually attach.
        if (s_mcfg.enable_crash_tracer) {
            install_crash_handlers();
        }
        return true;
    }

    static bool on_before_hook_install(void* target_addr, const char* label_hint) noexcept {
        if (!target_addr || s_host.image_base == 0) return true;
        const uint64_t va = reinterpret_cast<uint64_t>(target_addr);
        if (va < s_host.image_base) return true;
        const uint64_t rva = va - s_host.image_base;
        if (rva == 0ULL) {
            s_hooks_skipped.fetch_add(1, std::memory_order_relaxed);
            return false; // Explicitly deferred/retired hook for this CSP version
        }
        if (is_rva_blacklisted(rva)) {
            s_hooks_skipped.fetch_add(1, std::memory_order_relaxed);
            const uint32_t idx = s_hook_count.fetch_add(1, std::memory_order_relaxed);
            if (idx < kMaxTrackedHooks) {
                auto& e = s_hooks[idx];
                e.target_rva = rva;
                e.target_va  = va;
                e.ok         = false;
                e.skipped    = true;
                std::snprintf(e.label, sizeof(e.label), "%s", label_hint ? label_hint : "blacklisted");
            }
            char line[256]{};
            std::snprintf(line, sizeof(line), "HOOK_SKIPPED_BLACKLIST rva=0x%llX label=%s",
                          static_cast<unsigned long long>(rva), label_hint ? label_hint : "-");
            append_trace_line(version_trace_path(), line);
            return false;
        }
        return true;
    }

    static void on_hook_install_result(
        void*          target_addr,
        void*          detour_addr,
        void*          tramp_addr,
        const uint8_t* expected_bytes,
        size_t         stolen_len,
        bool           ok,
        const char*    reason
    ) noexcept {
        const uint64_t va  = reinterpret_cast<uint64_t>(target_addr);
        const uint64_t rva = (s_host.image_base != 0 && va >= s_host.image_base) ? (va - s_host.image_base) : va;

        const uint32_t idx = s_hook_count.fetch_add(1, std::memory_order_relaxed);
        if (idx < kMaxTrackedHooks) {
            auto& e = s_hooks[idx];
            e.target_rva = rva;
            e.target_va  = va;
            e.detour_va  = reinterpret_cast<uint64_t>(detour_addr);
            e.tramp_va   = reinterpret_cast<uint64_t>(tramp_addr);
            e.stolen_len = static_cast<uint32_t>(stolen_len);
            e.ok         = ok;
            e.skipped    = false;
            std::snprintf(e.label, sizeof(e.label), "hook_%03u_0x%llX", idx, static_cast<unsigned long long>(rva));
        }

        if (ok) {
            s_hooks_ok.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        s_hooks_failed.fetch_add(1, std::memory_order_relaxed);

        // Format exact expected vs actual prologue hex so version drift is immediately diagnosable!
        char exp_hex[96]{}, act_hex[96]{};
        const size_t n = (stolen_len < 32) ? stolen_len : 32;
        if (expected_bytes) {
            for (size_t i = 0; i < n; ++i) {
                std::snprintf(exp_hex + i * 2, 3, "%02X", expected_bytes[i]);
            }
        }
        uint8_t actual[32]{};
        bool read_ok = false;
        if (target_addr) {
            __try {
                std::memcpy(actual, target_addr, n);
                read_ok = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                read_ok = false;
            }
        }
        if (read_ok) {
            for (size_t i = 0; i < n; ++i) {
                std::snprintf(act_hex + i * 2, 3, "%02X", actual[i]);
            }
        } else {
            std::snprintf(act_hex, sizeof(act_hex), "<UNREADABLE>");
        }

        char line[512]{};
        std::snprintf(
            line, sizeof(line),
            "HOOK_FAIL rva=0x%llX len=%zu reason=%s expected=%s actual=%s",
            static_cast<unsigned long long>(rva), stolen_len,
            reason ? reason : "prologue_mismatch", exp_hex, act_hex
        );
        append_trace_line(version_trace_path(), line);
    }

    static void finish_hook_session_summary(int active_engines) noexcept {
        char line[256]{};
        std::snprintf(
            line, sizeof(line),
            "SESSION_HOOKS_DONE profile=%s engines=%d hooks_ok=%u hooks_fail=%u hooks_skipped=%u crash_tracer=%d",
            s_matched_profile ? s_matched_profile->profile_id : "PARTIAL/UNKNOWN",
            active_engines,
            s_hooks_ok.load(std::memory_order_relaxed),
            s_hooks_failed.load(std::memory_order_relaxed),
            s_hooks_skipped.load(std::memory_order_relaxed),
            (s_veh_handle != nullptr || s_prev_uef != nullptr) ? 1 : 0
        );
        append_trace_line(version_trace_path(), line);
    }

    static void install_crash_handlers() noexcept {
        if (!s_veh_handle) {
            // UnhandledExceptionFilter runs AFTER all SEH handlers decline and catches true crashes.
            s_prev_uef = SetUnhandledExceptionFilter(&unhandled_exception_filter);
        }
        if (!s_crt_handlers_installed) {
            s_prev_terminate = std::set_terminate(&crt_terminate_handler);
            s_prev_invparam  = _set_invalid_parameter_handler(&crt_invalid_param_handler);
            s_prev_purecall  = _set_purecall_handler(&crt_purecall_handler);
            s_crt_handlers_installed = true;
        }
    }

    static void uninstall_crash_handlers() noexcept {
        if (s_crt_handlers_installed) {
            std::set_terminate(s_prev_terminate);
            _set_invalid_parameter_handler(s_prev_invparam);
            _set_purecall_handler(s_prev_purecall);
            s_prev_terminate = nullptr;
            s_prev_invparam  = nullptr;
            s_prev_purecall  = nullptr;
            s_crt_handlers_installed = false;
        }
        if (s_veh_handle) {
            RemoveVectoredExceptionHandler(s_veh_handle);
            s_veh_handle = nullptr;
        }
        if (s_prev_uef) {
            SetUnhandledExceptionFilter(s_prev_uef);
            s_prev_uef = nullptr;
        }
    }

private:
    static const char* describe_addr_in_hooks(uint64_t addr, char* buf, size_t cap) noexcept {
        const uint32_t cnt = s_hook_count.load(std::memory_order_relaxed);
        const uint32_t lim = (cnt < kMaxTrackedHooks) ? cnt : static_cast<uint32_t>(kMaxTrackedHooks);
        for (uint32_t i = 0; i < lim; ++i) {
            const auto& e = s_hooks[i];
            if (!e.ok) continue;
            if (e.tramp_va && addr >= e.tramp_va && addr < e.tramp_va + 96) {
                std::snprintf(buf, cap, " [TRAMPOLINE for RVA 0x%llX +0x%llX]",
                              static_cast<unsigned long long>(e.target_rva),
                              static_cast<unsigned long long>(addr - e.tramp_va));
                return buf;
            }
            if (e.detour_va && addr >= e.detour_va && addr < e.detour_va + 4096) {
                std::snprintf(buf, cap, " [NEAR DETOUR for RVA 0x%llX +0x%llX]",
                              static_cast<unsigned long long>(e.target_rva),
                              static_cast<unsigned long long>(addr - e.detour_va));
                return buf;
            }
            if (e.target_va && addr >= e.target_va && addr < e.target_va + 64) {
                std::snprintf(buf, cap, " [HOOKED TARGET RVA 0x%llX +0x%llX]",
                              static_cast<unsigned long long>(e.target_rva),
                              static_cast<unsigned long long>(addr - e.target_va));
                return buf;
            }
        }
        buf[0] = '\0';
        return buf;
    }

    static bool format_module_rva(uint64_t addr, char* out, size_t cap) noexcept {
        HMODULE hMod = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(addr), &hMod) && hMod) {
            char mod_path[MAX_PATH]{};
            DWORD len = GetModuleFileNameA(hMod, mod_path, MAX_PATH);
            const char* base_name = mod_path;
            for (DWORD i = 0; i < len; ++i) {
                if (mod_path[i] == '\\' || mod_path[i] == '/') base_name = mod_path + i + 1;
            }
            const uint64_t rva = addr - reinterpret_cast<uint64_t>(hMod);
            std::snprintf(out, cap, "%s+0x%llX (0x%llX)", base_name,
                          static_cast<unsigned long long>(rva), static_cast<unsigned long long>(addr));
            return true;
        }
        std::snprintf(out, cap, "<unbacked>+0x%llX", static_cast<unsigned long long>(addr));
        return false;
    }

    static void log_crt_fatal_event(const char* kind, const char* detail) noexcept {
        if (s_crash_dump_lock.exchange(1, std::memory_order_acq_rel) != 0) return;

        void* frames[24]{};
        const USHORT nframes = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
        bool turbo_involved = false;
        for (USHORT i = 0; i < nframes; ++i) {
            const uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
            if (a >= s_dll_base && a < s_dll_end) { turbo_involved = true; break; }
        }

        paths::ensure_log_dir();
        HANDLE h = CreateFileW(crash_trace_path(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            char utc[32]{};
            format_utc_now(utc, sizeof(utc));
            char buf[512]{};
            char mod_buf[192]{};
            char hook_buf[128]{};

            append_raw_crash(h, "========================================================================\r\n");
            std::snprintf(buf, sizeof(buf),
                          "[%s] UNHANDLED CRASH | CSP=%s (sha=%.16s) | Turbo=v%s gen=%u | pid=%lu tid=%lu | turbo_involved=%d\r\n",
                          utc, s_host.file_version, s_host.sha256_lower, s_turbo_ver, s_generation,
                          static_cast<unsigned long>(GetCurrentProcessId()),
                          static_cast<unsigned long>(GetCurrentThreadId()),
                          turbo_involved ? 1 : 0);
            append_raw_crash(h, buf);

            std::snprintf(buf, sizeof(buf), "Exception=%s Detail=%s\r\n",
                          kind ? kind : "CRT_FATAL", detail ? detail : "(none)");
            append_raw_crash(h, buf);

            append_raw_crash(h, "Stack Backtrace:\r\n");
            for (USHORT i = 0; i < nframes; ++i) {
                const uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
                format_module_rva(a, mod_buf, sizeof(mod_buf));
                describe_addr_in_hooks(a, hook_buf, sizeof(hook_buf));
                std::snprintf(buf, sizeof(buf), "  #%02u %s%s\r\n", static_cast<unsigned>(i), mod_buf, hook_buf);
                append_raw_crash(h, buf);
            }

            const uint32_t cur = tls_hook_breadcrumbs.cursor;
            if (cur > 0) {
                append_raw_crash(h, "Recent Thread Hook Breadcrumbs (newest first):\r\n");
                const uint32_t show = (cur < ThreadHookBreadcrumbs::kCap) ? cur : ThreadHookBreadcrumbs::kCap;
                for (uint32_t k = 0; k < show; ++k) {
                    const uint32_t idx = (cur - 1u - k) & (ThreadHookBreadcrumbs::kCap - 1u);
                    if (!tls_hook_breadcrumbs.names[idx]) continue;
                    std::snprintf(buf, sizeof(buf), "  -%02u %s (rva=0x%llX qpc=%llu)\r\n",
                                  k, tls_hook_breadcrumbs.names[idx],
                                  static_cast<unsigned long long>(tls_hook_breadcrumbs.rvas[idx]),
                                  static_cast<unsigned long long>(tls_hook_breadcrumbs.qpc[idx]));
                    append_raw_crash(h, buf);
                }
            }
            CloseHandle(h);
        }

        const uint64_t uptime_ms = GetTickCount64() - s_init_tick_ms;
        if (s_mcfg.crash_loop_guard && turbo_involved && uptime_ms < 15000ULL) {
            HANDLE hg = CreateFileW(boot_guard_path(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hg != INVALID_HANDLE_VALUE) {
                append_raw_crash(hg, "boot_crash_detected\r\n");
                CloseHandle(hg);
            }
        }
        s_crash_dump_lock.store(0, std::memory_order_release);
    }

    static void crt_terminate_handler() noexcept {
        const char* what_msg = "std::terminate()";
        if (auto ep = std::current_exception()) {
            try { std::rethrow_exception(ep); }
            catch (const std::exception& ex) { what_msg = ex.what(); }
            catch (...) { what_msg = "unknown C++ exception"; }
        }
        log_crt_fatal_event("CRT_TERMINATE", what_msg);
        if (s_prev_terminate) s_prev_terminate();
        std::abort();
    }

    static void __cdecl crt_invalid_param_handler(
        const wchar_t* expr, const wchar_t* func, const wchar_t* file, unsigned int line, uintptr_t /*reserved*/
    ) noexcept {
        char det[256]{};
        char eb[96]{}, fb[96]{};
        if (expr) WideCharToMultiByte(CP_UTF8, 0, expr, -1, eb, sizeof(eb), nullptr, nullptr);
        if (func) WideCharToMultiByte(CP_UTF8, 0, func, -1, fb, sizeof(fb), nullptr, nullptr);
        std::snprintf(det, sizeof(det), "func=%s expr=%s line=%u", fb[0] ? fb : "?", eb[0] ? eb : "?", line);
        (void)file;
        log_crt_fatal_event("CRT_INVALID_PARAMETER", det);
        if (s_prev_invparam) s_prev_invparam(expr, func, file, line, 0);
    }

    static void __cdecl crt_purecall_handler() noexcept {
        log_crt_fatal_event("CRT_PURECALL", "pure virtual function call");
        if (s_prev_purecall) s_prev_purecall();
        std::abort();
    }

    static LONG WINAPI unhandled_exception_filter(EXCEPTION_POINTERS* ep) noexcept {
        if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
            return s_prev_uef ? s_prev_uef(ep) : EXCEPTION_CONTINUE_SEARCH;
        }
        // Avoid recursive crash logging
        if (s_crash_dump_lock.exchange(1, std::memory_order_acq_rel) != 0) {
            return s_prev_uef ? s_prev_uef(ep) : EXCEPTION_CONTINUE_SEARCH;
        }

        const auto* er  = ep->ExceptionRecord;
        const auto* ctx = ep->ContextRecord;
        const uint64_t rip = ctx->Rip;

        // Check if CSP-Turbo-Core.dll is involved (RIP or stack backtrace)
        void* frames[24]{};
        const USHORT nframes = RtlCaptureStackBackTrace(0, 24, frames, nullptr);
        bool turbo_involved = (rip >= s_dll_base && rip < s_dll_end);
        for (USHORT i = 0; i < nframes && !turbo_involved; ++i) {
            const uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
            if (a >= s_dll_base && a < s_dll_end) turbo_involved = true;
        }

        // Write full structured crash trace (zero heap allocation!)
        paths::ensure_log_dir();
        HANDLE h = CreateFileW(crash_trace_path(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            char utc[32]{};
            format_utc_now(utc, sizeof(utc));
            char buf[512]{};
            char mod_buf[192]{};
            char hook_buf[128]{};

            append_raw_crash(h, "========================================================================\r\n");
            std::snprintf(buf, sizeof(buf),
                          "[%s] UNHANDLED CRASH | CSP=%s (sha=%.16s) | Turbo=v%s gen=%u | pid=%lu tid=%lu | turbo_involved=%d\r\n",
                          utc, s_host.file_version, s_host.sha256_lower, s_turbo_ver, s_generation,
                          static_cast<unsigned long>(GetCurrentProcessId()),
                          static_cast<unsigned long>(GetCurrentThreadId()),
                          turbo_involved ? 1 : 0);
            append_raw_crash(h, buf);

            format_module_rva(rip, mod_buf, sizeof(mod_buf));
            describe_addr_in_hooks(rip, hook_buf, sizeof(hook_buf));
            std::snprintf(buf, sizeof(buf),
                          "Exception=0x%08lX Flags=0x%08lX RIP=%s%s\r\n",
                          static_cast<unsigned long>(er->ExceptionCode),
                          static_cast<unsigned long>(er->ExceptionFlags),
                          mod_buf, hook_buf);
            append_raw_crash(h, buf);

            if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
                const char* op = (er->ExceptionInformation[0] == 0) ? "READ"
                               : (er->ExceptionInformation[0] == 1) ? "WRITE"
                               : (er->ExceptionInformation[0] == 8) ? "DEP" : "OTHER";
                std::snprintf(buf, sizeof(buf), "AccessViolation: op=%s fault_addr=0x%llX\r\n",
                              op, static_cast<unsigned long long>(er->ExceptionInformation[1]));
                append_raw_crash(h, buf);
            }

            std::snprintf(buf, sizeof(buf),
                          "Regs: RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX\r\n"
                          "      RSI=0x%llX RDI=0x%llX RBP=0x%llX RSP=0x%llX\r\n"
                          "      R8 =0x%llX R9 =0x%llX R10=0x%llX R11=0x%llX\r\n"
                          "      R12=0x%llX R13=0x%llX R14=0x%llX R15=0x%llX\r\n",
                          ctx->Rax, ctx->Rbx, ctx->Rcx, ctx->Rdx,
                          ctx->Rsi, ctx->Rdi, ctx->Rbp, ctx->Rsp,
                          ctx->R8,  ctx->R9,  ctx->R10, ctx->R11,
                          ctx->R12, ctx->R13, ctx->R14, ctx->R15);
            append_raw_crash(h, buf);

            append_raw_crash(h, "Stack Backtrace:\r\n");
            for (USHORT i = 0; i < nframes; ++i) {
                const uint64_t a = reinterpret_cast<uint64_t>(frames[i]);
                format_module_rva(a, mod_buf, sizeof(mod_buf));
                describe_addr_in_hooks(a, hook_buf, sizeof(hook_buf));
                std::snprintf(buf, sizeof(buf), "  #%02u %s%s\r\n", static_cast<unsigned>(i), mod_buf, hook_buf);
                append_raw_crash(h, buf);
            }

            // Dump thread-local last hook breadcrumbs (most recent first)
            const uint32_t cur = tls_hook_breadcrumbs.cursor;
            if (cur > 0) {
                append_raw_crash(h, "Recent Thread Hook Breadcrumbs (newest first):\r\n");
                const uint32_t show = (cur < ThreadHookBreadcrumbs::kCap) ? cur : ThreadHookBreadcrumbs::kCap;
                for (uint32_t k = 0; k < show; ++k) {
                    const uint32_t idx = (cur - 1u - k) & (ThreadHookBreadcrumbs::kCap - 1u);
                    if (!tls_hook_breadcrumbs.names[idx]) continue;
                    std::snprintf(buf, sizeof(buf), "  -%02u %s (rva=0x%llX qpc=%llu)\r\n",
                                  k, tls_hook_breadcrumbs.names[idx],
                                  static_cast<unsigned long long>(tls_hook_breadcrumbs.rvas[idx]),
                                  static_cast<unsigned long long>(tls_hook_breadcrumbs.qpc[idx]));
                    append_raw_crash(h, buf);
                }
            }
            CloseHandle(h);
        }

        // If crash happened within 15s of boot and CSP-Turbo was involved, arm the one-shot boot crash-loop guard!
        const uint64_t uptime_ms = GetTickCount64() - s_init_tick_ms;
        if (s_mcfg.crash_loop_guard && turbo_involved && uptime_ms < 15000ULL) {
            HANDLE hg = CreateFileW(boot_guard_path(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hg != INVALID_HANDLE_VALUE) {
                append_raw_crash(hg, "boot_crash_detected\r\n");
                CloseHandle(hg);
            }
        }

        s_crash_dump_lock.store(0, std::memory_order_release);
        return s_prev_uef ? s_prev_uef(ep) : EXCEPTION_CONTINUE_SEARCH;
    }
};

} // namespace csp_turbo
