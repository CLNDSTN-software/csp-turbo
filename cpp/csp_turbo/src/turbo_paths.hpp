#pragma once

// Module-relative path resolver for CSP-Turbo (portable, zero-alloc after init, UAC-safe).
// Resolves install, config, profile, history, actions, and log paths dynamically
// from the loaded module location with automatic %LOCALAPPDATA%\CSP-Turbo fallback
// when installed in a read-only directory (such as Program Files).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cwchar>
#include <string>

namespace csp_turbo {
namespace paths {

namespace detail {

inline bool ends_with_ci(const std::wstring& s, const wchar_t* suffix) noexcept {
    const size_t slen = std::wcslen(suffix);
    if (s.size() < slen) return false;
    return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
}

inline void strip_trailing_slashes(std::wstring& s) {
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) {
        s.pop_back();
    }
}

inline std::wstring parent_dir(const std::wstring& s) {
    std::wstring out = s;
    strip_trailing_slashes(out);
    const size_t pos = out.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return out;
    if (pos == 2 && out.size() >= 2 && out[1] == L':') {
        return out.substr(0, 3);
    }
    return out.substr(0, pos);
}

inline bool dir_is_writable(const std::wstring& dir) noexcept {
    if (dir.empty()) return false;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return false;
    }
    wchar_t probe[MAX_PATH]{};
    if (GetTempFileNameW(dir.c_str(), L"cst", 0, probe) == 0) {
        return false;
    }
    DeleteFileW(probe);
    return true;
}

inline void anchor_fn() noexcept {}

inline std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
    return out;
}

inline void copy_w(wchar_t (&dst)[MAX_PATH], const std::wstring& src) noexcept {
    wcsncpy_s(dst, src.c_str(), _TRUNCATE);
}

inline void copy_u8(char (&dst)[MAX_PATH * 2], const std::wstring& src) noexcept {
    const std::string u = wide_to_utf8(src);
    strncpy_s(dst, u.c_str(), _TRUNCATE);
}

struct ResolvedPaths {
    wchar_t bin_dir[MAX_PATH]{};
    wchar_t root_dir[MAX_PATH]{};
    wchar_t data_dir[MAX_PATH]{};
    wchar_t log_dir[MAX_PATH]{};
    wchar_t profiles_dir[MAX_PATH]{};
    wchar_t data_profiles_dir[MAX_PATH]{};
    wchar_t history_dir[MAX_PATH]{};
    wchar_t actions_dir[MAX_PATH]{};

    wchar_t core_src_path[MAX_PATH]{};
    wchar_t shadow_dir[MAX_PATH]{};
    wchar_t kill_switch_path[MAX_PATH]{};
    wchar_t data_kill_switch_path[MAX_PATH]{};
    wchar_t shim_log_path[MAX_PATH]{};

    wchar_t ini_primary[MAX_PATH]{};
    wchar_t ini_fallback[MAX_PATH]{};
    wchar_t rules_primary[MAX_PATH]{};
    wchar_t rules_fallback[MAX_PATH]{};
    wchar_t stats_path[MAX_PATH]{};
    wchar_t wave_b_stats_path[MAX_PATH]{};
    wchar_t init_log_path[MAX_PATH]{};
    wchar_t profile_path[MAX_PATH]{};
    wchar_t live_profile_path[MAX_PATH]{};
    wchar_t diag_log_path[MAX_PATH]{};
    wchar_t scrub_diag_path[MAX_PATH]{};
    wchar_t gpu_dump_trig_path[MAX_PATH]{};
    wchar_t tool_switch_trace_path[MAX_PATH]{};

    wchar_t version_trace_path[MAX_PATH]{};
    wchar_t crash_trace_path[MAX_PATH]{};
    wchar_t pending_update_path[MAX_PATH]{};
    wchar_t boot_guard_path[MAX_PATH]{};
    wchar_t mapper_script_path[MAX_PATH]{};

