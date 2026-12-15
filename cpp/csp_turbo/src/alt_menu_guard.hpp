#pragma once

// ============================================================================
// CSP-Turbo Feature: Disable Alt Menu Row Activation (experimental)
// ============================================================================
// Tapping and releasing Alt on its own (for example after an Alt eyedropper
// pick, an Alt+drag brush resize, a Shift+Alt angle snap, or an Alt+click on a
// timeline folder) activates Clip Studio Paint's custom top menu row
// (PWMenuBar: File, Edit, Story, Animation, Layer, ...) and can also leave
// Windows waiting in keyboard menu mode so the next shortcut keystroke is
// eaten. This guard stops both CSP's own menu-row activation and the stray
// Windows SC_KEYMENU loop without touching any Alt modifier or shortcut.
//
// Verified against CLIPStudioPaint.exe 5.2.1.0 (SHA-256 7bc7853a...dab7),
// read-only disassembly + live memory inspection:
//
//   * CSP has no native Win32 HMENU menu bar (GetMenu(main_hwnd) == 0).
//     File / Edit / ... is Planeswalker::PWMenuBar owned by the main PWWindow
//     at +0x288/+0x290.
//   * PreTranslateMessage (0x1B3FA20) maps VK_MENU to CSP key codes 0x67/0x68
//     (Left/Right Alt), arms [g_key_mgr + 0xF8] = 1 on clean Alt down, and
//     invokes [g_key_mgr + 0x48] -> 0x1AA8D10 -> PWApp_SetAltMenuUnderline
//     (0x1A35230) -> PWMenuBar::SetAltUnderline (0x1AFE0A0) to show/hide menu
//     underlines.
//   * KeyDispatch (0x1AAA280, called via [g_key_mgr + 0x40] -> 0x1AAA830)
//     first resolves CSP shortcuts; only when no shortcut matched and
//     [g_key_mgr + 0xF8] is armed does it call PWApp_ActivateMenuBarByAlt
//     (0x1A36590), its sole two call sites in the entire binary:
//       - 0x1AAA763: ch = mnemonic wchar (unbound Alt+<letter>)
//       - 0x1AAA792: ch = 0 (bare Alt tap release)
//     0x1A36590 is the sole caller of PWMenuBar::ActivateByKeyboard (0x1AFDE90).
//   * Returning 1 from PWApp_ActivateMenuBarByAlt (0x1A36590) tells
//     PreTranslateMessage the Alt tap/mnemonic was handled so neither CSP's
//     PWMenuBar activates nor DefWindowProcW receives WM_SYSKEYUP/WM_SYSCHAR,
//     while PreTranslateMessage (0x1B3FDA2..0x1B3FF6B) still clears CSP's
//     internal Alt modifier globals and [g_key_mgr + 0xF8/+0xFC].
//   * Belt-and-suspenders: filter() in detour_pretranslate_msg also drops any
//     stray WM_SYSCOMMAND(SC_KEYMENU) posted after bare Alt release or unbound
//     Alt+<letter>. F10, Alt+Space, Alt+'-', Alt+F4, Alt+Tab, Alt eyedropper,
//     Ctrl+Alt / Shift+Alt shortcuts, and mouse/stylus clicks on the menu row
//     all remain untouched. Stock Mode or setting OFF passes everything stock.
// ============================================================================

#include <windows.h>
#include <atomic>
#include <cstdint>

namespace csp_turbo {

class AltMenuGuard {
public:
    // An Alt key-up arms the SC_KEYMENU fallback guard for this long; the posted message
    // normally arrives within the same message-loop turn, so this only bounds a stale arm.
    static constexpr uint64_t kArmWindowMs = 1000ULL;

