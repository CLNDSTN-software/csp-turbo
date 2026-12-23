#pragma once

// ============================================================================
// Crash Hardening, Fault Circuit Breaker & Guaranteed Recovery Verification
//
// In-process chaos suite (T1-T8) + isolated child-process real-crash suite
// (C1-C6). Every window uses HWND_MESSAGE and every child process spawns with
// CREATE_NO_WINDOW + SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX.
// All artifacts are stored under %TEMP%\csp_turbo_crash_tests_<pid>\ and
// cleaned up on exit.
// ============================================================================

#include "../src/crash_shield.hpp"
#include "../src/version_and_trace.hpp"
#include "../src/running_file_history.hpp"
#include "../src/history_journal.hpp"
#include "../src/clip_splicer.hpp"
#include "../src/empty_layer_eye.hpp"
#include "../src/shift_line_pressure.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <intrin.h>

namespace crash_hardening_tests {

using namespace csp_turbo;

inline void del_tree_recursive(const std::wstring& dir) noexcept {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring child = dir + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                del_tree_recursive(child);
            } else {
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

inline std::string read_text_file_u8(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string out;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < 4LL * 1024LL * 1024LL) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        DWORD got = 0u;
        if (!ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr)) {
            out.clear();
        } else {
            out.resize(got);
        }
    }
    CloseHandle(h);
    return out;
}

inline bool set_file_mtime_past_sec(const std::wstring& path, int64_t age_sec) noexcept {
    HANDLE h = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart  = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    const uint64_t delta = static_cast<uint64_t>(age_sec) * 10000000ULL;
    if (ui.QuadPart > delta) ui.QuadPart -= delta;
    ft.dwLowDateTime  = ui.LowPart;
    ft.dwHighDateTime = ui.HighPart;
    const bool ok = (SetFileTime(h, nullptr, nullptr, &ft) != 0);
    CloseHandle(h);
    return ok;
}

inline size_t count_files_with_ext(const std::wstring& dir, const std::wstring& pattern) noexcept {
    size_t n = 0u;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) ++n;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return n;
}

__declspec(noinline) inline void trigger_real_null_deref_av() noexcept {
    volatile int* p = reinterpret_cast<volatile int*>(0x10);
    *p = 0x5A5A5A5A;
}

__declspec(noinline) inline uint64_t trigger_real_stack_overflow(uint64_t depth) noexcept {
    volatile uint8_t scratch[4096]{};
    scratch[depth & 4095u] = static_cast<uint8_t>(depth & 0xFFu);
    return scratch[0] + trigger_real_stack_overflow(depth + 1u) + 1u;
}

// Paths of every file in `dir` that matches `pattern`.
inline std::vector<std::wstring> list_files(const std::wstring& dir, const std::wstring& pattern) {
    std::vector<std::wstring> out;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) out.push_back(dir + L"\\" + fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

inline bool write_file_bytes(const std::wstring& path, const std::string& bytes) noexcept {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0u;
    const bool ok = bytes.empty() || (WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr) != 0);
    CloseHandle(h);
    return ok && wr == bytes.size();
}

// Reads the exception stream (type 6) of a minidump: thread id and exception code. False when the file is no dump.
inline bool read_minidump_exception(const std::string& dmp, uint32_t* out_tid, uint32_t* out_code) noexcept {
    auto u32 = [&](size_t off) noexcept -> uint32_t {
        uint32_t v = 0u;
        if (off + 4u <= dmp.size()) std::memcpy(&v, dmp.data() + off, 4u);
        return v;
    };
    if (dmp.size() < 32u || dmp.compare(0, 4, "MDMP") != 0) return false;
    const uint32_t n_streams = u32(8), dir = u32(12);
    for (uint32_t i = 0; i < n_streams && i < 64u; ++i) {
        const size_t ent = static_cast<size_t>(dir) + static_cast<size_t>(i) * 12u; // type, size, position
        if (u32(ent) != 6u) continue;
        const uint32_t pos = u32(ent + 8u);
        if (pos == 0u || static_cast<size_t>(pos) + 12u > dmp.size()) return false;
        *out_tid  = u32(pos);
        *out_code = u32(static_cast<size_t>(pos) + 8u);
        return true;
    }
    return false;
}

inline int minidump_test_filter(EXCEPTION_POINTERS* ep, const wchar_t* trace_path, DWORD timeout_ms, HANDLE block_until) noexcept {
    VersionAndTraceManager::write_minidump_for_test(ep, trace_path, timeout_ms, block_until);
    return EXCEPTION_EXECUTE_HANDLER;
}
__declspec(noinline) inline void raise_and_dump(
    uint32_t code, const wchar_t* trace_path,
    DWORD timeout_ms = VersionAndTraceManager::kMiniDumpTimeoutMs, HANDLE block_until = nullptr
) noexcept {
    __try {
        RaiseException(code, 0u, 0u, nullptr);
    } __except (minidump_test_filter(GetExceptionInformation(), trace_path, timeout_ms, block_until)) {
    }
}

template <class V>
inline void put_at(uint8_t* base, size_t off, V v) noexcept { std::memcpy(base + off, &v, sizeof(v)); }

static RunningFileHistoryEngine* s_c4_child_eng = nullptr;
static void __cdecl c4_child_emergency_cb(uint32_t /*exc_code*/, HANDLE crash_file) noexcept {
    if (s_c4_child_eng) {
        s_c4_child_eng->emergency_crash_flush_noexcept(crash_file);
    }
}

