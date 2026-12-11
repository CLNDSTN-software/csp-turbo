#pragma once

// ============================================================================
// CSP-Turbo v3.7.7 — Engine 67 (Experimental): Timeline Cel Label Cache
//
// Live 100Hz profiling during Timeline panning with many displayed cel frames
// (csp_hotspot_live.log: 89.2% UI busy!) proved CLIPStudioPaint.exe @ 0x143021710
// (`DrawTimelineCelLabel`) consumes >50% of total UI time:
//   - On EVERY visible cel label, on EVERY pan pixel, stock 0x143021710 allocates
//     2-3 temporary PWOffscreens, zeroes 320-960 KB of tiles (292 samples in
//     Engine 49!), fills white, draws black text, optionally scales 75% narrow
//     labels, runs CopyRectSimple (66 samples), blits via 0x143020D30, and frees
//     all temporary offscreens (77 samples in RtlAllocateHeap/RtlFreeHeap)!
//
// Exact ABI verified at 0x143021710..0x143021C83 (CSP 5.2.1.0):
//   int32_t __fastcall DrawTimelineCelLabel(
//       BoostSharedPtr* dst_off_sp,  // rcx — callee RELEASES dst_off_sp->ctrl on exit!
//       int32_t         x0,          // edx
//       int32_t         y0,          // r8d
//       int32_t         x1,          // r9d  (box_w = x1 - x0)
//       int32_t         y1,          // arg5 (box_h = y1 - y0)
//       const void*     text_pwstr,  // arg6 (PWString*: +0x08 heap_ptr / +0x20 inline, +0x18 len)
//       void*           font,        // arg7 (PWFont*: stack-local DPI-scaled copy!)
//       uint32_t        align_flags, // arg8
//       uint32_t        text_flags,  // arg9
//       const void*     color1,      // arg10 (applied ONLY at blit time in 0x143020D30!)
//       const void*     color2       // arg11 (applied ONLY at blit time in 0x143020D30!)
//   );
//
// Key insight:
//   The rendered mask PWOffscreen (`[rbp-78h]`, format=1 = 1-byte/px = 64 KB tile)
//   is 100% INDEPENDENT of `(x0, y0)`, `color1`, and `color2`!
//   Keyed by `(text_utf16, font_props_hash, box_h, align_flags, text_flags, squish_w)`:
//   - Wide cels (`box_w > text_w`) share ONE unsquished mask regardless of cel span!
//   - Narrow cels (`box_w <= text_w`) share ONE mask per `squish_w = max(box_w, (text_w*3)/4)`!
//   - On cache HIT: ZERO PWOffscreen allocs, ZERO 320KB tile zeroes, ZERO DrawText,
//     ZERO CopyRectSimple — passes cached PWOffscreen directly to stock 0x143020D30
//     (`BlitCelTextOffscreenToTarget`), preserving 100% bit-exact edge fade, colors,
//     alignment, clipping, and return value!
// ============================================================================

#include "csp_symbol_table.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

struct CelBoostSharedPtr {
    void* ptr;
    void* ctrl;
};

using DrawTimelineCelLabelFn = int32_t(__fastcall*)(
    CelBoostSharedPtr* dst_off_sp,
    int32_t            x0,
    int32_t            y0,
    int32_t            x1,
    int32_t            y1,
    const void*        text_pwstr,
    void*              font,
    uint32_t           align_flags,
    uint32_t           text_flags,
    const void*        color1,
    const void*        color2
);

// Standalone key & LRU cache logic (100% unit-testable offline without CSP!)
struct CelMeasureKey {
    std::wstring text;
    uint64_t     font_sig    = 0;
    int32_t      box_h       = 0;
    uint32_t     align_flags = 0;
    uint32_t     text_flags  = 0;

    bool operator==(const CelMeasureKey& o) const noexcept {
        return font_sig == o.font_sig &&
               box_h == o.box_h &&
               align_flags == o.align_flags &&
               text_flags == o.text_flags &&
               text == o.text;
    }
};

