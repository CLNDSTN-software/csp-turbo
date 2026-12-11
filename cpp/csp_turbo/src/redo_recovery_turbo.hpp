#pragma once

#include "auto_tool_switch.hpp"
#include "config_and_stats.hpp"
#include "csp_native_palette_host.hpp"
#include "csp_theme.hpp"
#include "turbo_sounds.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 9 (v3.5.30, Experimental): Redo Recovery (Bidirectional Undo Tree)
//
// Verified against CLIPStudioPaint.exe (SHA-256 6a80a8ff..., ImageBase 0x140000000):
//   Hooks (3 clean 15B inline hooks, 0 IAT slots):
//     1. PWDoCommandStack::EraseRange @ RVA 0x1D4EC70 (15B, 0 RIP-rel)
//        - Intercepts 100% of redo-tail erasures (Push + ClearRedo) BEFORE CSP
//          unlinks & releases boost::shared_ptr<PWDoCommand> entries.
//     2. PWCanvasModel::~PWCanvasModel body @ RVA 0x29BBEA0 (15B, 0 RIP-rel)
//        - Immediately purges & releases all retained commands for a closing doc.
//     3. PWDoCommandStack::~PWDoCommandStack @ RVA 0x554AC0 (15B, 0 RIP-rel)
//        - Safety net purge if a stack is destroyed independently.
//
//   Direct UI-thread CSP calls (verified via dumpbin):
//     - PWUndoModel::GetStack          @ RVA 0x1BCEE40
//     - PWUndoModel::UndoCount         @ RVA 0x1BD1430
//     - PWUndoModel::RedoCount         @ RVA 0x1BD08D0
//     - PWDoCommandStack::ListInsertBefore @ RVA 0x19C60A0
//     - PWUndoModel::NotifyBatch       @ RVA 0x1BD0E80 (via existing trampoline)
//     - PWCanvasModel vtable           @ RVA 0x460BC40
//
//   Exact PWDoCommandStack layout (0x68 bytes):
//     +0x00: PWDoCommandListNode* list_head (sentinel)
//     +0x08: uint64_t             list_size
//     +0x10: int32_t              max_undo_count
//     +0x18: PWDoCommandListNode* last_iter
//     +0x20: PWDoCommandListNode* cursor (points to NEXT REDO node)
//     +0x58: void*                owner_px (PWCanvasModel* for real documents)
//     +0x60: void*                owner_pn (sp_counted_base*)
//
//   Exact PWDoCommandListNode layout (0x20 bytes):
//     +0x00: next, +0x08: prev, +0x10: cmd_px, +0x18: cmd_pn
// ============================================================================

struct PWDoCommandListNode {
    PWDoCommandListNode* next;   // +0x00
    PWDoCommandListNode* prev;   // +0x08
    void*                cmd_px; // +0x10
    void*                cmd_pn; // +0x18
};

using StackEraseRangeFn    = void*(__fastcall*)(void* stack, void* out_iter, PWDoCommandListNode* first, PWDoCommandListNode* last);
using StackDtorFn          = void*(__fastcall*)(void* stack, uint32_t flags);
using CanvasModelDtorFn    = void(__fastcall*)(void* canvas_model);
using UndoGetStackFn       = BoostSharedPtr*(__fastcall*)(void* undo_model, BoostSharedPtr* out_sp);
using UndoStepCountFn      = void(__fastcall*)(void* undo_model, int32_t count);
using StackListInsertFn    = PWDoCommandListNode*(__fastcall*)(void* stack, PWDoCommandListNode* where_node, const BoostSharedPtr* sp_cmd);
using UndoNotifyBatchRawFn = void(__fastcall*)(void* undo_model, int32_t op_type, void* vec_sp);

struct ParsedRedoHotkey {
    bool     ctrl  = true;
    bool     shift = true;
    bool     alt   = true;
    uint32_t vk    = 'Z';
};