    wchar_t actions_ini_path[MAX_PATH]{};
    wchar_t actions_log_path[MAX_PATH]{};
    wchar_t temp_loop_ini_path[MAX_PATH]{};

    wchar_t autobench_cmd_path[MAX_PATH]{};
    wchar_t autobench_res_path[MAX_PATH]{};
    wchar_t autobench_res_tmp_path[MAX_PATH]{};
    wchar_t autobench_out_dir[MAX_PATH]{};
    char    autobench_res_tmp_u8[MAX_PATH * 2]{};
    char    autobench_out_dir_u8[MAX_PATH * 2]{};

    char    topdown_all_u8[MAX_PATH * 2]{};
    char    topdown_trace_u8[MAX_PATH * 2]{};
    char    wmpaint_hotspots_u8[MAX_PATH * 2]{};
    char    slow_pin_trace_u8[MAX_PATH * 2]{};
    char    tool_switch_trace_u8[MAX_PATH * 2]{};
    char    smart_fill_bench_u8[MAX_PATH * 2]{};
    char    log_dir_u8[MAX_PATH * 2]{};
};

inline const ResolvedPaths& get() noexcept {
    static std::atomic<int> s_state{0}; // 0=uninit, 1=initing, 2=ready
    static ResolvedPaths s_paths{};

    if (s_state.load(std::memory_order_acquire) == 2) {
        return s_paths;
    }
    int expected = 0;
    if (s_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
        wchar_t mod_path[MAX_PATH]{};
        HMODULE hMod = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&anchor_fn),
                &hMod) && hMod) {
            GetModuleFileNameW(hMod, mod_path, MAX_PATH);
        }
        std::wstring bin = mod_path[0] ? parent_dir(mod_path) : L".";
        strip_trailing_slashes(bin);
        // Shadow copies run from <bin>\loaded\CSP-Turbo-Core_<pid>.dll
        if (ends_with_ci(bin, L"\\loaded")) {
            bin = parent_dir(bin);
        }

        std::wstring root = bin;
        if (ends_with_ci(root, L"\\bin") || ends_with_ci(root, L"\\build")) {
            root = parent_dir(root);
        }
        if (ends_with_ci(root, L"\\cpp\\csp_turbo")) {
            root = parent_dir(parent_dir(root));
        }

        const bool bin_writable  = dir_is_writable(bin);
        const bool root_writable = dir_is_writable(root);

        std::wstring data = root_writable ? root : L"";
        if (data.empty()) {
            wchar_t local_app[MAX_PATH]{};
            const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH);
            if (n > 0 && n < MAX_PATH - 16) {
                data = std::wstring(local_app) + L"\\CSP-Turbo";
                CreateDirectoryW(data.c_str(), nullptr);
            } else {
                data = root;
            }
        }

        // Preserve <data>\tmp when already present (portable/dev layout); otherwise use <data>\logs
        std::wstring logs = data + L"\\tmp";
        const DWORD tmp_attrs = GetFileAttributesW(logs.c_str());
        if (tmp_attrs == INVALID_FILE_ATTRIBUTES || (tmp_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            logs = data + L"\\logs";
        }

        std::wstring prof = root + L"\\profiles";
        if (GetFileAttributesW(prof.c_str()) == INVALID_FILE_ATTRIBUTES) {
            std::wstring alt = bin + L"\\profiles";
            if (GetFileAttributesW(alt.c_str()) != INVALID_FILE_ATTRIBUTES) {
                prof = alt;
            }
        }

        const std::wstring cfg_dir = bin_writable ? bin : data;
        const std::wstring hist    = data + L"\\history";
        const std::wstring acts    = data + L"\\actions";
        const std::wstring ab_dir  = logs + L"\\autobench";

        copy_w(s_paths.bin_dir,      bin);
        copy_w(s_paths.root_dir,     root);
        copy_w(s_paths.data_dir,     data);
        copy_w(s_paths.log_dir,      logs);
        copy_w(s_paths.profiles_dir,      prof);
        copy_w(s_paths.data_profiles_dir, data + L"\\profiles");
        copy_w(s_paths.history_dir,       hist);
        copy_w(s_paths.actions_dir,       acts);

        copy_w(s_paths.core_src_path,         bin + L"\\CSP-Turbo-Core.dll");
        copy_w(s_paths.shadow_dir,            bin + L"\\loaded");
        copy_w(s_paths.kill_switch_path,      bin + L"\\DISABLED");
        copy_w(s_paths.data_kill_switch_path, data + L"\\DISABLED");
        copy_w(s_paths.shim_log_path,         logs + L"\\csp_turbo_shim.log");

        copy_w(s_paths.ini_primary,        cfg_dir + L"\\csp_turbo.ini");
        copy_w(s_paths.ini_fallback,       root + L"\\csp_turbo.ini");
        copy_w(s_paths.rules_primary,      cfg_dir + L"\\csp_turbo_tool_rules.ini");
        copy_w(s_paths.rules_fallback,     root + L"\\csp_turbo_tool_rules.ini");
        copy_w(s_paths.stats_path,             logs + L"\\csp_turbo_stats.log");
        copy_w(s_paths.wave_b_stats_path,      logs + L"\\csp_wave_b_stats.log");
        copy_w(s_paths.init_log_path,          logs + L"\\csp_turbo_init.log");
        copy_w(s_paths.profile_path,           logs + L"\\csp_hotspot_profile.log");
        copy_w(s_paths.live_profile_path,      logs + L"\\csp_hotspot_live.log");
        copy_w(s_paths.diag_log_path,          logs + L"\\csp_turbo_diag.log");
        copy_w(s_paths.scrub_diag_path,        logs + L"\\csp_scrub_diag.log");
        copy_w(s_paths.gpu_dump_trig_path,     logs + L"\\csp_dump_gpu_vp.txt");
        copy_w(s_paths.tool_switch_trace_path, logs + L"\\csp_tool_switch_trace.log");

        copy_w(s_paths.version_trace_path,  logs + L"\\csp_turbo_version_trace.log");
        copy_w(s_paths.crash_trace_path,    logs + L"\\csp_turbo_crash_trace.log");
        copy_w(s_paths.pending_update_path, logs + L"\\pending_csp_update.json");
        copy_w(s_paths.boot_guard_path,     logs + L"\\csp_turbo_boot_crash_guard.flag");
        copy_w(s_paths.mapper_script_path,  root + L"\\scripts\\build_csp_symbol_map.py");

        copy_w(s_paths.actions_ini_path,   acts + L"\\expanded_actions.ini");
        copy_w(s_paths.actions_log_path,   logs + L"\\csp_turbo_actions.log");
        copy_w(s_paths.temp_loop_ini_path, data + L"\\csp_turbo_temp_loop.ini");

        copy_w(s_paths.autobench_cmd_path,     logs + L"\\csp_autobench_cmd.txt");
        copy_w(s_paths.autobench_res_path,     logs + L"\\csp_autobench_result.txt");
        copy_w(s_paths.autobench_res_tmp_path, logs + L"\\csp_autobench_result.tmp");
        copy_w(s_paths.autobench_out_dir,      ab_dir);
        copy_u8(s_paths.autobench_res_tmp_u8,  logs + L"\\csp_autobench_result.tmp");
        copy_u8(s_paths.autobench_out_dir_u8,  ab_dir);

        copy_u8(s_paths.topdown_all_u8,       logs + L"\\csp_topdown_all.log");
        copy_u8(s_paths.topdown_trace_u8,     logs + L"\\csp_topdown_trace.log");
        copy_u8(s_paths.wmpaint_hotspots_u8,  logs + L"\\csp_wmpaint_hotspots.log");
        copy_u8(s_paths.slow_pin_trace_u8,    logs + L"\\csp_slow_pin_trace.log");
        copy_u8(s_paths.tool_switch_trace_u8, logs + L"\\csp_tool_switch_trace.log");
        copy_u8(s_paths.smart_fill_bench_u8,  logs + L"\\csp_smart_fill_bench.log");
        copy_u8(s_paths.log_dir_u8,           logs);

        s_state.store(2, std::memory_order_release);
    } else {
        while (s_state.load(std::memory_order_acquire) != 2) {
            SwitchToThread();
        }
    }
    return s_paths;
}

} // namespace detail

