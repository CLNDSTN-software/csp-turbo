#pragma once

// ============================================================================
// Experimental: Disable Alt Menu Activation (alt_menu_guard.hpp) -- --alt-menu
// ============================================================================
// A1-A9: pure message filter (bare Alt tap, mnemonics, F10, Alt+Space, Alt+F4,
//        modifier key messages, mouse, arm window, counters)
// S1-S2: Stock Mode and setting OFF pass every message through untouched
// C1-C4: config default ON, ABI tail placement, INI round-trip, repo INI default
// P1-P3: panel row (General -> Hotkeys, experimental tag, live toggle, no layout change)

#include "alt_menu_guard.hpp"
#include "config_and_stats.hpp"
#include "turbo_features_panel.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace alt_menu_tests {

using namespace csp_turbo;

struct AmMsg { UINT m; WPARAM wp; LPARAM lp; };

// lParam for a key message: repeat 1, transition bit for key-up, context (Alt) bit for SYS* messages.
inline LPARAM am_key_lp(bool up, bool sys) {
    LPARAM lp = 1;
    if (sys) lp |= (1LL << 29);
    if (up)  lp |= (1LL << 30) | (1LL << 31);
    return lp;
}

static int run_alt_menu_tests() {
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) { std::printf("  [FAIL] AltMenu: %s\n", msg); ++fails; }
    };
    std::printf("=== Disable Alt Menu Activation (--alt-menu) ===\n");

    const LPARAM kSysDown = am_key_lp(false, true), kSysUp = am_key_lp(true, true);
    const LPARAM kDown    = am_key_lp(false, false), kUp   = am_key_lp(true, false);
    const WPARAM kKeyMenu = SC_KEYMENU;

    // Runs a message sequence through a fresh guard; returns which messages were swallowed.
    auto run_seq = [&](AltMenuGuard& g, const std::vector<AmMsg>& seq, bool live_on, bool enabled, uint64_t t0 = 1000ULL,
                       uint64_t step_ms = 5ULL) {
        std::vector<bool> out;
        uint64_t t = t0;
        for (const auto& s : seq) { out.push_back(g.filter(s.m, s.wp, s.lp, t, live_on, enabled)); t += step_ms; }
        return out;
    };
    auto only_last_swallowed = [](const std::vector<bool>& v) {
        for (size_t i = 0; i + 1 < v.size(); ++i) if (v[i]) return false;
        return !v.empty() && v.back();
    };
    auto none_swallowed = [](const std::vector<bool>& v) {
        for (bool b : v) if (b) return false;
        return true;
    };

    // Bare Alt tap: WM_SYSKEYDOWN(VK_MENU) x autorepeat, WM_SYSKEYUP(VK_MENU), posted SC_KEYMENU lParam 0.
    const std::vector<AmMsg> bare_alt = {
        { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_SYSKEYDOWN, VK_MENU, kSysDown | (1LL << 30) },
        { WM_SYSKEYUP, VK_MENU, kUp }, { WM_SYSCOMMAND, kKeyMenu, 0 } };

    // A1: bare Alt tap -> the SC_KEYMENU is swallowed; key messages are not.
    {
        AltMenuGuard g;
        chk(only_last_swallowed(run_seq(g, bare_alt, true, true)), "A1 bare Alt tap: only SC_KEYMENU(0) swallowed");
        chk(g.suppressed_bare() == 1 && g.suppressed_mnemonic() == 0, "A1 counters: bare_alt=1");
        chk(!g.armed(), "A1 arm consumed");
        // Left / right Alt virtual keys behave the same.
        AltMenuGuard g2;
        chk(only_last_swallowed(run_seq(g2, { { WM_SYSKEYDOWN, VK_LMENU, kSysDown }, { WM_KEYUP, VK_LMENU, kUp },
                                              { WM_SYSCOMMAND, kKeyMenu, 0 } }, true, true)), "A1 VK_LMENU tap");
        AltMenuGuard g3;
        chk(only_last_swallowed(run_seq(g3, { { WM_SYSKEYDOWN, VK_RMENU, kSysDown | (1LL << 24) },
                                              { WM_SYSKEYUP, VK_RMENU, kSysUp | (1LL << 24) },
                                              { WM_SYSCOMMAND, kKeyMenu | 0x2u, 0 } }, true, true)),
            "A1 VK_RMENU tap (low 4 wParam bits ignored like DefWindowProc)");
    }
    // A2: after the Alt eyedropper / Alt+drag resize / Alt+click (mouse while Alt held), the stray menu request is dropped.
    {
        AltMenuGuard g;
        const auto r = run_seq(g, {
            { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_LBUTTONDOWN, MK_LBUTTON, 0 }, { WM_MOUSEMOVE, MK_LBUTTON, 0 },
            { WM_LBUTTONUP, 0, 0 }, { WM_SYSKEYUP, VK_MENU, kSysUp }, { WM_SYSCOMMAND, kKeyMenu, 0 } }, true, true);
        chk(only_last_swallowed(r), "A2 Alt+click/drag then release: stray SC_KEYMENU dropped, mouse untouched");
    }
    // A3: Alt+<letter> mnemonic (no CSP shortcut) -> SC_KEYMENU(lParam='f') swallowed; the key messages pass.
    {
        AltMenuGuard g;
        const auto r = run_seq(g, {
            { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_SYSKEYDOWN, 'F', kSysDown }, { WM_SYSCHAR, 'f', kSysDown },
            { WM_SYSCOMMAND, kKeyMenu, 'f' } }, true, true);
        chk(only_last_swallowed(r), "A3 Alt+F mnemonic SC_KEYMENU swallowed, WM_SYSKEYDOWN / WM_SYSCHAR pass");
        chk(g.suppressed_mnemonic() == 1, "A3 counters: mnemonic=1");
        chk(!g.filter(WM_SYSKEYUP, 'F', kSysUp, 2000, true, true) && !g.filter(WM_SYSKEYUP, VK_MENU, kUp, 2005, true, true),
            "A3 key-ups pass");
        chk(g.filter(WM_SYSCOMMAND, kKeyMenu, '1', 2010, true, true), "A3 digit mnemonic swallowed");
        chk(g.filter(WM_SYSCOMMAND, kKeyMenu, 'E', 2015, true, true), "A3 upper-case mnemonic swallowed");
    }
    // A4: Alt+F4 / Alt+Tab / SC_CLOSE and every other system command pass.
    {
        AltMenuGuard g;
        const auto r = run_seq(g, {
            { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_SYSKEYDOWN, VK_F4, kSysDown }, { WM_SYSCOMMAND, SC_CLOSE, 0 },
            { WM_SYSCOMMAND, SC_MOUSEMENU, 0 }, { WM_SYSCOMMAND, SC_MINIMIZE, 0 }, { WM_SYSCOMMAND, SC_MAXIMIZE, 0 },
            { WM_SYSCOMMAND, SC_RESTORE, 0 }, { WM_SYSCOMMAND, SC_MOVE, 0 }, { WM_SYSCOMMAND, SC_SIZE, 0 },
            { WM_SYSCOMMAND, SC_NEXTWINDOW, 0 }, { WM_SYSKEYDOWN, VK_TAB, kSysDown }, { WM_SYSKEYUP, VK_TAB, kSysUp },
            { WM_SYSKEYUP, VK_MENU, kUp } }, true, true);
        chk(none_swallowed(r), "A4 Alt+F4 (SC_CLOSE), Alt+Tab, mouse menu (SC_MOUSEMENU) and window commands pass");
    }
    // A5: Alt+Space (window menu) and Alt+'-' stay stock.
    {
        AltMenuGuard g;
        chk(!g.filter(WM_SYSCOMMAND, kKeyMenu, ' ', 1000, true, true), "A5 Alt+Space passes");
        chk(!g.filter(WM_SYSCOMMAND, kKeyMenu, '-', 1000, true, true), "A5 Alt+'-' passes");
        chk(g.suppressed_mnemonic() == 0, "A5 nothing counted as suppressed");
    }
    // A6: F10 (SC_KEYMENU lParam 0 after an F10 key-up) stays stock, even right after an Alt tap.
    {
        AltMenuGuard g;
        chk(none_swallowed(run_seq(g, { { WM_SYSKEYDOWN, VK_F10, kSysDown }, { WM_SYSKEYUP, VK_F10, kSysUp },
                                        { WM_SYSCOMMAND, kKeyMenu, 0 } }, true, true)), "A6 F10 menu request passes");
        AltMenuGuard g2;
        chk(none_swallowed(run_seq(g2, { { WM_SYSKEYUP, VK_MENU, kUp }, { WM_KEYDOWN, VK_F10, kDown },
                                         { WM_SYSKEYUP, VK_F10, kSysUp }, { WM_SYSCOMMAND, kKeyMenu, 0 } }, true, true)),
            "A6 F10 after an Alt release disarms");
        AltMenuGuard g3;   // A programmatic SC_KEYMENU with no Alt release before it passes too.
        chk(!g3.filter(WM_SYSCOMMAND, kKeyMenu, 0, 1000, true, true), "A6 unarmed SC_KEYMENU(0) passes");
    }
    // A7: modifier chords never swallow a key message (Alt eyedropper hold, Ctrl+Alt+*, Shift+Alt, Alt+Space modifier).
    {
        AltMenuGuard g;
        const auto r = run_seq(g, {
            { WM_KEYDOWN, VK_CONTROL, kDown }, { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_SYSKEYDOWN, 'Z', kSysDown },
            { WM_SYSKEYUP, 'Z', kSysUp }, { WM_KEYUP, VK_CONTROL, kUp }, { WM_KEYDOWN, VK_SHIFT, kDown },
            { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_LBUTTONDOWN, MK_LBUTTON | MK_SHIFT, 0 }, { WM_LBUTTONUP, MK_SHIFT, 0 },
            { WM_SYSKEYUP, VK_SHIFT, kSysUp }, { WM_SYSKEYDOWN, VK_SPACE, kSysDown }, { WM_SYSKEYUP, VK_SPACE, kSysUp },
            { WM_SYSCHAR, ' ', kSysDown }, { WM_SYSKEYUP, VK_MENU, kUp }, { WM_CHAR, 'a', kDown } }, true, true);
        chk(none_swallowed(r), "A7 every key / char / mouse message of modifier chords passes");
        chk(g.armed(), "A7 the final Alt release arms the guard (key-up itself still passed)");
    }
    // A8: arm window -- a stale Alt release does not swallow a later lParam-0 menu request.
    {
        AltMenuGuard g;
        chk(!g.filter(WM_SYSKEYUP, VK_MENU, kUp, 5000, true, true), "A8 Alt up passes");
        chk(!g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 5000 + AltMenuGuard::kArmWindowMs + 1, true, true),
            "A8 SC_KEYMENU after the arm window passes");
        chk(!g.filter(WM_SYSKEYUP, VK_MENU, kUp, 9000, true, true) && g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 9000, true, true),
            "A8 SC_KEYMENU in the same tick is swallowed");
        chk(!g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 9001, true, true), "A8 one Alt release swallows at most one request");
        // A mouse click between the release and the request disarms.
        chk(!g.filter(WM_SYSKEYUP, VK_MENU, kUp, 10000, true, true) && !g.filter(WM_LBUTTONDOWN, MK_LBUTTON, 0, 10001, true, true) &&
            !g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 10002, true, true), "A8 click after release disarms");
        chk(!g.filter(WM_SYSKEYUP, VK_MENU, kUp, 11000, true, true) && !g.filter(0x0246u, 0, 0, 11001, true, true) &&
            !g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 11002, true, true), "A8 pen down after release disarms");
    }
    // A9: unrelated messages are never touched and never counted.
    {
        AltMenuGuard g;
        const UINT others[] = { WM_PAINT, WM_TIMER, WM_MOUSEMOVE, WM_NCLBUTTONDOWN, WM_NCLBUTTONUP, WM_MENUCHAR, WM_INITMENU,
                                WM_ENTERMENULOOP, WM_COMMAND, 0x7FF0u /*WT_PACKET*/, 0x0245u /*WM_POINTERUPDATE*/ };
        bool any = false;
        for (UINT m : others) any = any || g.filter(m, kKeyMenu, 0, 1000, true, true);
        chk(!any && g.passed() == 0 && g.suppressed_bare() == 0, "A9 unrelated messages untouched");
        chk(AltMenuGuard::is_mnemonic_char(L'a') && AltMenuGuard::is_mnemonic_char(L'\x00E9') &&
            !AltMenuGuard::is_mnemonic_char(L' ') && !AltMenuGuard::is_mnemonic_char(L'-') &&
            !AltMenuGuard::is_mnemonic_char(L'\t'), "A9 mnemonic character class");
    }

    // S1: Stock Mode (live_on=false) passes everything; S2: setting OFF passes everything.
    {
        for (int mode = 0; mode < 2; ++mode) {
            const bool live_on = (mode == 1);
            const bool enabled = (mode == 0);
            AltMenuGuard g;
            auto r = run_seq(g, bare_alt, live_on, enabled);
            auto r2 = run_seq(g, { { WM_SYSKEYDOWN, VK_MENU, kSysDown }, { WM_SYSKEYDOWN, 'F', kSysDown },
                                   { WM_SYSCHAR, 'f', kSysDown }, { WM_SYSCOMMAND, kKeyMenu, 'f' } }, live_on, enabled);
            chk(none_swallowed(r) && none_swallowed(r2), mode == 0 ? "S1 Stock Mode: every message passes"
                                                                   : "S2 setting OFF: every message passes");
            chk(g.suppressed_bare() == 0 && g.suppressed_mnemonic() == 0 && g.passed() == 2,
                mode == 0 ? "S1 Stock Mode counts passes only" : "S2 setting OFF counts passes only");
            chk(!g.armed(), "S1/S2 no arm left behind");
        }
        // Turning the setting off between the Alt release and the posted request: stock behavior wins.
        AltMenuGuard g;
        chk(!g.filter(WM_SYSKEYUP, VK_MENU, kUp, 1000, true, true), "S2 Alt up passes");
        g.reset();
        chk(!g.armed() && !g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 1001, true, true), "S2 reset() drops the pending arm");
        chk(!g.filter(WM_SYSKEYUP, VK_MENU, kUp, 2000, true, true) && !g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 2001, true, false),
            "S2 setting flipped OFF mid-tap passes");
        chk(g.filter(WM_SYSKEYUP, VK_MENU, kUp, 3000, true, true) == false && g.filter(WM_SYSCOMMAND, kKeyMenu, 0, 3001, true, true),
            "S2 flipped back ON: next tap is dropped again (no restart)");
    }

    // C1-C4: config default ON, ABI tail placement, INI round-trip, repo INI default.
    {
        static_assert(offsetof(TurboConfigExt, exp_disable_alt_menu) == 888u, "exp_disable_alt_menu must be appended at the tail!");
        static_assert(sizeof(TurboConfigExt) == 916u, "TurboConfigExt size unexpected!");
        static_assert(sizeof(TurboStats) == 3584u, "TurboStats size must not change");
        static_assert(kTurboConfigExtOffset + sizeof(TurboConfigExt) <= sizeof(TurboConfig) + 1024u, "inside PaddedTurboConfig headroom");
        TurboConfig    def_cfg{};
        TurboConfigExt def_ext{};
        chk(def_ext.exp_disable_alt_menu == 1, "C1 experimental setting defaults ON");
        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring tmp_ini = std::wstring(tmp_dir) + L"csp_turbo_alt_menu_test.ini";
        def_ext.exp_disable_alt_menu = 0;
        save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
        const int32_t off_loaded = load_config_ext(tmp_ini.c_str()).exp_disable_alt_menu;
        def_ext.exp_disable_alt_menu = 1;
        save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
        const int32_t on_loaded = load_config_ext(tmp_ini.c_str()).exp_disable_alt_menu;
        WritePrivateProfileStringW(L"csp_turbo", L"exp_disable_alt_menu", L"7", tmp_ini.c_str());
        const int32_t odd_loaded = load_config_ext(tmp_ini.c_str()).exp_disable_alt_menu;
        DeleteFileW(tmp_ini.c_str());
        chk(off_loaded == 0 && on_loaded == 1, "C2 INI round-trip exp_disable_alt_menu 0/1");
        chk(odd_loaded == 1, "C2 non-zero INI value normalizes to 1");
        const std::wstring missing = std::wstring(tmp_dir) + L"csp_turbo_alt_menu_missing.ini";
        DeleteFileW(missing.c_str());
        chk(load_config_ext(missing.c_str()).exp_disable_alt_menu == 1, "C3 missing key loads ON");
        std::vector<ConfigKv> kvs;
        serialize_config_kv(def_cfg, &def_ext, kvs);
        bool found = false;
        for (const auto& kv : kvs) if (kv.key == "exp_disable_alt_menu") found = (kv.val == "1");
        chk(found, "C3 serialize_config_kv writes exp_disable_alt_menu=1");
        std::string src(__FILE__);
        for (int up = 0; up < 4 && !src.empty(); ++up) src = src.substr(0, src.find_last_of("\\/"));
        const std::wstring repo_ini = std::wstring(src.begin(), src.end()) + L"\\csp_turbo.ini";
        if (GetFileAttributesW(repo_ini.c_str()) != INVALID_FILE_ATTRIBUTES) {
            wchar_t buf[16]{};
            const DWORD got = GetPrivateProfileStringW(L"csp_turbo", L"exp_disable_alt_menu", L"", buf, 16, repo_ini.c_str());
            chk(got > 0 && std::wcscmp(buf, L"1") == 0, "C4 repo csp_turbo.ini ships exp_disable_alt_menu=1");
        } else {
            std::printf("  [INFO] AltMenu: repo csp_turbo.ini not found beside sources; INI default check skipped\n");
        }
    }

    // P1-P3: panel row in General -> Hotkeys with the experimental tag; live toggle; ids appended at the end.
    {
        static_assert(TurboFeaturesPanel::test_widget_id_disable_alt_menu() == TurboFeaturesPanel::test_widget_id_last_bug_log() + 1,
                      "kWChkExpDisableAltMenu must be appended strictly at the end of WidgetId");
        struct PaddedAm { TurboConfig val{}; uint8_t pad[1024]{}; } pc;
        TurboConfigExt* ext = turbo_config_ext_ptr(&pc.val);
        *ext = TurboConfigExt{};                 // shipped default: panel_open_sections_mask opens Hotkeys
        pc.val.enabled = true;
        auto panel = std::make_unique<TurboFeaturesPanel>();
        const int id = TurboFeaturesPanel::test_widget_id_disable_alt_menu();
        for (int pw : { 320, 260, 220, 150 }) {
            const auto info = panel->test_checkbox_info(pw, &pc.val, 2, id);
            chk(info.present, "P1 checkbox present on the General tab");
            chk(info.experimental_tag, "P1 orange experimental tag");
            chk(info.section_id == TurboFeaturesPanel::test_section_id_gen_hotkeys(), "P1 lives in the Hotkeys section");
            chk(info.checked, "P1 checked by default");
            chk(info.rc.right > info.rc.left && info.rc.bottom - info.rc.top == 20, "P1 checkbox row has a real rect");
            chk(info.label == L"Tapping Alt does not open the menu", "P1 label");
        }
        {   // Folding the Hotkeys section hides the row (it lives under that header, not floating).
            const uint32_t saved = ext->panel_open_sections_mask;
            ext->panel_open_sections_mask = 0u;
            chk(!panel->test_checkbox_info(320, &pc.val, 2, id).present, "P1 folded Hotkeys section hides the row");
            ext->panel_open_sections_mask = saved;
        }
        const auto perf_tab = panel->test_checkbox_info(320, &pc.val, 1, id);
        chk(!perf_tab.present, "P1 not duplicated on the Performance tab");
        panel->test_toggle_checkbox(id);
        chk(ext->exp_disable_alt_menu == 0, "P2 click turns the live setting OFF");
        chk(!panel->test_checkbox_info(320, &pc.val, 2, id).checked, "P2 checkbox shows OFF");
        panel->test_toggle_checkbox(id);
        chk(ext->exp_disable_alt_menu == 1, "P2 second click turns it back ON");
        chk(TurboFeaturesPanel::test_section_bits_unchanged(), "P3 every existing section keeps its bit");
    }

    // M1-M5: CSP PWMenuBar Alt-activation & underline hooks (0x1A36590 & 0x1A35230).
    {
        AltMenuGuard g;
        // M1: Bare Alt tap (ch == 0) suppresses CSP PWMenuBar activation when enabled
        chk(g.should_suppress_csp_menubar(0u, true, true), "M1 bare Alt suppresses PWMenuBar");
        chk(g.suppressed_csp_bare() == 1u && g.suppressed_csp_mnemonic() == 0u, "M1 bare counter");
        // M2: Unbound Alt+<letter> mnemonic suppresses PWMenuBar activation
        chk(g.should_suppress_csp_menubar(static_cast<uint16_t>(L'F'), true, true), "M2 Alt+F suppresses PWMenuBar");
        chk(g.should_suppress_csp_menubar(static_cast<uint16_t>(L'e'), true, true), "M2 Alt+e suppresses PWMenuBar");
        chk(g.suppressed_csp_mnemonic() == 2u, "M2 mnemonic counter");
        // M3: Alt+Space and Alt+'-' pass through stock
        chk(!g.should_suppress_csp_menubar(static_cast<uint16_t>(L' '), true, true), "M3 Alt+Space passes");
        chk(!g.should_suppress_csp_menubar(static_cast<uint16_t>(L'-'), true, true), "M3 Alt+'-' passes");
        chk(g.passed() == 2u, "M3 passed counter");
        // M4: Stock Mode or setting OFF passes bare Alt and mnemonics stock
        chk(!g.should_suppress_csp_menubar(0u, false, true), "M4 Stock Mode passes bare Alt");
        chk(!g.should_suppress_csp_menubar(0u, true, false), "M4 setting OFF passes bare Alt");
        chk(!g.should_suppress_csp_menubar(static_cast<uint16_t>(L'F'), true, false), "M4 setting OFF passes Alt+F");
        // M5: Underline hook suppresses show=1 only when ON, ALWAYS passes show=0 to clear underlines
        chk(g.should_suppress_csp_underline(1, true, true), "M5 show=1 suppressed when ON");
        chk(!g.should_suppress_csp_underline(0, true, true), "M5 show=0 always passes when ON");
        chk(!g.should_suppress_csp_underline(1, false, true), "M5 Stock Mode passes show=1");
        chk(!g.should_suppress_csp_underline(1, true, false), "M5 setting OFF passes show=1");
        chk(g.suppressed_underline() == 1u, "M5 underline counter");
    }

    if (fails == 0) std::printf("  [PASS] Disable Alt Menu Activation tests\n");
    return fails;
}

} // namespace alt_menu_tests
using alt_menu_tests::run_alt_menu_tests;
