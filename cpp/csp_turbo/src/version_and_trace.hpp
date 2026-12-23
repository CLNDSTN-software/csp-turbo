#pragma once

// ============================================================================
// CSP-Turbo Multi-Version Handling, Hook Error Ledger & Hardened Crash Tracer
//
// Designed for safe migration across Clip Studio Paint updates & full crash
// resilience:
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
//   4. Registers hardened crash handlers (SetUnhandledExceptionFilter +
//      VEH-assisted UEF re-assertion + immediate StackOverflow/HeapCorruption
//      VEH + CRT terminate/invalid_parameter/purecall/SIGABRT +
//      SetThreadStackGuarantee):
//        - Zero big stack locals & loader-lock-free module lookup
//        - True crash-context RtlVirtualUnwind stack walk (even on RIP=0x0)
//        - Latches FatalCrashLatch before invoking emergency callbacks
//          (bug_report tail flush + Time-Travel WAL/sidecar emergency flush)
//        - Optional dynamic dbghelp.dll minidump (pruned to newest 3)
//
// Strictly 100% Gen-0 ABI compatible (zero changes to shared structs).
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <psapi.h>

#include "crash_shield.hpp"
#include "csp_symbol_table.hpp"

#include <atomic>
#include <csignal>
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

struct CrashShieldIniConfig {
    bool     enabled            = true;
    uint32_t trip_threshold     = 1u;
    bool     minidump_enabled   = true;
    uint32_t emergency_flush_ms = 750u;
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
    using EmergencyCrashCallbackFn = void(__cdecl*)(uint32_t exc_code, HANDLE hTraceFile) noexcept;
    static constexpr size_t kMaxTrackedHooks       = 256;
    static constexpr size_t kMaxEmergencyCallbacks = 8;

    static constexpr uint64_t kBootGuardHealthyMs    = 15000ULL;
    static constexpr DWORD    kMiniDumpTimeoutMs     = 10000u; // longest a crash waits for its dump

    static const wchar_t* version_trace_path() noexcept {
        return (s_version_trace_override[0] != L'\0') ? s_version_trace_override : paths::version_trace_path();
    }
    static const wchar_t* crash_trace_path() noexcept {
        return (s_crash_trace_override[0] != L'\0') ? s_crash_trace_override : paths::crash_trace_path();
    }
    static const wchar_t* pending_update_path() noexcept {
        return (s_pending_update_override[0] != L'\0') ? s_pending_update_override : paths::pending_update_path();
    }
    static const wchar_t* boot_guard_path() noexcept {
        return (s_boot_guard_override[0] != L'\0') ? s_boot_guard_override : paths::boot_guard_path();
    }

    static inline HostBinaryInfo           s_host{};
    static inline MigrationConfig          s_mcfg{};
    static inline CrashShieldIniConfig     s_cs_cfg{};
    static inline const CspVersionProfile* s_matched_profile = nullptr;
    static inline char                     s_turbo_ver[32]   = "3.5.56";
    static inline uint32_t                 s_generation      = 0;
    static inline uint64_t                 s_init_tick_ms    = 0;
    static inline uint64_t                 s_dll_base        = 0;
    static inline uint64_t                 s_dll_end         = 0;

    static inline std::atomic<bool>                         s_handlers_installed{false};
    static inline PVOID                                     s_veh_handle = nullptr;
    static inline std::atomic<LPTOP_LEVEL_EXCEPTION_FILTER> s_prev_uef{nullptr};
    static inline std::terminate_handler                    s_prev_terminate = nullptr;
    static inline _invalid_parameter_handler                s_prev_invparam  = nullptr;
    static inline _purecall_handler                         s_prev_purecall  = nullptr;
    static inline void(__cdecl* s_prev_sigabrt)(int)                         = nullptr;
    static inline bool                                      s_crt_handlers_installed = false;
    static inline std::atomic<uint32_t>                     s_crash_dump_lock{0};
    static inline std::atomic<uint32_t>                     s_dump_owner_tid{0};
    static inline uint32_t                                  s_last_dump_tid  = 0;
    static inline uint32_t                                  s_last_dump_code = 0;
    static inline uint64_t                                  s_last_dump_ms   = 0;

    static inline RegisteredHookEntry      s_hooks[kMaxTrackedHooks]{};
    static inline std::atomic<uint32_t>    s_hook_count{0};
    static inline std::atomic<uint32_t>    s_hooks_ok{0};
    static inline std::atomic<uint32_t>    s_hooks_failed{0};
    static inline std::atomic<uint32_t>    s_hooks_skipped{0};

    static inline wchar_t                  s_crash_trace_override[MAX_PATH]{};
    static inline wchar_t                  s_boot_guard_override[MAX_PATH]{};
    static inline wchar_t                  s_version_trace_override[MAX_PATH]{};
    static inline wchar_t                  s_pending_update_override[MAX_PATH]{};
    static inline std::atomic<bool>        s_minidump_enabled{true};
    static inline std::atomic<bool>        s_boot_guard_armed{false};
    static inline uint32_t                 s_core_pe_ts       = 0u;
    static inline uint32_t                 s_core_img_sz      = 0u;
    static inline bool                     s_core_id_override = false;

    static inline EmergencyCrashCallbackFn s_emergency_cbs[kMaxEmergencyCallbacks]{};
    static inline std::atomic<uint32_t>    s_emergency_cb_count{0};

    // Test overrides (isolated child-process tests keep all artifacts in %TEMP%)
    static void set_crash_trace_path_override(
        const wchar_t* trace_path,
        const wchar_t* boot_guard = nullptr,
        const wchar_t* version_trace = nullptr,
        const wchar_t* pending_update = nullptr
    ) noexcept {
        if (trace_path && trace_path[0]) {
            wcsncpy_s(s_crash_trace_override, trace_path, _TRUNCATE);
        } else {
            s_crash_trace_override[0] = L'\0';
        }
        if (boot_guard && boot_guard[0]) {
            wcsncpy_s(s_boot_guard_override, boot_guard, _TRUNCATE);
        } else {
            s_boot_guard_override[0] = L'\0';
        }
        if (version_trace && version_trace[0]) {
            wcsncpy_s(s_version_trace_override, version_trace, _TRUNCATE);
        } else {
            s_version_trace_override[0] = L'\0';
        }
        if (pending_update && pending_update[0]) {
            wcsncpy_s(s_pending_update_override, pending_update, _TRUNCATE);
        } else {
            s_pending_update_override[0] = L'\0';
        }
    }

    static void set_core_build_id_for_test(bool enable, uint32_t pe_ts = 0u, uint32_t img_sz = 0u) noexcept {
        s_core_id_override = enable;
        s_core_pe_ts       = pe_ts;
        s_core_img_sz      = img_sz;
    }

    static void set_init_tick_for_test(uint64_t tick_ms) noexcept {
        s_init_tick_ms = tick_ms;
    }