    // Hook decision for PWApp_ActivateMenuBarByAlt (0x1A36590):
    // Returns true when CSP's PWMenuBar activation must be suppressed (detour returns 1).
    bool should_suppress_csp_menubar(uint16_t ch, bool live_on, bool enabled) noexcept {
        if (!live_on || !enabled) {
            passed_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (ch == 0u) {
            armed_ms_.store(0ULL, std::memory_order_relaxed);
            suppressed_csp_bare_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        if (is_mnemonic_char(static_cast<wchar_t>(ch))) {
            armed_ms_.store(0ULL, std::memory_order_relaxed);
            suppressed_csp_mnemonic_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        passed_.fetch_add(1, std::memory_order_relaxed);       // Alt+Space / Alt+'-'
        return false;
    }

    // Hook decision for PWApp_SetAltMenuUnderline (0x1A35230):
    // Suppresses showing Alt underlines (show != 0) when enabled; always lets show == 0
    // pass through so any pre-existing underline clears cleanly when toggled on.
    bool should_suppress_csp_underline(int32_t show, bool live_on, bool enabled) noexcept {
        if (!live_on || !enabled || show == 0) return false;
        suppressed_underline_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Observes msg in PreTranslateMessage and returns true when a stray Windows SC_KEYMENU must be swallowed.
    bool filter(UINT m, WPARAM wp, LPARAM lp, uint64_t now_ms, bool live_on, bool enabled) noexcept {
        switch (m) {
            case WM_KEYUP:
            case WM_SYSKEYUP:
                if (is_alt_vk(wp)) {
                    armed_ms_.store(now_ms ? now_ms : 1ULL, std::memory_order_relaxed);
                } else {
                    armed_ms_.store(0ULL, std::memory_order_relaxed);   // F10 and any other key-up: stock
                }
                return false;
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN:
                if (!is_alt_vk(wp)) armed_ms_.store(0ULL, std::memory_order_relaxed);
                return false;
            case WM_LBUTTONDOWN:
            case WM_RBUTTONDOWN:
            case WM_MBUTTONDOWN:
            case WM_NCLBUTTONDOWN:
            case WM_NCRBUTTONDOWN:
            case 0x0246u: /*WM_POINTERDOWN*/
                armed_ms_.store(0ULL, std::memory_order_relaxed);
                return false;
            case WM_SYSCOMMAND:
                break;
            default:
                return false;
        }
        if ((wp & 0xFFF0u) != SC_KEYMENU) return false;
        if (!live_on || !enabled) {
            armed_ms_.store(0ULL, std::memory_order_relaxed);
            passed_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (lp == 0) {
            const uint64_t armed = armed_ms_.exchange(0ULL, std::memory_order_relaxed);
            if (armed != 0ULL && now_ms >= armed && now_ms - armed <= kArmWindowMs) {
                suppressed_bare_.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
            passed_.fetch_add(1, std::memory_order_relaxed);   // F10 or a programmatic SC_KEYMENU
            return false;
        }
        const wchar_t ch = static_cast<wchar_t>(static_cast<uint32_t>(lp) & 0xFFFFu);
        if (is_mnemonic_char(ch)) {
            armed_ms_.store(0ULL, std::memory_order_relaxed);
            suppressed_mnemonic_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        passed_.fetch_add(1, std::memory_order_relaxed);       // Alt+Space window menu, Alt+'-'
        return false;
    }

    // Stock Mode / setting OFF transitions: drop any pending arm.
    void reset() noexcept { armed_ms_.store(0ULL, std::memory_order_relaxed); }

    void set_hook_active(bool menubar_active, bool underline_active) noexcept {
        menubar_hook_active_.store(menubar_active ? 1u : 0u, std::memory_order_relaxed);
        underline_hook_active_.store(underline_active ? 1u : 0u, std::memory_order_relaxed);
    }

    bool     armed() const noexcept { return armed_ms_.load(std::memory_order_relaxed) != 0ULL; }
    uint32_t menubar_hook_active() const noexcept { return menubar_hook_active_.load(std::memory_order_relaxed); }
    uint32_t underline_hook_active() const noexcept { return underline_hook_active_.load(std::memory_order_relaxed); }
    uint64_t suppressed_csp_bare() const noexcept { return suppressed_csp_bare_.load(std::memory_order_relaxed); }
    uint64_t suppressed_csp_mnemonic() const noexcept { return suppressed_csp_mnemonic_.load(std::memory_order_relaxed); }
    uint64_t suppressed_underline() const noexcept { return suppressed_underline_.load(std::memory_order_relaxed); }
    uint64_t suppressed_bare() const noexcept { return suppressed_bare_.load(std::memory_order_relaxed); }
    uint64_t suppressed_mnemonic() const noexcept { return suppressed_mnemonic_.load(std::memory_order_relaxed); }
    uint64_t passed() const noexcept { return passed_.load(std::memory_order_relaxed); }

    static constexpr bool is_alt_vk(WPARAM vk) noexcept {
        return vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
    }
    // Letters, digits and punctuation a menu mnemonic can use. Space ('window menu') and '-'
    // (MDI child window menu) are Windows' own system-menu keys and stay stock.
    static constexpr bool is_mnemonic_char(wchar_t ch) noexcept {
        return ch > L' ' && ch != L'-' && ch != 0x7Fu;
    }

private:
    std::atomic<uint64_t> armed_ms_{0};
    std::atomic<uint32_t> menubar_hook_active_{0};
    std::atomic<uint32_t> underline_hook_active_{0};
    std::atomic<uint64_t> suppressed_csp_bare_{0};
    std::atomic<uint64_t> suppressed_csp_mnemonic_{0};
    std::atomic<uint64_t> suppressed_underline_{0};
    std::atomic<uint64_t> suppressed_bare_{0};
    std::atomic<uint64_t> suppressed_mnemonic_{0};
    std::atomic<uint64_t> passed_{0};
};

} // namespace csp_turbo