inline ParsedRedoHotkey parse_redo_hotkey(const wchar_t* s) noexcept {
    ParsedRedoHotkey hk{};
    if (!s || !s[0]) return hk;

    bool has_ctrl  = false;
    bool has_shift = false;
    bool has_alt   = false;
    uint32_t vk    = 0;

    std::wstring cur;
    auto flush_tok = [&]() {
        // trim spaces
        size_t b = 0;
        while (b < cur.size() && cur[b] == L' ') ++b;
        size_t e = cur.size();
        while (e > b && cur[e - 1] == L' ') --e;
        if (e <= b) { cur.clear(); return; }
        std::wstring t = cur.substr(b, e - b);
        for (auto& ch : t) {
            if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
        if (t == L"CTRL" || t == L"CONTROL")      has_ctrl  = true;
        else if (t == L"SHIFT")                   has_shift = true;
        else if (t == L"ALT" || t == L"MENU")     has_alt   = true;
        else if (t.size() == 1 && t[0] >= L'A' && t[0] <= L'Z') vk = static_cast<uint32_t>(t[0]);
        else if (t.size() == 1 && t[0] >= L'0' && t[0] <= L'9') vk = static_cast<uint32_t>(t[0]);
        else if (t.size() >= 2 && t[0] == L'F') {
            int fn = _wtoi(t.c_str() + 1);
            if (fn >= 1 && fn <= 24) vk = static_cast<uint32_t>(VK_F1 + fn - 1);
        } else if (t == L"INSERT" || t == L"INS") vk = VK_INSERT;
        else if (t == L"HOME")                    vk = VK_HOME;
        else if (t == L"END")                     vk = VK_END;
        else if (t == L"PGUP" || t == L"PAGEUP")  vk = VK_PRIOR;
        else if (t == L"PGDN" || t == L"PAGEDOWN")vk = VK_NEXT;
        else if (t == L"BACKSPACE" || t == L"BS") vk = VK_BACK;
        cur.clear();
    };

    for (const wchar_t* p = s; *p; ++p) {
        if (*p == L'+') flush_tok();
        else cur.push_back(*p);
    }
    flush_tok();

    if (vk != 0) {
        hk.ctrl  = has_ctrl;
        hk.shift = has_shift;
        hk.alt   = has_alt;
        hk.vk    = vk;
    }
    return hk;
}

class RedoRecoveryEngine {
public:
    enum ActionMode : uint32_t {
        kActionStepOne     = 0, // Undo to S, restore redo stack, apply 1 step
        kActionApplyAll    = 1, // Undo to S, restore redo stack, jump to branch tip (default)
        kActionQueueOnly   = 2, // Undo to S, restore redo stack only (stay at S)
        kActionPickerPopup = 3, // Always show compact popup picker
    };

    enum MultiMode : uint32_t {
        kMultiCycle        = 0, // Cycle through archived branches newest->older
        kMultiPickerIf2    = 1, // Auto-restore if 1 branch, picker if 2+
        kMultiLatestOnly   = 2, // Simple A/B toggle with latest branch only
    };

    struct SavedBranch {
        uint64_t                    id               = 0;
        void*                       branch_point_cmd = nullptr; // nullptr == bottom of stack
        std::vector<BoostSharedPtr> commands;
        std::vector<std::wstring>   step_names;
        uint64_t                    saved_tick_ms    = 0;
        std::wstring                summary_label;
    };

    void init(uint8_t* exe_base) noexcept {
        exe_base_           = exe_base;
        canvas_vtable_va_   = reinterpret_cast<uint64_t>(g_sym_table.vtable_ptr("PWCanvasModel"));
        fn_get_stack_       = g_sym_table.helper_fn<UndoGetStackFn>("PWUndoModel::GetStack");
        fn_undo_count_      = g_sym_table.helper_fn<UndoStepCountFn>("PWUndoModel::UndoCount");
        fn_redo_count_      = g_sym_table.helper_fn<UndoStepCountFn>("PWUndoModel::RedoCount");
        fn_list_insert_     = g_sym_table.helper_fn<StackListInsertFn>("PWDoCommandStack::ListInsertBefore");
        configure_palette_host(exe_base);
    }

    bool register_native_palette_before_workspace(void* ur_app) noexcept {
        configure_palette_host(exe_base_);
        return palette_host_.register_native_palette_before_workspace(ur_app);
    }

    void on_after_first_workspace_applied() noexcept {
        palette_host_.on_after_first_workspace_applied();
    }

    void sync_if_native_ready() noexcept {
        palette_host_.sync_if_native_ready();
    }

    void rebind_palette_symbols(uint8_t* exe_base) noexcept {
        configure_palette_host(exe_base);
        palette_host_.hot_upgrade_from_env();
    }

    bool get_docked_clip_rect(HWND target_hwnd, RECT& out_rc) const noexcept {
        return palette_host_.get_docked_clip_rect(target_hwnd, out_rc);
    }

    void flush_pending_resize_paint(HWND blit_hwnd) noexcept {
        palette_host_.flush_pending_resize_paint(blit_hwnd);
    }

    void show_native_palette(HWND owner_hwnd, const TurboConfigExt* ext) noexcept {
        if (ext) live_ext_ptr_ = ext;
        palette_host_.show_or_focus(owner_hwnd);
        invalidate_palette_ui();
    }

    void bind_live_ext_ptr(const TurboConfigExt* ext) noexcept {
        live_ext_ptr_ = ext;
    }

    void bind_trampolines(
        StackEraseRangeFn    orig_erase,
        UndoNotifyBatchRawFn orig_notify_batch
    ) noexcept {
        orig_erase_range_  = orig_erase;
        orig_notify_batch_ = orig_notify_batch;
    }

    void note_active_canvas_model(void* model) noexcept {
        if (!model || !is_canvas_model_seh(model)) return;
        active_model_.store(model, std::memory_order_release);
    }

    void note_canvas_hwnd(HWND hwnd) noexcept {
        if (hwnd && IsWindow(hwnd)) {
            canvas_hwnd_.store(hwnd, std::memory_order_release);
        }
    }

    bool force_notify_active_model() noexcept {
        void* model = active_model_.load(std::memory_order_acquire);
        if (!model || !orig_notify_batch_ || !is_canvas_model_seh(model)) return false;
        __try {
            struct EmptyVec { void* a = nullptr; void* b = nullptr; void* c = nullptr; } ev{};
            orig_notify_batch_(model, 3, &ev);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void set_suppress_capture(bool suppress) noexcept {
        suppress_capture_.store(suppress, std::memory_order_release);
    }

    // Called BEFORE PWDoCommandStack::EraseRange unlinks & frees [first, last).
    void on_erase_range_pre(
        void*                 stack,
        PWDoCommandListNode*  first,
        PWDoCommandListNode*  last,
        bool                  turbo_enabled,
        const TurboConfigExt& ext
    ) noexcept {
        if (!turbo_enabled || !ext.feature_redo_recovery) return;
        if (suppress_capture_.load(std::memory_order_acquire)) return;
        if (tls_in_internal_splice()) return;
        if (!stack || !first || !last || first == last) return;

        void* canvas_model = nullptr;
        PWDoCommandListNode* list_head = nullptr;
        if (!inspect_stack_owner_seh(stack, canvas_model, list_head)) return;
        if (!canvas_model || !list_head) return;

        // Only archive redo-tail truncation: [cursor .. list_head)
        if (last != list_head) return;

        active_model_.store(canvas_model, std::memory_order_release);

        SavedBranch br{};
        if (!capture_range_seh(first, last, list_head, br)) return;
        if (br.commands.empty()) return;

        std::lock_guard<std::mutex> lk(mu_);
        br.id            = ++next_branch_id_;
        br.saved_tick_ms = GetTickCount64();
        br.summary_label = format_branch_summary(br.step_names);

        auto& doc = docs_[canvas_model];
        doc.last_stack = stack;
        stack_to_model_[stack] = canvas_model;

        // Deduplicate if identical head+count already archived at same branch point
        for (auto it = doc.branches.begin(); it != doc.branches.end(); ++it) {
            if (it->branch_point_cmd == br.branch_point_cmd &&
                it->commands.size() == br.commands.size() &&
                !it->commands.empty() &&
                it->commands[0].ptr == br.commands[0].ptr) {
                release_branch_commands(*it);
                doc.branches.erase(it);
                break;
            }
        }

        doc.branches.insert(doc.branches.begin(), std::move(br));
        enforce_limits_locked(doc, ext);
        invalidate_palette_ui();
    }

    void on_canvas_dtor(void* canvas_model) noexcept {
        if (!canvas_model) return;
        std::vector<SavedBranch> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            void* exp = canvas_model;
            active_model_.compare_exchange_strong(exp, nullptr, std::memory_order_acq_rel);
            auto it = docs_.find(canvas_model);
            if (it != docs_.end()) {
                if (it->second.last_stack) {
                    stack_to_model_.erase(it->second.last_stack);
                }
                to_release.swap(it->second.branches);
                docs_.erase(it);
            }
        }
        for (auto& br : to_release) {
            release_branch_commands(br);
        }
    }

    void on_stack_dtor(void* stack) noexcept {
        if (!stack) return;
        std::vector<SavedBranch> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto sit = stack_to_model_.find(stack);
            if (sit != stack_to_model_.end()) {
                void* model = sit->second;
                stack_to_model_.erase(sit);
                auto dit = docs_.find(model);
                if (dit != docs_.end() && dit->second.last_stack == stack) {
                    to_release.swap(dit->second.branches);
                    docs_.erase(dit);
                }
            }
        }
        for (auto& br : to_release) {
            release_branch_commands(br);
        }
    }

    void shutdown_release_all() noexcept {
        palette_host_.shutdown();
        std::vector<SavedBranch> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            active_model_.store(nullptr, std::memory_order_release);
            for (auto& kv : docs_) {
                for (auto& br : kv.second.branches) {
                    to_release.push_back(std::move(br));
                }
            }
            docs_.clear();
            stack_to_model_.clear();
        }
        for (auto& br : to_release) {
            release_branch_commands(br);
        }
    }

    // Intercept configured hotkey (default Ctrl+Shift+Alt+Z) directly on CSP's UI thread!
    bool handle_pretranslate_msg(
        MSG*                  msg,
        bool                  turbo_enabled,
        const TurboConfigExt& ext,
        HWND                  owner_hwnd
    ) noexcept {
        if (!msg || !turbo_enabled || !ext.feature_redo_recovery) return false;
        if (msg->message != WM_KEYDOWN && msg->message != WM_SYSKEYDOWN) return false;
        // Ignore auto-repeat so holding the key doesn't flicker branches
        if ((msg->lParam & (1LL << 30)) != 0) return false;

        const ParsedRedoHotkey hk = parse_redo_hotkey(ext.redo_recovery_hotkey);
        if (static_cast<uint32_t>(msg->wParam) != hk.vk) return false;

        const bool ctrl_down  = ((GetKeyState(VK_CONTROL) & 0x8000) != 0);
        const bool shift_down = ((GetKeyState(VK_SHIFT)   & 0x8000) != 0);
        const bool alt_down   = ((GetKeyState(VK_MENU)    & 0x8000) != 0);
        if (ctrl_down != hk.ctrl || shift_down != hk.shift || alt_down != hk.alt) return false;

        trigger_recovery_on_ui_thread(ext, owner_hwnd, false);
        return true;
    }

    // Callable both from hotkey and from the Experimental tab's "Recover Overwritten Redo" button!
    bool trigger_recovery_on_ui_thread(
        const TurboConfigExt& ext,
        HWND                  owner_hwnd,
        bool                  force_picker
    ) noexcept {
        if (!ext.feature_redo_recovery) return false;
        if (!fn_get_stack_ || !fn_undo_count_ || !fn_redo_count_ || !fn_list_insert_ || !orig_erase_range_) {
            show_hud_toast(L"Redo Recovery unavailable (hooks missing)", ext);
            return false;
        }

        void* model = active_model_.load(std::memory_order_acquire);
        if (!model || !is_canvas_model_seh(model)) {
            show_hud_toast(L"No active canvas history yet", ext);
            return false;
        }

        BoostSharedPtr sp_stack{ nullptr, nullptr };
        if (!acquire_live_stack_seh(model, sp_stack) || !sp_stack.ptr) {
            show_hud_toast(L"Undo stack busy or unavailable", ext);
            return false;
        }
        struct StackGuard {
            BoostSharedPtr& sp;
            ~StackGuard() noexcept { release_sp_seh(sp); }
        } stack_guard{ sp_stack };

        // Make sure we're not inside a temporary undo group transaction (owner_px must == model)
        void* owner_px = nullptr;
        PWDoCommandListNode* list_head = nullptr;
        if (!inspect_stack_owner_seh(sp_stack.ptr, owner_px, list_head) || owner_px != model || !list_head) {
            show_hud_toast(L"Finish current stroke before recovering redo", ext);
            return false;
        }

        // Prune unreachable branches whose branch point was already evicted by max_undo_count
        std::vector<BranchPreview> previews;
        {
            std::vector<SavedBranch> pruned;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto dit = docs_.find(model);
                if (dit != docs_.end()) {
                    auto& vec = dit->second.branches;
                    for (auto it = vec.begin(); it != vec.end(); ) {
                        int32_t bp_pos = 0, cur_pos = 0;
                        if (!find_branch_positions_seh(sp_stack.ptr, it->branch_point_cmd, cur_pos, bp_pos)) {
                            pruned.push_back(std::move(*it));
                            it = vec.erase(it);
                        } else {
                            BranchPreview bp{};
                            bp.id            = it->id;
                            bp.step_count    = it->commands.size();
                            bp.saved_tick_ms = it->saved_tick_ms;
                            bp.label         = it->summary_label;
                            previews.push_back(std::move(bp));
                            ++it;
                        }
                    }
                }
            }
            for (auto& p : pruned) release_branch_commands(p);
        }

        if (previews.empty()) {
            show_hud_toast(L"No overwritten redos to recover", ext);
            return false;
        }

        uint64_t chosen_id = previews[0].id;
        const bool want_picker =
            force_picker ||
            ext.redo_recovery_action == kActionPickerPopup ||
            (ext.redo_recovery_multi_mode == kMultiPickerIf2 && previews.size() >= 2);

        if (want_picker) {
            return run_live_preview_branch_picker(model, sp_stack.ptr, previews, owner_hwnd, ext);
        }

        return execute_branch_swap(model, sp_stack.ptr, chosen_id, ext);
    }

    static PWDoCommandListNode* read_stack_cursor_seh(const void* stack) noexcept {
        if (!stack) return nullptr;
        __try {
            return *reinterpret_cast<PWDoCommandListNode* const*>(
                reinterpret_cast<const uint8_t*>(stack) + 0x20
            );
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    // Bookmark the currently live redo tail (when undone) into the Redo Recovery archive under a custom label.
    bool bookmark_current_redo_tail_on_ui_thread(
        const TurboConfigExt& ext,
        const wchar_t*        label
    ) noexcept {
        if (!ext.feature_redo_recovery || !fn_get_stack_) return false;
        void* model = active_model_.load(std::memory_order_acquire);
        if (!model || !is_canvas_model_seh(model)) return false;

        BoostSharedPtr sp_stack{ nullptr, nullptr };
        if (!acquire_live_stack_seh(model, sp_stack) || !sp_stack.ptr) return false;
        struct StackGuard {
            BoostSharedPtr& sp;
            ~StackGuard() noexcept { release_sp_seh(sp); }
        } stack_guard{ sp_stack };

        void* owner_px = nullptr;
        PWDoCommandListNode* list_head = nullptr;
        if (!inspect_stack_owner_seh(sp_stack.ptr, owner_px, list_head) || owner_px != model || !list_head) {
            return false;
        }

        PWDoCommandListNode* cursor = read_stack_cursor_seh(sp_stack.ptr);
        if (!cursor || cursor == list_head) return false;

        SavedBranch br{};
        if (!capture_range_seh(cursor, list_head, list_head, br) || br.commands.empty()) {
            return false;
        }

        std::wstring lbl = (label && label[0]) ? std::wstring(label) : format_branch_summary(br.step_names);
        {
            std::lock_guard<std::mutex> lk(mu_);
            br.id            = ++next_branch_id_;
            br.saved_tick_ms = GetTickCount64();
            br.summary_label = lbl;

            auto& doc = docs_[model];
            doc.last_stack = sp_stack.ptr;
            stack_to_model_[sp_stack.ptr] = model;
            doc.branches.insert(doc.branches.begin(), std::move(br));
            enforce_limits_locked(doc, ext);
        }
        show_hud_toast((L"Bookmarked redo branch: " + lbl).c_str(), ext);
        return true;
    }

    struct StatusSnapshot {
        size_t       branch_count = 0;
        size_t       total_steps  = 0;
        std::wstring latest_label;
    };

    StatusSnapshot get_active_status() const noexcept {
        StatusSnapshot snap{};
        void* model = active_model_.load(std::memory_order_acquire);
        if (!model) return snap;
        std::lock_guard<std::mutex> lk(mu_);
        auto it = docs_.find(model);
        if (it == docs_.end()) return snap;
        snap.branch_count = it->second.branches.size();
        for (const auto& br : it->second.branches) {
            snap.total_steps += br.commands.size();
        }
        if (!it->second.branches.empty()) {
            snap.latest_label = it->second.branches[0].summary_label;
        }
        return snap;
    }

    bool is_hud_visible(HWND blit_hwnd, const TurboConfigExt& ext) const noexcept {
        if (!ext.redo_recovery_hud) return false;
        const uint64_t until = hud_until_ms_.load(std::memory_order_acquire);
        if (until == 0 || GetTickCount64() >= until) return false;
        const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        return !(ch && blit_hwnd && blit_hwnd != ch);
    }

    // Draw a crisp brief HUD pill on the canvas DC for ~2.4s after recovery (zero extra windows!)
    void draw_hud_pill(HDC hdc, HWND blit_hwnd, const TurboConfigExt& ext) const noexcept {
        if (!hdc || !ext.redo_recovery_hud) return;
        const uint64_t until = hud_until_ms_.load(std::memory_order_acquire);
        if (until == 0) return;
        const uint64_t now = GetTickCount64();
        if (now >= until) {
            return;
        }

        const HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && blit_hwnd && blit_hwnd != ch) return;

        RECT cr{};
        if (blit_hwnd && !GetClientRect(blit_hwnd, &cr)) return;
        const int cw = cr.right - cr.left;
        const int ch_px = cr.bottom - cr.top;
        if (cw < 240 || ch_px < 120) return;

        wchar_t text[160]{};
        {
            std::lock_guard<std::mutex> lk(hud_mu_);
            wcsncpy_s(text, hud_text_, _TRUNCATE);
        }
        if (!text[0]) return;

        const int saved = SaveDC(hdc);
        if (!saved) return;

        HFONT font = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        HGDIOBJ old_font = font ? SelectObject(hdc, font) : nullptr;

        SIZE tsz{};
        const int tlen = static_cast<int>(std::wcslen(text));
        GetTextExtentPoint32W(hdc, text, tlen, &tsz);

        const int pad_x = 14;
        const int pad_y = 7;
        const int pw    = std::min(cw - 24, static_cast<int>(tsz.cx) + pad_x * 2);
        const int ph    = static_cast<int>(tsz.cy) + pad_y * 2;
        const int px    = (cw - pw) / 2;
        const int py    = 18;

        const CspThemePalette hud_th = query_csp_theme(exe_base_);
        HBRUSH bg_br = CreateSolidBrush(hud_th.header_bg);
        HPEN   bd_pn = CreatePen(PS_SOLID, 1, hud_th.accent_bdr);
        SelectObject(hdc, bg_br);
        SelectObject(hdc, bd_pn);
        RoundRect(hdc, px, py, px + pw, py + ph, 6, 6);

        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, hud_th.text);
        RECT trc{ px + pad_x, py + pad_y, px + pw - pad_x, py + ph - pad_y };
        DrawTextW(hdc, text, tlen, &trc, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);

        if (old_font) SelectObject(hdc, old_font);
        if (font)  DeleteObject(font);
        if (bg_br) DeleteObject(bg_br);
        if (bd_pn) DeleteObject(bd_pn);
        RestoreDC(hdc, saved);
    }

