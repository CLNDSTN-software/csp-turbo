#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d2d1_1.h>

namespace csp_turbo {

// ============================================================================
// ENGINE 4: UXD2DBitmapCache
// Eliminates CLIPStudioPaint.exe's full-window ID2D1Bitmap Create + full-screen
// PCIe upload + immediate Release on EVERY UI dirty repaint (0x1440BA560)!
// Instead keeps one persistent ID2D1Bitmap per PWLegacyUXWindowSurfaceImpl and
// uploads ONLY the dirty rectangles via ID2D1Bitmap::CopyFromMemory.
// ============================================================================

struct UXRectD {
    double left;
    double top;
    double right;
    double bottom;
};

struct UXDirtyRectVec {
    UXRectD* begin;
    UXRectD* end;
};

struct UXDrawClosure {
    uint8_t*        surface;      // +0x00 PWLegacyUXWindowSurfaceImpl*
    UXDirtyRectVec* dirty_rects;  // +0x08 vector<RectD>*
    int32_t*        out_ok;       // +0x10 int*
};

using UXGetIntFn    = int32_t(__fastcall*)(void* bitmap);
using UXGetPixelsFn = const uint8_t*(__fastcall*)(void* bitmap, int32_t x, int32_t y);
using UXDrawFn      = void(__fastcall*)(UXDrawClosure* closure, ID2D1DeviceContext* dc);
using UXDtorFn      = void*(__fastcall*)(void* surface, uint32_t flags);

class UXD2DBitmapCache {
public:
    void init(uint8_t* /*exe_base*/) {
        fn_width_  = g_sym_table.helper_fn<UXGetIntFn>("UXBitmap::Width");
        fn_height_ = g_sym_table.helper_fn<UXGetIntFn>("UXBitmap::Height");
        fn_pitch_  = g_sym_table.helper_fn<UXGetIntFn>("UXBitmap::Pitch");
        fn_pixels_ = g_sym_table.helper_fn<UXGetPixelsFn>("UXBitmap::Pixels");
    }

    // Called from PWLegacyUXWindowSurfaceImpl::~dtor BEFORE original destructor frees m_d2dSurface!
    void on_surface_destroy(void* surface) {
        if (!surface) return;
        ID2D1Bitmap* to_release = nullptr;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = entries_.find(surface);
            if (it != entries_.end()) {
                to_release = it->second.bmp;
                entries_.erase(it);
            }
        }
        if (to_release) to_release->Release();
    }

