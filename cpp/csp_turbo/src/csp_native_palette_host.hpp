#pragma once

#include "csp_symbol_table.hpp"
#include "csp_theme.hpp"
#include "ui_turbo_engines.hpp"
#include "crash_shield.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>

namespace csp_turbo {

// ============================================================================
// REUSABLE NATIVE CSP DOCKABLE PWView PALETTE HOST (v3.7.1)
//
// Registers any custom CSP-Turbo tool window (Visual Block Studio, Time-Travel
// History Browser, etc.) as a GENUINE Planeswalker::PWView palette inside CSP's
// native PWDockWindowManager & Window menu:
//   - Appears natively under Window -> <Title> (with live checkmark!)
//   - Floats in CSP's real native PWDockWindow, docks, tabs, collapses to icon
//     strip, and persists in CSP workspaces identically to native palettes!
//   - Embeds the tool's borderless WS_CHILD HWND directly inside CSP's enclosing
//     PWWindow with automatic reparenting on dock <-> float.
//   - When hot-reloaded mid-session (after startup ApplyWorkspace already ran),
//     falls back seamlessly to a frameless CSP-native floating palette container
//     (zero OS Win11 titlebar, 24px flat CSP header bar, 1px border, 8-edge
//     resize) hosting the exact same WS_CHILD HWND!
// ============================================================================
class CspNativePaletteHost {
public:
    enum class IconGlyph : uint8_t {
        Blocks     = 0, // Visual Block Studio icon
        History    = 1, // Time-Travel History clock/rewind icon
        ActionList = 2, // My Actions list + play glyph
        RedoBranch = 3, // Redo Recovery undo-tree fork icon
    };

    using CreateChildFn = HWND(*)(HWND parent_hwnd, void* ctx);
    using OnShowSyncFn  = void(*)(HWND child_hwnd, void* ctx);

    struct Descriptor {
        const char*    palette_key    = "";
        const char*    palette_title  = "";
        const wchar_t* wide_title     = L"";
        const char*    evt_show_name  = "";
        const char*    evt_bub_name   = "";
        int32_t        init_w         = 820;
        int32_t        init_h         = 520;
        int32_t        min_w          = 520;
        int32_t        min_h          = 340;
        IconGlyph      icon_glyph     = IconGlyph::Blocks;
        CreateChildFn  create_child   = nullptr;
        OnShowSyncFn   on_show_sync   = nullptr;
        void*          ctx            = nullptr;
    };

    void configure(uint8_t* exe_base, const Descriptor& desc) noexcept {
        exe_base_ = exe_base;
        desc_     = desc;
        rebind_symbols();
    }

    void rebind_symbols() noexcept {
        fn_sp_dtor_       = g_sym_table.helper_fn<Void1Fn>("SharedPtr::Dtor");
        fn_pwstr_ctor_    = g_sym_table.helper_fn<PWStrCtorFn>("PWString::CtorAscii");
        fn_pwstr_dtor_    = g_sym_table.helper_fn<Void1Fn>("PWString::Dtor");
        fn_evtid_reg_     = g_sym_table.helper_fn<EvtIdRegFn>("EvtId::Register");
        fn_evtid_get_     = g_sym_table.helper_fn<EvtIdGetFn>("EvtId::Get");
        fn_view_create_   = g_sym_table.helper_fn<PWViewCreateFn>("PWView::Create");
        fn_view_get_win_  = g_sym_table.helper_fn<PWViewGetWinFn>("PWView::GetRootView");
        fn_view_loc_rect_ = g_sym_table.helper_fn<PWViewLocRectFn>("PWView::GetLocalRect");
        fn_view_conv_win_ = g_sym_table.helper_fn<PWViewConvWinFn>("PWView::ConvertToWindow");
        fn_view_is_vis_   = g_sym_table.helper_fn<PWViewIsVisFn>("PWView::IsTreeVisible");
        fn_reg_palette_   = g_sym_table.helper_fn<RegisterPalFn>("DockWindowManager::RegisterPalette");
        fn_reg_bubble_    = g_sym_table.helper_fn<RegBubbleFn>("DockWindowManager::RegBubble");
        fn_set_pal_vis_   = g_sym_table.helper_fn<SetPalVisFn>("DockWindowManager::SetPalVis");
        fn_cmd_dispatch_  = g_sym_table.helper_fn<CmdDispatchFn>("Cmd::Dispatch");
        fn_menu_get_      = g_sym_table.helper_fn<MenuGetFn>("PWMenuMgr::GetMenu");
        fn_menu_find_evt_ = g_sym_table.helper_fn<MenuFindEvtFn>("PWMenu::FindItemByEventId");
        fn_item_submenu_  = g_sym_table.helper_fn<ItemSubMenuFn>("PWMenuItem::GetSubMenu");
        fn_item_create_   = g_sym_table.helper_fn<ItemCreateFn>("PWMenuItem::Create");
        fn_menu_add_item_ = g_sym_table.helper_fn<MenuAddItemFn>("PWMenu::AddItem");
        fn_set_menumgr_   = g_sym_table.helper_fn<SetMenuMgrFn>("PWApplication::SetMenuMgr");
        fn_off_create_    = g_sym_table.helper_fn<PWOffCreateFn>("PWOffscreen::Create");
        fn_off_init_rgba_ = g_sym_table.helper_fn<PWOffInitRgbaFn>("PWOffscreen::InitRgba");
        fn_off_mark_dirty_= g_sym_table.helper_fn<Void1Fn>("PWOffscreen::MarkAllDirty");
        fn_lock_ctor_     = g_sym_table.helper_fn<LockCtorFn>("TileAcc::Ctor");
        fn_lock_dtor_     = g_sym_table.helper_fn<Void1Fn>("TileAcc::Dtor");
        fn_lock_rect_     = g_sym_table.helper_fn<TileAccLockFn>("TileAcc::LockRect");
        fn_lock_seek_     = g_sym_table.helper_fn<TileAccMoveFn>("TileAcc::Seek");
        fn_icon_entry_ct_ = g_sym_table.helper_fn<PWIconEntryCtorFn>("PWIconEntry::Ctor");
        fn_icon_create_   = g_sym_table.helper_fn<PWIconCreateFn>("PWIcon::Create");
        base_view_vtable_ = g_sym_table.vtable_ptr("PWView");
    }

