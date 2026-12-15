#pragma once
// ============================================================================
// Hold Space to Scroll in CSP-Turbo panels (panel_space_pan.hpp)
// Pure pan math (S*), WndProc glue (G*), horizontal + multi-region (H*), lifecycle and cleanup (L*),
// cursor + dllmain contract (C*), child forwarding (F*), focused-panel key edges (K*) and the Gen-0 ABI lock.
// Headless: keys, focus, cursor point and hit window come from PanelSpacePan::test_set_input; messages go to
// hidden test windows whose class name carries a per-generation _%p suffix and is unregistered at the end.
// Nothing is written to disk. Included by test_and_bench.cpp; run alone with `csp_turbo_tests.exe --panel-space-pan`.
// ============================================================================

#include "config_and_stats.hpp"
#include "hot_reload.hpp"
#include "panel_space_pan.hpp"
#include "turbo_features_panel.hpp"

#include <cstdio>
#include <cstring>
#include <cwchar>

// Gen-0 ABI: the feature adds no member anywhere (repeated here so --panel-space-pan fails on its own).
static_assert(sizeof(csp_turbo::TurboFeaturesPanel) == 1856u, "Gen-0 ABI: TurboFeaturesPanel size changed");
static_assert(sizeof(csp_turbo::HotReloadHostContext) == 200u, "Gen-0 ABI: HotReloadHostContext size changed");
static_assert(sizeof(csp_turbo::TurboConfig) == 828u, "Gen-0 ABI: TurboConfig size changed");
static_assert(sizeof(csp_turbo::TurboStats) == 3584u, "Gen-0 ABI: TurboStats size changed");
static_assert(csp_turbo::TurboFeaturesPanel::abi_off_content_h()    == 1752u, "Gen-0 ABI: content_h_ moved");
static_assert(csp_turbo::TurboFeaturesPanel::abi_off_scroll_y()     == 1756u, "Gen-0 ABI: scroll_y_ moved");
static_assert(csp_turbo::TurboFeaturesPanel::abi_off_sb_drag()      == 1772u, "Gen-0 ABI: sb_drag_ moved");
static_assert(csp_turbo::TurboFeaturesPanel::abi_off_popup_scroll() == 1848u, "Gen-0 ABI: popup_scroll_ moved");

namespace panel_space_pan_tests {

using namespace csp_turbo;
using PSP = PanelSpacePan;

// Fixture: a hidden window whose WndProc mirrors a real panel (helper gate first, then its own handlers).
struct Fake {
    HWND hwnd = nullptr;
    HWND edit = nullptr;
    int  sy = 0, sx = 0, sy2 = 0;
    int  max_y = 500, max_x = 0, max_y2 = 0;
    int  quantum_y = 1;
    int  mode = 0;            // 0 vertical, 1 horizontal only, 2 both axes, 3 two regions, 4 row-quantized
    bool drop_second = false; // mode 3: the second region disappears (H4)
    bool suppressed = false;
    uint32_t flags = 0;
    // Counters for the panel's own handlers (they run only when the helper declines).
    int checkbox = 0, row_action = 0, pick = 0, own_setcursor = 0, own_leave = 0, own_capchg = 0;
    int own_wheel = 0, own_rbtn = 0, own_key = 0, setcursor_seen = 0;
    int begins = 0, ends = 0;
    char log[32]{};
    int  log_n = 0;
};

inline void on_begin_cb(void* c, HWND, int) noexcept {
    auto* f = static_cast<Fake*>(c);
    ++f->begins;
    if (f->log_n < 30) f->log[f->log_n++] = 'B';
}
inline void on_end_cb(void* c, HWND, int) noexcept {
    auto* f = static_cast<Fake*>(c);
    ++f->ends;
    if (f->log_n < 30) f->log[f->log_n++] = 'E';
}

inline LRESULT CALLBACK fake_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    auto* f = reinterpret_cast<Fake*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (f && m == WM_SETCURSOR) ++f->setcursor_seen;
    const bool gate = PSP::wants(h, m);
    if (gate && f) {
        PanRegion regs[2]{};
        int n = 0;
        const RECT full{ 0, 40, 386, 300 };   // pinned strip 0..40, scrollbar strip 386..400
        switch (f->mode) {
            case 1:
                regs[0].viewport = full; regs[0].pos_x = &f->sx; regs[0].max_x = f->max_x; n = 1;
                break;
            case 2:
                regs[0].viewport = full;
                regs[0].pos_x = &f->sx; regs[0].max_x = f->max_x;
                regs[0].pos_y = &f->sy; regs[0].max_y = f->max_y; n = 1;
                break;
            case 3:
                regs[0].viewport = RECT{ 0, 40, 190, 300 };   regs[0].pos_y = &f->sy;  regs[0].max_y = f->max_y;
                regs[1].viewport = RECT{ 200, 40, 386, 300 }; regs[1].pos_y = &f->sy2; regs[1].max_y = f->max_y2;
                n = f->drop_second ? 1 : 2;
                break;
            case 4:
                regs[0].viewport = full; regs[0].pos_y = &f->sy; regs[0].max_y = f->max_y;
                regs[0].quantum_y = f->quantum_y; n = 1;
                break;
            default:
                regs[0].viewport = full; regs[0].pos_y = &f->sy; regs[0].max_y = f->max_y; n = 1;
                break;
        }
        PanHost host{};
        host.regions    = regs;
        host.count      = n;
        host.ctx        = f;
        host.flags      = f->flags;
        host.suppressed = f->suppressed;
        host.on_begin   = &on_begin_cb;
        host.on_end     = &on_end_cb;
        LRESULT res = 0;
        if (PSP::pre_wndproc(h, m, wp, lp, host, res)) return res;
    }
    if (f) {
        switch (m) {
            case WM_LBUTTONDOWN:   ++f->checkbox;   return 0;
            case WM_LBUTTONDBLCLK: ++f->row_action; return 0;
            case WM_LBUTTONUP:     ++f->pick;       return 0;
            case WM_SETCURSOR:     ++f->own_setcursor; break;
            case WM_MOUSELEAVE:    ++f->own_leave;  return 0;
            case WM_CAPTURECHANGED: ++f->own_capchg; return 0;
            case WM_MOUSEWHEEL:    ++f->own_wheel; f->sy += 10; return 0;
            case WM_RBUTTONDOWN:   ++f->own_rbtn;   return 0;
            case WM_KEYDOWN:       ++f->own_key;    return 0;
            default: break;
        }
    }
    return DefWindowProcW(h, m, wp, lp);
}