// ============================================================================
// Child-Process Real-Crash Entry Point (--crash-child=<C1..C6> --crash-dir=<dir>)
// ============================================================================
inline int maybe_run_crash_child_from_cmdline() {
    int n_args = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &n_args);
    if (!wargv) return -1;

    std::wstring child_case;
    std::wstring child_dir;
    for (int i = 1; i < n_args; ++i) {
        if (std::wcsncmp(wargv[i], L"--crash-child=", 14) == 0) {
            child_case = wargv[i] + 14;
        } else if (std::wcsncmp(wargv[i], L"--crash-dir=", 12) == 0) {
            child_dir = wargv[i] + 12;
        }
    }
    LocalFree(wargv);

    if (child_case.empty()) return -1;

    // Zero dialogs / zero WER hangs / zero abort boxes
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX, nullptr);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);

    if (child_dir.empty()) {
        wchar_t td[MAX_PATH]{};
        GetTempPathW(MAX_PATH, td);
        child_dir = std::wstring(td) + L"csp_turbo_crash_child_" + std::to_wstring(GetCurrentProcessId());
    }
    history_util::ensure_directory_recursive(child_dir);

    const std::wstring trace_path = child_dir + L"\\crash_trace.log";
    const std::wstring guard_path = child_dir + L"\\boot_guard.flag";
    const std::wstring vtrace_path = child_dir + L"\\version_trace.log";
    const std::wstring pend_path = child_dir + L"\\pending_update.json";
    VersionAndTraceManager::set_crash_trace_path_override(trace_path.c_str(), guard_path.c_str(), vtrace_path.c_str(), pend_path.c_str());
    VersionAndTraceManager::set_minidump_enabled(child_case == L"C8"); // C8 is the one that checks the dump
    CrashShieldRegistry::get().configure(true, 1u);
    FatalCrashLatch::reset_for_tests();

    if (child_case == L"C8") {
        // Real AV with minidumps on, through the same handler as in Clip Studio
        VersionAndTraceManager::install_crash_handlers();
        trigger_real_null_deref_av();
        return 3;
    }

    if (child_case == L"C1") {
        // Real AV + active HistoryJournalStore keeping clean_exit = 0
        HistoryJournalStore st;
        std::string err;
        if (!st.open(child_dir + L"\\hist_c1", err)) return 2;
        VersionAndTraceManager::install_crash_handlers();
        trigger_real_null_deref_av();
        return 3;
    }

    if (child_case == L"C2") {
        // Clobber SetUnhandledExceptionFilter after install -> VEH re-asserts UEF
        VersionAndTraceManager::install_crash_handlers();
        auto hostile_uef = [](EXCEPTION_POINTERS*) -> LONG { return EXCEPTION_EXECUTE_HANDLER; };
        SetUnhandledExceptionFilter(+hostile_uef);
        trigger_real_null_deref_av();
        return 3;
    }

    if (child_case == L"C3") {
        // Real stack overflow with guaranteed stack preserved
        VersionAndTraceManager::install_crash_handlers();
        const uint64_t r = trigger_real_stack_overflow(1u);
        return (r == 0u) ? 4 : 3;
    }

    if (child_case == L"C4") {
        // Real AV mid-edit with dirty tile pending -> .ctem emergency flush
        const std::wstring hist_dir  = child_dir + L"\\hist_c4";
        const std::wstring base_clip = child_dir + L"\\base_c4.clip";
        const std::string  ext_a     = "extrnlidC4C4C4C4C4C4C4C4C4C4C4C4C4C4C4C4";
        const std::string  uuid_a    = "11223344556677889900AABBCCDDEEFF";
        std::string err;
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        if (!build_synthetic_test_clip(base_clip, ext_a, { empty_tile, empty_tile, empty_tile, empty_tile }, 64u, 64u, err)) {
            return 2;
        }
        set_file_mtime_past_sec(base_clip, 180);

        TurboConfig hcfg{};
        hcfg.enabled = true;
        hcfg.feature_file_history = true;
        wcsncpy_s(hcfg.history_dir, 260, hist_dir.c_str(), _TRUNCATE);
        TurboStats hstats{};
        auto eng = std::make_unique<RunningFileHistoryEngine>();
        eng->init(nullptr, hcfg, &hstats);
        const std::string doc_id = history_util::doc_id_from_path(base_clip);
        const int64_t cp1 = eng->store().register_checkpoint(doc_id, base_clip, base_clip, "save", 100);
        if (cp1 <= 0) return 2;

        eng->set_test_hooks(
            0x12345678ULL,
            [](void* slot, int32_t) -> uint8_t* { return slot ? *reinterpret_cast<uint8_t**>(slot) : nullptr; },
            [](void*) {}
        );
        const uint32_t tw = 64u, th = 64u, raw_len = tw * th * 5u;
        std::vector<uint8_t> dirty_pix(raw_len, 0x5Au);
        alignas(16) uint8_t tes[4 * 0x48]{};
        for (int i = 0; i < 4; ++i) {
            uint8_t* te = tes + i * 0x48;
            *reinterpret_cast<uint32_t*>(te + 0x08) = raw_len;
            *reinterpret_cast<uint32_t*>(te + 0x0C) = tw;
            *reinterpret_cast<uint32_t*>(te + 0x10) = th;
            *reinterpret_cast<uint32_t*>(te + 0x14) = 0x10000000u;
        }
        *reinterpret_cast<void**>(tes + 1 * 0x48 + 0x38) = dirty_pix.data();

        alignas(16) uint8_t off_buf[0x120]{};
        alignas(16) uint8_t lvl_buf[0x80]{};
        alignas(16) uint8_t mip_buf[0x80]{};
        alignas(16) uint8_t root_buf[0x260]{};
        alignas(16) uint8_t lay_buf[0x260]{};
        BoostSharedPtr mip_sp{ lvl_buf, nullptr };
        *reinterpret_cast<uintptr_t*>(off_buf + 0x100) = reinterpret_cast<uintptr_t>(tes);
        *reinterpret_cast<uintptr_t*>(off_buf + 0x108) = reinterpret_cast<uintptr_t>(tes + 4u * 0x48u);
        *reinterpret_cast<uint32_t*>(off_buf + 0x90)   = 2u;
        *reinterpret_cast<uint32_t*>(off_buf + 0x94)   = 2u;
        *reinterpret_cast<const uint8_t**>(lvl_buf + 0x68) = off_buf;
        *reinterpret_cast<const BoostSharedPtr**>(mip_buf + 0x68) = &mip_sp;
        *reinterpret_cast<const BoostSharedPtr**>(mip_buf + 0x70) = &mip_sp + 1;
        for (int b = 0; b < 16; ++b) {
            auto hexv = [&](char c) -> uint8_t {
                if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
                return static_cast<uint8_t>(10 + c - 'A');
            };
            lay_buf[g_csp_structs.pwlayer_uuid_lo + b] = static_cast<uint8_t>((hexv(uuid_a[b * 2]) << 4) | hexv(uuid_a[b * 2 + 1]));
        }
        *reinterpret_cast<const uint8_t**>(lay_buf + 0xB8) = mip_buf;
        std::vector<BoostSharedPtr> root_ch{ BoostSharedPtr{ lay_buf, nullptr } };
        *reinterpret_cast<const BoostSharedPtr**>(root_buf + g_csp_structs.pwlayer_children_beg) = root_ch.data();
        *reinterpret_cast<const BoostSharedPtr**>(root_buf + g_csp_structs.pwlayer_children_end) = root_ch.data() + root_ch.size();

        eng->index_layer_tree_from_root_for_test(root_buf);
        eng->set_emergency_context_for_test(doc_id, cp1, 0u);
        eng->on_tile_lock_write(tes + 1 * 0x48);

        s_c4_child_eng = eng.get();
        VersionAndTraceManager::register_emergency_crash_callback(&c4_child_emergency_cb);
        VersionAndTraceManager::install_crash_handlers();

        trigger_real_null_deref_av();
        return 3;
    }

    if (child_case == L"C5") {
        // Dual-thread simultaneous AV race -> crash gate serializes cleanly without deadlock
        VersionAndTraceManager::install_crash_handlers();
        std::atomic<int> ready{0};
        std::thread t1([&]() {
            install_thread_stack_guarantee(32768u);
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2) {}
            trigger_real_null_deref_av();
        });
        std::thread t2([&]() {
            install_thread_stack_guarantee(32768u);
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (ready.load(std::memory_order_acquire) < 2) {}
            trigger_real_null_deref_av();
        });
        t1.join();
        t2.join();
        return 3;
    }

    if (child_case == L"C6") {
        // Simulated STATUS_HEAP_CORRUPTION (0xC0000374) -> raw log + FatalCrashLatch
        VersionAndTraceManager::install_crash_handlers();
        RaiseException(0xC0000374u, EXCEPTION_NONCONTINUABLE, 0u, nullptr);
        return 3;
    }

    if (child_case == L"C7") {
        // Real kernel __fastfail (0xC0000409) during startup bypasses VEH/UEF/CRT -> dead-man's-switch must survive!
        VersionAndTraceManager::set_core_build_id_for_test(true, 0x6B25BF44u, 0x006A1000u);
        const bool ok = VersionAndTraceManager::begin_session("1.0.7_test", 0u, nullptr, false, false, nullptr);
        if (!ok) return 5;
        if (GetFileAttributesW(guard_path.c_str()) == INVALID_FILE_ATTRIBUTES) return 6;
        __fastfail(FAST_FAIL_STACK_COOKIE_CHECK_FAILURE);
        return 3;
    }

    return 99;
}