inline const wchar_t* bin_dir() noexcept               { return detail::get().bin_dir; }
inline const wchar_t* root_dir() noexcept              { return detail::get().root_dir; }
inline const wchar_t* data_dir() noexcept              { return detail::get().data_dir; }
inline const wchar_t* log_dir() noexcept               { return detail::get().log_dir; }
inline const wchar_t* profiles_dir() noexcept          { return detail::get().profiles_dir; }
inline const wchar_t* data_profiles_dir() noexcept     { return detail::get().data_profiles_dir; }
inline const wchar_t* history_dir() noexcept           { return detail::get().history_dir; }
inline const wchar_t* actions_dir() noexcept           { return detail::get().actions_dir; }

inline const wchar_t* core_src_path() noexcept         { return detail::get().core_src_path; }
inline const wchar_t* shadow_dir() noexcept            { return detail::get().shadow_dir; }
inline const wchar_t* kill_switch_path() noexcept      { return detail::get().kill_switch_path; }
inline const wchar_t* data_kill_switch_path() noexcept { return detail::get().data_kill_switch_path; }
inline const wchar_t* shim_log_path() noexcept         { return detail::get().shim_log_path; }

inline const wchar_t* ini_primary_path() noexcept      { return detail::get().ini_primary; }
inline const wchar_t* ini_fallback_path() noexcept     { return detail::get().ini_fallback; }
inline const wchar_t* rules_primary_path() noexcept    { return detail::get().rules_primary; }
inline const wchar_t* rules_fallback_path() noexcept   { return detail::get().rules_fallback; }
inline const wchar_t* stats_path() noexcept            { return detail::get().stats_path; }
inline const wchar_t* wave_b_stats_path() noexcept     { return detail::get().wave_b_stats_path; }
inline const wchar_t* init_log_path() noexcept         { return detail::get().init_log_path; }
inline const wchar_t* profile_path() noexcept          { return detail::get().profile_path; }
inline const wchar_t* live_profile_path() noexcept     { return detail::get().live_profile_path; }
inline const wchar_t* diag_log_path() noexcept         { return detail::get().diag_log_path; }
inline const wchar_t* scrub_diag_path() noexcept       { return detail::get().scrub_diag_path; }
inline const wchar_t* gpu_dump_trig_path() noexcept    { return detail::get().gpu_dump_trig_path; }
inline const wchar_t* tool_switch_trace_path() noexcept{ return detail::get().tool_switch_trace_path; }