inline LPARAM xy(int x, int y) {
    return MAKELPARAM(static_cast<int16_t>(x), static_cast<int16_t>(y));
}

inline void drain_queue() {
    MSG q{};
    for (int i = 0; i < 256 && PeekMessageW(&q, nullptr, 0, 0, PM_REMOVE); ++i) {}
}

// Standard input: Space down, no modifiers, focus nowhere, cursor inside the main region over `hit`.
inline PSP::TestInput input_for(HWND hit, bool space = true) {
    PSP::TestInput in{};
    in.use        = true;
    in.space      = space;
    in.focus_use  = true;
    in.focus      = nullptr;
    in.cursor_use = true;
    in.cursor     = POINT{ 200, 150 };
    in.point_use  = true;
    in.point_hwnd = hit;
    return in;
}

inline void reset_fake(Fake& f) {
    if (GetCapture()) ReleaseCapture();
    PSP::test_reset();
    drain_queue();
    const HWND h = f.hwnd, e = f.edit;
    f = Fake{};
    f.hwnd = h;
    f.edit = e;
}

inline MSG mk_msg(HWND h, UINT m, WPARAM wp = 0, LPARAM lp = 0) {
    MSG msg{};
    msg.hwnd = h;
    msg.message = m;
    msg.wParam = wp;
    msg.lParam = lp;
    msg.pt = POINT{ 300, 250 };
    return msg;
}

} // namespace panel_space_pan_tests