    // Cross-generation hot-reload adoption: if Gen 0 (or a previous hot generation) already
    // registered this native PWView palette, adopt its view_ptr + evt_show_id, rebind its
    // PWView vtable to THIS generation, ensure it has a genuine live native CSP PWDockWindow
    // (upgrading any post-ApplyWorkspace palette seamlessly!), and recreate child_hwnd_ cleanly.
    void hot_upgrade_from_env() noexcept {
        if (!desc_.palette_key || !desc_.palette_key[0] || !base_view_vtable_) return;
        wchar_t env_name[96]{};
        std::swprintf(env_name, 96, L"_CSPTURBO_NATPAL_%S", desc_.palette_key);
        wchar_t val[128]{};
        if (GetEnvironmentVariableW(env_name, val, 128) == 0) {
            try_register_native_live_if_needed();
            return;
        }

        unsigned long long vp = 0, ch = 0;
        unsigned int eid = 0;
        if (swscanf_s(val, L"%llx|%u|%llx", &vp, &eid, &ch) < 2 || vp == 0 || eid == 0) return;

        native_view_ptr_   = reinterpret_cast<void*>(static_cast<uintptr_t>(vp));
        evt_show_id_       = static_cast<uint32_t>(eid);
        native_registered_ = true;

        __try {
            ensure_custom_vtable_initialized();
            if (s_custom_vtable_) {
                *reinterpret_cast<void***>(native_view_ptr_) = s_custom_vtable_;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            native_view_ptr_ = nullptr;
            native_registered_ = false;
            clear_state_from_env();
            return;
        }
        register_view_slot(native_view_ptr_, this);

        // Detect any stale non-native CSPTurboNativeFrame_* fallback from a previous generation
        HWND prev_fb = find_stale_fallback_frame();
        const bool was_fb_vis = (prev_fb && IsWindow(prev_fb) && IsWindowVisible(prev_fb));

        // Ensure this palette is attached to a genuine native CSP floating PWDockWindow!
        const bool has_native_dock = ensure_live_native_dock_window_seh(get_ur_app_seh());
        if (has_native_dock && prev_fb && IsWindow(prev_fb)) {
            DestroyWindow(prev_fb);
            if (prev_fb == fallback_frame_hwnd_) fallback_frame_hwnd_ = nullptr;
        }

        // Destroy the previous generation's child HWND cleanly and recreate with THIS generation's WndProc!
        HWND old_ch = reinterpret_cast<HWND>(static_cast<uintptr_t>(ch));
        if (old_ch && IsWindow(old_ch)) {
            DestroyWindow(old_ch);
        }
        child_hwnd_ = nullptr;
        last_native_host_ = nullptr;
        last_native_rc_   = {};

        if (has_native_dock && was_fb_vis && fn_set_pal_vis_ && evt_show_id_ != 0) {
            __try {
                fn_set_pal_vis_(evt_show_id_, 1);
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        sync_native_view_host(native_view_ptr_);
        save_state_to_env();
    }

    bool register_native_palette_before_workspace(void* ur_app) noexcept {
        if (!ur_app || !exe_base_ || native_registered_) return native_registered_;
        if (!fn_view_create_ || !fn_reg_palette_ || !fn_pwstr_ctor_ || !fn_pwstr_dtor_ ||
            !fn_evtid_reg_ || !fn_evtid_get_ || !fn_sp_dtor_ || !base_view_vtable_) {
            return false;
        }
        return register_native_palette_seh(ur_app);
    }

    void on_after_first_workspace_applied() noexcept {
        if (!native_registered_ || !native_view_ptr_) return;
        // Start closed unless CSP's saved workspace already positioned/opened it.
        sync_native_view_host(native_view_ptr_);
    }

    void sync_if_native_ready() noexcept {
        if (!native_registered_ || shutting_down_ || !native_view_ptr_) return;
        if (child_hwnd_ && IsWindow(child_hwnd_) && IsWindowVisible(child_hwnd_)) return;
        sync_native_view_host(native_view_ptr_);
    }

    bool is_native_registered() const noexcept { return native_registered_; }

    HWND child_hwnd() const noexcept { return child_hwnd_; }

    bool try_register_native_live_if_needed() noexcept {
        void* ur_app = get_ur_app_seh();
        if (!ur_app) return native_registered_;

        if (native_registered_) {
            ensure_live_native_dock_window_seh(ur_app);
            return true;
        }
        if (!exe_base_ || !desc_.palette_key || !desc_.palette_key[0]) return false;

        HWND prev_fb = find_stale_fallback_frame();
        const bool was_vis = (prev_fb && IsWindow(prev_fb) && IsWindowVisible(prev_fb));
        if (!register_native_palette_before_workspace(ur_app)) {
            return false;
        }
        // Attach a genuine native CSP floating PWDockWindow immediately (exact URApp::ApplyWorkspace path)!
        const bool has_native_dock = ensure_live_native_dock_window_seh(ur_app);
        if (prev_fb && IsWindow(prev_fb)) {
            DestroyWindow(prev_fb);
            if (prev_fb == fallback_frame_hwnd_) {
                fallback_frame_hwnd_ = nullptr;
                child_hwnd_ = nullptr;
            }
        }
        if (has_native_dock && was_vis) {
            show_or_focus(owner_hwnd_);
        }
        return true;
    }

    template <typename Fn>
    static void set_pal_vis_pod_seh(Fn fn, uint32_t evt, int32_t vis) noexcept {
        if (!fn || evt == 0) return;
        __try {
            fn(evt, vis);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    void show_or_focus(HWND owner_hwnd) noexcept {
        try {
            if (owner_hwnd && IsWindow(owner_hwnd)) {
                owner_hwnd_ = owner_hwnd;
            }
            if (!native_registered_) {
                try_register_native_live_if_needed();
            } else {
                ensure_live_native_dock_window_seh(get_ur_app_seh());
            }
            if (native_registered_ && fn_set_pal_vis_ && evt_show_id_ != 0) {
                // If an old fallback frame somehow still owns child_hwnd_, tear it down BEFORE syncing native!
                if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_)) {
                    close_fallback_if_open();
                }
                set_pal_vis_pod_seh(fn_set_pal_vis_, evt_show_id_, 1);
                if (native_view_ptr_) {
                    sync_native_view_host(native_view_ptr_);
                    const bool is_native_child =
                        child_hwnd_ && IsWindow(child_hwnd_) &&
                        (!fallback_frame_hwnd_ || GetParent(child_hwnd_) != fallback_frame_hwnd_);
                    if (is_native_child) {
                        if (desc_.on_show_sync) desc_.on_show_sync(child_hwnd_, desc_.ctx);
                        HWND root = GetAncestor(child_hwnd_, GA_ROOT);
                        if (root && IsWindow(root)) {
                            SetWindowPos(root, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
                        }
                        InvalidateRect(child_hwnd_, nullptr, FALSE);
                        return;
                    }
                }
            }
            show_frameless_fallback(owner_hwnd);
        } catch (...) {}
    }

    bool is_visible() const noexcept {
        if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_) && IsWindowVisible(fallback_frame_hwnd_)) {
            return true;
        }
        if (child_hwnd_ && IsWindow(child_hwnd_) && IsWindowVisible(child_hwnd_)) {
            return true;
        }
        if (native_registered_ && native_view_ptr_) {
            HWND host = nullptr;
            int32_t rc[4]{};
            bool vis = false;
            if (query_native_view_rect_seh(native_view_ptr_, host, rc, vis) && vis) {
                return true;
            }
        }
        return false;
    }

    void hide() noexcept {
        try {
            if (native_registered_ && fn_set_pal_vis_ && evt_show_id_ != 0) {
                set_pal_vis_pod_seh(fn_set_pal_vis_, evt_show_id_, 0);
            }
            if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_)) {
                ShowWindow(fallback_frame_hwnd_, SW_HIDE);
            } else if (child_hwnd_ && IsWindow(child_hwnd_)) {
                ShowWindow(child_hwnd_, SW_HIDE);
            }
        } catch (...) {}
    }

    bool get_docked_clip_rect(HWND target_hwnd, RECT& out_rc) const noexcept {
        if (!target_hwnd || !child_hwnd_ || !IsWindow(child_hwnd_) || !IsWindowVisible(child_hwnd_)) {
            return false;
        }
        if (GetParent(child_hwnd_) != target_hwnd) return false;
        RECT wr{};
        if (!GetWindowRect(child_hwnd_, &wr)) return false;
        POINT pts[2] = { { wr.left, wr.top }, { wr.right, wr.bottom } };
        MapWindowPoints(nullptr, target_hwnd, pts, 2);
        if (pts[1].x <= pts[0].x || pts[1].y <= pts[0].y) return false;
        out_rc = { pts[0].x, pts[0].y, pts[1].x, pts[1].y };
        return true;
    }

    bool is_child_edit_hwnd(HWND h) const noexcept {
        if (!h || !child_hwnd_ || !IsWindow(child_hwnd_)) return false;
        if (h != child_hwnd_ && !IsChild(child_hwnd_, h)) return false;
        return is_win32_text_edit_class(h);
    }

    // Flush child panel paint right AFTER host_hwnd finishes ScreenBlit (eliminates window-edge desync flicker!)
    void flush_pending_resize_paint(HWND blit_hwnd) noexcept {
        if (s_pending_resize_cnt_.load(std::memory_order_relaxed) == 0u) return;
        if (!blit_hwnd || !child_hwnd_ || !IsWindow(child_hwnd_)) return;
        for (int i = 0; i < kMaxHosts; ++i) {
            if (s_pending_resize_hosts_[i] == this) {
                if (last_native_host_ == blit_hwnd) {
                    s_pending_resize_hosts_[i] = nullptr;
                    s_pending_resize_cnt_.fetch_sub(1u, std::memory_order_relaxed);
                    RedrawWindow(child_hwnd_, nullptr, nullptr, RDW_UPDATENOW | RDW_ALLCHILDREN);
                }
                return;
            }
        }
    }

    void clear_pending_resize_paint() noexcept {
        for (int i = 0; i < kMaxHosts; ++i) {
            if (s_pending_resize_hosts_[i] == this) {
                s_pending_resize_hosts_[i] = nullptr;
                s_pending_resize_cnt_.fetch_sub(1u, std::memory_order_relaxed);
            }
        }
    }

    void mark_pending_resize_paint() noexcept {
        for (int i = 0; i < kMaxHosts; ++i) {
            if (s_pending_resize_hosts_[i] == this) return;
        }
        for (int i = 0; i < kMaxHosts; ++i) {
            if (!s_pending_resize_hosts_[i]) {
                s_pending_resize_hosts_[i] = this;
                s_pending_resize_cnt_.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
        }
    }

    void close_fallback_if_open() noexcept {
        if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_)) {
            DestroyWindow(fallback_frame_hwnd_);
            fallback_frame_hwnd_ = nullptr;
            child_hwnd_ = nullptr;
        }
    }

    void shutdown() noexcept {
        shutting_down_ = true;
        clear_pending_resize_paint();
        unregister_view_slot(native_view_ptr_);
        native_view_ptr_ = nullptr;
        if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_)) {
            DestroyWindow(fallback_frame_hwnd_);
        } else if (child_hwnd_ && IsWindow(child_hwnd_)) {
            DestroyWindow(child_hwnd_);
        }
        fallback_frame_hwnd_ = nullptr;
        child_hwnd_ = nullptr;
        if (s_frame_cls_reg_ && s_frame_cls_[0]) {
            if (UnregisterClassW(s_frame_cls_, GetModuleHandleW(nullptr))) {
                s_frame_cls_reg_ = false;
            }
        }
    }

