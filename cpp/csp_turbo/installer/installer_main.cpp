// CSP-Turbo 1-Click Installer — Entry Point (GUI + Silent CLI + Headless Self-Test & Preview)

#include "installer_ui.hpp"

namespace {

using namespace csp_installer;

void write_cli_output(const std::string& text) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        }
    }
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hOut, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    }
}

int render_preview_suite(const std::wstring& out_dir) {
    std::error_code ec;
    fs::create_directories(fs::path(out_dir), ec);

    const std::wstring sample_path = L"C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT";
    const std::wstring ver_w = utf8_to_wide(kPayloadVersion);

    // 1. Fresh install ready (requires UAC shield)
    {
        UiState st;
        st.info.install_dir = sample_path;
        st.info.exe_exists = true;
        st.info.exe_version = utf8_to_wide(kExpectedCspVersion);
        st.info.exe_verified_compatible = true;
        st.info.plugin_installed = false;
        st.info.csp_running = false;
        st.info.needs_elevation = true;
        st.phase = UiPhase::Ready;
        if (!render_state_to_png(st, join_path(out_dir, L"preview_ready.png"), 144.0f)) return 1;
    }

    // 2. CSP currently open + Update available
    {
        UiState st;
        st.info.install_dir = sample_path;
        st.info.exe_exists = true;
        st.info.exe_version = utf8_to_wide(kExpectedCspVersion);
        st.info.exe_verified_compatible = true;
        st.info.plugin_installed = true;
        st.info.plugin_version = L"1.0.2";
        st.info.plugin_matches_payload = false;
        st.info.csp_running = true;
        st.info.needs_elevation = true;
        st.phase = UiPhase::Ready;
        if (!render_state_to_png(st, join_path(out_dir, L"preview_running.png"), 144.0f)) return 1;
    }

    // 3. Installed & Update ready (CSP closed, Uninstall + checkbox visible)
    {
        UiState st;
        st.info.install_dir = sample_path;
        st.info.exe_exists = true;
        st.info.exe_version = utf8_to_wide(kExpectedCspVersion);
        st.info.exe_verified_compatible = true;
        st.info.plugin_installed = true;
        st.info.plugin_version = L"1.0.2";
        st.info.plugin_matches_payload = false;
        st.info.csp_running = false;
        st.info.needs_elevation = true;
        st.hovered = ControlId::PrimaryBtn;
        st.phase = UiPhase::Ready;
        if (!render_state_to_png(st, join_path(out_dir, L"preview_update.png"), 144.0f)) return 1;
    }

    // 4. Installation completed (Launch Clip Studio Paint CTA)
    {
        UiState st;
        st.info.install_dir = sample_path;
        st.info.exe_exists = true;
        st.info.exe_version = utf8_to_wide(kExpectedCspVersion);
        st.info.exe_verified_compatible = true;
        st.info.plugin_installed = true;
        st.info.plugin_version = ver_w;
        st.info.plugin_matches_payload = true;
        st.info.csp_running = false;
        st.phase = UiPhase::DoneInstall;
        st.done_headline = L"CSP-Turbo v" + ver_w + L" is installed.";
        st.done_subline = L"Open Window \x2192 CSP Turbo (Ctrl+Alt+T) or toggle Stock Mode (Ctrl+Alt+Home).";
        if (!render_state_to_png(st, join_path(out_dir, L"preview_done.png"), 144.0f)) return 1;
    }

    write_cli_output("[PASS] Rendered 4 headless installer previews to " + wide_to_utf8(out_dir) + "\n");
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int nCmdShow) {
    // Enable Per-Monitor DPI v2 programmatically in addition to manifest
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))) {
        fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool mode_self_test = false;
    bool mode_render_preview = false;
    bool mode_install = false;
    bool mode_uninstall = false;
    bool mode_uninstall_ui = false;
    bool mode_silent = false;
    bool clear_disabled = true;
    bool remove_data = false;

    std::wstring elevated_op;
    std::wstring target_dir;
    std::wstring user_data_dir;
    std::wstring result_file;
    std::wstring preview_dir;

    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        auto next_val = [&]() -> std::wstring {
            return (i + 1 < argc) ? std::wstring(argv[++i]) : L"";
        };
        if (a == L"--self-test") mode_self_test = true;
        else if (a == L"--render-preview") { mode_render_preview = true; preview_dir = next_val(); }
        else if (a == L"--elevated-op") elevated_op = next_val();
        else if (a == L"--target") target_dir = next_val();
        else if (a == L"--user-data-dir") user_data_dir = next_val();
        else if (a == L"--result-file") result_file = next_val();
        else if (a == L"--install") mode_install = true;
        else if (a == L"--uninstall") mode_uninstall = true;
        else if (a == L"--uninstall-ui") mode_uninstall_ui = true;
        else if (a == L"--silent" || a == L"/S" || a == L"/s") mode_silent = true;
        else if (a == L"--clear-disabled") clear_disabled = true;
        else if (a == L"--keep-disabled") clear_disabled = false;
        else if (a == L"--remove-data") remove_data = true;
    }
    if (argv) LocalFree(argv);

    int exit_code = 0;

    if (mode_self_test) {
        std::string report;
        exit_code = run_self_tests(hInstance, report);
        write_cli_output(report);
        if (!result_file.empty()) {
            std::ofstream ofs(fs::path(result_file), std::ios::binary | std::ios::trunc);
            if (ofs) ofs << report;
        }
    } else if (!elevated_op.empty()) {
        InstallOptions opt;
        opt.target_dir = target_dir;
        opt.user_data_dir = user_data_dir;
        opt.clear_disabled = clear_disabled;
        opt.remove_user_data = remove_data;
        opt.register_uninstaller = true;
        opt.elevated_child_only = true;

        OperationResult res = (elevated_op == L"install")
            ? install_payload(hInstance, opt)
            : uninstall_payload(opt);
        if (!result_file.empty()) write_result_file(result_file, res);
        exit_code = res.ok ? 0 : 1;
    } else if (mode_install || mode_uninstall) {
        if (target_dir.empty()) {
            auto found = detect_csp_install_dirs(user_data_dir);
            if (!found.empty()) target_dir = found.front();
        }
        InstallOptions opt;
        opt.target_dir = target_dir;
        opt.user_data_dir = user_data_dir;
        opt.clear_disabled = clear_disabled;
        opt.remove_user_data = remove_data;
        opt.register_uninstaller = true;

        OperationResult res;
        if (!is_process_elevated() && !probe_dir_writable(join_path(target_dir, L"PlugIn\\PAINT"))) {
            res = run_elevated_operation(mode_install, opt, nullptr);
        } else {
            res = mode_install ? install_payload(hInstance, opt) : uninstall_payload(opt);
        }
        if (!mode_silent) {
            if (res.ok) {
                write_cli_output(mode_install ? "[PASS] CSP-Turbo installed cleanly.\n" : "[PASS] CSP-Turbo uninstalled cleanly.\n");
            } else {
                write_cli_output("[FAIL] " + wide_to_utf8(res.error_title) + ": " + wide_to_utf8(res.error_detail) + "\n");
            }
        }
        exit_code = res.ok ? 0 : 1;
    } else {
        // Initialize GDI+ for both headless preview rendering and live GUI
        Gdiplus::GdiplusStartupInput gdip_in{};
        ULONG_PTR gdip_tok = 0;
        if (Gdiplus::GdiplusStartup(&gdip_tok, &gdip_in, nullptr) == Gdiplus::Ok) {
            if (mode_render_preview) {
                exit_code = render_preview_suite(preview_dir.empty() ? L"." : preview_dir);
            } else {
                InstallerWindow win(hInstance, target_dir, mode_uninstall_ui);
                exit_code = win.run(nCmdShow);
            }
            Gdiplus::GdiplusShutdown(gdip_tok);
        } else {
            exit_code = 1;
        }
    }

    if (SUCCEEDED(com_hr)) CoUninitialize();
    return exit_code;
}