inline const wchar_t* version_trace_path() noexcept    { return detail::get().version_trace_path; }
inline const wchar_t* crash_trace_path() noexcept      { return detail::get().crash_trace_path; }
inline const wchar_t* pending_update_path() noexcept   { return detail::get().pending_update_path; }
inline const wchar_t* boot_guard_path() noexcept       { return detail::get().boot_guard_path; }
inline const wchar_t* mapper_script_path() noexcept    { return detail::get().mapper_script_path; }

inline const wchar_t* actions_ini_path() noexcept      { return detail::get().actions_ini_path; }
inline const wchar_t* actions_log_path() noexcept      { return detail::get().actions_log_path; }
inline const wchar_t* temp_loop_ini_path() noexcept    { return detail::get().temp_loop_ini_path; }

inline const wchar_t* autobench_cmd_path() noexcept    { return detail::get().autobench_cmd_path; }
inline const wchar_t* autobench_res_path() noexcept    { return detail::get().autobench_res_path; }
inline const wchar_t* autobench_res_tmp_path() noexcept{ return detail::get().autobench_res_tmp_path; }
inline const wchar_t* autobench_out_dir() noexcept     { return detail::get().autobench_out_dir; }
inline const char*    autobench_res_tmp_u8() noexcept  { return detail::get().autobench_res_tmp_u8; }
inline const char*    autobench_out_dir_u8() noexcept  { return detail::get().autobench_out_dir_u8; }

