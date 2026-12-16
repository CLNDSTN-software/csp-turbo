#pragma once

#include "auto_tool_switch.hpp"
#include "config_and_stats.hpp"
#include "csp_native_palette_host.hpp"
#include "csp_theme.hpp"
#include "panel_space_pan.hpp"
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
#include <unordered_set>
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

    using QueryActiveModelFn = bool (*)(void*& out_model) noexcept;

    struct SavedBranch {
        uint64_t                    id               = 0;
        void*                       branch_point_cmd = nullptr; // nullptr == bottom of stack
        uint64_t                    bottom_epoch     = 0;       // matches DocArchive::bottom_epoch when branch_point_cmd == nullptr
        std::vector<BoostSharedPtr> commands;
        std::vector<std::wstring>   step_names;
        uint64_t                    saved_tick_ms    = 0;
        std::wstring                summary_label;
    };

    struct BranchPreview {
        uint64_t     id               = 0;
        uint64_t     parent_id        = 0;     // 0 = direct child of live trunk
        uint32_t     tree_depth       = 0;     // 0 = trunk child, 1+ = nested child branch
        uint32_t     steps_back       = 0;     // steps behind live stack tip
        uint32_t     child_count      = 0;     // archived direct children hanging off this branch
        size_t       step_count       = 0;     // steps in this branch segment
        size_t       total_path_steps = 0;     // full spliced step count from trunk anchor
        int32_t      root_bp_pos      = 0;
        void*        root_bp_cmd      = nullptr;
        uint64_t     saved_tick_ms    = 0;
        std::wstring label;
    };

    // Hover dwell for the live-preview branch picker: a row is live-previewed only after the pointer has
    // rested on it for kDwellMs, so sweeping across rows (e.g. over "Current Canvas" while entering the
    // popup) never swaps the canvas. Pure state machine; the Win32 one-shot timer lives in picker_wnd_proc.
    enum class HoverAction : uint8_t { None = 0, Arm = 1, Cancel = 2 };

    struct PickerHoverDwell {
        static constexpr UINT_PTR kTimerId = 0x5202u;
        static constexpr UINT     kDwellMs = 90u;

        int pending_row = -1;

        HoverAction on_hover(int row, int sel_row) noexcept {
            if (row < 0 || row == sel_row) {
                if (pending_row < 0) return HoverAction::None;
                pending_row = -1;
                return HoverAction::Cancel;
            }
            if (row == pending_row) return HoverAction::None; // keep the running dwell
            pending_row = row;
            return HoverAction::Arm;
        }

        // Dwell elapsed: returns the row to preview, or -1 when the pointer is no longer on the pending row.
        int on_timer(int pointer_row) noexcept {
            const int r = pending_row;
            pending_row = -1;
            return (r >= 0 && r == pointer_row) ? r : -1;
        }

        bool cancel() noexcept {
            const bool had = (pending_row >= 0);
            pending_row = -1;
            return had;
        }

        bool armed() const noexcept { return pending_row >= 0; }
    };

    // Popup origin: Row 1 (the auto-previewed newest branch) opens vertically centred beside the cursor,
    // so moving straight into the popup lands on it instead of sweeping across "0. Current Canvas".
    static POINT compute_picker_popup_origin(
        POINT       cursor,
        int         win_w,
        int         win_h,
        int         row_count,
        const RECT* work
    ) noexcept {
        const int anchor_row = (row_count > 1) ? 1 : 0;
        int x = cursor.x + 12;
        int y = cursor.y - (LivePickerContext::kHeaderH + anchor_row * LivePickerContext::kRowH +
                            LivePickerContext::kRowH / 2);
        if (work) {
            if (x + win_w > work->right)  x = std::max<int>(work->left, cursor.x - win_w - 12);
            if (y + win_h > work->bottom) y = std::max<int>(work->top,  work->bottom - win_h - 8);
            if (x < work->left)           x = work->left + 8;
            if (y < work->top)            y = work->top + 8;
        }
        return POINT{ x, y };
    }

    using DiagLogFn     = void (*)(const char*);
    using RepaintHookFn = void (*)(void* user) noexcept;

    void bind_diag_log(DiagLogFn fn) noexcept { diag_log_fn_ = fn; }

    // Test seam (tests only): inject fake CSP undo-stack primitives and observe canvas repaints.
    void test_bind_stack_ops(
        UndoStepCountFn   undo,
        UndoStepCountFn   redo,
        StackListInsertFn insert,
        StackEraseRangeFn erase
    ) noexcept {
        fn_undo_count_    = undo;
        fn_redo_count_    = redo;
        fn_list_insert_   = insert;
        orig_erase_range_ = erase;
    }

    void test_set_repaint_hook(RepaintHookFn fn, void* user) noexcept {
        repaint_hook_      = fn;
        repaint_hook_user_ = user;
    }

    uint64_t test_hud_until_ms() const noexcept {
        return hud_until_ms_.load(std::memory_order_acquire);
    }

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

    bool is_palette_visible() const noexcept { return palette_host_.is_visible(); }

    void hide_for_stock_mode() noexcept {
        palette_host_.hide();
        if (hud_until_ms_.exchange(0ULL, std::memory_order_acq_rel) != 0ULL) {
            if (HWND ch = canvas_hwnd_.load(std::memory_order_acquire); ch && IsWindow(ch)) {
                RECT cr{};
                if (GetClientRect(ch, &cr) && cr.right > 0 && cr.bottom > 0) {
                    RECT hrc{ 0, 0, cr.right, (cr.bottom < 96) ? cr.bottom : 96 };
                    RedrawWindow(ch, &hrc, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                }
            }
        }
    }

    void bind_live_ext_ptr(const TurboConfigExt* ext) noexcept {
        live_ext_ptr_ = ext;
    }

    void bind_active_model_query(QueryActiveModelFn fn) noexcept {
        fn_query_active_model_ = fn;
    }

    uint64_t archive_revision() const noexcept {
        return archive_rev_.load(std::memory_order_acquire);
    }

    void* resolve_active_canvas_model() const noexcept {
        if (fn_query_active_model_) {
            void* live = nullptr;
            if (fn_query_active_model_(live)) {
                if (live && canvas_vtable_va_ && !is_canvas_model_seh(live)) {
                    live = nullptr;
                }
                active_model_.store(live, std::memory_order_release);
                return live;
            }
        }
        return active_model_.load(std::memory_order_acquire);
    }

    void bind_trampolines(
        StackEraseRangeFn    orig_erase,
        UndoNotifyBatchRawFn orig_notify_batch
    ) noexcept {
        orig_erase_range_  = orig_erase;
        orig_notify_batch_ = orig_notify_batch;
    }

    void note_active_canvas_model(void* model) noexcept {
        if (!model || (canvas_vtable_va_ && !is_canvas_model_seh(model))) return;
        void* prev = active_model_.exchange(model, std::memory_order_acq_rel);
        if (prev != model) {
            invalidate_palette_ui();
        }
    }

    void note_canvas_hwnd(HWND hwnd) noexcept {
        if (hwnd && IsWindow(hwnd)) {
            canvas_hwnd_.store(hwnd, std::memory_order_release);
        }
    }

    bool force_notify_active_model() noexcept {
        void* model = resolve_active_canvas_model();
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

        // Detect bottom-of-stack max_undo eviction ([list_head->next .. cutoff) with last != list_head)
        // so branches anchored to nullptr (pre-history blank state) are cleanly invalidated.
        if (last != list_head) {
            if (is_list_first_node_seh(list_head, first)) {
                std::lock_guard<std::mutex> lk(mu_);
                auto dit = docs_.find(canvas_model);
                if (dit != docs_.end()) {
                    ++dit->second.bottom_epoch;
                    archive_rev_.fetch_add(1, std::memory_order_release);
                }
            }
            return;
        }

        // Only archive redo-tail truncation: [cursor .. list_head)
        active_model_.store(canvas_model, std::memory_order_release);

        const size_t max_steps_cap = std::clamp<size_t>(ext.redo_recovery_max_steps, 10u, 5000u);
        SavedBranch br{};
        if (!capture_range_seh(first, last, list_head, max_steps_cap, br)) return;
        if (br.commands.empty()) return;

        // Snapshot surviving trunk prefix [list_head->next .. first) before CSP erases [first .. list_head)
        StackSnapshot snap{};
        snapshot_stack_seh(stack, first, snap);

        std::vector<BoostSharedPtr> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& doc = docs_[canvas_model];
            doc.last_stack = stack;
            stack_to_model_[stack] = canvas_model;

            br.id            = ++next_branch_id_;
            br.bottom_epoch  = doc.bottom_epoch;
            br.saved_tick_ms = GetTickCount64();
            br.summary_label = format_branch_summary(br.step_names);

            // Deduplicate if identical head+count already archived at same branch point
            for (auto it = doc.branches.begin(); it != doc.branches.end(); ++it) {
                if (it->branch_point_cmd == br.branch_point_cmd &&
                    it->bottom_epoch == br.bottom_epoch &&
                    it->commands.size() == br.commands.size() &&
                    !it->commands.empty() &&
                    it->commands[0].ptr == br.commands[0].ptr) {
                    move_branch_cmds_to_vec(*it, to_release);
                    doc.branches.erase(it);
                    break;
                }
            }

            doc.branches.insert(doc.branches.begin(), std::move(br));
            enforce_limits_locked(doc, ext, snap.valid ? &snap : nullptr, to_release);
            archive_rev_.fetch_add(1, std::memory_order_release);
        }
        release_cmd_vec(to_release);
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
            archive_rev_.fetch_add(1, std::memory_order_release);
        }
        for (auto& br : to_release) {
            release_branch_commands(br);
        }
        invalidate_palette_ui();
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
            archive_rev_.fetch_add(1, std::memory_order_release);
        }
        for (auto& br : to_release) {
            release_branch_commands(br);
        }
        invalidate_palette_ui();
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
            archive_rev_.fetch_add(1, std::memory_order_release);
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
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::RedoRecovery)) return false;

        bool consumed = false;
        (void)crash_shield_call(ShieldEngine::RedoRecovery, "redo_pretranslate", [&]() {
            const ParsedRedoHotkey hk = parse_redo_hotkey(ext.redo_recovery_hotkey);
            if (static_cast<uint32_t>(msg->wParam) != hk.vk) return;

            const bool ctrl_down  = ((GetKeyState(VK_CONTROL) & 0x8000) != 0);
            const bool shift_down = ((GetKeyState(VK_SHIFT)   & 0x8000) != 0);
            const bool alt_down   = ((GetKeyState(VK_MENU)    & 0x8000) != 0);
            if (ctrl_down != hk.ctrl || shift_down != hk.shift || alt_down != hk.alt) return;

            trigger_recovery_on_ui_thread(ext, owner_hwnd, false);
            consumed = true;
        });
        return consumed;
    }

    // Callable both from hotkey and from the Experimental tab's "Recover Overwritten Redo" button!
    bool trigger_recovery_on_ui_thread(
        const TurboConfigExt& ext,
        HWND                  owner_hwnd,
        bool                  force_picker
    ) noexcept {
        if (!ext.feature_redo_recovery ||
            CrashShieldRegistry::get().is_tripped(ShieldEngine::RedoRecovery)) {
            return false;
        }
        bool ok = false;
        (void)crash_shield_call(ShieldEngine::RedoRecovery, "redo_trigger", [&]() {
            ok = trigger_recovery_on_ui_thread_impl(ext, owner_hwnd, force_picker);
        });
        return ok;
    }

    bool trigger_recovery_on_ui_thread_impl(
        const TurboConfigExt& ext,
        HWND                  owner_hwnd,
        bool                  force_picker
    ) noexcept {
        if (!ext.feature_redo_recovery) return false;
        if (!fn_get_stack_ || !fn_undo_count_ || !fn_redo_count_ || !fn_list_insert_ || !orig_erase_range_) {
            show_hud_toast(L"Redo Recovery unavailable (hooks missing)", ext);
            return false;
        }

        void* model = resolve_active_canvas_model();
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

        // Resolve full reachable undo tree (including nested child branches!) and prune genuinely dead roots
        StackSnapshot snap{};
        snapshot_stack_seh(sp_stack.ptr, nullptr, snap);
        std::vector<BranchPreview> previews;
        {
            std::vector<BoostSharedPtr> to_release;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto dit = docs_.find(model);
                if (dit != docs_.end()) {
                    std::vector<ResolvedBranch> resolved;
                    std::vector<uint64_t> unreachable;
                    resolve_tree_locked(dit->second, snap.valid ? &snap : nullptr, resolved, unreachable);
                    if (!unreachable.empty()) {
                        erase_ids_locked(dit->second, unreachable, to_release);
                        archive_rev_.fetch_add(1, std::memory_order_release);
                    }
                    previews.reserve(resolved.size());
                    for (const auto& rb : resolved) {
                        previews.push_back(to_branch_preview(rb));
                    }
                }
            }
            release_cmd_vec(to_release);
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
        void* model = resolve_active_canvas_model();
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

        const size_t max_steps_cap = std::clamp<size_t>(ext.redo_recovery_max_steps, 10u, 5000u);
        SavedBranch br{};
        if (!capture_range_seh(cursor, list_head, list_head, max_steps_cap, br) || br.commands.empty()) {
            return false;
        }

        StackSnapshot snap{};
        snapshot_stack_seh(sp_stack.ptr, nullptr, snap);

        std::wstring lbl = (label && label[0]) ? std::wstring(label) : format_branch_summary(br.step_names);
        std::vector<BoostSharedPtr> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& doc = docs_[model];
            doc.last_stack = sp_stack.ptr;
            stack_to_model_[sp_stack.ptr] = model;

            br.id            = ++next_branch_id_;
            br.bottom_epoch  = doc.bottom_epoch;
            br.saved_tick_ms = GetTickCount64();
            br.summary_label = lbl;

            doc.branches.insert(doc.branches.begin(), std::move(br));
            enforce_limits_locked(doc, ext, snap.valid ? &snap : nullptr, to_release);
            archive_rev_.fetch_add(1, std::memory_order_release);
        }
        release_cmd_vec(to_release);
        invalidate_palette_ui();
        show_hud_toast((L"Bookmarked redo branch: " + lbl).c_str(), ext);
        return true;
    }

    struct StatusSnapshot {
        bool         has_active_canvas = false;
        size_t       branch_count      = 0;
        size_t       total_steps       = 0;
        std::wstring latest_label;
    };

    StatusSnapshot get_active_status() const noexcept {
        StatusSnapshot snap{};
        void* model = resolve_active_canvas_model();
        if (!model) return snap;
        snap.has_active_canvas = true;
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

    // Synthetic test helpers (safe with nullptr control blocks; no CSP hooks needed)
    uint64_t test_add_synthetic_branch(
        void*                           model,
        void*                           branch_point_cmd,
        const std::vector<void*>&       cmd_ptrs,
        const std::wstring&             label,
        uint64_t                        tick_ms,
        const TurboConfigExt&           ext,
        const std::vector<void*>*       opt_trunk = nullptr
    ) {
        if (!model || cmd_ptrs.empty()) return 0;
        SavedBranch br{};
        br.branch_point_cmd = branch_point_cmd;
        for (size_t i = 0; i < cmd_ptrs.size(); ++i) {
            br.commands.push_back(BoostSharedPtr{ cmd_ptrs[i], nullptr });
            br.step_names.push_back(label.empty() ? L"Stroke" : label);
        }
        StackSnapshot snap{};
        if (opt_trunk) {
            snap.valid     = true;
            snap.stack_len = static_cast<int32_t>(opt_trunk->size());
            snap.cur_pos   = snap.stack_len;
            snap.trunk_pos[nullptr] = 0;
            for (size_t i = 0; i < opt_trunk->size(); ++i) {
                snap.trunk_pos[(*opt_trunk)[i]] = static_cast<int32_t>(i + 1);
            }
        }
        uint64_t out_id = 0;
        std::vector<BoostSharedPtr> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& doc = docs_[model];
            br.id            = ++next_branch_id_;
            br.bottom_epoch  = doc.bottom_epoch;
            br.saved_tick_ms = tick_ms;
            br.summary_label = label.empty() ? format_branch_summary(br.step_names) : label;
            out_id           = br.id;
            doc.branches.insert(doc.branches.begin(), std::move(br));
            enforce_limits_locked(doc, ext, snap.valid ? &snap : nullptr, to_release);
            archive_rev_.fetch_add(1, std::memory_order_release);
        }
        return out_id;
    }

    bool test_query_active_tree(
        std::vector<BranchPreview>& out_previews,
        const std::vector<void*>*   opt_trunk = nullptr
    ) const {
        out_previews.clear();
        void* model = resolve_active_canvas_model();
        if (!model) return false;
        StackSnapshot snap{};
        if (opt_trunk) {
            snap.valid     = true;
            snap.stack_len = static_cast<int32_t>(opt_trunk->size());
            snap.cur_pos   = snap.stack_len;
            snap.trunk_pos[nullptr] = 0;
            for (size_t i = 0; i < opt_trunk->size(); ++i) {
                snap.trunk_pos[(*opt_trunk)[i]] = static_cast<int32_t>(i + 1);
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        auto dit = docs_.find(model);
        if (dit == docs_.end()) return true;
        std::vector<ResolvedBranch> resolved;
        std::vector<uint64_t> unreachable;
        resolve_tree_locked(dit->second, snap.valid ? &snap : nullptr, resolved, unreachable);
        out_previews.reserve(resolved.size());
        for (const auto& rb : resolved) out_previews.push_back(to_branch_preview(rb));
        return true;
    }

    bool test_simulate_nested_switch(
        void*                     model,
        uint64_t                  target_id,
        std::vector<void*>&       io_trunk,
        const TurboConfigExt&     ext
    ) {
        if (!model || !target_id) return false;
        StackSnapshot snap{};
        snap.valid     = true;
        snap.stack_len = static_cast<int32_t>(io_trunk.size());
        snap.cur_pos   = snap.stack_len;
        snap.trunk_pos[nullptr] = 0;
        for (size_t i = 0; i < io_trunk.size(); ++i) {
            snap.trunk_pos[io_trunk[i]] = static_cast<int32_t>(i + 1);
        }

        SplicePlan plan{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(model);
            if (dit == docs_.end()) return false;
            if (!build_splice_plan_locked(dit->second, snap, target_id, plan)) return false;
        }

        // Capture displaced trunk suffix from root_bp_pos .. end
        SavedBranch displaced{};
        displaced.branch_point_cmd = plan.root_bp_cmd;
        for (size_t i = static_cast<size_t>(plan.root_bp_pos); i < io_trunk.size(); ++i) {
            displaced.commands.push_back(BoostSharedPtr{ io_trunk[i], nullptr });
            displaced.step_names.push_back(L"TrunkStep");
        }

        // Splice combined_cmds onto io_trunk at root_bp_pos
        io_trunk.resize(static_cast<size_t>(plan.root_bp_pos));
        for (const auto& sp : plan.combined_cmds) {
            io_trunk.push_back(sp.ptr);
        }

        std::vector<BoostSharedPtr> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& doc = docs_[model];
            commit_splice_plan_locked(doc, plan, std::move(displaced), ext, to_release);
        }
        return true;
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
        void*                    last_stack   = nullptr;
        uint64_t                 bottom_epoch = 0;
        std::vector<SavedBranch> branches; // newest first
    };

    struct StackSnapshot {
        bool                                     valid     = false;
        int32_t                                  cur_pos   = 0;
        int32_t                                  stack_len = 0;
        std::unordered_map<const void*, int32_t> trunk_pos; // cmd_px -> 1..stack_len (nullptr -> 0)
    };

    struct AncestorStep {
        uint64_t branch_id = 0;
        size_t   split_idx = 0;
        void*    split_cmd = nullptr;
    };

    struct ResolvedBranch {
        uint64_t                  branch_id        = 0;
        uint64_t                  parent_id        = 0;
        uint32_t                  tree_depth       = 0;
        uint32_t                  steps_back       = 0;
        uint32_t                  child_count      = 0;
        int32_t                   root_bp_pos      = 0;
        void*                     root_bp_cmd      = nullptr;
        size_t                    step_count       = 0;
        size_t                    total_path_steps = 0;
        uint64_t                  saved_tick_ms    = 0;
        std::wstring              label;
        std::vector<AncestorStep> ancestors; // outermost (trunk child) -> immediate parent
    };

    struct SplicePlan {
        bool                        valid        = false;
        uint64_t                    target_id    = 0;
        void*                       root_bp_cmd  = nullptr;
        int32_t                     root_bp_pos  = 0;
        size_t                      prefix_steps = 0;
        size_t                      target_steps = 0;
        std::wstring                label;
        std::vector<AncestorStep>   ancestors;
        std::vector<BoostSharedPtr> combined_cmds;
    };

    static BranchPreview to_branch_preview(const ResolvedBranch& rb) {
        BranchPreview bp{};
        bp.id               = rb.branch_id;
        bp.parent_id        = rb.parent_id;
        bp.tree_depth       = rb.tree_depth;
        bp.steps_back       = rb.steps_back;
        bp.child_count      = rb.child_count;
        bp.step_count       = rb.step_count;
        bp.total_path_steps = rb.total_path_steps;
        bp.root_bp_pos      = rb.root_bp_pos;
        bp.root_bp_cmd      = rb.root_bp_cmd;
        bp.saved_tick_ms    = rb.saved_tick_ms;
        bp.label            = rb.label;
        return bp;
    }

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

    static void release_cmd_vec(std::vector<BoostSharedPtr>& cmds) noexcept {
        for (auto& sp : cmds) {
            release_sp_seh(sp);
        }
        cmds.clear();
    }

    static void move_branch_cmds_to_vec(SavedBranch& br, std::vector<BoostSharedPtr>& dst) {
        for (auto& sp : br.commands) {
            dst.push_back(sp);
        }
        br.commands.clear();
    }

    static void release_branch_commands(SavedBranch& br) noexcept {
        for (auto& sp : br.commands) {
            release_sp_seh(sp);
        }
        br.commands.clear();
    }

    static bool is_list_first_node_seh(PWDoCommandListNode* list_head, PWDoCommandListNode* node) noexcept {
        if (!list_head || !node) return false;
        __try {
            return list_head->next == node;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_stack_heads_seh(
        const void*           stack,
        PWDoCommandListNode*& out_head,
        PWDoCommandListNode*& out_first,
        PWDoCommandListNode*& out_cursor
    ) noexcept {
        out_head   = nullptr;
        out_first  = nullptr;
        out_cursor = nullptr;
        if (!stack) return false;
        __try {
            const auto* s = reinterpret_cast<const uint8_t*>(stack);
            out_head      = *reinterpret_cast<PWDoCommandListNode* const*>(s + 0x00);
            out_cursor    = *reinterpret_cast<PWDoCommandListNode* const*>(s + 0x20);
            if (!out_head || !out_cursor) return false;
            out_first = out_head->next;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_head   = nullptr;
            out_first  = nullptr;
            out_cursor = nullptr;
            return false;
        }
    }

    static bool snapshot_stack_seh(
        const void*          stack,
        PWDoCommandListNode* stop_before_node,
        StackSnapshot&       out_snap
    ) noexcept {
        out_snap.valid     = false;
        out_snap.cur_pos   = 0;
        out_snap.stack_len = 0;
        out_snap.trunk_pos.clear();
        if (!stack) return false;

        PWDoCommandListNode* list_head = nullptr;
        PWDoCommandListNode* cur       = nullptr;
        PWDoCommandListNode* cursor    = nullptr;
        if (!read_stack_heads_seh(stack, list_head, cur, cursor) || !list_head) return false;

        out_snap.trunk_pos[nullptr] = 0;
        bool found_cur = (cursor == cur);
        int32_t idx = 0;
        int guard = 0;
        while (cur && cur != list_head && cur != stop_before_node && guard < 65536) {
            ++guard;
            if (cur == cursor) {
                out_snap.cur_pos = idx;
                found_cur        = true;
            }
            PWDoCommandListNode* next_node = nullptr;
            BoostSharedPtr sp{ nullptr, nullptr };
            if (!read_node_step_seh(cur, next_node, sp)) {
                out_snap.trunk_pos.clear();
                return false;
            }
            ++idx;
            if (sp.ptr) {
                out_snap.trunk_pos[sp.ptr] = idx;
            }
            cur = next_node;
        }
        if (!found_cur && (cursor == list_head || cursor == stop_before_node)) {
            out_snap.cur_pos = idx;
            found_cur        = true;
        }
        out_snap.stack_len = idx;
        if (!found_cur) out_snap.cur_pos = idx;
        out_snap.valid = true;
        return true;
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
        size_t               max_steps_cap,
        SavedBranch&         out_br
    ) noexcept {
        out_br.commands.clear();
        out_br.step_names.clear();
        out_br.branch_point_cmd = nullptr;
        if (!first || !last || !list_head || first == last) return false;

        if (!read_branch_point_seh(first, list_head, out_br.branch_point_cmd)) {
            return false;
        }

        const size_t limit = std::clamp<size_t>(max_steps_cap, 10u, 8192u);
        PWDoCommandListNode* cur = first;
        size_t guard = 0;
        while (cur && cur != last && guard < limit) {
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

    // Resolve full multi-level undo tree (trunk children + arbitrarily nested sub-branches).
    // When snap != nullptr && snap->valid, strictly verifies reachability to CSP's live stack.
    // When snap == nullptr, resolves parent->child relationships among archived branches for display.
    static void resolve_tree_locked(
        const DocArchive&            doc,
        const StackSnapshot*         snap,
        std::vector<ResolvedBranch>& out_ordered,
        std::vector<uint64_t>&       out_unreachable
    ) {
        out_ordered.clear();
        out_unreachable.clear();
        const size_t n = doc.branches.size();
        if (n == 0) return;

        const bool have_snap = (snap && snap->valid);
        struct CmdOwner { size_t br_idx; size_t cmd_idx; };
        std::unordered_map<const void*, CmdOwner> cmd_owner;
        cmd_owner.reserve(n * 8);
        for (size_t i = 0; i < n; ++i) {
            const auto& br = doc.branches[i];
            for (size_t k = 0; k < br.commands.size(); ++k) {
                const void* p = br.commands[k].ptr;
                if (!p) continue;
                if (have_snap && snap->trunk_pos.find(p) != snap->trunk_pos.end()) continue;
                if (cmd_owner.find(p) == cmd_owner.end()) {
                    cmd_owner[p] = CmdOwner{ i, k };
                }
            }
        }

        std::vector<ResolvedBranch> raw;
        raw.reserve(n);
        std::unordered_map<uint64_t, size_t> id_to_raw;
        id_to_raw.reserve(n);

        for (size_t i = 0; i < n; ++i) {
            const auto& br = doc.branches[i];
            std::vector<AncestorStep> rev_anc;
            std::unordered_set<size_t> visited;
            visited.insert(i);

            size_t cur_idx = i;
            bool reachable = false;
            int32_t root_pos = 0;
            void* root_cmd = nullptr;

            for (int depth_guard = 0; depth_guard < 64; ++depth_guard) {
                const auto& cur_br = doc.branches[cur_idx];
                void* bp = cur_br.branch_point_cmd;

                if (have_snap) {
                    if (bp == nullptr) {
                        if (cur_br.bottom_epoch == doc.bottom_epoch) {
                            reachable = true;
                            root_pos  = 0;
                            root_cmd  = nullptr;
                        }
                        break;
                    }
                    auto tit = snap->trunk_pos.find(bp);
                    if (tit != snap->trunk_pos.end()) {
                        reachable = true;
                        root_pos  = tit->second;
                        root_cmd  = bp;
                        break;
                    }
                    auto oit = cmd_owner.find(bp);
                    if (oit != cmd_owner.end() && visited.find(oit->second.br_idx) == visited.end()) {
                        const size_t p_idx = oit->second.br_idx;
                        rev_anc.push_back(AncestorStep{ doc.branches[p_idx].id, oit->second.cmd_idx, bp });
                        visited.insert(p_idx);
                        cur_idx = p_idx;
                        continue;
                    }
                    break;
                } else {
                    if (bp != nullptr) {
                        auto oit = cmd_owner.find(bp);
                        if (oit != cmd_owner.end() && visited.find(oit->second.br_idx) == visited.end()) {
                            const size_t p_idx = oit->second.br_idx;
                            rev_anc.push_back(AncestorStep{ doc.branches[p_idx].id, oit->second.cmd_idx, bp });
                            visited.insert(p_idx);
                            cur_idx = p_idx;
                            continue;
                        }
                    }
                    reachable = true;
                    root_pos  = 0;
                    root_cmd  = bp;
                    break;
                }
            }

            if (!reachable) {
                out_unreachable.push_back(br.id);
                continue;
            }

            std::reverse(rev_anc.begin(), rev_anc.end());
            ResolvedBranch rb{};
            rb.branch_id     = br.id;
            rb.parent_id     = rev_anc.empty() ? 0ULL : rev_anc.back().branch_id;
            rb.tree_depth    = static_cast<uint32_t>(rev_anc.size());
            rb.root_bp_pos   = root_pos;
            rb.root_bp_cmd   = root_cmd;
            rb.steps_back    = (have_snap && snap->stack_len > root_pos)
                               ? static_cast<uint32_t>(snap->stack_len - root_pos) : 0u;
            rb.step_count    = br.commands.size();
            size_t total_st  = br.commands.size();
            for (const auto& anc : rev_anc) total_st += (anc.split_idx + 1u);
            rb.total_path_steps = total_st;
            rb.saved_tick_ms    = br.saved_tick_ms;
            rb.label            = br.summary_label;
            rb.ancestors        = std::move(rev_anc);

            id_to_raw[rb.branch_id] = raw.size();
            raw.push_back(std::move(rb));
        }

        // Compute direct child counts and build parent -> children adjacency list
        std::unordered_map<uint64_t, std::vector<size_t>> children_of;
        for (size_t i = 0; i < raw.size(); ++i) {
            uint64_t pid = raw[i].parent_id;
            if (pid != 0 && id_to_raw.find(pid) == id_to_raw.end()) {
                pid = 0;
                raw[i].parent_id = 0;
            }
            children_of[pid].push_back(i);
            if (pid != 0) {
                ++raw[id_to_raw[pid]].child_count;
            }
        }

        // Compute newest activity timestamp per subtree so recently touched subtrees float to top
        std::vector<uint64_t> sub_tick(raw.size(), 0ULL);
        std::vector<uint8_t>  sub_done(raw.size(), 0u);
        auto compute_sub_tick = [&](auto&& self_fn, size_t idx) -> uint64_t {
            if (sub_done[idx]) return sub_tick[idx];
            sub_done[idx] = 1u;
            uint64_t best = raw[idx].saved_tick_ms;
            auto cit = children_of.find(raw[idx].branch_id);
            if (cit != children_of.end()) {
                for (size_t cidx : cit->second) {
                    const uint64_t ct = self_fn(self_fn, cidx);
                    if (ct > best) best = ct;
                }
            }
            sub_tick[idx] = best;
            return best;
        };
        for (size_t i = 0; i < raw.size(); ++i) compute_sub_tick(compute_sub_tick, i);

        for (auto& kv : children_of) {
            auto& vec = kv.second;
            std::sort(vec.begin(), vec.end(), [&](size_t a, size_t b) {
                if (sub_tick[a] != sub_tick[b]) return sub_tick[a] > sub_tick[b];
                if (raw[a].saved_tick_ms != raw[b].saved_tick_ms) return raw[a].saved_tick_ms > raw[b].saved_tick_ms;
                return raw[a].branch_id > raw[b].branch_id;
            });
        }

        out_ordered.reserve(raw.size());
        auto emit_dfs = [&](auto&& self_fn, uint64_t parent_id) -> void {
            auto cit = children_of.find(parent_id);
            if (cit == children_of.end()) return;
            for (size_t idx : cit->second) {
                const uint64_t bid = raw[idx].branch_id;
                out_ordered.push_back(raw[idx]);
                self_fn(self_fn, bid);
            }
        };
        emit_dfs(emit_dfs, 0ULL);
    }

    static void erase_ids_locked(
        DocArchive&                   doc,
        const std::vector<uint64_t>&  ids,
        std::vector<BoostSharedPtr>&  out_release
    ) {
        if (ids.empty()) return;
        std::unordered_set<uint64_t> kill_set(ids.begin(), ids.end());
        for (auto it = doc.branches.begin(); it != doc.branches.end(); ) {
            if (kill_set.find(it->id) != kill_set.end()) {
                move_branch_cmds_to_vec(*it, out_release);
                it = doc.branches.erase(it);
            } else {
                ++it;
            }
        }
    }

    static void erase_branch_and_descendants_locked(
        DocArchive&                  doc,
        uint64_t                     root_id,
        const StackSnapshot*         snap,
        std::vector<BoostSharedPtr>& out_release
    ) {
        const bool have_snap = (snap && snap->valid);
        std::unordered_set<uint64_t> kill_ids;
        std::unordered_set<const void*> dead_cmds;
        kill_ids.insert(root_id);

        bool grew = true;
        while (grew) {
            grew = false;
            for (const auto& br : doc.branches) {
                if (kill_ids.find(br.id) != kill_ids.end()) {
                    for (const auto& sp : br.commands) {
                        if (sp.ptr && (!have_snap || snap->trunk_pos.find(sp.ptr) == snap->trunk_pos.end())) {
                            if (dead_cmds.insert(sp.ptr).second) grew = true;
                        }
                    }
                }
            }
            for (const auto& br : doc.branches) {
                if (kill_ids.find(br.id) != kill_ids.end()) continue;
                if (br.branch_point_cmd && dead_cmds.find(br.branch_point_cmd) != dead_cmds.end()) {
                    kill_ids.insert(br.id);
                    grew = true;
                }
            }
        }
        std::vector<uint64_t> vec(kill_ids.begin(), kill_ids.end());
        erase_ids_locked(doc, vec, out_release);
    }

    static bool branch_has_archived_children_locked(
        const DocArchive&    doc,
        size_t               idx,
        const StackSnapshot* snap
    ) {
        if (idx >= doc.branches.size()) return false;
        const bool have_snap = (snap && snap->valid);
        std::unordered_set<const void*> own_cmds;
        for (const auto& sp : doc.branches[idx].commands) {
            if (sp.ptr && (!have_snap || snap->trunk_pos.find(sp.ptr) == snap->trunk_pos.end())) {
                own_cmds.insert(sp.ptr);
            }
        }
        if (own_cmds.empty()) return false;
        for (size_t j = 0; j < doc.branches.size(); ++j) {
            if (j == idx) continue;
            if (doc.branches[j].branch_point_cmd &&
                own_cmds.find(doc.branches[j].branch_point_cmd) != own_cmds.end()) {
                return true;
            }
        }
        return false;
    }

    static uint64_t pick_evict_candidate_locked(
        const DocArchive&          doc,
        const std::vector<size_t>& indices,
        const StackSnapshot*       snap
    ) {
        if (indices.empty()) return 0;
        bool found_leaf = false;
        size_t best_leaf = indices[0];
        size_t best_any  = indices[0];
        auto is_older = [&](size_t a, size_t b) {
            const auto& ba = doc.branches[a];
            const auto& bb = doc.branches[b];
            if (ba.saved_tick_ms != bb.saved_tick_ms) return ba.saved_tick_ms < bb.saved_tick_ms;
            return ba.id < bb.id;
        };
        for (size_t idx : indices) {
            if (is_older(idx, best_any)) best_any = idx;
            if (!branch_has_archived_children_locked(doc, idx, snap)) {
                if (!found_leaf || is_older(idx, best_leaf)) {
                    best_leaf  = idx;
                    found_leaf = true;
                }
            }
        }
        return doc.branches[found_leaf ? best_leaf : best_any].id;
    }

    static void enforce_limits_locked(
        DocArchive&                  doc,
        const TurboConfigExt&        ext,
        const StackSnapshot*         snap,
        std::vector<BoostSharedPtr>& out_release
    ) noexcept {
        const size_t max_steps    = std::clamp<size_t>(ext.redo_recovery_max_steps,    10u, 5000u);
        const size_t max_children = std::clamp<size_t>(ext.redo_recovery_max_children, 1u,  64u);
        const size_t max_branches = std::max<size_t>(
            std::clamp<size_t>(ext.redo_recovery_max_branches, 1u, 256u),
            max_children
        );
        const size_t max_total_steps = std::max<size_t>(
            max_steps,
            std::min<size_t>(max_branches * max_steps, 16384u)
        );

        // 1. Per-branch depth cap (trim tail beyond max_steps cleanly)
        for (auto& br : doc.branches) {
            if (br.commands.size() > max_steps) {
                for (size_t k = max_steps; k < br.commands.size(); ++k) {
                    out_release.push_back(br.commands[k]);
                }
                br.commands.resize(max_steps);
                if (br.step_names.size() > max_steps) br.step_names.resize(max_steps);
                br.summary_label = format_branch_summary(br.step_names);
            }
        }

        // 2. Reachability + "How far back" depth cap when live stack snapshot is available
        if (snap && snap->valid) {
            std::vector<ResolvedBranch> resolved;
            std::vector<uint64_t> unreachable;
            resolve_tree_locked(doc, snap, resolved, unreachable);
            if (!unreachable.empty()) {
                erase_ids_locked(doc, unreachable, out_release);
            }
            std::vector<uint64_t> too_far_roots;
            for (const auto& rb : resolved) {
                if (rb.steps_back > max_steps) {
                    too_far_roots.push_back(rb.branch_id);
                }
            }
            for (uint64_t rid : too_far_roots) {
                erase_branch_and_descendants_locked(doc, rid, snap, out_release);
            }
        }

        // 3. Per-branch-point breadth cap ("How many children")
        for (int guard = 0; guard < 512; ++guard) {
            uint64_t evict_id = 0;
            for (size_t i = 0; i < doc.branches.size(); ++i) {
                const void* bp = doc.branches[i].branch_point_cmd;
                const uint64_t ep = doc.branches[i].bottom_epoch;
                std::vector<size_t> siblings;
                for (size_t j = 0; j < doc.branches.size(); ++j) {
                    if (doc.branches[j].branch_point_cmd == bp &&
                        (bp != nullptr || doc.branches[j].bottom_epoch == ep)) {
                        siblings.push_back(j);
                    }
                }
                if (siblings.size() > max_children) {
                    evict_id = pick_evict_candidate_locked(doc, siblings, snap);
                    break;
                }
            }
            if (!evict_id) break;
            erase_branch_and_descendants_locked(doc, evict_id, snap, out_release);
        }

        // 4. Per-canvas total branch cap (evict oldest leaf branches first)
        while (doc.branches.size() > max_branches) {
            std::vector<size_t> all_idx(doc.branches.size());
            for (size_t i = 0; i < doc.branches.size(); ++i) all_idx[i] = i;
            const uint64_t evict_id = pick_evict_candidate_locked(doc, all_idx, snap);
            if (!evict_id) break;
            erase_branch_and_descendants_locked(doc, evict_id, snap, out_release);
        }

        // 5. Per-canvas total step memory safety ceiling
        auto count_steps = [&]() -> size_t {
            size_t total = 0;
            for (const auto& b : doc.branches) total += b.commands.size();
            return total;
        };
        while (doc.branches.size() > 1 && count_steps() > max_total_steps) {
            std::vector<size_t> all_idx(doc.branches.size());
            for (size_t i = 0; i < doc.branches.size(); ++i) all_idx[i] = i;
            const uint64_t evict_id = pick_evict_candidate_locked(doc, all_idx, snap);
            if (!evict_id) break;
            erase_branch_and_descendants_locked(doc, evict_id, snap, out_release);
        }
    }

    static bool build_splice_plan_locked(
        const DocArchive&    doc,
        const StackSnapshot& snap,
        uint64_t             target_id,
        SplicePlan&          out_plan
    ) {
        out_plan = SplicePlan{};
        if (!snap.valid || !target_id) return false;

        std::vector<ResolvedBranch> resolved;
        std::vector<uint64_t> unreachable;
        resolve_tree_locked(doc, &snap, resolved, unreachable);

        const ResolvedBranch* target_rb = nullptr;
        for (const auto& rb : resolved) {
            if (rb.branch_id == target_id) {
                target_rb = &rb;
                break;
            }
        }
        if (!target_rb) return false;

        auto find_br = [&](uint64_t bid) -> const SavedBranch* {
            for (const auto& b : doc.branches) {
                if (b.id == bid) return &b;
            }
            return nullptr;
        };

        const SavedBranch* target_br = find_br(target_id);
        if (!target_br || target_br->commands.empty()) return false;

        out_plan.target_id   = target_id;
        out_plan.root_bp_cmd = target_rb->root_bp_cmd;
        out_plan.root_bp_pos = target_rb->root_bp_pos;
        out_plan.label       = target_br->summary_label;
        out_plan.ancestors   = target_rb->ancestors;
        out_plan.combined_cmds.reserve(target_rb->total_path_steps);

        size_t prefix_count = 0;
        for (const auto& anc : target_rb->ancestors) {
            const SavedBranch* abr = find_br(anc.branch_id);
            if (!abr || anc.split_idx >= abr->commands.size()) {
                release_cmd_vec(out_plan.combined_cmds);
                out_plan = SplicePlan{};
                return false;
            }
            for (size_t k = 0; k <= anc.split_idx; ++k) {
                BoostSharedPtr sp = abr->commands[k];
                retain_sp_seh(sp.ctrl);
                out_plan.combined_cmds.push_back(sp);
                ++prefix_count;
            }
        }
        for (const auto& sp_orig : target_br->commands) {
            BoostSharedPtr sp = sp_orig;
            retain_sp_seh(sp.ctrl);
            out_plan.combined_cmds.push_back(sp);
        }
        out_plan.prefix_steps = prefix_count;
        out_plan.target_steps = target_br->commands.size();
        out_plan.valid        = !out_plan.combined_cmds.empty();
        return out_plan.valid;
    }

    size_t commit_splice_plan_locked(
        DocArchive&                  doc,
        const SplicePlan&            plan,
        SavedBranch&&                displaced,
        const TurboConfigExt&        ext,
        std::vector<BoostSharedPtr>& out_release
    ) {
        // 1. Remove target branch from archive (its steps are now live on CSP's stack)
        for (auto it = doc.branches.begin(); it != doc.branches.end(); ++it) {
            if (it->id == plan.target_id) {
                move_branch_cmds_to_vec(*it, out_release);
                doc.branches.erase(it);
                break;
            }
        }

        // 2. For every spliced ancestor branch, keep its unapplied suffix anchored at split_cmd
        for (const auto& anc : plan.ancestors) {
            for (auto it = doc.branches.begin(); it != doc.branches.end(); ++it) {
                if (it->id != anc.branch_id) continue;
                const size_t cut = anc.split_idx + 1u;
                for (size_t k = 0; k < std::min(cut, it->commands.size()); ++k) {
                    out_release.push_back(it->commands[k]);
                }
                if (cut < it->commands.size()) {
                    it->branch_point_cmd = anc.split_cmd;
                    it->commands.erase(it->commands.begin(), it->commands.begin() + static_cast<ptrdiff_t>(cut));
                    if (cut < it->step_names.size()) {
                        it->step_names.erase(it->step_names.begin(), it->step_names.begin() + static_cast<ptrdiff_t>(cut));
                    } else {
                        it->step_names.clear();
                    }
                    it->summary_label = format_branch_summary(it->step_names);
                } else {
                    doc.branches.erase(it);
                }
                break;
            }
        }

        // 3. Store displaced active trunk tail back into archive
        if (!displaced.commands.empty()) {
            displaced.id            = ++next_branch_id_;
            displaced.bottom_epoch  = doc.bottom_epoch;
            displaced.saved_tick_ms = GetTickCount64();
            displaced.summary_label = format_branch_summary(displaced.step_names);
            if (ext.redo_recovery_multi_mode == kMultiLatestOnly) {
                for (auto& old : doc.branches) move_branch_cmds_to_vec(old, out_release);
                doc.branches.clear();
                doc.branches.push_back(std::move(displaced));
            } else if (ext.redo_recovery_multi_mode == kMultiCycle) {
                doc.branches.push_back(std::move(displaced));
            } else {
                doc.branches.insert(doc.branches.begin(), std::move(displaced));
            }
        }

        enforce_limits_locked(doc, ext, nullptr, out_release);
        archive_rev_.fetch_add(1, std::memory_order_release);
        return doc.branches.size();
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
        if (repaint_hook_) {
            repaint_hook_(repaint_hook_user_);
            return;
        }
        HWND ch = canvas_hwnd_.load(std::memory_order_acquire);
        if (ch && IsWindow(ch)) {
            InvalidateRect(ch, nullptr, FALSE);
            UpdateWindow(ch);
        }
    }

    struct InternalSpliceScope {
        bool prev;
        InternalSpliceScope() noexcept : prev(tls_in_internal_splice()) { tls_in_internal_splice() = true; }
        ~InternalSpliceScope() noexcept { tls_in_internal_splice() = prev; }
        InternalSpliceScope(const InternalSpliceScope&) = delete;
        InternalSpliceScope& operator=(const InternalSpliceScope&) = delete;
    };

    struct LivePickerContext {
        RedoRecoveryEngine*               engine               = nullptr;
        void*                             model                = nullptr;
        void*                             stack                = nullptr;
        const TurboConfigExt*             ext                  = nullptr;
        const std::vector<BranchPreview>* previews             = nullptr;
        int32_t                           min_bp_pos           = 0;
        int32_t                           orig_cur_pos         = 0;
        void*                             min_bp_cmd           = nullptr;
        std::vector<BoostSharedPtr>       baseline_cmds;
        std::vector<std::wstring>         baseline_names;

        uint64_t                          previewed_id         = 0;
        void*                             previewed_bp_cmd     = nullptr;
        int32_t                           previewed_bp_pos     = 0;
        size_t                            previewed_prefix     = 0;
        size_t                            previewed_steps      = 0;
        size_t                            previewed_total      = 0;
        std::wstring                      previewed_label;
        std::vector<AncestorStep>         previewed_ancestors;

        int                               sel_row              = 0; // 0 = Current Canvas, 1..N = previews[row-1]
        int                               row_count            = 1;
        int                               visible_rows         = 1;
        int                               scroll_row           = 0;
        bool                              done                 = false;
        bool                              confirmed            = false;
        uint64_t                          chosen_id            = 0;
        PickerHoverDwell                  hover{};
        CspThemePalette                   theme{};

        static constexpr int kHeaderH        = 30;
        static constexpr int kRowH           = 28;
        static constexpr int kFooterH        = 24;
        static constexpr int kWinW           = 460;
        static constexpr int kMaxVisibleRows = 16;

        void ensure_sel_visible() noexcept {
            const int vis = std::max(1, visible_rows);
            if (sel_row < scroll_row) scroll_row = sel_row;
            if (sel_row >= scroll_row + vis) scroll_row = sel_row - vis + 1;
            const int max_sr = std::max(0, row_count - vis);
            scroll_row = std::clamp(scroll_row, 0, max_sr);
        }
    };

    enum class PickerInitResult : uint8_t { Ok = 0, NoSnapshot = 1, BadBranchPoint = 2, CaptureFailed = 3 };

public:
    // Test seam: drives the real live-preview picker state machine (no popup window) against whatever
    // undo-stack primitives are bound, so tests can run it on a fake in-memory PWDoCommandStack.
    class PickerTestSession {
    public:
        explicit PickerTestSession(RedoRecoveryEngine& eng) noexcept : eng_(eng) {}
        ~PickerTestSession() {
            for (auto& sp : ctx_.baseline_cmds) release_sp_seh(sp);
            ctx_.baseline_cmds.clear();
        }
        PickerTestSession(const PickerTestSession&) = delete;
        PickerTestSession& operator=(const PickerTestSession&) = delete;

        bool begin(void* model, void* stack, const std::vector<BranchPreview>& previews, const TurboConfigExt& ext) {
            previews_ = previews;
            return eng_.picker_init_ctx(ctx_, model, stack, previews_, ext) == PickerInitResult::Ok;
        }
        void        preview_row(int row) noexcept             { eng_.picker_preview_row(ctx_, row); }
        HoverAction hover(int row) noexcept                   { return eng_.picker_on_hover_row(ctx_, row); }
        bool        hover_timer(int pointer_row) noexcept     { return eng_.picker_on_hover_timer(ctx_, pointer_row); }
        bool        nav_key(uint32_t vk) noexcept             { return eng_.picker_on_nav_key(ctx_, vk); }
        void        click_row(int row) noexcept               { eng_.picker_on_click_row(ctx_, row); }
        bool        finish(bool confirmed, uint64_t chosen_id, const TurboConfigExt& ext) noexcept {
            ctx_.confirmed = confirmed;
            ctx_.chosen_id = chosen_id;
            ctx_.done      = true;
            return eng_.picker_finish(ctx_, ext);
        }
        bool        finish_as_chosen(const TurboConfigExt& ext) noexcept { return eng_.picker_finish(ctx_, ext); }

        int      sel_row() const noexcept           { return ctx_.sel_row; }
        int      row_count() const noexcept         { return ctx_.row_count; }
        int      pending_hover_row() const noexcept { return ctx_.hover.pending_row; }
        uint64_t previewed_id() const noexcept      { return ctx_.previewed_id; }
        uint64_t chosen_id() const noexcept         { return ctx_.chosen_id; }
        bool     confirmed() const noexcept         { return ctx_.confirmed; }
        bool     done() const noexcept              { return ctx_.done; }
        int32_t  orig_cur_pos() const noexcept      { return ctx_.orig_cur_pos; }
        int32_t  min_bp_pos() const noexcept        { return ctx_.min_bp_pos; }
        uint64_t row_id(int row) const noexcept {
            return (row >= 1 && static_cast<size_t>(row) <= previews_.size()) ? previews_[static_cast<size_t>(row - 1)].id : 0;
        }

    private:
        RedoRecoveryEngine&        eng_;
        std::vector<BranchPreview> previews_;
        LivePickerContext          ctx_{};
    };

private:
    void diag_log(const char* msg) const noexcept {
        if (diag_log_fn_ && msg) diag_log_fn_(msg);
    }

    static void picker_clear_preview_state(LivePickerContext& ctx) noexcept {
        ctx.previewed_id     = 0;
        ctx.previewed_bp_cmd = nullptr;
        ctx.previewed_bp_pos = 0;
        ctx.previewed_prefix = 0;
        ctx.previewed_steps  = 0;
        ctx.previewed_total  = 0;
        ctx.previewed_label.clear();
        ctx.previewed_ancestors.clear();
    }

    // Moves CSP's undo cursor between two absolute stack positions, in either direction (0 steps when equal).
    void picker_move_cursor(void* model, int32_t from_pos, int32_t to_pos) noexcept {
        if (to_pos > from_pos) {
            redo_n_steps_seh(model, to_pos - from_pos);
        } else if (to_pos < from_pos) {
            undo_n_steps_seh(model, from_pos - to_pos);
        }
    }

    // Splices the captured baseline trunk back into CSP's stack, with no cursor walk to orig_cur_pos and no
    // repaint. Anchors at the previewed branch's root when it still sits at its recorded trunk position
    // (shortest undo walk, baseline_cmds[previewed_bp_pos - min_bp_pos ..] re-linked above it), otherwise at
    // the lowest branch point captured at open (full baseline). Each anchor is verified at its exact position
    // before anything is erased. On success the cursor sits at the anchor (out_anchor_pos).
    bool picker_splice_baseline(LivePickerContext& ctx, bool allow_previewed_anchor, int32_t& out_anchor_pos) noexcept {
        out_anchor_pos = 0;
        int32_t cur_pos = 0, bp_pos = 0;
        size_t  offset  = 0;
        bool    anchored = false;

        if (allow_previewed_anchor && ctx.previewed_id != 0) {
            const int32_t off = ctx.previewed_bp_pos - ctx.min_bp_pos;
            if (off >= 0 && static_cast<size_t>(off) <= ctx.baseline_cmds.size() &&
                find_branch_positions_seh(ctx.stack, ctx.previewed_bp_cmd, cur_pos, bp_pos) &&
                bp_pos == ctx.previewed_bp_pos) {
                offset   = static_cast<size_t>(off);
                anchored = true;
            }
        }
        if (!anchored) {
            if (!find_branch_positions_seh(ctx.stack, ctx.min_bp_cmd, cur_pos, bp_pos) || bp_pos != ctx.min_bp_pos) {
                return false;
            }
            offset = 0;
        }

        bool ok = false;
        {
            InternalSpliceScope scope;
            PWDoCommandListNode* list_head = nullptr;
            PWDoCommandListNode* cursor    = nullptr;
            if (navigate_to_bp_and_read_tail_seh(ctx.model, ctx.stack, cur_pos, bp_pos, list_head, cursor)) {
                const size_t n = ctx.baseline_cmds.size() - offset;
                ok = (n == 0)
                    ? erase_tail_only_seh(ctx.stack, list_head, cursor)
                    : erase_and_splice_seh(ctx.stack, list_head, cursor, ctx.baseline_cmds.data() + offset, n);
                // A failed splice leaves the stack untouched: walk the cursor back so the live preview stays applied.
                if (!ok) picker_move_cursor(ctx.model, bp_pos, cur_pos);
            }
        }
        if (ok) out_anchor_pos = bp_pos;
        return ok;
    }

    // restore_cursor_to_orig=false / repaint_now=false is the stack-only restore used between two branch
    // previews: the canvas is never redrawn as "Current Canvas" and the baseline tail above the anchor is
    // never redone. Row 0, Esc and cancel use the full restore (cursor back to orig, HUD cleared, 1 repaint).
    bool picker_restore_baseline(LivePickerContext& ctx, bool restore_cursor_to_orig = true, bool repaint_now = true) noexcept {
        if (ctx.previewed_id == 0) return true;

        int32_t anchor_pos = 0;
        if (!picker_splice_baseline(ctx, true, anchor_pos)) return false;

        picker_clear_preview_state(ctx);
        if (restore_cursor_to_orig) {
            picker_move_cursor(ctx.model, anchor_pos, ctx.orig_cur_pos);
        }
        if (repaint_now) {
            hud_until_ms_.store(0, std::memory_order_release);
            repaint_canvas_now();
        }
        return true;
    }

    static int picker_row_of_id(const LivePickerContext& ctx, uint64_t id) noexcept {
        if (!id || !ctx.previews) return -1;
        for (size_t i = 0; i < ctx.previews->size(); ++i) {
            if ((*ctx.previews)[i].id == id) return static_cast<int>(i + 1);
        }
        return -1;
    }

    // Brings canvas, stack and picker UI back to "Current Canvas" after a failed branch switch or commit.
    // stack_dirty=true re-splices the full baseline at the lowest branch point first (idempotent when the
    // stack already holds it); otherwise only the cursor is walked back to orig_cur_pos. Repaints once.
    void picker_recover_failed_switch(LivePickerContext& ctx, const char* stage, bool stack_dirty, bool clear_hud = true) noexcept {
        bool restored = false;
        if (stack_dirty) {
            int32_t anchor_pos = 0;
            if (picker_splice_baseline(ctx, false, anchor_pos)) {
                picker_move_cursor(ctx.model, anchor_pos, ctx.orig_cur_pos);
                restored = true;
            }
        }
        if (!restored && (!stack_dirty || ctx.previewed_id == 0)) {
            // Splices are transactional: with no live preview the stack still holds the baseline (a failed target
            // splice never erased anything), so only the cursor has to walk back to orig_cur_pos.
            int32_t cur_pos = 0, unused_bp = 0;
            if (find_branch_positions_seh(ctx.stack, nullptr, cur_pos, unused_bp)) {
                picker_move_cursor(ctx.model, cur_pos, ctx.orig_cur_pos);
                restored = true;
            }
        }
        if (restored) picker_clear_preview_state(ctx);
        ctx.hover.cancel();
        ctx.sel_row = restored ? 0 : std::max(0, picker_row_of_id(ctx, ctx.previewed_id));
        ctx.ensure_sel_visible();
        if (clear_hud && restored) hud_until_ms_.store(0, std::memory_order_release);

        if (picker_fail_logs_.fetch_add(1u, std::memory_order_relaxed) < 32u) {
            char buf[192]{};
            std::snprintf(buf, sizeof(buf),
                          "[RedoRecovery] live preview: branch switch failed at '%s'; %s",
                          stage ? stage : "?",
                          restored ? "restored Current Canvas" : "stack unreadable, kept last preview");
            diag_log(buf);
        }
        repaint_canvas_now();
    }

    void picker_preview_row(LivePickerContext& ctx, int row) noexcept {
        if (!ctx.previews || ctx.row_count <= 0) return;
        row = std::clamp(row, 0, ctx.row_count - 1);
        ctx.sel_row = row;
        ctx.ensure_sel_visible();

        if (row == 0) {
            if (!picker_restore_baseline(ctx, true, true)) {
                picker_recover_failed_switch(ctx, "restore-current", true);
            }
            return;
        }

        const uint64_t target_id = (*ctx.previews)[static_cast<size_t>(row - 1)].id;
        if (target_id == ctx.previewed_id) return;

        // 1. Stack-only restore: re-link the baseline trunk so the target's root anchor is in the stack,
        //    without redoing to orig_cur_pos and without repainting (no "Current Canvas" flash).
        if (!picker_restore_baseline(ctx, false, false)) {
            picker_recover_failed_switch(ctx, "restore", true);
            return;
        }

        // 2. Resolve the target against the restored trunk (linked list only; cursor position is irrelevant).
        StackSnapshot snap{};
        if (!snapshot_stack_seh(ctx.stack, nullptr, snap) || !snap.valid) {
            picker_recover_failed_switch(ctx, "snapshot", false);
            return;
        }

        SplicePlan plan{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(ctx.model);
            if (dit != docs_.end()) {
                build_splice_plan_locked(dit->second, snap, target_id, plan);
            }
        }
        if (!plan.valid || plan.combined_cmds.empty()) {
            release_cmd_vec(plan.combined_cmds);
            picker_recover_failed_switch(ctx, "plan", false);
            return;
        }

        struct PlanCleanup {
            std::vector<BoostSharedPtr>& v;
            ~PlanCleanup() noexcept { release_cmd_vec(v); }
        } plan_guard{ plan.combined_cmds };

        int32_t cur_pos = 0, bp_pos = 0;
        if (!find_branch_positions_seh(ctx.stack, plan.root_bp_cmd, cur_pos, bp_pos) || bp_pos != plan.root_bp_pos) {
            picker_recover_failed_switch(ctx, "position", false);
            return;
        }

        // 3. Walk the cursor straight from the restore anchor to the target's root (undo or redo), splice the
        //    target chain and redo to its tip; the canvas is repainted exactly once, showing the new branch.
        bool splice_ok = false;
        {
            InternalSpliceScope scope;
            PWDoCommandListNode* list_head = nullptr;
            PWDoCommandListNode* cursor    = nullptr;
            if (navigate_to_bp_and_read_tail_seh(ctx.model, ctx.stack, cur_pos, bp_pos, list_head, cursor)) {
                splice_ok = erase_and_splice_seh(ctx.stack, list_head, cursor,
                                                 plan.combined_cmds.data(), plan.combined_cmds.size());
            }
            if (splice_ok) {
                redo_n_steps_seh(ctx.model, static_cast<int32_t>(plan.combined_cmds.size()));
            }
        }
        if (!splice_ok) {
            picker_recover_failed_switch(ctx, "splice", true);
            return;
        }

        ctx.previewed_id        = target_id;
        ctx.previewed_bp_cmd    = plan.root_bp_cmd;
        ctx.previewed_bp_pos    = bp_pos;
        ctx.previewed_prefix    = plan.prefix_steps;
        ctx.previewed_steps     = plan.target_steps;
        ctx.previewed_total     = plan.combined_cmds.size();
        ctx.previewed_label     = plan.label;
        ctx.previewed_ancestors = std::move(plan.ancestors);

        wchar_t toast[160]{};
        std::swprintf(toast, 160, L"Live Preview  \u2022  +%zu %ls (%.*ls)",
                      ctx.previewed_steps, (ctx.previewed_steps == 1 ? L"step" : L"steps"),
                      36, ctx.previewed_label.c_str());
        if (ctx.ext && ctx.ext->redo_recovery_hud) {
            {
                std::lock_guard<std::mutex> lk(hud_mu_);
                wcsncpy_s(hud_text_, toast, _TRUNCATE);
            }
            hud_until_ms_.store(GetTickCount64() + 30000ULL, std::memory_order_release);
        }
        repaint_canvas_now();
    }

    HoverAction picker_on_hover_row(LivePickerContext& ctx, int row) noexcept {
        if (row >= ctx.row_count) row = -1;
        return ctx.hover.on_hover(row, ctx.sel_row);
    }

    bool picker_on_hover_timer(LivePickerContext& ctx, int pointer_row) noexcept {
        const int r = ctx.hover.on_timer(pointer_row);
        if (r < 0 || r >= ctx.row_count || r == ctx.sel_row) return false;
        picker_preview_row(ctx, r);
        return true;
    }

    // Keyboard navigation previews immediately and cancels any pending hover dwell.
    bool picker_on_nav_key(LivePickerContext& ctx, uint32_t vk) noexcept {
        if (ctx.row_count <= 0) return false;
        int target = -1;
        switch (vk) {
            case VK_DOWN:
            case VK_TAB:   target = (ctx.sel_row + 1) % ctx.row_count; break;
            case VK_UP:    target = (ctx.sel_row - 1 + ctx.row_count) % ctx.row_count; break;
            case VK_PRIOR: target = std::max(0, ctx.sel_row - ctx.visible_rows); break;
            case VK_NEXT:  target = std::min(ctx.row_count - 1, ctx.sel_row + ctx.visible_rows); break;
            case VK_HOME:  target = 0; break;
            case VK_END:   target = ctx.row_count - 1; break;
            default:       return false;
        }
        ctx.hover.cancel();
        picker_preview_row(ctx, target);
        return true;
    }

    // Click commits the clicked row immediately (no dwell) and cancels any pending hover dwell.
    static void picker_on_click_row(LivePickerContext& ctx, int row) noexcept {
        ctx.hover.cancel();
        if (row < 0 || row >= ctx.row_count || !ctx.previews) return;
        ctx.sel_row   = row;
        ctx.confirmed = (row > 0);
        ctx.chosen_id = (row > 0) ? (*ctx.previews)[static_cast<size_t>(row - 1)].id : 0;
        ctx.done      = true;
    }

    static int picker_row_at_client(const LivePickerContext& ctx, HWND hwnd, int x, int y) noexcept {
        RECT cr{};
        if (hwnd && GetClientRect(hwnd, &cr) && (x < cr.left || x >= cr.right)) return -1;
        const int rel = y - LivePickerContext::kHeaderH;
        if (rel < 0 || rel >= ctx.visible_rows * LivePickerContext::kRowH) return -1;
        const int row = ctx.scroll_row + (rel / LivePickerContext::kRowH);
        return (row >= 0 && row < ctx.row_count) ? row : -1;
    }

    static void picker_cancel_hover(HWND hwnd, LivePickerContext* ctx) noexcept {
        KillTimer(hwnd, PickerHoverDwell::kTimerId);
        if (ctx && ctx->hover.cancel()) InvalidateRect(hwnd, nullptr, FALSE);
    }

    static LRESULT CALLBACK picker_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept {
        try {
            return picker_wnd_proc_impl(hwnd, msg, wParam, lParam);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    static LRESULT picker_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        auto* ctx = reinterpret_cast<LivePickerContext*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
            case WM_NCCREATE: {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
                return cs != nullptr;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_MOUSEWHEEL: {
                if (!ctx) return 0;
                picker_cancel_hover(hwnd, ctx);
                const int max_sr = std::max(0, ctx->row_count - ctx->visible_rows);
                if (max_sr > 0) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    const int step  = (delta > 0) ? -3 : 3;
                    ctx->scroll_row = std::clamp(ctx->scroll_row + step, 0, max_sr);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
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
                    HBRUSH trk_br = CreateSolidBrush(th.sb_track);
                    HBRUSH thb_br = CreateSolidBrush(th.sb_thumb);
                    HPEN   sep_pn = CreatePen(PS_SOLID, 1, th.group_border);
                    HPEN   brd_pn = CreatePen(PS_SOLID, 1, th.accent_bdr);
                    HPEN   tre_pn = CreatePen(PS_SOLID, 1, th.muted);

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
                    wchar_t hdr_buf[128]{};
                    std::swprintf(hdr_buf, 128, L"Redo Branches (%zu)  \x00B7  Hover or \x2191\x2193 to Live-Preview",
                                  ctx->previews ? ctx->previews->size() : 0u);
                    RECT hdr_txt{ 12, 0, w - 12, LivePickerContext::kHeaderH };
                    DrawTextW(hdc, hdr_buf, -1, &hdr_txt,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                    SelectObject(hdc, sep_pn);
                    MoveToEx(hdc, 0, LivePickerContext::kHeaderH - 1, nullptr);
                    LineTo(hdc, w, LivePickerContext::kHeaderH - 1);

                    const bool need_sb = (ctx->row_count > ctx->visible_rows);
                    const int sb_w     = need_sb ? 10 : 0;
                    const int row_right = w - sb_w;
                    const int list_top  = LivePickerContext::kHeaderH;
                    const int list_h    = ctx->visible_rows * LivePickerContext::kRowH;

                    const uint64_t now = GetTickCount64();
                    for (int vr = 0; vr < ctx->visible_rows; ++vr) {
                        const int r = ctx->scroll_row + vr;
                        if (r >= ctx->row_count) break;
                        const int y0 = list_top + vr * LivePickerContext::kRowH;
                        RECT rrc{ 4, y0 + 1, row_right - 4, y0 + LivePickerContext::kRowH - 1 };
                        const bool is_sel = (r == ctx->sel_row);
                        if (is_sel) {
                            FillRect(hdc, &rrc, sel_br);
                        } else if (r == 0 || r == ctx->hover.pending_row) {
                            FillRect(hdc, &rrc, cur_br);
                        }

                        if (f_row) SelectObject(hdc, f_row);
                        int text_left = 12;
                        wchar_t line[240]{};
                        if (r == 0) {
                            SetTextColor(hdc, is_sel ? th.accent_text : th.muted);
                            wcscpy_s(line, L"0. Current Canvas  (Original - Keep As-Is)");
                        } else {
                            const auto& p = (*ctx->previews)[static_cast<size_t>(r - 1)];
                            const int indent = static_cast<int>(std::min<uint32_t>(p.tree_depth, 5u)) * 14;
                            if (indent > 0) {
                                const int cx = 12 + indent - 8;
                                const int cy = y0 + LivePickerContext::kRowH / 2;
                                SelectObject(hdc, tre_pn);
                                MoveToEx(hdc, cx, y0 + 4, nullptr);
                                LineTo(hdc, cx, cy);
                                LineTo(hdc, cx + 6, cy);
                                text_left = 12 + indent;
                            }
                            const uint64_t age_s = (now > p.saved_tick_ms) ? ((now - p.saved_tick_ms) / 1000ULL) : 0ULL;
                            wchar_t age_buf[32]{};
                            if (age_s < 60ULL) {
                                std::swprintf(age_buf, 32, L"%llus", static_cast<unsigned long long>(age_s));
                            } else {
                                std::swprintf(age_buf, 32, L"%llum", static_cast<unsigned long long>(age_s / 60ULL));
                            }
                            SetTextColor(hdc, is_sel ? th.accent_text : th.text);
                            if (p.steps_back > 0 && p.tree_depth == 0) {
                                std::swprintf(line, 240, L"%d. %.*ls  (+%zu, %u back, %ls)",
                                              r, 38, p.label.c_str(),
                                              p.step_count, p.steps_back, age_buf);
                            } else {
                                std::swprintf(line, 240, L"%d. %.*ls  (+%zu %ls, %ls)",
                                              r, 40, p.label.c_str(),
                                              p.step_count, (p.step_count == 1 ? L"step" : L"steps"),
                                              age_buf);
                            }
                        }
                        RECT trc{ text_left, y0, row_right - 10, y0 + LivePickerContext::kRowH };
                        DrawTextW(hdc, line, -1, &trc,
                                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    }

                    if (need_sb && list_h > 12) {
                        RECT trk{ w - sb_w, list_top, w - 1, list_top + list_h };
                        FillRect(hdc, &trk, trk_br);
                        const int max_sr  = std::max(1, ctx->row_count - ctx->visible_rows);
                        const int thumb_h = std::max(24, (list_h * ctx->visible_rows) / std::max(1, ctx->row_count));
                        const int thumb_y = list_top + ((list_h - thumb_h) * ctx->scroll_row) / max_sr;
                        RECT thb{ w - sb_w + 2, thumb_y, w - 3, thumb_y + thumb_h };
                        FillRect(hdc, &thb, thb_br);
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
                    DrawTextW(hdc, need_sb
                                  ? L"Wheel / \x2191\x2193: Browse   \x00B7   Click / Enter: Apply   \x00B7   Esc: Revert"
                                  : L"Click / Enter: Apply   \x00B7   Esc / Outside: Revert",
                              -1, &ftxt, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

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
                    DeleteObject(trk_br);
                    DeleteObject(thb_br);
                    DeleteObject(sep_pn);
                    DeleteObject(brd_pn);
                    DeleteObject(tre_pn);
                }
                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_MOUSEMOVE: {
                if (!ctx) return 0;
                const int mx  = static_cast<int>(static_cast<int16_t>(LOWORD(lParam)));
                const int my  = static_cast<int>(static_cast<int16_t>(HIWORD(lParam)));
                const int row = picker_row_at_client(*ctx, hwnd, mx, my);
                // Hover only arms a short dwell; the canvas swaps when the pointer rests on the row.
                const HoverAction act = ctx->engine->picker_on_hover_row(*ctx, row);
                if (act == HoverAction::Arm) {
                    SetTimer(hwnd, PickerHoverDwell::kTimerId, PickerHoverDwell::kDwellMs, nullptr);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else if (act == HoverAction::Cancel) {
                    KillTimer(hwnd, PickerHoverDwell::kTimerId);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_TIMER: {
                if (wParam != PickerHoverDwell::kTimerId) break;
                KillTimer(hwnd, PickerHoverDwell::kTimerId); // one-shot
                if (!ctx) return 0;
                int pointer_row = -1;
                POINT cp{};
                if (GetCursorPos(&cp) && ScreenToClient(hwnd, &cp)) {
                    pointer_row = picker_row_at_client(*ctx, hwnd, cp.x, cp.y);
                }
                ctx->engine->picker_on_hover_timer(*ctx, pointer_row);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_LBUTTONUP:
            case WM_LBUTTONDOWN: {
                if (!ctx) return 0;
                picker_cancel_hover(hwnd, ctx);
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
                    const int row = picker_row_at_client(*ctx, hwnd, mx, my);
                    if (row >= 0) picker_on_click_row(*ctx, row);
                }
                return 0;
            }
            case WM_RBUTTONDOWN:
            case WM_MBUTTONDOWN: {
                if (ctx) {
                    picker_cancel_hover(hwnd, ctx);
                    ctx->confirmed = false;
                    ctx->chosen_id = 0;
                    ctx->done      = true;
                }
                return 0;
            }
            case WM_KEYDOWN:
            case WM_SYSKEYDOWN: {
                if (!ctx) return 0;
                picker_cancel_hover(hwnd, ctx);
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
                if (ctx->engine->picker_on_nav_key(*ctx, static_cast<uint32_t>(wParam))) {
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
                    picker_cancel_hover(hwnd, ctx);
                    ctx->confirmed = false;
                    ctx->chosen_id = 0;
                    ctx->done      = true;
                }
                return 0;
            }
            case WM_DESTROY: {
                KillTimer(hwnd, PickerHoverDwell::kTimerId);
                if (ctx) ctx->hover.cancel();
                break;
            }
            default:
                break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    PickerInitResult picker_init_ctx(
        LivePickerContext&                ctx,
        void*                             model,
        void*                             stack,
        const std::vector<BranchPreview>& previews,
        const TurboConfigExt&             ext
    ) noexcept {
        // Lowest root branch-point position across all reachable branches (including nested children!)
        StackSnapshot snap{};
        if (!snapshot_stack_seh(stack, nullptr, snap) || !snap.valid) return PickerInitResult::NoSnapshot;
        int32_t min_bp_pos = INT32_MAX;
        for (const auto& p : previews) {
            if (p.root_bp_pos < min_bp_pos) min_bp_pos = p.root_bp_pos;
        }
        if (min_bp_pos == INT32_MAX || min_bp_pos < 0) return PickerInitResult::BadBranchPoint;

        ctx.engine       = this;
        ctx.model        = model;
        ctx.stack        = stack;
        ctx.ext          = &ext;
        ctx.previews     = &previews;
        ctx.min_bp_pos   = min_bp_pos;
        ctx.orig_cur_pos = snap.cur_pos;
        ctx.row_count    = 1 + static_cast<int>(previews.size());
        ctx.visible_rows = std::min(ctx.row_count, LivePickerContext::kMaxVisibleRows);
        ctx.scroll_row   = 0;
        ctx.sel_row      = 0;

        if (!capture_from_pos_seh(stack, min_bp_pos, ctx.min_bp_cmd, ctx.baseline_cmds, ctx.baseline_names)) {
            return PickerInitResult::CaptureFailed;
        }
        return PickerInitResult::Ok;
    }

    // Commit or revert once the picker closes.
    bool picker_finish(LivePickerContext& ctx, const TurboConfigExt& ext) noexcept {
        ctx.hover.cancel();
        void* const model = ctx.model;
        void* const stack = ctx.stack;

        if (!ctx.confirmed || ctx.chosen_id == 0) {
            if (!picker_restore_baseline(ctx, true, true)) {
                picker_recover_failed_switch(ctx, "revert", true);
            }
            return false;
        }

        // Zero-flicker commit when chosen branch is ALREADY live-previewed on the canvas!
        if (ctx.previewed_id == ctx.chosen_id) {
            // Adjust step count if owner configured Step-1 or Queue-Only instead of Apply-All
            if (ext.redo_recovery_action == kActionStepOne && ctx.previewed_steps > 1) {
                undo_n_steps_seh(model, static_cast<int32_t>(ctx.previewed_steps - 1));
            } else if (ext.redo_recovery_action == kActionQueueOnly && ctx.previewed_total > 0) {
                undo_n_steps_seh(model, static_cast<int32_t>(ctx.previewed_total));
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

            SplicePlan commit_plan{};
            commit_plan.valid       = true;
            commit_plan.target_id   = ctx.chosen_id;
            commit_plan.root_bp_cmd = ctx.previewed_bp_cmd;
            commit_plan.root_bp_pos = ctx.previewed_bp_pos;
            commit_plan.ancestors   = std::move(ctx.previewed_ancestors);

            size_t remaining_branches = 0;
            std::vector<BoostSharedPtr> to_release;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto& doc = docs_[model];
                doc.last_stack = stack;
                remaining_branches = commit_splice_plan_locked(doc, commit_plan, std::move(displaced), ext, to_release);
            }
            release_cmd_vec(to_release);
            invalidate_palette_ui();

            wchar_t toast[160]{};
            std::swprintf(toast, 160, L"Redo Recovered  \u2022  +%zu %ls (%.*ls)  [%zu archived]",
                          ctx.previewed_steps, (ctx.previewed_steps == 1 ? L"step" : L"steps"),
                          32, ctx.previewed_label.c_str(),
                          remaining_branches);
            show_hud_toast(toast, ext);
            if (ext.tool_sounds_enabled && ext.redo_recovery_beep) play_turbo_sound_async(TurboSoundId::RedoRecover);
            return true;
        }

        // Fallback: the chosen branch was not previewed yet (clicked before the hover dwell elapsed, or
        // after a wheel scroll). Stack-only restore so "Current Canvas" is never painted in between, then
        // swap straight to the chosen branch.
        if (!picker_restore_baseline(ctx, false, false)) {
            picker_recover_failed_switch(ctx, "commit-restore", true);
            return false;
        }
        if (execute_branch_swap(model, stack, ctx.chosen_id, ext)) {
            return true;
        }
        // Swap failed: finish the restore (cursor back to orig_cur_pos, one repaint). Keep the swap's own
        // failure toast on the HUD.
        picker_recover_failed_switch(ctx, "commit-swap", true, /*clear_hud=*/false);
        return false;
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

        // 1. Capture baseline trunk from the lowest branch point (see picker_init_ctx)
        LivePickerContext ctx{};
        const PickerInitResult init = picker_init_ctx(ctx, model, stack, previews, ext);
        if (init == PickerInitResult::BadBranchPoint) return false;
        if (init != PickerInitResult::Ok) {
            return execute_branch_swap(model, stack, previews[0].id, ext);
        }
        ctx.theme = query_csp_theme(exe_base_);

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
        const int win_h = LivePickerContext::kHeaderH + ctx.visible_rows * LivePickerContext::kRowH + LivePickerContext::kFooterH;

        POINT pt{};
        GetCursorPos(&pt);
        HMONITOR hmon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        const bool have_work = (hmon && GetMonitorInfoW(hmon, &mi));
        const POINT origin = compute_picker_popup_origin(pt, win_w, win_h, ctx.row_count, have_work ? &mi.rcWork : nullptr);

        HWND popup = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            kCls, L"", WS_POPUP,
            origin.x, origin.y, win_w, win_h,
            host, nullptr, hmod, &ctx
        );
        if (!popup) {
            return execute_branch_swap(model, stack, previews[0].id, ext);
        }

        apply_csp_window_chrome(popup, ctx.theme);

        // Live-preview Branch #1 while the popup is still hidden, so its very first paint already shows
        // Row 1 selected (no Row-0 highlight flash) and the canvas swaps exactly once on open.
        if (ctx.row_count > 1) {
            picker_preview_row(ctx, 1);
        }
        ShowWindow(popup, SW_SHOWNOACTIVATE);
        UpdateWindow(popup);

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
            if (msg.message == WM_MOUSEWHEEL) {
                picker_wnd_proc(popup, msg.message, msg.wParam, msg.lParam);
                continue;
            }
            if (msg.message == WM_KEYDOWN || msg.message == WM_SYSKEYDOWN) {
                const WPARAM vk = msg.wParam;
                if (vk == VK_ESCAPE || vk == VK_RETURN || vk == VK_SPACE ||
                    vk == VK_UP || vk == VK_DOWN || vk == VK_TAB ||
                    vk == VK_PRIOR || vk == VK_NEXT || vk == VK_HOME || vk == VK_END ||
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
        return picker_finish(ctx, ext);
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
            auto* sb = reinterpret_cast<uint8_t*>(stack);
            // Transactional: append the new chain FIRST (behind the old redo tail), and erase the old tail only
            // once every insert succeeded. A failed insert (CSP list allocation under memory pressure) unlinks
            // the partial chain again and leaves the stack exactly as it was, so a failed splice can never drop
            // undo history the caller still believes is on the stack.
            PWDoCommandListNode* first_inserted = nullptr;
            size_t inserted = 0;
            for (size_t i = 0; i < cmd_count; ++i) {
                PWDoCommandListNode* node = fn_list_insert_(stack, list_head, &cmds[i]);
                if (!node) break;
                if (!first_inserted) first_inserted = node;
                ++inserted;
            }
            if (inserted != cmd_count) {
                if (first_inserted) {
                    PWDoCommandListNode* tmp_it = nullptr;
                    orig_erase_range_(stack, &tmp_it, first_inserted, list_head);
                }
                return false;
            }
            if (cursor && cursor != list_head) {
                PWDoCommandListNode* tmp_it = nullptr;
                orig_erase_range_(stack, &tmp_it, cursor, first_inserted);
            }
            *reinterpret_cast<PWDoCommandListNode**>(sb + 0x18) = first_inserted; // last_iter
            *reinterpret_cast<PWDoCommandListNode**>(sb + 0x20) = first_inserted; // cursor -> first restored redo!
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void apply_restored_steps_seh(void* model, uint32_t action, size_t prefix_steps, size_t total_steps) noexcept {
        __try {
            if (action == kActionStepOne) {
                const size_t n = std::min<size_t>(total_steps, prefix_steps + 1u);
                if (n > 0) fn_redo_count_(model, static_cast<int32_t>(n));
            } else if (action == kActionApplyAll || action == kActionPickerPopup) {
                if (total_steps > 0) fn_redo_count_(model, static_cast<int32_t>(total_steps));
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
        // 1. Snapshot live stack and build full ancestor + target splice plan
        StackSnapshot snap{};
        if (!snapshot_stack_seh(stack, nullptr, snap) || !snap.valid) {
            show_hud_toast(L"Undo stack busy or unavailable", ext);
            return false;
        }

        SplicePlan plan{};
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(model);
            if (dit != docs_.end()) {
                build_splice_plan_locked(dit->second, snap, branch_id, plan);
            }
        }
        if (!plan.valid || plan.combined_cmds.empty()) {
            show_hud_toast(L"Branch point was pruned by Max Undo", ext);
            return false;
        }

        struct PlanCleanup {
            std::vector<BoostSharedPtr>& v;
            ~PlanCleanup() noexcept { release_cmd_vec(v); }
        } plan_cleanup{ plan.combined_cmds };

        // 2. Compute exact distance to root trunk anchor S
        int32_t cur_pos = 0, bp_pos = 0;
        if (!find_branch_positions_seh(stack, plan.root_bp_cmd, cur_pos, bp_pos)) {
            show_hud_toast(L"Branch point was pruned by Max Undo", ext);
            return false;
        }

        // 3. Navigate cleanly to S, capture displaced trunk tail as sibling, and splice full chain!
        const size_t max_steps_cap = std::clamp<size_t>(ext.redo_recovery_max_steps, 10u, 5000u);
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
                    capture_range_seh(cursor, list_head, list_head, max_steps_cap, displaced);
                }
                splice_ok = erase_and_splice_seh(stack, list_head, cursor,
                                                 plan.combined_cmds.data(), plan.combined_cmds.size());
                // The splice is transactional (the trunk tail is still on the stack): put the cursor back where
                // the user left it instead of stranding it at the branch point.
                if (!splice_ok) picker_move_cursor(model, bp_pos, cur_pos);
            }
        }

        if (!splice_ok) {
            release_branch_commands(displaced);
            show_hud_toast(L"Redo Recovery splice failed", ext);
            return false;
        }

        // 4. Commit tree update atomically (remove target, preserve ancestor suffixes, archive displaced trunk)
        size_t remaining_branches = 0;
        std::vector<BoostSharedPtr> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& doc = docs_[model];
            doc.last_stack = stack;
            remaining_branches = commit_splice_plan_locked(doc, plan, std::move(displaced), ext, to_release);
        }
        release_cmd_vec(to_release);

        // 5. Apply restored steps per configured action mode.
        apply_restored_steps_seh(model, ext.redo_recovery_action, plan.prefix_steps, plan.combined_cmds.size());

        wchar_t toast[160]{};
        std::swprintf(toast, 160, L"Redo Recovered  \u2022  +%zu %ls (%.*ls)  [%zu archived]",
                      plan.target_steps, (plan.target_steps == 1 ? L"step" : L"steps"),
                      32, plan.label.c_str(),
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
    static constexpr UINT_PTR kRedoPollTimerId = 0x5201u;

    struct RedoPanelState {
        RedoRecoveryEngine*        engine            = nullptr;
        CspThemePalette            theme{};
        HFONT                      font_ui           = nullptr;
        HFONT                      font_sm           = nullptr;
        HFONT                      font_bd           = nullptr;
        std::vector<BranchPreview> rows;
        void*                      last_model        = nullptr;
        uint64_t                   last_rev          = 0;
        bool                       has_active_canvas = false;
        size_t                     total_steps       = 0;
        int                        sel_idx           = 0;
        int                        hov_idx           = -1;
        int                        hov_btn           = -1; // 0=Recover, 1=Refresh
        int                        scroll_y          = 0;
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

    void collect_active_branches(
        std::vector<BranchPreview>& out,
        void**                      out_model       = nullptr,
        size_t*                     out_total_steps = nullptr
    ) noexcept {
        out.clear();
        if (out_total_steps) *out_total_steps = 0;

        void* model = resolve_active_canvas_model();
        if (out_model) *out_model = model;
        if (!model) return;

        // Acquire live stack snapshot when available so nested tree depths, steps-back, and reachability are exact
        StackSnapshot snap{};
        if (fn_get_stack_ && (!canvas_vtable_va_ || is_canvas_model_seh(model))) {
            BoostSharedPtr sp_stack{ nullptr, nullptr };
            if (acquire_live_stack_seh(model, sp_stack) && sp_stack.ptr) {
                void* owner_px = nullptr;
                PWDoCommandListNode* list_head = nullptr;
                if (inspect_stack_owner_seh(sp_stack.ptr, owner_px, list_head) && owner_px == model && list_head) {
                    snapshot_stack_seh(sp_stack.ptr, nullptr, snap);
                }
                release_sp_seh(sp_stack);
            }
        }

        std::vector<BoostSharedPtr> to_release;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto dit = docs_.find(model);
            if (dit == docs_.end()) return;

            std::vector<ResolvedBranch> resolved;
            std::vector<uint64_t> unreachable;
            resolve_tree_locked(dit->second, snap.valid ? &snap : nullptr, resolved, unreachable);
            if (snap.valid && !unreachable.empty()) {
                erase_ids_locked(dit->second, unreachable, to_release);
                archive_rev_.fetch_add(1, std::memory_order_release);
            }
            size_t total_st = 0;
            out.reserve(resolved.size());
            for (const auto& rb : resolved) {
                total_st += rb.step_count;
                out.push_back(to_branch_preview(rb));
            }
            if (out_total_steps) *out_total_steps = total_st;
        }
        release_cmd_vec(to_release);
    }

    bool restore_branch_by_id_from_panel(uint64_t branch_id) noexcept {
        if (!branch_id || !fn_get_stack_ || !fn_undo_count_ || !fn_redo_count_ || !fn_list_insert_ || !orig_erase_range_) {
            return false;
        }
        void* model = resolve_active_canvas_model();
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
        self->collect_active_branches(st->rows, &st->last_model, &st->total_steps);
        st->last_rev          = self->archive_revision();
        st->has_active_canvas = (st->last_model != nullptr);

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
        SetTimer(h, kRedoPollTimerId, 250, nullptr);
        return h;
    }

    static LRESULT CALLBACK palette_child_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return palette_child_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT palette_child_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* st = reinterpret_cast<RedoPanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

        constexpr int kHdrH  = 34;
        constexpr int kFootH = 24;
        constexpr int kRowH  = 30;

        auto refresh_rows = [&]() {
            if (st->engine) {
                void* prev_model = st->last_model;
                st->engine->collect_active_branches(st->rows, &st->last_model, &st->total_steps);
                st->last_rev          = st->engine->archive_revision();
                st->has_active_canvas = (st->last_model != nullptr);
                if (st->last_model != prev_model) {
                    st->scroll_y = 0;
                    st->sel_idx  = 0;
                    st->hov_idx  = -1;
                }
            }
            if (st->sel_idx >= static_cast<int>(st->rows.size())) {
                st->sel_idx = st->rows.empty() ? 0 : static_cast<int>(st->rows.size()) - 1;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
        };

        // Hold Space to Scroll: branch list only (the live picker keeps Space as its commit key).
        if (PanelSpacePan::wants(hwnd, msg)) {
            PanRegion reg{};
            reg.viewport = st->rc_list;                                   // set by the last WM_PAINT; empty = inert
            reg.pos_y    = &st->scroll_y;
            reg.max_y    = std::max(0, static_cast<int>(st->rows.size()) * kRowH
                                       - static_cast<int>(st->rc_list.bottom - st->rc_list.top));
            PanHost host{};
            host.regions = &reg;
            host.count   = 1;
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }

        switch (msg) {
            case WM_ERASEBKGND:
                return 1;
            case WM_TIMER: {
                if (wp == kRedoPollTimerId && st->engine && IsWindowVisible(hwnd)) {
                    void* cur_model = st->engine->resolve_active_canvas_model();
                    const uint64_t cur_rev = st->engine->archive_revision();
                    const CspThemePalette nt = query_csp_theme(st->engine->exe_base_);
                    if (cur_model != st->last_model || cur_rev != st->last_rev) {
                        if (nt.signature != st->theme.signature) st->theme = nt;
                        refresh_rows();
                    } else if (nt.signature != st->theme.signature) {
                        st->theme = nt;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            case WM_SETCURSOR: {
                const bool over_interactive = (st->hov_btn != -1 || st->hov_idx != -1);
                LRESULT cres = 0;
                if (handle_csp_hosted_setcursor(hwnd, wp, lp, cres, over_interactive ? csp_hand_cursor() : csp_arrow_cursor())) return cres;
                break;
            }
            case WM_APP + 0x51:
                refresh_rows();
                return 0;
            case WM_KEYDOWN: {
                if (st->rows.empty()) return 0;
                const int n = static_cast<int>(st->rows.size());
                if (wp == VK_DOWN) {
                    st->sel_idx = std::min(n - 1, st->sel_idx + 1);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wp == VK_UP) {
                    st->sel_idx = std::max(0, st->sel_idx - 1);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wp == VK_RETURN && st->engine) {
                    const int idx = std::clamp(st->sel_idx, 0, n - 1);
                    st->engine->restore_branch_by_id_from_panel(st->rows[static_cast<size_t>(idx)].id);
                    refresh_rows();
                    return 0;
                }
                return 0;
            }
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
                    sync_hosted_hover_cursor(hwnd, hb != -1 || hr != -1);
                }
                return 0;
            }
            case WM_MOUSELEAVE:
                notify_csp_cursor_changed();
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

                wchar_t cnt_buf[96]{};
                if (!st->rows.empty() && cw >= 290) {
                    std::swprintf(cnt_buf, 96, L"%zu %ls \x00B7 %zu %ls",
                                  st->rows.size(), (st->rows.size() == 1 ? L"branch" : L"branches"),
                                  st->total_steps, (st->total_steps == 1 ? L"step" : L"steps"));
                } else {
                    std::swprintf(cnt_buf, 96, L"%zu %ls", st->rows.size(),
                                  (st->rows.size() == 1 ? L"branch" : L"branches"));
                }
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
                    DrawTextW(mem, st->has_active_canvas
                                  ? L"No saved branches yet for this canvas.\nUndo a few steps, then draw or edit to archive the overwritten redo branch."
                                  : L"No active canvas open.",
                              -1, &er, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX);
                } else {
                    HRGN clip = CreateRectRgn(st->rc_list.left, st->rc_list.top, st->rc_list.right, st->rc_list.bottom);
                    SelectClipRgn(mem, clip);
                    HPEN tre_pn = CreatePen(PS_SOLID, 1, st->theme.muted);
                    HGDIOBJ old_pen = tre_pn ? SelectObject(mem, tre_pn) : nullptr;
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
                        wchar_t age_sbuf[20]{};
                        if (age_s < 60ULL) {
                            std::swprintf(age_sbuf, 20, L"%llus", static_cast<unsigned long long>(age_s));
                        } else {
                            std::swprintf(age_sbuf, 20, L"%llum", static_cast<unsigned long long>(age_s / 60ULL));
                        }
                        wchar_t meta[64]{};
                        if (p.steps_back > 0 && p.tree_depth == 0 && cw >= 280) {
                            std::swprintf(meta, 64, L"+%zu \x00B7 %u back \x00B7 %ls", p.step_count, p.steps_back, age_sbuf);
                        } else {
                            std::swprintf(meta, 64, L"+%zu \x00B7 %ls", p.step_count, age_sbuf);
                        }
                        const LONG meta_w = (p.steps_back > 0 && p.tree_depth == 0 && cw >= 280) ? 128L : 84L;
                        SelectObject(mem, st->font_sm);
                        SetTextColor(mem, is_sel ? st->theme.accent_text : st->theme.muted);
                        RECT mrc{ std::max<LONG>(10L, st->rc_list.right - meta_w), ry, st->rc_list.right - 8L, ry + kRowH };
                        DrawTextW(mem, meta, -1, &mrc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

                        const int indent = static_cast<int>(std::min<uint32_t>(p.tree_depth, 5u)) * 14;
                        LONG text_left = 10L;
                        if (indent > 0 && tre_pn) {
                            const int cx = 10 + indent - 8;
                            const int cy = ry + kRowH / 2;
                            MoveToEx(mem, cx, ry + 4, nullptr);
                            LineTo(mem, cx, cy);
                            LineTo(mem, cx + 6, cy);
                            text_left = 10L + static_cast<LONG>(indent);
                        }

                        wchar_t line[196]{};
                        std::swprintf(line, 196, L"%d. %.*ls", i + 1, 48, p.label.c_str());
                        SelectObject(mem, st->font_ui);
                        SetTextColor(mem, is_sel ? st->theme.accent_text : st->theme.text);
                        RECT trc{ text_left, ry, std::max<LONG>(text_left + 12L, mrc.left - 6L), ry + kRowH };
                        DrawTextW(mem, line, -1, &trc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }
                    if (old_pen) SelectObject(mem, old_pen);
                    if (tre_pn) DeleteObject(tre_pn);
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
                KillTimer(hwnd, kRedoPollTimerId);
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
    UndoNotifyBatchRawFn         orig_notify_batch_     = nullptr;
    QueryActiveModelFn           fn_query_active_model_ = nullptr;

    mutable std::atomic<void*>   active_model_{nullptr};
    std::atomic<HWND>            canvas_hwnd_{nullptr};
    std::atomic<bool>            suppress_capture_{false};
    std::atomic<uint64_t>        archive_rev_{0};

    mutable std::mutex                             mu_;
    uint64_t                                       next_branch_id_ = 0;
    std::unordered_map<void*, DocArchive>          docs_;
    std::unordered_map<void*, void*>               stack_to_model_;

    mutable std::mutex                             hud_mu_;
    mutable wchar_t                                hud_text_[160]{};
    mutable std::atomic<uint64_t>                  hud_until_ms_{0};

    CspNativePaletteHost                           palette_host_{};
    const TurboConfigExt*                          live_ext_ptr_ = nullptr;

    DiagLogFn                                      diag_log_fn_       = nullptr;
    RepaintHookFn                                  repaint_hook_      = nullptr; // tests only
    void*                                          repaint_hook_user_ = nullptr;
    std::atomic<uint32_t>                          picker_fail_logs_{0};
};

} // namespace csp_turbo