inline bool spawn_and_wait_crash_child(
    const wchar_t* self_exe_w,
    const wchar_t* case_name,
    const std::wstring& child_dir,
    DWORD& out_exit_code,
    DWORD timeout_ms = 12000u
) {
    out_exit_code = 0u;
    history_util::ensure_directory_recursive(child_dir);
    std::wstring cmd = std::wstring(L"\"") + self_exe_w + L"\" --crash-child=" + case_name +
                       L" --crash-dir=\"" + child_dir + L"\"";
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self_exe_w, cmd_mut.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    const DWORD wait_rc = WaitForSingleObject(pi.hProcess, timeout_ms);
    if (wait_rc != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 0xDEAD0001u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    GetExitCodeProcess(pi.hProcess, &out_exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return out_exit_code != 0u && out_exit_code != STILL_ACTIVE;
}

inline int run_crash_hardening_tests(const char* argv0) {
    int fails = 0;
    wchar_t tmp_base[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp_base);
    const std::wstring test_root = std::wstring(tmp_base) + L"csp_turbo_crash_tests_" +
                                   std::to_wstring(GetCurrentProcessId()) + L"_" +
                                   std::to_wstring(GetTickCount64());
    history_util::ensure_directory_recursive(test_root);

    wchar_t self_exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, self_exe, MAX_PATH) && argv0) {
        MultiByteToWideChar(CP_ACP, 0, argv0, -1, self_exe, MAX_PATH);
    }

    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] CrashHardening: %s\n", msg);
            ++fails;
        }
    };

    // T1: CrashShieldRegistry threshold tripping, per-engine isolation, SEH + C++ fault catch
    {
        auto& reg = CrashShieldRegistry::get();
        reg.reset_all();
        reg.configure(true, 3u);

        int ran_when_tripped = 0;
        const bool ok1 = crash_shield_call(ShieldEngine::SmartFill, "t1_av", [&]() {
            volatile int* bad = reinterpret_cast<volatile int*>(0x10);
            *bad = 1;
        });
        const bool ok2 = crash_shield_call(ShieldEngine::SmartFill, "t1_cpp", [&]() {
            throw std::runtime_error("synthetic stl/cpp fault");
        });
        chk(!ok1 && !ok2, "T1 faults 1 & 2 return false");
        chk(reg.engine_faults(ShieldEngine::SmartFill) == 2u, "T1 fault count == 2");
        chk(!reg.is_tripped(ShieldEngine::SmartFill), "T1 not tripped below threshold 3");

        const bool ok3 = crash_shield_call(ShieldEngine::SmartFill, "t1_trip", [&]() {
            volatile int* bad = nullptr;
            *bad = 2;
        });
        chk(!ok3 && reg.is_tripped(ShieldEngine::SmartFill), "T1 tripped at threshold 3");
        chk(!reg.is_tripped(ShieldEngine::UiInput), "T1 sibling engine stays isolated/healthy");

        const bool ok4 = crash_shield_call(ShieldEngine::SmartFill, "t1_bypassed", [&]() {
            ++ran_when_tripped;
        });
        chk(!ok4 && ran_when_tripped == 0, "T1 tripped engine skips body cleanly");

        reg.reset_all();
        chk(!reg.is_tripped(ShieldEngine::SmartFill) && reg.total_faults() == 0u, "T1 reset_all clears state");
        reg.configure(true, 1u);
    }

    // T2: BusyOpTracker nested & cross-thread mask counting
    {
        BusyOpTracker::reset_for_tests();
        {
            ScopedBusyOp b_save(BusyOpBit::Save);
            chk(BusyOpTracker::any_destructive_op_busy(), "T2 Save marks destructive op");
            chk(BusyOpTracker::hot_reload_blocked(), "T2 hot reload blocked while Save busy");
            std::thread worker([&]() {
                ScopedBusyOp b_ws(BusyOpBit::WorkspaceApply);
                if (!BusyOpTracker::is_busy(BusyOpBit::Save | BusyOpBit::WorkspaceApply)) {
                    fails += 1;
                }
            });
            worker.join();
            chk(BusyOpTracker::is_busy(BusyOpBit::Save) && !BusyOpTracker::is_busy(BusyOpBit::WorkspaceApply),
                "T2 WorkspaceApply cleared after worker join");
        }
        chk(!BusyOpTracker::any_destructive_op_busy() && !BusyOpTracker::hot_reload_blocked(),
            "T2 all masks cleared on scope exit");
    }

    // T3: ScopedTlsBool / ScopedTlsDepth / ScopedTlsAssign unwind safety
    {
        bool flag = false;
        int  depth = 0;
        int  val = 7;
        try {
            ScopedTlsBool tb(flag, true);
            ScopedTlsDepth td(depth);
            ScopedTlsAssign<int> ta(val, 42);
            chk(flag && depth == 1 && val == 42, "T3 guards active in scope");
            throw std::runtime_error("unwind check");
        } catch (...) {}
        chk(!flag && depth == 0 && val == 7, "T3 guards restored on C++ exception unwind");
    }

    // T4: FatalCrashLatch blocks mark_clean_exit_fast() and HistoryJournalStore::close(true)
    {
        FatalCrashLatch::reset_for_tests();
        const std::wstring t4_dir = test_root + L"\\t4";
        {
            TurboConfig hcfg{};
            hcfg.enabled = true;
            hcfg.feature_file_history = true;
            wcsncpy_s(hcfg.history_dir, 260, t4_dir.c_str(), _TRUNCATE);
            TurboStats hstats{};
            RunningFileHistoryEngine eng;
            eng.init(nullptr, hcfg, &hstats);
            FatalCrashLatch::mark_fatal_crash();
            eng.mark_clean_exit_fast();
            eng.shutdown(false);
        }
        {
            HistoryJournalStore check_st;
            std::string err;
            chk(check_st.open(t4_dir, err), "T4 reopen history.db");
            const auto sessions = check_st.list_sessions(8);
            bool saw_unclean = false;
            for (const auto& s : sessions) {
                if (!s.is_current && s.clean_exit == 0) saw_unclean = true;
            }
            chk(saw_unclean, "T4 FatalCrashLatch preserved clean_exit == 0 across mark_clean_exit_fast & close(true)");
            check_st.close(true);
        }
        FatalCrashLatch::reset_for_tests();
    }

    // T5: find_unclean_crash_recoveries is strictly read-only & falls back past missing checkpoint
    {
        FatalCrashLatch::reset_for_tests();
        const std::wstring t5_dir = test_root + L"\\t5";
        history_util::ensure_directory_recursive(t5_dir);
        const std::wstring doc_clip = t5_dir + L"\\art5.clip";
        const std::wstring cp1_clip = t5_dir + L"\\cp1_alive.clip";
        const std::wstring cp2_clip = t5_dir + L"\\cp2_dead.clip";
        const std::string  ext_a    = "extrnlidT5T5T5T5T5T5T5T5T5T5T5T5T5T5T5T5";
        std::string err;
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        chk(build_synthetic_test_clip(doc_clip, ext_a, { empty_tile }, 64u, 64u, err) &&
            CopyFileW(doc_clip.c_str(), cp1_clip.c_str(), FALSE) != 0 &&
            CopyFileW(doc_clip.c_str(), cp2_clip.c_str(), FALSE) != 0, "T5 setup clips");
        set_file_mtime_past_sec(doc_clip, 180);

        const std::string doc_id = history_util::doc_id_from_path(doc_clip);
        int64_t cp1_id = 0, cp2_id = 0;
        {
            HistoryJournalStore s_dead;
            chk(s_dead.open(t5_dir, err), "T5 dead session open");
            cp1_id = s_dead.register_checkpoint(doc_id, doc_clip, cp1_clip, "open", 100);
            cp2_id = s_dead.register_checkpoint(doc_id, doc_clip, cp2_clip, "save", 100);
            JournalTileInput jti{};
            jti.external_id = ext_a;
            jti.tile_index  = 0u;
            jti.width       = 64u;
            jti.height      = 64u;
            jti.raw_len     = 64u * 64u * 5u;
            jti.raw_pixels.assign(jti.raw_len, 0x22u);
            chk(cp1_id > 0 && cp2_id > cp1_id &&
                s_dead.append_tile_commit(
                    doc_id, cp2_id, 2, false, { jti },
                    nullptr, nullptr, nullptr, nullptr,
                    history_util::utc_now_epoch_sec() + 5) > 0, "T5 dead commit");
            s_dead.close(false);
        }
        // Make dead session look dead (set pid=0 on existing clean_exit=0 session row)
        {
            const auto& sq = WinSqlite3Api::get();
            void* rdb = nullptr;
            const std::string db_u8 = wide_to_utf8(t5_dir + L"\\history.db");
            if (sq.open_v2(db_u8.c_str(), &rdb, WinSqlite3Api::kOpenRW, nullptr) == WinSqlite3Api::kOk && rdb) {
                sq.exec(rdb, "UPDATE sessions SET pid = 0 WHERE clean_exit = 0;", nullptr, nullptr, nullptr);
                sq.close_v2(rdb);
            }
        }
        DeleteFileW(cp2_clip.c_str());

        HistoryJournalStore s_next;
        chk(s_next.open(t5_dir, err), "T5 next session open");
        const auto r1 = s_next.find_unclean_crash_recoveries();
        const auto r2 = s_next.find_unclean_crash_recoveries();
        const auto r3 = s_next.find_unclean_crash_recoveries();
        chk(r1.size() == 1u && r2.size() == 1u && r3.size() == 1u, "T5 read-only repeated queries idempotent");
        if (!r1.empty()) {
            chk(r1[0].doc_id == doc_id && r1[0].latest_checkpoint_id == cp1_id,
                "T5 dead checkpoint skipped to intact cp1_id");
        }
        s_next.acknowledge_all_dead_crash_sessions();
        const auto r4 = s_next.find_unclean_crash_recoveries();
        chk(r4.empty(), "T5 explicit acknowledge clears pending recovery");
        s_next.close(true);
    }

    // T6: Corrupt LZ4/missing blob best_effort skip + verified .clip output
    {
        const std::wstring t6_dir = test_root + L"\\t6";
        history_util::ensure_directory_recursive(t6_dir);
        const std::wstring base_clip = t6_dir + L"\\base6.clip";
        const std::wstring strict_out = t6_dir + L"\\strict.clip";
        const std::wstring best_out = t6_dir + L"\\best.clip";
        const std::string  ext_a = "extrnlidT6T6T6T6T6T6T6T6T6T6T6T6T6T6T6T6";
        std::string err;
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        chk(build_synthetic_test_clip(base_clip, ext_a, { empty_tile, empty_tile }, 64u, 64u, err), "T6 clip");

        HistoryJournalStore st;
        chk(st.open(t6_dir, err), "T6 store open");
        const std::string doc_id = history_util::doc_id_from_path(base_clip);
        const int64_t cp_id = st.register_checkpoint(doc_id, base_clip, base_clip, "save", 100);
        JournalTileInput t_good{};
        t_good.external_id = ext_a; t_good.tile_index = 0u; t_good.width = 64u; t_good.height = 64u;
        t_good.raw_len = 64u * 64u * 5u; t_good.raw_pixels.assign(t_good.raw_len, 0x44u);
        JournalTileInput t_corrupt{};
        t_corrupt.external_id = ext_a; t_corrupt.tile_index = 1u; t_corrupt.width = 64u; t_corrupt.height = 64u;
        t_corrupt.raw_len = 64u * 64u * 5u; t_corrupt.raw_pixels.assign(t_corrupt.raw_len, 0x99u);
        for (size_t i = 0; i < t_corrupt.raw_pixels.size(); ++i) t_corrupt.raw_pixels[i] = static_cast<uint8_t>(i * 7u);
        const int64_t cid = st.append_tile_commit(doc_id, cp_id, 2, false, { t_good, t_corrupt });
        chk(cid > 0, "T6 commit ok");
        st.close(true);

        // Corrupt the tile blob for tile_index = 1 in SQLite
        {
            const auto& sq = WinSqlite3Api::get();
            void* rdb = nullptr;
            const std::string db_u8 = wide_to_utf8(t6_dir + L"\\history.db");
            if (sq.open_v2(db_u8.c_str(), &rdb, WinSqlite3Api::kOpenRW, nullptr) == WinSqlite3Api::kOk && rdb) {
                sq.exec(rdb,
                    "UPDATE tile_blobs SET codec = 1, data = X'DEADBEEFCAFEBABE' "
                    "WHERE hash = (SELECT tile_hash FROM commit_tiles WHERE tile_idx = 1 LIMIT 1);",
                    nullptr, nullptr, nullptr);
                sq.close_v2(rdb);
            }
        }

        chk(st.open(t6_dir, err), "T6 reopen store");
        chk(!st.reconstruct_snapshot_to_clip(doc_id, cid, cp_id, strict_out, err, nullptr, nullptr, true, false, nullptr),
            "T6 strict mode rejects corrupt tile");
        size_t skipped = 0u;
        chk(st.reconstruct_snapshot_to_clip(doc_id, cid, cp_id, best_out, err, nullptr, nullptr, true, true, &skipped) &&
            skipped >= 1u && verify_clip_file(best_out, err, true),
            "T6 best_effort skips corrupt tile and produces verified .clip");
        st.close(true);
    }

    // T7: .ctem lock-free flush + truncated tail tolerance + next-boot ingestion + verified .clip recovery
    {
        const std::wstring t7_dir    = test_root + L"\\t7";
        const std::wstring base_clip = test_root + L"\\t7_base.clip";
        const std::wstring rec_clip  = test_root + L"\\t7_rec.clip";
        const std::string  ext_a     = "extrnlidT7T7T7T7T7T7T7T7T7T7T7T7T7T7T7T7";
        const std::string  uuid_a    = "AABBCCDDEEFF00112233445566778899";
        std::string err;
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        chk(build_synthetic_test_clip(base_clip, ext_a, { empty_tile, empty_tile, empty_tile, empty_tile }, 64u, 64u, err), "T7 clip");
        set_file_mtime_past_sec(base_clip, 180);

        TurboConfig hcfg{};
        hcfg.enabled = true;
        hcfg.feature_file_history = true;
        wcsncpy_s(hcfg.history_dir, 260, t7_dir.c_str(), _TRUNCATE);
        const std::string doc_id = history_util::doc_id_from_path(base_clip);
        int64_t cp1 = 0;

        {
            TurboStats hstats{};
            auto eng1 = std::make_unique<RunningFileHistoryEngine>();
            eng1->init(nullptr, hcfg, &hstats);
            cp1 = eng1->store().register_checkpoint(doc_id, base_clip, base_clip, "save", 100);
            chk(cp1 > 0, "T7 register checkpoint");

            eng1->set_test_hooks(
                0x12345678ULL,
                [](void* slot, int32_t) -> uint8_t* { return slot ? *reinterpret_cast<uint8_t**>(slot) : nullptr; },
                [](void*) {}
            );
            const uint32_t tw = 64u, th = 64u, raw_len = tw * th * 5u;
            std::vector<uint8_t> pix_dirty(raw_len, 0x5Au);
            alignas(16) uint8_t tes[4 * 0x48]{};
            for (int i = 0; i < 4; ++i) {
                uint8_t* te = tes + i * 0x48;
                *reinterpret_cast<uint32_t*>(te + 0x08) = raw_len;
                *reinterpret_cast<uint32_t*>(te + 0x0C) = tw;
                *reinterpret_cast<uint32_t*>(te + 0x10) = th;
                *reinterpret_cast<uint32_t*>(te + 0x14) = 0x10000000u;
            }
            *reinterpret_cast<void**>(tes + 1 * 0x48 + 0x38) = pix_dirty.data();

            alignas(16) uint8_t off_buf[0x120]{};
            alignas(16) uint8_t lvl_buf[0x80]{};
            alignas(16) uint8_t mip_buf[0x80]{};
            alignas(16) uint8_t root_buf[0x260]{};
            alignas(16) uint8_t lay_buf[0x260]{};
            BoostSharedPtr mip_sp{ lvl_buf, nullptr };
            *reinterpret_cast<uintptr_t*>(off_buf + 0x100) = reinterpret_cast<uintptr_t>(tes);
            *reinterpret_cast<uintptr_t*>(off_buf + 0x108) = reinterpret_cast<uintptr_t>(tes + 4u * 0x48u);
            *reinterpret_cast<uint32_t*>(off_buf + 0x90)   = 2u;
            *reinterpret_cast<uint32_t*>(off_buf + 0x94)   = 2u;
            *reinterpret_cast<const uint8_t**>(lvl_buf + 0x68) = off_buf;
            *reinterpret_cast<const BoostSharedPtr**>(mip_buf + 0x68) = &mip_sp;
            *reinterpret_cast<const BoostSharedPtr**>(mip_buf + 0x70) = &mip_sp + 1;
            for (int b = 0; b < 16; ++b) {
                auto hexv = [&](char c) -> uint8_t {
                    if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
                    return static_cast<uint8_t>(10 + c - 'A');
                };
                lay_buf[g_csp_structs.pwlayer_uuid_lo + b] = static_cast<uint8_t>((hexv(uuid_a[b * 2]) << 4) | hexv(uuid_a[b * 2 + 1]));
            }
            *reinterpret_cast<const uint8_t**>(lay_buf + 0xB8) = mip_buf;
            std::vector<BoostSharedPtr> root_ch{ BoostSharedPtr{ lay_buf, nullptr } };
            *reinterpret_cast<const BoostSharedPtr**>(root_buf + g_csp_structs.pwlayer_children_beg) = root_ch.data();
            *reinterpret_cast<const BoostSharedPtr**>(root_buf + g_csp_structs.pwlayer_children_end) = root_ch.data() + root_ch.size();

            eng1->index_layer_tree_from_root_for_test(root_buf);
            eng1->set_emergency_context_for_test(doc_id, cp1, 99999991u);
            eng1->on_tile_lock_write(tes + 1 * 0x48);
            eng1->emergency_crash_flush_noexcept(INVALID_HANDLE_VALUE);

            const std::wstring edir = eng1->store().emergency_sidecar_dir();
            chk(count_files_with_ext(edir, L"*.ctem") == 1u, "T7 .ctem written cleanly");

            // Append truncated/torn tail bytes onto .ctem to test partial-tail resilience
            WIN32_FIND_DATAW fd{};
            HANDLE hf = FindFirstFileW((edir + L"\\*.ctem").c_str(), &fd);
            if (hf != INVALID_HANDLE_VALUE) {
                const std::wstring ctem_p = edir + L"\\" + fd.cFileName;
                FindClose(hf);
                HANDLE af = CreateFileW(ctem_p.c_str(), FILE_APPEND_DATA, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (af != INVALID_HANDLE_VALUE) {
                    const uint8_t torn[12] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
                    DWORD wr = 0u;
                    WriteFile(af, torn, sizeof(torn), &wr, nullptr);
                    CloseHandle(af);
                }
            }
            eng1->shutdown(false);
        }

        // Next-boot init auto-ingests .ctem and enables full verified reconstruction
        {
            TurboStats hstats2{};
            auto eng2 = std::make_unique<RunningFileHistoryEngine>();
            eng2->init(nullptr, hcfg, &hstats2);
            chk(count_files_with_ext(eng2->store().emergency_sidecar_dir(), L"*.ctem") == 0u,
                "T7 .ctem consumed on next-boot startup");
            const auto items = eng2->store().find_unclean_crash_recoveries();
            chk(items.size() == 1u && items[0].doc_id == doc_id, "T7 crash recovery sees ingested .ctem");
            if (!items.empty()) {
                chk(eng2->store().reconstruct_snapshot_to_clip(
                        doc_id, items[0].latest_commit_id, items[0].latest_checkpoint_id, rec_clip, err,
                        nullptr, nullptr, true, true, nullptr) &&
                    verify_clip_file(rec_clip, err, true),
                    "T7 .ctem reconstructed .clip verified");
                std::unordered_map<std::string, std::unordered_map<uint32_t, ClipTileOverride>> acc;
                if (eng2->store().load_accumulated_commit_tiles(doc_id, items[0].latest_commit_id, items[0].latest_checkpoint_id, acc)) {
                    bool found_5a = false;
                    for (const auto& kv : acc) {
                        auto it = kv.second.find(1u);
                        if (it != kv.second.end() && !it->second.raw_pixels.empty() && it->second.raw_pixels[0] == 0x5Au) {
                            found_5a = true;
                        }
                    }
                    chk(found_5a, "T7 recovered tile #1 matches 0x5A stroke pixels");
                }
            }
            eng2->shutdown(false);
        }
    }

    // T8: Deferred atomic_guard verification + HWND_MESSAGE WndProc null-lp resilience
    {
        const std::wstring t8_dir      = test_root + L"\\t8";
        const std::wstring guard_clip  = t8_dir + L"\\doc.pre_save.clip";
        const std::wstring bad_target  = t8_dir + L"\\bad_saved.clip";
        const std::wstring good_target = t8_dir + L"\\good_saved.clip";
        const std::string  ext_a       = "extrnlidT8T8T8T8T8T8T8T8T8T8T8T8T8T8T8T8";
        std::string err;
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        history_util::ensure_directory_recursive(t8_dir);
        chk(build_synthetic_test_clip(good_target, ext_a, { empty_tile }, 64u, 64u, err) &&
            CopyFileW(good_target.c_str(), guard_clip.c_str(), FALSE) != 0, "T8 setup clip");
        {
            HANDLE bh = CreateFileW(bad_target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            chk(bh != INVALID_HANDLE_VALUE, "T8 create bad clip");
            if (bh != INVALID_HANDLE_VALUE) {
                const char junk[] = "CORRUPT_CLIP_HEADER";
                DWORD wr = 0u;
                WriteFile(bh, junk, sizeof(junk), &wr, nullptr);
                CloseHandle(bh);
            }
        }

        TurboConfig hcfg{};
        hcfg.enabled = true;
        hcfg.feature_file_history = true;
        wcsncpy_s(hcfg.history_dir, 260, t8_dir.c_str(), _TRUNCATE);
        TurboStats hstats{};
        RunningFileHistoryEngine eng;
        eng.init(nullptr, hcfg, &hstats);
        eng.verify_and_release_atomic_guard_for_test(bad_target, guard_clip);
        chk(GetFileAttributesW(guard_clip.c_str()) != INVALID_FILE_ATTRIBUTES,
            "T8 preserves .pre_save.clip when saved target is corrupt");
        eng.verify_and_release_atomic_guard_for_test(good_target, guard_clip);
        chk(GetFileAttributesW(guard_clip.c_str()) == INVALID_FILE_ATTRIBUTES,
            "T8 deletes .pre_save.clip only when verify_clip_file passes");
        eng.shutdown(false);

        // HWND_MESSAGE null CREATESTRUCTW* resilience on hardened WndProc
        wchar_t kCls[64]{};
        std::swprintf(kCls, 64, L"CspTurboT8TestMsg_%lu", GetCurrentProcessId());
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = &RunningFileHistoryEngine::msg_wnd_proc_for_test;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        HWND mh = CreateWindowExW(0, kCls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (mh) {
            RunningFileHistoryEngine::msg_wnd_proc_for_test(mh, WM_NCCREATE, 0, 0);
            DestroyWindow(mh);
        }
        UnregisterClassW(kCls, GetModuleHandleW(nullptr));
    }

    // T9: a crash dump that a debugger can open (every dump used to be 0 bytes)
    {
        const std::wstring t9_dir = test_root + L"\\t9";
        const std::wstring trace  = t9_dir + L"\\crash_trace.log";
        history_util::ensure_directory_recursive(t9_dir);
        // Three empty dumps from older versions, newer than the real one, must not push it out.
        const std::wstring old_real = t9_dir + L"\\csp_turbo_crash_1_real.dmp";
        chk(write_file_bytes(old_real, "MDMP-old") && set_file_mtime_past_sec(old_real, 600), "T9 setup real dump");
        for (int i = 0; i < 3; ++i) {
            chk(write_file_bytes(t9_dir + L"\\csp_turbo_crash_2_empty" + std::to_wstring(i) + L".dmp", ""), "T9 setup empty dump");
        }
        raise_and_dump(0xE0C0DE01u, trace.c_str());
        const auto dumps = list_files(t9_dir, L"csp_turbo_crash_" + std::to_wstring(GetCurrentProcessId()) + L"_*.dmp");
        chk(dumps.size() == 1u, "T9 one dump written");
        const std::string dmp = dumps.empty() ? std::string{} : read_text_file_u8(dumps[0]);
        chk(dmp.compare(0, 4, "MDMP") == 0, "T9 dump starts with MDMP");
        uint32_t tid = 0u, code = 0u;
        chk(read_minidump_exception(dmp, &tid, &code), "T9 dump holds an exception stream");
        chk(tid == GetCurrentThreadId() && code == 0xE0C0DE01u, "T9 exception stream names this thread and code");
        chk(GetFileAttributesW(old_real.c_str()) != INVALID_FILE_ATTRIBUTES, "T9 empty dumps do not push out a real one");
        chk(list_files(t9_dir, L"csp_turbo_crash_2_empty*.dmp").empty(), "T9 empty dumps are removed");
        chk(read_text_file_u8(trace).find("MiniDump: ok") != std::string::npos, "T9 trace names the dump result");
    }
    // T9b: a helper thread that cannot go on (loader lock held elsewhere) must not keep the crash waiting
    {
        const std::wstring t9_dir = test_root + L"\\t9b";
        const std::wstring trace  = t9_dir + L"\\crash_trace.log";
        history_util::ensure_directory_recursive(t9_dir);
        HANDLE go = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        chk(go != nullptr, "T9b event");
        DWORD crash_tid = 0u;
        const uint64_t t0 = GetTickCount64();
        std::thread([&]() {
            crash_tid = GetCurrentThreadId();
            raise_and_dump(0xE0C0DE02u, trace.c_str(), 200u, go);
        }).join();
        const uint64_t waited = GetTickCount64() - t0;
        chk(waited >= 150u && waited < 5000u, "T9b the crash waits for the given time only");
        chk(read_text_file_u8(trace).find("MiniDump: timed out") != std::string::npos, "T9b trace names the timeout");
        chk(VersionAndTraceManager::is_minidump_running_for_test(), "T9b the helper still owns its data");
        raise_and_dump(0xE0C0DE03u, trace.c_str(), 200u);
        chk(read_text_file_u8(trace).find("an earlier dump is still running") != std::string::npos,
            "T9b a second crash does not touch the running dump");
        // The crashing thread is gone by now: the late dump must still be written from valid data.
        SetEvent(go);
        for (int i = 0; i < 1000 && VersionAndTraceManager::is_minidump_running_for_test(); ++i) Sleep(10);
        chk(!VersionAndTraceManager::is_minidump_running_for_test(), "T9b the helper finishes");
        const auto dumps = list_files(t9_dir, L"csp_turbo_crash_*.dmp");
        uint32_t tid = 0u, code = 0u;
        chk(dumps.size() == 1u && read_minidump_exception(read_text_file_u8(dumps[0]), &tid, &code) &&
            tid == crash_tid && code == 0xE0C0DE02u, "T9b the late dump names the thread that crashed");
        if (go) CloseHandle(go);
    }

    // T10/T11: brush packets without a stroke. FakeCsp behaves like Clip Studio's brush tool: MouseDown begins
    // every stroke of the pool, MouseUp ends them, and a drag on an ended stroke is counted as a crash.
    {
        struct FakeCsp {
            struct Ref { void* p; void* ctl; };
            alignas(16) uint8_t strokes[4][0x160]{};
            alignas(16) uint8_t predicted_strokes[4][0x160]{};
            Ref   pool[4]{};
            Ref   predicted_pool[4]{};
            void* vec[3]{};
            void* predicted_vec[3]{};
            void* pool_ptr           = vec;           // the two globals in the exe
            void* predicted_pool_ptr = predicted_vec;
            alignas(16) uint8_t tool[0x400]{};
            alignas(16) uint8_t other_tool[0x400]{};
            alignas(16) uint8_t ctx[0x480]{};
            alignas(16) uint8_t canvas[0x300]{};
            alignas(16) uint8_t other_canvas[0x300]{};
            alignas(16) uint8_t view[0x20]{};
            alignas(16) uint8_t ev[0x100]{};
            double  prev_pt[4]{ 10.0, 10.0, 0.0, 0.0 };
            void*   prev_vec[2]{ prev_pt, prev_pt + 4 };
            int32_t shift_id     = 0x64;
            int     vector       = 0; // its address stands for a begun vector stroke
            int32_t down_answer  = 1;
            int     downs = 0, drags = 0, ups = 0, crashes = 0, cleanups = 0, captures_released = 0;
            ShiftLinePressureEngine eng;

            FakeCsp() {
                for (int i = 0; i < 4; ++i) {
                    pool[i]           = { strokes[i], nullptr };
                    predicted_pool[i] = { predicted_strokes[i], nullptr };
                }
                set_entries(1);
                put_at<void*>(canvas, 0x2D8, prev_vec);
                put_at<void*>(other_canvas, 0x2D8, prev_vec);
                put_at<int32_t>(tool, 0x268, 1); // as after any finished stroke
                put_at<int32_t>(tool, 0x278, 1);
                put_at<int32_t>(ctx, 0x3FC, 1);
                eng.set_stroke_pool(reinterpret_cast<uintptr_t>(&pool_ptr), reinterpret_cast<uintptr_t>(&predicted_pool_ptr), 1u);
                packet(20.0, 20.0, 0.5);
            }
            void set_entries(int n) noexcept {
                vec[0] = pool;                     vec[1] = pool + n;           vec[2] = pool + 4;
                predicted_vec[0] = predicted_pool; predicted_vec[1] = predicted_pool + n; predicted_vec[2] = predicted_pool + 4;
            }
            void begin(int i, bool on = true) noexcept { put_at<void*>(strokes[i], 0x18, on ? &vector : nullptr); }
            void begin_predicted(int i, bool on = true) noexcept { put_at<void*>(predicted_strokes[i], 0x18, on ? &vector : nullptr); }
            void shift(bool on) noexcept {
                put_at<void*>(ctx, 0x130, on ? static_cast<void*>(&shift_id) : nullptr);
                put_at<void*>(ctx, 0x138, on ? static_cast<void*>(&shift_id + 1) : nullptr);
            }
            void packet(double x, double y, double pressure, void* cv = nullptr) noexcept {
                put_at<void*>(ev, 0x00, ctx);
                put_at<void*>(ev, 0x10, view);
                put_at<void*>(ev, 0x20, cv ? cv : canvas);
                put_at<double>(ev, 0x80, x);
                put_at<double>(ev, 0x88, y);
                put_at<double>(ev, 0xA0, pressure);
                put_at<int32_t>(ev, 0xB8, 2); // pen
            }
            int entries() const noexcept { return static_cast<int>(static_cast<Ref*>(vec[1]) - static_cast<Ref*>(vec[0])); }
            int32_t csp_down() noexcept {
                ++downs;
                if (down_answer != 0) for (int i = 0; i < entries(); ++i) begin(i);
                return down_answer;
            }
            void csp_drag() noexcept {
                ++drags;
                for (int i = 0; i < entries(); ++i) if (!detail::read_at<void*>(strokes[i], 0x18)) ++crashes;
            }
            void csp_up() noexcept {
                ++ups;
                for (int i = 0; i < entries(); ++i) begin(i, false);
            }
            // The three detours, as in dllmain.cpp.
            int32_t down(ShiftLinePressureConfig cfg = {}) noexcept {
                if (eng.try_begin_deferred_shift_down(tool, ev, 0.0, 0.0, cfg.enabled)) return 1;
                eng.on_csp_mouse_down(ev);
                const int32_t h = csp_down();
                eng.on_csp_mouse_down_end();
                eng.note_mouse_down_result(&h);
                return h;
            }
            void drag(double screen_x, ShiftLinePressureConfig cfg = {}, void* t = nullptr) noexcept {
                if (eng.route_brush_drag(t ? t : tool, ev, screen_x, 0.0, 24.0, cfg,
                                         [&](const ShiftLineDeferredCommit&) noexcept { return csp_down(); },
                                         [&]() noexcept { ++cleanups; })) {
                    return;
                }
                csp_drag();
            }
            void up(ShiftLinePressureConfig cfg = {}, void* t = nullptr) {
                int32_t end_capture = 0;
                const auto r = eng.route_brush_up(
                    t ? t : tool, ev, &end_capture, cfg,
                    [&](const ShiftLineDeferredCommit&) noexcept { return csp_down(); },
                    [&](const ShiftLineDeferredCommit&) { csp_up(); end_capture = 1; },
                    [&]() noexcept { ++cleanups; });
                if (r == ShiftLinePressureEngine::UpRoute::Forward) { csp_up(); end_capture = 1; }
                captures_released += end_capture;
            }
            BrushStrokeCheck check(BrushPacket p) const noexcept {
                return detail::check_brush_stroke_seh(p, tool, ev, reinterpret_cast<uintptr_t>(&pool_ptr),
                                                      reinterpret_cast<uintptr_t>(&predicted_pool_ptr));
            }
        };
        const ShiftLinePressureConfig off{ false };
        using Cause = LostPressCause;

        // Runs one held-back Shift press that `lose` ends without a stroke, then a normal stroke.
        auto lost_press = [&](const char* name, Cause cause, auto&& lose) {
            auto f = std::make_unique<FakeCsp>();
            char msg[160]{};
            auto check = [&](bool cond, const char* what) {
                std::snprintf(msg, sizeof(msg), "T10 %s: %s", name, what);
                chk(cond, msg);
            };
            f->shift(true);
            check(f->down() == 1 && f->eng.has_deferred() && f->downs == 0, "Shift press is held back");
            f->drag(1.0);
            lose(*f);
            const int downs_after = f->downs;
            f->packet(60.0, 60.0, 0.6);
            for (int i = 0; i < 5; ++i) f->drag(100.0);
            check(f->drags == 0 && f->ups == 0 && f->captures_released == 0, "drags do not reach Clip Studio");
            f->up();
            check(f->drags == 0 && f->ups == 0 && f->downs == downs_after, "MouseUp does not reach Clip Studio");
            check(f->captures_released == 1 && f->cleanups >= 1, "capture is released once and our state is cleaned up");
            check(!f->eng.swallowing_until_up() && !f->eng.has_deferred(), "nothing is left over after the MouseUp");
            const auto st = f->eng.stats();
            check(st.last_lost_cause == cause && st.lost_presses[static_cast<size_t>(cause)] == 1u, "cause is recorded");
            check(st.swallowed_drags >= 5u && st.swallowed_ups == 1u, "swallowed packets are counted");
            f->shift(false);
            f->down_answer = 1;
            f->down();
            f->drag(200.0);
            f->drag(300.0);
            f->up();
            check(f->drags == 2 && f->ups == 1 && f->captures_released == 2 && f->crashes == 0, "the next stroke works");
        };
        lost_press("replay refused", Cause::ReplayFailed, [&](FakeCsp& f) { f.down_answer = 0; f.drag(100.0); });
        lost_press("other tool", Cause::OtherTool, [&](FakeCsp& f) {
            put_at<int32_t>(f.other_tool, 0x268, 1);
            f.drag(1.0, {}, f.other_tool);
        });
        lost_press("other canvas", Cause::OtherCanvas, [&](FakeCsp& f) { f.packet(30.0, 30.0, 0.5, f.other_canvas); f.drag(1.0); });
        lost_press("settings changed", Cause::SettingsChanged, [&](FakeCsp& f) { chk(f.eng.cancel_deferred(), "T10 cancel"); });
        lost_press("setting off in a drag", Cause::SettingsChanged, [&](FakeCsp& f) { f.drag(1.0, off); });
        lost_press("canvas closed", Cause::CanvasClosed, [&](FakeCsp& f) { f.eng.on_canvas_model_destroyed(f.canvas); });

        // The same endings when the MouseUp is the first packet to notice.
        auto lost_at_up = [&](const char* name, Cause cause, auto&& last_up) {
            auto f = std::make_unique<FakeCsp>();
            f->shift(true);
            f->down();
            last_up(*f);
            char msg[160]{};
            std::snprintf(msg, sizeof(msg), "T10 %s at MouseUp: swallowed, capture released, nothing left over", name);
            chk(f->ups == 0 && f->crashes == 0 && f->captures_released == 1 && f->cleanups == 1 &&
                !f->eng.swallowing_until_up() && !f->eng.has_deferred() && f->eng.stats().last_lost_cause == cause, msg);
        };
        lost_at_up("replay refused", Cause::ReplayFailed, [&](FakeCsp& f) { f.down_answer = 0; f.up(); });
        lost_at_up("other tool", Cause::OtherTool, [&](FakeCsp& f) { f.up({}, f.other_tool); });
        lost_at_up("other canvas", Cause::OtherCanvas, [&](FakeCsp& f) { f.packet(1.0, 1.0, 0.0, f.other_canvas); f.up(); });
        lost_at_up("setting off", Cause::SettingsChanged, [&](FakeCsp& f) { f.up(off); });

        {
            auto f = std::make_unique<FakeCsp>();
            chk(!f->eng.cancel_deferred() && !f->eng.swallowing_until_up(), "T10 cancel with nothing held back changes nothing");
            f->down();
            f->eng.cancel_deferred();
            f->drag(50.0);
            f->up();
            chk(f->drags == 1 && f->ups == 1 && f->cleanups == 0, "T10 a settings change does not touch a normal stroke");

            f->shift(true);
            f->down();
            f->eng.cancel_deferred();
            f->shift(false);
            f->down(); // the MouseUp never came
            f->drag(60.0);
            f->up();
            chk(f->drags == 2 && f->ups == 2 && f->crashes == 0, "T10 a fresh MouseDown ends the swallowing");
        }
        {
            auto f = std::make_unique<FakeCsp>();
            f->shift(true);
            f->down();
            f->drag(1.0);
            f->up();
            chk(f->downs == 1 && f->ups == 1 && f->drags == 0 && f->captures_released == 1 && f->cleanups == 0,
                "T10 a normal Shift line passes through");
            f->down();
            f->drag(100.0);
            f->drag(120.0);
            f->up();
            chk(f->downs == 2 && f->drags == 2 && f->ups == 2 && f->crashes == 0 && f->cleanups == 0,
                "T10 a Shift press that turns into a drag passes through");
        }
        {
            // After a hot reload the new DLL knows nothing of the held-back press: only the stroke check is left.
            auto f = std::make_unique<FakeCsp>();
            static std::string s_log;
            s_log.clear();
            f->eng.set_guard_log_fn(+[](const char* line) noexcept { s_log += line; s_log += '\n'; });
            for (int i = 0; i < 4; ++i) f->drag(100.0);
            f->up();
            const auto st = f->eng.stats();
            chk(f->drags == 0 && f->ups == 0 && f->captures_released == 1 && st.guard_drags == 4u && st.guard_ups == 1u,
                "T10 packets of a press from before a hot reload are stopped");
            chk(std::count(s_log.begin(), s_log.end(), '\n') == 1 && s_log.find("guard_drag cause=none") != std::string::npos &&
                s_log.find("begun=0/1") != std::string::npos, "T10 one log line names the site and the pool");
            char line[512]{};
            f->eng.format_guard_line(line, sizeof(line), "crash");
            chk(std::strstr(line, "last(up ") != nullptr && std::strstr(line, "n(drag=4 up=1") != nullptr &&
                std::strstr(line, "check=on") != nullptr, "T10 the crash line holds the last packet and the counters");
            f->down();
            f->drag(1.0);
            f->up();
            chk(f->drags == 1 && f->ups == 1 && f->crashes == 0, "T10 the stroke after it works");
            put_at<int32_t>(f->tool, 0x268, 4); // shaping a finished stroke
            f->drag(1.0);
            f->up();
            chk(f->drags == 2 && f->ups == 2, "T10 hold-to-shape passes through");
        }

        // T11: the check itself
        {
            auto f = std::make_unique<FakeCsp>();
            auto drag = [&]() { return f->check(BrushPacket::Drag); };
            auto up   = [&]() { return f->check(BrushPacket::Up); };
            auto put_tool = [&](size_t off_, int32_t v) { put_at<int32_t>(f->tool, off_, v); };
            auto put_ev   = [&](size_t off_, int32_t v) { put_at<int32_t>(f->ev, off_, v); };
            auto put_ctx  = [&](size_t off_, int32_t v) { put_at<int32_t>(f->ctx, off_, v); };

            chk(drag().missing && up().missing && drag().known, "T11 ended stroke is missing");
            f->begin(0);
            chk(!drag().missing && !up().missing && drag().begun == 1u, "T11 begun stroke is not missing");

            f->set_entries(3);
            chk(drag().missing && drag().begun == 1u && drag().entries == 3u, "T11 one null of three stops a drag");
            chk(!up().missing, "T11 MouseUp still finishes the stroke that was begun");
            f->begin(1); f->begin(2);
            chk(!drag().missing && !up().missing, "T11 three begun strokes pass");

            // Points from the input filter (tool+70h)
            put_at<void*>(f->tool, 0x70, f->view);
            f->begin(2, false);
            chk(!drag().missing && !up().missing, "T11 with a filter one begun stroke is enough");
            f->begin(0, false); f->begin(1, false);
            chk(drag().missing && up().missing, "T11 with a filter nothing begun is missing");
            put_ev(0xC0, 1); put_tool(0x198, 1);
            chk(!drag().missing, "T11 predicted drags with a filter never touch a stroke");
            put_at<void*>(f->tool, 0x70, nullptr);

            // Predicted drags use the second pool
            f->set_entries(1);
            chk(drag().missing && drag().predicted, "T11 predicted drag on an ended stroke is missing");
            f->begin_predicted(0);
            chk(!drag().missing, "T11 predicted drag on a begun stroke passes");
            f->begin_predicted(0, false);
            put_ctx(0x3CC, 2);
            chk(!drag().missing, "T11 predicted drags that draw nothing pass");
            put_ctx(0x3CC, 0);
            put_tool(0x198, 0);
            chk(!drag().missing, "T11 a tool without prediction returns by itself");
            put_tool(0x198, 1);
            f->predicted_pool[0].p = nullptr;
            chk(!drag().missing, "T11 an absent predicted stroke is skipped by Clip Studio");
            f->predicted_pool[0].p = f->predicted_strokes[0];
            {
                // Losing a predicted packet must not end the real stroke.
                f->begin(0);
                f->drag(1.0);
                chk(f->drags == 0 && f->cleanups == 0, "T11 a stopped predicted drag leaves the real stroke alone");
                f->begin(0, false);
            }
            put_ev(0xC0, 0); put_tool(0x198, 0);

            for (int mode = 0; mode <= 6; ++mode) {
                put_tool(0x268, mode);
                const bool shaping = mode >= 2 && mode <= 5;
                char msg[96]{};
                std::snprintf(msg, sizeof(msg), "T11 hold-to-shape mode %d", mode);
                chk(drag().missing == !shaping && up().missing == !shaping, msg);
            }
            // MouseDrag refreshes the tool's copy from the tool context first, MouseUp does not.
            put_tool(0x268, 4);
            put_ctx(0x3FC, 0);
            chk(drag().missing && !up().missing, "T11 drag follows the tool context, MouseUp the tool");
            put_ctx(0x3FC, 1); put_tool(0x278, 0);
            chk(!drag().missing && up().missing, "T11 the same the other way round");
            put_tool(0x278, 1); put_tool(0x268, 1);

            // Unknown is never missing
            f->set_entries(0);
            chk(!drag().missing && !drag().known && !up().missing, "T11 empty pool is unknown");
            f->set_entries(1);
            f->pool_ptr = nullptr;
            chk(!drag().missing && !up().missing, "T11 no pool yet is unknown");
            f->pool_ptr = reinterpret_cast<void*>(0x10);
            chk(!drag().missing && !up().missing, "T11 unreadable pool is unknown");
            f->pool_ptr = f->vec;
            f->pool[0].p = reinterpret_cast<void*>(0x10);
            chk(!drag().missing && !up().missing, "T11 unreadable stroke is unknown");
            f->pool[0].p = nullptr;
            chk(drag().missing, "T11 an absent stroke object crashes a drag too");
            f->pool[0].p = f->strokes[0];
            chk(!detail::check_brush_stroke_seh(BrushPacket::Drag, f->tool, f->ev, 0u, 0u).missing, "T11 check off");
            chk(!detail::check_brush_stroke_seh(BrushPacket::Drag, nullptr, f->ev, 1u, 1u).missing, "T11 no tool");
            put_at<void*>(f->ev, 0x10, nullptr);
            chk(!drag().missing && !up().missing, "T11 no canvas view: Clip Studio returns by itself");
            f->packet(1.0, 1.0, 0.5);
            put_at<void*>(f->ev, 0x20, nullptr);
            chk(drag().missing && !up().missing, "T11 no canvas model: only MouseUp returns by itself");

            std::vector<uint8_t> other_exe(4096, 0u);
            chk(!detail::brush_stroke_sites_match_seh(nullptr) && !detail::brush_stroke_sites_match_seh(other_exe.data()),
                "T11 another Clip Studio build turns the check off");
            int finished = 0;
            static int* s_finished = nullptr;
            s_finished = &finished;
            auto orig = +[](void*, void*) { ++*s_finished; };
            f->eng.detour_csp_finish_points(orig, nullptr, nullptr);
            chk(finished == 0, "T11 FinishPoints without a stroke returns");
            f->eng.detour_csp_finish_points(orig, f->strokes[0], nullptr);
            chk(finished == 1, "T11 FinishPoints with a stroke runs");
        }
    }

    // C1-C6: Isolated child-process real crashes (CREATE_NO_WINDOW, zero dialogs)
    struct ChildSpec {
        const wchar_t* name;
        const char*    must_contain;
    };
    const ChildSpec specs[] = {
        { L"C1", "0xC0000005" },
        { L"C2", "0xC0000005" },
        { L"C3", "0xC00000FD" },
        { L"C4", "[emergency_sidecar] flushed 1 tile(s)" },
        { L"C5", "0xC0000005" },
        { L"C6", "0xC0000374" },
        { L"C8", "MiniDump: ok" },
    };
    for (const auto& sp : specs) {
        const std::wstring cdir = test_root + L"\\child_" + sp.name;
        DWORD ec = 0u;
        const bool died_non_zero = spawn_and_wait_crash_child(self_exe, sp.name, cdir, ec);
        char label[128]{};
        std::snprintf(label, sizeof(label), "%ls crashed cleanly without hang/zero-exit (exit=0x%08lX)", sp.name, ec);
        chk(died_non_zero, label);

        const std::string trace = read_text_file_u8(cdir + L"\\crash_trace.log");
        std::snprintf(label, sizeof(label), "%ls crash_trace.log contains '%s'", sp.name, sp.must_contain);
        chk(trace.find(sp.must_contain) != std::string::npos, label);

        if (std::wcscmp(sp.name, L"C8") == 0) {
            const auto dumps = list_files(cdir, L"csp_turbo_crash_*.dmp");
            uint32_t tid = 0u, code = 0u;
            chk(dumps.size() == 1u && read_minidump_exception(read_text_file_u8(dumps[0]), &tid, &code) && code == 0xC0000005u,
                "C8 real crash left a dump with its exception");
        }
        if (std::wcscmp(sp.name, L"C1") == 0) {
            HistoryJournalStore st_c1;
            std::string cerr;
            chk(st_c1.open(cdir + L"\\hist_c1", cerr), "C1 reopen child history.db");
            bool found_unclean = false;
            for (const auto& s : st_c1.list_sessions(8)) {
                if (!s.is_current && s.clean_exit == 0) found_unclean = true;
            }
            chk(found_unclean, "C1 real crash kept clean_exit == 0 in SQLite");
            st_c1.close(true);
        }
        if (std::wcscmp(sp.name, L"C4") == 0) {
            const std::wstring hist_c4 = cdir + L"\\hist_c4";
            chk(count_files_with_ext(hist_c4 + L"\\emergency_sidecars", L"*.ctem") >= 1u,
                "C4 real AV flushed .ctem emergency sidecar");
            TurboConfig hcfg{};
            hcfg.enabled = true;
            hcfg.feature_file_history = true;
            wcsncpy_s(hcfg.history_dir, 260, hist_c4.c_str(), _TRUNCATE);
            TurboStats hstats{};
            RunningFileHistoryEngine eng_rec;
            eng_rec.init(nullptr, hcfg, &hstats);
            const auto items = eng_rec.store().find_unclean_crash_recoveries();
            chk(!items.empty(), "C4 next-boot startup ingested .ctem into crash recovery list");
            if (!items.empty()) {
                const std::wstring rec_c4 = cdir + L"\\c4_recovered.clip";
                std::string cerr;
                chk(eng_rec.store().reconstruct_snapshot_to_clip(
                        items[0].doc_id, items[0].latest_commit_id, items[0].latest_checkpoint_id,
                        rec_c4, cerr, nullptr, nullptr, true, true, nullptr) &&
                    verify_clip_file(rec_c4, cerr, true),
                    "C4 reconstructed verified .clip from real crash .ctem");
            }
            eng_rec.shutdown(false);
        }
    }

    // C7: Real __fastfail (0xC0000409) dead-man's-switch boot guard auto-disable & new-build recovery
    {
        const std::wstring cdir = test_root + L"\\child_C7";
        const std::wstring gpath = cdir + L"\\boot_guard.flag";
        const std::wstring tpath = cdir + L"\\crash_trace.log";
        const std::wstring vpath = cdir + L"\\version_trace.log";
        const std::wstring ppath = cdir + L"\\pending_update.json";
        DWORD ec = 0u;
        const bool died_non_zero = spawn_and_wait_crash_child(self_exe, L"C7", cdir, ec);
        char label[128]{};
        std::snprintf(label, sizeof(label), "C7 __fastfail exited with 0xC0000409 (exit=0x%08lX)", ec);
        chk(died_non_zero && ec == 0xC0000409u, label);
        chk(GetFileAttributesW(gpath.c_str()) != INVALID_FILE_ATTRIBUTES,
            "C7 boot_guard.flag survives kernel __fastfail with zero exception handlers");

        VersionAndTraceManager::set_crash_trace_path_override(tpath.c_str(), gpath.c_str(), vpath.c_str(), ppath.c_str());
        FatalCrashLatch::reset_for_tests();

        // Same crashing build stays safely disabled across repeated launches
        VersionAndTraceManager::set_core_build_id_for_test(true, 0x6B25BF44u, 0x006A1000u);
        chk(!VersionAndTraceManager::begin_session("1.0.7_test", 0u, nullptr, false, false, nullptr),
            "C7 1st post-fastfail launch of same build auto-disables hooks");
        chk(!VersionAndTraceManager::begin_session("1.0.7_test", 0u, nullptr, false, false, nullptr),
            "C7 2nd post-fastfail launch of same build stays safely disabled");

        // Updated build clears guard and re-arms cleanly
        VersionAndTraceManager::set_core_build_id_for_test(true, 0x6B25C999u, 0x006A2000u);
        chk(VersionAndTraceManager::begin_session("1.0.7_fixed", 0u, nullptr, false, false, nullptr),
            "C7 updated build auto-clears boot guard and re-enables hooks");
        chk(VersionAndTraceManager::is_boot_guard_armed_for_test() &&
            GetFileAttributesW(gpath.c_str()) != INVALID_FILE_ATTRIBUTES,
            "C7 updated build re-arms boot_guard.flag");

        // Healthy uptime disarm (<15s stays armed, >=15s clears)
        const uint64_t t0 = 500000ULL;
        VersionAndTraceManager::set_init_tick_for_test(t0);
        chk(!VersionAndTraceManager::tick_boot_guard_healthy(t0 + 5000ULL) &&
            GetFileAttributesW(gpath.c_str()) != INVALID_FILE_ATTRIBUTES,
            "C7 tick_boot_guard_healthy keeps flag before 15s");
        chk(VersionAndTraceManager::tick_boot_guard_healthy(t0 + 15000ULL) &&
            GetFileAttributesW(gpath.c_str()) == INVALID_FILE_ATTRIBUTES,
            "C7 tick_boot_guard_healthy clears flag at 15s healthy uptime");

        // Clean exit disarm
        chk(VersionAndTraceManager::begin_session("1.0.7_fixed", 0u, nullptr, false, false, nullptr) &&
            GetFileAttributesW(gpath.c_str()) != INVALID_FILE_ATTRIBUTES,
            "C7 re-arm before clean exit check");
        VersionAndTraceManager::on_clean_exit();
        chk(GetFileAttributesW(gpath.c_str()) == INVALID_FILE_ATTRIBUTES &&
            !VersionAndTraceManager::is_boot_guard_armed_for_test(),
            "C7 on_clean_exit clears boot_guard.flag");

        VersionAndTraceManager::set_core_build_id_for_test(false);
        VersionAndTraceManager::set_crash_trace_path_override(nullptr, nullptr, nullptr);
    }

    del_tree_recursive(test_root);
    if (fails == 0) {
        std::printf("  [PASS] Crash Hardening & Guaranteed Recovery Suite (T1-T11 + C1-C8 ALL 19 OK)\n");
    } else {
        std::printf("  [FAIL] Crash Hardening Suite: %d failure(s)\n", fails);
    }
    return fails;
}

} // namespace crash_hardening_tests
