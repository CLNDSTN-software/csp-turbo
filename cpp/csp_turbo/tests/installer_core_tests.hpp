#pragma once
// Headless unit tests for installer/installer_core.hpp (CSP-Turbo-Setup.exe core logic).
// Covers: --keep-disabled CLI round-trip + elevated arg formatting, writable PlugIn\PAINT
// data-dir resolution, surgical user-data cleanup (third-party plugin files untouched,
// junction targets untouched), running-exe relocation, and non-throwing cleanup on
// missing/locked paths. Everything runs inside a fresh sandbox under the user's temp folder.

#include "installer_core.hpp"

#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>

#include <sstream>
#include <string>
#include <vector>

namespace installer_core_tests {

using namespace csp_installer;

struct Ctx {
    std::ostringstream log;
    int fails = 0;
    int passes = 0;
    void check(bool cond, const char* label) {
        if (cond) { ++passes; log << "[PASS] " << label << "\n"; }
        else      { ++fails;  log << "[FAIL] " << label << "\n"; }
    }
    void skip(const char* label, const char* why) { log << "[SKIP] " << label << " (" << why << ")\n"; }
};

inline void write_text(const std::wstring& path, const char* text) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream ofs(fs::path(path), std::ios::binary | std::ios::trunc);
    ofs << text;
}

inline std::wstring make_sandbox(const wchar_t* tag) {
    wchar_t temp_root[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp_root);
    wchar_t sub[128];
    swprintf_s(sub, L"csp_turbo_installer_core_tests_%ls_%lu_%llu", tag,
               static_cast<unsigned long>(GetCurrentProcessId()),
               static_cast<unsigned long long>(GetTickCount64()));
    std::wstring dir = join_path(temp_root, sub);
    std::error_code ec;
    fs::create_directories(fs::path(dir), ec);
    return dir;
}

inline void destroy_sandbox(const std::wstring& dir) {
    std::error_code ec;
    fs::remove_all(fs::path(dir), ec);
}

inline std::vector<std::wstring> split_command_line(const std::wstring& params) {
    std::wstring full = L"CSP-Turbo-Setup.exe " + params;
    std::vector<std::wstring> out;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(full.c_str(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) out.emplace_back(argv[i]);
        LocalFree(argv);
    }
    return out;
}

// NTFS junction (mount point) creation without admin rights, for the no-follow test.
inline bool create_junction(const std::wstring& link_dir, const std::wstring& target_dir) {
    std::error_code ec;
    fs::create_directories(fs::path(link_dir), ec);
    HANDLE h = CreateFileW(link_dir.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    std::wstring sub = L"\\??\\" + trim_trailing_slashes(target_dir);
    const size_t path_bytes = (sub.size() + 1 + 1) * sizeof(wchar_t); // substitute\0 + print\0
    std::vector<uint8_t> buf(8 + 8 + path_bytes, 0);
    auto put16 = [&](size_t off, size_t v) { uint16_t x = static_cast<uint16_t>(v); std::memcpy(buf.data() + off, &x, 2); };
    uint32_t tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buf.data(), &tag, 4);
    put16(4, 8 + path_bytes);                       // ReparseDataLength
    put16(8, 0);                                    // SubstituteNameOffset
    put16(10, sub.size() * sizeof(wchar_t));        // SubstituteNameLength
    put16(12, (sub.size() + 1) * sizeof(wchar_t));  // PrintNameOffset
    put16(14, 0);                                   // PrintNameLength
    std::memcpy(buf.data() + 16, sub.c_str(), sub.size() * sizeof(wchar_t));
    DWORD ret = 0;
    BOOL ok = DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()),
                              nullptr, 0, &ret, nullptr);
    CloseHandle(h);
    return ok != FALSE;
}