inline const char*    topdown_all_u8() noexcept        { return detail::get().topdown_all_u8; }
inline const char*    topdown_trace_u8() noexcept      { return detail::get().topdown_trace_u8; }
inline const char*    wmpaint_hotspots_u8() noexcept   { return detail::get().wmpaint_hotspots_u8; }
inline const char*    slow_pin_trace_u8() noexcept     { return detail::get().slow_pin_trace_u8; }
inline const char*    tool_switch_trace_u8() noexcept  { return detail::get().tool_switch_trace_u8; }
inline const char*    smart_fill_bench_u8() noexcept   { return detail::get().smart_fill_bench_u8; }
inline const char*    log_dir_u8() noexcept            { return detail::get().log_dir_u8; }

inline std::wstring log_file(const wchar_t* rel) {
    std::wstring out(log_dir());
    if (!out.empty() && out.back() != L'\\') out.push_back(L'\\');
    if (rel) out += rel;
    return out;
}

inline void ensure_log_dir() noexcept {
    CreateDirectoryW(data_dir(), nullptr);
    CreateDirectoryW(log_dir(), nullptr);
}

inline void ensure_actions_dir() noexcept {
    CreateDirectoryW(data_dir(), nullptr);
    CreateDirectoryW(actions_dir(), nullptr);
}

// Atomic single-backup size-capped log rotation (default 512 KB -> <path>.prev, max ~1 MB on disk).
// Safe to call off-thread before appending; returns true iff the file was rotated.
inline bool rotate_log_if_oversized(const wchar_t* path, uint64_t max_bytes = 512ULL * 1024ULL) noexcept {
    if (!path || !*path || max_bytes == 0ULL) return false;
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return false;
    if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) return false;
    const uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                        static_cast<uint64_t>(fad.nFileSizeLow);
    if (sz < max_bytes) return false;
    wchar_t prev[520]{};
    const int n = _snwprintf_s(prev, _countof(prev), _TRUNCATE, L"%s.prev", path);
    if (n <= 0) return false;
    return MoveFileExW(path, prev, MOVEFILE_REPLACE_EXISTING) != FALSE;
}

// Rotates all append-only diagnostic/action logs if >= max_bytes, throttled to once per 60s
// unless force=true so callers on background flush loops incur negligible metadata I/O.
inline void rotate_all_append_logs_if_oversized(bool force = false, uint64_t max_bytes = 512ULL * 1024ULL) noexcept {
    static std::atomic<uint64_t> s_last_check_ms{0};
    const uint64_t now = GetTickCount64();
    if (!force) {
        const uint64_t prev = s_last_check_ms.load(std::memory_order_relaxed);
        if (prev != 0ULL && now >= prev && (now - prev) < 60000ULL) return;
    }
    s_last_check_ms.store(now, std::memory_order_relaxed);
    rotate_log_if_oversized(actions_log_path(), max_bytes);
    rotate_log_if_oversized(init_log_path(), max_bytes);
    rotate_log_if_oversized(diag_log_path(), max_bytes);
    rotate_log_if_oversized(version_trace_path(), max_bytes);
    const std::wstring sf = log_file(L"csp_smart_fill_bench.log");
    rotate_log_if_oversized(sf.c_str(), max_bytes);
}

} // namespace paths
} // namespace csp_turbo
