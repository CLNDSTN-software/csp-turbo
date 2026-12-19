// Hardened CSP-Turbo loader shim installed in:
//   <CSP Install Dir>\CLIP STUDIO PAINT\PlugIn\PAINT\CSP-Turbo.dll
//
// Security contract:
//   1. Resolves CSP-Turbo-Core.dll from its own module directory (or an optional
//      compile-time CSP_TURBO_CORE_DIR override) and loads ONLY via an absolute
//      path with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
//      (never relative paths or PATH search).
//   2. Refuses a core or shadow copy that is a reparse point/junction OR sits under any
//      parent directory that is a reparse point/junction (checks every path component + handle).
//   3. Logs every load attempt (UTC ISO-8601 time, PID, status, exact SHA-256, size, path)
//      to csp_turbo_shim.log in the writable CSP-Turbo logs directory.
//   4. Kill switch: if a DISABLED file exists next to CSP-Turbo-Core.dll, loads nothing and CSP runs stock.
//   5. Never crashes CSP: SEH-guarded load and dispatch; any failure returns *result = 0.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

namespace {

struct ShimPaths {
    wchar_t core_dir[MAX_PATH]{};
    wchar_t core_src[MAX_PATH]{};
    wchar_t shadow_dir[MAX_PATH]{};
    wchar_t kill_switch[MAX_PATH]{};
    wchar_t load_guard_path[MAX_PATH]{};
    wchar_t log_dir[MAX_PATH]{};
    wchar_t log_path[MAX_PATH]{};
    bool    initialized = false;
};

static ShimPaths g_paths{};

static bool shim_dir_writable(const wchar_t* dir) {
    if (!dir || !dir[0]) return false;
    const DWORD attrs = GetFileAttributesW(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) return false;
    wchar_t probe[MAX_PATH]{};
    if (GetTempFileNameW(dir, L"cst", 0, probe) == 0) return false;
    DeleteFileW(probe);
    return true;
}

static void init_shim_paths() {
    if (g_paths.initialized) return;
    g_paths.initialized = true;

#ifdef CSP_TURBO_CORE_DIR
    wcsncpy_s(g_paths.core_dir, CSP_TURBO_CORE_DIR, _TRUNCATE);
#else
    HMODULE hSelf = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&init_shim_paths),
            &hSelf) && hSelf) {
        GetModuleFileNameW(hSelf, g_paths.core_dir, MAX_PATH);
        wchar_t* slash = std::wcsrchr(g_paths.core_dir, L'\\');
        if (slash) *slash = L'\0';
    }