inline bool set_dir_sddl(const std::wstring& dir, const wchar_t* sddl, bool protect) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) return false;
    BOOL present = FALSE, defaulted = FALSE;
    PACL dacl = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted);
    SECURITY_INFORMATION si = DACL_SECURITY_INFORMATION |
        (protect ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
    DWORD rc = SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.c_str()), SE_FILE_OBJECT, si, nullptr, nullptr, dacl, nullptr);
    LocalFree(sd);
    return rc == ERROR_SUCCESS;
}

// Lays out a fake CSP install whose PlugIn\PAINT holds CSP-Turbo data next to third-party files.
struct FakeInstall {
    std::wstring root, csp, plugin, udata;
    std::vector<std::wstring> owned_files, owned_dirs, foreign_files;

    explicit FakeInstall(const std::wstring& sandbox) {
        root = sandbox;
        csp = join_path(sandbox, L"CLIP STUDIO PAINT");
        plugin = join_path(csp, L"PlugIn\\PAINT");
        udata = join_path(sandbox, L"LocalAppData\\CSP-Turbo");
        write_text(join_path(csp, L"CLIPStudioPaint.exe"), "SYNTHETIC");
        write_text(join_path(plugin, L"CSP-Turbo.dll"), "FAKE_TURBO_DLL");

        for (const wchar_t* f : { L"csp_turbo.ini", L"csp_turbo_tool_rules.ini", L"csp_turbo_temp_loop.ini",
                                  L"DISABLED", L"csp_turbo_shim.log", L"csp_turbo_write.tmp" }) {
            owned_files.push_back(join_path(plugin, f));
        }
        owned_files.push_back(join_path(plugin, L"history\\0001\\frame.bin"));
        owned_files.push_back(join_path(plugin, L"actions\\expanded_actions.ini"));
        owned_files.push_back(join_path(plugin, L"logs\\csp_turbo_stats.log"));
        owned_files.push_back(join_path(plugin, L"logs\\autobench\\result.txt"));
        owned_files.push_back(join_path(plugin, L"profiles\\csp_0123abcd.map"));
        for (const auto& f : owned_files) write_text(f, "turbo");
        SetFileAttributesW(join_path(plugin, L"csp_turbo.ini").c_str(), FILE_ATTRIBUTE_READONLY);
        owned_dirs = { join_path(plugin, L"history"), join_path(plugin, L"actions"), join_path(plugin, L"logs") };

        for (const wchar_t* f : { L"OtherVendorFilter.cpm", L"other_plugin.ini", L"settings.log",
                                  L"ThirdParty\\data.bin", L"profiles\\vendor_profile.dat",
                                  L"csp_turbo_notes.txt", L"README.txt" }) {
            foreign_files.push_back(join_path(plugin, f));
        }
        for (const auto& f : foreign_files) write_text(f, "foreign");

        write_text(join_path(udata, L"csp_turbo.ini"), "[csp_turbo]\n");
        write_text(join_path(udata, L"CSP-Turbo-Setup.exe"), "cached setup");
        write_text(join_path(udata, L"history\\a\\b.bin"), "h");
        write_text(join_path(udata, L"install_target.txt"), "x");
    }

    bool owned_all_gone() const {
        for (const auto& f : owned_files) if (path_exists(f)) return false;
        for (const auto& d : owned_dirs) if (path_exists(d)) return false;
        return true;
    }
    bool foreign_all_intact() const {
        for (const auto& f : foreign_files) if (!path_exists(f)) return false;
        return is_directory(plugin) && path_exists(join_path(csp, L"CLIPStudioPaint.exe"));
    }
};