struct CelMeasureKeyHash {
    size_t operator()(const CelMeasureKey& k) const noexcept {
        uint64_t h = 14695981039346656037ULL;
        auto mix = [&](uint64_t v) noexcept {
            h ^= v;
            h *= 1099511628211ULL;
        };
        mix(k.font_sig);
        mix(static_cast<uint64_t>(static_cast<uint32_t>(k.box_h)) |
            (static_cast<uint64_t>(k.align_flags) << 32));
        mix(static_cast<uint64_t>(k.text_flags));
        for (wchar_t ch : k.text) {
            mix(static_cast<uint64_t>(static_cast<uint16_t>(ch)));
        }
        return static_cast<size_t>(h ^ (h >> 33));
    }
};

struct CelRenderKey {
    CelMeasureKey base;
    int32_t       squish_w = 0; // 0 = unsquished (box_w > text_w); >0 = max(box_w, (text_w*3)/4)

    bool operator==(const CelRenderKey& o) const noexcept {
        return squish_w == o.squish_w && base == o.base;
    }
};

struct CelRenderKeyHash {
    size_t operator()(const CelRenderKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(CelMeasureKeyHash{}(k.base));
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.squish_w)) * 0x9E3779B97F4A7C15ULL;
        return static_cast<size_t>(h ^ (h >> 31));
    }
};

// Pure helper computing exact squish width & blit parameters matching 0x1430218EA..0x143021BC7
struct CelBlitParams {
    int32_t  eff_x1;
    uint32_t eff_align;
    int32_t  ret_val;
};

inline int32_t cel_compute_squish_width(int32_t box_w, int32_t text_w) noexcept {
    if (box_w > text_w) return 0; // unsquished path
    const int32_t min_w = (text_w * 3) / 4; // exact match to 0x143021904 (lea eax,[rax+rax*2]; cdq; sar 2)
    return (box_w >= min_w) ? box_w : min_w;
}

inline CelBlitParams cel_compute_blit_params(
    int32_t  x0,
    int32_t  x1,
    int32_t  text_w,
    int32_t  off_w,
    uint8_t  did_squish,
    uint32_t align_flags
) noexcept {
    const int32_t box_w = x1 - x0;
    CelBlitParams p{ x1, align_flags, 1 };
    if (text_w > box_w) {
        if (off_w > box_w || did_squish != 0) {
            p.eff_align = align_flags & ~3u;
            p.ret_val   = (off_w <= box_w) ? 1 : 0;
        } else {
            p.eff_x1  = x0 + text_w;
            p.ret_val = 1;
        }
    }
    return p;
}

// Generic testable LRU template used by both live Engine 67 and unit tests!
template <typename HandleT, typename ReleaseFn>
class CelLabelLruCore {
public:
    struct Entry {
        CelRenderKey key;
        HandleT      handle{};
        int32_t      text_w     = 0;
        int32_t      off_w      = 0;
        uint8_t      did_squish = 0;
    };

    explicit CelLabelLruCore(size_t max_entries = 512u, ReleaseFn rel = ReleaseFn{})
        : max_entries_(max_entries), release_(rel) {}

    ~CelLabelLruCore() { clear(); }

    bool lookup_text_w(const CelMeasureKey& mk, int32_t& out_text_w) const noexcept {
        auto it = measure_map_.find(mk);
        if (it == measure_map_.end()) return false;
        out_text_w = it->second;
        return true;
    }

    void store_text_w(const CelMeasureKey& mk, int32_t text_w) {
        if (measure_map_.size() >= max_entries_ * 4u) {
            measure_map_.clear();
        }
        measure_map_[mk] = text_w;
    }

    bool find_and_touch(const CelRenderKey& rk, Entry& out_copy) noexcept {
        auto it = map_.find(rk);
        if (it == map_.end()) return false;
        lru_.splice(lru_.begin(), lru_, it->second);
        out_copy = *it->second;
        return true;
    }

    void insert(const Entry& e) {
        auto it = map_.find(e.key);
        if (it != map_.end()) {
            release_(it->second->handle);
            *it->second = e;
            lru_.splice(lru_.begin(), lru_, it->second);
            return;
        }
        while (lru_.size() >= max_entries_ && !lru_.empty()) {
            Entry& tail = lru_.back();
            map_.erase(tail.key);
            release_(tail.handle);
            lru_.pop_back();
            ++evictions_;
        }
        lru_.push_front(e);
        map_[e.key] = lru_.begin();
    }