    // `block_until`: the helper thread waits for this event before it does anything.
    static void write_minidump_for_test(EXCEPTION_POINTERS* ep, const wchar_t* trace_file_path,
                                        DWORD timeout_ms = kMiniDumpTimeoutMs, HANDLE block_until = nullptr) noexcept {
        write_minidump_on_helper(ep, trace_file_path, timeout_ms, block_until);
    }
    static bool is_minidump_running_for_test() noexcept {
        return s_dump_running.load(std::memory_order_acquire) != 0u;
    }

    static bool is_boot_guard_armed_for_test() noexcept {
        return s_boot_guard_armed.load(std::memory_order_acquire);
    }

    struct BootGuardInfo {
        char     state[40]{};
        DWORD    pid          = 0u;
        uint32_t core_ts      = 0u;
        uint32_t core_sz      = 0u;
        bool     has_build_id = false;
    };

    static void read_self_pe_build_id(uint32_t& out_ts, uint32_t& out_sz) noexcept {
        out_ts = 0u;
        out_sz = 0u;
        if (s_core_id_override) {
            out_ts = s_core_pe_ts;
            out_sz = s_core_img_sz;
            return;
        }
        HMODULE hSelf = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&read_self_pe_build_id), &hSelf) || !hSelf) {
            return;
        }
        __try {
            const auto* base = reinterpret_cast<const uint8_t*>(hSelf);
            const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x10000) return;
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return;
            out_ts = nt->FileHeader.TimeDateStamp;
            out_sz = nt->OptionalHeader.SizeOfImage;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_ts = 0u;
            out_sz = 0u;
        }
    }

    static bool is_other_pid_alive(DWORD pid) noexcept {
        if (pid == 0u || pid == GetCurrentProcessId()) return false;
        HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hp) {
            return GetLastError() == ERROR_ACCESS_DENIED;
        }
        DWORD ec = 0u;
        const bool alive = (GetExitCodeProcess(hp, &ec) != 0) && (ec == STILL_ACTIVE);
        CloseHandle(hp);
        return alive;
    }

    static void write_boot_guard_file(
        const char* state,
        DWORD       pid,
        uint32_t    pe_ts,
        uint32_t    img_sz,
        const char* ver
    ) noexcept {
        const wchar_t* bgp = boot_guard_path();
        ensure_parent_dir_for_file(bgp);
        HANDLE hg = CreateFileW(
            bgp, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (hg == INVALID_HANDLE_VALUE) return;
        char buf[256]{};
        const int n = std::snprintf(
            buf, sizeof(buf),
            "state=%s pid=%lu core_ts=0x%08X core_sz=0x%08X ver=%s\r\n",
            state ? state : "unknown",
            static_cast<unsigned long>(pid),
            pe_ts, img_sz,
            ver ? ver : "?");
        if (n > 0) {
            DWORD wr = 0u;
            WriteFile(hg, buf, static_cast<DWORD>(n), &wr, nullptr);
        }
        FlushFileBuffers(hg);
        CloseHandle(hg);
    }

    static bool parse_boot_guard_file(BootGuardInfo& out) noexcept {
        out = BootGuardInfo{};
        HANDLE hg = CreateFileW(
            boot_guard_path(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hg == INVALID_HANDLE_VALUE) return false;
        char buf[512]{};
        DWORD rd = 0u;
        const BOOL ok = ReadFile(hg, buf, sizeof(buf) - 1u, &rd, nullptr);
        CloseHandle(hg);
        if (!ok || rd == 0u) return false;
        buf[rd] = '\0';

        if (const char* p = std::strstr(buf, "state=")) {
            p += 6;
            size_t i = 0u;
            while (i + 1u < sizeof(out.state) && p[i] != '\0' && p[i] != ' ' && p[i] != '\r' && p[i] != '\n') {
                out.state[i] = p[i];
                ++i;
            }
            out.state[i] = '\0';
        }
        if (const char* p = std::strstr(buf, "pid=")) {
            out.pid = static_cast<DWORD>(std::strtoul(p + 4, nullptr, 10));
        }
        bool has_ts = false, has_sz = false;
        if (const char* p = std::strstr(buf, "core_ts=")) {
            out.core_ts = static_cast<uint32_t>(std::strtoul(p + 8, nullptr, 0));
            has_ts = true;
        }
        if (const char* p = std::strstr(buf, "core_sz=")) {
            out.core_sz = static_cast<uint32_t>(std::strtoul(p + 8, nullptr, 0));
            has_sz = true;
        }
        out.has_build_id = has_ts && has_sz;
        return true;
    }

    static bool tick_boot_guard_healthy(uint64_t now_ms = 0ULL) noexcept {
        if (!s_boot_guard_armed.load(std::memory_order_acquire)) return false;
        if (FatalCrashLatch::is_fatal_crash_cross_gen()) return false;
        const uint64_t now = (now_ms != 0ULL) ? now_ms : GetTickCount64();
        if (now < s_init_tick_ms || (now - s_init_tick_ms) < kBootGuardHealthyMs) return false;
        if (s_boot_guard_armed.exchange(false, std::memory_order_acq_rel)) {
            DeleteFileW(boot_guard_path());
            append_trace_line(version_trace_path(), "BOOT_GUARD_CLEARED_HEALTHY");
            return true;
        }
        return false;
    }

    static void on_clean_exit() noexcept {
        if (FatalCrashLatch::is_fatal_crash_cross_gen()) return;
        if (s_boot_guard_armed.exchange(false, std::memory_order_acq_rel)) {
            DeleteFileW(boot_guard_path());
        }
    }

    static void set_minidump_enabled(bool enabled) noexcept {
        s_minidump_enabled.store(enabled, std::memory_order_release);
    }

    static void register_emergency_crash_callback(EmergencyCrashCallbackFn fn) noexcept {
        if (!fn) return;
        const uint32_t cur = s_emergency_cb_count.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < cur && i < kMaxEmergencyCallbacks; ++i) {
            if (s_emergency_cbs[i] == fn) return;
        }
        if (cur < kMaxEmergencyCallbacks) {
            s_emergency_cbs[cur] = fn;
            s_emergency_cb_count.store(cur + 1u, std::memory_order_release);
        }
    }

    static void clear_emergency_crash_callbacks() noexcept {
        s_emergency_cb_count.store(0u, std::memory_order_release);
        for (auto& cb : s_emergency_cbs) cb = nullptr;
    }

    static void format_utc_now(char* buf, size_t cap) noexcept {
        SYSTEMTIME st{};
        GetSystemTime(&st);
        std::snprintf(buf, cap, "%04u-%02u-%02uT%02u:%02u:%02uZ",
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    }

    static void append_trace_line(const wchar_t* path, const char* line) noexcept {
        if (!path || !line) return;
        if (s_version_trace_override[0] != L'\0' && path == s_version_trace_override) {
            ensure_parent_dir_for_file(path);
        } else {
            paths::ensure_log_dir();
        }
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

    static void load_crash_shield_config(const wchar_t* ini_path) noexcept {
        CrashShieldIniConfig c{};
        if (ini_path && GetFileAttributesW(ini_path) != INVALID_FILE_ATTRIBUTES) {
            c.enabled = GetPrivateProfileIntW(L"crash_shield", L"crash_shield_enabled", 1, ini_path) != 0;
            const int th = static_cast<int>(
                GetPrivateProfileIntW(L"crash_shield", L"crash_shield_trip_threshold", 1, ini_path));
            c.trip_threshold = static_cast<uint32_t>((th >= 1 && th <= 100) ? th : 1);
            c.minidump_enabled = GetPrivateProfileIntW(L"crash_shield", L"crash_minidump_enabled", 1, ini_path) != 0;
            const int fm = static_cast<int>(
                GetPrivateProfileIntW(L"crash_shield", L"crash_emergency_flush_ms", 750, ini_path));
            c.emergency_flush_ms = static_cast<uint32_t>((fm >= 50 && fm <= 5000) ? fm : 750);
        }
        s_cs_cfg = c;
        s_minidump_enabled.store(c.minidump_enabled, std::memory_order_release);
        CrashShieldRegistry::get().configure(c.enabled, c.trip_threshold);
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
        load_crash_shield_config(ini_path);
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
        return s_handlers_installed.load(std::memory_order_acquire) || s_veh_handle != nullptr;
    }

    static void cache_known_modules(uint32_t generation) noexcept {
        auto reg_hmod = [](HMODULE hm, const char* fallback_name) noexcept {
            if (!hm) return;
            MODULEINFO mi{};
            if (!GetModuleInformation(GetCurrentProcess(), hm, &mi, sizeof(mi))) return;
            char path_u8[MAX_PATH]{};
            const DWORD len = GetModuleFileNameA(hm, path_u8, MAX_PATH);
            const char* base_name = fallback_name;
            if (len > 0 && len < MAX_PATH) {
                base_name = path_u8;
                for (DWORD i = 0; i < len; ++i) {
                    if (path_u8[i] == '\\' || path_u8[i] == '/') base_name = path_u8 + i + 1;
                }
            }
            const uint64_t b = reinterpret_cast<uint64_t>(mi.lpBaseOfDll);
            register_crash_module_range(b, b + mi.SizeOfImage, base_name);
        };

        reg_hmod(GetModuleHandleW(nullptr), "CLIPStudioPaint.exe");
        HMODULE hSelf = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&VersionAndTraceManager::cache_known_modules), &hSelf) && hSelf) {
            MODULEINFO mi{};
            if (GetModuleInformation(GetCurrentProcess(), hSelf, &mi, sizeof(mi))) {
                s_dll_base = reinterpret_cast<uint64_t>(mi.lpBaseOfDll);
                s_dll_end  = s_dll_base + mi.SizeOfImage;
            }
            char self_tag[48]{};
            std::snprintf(self_tag, sizeof(self_tag), "CSP-Turbo_gen%u.dll", generation);
            reg_hmod(hSelf, self_tag);
        }
        reg_hmod(GetModuleHandleW(L"kernel32.dll"), "kernel32.dll");
        reg_hmod(GetModuleHandleW(L"kernelbase.dll"), "kernelbase.dll");
        reg_hmod(GetModuleHandleW(L"ntdll.dll"), "ntdll.dll");
        reg_hmod(GetModuleHandleW(L"user32.dll"), "user32.dll");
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
        wchar_t host_exe[MAX_PATH]{};
        const DWORD host_len = GetModuleFileNameW(nullptr, host_exe, MAX_PATH);
        if (!s_core_id_override &&
            (host_len == 0 || host_len >= MAX_PATH || !is_csp_host_exe_path(host_exe))) {
            return false;
        }

        if (turbo_ver) {
            strncpy_s(s_turbo_ver, sizeof(s_turbo_ver), turbo_ver, _TRUNCATE);
        }
        s_generation   = generation;
        s_init_tick_ms = GetTickCount64();
        uint32_t cur_core_ts = 0u, cur_core_sz = 0u;
        read_self_pe_build_id(cur_core_ts, cur_core_sz);
        load_migration_config(ini_path);
        cache_known_modules(generation);

        s_hook_count.store(0, std::memory_order_relaxed);
        s_hooks_ok.store(0, std::memory_order_relaxed);
        s_hooks_failed.store(0, std::memory_order_relaxed);
        s_hooks_skipped.store(0, std::memory_order_relaxed);

        probe_host_binary(s_host);
        if (s_host.image_base && s_host.size_of_image) {
            register_crash_module_range(s_host.image_base, s_host.image_base + s_host.size_of_image,
                                        "CLIPStudioPaint.exe");
        }
        s_matched_profile = match_profile(s_host);

        // Load Hybrid Self-Healing Symbol & Struct-Offset Map (profiles/csp_<sha8>.map + runtime IAT/RTTI)
        const bool sym_map_ok = s_core_id_override ? false : g_sym_table.load_for_host(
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

        // Dead-man's-switch boot crash-loop protection (cold boot only; catches __fastfail/0xC0000409 too):
        if (!is_hot_reload && s_mcfg.crash_loop_guard &&
            GetFileAttributesW(boot_guard_path()) != INVALID_FILE_ATTRIBUTES) {
            BootGuardInfo prev{};
            const bool parsed = parse_boot_guard_file(prev);
            const bool prev_pending_alive =
                parsed && std::strcmp(prev.state, "boot_pending") == 0 &&
                prev.pid != 0u && is_other_pid_alive(prev.pid);
            if (!prev_pending_alive) {
                if (parsed && prev.has_build_id &&
                    (prev.core_ts != cur_core_ts || prev.core_sz != cur_core_sz)) {
                    DeleteFileW(boot_guard_path());
                    append_trace_line(version_trace_path(),
                        "SAFE_MODE_GUARD_CLEARED_NEW_BUILD: Updated CSP-Turbo build detected; re-enabling hooks.");
                    if (log_init_fn) {
                        log_init_fn("[CSP-Turbo] New build detected; cleared previous boot crash guard and re-enabled hooks.");
                    }
                } else {
                    write_boot_guard_file("disabled_after_boot_crash", prev.pid, cur_core_ts, cur_core_sz, s_turbo_ver);
                    append_trace_line(version_trace_path(),
                        "SAFE_MODE_GUARD: Previous launch crashed during startup (including fast-fail/0xC0000409); auto-disabling hooks for this build until updated or csp_turbo_boot_crash_guard.flag is removed.");
                    if (log_init_fn) {
                        log_init_fn("[CSP-Turbo] SAFE MODE: Previous launch crashed during startup; auto-disabled hooks for this build until updated or csp_turbo_boot_crash_guard.flag is removed.");
                    }
                    s_boot_guard_armed.store(false, std::memory_order_release);
                    return false;
                }
            }
        }

        // F23: Arm boot_pending immediately after checking previous crash state (before migration/handlers)
        // so any fast-fail during remaining startup initialization leaves the dead-man's-switch armed!
        if (!is_hot_reload && s_mcfg.crash_loop_guard) {
            write_boot_guard_file("boot_pending", GetCurrentProcessId(), cur_core_ts, cur_core_sz, s_turbo_ver);
            s_boot_guard_armed.store(true, std::memory_order_release);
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
                if (s_boot_guard_armed.exchange(false, std::memory_order_acq_rel)) {
                    DeleteFileW(boot_guard_path());
                }
                return false;
            }
            append_trace_line(version_trace_path(),
                "MIGRATION_PARTIAL_MODE: allow_unknown_version=1 -> proceeding with strict byte-for-byte prologue verification per hook.");
        } else {
            DeleteFileW(pending_update_path());
        }

        if (s_mcfg.enable_crash_tracer && !s_core_id_override) {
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
            return false;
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
            crash_handlers_installed() ? 1 : 0
        );
        append_trace_line(version_trace_path(), line);
    }

    // Lock-free / alloc-free re-assertion of our UEF at the front of the chain
    static void ensure_uef_chained() noexcept {
        if (!s_handlers_installed.load(std::memory_order_acquire)) return;
        LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(&unhandled_exception_filter);
        if (prev != &unhandled_exception_filter) {
            s_prev_uef.store(prev, std::memory_order_release);
        }
    }

    static void install_crash_handlers() noexcept {
        if (s_handlers_installed.exchange(true, std::memory_order_acq_rel)) return;
        install_thread_stack_guarantee(32768u);
        cache_known_modules(s_generation);
        if (s_init_tick_ms == 0ULL) s_init_tick_ms = GetTickCount64();

        LPTOP_LEVEL_EXCEPTION_FILTER prev = SetUnhandledExceptionFilter(&unhandled_exception_filter);
        if (prev != &unhandled_exception_filter) {
            s_prev_uef.store(prev, std::memory_order_release);
        }
        // Append at end of VEH list (First=0): handles StackOverflow/HeapCorruption directly and
        // re-asserts UEF for other fatal hardware codes without disturbing handled C++/CSP SEH.
        if (!s_veh_handle) {
            s_veh_handle = AddVectoredExceptionHandler(0, &vectored_fatal_prefilter);
        }
        if (!s_crt_handlers_installed) {
            s_prev_terminate = std::set_terminate(&crt_terminate_handler);
            s_prev_invparam  = _set_invalid_parameter_handler(&crt_invalid_param_handler);
            s_prev_purecall  = _set_purecall_handler(&crt_purecall_handler);
            s_prev_sigabrt   = std::signal(SIGABRT, &crt_abort_signal_handler);
            s_crt_handlers_installed = true;
        }
    }

    static void uninstall_crash_handlers() noexcept {
        if (!s_handlers_installed.exchange(false, std::memory_order_acq_rel)) return;
        if (s_crt_handlers_installed) {
            std::set_terminate(s_prev_terminate);
            _set_invalid_parameter_handler(s_prev_invparam);
            _set_purecall_handler(s_prev_purecall);
            std::signal(SIGABRT, s_prev_sigabrt ? s_prev_sigabrt : SIG_DFL);
            s_prev_terminate = nullptr;
            s_prev_invparam  = nullptr;
            s_prev_purecall  = nullptr;
            s_prev_sigabrt   = nullptr;
            s_crt_handlers_installed = false;
        }
        if (s_veh_handle) {
            RemoveVectoredExceptionHandler(s_veh_handle);
            s_veh_handle = nullptr;
        }
        LPTOP_LEVEL_EXCEPTION_FILTER prev = s_prev_uef.exchange(nullptr, std::memory_order_acq_rel);
        SetUnhandledExceptionFilter(prev); // Restores even when prev == nullptr!
        clear_emergency_crash_callbacks();
    }