inline void test_cli_roundtrip(Ctx& t) {
    InstallOptions opt;
    opt.target_dir = L"D:\\Apps\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\";
    opt.clear_disabled = false;
    opt.remove_user_data = true;
    const std::wstring udir = L"C:\\Users\\user\\AppData\\Local\\CSP-Turbo";
    const std::wstring res = L"C:\\Temp Dir\\res.txt";

    std::wstring keep = build_elevated_params(false, opt, udir, res);
    t.check(keep.find(L" --keep-disabled") != std::wstring::npos, "Elevated args carry --keep-disabled when the DISABLED box is unticked");
    t.check(keep.find(L"--clear-disabled") == std::wstring::npos, "Elevated args omit --clear-disabled when the DISABLED box is unticked");
    CliArgs c = parse_cli_args(split_command_line(keep));
    t.check(!c.clear_disabled, "--keep-disabled round-trips to clear_disabled=false in the elevated child");
    t.check(c.remove_data && c.elevated_op == L"uninstall", "--remove-data and --elevated-op uninstall round-trip");
    t.check(trim_trailing_slashes(c.target_dir) == trim_trailing_slashes(opt.target_dir),
            "Target path with spaces and trailing backslash round-trips");
    t.check(c.user_data_dir == udir && c.result_file == res, "User-data dir and result file round-trip");

    opt.clear_disabled = true;
    opt.remove_user_data = false;
    std::wstring clear = build_elevated_params(true, opt, udir, res);
    CliArgs c2 = parse_cli_args(split_command_line(clear));
    t.check(clear.find(L" --clear-disabled") != std::wstring::npos && c2.clear_disabled && !c2.remove_data &&
            c2.elevated_op == L"install", "--clear-disabled round-trips to clear_disabled=true");

    CliArgs d = parse_cli_args({});
    t.check(d.clear_disabled && !d.remove_data, "Defaults: clear DISABLED on, remove data off");
    CliArgs e = parse_command_line(L"\"C:\\x\\CSP-Turbo-Setup.exe\" --uninstall --silent --keep-disabled --target \"E:\\CSP\"");
    t.check(e.uninstall && e.silent && !e.clear_disabled && e.target_dir == L"E:\\CSP",
            "parse_command_line skips argv[0] and parses a quiet-uninstall line");
}

inline void test_owned_name_rules(Ctx& t) {
    t.check(is_turbo_owned_plugin_file(L"csp_turbo.ini") && is_turbo_owned_plugin_file(L"CSP_TURBO_init.LOG") &&
            is_turbo_owned_plugin_file(L"csp_turbo_x.tmp") && is_turbo_owned_plugin_file(L"DISABLED"),
            "CSP-Turbo file names are recognised (ini/log/tmp/DISABLED)");
    t.check(!is_turbo_owned_plugin_file(L"other.ini") && !is_turbo_owned_plugin_file(L"csp_turbo_notes.txt") &&
            !is_turbo_owned_plugin_file(L"CSP-Turbo.dll") && !is_turbo_owned_plugin_file(L"csp.ini") &&
            !is_turbo_owned_plugin_file(L"OtherVendorFilter.cpm"),
            "Foreign/plugin binaries are never treated as CSP-Turbo data");
    t.check(is_turbo_symbol_map_name(L"csp_0123abcd.map") && !is_turbo_symbol_map_name(L"csp_0123abcz.map") &&
            !is_turbo_symbol_map_name(L"vendor.map"), "Symbol-map file name rule is exact");
}

inline void test_safe_dir_guard(Ctx& t, const std::wstring& sandbox) {
    const std::wstring plugin = join_path(sandbox, L"CSP\\PlugIn\\PAINT");
    t.check(!is_safe_user_data_dir(L"C:\\") && !is_safe_user_data_dir(L"C:") && !is_safe_user_data_dir(L"C:\\Users"),
            "Guard refuses drive roots and top-level folders");
    t.check(!is_safe_user_data_dir(plugin) && !is_safe_user_data_dir(plugin + L"\\", plugin),
            "Guard refuses a PlugIn\\PAINT folder");
    t.check(!is_safe_user_data_dir(join_path(sandbox, L"CSP"), plugin), "Guard refuses a folder that contains PlugIn\\PAINT");
    t.check(!is_safe_user_data_dir(L"relative\\dir"), "Guard refuses relative paths");
    t.check(is_safe_user_data_dir(join_path(sandbox, L"LocalAppData\\CSP-Turbo"), plugin), "Guard accepts the per-user data folder");
}