private:
    static constexpr size_t kPWViewVtableSlots = 118;
    inline static bool      s_frame_cls_reg_   = false;
    inline static wchar_t   s_frame_cls_[64]{};
    static constexpr int    kFallbackTitleH    = 24;
    static constexpr int    kFallbackBorder    = 1;
    static constexpr int    kFallbackBtnW      = 26;
    static constexpr int    kMaxHosts          = 8;

    struct PWSize { int32_t w; int32_t h; };
    // Exact verified PWIconEntry ABI (matches TurboFeaturesPanel byte-for-byte!)
    struct PWIconEntry {
        BoostSharedPtr off_sp;
        int32_t        rect[4];
    };
    static_assert(sizeof(PWIconEntry) == 32, "PWIconEntry must be 32 bytes");
    struct PWIconEntryVec {
        PWIconEntry* begin;
        PWIconEntry* end;
        PWIconEntry* cap;
    };

    using Void1Fn           = void(__fastcall*)(void*);
    using PWStrCtorFn       = void*(__fastcall*)(void*, const char*);
    using EvtIdRegFn        = void*(__fastcall*)(void*, const char*, const char*, int32_t);
    using EvtIdGetFn        = uint32_t(__fastcall*)(const void*);
    using PWViewCreateFn    = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*);
    using PWViewGetWinFn    = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
    using PWViewLocRectFn   = int32_t*(__fastcall*)(void*, int32_t[4]);
    using PWViewConvWinFn   = int32_t*(__fastcall*)(void*, int32_t[4], const int32_t[4]);
    using PWViewIsVisFn     = int32_t(__fastcall*)(const void*);
    using RegisterPalFn     = void(__fastcall*)(
        void*, const void*, BoostSharedPtr*, const void*,
        BoostSharedPtr*, BoostSharedPtr*,
        uint32_t, uint32_t, uint16_t, uint32_t,
        uint32_t, uint16_t, uint32_t,
        const PWSize*, const PWSize*, const PWSize*, int32_t, int32_t);
    using RegBubbleFn       = void(__fastcall*)(const void*, uint32_t);
    using SetPalVisFn       = void(__fastcall*)(uint32_t, int32_t);
    using CmdDispatchFn     = void(__fastcall*)(uint32_t);
    using MenuGetFn         = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*, int32_t);
    using MenuFindEvtFn     = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*, uint32_t);
    using ItemSubMenuFn     = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
    using ItemCreateFn      = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, uint32_t, const void*, uint32_t);
    using MenuAddItemFn     = void(__fastcall*)(void*, BoostSharedPtr*);
    using SetMenuMgrFn      = void(__fastcall*)(void*, BoostSharedPtr*);
    using PWOffCreateFn     = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_sp);
    using PWOffInitRgbaFn   = void(__fastcall*)(void* offscreen, int32_t w, int32_t h, int32_t bpc_bytes);
    using LockCtorFn        = void*(__fastcall*)(void*, void*);
    using TileAccLockFn     = int32_t(__fastcall*)(void* acc_buf, int32_t write_mode, const int32_t rect[4]);
    using TileAccMoveFn     = int32_t(__fastcall*)(void* acc_buf, int32_t x, int32_t y);
    using PWIconEntryCtorFn = void*(__fastcall*)(PWIconEntry* out_entry, BoostSharedPtr* off_sp_byval);
    using PWIconCreateFn    = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_icon_sp, int32_t logical_w, int32_t logical_h, const PWIconEntryVec* vec);

    using ViewDtorFn        = void*(__fastcall*)(void* self, uint32_t flags);
    using ViewSetRectFn     = void(__fastcall*)(void* self, const void* rect);
    using ViewOnDrawFn      = void(__fastcall*)(void* self, void* ctx, const void* rect);
    using ViewOnVisFn       = void(__fastcall*)(void* self);

    struct ViewSlot {
        void*                 view = nullptr;
        CspNativePaletteHost* host = nullptr;
    };

    static inline ViewSlot              s_slots_[kMaxHosts]{};
    static inline CspNativePaletteHost* s_pending_resize_hosts_[kMaxHosts]{};
    static inline std::atomic<uint32_t> s_pending_resize_cnt_{0};
    static inline void*         s_vtable_storage_[1 + kPWViewVtableSlots]{};
    static inline void**        s_custom_vtable_      = nullptr;
    static inline ViewDtorFn    s_orig_view_dtor_     = nullptr;
    static inline ViewSetRectFn s_orig_view_set_rect_ = nullptr;
    static inline ViewOnDrawFn  s_orig_view_on_draw_  = nullptr;
    static inline ViewOnVisFn   s_orig_view_on_vis_   = nullptr;

    static void register_view_slot(void* view, CspNativePaletteHost* host) noexcept {
        for (auto& sl : s_slots_) {
            if (sl.view == view || sl.host == host) {
                sl.view = view;
                sl.host = host;
                return;
            }
        }
        for (auto& sl : s_slots_) {
            if (!sl.view) {
                sl.view = view;
                sl.host = host;
                return;
            }
        }
    }

    static void unregister_view_slot(void* view) noexcept {
        if (!view) return;
        for (auto& sl : s_slots_) {
            if (sl.view == view) {
                sl.view = nullptr;
                sl.host = nullptr;
            }
        }
    }

    static CspNativePaletteHost* find_host(void* view) noexcept {
        if (!view) return nullptr;
        for (const auto& sl : s_slots_) {
            if (sl.view == view) return sl.host;
        }
        return nullptr;
    }

    void clear_state_from_env() const noexcept {
        if (!desc_.palette_key || !desc_.palette_key[0]) return;
        wchar_t env_name[96]{};
        std::swprintf(env_name, 96, L"_CSPTURBO_NATPAL_%S", desc_.palette_key);
        SetEnvironmentVariableW(env_name, nullptr);
    }

    void save_state_to_env() const noexcept {
        if (!desc_.palette_key || !desc_.palette_key[0] || !native_view_ptr_ || evt_show_id_ == 0) return;
        wchar_t env_name[96]{};
        std::swprintf(env_name, 96, L"_CSPTURBO_NATPAL_%S", desc_.palette_key);
        wchar_t val[128]{};
        std::swprintf(val, 128, L"%llx|%u|%llx",
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(native_view_ptr_)),
                      static_cast<unsigned int>(evt_show_id_),
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(child_hwnd_)));
        SetEnvironmentVariableW(env_name, val);
    }

    void ensure_custom_vtable_initialized() const noexcept {
        if (s_custom_vtable_ || !base_view_vtable_) return;
        std::memcpy(s_vtable_storage_, base_view_vtable_ - 1,
                    (1 + kPWViewVtableSlots) * sizeof(void*));
        s_custom_vtable_      = &s_vtable_storage_[1];
        s_orig_view_dtor_     = reinterpret_cast<ViewDtorFn>(s_custom_vtable_[1]);
        s_orig_view_set_rect_ = reinterpret_cast<ViewSetRectFn>(s_custom_vtable_[8]);
        s_orig_view_on_draw_  = reinterpret_cast<ViewOnDrawFn>(s_custom_vtable_[42]);
        s_orig_view_on_vis_   = reinterpret_cast<ViewOnVisFn>(s_custom_vtable_[78]);
        s_custom_vtable_[1]   = reinterpret_cast<void*>(&CspNativePaletteHost::vfn_view_dtor);
        s_custom_vtable_[8]   = reinterpret_cast<void*>(&CspNativePaletteHost::vfn_view_set_rect);
        s_custom_vtable_[42]  = reinterpret_cast<void*>(&CspNativePaletteHost::vfn_view_on_draw);
        s_custom_vtable_[78]  = reinterpret_cast<void*>(&CspNativePaletteHost::vfn_view_on_vis);
    }

    static void* __fastcall vfn_view_dtor(void* self, uint32_t flags) noexcept {
        if (auto* h = find_host(self)) {
            h->clear_state_from_env();
            h->native_view_ptr_ = nullptr;
            h->native_registered_ = false;
            if (h->child_hwnd_ && IsWindow(h->child_hwnd_)) {
                DestroyWindow(h->child_hwnd_);
                h->child_hwnd_ = nullptr;
            }
            unregister_view_slot(self);
        }
        return s_orig_view_dtor_ ? s_orig_view_dtor_(self, flags) : self;
    }

    static void __fastcall vfn_view_set_rect(void* self, const void* rect) noexcept {
        if (s_orig_view_set_rect_) s_orig_view_set_rect_(self, rect);
        if (auto* h = find_host(self)) {
            h->sync_native_view_host(self);
        }
    }

    static void __fastcall vfn_view_on_draw(void* self, void* dc, const void* rect) noexcept {
        if (s_orig_view_on_draw_) s_orig_view_on_draw_(self, dc, rect);
        if (auto* h = find_host(self)) {
            // Exact match to TurboFeaturesPanel: ScopedDockedPanelClip protects our rect during
            // ScreenBlit — skip redundant sync/InvalidateRect spam on every host frame during drag/resize!
            HWND ch = h->child_hwnd_;
            if (ch && IsWindow(ch) && IsWindowVisible(ch) &&
                h->last_native_host_ && GetParent(ch) == h->last_native_host_) {
                // If host moved while/after being partially off-screen, force child repaint so newly exposed area updates!
                RECT hwr{};
                if (GetWindowRect(h->last_native_host_, &hwr)) {
                    const bool now_off = csp_turbo::is_rect_partially_offscreen(hwr);
                    const bool moved   = (hwr.left != h->last_host_win_rc_.left || hwr.top != h->last_host_win_rc_.top ||
                                          hwr.right != h->last_host_win_rc_.right || hwr.bottom != h->last_host_win_rc_.bottom);
                    if ((h->host_was_offscreen_ || now_off) && moved) {
                        RedrawWindow(ch, nullptr, nullptr, RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
                    }
                    h->host_was_offscreen_ = now_off;
                    h->last_host_win_rc_   = hwr;
                }
                return;
            }
            h->sync_native_view_host(self);
        }
    }

    static void __fastcall vfn_view_on_vis(void* self) noexcept {
        if (s_orig_view_on_vis_) s_orig_view_on_vis_(self);
        if (auto* h = find_host(self)) {
            h->sync_native_view_host(self);
        }
    }

    static void rasterize_glyph_rgba(
        IconGlyph glyph,
        uint8_t*  rgb_plane,
        int32_t   rgb_stride,
        uint8_t*  alpha_plane,
        int32_t   alpha_stride,
        int32_t   w,
        int32_t   h
    ) noexcept {
        if (!rgb_plane || !alpha_plane || w <= 0 || h <= 0) return;
        const float inv_w = 2.0f / static_cast<float>(w);
        const float inv_h = 2.0f / static_cast<float>(h);
        constexpr uint8_t kIconLum = 64u; // CSP inverts monochrome PWIcons in Dark Mode -> crisp #BFBFBF

        auto sd_box = [](float px, float py, float cx, float cy, float hx, float hy) noexcept -> float {
            const float dx = std::fabs(px - cx) - hx;
            const float dy = std::fabs(py - cy) - hy;
            const float ox = std::max(dx, 0.0f);
            const float oy = std::max(dy, 0.0f);
            return std::sqrt(ox * ox + oy * oy) + std::min(std::max(dx, dy), 0.0f);
        };
        auto sd_seg = [](float px, float py, float ax, float ay, float bx, float by) noexcept -> float {
            const float abx = bx - ax, aby = by - ay;
            const float ab2 = abx * abx + aby * aby;
            float t = (ab2 > 1e-6f) ? ((px - ax) * abx + (py - ay) * aby) / ab2 : 0.0f;
            t = std::clamp(t, 0.0f, 1.0f);
            return std::hypot(px - (ax + t * abx), py - (ay + t * aby));
        };

        const float stroke = std::max(0.072f, 0.85f * (2.0f / static_cast<float>(std::min(w, h))));
        auto sd_tri = [&](float px, float py, float ax, float ay, float bx, float by, float cx, float cy) noexcept -> float {
            const float d1 = sd_seg(px, py, ax, ay, bx, by);
            const float d2 = sd_seg(px, py, bx, by, cx, cy);
            const float d3 = sd_seg(px, py, cx, cy, ax, ay);
            const float d = std::min({d1, d2, d3});
            const float s1 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
            const float s2 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
            const float s3 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
            const bool inside = ((s1 >= 0.0f && s2 >= 0.0f && s3 >= 0.0f) ||
                                 (s1 <= 0.0f && s2 <= 0.0f && s3 <= 0.0f));
            return inside ? -d : d;
        };

        auto sdf = [&](float nx, float ny) noexcept -> float {
            if (glyph == IconGlyph::Blocks) {
                // Crisp CSP-weight outline nested C-block icon
                float d = std::fabs(sd_box(nx, ny, 0.0f, -0.52f, 0.68f, 0.14f)) - stroke * 0.72f;
                d = std::min(d, sd_seg(nx, ny, -0.58f, -0.38f, -0.58f, 0.56f) - stroke);
                d = std::min(d, sd_seg(nx, ny, -0.58f,  0.56f,  0.34f, 0.56f) - stroke);
                d = std::min(d, std::fabs(sd_box(nx, ny, 0.14f, -0.06f, 0.48f, 0.12f)) - stroke * 0.72f);
                d = std::min(d, sd_seg(nx, ny, -0.28f,  0.26f,  0.58f, 0.26f) - stroke);
                return d;
            } else if (glyph == IconGlyph::ActionList) {
                // Crisp CSP-style solid play triangle + 3 clean action-list lines
                float d = sd_tri(nx, ny, -0.72f, -0.44f, -0.72f, 0.44f, -0.22f, 0.00f);
                d = std::min(d, sd_seg(nx, ny, -0.04f, -0.46f, 0.72f, -0.46f) - stroke);
                d = std::min(d, sd_seg(nx, ny, -0.04f,  0.00f, 0.72f,  0.00f) - stroke);
                d = std::min(d, sd_seg(nx, ny, -0.04f,  0.46f, 0.72f,  0.46f) - stroke);
                return d;
            } else if (glyph == IconGlyph::RedoBranch) {
                // Crisp CSP-style Undo Tree / Redo Recovery branch fork with curved redo arrow
                // Main vertical history stem + bottom & branch-point nodes
                float d = sd_seg(nx, ny, -0.40f, 0.64f, -0.40f, -0.60f) - stroke;
                d = std::min(d, std::hypot(nx + 0.40f, ny - 0.64f) - stroke * 1.75f);
                d = std::min(d, std::hypot(nx + 0.40f, ny + 0.60f) - stroke * 1.75f);
                // Forked redo branch curving up-right from (-0.40, 0.14) -> (0.44, -0.34)
                d = std::min(d, sd_seg(nx, ny, -0.40f,  0.14f,  0.08f, -0.34f) - stroke);
                d = std::min(d, sd_seg(nx, ny,  0.08f, -0.34f,  0.52f, -0.34f) - stroke);
                // Crisp arrowhead at tip (0.64, -0.34)
                d = std::min(d, sd_tri(nx, ny, 0.28f, -0.62f, 0.28f, -0.06f, 0.72f, -0.34f));
                return d;
            } else {
                // Crisp CSP-style Time-Travel History open rewind ring + arrow + clock hands
                const float r = std::hypot(nx, ny);
                const float ang = std::atan2(ny, nx);
                constexpr float kR = 0.68f;
                // Open gap in upper-left (-2.55..-1.85 rad) for crisp rewind arrowhead
                float d = 1e9f;
                if (ang < -2.55f || ang > -1.85f) {
                    d = std::fabs(r - kR) - stroke;
                } else {
                    const float ex1 = kR * std::cos(-2.55f), ey1 = kR * std::sin(-2.55f);
                    const float ex2 = kR * std::cos(-1.85f), ey2 = kR * std::sin(-1.85f);
                    d = std::min(std::hypot(nx - ex1, ny - ey1), std::hypot(nx - ex2, ny - ey2)) - stroke;
                }
                // Counter-clockwise rewind arrowhead at top-left (-0.56, -0.40)
                d = std::min(d, sd_tri(nx, ny, -0.74f, -0.20f, -0.24f, -0.32f, -0.56f, -0.72f));
                // Clock hands (12 o'clock + 4 o'clock)
                d = std::min(d, sd_seg(nx, ny, 0.0f, 0.0f, 0.0f, -0.38f) - stroke * 0.9f);
                d = std::min(d, sd_seg(nx, ny, 0.0f, 0.0f, 0.28f,  0.22f) - stroke * 0.9f);
                return d;
            }
        };

        for (int32_t y = 0; y < h; ++y) {
            uint8_t* rgb_row = rgb_plane + static_cast<int64_t>(y) * rgb_stride;
            uint8_t* a_row   = alpha_plane + static_cast<int64_t>(y) * alpha_stride;
            for (int32_t x = 0; x < w; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 4; ++sy) {
                    const float ny = (static_cast<float>(y) + (static_cast<float>(sy) + 0.5f) * 0.25f) * inv_h - 1.0f;
                    for (int sx = 0; sx < 4; ++sx) {
                        const float nx = (static_cast<float>(x) + (static_cast<float>(sx) + 0.5f) * 0.25f) * inv_w - 1.0f;
                        if (sdf(nx, ny) <= 0.0f) cov += 1.0f;
                    }
                }
                const uint8_t a = static_cast<uint8_t>(std::clamp(static_cast<int>(cov * (255.0f / 16.0f) + 0.5f), 0, 255));
                if (a == 0) {
                    rgb_row[x * 4 + 0] = 0;
                    rgb_row[x * 4 + 1] = 0;
                    rgb_row[x * 4 + 2] = 0;
                    rgb_row[x * 4 + 3] = 0xFF;
                    a_row[x] = 0;
                } else {
                    rgb_row[x * 4 + 0] = kIconLum;
                    rgb_row[x * 4 + 1] = kIconLum;
                    rgb_row[x * 4 + 2] = kIconLum;
                    rgb_row[x * 4 + 3] = 0xFF;
                    a_row[x] = a;
                }
            }
        }
    }

    BoostSharedPtr build_icon_offscreen_seh(int32_t w, int32_t h) const noexcept {
        BoostSharedPtr out_sp{ nullptr, nullptr };
        if (!fn_off_create_ || !fn_off_init_rgba_ || !fn_lock_ctor_ || !fn_lock_dtor_ ||
            !fn_lock_rect_ || !fn_lock_seek_ || !fn_sp_dtor_) {
            return out_sp;
        }
        __try {
            fn_off_create_(&out_sp);
            if (!out_sp.ptr) return out_sp;

            fn_off_init_rgba_(out_sp.ptr, w, h, 1);

            alignas(16) uint8_t acc[0x180]{};
            fn_lock_ctor_(acc, out_sp.ptr);
            const int32_t rect[4] = { 0, 0, w, h };
            bool ok = false;
            if (fn_lock_rect_(acc, 1 /* write */, rect) != 0 && fn_lock_seek_(acc, 0, 0) != 0) {
                auto* rgb_p = *reinterpret_cast<uint8_t* const*>(acc + 0x60);
                auto* alp_p = *reinterpret_cast<uint8_t* const*>(acc + 0x58);
                const int32_t rgb_str = *reinterpret_cast<const int32_t*>(acc + 0x98);
                const int32_t alp_str = *reinterpret_cast<const int32_t*>(acc + 0xA0);
                if (rgb_p && alp_p && rgb_str >= w * 4 && alp_str >= w) {
                    rasterize_glyph_rgba(desc_.icon_glyph, rgb_p, rgb_str, alp_p, alp_str, w, h);
                    ok = true;
                }
            }
            fn_lock_dtor_(acc);
            if (ok && fn_off_mark_dirty_) fn_off_mark_dirty_(out_sp.ptr);
            if (!ok) {
                fn_sp_dtor_(&out_sp);
                out_sp = { nullptr, nullptr };
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = { nullptr, nullptr };
        }
        return out_sp;
    }

    BoostSharedPtr build_pwicon_seh(int32_t logical_w, int32_t logical_h) const noexcept {
        BoostSharedPtr icon_sp{ nullptr, nullptr };
        if (!fn_icon_entry_ct_ || !fn_icon_create_ || !fn_sp_dtor_) return icon_sp;
        __try {
            BoostSharedPtr off1 = build_icon_offscreen_seh(logical_w, logical_h);
            if (!off1.ptr) return icon_sp;
            BoostSharedPtr off2 = build_icon_offscreen_seh(logical_w * 2, logical_h * 2);

            PWIconEntry entries[2]{};
            int32_t count = 0;
            fn_icon_entry_ct_(&entries[count++], &off1);
            if (off2.ptr) {
                fn_icon_entry_ct_(&entries[count++], &off2);
            }

            PWIconEntryVec vec{ &entries[0], &entries[count], &entries[count] };
            fn_icon_create_(&icon_sp, logical_w, logical_h, &vec);

            for (int32_t i = 0; i < count; ++i) {
                fn_sp_dtor_(&entries[i].off_sp);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            icon_sp = { nullptr, nullptr };
        }
        return icon_sp;
    }

    static void* get_ur_app_seh() noexcept {
        void* ur_app = nullptr;
        __try {
            const auto* ctx_p = g_sym_table.global_ptr<void* const>("PWAppContextPtr");
            if (ctx_p && *ctx_p) {
                ur_app = *reinterpret_cast<void* const*>(*ctx_p);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ur_app = nullptr;
        }
        return ur_app;
    }

    HWND find_stale_fallback_frame() const noexcept {
        if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_)) {
            return fallback_frame_hwnd_;
        }
        if (desc_.wide_title && desc_.wide_title[0]) {
            HWND probe = FindWindowW(nullptr, desc_.wide_title);
            if (probe && IsWindow(probe)) {
                wchar_t cls[64]{};
                if (GetClassNameW(probe, cls, 64) > 0 && std::wcsstr(cls, L"CSPTurboNativeFrame_") != nullptr) {
                    return probe;
                }
            }
        }
        return nullptr;
    }

    // Exact URApp::ApplyWorkspace floating-palette creation path (CSP 5.2.1.0 @ 0x14033E0D1..0x14033E1A1):
    // When a palette is registered live AFTER ApplyWorkspace already ran (e.g. via hot-reload),
    // RegisterPalette only adds metadata & Window-menu entry — no PWDockWindow exists yet!
    // Calling FindEntry -> IsPaletteAttached -> CreateFloatingPaletteWindow -> ClampToMonitorWorkArea
    // instantiates a 100% GENUINE native CSP dockable/floatable PWDockWindow live with zero restart!
    bool ensure_live_native_dock_window_seh(void* ur_app) noexcept {
        if (!ur_app || !native_registered_ || !desc_.palette_key || !desc_.palette_key[0]) return false;
        if (!fn_pwstr_ctor_ || !fn_pwstr_dtor_ || !fn_sp_dtor_) return false;

        using FindEntryFn   = void**(__fastcall*)(void* dock_mgr, void* out_iter, const void* key_pwstr);
        using IsAttachedFn  = int32_t(__fastcall*)(BoostSharedPtr* sp_view_byval);
        using CreateFloatFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_win_sp, const void* pal_info, const int32_t pos_xy[2]);
        using ClampWinFn    = void(__fastcall*)(void* pw_win);

        auto fn_find   = g_sym_table.helper_fn<FindEntryFn>("DockWindowManager::FindEntry");
        auto fn_is_att = g_sym_table.helper_fn<IsAttachedFn>("DockWindowManager::IsPaletteAttached");
        auto fn_create = g_sym_table.helper_fn<CreateFloatFn>("DockWindowManager::CreateFloatingPaletteWindow");
        auto fn_clamp  = g_sym_table.helper_fn<ClampWinFn>("PWWindow::ClampToMonitorWorkArea");
        if (!fn_find || !fn_is_att || !fn_create) return false;

        __try {
            alignas(16) uint8_t key_str[0x40]{};
            fn_pwstr_ctor_(key_str, desc_.palette_key);

            void* dock_mgr = reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_dock_mgr;
            alignas(8) uint8_t iter_buf[0x28]{};
            void** res = fn_find(dock_mgr, iter_buf, key_str);
            fn_pwstr_dtor_(key_str);

            uint8_t* entry = (res && *res) ? reinterpret_cast<uint8_t*>(*res) : nullptr;
            if (!entry) return false;

            const uint8_t* pal_info = entry + 0x38;
            BoostSharedPtr sp_view{};
            sp_view.ptr  = *reinterpret_cast<void* const*>(pal_info + 0x00);
            sp_view.ctrl = *reinterpret_cast<uint8_t* const*>(pal_info + 0x08);
            if (!sp_view.ptr) return false;

            BoostSharedPtr chk_arg = sp_view;
            RTDynamicCastVtableCache::sp_addref(chk_arg.ctrl);
            if (fn_is_att(&chk_arg) != 0) {
                return true; // Already attached to a genuine native CSP PWDockWindow!
            }

            // Center initial floating position over CSP's top-level window (or monitor work area)
            RECT work{};
            HWND ref_w = (owner_hwnd_ && IsWindow(owner_hwnd_)) ? GetAncestor(owner_hwnd_, GA_ROOT) : nullptr;
            if (!ref_w || !GetWindowRect(ref_w, &work)) {
                SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            }
            const int32_t pos_xy[2] = {
                static_cast<int32_t>(work.left + std::max<LONG>(48, (work.right  - work.left - desc_.init_w) / 2)),
                static_cast<int32_t>(work.top  + std::max<LONG>(48, (work.bottom - work.top  - desc_.init_h) / 2))
            };

            BoostSharedPtr out_win{};
            fn_create(&out_win, pal_info, pos_xy);
            const bool created = (out_win.ptr != nullptr);
            if (created && fn_clamp) {
                fn_clamp(out_win.ptr);
            }
            if (out_win.ptr || out_win.ctrl) {
                fn_sp_dtor_(&out_win);
            }
            return created;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool register_native_palette_seh(void* ur_app) noexcept {
        __try {
            static constexpr char kCmdGuid[] = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
            fn_evtid_reg_(evt_show_buf_,   kCmdGuid, desc_.evt_show_name, 1);
            fn_evtid_reg_(evt_bubble_buf_, kCmdGuid, desc_.evt_bub_name,  1);
            evt_show_id_   = fn_evtid_get_(evt_show_buf_);
            evt_bubble_id_ = fn_evtid_get_(evt_bubble_buf_);
            if (evt_show_id_ == 0) return false;

            BoostSharedPtr view_sp{};
            fn_view_create_(&view_sp);
            if (!view_sp.ptr) return false;

            ensure_custom_vtable_initialized();
            *reinterpret_cast<void***>(view_sp.ptr) = s_custom_vtable_;
            native_view_ptr_ = view_sp.ptr;
            register_view_slot(native_view_ptr_, this);

            alignas(16) uint8_t key_str[0x40]{};
            alignas(16) uint8_t title_str[0x40]{};
            fn_pwstr_ctor_(key_str,   desc_.palette_key);
            fn_pwstr_ctor_(title_str, desc_.palette_title);

            BoostSharedPtr view_arg = view_sp;
            RTDynamicCastVtableCache::sp_addref(view_arg.ctrl);
            BoostSharedPtr icon_norm  = build_pwicon_seh(24, 24);
            BoostSharedPtr icon_small = build_pwicon_seh(20, 20);
            const PWSize init_sz{ desc_.init_w, desc_.init_h };
            const PWSize min_sz { desc_.min_w,  desc_.min_h  };
            const PWSize max_sz { 0, 0 };

            fn_reg_palette_(
                reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_dock_mgr,
                key_str,
                &view_arg,
                title_str,
                &icon_norm,
                &icon_small,
                evt_show_id_,
                0u, 0u,
                evt_bubble_id_,
                0u, 0u, 0u,
                &init_sz,
                &min_sz,
                &max_sz,
                2,
                3
            );

            if (fn_reg_bubble_ && evt_bubble_id_ != 0) {
                fn_reg_bubble_(key_str, evt_bubble_id_);
            }

            // Add entry into CSP's top-level Window menu directly before "Tool"
            void* menu_mgr = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_menu_mgr_ptr);
            if (menu_mgr && fn_menu_get_ && fn_menu_find_evt_ && fn_item_submenu_ &&
                fn_item_create_ && fn_menu_add_item_) {
                alignas(8) uint8_t evt_tool_buf[0x28]{};
                fn_evtid_reg_(evt_tool_buf, kCmdGuid, "windowshowtoolpalette", 1);
                const uint32_t evt_tool_id = fn_evtid_get_(evt_tool_buf);

                BoostSharedPtr main_menu{};
                fn_menu_get_(menu_mgr, &main_menu, 3);
                if (main_menu.ptr) {
                    BoostSharedPtr win_menu{};
                    void* tool_item_raw = nullptr;
                    auto* top_beg = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(main_menu.ptr) + 0x08);
                    auto* top_end = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(main_menu.ptr) + 0x10);
                    const ptrdiff_t top_cnt = (top_beg && top_end > top_beg) ? (top_end - top_beg) : 0;
                    for (ptrdiff_t ti = 0; ti < top_cnt && ti < 32; ++ti) {
                        if (!top_beg[ti].ptr) continue;
                        BoostSharedPtr sub{};
                        fn_item_submenu_(top_beg[ti].ptr, &sub);
                        if (!sub.ptr) continue;
                        BoostSharedPtr probe{};
                        if (evt_tool_id != 0) fn_menu_find_evt_(sub.ptr, &probe, evt_tool_id);
                        if (probe.ptr) {
                            tool_item_raw = probe.ptr;
                            fn_sp_dtor_(&probe);
                            win_menu = sub;
                            break;
                        }
                        fn_sp_dtor_(&probe);
                        fn_sp_dtor_(&sub);
                    }
                    if (win_menu.ptr) {
                        BoostSharedPtr item{};
                        fn_item_create_(&item, 0u, title_str, evt_show_id_);
                        if (item.ptr) {
                            BoostSharedPtr item_arg = item;
                            RTDynamicCastVtableCache::sp_addref(item_arg.ctrl);
                            fn_menu_add_item_(win_menu.ptr, &item_arg);
                            auto* vec_beg = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(win_menu.ptr) + 0x08);
                            auto* vec_end = *reinterpret_cast<BoostSharedPtr**>(reinterpret_cast<uint8_t*>(win_menu.ptr) + 0x10);
                            const ptrdiff_t count = (vec_beg && vec_end > vec_beg) ? (vec_end - vec_beg) : 0;
                            ptrdiff_t target_idx = -1;
                            if (tool_item_raw && count > 1) {
                                for (ptrdiff_t k = 0; k < count - 1; ++k) {
                                    if (vec_beg[k].ptr == tool_item_raw) { target_idx = k; break; }
                                }
                            }
                            if (target_idx >= 0 && target_idx < count - 1) {
                                const BoostSharedPtr added = vec_beg[count - 1];
                                std::memmove(&vec_beg[target_idx + 1], &vec_beg[target_idx],
                                             static_cast<size_t>((count - 1) - target_idx) * sizeof(BoostSharedPtr));
                                vec_beg[target_idx] = added;
                            }
                            fn_sp_dtor_(&item);

                            if (fn_set_menumgr_) {
                                BoostSharedPtr mm_copy{};
                                mm_copy.ptr  = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_menu_mgr_ptr);
                                mm_copy.ctrl = *reinterpret_cast<uint8_t**>(reinterpret_cast<uint8_t*>(ur_app) + g_csp_structs.urapp_menu_mgr_ctrl);
                                if (mm_copy.ptr) {
                                    RTDynamicCastVtableCache::sp_addref(mm_copy.ctrl);
                                    fn_set_menumgr_(ur_app, &mm_copy);
                                }
                            }
                        }
                        fn_sp_dtor_(&win_menu);
                    }
                    fn_sp_dtor_(&main_menu);
                }
            }

            fn_pwstr_dtor_(title_str);
            fn_pwstr_dtor_(key_str);
            fn_sp_dtor_(&view_sp);
            native_registered_ = true;
            save_state_to_env();
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            native_view_ptr_ = nullptr;
            return false;
        }
    }

    bool query_native_view_rect_seh(void* view, HWND& host_hwnd, int32_t win_rc[4], bool& visible) const noexcept {
        __try {
            visible = (fn_view_is_vis_(view) != 0);
            BoostSharedPtr root_sp{};
            fn_view_get_win_(view, &root_sp);
            if (root_sp.ptr) {
                const auto* rv      = reinterpret_cast<const uint8_t*>(root_sp.ptr);
                const auto* pw_win  = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_px);
                const auto* pw_ctrl = *reinterpret_cast<const uint8_t* const*>(rv + g_csp_structs.pwsash_win_ctrl);
                if (pw_win && pw_ctrl && *reinterpret_cast<const int32_t*>(pw_ctrl + 8) > 0) {
                    if (*reinterpret_cast<const int32_t*>(pw_win + 0x18) != 0) {
                        const auto* os_win = *reinterpret_cast<const uint8_t* const*>(pw_win + 0x20);
                        if (os_win) host_hwnd = *reinterpret_cast<HWND const*>(os_win + 0xD0);
                    }
                }
            }
            if (root_sp.ptr || root_sp.ctrl) fn_sp_dtor_(&root_sp);
            if (visible && host_hwnd && IsWindow(host_hwnd)) {
                if (!IsWindowVisible(host_hwnd) || IsIconic(host_hwnd)) {
                    visible = false;
                } else {
                    int32_t loc_rc[4]{ 0, 0, 0, 0 };
                    fn_view_loc_rect_(view, loc_rc);
                    fn_view_conv_win_(view, win_rc, loc_rc);
                }
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    void sync_native_view_host(void* view) noexcept {
        if (!view || shutting_down_ || !fn_view_get_win_ || !fn_view_loc_rect_ ||
            !fn_view_conv_win_ || !fn_view_is_vis_ || !fn_sp_dtor_) {
            return;
        }
        if (in_sync_) return;
        in_sync_ = true;

        HWND host_hwnd = nullptr;
        int32_t win_rc[4]{ 0, 0, 0, 0 };
        bool visible = false;
        const bool ok = query_native_view_rect_seh(view, host_hwnd, win_rc, visible);
        if (!ok) {
            in_sync_ = false;
            return;
        }

        const int32_t w = win_rc[2] - win_rc[0];
        const int32_t h = win_rc[3] - win_rc[1];
        if (!visible || !host_hwnd || !IsWindow(host_hwnd) || w < 16 || h < 16) {
            if (child_hwnd_ && IsWindow(child_hwnd_) && IsWindowVisible(child_hwnd_)) {
                ShowWindow(child_hwnd_, SW_HIDE);
            }
            in_sync_ = false;
            return;
        }

        if (!child_hwnd_ || !IsWindow(child_hwnd_)) {
            if (desc_.create_child) {
                child_hwnd_ = desc_.create_child(host_hwnd, desc_.ctx);
            }
            if (child_hwnd_ && IsWindow(child_hwnd_)) {
                last_native_host_ = host_hwnd;
                last_native_rc_   = { win_rc[0], win_rc[1], win_rc[2], win_rc[3] };
                SetWindowPos(child_hwnd_, HWND_TOP, win_rc[0], win_rc[1], w, h,
                             SWP_NOACTIVATE | SWP_SHOWWINDOW);
                save_state_to_env();
                if (desc_.on_show_sync) desc_.on_show_sync(child_hwnd_, desc_.ctx);
                RedrawWindow(child_hwnd_, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            }
            in_sync_ = false;
            return;
        }

        const bool host_changed = (GetParent(child_hwnd_) != host_hwnd);
        if (host_changed) {
            SetParent(child_hwnd_, host_hwnd);
            last_native_host_ = host_hwnd;
        }

        const bool was_vis = (IsWindowVisible(child_hwnd_) != FALSE);
        const bool size_changed =
            (last_native_rc_.right - last_native_rc_.left) != w ||
            (last_native_rc_.bottom - last_native_rc_.top) != h;
        const bool pos_changed = host_changed ||
            last_native_rc_.left != win_rc[0] || last_native_rc_.top != win_rc[1];

        if (!was_vis || pos_changed || size_changed) {
            const RECT prev_rc = last_native_rc_;
            last_native_rc_ = { win_rc[0], win_rc[1], win_rc[2], win_rc[3] };
            UINT swp = SWP_NOACTIVATE;
            HWND z_after = nullptr;
            if (!was_vis || host_changed) {
                swp |= SWP_SHOWWINDOW;
                z_after = HWND_TOP;
            } else {
                // Suppress intermediate Win32 flash/erase during live resize/reposition;
                // child's WM_SIZE (or explicit RedrawWindow below) performs ONE atomic BitBlt!
                swp |= SWP_NOZORDER | SWP_NOREDRAW;
            }
            if (!size_changed && !host_changed) swp |= SWP_NOSIZE;
            if (!pos_changed  && !host_changed) swp |= SWP_NOMOVE;
            SetWindowPos(child_hwnd_, z_after, win_rc[0], win_rc[1], w, h, swp);
            if (!was_vis && desc_.on_show_sync) {
                desc_.on_show_sync(child_hwnd_, desc_.ctx);
            }
            if (was_vis && !host_changed) {
                // Invalidate ONLY the narrow exposed edge strips of host_hwnd when shrinking/shifting
                // (NEVER invalidate behind child_hwnd_ — prevents host background flash on resize!).
                if (win_rc[0] > prev_rc.left) {
                    RECT s{ prev_rc.left, prev_rc.top, std::min<LONG>(win_rc[0], prev_rc.right), prev_rc.bottom };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (win_rc[2] < prev_rc.right) {
                    RECT s{ std::max<LONG>(win_rc[2], prev_rc.left), prev_rc.top, prev_rc.right, prev_rc.bottom };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (win_rc[1] > prev_rc.top) {
                    RECT s{ prev_rc.left, prev_rc.top, prev_rc.right, std::min<LONG>(win_rc[1], prev_rc.bottom) };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (win_rc[3] < prev_rc.bottom) {
                    RECT s{ prev_rc.left, std::max<LONG>(win_rc[3], prev_rc.top), prev_rc.right, prev_rc.bottom };
                    InvalidateRect(host_hwnd, &s, FALSE);
                }
                if (!size_changed && pos_changed) {
                    // Pure move under SWP_NOREDRAW didn't fire WM_SIZE -> paint child synchronously once.
                    RedrawWindow(child_hwnd_, nullptr, nullptr,
                                 RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                }
            } else {
                RedrawWindow(child_hwnd_, nullptr, nullptr,
                             RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            }
        }
        in_sync_ = false;
    }

    // ========================================================================
    // Frameless CSP-Native Floating Palette Fallback (for hot-reload before restart)
    // Zero-flicker: double-buffered titlebar strip, never paints behind child,
    // synchronous RDW_UPDATENOW on resize, zero repaint on pure move.
    // ========================================================================
    struct FallbackFrameState {
        CspNativePaletteHost* host       = nullptr;
        CspThemePalette       theme{};
        HFONT                 title_font = nullptr;
        HDC                   bb_dc      = nullptr;
        HBITMAP               bb_bmp     = nullptr;
        HGDIOBJ               bb_old     = nullptr;
        int                   bb_w       = 0;
        int                   bb_h       = 0;
        int                   last_cw    = -1;
        int                   last_ch    = -1;
        int                   hover_btn  = 0; // 1 = max/restore, 2 = close
        bool                  maximized  = false;
        bool                  was_offscreen = false;
        RECT                  last_win_rc{};
        RECT                  restore_rc{};
    };

    static void ensure_fallback_bb(HDC hdc, FallbackFrameState* fs, int w, int h) noexcept {
        if (!fs || w <= 0 || h <= 0) return;
        if (fs->bb_dc && fs->bb_bmp && fs->bb_w >= w && fs->bb_h >= h) return;
        const int alloc_w = std::max(fs->bb_w, std::max(256, (w + 127) & ~127));
        const int alloc_h = std::max(fs->bb_h, std::max(kFallbackTitleH + 4, h));
        if (fs->bb_dc && fs->bb_old) SelectObject(fs->bb_dc, fs->bb_old);
        if (fs->bb_bmp) DeleteObject(fs->bb_bmp);
        if (!fs->bb_dc) fs->bb_dc = CreateCompatibleDC(hdc);
        fs->bb_w = alloc_w;
        fs->bb_h = alloc_h;
        fs->bb_bmp = CreateCompatibleBitmap(hdc, fs->bb_w, fs->bb_h);
        fs->bb_old = SelectObject(fs->bb_dc, fs->bb_bmp);
    }

    static void destroy_fallback_bb(FallbackFrameState* fs) noexcept {
        if (!fs) return;
        if (fs->bb_dc && fs->bb_old) SelectObject(fs->bb_dc, fs->bb_old);
        if (fs->bb_bmp) { DeleteObject(fs->bb_bmp); fs->bb_bmp = nullptr; }
        if (fs->bb_dc)  { DeleteDC(fs->bb_dc);      fs->bb_dc  = nullptr; }
        fs->bb_old = nullptr;
        fs->bb_w = fs->bb_h = 0;
    }

    void show_frameless_fallback(HWND owner_hwnd) noexcept {
        // Close any stale frameless fallback window owned by a previous hot-reload generation!
        if (desc_.wide_title && desc_.wide_title[0]) {
            HWND stale = FindWindowW(nullptr, desc_.wide_title);
            if (stale && IsWindow(stale) && stale != fallback_frame_hwnd_) {
                DestroyWindow(stale);
            }
        }
        if (fallback_frame_hwnd_ && IsWindow(fallback_frame_hwnd_)) {
            if (child_hwnd_ && IsWindow(child_hwnd_) && desc_.on_show_sync) {
                desc_.on_show_sync(child_hwnd_, desc_.ctx);
            }
            ShowWindow(fallback_frame_hwnd_, SW_SHOW);
            SetWindowPos(fallback_frame_hwnd_, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
            SetForegroundWindow(fallback_frame_hwnd_);
            if (child_hwnd_ && IsWindow(child_hwnd_)) InvalidateRect(child_hwnd_, nullptr, FALSE);
            return;
        }

        if (!s_frame_cls_reg_) {
            std::swprintf(s_frame_cls_, 64, L"CSPTurboNativeFrame_%p",
                          reinterpret_cast<const void*>(&CspNativePaletteHost::fallback_frame_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.style         = CS_DBLCLKS;
            wc.lpfnWndProc   = &CspNativePaletteHost::fallback_frame_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
            wc.lpszClassName = s_frame_cls_;
            const ATOM a = RegisterClassExW(&wc);
            s_frame_cls_reg_ = (a != 0) || (GetLastError() == ERROR_CLASS_ALREADY_EXISTS);
            if (!s_frame_cls_reg_) return;
        }
        const wchar_t* kFrameCls = s_frame_cls_;

        auto* fs = new FallbackFrameState();
        fs->host  = this;
        fs->theme = query_csp_theme(exe_base_);
        fs->title_font = CreateFontW(-12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                     OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                     DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        // Center over owner window (or primary monitor work area)
        RECT work{};
        if (owner_hwnd && IsWindow(owner_hwnd)) {
            GetWindowRect(owner_hwnd, &work);
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        }
        const int fw = desc_.init_w + kFallbackBorder * 2;
        const int fh = desc_.init_h + kFallbackTitleH + kFallbackBorder * 2;
        const int fx = work.left + std::max(24, static_cast<int>((work.right - work.left - fw) / 2));
        const int fy = work.top  + std::max(24, static_cast<int>((work.bottom - work.top - fh) / 2));

        HWND frame = CreateWindowExW(
            WS_EX_TOOLWINDOW,
            kFrameCls,
            desc_.wide_title,
            WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN | WS_VISIBLE,
            fx, fy, fw, fh,
            owner_hwnd, nullptr, GetModuleHandleW(nullptr), fs
        );
        if (!frame) {
            if (fs->title_font) DeleteObject(fs->title_font);
            delete fs;
            return;
        }
        fallback_frame_hwnd_ = frame;
        apply_csp_window_chrome(frame, fs->theme);
        SetWindowPos(frame, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }

    static void layout_fallback_child(HWND frame, FallbackFrameState* fs, bool force_paint = false) noexcept {
        if (!fs || !fs->host || !fs->host->child_hwnd_ || !IsWindow(fs->host->child_hwnd_)) return;
        RECT cr{};
        GetClientRect(frame, &cr);
        const int cw = std::max(0, static_cast<int>(cr.right - cr.left) - kFallbackBorder * 2);
        const int ch = std::max(0, static_cast<int>(cr.bottom - cr.top) - kFallbackTitleH - kFallbackBorder * 2);
        const bool size_changed = (cw != fs->last_cw || ch != fs->last_ch);
        if (!size_changed && !force_paint) return;
        fs->last_cw = cw;
        fs->last_ch = ch;
        SetWindowPos(fs->host->child_hwnd_, nullptr,
                     kFallbackBorder, kFallbackTitleH + kFallbackBorder, cw, ch,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW);
        // Child's WM_SIZE synchronously repaints when size_changed; only force when size didn't change!
        if (force_paint && !size_changed) {
            RedrawWindow(fs->host->child_hwnd_, nullptr, nullptr,
                         RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
        }
    }

    static LRESULT CALLBACK fallback_frame_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return fallback_frame_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT fallback_frame_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* fs = reinterpret_cast<FallbackFrameState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!fs) return DefWindowProcW(hwnd, msg, wp, lp);

        switch (msg) {
            case WM_NCCALCSIZE:
                // Frameless 100% client area (zero OS Win11 titlebar or thick OS border!)
                return 0;
            case WM_CREATE: {
                if (fs->host && fs->host->desc_.create_child) {
                    fs->host->child_hwnd_ = fs->host->desc_.create_child(hwnd, fs->host->desc_.ctx);
                }
                layout_fallback_child(hwnd, fs, true);
                return 0;
            }
            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
                if (mmi && fs->host) {
                    mmi->ptMinTrackSize.x = fs->host->desc_.min_w + kFallbackBorder * 2;
                    mmi->ptMinTrackSize.y = fs->host->desc_.min_h + kFallbackTitleH + kFallbackBorder * 2;
                }
                return 0;
            }
            case WM_SIZE: {
                RECT cr{};
                GetClientRect(hwnd, &cr);
                // Paint frame titlebar + ALL FOUR 1px outer borders FIRST, then resize+paint child immediately!
                RECT tb{ 0, 0, cr.right, kFallbackTitleH + kFallbackBorder + 1 };
                RECT r_lft{ 0, kFallbackTitleH, kFallbackBorder, cr.bottom };
                RECT r_bot{ 0, cr.bottom - kFallbackBorder, cr.right, cr.bottom };
                RECT r_rgt{ cr.right - kFallbackBorder, 0, cr.right, cr.bottom };
                InvalidateRect(hwnd, &tb, FALSE);
                InvalidateRect(hwnd, &r_lft, FALSE);
                InvalidateRect(hwnd, &r_bot, FALSE);
                InvalidateRect(hwnd, &r_rgt, FALSE);
                UpdateWindow(hwnd);
                layout_fallback_child(hwnd, fs, false);
                return 0;
            }
            case WM_WINDOWPOSCHANGED: {
                const LRESULT lr = DefWindowProcW(hwnd, msg, wp, lp);
                RECT wr{};
                if (GetWindowRect(hwnd, &wr)) {
                    const bool now_off = csp_turbo::is_rect_partially_offscreen(wr);
                    const bool moved   = (wr.left != fs->last_win_rc.left || wr.top != fs->last_win_rc.top ||
                                          wr.right != fs->last_win_rc.right || wr.bottom != fs->last_win_rc.bottom);
                    if ((fs->was_offscreen || now_off) && moved) {
                        RedrawWindow(hwnd, nullptr, nullptr,
                                     RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN);
                    }
                    fs->was_offscreen = now_off;
                    fs->last_win_rc   = wr;
                }
                return lr;
            }
            case WM_EXITSIZEMOVE: {
                RECT wr{};
                if (GetWindowRect(hwnd, &wr)) {
                    const bool now_off = csp_turbo::is_rect_partially_offscreen(wr);
                    if (fs->was_offscreen || now_off) {
                        RedrawWindow(hwnd, nullptr, nullptr,
                                     RDW_INVALIDATE | RDW_NOERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                    }
                    fs->was_offscreen = now_off;
                    fs->last_win_rc   = wr;
                }
                return 0;
            }
            case WM_NCHITTEST: {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                RECT wr{};
                GetWindowRect(hwnd, &wr);
                constexpr int kGrip = 6;
                const bool left   = !fs->maximized && (pt.x < wr.left + kGrip);
                const bool right  = !fs->maximized && (pt.x >= wr.right - kGrip);
                const bool top    = !fs->maximized && (pt.y < wr.top + kGrip);
                const bool bottom = !fs->maximized && (pt.y >= wr.bottom - kGrip);
                if (top && left)     return HTTOPLEFT;
                if (top && right)    return HTTOPRIGHT;
                if (bottom && left)  return HTBOTTOMLEFT;
                if (bottom && right) return HTBOTTOMRIGHT;
                if (left)            return HTLEFT;
                if (right)           return HTRIGHT;
                if (top)             return HTTOP;
                if (bottom)          return HTBOTTOM;

                // Titlebar area (leave right 2 buttons as HTCLIENT so hover/click work smoothly)
                if (pt.y < wr.top + kFallbackTitleH + kFallbackBorder) {
                    if (pt.x >= wr.right - kFallbackBorder - kFallbackBtnW * 2) {
                        return HTCLIENT;
                    }
                    return HTCAPTION;
                }
                return HTCLIENT;
            }
            case WM_MOUSEMOVE: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                int hb = 0;
                if (my >= kFallbackBorder && my < kFallbackBorder + kFallbackTitleH) {
                    if (mx >= cw - kFallbackBorder - kFallbackBtnW && mx < cw - kFallbackBorder) hb = 2;
                    else if (mx >= cw - kFallbackBorder - kFallbackBtnW * 2 && mx < cw - kFallbackBorder - kFallbackBtnW) hb = 1;
                }
                if (hb != fs->hover_btn) {
                    fs->hover_btn = hb;
                    TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                    TrackMouseEvent(&tme);
                    RECT tb{ 0, 0, cw, kFallbackTitleH + kFallbackBorder * 2 };
                    InvalidateRect(hwnd, &tb, FALSE);
                }
                return 0;
            }
            case WM_MOUSELEAVE: {
                if (fs->hover_btn != 0) {
                    fs->hover_btn = 0;
                    RECT cr{};
                    GetClientRect(hwnd, &cr);
                    RECT tb{ 0, 0, cr.right, kFallbackTitleH + kFallbackBorder * 2 };
                    InvalidateRect(hwnd, &tb, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                if (my >= kFallbackBorder && my < kFallbackBorder + kFallbackTitleH) {
                    if (mx >= cw - kFallbackBorder - kFallbackBtnW && mx < cw - kFallbackBorder) {
                        ShowWindow(hwnd, SW_HIDE);
                        return 0;
                    }
                    if (mx >= cw - kFallbackBorder - kFallbackBtnW * 2 && mx < cw - kFallbackBorder - kFallbackBtnW) {
                        toggle_fallback_maximize(hwnd, fs);
                        return 0;
                    }
                }
                return 0;
            }
            case WM_NCLBUTTONDBLCLK: {
                if (wp == HTCAPTION) {
                    toggle_fallback_maximize(hwnd, fs);
                    return 0;
                }
                break;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                if (fs->host) {
                    const CspThemePalette nt = query_csp_theme(fs->host->exe_base_);
                    if (nt.signature != fs->theme.signature) {
                        fs->theme = nt;
                        apply_csp_window_chrome(hwnd, fs->theme);
                    }
                }
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(hwnd, &ps);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                const int hdr_total_h = kFallbackTitleH + kFallbackBorder;

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_dc = [&](HDC target, int x, int y, int w, int h, COLORREF c) {
                    if (w <= 0 || h <= 0) return;
                    RECT r{ x, y, x + w, y + h };
                    SetDCBrushColor(target, c);
                    FillRect(target, &r, dc_br);
                };

                // Double-buffer the 25px header strip (zero titlebar flicker during resize!)
                if (cw > 0 && hdr_total_h > 0) {
                    ensure_fallback_bb(hdc, fs, cw, hdr_total_h);
                    HDC mdc = fs->bb_dc ? fs->bb_dc : hdc;

                    // CSP-native floating palette tab-bar chrome (left-aligned palette tab + subtle close 'x')
                    fill_dc(mdc, 0, 0, cw, hdr_total_h, fs->theme.group_border);
                    fill_dc(mdc, kFallbackBorder, kFallbackBorder, cw - kFallbackBorder * 2, kFallbackTitleH - 1, fs->theme.subtab_bg);

                    const wchar_t* ttl = (fs->host && fs->host->desc_.wide_title) ? fs->host->desc_.wide_title : L"";
                    HGDIOBJ of = fs->title_font ? SelectObject(mdc, fs->title_font) : nullptr;
                    SIZE tsz{};
                    if (ttl[0]) GetTextExtentPoint32W(mdc, ttl, static_cast<int>(std::wcslen(ttl)), &tsz);
                    const int max_tab_r = std::max(kFallbackBorder + 40, cw - kFallbackBorder - kFallbackBtnW * 2 - 4);
                    const int tab_r = std::clamp<int>(kFallbackBorder + static_cast<int>(tsz.cx) + 22, kFallbackBorder + 56, max_tab_r);
                    // Active CSP palette tab
                    fill_dc(mdc, kFallbackBorder, kFallbackBorder + 2, tab_r - kFallbackBorder, kFallbackTitleH - 2, fs->theme.header_bg);
                    fill_dc(mdc, kFallbackBorder, kFallbackBorder + 2, tab_r - kFallbackBorder, 1, fs->theme.subtab_border);
                    fill_dc(mdc, tab_r - 1, kFallbackBorder + 2, 1, kFallbackTitleH - 3, fs->theme.subtab_border);

                    SetBkMode(mdc, TRANSPARENT);
                    SetTextColor(mdc, fs->theme.text);
                    RECT tr{ kFallbackBorder + 10, kFallbackBorder + 2, tab_r - 6, kFallbackBorder + kFallbackTitleH - 1 };
                    DrawTextW(mdc, ttl, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    if (of) SelectObject(mdc, of);

                    const int bx_max = cw - kFallbackBorder - kFallbackBtnW * 2;
                    const int bx_cls = cw - kFallbackBorder - kFallbackBtnW;
                    if (fs->hover_btn == 1) {
                        fill_dc(mdc, bx_max, kFallbackBorder, kFallbackBtnW, kFallbackTitleH - 1, fs->theme.ctrl_hover);
                    }
                    if (fs->hover_btn == 2) {
                        fill_dc(mdc, bx_cls, kFallbackBorder, kFallbackBtnW, kFallbackTitleH - 1, RGB(0xB8, 0x3A, 0x3A));
                    }

                    HPEN pen_ico = CreatePen(PS_SOLID, 1, fs->hover_btn == 1 ? fs->theme.text : fs->theme.muted);
                    HPEN pen_cls = CreatePen(PS_SOLID, 1, fs->hover_btn == 2 ? RGB(0xFF, 0xFF, 0xFF) : fs->theme.muted);
                    HGDIOBJ op = SelectObject(mdc, pen_ico);
                    HGDIOBJ ob = SelectObject(mdc, GetStockObject(NULL_BRUSH));
                    const int cy = kFallbackBorder + (kFallbackTitleH - 1) / 2;
                    const int cx_m = bx_max + kFallbackBtnW / 2;
                    Rectangle(mdc, cx_m - 4, cy - 4, cx_m + 5, cy + 5);
                    SelectObject(mdc, pen_cls);
                    const int cx_c = bx_cls + kFallbackBtnW / 2;
                    MoveToEx(mdc, cx_c - 4, cy - 4, nullptr); LineTo(mdc, cx_c + 5, cy + 5);
                    MoveToEx(mdc, cx_c + 4, cy - 4, nullptr); LineTo(mdc, cx_c - 5, cy + 5);
                    SelectObject(mdc, ob);
                    SelectObject(mdc, op);
                    DeleteObject(pen_ico);
                    DeleteObject(pen_cls);

                    if (mdc != hdc) {
                        BitBlt(hdc, 0, 0, cw, hdr_total_h, mdc, 0, 0, SRCCOPY);
                    }
                }

                // Paint ONLY the 1px left, right, and bottom outer border strips (NEVER fill behind child!)
                fill_dc(hdc, 0, hdr_total_h, kFallbackBorder, ch - hdr_total_h, fs->theme.group_border);
                fill_dc(hdc, cw - kFallbackBorder, hdr_total_h, kFallbackBorder, ch - hdr_total_h, fs->theme.group_border);
                fill_dc(hdc, 0, ch - kFallbackBorder, cw, kFallbackBorder, fs->theme.group_border);

                EndPaint(hwnd, &ps);
                return 0;
            }
            case WM_CLOSE:
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            case WM_NCDESTROY: {
                if (fs->host) {
                    fs->host->fallback_frame_hwnd_ = nullptr;
                    fs->host->child_hwnd_ = nullptr;
                }
                destroy_fallback_bb(fs);
                if (fs->title_font) DeleteObject(fs->title_font);
                delete fs;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static void toggle_fallback_maximize(HWND hwnd, FallbackFrameState* fs) noexcept {
        if (!fs) return;
        if (!fs->maximized) {
            GetWindowRect(hwnd, &fs->restore_rc);
            HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{ sizeof(mi) };
            if (GetMonitorInfoW(mon, &mi)) {
                fs->maximized = true;
                SetWindowPos(hwnd, nullptr, mi.rcWork.left, mi.rcWork.top,
                             mi.rcWork.right - mi.rcWork.left, mi.rcWork.bottom - mi.rcWork.top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
        } else {
            fs->maximized = false;
            SetWindowPos(hwnd, nullptr, fs->restore_rc.left, fs->restore_rc.top,
                         fs->restore_rc.right - fs->restore_rc.left,
                         fs->restore_rc.bottom - fs->restore_rc.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    uint8_t*       exe_base_            = nullptr;
    Descriptor     desc_{};
    bool           native_registered_   = false;
    bool           shutting_down_       = false;
    bool           in_sync_             = false;
    void*          native_view_ptr_     = nullptr;
    HWND           child_hwnd_          = nullptr;
    HWND           fallback_frame_hwnd_ = nullptr;
    HWND           owner_hwnd_          = nullptr;
    HWND           last_native_host_    = nullptr;
    RECT           last_native_rc_{};
    bool           host_was_offscreen_  = false;
    RECT           last_host_win_rc_{};
    uint32_t       evt_show_id_         = 0;
    uint32_t       evt_bubble_id_       = 0;
    alignas(8) uint8_t evt_show_buf_[0x28]{};
    alignas(8) uint8_t evt_bubble_buf_[0x28]{};

    Void1Fn         fn_sp_dtor_       = nullptr;
    PWStrCtorFn     fn_pwstr_ctor_    = nullptr;
    Void1Fn         fn_pwstr_dtor_    = nullptr;
    EvtIdRegFn      fn_evtid_reg_     = nullptr;
    EvtIdGetFn      fn_evtid_get_     = nullptr;
    PWViewCreateFn  fn_view_create_   = nullptr;
    PWViewGetWinFn  fn_view_get_win_  = nullptr;
    PWViewLocRectFn fn_view_loc_rect_ = nullptr;
    PWViewConvWinFn fn_view_conv_win_ = nullptr;
    PWViewIsVisFn   fn_view_is_vis_   = nullptr;
    RegisterPalFn   fn_reg_palette_   = nullptr;
    RegBubbleFn     fn_reg_bubble_    = nullptr;
    SetPalVisFn     fn_set_pal_vis_   = nullptr;
    CmdDispatchFn   fn_cmd_dispatch_  = nullptr;
    MenuGetFn       fn_menu_get_      = nullptr;
    MenuFindEvtFn   fn_menu_find_evt_ = nullptr;
    ItemSubMenuFn   fn_item_submenu_  = nullptr;
    ItemCreateFn    fn_item_create_   = nullptr;
    MenuAddItemFn   fn_menu_add_item_ = nullptr;
    SetMenuMgrFn    fn_set_menumgr_   = nullptr;
    PWOffCreateFn     fn_off_create_    = nullptr;
    PWOffInitRgbaFn   fn_off_init_rgba_ = nullptr;
    Void1Fn           fn_off_mark_dirty_= nullptr;
    LockCtorFn        fn_lock_ctor_     = nullptr;
    Void1Fn           fn_lock_dtor_     = nullptr;
    TileAccLockFn     fn_lock_rect_     = nullptr;
    TileAccMoveFn     fn_lock_seek_     = nullptr;
    PWIconEntryCtorFn fn_icon_entry_ct_ = nullptr;
    PWIconCreateFn    fn_icon_create_   = nullptr;
    void**            base_view_vtable_ = nullptr;
};

} // namespace csp_turbo