private:
    struct CrashScratchBuf {
        CONTEXT          ctx_copy{};
        uint64_t         frames[24]{};
        char             buf[1024]{};
        char             mod_buf[192]{};
        char             hook_buf[128]{};
        char             shield_buf[320]{};
        char             utc[32]{};
    };
    static inline CrashScratchBuf s_scratch{};

    // Everything the dump helper thread uses. After a timeout the crash handler goes on while the helper may still
    // run, so this is separate from s_scratch, and the exception is a copy: the original is on the crashing stack.
    struct MiniDumpJob {
        struct DmpEnt { wchar_t name[MAX_PATH]; uint64_t ft; };
        DWORD              crash_tid   = 0u;
        HANDLE             done        = nullptr;
        HANDLE             block_until = nullptr; // tests only
        EXCEPTION_RECORD   record{};
        CONTEXT            context{};
        EXCEPTION_POINTERS pointers{};
        wchar_t            trace_path[MAX_PATH]{};
        char               buf[256]{};
        DmpEnt             ents[16]{};
        WIN32_FIND_DATAW   fd{};
        wchar_t            dump_dir[MAX_PATH]{};
        wchar_t            dmp_path[MAX_PATH]{};
        wchar_t            pat[MAX_PATH]{};
        wchar_t            delp[MAX_PATH]{};
    };
    static inline MiniDumpJob           s_dump_job{};
    static inline std::atomic<uint32_t> s_dump_running{0u}; // 1 = s_dump_job belongs to a dump

    // dbghelp.h declares MINIDUMP_EXCEPTION_INFORMATION under pshpack4.h. With the default packing dbghelp reads
    // the pointer from the wrong place, fails and leaves an empty file.