inline void test_data_dir_resolution(Ctx& t) {
    std::wstring sb = make_sandbox(L"resolve");
    FakeInstall fi(sb);

    t.check(to_lower_ascii(resolve_turbo_data_dir(fi.plugin, fi.udata)) == to_lower_ascii(fi.plugin),
            "Writable PlugIn\\PAINT resolves as CSP-Turbo's data dir (matches turbo_paths.hpp)");
    t.check(resolve_turbo_data_dir(join_path(sb, L"missing\\PlugIn\\PAINT"), fi.udata) == fi.udata,
            "Missing PlugIn\\PAINT falls back to the per-user data dir");

    // Probe leaves nothing behind in the plugin folder.
    size_t cst = 0;
    std::error_code ec;
    for (fs::directory_iterator it(fs::path(fi.plugin), ec), end; !ec && it != end; it.increment(ec)) {
        std::wstring n = to_lower_ascii(it->path().filename().wstring());
        if (n.rfind(L"cst", 0) == 0) ++cst;
    }
    t.check(cst == 0, "Writability probe leaves no file in PlugIn\\PAINT");

    // Read-only plugin folder (deny create-file for Everyone) -> per-user dir, like CSP on Program Files.
    std::wstring ro = join_path(sb, L"ROCSP\\PlugIn\\PAINT");
    fs::create_directories(fs::path(ro), ec);
    if (set_dir_sddl(ro, L"D:P(D;;0x6;;;WD)(A;OICI;FA;;;WD)", true)) {
        t.check(resolve_turbo_data_dir(ro, fi.udata) == fi.udata, "Unwritable PlugIn\\PAINT falls back to the per-user data dir");
        set_dir_sddl(ro, L"D:", false);
    } else {
        t.skip("Unwritable PlugIn\\PAINT fallback", "could not set test DACL");
    }

    // inspect_csp_target: DISABLED in either location is reported.
    CspInstallInfo info = inspect_csp_target(fi.csp, fi.udata, true);
    t.check(to_lower_ascii(info.data_dir) == to_lower_ascii(fi.plugin), "inspect_csp_target reports the resolved data dir");
    t.check(info.disabled_flag_plugin, "DISABLED in PlugIn\\PAINT (= data dir) is detected");
    DeleteFileW(join_path(fi.plugin, L"DISABLED").c_str());
    write_text(join_path(fi.udata, L"DISABLED"), "1");
    CspInstallInfo info2 = inspect_csp_target(fi.csp, fi.udata, true);
    t.check(!info2.disabled_flag_plugin && info2.disabled_flag_local, "DISABLED in the per-user folder is still detected");

    destroy_sandbox(sb);
}

inline void test_surgical_plugin_cleanup(Ctx& t) {
    std::wstring sb = make_sandbox(L"surgical");
    FakeInstall fi(sb);

    // A junction inside history\ pointing at an outside folder must be unlinked, never followed.
    std::wstring outside = join_path(sb, L"OutsideTarget");
    write_text(join_path(outside, L"precious.txt"), "keep me");
    bool have_junction = create_junction(join_path(fi.plugin, L"history\\link_out"), outside);

    CleanupReport rep = remove_turbo_data_from_plugin_dir(fi.plugin);
    t.check(rep.failed == 0 && rep.removed > 0, "Surgical PlugIn\\PAINT cleanup reports no failures");
    t.check(fi.owned_all_gone(), "CSP-Turbo files/dirs removed from PlugIn\\PAINT (ini, DISABLED, logs, history, actions, maps)");
    t.check(fi.foreign_all_intact(), "Third-party plugin files, PlugIn\\PAINT itself and CSP files are untouched");
    t.check(path_exists(join_path(fi.plugin, L"CSP-Turbo.dll")), "Surgical data cleanup does not touch the plugin DLL itself");
    t.check(is_directory(join_path(fi.plugin, L"profiles")), "profiles\\ kept because it holds a foreign file");
    if (have_junction) {
        t.check(path_exists(join_path(outside, L"precious.txt")), "Junction target outside PlugIn\\PAINT is never followed or deleted");
    } else {
        t.skip("Junction no-follow", "could not create junction");
    }
    destroy_sandbox(sb);
}

