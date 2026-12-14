#pragma once
// CSP-Turbo 1-Click Installer — Core Logic (headless, unit-testable, OS-only APIs)
// Zero third-party dependencies: uses Windows BCrypt (SHA-256), Cabinet (LZMS),
// Version, Shell32, and Advapi32 only.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <bcrypt.h>
#include <compressapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winver.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "installer_payload_meta.hpp"

namespace csp_installer {

namespace fs = std::filesystem;

struct CspInstallInfo {
    std::wstring install_dir;
    std::wstring exe_path;
    std::wstring plugin_dir;
    std::wstring plugin_dll_path;
    std::wstring data_dir;           // where CSP-Turbo keeps csp_turbo.ini/history/actions/logs (mirrors turbo_paths.hpp)

    bool         exe_exists = false;
    std::wstring exe_version;
    std::string  exe_sha256;
    bool         exe_verified_compatible = false;

    bool         plugin_installed = false;
    std::wstring plugin_version;
    std::string  plugin_sha256;
    bool         plugin_matches_payload = false;

    bool         disabled_flag_plugin = false;
    bool         disabled_flag_local = false;
    bool         csp_running = false;
    bool         needs_elevation = false;
};

struct InstallOptions {
    std::wstring target_dir;
    std::wstring user_data_dir;      // override for %LOCALAPPDATA%\CSP-Turbo (also used by sandbox tests)
    bool         clear_disabled = true;
    bool         register_uninstaller = true;
    bool         remove_user_data = false;
    bool         is_test_sandbox = false;
    bool         elevated_child_only = false; // only touch privileged PlugIn\PAINT + HKLM Uninstall
};

// Outcome of a user-data cleanup pass. Every count reflects what is really left on disk.
struct CleanupReport {
    size_t       removed = 0;
    size_t       failed = 0;           // items still on disk that could not be removed or scheduled
    size_t       reboot_scheduled = 0; // items queued for deletion at next restart (elevated only)
    bool         refused = false;      // target folder failed the safety check; nothing was touched
    std::wstring first_failure;
    std::wstring relocated_self;       // where a running setup exe was moved out of the data folder
};

struct OperationResult {
    bool         ok = false;
    bool         cancelled = false;
    bool         needs_elevation = false;
    bool         csp_is_running = false;
    std::wstring error_title;
    std::wstring error_detail;
    std::wstring installed_path;
    uint64_t     bytes_written = 0;
};

using ProgressCallback = std::function<void(int percent, const std::wstring& status)>;

// ---------------------------------------------------------------------------
// String & Path Helpers
// ---------------------------------------------------------------------------

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

inline std::string wide_to_utf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::wstring to_lower_ascii(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

inline std::wstring trim_trailing_slashes(std::wstring p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) {
        p.pop_back();
    }
    return p;
}

inline std::wstring join_path(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    std::wstring res = a;
    if (res.back() != L'\\' && res.back() != L'/') res.push_back(L'\\');
    size_t start = 0;
    while (start < b.size() && (b[start] == L'\\' || b[start] == L'/')) ++start;
    res.append(b.substr(start));
    return res;
}

inline bool path_exists(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES;
}

inline bool is_directory(const std::wstring& p) {
    if (p.empty()) return false;
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

inline std::wstring get_self_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size() - 1) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

inline std::wstring get_default_user_data_dir() {
    PWSTR local_app_data = nullptr;
    std::wstring base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) && local_app_data) {
        base = local_app_data;
        CoTaskMemFree(local_app_data);
    } else {
        wchar_t env_buf[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", env_buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) base = env_buf;
    }
    if (base.empty()) return {};
    return join_path(base, L"CSP-Turbo");
}

inline bool is_process_elevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    BOOL ok = GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &sz);
    CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
}

inline std::wstring format_win32_error(DWORD err) {
    if (err == 0) return L"";
    LPWSTR msg = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
    std::wstring out;
    if (len > 0 && msg) {
        out.assign(msg, len);
        while (!out.empty() && (out.back() == L'\r' || out.back() == L'\n' || out.back() == L' ')) {
            out.pop_back();
        }
        LocalFree(msg);
    } else {
        wchar_t buf[64];
        swprintf_s(buf, L"Windows error %lu", static_cast<unsigned long>(err));
        out = buf;
    }
    return out;
}

// ---------------------------------------------------------------------------
// SHA-256 (Windows CNG / bcrypt.lib)
// ---------------------------------------------------------------------------

inline std::string bytes_to_hex_lower(const uint8_t* data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(len * 2, '\0');
    for (size_t i = 0; i < len; ++i) {
        out[i * 2]     = kHex[(data[i] >> 4) & 0xF];
        out[i * 2 + 1] = kHex[data[i] & 0xF];
    }
    return out;
}

inline std::string sha256_buffer(const void* data, size_t len) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string result;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, cb_data = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb_data, 0) == 0 && obj_len > 0) {
            std::vector<uint8_t> hash_obj(obj_len);
            if (BCryptCreateHash(alg, &hash, hash_obj.data(), obj_len, nullptr, 0, 0) == 0) {
                bool ok = true;
                const uint8_t* ptr = static_cast<const uint8_t*>(data);
                size_t rem = len;
                while (rem > 0) {
                    ULONG chunk = static_cast<ULONG>((std::min)(rem, static_cast<size_t>(1u << 28)));
                    if (BCryptHashData(hash, const_cast<PUCHAR>(ptr), chunk, 0) != 0) {
                        ok = false;
                        break;
                    }
                    ptr += chunk;
                    rem -= chunk;
                }
                if (ok) {
                    uint8_t digest[32] = {};
                    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                        result = bytes_to_hex_lower(digest, sizeof(digest));
                    }
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return result;
}

inline std::string sha256_file(const std::wstring& path) {
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return {};

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::string result;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, cb_data = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len), sizeof(obj_len), &cb_data, 0) == 0 && obj_len > 0) {
            std::vector<uint8_t> hash_obj(obj_len);
            if (BCryptCreateHash(alg, &hash, hash_obj.data(), obj_len, nullptr, 0, 0) == 0) {
                std::vector<uint8_t> buf(256 * 1024);
                DWORD read_bytes = 0;
                bool ok = true;
                while (ReadFile(hf, buf.data(), static_cast<DWORD>(buf.size()), &read_bytes, nullptr)) {
                    if (read_bytes == 0) break;
                    if (BCryptHashData(hash, buf.data(), read_bytes, 0) != 0) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    uint8_t digest[32] = {};
                    if (BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
                        result = bytes_to_hex_lower(digest, sizeof(digest));
                    }
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    CloseHandle(hf);
    return result;
}

inline void invalidate_sha256_cache_entry(const std::wstring& path);

struct Sha256CacheStore {
    struct Entry { uint64_t size; uint64_t mtime; std::string sha; };
    std::mutex mtx;
    std::unordered_map<std::wstring, Entry> map;
    static Sha256CacheStore& instance() {
        static Sha256CacheStore s;
        return s;
    }
};

inline void invalidate_sha256_cache_entry(const std::wstring& path) {
    auto& st = Sha256CacheStore::instance();
    std::lock_guard<std::mutex> lk(st.mtx);
    st.map.erase(to_lower_ascii(path));
}

// Cached SHA-256 lookup keyed by (lowercased path, file size, last write time)
// so periodic live UI refreshes never re-hash the 130 MB CLIPStudioPaint.exe.
inline std::string sha256_file_cached(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return {};
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    uint64_t mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime;

    auto& st = Sha256CacheStore::instance();
    std::wstring key = to_lower_ascii(path);
    {
        std::lock_guard<std::mutex> lk(st.mtx);
        auto it = st.map.find(key);
        if (it != st.map.end() && it->second.size == fsize && it->second.mtime == mtime) {
            return it->second.sha;
        }
    }
    std::string sha = sha256_file(path);
    if (!sha.empty()) {
        std::lock_guard<std::mutex> lk(st.mtx);
        st.map[key] = Sha256CacheStore::Entry{ fsize, mtime, sha };
    }
    return sha;
}

// ---------------------------------------------------------------------------
// PE VS_VERSION_INFO Reader (version.lib)
// ---------------------------------------------------------------------------

inline std::wstring read_pe_file_version(const std::wstring& path) {
    DWORD handle = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &handle);
    if (sz == 0) return {};
    std::vector<uint8_t> data(sz);
    if (!GetFileVersionInfoW(path.c_str(), handle, sz, data.data())) return {};

    // First try StringFileInfo\040904b0\FileVersion (preserves clean "1.0.3" or "1.0.2_dev_30")
    struct LangCp { WORD lang; WORD cp; };
    LangCp* trans = nullptr;
    UINT trans_len = 0;
    if (VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&trans), &trans_len) &&
        trans && trans_len >= sizeof(LangCp)) {
        wchar_t sub[64];
        swprintf_s(sub, L"\\StringFileInfo\\%04x%04x\\FileVersion", trans[0].lang, trans[0].cp);
        LPWSTR val = nullptr;
        UINT val_len = 0;
        if (VerQueryValueW(data.data(), sub, reinterpret_cast<void**>(&val), &val_len) && val && val_len > 0) {
            std::wstring s(val);
            while (!s.empty() && (s.back() == L' ' || s.back() == L'\0')) s.pop_back();
            if (!s.empty()) return s;
        }
    }

    // Fallback to VS_FIXEDFILEINFO numeric tuple
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT ffi_len = 0;
    if (VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&ffi), &ffi_len) && ffi && ffi_len >= sizeof(VS_FIXEDFILEINFO)) {
        wchar_t buf[64];
        swprintf_s(buf, L"%u.%u.%u.%u",
                   HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                   HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
        return buf;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Embedded LZMS Payload Extraction & Verification (cabinet.lib)
// ---------------------------------------------------------------------------

inline bool decompress_lzms_buffer(const void* comp_data, size_t comp_size,
                                   size_t expected_raw_size,
                                   std::vector<uint8_t>& out_bytes,
                                   std::wstring& out_error) {
    DECOMPRESSOR_HANDLE hDecomp = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &hDecomp)) {
        out_error = L"Could not initialize Windows LZMS decompressor (" + format_win32_error(GetLastError()) + L").";
        return false;
    }

    SIZE_T raw_size = expected_raw_size;
    if (raw_size == 0) {
        BOOL q = Decompress(hDecomp, comp_data, comp_size, nullptr, 0, &raw_size);
        if (!q && GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            out_error = L"Could not query embedded payload size (" + format_win32_error(GetLastError()) + L").";
            CloseDecompressor(hDecomp);
            return false;
        }
    }

    out_bytes.resize(raw_size);
    SIZE_T actual_size = 0;
    BOOL ok = Decompress(hDecomp, comp_data, comp_size, out_bytes.data(), out_bytes.size(), &actual_size);
    DWORD err = ok ? 0 : GetLastError();
    CloseDecompressor(hDecomp);
    if (!ok) {
        out_bytes.clear();
        out_error = L"Decompression failed (" + format_win32_error(err) + L").";
        return false;
    }
    out_bytes.resize(actual_size);
    return true;
}