    void clear() noexcept {
        for (auto& e : lru_) {
            release_(e.handle);
        }
        lru_.clear();
        map_.clear();
        measure_map_.clear();
    }

    size_t   size() const noexcept      { return lru_.size(); }
    uint64_t evictions() const noexcept { return evictions_; }

private:
    using ListT = std::list<Entry>;
    size_t                                                      max_entries_ = 512u;
    ReleaseFn                                                   release_{};
    ListT                                                       lru_;
    std::unordered_map<CelRenderKey, typename ListT::iterator, CelRenderKeyHash> map_;
    std::unordered_map<CelMeasureKey, int32_t, CelMeasureKeyHash>                measure_map_;
    uint64_t                                                    evictions_ = 0;
};

class TimelineCelLabelCacheEngine {
public:
    static constexpr size_t  kMaxEntries  = 512u; // <= 32 MB max (64 KB format-1 tile per entry)
    static constexpr int32_t kMaxTextLen  = 128;
    static constexpr int32_t kMaxTextW    = 512;
    static constexpr int32_t kMaxBoxH     = 128;

    TimelineCelLabelCacheEngine() : lru_(kMaxEntries, &release_sp_static) {}
    ~TimelineCelLabelCacheEngine() { clear(); }

    void init(uint8_t* exe_base) noexcept {
        exe_base_ = exe_base;
        if (!exe_base) return;
        // All verified in CSP 5.2.1.0 (0x143021710..0x143021C83)
        fn_measure_text_  = reinterpret_cast<MeasureTextFn>(exe_base + 0x1A47AF0);
        fn_draw_text_     = reinterpret_cast<DrawTextFn>(exe_base + 0x1A47940);
        fn_make_alpha_    = reinterpret_cast<MakeAlphaFn>(exe_base + 0x21980E0);
        fn_make_rgb_      = reinterpret_cast<MakeRgbFn>(exe_base + 0x2198580);
        fn_off_alloc_sp_  = reinterpret_cast<OffAllocSpFn>(exe_base + 0x3450DE0);
        fn_off_init_like_ = reinterpret_cast<OffInitLikeFn>(exe_base + 0x3451220);
        fn_off_init_fmt_  = reinterpret_cast<OffInitFmtFn>(exe_base + 0x344FA70);
        fn_off_get_rect_  = reinterpret_cast<OffGetRectFn>(exe_base + 0x3453970);
        fn_off_fill_rect_ = reinterpret_cast<OffFillRectFn>(exe_base + 0x3466C10);
        fn_off_scale_     = reinterpret_cast<OffScaleFn>(exe_base + 0x346E0A0);
        fn_off_copy_      = reinterpret_cast<OffCopyFn>(exe_base + 0x34614C0);
        fn_blit_cel_text_ = reinterpret_cast<BlitCelTextFn>(exe_base + 0x3020D30);
    }