inline void test_uninstall_end_to_end(Ctx& t) {
    {
        std::wstring sb = make_sandbox(L"uninst");
        FakeInstall fi(sb);
        InstallOptions opt;
        opt.target_dir = fi.csp;
        opt.user_data_dir = fi.udata;
        opt.remove_user_data = true;
        opt.register_uninstaller = false;
        opt.is_test_sandbox = true;
        OperationResult r = uninstall_payload(opt);
        t.check(r.ok, "uninstall_payload(remove_user_data) succeeds on a writable install");
        t.check(!path_exists(join_path(fi.plugin, L"CSP-Turbo.dll")), "Uninstall removed CSP-Turbo.dll");
        t.check(fi.owned_all_gone() && fi.foreign_all_intact(), "Uninstall removed CSP-Turbo data in PlugIn\\PAINT only");
        t.check(!path_exists(fi.udata), "Uninstall also removed the per-user data folder");
        destroy_sandbox(sb);
    }
    {
        std::wstring sb = make_sandbox(L"keep");
        FakeInstall fi(sb);
        InstallOptions opt;
        opt.target_dir = fi.csp;
        opt.user_data_dir = fi.udata;
        opt.remove_user_data = false;
        opt.register_uninstaller = false;
        opt.is_test_sandbox = true;
        OperationResult r = uninstall_payload(opt);
        t.check(r.ok && path_exists(join_path(fi.plugin, L"csp_turbo.ini")) && path_exists(join_path(fi.udata, L"csp_turbo.ini")),
                "Uninstall without remove_user_data keeps settings in both locations");
        destroy_sandbox(sb);
    }
    {
        std::wstring sb = make_sandbox(L"child");
        FakeInstall fi(sb);
        InstallOptions opt;
        opt.target_dir = fi.csp;
        opt.user_data_dir = fi.udata;
        opt.remove_user_data = true;
        opt.register_uninstaller = false;
        opt.is_test_sandbox = true;
        opt.elevated_child_only = true;
        OperationResult r = uninstall_payload(opt);
        t.check(r.ok && fi.owned_all_gone() && fi.foreign_all_intact(), "Elevated child cleans CSP-Turbo data in PlugIn\\PAINT");
        t.check(path_exists(join_path(fi.udata, L"csp_turbo.ini")), "Elevated child leaves the per-user folder to the un-elevated parent");
        destroy_sandbox(sb);
    }
}