#endif
    size_t len = std::wcslen(g_paths.core_dir);
    while (len > 3 && (g_paths.core_dir[len - 1] == L'\\' || g_paths.core_dir[len - 1] == L'/')) {
        g_paths.core_dir[--len] = L'\0';
    }

    std::swprintf(g_paths.core_src, MAX_PATH, L"%s\\CSP-Turbo-Core.dll", g_paths.core_dir);
    std::swprintf(g_paths.kill_switch, MAX_PATH, L"%s\\DISABLED", g_paths.core_dir);

    wchar_t data_dir[MAX_PATH]{};
    if (shim_dir_writable(g_paths.core_dir)) {
        std::swprintf(g_paths.shadow_dir, MAX_PATH, L"%s\\loaded", g_paths.core_dir);
        // Check if parent directory has a writable tmp/ folder (portable layout), else <core_dir>\logs
        wchar_t parent[MAX_PATH]{};
        wcsncpy_s(parent, g_paths.core_dir, _TRUNCATE);
        wchar_t* pslash = std::wcsrchr(parent, L'\\');
        if (pslash && _wcsicmp(pslash + 1, L"bin") == 0) {
            *pslash = L'\0';
            wchar_t tmp_cand[MAX_PATH]{};
            std::swprintf(tmp_cand, MAX_PATH, L"%s\\tmp", parent);
            if (shim_dir_writable(tmp_cand)) {
                wcsncpy_s(g_paths.log_dir, tmp_cand, _TRUNCATE);
            } else {
                std::swprintf(g_paths.log_dir, MAX_PATH, L"%s\\logs", parent);
            }
        } else {
            std::swprintf(g_paths.log_dir, MAX_PATH, L"%s\\logs", g_paths.core_dir);
        }
    } else {
        wchar_t local_app[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH);
        if (n > 0 && n < MAX_PATH - 32) {
            std::swprintf(data_dir, MAX_PATH, L"%s\\CSP-Turbo", local_app);
            CreateDirectoryW(data_dir, nullptr);
            std::swprintf(g_paths.shadow_dir, MAX_PATH, L"%s\\loaded", data_dir);
            std::swprintf(g_paths.log_dir, MAX_PATH, L"%s\\logs", data_dir);
        } else {
            std::swprintf(g_paths.shadow_dir, MAX_PATH, L"%s\\loaded", g_paths.core_dir);
            std::swprintf(g_paths.log_dir, MAX_PATH, L"%s\\logs", g_paths.core_dir);
        }
    }
    std::swprintf(g_paths.log_path, MAX_PATH, L"%s\\csp_turbo_shim.log", g_paths.log_dir);
    std::swprintf(g_paths.load_guard_path, MAX_PATH, L"%s\\csp_turbo_shim_load_guard.flag", g_paths.log_dir);
}

static bool read_load_guard_contains_sha(const wchar_t* path, const char* sha_hex) {
    if (!path || !sha_hex || !sha_hex[0]) return false;
    HANDLE hg = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hg == INVALID_HANDLE_VALUE) return false;
    char buf[256]{};
    DWORD rd = 0;
    const BOOL ok = ReadFile(hg, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(hg);
    if (!ok || rd == 0) return false;
    buf[rd] = '\0';
    return std::strstr(buf, sha_hex) != nullptr;
}

static void write_load_guard(const wchar_t* path, const char* sha_hex) {
    if (!path || !sha_hex || !sha_hex[0]) return;
    CreateDirectoryW(g_paths.log_dir, nullptr);
    HANDLE hg = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (hg == INVALID_HANDLE_VALUE) return;
    char buf[160]{};
    const int n = std::snprintf(buf, sizeof(buf), "sha256=%s pid=%lu\r\n",
                                sha_hex, static_cast<unsigned long>(GetCurrentProcessId()));
    if (n > 0) {
        DWORD wr = 0;
        WriteFile(hg, buf, static_cast<DWORD>(n), &wr, nullptr);
    }
    FlushFileBuffers(hg);
    CloseHandle(hg);
}

using TriglavPluginCallFn = void(__cdecl*)(int* result, void* data, int selector, void* server);

static std::atomic<bool>    g_loaded{false};
static TriglavPluginCallFn  g_core_entry = nullptr;

// Format current UTC time as ISO-8601 (YYYY-MM-DDTHH:MM:SSZ).
static void format_utc_now(char* buf, size_t cap) {
    SYSTEMTIME st{};
    GetSystemTime(&st);
    std::snprintf(
        buf, cap, "%04u-%02u-%02uT%02u:%02u:%02uZ",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond
    );
}

// Requirement 3: Log every load event (UTC time, PID, status, size, SHA-256, path) in project folder.
static void log_shim_event(
    const char* status,
    uint64_t size_bytes,
    const char* sha256_hex,
    const wchar_t* path,
    DWORD win32_err = 0
) {
    init_shim_paths();
    CreateDirectoryW(g_paths.log_dir, nullptr);
    char utc[32]{};
    format_utc_now(utc, sizeof(utc));

    char path_utf8[MAX_PATH * 2]{};
    if (path && path[0]) {
        WideCharToMultiByte(CP_UTF8, 0, path, -1, path_utf8, static_cast<int>(sizeof(path_utf8)), nullptr, nullptr);
    } else {
        std::snprintf(path_utf8, sizeof(path_utf8), "-");
    }

    FILE* f = nullptr;
    if (_wfopen_s(&f, g_paths.log_path, L"a") == 0 && f) {
        std::fprintf(
            f,
            "%s pid=%lu status=%s size=%llu sha256=%s err=%lu path=%s\n",
            utc,
            static_cast<unsigned long>(GetCurrentProcessId()),
            status ? status : "UNKNOWN",
            static_cast<unsigned long long>(size_bytes),
            (sha256_hex && sha256_hex[0]) ? sha256_hex : "-",
            static_cast<unsigned long>(win32_err),
            path_utf8
        );
        std::fclose(f);
    }
}