    void clear() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        lru_.clear();
    }

    int32_t draw_cached(
        DrawTimelineCelLabelFn orig,
        CelBoostSharedPtr*     dst_off_sp,
        int32_t                x0,
        int32_t                y0,
        int32_t                x1,
        int32_t                y1,
        const void*            text_pwstr,
        void*                  font,
        uint32_t               align_flags,
        uint32_t               text_flags,
        const void*            color1,
        const void*            color2,
        bool                   enabled,
        bool                   is_ui_thread
    ) noexcept {
        if (!enabled || !is_ui_thread || !fn_blit_cel_text_ ||
            !dst_off_sp || !dst_off_sp->ptr || !text_pwstr || !font) {
            return orig(dst_off_sp, x0, y0, x1, y1, text_pwstr, font, align_flags, text_flags, color1, color2);
        }

        const int32_t box_w = x1 - x0;
        const int32_t box_h = y1 - y0;
        if (box_w <= 0 || box_h <= 0 || box_h > kMaxBoxH) {
            return orig(dst_off_sp, x0, y0, x1, y1, text_pwstr, font, align_flags, text_flags, color1, color2);
        }

        // Extract text & font signature safely under SEH
        wchar_t  txt_buf[kMaxTextLen + 1]{};
        int32_t  txt_len  = 0;
        uint64_t font_sig = 0;
        if (!extract_key_seh(text_pwstr, font, txt_buf, txt_len, font_sig) || txt_len <= 0) {
            stat_bypasses_.fetch_add(1, std::memory_order_relaxed);
            return orig(dst_off_sp, x0, y0, x1, y1, text_pwstr, font, align_flags, text_flags, color1, color2);
        }

        CelMeasureKey mk;
        mk.text.assign(txt_buf, static_cast<size_t>(txt_len));
        mk.font_sig    = font_sig;
        mk.box_h       = box_h;
        mk.align_flags = align_flags;
        mk.text_flags  = text_flags;

        // Fast path: check cached MeasureText width + rendered mask PWOffscreen under lock
        int32_t cached_text_w = 0;
        bool    have_text_w   = false;
        CelBoostSharedPtr hit_sp{ nullptr, nullptr };
        int32_t hit_text_w = 0, hit_off_w = 0;
        uint8_t hit_squish = 0;
        bool    hit        = false;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            have_text_w = lru_.lookup_text_w(mk, cached_text_w);
            if (have_text_w && cached_text_w > 0 && cached_text_w <= kMaxTextW) {
                CelRenderKey rk{ mk, cel_compute_squish_width(box_w, cached_text_w) };
                typename LruT::Entry ent{};
                if (lru_.find_and_touch(rk, ent) && ent.handle.ptr) {
                    hit_sp     = ent.handle;
                    addref_sp(hit_sp); // hold ref across blit outside lock
                    hit_text_w = ent.text_w;
                    hit_off_w  = ent.off_w;
                    hit_squish = ent.did_squish;
                    hit        = true;
                }
            }
        }

        if (hit) {
            const CelBlitParams bp = cel_compute_blit_params(x0, x1, hit_text_w, hit_off_w, hit_squish, align_flags);
            fn_blit_cel_text_(dst_off_sp, x0, y0, bp.eff_x1, y1, hit_sp.ptr, bp.eff_align, 1, color1, color2);
            release_sp_static(hit_sp);
            stat_hits_.fetch_add(1, std::memory_order_relaxed);
            return bp.ret_val;
        }

        // Cache miss: measure once (if needed) and render mask PWOffscreen via CSP's exact helpers!
        int32_t text_w = cached_text_w;
        if (!have_text_w) {
            if (!measure_text_seh(font, text_pwstr, text_flags, text_w)) {
                stat_bypasses_.fetch_add(1, std::memory_order_relaxed);
                return orig(dst_off_sp, x0, y0, x1, y1, text_pwstr, font, align_flags, text_flags, color1, color2);
            }
        }
        if (text_w <= 0 || text_w > kMaxTextW) {
            stat_bypasses_.fetch_add(1, std::memory_order_relaxed);
            return orig(dst_off_sp, x0, y0, x1, y1, text_pwstr, font, align_flags, text_flags, color1, color2);
        }

        const int32_t squish_w = cel_compute_squish_width(box_w, text_w);
        CelBoostSharedPtr rendered_sp{ nullptr, nullptr };
        int32_t rendered_off_w = 0;
        uint8_t did_squish     = 0;

        if (!render_mask_seh(dst_off_sp->ptr, text_pwstr, font, text_w, box_w, box_h,
                             align_flags, text_flags, rendered_sp, rendered_off_w, did_squish) ||
            !rendered_sp.ptr) {
            release_sp_static(rendered_sp);
            stat_bypasses_.fetch_add(1, std::memory_order_relaxed);
            return orig(dst_off_sp, x0, y0, x1, y1, text_pwstr, font, align_flags, text_flags, color1, color2);
        }

        // Store in LRU cache (keep an extra ref for this blit call)
        CelBoostSharedPtr blit_sp = rendered_sp;
        addref_sp(blit_sp);
        {
            std::lock_guard<std::mutex> lk(mtx_);
            lru_.store_text_w(mk, text_w);
            typename LruT::Entry ent{};
            ent.key        = CelRenderKey{ std::move(mk), squish_w };
            ent.handle     = rendered_sp; // transfers ownership to LRU
            ent.text_w     = text_w;
            ent.off_w      = rendered_off_w;
            ent.did_squish = did_squish;
            lru_.insert(ent);
        }

        stat_misses_.fetch_add(1, std::memory_order_relaxed);
        const CelBlitParams bp = cel_compute_blit_params(x0, x1, text_w, rendered_off_w, did_squish, align_flags);
        fn_blit_cel_text_(dst_off_sp, x0, y0, bp.eff_x1, y1, blit_sp.ptr, bp.eff_align, 1, color1, color2);
        release_sp_static(blit_sp);
        return bp.ret_val;
    }

    uint64_t hits() const noexcept     { return stat_hits_.load(std::memory_order_relaxed); }
    uint64_t misses() const noexcept   { return stat_misses_.load(std::memory_order_relaxed); }
    uint64_t bypasses() const noexcept { return stat_bypasses_.load(std::memory_order_relaxed); }
    size_t   entries() noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        return lru_.size();
    }