inline void test_nonthrowing_cleanup(Ctx& t) {
    std::wstring sb = make_sandbox(L"locked");
    bool threw = false;
    try {
        CleanupReport miss = remove_user_data_folder(join_path(sb, L"does\\not\\exist"), L"");
        t.check(miss.failed == 0 && miss.removed == 0, "Missing user-data folder is a clean no-op");
        CleanupReport miss2 = remove_turbo_data_from_plugin_dir(join_path(sb, L"nope\\PlugIn\\PAINT"));
        t.check(miss2.failed == 0, "Missing PlugIn\\PAINT is a clean no-op");

        std::wstring udir = join_path(sb, L"LocalAppData\\CSP-Turbo");
        std::wstring locked = join_path(udir, L"logs\\locked.log");
        write_text(locked, "busy");
        write_text(join_path(udir, L"history\\x.bin"), "x");
        write_text(join_path(udir, L"csp_turbo.ini"), "x");
        HANDLE h = CreateFileW(locked.c_str(), GENERIC_READ, 0 /* no sharing */, nullptr, OPEN_EXISTING, 0, nullptr);
        CleanupReport rep = remove_user_data_folder(udir, L"");
        t.check(h != INVALID_HANDLE_VALUE && rep.failed >= 1 && !rep.first_failure.empty(),
                "Locked file is reported as a failure, not silently ignored");
        t.check(!path_exists(join_path(udir, L"csp_turbo.ini")) && !path_exists(join_path(udir, L"history")),
                "Unlocked items are still removed around a locked file");

        // uninstall_payload turns leftovers into an accurate error instead of reporting success.
        std::wstring csp = join_path(sb, L"CSP");
        write_text(join_path(csp, L"CLIPStudioPaint.exe"), "x");
        write_text(join_path(csp, L"PlugIn\\PAINT\\CSP-Turbo.dll"), "x");
        InstallOptions opt;
        opt.target_dir = csp;
        opt.user_data_dir = udir;
        opt.remove_user_data = true;
        opt.register_uninstaller = false;
        opt.is_test_sandbox = true;
        OperationResult r = uninstall_payload(opt);
        t.check(!r.ok && !r.error_title.empty() && r.error_detail.find(L"locked.log") != std::wstring::npos,
                "Uninstall reports left-behind user data accurately (ok=false, names the file)");
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        CleanupReport rep2 = remove_user_data_folder(udir, L"");
        t.check(rep2.failed == 0 && !path_exists(udir), "Retry after the lock is released removes the folder");

        CleanupReport refused = remove_user_data_folder(join_path(csp, L"PlugIn\\PAINT"), L"");
        t.check(refused.refused && path_exists(join_path(csp, L"CLIPStudioPaint.exe")),
                "remove_user_data_folder refuses a PlugIn\\PAINT target and touches nothing");
    } catch (...) {
        threw = true;
    }
    t.check(!threw, "Cleanup never throws on missing/locked paths");
    destroy_sandbox(sb);
}

// A running uninstaller cached in the per-user folder is moved out so the folder can go.
inline void test_running_exe_relocation(Ctx& t) {
    std::wstring sb = make_sandbox(L"self");
    std::wstring udir = join_path(sb, L"LocalAppData\\CSP-Turbo");
    std::wstring cached = join_path(udir, L"CSP-Turbo-Setup.exe");
    write_text(join_path(udir, L"install_target.txt"), "x");
    std::wstring self = get_self_exe_path();
    if (!CopyFileW(self.c_str(), cached.c_str(), FALSE)) {
        t.skip("Running exe relocation", "could not copy test exe");
        destroy_sandbox(sb);
        return;
    }
    std::wstring cmd = L"\"" + cached + L"\" --sleep-ms 4000";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        t.skip("Running exe relocation", "could not start helper copy");
        destroy_sandbox(sb);
        return;
    }
    Sleep(400);
    bool deletable_while_running = DeleteFileW(cached.c_str()) != FALSE;
    t.check(!deletable_while_running, "Sanity: a running exe cannot be deleted in place");

    CleanupReport rep = remove_user_data_folder(udir, cached);
    t.check(rep.failed == 0 && !path_exists(udir), "Per-user folder removed while its setup exe is still running");
    t.check(!rep.relocated_self.empty() && path_exists(rep.relocated_self), "Running setup exe was moved into the temp folder");

    WaitForSingleObject(pi.hProcess, 10000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (!rep.relocated_self.empty()) DeleteFileW(rep.relocated_self.c_str());
    destroy_sandbox(sb);
}

inline int run_all(std::string& out_report) {
    Ctx t;
    std::wstring guard_sb = make_sandbox(L"guard");
    test_cli_roundtrip(t);
    test_owned_name_rules(t);
    test_safe_dir_guard(t, guard_sb);
    destroy_sandbox(guard_sb);
    test_data_dir_resolution(t);
    test_surgical_plugin_cleanup(t);
    test_uninstall_end_to_end(t);
    test_nonthrowing_cleanup(t);
    test_running_exe_relocation(t);
    t.log << "installer_core_tests: " << (t.fails == 0 ? "ALL PASSED" : "FAILED")
          << " (passed=" << t.passes << ", failed=" << t.fails << ")\n";
    out_report = t.log.str();
    return t.fails == 0 ? 0 : 1;
}

} // namespace installer_core_tests
