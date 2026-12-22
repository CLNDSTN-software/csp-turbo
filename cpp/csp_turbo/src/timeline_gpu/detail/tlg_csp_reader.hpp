#pragma once
// Engine 83 (GPU Timeline) — the ONLY file in timeline_gpu/ that knows CSP 5.2.1.0 RVAs, struct offsets or uses SEH.
// Every read is wrapped in __try / __except and validated by vtable before it is trusted; a fault or a mismatch
// yields an invalid LiveSample (the lease then stays Stock). UI thread only.
// INTERNAL: include only from cpp/csp_turbo/src/timeline_gpu/.

#include "tlg_scene.hpp"
#include "../../ui_turbo_engines.hpp"
#include "../../csp_symbol_table.hpp"
#include "../../canvas_mt_turbo.hpp"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace csp_turbo::tlg::csp {

// ---- vtables (grounding 2.2, Gate G-TL Q6) ----
inline constexpr uint64_t kVtblTrackListRva     = 0x4D73A60ULL;
inline constexpr uint64_t kVtblTrackTitleRva    = 0x4D76078ULL;
inline constexpr uint64_t kVtblTrackClipRva     = 0x4D764C8ULL;
inline constexpr uint64_t kVtblRulerRva         = 0x4D63430ULL;
inline constexpr uint64_t kVtblTimeLineViewRva  = 0x4D59410ULL;
inline constexpr uint64_t kVtblLayoutRva        = 0x4D598E0ULL;
inline constexpr uint64_t kVtblFuncCurveViewRva = 0x4B8B950ULL;

// ---- PWView ----
inline constexpr uint32_t kViewParentPtr  = 0x28u;
inline constexpr uint32_t kViewParentCtrl = 0x30u;
inline constexpr uint32_t kViewChildren   = 0x38u;
inline constexpr uint32_t kViewSuppressed = 0x4Cu;
inline constexpr uint32_t kViewVisible    = 0xCCu;
// ---- PWTrackListView ----
inline constexpr uint32_t kListTitle      = 0x240u;
inline constexpr uint32_t kListClip       = 0x250u;
inline constexpr uint32_t kListRuler      = 0x260u;
inline constexpr uint32_t kListCorner     = 0x270u;
inline constexpr uint32_t kListHScroll    = 0x280u;
inline constexpr uint32_t kListVScroll    = 0x290u;
inline constexpr uint32_t kListSx         = 0x2D8u;
inline constexpr uint32_t kListSy         = 0x2DCu;
inline constexpr uint32_t kListTitleW     = 0x2E0u;
inline constexpr uint32_t kListDragActive = 0x328u;
inline constexpr uint32_t kListDragKind   = 0x334u;
// ---- PWTrackClipView ----
inline constexpr uint32_t kClipReader     = 0x248u;
inline constexpr uint32_t kClipFw         = 0x268u;
inline constexpr uint32_t kClipSx         = 0x270u;
inline constexpr uint32_t kClipSy         = 0x274u;
inline constexpr uint32_t kClipDragMode   = 0x278u;
inline constexpr uint32_t kClipCache      = 0x3A8u;
// ---- PWTimeControllBarView ----
inline constexpr uint32_t kRulerReader    = 0x248u;
inline constexpr uint32_t kRulerFw        = 0x260u;
inline constexpr uint32_t kRulerSx        = 0x268u;
inline constexpr uint32_t kRulerRangeDrag = 0x2A0u;   // +0x2A0 / +0x2A8 / +0x2B0 / +0x2B8
inline constexpr uint32_t kRulerHeaderH   = 0x2C4u;
inline constexpr uint32_t kRulerCache     = 0x318u;
// ---- PWOffscreen ----
inline constexpr uint32_t kOffW = 0x60u, kOffH = 0x64u, kOffBpc = 0x9Cu, kOffTileW = 0xC0u, kOffTileH = 0xC4u;
// ---- PWApplicationColor indices the ruler / playhead read (Gate "PWApplicationColor indices") ----
inline constexpr uint32_t kThemeIdx[6] = { 0x06u, 0x07u, 0x0Au, 0x4Au, 0x4Bu, 0x4Cu };