#pragma pack(push, 4)
    struct MiniDumpExceptionInfoPod {
        DWORD               ThreadId;
        PEXCEPTION_POINTERS ExceptionPointers;
        BOOL                ClientPointers;
    };
#pragma pack(pop)
    static_assert(sizeof(MiniDumpExceptionInfoPod) == 16u &&
                  offsetof(MiniDumpExceptionInfoPod, ThreadId) == 0u &&
                  offsetof(MiniDumpExceptionInfoPod, ExceptionPointers) == 4u &&
                  offsetof(MiniDumpExceptionInfoPod, ClientPointers) == 12u,
                  "must match MINIDUMP_EXCEPTION_INFORMATION");
    using MiniDumpWriteDumpFn = BOOL(WINAPI*)(
        HANDLE hProcess, DWORD ProcessId, HANDLE hFile, uint32_t DumpType,
        MiniDumpExceptionInfoPod* ExceptionParam, void* UserStreamParam, void* CallbackParam
    );

    static bool is_turbo_module_name(const char* name) noexcept {
        if (!name) return false;
        for (const char* p = name; *p; ++p) {
            if (_strnicmp(p, "CSP-Turbo", 9) == 0) return true;
        }
        return false;
    }

    static bool is_addr_in_turbo(uint64_t addr) noexcept {
        if (addr == 0ULL) return false;
        if (s_dll_base != 0ULL && addr >= s_dll_base && addr < s_dll_end) return true;
        const SharedCrashBlock* blk = detail::get_shared_crash_block();
        const uint32_t cnt = blk->module_count.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < cnt && i < SharedCrashBlock::kMaxMods; ++i) {
            const auto& m = blk->modules[i];
            if (m.base != 0ULL && addr >= m.base && addr < m.end && is_turbo_module_name(m.name)) {
                return true;
            }
        }
        return false;
    }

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

    // Strictly loader-lock-free: consults pre-cached module table first, then VirtualQuery AllocationBase.
    static bool format_module_rva(uint64_t addr, char* out, size_t cap) noexcept {
        if (addr == 0ULL) {
            std::snprintf(out, cap, "<null>+0x0");
            return false;
        }
        const SharedCrashBlock* blk = detail::get_shared_crash_block();
        const uint32_t cnt = blk->module_count.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < cnt && i < SharedCrashBlock::kMaxMods; ++i) {
            const auto& m = blk->modules[i];
            if (m.base != 0ULL && addr >= m.base && addr < m.end) {
                std::snprintf(out, cap, "%s+0x%llX (0x%llX)", m.name,
                              static_cast<unsigned long long>(addr - m.base),
                              static_cast<unsigned long long>(addr));
                return true;
            }
        }
        if (s_dll_base != 0ULL && addr >= s_dll_base && addr < s_dll_end) {
            std::snprintf(out, cap, "CSP-Turbo_gen%u.dll+0x%llX (0x%llX)", s_generation,
                          static_cast<unsigned long long>(addr - s_dll_base),
                          static_cast<unsigned long long>(addr));
            return true;
        }
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof(mbi)) == sizeof(mbi) &&
            mbi.AllocationBase != nullptr) {
            const uint64_t alloc_b = reinterpret_cast<uint64_t>(mbi.AllocationBase);
            std::snprintf(out, cap, "mod@0x%llX+0x%llX (0x%llX)",
                          static_cast<unsigned long long>(alloc_b),
                          static_cast<unsigned long long>(addr - alloc_b),
                          static_cast<unsigned long long>(addr));
            return true;
        }
        std::snprintf(out, cap, "<unbacked>+0x%llX", static_cast<unsigned long long>(addr));
        return false;
    }

    static USHORT unwind_from_context_pod(const CONTEXT* src_ctx, uint64_t* out_frames, USHORT max_frames) noexcept {
        if (!src_ctx || !out_frames || max_frames == 0) return 0;
        USHORT n = 0;
        __try {
            s_scratch.ctx_copy = *src_ctx;
            CONTEXT& c = s_scratch.ctx_copy;
            for (USHORT i = 0; i < max_frames; ++i) {
                out_frames[n++] = c.Rip;
                if (c.Rip == 0ULL && i > 0) break;
                DWORD64 img_base = 0;
                PRUNTIME_FUNCTION rf = (c.Rip != 0ULL) ? RtlLookupFunctionEntry(c.Rip, &img_base, nullptr) : nullptr;
                if (rf) {
                    PVOID hdata = nullptr;
                    DWORD64 estab = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, img_base, c.Rip, rf, &c, &hdata, &estab, nullptr);
                } else {
                    if (c.Rsp < 0x10000ULL) break;
                    const uint64_t ret = *reinterpret_cast<const uint64_t*>(c.Rsp);
                    c.Rip = ret;
                    c.Rsp += 8ULL;
                }
                if (c.Rip == 0ULL) break;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return n;
    }

    static void ensure_parent_dir_for_file(const wchar_t* file_path) noexcept {
        if (!file_path || !file_path[0]) return;
        wchar_t dir[MAX_PATH]{};
        wcsncpy_s(dir, file_path, _TRUNCATE);
        wchar_t* slash = std::wcsrchr(dir, L'\\');
        if (!slash) slash = std::wcsrchr(dir, L'/');
        if (slash && slash > dir) {
            *slash = L'\0';
            CreateDirectoryW(dir, nullptr);
        }
    }

    static void invoke_emergency_cb_pod(EmergencyCrashCallbackFn cb, uint32_t exc_code, HANDLE hTraceFile) noexcept {
        __try {
            cb(exc_code, hTraceFile);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static void run_emergency_callbacks(uint32_t exc_code, HANDLE hTraceFile) noexcept {
        const uint32_t n = s_emergency_cb_count.load(std::memory_order_acquire);
        for (uint32_t i = 0; i < n && i < kMaxEmergencyCallbacks; ++i) {
            EmergencyCrashCallbackFn cb = s_emergency_cbs[i];
            if (cb) invoke_emergency_cb_pod(cb, exc_code, hTraceFile);
        }
    }

    // Adds the result of the dump to the crash trace. The trace file is already closed at this point.
    static void trace_minidump_result(const wchar_t* trace_file_path, const char* line) noexcept {
        HANDLE h = CreateFileW((trace_file_path && trace_file_path[0]) ? trace_file_path : crash_trace_path(),
                               FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        append_raw_crash(h, line);
        CloseHandle(h);
    }

    // Runs on the helper thread and touches nothing but s_dump_job.
    static void write_minidump_and_prune() noexcept {
        const wchar_t* trace_file_path = s_dump_job.trace_path;
        char* note = s_dump_job.buf;
        constexpr size_t kNoteCap = sizeof(s_dump_job.buf);
        // Dynamically loaded only on fatal crash -> zero static dbghelp.dll PE import!
        HMODULE hDbg = LoadLibraryW(L"dbghelp.dll");
        auto fn_dump = hDbg ? reinterpret_cast<MiniDumpWriteDumpFn>(GetProcAddress(hDbg, "MiniDumpWriteDump")) : nullptr;
        if (!fn_dump) {
            std::snprintf(note, kNoteCap, "MiniDump: failed, dbghelp not available (error=0x%08lX)\r\n", GetLastError());
            trace_minidump_result(trace_file_path, note);
            if (hDbg) FreeLibrary(hDbg);
            return;
        }
        wchar_t* dump_dir = s_dump_job.dump_dir;
        dump_dir[0] = L'\0';
        if (trace_file_path && trace_file_path[0]) {
            wcsncpy_s(dump_dir, MAX_PATH, trace_file_path, _TRUNCATE);
            wchar_t* slash = std::wcsrchr(dump_dir, L'\\');
            if (!slash) slash = std::wcsrchr(dump_dir, L'/');
            if (slash) *slash = L'\0';
            else dump_dir[0] = L'\0';
        }
        if (dump_dir[0] == L'\0') {
            wcsncpy_s(dump_dir, MAX_PATH, paths::log_dir(), _TRUNCATE);
        }
        if (dump_dir[0] == L'\0') {
            FreeLibrary(hDbg);
            return;
        }
        CreateDirectoryW(dump_dir, nullptr);

        SYSTEMTIME st{};
        GetSystemTime(&st);
        wchar_t* dmp_path = s_dump_job.dmp_path;
        std::swprintf(dmp_path, MAX_PATH, L"%s\\csp_turbo_crash_%lu_%04u%02u%02uT%02u%02u%02uZ.dmp",
                      dump_dir, static_cast<unsigned long>(GetCurrentProcessId()),
                      st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        // MiniDumpWriteDump reads back what it wrote, so the handle needs both rights.
        HANDLE hf = CreateFileW(dmp_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            std::snprintf(note, kNoteCap, "MiniDump: failed, file not created (error=0x%08lX)\r\n", GetLastError());
            trace_minidump_result(trace_file_path, note);
        } else {
            MiniDumpExceptionInfoPod mei{};
            mei.ThreadId          = s_dump_job.crash_tid; // not this helper thread
            mei.ExceptionPointers = &s_dump_job.pointers;
            mei.ClientPointers    = FALSE;
            // MiniDumpNormal (0) | MiniDumpWithThreadInfo (0x1000)
            DWORD first_err = 0u, retry_err = 0u;
            bool ok = fn_dump(GetCurrentProcess(), GetCurrentProcessId(), hf, 0x00001000u, &mei, nullptr, nullptr) != 0;
            const bool with_exception = ok;
            if (!ok) {
                // A dump without the exception still has every thread's stack: better than none.
                first_err = GetLastError();
                LARGE_INTEGER zero{};
                SetFilePointerEx(hf, zero, nullptr, FILE_BEGIN);
                SetEndOfFile(hf);
                ok = fn_dump(GetCurrentProcess(), GetCurrentProcessId(), hf, 0x00001000u, nullptr, nullptr, nullptr) != 0;
                if (!ok) retry_err = GetLastError();
            }
            LARGE_INTEGER size{};
            GetFileSizeEx(hf, &size);
            CloseHandle(hf);
            if (!ok || size.QuadPart == 0) DeleteFileW(dmp_path); // unusable, and it would take a real dump's place
            std::snprintf(note, kNoteCap, "MiniDump: %s bytes=%lld exception=%d first_error=0x%08lX retry_error=0x%08lX\r\n",
                          ok ? "ok" : "failed", static_cast<long long>(size.QuadPart), with_exception ? 1 : 0,
                          first_err, retry_err);
            trace_minidump_result(trace_file_path, note);
        }

        // Keep newest 3 minidumps
        wchar_t* pat = s_dump_job.pat;
        std::swprintf(pat, MAX_PATH, L"%s\\csp_turbo_crash_*.dmp", dump_dir);
        auto* ents = s_dump_job.ents;
        size_t cnt = 0;
        std::memset(&s_dump_job.fd, 0, sizeof(s_dump_job.fd));
        HANDLE hFind = FindFirstFileW(pat, &s_dump_job.fd);
        if (hFind != INVALID_HANDLE_VALUE) {
            do {
                if ((s_dump_job.fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
                if (s_dump_job.fd.nFileSizeLow == 0u && s_dump_job.fd.nFileSizeHigh == 0u) {
                    // Older versions left empty dumps: they must not count as one of the three newest.
                    std::swprintf(s_dump_job.delp, MAX_PATH, L"%s\\%s", dump_dir, s_dump_job.fd.cFileName);
                    DeleteFileW(s_dump_job.delp);
                    continue;
                }
                if (cnt < 16u) {
                    wcsncpy_s(ents[cnt].name, s_dump_job.fd.cFileName, _TRUNCATE);
                    ents[cnt].ft = (static_cast<uint64_t>(s_dump_job.fd.ftLastWriteTime.dwHighDateTime) << 32) |
                                   s_dump_job.fd.ftLastWriteTime.dwLowDateTime;
                    ++cnt;
                }
            } while (FindNextFileW(hFind, &s_dump_job.fd));
            FindClose(hFind);
        }
        for (size_t i = 0; i < cnt; ++i) {
            for (size_t j = i + 1u; j < cnt; ++j) {
                if (ents[j].ft > ents[i].ft) {
                    const MiniDumpJob::DmpEnt tmp = ents[i];
                    ents[i] = ents[j];
                    ents[j] = tmp;
                }
            }
        }
        for (size_t i = 3u; i < cnt; ++i) {
            wchar_t* delp = s_dump_job.delp;
            std::swprintf(delp, MAX_PATH, L"%s\\%s", dump_dir, ents[i].name);
            DeleteFileW(delp);
        }
        FreeLibrary(hDbg);
    }

    static void write_minidump_and_prune_seh() noexcept {
        __try {
            write_minidump_and_prune();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static DWORD WINAPI minidump_thread_proc(LPVOID) noexcept {
        const HANDLE done = s_dump_job.done; // the job may belong to another dump as soon as s_dump_running is 0
        if (s_dump_job.block_until) WaitForSingleObject(s_dump_job.block_until, INFINITE);
        write_minidump_and_prune_seh();
        s_dump_running.store(0u, std::memory_order_release);
        SetEvent(done);
        return 0u;
    }

    static bool copy_exception_to_job_seh(const EXCEPTION_POINTERS* ep) noexcept {
        __try {
            if (!ep->ExceptionRecord || !ep->ContextRecord) return false;
            s_dump_job.record  = *ep->ExceptionRecord;
            s_dump_job.context = *ep->ContextRecord;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        s_dump_job.record.ExceptionRecord = nullptr; // a nested record is on the crashing stack as well
        s_dump_job.context.ContextFlags &= ~(CONTEXT_XSTATE & ~CONTEXT_AMD64); // that part lies behind the CONTEXT and is not copied
        s_dump_job.pointers.ExceptionRecord = &s_dump_job.record;
        s_dump_job.pointers.ContextRecord   = &s_dump_job.context;
        return true;
    }

    // Writes the dump on a helper thread and waits for it at most `timeout_ms`. Loading dbghelp needs the loader
    // lock, and the thread that holds it may be waiting for the crashing one: on this thread that would freeze
    // Clip Studio for good. A new thread cannot start either while the lock is held, so that case ends in the timeout.
    static void write_minidump_on_helper(EXCEPTION_POINTERS* ep, const wchar_t* trace_file_path,
                                         DWORD timeout_ms, HANDLE block_until = nullptr) noexcept {
        if (!s_minidump_enabled.load(std::memory_order_acquire) || !ep) return;
        if (s_dump_running.exchange(1u, std::memory_order_acq_rel) != 0u) {
            trace_minidump_result(trace_file_path, "MiniDump: skipped, an earlier dump is still running\r\n");
            return;
        }
        if (!copy_exception_to_job_seh(ep)) {
            s_dump_running.store(0u, std::memory_order_release);
            trace_minidump_result(trace_file_path, "MiniDump: skipped, exception not readable\r\n");
            return;
        }
        s_dump_job.crash_tid   = GetCurrentThreadId();
        s_dump_job.block_until = block_until;
        wcsncpy_s(s_dump_job.trace_path, trace_file_path ? trace_file_path : L"", _TRUNCATE);
        // An event and not the thread handle: a finished thread still needs the loader lock to exit.
        const HANDLE done   = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        s_dump_job.done     = done;
        const HANDLE thread = done ? CreateThread(nullptr, 0, &minidump_thread_proc, nullptr, 0, nullptr) : nullptr;
        if (!thread) {
            if (done) CloseHandle(done);
            s_dump_running.store(0u, std::memory_order_release);
            trace_minidump_result(trace_file_path, "MiniDump: skipped, no thread\r\n");
            return;
        }
        CloseHandle(thread);
        if (WaitForSingleObject(done, timeout_ms) == WAIT_OBJECT_0) {
            CloseHandle(done);
        } else {
            // The helper may still finish: it keeps the job, and `done` stays open for it.
            trace_minidump_result(trace_file_path, "MiniDump: timed out\r\n");
        }
    }

    static bool is_hardware_fatal_code(DWORD code) noexcept {
        switch (code) {
            case EXCEPTION_ACCESS_VIOLATION:
            case EXCEPTION_ILLEGAL_INSTRUCTION:
            case EXCEPTION_PRIV_INSTRUCTION:
            case EXCEPTION_INT_DIVIDE_BY_ZERO:
            case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            case STATUS_STACK_OVERFLOW:
            case 0xC0000374u: // STATUS_HEAP_CORRUPTION
                return true;
            default:
                return false;
        }
    }

    static LONG CALLBACK vectored_fatal_prefilter(EXCEPTION_POINTERS* ep) noexcept {
        if (!s_handlers_installed.load(std::memory_order_acquire)) return EXCEPTION_CONTINUE_SEARCH;
        if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
        const DWORD code = ep->ExceptionRecord->ExceptionCode;
        if (!is_hardware_fatal_code(code)) return EXCEPTION_CONTINUE_SEARCH;

        // Inside CrashShield/CSP-Turbo's own SEH guard: let local __except catch cleanly!
        if (tls_turbo_seh_depth() > 0u) return EXCEPTION_CONTINUE_SEARCH;

        // Re-assert our UEF right before unwinding so even if CSP/CRT/hostile code overwrote
        // SetUnhandledExceptionFilter earlier, unhandled faults still hit unhandled_exception_filter!
        ensure_uef_chained();

        // For non-recoverable Stack Overflow / Heap Corruption, flush emergency state right away
        // because Windows fast-fail or missing frame handlers may terminate before UEF runs.
        if (code == STATUS_STACK_OVERFLOW || code == 0xC0000374u) {
            emit_fatal_crash_report(ep, nullptr, nullptr, true);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    static void emit_fatal_crash_report(
        EXCEPTION_POINTERS* ep,
        const char*         crt_kind,
        const char*         crt_detail,
        bool                is_fatal
    ) noexcept {
        const DWORD tid = GetCurrentThreadId();
        if (s_crash_dump_lock.exchange(1u, std::memory_order_acq_rel) != 0u) {
            if (s_dump_owner_tid.load(std::memory_order_acquire) == tid) return;
            for (int iter = 0; iter < 300; ++iter) {
                if (s_crash_dump_lock.load(std::memory_order_acquire) == 0u) break;
                Sleep(5);
            }
            if (is_fatal) FatalCrashLatch::mark_fatal_crash();
            return;
        }
        s_dump_owner_tid.store(tid, std::memory_order_release);

        const uint32_t code = ep && ep->ExceptionRecord ? static_cast<uint32_t>(ep->ExceptionRecord->ExceptionCode) : 0xE0435254u;
        const uint64_t now_ms = GetTickCount64();
        if (s_last_dump_tid == tid && s_last_dump_code == code && now_ms >= s_last_dump_ms && (now_ms - s_last_dump_ms) < 2000ULL) {
            // Avoid duplicate VEH -> UEF dump for the exact same fatal fault
            if (is_fatal) FatalCrashLatch::mark_fatal_crash();
            s_dump_owner_tid.store(0u, std::memory_order_release);
            s_crash_dump_lock.store(0u, std::memory_order_release);
            return;
        }
        s_last_dump_tid  = tid;
        s_last_dump_code = code;
        s_last_dump_ms   = now_ms;

        if (is_fatal) {
            FatalCrashLatch::mark_fatal_crash();
        }

        USHORT nframes = 0;
        if (ep && ep->ContextRecord) {
            nframes = unwind_from_context_pod(ep->ContextRecord, s_scratch.frames, 24);
        } else {
            void* raw_frames[24]{};
            nframes = RtlCaptureStackBackTrace(1, 24, raw_frames, nullptr);
            for (USHORT i = 0; i < nframes; ++i) s_scratch.frames[i] = reinterpret_cast<uint64_t>(raw_frames[i]);
        }

        const uint64_t rip = (ep && ep->ContextRecord) ? ep->ContextRecord->Rip : (nframes > 0 ? s_scratch.frames[0] : 0ULL);
        bool turbo_involved = is_addr_in_turbo(rip);
        for (USHORT i = 0; i < nframes && !turbo_involved; ++i) {
            if (is_addr_in_turbo(s_scratch.frames[i])) turbo_involved = true;
        }

        const wchar_t* trace_p = crash_trace_path();
        if (s_crash_trace_override[0] == L'\0') {
            paths::ensure_log_dir();
        } else {
            ensure_parent_dir_for_file(trace_p);
        }

        HANDLE h = CreateFileW(trace_p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            format_utc_now(s_scratch.utc, sizeof(s_scratch.utc));
            append_raw_crash(h, "========================================================================\r\n");
            std::snprintf(s_scratch.buf, sizeof(s_scratch.buf),
                          "[%s] UNHANDLED CRASH | CSP=%s (sha=%.16s) | Turbo=v%s gen=%u | pid=%lu tid=%lu | turbo_involved=%d\r\n",
                          s_scratch.utc, s_host.file_version, s_host.sha256_lower, s_turbo_ver, s_generation,
                          static_cast<unsigned long>(GetCurrentProcessId()),
                          static_cast<unsigned long>(tid),
                          turbo_involved ? 1 : 0);
            append_raw_crash(h, s_scratch.buf);

            if (ep && ep->ExceptionRecord) {
                const auto* er  = ep->ExceptionRecord;
                const auto* ctx = ep->ContextRecord;
                format_module_rva(rip, s_scratch.mod_buf, sizeof(s_scratch.mod_buf));
                describe_addr_in_hooks(rip, s_scratch.hook_buf, sizeof(s_scratch.hook_buf));
                std::snprintf(s_scratch.buf, sizeof(s_scratch.buf),
                              "Exception=0x%08lX Flags=0x%08lX RIP=%s%s\r\n",
                              static_cast<unsigned long>(er->ExceptionCode),
                              static_cast<unsigned long>(er->ExceptionFlags),
                              s_scratch.mod_buf, s_scratch.hook_buf);
                append_raw_crash(h, s_scratch.buf);

                if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
                    const char* op = (er->ExceptionInformation[0] == 0) ? "READ"
                                   : (er->ExceptionInformation[0] == 1) ? "WRITE"
                                   : (er->ExceptionInformation[0] == 8) ? "DEP" : "OTHER";
                    std::snprintf(s_scratch.buf, sizeof(s_scratch.buf), "AccessViolation: op=%s fault_addr=0x%llX\r\n",
                                  op, static_cast<unsigned long long>(er->ExceptionInformation[1]));
                    append_raw_crash(h, s_scratch.buf);
                }

                if (ctx) {
                    std::snprintf(s_scratch.buf, sizeof(s_scratch.buf),
                                  "Regs: RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX\r\n"
                                  "      RSI=0x%llX RDI=0x%llX RBP=0x%llX RSP=0x%llX\r\n"
                                  "      R8 =0x%llX R9 =0x%llX R10=0x%llX R11=0x%llX\r\n"
                                  "      R12=0x%llX R13=0x%llX R14=0x%llX R15=0x%llX\r\n",
                                  ctx->Rax, ctx->Rbx, ctx->Rcx, ctx->Rdx,
                                  ctx->Rsi, ctx->Rdi, ctx->Rbp, ctx->Rsp,
                                  ctx->R8,  ctx->R9,  ctx->R10, ctx->R11,
                                  ctx->R12, ctx->R13, ctx->R14, ctx->R15);
                    append_raw_crash(h, s_scratch.buf);
                }
            } else {
                std::snprintf(s_scratch.buf, sizeof(s_scratch.buf), "Exception=%s Detail=%s\r\n",
                              crt_kind ? crt_kind : "CRT_FATAL", crt_detail ? crt_detail : "(none)");
                append_raw_crash(h, s_scratch.buf);
            }

            CrashShieldRegistry::get().format_stats_summary(s_scratch.shield_buf, sizeof(s_scratch.shield_buf));
            std::snprintf(s_scratch.buf, sizeof(s_scratch.buf), "CrashShield: %s | busy_mask=0x%X\r\n",
                          s_scratch.shield_buf, BusyOpTracker::current_mask());
            append_raw_crash(h, s_scratch.buf);

            append_raw_crash(h, "Stack Backtrace:\r\n");
            for (USHORT i = 0; i < nframes; ++i) {
                const uint64_t a = s_scratch.frames[i];
                format_module_rva(a, s_scratch.mod_buf, sizeof(s_scratch.mod_buf));
                describe_addr_in_hooks(a, s_scratch.hook_buf, sizeof(s_scratch.hook_buf));
                std::snprintf(s_scratch.buf, sizeof(s_scratch.buf), "  #%02u %s%s\r\n",
                              static_cast<unsigned>(i), s_scratch.mod_buf, s_scratch.hook_buf);
                append_raw_crash(h, s_scratch.buf);
            }

            const uint32_t cur = tls_hook_breadcrumbs.cursor;
            if (cur > 0) {
                append_raw_crash(h, "Recent Thread Hook Breadcrumbs (newest first):\r\n");
                const uint32_t show = (cur < ThreadHookBreadcrumbs::kCap) ? cur : ThreadHookBreadcrumbs::kCap;
                for (uint32_t k = 0; k < show; ++k) {
                    const uint32_t idx = (cur - 1u - k) & (ThreadHookBreadcrumbs::kCap - 1u);
                    if (!tls_hook_breadcrumbs.names[idx]) continue;
                    std::snprintf(s_scratch.buf, sizeof(s_scratch.buf), "  -%02u %s (rva=0x%llX qpc=%llu)\r\n",
                                  k, tls_hook_breadcrumbs.names[idx],
                                  static_cast<unsigned long long>(tls_hook_breadcrumbs.rvas[idx]),
                                  static_cast<unsigned long long>(tls_hook_breadcrumbs.qpc[idx]));
                    append_raw_crash(h, s_scratch.buf);
                }
            }

            run_emergency_callbacks(code, h);
            FlushFileBuffers(h);
            CloseHandle(h);
        } else {
            run_emergency_callbacks(code, INVALID_HANDLE_VALUE);
        }

        if (ep && code != 0xC0000374u) {
            write_minidump_on_helper(ep, trace_p, kMiniDumpTimeoutMs);
            s_last_dump_ms = GetTickCount64(); // a slow dump must not make the same fault look like a new one
        }

        const uint64_t uptime_ms = GetTickCount64() - s_init_tick_ms;
        if (s_mcfg.crash_loop_guard && turbo_involved && uptime_ms < kBootGuardHealthyMs) {
            s_boot_guard_armed.store(false, std::memory_order_release);
            uint32_t cur_core_ts = 0u, cur_core_sz = 0u;
            read_self_pe_build_id(cur_core_ts, cur_core_sz);
            write_boot_guard_file("boot_crash_detected", GetCurrentProcessId(), cur_core_ts, cur_core_sz, s_turbo_ver);
        }

        s_dump_owner_tid.store(0u, std::memory_order_release);
        s_crash_dump_lock.store(0u, std::memory_order_release);
    }

    static void log_crt_fatal_event(const char* kind, const char* detail) noexcept {
        emit_fatal_crash_report(nullptr, kind, detail, true);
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

    static void __cdecl crt_abort_signal_handler(int /*sig*/) noexcept {
        log_crt_fatal_event("CRT_SIGABRT", "SIGABRT abort raised");
        std::_Exit(3);
    }

    static LONG WINAPI unhandled_exception_filter(EXCEPTION_POINTERS* ep) noexcept {
        if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
            LPTOP_LEVEL_EXCEPTION_FILTER prev = s_prev_uef.load(std::memory_order_acquire);
            return prev ? prev(ep) : EXCEPTION_CONTINUE_SEARCH;
        }
        emit_fatal_crash_report(ep, nullptr, nullptr, true);
        LPTOP_LEVEL_EXCEPTION_FILTER prev = s_prev_uef.load(std::memory_order_acquire);
        if (prev && prev != &unhandled_exception_filter) {
            return prev(ep);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
};

} // namespace csp_turbo