static int run_panel_space_pan_tests() {
    using namespace panel_space_pan_tests;
    std::printf("=== HOLD SPACE TO SCROLL (pan math, panel glue, popups, lifecycle, cursor, dllmain contract) ===\n");
    int fails = 0;
    auto chk = [&](bool cond, const char* m) {
        if (!cond) { std::printf("  [FAIL] PSP: %s\n", m); ++fails; }
    };
    auto group = [&](const char* name, int before) {
        if (fails == before) std::printf("  [PASS] %s\n", name);
    };

    // ======================= Pure state machine =======================
    {
        const int f0 = fails;
        chk(PanelSpacePanState::target_px(100, 300, 260, 500) == 140, "S1 drag up 40 px -> scroll +40");
        chk(PanelSpacePanState::target_px(100, 300, 340, 500) == 60,  "S2 drag down 40 px -> scroll -40");
        chk(PanelSpacePanState::target_px(10, 300, 400, 500) == 0,    "S3 clamp low");
        chk(PanelSpacePanState::target_px(490, 300, 100, 500) == 500, "S3 clamp high");
        {   // S4 overshoot the bottom by 80 px, then come back 10 px
            PanelSpacePanState st{};
            st.begin(0, POINT{ 0, 300 }, 0, 450);
            const POINT a = st.update(POINT{ 0, 220 }, 0, 450);
            const POINT b = st.update(POINT{ 0, 230 }, 0, 450);
            chk(a.y == 450, "S4 overshoot clamps to max");
            chk(b.y == 440, "S4 reversal re-anchored: max - 10 at once");
        }
        {   // S5 two axes, only Y clamps
            PanelSpacePanState st{};
            st.begin(0, POINT{ 100, 100 }, 50, 450);
            const POINT p = st.update(POINT{ 90, 80 }, 500, 450);
            chk(p.x == 60 && p.y == 450, "S5 x follows, y clamps");
            chk(st.anchor_pt.x == 100 && st.anchor_x == 50, "S5 X anchor untouched");
            chk(st.anchor_pt.y == 80 && st.anchor_y == 450, "S5 Y re-anchored");
        }
        {   // S5b X overshoot then reversal: re-anchored on X too
            PanelSpacePanState st{};
            st.begin(0, POINT{ 100, 100 }, 0, 0);
            const POINT a = st.update(POINT{ 50, 100 }, 20, 0);
            const POINT b = st.update(POINT{ 60, 100 }, 20, 0);
            chk(a.x == 20 && b.x == 10 && a.y == 0 && b.y == 0, "S5b X reversal moves content at once");
        }
        chk(PanelSpacePanState::to_units(10, 22) == 0 && PanelSpacePanState::to_units(11, 22) == 1 &&
            PanelSpacePanState::to_units(33, 22) == 2 && PanelSpacePanState::to_units(7, 1) == 7,
            "S6 to_units rounds to the nearest row");
        {   // S7 max shrinks between updates
            PanelSpacePanState st{};
            st.begin(0, POINT{ 0, 100 }, 0, 300);
            const POINT a = st.update(POINT{ 0, 50 }, 0, 500);
            const POINT b = st.update(POINT{ 0, 40 }, 0, 200);
            const POINT c = st.update(POINT{ 0, 900 }, 0, 0);
            chk(a.y == 350 && b.y == 200 && c.y == 0, "S7 shrinking max clamps, never negative");
        }
        group("S1-S7 pure pan math", f0);
    }

    // ======================= Fixture windows =======================
    wchar_t cls[96]{};
    std::swprintf(cls, 96, L"CSPTurboPanelSpacePanTest_%p", reinterpret_cast<const void*>(&fake_proc));
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_DBLCLKS;
    wc.lpfnWndProc   = &fake_proc;
    wc.hInstance     = GetModuleHandleW(nullptr);
    wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = cls;
    const bool cls_ok = RegisterClassExW(&wc) != 0;
    chk(cls_ok, "fixture class registered");

    Fake fk{};
    auto make_win = [&](Fake* f) -> HWND {
        HWND h = CreateWindowExW(WS_EX_TOOLWINDOW, cls, L"", WS_POPUP, 0, 0, 400, 300,
                                 nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (h && f) SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(f));
        return h;
    };
    fk.hwnd = make_win(&fk);
    fk.edit = fk.hwnd ? CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE, 10, 100, 80, 20, fk.hwnd,
                                        nullptr, GetModuleHandleW(nullptr), nullptr) : nullptr;
    HWND other = make_win(nullptr);
    chk(fk.hwnd != nullptr && fk.edit != nullptr && other != nullptr, "fixture windows created");
    if (!fk.hwnd || !fk.edit || !other) {
        if (fk.hwnd) DestroyWindow(fk.hwnd);
        if (other) DestroyWindow(other);
        if (cls_ok) UnregisterClassW(cls, GetModuleHandleW(nullptr));
        PSP::test_reset();
        return fails;
    }
    const HWND H = fk.hwnd;

    auto press = [&](int x, int y) { SendMessageW(H, WM_LBUTTONDOWN, MK_LBUTTON, xy(x, y)); };
    auto move  = [&](int x, int y, WPARAM wp = MK_LBUTTON) { SendMessageW(H, WM_MOUSEMOVE, wp, xy(x, y)); };
    auto up    = [&](int x, int y) { SendMessageW(H, WM_LBUTTONUP, 0, xy(x, y)); };

    // ======================= Glue, vertical =======================
    {
        const int f0 = fails;
        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        const bool cap_during = (GetCapture() == H);
        move(200, 210);
        chk(fk.sy == 40, "G1 drag up 40 px -> scroll_y +40");
        chk(cap_during, "G1 capture held during the pan");
        up(200, 210);
        chk(GetCapture() == nullptr, "G1 capture released after");
        chk(!PSP::test_is_dragging(H), "G1 drag ended on LMB up");

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        move(200, -2000);
        chk(fk.sy == fk.max_y, "G2 far drag clamps to max");
        move(200, 5000);
        chk(fk.sy == 0, "G2 far drag back clamps to 0");
        up(200, 5000);

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        chk(fk.checkbox == 0 && PSP::test_is_dragging(H), "G3 Space press never toggles the checkbox");
        up(200, 250);

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        SendMessageW(H, WM_LBUTTONDBLCLK, MK_LBUTTON, xy(200, 250));
        chk(fk.row_action == 0, "G4 Space double-click never runs the row action");
        up(200, 250);

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        move(200, 230);
        up(200, 230);
        chk(fk.pick == 0, "G5 LMB up after a pan is never a pick");

        reset_fake(fk);
        PSP::test_set_input(input_for(H, false));
        press(200, 250);
        chk(fk.checkbox == 1 && !PSP::test_is_dragging(H) && GetCapture() == nullptr, "G6 control: plain click passes");
        up(200, 250);
        chk(fk.pick == 1, "G6 control: plain release passes");

        reset_fake(fk);
        for (int k = 0; k < 3; ++k) {
            PSP::TestInput in = input_for(H);
            in.ctrl = (k == 0); in.shift = (k == 1); in.alt = (k == 2);
            PSP::test_set_input(in);
            press(200, 250);
            up(200, 250);
        }
        chk(fk.checkbox == 3 && fk.sy == 0, "G7 Ctrl/Shift/Alt + Space never pan (CSP zoom / rotate)");

        reset_fake(fk);
        fk.max_y = 0;
        PSP::test_set_input(input_for(H));
        {
            PanRegion r{}; r.viewport = RECT{ 0, 40, 386, 300 }; r.pos_y = &fk.sy; r.max_y = 0;
            PanHost hst{}; hst.regions = &r; hst.count = 1;
            chk(PSP::can_space_pan(H, POINT{ 200, 150 }, hst) == -1, "G8 can_space_pan == -1 when content fits");
        }
        SendMessageW(H, WM_SETCURSOR, reinterpret_cast<WPARAM>(H), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        press(200, 250);
        chk(fk.checkbox == 1 && fk.own_setcursor == 1, "G8 max == 0: click and cursor pass through");
        up(200, 250);

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(392, 200);
        up(392, 200);
        press(200, 10);
        up(200, 10);
        chk(fk.checkbox == 2 && fk.sy == 0, "G9 scrollbar strip and pinned strip keep their clicks");

        reset_fake(fk);
        fk.suppressed = true;
        PSP::test_set_input(input_for(H));
        press(200, 250);
        chk(fk.checkbox == 1 && !PSP::test_is_dragging(H), "G10 suppressed host never pans");
        up(200, 250);

        reset_fake(fk);
        {
            PSP::TestInput in = input_for(H);
            in.focus = fk.edit;
            PSP::test_set_input(in);
        }
        press(200, 250);
        chk(fk.checkbox == 1 && !PSP::test_is_dragging(H), "G11 focus in a text box: Space is typing, no pan");
        up(200, 250);

        reset_fake(fk);
        fk.flags = PSP::kRequireOwnFocus;
        {
            PSP::TestInput in = input_for(H);
            in.focus = other;
            PSP::test_set_input(in);
            press(200, 250);
            up(200, 250);
            chk(fk.checkbox == 1 && fk.sy == 0, "G12 kRequireOwnFocus: focus elsewhere -> no pan");
            in.focus = H;
            PSP::test_set_input(in);
            press(200, 250);
            chk(PSP::test_is_dragging(H) && fk.checkbox == 1, "G12 kRequireOwnFocus: own focus -> pan");
            up(200, 250);
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        {
            MSG kd = mk_msg(fk.edit, WM_KEYDOWN, VK_SPACE);
            PSP::on_ui_msg(&kd, true, false);
            chk(PSP::test_is_tainted(), "G13 Space key-down typed into a text box taints the hold");
            press(200, 250);
            up(200, 250);
            chk(fk.checkbox == 1 && fk.sy == 0, "G13 tainted hold never pans");
            MSG ku = mk_msg(fk.edit, WM_KEYUP, VK_SPACE);
            PSP::on_ui_msg(&ku, false, false);
            MSG kd2 = mk_msg(H, WM_KEYDOWN, VK_SPACE);
            PSP::on_ui_msg(&kd2, true, false);
            chk(!PSP::test_is_tainted(), "G13 key-up + fresh key-down clears the taint");
            press(200, 250);
            chk(PSP::test_is_dragging(H), "G13 fresh hold pans");
            up(200, 250);
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        {
            MSG kd = mk_msg(H, WM_KEYDOWN, VK_SPACE);
            PSP::on_ui_msg(&kd, true, true);
            press(200, 250);
            up(200, 250);
            chk(PSP::test_is_tainted() && fk.checkbox == 1 && fk.sy == 0, "G14 hotkey capture (key_reserved) hold never pans");
        }
        group("G1-G14 panel glue (press / drag / release, guards, taint)", f0);
    }

    // ======================= Horizontal and multi-region =======================
    {
        const int f0 = fails;
        reset_fake(fk);
        fk.mode = 1; fk.max_x = 300;
        PSP::test_set_input(input_for(H));
        press(200, 150);
        move(170, 150);
        up(170, 150);
        chk(fk.sx == 30, "H1 drag left 30 px -> scroll_x +30");

        reset_fake(fk);
        fk.mode = 2; fk.max_x = 10; fk.max_y = 500;
        PSP::test_set_input(input_for(H));
        press(200, 200);
        move(180, 170);
        up(180, 170);
        chk(fk.sx == 10 && fk.sy == 30, "H2 diagonal drag: each axis clamped on its own");

        reset_fake(fk);
        fk.mode = 3; fk.max_y = 500; fk.max_y2 = 500;
        PSP::test_set_input(input_for(H));
        press(300, 200);
        move(100, 160);
        up(100, 160);
        chk(fk.sy2 == 40 && fk.sy == 0, "H3 drag stays on the pressed region across panes");

        reset_fake(fk);
        fk.mode = 3; fk.max_y = 500; fk.max_y2 = 500;
        PSP::test_set_input(input_for(H));
        press(300, 200);
        fk.drop_second = true;
        move(300, 180);
        chk(!PSP::test_is_dragging(H) && GetCapture() == nullptr && !PSP::drag_active(),
            "H4 region vanished mid-drag: drag ends cleanly, capture released");
        up(300, 180);
        chk(fk.pick == 0, "H4 the release after an ended pan is still swallowed");

        reset_fake(fk);
        fk.mode = 4; fk.quantum_y = 22; fk.max_y = 10;
        PSP::test_set_input(input_for(H));
        press(200, 200);
        for (int i = 1; i <= 5; ++i) move(200, 200 - 5 * i);
        up(200, 175);
        chk(fk.sy == 1, "H5 row-quantized: 5 moves of 5 px advance one row");
        group("H1-H5 horizontal, two axes, multi-region, quantized rows", f0);
    }

    // ======================= Lifecycle and cleanup =======================
    {
        const int f0 = fails;
        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        PSP::test_set_input(input_for(H, false));       // Space released mid-drag
        move(200, 230);
        move(200, 220);
        chk(fk.sy == 30 && PSP::test_is_dragging(H), "L1 Space up mid-drag: pan continues until LMB up");
        up(200, 220);
        chk(fk.checkbox == 0 && fk.pick == 0 && !PSP::test_is_dragging(H), "L1 no click after the pan");

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        SendMessageW(H, WM_CAPTURECHANGED, 0, reinterpret_cast<LPARAM>(other));
        chk(!PSP::test_is_dragging(H) && fk.own_capchg == 1 && fk.ends == 1,
            "L2 capture stolen: drag ends, panel's own handler still runs, on_end once");
        ReleaseCapture();

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        SendMessageW(H, WM_CANCELMODE, 0, 0);
        chk(!PSP::test_is_dragging(H) && GetCapture() == nullptr, "L3 WM_CANCELMODE ends the drag");

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        SendMessageW(H, WM_KILLFOCUS, 0, 0);
        chk(!PSP::test_is_dragging(H) && GetCapture() == nullptr, "L4 WM_KILLFOCUS ends the drag");

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        move(200, 240, 0);
        chk(!PSP::test_is_dragging(H) && GetCapture() == nullptr, "L5 lost button-up: drag ends on the next move");

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        SendMessageW(H, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(-WHEEL_DELTA)), xy(200, 250));
        SendMessageW(H, WM_RBUTTONDOWN, MK_LBUTTON | MK_RBUTTON, xy(200, 250));
        chk(fk.own_wheel == 0 && fk.own_rbtn == 0 && fk.sy == 0, "L6 wheel / right button consumed mid-pan");
        up(200, 250);

        reset_fake(fk);
        {
            const int base = PSP::test_slot_count();
            Fake f2{};
            f2.hwnd = make_win(&f2);
            PSP::test_set_input(input_for(f2.hwnd));
            SendMessageW(f2.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, xy(200, 250));
            const bool dragging = PSP::test_is_dragging(f2.hwnd);
            DestroyWindow(f2.hwnd);
            chk(dragging && PSP::test_slot_count() == base && !PSP::drag_active() && GetCapture() == nullptr,
                "L7 DestroyWindow mid-drag: slot removed, no drag, no capture");
        }

        reset_fake(fk);
        {
            bool within = true, fresh_ok = true;
            for (int i = 0; i < PSP::kMaxSlots + 8; ++i) {
                Fake fi{};
                fi.hwnd = make_win(&fi);
                if (!fi.hwnd) { within = false; break; }
                PSP::test_set_input(input_for(fi.hwnd));
                if (PSP::test_is_dragging(fi.hwnd)) fresh_ok = false;
                SendMessageW(fi.hwnd, WM_MOUSEMOVE, 0, xy(5, 5));
                if ((i & 1) == 0) SendMessageW(fi.hwnd, WM_LBUTTONDOWN, MK_LBUTTON, xy(200, 250));
                if (PSP::test_slot_count() > PSP::kMaxSlots) within = false;
                DestroyWindow(fi.hwnd);
            }
            // Fill the table with live windows: extra ones are simply not tracked (never a crash or overflow).
            HWND live[PSP::kMaxSlots + 4]{};
            for (int i = 0; i < PSP::kMaxSlots + 4; ++i) {
                live[i] = make_win(nullptr);
                if (live[i]) SendMessageW(live[i], WM_MOUSEMOVE, 0, xy(5, 5));
                if (PSP::test_slot_count() > PSP::kMaxSlots) within = false;
            }
            for (HWND lh : live) if (lh) DestroyWindow(lh);
            chk(within && fresh_ok && !PSP::drag_active(), "L8 slot table bounded; recycled windows start clean");
            chk(PSP::test_slot_count() <= 1, "L8 destroyed windows leave the table");
        }

        reset_fake(fk);
        {
            PSP::test_set_input(input_for(H));
            const HCURSOR built_open = PSP::open_cur();
            press(200, 250);
            const bool was = PSP::drag_active();
            const bool owned = PSP::test_cursors_owned();
            PSP::shutdown();
            chk(was && GetCapture() == nullptr && PSP::cursor_override() == nullptr && !PSP::drag_active(),
                "L9 shutdown(): capture released, override cleared");
            ICONINFO ii{};
            const bool still_valid = owned && GetIconInfo(built_open, &ii) != FALSE;
            if (still_valid) { if (ii.hbmMask) DeleteObject(ii.hbmMask); if (ii.hbmColor) DeleteObject(ii.hbmColor); }
            chk(!still_valid, "L9 shutdown(): owned hand cursors destroyed");
            PSP::shutdown();
            chk(PSP::cursor_override() == nullptr && !PSP::drag_active(), "L9 second shutdown() is a no-op");
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        press(200, 250);
        move(200, 240);
        up(200, 240);
        press(200, 250);
        up(200, 250);
        chk(fk.begins == 2 && fk.ends == 2 && std::strcmp(fk.log, "BEBE") == 0, "L10 on_begin / on_end once per pan, in order");
        group("L1-L10 lifecycle and cleanup", f0);
    }

    // ======================= Cursor and dllmain contract =======================
    {
        const int f0 = fails;
        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        const LRESULT r = SendMessageW(H, WM_SETCURSOR, reinterpret_cast<WPARAM>(H), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        chk(r == TRUE && fk.own_setcursor == 0 && PSP::test_is_armed(H), "C1 Space over a scrollable region arms");
        chk(PSP::cursor_override() == PSP::open_cur() && PSP::open_cur() != nullptr, "C1 override == open hand");
        chk(fk.own_leave == 1, "C1 hover highlight cleared once (synthetic WM_MOUSELEAVE)");
        move(210, 150, 0);
        chk(fk.own_leave == 1 && PSP::test_is_armed(H), "C1 hover moves while armed are consumed, no second leave");

        press(200, 250);
        chk(PSP::cursor_override() == PSP::closed_cur(), "C2 dragging -> closed hand");
        up(200, 250);
        chk(PSP::cursor_override() == PSP::open_cur(), "C2 release with Space still down -> open hand");
        PSP::test_set_input(input_for(H, false));
        SendMessageW(H, WM_SETCURSOR, reinterpret_cast<WPARAM>(H), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        chk(PSP::cursor_override() == nullptr && !PSP::test_is_armed(H), "C2 Space up -> override cleared, panel cursor back");

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        SendMessageW(H, WM_MOUSEMOVE, 0, xy(5, 5));                  // register
        {
            const int before = fk.setcursor_seen;
            MSG kd = mk_msg(H, WM_KEYDOWN, VK_SPACE);
            PSP::on_ui_msg(&kd, true, false);
            const int after_edge = fk.setcursor_seen;
            PSP::on_ui_msg(&kd, true, false);                        // auto-repeat
            PSP::on_ui_msg(&kd, true, false);
            chk(after_edge - before == 1 && fk.setcursor_seen == after_edge,
                "C3 one synthetic WM_SETCURSOR per Space edge, none on auto-repeat");
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        SendMessageW(H, WM_MOUSEMOVE, 0, xy(5, 5));
        {
            MSG mm = mk_msg(other, WM_MOUSEMOVE);
            chk(!PSP::on_ui_msg(&mm, false, false), "C4 idle: on_ui_msg returns false");
            MSG ld = mk_msg(H, WM_LBUTTONDOWN, MK_LBUTTON);
            chk(PSP::on_ui_msg(&ld, true, false), "C4 owned LMB press: Space masked");
            press(200, 250);
            MSG mv = mk_msg(H, WM_MOUSEMOVE, MK_LBUTTON);
            chk(PSP::on_ui_msg(&mv, true, false), "C4 masked while dragging");
            MSG lu = mk_msg(H, WM_LBUTTONUP);
            PSP::on_ui_msg(&lu, true, false);
            up(200, 250);
            chk(!PSP::on_ui_msg(&mv, true, false), "C4 unmasked after the matching LMB up");
            MSG lo = mk_msg(other, WM_LBUTTONDOWN, MK_LBUTTON);
            chk(!PSP::on_ui_msg(&lo, true, false), "C4 press on a non-Turbo window is never masked");
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        SendMessageW(H, WM_MOUSEMOVE, 0, xy(5, 5));
        {
            MSG le = mk_msg(fk.edit, WM_LBUTTONDOWN, MK_LBUTTON);
            PSP::on_ui_msg(&le, true, false);
            chk(PSP::lmb_owned_by_panel(), "C5 press on a child EDIT of a registered panel is panel-owned");
        }

        {
            POINT hot1{}, hot2{};
            HCURSOR c1 = PSP::build_hand_cursor(false, 1, 32, &hot1);
            HCURSOR c2 = PSP::build_hand_cursor(true, 2, 64, &hot2);
            ICONINFO i1{}, i2{};
            const bool g1 = c1 && GetIconInfo(c1, &i1);
            const bool g2 = c2 && GetIconInfo(c2, &i2);
            chk(g1 && i1.xHotspot == 16u && i1.yHotspot == 16u && hot1.x == 16, "C6 scale 1: hotspot at the glyph centre");
            chk(g2 && i2.xHotspot == 32u && i2.yHotspot == 32u && hot2.x == 32, "C6 scale 2: hotspot at the glyph centre");
            if (g1) { if (i1.hbmMask) DeleteObject(i1.hbmMask); if (i1.hbmColor) DeleteObject(i1.hbmColor); }
            if (g2) { if (i2.hbmMask) DeleteObject(i2.hbmMask); if (i2.hbmColor) DeleteObject(i2.hbmColor); }
            if (c1) DestroyCursor(c1);
            if (c2) DestroyCursor(c2);
            bool rows_ok = true;
            for (int k = 0; k < 2; ++k) {
                const char* const* g = PSP::glyph_rows(k == 1);
                for (int y = 0; y < 16; ++y) rows_ok = rows_ok && std::strlen(g[y]) == 16u;
            }
            chk(rows_ok, "C6 glyph tables are 16 x 16");
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H, false));
        SendMessageW(H, WM_MOUSEMOVE, 0, xy(5, 5));
        {
            const uint64_t probes = g_csp_text_input_probe_calls.load();
            bool all_false = true;
            for (int i = 0; i < 10000; ++i) all_false = all_false && !PSP::wants(H, WM_MOUSEMOVE);
            for (int i = 0; i < 200; ++i) SendMessageW(H, WM_MOUSEMOVE, 0, xy(10 + (i & 63), 60));
            chk(all_false, "C7 Space up: wants() false on every hover move");
            chk(g_csp_text_input_probe_calls.load() == probes, "C7 no text-input class probe on the hover path");
        }
        group("C1-C7 cursor and dllmain contract", f0);
    }

    // ======================= Child forwarding + focused-panel key edges =======================
    {
        const int f0 = fails;
        reset_fake(fk);
        PSP::test_set_input(input_for(H));
        {
            LRESULT out = 0;
            const bool fwd = PSP::child_forward(fk.edit, H, WM_LBUTTONDOWN, MK_LBUTTON, xy(5, 5), out);
            chk(fwd && PSP::test_is_dragging(H) && fk.checkbox == 0 && GetFocus() != fk.edit,
                "F1 Space + press on an unfocused EDIT pans the panel");
            up(15, 105);
        }

        reset_fake(fk);
        {
            PSP::TestInput in = input_for(H);
            in.focus = fk.edit;
            PSP::test_set_input(in);
            LRESULT out = 0;
            const bool fwd = PSP::child_forward(fk.edit, H, WM_LBUTTONDOWN, MK_LBUTTON, xy(5, 5), out);
            chk(!fwd && !PSP::test_is_dragging(H) && fk.checkbox == 0, "F2 focused EDIT keeps its press (not forwarded)");
        }

        reset_fake(fk);
        PSP::test_set_input(input_for(H, false));
        {
            LRESULT out = 0;
            const bool fwd = PSP::child_forward(fk.edit, H, WM_LBUTTONDOWN, MK_LBUTTON, xy(5, 5), out);
            chk(!fwd && fk.checkbox == 0 && !PSP::test_is_dragging(H), "F3 no Space: not forwarded");
        }

        reset_fake(fk);
        {
            PSP::TestInput in = input_for(H);
            in.focus = H;
            PSP::test_set_input(in);
            SendMessageW(H, WM_MOUSEMOVE, 0, xy(5, 5));
            SendMessageW(H, WM_KEYDOWN, VK_SPACE, 0);
            chk(PSP::test_is_armed(H) && fk.own_key == 0, "K1 focused panel: Space key-down arms at once and is consumed");
            SendMessageW(H, WM_KEYDOWN, VK_SPACE, 0x40000000);   // auto-repeat
            chk(fk.own_key == 0, "K1 auto-repeat consumed while armed");
            in.space = false;
            PSP::test_set_input(in);
            SendMessageW(H, WM_KEYUP, VK_SPACE, 0);
            chk(!PSP::test_is_armed(H) && PSP::cursor_override() == nullptr, "K2 Space key-up disarms");
            SendMessageW(H, WM_KEYDOWN, 'A', 0);
            chk(fk.own_key == 1, "K3 other keys always reach the panel");
        }
        // K4: plain_space_held guards pinned header controls against accidental Space+click toggle
        {
            reset_fake(fk);
            PSP::TestInput in = input_for(H, true);
            PSP::test_set_input(in);
            chk(PSP::plain_space_held(H, false), "K4a plain Space held returns true");
            chk(!PSP::plain_space_held(H, true), "K4b suppressed returns false");
            in.ctrl = true;
            PSP::test_set_input(in);
            chk(!PSP::plain_space_held(H, false), "K4c Ctrl+Space returns false");
            in.ctrl = false;
            in.focus = fk.edit;
            PSP::test_set_input(in);
            chk(!PSP::plain_space_held(H, false), "K4d EDIT focus returns false");
            in.focus = H;
            in.space = false;
            PSP::test_set_input(in);
            chk(!PSP::plain_space_held(H, false), "K4e Space up returns false");
        }
        group("F1-F3 child forwarding, K1-K4 focused-panel key edges & header guard", f0);
    }

    // ======================= Cleanup =======================
    PSP::shutdown();
    PSP::test_reset();
    drain_queue();
    DestroyWindow(other);
    DestroyWindow(fk.hwnd);
    chk(PSP::test_slot_count() == 0, "cleanup: no slot left behind");
    if (cls_ok) chk(UnregisterClassW(cls, GetModuleHandleW(nullptr)) != FALSE, "cleanup: fixture class unregistered");
    if (fails == 0) std::printf("  [PASS] ABI lock + cleanup\n");
    return fails;
}