private:
    struct DocArchive {
        void*                    last_stack = nullptr;
        std::vector<SavedBranch> branches; // newest first
    };

    struct BranchPreview {
        uint64_t     id            = 0;
        size_t       step_count    = 0;
        uint64_t     saved_tick_ms = 0;
        std::wstring label;
    };

    static bool& tls_in_internal_splice() noexcept {
        static thread_local bool flag = false;
        return flag;
    }

    static inline void retain_sp_seh(void* pn) noexcept {
        if (!pn) return;
        __try {
            _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(reinterpret_cast<uint8_t*>(pn) + 8), 1);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static inline void release_sp_seh(BoostSharedPtr& sp) noexcept {
        void* pn = sp.ctrl;
        sp.ptr  = nullptr;
        sp.ctrl = nullptr;
        if (!pn) return;
        __try {
            auto* base = reinterpret_cast<uint8_t*>(pn);
            const long prev_use = _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(base + 8), -1);
            if (prev_use == 1) {
                void** vt = *reinterpret_cast<void***>(pn);
                using VFn = void(__fastcall*)(void*);
                reinterpret_cast<VFn>(vt[1])(pn); // dispose()
                const long prev_weak = _InterlockedExchangeAdd(reinterpret_cast<volatile long*>(base + 12), -1);
                if (prev_weak == 1) {
                    reinterpret_cast<VFn>(vt[2])(pn); // destroy()
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    static void release_branch_commands(SavedBranch& br) noexcept {
        for (auto& sp : br.commands) {
            release_sp_seh(sp);
        }
        br.commands.clear();
    }

    bool is_canvas_model_seh(const void* ptr) const noexcept {
        if (!ptr || !canvas_vtable_va_ || reinterpret_cast<uintptr_t>(ptr) < 0x10000ULL) return false;
        __try {
            const uint64_t vt = *reinterpret_cast<const uint64_t*>(ptr);
            return vt == canvas_vtable_va_;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool inspect_stack_owner_seh(
        const void*           stack,
        void*&                out_owner_px,
        PWDoCommandListNode*& out_head
    ) const noexcept {
        out_owner_px = nullptr;
        out_head     = nullptr;
        if (!stack || reinterpret_cast<uintptr_t>(stack) < 0x10000ULL) return false;
        __try {
            const auto* s = reinterpret_cast<const uint8_t*>(stack);
            void* owner_px = *reinterpret_cast<void* const*>(s + 0x58);
            if (!owner_px || !is_canvas_model_seh(owner_px)) return false;
            auto* head = *reinterpret_cast<PWDoCommandListNode* const*>(s + 0x00);
            if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return false;
            out_owner_px = owner_px;
            out_head     = head;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool acquire_live_stack_seh(void* model, BoostSharedPtr& out_sp) const noexcept {
        out_sp = { nullptr, nullptr };
        if (!model || !fn_get_stack_) return false;
        __try {
            fn_get_stack_(model, &out_sp);
            return out_sp.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = { nullptr, nullptr };
            return false;
        }
    }

    static bool read_node_step_seh(
        PWDoCommandListNode*  node,
        PWDoCommandListNode*& out_next,
        BoostSharedPtr&       out_sp
    ) noexcept {
        out_next = nullptr;
        out_sp   = { nullptr, nullptr };
        if (!node) return false;
        __try {
            out_next    = node->next;
            out_sp.ptr  = node->cmd_px;
            out_sp.ctrl = reinterpret_cast<uint8_t*>(node->cmd_pn);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_next = nullptr;
            out_sp   = { nullptr, nullptr };
            return false;
        }
    }

    static bool read_branch_point_seh(
        PWDoCommandListNode* first,
        PWDoCommandListNode* list_head,
        void*&               out_bp_cmd
    ) noexcept {
        out_bp_cmd = nullptr;
        if (!first || !list_head) return false;
        __try {
            PWDoCommandListNode* prev = first->prev;
            if (prev && prev != list_head) {
                out_bp_cmd = prev->cmd_px;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_bp_cmd = nullptr;
            return false;
        }
    }

    static bool capture_range_seh(
        PWDoCommandListNode* first,
        PWDoCommandListNode* last,
        PWDoCommandListNode* list_head,
        SavedBranch&         out_br
    ) noexcept {
        out_br.commands.clear();
        out_br.step_names.clear();
        out_br.branch_point_cmd = nullptr;
        if (!first || !last || !list_head || first == last) return false;

        if (!read_branch_point_seh(first, list_head, out_br.branch_point_cmd)) {
            return false;
        }

        PWDoCommandListNode* cur = first;
        int guard = 0;
        while (cur && cur != last && guard < 2048) {
            ++guard;
            PWDoCommandListNode* next_node = nullptr;
            BoostSharedPtr sp{ nullptr, nullptr };
            if (!read_node_step_seh(cur, next_node, sp)) {
                release_branch_commands(out_br);
                return false;
            }
            if (sp.ptr) {
                retain_sp_seh(sp.ctrl);
                out_br.commands.push_back(sp);

                std::wstring nm;
                read_pwstring_safe(reinterpret_cast<const uint8_t*>(sp.ptr) + 0x10, nm);
                if (nm.empty()) nm = L"Edit";
                out_br.step_names.push_back(std::move(nm));
            }
            cur = next_node;
        }
        return !out_br.commands.empty();
    }

    static bool find_branch_positions_seh(
        const void* stack,
        const void* branch_point_cmd,
        int32_t&    out_cur_pos,
        int32_t&    out_bp_pos
    ) noexcept {
        out_cur_pos = 0;
        out_bp_pos  = 0;
        if (!stack) return false;
        __try {
            const auto* s    = reinterpret_cast<const uint8_t*>(stack);
            auto* list_head  = *reinterpret_cast<PWDoCommandListNode* const*>(s + 0x00);
            auto* cursor     = *reinterpret_cast<PWDoCommandListNode* const*>(s + 0x20);
            if (!list_head || !cursor) return false;

            bool found_cur = (cursor == list_head->next);
            bool found_bp  = (branch_point_cmd == nullptr);
            if (found_bp) out_bp_pos = 0;

            int32_t idx = 0;
            PWDoCommandListNode* cur = list_head->next;
            int guard = 0;
            while (cur && cur != list_head && guard < 65536) {
                ++guard;
                if (cur == cursor) {
                    out_cur_pos = idx;
                    found_cur   = true;
                }
                ++idx;
                if (!found_bp && cur->cmd_px == branch_point_cmd) {
                    out_bp_pos = idx;
                    found_bp   = true;
                }
                cur = cur->next;
            }
            if (!found_cur && cursor == list_head) {
                out_cur_pos = idx;
                found_cur   = true;
            }
            return found_cur && found_bp;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static std::wstring format_branch_summary(const std::vector<std::wstring>& names) {
        if (names.empty()) return L"Edit";
        if (names.size() == 1) return names[0];
        if (names.size() == 2) return names[0] + L" \u2192 " + names[1];
        wchar_t buf[160]{};
        std::swprintf(buf, 160, L"%.*ls \u2192 %.*ls",
                      24, names.front().c_str(),
                      24, names.back().c_str());
        return buf;
    }

    static void enforce_limits_locked(DocArchive& doc, const TurboConfigExt& ext) noexcept {
        const size_t max_br = std::clamp<size_t>(ext.redo_recovery_max_branches, 1u, 64u);
        const size_t max_st = std::clamp<size_t>(ext.redo_recovery_max_steps, 10u, 1000u);

        while (doc.branches.size() > max_br) {
            release_branch_commands(doc.branches.back());
            doc.branches.pop_back();
        }
        auto count_steps = [&]() -> size_t {
            size_t total = 0;
            for (const auto& b : doc.branches) total += b.commands.size();
            return total;
        };
        while (doc.branches.size() > 1 && count_steps() > max_st) {
            release_branch_commands(doc.branches.back());
            doc.branches.pop_back();
        }
    }

    static bool find_node_at_pos_seh(
        const void*           stack,
        int32_t               start_pos,
        PWDoCommandListNode*& out_head,
        PWDoCommandListNode*& out_node,
        void*&                out_bp_cmd
    ) noexcept {
        out_head   = nullptr;
        out_node   = nullptr;
        out_bp_cmd = nullptr;
        if (!stack || start_pos < 0) return false;
        __try {
            const auto* s   = reinterpret_cast<const uint8_t*>(stack);
            auto* list_head = *reinterpret_cast<PWDoCommandListNode* const*>(s + 0x00);
            if (!list_head) return false;

            PWDoCommandListNode* cur = list_head->next;
            int32_t idx = 0;
            int guard = 0;
            while (cur && cur != list_head && idx < start_pos && guard < 65536) {
                ++guard;
                if (idx == start_pos - 1) {
                    out_bp_cmd = cur->cmd_px;
                }
                cur = cur->next;
                ++idx;
            }
            if (idx != start_pos) return false;
            out_head = list_head;
            out_node = cur;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_head   = nullptr;
            out_node   = nullptr;
            out_bp_cmd = nullptr;
            return false;
        }
    }

    static bool capture_from_pos_seh(
        const void*                  stack,
        int32_t                      start_pos,
        void*&                       out_bp_cmd,
        std::vector<BoostSharedPtr>& out_cmds,
        std::vector<std::wstring>&   out_names
    ) noexcept {
        out_bp_cmd = nullptr;
        out_cmds.clear();
        out_names.clear();
        PWDoCommandListNode* list_head = nullptr;
        PWDoCommandListNode* cur       = nullptr;
        if (!find_node_at_pos_seh(stack, start_pos, list_head, cur, out_bp_cmd) || !list_head) {
            return false;
        }
        int guard = 0;
        while (cur && cur != list_head && guard < 65536) {
            ++guard;
            PWDoCommandListNode* next_node = nullptr;
            BoostSharedPtr sp{ nullptr, nullptr };
            if (!read_node_step_seh(cur, next_node, sp)) {
                for (auto& s : out_cmds) release_sp_seh(s);
                out_cmds.clear();
                out_names.clear();
                return false;
            }
            if (sp.ptr) {
                retain_sp_seh(sp.ctrl);
                out_cmds.push_back(sp);

                std::wstring nm;
                read_pwstring_safe(reinterpret_cast<const uint8_t*>(sp.ptr) + 0x10, nm);
                if (nm.empty()) nm = L"Edit";
                out_names.push_back(std::move(nm));
            }
            cur = next_node;
        }
        return true;
    }

    bool erase_tail_only_seh(
        void*                stack,
        PWDoCommandListNode* list_head,
        PWDoCommandListNode* cursor
    ) noexcept {
        if (!stack || !list_head) return false;
        __try {
            if (cursor && cursor != list_head) {
                PWDoCommandListNode* tmp_it = nullptr;
                orig_erase_range_(stack, &tmp_it, cursor, list_head);
            }
            auto* sb = reinterpret_cast<uint8_t*>(stack);
            *reinterpret_cast<PWDoCommandListNode**>(sb + 0x18) = list_head;
            *reinterpret_cast<PWDoCommandListNode**>(sb + 0x20) = list_head;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void redo_n_steps_seh(void* model, int32_t steps) noexcept {
        if (!model || steps <= 0 || !fn_redo_count_) return;
        __try {
            fn_redo_count_(model, steps);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    void undo_n_steps_seh(void* model, int32_t steps) noexcept {
        if (!model || steps <= 0 || !fn_undo_count_) return;
        __try {
            fn_undo_count_(model, steps);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    void repaint_canvas_now() const noexcept {
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && IsWindow(ch)) {
            InvalidateRect(ch, nullptr, FALSE);
            UpdateWindow(ch);
        }
    }

    struct LivePickerContext {
        RedoRecoveryEngine*               engine            = nullptr;
        void*                             model             = nullptr;
        void*                             stack             = nullptr;
        const TurboConfigExt*             ext               = nullptr;
        const std::vector<BranchPreview>* previews          = nullptr;
        int32_t                           min_bp_pos        = 0;
        int32_t                           orig_cur_pos      = 0;
        void*                             min_bp_cmd        = nullptr;
        std::vector<BoostSharedPtr>       baseline_cmds;
        std::vector<std::wstring>         baseline_names;

        uint64_t                          previewed_id      = 0;
        void*                             previewed_bp_cmd  = nullptr;
        int32_t                           previewed_bp_pos  = 0;
        size_t                            previewed_steps   = 0;
        std::wstring                      previewed_label;

        int                               sel_row           = 0; // 0 = Current Canvas, 1..N = previews[row-1]
        int                               row_count         = 1;
        bool                              done              = false;
        bool                              confirmed         = false;
        uint64_t                          chosen_id         = 0;
        CspThemePalette                   theme{};

        static constexpr int kHeaderH = 30;
        static constexpr int kRowH    = 28;
        static constexpr int kFooterH = 24;
        static constexpr int kWinW    = 430;
    };

    bool picker_restore_baseline(LivePickerContext& ctx) noexcept {
        if (ctx.previewed_id == 0) return true;

        int32_t cur_pos = 0, bp_pos = 0;
        if (!find_branch_positions_seh(ctx.stack, ctx.min_bp_cmd, cur_pos, bp_pos)) {
            return false;
        }

        bool ok = false;
        {
            struct SpliceGuard {
                bool prev;
                SpliceGuard() noexcept : prev(tls_in_internal_splice()) { tls_in_internal_splice() = true; }
                ~SpliceGuard() noexcept { tls_in_internal_splice() = prev; }
            } guard;

            PWDoCommandListNode* list_head = nullptr;
            PWDoCommandListNode* cursor    = nullptr;
            if (navigate_to_bp_and_read_tail_seh(ctx.model, ctx.stack, cur_pos, bp_pos, list_head, cursor)) {
                if (ctx.baseline_cmds.empty()) {
                    ok = erase_tail_only_seh(ctx.stack, list_head, cursor);
                } else {
                    ok = erase_and_splice_seh(ctx.stack, list_head, cursor,
                                              ctx.baseline_cmds.data(), ctx.baseline_cmds.size());
                }
            }
            if (ok && ctx.orig_cur_pos > bp_pos) {
                redo_n_steps_seh(ctx.model, ctx.orig_cur_pos - bp_pos);
            }
        }

        if (ok) {
            ctx.previewed_id     = 0;
            ctx.previewed_bp_cmd = nullptr;
            ctx.previewed_bp_pos = 0;
            ctx.previewed_steps  = 0;
            ctx.previewed_label.clear();
            hud_until_ms_.store(0, std::memory_order_release);
            repaint_canvas_now();
        }
        return ok;
    }

    void picker_preview_row(LivePickerContext& ctx, int row) noexcept {
        if (row < 0) row = 0;
        if (row >= ctx.row_count) row = ctx.row_count - 1;
        ctx.sel_row = row;

        if (row == 0) {
            picker_restore_baseline(ctx);
            return;
        }

        const uint64_t target_id = (*ctx.previews)[static_cast<size_t>(row - 1)].id;
        if (target_id == ctx.previewed_id) return;

        // Always restore baseline first so target's branch_point_cmd is guaranteed in stack!
        if (!picker_restore_baseline(ctx)) return;

        void* bp_cmd = nullptr;
        std::vector<BoostSharedPtr> tmp_cmds;
        std::wstring label;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(ctx.model);
            if (dit != docs_.end()) {
                for (const auto& br : dit->second.branches) {
                    if (br.id == target_id) {
                        bp_cmd = br.branch_point_cmd;
                        label  = br.summary_label;
                        tmp_cmds.reserve(br.commands.size());
                        for (const auto& sp : br.commands) {
                            retain_sp_seh(sp.ctrl);
                            tmp_cmds.push_back(sp);
                        }
                        break;
                    }
                }
            }
        }
        if (tmp_cmds.empty()) return;

        struct TmpCleanup {
            std::vector<BoostSharedPtr>& v;
            ~TmpCleanup() noexcept {
                for (auto& sp : v) release_sp_seh(sp);
                v.clear();
            }
        } tmp_guard{ tmp_cmds };

        int32_t cur_pos = 0, bp_pos = 0;
        if (!find_branch_positions_seh(ctx.stack, bp_cmd, cur_pos, bp_pos)) return;

        bool splice_ok = false;
        {
            struct SpliceGuard {
                bool prev;
                SpliceGuard() noexcept : prev(tls_in_internal_splice()) { tls_in_internal_splice() = true; }
                ~SpliceGuard() noexcept { tls_in_internal_splice() = prev; }
            } guard;

            PWDoCommandListNode* list_head = nullptr;
            PWDoCommandListNode* cursor    = nullptr;
            if (navigate_to_bp_and_read_tail_seh(ctx.model, ctx.stack, cur_pos, bp_pos, list_head, cursor)) {
                splice_ok = erase_and_splice_seh(ctx.stack, list_head, cursor, tmp_cmds.data(), tmp_cmds.size());
            }
            if (splice_ok) {
                // Show full branch tip on canvas so user sees the exact branch artwork live!
                redo_n_steps_seh(ctx.model, static_cast<int32_t>(tmp_cmds.size()));
            }
        }

        if (splice_ok) {
            ctx.previewed_id     = target_id;
            ctx.previewed_bp_cmd = bp_cmd;
            ctx.previewed_bp_pos = bp_pos;
            ctx.previewed_steps  = tmp_cmds.size();
            ctx.previewed_label  = label;

            wchar_t toast[160]{};
            std::swprintf(toast, 160, L"Live Preview  \u2022  +%zu %ls (%.*ls)",
                          tmp_cmds.size(), (tmp_cmds.size() == 1 ? L"step" : L"steps"),
                          36, label.c_str());
            if (ctx.ext && ctx.ext->redo_recovery_hud) {
                {
                    std::lock_guard<std::mutex> lk(hud_mu_);
                    wcsncpy_s(hud_text_, toast, _TRUNCATE);
                }
                hud_until_ms_.store(GetTickCount64() + 30000ULL, std::memory_order_release);
            }
            repaint_canvas_now();
        }
    }

    static LRESULT CALLBACK picker_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* ctx = reinterpret_cast<LivePickerContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
            case WM_NCCREATE: {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return TRUE;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                if (hdc && ctx) {
                    RECT cr{};
                    GetClientRect(hwnd, &cr);
                    const int w = cr.right - cr.left;
                    const int h = cr.bottom - cr.top;

                    const CspThemePalette& th = ctx->theme;
                    HBRUSH bg_br  = CreateSolidBrush(th.bg);
                    HBRUSH hdr_br = CreateSolidBrush(th.header_bg);
                    HBRUSH sel_br = CreateSolidBrush(th.list_sel);
                    HBRUSH cur_br = CreateSolidBrush(th.ctrl_fill);
                    HPEN   sep_pn = CreatePen(PS_SOLID, 1, th.group_border);
                    HPEN   brd_pn = CreatePen(PS_SOLID, 1, th.accent_bdr);

                    FillRect(hdc, &cr, bg_br);

                    RECT hdr_rc{ 0, 0, w, LivePickerContext::kHeaderH };
                    FillRect(hdc, &hdr_rc, hdr_br);

                    HFONT f_hdr = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
                    HFONT f_row = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
                    HFONT f_sub = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

                    SetBkMode(hdc, TRANSPARENT);
                    if (f_hdr) SelectObject(hdc, f_hdr);
                    SetTextColor(hdc, th.group_title);
                    RECT hdr_txt{ 12, 0, w - 12, LivePickerContext::kHeaderH };
                    DrawTextW(hdc, L"Redo Branches  \x00B7  Hover or \x2191\x2193 to Live-Preview", -1, &hdr_txt,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                    SelectObject(hdc, sep_pn);
                    MoveToEx(hdc, 0, LivePickerContext::kHeaderH - 1, nullptr);
                    LineTo(hdc, w, LivePickerContext::kHeaderH - 1);

                    const uint64_t now = GetTickCount64();
                    for (int r = 0; r < ctx->row_count; ++r) {
                        const int y0 = LivePickerContext::kHeaderH + r * LivePickerContext::kRowH;
                        RECT rrc{ 4, y0 + 1, w - 4, y0 + LivePickerContext::kRowH - 1 };
                        const bool is_sel = (r == ctx->sel_row);
                        if (is_sel) {
                            FillRect(hdc, &rrc, sel_br);
                        } else if (r == 0) {
                            FillRect(hdc, &rrc, cur_br);
                        }

                        if (f_row) SelectObject(hdc, f_row);
                        wchar_t line[220]{};
                        if (r == 0) {
                            SetTextColor(hdc, is_sel ? th.accent_text : th.muted);
                            wcscpy_s(line, L"0. Current Canvas  (Original \x2014 Keep As-Is)");
                        } else {
                            const auto& p = (*ctx->previews)[static_cast<size_t>(r - 1)];
                            const uint64_t age_s = (now > p.saved_tick_ms) ? ((now - p.saved_tick_ms) / 1000ULL) : 0ULL;
                            wchar_t age_buf[32]{};
                            if (age_s < 60ULL) {
                                std::swprintf(age_buf, 32, L"%llus ago", static_cast<unsigned long long>(age_s));
                            } else {
                                std::swprintf(age_buf, 32, L"%llum ago", static_cast<unsigned long long>(age_s / 60ULL));
                            }
                            SetTextColor(hdc, is_sel ? th.accent_text : th.text);
                            std::swprintf(line, 220, L"%d. %.*ls  (+%zu %ls, %ls)",
                                          r, 42, p.label.c_str(),
                                          p.step_count, (p.step_count == 1 ? L"step" : L"steps"),
                                          age_buf);
                        }
                        RECT trc{ 12, y0, w - 12, y0 + LivePickerContext::kRowH };
                        DrawTextW(hdc, line, -1, &trc,
                                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    }

                    const int fy = h - LivePickerContext::kFooterH;
                    RECT frc{ 0, fy, w, h };
                    FillRect(hdc, &frc, hdr_br);
                    SelectObject(hdc, sep_pn);
                    MoveToEx(hdc, 0, fy, nullptr);
                    LineTo(hdc, w, fy);
                    if (f_sub) SelectObject(hdc, f_sub);
                    SetTextColor(hdc, th.muted);
                    RECT ftxt{ 10, fy, w - 10, h };
                    DrawTextW(hdc, L"Click / Enter: Apply   \x00B7   Esc / Outside: Revert", -1, &ftxt,
                              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                    // Crisp outer border
                    SelectObject(hdc, GetStockObject(HOLLOW_BRUSH));
                    SelectObject(hdc, brd_pn);
                    Rectangle(hdc, 0, 0, w, h);

                    if (f_hdr) DeleteObject(f_hdr);
                    if (f_row) DeleteObject(f_row);
                    if (f_sub) DeleteObject(f_sub);
                    DeleteObject(bg_br);
                    DeleteObject(hdr_br);
                    DeleteObject(sel_br);
                    DeleteObject(cur_br);
                    DeleteObject(sep_pn);
                    DeleteObject(brd_pn);
                }
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_MOUSEMOVE: {
                if (!ctx) return 0;
                const int my = static_cast<int>(static_cast<int16_t>(HIWORD(lParam)));
                const int rel = my - LivePickerContext::kHeaderH;
                if (rel >= 0) {
                    const int row = rel / LivePickerContext::kRowH;
                    if (row >= 0 && row < ctx->row_count && row != ctx->sel_row) {
                        ctx->engine->picker_preview_row(*ctx, row);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            case WM_LBUTTONUP:
            case WM_LBUTTONDOWN: {
                if (!ctx) return 0;
                const int mx = static_cast<int>(static_cast<int16_t>(LOWORD(lParam)));
                const int my = static_cast<int>(static_cast<int16_t>(HIWORD(lParam)));
                RECT cr{};
                GetClientRect(hwnd, &cr);
                if (mx < 0 || my < 0 || mx >= cr.right || my >= cr.bottom) {
                    if (msg == WM_LBUTTONDOWN) {
                        ctx->confirmed = false;
                        ctx->chosen_id = 0;
                        ctx->done      = true;
                    }
                    return 0;
                }
                if (msg == WM_LBUTTONUP) {
                    const int rel = my - LivePickerContext::kHeaderH;
                    if (rel >= 0) {
                        const int row = rel / LivePickerContext::kRowH;
                        if (row >= 0 && row < ctx->row_count) {
                            ctx->sel_row   = row;
                            ctx->confirmed = (row > 0);
                            ctx->chosen_id = (row > 0) ? (*ctx->previews)[static_cast<size_t>(row - 1)].id : 0;
                            ctx->done      = true;
                        }
                    }
                }
                return 0;
            }
            case WM_RBUTTONDOWN:
            case WM_MBUTTONDOWN: {
                if (ctx) {
                    ctx->confirmed = false;
                    ctx->chosen_id = 0;
                    ctx->done      = true;
                }
                return 0;
            }
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                if (!ctx) return 0;
                if (wParam == VK_ESCAPE) {
                    ctx->confirmed = false;
                    ctx->chosen_id = 0;
                    ctx->done      = true;
                    return 0;
                }
                if (wParam == VK_RETURN || wParam == VK_SPACE) {
                    ctx->confirmed = (ctx->sel_row > 0);
                    ctx->chosen_id = (ctx->sel_row > 0)
                        ? (*ctx->previews)[static_cast<size_t>(ctx->sel_row - 1)].id
                        : 0;
                    ctx->done = true;
                    return 0;
                }
                if (wParam == VK_DOWN || wParam == VK_TAB) {
                    const int next = (ctx->sel_row + 1) % ctx->row_count;
                    ctx->engine->picker_preview_row(*ctx, next);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wParam == VK_UP) {
                    const int prev = (ctx->sel_row - 1 + ctx->row_count) % ctx->row_count;
                    ctx->engine->picker_preview_row(*ctx, prev);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wParam >= '0' && wParam <= '9') {
                    const int row = static_cast<int>(wParam - '0');
                    if (row < ctx->row_count) {
                        ctx->engine->picker_preview_row(*ctx, row);
                        ctx->confirmed = (row > 0);
                        ctx->chosen_id = (row > 0) ? (*ctx->previews)[static_cast<size_t>(row - 1)].id : 0;
                        ctx->done      = true;
                        return 0;
                    }
                }
                return 0;
            }
            case WM_ACTIVATE: {
                if (LOWORD(wParam) == WA_INACTIVE && ctx && !ctx->done) {
                    ctx->confirmed = false;
                    ctx->chosen_id = 0;
                    ctx->done      = true;
                }
                return 0;
            }
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    bool run_live_preview_branch_picker(
        void*                             model,
        void*                             stack,
        const std::vector<BranchPreview>& previews,
        HWND                              owner_hwnd,
        const TurboConfigExt&             ext
    ) noexcept {
        if (previews.empty()) return false;

        HWND host = (owner_hwnd && IsWindow(owner_hwnd)) ? owner_hwnd : canvas_hwnd_.load(std::memory_order_acquire);
        if (!host || !IsWindow(host)) host = GetForegroundWindow();

        // 1. Compute lowest branch-point position across all reachable branches so we can
        //    snapshot and restore the exact original undo/redo tail losslessly!
        int32_t orig_cur_pos = 0;
        int32_t min_bp_pos   = INT32_MAX;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(model);
            if (dit == docs_.end()) return false;
            for (const auto& p : previews) {
                for (const auto& br : dit->second.branches) {
                    if (br.id == p.id) {
                        int32_t cp = 0, bp = 0;
                        if (find_branch_positions_seh(stack, br.branch_point_cmd, cp, bp)) {
                            orig_cur_pos = cp;
                            if (bp < min_bp_pos) min_bp_pos = bp;
                        }
                        break;
                    }
                }
            }
        }
        if (min_bp_pos == INT32_MAX) return false;

        LivePickerContext ctx{};
        ctx.engine       = this;
        ctx.model        = model;
        ctx.stack        = stack;
        ctx.ext          = &ext;
        ctx.previews     = &previews;
        ctx.min_bp_pos   = min_bp_pos;
        ctx.orig_cur_pos = orig_cur_pos;
        ctx.row_count    = 1 + static_cast<int>(std::min<size_t>(previews.size(), 18u));
        ctx.theme        = query_csp_theme(exe_base_);

        if (!capture_from_pos_seh(stack, min_bp_pos, ctx.min_bp_cmd, ctx.baseline_cmds, ctx.baseline_names)) {
            return execute_branch_swap(model, stack, previews[0].id, ext);
        }

        struct BaselineGuard {
            LivePickerContext& c;
            ~BaselineGuard() noexcept {
                for (auto& sp : c.baseline_cmds) release_sp_seh(sp);
                c.baseline_cmds.clear();
            }
        } base_guard{ ctx };

        // 2. Register per-generation popup class and open CSP-styled picker near the cursor
        static bool cls_reg = false;
        static wchar_t kCls[64]{};
        HMODULE hmod = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&picker_wnd_proc),
            &hmod
        );
        if (!cls_reg) {
            std::swprintf(kCls, 64, L"CspTurboRedoBranchPicker_%p", reinterpret_cast<const void*>(&picker_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.style         = CS_DROPSHADOW;
            wc.lpfnWndProc   = &picker_wnd_proc;
            wc.hInstance     = hmod;
            wc.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            cls_reg = true;
        }

        const int win_w = LivePickerContext::kWinW;
        const int win_h = LivePickerContext::kHeaderH + ctx.row_count * LivePickerContext::kRowH + LivePickerContext::kFooterH;

        POINT pt{};
        GetCursorPos(&pt);
        int x = pt.x + 12;
        int y = pt.y + 12;
        HMONITOR hmon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (hmon && GetMonitorInfoW(hmon, &mi)) {
            if (x + win_w > mi.rcWork.right)  x = std::max<int>(mi.rcWork.left, pt.x - win_w - 12);
            if (y + win_h > mi.rcWork.bottom) y = std::max<int>(mi.rcWork.top,  mi.rcWork.bottom - win_h - 8);
            if (x < mi.rcWork.left)           x = mi.rcWork.left + 8;
            if (y < mi.rcWork.top)            y = mi.rcWork.top + 8;
        }

        HWND popup = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kCls, L"", WS_POPUP,
            x, y, win_w, win_h,
            host, nullptr, hmod, &ctx
        );
        if (!popup) {
            return execute_branch_swap(model, stack, previews[0].id, ext);
        }

        apply_csp_window_chrome(popup, ctx.theme);
        ShowWindow(popup, SW_SHOWNOACTIVATE);
        UpdateWindow(popup);

        // Immediately live-preview Branch #1 so the user sees the latest overwritten branch on open!
        if (ctx.row_count > 1) {
            picker_preview_row(ctx, 1);
            InvalidateRect(popup, nullptr, FALSE);
        }

        // 3. Local modal message loop (keeps CSP foreground so canvas live-renders smoothly!)
        MSG msg{};
        while (!ctx.done && IsWindow(popup)) {
            const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
            if (r <= 0) {
                if (r == 0) PostQuitMessage(static_cast<int>(msg.wParam));
                ctx.confirmed = false;
                ctx.chosen_id = 0;
                break;
            }
            if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
                const WPARAM vk = msg.wParam;
                if (vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_SPACE ||
                    vk == VK_UP || vk == VK_DOWN || vk == VK_TAB ||
                    (vk >= '0' && vk <= '9')) {
                    picker_wnd_proc(popup, msg.message, msg.wParam, msg.lParam);
                    continue;
                }
            }
            if ((msg.message == WM_LBUTTONDOWN || msg.message == WM_RBUTTONDOWN || msg.message == WM_MBUTTONDOWN) &&
                msg.hwnd != popup) {
                // Click anywhere outside popup -> revert & close cleanly!
                ctx.confirmed = false;
                ctx.chosen_id = 0;
                ctx.done      = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (IsWindow(popup)) {
            DestroyWindow(popup);
        }

        // 4. Commit or Revert!
        if (!ctx.confirmed || ctx.chosen_id == 0) {
            picker_restore_baseline(ctx);
            return false;
        }

        // Zero-flicker commit when chosen branch is ALREADY live-previewed on the canvas!
        if (ctx.previewed_id == ctx.chosen_id) {
            // Adjust step count if owner configured Step-1 or Queue-Only instead of Apply-All
            if (ext.redo_recovery_action == kActionStepOne && ctx.previewed_steps > 1) {
                undo_n_steps_seh(model, static_cast<int32_t>(ctx.previewed_steps - 1));
            } else if (ext.redo_recovery_action == kActionQueueOnly && ctx.previewed_steps > 0) {
                undo_n_steps_seh(model, static_cast<int32_t>(ctx.previewed_steps));
            }

            // Build displaced sibling branch from baseline_cmds[previewed_bp_pos - min_bp_pos .. end]
            SavedBranch displaced{};
            const int32_t offset = ctx.previewed_bp_pos - ctx.min_bp_pos;
            if (offset >= 0 && static_cast<size_t>(offset) < ctx.baseline_cmds.size()) {
                displaced.branch_point_cmd = ctx.previewed_bp_cmd;
                for (size_t i = static_cast<size_t>(offset); i < ctx.baseline_cmds.size(); ++i) {
                    BoostSharedPtr sp = ctx.baseline_cmds[i];
                    retain_sp_seh(sp.ctrl);
                    displaced.commands.push_back(sp);
                    displaced.step_names.push_back(
                        i < ctx.baseline_names.size() ? ctx.baseline_names[i] : L"Edit");
                }
            }

            size_t remaining_branches = 0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto& doc = docs_[model];
                doc.last_stack = stack;
                // Remove chosen branch from archive (releasing its archive ref)
                for (auto it = doc.branches.begin(); it != doc.branches.end(); ++it) {
                    if (it->id == ctx.chosen_id) {
                        release_branch_commands(*it);
                        doc.branches.erase(it);
                        break;
                    }
                }
                if (!displaced.commands.empty()) {
                    displaced.id            = ++next_branch_id_;
                    displaced.saved_tick_ms = GetTickCount64();
                    displaced.summary_label = format_branch_summary(displaced.step_names);
                    if (ext.redo_recovery_multi_mode == kMultiLatestOnly) {
                        for (auto& old : doc.branches) release_branch_commands(old);
                        doc.branches.clear();
                        doc.branches.push_back(std::move(displaced));
                    } else if (ext.redo_recovery_multi_mode == kMultiCycle) {
                        doc.branches.push_back(std::move(displaced));
                    } else {
                        doc.branches.insert(doc.branches.begin(), std::move(displaced));
                    }
                    enforce_limits_locked(doc, ext);
                }
                remaining_branches = doc.branches.size();
            }

            wchar_t toast[160]{};
            std::swprintf(toast, 160, L"Redo Recovered  \u2022  +%zu %ls (%.*ls)  [%zu archived]",
                          ctx.previewed_steps, (ctx.previewed_steps == 1 ? L"step" : L"steps"),
                          32, ctx.previewed_label.c_str(),
                          remaining_branches);
            show_hud_toast(toast, ext);
            if (ext.tool_sounds_enabled && ext.redo_recovery_beep) play_turbo_sound_async(TurboSoundId::RedoRecover);
            return true;
        }

        // Fallback if user selected a branch that wasn't previewed yet
        picker_restore_baseline(ctx);
        return execute_branch_swap(model, stack, ctx.chosen_id, ext);
    }

    bool navigate_to_bp_and_read_tail_seh(
        void*                 model,
        void*                 stack,
        int32_t               cur_pos,
        int32_t               bp_pos,
        PWDoCommandListNode*& out_head,
        PWDoCommandListNode*& out_cursor
    ) noexcept {
        out_head   = nullptr;
        out_cursor = nullptr;
        __try {
            if (cur_pos > bp_pos) {
                fn_undo_count_(model, cur_pos - bp_pos);
            } else if (cur_pos < bp_pos) {
                fn_redo_count_(model, bp_pos - cur_pos);
            }
            auto* sb   = reinterpret_cast<uint8_t*>(stack);
            out_head   = *reinterpret_cast<PWDoCommandListNode**>(sb + 0x00);
            out_cursor = *reinterpret_cast<PWDoCommandListNode**>(sb + 0x20);
            return out_head != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_head   = nullptr;
            out_cursor = nullptr;
            return false;
        }
    }

    bool erase_and_splice_seh(
        void*                 stack,
        PWDoCommandListNode*  list_head,
        PWDoCommandListNode*  cursor,
        const BoostSharedPtr* cmds,
        size_t                cmd_count
    ) noexcept {
        if (!stack || !list_head || !cmds || cmd_count == 0) return false;
        __try {
            if (cursor && cursor != list_head) {
                PWDoCommandListNode* tmp_it = nullptr;
                orig_erase_range_(stack, &tmp_it, cursor, list_head);
            }
            PWDoCommandListNode* first_inserted = nullptr;
            for (size_t i = 0; i < cmd_count; ++i) {
                PWDoCommandListNode* node = fn_list_insert_(stack, list_head, &cmds[i]);
                if (i == 0) first_inserted = node;
            }
            if (!first_inserted) return false;
            auto* sb = reinterpret_cast<uint8_t*>(stack);
            *reinterpret_cast<PWDoCommandListNode**>(sb + 0x18) = first_inserted; // last_iter
            *reinterpret_cast<PWDoCommandListNode**>(sb + 0x20) = first_inserted; // cursor -> first restored redo!
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void apply_restored_steps_seh(void* model, uint32_t action, size_t restored_count) noexcept {
        __try {
            if (action == kActionStepOne) {
                fn_redo_count_(model, 1);
            } else if (action == kActionApplyAll || action == kActionPickerPopup) {
                fn_redo_count_(model, static_cast<int32_t>(restored_count));
            } else if (orig_notify_batch_) {
                struct EmptyVec { void* a = nullptr; void* b = nullptr; void* c = nullptr; } ev{};
                orig_notify_batch_(model, 3, &ev);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }

    bool execute_branch_swap(
        void*                 model,
        void*                 stack,
        uint64_t              branch_id,
        const TurboConfigExt& ext
    ) noexcept {
        // 1. Extract chosen branch from archive
        SavedBranch target{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(model);
            if (dit != docs_.end()) {
                auto& vec = dit->second.branches;
                for (auto it = vec.begin(); it != vec.end(); ++it) {
                    if (it->id == branch_id) {
                        target = std::move(*it);
                        vec.erase(it);
                        found = true;
                        break;
                    }
                }
            }
        }
        if (!found || target.commands.empty()) return false;

        struct TargetCleanup {
            SavedBranch& br;
            ~TargetCleanup() noexcept { release_branch_commands(br); }
        } target_cleanup{ target };

        // 2. Compute exact distance to branch point S
        int32_t cur_pos = 0, bp_pos = 0;
        if (!find_branch_positions_seh(stack, target.branch_point_cmd, cur_pos, bp_pos)) {
            show_hud_toast(L"Branch point was pruned by Max Undo", ext);
            return false;
        }

        // 3. Navigate cleanly to S, save displaced branch as sibling, and splice target!
        const size_t restored_count = target.commands.size();
        const std::wstring restored_label = target.summary_label;
        SavedBranch displaced{};
        bool splice_ok = false;

        {
            struct SpliceGuard {
                bool prev;
                SpliceGuard() noexcept : prev(tls_in_internal_splice()) { tls_in_internal_splice() = true; }
                ~SpliceGuard() noexcept { tls_in_internal_splice() = prev; }
            } splice_guard;

            PWDoCommandListNode* list_head = nullptr;
            PWDoCommandListNode* cursor    = nullptr;
            if (navigate_to_bp_and_read_tail_seh(model, stack, cur_pos, bp_pos, list_head, cursor)) {
                if (cursor && list_head && cursor != list_head) {
                    capture_range_seh(cursor, list_head, list_head, displaced);
                }
                splice_ok = erase_and_splice_seh(stack, list_head, cursor, target.commands.data(), target.commands.size());
            }
        }

        // Store displaced sibling branch (if any) back into archive
        size_t remaining_branches = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& doc = docs_[model];
            doc.last_stack = stack;
            if (!displaced.commands.empty()) {
                displaced.id            = ++next_branch_id_;
                displaced.saved_tick_ms = GetTickCount64();
                displaced.summary_label = format_branch_summary(displaced.step_names);
                if (ext.redo_recovery_multi_mode == kMultiLatestOnly) {
                    for (auto& old : doc.branches) release_branch_commands(old);
                    doc.branches.clear();
                    doc.branches.push_back(std::move(displaced));
                } else {
                    if (ext.redo_recovery_multi_mode == kMultiCycle) {
                        doc.branches.push_back(std::move(displaced));
                    } else {
                        doc.branches.insert(doc.branches.begin(), std::move(displaced));
                    }
                }
                enforce_limits_locked(doc, ext);
            }
            remaining_branches = doc.branches.size();
        }

        if (!splice_ok) {
            show_hud_toast(L"Redo Recovery splice failed", ext);
            return false;
        }

        // 4. Apply restored steps per configured action mode.
        apply_restored_steps_seh(model, ext.redo_recovery_action, restored_count);

        wchar_t toast[160]{};
        std::swprintf(toast, 160, L"Redo Recovered  \u2022  +%zu %ls (%.*ls)  [%zu archived]",
                      restored_count, (restored_count == 1 ? L"step" : L"steps"),
                      32, restored_label.c_str(),
                      remaining_branches);
        show_hud_toast(toast, ext);

        if (ext.tool_sounds_enabled && ext.redo_recovery_beep) {
            play_turbo_sound_async(TurboSoundId::RedoRecover);
        }
        invalidate_palette_ui();
        return true;
    }

    // ========================================================================
    // Native CSP Dockable PWView Palette: Window -> Redo Recovery
    // ========================================================================
    struct RedoPanelState {
        RedoRecoveryEngine*        engine   = nullptr;
        CspThemePalette            theme{};
        HFONT                      font_ui  = nullptr;
        HFONT                      font_sm  = nullptr;
        HFONT                      font_bd  = nullptr;
        std::vector<BranchPreview> rows;
        int                        sel_idx  = 0;
        int                        hov_idx  = -1;
        int                        hov_btn  = -1; // 0=Recover, 1=Refresh
        int                        scroll_y = 0;
        RECT                       rc_btn_recover{};
        RECT                       rc_btn_refresh{};
        RECT                       rc_list{};
    };

    void invalidate_palette_ui() const noexcept {
        HWND ch = palette_host_.child_hwnd();
        if (ch && IsWindow(ch) && IsWindowVisible(ch)) {
            PostMessageW(ch, WM_APP + 0x51, 0, 0);
        }
    }

    void collect_active_branches(std::vector<BranchPreview>& out) noexcept {
        out.clear();
        void* model = active_model_.load(std::memory_order_acquire);
        if (!model) return;
        std::lock_guard<std::mutex> lk(mu_);
        auto dit = docs_.find(model);
        if (dit == docs_.end()) return;
        for (const auto& br : dit->second.branches) {
            BranchPreview bp{};
            bp.id            = br.id;
            bp.step_count    = br.commands.size();
            bp.saved_tick_ms = br.saved_tick_ms;
            bp.label         = br.summary_label;
            out.push_back(std::move(bp));
        }
    }

    bool restore_branch_by_id_from_panel(uint64_t branch_id) noexcept {
        if (!branch_id || !fn_get_stack_ || !fn_undo_count_ || !fn_redo_count_ || !fn_list_insert_ || !orig_erase_range_) {
            return false;
        }
        void* model = active_model_.load(std::memory_order_acquire);
        if (!model || !is_canvas_model_seh(model)) return false;
        BoostSharedPtr sp_stack{ nullptr, nullptr };
        if (!acquire_live_stack_seh(model, sp_stack) || !sp_stack.ptr) return false;
        struct StackGuard {
            BoostSharedPtr& sp;
            ~StackGuard() noexcept { release_sp_seh(sp); }
        } guard{ sp_stack };
        void* owner_px = nullptr;
        PWDoCommandListNode* list_head = nullptr;
        if (!inspect_stack_owner_seh(sp_stack.ptr, owner_px, list_head) || owner_px != model || !list_head) {
            return false;
        }
        TurboConfigExt fallback_ext{};
        const TurboConfigExt& ext = live_ext_ptr_ ? *live_ext_ptr_ : fallback_ext;
        return execute_branch_swap(model, sp_stack.ptr, branch_id, ext);
    }

    void configure_palette_host(uint8_t* exe_base) noexcept {
        CspNativePaletteHost::Descriptor d{};
        d.palette_key   = "palettekindcspturboredo";
        d.palette_title = "Redo Recovery";
        d.wide_title    = L"Redo Recovery";
        d.evt_show_name = "windowshowcspturboredopalette";
        d.evt_bub_name  = "windowbubblecspturboredopalette";
        d.init_w        = 340;
        d.init_h        = 360;
        d.min_w         = 220;
        d.min_h         = 180;
        d.icon_glyph    = CspNativePaletteHost::IconGlyph::RedoBranch;
        d.create_child  = &RedoRecoveryEngine::create_palette_child;
        d.on_show_sync  = &RedoRecoveryEngine::on_palette_show_sync;
        d.ctx           = this;
        palette_host_.configure(exe_base, d);
    }

    static void on_palette_show_sync(HWND child_hwnd, void* ctx) {
        if (!child_hwnd || !IsWindow(child_hwnd)) return;
        (void)ctx;
        SendMessageW(child_hwnd, WM_APP + 0x51, 0, 0);
    }

    static HWND create_palette_child(HWND parent_hwnd, void* ctx) {
        auto* self = reinterpret_cast<RedoRecoveryEngine*>(ctx);
        if (!self || !parent_hwnd) return nullptr;

        static bool s_reg = false;
        static wchar_t s_cls[64]{};
        if (!s_reg) {
            std::swprintf(s_cls, 64, L"CSPTurboRedoPanel_%p",
                          reinterpret_cast<const void*>(&RedoRecoveryEngine::palette_child_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.style         = CS_DBLCLKS;
            wc.lpfnWndProc   = &RedoRecoveryEngine::palette_child_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
            wc.lpszClassName = s_cls;
            RegisterClassExW(&wc);
            s_reg = true;
        }
        auto* st = new RedoPanelState();
        st->engine = self;
        st->theme  = query_csp_theme(self->exe_base_);
        st->font_ui = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        st->font_sm = CreateFontW(-11, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        st->font_bd = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
        self->collect_active_branches(st->rows);

        RECT cr{};
        GetClientRect(parent_hwnd, &cr);
        const int cw = std::max(1, static_cast<int>(cr.right - cr.left));
        const int ch = std::max(1, static_cast<int>(cr.bottom - cr.top));
        HWND h = CreateWindowExW(0, s_cls, L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                                 0, 0, cw, ch, parent_hwnd, nullptr, GetModuleHandleW(nullptr), st);
        if (!h) {
            if (st->font_ui) DeleteObject(st->font_ui);
            if (st->font_sm) DeleteObject(st->font_sm);
            if (st->font_bd) DeleteObject(st->font_bd);
            delete st;
            return nullptr;
        }
        return h;
    }

    static LRESULT CALLBACK palette_child_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return TRUE;
        }
        auto* st = reinterpret_cast<RedoPanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

        constexpr int kHdrH  = 34;
        constexpr int kFootH = 24;
        constexpr int kRowH  = 30;

        auto refresh_rows = [&]() {
            if (st->engine) st->engine->collect_active_branches(st->rows);
            if (st->sel_idx >= static_cast<int>(st->rows.size())) {
                st->sel_idx = st->rows.empty() ? 0 : static_cast<int>(st->rows.size()) - 1;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        };

        switch (msg) {
            case WM_ERASEBKGND:
                return 1;
            case WM_SETCURSOR: {
                LRESULT cres = 0;
                if (handle_csp_hosted_setcursor(hwnd, wp, lp, cres)) return cres;
                break;
            }
            case WM_APP + 0x51:
                refresh_rows();
                return 0;
            case WM_MOUSEWHEEL: {
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                st->scroll_y = std::max(0, st->scroll_y - (delta / 120) * (kRowH * 2));
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_MOUSEMOVE: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };
                int hb = -1;
                if (PtInRect(&st->rc_btn_recover, pt)) hb = 0;
                else if (PtInRect(&st->rc_btn_refresh, pt)) hb = 1;
                int hr = -1;
                if (PtInRect(&st->rc_list, pt)) {
                    const int idx = (my - st->rc_list.top + st->scroll_y) / kRowH;
                    if (idx >= 0 && idx < static_cast<int>(st->rows.size())) hr = idx;
                }
                if (hb != st->hov_btn || hr != st->hov_idx) {
                    st->hov_btn = hb;
                    st->hov_idx = hr;
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                if (st->hov_btn != -1 || st->hov_idx != -1) {
                    st->hov_btn = -1;
                    st->hov_idx = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            case WM_LBUTTONDOWN: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };
                if (PtInRect(&st->rc_btn_recover, pt)) {
                    if (st->engine && !st->rows.empty()) {
                        const int idx = std::clamp(st->sel_idx, 0, static_cast<int>(st->rows.size()) - 1);
                        st->engine->restore_branch_by_id_from_panel(st->rows[static_cast<size_t>(idx)].id);
                        refresh_rows();
                    }
                    return 0;
                }
                if (PtInRect(&st->rc_btn_refresh, pt)) {
                    refresh_rows();
                    return 0;
                }
                if (PtInRect(&st->rc_list, pt)) {
                    const int idx = (my - st->rc_list.top + st->scroll_y) / kRowH;
                    if (idx >= 0 && idx < static_cast<int>(st->rows.size())) {
                        st->sel_idx = idx;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            case WM_LBUTTONDBLCLK: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                POINT pt{ mx, my };
                if (PtInRect(&st->rc_list, pt) && st->engine) {
                    const int idx = (my - st->rc_list.top + st->scroll_y) / kRowH;
                    if (idx >= 0 && idx < static_cast<int>(st->rows.size())) {
                        st->sel_idx = idx;
                        st->engine->restore_branch_by_id_from_panel(st->rows[static_cast<size_t>(idx)].id);
                        refresh_rows();
                    }
                }
                return 0;
            }
            case WM_PAINT: {
                if (st->engine) {
                    st->engine->palette_host_.clear_pending_resize_paint();
                    const CspThemePalette nt = query_csp_theme(st->engine->exe_base_);
                    if (nt.signature != st->theme.signature) st->theme = nt;
                }
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = std::max(1, static_cast<int>(cr.right - cr.left));
                const int ch = std::max(1, static_cast<int>(cr.bottom - cr.top));

                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP mbmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ mold = SelectObject(mem, mbmp);

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    SetDCBrushColor(mem, c);
                    FillRect(mem, &r, dc_br);
                };
                auto frame_r = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    SetDCBrushColor(mem, c);
                    FrameRect(mem, &r, dc_br);
                };

                SetBkMode(mem, TRANSPARENT);
                fill_r(RECT{ 0, 0, cw, ch }, st->theme.bg);

                // Top flat CSP toolbar
                fill_r(RECT{ 0, 0, cw, kHdrH }, st->theme.header_bg);
                fill_r(RECT{ 0, kHdrH - 1, cw, kHdrH }, st->theme.group_border);

                const int btn_h = 22;
                const int btn_y = (kHdrH - btn_h) / 2;
                st->rc_btn_refresh = { std::max<LONG>(8L, cw - 66), btn_y, std::max<LONG>(8L, cw - 8), btn_y + btn_h };
                st->rc_btn_recover = { std::max<LONG>(8L, st->rc_btn_refresh.left - 78L), btn_y,
                                       std::max<LONG>(8L, st->rc_btn_refresh.left - 6L), btn_y + btn_h };

                wchar_t cnt_buf[64]{};
                std::swprintf(cnt_buf, 64, L"%zu %ls", st->rows.size(),
                              (st->rows.size() == 1 ? L"branch" : L"branches"));
                SelectObject(mem, st->font_ui);
                SetTextColor(mem, st->theme.group_title);
                RECT tr_cnt{ 10, 0, std::max<LONG>(10L, st->rc_btn_recover.left - 6L), kHdrH };
                DrawTextW(mem, cnt_buf, -1, &tr_cnt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                auto draw_btn = [&](const RECT& r, const wchar_t* lbl, bool primary, bool hov, bool disabled) {
                    COLORREF bg = disabled ? st->theme.header_bg
                                : primary  ? (hov ? st->theme.accent_hover : st->theme.accent)
                                           : (hov ? st->theme.ctrl_hover   : st->theme.ctrl_fill);
                    COLORREF bd = disabled ? st->theme.subtab_border
                                : primary  ? st->theme.accent_bdr
                                           : (hov ? st->theme.accent_bdr : st->theme.ctrl_border);
                    COLORREF fg = disabled ? st->theme.muted
                                : primary  ? st->theme.accent_text : st->theme.text;
                    fill_r(r, bg);
                    frame_r(r, bd);
                    SelectObject(mem, primary ? st->font_bd : st->font_ui);
                    SetTextColor(mem, fg);
                    RECT lr = r;
                    DrawTextW(mem, lbl, -1, &lr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                };
                draw_btn(st->rc_btn_recover, L"Recover", true,  st->hov_btn == 0, st->rows.empty());
                draw_btn(st->rc_btn_refresh, L"Refresh", false, st->hov_btn == 1, false);

                // Branch list region
                const int list_top = kHdrH;
                const int list_bot = std::max(list_top, ch - kFootH);
                const int list_h   = list_bot - list_top;
                const int total_h  = static_cast<int>(st->rows.size()) * kRowH;
                const int max_s    = std::max(0, total_h - list_h);
                st->scroll_y = std::clamp(st->scroll_y, 0, max_s);
                const int sb_w = (max_s > 0) ? 10 : 0;
                st->rc_list = { 0, list_top, cw - sb_w, list_bot };

                fill_r(st->rc_list, st->theme.list_bg);

                if (st->rows.empty()) {
                    SelectObject(mem, st->font_ui);
                    SetTextColor(mem, st->theme.muted);
                    RECT er{ 14, list_top + 18, std::max(20, cw - 14), list_bot - 8 };
                    DrawTextW(mem, L"No saved branches yet for this canvas.\nUndo a few steps, then draw or edit to archive the overwritten redo branch.",
                              -1, &er, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
                } else {
                    HRGN clip = CreateRectRgn(st->rc_list.left, st->rc_list.top, st->rc_list.right, st->rc_list.bottom);
                    SelectClipRgn(mem, clip);
                    const uint64_t now = GetTickCount64();
                    for (int i = 0; i < static_cast<int>(st->rows.size()); ++i) {
                        const int ry = list_top + i * kRowH - st->scroll_y;
                        if (ry + kRowH < list_top || ry > list_bot) continue;
                        RECT rrc{ 0, ry, st->rc_list.right, ry + kRowH };
                        const bool is_sel = (i == st->sel_idx);
                        const bool is_hov = (i == st->hov_idx);
                        if (is_sel)      fill_r(rrc, st->theme.list_sel);
                        else if (is_hov) fill_r(rrc, st->theme.subtab_hover);
                        else if (i & 1)  fill_r(rrc, st->theme.list_alt);

                        const auto& p = st->rows[static_cast<size_t>(i)];
                        const uint64_t age_s = (now > p.saved_tick_ms) ? ((now - p.saved_tick_ms) / 1000ULL) : 0ULL;
                        wchar_t meta[48]{};
                        if (age_s < 60ULL) {
                            std::swprintf(meta, 48, L"+%zu · %llus", p.step_count, static_cast<unsigned long long>(age_s));
                        } else {
                            std::swprintf(meta, 48, L"+%zu · %llum", p.step_count, static_cast<unsigned long long>(age_s / 60ULL));
                        }
                        SelectObject(mem, st->font_sm);
                        SetTextColor(mem, is_sel ? st->theme.accent_text : st->theme.muted);
                        RECT mrc{ std::max<LONG>(10L, st->rc_list.right - 84L), ry, st->rc_list.right - 8L, ry + kRowH };
                        DrawTextW(mem, meta, -1, &mrc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                        wchar_t line[180]{};
                        std::swprintf(line, 180, L"%d. %.*ls", i + 1, 48, p.label.c_str());
                        SelectObject(mem, st->font_ui);
                        SetTextColor(mem, is_sel ? st->theme.accent_text : st->theme.text);
                        RECT trc{ 10, ry, std::max<LONG>(16L, mrc.left - 6L), ry + kRowH };
                        DrawTextW(mem, line, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }
                    SelectClipRgn(mem, nullptr);
                    DeleteObject(clip);

                    if (sb_w > 0 && list_h > 8) {
                        RECT trk{ cw - sb_w, list_top, cw, list_bot };
                        fill_r(trk, st->theme.sb_track);
                        const int thumb_h = std::max(24, (list_h * list_h) / std::max(1, total_h));
                        const int thumb_y = list_top + ((list_h - thumb_h) * st->scroll_y) / std::max(1, max_s);
                        RECT thb{ cw - sb_w + 2, thumb_y, cw - 2, thumb_y + thumb_h };
                        fill_r(thb, st->theme.sb_thumb);
                    }
                }

                // Bottom flat CSP status strip
                fill_r(RECT{ 0, list_bot, cw, ch }, st->theme.header_bg);
                fill_r(RECT{ 0, list_bot, cw, list_bot + 1 }, st->theme.group_border);
                SelectObject(mem, st->font_sm);
                SetTextColor(mem, st->theme.muted);
                RECT fr{ 8, list_bot + 1, cw - 8, ch };
                DrawTextW(mem, L"Double-click a branch to restore · Displaced steps stay saved",
                          -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, mold);
                DeleteObject(mbmp);
                DeleteDC(mem);
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_NCDESTROY: {
                if (st->font_ui) DeleteObject(st->font_ui);
                if (st->font_sm) DeleteObject(st->font_sm);
                if (st->font_bd) DeleteObject(st->font_bd);
                delete st;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return 0;
            }
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void show_hud_toast(const wchar_t* msg, const TurboConfigExt& ext) const noexcept {
        if (!ext.redo_recovery_hud || !msg) return;
        {
            std::lock_guard<std::mutex> lk(hud_mu_);
            wcsncpy_s(hud_text_, msg, _TRUNCATE);
        }
        hud_until_ms_.store(GetTickCount64() + 2400ULL, std::memory_order_release);
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && IsWindow(ch)) {
            InvalidateRect(ch, nullptr, FALSE);
        }
    }

    uint8_t*             exe_base_          = nullptr;
    uint64_t             canvas_vtable_va_  = 0;
    UndoGetStackFn       fn_get_stack_      = nullptr;
    UndoStepCountFn      fn_undo_count_     = nullptr;
    UndoStepCountFn      fn_redo_count_     = nullptr;
    StackListInsertFn    fn_list_insert_    = nullptr;
    StackEraseRangeFn    orig_erase_range_  = nullptr;
    UndoNotifyBatchRawFn orig_notify_batch_ = nullptr;

    std::atomic<void*>   active_model_{nullptr};
    std::atomic<HWND>    canvas_hwnd_{nullptr};
    std::atomic<bool>    suppress_capture_{false};

    mutable std::mutex                             mu_;
    uint64_t                                       next_branch_id_ = 0;
    std::unordered_map<void*, DocArchive>          docs_;
    std::unordered_map<void*, void*>               stack_to_model_;

    mutable std::mutex                             hud_mu_;
    mutable wchar_t                                hud_text_[160]{};
    mutable std::atomic<uint64_t>                  hud_until_ms_{0};

    CspNativePaletteHost                           palette_host_{};
    const TurboConfigExt*                          live_ext_ptr_ = nullptr;
};

} // namespace csp_turbo