private:
    struct Size2i { int32_t w; int32_t h; };
    struct Rect4i { int32_t x0, y0, x1, y1; };

    using MeasureTextFn = Size2i*(__fastcall*)(void* font, Size2i* out_sz, const void* pwstr, uint32_t flags);
    using DrawTextFn    = void(__fastcall*)(void* font, void* off, float x0, float y0, float x1, float y1,
                                            const void* pwstr, uint32_t align_flags, uint32_t text_flags,
                                            const void* rgb_color, const void* alpha_val, const Rect4i* clip_rc);
    using MakeAlphaFn   = void*(__fastcall*)(void* out_alpha, uint8_t a);
    using MakeRgbFn     = void*(__fastcall*)(void* out_rgb, uint8_t r, uint8_t g, uint8_t b);
    using OffAllocSpFn  = CelBoostSharedPtr*(__fastcall*)(CelBoostSharedPtr* out_sp);
    using OffInitLikeFn = void(__fastcall*)(void* off, int32_t w, int32_t h, void* tmpl_off);
    using OffInitFmtFn  = void(__fastcall*)(void* off, int32_t w, int32_t h, int32_t bpp_fmt);
    using OffGetRectFn  = Rect4i*(__fastcall*)(void* off, Rect4i* out_rc);
    using OffFillRectFn = void(__fastcall*)(void* off, const Rect4i* rc, const void* rgb, const void* alpha);
    using OffScaleFn    = void(__fastcall*)(CelBoostSharedPtr* dst_sp, const Rect4i* dst_rc,
                                            CelBoostSharedPtr* src_sp, const Rect4i* src_rc, int32_t mode);
    using OffCopyFn     = void(__fastcall*)(void* dst_off, int32_t dx, int32_t dy, int32_t w, int32_t h,
                                            void* src_off, int32_t sx, int32_t sy, int32_t flags);
    using BlitCelTextFn = void(__fastcall*)(CelBoostSharedPtr* dst_off_sp, int32_t x0, int32_t y0,
                                            int32_t x1, int32_t y1, void* mask_off, uint32_t align_flags,
                                            int32_t clip_fade, const void* color1, const void* color2);

    static void addref_sp(const CelBoostSharedPtr& sp) noexcept {
        if (sp.ctrl) {
            _InterlockedIncrement(reinterpret_cast<volatile long*>(
                reinterpret_cast<uint8_t*>(sp.ctrl) + 8));
        }
    }

    static void release_sp_static(CelBoostSharedPtr sp) noexcept {
        if (!sp.ctrl) return;
        auto* ctrl = reinterpret_cast<uint8_t*>(sp.ctrl);
        if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 8), -1) == 1) {
            using VFn = void(__fastcall*)(void*);
            auto** vt = *reinterpret_cast<void***>(ctrl);
            reinterpret_cast<VFn>(vt[1])(ctrl); // +0x08 dispose
            if (_InterlockedExchangeAdd(reinterpret_cast<volatile long*>(ctrl + 12), -1) == 1) {
                vt = *reinterpret_cast<void***>(ctrl);
                reinterpret_cast<VFn>(vt[2])(ctrl); // +0x10 destroy
            }
        }
    }

    static bool read_pwstring_raw(const void* pwstr, const wchar_t*& out_ptr, int32_t& out_len) noexcept {
        if (!pwstr) return false;
        const auto* p = reinterpret_cast<const uint8_t*>(pwstr);
        const int32_t len = *reinterpret_cast<const int32_t*>(p + 0x18);
        if (len < 0 || len > kMaxTextLen) return false;
        const auto* heap_ptr = *reinterpret_cast<const wchar_t* const*>(p + 0x08);
        out_ptr = heap_ptr ? heap_ptr : reinterpret_cast<const wchar_t*>(p + 0x20);
        out_len = len;
        return true;
    }

    static bool extract_key_seh(
        const void* text_pwstr,
        const void* font,
        wchar_t*    out_buf,
        int32_t&    out_len,
        uint64_t&   out_font_sig
    ) noexcept {
        __try {
            const wchar_t* sp = nullptr;
            int32_t slen = 0;
            if (!read_pwstring_raw(text_pwstr, sp, slen) || slen <= 0 || slen > kMaxTextLen) {
                return false;
            }
            std::memcpy(out_buf, sp, static_cast<size_t>(slen) * sizeof(wchar_t));
            out_buf[slen] = L'\0';
            out_len = slen;

            // Hash ALL observable PWFont fields (verified at 0x141A488D0..0x141A48925):
            //   +0x08: PWString* family name (BoostSharedPtr)
            //   +0x18: double font_size (DPI-scaled by caller 0x143021310!)
            //   +0x20: uint32_t style_flags
            //   +0x24: uint32_t has_dpi
            //   +0x28: double dpi
            const auto* fp = reinterpret_cast<const uint8_t*>(font);
            uint64_t h = 14695981039346656037ULL;
            auto mix = [&](uint64_t v) noexcept {
                h ^= v;
                h *= 1099511628211ULL;
            };
            mix(*reinterpret_cast<const uint64_t*>(fp + 0x18));
            mix(*reinterpret_cast<const uint64_t*>(fp + 0x20));
            mix(*reinterpret_cast<const uint64_t*>(fp + 0x28));
            const void* face_pwstr = *reinterpret_cast<void* const*>(fp + 0x08);
            if (face_pwstr) {
                const wchar_t* fptr = nullptr;
                int32_t flen = 0;
                if (read_pwstring_raw(face_pwstr, fptr, flen) && flen > 0) {
                    for (int32_t i = 0; i < flen; ++i) {
                        mix(static_cast<uint64_t>(static_cast<uint16_t>(fptr[i])));
                    }
                }
            }
            out_font_sig = h;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool measure_text_seh(void* font, const void* text_pwstr, uint32_t text_flags, int32_t& out_w) const noexcept {
        __try {
            Size2i sz{};
            fn_measure_text_(font, &sz, text_pwstr, text_flags & ~1u);
            out_w = sz.w;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Exact reproduction of 0x1430217DC..0x143021AF7 (white bg, black text, optional 75% squish, copy to fmt=1 off2)
    bool render_mask_seh(
        void*              dst_off,
        const void*        text_pwstr,
        void*              font,
        int32_t            text_w,
        int32_t            box_w,
        int32_t            box_h,
        uint32_t           align_flags,
        uint32_t           text_flags,
        CelBoostSharedPtr& out_off2,
        int32_t&           out_off2_w,
        uint8_t&           out_did_squish
    ) const noexcept {
        CelBoostSharedPtr off1{ nullptr, nullptr };
        CelBoostSharedPtr off2{ nullptr, nullptr };
        CelBoostSharedPtr off3{ nullptr, nullptr };
        __try {
            uint8_t alpha_ff[16]{};
            uint8_t alpha_txt[16]{};
            uint8_t rgb_black[32]{};
            uint8_t rgb_white[32]{};
            fn_make_alpha_(alpha_ff, 0xFFu);
            fn_make_rgb_(rgb_black, 0u, 0u, 0u);
            fn_make_alpha_(alpha_txt, 0xFFu);

            Rect4i rc1{ 0, 0, text_w, box_h };
            fn_off_alloc_sp_(&off1);
            if (!off1.ptr) return false;
            fn_off_init_like_(off1.ptr, text_w, box_h, dst_off);

            fn_make_rgb_(rgb_white, 0xFFu, 0xFFu, 0xFFu);
            fn_off_fill_rect_(off1.ptr, &rc1, rgb_white, alpha_ff);
            fn_draw_text_(font, off1.ptr,
                          static_cast<float>(rc1.x0), static_cast<float>(rc1.y0),
                          static_cast<float>(rc1.x1), static_cast<float>(rc1.y1),
                          text_pwstr, align_flags, text_flags, rgb_black, alpha_txt, &rc1);

            fn_off_alloc_sp_(&off2);
            if (!off2.ptr) {
                release_sp_static(off1);
                return false;
            }

            if (box_w <= text_w) {
                const int32_t squish_w = cel_compute_squish_width(box_w, text_w);
                fn_off_alloc_sp_(&off3);
                if (!off3.ptr) {
                    release_sp_static(off2);
                    release_sp_static(off1);
                    return false;
                }
                fn_off_init_like_(off3.ptr, squish_w, box_h, off1.ptr);

                Rect4i src_r{}, dst_r{};
                fn_off_get_rect_(off1.ptr, &src_r);
                fn_off_get_rect_(off3.ptr, &dst_r);

                CelBoostSharedPtr sp_src = off1;
                CelBoostSharedPtr sp_dst = off3;
                addref_sp(sp_src);
                addref_sp(sp_dst);
                // 0x14346E0A0 consumes both sp_dst and sp_src refs!
                fn_off_scale_(&sp_dst, &dst_r, &sp_src, &src_r, 0);

                fn_off_init_fmt_(off2.ptr, squish_w, box_h, 1);
                fn_off_copy_(off2.ptr, 0, 0, squish_w, box_h, off3.ptr, 0, 0, 1);
                release_sp_static(off3);
                off3 = { nullptr, nullptr };

                out_did_squish = 1;
            } else {
                fn_off_init_fmt_(off2.ptr, text_w, box_h, 1);
                fn_off_copy_(off2.ptr, 0, 0, text_w, box_h, off1.ptr, 0, 0, 1);
                out_did_squish = 0;
            }

            // Query actual rendered off2 width via vtable +0x48 (exact match to 0x143021A5C)
            using GetBoundsVFn = void(__fastcall*)(void* off, Rect4i* out_rc, int32_t flag);
            Rect4i off2_rc{};
            auto** vt = *reinterpret_cast<void***>(off2.ptr);
            reinterpret_cast<GetBoundsVFn>(vt[9])(off2.ptr, &off2_rc, 0); // 0x48 / 8 = 9
            out_off2_w = off2_rc.x1;

            release_sp_static(off1);
            off1     = { nullptr, nullptr };
            out_off2 = off2;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            release_sp_static(off3);
            release_sp_static(off2);
            release_sp_static(off1);
            out_off2 = { nullptr, nullptr };
            return false;
        }
    }

    using LruT = CelLabelLruCore<CelBoostSharedPtr, void(*)(CelBoostSharedPtr) noexcept>;

    uint8_t*      exe_base_        = nullptr;
    MeasureTextFn fn_measure_text_ = nullptr;
    DrawTextFn    fn_draw_text_    = nullptr;
    MakeAlphaFn   fn_make_alpha_   = nullptr;
    MakeRgbFn     fn_make_rgb_     = nullptr;
    OffAllocSpFn  fn_off_alloc_sp_ = nullptr;
    OffInitLikeFn fn_off_init_like_= nullptr;
    OffInitFmtFn  fn_off_init_fmt_ = nullptr;
    OffGetRectFn  fn_off_get_rect_ = nullptr;
    OffFillRectFn fn_off_fill_rect_= nullptr;
    OffScaleFn    fn_off_scale_    = nullptr;
    OffCopyFn     fn_off_copy_     = nullptr;
    BlitCelTextFn fn_blit_cel_text_= nullptr;

    std::mutex            mtx_;
    LruT                  lru_;
    std::atomic<uint64_t> stat_hits_{0};
    std::atomic<uint64_t> stat_misses_{0};
    std::atomic<uint64_t> stat_bypasses_{0};
};

} // namespace csp_turbo