    void release_all() {
        std::unordered_map<void*, Entry> local;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            local.swap(entries_);
        }
        for (auto& kv : local) {
            if (kv.second.bmp) kv.second.bmp->Release();
        }
    }

    // Returns true if draw completed via persistent bitmap cache; false -> fall back to original UXSurface::Draw.
    bool draw_cached(UXDrawClosure* closure, ID2D1DeviceContext* dc, TurboStats& stats, bool track) {
        if (!fn_width_ || !fn_height_ || !fn_pitch_ || !fn_pixels_) return false;
        if (!closure || !dc || !closure->surface || !closure->dirty_rects || !closure->out_ok) return false;
        void* m_bitmap = *reinterpret_cast<void**>(closure->surface + 0x10);
        if (!m_bitmap) return false;

        const int32_t w = fn_width_(m_bitmap);
        const int32_t h = fn_height_(m_bitmap);
        const int32_t pitch = fn_pitch_(m_bitmap);
        if (w <= 0 || h <= 0 || pitch < w * 4) return false;

        const uint8_t* pixels = fn_pixels_(m_bitmap, 0, 0);
        if (!pixels) return false;

        float dpi_x = 96.0f, dpi_y = 96.0f;
        dc->GetDpi(&dpi_x, &dpi_y);
        const bool is_std_dpi = (std::fabs(dpi_x - 96.0f) < 0.01f && std::fabs(dpi_y - 96.0f) < 0.01f);

        const UXRectD* r_beg = closure->dirty_rects->begin;
        const UXRectD* r_end = closure->dirty_rects->end;
        const size_t   rect_count = (r_beg && r_end && r_end >= r_beg) ? static_cast<size_t>(r_end - r_beg) : 0u;
        const uint64_t full_bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4ULL;

        std::lock_guard<std::mutex> lk(mtx_);
        auto it = entries_.find(closure->surface);

        ID2D1Bitmap* bmp = nullptr;
        bool cache_hit   = false;
        uint64_t uploaded_bytes = 0;

        if (it != entries_.end() &&
            it->second.dc == dc &&
            it->second.w == static_cast<uint32_t>(w) &&
            it->second.h == static_cast<uint32_t>(h) &&
            it->second.dpi_x == dpi_x &&
            it->second.dpi_y == dpi_y &&
            it->second.bmp != nullptr) {
            bmp = it->second.bmp;
            it->second.seq = ++seq_;
            const bool same_backing = (it->second.last_bitmap == m_bitmap);
            it->second.last_bitmap = m_bitmap;

            HRESULT hr = S_OK;
            if (!same_backing || !is_std_dpi || rect_count > 32) {
                // Full bitmap refresh into existing GPU texture (zero GPU alloc/free; safe under High-DPI scaling!)
                hr = bmp->CopyFromMemory(nullptr, pixels, static_cast<UINT32>(pitch));
                uploaded_bytes = full_bytes;
            } else {
                // Upload ONLY dirty rectangles!
                for (const UXRectD* r = r_beg; r != r_end; ++r) {
                    const int32_t l  = std::max<int32_t>(0, static_cast<int32_t>(std::floor(r->left)));
                    const int32_t t  = std::max<int32_t>(0, static_cast<int32_t>(std::floor(r->top)));
                    const int32_t ri = std::min<int32_t>(w, static_cast<int32_t>(std::ceil(r->right)));
                    const int32_t bo = std::min<int32_t>(h, static_cast<int32_t>(std::ceil(r->bottom)));
                    if (l >= ri || t >= bo) continue;

                    const D2D1_RECT_U dst_u = {
                        static_cast<UINT32>(l),
                        static_cast<UINT32>(t),
                        static_cast<UINT32>(ri),
                        static_cast<UINT32>(bo)
                    };
                    const uint8_t* src_ptr = pixels + static_cast<size_t>(t) * static_cast<size_t>(pitch) +
                                             static_cast<size_t>(l) * 4u;
                    hr = bmp->CopyFromMemory(&dst_u, src_ptr, static_cast<UINT32>(pitch));
                    if (FAILED(hr)) break;
                    uploaded_bytes += static_cast<uint64_t>(ri - l) * static_cast<uint64_t>(bo - t) * 4ULL;
                }
            }

            if (FAILED(hr)) {
                bmp->Release();
                entries_.erase(it);
                return false;
            }
            cache_hit = true;
        } else {
            // Cache miss (new surface, resized window, or recreated D2D context)
            if (it != entries_.end()) {
                if (it->second.bmp) it->second.bmp->Release();
                entries_.erase(it);
            }
            evict_if_full();

            D2D1_BITMAP_PROPERTIES props{};
            props.pixelFormat.format    = DXGI_FORMAT_B8G8R8A8_UNORM;     // 0x57
            props.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;  // 1
            props.dpiX = 0.0f;
            props.dpiY = 0.0f;

            const D2D1_SIZE_U sz = { static_cast<UINT32>(w), static_cast<UINT32>(h) };
            const HRESULT hr = dc->CreateBitmap(sz, pixels, static_cast<UINT32>(pitch), &props, &bmp);
            if (FAILED(hr) || !bmp) return false;

            Entry e{};
            e.dc          = dc;
            e.bmp         = bmp;
            e.last_bitmap = m_bitmap;
            e.w           = static_cast<uint32_t>(w);
            e.h           = static_cast<uint32_t>(h);
            e.dpi_x       = dpi_x;
            e.dpi_y       = dpi_y;
            e.seq         = ++seq_;
            entries_.emplace(closure->surface, e);
            uploaded_bytes = full_bytes;
        }

        // Exact replay of 0x1440BA630..0x1440BA6D7: DrawImage for every dirty rect
        for (const UXRectD* r = r_beg; r != r_end; ++r) {
            const float lf = static_cast<float>(r->left);
            const float tf = static_cast<float>(r->top);
            const float rf = static_cast<float>(r->right);
            const float bf = static_cast<float>(r->bottom);
            const D2D1_POINT_2F target_off = { lf, tf };
            const D2D1_RECT_F   src_rect   = { lf, tf, rf, bf };
            dc->DrawImage(
                bmp,
                &target_off,
                &src_rect,
                D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                D2D1_COMPOSITE_MODE_SOURCE_COPY
            );
        }

        *closure->out_ok = 1;

        if (track) {
            if (cache_hit) {
                stats.ui_d2d_cache_hits.fetch_add(1, std::memory_order_relaxed);
                if (full_bytes > uploaded_bytes) {
                    stats.ui_d2d_saved_bytes.fetch_add(full_bytes - uploaded_bytes, std::memory_order_relaxed);
                }
            } else {
                stats.ui_d2d_cache_misses.fetch_add(1, std::memory_order_relaxed);
            }
            stats.ui_d2d_uploaded_bytes.fetch_add(uploaded_bytes, std::memory_order_relaxed);
        }
        return true;
    }

private:
    struct Entry {
        ID2D1DeviceContext* dc          = nullptr;
        ID2D1Bitmap*        bmp         = nullptr;
        void*               last_bitmap = nullptr;
        uint32_t            w           = 0;
        uint32_t            h           = 0;
        float               dpi_x       = 96.0f;
        float               dpi_y       = 96.0f;
        uint64_t            seq         = 0;
    };

    static constexpr size_t kMaxEntries = 32;

    void evict_if_full() {
        while (entries_.size() >= kMaxEntries) {
            auto oldest = entries_.begin();
            for (auto it = entries_.begin(); it != entries_.end(); ++it) {
                if (it->second.seq < oldest->second.seq) oldest = it;
            }
            if (oldest->second.bmp) oldest->second.bmp->Release();
            entries_.erase(oldest);
        }
    }

    UXGetIntFn    fn_width_  = nullptr;
    UXGetIntFn    fn_height_ = nullptr;
    UXGetIntFn    fn_pitch_  = nullptr;
    UXGetPixelsFn fn_pixels_ = nullptr;

    std::mutex                        mtx_;
    std::unordered_map<void*, Entry>  entries_;
    uint64_t                          seq_ = 0;
};

} // namespace csp_turbo