struct Helpers {
    using LocRectFn  = int32_t*(__fastcall*)(void* v, int32_t* out_rc);
    using ConvWinFn  = int32_t*(__fastcall*)(void* v, int32_t* out_win, const int32_t* in_loc);
    using GetRootFn  = BoostSharedPtr*(__fastcall*)(void* v, BoostSharedPtr* out_sp);
    using SpDtorFn   = void(__fastcall*)(BoostSharedPtr* sp);
    using InvFn      = void(__fastcall*)(void* view);
    using IsVisFn    = int32_t(__fastcall*)(void* view);
    using RdDblFn    = double(__fastcall*)(void* reader);
    using RdIntFn    = int32_t(__fastcall*)(void* reader);
    using AccCtorFn  = void*(__fastcall*)(void*, void*);
    using AccDtorFn  = void(__fastcall*)(void*);
    using AccLockFn  = int32_t(__fastcall*)(void*, int32_t, const int32_t*);
    using AccSeekFn  = int32_t(__fastcall*)(void*, int32_t, int32_t);
    using TileAllocFn = int32_t(__fastcall*)(void* off, int32_t x, int32_t y);
    using DefAlphaFn  = int32_t(__fastcall*)(void* off);

    const uint8_t* base = nullptr;
    TileAllocFn tile_alloc = nullptr;
    DefAlphaFn  def_alpha  = nullptr;
    LocRectFn loc_rect = nullptr;
    ConvWinFn conv_win = nullptr;
    GetRootFn get_root = nullptr;
    SpDtorFn  sp_dtor  = nullptr;
    InvFn     invalidate = nullptr;
    IsVisFn   tree_visible = nullptr;
    RdDblFn   cur_frame = nullptr;
    RdIntFn   indicator_mode = nullptr;
    RdDblFn   start_frame = nullptr;
    RdDblFn   end_frame = nullptr;
    AccCtorFn acc_ctor = nullptr;
    AccDtorFn acc_dtor = nullptr;
    AccLockFn acc_lock = nullptr;
    AccSeekFn acc_seek = nullptr;
    uint64_t  app_color_rva = 0ULL;
    uint32_t  off_sash_win_px = 0x240u, off_sash_win_ctrl = 0x248u;

    bool ok() const noexcept {
        return base && loc_rect && conv_win && get_root && sp_dtor && invalidate && cur_frame && indicator_mode &&
               start_frame && end_frame && acc_ctor && acc_dtor && acc_lock && acc_seek && tile_alloc && def_alpha;
    }
    uint64_t vt(uint64_t rva) const noexcept { return reinterpret_cast<uint64_t>(base) + rva; }

    void bind(const uint8_t* exe_base) noexcept {
        base = exe_base;
        if (!exe_base) return;
        loc_rect       = g_sym_table.helper_fn<LocRectFn>("PWView::GetLocalRect");
        conv_win       = g_sym_table.helper_fn<ConvWinFn>("PWView::ConvertToWindow");
        get_root       = g_sym_table.helper_fn<GetRootFn>("PWView::GetRootView");
        sp_dtor        = g_sym_table.helper_fn<SpDtorFn>("SharedPtr::Dtor");
        const uint64_t inv_rva = g_sym_table.helper_rva("PWView::Invalidate");
        invalidate     = (inv_rva != 0ULL && inv_rva != 0x19EE0C0ULL) ? g_sym_table.helper_fn<InvFn>("PWView::Invalidate") : nullptr;
        tree_visible   = g_sym_table.helper_fn<IsVisFn>("PWView::IsTreeVisible");
        cur_frame      = g_sym_table.helper_fn<RdDblFn>("PWTimeLineModelReader::GetCurrentFrame");
        indicator_mode = g_sym_table.helper_fn<RdIntFn>("PWTimeLineModelReader::GetFrameIndicatorMode");
        start_frame    = g_sym_table.helper_fn<RdDblFn>("PWTimeLineModelReader::GetStartFrame");
        end_frame      = g_sym_table.helper_fn<RdDblFn>("PWTimeLineModelReader::GetEndFrame");
        acc_ctor       = g_sym_table.helper_fn<AccCtorFn>("TileAcc::Ctor");
        acc_dtor       = g_sym_table.helper_fn<AccDtorFn>("TileAcc::Dtor");
        acc_lock       = g_sym_table.helper_fn<AccLockFn>("TileAcc::LockRect");
        acc_seek       = g_sym_table.helper_fn<AccSeekFn>("TileAcc::Seek");
        tile_alloc     = g_sym_table.helper_fn<TileAllocFn>("PWOffscreen::IsTileAllocated");
        def_alpha      = g_sym_table.helper_fn<DefAlphaFn>("PWOffscreen::GetDefaultAlpha");
        app_color_rva  = g_sym_table.global_rva("PWApplicationColor");
        off_sash_win_px   = g_csp_structs.pwsash_win_px;
        off_sash_win_ctrl = g_csp_structs.pwsash_win_ctrl;
    }
};