inline bool extract_embedded_payload(HMODULE hMod, std::vector<uint8_t>& out_bytes, std::wstring& out_error) {
    HRSRC hRes = FindResourceW(hMod, MAKEINTRESOURCEW(kResIdTurboDll), RT_RCDATA);
    if (!hRes) {
        out_error = L"Embedded CSP-Turbo.dll resource is missing from this setup executable.";
        return false;
    }
    DWORD comp_size = SizeofResource(hMod, hRes);
    HGLOBAL hMem = LoadResource(hMod, hRes);
    if (!hMem || comp_size == 0) {
        out_error = L"Could not load embedded CSP-Turbo.dll resource.";
        return false;
    }
    const void* comp_ptr = LockResource(hMem);
    if (!comp_ptr) {
        out_error = L"Could not lock embedded CSP-Turbo.dll resource.";
        return false;
    }
    if (comp_size != kPayloadCompressedSize) {
        out_error = L"Embedded payload size does not match build metadata. Re-download the installer.";
        return false;
    }

    if (!decompress_lzms_buffer(comp_ptr, comp_size, kPayloadRawSize, out_bytes, out_error)) {
        return false;
    }
    if (out_bytes.size() != kPayloadRawSize) {
        out_bytes.clear();
        out_error = L"Extracted CSP-Turbo.dll size mismatch. The installer file may be corrupted.";
        return false;
    }
    std::string sha = sha256_buffer(out_bytes.data(), out_bytes.size());
    if (sha != kPayloadSha256) {
        out_bytes.clear();
        out_error = L"SHA-256 verification failed on extracted CSP-Turbo.dll. The installer file may be corrupted.";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Clip Studio Paint Detection & Running Check (Zero AV-sensitive Process APIs)
// ---------------------------------------------------------------------------

inline bool is_valid_csp_dir(const std::wstring& dir) {
    if (dir.empty()) return false;
    return path_exists(join_path(dir, L"CLIPStudioPaint.exe"));
}

inline std::wstring read_reg_string(HKEY root, const wchar_t* subkey, const wchar_t* value_name, REGSAM extra_flags = 0) {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, subkey, 0, KEY_READ | extra_flags, &hk) != ERROR_SUCCESS) return {};
    DWORD type = 0, cb = 0;
    std::wstring out;
    if (RegQueryValueExW(hk, value_name, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof(wchar_t)) {
        std::wstring buf(cb / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(hk, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &cb) == ERROR_SUCCESS) {
            while (!buf.empty() && buf.back() == L'\0') buf.pop_back();
            out = buf;
        }
    }
    RegCloseKey(hk);
    return out;
}

inline std::wstring strip_icon_path_to_dir(std::wstring raw) {
    if (raw.empty()) return {};
    // Strip surrounding quotes and ",0" icon index suffix
    if (raw.front() == L'"') {
        size_t q = raw.find(L'"', 1);
        if (q != std::wstring::npos) raw = raw.substr(1, q - 1);
    } else {
        size_t comma = raw.find(L',');
        if (comma != std::wstring::npos) raw = raw.substr(0, comma);
    }
    size_t slash = raw.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    return trim_trailing_slashes(raw.substr(0, slash));
}

inline void collect_csp_from_uninstall_hive(HKEY root, REGSAM extra_flags, std::vector<std::wstring>& candidates) {
    HKEY hUninst = nullptr;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall", 0, KEY_READ | extra_flags, &hUninst) != ERROR_SUCCESS) {
        return;
    }
    wchar_t sub_name[256];
    for (DWORD idx = 0; ; ++idx) {
        DWORD name_len = 256;
        LONG rc = RegEnumKeyExW(hUninst, idx, sub_name, &name_len, nullptr, nullptr, nullptr, nullptr);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS) continue;

        HKEY hSub = nullptr;
        if (RegOpenKeyExW(hUninst, sub_name, 0, KEY_READ | extra_flags, &hSub) != ERROR_SUCCESS) continue;
        auto read_sub = [&](const wchar_t* val) -> std::wstring {
            DWORD type = 0, cb = 0;
            if (RegQueryValueExW(hSub, val, nullptr, &type, nullptr, &cb) != ERROR_SUCCESS ||
                (type != REG_SZ && type != REG_EXPAND_SZ) || cb < sizeof(wchar_t)) return {};
            std::wstring s(cb / sizeof(wchar_t), L'\0');
            if (RegQueryValueExW(hSub, val, nullptr, &type, reinterpret_cast<LPBYTE>(s.data()), &cb) != ERROR_SUCCESS) return {};
            while (!s.empty() && s.back() == L'\0') s.pop_back();
            return s;
        };

        std::wstring disp = to_lower_ascii(read_sub(L"DisplayName"));
        if (disp.find(L"clip studio") != std::wstring::npos) {
            std::wstring loc = trim_trailing_slashes(read_sub(L"InstallLocation"));
            if (!loc.empty()) {
                candidates.push_back(loc);
                candidates.push_back(join_path(loc, L"CLIP STUDIO PAINT"));
                candidates.push_back(join_path(loc, L"CLIP STUDIO 1.5\\CLIP STUDIO PAINT"));
            }
            std::wstring icon_dir = strip_icon_path_to_dir(read_sub(L"DisplayIcon"));
            if (!icon_dir.empty()) {
                candidates.push_back(icon_dir);
                candidates.push_back(join_path(icon_dir, L"CLIP STUDIO PAINT"));
            }
        }
        RegCloseKey(hSub);
    }
    RegCloseKey(hUninst);
}