// Requirement 2: Check attributes on the target path AND every parent folder down from drive root.
// Returns true ONLY if the drive root, every parent directory, and the target itself exist and
// have NO FILE_ATTRIBUTE_REPARSE_POINT bit set. If expect_file is true, also rejects directories.
static bool verify_no_reparse_points(const wchar_t* full_path, bool expect_file) {
    if (!full_path || full_path[0] == L'\0' || full_path[1] != L':' || full_path[2] != L'\\') {
        return false; // Must be a drive-anchored absolute path (e.g. C:\...)
    }

    wchar_t prefix[MAX_PATH]{};
    const size_t len = std::wcslen(full_path);
    if (len >= MAX_PATH) return false;

    // 1. Check drive root (e.g. "C:\")
    prefix[0] = full_path[0];
    prefix[1] = L':';
    prefix[2] = L'\\';
    prefix[3] = L'\0';
    DWORD root_attrs = GetFileAttributesW(prefix);
    if (root_attrs == INVALID_FILE_ATTRIBUTES || (root_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return false;
    }

    // 2. Check every parent directory component along the path
    for (size_t i = 3; i < len; ++i) {
        if (full_path[i] == L'\\') {
            std::wmemcpy(prefix, full_path, i);
            prefix[i] = L'\0';
            DWORD dir_attrs = GetFileAttributesW(prefix);
            if (dir_attrs == INVALID_FILE_ATTRIBUTES ||
                (dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
                (dir_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                return false;
            }
        }
    }

    // 3. Check final target itself
    DWORD final_attrs = GetFileAttributesW(full_path);
    if (final_attrs == INVALID_FILE_ATTRIBUTES || (final_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return false;
    }
    if (expect_file && (final_attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    if (!expect_file && (final_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    return true;
}

// Compute exact SHA-256 and file size from an open non-reparse handle, and optionally copy
// those exact verified bytes into a destination shadow file (eliminating hash/copy TOCTOU).
static bool hash_and_shadow_copy(
    const wchar_t* src_path,
    const wchar_t* dst_shadow_path,
    uint64_t* out_size,
    char out_sha256_hex[65],
    bool* out_shadow_written
) {
    *out_size = 0;
    out_sha256_hex[0] = '\0';
    *out_shadow_written = false;

    // Open with FILE_FLAG_OPEN_REPARSE_POINT so symlinks are opened directly and rejected below.
    HANDLE hSrc = CreateFileW(
        src_path,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    );
    if (hSrc == INVALID_HANDLE_VALUE) return false;

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(hSrc, &bhfi) ||
        (bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        CloseHandle(hSrc);
        return false;
    }

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        CloseHandle(hSrc);
        return false;
    }
    if (BCryptCreateHash(hAlg, &hHash, nullptr, 0, nullptr, 0, 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        CloseHandle(hSrc);
        return false;
    }

    // Attempt to open destination shadow file (non-reparse); if unavailable, we still hash cleanly.
    HANDLE hDst = INVALID_HANDLE_VALUE;
    if (dst_shadow_path && dst_shadow_path[0]) {
        hDst = CreateFileW(
            dst_shadow_path,
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
            nullptr
        );
        if (hDst != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION dst_info{};
            if (!GetFileInformationByHandle(hDst, &dst_info) ||
                (dst_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                CloseHandle(hDst);
                hDst = INVALID_HANDLE_VALUE;
            }
        }
    }

    uint8_t buf[65536];
    DWORD bytes_read = 0;
    uint64_t total = 0;
    bool read_ok = true;
    bool write_ok = (hDst != INVALID_HANDLE_VALUE);

    while (ReadFile(hSrc, buf, sizeof(buf), &bytes_read, nullptr)) {
        if (bytes_read == 0) break;
        total += bytes_read;
        if (BCryptHashData(hHash, buf, bytes_read, 0) != 0) {
            read_ok = false;
            break;
        }
        if (write_ok) {
            DWORD written = 0;
            if (!WriteFile(hDst, buf, bytes_read, &written, nullptr) || written != bytes_read) {
                write_ok = false;
            }
        }
    }
    if (GetLastError() != ERROR_SUCCESS && bytes_read != 0) {
        read_ok = false;
    }

    if (hDst != INVALID_HANDLE_VALUE) {
        CloseHandle(hDst);
        if (!read_ok || !write_ok) {
            DeleteFileW(dst_shadow_path);
            write_ok = false;
        }
    }

    uint8_t digest[32]{};
    bool hash_ok = read_ok && (BCryptFinishHash(hHash, digest, sizeof(digest), 0) == 0);

    BCryptDestroyHash(hHash);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    CloseHandle(hSrc);

    if (!hash_ok) return false;

    static constexpr char kHex[] = "0123456789ABCDEF";
    for (int i = 0; i < 32; ++i) {
        out_sha256_hex[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        out_sha256_hex[i * 2 + 1] = kHex[digest[i] & 0x0F];
    }
    out_sha256_hex[64] = '\0';
    *out_size = total;
    *out_shadow_written = write_ok;
    return true;
}

static void cleanup_old_shadows() {
    if (!verify_no_reparse_points(g_paths.shadow_dir, false)) return;
    wchar_t pattern[MAX_PATH]{};
    std::swprintf(pattern, MAX_PATH, L"%s\\CSP-Turbo-Core_*.dll", g_paths.shadow_dir);
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        wchar_t full[MAX_PATH]{};
        std::swprintf(full, MAX_PATH, L"%s\\%s", g_paths.shadow_dir, fd.cFileName);
        // Silently skips shadows held open by running processes; deletes dead ones.
        DeleteFileW(full);
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

static void load_core_impl() {
    init_shim_paths();

    // Pin shim so CSP's Triglav plugin LRU never unloads it.
    HMODULE self_pin = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
        reinterpret_cast<LPCWSTR>(&load_core_impl),
        &self_pin
    );

    // Kill switch — if DISABLED exists next to CSP-Turbo-Core.dll, load nothing.
    if (GetFileAttributesW(g_paths.kill_switch) != INVALID_FILE_ATTRIBUTES) {
        log_shim_event("DISABLED", 0, "-", g_paths.kill_switch);
        return;
    }

    // Verify core exists before reparse check for clearer diagnostics.
    if (GetFileAttributesW(g_paths.core_src) == INVALID_FILE_ATTRIBUTES) {
        log_shim_event("MISSING", 0, "-", g_paths.core_src, GetLastError());
        return;
    }

    // Refuse if core or ANY parent directory is a reparse point / junction.
    if (!verify_no_reparse_points(g_paths.core_src, true)) {
        log_shim_event("REFUSED_REPARSE", 0, "-", g_paths.core_src);
        return;
    }

    // Prepare shadow directory in the resolved writable shadow folder.
    CreateDirectoryW(g_paths.shadow_dir, nullptr);
    bool shadow_dir_safe = verify_no_reparse_points(g_paths.shadow_dir, false);
    wchar_t shadow_path[MAX_PATH]{};
    if (shadow_dir_safe) {
        cleanup_old_shadows();
        std::swprintf(shadow_path, MAX_PATH, L"%s\\CSP-Turbo-Core_%lu.dll", g_paths.shadow_dir, GetCurrentProcessId());
    }

    // Hash exact core bytes via non-reparse handle and write verified shadow copy in one pass.
    uint64_t core_size = 0;
    char sha256_hex[65]{};
    bool shadow_written = false;
    if (!hash_and_shadow_copy(
            g_paths.core_src,
            shadow_dir_safe ? shadow_path : nullptr,
            &core_size,
            sha256_hex,
            &shadow_written
        )) {
        log_shim_event("HASH_OR_REPARSE_FAILED", 0, "-", g_paths.core_src, GetLastError());
        return;
    }

    // Choose verified absolute path (shadow copy if written & reparse-free, else core path).
    const wchar_t* load_path = g_paths.core_src;
    if (shadow_written && verify_no_reparse_points(shadow_path, true)) {
        load_path = shadow_path;
    } else if (!verify_no_reparse_points(g_paths.core_src, true)) {
        log_shim_event("REFUSED_REPARSE", core_size, sha256_hex, g_paths.core_src);
        return;
    }

    // Dead-man's-switch guard against DllMain / static-init crashes (including __fastfail / 0xC0000409):
    if (GetFileAttributesW(g_paths.load_guard_path) != INVALID_FILE_ATTRIBUTES) {
        if (read_load_guard_contains_sha(g_paths.load_guard_path, sha256_hex)) {
            log_shim_event("SAFE_MODE_SHIM_LOAD_CRASH", core_size, sha256_hex, g_paths.load_guard_path);
            return;
        }
        DeleteFileW(g_paths.load_guard_path);
    }
    write_load_guard(g_paths.load_guard_path, sha256_hex);

    // Requirement 1: Load ONLY via absolute path + restricted search flags (never relative or PATH).
    HMODULE hCore = LoadLibraryExW(
        load_path,
        nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32
    );
    DeleteFileW(g_paths.load_guard_path);
    if (!hCore) {
        log_shim_event("LOAD_FAILED", core_size, sha256_hex, load_path, GetLastError());
        return;
    }

    auto entry = reinterpret_cast<TriglavPluginCallFn>(GetProcAddress(hCore, "TriglavPluginCall"));
    if (!entry) {
        log_shim_event("NO_EXPORT", core_size, sha256_hex, load_path, GetLastError());
        FreeLibrary(hCore);
        return;
    }

    g_core_entry = entry;
    // Requirement 3: Log successful load with UTC time, exact size, exact SHA-256, and loaded path.
    log_shim_event("LOADED", core_size, sha256_hex, load_path);
}

// Requirement 5: SEH-guarded loader so no unexpected failure can ever crash CSP.
static void load_core_once_safe() {
    bool expected = false;
    if (!g_loaded.compare_exchange_strong(expected, true)) return;

    __try {
        load_core_impl();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_core_entry = nullptr;
        log_shim_event("LOAD_EXCEPTION", 0, "-", g_paths.core_src, GetExceptionCode());
    }
}

// Requirement 5: SEH-guarded plugin dispatch; falls back cleanly to *result = 0.
static void call_core_safe(int* result, void* data, int selector, void* server) {
    TriglavPluginCallFn fn = g_core_entry;
    if (!fn) {
        if (result) *result = 0;
        return;
    }
    __try {
        fn(result, data, selector, server);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_core_entry = nullptr;
        log_shim_event("CALL_EXCEPTION", 0, "-", g_paths.core_src, GetExceptionCode());
        if (result) *result = 0;
    }
}

} // namespace

extern "C" __declspec(dllexport) void TriglavPluginCall(
    int* result,
    void* data,
    int selector,
    void* server
) {
    if (selector == 0x101) {
        load_core_once_safe();
    }
    call_core_safe(result, data, selector, server);
}

BOOL APIENTRY DllMain(HMODULE /*hModule*/, DWORD /*ul_reason_for_call*/, LPVOID /*lpReserved*/) {
    return TRUE;
}