template <typename T> inline T rd(const void* p, uint32_t off) noexcept {
    T v{};
    std::memcpy(&v, static_cast<const uint8_t*>(p) + off, sizeof(T));
    return v;
}
inline void* rd_ptr(const void* p, uint32_t off) noexcept { return rd<void*>(p, off); }
inline uint64_t vtbl_of(const void* p) noexcept { return p ? rd<uint64_t>(p, 0u) : 0ULL; }

inline bool view_shown_seh(const void* v) noexcept {
    __try {
        return v && rd<int32_t>(v, kViewVisible) != 0 && rd<int32_t>(v, kViewSuppressed) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline uintptr_t vtbl_of_seh(const void* p) noexcept {
    if (!p) return 0u;
    __try {
        return vtbl_of(p);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0u; }
}

inline bool view_tree_visible_seh(const Helpers& h, void* list, void* ruler, void* clip) noexcept {
    if (!h.ok() || !list || !ruler || !clip) return false;
    __try {
        if (vtbl_of(list) != h.vt(kVtblTrackListRva) ||
            vtbl_of(ruler) != h.vt(kVtblRulerRva) ||
            vtbl_of(clip) != h.vt(kVtblTrackClipRva)) {
            return false;
        }
        if (!view_shown_seh(list) || !view_shown_seh(ruler) || !view_shown_seh(clip)) return false;
        if (h.tree_visible && h.tree_visible(list) == 0) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline void* parent_seh(const void* v) noexcept {
    __try {
        void* p = rd_ptr(v, kViewParentPtr);
        const void* ctrl = rd_ptr(v, kViewParentCtrl);
        if (p && ctrl && rd<int32_t>(ctrl, 8u) > 0) return p;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return nullptr;
}

inline bool win_rect_seh(const Helpers& h, void* view, RECT& out) noexcept {
    out = RECT{};
    if (!view) return true;   // absent optional child (e.g. a scrollbar) -> empty rect
    __try {
        int32_t loc[4]{}, win[4]{};
        h.loc_rect(view, loc);
        h.conv_win(view, win, loc);
        out = RECT{ win[0], win[1], win[2], win[3] };
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline HWND host_hwnd_seh(const Helpers& h, void* view) noexcept {
    HWND out = nullptr;
    BoostSharedPtr root{};
    __try {
        h.get_root(view, &root);
        if (root.ptr) {
            const auto* pw_win  = static_cast<const uint8_t*>(rd_ptr(root.ptr, h.off_sash_win_px));
            const auto* pw_ctrl = static_cast<const uint8_t*>(rd_ptr(root.ptr, h.off_sash_win_ctrl));
            if (pw_win && pw_ctrl && rd<int32_t>(pw_ctrl, 8u) > 0 && rd<int32_t>(pw_win, 0x18u) != 0) {
                const void* os_win = rd_ptr(pw_win, 0x20u);
                if (os_win) out = rd<HWND>(os_win, 0xD0u);
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { out = nullptr; }
    if (root.ptr || root.ctrl) {
        __try { h.sp_dtor(&root); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return out;
}

inline bool theme_colors_seh(const Helpers& h, uint32_t out_rgb[6]) noexcept {
    if (!h.base || !h.app_color_rva) return false;
    __try {
        const auto* app = static_cast<const uint8_t*>(rd_ptr(h.base, static_cast<uint32_t>(h.app_color_rva)));
        if (!app) return false;
        const auto* beg = static_cast<const uint32_t*>(rd_ptr(app, 0x08u));
        const auto* end = static_cast<const uint32_t*>(rd_ptr(app, 0x10u));
        if (!beg || !end || end <= beg) return false;
        const size_t n = static_cast<size_t>(end - beg) / 3u;
        for (int i = 0; i < 6; ++i) {
            const uint32_t idx = kThemeIdx[i];
            if (idx >= n) return false;
            const uint32_t r = beg[idx * 3u + 0u] >> 24, g = beg[idx * 3u + 1u] >> 24, b = beg[idx * 3u + 2u] >> 24;
            out_rgb[i] = (r << 16) | (g << 8) | b;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

inline bool graph_editor_visible_seh(const Helpers& h, void* list) noexcept {
    void* tlv = parent_seh(list);
    if (!tlv || vtbl_of(tlv) != h.vt(kVtblTimeLineViewRva)) return false;
    void* lay = parent_seh(tlv);
    if (!lay || vtbl_of(lay) != h.vt(kVtblLayoutRva)) return false;
    __try {
        const auto* head = static_cast<const uint8_t*>(rd_ptr(lay, kViewChildren));
        if (!head) return false;
        const uint8_t* cur = static_cast<const uint8_t*>(rd_ptr(head, 0u));
        for (int guard = 0; cur && cur != head && guard < 64; ++guard) {
            void* child = rd_ptr(cur, 0x10u);
            if (child && vtbl_of(child) == h.vt(kVtblFuncCurveViewRva) && view_shown_seh(child)) return true;
            cur = static_cast<const uint8_t*>(rd_ptr(cur, 0u));
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return false;
}

// Samples the whole Timeline view tree starting from the ruler or clip view. Validates every vtable.
inline LiveSample sample(const Helpers& h, void* any_view) noexcept {
    LiveSample s{};
    if (!h.ok() || !any_view) return s;
    void* list = parent_seh(any_view);
    if (!list || vtbl_of_seh(list) != h.vt(kVtblTrackListRva)) return s;
    __try {
        s.list    = list;
        s.title   = rd_ptr(list, kListTitle);
        s.clip    = rd_ptr(list, kListClip);
        s.ruler   = rd_ptr(list, kListRuler);
        if (vtbl_of(s.clip) != h.vt(kVtblTrackClipRva) || vtbl_of(s.ruler) != h.vt(kVtblRulerRva) ||
            (s.title && vtbl_of(s.title) != h.vt(kVtblTrackTitleRva))) {
            return LiveSample{};
        }
        s.list_sx     = rd<int32_t>(list, kListSx);
        s.list_sy     = rd<int32_t>(list, kListSy);
        s.title_w     = rd<int32_t>(list, kListTitleW);
        s.drag_active = rd<int32_t>(list, kListDragActive);
        s.drag_kind   = rd<int32_t>(list, kListDragKind);
        // Body key
        const void* clip = s.clip;
        s.body.fw        = rd<double>(clip, kClipFw);
        s.body.sx        = rd<int32_t>(clip, kClipSx);
        s.body.sy        = rd<int32_t>(clip, kClipSy);
        s.body.drag_mode = rd<int32_t>(clip, kClipDragMode);
        s.body.reader    = rd_ptr(clip, kClipReader);
        const int32_t* cr = reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(clip) + 0xB0u);
        s.body.lw = cr[2] - cr[0];
        s.body.lh = cr[3] - cr[1];
        s.body.cache     = rd_ptr(clip, kClipCache);
        if (s.body.cache) { s.body.cw = rd<int32_t>(s.body.cache, kOffW); s.body.ch = rd<int32_t>(s.body.cache, kOffH); }
        // Ruler key
        const void* ruler = s.ruler;
        s.ruler_key.fw      = rd<double>(ruler, kRulerFw);
        s.ruler_key.sx      = rd<int32_t>(ruler, kRulerSx);
        s.ruler_key.ruler_h = rd<int32_t>(ruler, kRulerHeaderH);
        for (uint32_t i = 0; i < 4u; ++i) s.ruler_key.range_drag[i] = rd<int32_t>(ruler, kRulerRangeDrag + i * 8u);
        const int32_t* lr = reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(ruler) + 0xB0u);
        s.ruler_key.lw = lr[2] - lr[0];
        s.ruler_key.lh = lr[3] - lr[1];
        s.ruler_cache = rd_ptr(ruler, kRulerCache);
        if (s.ruler_cache) { s.ruler_cw = rd<int32_t>(s.ruler_cache, kOffW); s.ruler_ch = rd<int32_t>(s.ruler_cache, kOffH); }
        void* reader = rd_ptr(ruler, kRulerReader);
        if (!reader) return LiveSample{};
        s.ruler_key.reader      = reader;
        s.cursor.frame          = h.cur_frame(reader);
        s.cursor.indicator_mode = h.indicator_mode(reader);
        s.ruler_key.start       = h.start_frame(reader);
        s.ruler_key.end         = h.end_frame(reader);
        if (!std::isfinite(s.cursor.frame) || !std::isfinite(s.ruler_key.fw)) return LiveSample{};
        // Visibility
        if (!view_shown_seh(list) || !view_shown_seh(s.ruler) || !view_shown_seh(s.clip)) s.gates |= kGateHidden;
        if (h.tree_visible && h.tree_visible(list) == 0) s.gates |= kGateHidden;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return LiveSample{};
    }
    // Rects of the list and its children (absent scrollbars / corner give empty rects).
    void* corner = nullptr; void* hs = nullptr; void* vs = nullptr;
    __try {
        corner = rd_ptr(list, kListCorner);
        hs     = rd_ptr(list, kListHScroll);
        vs     = rd_ptr(list, kListVScroll);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return LiveSample{}; }
    if (!win_rect_seh(h, list, s.rects.list) || !win_rect_seh(h, s.ruler, s.rects.ruler) ||
        !win_rect_seh(h, s.clip, s.rects.clip) || !win_rect_seh(h, s.title, s.rects.title) ||
        !win_rect_seh(h, view_shown_seh(corner) ? corner : nullptr, s.rects.corner) ||
        !win_rect_seh(h, view_shown_seh(hs) ? hs : nullptr, s.rects.hscroll) ||
        !win_rect_seh(h, view_shown_seh(vs) ? vs : nullptr, s.rects.vscroll)) {
        return LiveSample{};
    }
    if (void* tlv = parent_seh(list)) {
        if (vtbl_of(tlv) == h.vt(kVtblTimeLineViewRva)) win_rect_seh(h, tlv, s.rects.parent);
    }
    s.hwnd = host_hwnd_seh(h, list);
    if (!s.hwnd || !IsWindow(s.hwnd)) return LiveSample{};
    GetClientRect(s.hwnd, &s.client);
    const UINT dpi = GetDpiForWindow(s.hwnd);
    s.dpi = DpiScale::from_dpi(dpi ? dpi : 96u);
    uint32_t theme[6]{};
    if (theme_colors_seh(h, theme)) {
        s.ruler_key.theme_sig = theme_signature(theme, 6u);
        s.body.theme_sig = s.ruler_key.theme_sig;
        s.cursor.band_rgb = theme[4];
        s.cursor.line_rgb = theme[5];
    } else {
        return LiveSample{};
    }
    if (graph_editor_visible_seh(h, list)) s.gates |= kGateGraphEditor;
    apply_drag_state(s);
    s.valid = true;
    return s;
}

inline uint32_t theme_clear_rgb(const Helpers& h) noexcept {
    uint32_t theme[6]{};
    return theme_colors_seh(h, theme) ? theme[0] : 0x404040u;
}

// Host-window Stock gates sampled with Win32 only (caret / focus, size-move, iconic, layered, floating).
inline uint32_t window_gates(HWND hwnd, HWND main_hwnd) noexcept {
    uint32_t g = 0u;
    if (!hwnd || !IsWindow(hwnd)) return kGateGeometry;
    if (IsIconic(hwnd)) g |= kGateIconic;
    if (!IsWindowVisible(hwnd)) g |= kGateHidden;
    if ((GetWindowLongW(hwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0) g |= kGateLayered;
    if (main_hwnd && hwnd != main_hwnd) g |= kGateFloating;
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(GetCurrentThreadId(), &gti)) {
        if ((gti.flags & GUI_INMOVESIZE) != 0u) g |= kGateSizeMove;
        if (gti.hwndCaret != nullptr || (gti.flags & GUI_CARETBLINKING) != 0u) g |= kGateTextFocus;
    }
    return g;
}

// P1-18: harvest a PWOffscreen (colour plane BGRX + separate straight 8-bit alpha plane) into straight BGRA.
// Only when the offscreen is 8-bit, unlocked and its tiles are readable; unallocated tiles are transparent.
inline bool harvest_seh(const Helpers& h, const void* off, int32_t& out_w, int32_t& out_h,
                        std::vector<uint8_t>& out) noexcept {
    out_w = out_h = 0;
    if (!h.ok() || !off) return false;
    int32_t w = 0, hh = 0, tw = 0, th = 0, bpc = 0, def_a = -1;
    __try {
        w = rd<int32_t>(off, kOffW); hh = rd<int32_t>(off, kOffH);
        tw = rd<int32_t>(off, kOffTileW); th = rd<int32_t>(off, kOffTileH);
        bpc = rd<int32_t>(off, kOffBpc);
        if (!CanvasMtTurboEngine::offscreen_has_no_locks(off)) return false;
        def_a = h.def_alpha(const_cast<void*>(off));
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (bpc != 1 || w <= 0 || hh <= 0 || w > 8192 || hh > 4096 || tw < 16 || th < 16) return false;
    const bool unalloc_transparent = (def_a & 0xFF) == 0;   // unallocated tiles read as (0,0,0,0) only then
    out.resize(static_cast<size_t>(w) * static_cast<size_t>(hh) * 4u);
    alignas(16) uint8_t acc[0x180]{};
    bool ok = true;
    bool constructed = false;
    __try {
        h.acc_ctor(acc, const_cast<void*>(off));
        constructed = true;
        const int32_t lock_rc[4] = { 0, 0, w, hh };
        if (h.acc_lock(acc, 0, lock_rc) == 0) {
            ok = false;
        } else {
            const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
            for (int32_t ty = 0; ty * th < hh && ok; ++ty) {
                const int32_t y0 = ty * th, y1 = (std::min)(y0 + th, hh);
                for (int32_t tx = 0; tx * tw < w; ++tx) {
                    const int32_t x0 = tx * tw, x1 = (std::min)(x0 + tw, w);
                    const int32_t rw = x1 - x0;
                    if (h.tile_alloc(const_cast<void*>(off), x0, y0) == 0) {
                        if (!unalloc_transparent) { ok = false; break; }
                        for (int32_t y = y0; y < y1; ++y) {
                            std::memset(out.data() + (static_cast<size_t>(y) * w + x0) * 4u, 0, static_cast<size_t>(rw) * 4u);
                        }
                        continue;
                    }
                    if (h.acc_seek(acc, x0, y0) == 0) { ok = false; break; }
                    const uint8_t* rgb = cur->cur_rgb_ptr;
                    const uint8_t* alp = cur->cur_alpha_ptr;
                    if (!rgb) { ok = false; break; }
                    if (rgb && (cur->rgb_bpp != 4 || cur->rgb_stride < rw * 4)) { ok = false; break; }
                    if (rgb && (!alp || cur->alpha_bpp != 1 || cur->alpha_stride < rw)) { ok = false; break; }
                    for (int32_t y = y0; y < y1; ++y) {
                        uint8_t* dst = out.data() + (static_cast<size_t>(y) * w + x0) * 4u;
                        if (!rgb) { std::memset(dst, 0, static_cast<size_t>(rw) * 4u); continue; }
                        const uint8_t* srow = rgb + static_cast<ptrdiff_t>(y - y0) * cur->rgb_stride;
                        const uint8_t* arow = alp + static_cast<ptrdiff_t>(y - y0) * cur->alpha_stride;
                        for (int32_t x = 0; x < rw; ++x) {
                            dst[x * 4 + 0] = srow[x * 4 + 0];
                            dst[x * 4 + 1] = srow[x * 4 + 1];
                            dst[x * 4 + 2] = srow[x * 4 + 2];
                            dst[x * 4 + 3] = arow[x];
                        }
                    }
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (constructed) {
        __try { h.acc_dtor(acc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    if (!ok) return false;
    out_w = w; out_h = hh;
    return true;
}

// ParityProbe CPU side: read up to 16 rows [x0, x1) of the (opaque) window backing offscreen as BGRA.
inline bool read_backing_rows_seh(const Helpers& h, const void* off, int32_t x0, int32_t x1, const int32_t* rows,
                                  uint32_t n, std::vector<uint8_t>& out) noexcept {
    if (!h.ok() || !off || !rows || n == 0u || x1 <= x0) return false;
    int32_t w = 0, hh = 0, tw = 0, th = 0, bpc = 0;
    __try {
        w = rd<int32_t>(off, kOffW); hh = rd<int32_t>(off, kOffH);
        tw = rd<int32_t>(off, kOffTileW); th = rd<int32_t>(off, kOffTileH); bpc = rd<int32_t>(off, kOffBpc);
        if (!CanvasMtTurboEngine::offscreen_has_no_locks(off)) return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (bpc != 1 || tw < 16 || th < 16 || x0 < 0 || x1 > w) return false;
    const int32_t rw = x1 - x0;
    out.assign(static_cast<size_t>(rw) * n * 4u, 0u);
    alignas(16) uint8_t acc[0x180]{};
    bool ok = true, constructed = false;
    __try {
        h.acc_ctor(acc, const_cast<void*>(off));
        constructed = true;
        const auto* cur = reinterpret_cast<const PWTileCursorView*>(acc + 0x38);
        for (uint32_t i = 0; i < n && ok; ++i) {
            const int32_t y = rows[i];
            if (y < 0 || y >= hh) { ok = false; break; }
            const int32_t lock_rc[4] = { x0, y, x1, y + 1 };
            if (h.acc_lock(acc, 0, lock_rc) == 0) { ok = false; break; }
            for (int32_t x = x0; x < x1;) {
                const int32_t tile_end = (std::min)(((x / tw) + 1) * tw, x1);
                if (h.acc_seek(acc, x, y) == 0 || !cur->tile_base || !cur->cur_rgb_ptr || cur->rgb_bpp != 4) { ok = false; break; }
                std::memcpy(out.data() + (static_cast<size_t>(i) * rw + (x - x0)) * 4u, cur->cur_rgb_ptr,
                            static_cast<size_t>(tile_end - x) * 4u);
                x = tile_end;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (constructed) {
        __try { h.acc_dtor(acc); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------
// PR 3: overscan harvest. CSP's own Draw renders an inflated offscreen when the view rect [view+0xB0] and the scroll
// fields are spoofed for the duration of ONE call (the Engine 80 technique, TimelineOverscanScrollCache): rc[2] / rc[3]
// grow to the overscan extent and sx / sy move back by the leading padding. The slot is emptied first so the Draw
// builds a fresh offscreen instead of blitting an existing viewport cache, and every spoofed field is restored in
// __finally even if the Draw faults.
// ---------------------------------------------------------------------------------------------
inline constexpr uint32_t kViewRect = 0xB0u;

struct SlotSpec {
    uint32_t off_sx   = 0u;
    uint32_t off_sy   = 0u;     // 0 = the view has no vertical scroll (ruler)
    uint32_t off_slot = 0u;
};
inline SlotSpec slot_spec(View v) noexcept {
    return (v == View::Ruler) ? SlotSpec{ kRulerSx, 0u, kRulerCache } : SlotSpec{ kClipSx, kClipSy, kClipCache };
}

// Empties [view + off_slot] (releasing CSP's reference through SharedPtr::Dtor). true when a reference was dropped.
inline bool clear_slot_seh(const Helpers& h, void* view, uint32_t off_slot) noexcept {
    if (!view || !off_slot || !h.sp_dtor) return false;
    BoostSharedPtr old{};
    __try {
        auto* slot = reinterpret_cast<BoostSharedPtr*>(static_cast<uint8_t*>(view) + off_slot);
        old = *slot;
        slot->ptr = nullptr;
        slot->ctrl = nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    if (!old.ptr && !old.ctrl) return false;
    if (old.ctrl) {
        __try { h.sp_dtor(&old); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return true;
}

// The spoof itself (no C++ objects with destructors in this frame: __try / __finally only).
template <typename DrawFn>
inline void run_spoofed_draw_seh(DrawFn orig, void* view, void* gc, int32_t* rc, int32_t* p_sx, int32_t* p_sy,
                                 int32_t new_rc2, int32_t new_rc3, int32_t new_sx, int32_t new_sy) noexcept {
    const int32_t old_rc2 = rc[2];
    const int32_t old_rc3 = rc[3];
    const int32_t old_sx  = *p_sx;
    const int32_t old_sy  = p_sy ? *p_sy : 0;
    rc[2] = new_rc2;
    rc[3] = new_rc3;
    *p_sx = new_sx;
    if (p_sy) *p_sy = new_sy;
    __try {
        orig(view, gc);
    } __finally {
        rc[2] = old_rc2;
        rc[3] = old_rc3;
        *p_sx = old_sx;
        if (p_sy) *p_sy = old_sy;
    }
}

// Runs CSP's Draw over an inflated logical window: ov_lw x ov_lh starting pad_l / pad_t before (sx, sy).
// Returns false (nothing ran) when the live fields disagree with the plan (the caller then runs a plain Draw).
// expect_list_sx: the PWTrackListView scroll the plan was made with; the leading pad may reach back to CSP's own
// minimum sx (sx - list_sx, negative in the left margin) but never below it (max_pad_left).
template <typename DrawFn>
inline bool run_overscan_draw(const Helpers& h, View v, void* view, void* gc, DrawFn orig, int32_t pad_l, int32_t pad_t,
                              int32_t ov_lw, int32_t ov_lh, int32_t expect_sx, int32_t expect_sy,
                              int32_t expect_list_sx = kOvNoListSx) noexcept {
    if (!view || !orig || ov_lw <= 0 || ov_lh <= 0 || pad_l < 0 || pad_t < 0) return false;
    const SlotSpec sp = slot_spec(v);
    auto* vb = static_cast<uint8_t*>(view);
    int32_t* rc = reinterpret_cast<int32_t*>(vb + kViewRect);
    int32_t* p_sx = reinterpret_cast<int32_t*>(vb + sp.off_sx);
    int32_t* p_sy = sp.off_sy ? reinterpret_cast<int32_t*>(vb + sp.off_sy) : nullptr;
    bool ok = false;
    __try {
        ok = *p_sx == expect_sx && (!p_sy || *p_sy == expect_sy) && rc[2] > rc[0] && rc[3] > rc[1] &&
             pad_l <= max_pad_left(*p_sx, expect_list_sx) && (!p_sy || pad_t <= (std::max)(0, *p_sy));
    } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
    if (!ok) return false;
    clear_slot_seh(h, view, sp.off_slot);
    run_spoofed_draw_seh(orig, view, gc, rc, p_sx, p_sy, rc[0] + ov_lw, rc[1] + ov_lh, expect_sx - pad_l,
                         p_sy ? (expect_sy - pad_t) : 0);
    return true;
}

// P0-4 (a): CSP's own view invalidation (PWView::Invalidate 0x19F5F40) so the next paint re-runs the Draws.
inline bool invalidate_view_seh(const Helpers& h, void* view) noexcept {
    if (!h.invalidate || !view) return false;
    __try { h.invalidate(view); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

} // namespace csp_turbo::tlg::csp