inline std::wstring read_saved_target_hint(const std::wstring& user_data_dir) {
    if (user_data_dir.empty()) return {};
    std::wstring hint_file = join_path(user_data_dir, L"install_target.txt");
    std::ifstream ifs(fs::path(hint_file), std::ios::binary);
    if (!ifs) return {};
    std::string line;
    std::getline(ifs, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
    return trim_trailing_slashes(utf8_to_wide(line));
}

inline void write_saved_target_hint(const std::wstring& user_data_dir, const std::wstring& target_dir) {
    if (user_data_dir.empty() || target_dir.empty()) return;
    std::error_code ec;
    fs::create_directories(fs::path(user_data_dir), ec);
    std::wstring hint_file = join_path(user_data_dir, L"install_target.txt");
    std::ofstream ofs(fs::path(hint_file), std::ios::binary | std::ios::trunc);
    if (ofs) {
        std::string u8 = wide_to_utf8(trim_trailing_slashes(target_dir));
        ofs.write(u8.data(), static_cast<std::streamsize>(u8.size()));
    }
}

inline std::vector<std::wstring> detect_csp_install_dirs(const std::wstring& user_data_dir = {}) {
    std::vector<std::wstring> raw;

    // 1. Previously saved install target hint
    std::wstring saved = read_saved_target_hint(user_data_dir.empty() ? get_default_user_data_dir() : user_data_dir);
    if (!saved.empty()) raw.push_back(saved);

    // 2. Registry App Paths
    for (REGSAM flags : { static_cast<REGSAM>(KEY_WOW64_64KEY), static_cast<REGSAM>(KEY_WOW64_32KEY) }) {
        std::wstring p = read_reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\CLIPStudioPaint.exe", L"Path", flags);
        if (!p.empty()) raw.push_back(trim_trailing_slashes(p));
        std::wstring def = read_reg_string(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\CLIPStudioPaint.exe", nullptr, flags);
        std::wstring def_dir = strip_icon_path_to_dir(def);
        if (!def_dir.empty()) raw.push_back(def_dir);
    }

    // 3. Registry Uninstall hives
    collect_csp_from_uninstall_hive(HKEY_LOCAL_MACHINE, KEY_WOW64_64KEY, raw);
    collect_csp_from_uninstall_hive(HKEY_LOCAL_MACHINE, KEY_WOW64_32KEY, raw);
    collect_csp_from_uninstall_hive(HKEY_CURRENT_USER, 0, raw);

    // 4. Standard CELSYS paths across all fixed drives
    wchar_t drives[512] = {};
    DWORD dlen = GetLogicalDriveStringsW(static_cast<DWORD>(std::size(drives) - 1), drives);
    for (const wchar_t* d = drives; d < drives + dlen && *d; d += wcslen(d) + 1) {
        if (GetDriveTypeW(d) != DRIVE_FIXED) continue;
        std::wstring root(d);
        raw.push_back(join_path(root, L"Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT"));
        raw.push_back(join_path(root, L"Program Files\\CELSYS\\CLIP STUDIO\\CLIP STUDIO PAINT"));
        raw.push_back(join_path(root, L"Program Files (x86)\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT"));
        raw.push_back(join_path(root, L"CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT"));
    }

    // Deduplicate case-insensitively and keep only verified CSP directories
    std::vector<std::wstring> valid;
    std::vector<std::wstring> seen;
    for (auto& cand : raw) {
        std::wstring clean = trim_trailing_slashes(cand);
        if (clean.empty()) continue;
        std::wstring low = to_lower_ascii(clean);
        if (std::find(seen.begin(), seen.end(), low) != seen.end()) continue;
        seen.push_back(low);
        if (is_valid_csp_dir(clean)) {
            valid.push_back(clean);
        }
    }
    return valid;
}

// Detects whether Clip Studio Paint is currently open without using
// AV-sensitive process enumeration APIs (no CreateToolhelp32Snapshot / OpenProcess).
inline bool is_clip_studio_paint_running(const std::wstring& plugin_dll_path = {}) {
    // 1. CELSYS PWApp main frame GUID window class (present whenever CSP is running)
    if (FindWindowW(L"742DEA58-ED6B-4402-BC11-20DFC6D08040", nullptr) != nullptr) {
        return true;
    }
    // 2. Non-destructive write-lock check on our own CSP-Turbo.dll (if already installed)
    if (!plugin_dll_path.empty() && path_exists(plugin_dll_path)) {
        HANDLE h = CreateFileW(plugin_dll_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
        } else {
            DWORD err = GetLastError();
            if (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION) {
                return true;
            }
        }
    }
    return false;
}

inline bool probe_dir_writable(const std::wstring& dir) {
    // Walk up to the nearest existing ancestor directory if dir doesn't exist yet
    std::wstring probe_dir = trim_trailing_slashes(dir);
    while (!probe_dir.empty() && !is_directory(probe_dir)) {
        size_t slash = probe_dir.find_last_of(L"\\/");
        if (slash == std::wstring::npos || slash < 2) break;
        probe_dir = probe_dir.substr(0, slash);
    }
    if (probe_dir.empty() || !is_directory(probe_dir)) return false;

    wchar_t fname[96];
    swprintf_s(fname, L".csp_turbo_write_probe_%lu_%llu.tmp",
               static_cast<unsigned long>(GetCurrentProcessId()),
               static_cast<unsigned long long>(GetTickCount64()));
    std::wstring probe_path = join_path(probe_dir, fname);
    HANDLE h = CreateFileW(probe_path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
                           nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    return false;
}

// Same writability test CSP-Turbo itself uses at startup (turbo_paths.hpp dir_is_writable):
// the folder must already exist and accept a new file. GetTempFileNameW creates a uniquely
// named probe file which is deleted right away, so no CSP file is ever opened or changed.
inline bool turbo_dir_is_writable(const std::wstring& dir) {
    std::wstring d = trim_trailing_slashes(dir);
    if (d.empty() || !is_directory(d)) return false;
    wchar_t probe[MAX_PATH] = {};
    if (GetTempFileNameW(d.c_str(), L"cst", 0, probe) == 0) return false;
    DeleteFileW(probe);
    return true;
}

// Mirrors turbo_paths.hpp: an installed CSP-Turbo.dll keeps its data (csp_turbo.ini, history,
// actions, logs, DISABLED) inside PlugIn\PAINT whenever that folder is writable for the user,
// and in the per-user LocalAppData folder otherwise. Call this un-elevated: an elevated process
// sees Program Files as writable although CSP (un-elevated) does not.
inline std::wstring resolve_turbo_data_dir(const std::wstring& plugin_dir, const std::wstring& user_data_dir = {}) {
    std::wstring pd = trim_trailing_slashes(plugin_dir);
    if (!pd.empty() && turbo_dir_is_writable(pd)) return pd;
    return user_data_dir.empty() ? get_default_user_data_dir() : trim_trailing_slashes(user_data_dir);
}

inline CspInstallInfo inspect_csp_target(const std::wstring& dir,
                                         const std::wstring& user_data_dir = {},
                                         bool skip_running_check = false) {
    CspInstallInfo info;
    info.install_dir = trim_trailing_slashes(dir);
    if (info.install_dir.empty()) return info;

    info.exe_path = join_path(info.install_dir, L"CLIPStudioPaint.exe");
    info.plugin_dir = join_path(info.install_dir, L"PlugIn\\PAINT");
    info.plugin_dll_path = join_path(info.plugin_dir, L"CSP-Turbo.dll");

    info.exe_exists = path_exists(info.exe_path);
    if (info.exe_exists) {
        info.exe_version = read_pe_file_version(info.exe_path);
        info.exe_sha256 = sha256_file_cached(info.exe_path);
        info.exe_verified_compatible = (!info.exe_sha256.empty() && info.exe_sha256 == kExpectedCspExeSha256);
    }

    info.plugin_installed = path_exists(info.plugin_dll_path);
    if (info.plugin_installed) {
        info.plugin_version = read_pe_file_version(info.plugin_dll_path);
        info.plugin_sha256 = sha256_file_cached(info.plugin_dll_path);
        info.plugin_matches_payload = (!info.plugin_sha256.empty() && info.plugin_sha256 == kPayloadSha256);
    }

    info.disabled_flag_plugin = path_exists(join_path(info.plugin_dir, L"DISABLED"));
    std::wstring udir = user_data_dir.empty() ? get_default_user_data_dir() : user_data_dir;
    info.data_dir = resolve_turbo_data_dir(info.plugin_dir, udir);
    // CSP-Turbo honours both PlugIn\PAINT\DISABLED and <data_dir>\DISABLED; the per-user folder
    // is checked too in case the plugin folder's writability changed since the flag was written.
    if (!udir.empty() && path_exists(join_path(udir, L"DISABLED"))) info.disabled_flag_local = true;
    if (!info.data_dir.empty() && to_lower_ascii(info.data_dir) != to_lower_ascii(info.plugin_dir) &&
        path_exists(join_path(info.data_dir, L"DISABLED"))) {
        info.disabled_flag_local = true;
    }

    info.csp_running = skip_running_check ? false : is_clip_studio_paint_running(info.plugin_dll_path);
    if (info.exe_exists) {
        info.needs_elevation = !probe_dir_writable(info.plugin_dir);
    }
    return info;
}

// ---------------------------------------------------------------------------
// Windows Installed Apps (Uninstall) Registry Helpers
// ---------------------------------------------------------------------------

static constexpr const wchar_t* kUninstallRegKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\CSP-Turbo";

inline void write_uninstall_entry(HKEY root, const std::wstring& cached_setup_exe, const std::wstring& target_dir) {
    HKEY hk = nullptr;
    DWORD disp = 0;
    if (RegCreateKeyExW(root, kUninstallRegKey, 0, nullptr, REG_OPTION_NON_VOLATILE,
                        KEY_WRITE, nullptr, &hk, &disp) != ERROR_SUCCESS) {
        return;
    }
    auto set_sz = [&](const wchar_t* name, const std::wstring& val) {
        RegSetValueExW(hk, name, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
    };
    auto set_dw = [&](const wchar_t* name, DWORD val) {
        RegSetValueExW(hk, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
    };

    std::wstring ver_w = utf8_to_wide(kPayloadVersion);
    set_sz(L"DisplayName", L"CSP-Turbo (Clip Studio Paint Plugin)");
    set_sz(L"DisplayVersion", ver_w);
    set_sz(L"Publisher", L"CLNDSTN-software");
    set_sz(L"URLInfoAbout", L"https://github.com/CLNDSTN-software/csp-turbo");
    set_sz(L"InstallLocation", trim_trailing_slashes(target_dir));
    if (!cached_setup_exe.empty()) {
        set_sz(L"DisplayIcon", cached_setup_exe + L",0");
        set_sz(L"UninstallString", L"\"" + cached_setup_exe + L"\" --uninstall-ui --target \"" + trim_trailing_slashes(target_dir) + L"\"");
        set_sz(L"QuietUninstallString", L"\"" + cached_setup_exe + L"\" --uninstall --silent --target \"" + trim_trailing_slashes(target_dir) + L"\"");
    }
    set_dw(L"NoModify", 1);
    set_dw(L"NoRepair", 1);
    set_dw(L"EstimatedSize", static_cast<DWORD>((kPayloadRawSize + 1023u) / 1024u));
    RegCloseKey(hk);
}

inline void remove_uninstall_entries() {
    RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegKey);
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, kUninstallRegKey);
}

// ---------------------------------------------------------------------------
// Atomic Install & Uninstall Operations
// ---------------------------------------------------------------------------

inline void strip_zone_identifier(const std::wstring& file_path) {
    std::wstring ads = file_path + L":Zone.Identifier";
    DeleteFileW(ads.c_str());
}

inline bool write_bytes_atomically(const std::wstring& dst_path,
                                   const std::vector<uint8_t>& bytes,
                                   const std::string& expected_sha256,
                                   std::wstring& out_error,
                                   bool& out_access_denied,
                                   bool& out_sharing_violation) {
    out_access_denied = false;
    out_sharing_violation = false;

    std::wstring tmp_path = dst_path + L".setup.tmp";
    DeleteFileW(tmp_path.c_str());

    HANDLE hf = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        out_access_denied = (err == ERROR_ACCESS_DENIED);
        out_sharing_violation = (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
        out_error = L"Could not create temporary file in PlugIn\\PAINT (" + format_win32_error(err) + L").";
        return false;
    }

    size_t written_total = 0;
    while (written_total < bytes.size()) {
        DWORD chunk = static_cast<DWORD>((std::min)(bytes.size() - written_total, static_cast<size_t>(1u << 20)));
        DWORD nw = 0;
        if (!WriteFile(hf, bytes.data() + written_total, chunk, &nw, nullptr) || nw == 0) {
            DWORD err = GetLastError();
            CloseHandle(hf);
            DeleteFileW(tmp_path.c_str());
            out_error = L"Write failed while extracting CSP-Turbo.dll (" + format_win32_error(err) + L").";
            return false;
        }
        written_total += nw;
    }
    FlushFileBuffers(hf);
    CloseHandle(hf);

    strip_zone_identifier(tmp_path);

    // Post-write SHA-256 verification before atomic swap
    std::string actual_sha = sha256_file(tmp_path);
    if (actual_sha != expected_sha256) {
        DeleteFileW(tmp_path.c_str());
        out_error = L"Written file failed SHA-256 verification. Check disk space or antivirus exclusions.";
        return false;
    }

    if (!MoveFileExW(tmp_path.c_str(), dst_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        DeleteFileW(tmp_path.c_str());
        out_access_denied = (err == ERROR_ACCESS_DENIED);
        out_sharing_violation = (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
        if (out_sharing_violation) {
            out_error = L"CSP-Turbo.dll is currently in use by Clip Studio Paint. Close Clip Studio Paint and retry.";
        } else {
            out_error = L"Could not replace CSP-Turbo.dll (" + format_win32_error(err) + L").";
        }
        return false;
    }

    strip_zone_identifier(dst_path);
    invalidate_sha256_cache_entry(dst_path);
    return true;
}

inline OperationResult install_payload(HMODULE hMod, const InstallOptions& opt, const ProgressCallback& progress = nullptr) {
    OperationResult res;
    auto report = [&](int pct, const std::wstring& msg) {
        if (progress) progress(pct, msg);
    };

    std::wstring target = trim_trailing_slashes(opt.target_dir);
    if (target.empty() || !is_valid_csp_dir(target)) {
        res.error_title = L"Clip Studio Paint folder not found";
        res.error_detail = L"Select the folder that contains CLIPStudioPaint.exe.";
        return res;
    }

    std::wstring plugin_dir = join_path(target, L"PlugIn\\PAINT");
    std::wstring dst_dll = join_path(plugin_dir, L"CSP-Turbo.dll");

    if (!opt.is_test_sandbox && is_clip_studio_paint_running(dst_dll)) {
        res.csp_is_running = true;
        res.error_title = L"Clip Studio Paint is still open";
        res.error_detail = L"Close Clip Studio Paint first, then click Install again.";
        return res;
    }

    report(15, L"Verifying embedded CSP-Turbo payload...");
    std::vector<uint8_t> dll_bytes;
    std::wstring extract_err;
    if (!extract_embedded_payload(hMod, dll_bytes, extract_err)) {
        res.error_title = L"Payload verification failed";
        res.error_detail = extract_err;
        return res;
    }

    report(40, L"Preparing PlugIn\\PAINT folder...");
    std::error_code ec;
    fs::create_directories(fs::path(plugin_dir), ec);
    if (!is_directory(plugin_dir)) {
        if (!probe_dir_writable(target)) {
            res.needs_elevation = true;
            res.error_title = L"Administrator permission required";
            res.error_detail = L"Writing to this folder requires administrator access.";
            return res;
        }
        res.error_title = L"Could not create PlugIn\\PAINT folder";
        res.error_detail = L"Check folder permissions for " + plugin_dir;
        return res;
    }

    report(65, L"Extracting and verifying CSP-Turbo.dll...");
    std::wstring write_err;
    bool access_denied = false, sharing_violation = false;
    if (!write_bytes_atomically(dst_dll, dll_bytes, kPayloadSha256, write_err, access_denied, sharing_violation)) {
        res.needs_elevation = access_denied;
        res.csp_is_running = sharing_violation;
        res.error_title = sharing_violation ? L"Clip Studio Paint is using CSP-Turbo.dll"
                         : access_denied    ? L"Administrator permission required"
                                            : L"Installation failed";
        res.error_detail = write_err;
        return res;
    }

    if (opt.clear_disabled) {
        DeleteFileW(join_path(plugin_dir, L"DISABLED").c_str());
    }

    // User-space state (cached setup exe, target hint, user DISABLED flag, Uninstall registration)
    std::wstring udir = opt.user_data_dir.empty() ? get_default_user_data_dir() : opt.user_data_dir;
    if (!opt.elevated_child_only && !udir.empty()) {
        if (opt.clear_disabled) {
            DeleteFileW(join_path(udir, L"DISABLED").c_str());
        }
        write_saved_target_hint(udir, target);
    }

    if (opt.register_uninstaller && !opt.is_test_sandbox) {
        report(88, L"Registering Windows uninstaller...");
        std::wstring cached_setup;
        if (!udir.empty()) {
            cached_setup = join_path(udir, L"CSP-Turbo-Setup.exe");
            // When running as an elevated child, the un-elevated parent caches the exe under
            // the real user's profile so file ownership stays with the normal user.
            if (!opt.elevated_child_only) {
                std::error_code cec;
                fs::create_directories(fs::path(udir), cec);
                std::wstring self = get_self_exe_path();
                if (!self.empty() && to_lower_ascii(self) != to_lower_ascii(cached_setup)) {
                    CopyFileW(self.c_str(), cached_setup.c_str(), FALSE);
                    strip_zone_identifier(cached_setup);
                }
            }
        }
        if (is_process_elevated()) {
            // Remove any prior per-user entry so Windows Installed Apps never shows duplicates
            RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegKey);
            write_uninstall_entry(HKEY_LOCAL_MACHINE, cached_setup, target);
        } else {
            write_uninstall_entry(HKEY_CURRENT_USER, cached_setup, target);
        }
    }

    report(100, L"Installation complete.");
    res.ok = true;
    res.installed_path = dst_dll;
    res.bytes_written = dll_bytes.size();
    return res;
}

// ---------------------------------------------------------------------------
// User-data cleanup (non-throwing, never follows junctions/symlinks)
// ---------------------------------------------------------------------------

inline bool path_is_reparse_point(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

inline void note_cleanup_failure(CleanupReport& rep, const std::wstring& p) {
    ++rep.failed;
    if (rep.first_failure.empty()) rep.first_failure = p;
}

inline bool path_is_inside(const std::wstring& child, const std::wstring& parent) {
    std::wstring c = to_lower_ascii(trim_trailing_slashes(child));
    std::wstring p = to_lower_ascii(trim_trailing_slashes(parent));
    if (p.empty() || c.size() <= p.size()) return false;
    return c.compare(0, p.size(), p) == 0 && (c[p.size()] == L'\\' || c[p.size()] == L'/');
}

// A folder that may be wiped wholesale: never a drive root or a top-level folder, never a
// Clip Studio PlugIn\PAINT folder (other plugins live there) or one containing it, and never
// a reparse point.
inline bool is_safe_user_data_dir(const std::wstring& udir, const std::wstring& plugin_dir = {}) {
    std::wstring u = trim_trailing_slashes(udir);
    if (u.size() < 4) return false;
    fs::path up(u);
    if (!up.is_absolute() || !up.has_relative_path()) return false;
    if (!up.relative_path().has_parent_path()) return false; // e.g. C:\Users is too shallow
    std::wstring low = to_lower_ascii(u);
    const std::wstring tail = L"\\plugin\\paint";
    if (low.size() >= tail.size() && low.compare(low.size() - tail.size(), tail.size(), tail) == 0) return false;
    if (!plugin_dir.empty()) {
        std::wstring pd = trim_trailing_slashes(plugin_dir);
        if (low == to_lower_ascii(pd) || path_is_inside(pd, u)) return false;
    }
    if (path_is_reparse_point(u)) return false;
    return true;
}

inline std::wstring make_relocation_temp_path() {
    wchar_t temp_dir[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, temp_dir);
    if (n == 0 || n >= MAX_PATH) return {};
    wchar_t name[128];
    swprintf_s(name, L"CSP-Turbo-Setup.removed.%lu.%llu.exe",
               static_cast<unsigned long>(GetCurrentProcessId()),
               static_cast<unsigned long long>(GetTickCount64()));
    return join_path(temp_dir, name);
}

// A running setup exe cannot be deleted, but Windows allows renaming it. Move it out of the
// data folder into %TEMP% (same volume, no copy) so the folder itself can be removed now.
// Elevated: also queue the moved file for deletion at next restart. Un-elevated: it stays in
// %TEMP% (cleared by Storage Sense / Disk Cleanup) instead of in the per-user data folder.
inline bool relocate_running_exe(const std::wstring& exe_path, CleanupReport& rep) {
    std::wstring tmp = make_relocation_temp_path();
    if (!tmp.empty() && MoveFileExW(exe_path.c_str(), tmp.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        rep.relocated_self = tmp;
        ++rep.removed;
        if (is_process_elevated() && MoveFileExW(tmp.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) {
            ++rep.reboot_scheduled;
        }
        return true;
    }
    if (is_process_elevated() && MoveFileExW(exe_path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) {
        ++rep.reboot_scheduled;
        return true;
    }
    return false;
}

inline void delete_file_for_cleanup(const std::wstring& p, const std::wstring& self_low, CleanupReport& rep) {
    if (!self_low.empty() && to_lower_ascii(p) == self_low) {
        if (!relocate_running_exe(p, rep)) note_cleanup_failure(rep, p);
        return;
    }
    SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (DeleteFileW(p.c_str()) || !path_exists(p)) {
        ++rep.removed;
    } else {
        note_cleanup_failure(rep, p);
    }
}

inline void remove_link_for_cleanup(const std::wstring& p, CleanupReport& rep) {
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return;
    BOOL ok = (a & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(p.c_str()) : DeleteFileW(p.c_str());
    if (ok) ++rep.removed; else note_cleanup_failure(rep, p);
}

// Removes `root` and everything below it without throwing. Junctions and symlinks are removed
// as links only: their targets are never entered or deleted.
inline void remove_tree_for_cleanup(const std::wstring& root, const std::wstring& self_low, CleanupReport& rep) {
    std::wstring r = trim_trailing_slashes(root);
    if (r.empty() || GetFileAttributesW(r.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    if (path_is_reparse_point(r)) {
        remove_link_for_cleanup(r, rep);
        return;
    }
    if (!is_directory(r)) {
        delete_file_for_cleanup(r, self_low, rep);
        return;
    }

    std::vector<std::wstring> files;
    std::vector<std::wstring> dirs;
    std::vector<std::wstring> links;
    std::error_code ec;
    fs::recursive_directory_iterator it(fs::path(r), fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end_it;
    while (!ec && it != end_it) {
        std::wstring p = it->path().wstring();
        if (path_is_reparse_point(p)) {
            it.disable_recursion_pending();
            links.push_back(p);
        } else {
            std::error_code dec;
            if (it->is_directory(dec)) dirs.push_back(p);
            else files.push_back(p);
        }
        it.increment(ec);
    }
    // If enumeration stopped early, whatever is left makes the final RemoveDirectoryW fail
    // and is reported below.

    for (const auto& l : links) remove_link_for_cleanup(l, rep);
    for (const auto& f : files) delete_file_for_cleanup(f, self_low, rep);
    std::sort(dirs.begin(), dirs.end(), [](const std::wstring& a, const std::wstring& b) { return a.size() > b.size(); });
    for (const auto& d : dirs) {
        SetFileAttributesW(d.c_str(), FILE_ATTRIBUTE_DIRECTORY);
        if (RemoveDirectoryW(d.c_str())) ++rep.removed;
        // a dir left non-empty here is the consequence of a failure counted above
    }
    SetFileAttributesW(r.c_str(), FILE_ATTRIBUTE_DIRECTORY);
    if (RemoveDirectoryW(r.c_str()) || !is_directory(r)) {
        ++rep.removed;
    } else if (rep.failed == 0 && rep.reboot_scheduled > 0 &&
               MoveFileExW(r.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT)) {
        ++rep.reboot_scheduled; // only reboot-queued items remain; the empty folder follows them
    } else if (rep.failed == 0) {
        note_cleanup_failure(rep, r);
    }
}

// Wipes the whole per-user data folder (LocalAppData\CSP-Turbo or a test override),
// including the cached setup exe even while it is the running uninstaller.
inline CleanupReport remove_user_data_folder(const std::wstring& udir,
                                             const std::wstring& self_path = get_self_exe_path(),
                                             const std::wstring& plugin_dir = {}) {
    CleanupReport rep;
    std::wstring u = trim_trailing_slashes(udir);
    if (u.empty() || GetFileAttributesW(u.c_str()) == INVALID_FILE_ATTRIBUTES) return rep;
    if (!is_safe_user_data_dir(u, plugin_dir)) {
        rep.refused = true;
        note_cleanup_failure(rep, u);
        return rep;
    }
    remove_tree_for_cleanup(u, to_lower_ascii(self_path), rep);
    return rep;
}

// CSP-Turbo's own files inside PlugIn\PAINT (see turbo_paths.hpp). Everything else there
// belongs to Clip Studio Paint or other plugins and is never touched.
inline bool is_turbo_owned_plugin_file(const std::wstring& name) {
    std::wstring n = to_lower_ascii(name);
    if (n == L"disabled" || n == L"csp-turbo.dll.setup.tmp") return true;
    const std::wstring prefix = L"csp_turbo";
    if (n.size() < prefix.size() + 4 || n.compare(0, prefix.size(), prefix) != 0) return false;
    for (const wchar_t* ext : { L".ini", L".log", L".tmp" }) {
        size_t el = std::wcslen(ext);
        if (n.compare(n.size() - el, el, ext) == 0) return true;
    }
    return false;
}

inline const std::array<const wchar_t*, 3>& turbo_owned_plugin_subdirs() {
    static const std::array<const wchar_t*, 3> k = { L"history", L"actions", L"logs" };
    return k;
}

// Symbol maps CSP-Turbo caches in <data_dir>\profiles are named csp_<8 hex>.map.
inline bool is_turbo_symbol_map_name(const std::wstring& name) {
    std::wstring n = to_lower_ascii(name);
    if (n.size() != 16 || n.compare(0, 4, L"csp_") != 0 || n.compare(12, 4, L".map") != 0) return false;
    for (size_t i = 4; i < 12; ++i) {
        wchar_t c = n[i];
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f'))) return false;
    }
    return true;
}

// Surgical removal of CSP-Turbo data from a writable PlugIn\PAINT folder. The folder itself,
// Clip Studio Paint's files and any other plugin's files stay exactly as they are.
inline CleanupReport remove_turbo_data_from_plugin_dir(const std::wstring& plugin_dir) {
    CleanupReport rep;
    std::wstring pd = trim_trailing_slashes(plugin_dir);
    if (pd.empty() || !is_directory(pd) || path_is_reparse_point(pd)) return rep;

    std::error_code ec;
    std::vector<std::wstring> owned_files;
    for (fs::directory_iterator it(fs::path(pd), fs::directory_options::skip_permission_denied, ec), end_it;
         !ec && it != end_it; it.increment(ec)) {
        std::error_code dec;
        if (it->is_directory(dec)) continue;
        if (is_turbo_owned_plugin_file(it->path().filename().wstring())) owned_files.push_back(it->path().wstring());
    }
    for (const auto& f : owned_files) delete_file_for_cleanup(f, {}, rep);

    for (const wchar_t* sub : turbo_owned_plugin_subdirs()) {
        remove_tree_for_cleanup(join_path(pd, sub), {}, rep);
    }

    std::wstring prof = join_path(pd, L"profiles");
    if (is_directory(prof) && !path_is_reparse_point(prof)) {
        std::vector<std::wstring> maps;
        std::error_code pec;
        for (fs::directory_iterator it(fs::path(prof), fs::directory_options::skip_permission_denied, pec), end_it;
             !pec && it != end_it; it.increment(pec)) {
            std::error_code dec;
            if (!it->is_directory(dec) && is_turbo_symbol_map_name(it->path().filename().wstring())) {
                maps.push_back(it->path().wstring());
            }
        }
        for (const auto& m : maps) delete_file_for_cleanup(m, {}, rep);
        if (!maps.empty()) RemoveDirectoryW(prof.c_str()); // only succeeds when nothing else is in it
    }
    return rep;
}

inline void merge_cleanup_report(CleanupReport& into, const CleanupReport& from) {
    into.removed += from.removed;
    into.reboot_scheduled += from.reboot_scheduled;
    into.refused = into.refused || from.refused;
    if (from.failed) {
        into.failed += from.failed;
        if (into.first_failure.empty()) into.first_failure = from.first_failure;
    }
    if (into.relocated_self.empty()) into.relocated_self = from.relocated_self;
}

inline void apply_cleanup_failure(OperationResult& res, const CleanupReport& rep) {
    res.ok = false;
    res.error_title = L"CSP-Turbo was removed, but some data was left behind";
    wchar_t buf[64];
    swprintf_s(buf, L"Could not delete %zu item(s), e.g. ", rep.failed);
    res.error_detail = std::wstring(buf) + rep.first_failure + L". Close programs using it and retry.";
}

inline OperationResult uninstall_payload(const InstallOptions& opt, const ProgressCallback& progress = nullptr) {
    OperationResult res;
    auto report = [&](int pct, const std::wstring& msg) {
        if (progress) progress(pct, msg);
    };

    std::wstring target = trim_trailing_slashes(opt.target_dir);
    std::wstring plugin_dir = target.empty() ? L"" : join_path(target, L"PlugIn\\PAINT");
    std::wstring dst_dll = plugin_dir.empty() ? L"" : join_path(plugin_dir, L"CSP-Turbo.dll");

    if (!opt.is_test_sandbox && is_clip_studio_paint_running(dst_dll)) {
        res.csp_is_running = true;
        res.error_title = L"Clip Studio Paint is still open";
        res.error_detail = L"Close Clip Studio Paint first, then click Uninstall again.";
        return res;
    }

    report(30, L"Removing CSP-Turbo.dll...");
    if (!dst_dll.empty() && path_exists(dst_dll)) {
        SetFileAttributesW(dst_dll.c_str(), FILE_ATTRIBUTE_NORMAL);
        if (!DeleteFileW(dst_dll.c_str())) {
            DWORD err = GetLastError();
            res.needs_elevation = (err == ERROR_ACCESS_DENIED);
            res.csp_is_running = (err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION);
            res.error_title = res.csp_is_running  ? L"Clip Studio Paint is using CSP-Turbo.dll"
                            : res.needs_elevation ? L"Administrator permission required"
                                                  : L"Could not remove CSP-Turbo.dll";
            res.error_detail = format_win32_error(err);
            return res;
        }
    }
    if (!plugin_dir.empty()) {
        DeleteFileW(join_path(plugin_dir, L"CSP-Turbo.dll.setup.tmp").c_str());
    }

    if (!opt.is_test_sandbox) {
        report(65, L"Cleaning up uninstaller registration...");
        remove_uninstall_entries();
    }

    if (opt.remove_user_data) {
        report(85, L"Removing settings, Actions+, and Time-Travel data...");
        std::wstring udir = opt.user_data_dir.empty() ? get_default_user_data_dir() : opt.user_data_dir;
        // CSP-Turbo data inside PlugIn\PAINT (writable CSP installs). The elevated child does this
        // part because only it can write there on a Program Files install.
        CleanupReport rep = remove_turbo_data_from_plugin_dir(plugin_dir);
        if (!opt.elevated_child_only) {
            merge_cleanup_report(rep, remove_user_data_folder(udir, get_self_exe_path(), plugin_dir));
        } else if (!udir.empty()) {
            // Our image is the cached setup exe inside the user's data folder (launched from
            // Installed Apps): move it out now so the un-elevated parent can delete the folder,
            // and queue the moved copy for deletion at restart (we are elevated here).
            std::wstring self = get_self_exe_path();
            if (!self.empty() && path_is_inside(self, udir) && path_exists(self)) {
                if (!relocate_running_exe(self, rep)) note_cleanup_failure(rep, self);
            }
        }
        if (rep.failed) {
            apply_cleanup_failure(res, rep);
            res.installed_path = dst_dll;
            return res;
        }
    }

    report(100, L"CSP-Turbo has been removed.");
    res.ok = true;
    res.installed_path = dst_dll;
    return res;
}

// ---------------------------------------------------------------------------
// Elevated Worker Handshake (keeps GUI un-elevated so Launch CSP runs normally)
// ---------------------------------------------------------------------------

inline std::wstring quote_arg(const std::wstring& s) {
    std::wstring out = L"\"";
    for (wchar_t ch : s) {
        if (ch == L'"') out += L"\\\"";
        else out.push_back(ch);
    }
    if (!out.empty() && out.back() == L'\\') out.push_back(L'\\');
    out.push_back(L'"');
    return out;
}

// Command line for the elevated helper. Both DISABLED choices are always spelled out: the
// child's own default is to clear the flag, so leaving the flag out would ignore an untick.
inline std::wstring build_elevated_params(bool is_install, const InstallOptions& opt,
                                          const std::wstring& udir, const std::wstring& res_file) {
    std::wstring params = is_install ? L"--elevated-op install" : L"--elevated-op uninstall";
    params += L" --target " + quote_arg(opt.target_dir);
    if (!udir.empty()) params += L" --user-data-dir " + quote_arg(udir);
    params += opt.clear_disabled ? L" --clear-disabled" : L" --keep-disabled";
    if (opt.remove_user_data) params += L" --remove-data";
    params += L" --result-file " + quote_arg(res_file);
    return params;
}

struct CliArgs {
    bool         self_test = false;
    bool         render_preview = false;
    bool         install = false;
    bool         uninstall = false;
    bool         uninstall_ui = false;
    bool         silent = false;
    bool         clear_disabled = true;
    bool         remove_data = false;
    std::wstring elevated_op;
    std::wstring target_dir;
    std::wstring user_data_dir;
    std::wstring result_file;
    std::wstring preview_dir;
};

// args excludes argv[0]
inline CliArgs parse_cli_args(const std::vector<std::wstring>& args) {
    CliArgs c;
    for (size_t i = 0; i < args.size(); ++i) {
        const std::wstring& a = args[i];
        auto next_val = [&]() -> std::wstring {
            return (i + 1 < args.size()) ? args[++i] : std::wstring();
        };
        if (a == L"--self-test") c.self_test = true;
        else if (a == L"--render-preview") { c.render_preview = true; c.preview_dir = next_val(); }
        else if (a == L"--elevated-op") c.elevated_op = next_val();
        else if (a == L"--target") c.target_dir = next_val();
        else if (a == L"--user-data-dir") c.user_data_dir = next_val();
        else if (a == L"--result-file") c.result_file = next_val();
        else if (a == L"--install") c.install = true;
        else if (a == L"--uninstall") c.uninstall = true;
        else if (a == L"--uninstall-ui") c.uninstall_ui = true;
        else if (a == L"--silent" || a == L"/S" || a == L"/s") c.silent = true;
        else if (a == L"--clear-disabled") c.clear_disabled = true;
        else if (a == L"--keep-disabled") c.clear_disabled = false;
        else if (a == L"--remove-data") c.remove_data = true;
    }
    return c;
}

// Full command line including the program name (as from GetCommandLineW).
inline CliArgs parse_command_line(const wchar_t* cmdline) {
    std::vector<std::wstring> args;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(cmdline, &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        LocalFree(argv);
    }
    return parse_cli_args(args);
}

inline void write_result_file(const std::wstring& path, const OperationResult& r) {
    std::ofstream ofs(fs::path(path), std::ios::binary | std::ios::trunc);
    if (!ofs) return;
    ofs << "ok=" << (r.ok ? 1 : 0) << "\n";
    ofs << "cancelled=" << (r.cancelled ? 1 : 0) << "\n";
    ofs << "needs_elevation=" << (r.needs_elevation ? 1 : 0) << "\n";
    ofs << "csp_is_running=" << (r.csp_is_running ? 1 : 0) << "\n";
    ofs << "bytes_written=" << r.bytes_written << "\n";
    ofs << "error_title=" << wide_to_utf8(r.error_title) << "\n";
    ofs << "error_detail=" << wide_to_utf8(r.error_detail) << "\n";
    ofs << "installed_path=" << wide_to_utf8(r.installed_path) << "\n";
}

inline bool read_result_file(const std::wstring& path, OperationResult& r) {
    std::ifstream ifs(fs::path(path), std::ios::binary);
    if (!ifs) return false;
    std::string line;
    while (std::getline(ifs, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        std::string v = line.substr(eq + 1);
        if (k == "ok") r.ok = (v == "1");
        else if (k == "cancelled") r.cancelled = (v == "1");
        else if (k == "needs_elevation") r.needs_elevation = (v == "1");
        else if (k == "csp_is_running") r.csp_is_running = (v == "1");
        else if (k == "bytes_written") r.bytes_written = std::strtoull(v.c_str(), nullptr, 10);
        else if (k == "error_title") r.error_title = utf8_to_wide(v);
        else if (k == "error_detail") r.error_detail = utf8_to_wide(v);
        else if (k == "installed_path") r.installed_path = utf8_to_wide(v);
    }
    return true;
}

inline OperationResult run_elevated_operation(bool is_install, const InstallOptions& opt, HWND owner_hwnd, const ProgressCallback& progress = nullptr) {
    OperationResult res;
    if (progress) progress(10, L"Waiting for administrator permission...");

    wchar_t temp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp_dir);
    wchar_t res_name[96];
    swprintf_s(res_name, L"csp_turbo_setup_res_%lu_%llu.txt",
               static_cast<unsigned long>(GetCurrentProcessId()),
               static_cast<unsigned long long>(GetTickCount64()));
    std::wstring res_file = join_path(temp_dir, res_name);
    DeleteFileW(res_file.c_str());

    std::wstring udir = opt.user_data_dir.empty() ? get_default_user_data_dir() : opt.user_data_dir;
    std::wstring params = build_elevated_params(is_install, opt, udir, res_file);

    std::wstring self = get_self_exe_path();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = owner_hwnd;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;

    if (!ShellExecuteExW(&sei)) {
        DWORD err = GetLastError();
        if (err == ERROR_CANCELLED) {
            res.cancelled = true;
            res.error_title = L"Administrator permission was cancelled";
            res.error_detail = L"No files were changed.";
        } else {
            res.error_title = L"Could not request administrator permission";
            res.error_detail = format_win32_error(err);
        }
        return res;
    }

    if (progress) progress(55, is_install ? L"Installing CSP-Turbo.dll..." : L"Removing CSP-Turbo.dll...");
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 60000);
        CloseHandle(sei.hProcess);
    }

    bool parsed = read_result_file(res_file, res);
    DeleteFileW(res_file.c_str());
    if (!parsed) {
        res.error_title = L"Elevated helper did not complete";
        res.error_detail = L"No status was returned. Check antivirus activity or retry.";
        return res;
    }

    // Complete non-privileged user-profile caching/cleanup in the real user's context
    if (res.ok && !udir.empty()) {
        if (is_install) {
            std::error_code cec;
            fs::create_directories(fs::path(udir), cec);
            std::wstring cached_setup = join_path(udir, L"CSP-Turbo-Setup.exe");
            std::wstring self = get_self_exe_path();
            if (!self.empty() && to_lower_ascii(self) != to_lower_ascii(cached_setup)) {
                CopyFileW(self.c_str(), cached_setup.c_str(), FALSE);
                strip_zone_identifier(cached_setup);
            }
            if (opt.clear_disabled) DeleteFileW(join_path(udir, L"DISABLED").c_str());
            write_saved_target_hint(udir, opt.target_dir);
            // Also clean any old per-user Uninstall key so Installed Apps has one clean HKLM entry
            RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegKey);
        } else {
            RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallRegKey);
            if (opt.remove_user_data) {
                std::wstring plugin_dir = join_path(trim_trailing_slashes(opt.target_dir), L"PlugIn\\PAINT");
                CleanupReport rep = remove_user_data_folder(udir, get_self_exe_path(), plugin_dir);
                if (rep.failed) {
                    apply_cleanup_failure(res, rep);
                    return res;
                }
            }
        }
    }
    if (res.ok && progress) progress(100, is_install ? L"Installation complete." : L"CSP-Turbo has been removed.");
    return res;
}

// ---------------------------------------------------------------------------
// Headless Self-Test Suite (--self-test, isolated strictly inside %TEMP%)
// ---------------------------------------------------------------------------

inline int run_self_tests(HMODULE hMod, std::string& out_report) {
    std::ostringstream log;
    int fails = 0;
    auto check = [&](bool cond, const char* label) {
        if (cond) {
            log << "[PASS] " << label << "\n";
        } else {
            log << "[FAIL] " << label << "\n";
            ++fails;
        }
    };

    // 1. Embedded payload LZMS extraction + SHA-256 + PE magic check
    std::vector<uint8_t> payload;
    std::wstring err;
    bool extracted = extract_embedded_payload(hMod, payload, err);
    check(extracted, "LZMS decompress + SHA-256 verify embedded CSP-Turbo.dll");
    check(payload.size() == kPayloadRawSize && payload.size() > 1024 * 1024, "Extracted payload size matches metadata (> 1 MB)");
    bool pe_ok = (payload.size() > 0x100 && payload[0] == 'M' && payload[1] == 'Z');
    if (pe_ok) {
        uint32_t pe_off = 0;
        std::memcpy(&pe_off, payload.data() + 0x3C, sizeof(pe_off));
        pe_ok = (pe_off + 4 < payload.size() && payload[pe_off] == 'P' && payload[pe_off + 1] == 'E' &&
                 payload[pe_off + 2] == 0 && payload[pe_off + 3] == 0);
    }
    check(pe_ok, "Extracted payload has valid PE64 MZ/PE header");

    // 2. Isolated %TEMP% sandbox directory (never touches real CSP or real registry!)
    wchar_t temp_root[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp_root);
    wchar_t sub[96];
    swprintf_s(sub, L"csp_turbo_installer_test_%lu_%llu",
               static_cast<unsigned long>(GetCurrentProcessId()),
               static_cast<unsigned long long>(GetTickCount64()));
    std::wstring sandbox = join_path(temp_root, sub);
    std::wstring fake_csp = join_path(sandbox, L"CLIP STUDIO PAINT");
    std::wstring fake_udata = join_path(sandbox, L"UserData");
    std::error_code ec;
    fs::create_directories(fs::path(fake_csp), ec);
    fs::create_directories(fs::path(fake_udata), ec);

    // 3. Inspection of empty dir fails exe_exists
    CspInstallInfo empty_info = inspect_csp_target(fake_csp, fake_udata, true);
    check(!empty_info.exe_exists, "Missing CLIPStudioPaint.exe detected cleanly");

    // 4. Create synthetic CLIPStudioPaint.exe + DISABLED flags
    {
        std::ofstream ofs(fs::path(join_path(fake_csp, L"CLIPStudioPaint.exe")), std::ios::binary);
        ofs << "SYNTHETIC_CSP_EXE_FOR_SANDBOX_TEST";
    }
    fs::create_directories(fs::path(join_path(fake_csp, L"PlugIn\\PAINT")), ec);
    {
        std::ofstream ofs(fs::path(join_path(fake_csp, L"PlugIn\\PAINT\\DISABLED")), std::ios::binary);
        ofs << "1";
    }
    {
        std::ofstream ofs(fs::path(join_path(fake_udata, L"DISABLED")), std::ios::binary);
        ofs << "1";
    }
    {
        std::ofstream ofs(fs::path(join_path(fake_udata, L"csp_turbo.ini")), std::ios::binary);
        ofs << "[csp_turbo]\nturbo_enabled=1\n";
    }

    CspInstallInfo pre_info = inspect_csp_target(fake_csp, fake_udata, true);
    check(pre_info.exe_exists && !pre_info.exe_verified_compatible, "Non-matching host SHA-256 flags safe passthrough mode");
    check(!pre_info.plugin_installed, "Not-yet-installed state detected");
    check(pre_info.disabled_flag_plugin && pre_info.disabled_flag_local, "DISABLED markers detected in both plugin and user dirs");
    check(!pre_info.needs_elevation, "Writable sandbox directory requires no UAC elevation");

    // 5. Full sandbox install + SHA-256 + Zone.Identifier + DISABLED removal
    InstallOptions opt;
    opt.target_dir = fake_csp;
    opt.user_data_dir = fake_udata;
    opt.clear_disabled = true;
    opt.register_uninstaller = false;
    opt.is_test_sandbox = true;

    OperationResult ir = install_payload(hMod, opt);
    check(ir.ok && ir.bytes_written == kPayloadRawSize, "Sandbox atomic install succeeded with exact byte count");
    check(sha256_file(ir.installed_path) == kPayloadSha256, "Installed CSP-Turbo.dll on disk matches expected SHA-256");

    CspInstallInfo post_info = inspect_csp_target(fake_csp, fake_udata, true);
    check(post_info.plugin_installed && post_info.plugin_matches_payload, "Post-install inspection detects matching installed DLL");
    check(post_info.plugin_version == utf8_to_wide(kPayloadVersion), "Installed DLL VS_VERSION_INFO matches payload version");
    check(!post_info.disabled_flag_plugin && !post_info.disabled_flag_local, "DISABLED markers cleared cleanly on install");

    // 6. Simulate update over an older/stale DLL + Zone.Identifier ADS stripping
    {
        std::ofstream ofs(fs::path(ir.installed_path), std::ios::binary | std::ios::trunc);
        ofs << "OLD_VERSION_BYTES";
    }
    CspInstallInfo stale_info = inspect_csp_target(fake_csp, fake_udata, true);
    check(stale_info.plugin_installed && !stale_info.plugin_matches_payload, "Stale/older plugin detected for Update");
    OperationResult ur = install_payload(hMod, opt);
    check(ur.ok && sha256_file(ur.installed_path) == kPayloadSha256, "Atomic update replaced stale DLL with verified payload");

    // 7. Uninstall keeping user data
    opt.remove_user_data = false;
    OperationResult un1 = uninstall_payload(opt);
    check(un1.ok && !path_exists(ir.installed_path), "Uninstall removed PlugIn\\PAINT\\CSP-Turbo.dll");
    check(path_exists(join_path(fake_udata, L"csp_turbo.ini")), "Uninstall preserved user settings when remove_user_data=false");

    // 8. Re-install then uninstall WITH remove_user_data=true
    OperationResult ir2 = install_payload(hMod, opt);
    opt.remove_user_data = true;
    OperationResult un2 = uninstall_payload(opt);
    check(ir2.ok && un2.ok && !path_exists(ir.installed_path) && !is_directory(fake_udata),
          "Uninstall with remove_user_data=true deleted both DLL and sandbox user data");

    // 9. Clean up sandbox completely
    fs::remove_all(fs::path(sandbox), ec);
    check(!is_directory(sandbox), "Sandbox directory cleaned up completely");

    log << "Self-test summary: " << (fails == 0 ? "ALL PASSED" : "FAILED") << " (failures=" << fails << ")\n";
    out_report = log.str();
    return fails == 0 ? 0 : 1;
}

} // namespace csp_installer
