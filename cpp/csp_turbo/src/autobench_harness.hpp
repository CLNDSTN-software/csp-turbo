#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "turbo_paths.hpp"

namespace csp_turbo {

// ============================================================================
// AUTONOMOUS 165 Hz DXGI VISUAL-FPS & INTERACTION BENCHMARK HARNESS
//
// Zero overhead when idle (background thread polls for command file every 100ms).
// When triggered via <log_dir>\csp_autobench_cmd.txt:
//   - Measures TRUE external on-screen visual FPS via IDXGIOutputDuplication
//     (hardware LastPresentTime QPC + dirty rects + actual ROI pixel hash diffs)
//   - Captures crisp BMP screenshots of CSP's window (before/mid/after)
//   - Drives smooth high-precision (250-500Hz) synthetic pan, zoom, rotate,
//     brush drawing, timeline pan, and layer scroll directly in Session 1
//   - Restricts file opening to an explicit CSP_TURBO_BENCH_CLIP env path ONLY
// ============================================================================

struct AutoBenchCallbacks {
    HWND (*get_main_hwnd)() noexcept;
    HWND (*get_canvas_hwnd)() noexcept;
    void (*get_timeline_rect)(RECT* out_rc, bool* out_valid) noexcept;
    void (*get_status_summary)(char* buf, size_t cap) noexcept;
    void (*set_toggle)(const char* key, int val, char* resp, size_t resp_cap) noexcept;
    void (*flush_telemetry)() noexcept;
    void (*start_hotspot_burst)(const char* out_path, uint32_t max_samples, uint32_t timeout_ms, bool any_msg) noexcept;
    void (*stop_hotspot_burst)() noexcept;
    void (*run_cold_play_bench)(const char* name, int do_profile, int dump_frames, char* resp, size_t resp_cap) noexcept;
};

struct DxgiFrameRec {
    uint64_t acq_qpc;
    uint64_t pres_qpc;
    uint32_t accum;
    uint32_t px_changed;
    uint8_t  dirty_hit;
    uint8_t  is_present;
    uint64_t hash;
};

struct DxgiCaptureStats {
    HRESULT  init_hr             = E_FAIL;
    uint32_t init_step           = 0;
    uint32_t desk_w              = 0;
    uint32_t desk_h              = 0;
    uint32_t total_acquires      = 0;
    uint32_t dwm_presents        = 0;
    uint32_t cursor_only         = 0;
    uint32_t roi_dirty_frames    = 0;
    uint32_t roi_unique_frames   = 0;
    uint32_t accum_dropped       = 0;
    double   elapsed_sec         = 0.0;
    double   visual_fps          = 0.0;
    double   pres_p50_ms         = 0.0;
    double   pres_p90_ms         = 0.0;
    double   pres_p95_ms         = 0.0;
    double   pres_p99_ms         = 0.0;
    double   pres_max_ms         = 0.0;
    double   acq_p50_ms          = 0.0;
    double   acq_p90_ms          = 0.0;
    double   pct_le_8_5ms        = 0.0;
    double   pct_le_12ms         = 0.0;
    double   pct_gt_16_7ms       = 0.0;
    bool     mid_shot_saved      = false;
};

#ifdef CSP_TURBO_SINGLE_DLL
// Standalone single-DLL releases omit the dev-only automated benchmark command watcher.
class AutoBenchHarness {
public:
    static const wchar_t* cmd_path() noexcept     { return paths::autobench_cmd_path(); }
    static const wchar_t* res_path() noexcept     { return paths::autobench_res_path(); }
    static const wchar_t* res_tmp_path() noexcept { return paths::autobench_res_tmp_path(); }
    static const wchar_t* out_dir() noexcept      { return paths::autobench_out_dir(); }
    static std::wstring   resolve_bench_clip()    { return {}; }
    void start(const AutoBenchCallbacks&) noexcept {}
    void stop() noexcept {}
    bool is_busy() const noexcept { return false; }
};
#else
class AutoBenchHarness {
public:
    static const wchar_t* cmd_path() noexcept     { return paths::autobench_cmd_path(); }
    static const wchar_t* res_path() noexcept     { return paths::autobench_res_path(); }
    static const wchar_t* res_tmp_path() noexcept { return paths::autobench_res_tmp_path(); }
    static const wchar_t* out_dir() noexcept      { return paths::autobench_out_dir(); }
    static std::wstring   resolve_bench_clip() {
        wchar_t buf[MAX_PATH]{};
        const DWORD n = GetEnvironmentVariableW(L"CSP_TURBO_BENCH_CLIP", buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) return std::wstring(buf, n);
        return {};
    }

    void start(const AutoBenchCallbacks& cbs) noexcept {
        stop();
        cbs_ = cbs;
        stop_.store(false, std::memory_order_release);
        thread_ = CreateThread(
            nullptr, 256u * 1024u, &watcher_entry, this,
            STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr
        );
        if (thread_) {
            SetThreadPriority(thread_, THREAD_PRIORITY_BELOW_NORMAL);
        }
    }

    void stop() noexcept {
        stop_.store(true, std::memory_order_release);
        if (thread_) {
            WaitForSingleObject(thread_, 4000);
            CloseHandle(thread_);
            thread_ = nullptr;
        }
    }

    bool is_busy() const noexcept {
        return busy_.load(std::memory_order_acquire);
    }

private:
    static uint64_t qpc_now() noexcept {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return static_cast<uint64_t>(li.QuadPart);
    }

    static uint64_t qpc_freq() noexcept {
        static const uint64_t f = []() noexcept {
            LARGE_INTEGER li{};
            QueryPerformanceFrequency(&li);
            return (li.QuadPart > 0) ? static_cast<uint64_t>(li.QuadPart) : 10000000ULL;
        }();
        return f;
    }

    static double qpc_diff_ms(uint64_t a, uint64_t b) noexcept {
        if (a <= b) return 0.0;
        return (static_cast<double>(a - b) * 1000.0) / static_cast<double>(qpc_freq());
    }

    static bool query_dwm_timing(DWM_TIMING_INFO& ti) noexcept {
        static auto fn = []() noexcept {
            HMODULE hm = LoadLibraryW(L"dwmapi.dll");
            return hm ? reinterpret_cast<HRESULT(WINAPI*)(HWND, DWM_TIMING_INFO*)>(
                GetProcAddress(hm, "DwmGetCompositionTimingInfo")) : nullptr;
        }();
        if (!fn) return false;
        std::memset(&ti, 0, sizeof(ti));
        ti.cbSize = sizeof(ti);
        return SUCCEEDED(fn(nullptr, &ti));
    }

    static void sleep_until_qpc(uint64_t target_qpc) noexcept {
        const uint64_t freq = qpc_freq();
        for (;;) {
            const uint64_t now = qpc_now();
            if (now >= target_qpc) break;
            const uint64_t rem_us = ((target_qpc - now) * 1000000ULL) / freq;
            if (rem_us > 2200ULL) {
                Sleep(1);
            } else {
                YieldProcessor();
            }
        }
    }

    static bool write_bmp_24(const char* path, const uint8_t* bgra, int w, int h, int src_pitch) noexcept {
        if (!path || !bgra || w <= 0 || h <= 0) return false;
        paths::ensure_log_dir();
        CreateDirectoryW(out_dir(), nullptr);
        const int row_bytes = ((w * 3) + 3) & ~3;
        const uint32_t img_size = static_cast<uint32_t>(row_bytes) * static_cast<uint32_t>(h);

        BITMAPFILEHEADER bfh{};
        bfh.bfType = 0x4D42; // 'BM'
        bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
        bfh.bfSize = bfh.bfOffBits + img_size;

        BITMAPINFOHEADER bih{};
        bih.biSize = sizeof(BITMAPINFOHEADER);
        bih.biWidth = w;
        bih.biHeight = -h; // top-down
        bih.biPlanes = 1;
        bih.biBitCount = 24;
        bih.biCompression = BI_RGB;
        bih.biSizeImage = img_size;

        FILE* f = nullptr;
        if (fopen_s(&f, path, "wb") != 0 || !f) return false;
        std::fwrite(&bfh, 1, sizeof(bfh), f);
        std::fwrite(&bih, 1, sizeof(bih), f);
        std::vector<uint8_t> row(static_cast<size_t>(row_bytes), 0);
        for (int y = 0; y < h; ++y) {
            const uint8_t* src = bgra + static_cast<size_t>(y) * static_cast<size_t>(src_pitch);
            uint8_t* dst = row.data();
            for (int x = 0; x < w; ++x) {
                dst[x * 3 + 0] = src[x * 4 + 0];
                dst[x * 3 + 1] = src[x * 4 + 1];
                dst[x * 3 + 2] = src[x * 4 + 2];
            }
            std::fwrite(row.data(), 1, static_cast<size_t>(row_bytes), f);
        }
        std::fclose(f);
        return true;
    }

    // Reliable full-screen / window-rect screenshot via Desktop GDI BitBlt (captures DComp + Flip + CSP UI!)
    static bool capture_gdi_screenshot(const RECT& scr_rc, const char* path, int scale_div = 1) noexcept {
        const int sw = scr_rc.right - scr_rc.left;
        const int sh = scr_rc.bottom - scr_rc.top;
        if (sw <= 0 || sh <= 0) return false;
        const int dw = std::max(1, sw / std::max(1, scale_div));
        const int dh = std::max(1, sh / std::max(1, scale_div));

        HDC hdc_scr = GetDC(nullptr);
        if (!hdc_scr) return false;
        HDC hdc_mem = CreateCompatibleDC(hdc_scr);
        if (!hdc_mem) { ReleaseDC(nullptr, hdc_scr); return false; }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = dw;
        bmi.bmiHeader.biHeight = -dh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP hbm = CreateDIBSection(hdc_mem, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hbm || !bits) {
            if (hbm) DeleteObject(hbm);
            DeleteDC(hdc_mem);
            ReleaseDC(nullptr, hdc_scr);
            return false;
        }
        HGDIOBJ old = SelectObject(hdc_mem, hbm);
        if (dw == sw && dh == sh) {
            BitBlt(hdc_mem, 0, 0, dw, dh, hdc_scr, scr_rc.left, scr_rc.top, SRCCOPY | CAPTUREBLT);
        } else {
            SetStretchBltMode(hdc_mem, HALFTONE);
            StretchBlt(hdc_mem, 0, 0, dw, dh, hdc_scr, scr_rc.left, scr_rc.top, sw, sh, SRCCOPY | CAPTUREBLT);
        }
        const bool ok = write_bmp_24(path, reinterpret_cast<const uint8_t*>(bits), dw, dh, dw * 4);
        SelectObject(hdc_mem, old);
        DeleteObject(hbm);
        DeleteDC(hdc_mem);
        ReleaseDC(nullptr, hdc_scr);
        return ok;
    }

    // ---- DXGI Desktop Duplication 165 Hz Capture Thread ----
    struct DuplThreadArgs {
        RECT             roi_scr{};
        RECT             win_scr{};
        std::string      csv_path;
        std::string      mid_bmp_path;
        uint32_t         mid_delay_ms = 0;
        bool             skip_pixel_copy = false;
        std::atomic<bool> ready{false};
        std::atomic<bool> stop{false};
        DxgiCaptureStats  stats{};
    };

    static double pct_val(const std::vector<double>& sorted, double p) noexcept {
        if (sorted.empty()) return 0.0;
        const double idx = p * static_cast<double>(sorted.size() - 1);
        const size_t i = static_cast<size_t>(idx);
        return sorted[(i < sorted.size()) ? i : (sorted.size() - 1)];
    }

    static DWORD WINAPI dupl_capture_thread(LPVOID arg) noexcept {
        auto* a = reinterpret_cast<DuplThreadArgs*>(arg);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

        HMODULE h_d3d11 = LoadLibraryW(L"d3d11.dll");
        if (!h_d3d11) {
            a->stats.init_step = 1;
            a->ready.store(true, std::memory_order_release);
            return 0;
        }
        auto fn_create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h_d3d11, "D3D11CreateDevice"));
        if (!fn_create) {
            a->stats.init_step = 2;
            a->ready.store(true, std::memory_order_release);
            return 0;
        }

        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL out_fl = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = fn_create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls, 2, D3D11_SDK_VERSION, &dev, &out_fl, &ctx);
        if (FAILED(hr) || !dev || !ctx) {
            a->stats.init_step = 3; a->stats.init_hr = hr;
            if (ctx) ctx->Release();
            if (dev) dev->Release();
            a->ready.store(true, std::memory_order_release);
            return 0;
        }

        IDXGIDevice* dxgi_dev = nullptr;
        IDXGIAdapter* adapter = nullptr;
        IDXGIOutput* output = nullptr;
        IDXGIOutput1* output1 = nullptr;
        IDXGIOutputDuplication* dupl = nullptr;

        hr = dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi_dev));
        if (SUCCEEDED(hr) && dxgi_dev) hr = dxgi_dev->GetParent(__uuidof(IDXGIAdapter), reinterpret_cast<void**>(&adapter));
        if (SUCCEEDED(hr) && adapter) {
            // Find the output whose DesktopCoordinates contain the ROI center!
            const int rcx = (a->roi_scr.left + a->roi_scr.right) / 2;
            const int rcy = (a->roi_scr.top + a->roi_scr.bottom) / 2;
            for (UINT oi = 0; ; ++oi) {
                IDXGIOutput* cand = nullptr;
                if (adapter->EnumOutputs(oi, &cand) == DXGI_ERROR_NOT_FOUND) break;
                if (!cand) break;
                DXGI_OUTPUT_DESC od{};
                cand->GetDesc(&od);
                if (!output) {
                    output = cand;
                    if (rcx >= od.DesktopCoordinates.left && rcx < od.DesktopCoordinates.right &&
                        rcy >= od.DesktopCoordinates.top  && rcy < od.DesktopCoordinates.bottom) {
                        break;
                    }
                } else {
                    if (rcx >= od.DesktopCoordinates.left && rcx < od.DesktopCoordinates.right &&
                        rcy >= od.DesktopCoordinates.top  && rcy < od.DesktopCoordinates.bottom) {
                        output->Release();
                        output = cand;
                        break;
                    }
                    cand->Release();
                }
            }
            if (!output) hr = DXGI_ERROR_NOT_FOUND;
        }
        if (SUCCEEDED(hr) && output) hr = output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1));
        if (SUCCEEDED(hr) && output1) hr = output1->DuplicateOutput(dev, &dupl);

        if (FAILED(hr) || !dupl) {
            a->stats.init_step = 4; a->stats.init_hr = hr;
            if (dupl) dupl->Release();
            if (output1) output1->Release();
            if (output) output->Release();
            if (adapter) adapter->Release();
            if (dxgi_dev) dxgi_dev->Release();
            ctx->Release();
            dev->Release();
            a->ready.store(true, std::memory_order_release);
            return 0;
        }

        DXGI_OUTPUT_DESC odesc{};
        output->GetDesc(&odesc);
        const int ox = odesc.DesktopCoordinates.left;
        const int oy = odesc.DesktopCoordinates.top;
        const int dw = odesc.DesktopCoordinates.right - odesc.DesktopCoordinates.left;
        const int dh = odesc.DesktopCoordinates.bottom - odesc.DesktopCoordinates.top;
        a->stats.init_hr = S_OK;
        a->stats.desk_w = static_cast<uint32_t>(dw);
        a->stats.desk_h = static_cast<uint32_t>(dh);

        // Compute output-local ROI and 256x64 center probe patch
        RECT roi_loc{
            std::clamp<int>(a->roi_scr.left   - ox, 0, dw),
            std::clamp<int>(a->roi_scr.top    - oy, 0, dh),
            std::clamp<int>(a->roi_scr.right  - ox, 0, dw),
            std::clamp<int>(a->roi_scr.bottom - oy, 0, dh)
        };
        const int pw = std::min<int>(256, std::max<int>(16, roi_loc.right - roi_loc.left));
        const int ph = std::min<int>(64,  std::max<int>(16, roi_loc.bottom - roi_loc.top));
        const int px0 = std::clamp<int>((roi_loc.left + roi_loc.right - pw) / 2, 0, std::max(0, dw - pw));
        const int py0 = std::clamp<int>((roi_loc.top  + roi_loc.bottom - ph) / 2, 0, std::max(0, dh - ph));

        D3D11_TEXTURE2D_DESC pd{};
        pd.Width = static_cast<UINT>(pw);
        pd.Height = static_cast<UINT>(ph);
        pd.MipLevels = 1;
        pd.ArraySize = 1;
        pd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        pd.SampleDesc.Count = 1;
        pd.Usage = D3D11_USAGE_STAGING;
        pd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* probe_tex[3]{};
        for (int k = 0; k < 3; ++k) {
            dev->CreateTexture2D(&pd, nullptr, &probe_tex[k]);
        }
        int probe_wr = 0;
        int probe_ready_count = 0;
        uint32_t pending_rec_idx[3]{};

        // Optional mid-run full-frame snapshot staging buffer (captured once into RAM, written AFTER loop!)
        std::vector<uint8_t> mid_shot_ram;
        int mid_w = 0, mid_h = 0;
        RECT win_loc{
            std::clamp<int>(a->win_scr.left   - ox, 0, dw),
            std::clamp<int>(a->win_scr.top    - oy, 0, dh),
            std::clamp<int>(a->win_scr.right  - ox, 0, dw),
            std::clamp<int>(a->win_scr.bottom - oy, 0, dh)
        };
        const bool want_mid = (!a->mid_bmp_path.empty() && win_loc.right > win_loc.left && win_loc.bottom > win_loc.top);
        ID3D11Texture2D* mid_tex = nullptr;
        if (want_mid) {
            mid_w = win_loc.right - win_loc.left;
            mid_h = win_loc.bottom - win_loc.top;
            D3D11_TEXTURE2D_DESC md = pd;
            md.Width = static_cast<UINT>(mid_w);
            md.Height = static_cast<UINT>(mid_h);
            dev->CreateTexture2D(&md, nullptr, &mid_tex);
        }

        std::vector<uint32_t> prev_patch(static_cast<size_t>(pw) * static_cast<size_t>(ph), 0u);
        bool have_prev = false;
        std::vector<uint8_t> meta_buf(4096);
        std::vector<DxgiFrameRec> recs;
        recs.reserve(1024);

        // Drain initial stale desktop frame so capture starts clean
        {
            DXGI_OUTDUPL_FRAME_INFO fi{};
            IDXGIResource* res = nullptr;
            if (SUCCEEDED(dupl->AcquireNextFrame(10, &fi, &res))) {
                if (res) res->Release();
                dupl->ReleaseFrame();
            }
        }

        const uint64_t t_start_q = qpc_now();
        a->ready.store(true, std::memory_order_release);

        bool mid_captured = false;
        while (!a->stop.load(std::memory_order_acquire)) {
            DXGI_OUTDUPL_FRAME_INFO fi{};
            IDXGIResource* res = nullptr;
            hr = dupl->AcquireNextFrame(15, &fi, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                continue;
            }
            if (hr == DXGI_ERROR_ACCESS_LOST) {
                dupl->Release();
                dupl = nullptr;
                if (FAILED(output1->DuplicateOutput(dev, &dupl)) || !dupl) break;
                continue;
            }
            if (FAILED(hr)) {
                break;
            }
            const uint64_t acq_q = qpc_now();
            a->stats.total_acquires++;

            DxgiFrameRec r{};
            r.acq_qpc = acq_q;
            r.pres_qpc = static_cast<uint64_t>(fi.LastPresentTime.QuadPart);
            r.accum = fi.AccumulatedFrames;
            r.is_present = (fi.LastPresentTime.QuadPart != 0) ? 1u : 0u;

            if (r.is_present) {
                a->stats.dwm_presents++;
                if (fi.AccumulatedFrames > 1u) {
                    a->stats.accum_dropped += (fi.AccumulatedFrames - 1u);
                }
            } else {
                a->stats.cursor_only++;
            }

            // Check dirty rects vs ROI
            if (r.is_present && fi.TotalMetadataBufferSize > 0) {
                if (meta_buf.size() < fi.TotalMetadataBufferSize) {
                    meta_buf.resize(fi.TotalMetadataBufferSize);
                }
                UINT dirty_bytes = 0;
                if (SUCCEEDED(dupl->GetFrameDirtyRects(static_cast<UINT>(meta_buf.size()),
                                                       reinterpret_cast<RECT*>(meta_buf.data()),
                                                       &dirty_bytes))) {
                    const UINT n_rc = dirty_bytes / sizeof(RECT);
                    const RECT* rcs = reinterpret_cast<const RECT*>(meta_buf.data());
                    for (UINT i = 0; i < n_rc; ++i) {
                        if (rcs[i].right > roi_loc.left && rcs[i].left < roi_loc.right &&
                            rcs[i].bottom > roi_loc.top && rcs[i].top < roi_loc.bottom) {
                            r.dirty_hit = 1u;
                            break;
                        }
                    }
                }
            }
            if (r.dirty_hit) a->stats.roi_dirty_frames++;

            // Async GPU copy of 256x64 ROI patch into triple-buffered staging ring, then
            // RELEASE THE DESKTOP DUPLICATION FRAME IMMEDIATELY (zero GPU stall while holding DWM lock!).
            int copied_slot = -1;
            if (!a->skip_pixel_copy && r.is_present && res && probe_tex[0]) {
                ID3D11Texture2D* desk_tex = nullptr;
                if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&desk_tex))) && desk_tex) {
                    const int slot = probe_wr % 3;
                    D3D11_BOX box{ static_cast<UINT>(px0), static_cast<UINT>(py0), 0u,
                                   static_cast<UINT>(px0 + pw), static_cast<UINT>(py0 + ph), 1u };
                    ctx->CopySubresourceRegion(probe_tex[slot], 0, 0, 0, 0, desk_tex, 0, &box);
                    copied_slot = slot;

                    if (want_mid && !mid_captured && mid_tex &&
                        qpc_diff_ms(acq_q, t_start_q) >= static_cast<double>(a->mid_delay_ms)) {
                        mid_captured = true;
                        D3D11_BOX wbox{ static_cast<UINT>(win_loc.left), static_cast<UINT>(win_loc.top), 0u,
                                        static_cast<UINT>(win_loc.right), static_cast<UINT>(win_loc.bottom), 1u };
                        ctx->CopySubresourceRegion(mid_tex, 0, 0, 0, 0, desk_tex, 0, &wbox);
                    }
                    desk_tex->Release();
                }
            }

            if (res) res->Release();
            dupl->ReleaseFrame();
            const uint32_t cur_rec_i = static_cast<uint32_t>(recs.size());
            recs.push_back(r);

            if (copied_slot >= 0) {
                pending_rec_idx[copied_slot] = cur_rec_i;
                ++probe_wr;
                ++probe_ready_count;
                // Read back the staging texture from 2 frames ago (already finished on GPU -> zero stall!)
                if (probe_ready_count >= 3) {
                    const int rd_slot = (probe_wr - 3) % 3;
                    D3D11_MAPPED_SUBRESOURCE mp{};
                    if (SUCCEEDED(ctx->Map(probe_tex[rd_slot], 0, D3D11_MAP_READ, 0, &mp)) && mp.pData) {
                        uint64_t h = 14695981039346656037ULL;
                        uint32_t chg = 0;
                        for (int y = 0; y < ph; ++y) {
                            const auto* row = reinterpret_cast<const uint32_t*>(
                                reinterpret_cast<const uint8_t*>(mp.pData) + static_cast<size_t>(y) * mp.RowPitch);
                            uint32_t* prev_row = prev_patch.data() + static_cast<size_t>(y) * static_cast<size_t>(pw);
                            for (int x = 0; x < pw; ++x) {
                                const uint32_t px = row[x] & 0x00FFFFFFu;
                                h ^= px;
                                h *= 1099511628211ULL;
                                if (have_prev && px != prev_row[x]) {
                                    const int db = std::abs(static_cast<int>(px & 0xFF) - static_cast<int>(prev_row[x] & 0xFF));
                                    const int dg = std::abs(static_cast<int>((px >> 8) & 0xFF) - static_cast<int>((prev_row[x] >> 8) & 0xFF));
                                    const int dr = std::abs(static_cast<int>((px >> 16) & 0xFF) - static_cast<int>((prev_row[x] >> 16) & 0xFF));
                                    if (db + dg + dr > 6) ++chg;
                                }
                                prev_row[x] = px;
                            }
                        }
                        ctx->Unmap(probe_tex[rd_slot], 0);
                        have_prev = true;
                        recs[pending_rec_idx[rd_slot]].hash = h;
                        recs[pending_rec_idx[rd_slot]].px_changed = chg;
                    }
                }
            }
        }

        // Drain the final 1-2 staged probe frames + mid_tex AFTER the capture loop stops!
        const int rem_n = std::min<int>(probe_ready_count, 2);
        for (int k = rem_n; k >= 1; --k) {
            const int rd_slot = (probe_wr - k) % 3;
            D3D11_MAPPED_SUBRESOURCE mp{};
            if (probe_tex[rd_slot] && SUCCEEDED(ctx->Map(probe_tex[rd_slot], 0, D3D11_MAP_READ, 0, &mp)) && mp.pData) {
                uint64_t h = 14695981039346656037ULL;
                uint32_t chg = 0;
                for (int y = 0; y < ph; ++y) {
                    const auto* row = reinterpret_cast<const uint32_t*>(
                        reinterpret_cast<const uint8_t*>(mp.pData) + static_cast<size_t>(y) * mp.RowPitch);
                    uint32_t* prev_row = prev_patch.data() + static_cast<size_t>(y) * static_cast<size_t>(pw);
                    for (int x = 0; x < pw; ++x) {
                        const uint32_t px = row[x] & 0x00FFFFFFu;
                        h ^= px;
                        h *= 1099511628211ULL;
                        if (have_prev && px != prev_row[x]) {
                            const int db = std::abs(static_cast<int>(px & 0xFF) - static_cast<int>(prev_row[x] & 0xFF));
                            const int dg = std::abs(static_cast<int>((px >> 8) & 0xFF) - static_cast<int>((prev_row[x] >> 8) & 0xFF));
                            const int dr = std::abs(static_cast<int>((px >> 16) & 0xFF) - static_cast<int>((prev_row[x] >> 16) & 0xFF));
                            if (db + dg + dr > 6) ++chg;
                        }
                        prev_row[x] = px;
                    }
                }
                ctx->Unmap(probe_tex[rd_slot], 0);
                have_prev = true;
                recs[pending_rec_idx[rd_slot]].hash = h;
                recs[pending_rec_idx[rd_slot]].px_changed = chg;
            }
        }
        if (mid_captured && mid_tex) {
            D3D11_MAPPED_SUBRESOURCE mmp{};
            if (SUCCEEDED(ctx->Map(mid_tex, 0, D3D11_MAP_READ, 0, &mmp)) && mmp.pData) {
                mid_shot_ram.resize(static_cast<size_t>(mid_w) * static_cast<size_t>(mid_h) * 4u);
                for (int y = 0; y < mid_h; ++y) {
                    std::memcpy(
                        mid_shot_ram.data() + static_cast<size_t>(y) * static_cast<size_t>(mid_w) * 4u,
                        reinterpret_cast<const uint8_t*>(mmp.pData) + static_cast<size_t>(y) * mmp.RowPitch,
                        static_cast<size_t>(mid_w) * 4u
                    );
                }
                ctx->Unmap(mid_tex, 0);
            }
        }

        // Release D3D11/DXGI IMMEDIATELY before any file I/O!
        if (mid_tex) mid_tex->Release();
        for (int k = 0; k < 3; ++k) { if (probe_tex[k]) probe_tex[k]->Release(); }
        if (dupl) dupl->Release();
        if (output1) output1->Release();
        if (output) output->Release();
        if (adapter) adapter->Release();
        if (dxgi_dev) dxgi_dev->Release();
        ctx->Release();
        dev->Release();

        // Save mid-run screenshot if captured
        if (!mid_shot_ram.empty() && mid_w > 0 && mid_h > 0) {
            a->stats.mid_shot_saved = write_bmp_24(a->mid_bmp_path.c_str(), mid_shot_ram.data(), mid_w, mid_h, mid_w * 4);
        }

        // Compute true visual-output FPS & frame-time percentiles from pixel-unique ROI updates!
        // Skip first 150ms warmup so tool-switch / gesture start doesn't pollute steady-state FPS
        std::vector<double> pres_dts;
        std::vector<double> acq_dts;
        uint64_t prev_pres = 0, prev_acq = 0;
        uint64_t first_uniq_pres = 0, last_uniq_pres = 0;
        uint32_t uniq_cnt = 0;
        uint32_t le_8_5 = 0, le_12 = 0, gt_16_7 = 0;

        for (const auto& r : recs) {
            if (!r.is_present) continue;
            const double t_rel = qpc_diff_ms(r.acq_qpc, t_start_q);
            if (t_rel < 150.0) continue;
            // Count frame as visually unique if actual ROI pixels changed (or >=8 px), or if skip_pixel_copy
            if (a->skip_pixel_copy ? (r.dirty_hit != 0u) : (r.px_changed >= 8u)) {
                ++uniq_cnt;
                if (first_uniq_pres == 0) first_uniq_pres = r.pres_qpc;
                last_uniq_pres = r.pres_qpc;
                if (prev_pres != 0 && r.pres_qpc > prev_pres) {
                    const double dt = qpc_diff_ms(r.pres_qpc, prev_pres);
                    pres_dts.push_back(dt);
                    if (dt <= 8.5)  ++le_8_5;
                    if (dt <= 12.0) ++le_12;
                    if (dt > 16.7)  ++gt_16_7;
                }
                if (prev_acq != 0 && r.acq_qpc > prev_acq) {
                    acq_dts.push_back(qpc_diff_ms(r.acq_qpc, prev_acq));
                }
                prev_pres = r.pres_qpc;
                prev_acq  = r.acq_qpc;
            }
        }

        a->stats.roi_unique_frames = uniq_cnt;
        if (uniq_cnt >= 2 && last_uniq_pres > first_uniq_pres) {
            a->stats.elapsed_sec = qpc_diff_ms(last_uniq_pres, first_uniq_pres) / 1000.0;
            if (a->stats.elapsed_sec > 0.05) {
                a->stats.visual_fps = static_cast<double>(uniq_cnt - 1u) / a->stats.elapsed_sec;
            }
        }
        if (!pres_dts.empty()) {
            std::sort(pres_dts.begin(), pres_dts.end());
            a->stats.pres_p50_ms   = pct_val(pres_dts, 0.50);
            a->stats.pres_p90_ms   = pct_val(pres_dts, 0.90);
            a->stats.pres_p95_ms   = pct_val(pres_dts, 0.95);
            a->stats.pres_p99_ms   = pct_val(pres_dts, 0.99);
            a->stats.pres_max_ms   = pres_dts.back();
            a->stats.pct_le_8_5ms  = (100.0 * le_8_5)  / static_cast<double>(pres_dts.size());
            a->stats.pct_le_12ms   = (100.0 * le_12)   / static_cast<double>(pres_dts.size());
            a->stats.pct_gt_16_7ms = (100.0 * gt_16_7) / static_cast<double>(pres_dts.size());
        }
        if (!acq_dts.empty()) {
            std::sort(acq_dts.begin(), acq_dts.end());
            a->stats.acq_p50_ms = pct_val(acq_dts, 0.50);
            a->stats.acq_p90_ms = pct_val(acq_dts, 0.90);
        }

        // Write per-frame CSV trace
        if (!a->csv_path.empty() && !recs.empty()) {
            paths::ensure_log_dir();
        CreateDirectoryW(out_dir(), nullptr);
            FILE* f = nullptr;
            if (fopen_s(&f, a->csv_path.c_str(), "wb") == 0 && f) {
                std::fprintf(f, "idx,t_ms,pres_dt_ms,acq_dt_ms,is_pres,accum,dirty_hit,px_chg,hash\n");
                uint64_t lp = 0, la = 0;
                const size_t lim = std::min<size_t>(recs.size(), 600u);
                for (size_t i = 0; i < lim; ++i) {
                    const auto& r = recs[i];
                    const double pdt = (lp && r.pres_qpc > lp) ? qpc_diff_ms(r.pres_qpc, lp) : 0.0;
                    const double adt = (la && r.acq_qpc > la)  ? qpc_diff_ms(r.acq_qpc, la)  : 0.0;
                    std::fprintf(f, "%zu,%.2f,%.2f,%.2f,%u,%u,%u,%u,%016llX\n",
                        i, qpc_diff_ms(r.acq_qpc, t_start_q), pdt, adt,
                        static_cast<unsigned>(r.is_present), r.accum,
                        static_cast<unsigned>(r.dirty_hit), r.px_changed,
                        static_cast<unsigned long long>(r.hash));
                    if (r.is_present && r.px_changed >= 8u) { lp = r.pres_qpc; la = r.acq_qpc; }
                }
                std::fclose(f);
            }
        }
        return 0;
    }

    // ---- High-Precision SendInput Helpers ----
    static void send_mouse_abs(int sx, int sy, DWORD extra_flags = 0, DWORD mouse_data = 0) noexcept {
        const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int vw = std::max(1, GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const int vh = std::max(1, GetSystemMetrics(SM_CYVIRTUALSCREEN));
        const LONG nx = static_cast<LONG>(((static_cast<int64_t>(sx - vx) * 65535LL) + (vw / 2)) / std::max(1, vw - 1));
        const LONG ny = static_cast<LONG>(((static_cast<int64_t>(sy - vy) * 65535LL) + (vh / 2)) / std::max(1, vh - 1));
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dx = nx;
        in.mi.dy = ny;
        in.mi.mouseData = mouse_data;
        in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | extra_flags;
        SendInput(1, &in, sizeof(in));
    }

    static void send_mouse_btn(DWORD flags, DWORD mouse_data = 0) noexcept {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.mouseData = mouse_data;
        in.mi.dwFlags = flags;
        SendInput(1, &in, sizeof(in));
    }

    static void send_key_vk(WORD vk, bool down) noexcept {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = down ? 0u : KEYEVENTF_KEYUP;
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
            vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
            vk == VK_INSERT || vk == VK_DELETE) {
            in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        }
        SendInput(1, &in, sizeof(in));
    }

    static void focus_csp(HWND hwnd) noexcept {
        if (!hwnd || !IsWindow(hwnd)) return;
        if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
        // If another app holds foreground, Alt tap unlocks SetForegroundWindow cleanly
        if (GetForegroundWindow() != hwnd) {
            send_key_vk(VK_MENU, true);
            send_key_vk(VK_MENU, false);
            SetForegroundWindow(hwnd);
            BringWindowToTop(hwnd);
            Sleep(120);
        }
    }

    static void write_result_atomic(const std::string& text) noexcept {
        FILE* f = nullptr;
        if (fopen_s(&f, paths::autobench_res_tmp_u8(), "wb") == 0 && f) {
            std::fwrite(text.data(), 1, text.size(), f);
            std::fclose(f);
            MoveFileExW(res_tmp_path(), res_path(), MOVEFILE_REPLACE_EXISTING);
        }
    }

    void handle_command(const std::string& cmd_line) noexcept {
        std::string out;
        char tok[8][256]{};
        int nt = 0;
        {
            const char* p = cmd_line.c_str();
            while (*p && nt < 8) {
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
                if (!*p) break;
                int k = 0;
                while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && k < 255) {
                    tok[nt][k++] = *p++;
                }
                tok[nt][k] = '\0';
                ++nt;
            }
        }
        if (nt == 0) {
            write_result_atomic("ERR empty command\n");
            return;
        }

        const HWND main_h   = cbs_.get_main_hwnd   ? cbs_.get_main_hwnd()   : nullptr;
        const HWND canvas_h = cbs_.get_canvas_hwnd ? cbs_.get_canvas_hwnd() : main_h;
        const HWND target_h = (main_h && IsWindow(main_h)) ? main_h : canvas_h;
        RECT win_rc{ 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
        if (target_h && IsWindow(target_h)) {
            GetWindowRect(target_h, &win_rc);
        }

        // Default canvas ROI (client offset inside CSP main window)
        RECT cli_scr = win_rc;
        if (target_h && IsWindow(target_h)) {
            RECT cr{};
            GetClientRect(target_h, &cr);
            POINT tl{ cr.left, cr.top }, br{ cr.right, cr.bottom };
            ClientToScreen(target_h, &tl);
            ClientToScreen(target_h, &br);
            cli_scr = RECT{ tl.x, tl.y, br.x, br.y };
        }
        RECT tl_rc{};
        bool has_tl = false;
        if (cbs_.get_timeline_rect) cbs_.get_timeline_rect(&tl_rc, &has_tl);

        // Compute smart default canvas viewport rect (left of palettes/right edge, above timeline)
        const int cw = cli_scr.right - cli_scr.left;
        const int ch = cli_scr.bottom - cli_scr.top;
        RECT canvas_roi{
            cli_scr.left + std::max<int>(530, cw / 6),
            cli_scr.top  + 120,
            cli_scr.right - 20,
            has_tl ? std::max<int>(static_cast<int>(cli_scr.top) + 300, static_cast<int>(cli_scr.top + tl_rc.top - 30))
                   : static_cast<int>(cli_scr.bottom - std::max<int>(420, ch / 4))
        };

        if (std::strcmp(tok[0], "inspect") == 0) {
            char buf[2048]{};
            wchar_t wtitle[512]{};
            if (target_h) GetWindowTextW(target_h, wtitle, 512);
            char title_u8[512]{};
            WideCharToMultiByte(CP_UTF8, 0, wtitle, -1, title_u8, sizeof(title_u8), nullptr, nullptr);
            HWND fg = GetForegroundWindow();
            wchar_t fgw[256]{};
            if (fg) GetWindowTextW(fg, fgw, 256);
            char fg_u8[256]{};
            WideCharToMultiByte(CP_UTF8, 0, fgw, -1, fg_u8, sizeof(fg_u8), nullptr, nullptr);
            char stat_buf[1024]{};
            if (cbs_.get_status_summary) cbs_.get_status_summary(stat_buf, sizeof(stat_buf));
            std::snprintf(buf, sizeof(buf),
                "OK inspect\n"
                "main_hwnd=0x%llX canvas_hwnd=0x%llX title=%s\n"
                "fg_hwnd=0x%llX fg_title=%s\n"
                "win_scr=%d,%d,%d,%d (%dx%d)\n"
                "cli_scr=%d,%d,%d,%d (%dx%d)\n"
                "canvas_roi=%d,%d,%d,%d (%dx%d)\n"
                "timeline_cli=%d (%d,%d,%d,%d)\n"
                "vscreen=%d,%d,%dx%d\n"
                "%s\n",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(main_h)),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(canvas_h)),
                title_u8,
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fg)),
                fg_u8,
                win_rc.left, win_rc.top, win_rc.right, win_rc.bottom, win_rc.right - win_rc.left, win_rc.bottom - win_rc.top,
                cli_scr.left, cli_scr.top, cli_scr.right, cli_scr.bottom, cw, ch,
                canvas_roi.left, canvas_roi.top, canvas_roi.right, canvas_roi.bottom,
                canvas_roi.right - canvas_roi.left, canvas_roi.bottom - canvas_roi.top,
                has_tl ? 1 : 0, tl_rc.left, tl_rc.top, tl_rc.right, tl_rc.bottom,
                GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
                GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_CYVIRTUALSCREEN),
                stat_buf
            );
            write_result_atomic(buf);
            return;
        }

        if (std::strcmp(tok[0], "screenshot") == 0) {
            const char* name = (nt >= 2) ? tok[1] : "snap";
            const int scale_div = (nt >= 3) ? std::clamp(std::atoi(tok[2]), 1, 4) : 2;
            char bmp_path[512]{};
            std::snprintf(bmp_path, sizeof(bmp_path), "%s\\%s.bmp", paths::autobench_out_dir_u8(), name);
            focus_csp(target_h);
            Sleep(80);
            const bool ok = capture_gdi_screenshot(win_rc, bmp_path, scale_div);
            char resp[768]{};
            std::snprintf(resp, sizeof(resp), "%s screenshot path=%s scale=1/%d win=%dx%d\n",
                          ok ? "OK" : "ERR", bmp_path, scale_div,
                          win_rc.right - win_rc.left, win_rc.bottom - win_rc.top);
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "open_perf_test") == 0) {
            const std::wstring clip_path = resolve_bench_clip();
            if (clip_path.empty() || GetFileAttributesW(clip_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                write_result_atomic("ERR open_perf_test: set CSP_TURBO_BENCH_CLIP to an existing .clip file\n");
                return;
            }
            focus_csp(target_h);
            HINSTANCE hi = ShellExecuteW(target_h, L"open", clip_path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            const uintptr_t rc = reinterpret_cast<uintptr_t>(hi);
            char resp[256]{};
            std::snprintf(resp, sizeof(resp), "%s open_perf_test rc=%llu\n", (rc > 32) ? "OK" : "ERR",
                          static_cast<unsigned long long>(rc));
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "set") == 0 && nt >= 3) {
            char resp[256]{};
            if (cbs_.set_toggle) {
                cbs_.set_toggle(tok[1], std::atoi(tok[2]), resp, sizeof(resp));
            } else {
                std::snprintf(resp, sizeof(resp), "ERR no set_toggle callback");
            }
            std::string s = std::string(resp) + "\n";
            write_result_atomic(s);
            return;
        }

        if (std::strcmp(tok[0], "click") == 0 && nt >= 3) {
            const int sx = std::atoi(tok[1]);
            const int sy = std::atoi(tok[2]);
            focus_csp(target_h);
            send_mouse_abs(sx, sy);
            Sleep(30);
            send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
            Sleep(35);
            send_mouse_btn(MOUSEEVENTF_LEFTUP);
            Sleep(50);
            char resp[128]{};
            std::snprintf(resp, sizeof(resp), "OK click %d %d\n", sx, sy);
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "send_key") == 0 && nt >= 2) {
            const WORD vk = static_cast<WORD>(std::strtoul(tok[1], nullptr, 0));
            bool ctrl = false, shift = false, alt = false;
            for (int i = 2; i < nt; ++i) {
                if (std::strcmp(tok[i], "ctrl") == 0)  ctrl = true;
                if (std::strcmp(tok[i], "shift") == 0) shift = true;
                if (std::strcmp(tok[i], "alt") == 0)   alt = true;
            }
            focus_csp(target_h);
            if (ctrl)  send_key_vk(VK_CONTROL, true);
            if (shift) send_key_vk(VK_SHIFT, true);
            if (alt)   send_key_vk(VK_MENU, true);
            Sleep(20);
            send_key_vk(vk, true);
            Sleep(30);
            send_key_vk(vk, false);
            Sleep(20);
            if (alt)   send_key_vk(VK_MENU, false);
            if (shift) send_key_vk(VK_SHIFT, false);
            if (ctrl)  send_key_vk(VK_CONTROL, false);
            char resp[128]{};
            std::snprintf(resp, sizeof(resp), "OK send_key vk=0x%X ctrl=%d shift=%d alt=%d\n", vk, ctrl, shift, alt);
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "test_present_modes") == 0) {
            // Comprehensive ZERO-DUPL hardware cadence matrix (all at THREAD_PRIORITY_HIGHEST):
            // Proves true DWM / RTX 5070 scanout cadence without IDXGIOutputDuplication observer distortion!
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            timeBeginPeriod(1);
            std::string rep = "OK test_present_modes\n";
            char ln[768]{};

            // 0. Inspect CSP's exact window geometry, style, monitor placement, and child HWNDs
            if (target_h) {
                RECT ext_rc{};
                static auto fn_gwa = []() noexcept {
                    HMODULE hm = LoadLibraryW(L"dwmapi.dll");
                    return hm ? reinterpret_cast<HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD)>(
                        GetProcAddress(hm, "DwmGetWindowAttribute")) : nullptr;
                }();
                HRESULT hr_ext = fn_gwa ? fn_gwa(target_h, DWMWA_EXTENDED_FRAME_BOUNDS, &ext_rc, sizeof(ext_rc)) : E_FAIL;
                HMONITOR hmon = MonitorFromWindow(target_h, MONITOR_DEFAULTTONEAREST);
                MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
                GetMonitorInfoW(hmon, &mi);
                int vis_children = 0;
                EnumChildWindows(target_h, [](HWND ch, LPARAM lp) -> BOOL {
                    if (IsWindowVisible(ch)) (*reinterpret_cast<int*>(lp))++;
                    return TRUE;
                }, reinterpret_cast<LPARAM>(&vis_children));
                std::snprintf(ln, sizeof(ln),
                    "0_csp_win: zoomed=%d style=0x%08X ex=0x%08X vis_child=%d win=%ld,%ld,%ld,%ld ext(0x%X)=%ld,%ld,%ld,%ld mon=%ld,%ld,%ld,%ld work=%ld,%ld,%ld,%ld\n",
                    IsZoomed(target_h) ? 1 : 0,
                    static_cast<unsigned>(GetWindowLongW(target_h, GWL_STYLE)),
                    static_cast<unsigned>(GetWindowLongW(target_h, GWL_EXSTYLE)),
                    vis_children,
                    win_rc.left, win_rc.top, win_rc.right, win_rc.bottom,
                    static_cast<unsigned>(hr_ext), ext_rc.left, ext_rc.top, ext_rc.right, ext_rc.bottom,
                    mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom,
                    mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom);
                rep += ln;
            }

            HMODULE h11 = LoadLibraryW(L"d3d11.dll");
            HMODULE hdc = LoadLibraryW(L"dcomp.dll");
            HMODULE hdw = LoadLibraryW(L"dwmapi.dll");
            auto fn_dev = h11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice")) : nullptr;
            auto fn_dc  = hdc ? reinterpret_cast<HRESULT(WINAPI*)(IDXGIDevice*, REFIID, void**)>(GetProcAddress(hdc, "DCompositionCreateDevice")) : nullptr;
            auto fn_fl  = hdw ? reinterpret_cast<HRESULT(WINAPI*)()>(GetProcAddress(hdw, "DwmFlush")) : nullptr;

            ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
            IDXGIDevice* ddev = nullptr; IDXGIAdapter* adap = nullptr; IDXGIFactory2* fac = nullptr; IDXGIOutput* out0 = nullptr;
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
            HRESULT hr = fn_dev ? fn_dev(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx) : E_FAIL;
            if (SUCCEEDED(hr)) hr = dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&ddev));
            if (SUCCEEDED(hr)) hr = ddev->GetAdapter(&adap);
            if (SUCCEEDED(hr)) hr = adap->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac));
            if (SUCCEEDED(hr)) hr = adap->EnumOutputs(0, &out0);

            // 1. WaitForVBlank
            if (out0) {
                std::vector<double> dts; dts.reserve(165);
                out0->WaitForVBlank();
                uint64_t prev = qpc_now(), t0 = prev;
                for (int i = 0; i < 165; ++i) {
                    out0->WaitForVBlank();
                    uint64_t now = qpc_now();
                    dts.push_back(qpc_diff_ms(now, prev));
                    prev = now;
                }
                double s = qpc_diff_ms(prev, t0) / 1000.0;
                std::sort(dts.begin(), dts.end());
                std::snprintf(ln, sizeof(ln), "1_vblank           : avg=%.1fHz p50=%.2fms p90=%.2fms p99=%.2fms max=%.2fms\n",
                    165.0 / std::max(0.01, s), pct_val(dts, 0.50), pct_val(dts, 0.90), pct_val(dts, 0.99), dts.back());
                rep += ln;
            }

            // 2. DwmFlush
            if (fn_fl) {
                DWM_TIMING_INFO dt0{}, dt1{};
                const bool ok0 = query_dwm_timing(dt0);
                std::vector<double> dts; dts.reserve(165);
                fn_fl();
                uint64_t prev = qpc_now(), t0 = prev;
                for (int i = 0; i < 165; ++i) {
                    fn_fl();
                    uint64_t now = qpc_now();
                    dts.push_back(qpc_diff_ms(now, prev));
                    prev = now;
                }
                const bool ok1 = query_dwm_timing(dt1);
                double s = qpc_diff_ms(prev, t0) / 1000.0;
                std::sort(dts.begin(), dts.end());
                std::snprintf(ln, sizeof(ln),
                    "2_dwmflush         : avg=%.1fHz p50=%.2fms p90=%.2fms p99=%.2fms max=%.2fms | ti(%d,%d dRef=%llu dFrm=%llu dCmp=%u/%u)\n",
                    165.0 / std::max(0.01, s), pct_val(dts, 0.50), pct_val(dts, 0.90), pct_val(dts, 0.99), dts.back(),
                    ok0 ? 1 : 0, ok1 ? 1 : 0,
                    static_cast<unsigned long long>(dt1.cRefresh - dt0.cRefresh),
                    static_cast<unsigned long long>(dt1.cFrame - dt0.cFrame),
                    dt1.rateCompose.uiNumerator, dt1.rateCompose.uiDenominator);
                rep += ln;
            }

            auto run_sc_test = [&](const char* label, int wx, int wy, int ww, int wh,
                                   bool use_dcomp, UINT sync_int, bool allow_tear, bool waitable,
                                   bool with_upload, bool pace_vblank) {
                WNDCLASSW wc{}; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = L"CSPTurboModeTest";
                RegisterClassW(&wc);
                HWND tw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"ModeTest",
                    WS_POPUP | WS_VISIBLE, wx, wy, ww, wh, nullptr, nullptr, wc.hInstance, nullptr);
                if (!tw || !fac) return;
                IDXGISwapChain1* sc = nullptr; IDXGISwapChain2* sc2 = nullptr; HANDLE h_wait = nullptr;
                IDCompositionDevice* dcomp = nullptr; IDCompositionTarget* tgt = nullptr; IDCompositionVisual* vis = nullptr;
                ID3D11Texture2D* mirror = nullptr; ID3D11Texture2D* stage[3]{};

                DXGI_SWAP_CHAIN_DESC1 sd{};
                sd.Width = static_cast<UINT>(ww); sd.Height = static_cast<UINT>(wh);
                sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                sd.BufferCount = 3; sd.Scaling = DXGI_SCALING_STRETCH;
                sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                sd.AlphaMode = use_dcomp ? DXGI_ALPHA_MODE_IGNORE : DXGI_ALPHA_MODE_UNSPECIFIED;
                sd.Flags = (allow_tear ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u) |
                           (waitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u);
                HRESULT lhr = use_dcomp
                    ? fac->CreateSwapChainForComposition(dev, &sd, nullptr, &sc)
                    : fac->CreateSwapChainForHwnd(dev, tw, &sd, nullptr, nullptr, &sc);
                if (SUCCEEDED(lhr) && waitable) {
                    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain2), reinterpret_cast<void**>(&sc2))) && sc2) {
                        sc2->SetMaximumFrameLatency(1);
                        h_wait = sc2->GetFrameLatencyWaitableObject();
                    }
                }
                if (SUCCEEDED(lhr) && use_dcomp && fn_dc) {
                    lhr = fn_dc(ddev, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcomp));
                    if (SUCCEEDED(lhr)) lhr = dcomp->CreateTargetForHwnd(tw, FALSE, &tgt);
                    if (SUCCEEDED(lhr)) lhr = dcomp->CreateVisual(&vis);
                    if (SUCCEEDED(lhr)) { vis->SetContent(sc); tgt->SetRoot(vis); lhr = dcomp->Commit(); }
                }
                if (SUCCEEDED(lhr) && with_upload) {
                    D3D11_TEXTURE2D_DESC md{};
                    md.Width = static_cast<UINT>(ww); md.Height = static_cast<UINT>(wh);
                    md.MipLevels = 1; md.ArraySize = 1; md.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    md.SampleDesc.Count = 1; md.Usage = D3D11_USAGE_DEFAULT;
                    md.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    md.MiscFlags = D3D11_RESOURCE_MISC_GDI_COMPATIBLE;
                    dev->CreateTexture2D(&md, nullptr, &mirror);
                    D3D11_TEXTURE2D_DESC std{};
                    std.Width = static_cast<UINT>(ww); std.Height = static_cast<UINT>(wh);
                    std.MipLevels = 1; std.ArraySize = 1; std.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    std.SampleDesc.Count = 1; std.Usage = D3D11_USAGE_STAGING;
                    std.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                    for (int k = 0; k < 3; ++k) dev->CreateTexture2D(&std, nullptr, &stage[k]);
                }

                uint32_t n_pres = 0;
                DXGI_FRAME_STATISTICS fs0{}, fs1{};
                bool got_fs0 = false;
                DCOMPOSITION_FRAME_STATISTICS dc_fs{};
                std::vector<double> pres_dts; pres_dts.reserve(300);
                double tot_s = 0.0;
                if (SUCCEEDED(lhr)) {
                    const uint64_t t0 = qpc_now();
                    uint64_t prev_p = t0;
                    const uint64_t step = qpc_freq() / 165ULL;
                    uint64_t next_q = t0;
                    while (qpc_diff_ms(qpc_now(), t0) < 1200.0) {
                        MSG tm{};
                        while (PeekMessageW(&tm, tw, 0, 0, PM_REMOVE)) DispatchMessageW(&tm);
                        if (h_wait) {
                            WaitForSingleObject(h_wait, 100);
                        }
                        ID3D11Texture2D* bb = nullptr;
                        if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) && bb) {
                            if (with_upload && mirror && stage[n_pres % 3]) {
                                const int uw = std::min(ww, 2841);
                                const int uh = std::min(wh, 1382);
                                ID3D11Texture2D* st = stage[n_pres % 3];
                                D3D11_MAPPED_SUBRESOURCE mr{};
                                if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_WRITE, 0, &mr)) && mr.pData) {
                                    const uint8_t pat = static_cast<uint8_t>((n_pres * 29u) & 255u);
                                    for (int row = 0; row < uh; row += 16) {
                                        std::memset(static_cast<uint8_t*>(mr.pData) + static_cast<size_t>(row) * mr.RowPitch, pat, static_cast<size_t>(uw) * 4u);
                                    }
                                    ctx->Unmap(st, 0);
                                }
                                D3D11_BOX bx{ 0, 0, 0, static_cast<UINT>(uw), static_cast<UINT>(uh), 1 };
                                ctx->CopySubresourceRegion(mirror, 0, 0, 0, 0, st, 0, &bx);
                                ctx->CopyResource(bb, mirror);
                            } else {
                                ID3D11RenderTargetView* rtv = nullptr;
                                if (SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)) && rtv) {
                                    const float col[4] = { ((n_pres * 23u) & 255u) / 255.0f, ((n_pres * 61u) & 255u) / 255.0f, 0.5f, 1.0f };
                                    ctx->ClearRenderTargetView(rtv, col);
                                    rtv->Release();
                                }
                            }
                            bb->Release();
                        }
                        DXGI_PRESENT_PARAMETERS pp{};
                        const UINT pflags = (allow_tear && sync_int == 0) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
                        sc->Present1(sync_int, pflags, &pp);
                        if (pace_vblank && out0) {
                            out0->WaitForVBlank();
                        } else if (sync_int == 0 && !h_wait) {
                            next_q += step;
                            const uint64_t np = qpc_now();
                            if (next_q < np) next_q = np;
                            sleep_until_qpc(next_q);
                        }
                        const uint64_t now_p = qpc_now();
                        if (n_pres > 5) pres_dts.push_back(qpc_diff_ms(now_p, prev_p));
                        prev_p = now_p;
                        if (!got_fs0 && n_pres >= 15 && SUCCEEDED(sc->GetFrameStatistics(&fs0)) && fs0.PresentRefreshCount > 0) {
                            got_fs0 = true;
                        }
                        ++n_pres;
                    }
                    tot_s = qpc_diff_ms(qpc_now(), t0) / 1000.0;
                    sc->GetFrameStatistics(&fs1);
                    if (dcomp) dcomp->GetFrameStatistics(&dc_fs);
                }
                std::sort(pres_dts.begin(), pres_dts.end());
                const uint32_t dpCnt = got_fs0 ? (fs1.PresentCount - fs0.PresentCount) : 0u;
                const uint32_t dpRef = got_fs0 ? (fs1.PresentRefreshCount - fs0.PresentRefreshCount) : 0u;
                const double dc_hz = (dc_fs.currentCompositionRate.Denominator > 0)
                    ? static_cast<double>(dc_fs.currentCompositionRate.Numerator) / static_cast<double>(dc_fs.currentCompositionRate.Denominator)
                    : 0.0;
                std::snprintf(ln, sizeof(ln),
                    "%s: hr=0x%08X avg=%.1ffps p50=%.2fms p90=%.2fms p99=%.2fms max=%.2fms | fs(dpCnt=%u dpRef=%u) dcHz=%.1f\n",
                    label, static_cast<unsigned>(lhr),
                    (tot_s > 0.01 ? static_cast<double>(n_pres) / tot_s : 0.0),
                    pct_val(pres_dts, 0.50), pct_val(pres_dts, 0.90), pct_val(pres_dts, 0.99),
                    pres_dts.empty() ? 0.0 : pres_dts.back(),
                    dpCnt, dpRef, dc_hz);
                rep += ln;
                for (int k = 0; k < 3; ++k) if (stage[k]) stage[k]->Release();
                if (mirror) mirror->Release();
                if (h_wait) CloseHandle(h_wait);
                if (sc2) sc2->Release();
                if (tgt) { tgt->SetRoot(nullptr); if (dcomp) dcomp->Commit(); tgt->Release(); }
                if (vis) vis->Release();
                if (dcomp) dcomp->Release();
                if (sc) sc->Release();
                DestroyWindow(tw);
            };

            const int cw = std::max(320, static_cast<int>(cli_scr.right - cli_scr.left));
            const int ch = std::max(128, static_cast<int>(cli_scr.bottom - cli_scr.top));
            const int ww = std::max(320, static_cast<int>(win_rc.right - win_rc.left));
            const int wh = std::max(128, static_cast<int>(win_rc.bottom - win_rc.top));

            run_sc_test("3_dcomp_320_s1     ", 1200, 600, 320, 128, true,  1, false, false, false, false);
            run_sc_test("4_dcomp_full_s1    ", cli_scr.left, cli_scr.top, cw, ch, true,  1, false, false, false, false);
            run_sc_test("5_dcomp_overhang_s1", win_rc.left, win_rc.top, ww, wh, true,  1, false, false, false, false);
            run_sc_test("6_dcomp_upload_s1  ", cli_scr.left, cli_scr.top, cw, ch, true,  1, false, false, true,  false);
            run_sc_test("7_hwnd_full_s1     ", cli_scr.left, cli_scr.top, cw, ch, false, 1, false, false, false, false);
            run_sc_test("8_hwnd_full_wait_s1", cli_scr.left, cli_scr.top, cw, ch, false, 1, false, true,  false, false);
            run_sc_test("9_hwnd_full_tear   ", cli_scr.left, cli_scr.top, cw, ch, false, 0, true,  false, false, true);
            run_sc_test("A_dcomp_full_s0    ", cli_scr.left, cli_scr.top, cw, ch, true,  0, false, false, true,  false);

            if (out0) out0->Release();
            if (fac) fac->Release();
            if (adap) adap->Release();
            if (ddev) ddev->Release();
            if (ctx) ctx->Release();
            if (dev) dev->Release();
            timeEndPeriod(1);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            write_result_atomic(rep);
            return;
        }

        if (std::strcmp(tok[0], "test_dwm_hz") == 0) {
            static auto fn_flush = []() noexcept {
                HMODULE hm = LoadLibraryW(L"dwmapi.dll");
                return hm ? reinterpret_cast<HRESULT(WINAPI*)()>(GetProcAddress(hm, "DwmFlush")) : nullptr;
            }();
            if (!fn_flush) { write_result_atomic("ERR no DwmFlush\n"); return; }
            const uint32_t n_fl = (nt >= 2) ? static_cast<uint32_t>(std::clamp(std::atoi(tok[1]), 20, 500)) : 200u;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            std::vector<double> dts;
            dts.reserve(n_fl);
            fn_flush();
            uint64_t prev = qpc_now();
            const uint64_t t0 = prev;
            for (uint32_t i = 0; i < n_fl; ++i) {
                fn_flush();
                const uint64_t now = qpc_now();
                dts.push_back(qpc_diff_ms(now, prev));
                prev = now;
            }
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const double tot_s = qpc_diff_ms(prev, t0) / 1000.0;
            std::sort(dts.begin(), dts.end());
            char resp[512]{};
            std::snprintf(resp, sizeof(resp),
                "OK test_dwm_hz n=%u elapsed=%.3fs avg_hz=%.1f p50=%.2fms p90=%.2fms p99=%.2fms max=%.2fms\n",
                n_fl, tot_s, (tot_s > 0.01 ? n_fl / tot_s : 0.0),
                pct_val(dts, 0.50), pct_val(dts, 0.90), pct_val(dts, 0.99), dts.back());
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "test_dupl_165hz") == 0) {
            // Sanity test: verify DWM + IDXGIOutputDuplication refresh rate with a clean 165Hz
            // D3D11/DComp flip window (with_cursor=0/1, dur_ms, skip_copy=0/1)!
            const int with_cursor = (nt >= 2) ? std::atoi(tok[1]) : 0;
            const uint32_t dur_ms = (nt >= 3) ? static_cast<uint32_t>(std::clamp(std::atoi(tok[2]), 500, 5000)) : 1500u;
            const bool skip_copy  = (nt >= 4 && std::atoi(tok[3]) != 0);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            WNDCLASSW wc{};
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"CSPTurboDuplSanity165";
            RegisterClassW(&wc);
            HWND tw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Sanity165",
                                      WS_POPUP | WS_VISIBLE, 1200, 600, 320, 128, nullptr, nullptr, wc.hInstance, nullptr);
            if (!tw) {
                write_result_atomic("ERR CreateWindowExW failed\n");
                return;
            }
            HMODULE h11 = LoadLibraryW(L"d3d11.dll");
            HMODULE hdc = LoadLibraryW(L"dcomp.dll");
            auto fn_dev = h11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(h11, "D3D11CreateDevice")) : nullptr;
            auto fn_dc  = hdc ? reinterpret_cast<HRESULT(WINAPI*)(IDXGIDevice*, REFIID, void**)>(GetProcAddress(hdc, "DCompositionCreateDevice")) : nullptr;
            ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
            IDXGIDevice* ddev = nullptr; IDXGIAdapter* adap = nullptr; IDXGIFactory2* fac = nullptr;
            IDXGISwapChain1* sc = nullptr; IDCompositionDevice* dcomp = nullptr;
            IDCompositionTarget* tgt = nullptr; IDCompositionVisual* vis = nullptr;
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
            HRESULT hr = (fn_dev && fn_dc) ? fn_dev(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 2, D3D11_SDK_VERSION, &dev, &fl, &ctx) : E_FAIL;
            if (SUCCEEDED(hr)) hr = dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&ddev));
            if (SUCCEEDED(hr)) hr = ddev->GetAdapter(&adap);
            if (SUCCEEDED(hr)) hr = adap->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&fac));
            if (SUCCEEDED(hr)) {
                DXGI_SWAP_CHAIN_DESC1 sd{};
                sd.Width = 320; sd.Height = 128; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                sd.BufferCount = 3; sd.Scaling = DXGI_SCALING_STRETCH;
                sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
                hr = fac->CreateSwapChainForComposition(dev, &sd, nullptr, &sc);
            }
            if (SUCCEEDED(hr)) hr = fn_dc(ddev, __uuidof(IDCompositionDevice), reinterpret_cast<void**>(&dcomp));
            if (SUCCEEDED(hr)) hr = dcomp->CreateTargetForHwnd(tw, FALSE, &tgt);
            if (SUCCEEDED(hr)) hr = dcomp->CreateVisual(&vis);
            if (SUCCEEDED(hr)) { vis->SetContent(sc); tgt->SetRoot(vis); hr = dcomp->Commit(); }

            DuplThreadArgs da{};
            da.roi_scr = RECT{ 1200, 600, 1520, 728 };
            da.win_scr = da.roi_scr;
            da.skip_pixel_copy = skip_copy;
            std::string sanity_csv = std::string(paths::autobench_out_dir_u8()) +
                (skip_copy ? "\\sanity165_nocopy_dxgi.csv"
                           : (with_cursor ? "\\sanity165_cursor_dxgi.csv"
                                          : "\\sanity165_clean_dxgi.csv"));
            da.csv_path = sanity_csv;
            HANDLE h_dupl = nullptr;
            DWM_TIMING_INFO ti0{}, ti1{};
            uint32_t presented = 0;
            DXGI_FRAME_STATISTICS fs0{}, fs1{};
            if (SUCCEEDED(hr)) {
                h_dupl = CreateThread(nullptr, 0, &dupl_capture_thread, &da, 0, nullptr);
                for (int w = 0; w < 200 && !da.ready.load(std::memory_order_acquire); ++w) Sleep(10);
                query_dwm_timing(ti0);
                timeBeginPeriod(1);
                const uint64_t t0 = qpc_now();
                const uint64_t step = qpc_freq() / 165ULL;
                uint64_t next_q = t0;
                uint32_t frame_i = 0;
                while (qpc_diff_ms(qpc_now(), t0) < static_cast<double>(dur_ms)) {
                    MSG tm{};
                    while (PeekMessageW(&tm, tw, 0, 0, PM_REMOVE)) {
                        DispatchMessageW(&tm);
                    }
                    ID3D11Texture2D* bb = nullptr;
                    ID3D11RenderTargetView* rtv = nullptr;
                    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb))) && bb) {
                        if (SUCCEEDED(dev->CreateRenderTargetView(bb, nullptr, &rtv)) && rtv) {
                            const float col[4] = {
                                static_cast<float>((frame_i * 19u) & 255u) / 255.0f,
                                static_cast<float>((frame_i * 47u) & 255u) / 255.0f,
                                static_cast<float>((frame_i * 83u) & 255u) / 255.0f,
                                1.0f
                            };
                            ctx->ClearRenderTargetView(rtv, col);
                            rtv->Release();
                        }
                        bb->Release();
                    }
                    DXGI_PRESENT_PARAMETERS pp{};
                    sc->Present1(0, 0, &pp);
                    if (presented == 0) sc->GetFrameStatistics(&fs0);
                    ++presented;
                    ++frame_i;
                    if (with_cursor) {
                        send_mouse_abs(1360 + static_cast<int>((frame_i & 31u) * 2), 664);
                    }
                    next_q += step;
                    sleep_until_qpc(next_q);
                }
                sc->GetFrameStatistics(&fs1);
                timeEndPeriod(1);
                query_dwm_timing(ti1);
                da.stop.store(true, std::memory_order_release);
                WaitForSingleObject(h_dupl, 4000);
                CloseHandle(h_dupl);
            }
            if (tgt) { tgt->SetRoot(nullptr); if (dcomp) dcomp->Commit(); tgt->Release(); }
            if (vis) vis->Release();
            if (dcomp) dcomp->Release();
            if (sc) sc->Release();
            if (fac) fac->Release();
            if (adap) adap->Release();
            if (ddev) ddev->Release();
            if (ctx) ctx->Release();
            if (dev) dev->Release();
            DestroyWindow(tw);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

            char resp[1024]{};
            const auto& st = da.stats;
            std::snprintf(resp, sizeof(resp),
                "OK test_dupl_165hz hr=0x%08X with_cursor=%d presented=%u\n"
                "fs_delta: pCnt=%u pRef=%u\n"
                "dwm_delta: cRefresh=%llu cFrame=%llu cDisp=%llu cDrop=%llu cMiss=%llu rateRefresh=%u/%u rateComp=%u/%u\n"
                "dupl: acquires=%u dwm_pres=%u cursor_only=%u roi_unique=%u accum_drop=%u\n"
                "visual_fps=%.1f pres_p50=%.2fms(%.1ffps) p90=%.2fms max=%.2fms le_8.5ms=%.1f%%\n",
                static_cast<unsigned>(hr), with_cursor, presented,
                fs1.PresentCount - fs0.PresentCount, fs1.PresentRefreshCount - fs0.PresentRefreshCount,
                static_cast<unsigned long long>(ti1.cRefresh - ti0.cRefresh),
                static_cast<unsigned long long>(ti1.cFrame - ti0.cFrame),
                static_cast<unsigned long long>(ti1.cFramesDisplayed - ti0.cFramesDisplayed),
                static_cast<unsigned long long>(ti1.cFramesDropped - ti0.cFramesDropped),
                static_cast<unsigned long long>(ti1.cFramesMissed - ti0.cFramesMissed),
                ti1.rateRefresh.uiNumerator, ti1.rateRefresh.uiDenominator,
                ti1.rateCompose.uiNumerator, ti1.rateCompose.uiDenominator,
                st.total_acquires, st.dwm_presents, st.cursor_only, st.roi_unique_frames, st.accum_dropped,
                st.visual_fps, st.pres_p50_ms, (st.pres_p50_ms > 0.01 ? 1000.0 / st.pres_p50_ms : 0.0),
                st.pres_p90_ms, st.pres_max_ms, st.pct_le_8_5ms
            );
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "bench") == 0 || std::strcmp(tok[0], "bench_nodupl") == 0 || std::strcmp(tok[0], "profile") == 0) {
            const bool do_profile = (std::strcmp(tok[0], "profile") == 0);
            const bool no_dupl    = (std::strcmp(tok[0], "bench_nodupl") == 0);
            const char* mode = (nt >= 2) ? tok[1] : "pan";
            const char* name = (nt >= 3) ? tok[2] : mode;
            const uint32_t dur_ms  = (nt >= 4) ? static_cast<uint32_t>(std::clamp(std::atoi(tok[3]), 500, 10000)) : 2500u;
            const uint32_t rate_hz = (nt >= 5) ? static_cast<uint32_t>(std::clamp(std::atoi(tok[4]), 60, 1000)) : 330u;

            RECT roi = canvas_roi;
            int cx = (roi.left + roi.right) / 2;
            int cy = (roi.top + roi.bottom) / 2;
            bool is_timeline = (std::strcmp(mode, "timeline_pan") == 0 ||
                                std::strcmp(mode, "timeline_mmb") == 0 ||
                                std::strcmp(mode, "timeline_pan_postmsg") == 0);
            bool is_layer    = (std::strcmp(mode, "layer_scroll") == 0);

            if (is_timeline) {
                if (has_tl) {
                    roi = RECT{ cli_scr.left + tl_rc.left + 200, cli_scr.top + tl_rc.top + 30,
                                cli_scr.left + tl_rc.right - 20, cli_scr.top + tl_rc.bottom - 20 };
                } else {
                    roi = RECT{ cli_scr.left + 750, cli_scr.bottom - 380, cli_scr.right - 20, cli_scr.bottom - 30 };
                }
                cx = (roi.left + roi.right) / 2;
                cy = (roi.top + roi.bottom) / 2;
            } else if (is_layer) {
                // Allow explicit coords tok[5..6] or default far-left docked Layer panel
                if (nt >= 7) {
                    cx = std::atoi(tok[5]);
                    cy = std::atoi(tok[6]);
                    roi = RECT{ cx - 120, cy - 240, cx + 120, cy + 240 };
                } else {
                    roi = RECT{ cli_scr.left + 16, cli_scr.top + 720, cli_scr.left + 260, cli_scr.bottom - 60 };
                    cx = (roi.left + roi.right) / 2;
                    cy = (roi.top + roi.bottom) / 2;
                }
            } else if (nt >= 7) {
                cx = std::atoi(tok[5]);
                cy = std::atoi(tok[6]);
            }

            paths::ensure_log_dir();
        CreateDirectoryW(out_dir(), nullptr);
            focus_csp(target_h);
            Sleep(100);

            // Start 165 Hz DXGI Desktop Duplication capture (unless profiling with SuspendThread!)
            DuplThreadArgs da{};
            da.roi_scr = roi;
            da.win_scr = win_rc;
            char csv_buf[512]{}, mid_buf[512]{}, hs_buf[512]{};
            std::snprintf(csv_buf, sizeof(csv_buf), "%s\\%s_dxgi.csv", paths::autobench_out_dir_u8(), name);
            std::snprintf(mid_buf, sizeof(mid_buf), "%s\\%s_mid.bmp", paths::autobench_out_dir_u8(), name);
            std::snprintf(hs_buf,  sizeof(hs_buf),  "%s\\%s_hotspots.log", paths::autobench_out_dir_u8(), name);
            da.csv_path = csv_buf;
            da.mid_bmp_path = do_profile ? "" : mid_buf;
            da.mid_delay_ms = (dur_ms * 3u) / 8u;

            HANDLE h_dupl = nullptr;
            if (!do_profile && !no_dupl) {
                h_dupl = CreateThread(nullptr, 0, &dupl_capture_thread, &da, 0, nullptr);
                // Wait until DXGI Duplication is initialized and armed
                for (int w = 0; w < 200 && !da.ready.load(std::memory_order_acquire); ++w) Sleep(10);
            } else if (do_profile && cbs_.start_hotspot_burst) {
                const bool any_msg = (nt >= 6 && std::strcmp(tok[5], "any") == 0);
                cbs_.start_hotspot_burst(hs_buf, 600u, dur_ms + 1000u, any_msg);
            }

            timeBeginPeriod(1);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
            DWM_TIMING_INFO dwm_t0{}, dwm_t1{};
            query_dwm_timing(dwm_t0);
            const uint64_t step_qpc = qpc_freq() / static_cast<uint64_t>(rate_hz);
            const uint32_t total_steps = static_cast<uint32_t>((static_cast<uint64_t>(dur_ms) * rate_hz) / 1000ULL);
            constexpr double kTwoPi = 6.28318530717958647692;

            send_mouse_abs(cx, cy);
            Sleep(35);

            if (std::strcmp(mode, "pan") == 0) {
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 2.0 * frac; // 2 full orbits -> returns to exact start!
                    const int tx = cx + static_cast<int>(std::lround(260.0 * std::sin(ang)));
                    const int ty = cy + static_cast<int>(std::lround(140.0 * (1.0 - std::cos(ang))));
                    send_mouse_abs(tx, ty);
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                send_mouse_abs(cx, cy);
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
            } else if (std::strcmp(mode, "zoom") == 0) {
                send_key_vk(VK_CONTROL, true);
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 2.0 * frac; // zooms in & back to 100% original!
                    const int tx = cx + static_cast<int>(std::lround(220.0 * std::sin(ang)));
                    send_mouse_abs(tx, cy);
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                send_mouse_abs(cx, cy);
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
                send_key_vk(VK_CONTROL, false);
            } else if (std::strcmp(mode, "rotate") == 0) {
                send_key_vk(VK_SHIFT, true);
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 1.0 * frac; // rotates out & returns cleanly to 0 deg!
                    const int tx = cx + static_cast<int>(std::lround(240.0 * std::sin(ang)));
                    const int ty = cy + static_cast<int>(std::lround(120.0 * (1.0 - std::cos(ang))));
                    send_mouse_abs(tx, ty);
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                send_mouse_abs(cx, cy);
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
                send_key_vk(VK_SHIFT, false);
            } else if (std::strcmp(mode, "brush") == 0) {
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(15);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 3.0 * frac;
                    const int tx = cx + static_cast<int>(std::lround(320.0 * std::sin(ang)));
                    const int ty = cy + static_cast<int>(std::lround(190.0 * std::sin(ang * 2.0)));
                    send_mouse_abs(tx, ty);
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(60);
            } else if (std::strcmp(mode, "timeline_pan") == 0 || std::strcmp(mode, "timeline_mmb") == 0) {
                const bool use_mmb = (std::strcmp(mode, "timeline_mmb") == 0);
                if (!use_mmb) {
                    send_key_vk(VK_SPACE, true);
                    Sleep(70);
                    send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                } else {
                    send_mouse_btn(MOUSEEVENTF_MIDDLEDOWN);
                }
                Sleep(20);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 2.0 * frac;
                    const int tx = cx + static_cast<int>(std::lround(320.0 * std::sin(ang)));
                    const int ty = cy + static_cast<int>(std::lround(45.0 * std::sin(ang * 2.0)));
                    send_mouse_abs(tx, ty);
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                send_mouse_abs(cx, cy);
                Sleep(15);
                if (!use_mmb) {
                    send_mouse_btn(MOUSEEVENTF_LEFTUP);
                    Sleep(20);
                    send_key_vk(VK_SPACE, false);
                } else {
                    send_mouse_btn(MOUSEEVENTF_MIDDLEUP);
                }
            } else if (std::strcmp(mode, "pan_flick") == 0 || std::strcmp(mode, "pan_flick_postmsg") == 0) {
                // Fast sudden whip flicks, 180-deg hairpin direction reversals & burst-pause-burst!
                // Returns to exact origin (0,0) on release so canvas position is preserved.
                const bool use_pm = (std::strcmp(mode, "pan_flick_postmsg") == 0);
                static constexpr double kWp[][3] = {
                    // { frac_t, norm_x, norm_y }
                    { 0.00,  0.00,  0.00 },
                    { 0.05,  1.00, -0.35 }, // sudden hard right-up whip
                    { 0.10, -0.95,  0.40 }, // instant 180-deg hairpin slam left-down
                    { 0.14,  0.85,  0.80 }, // sudden diagonal flick
                    { 0.19, -0.80, -0.85 }, // instant reverse whip
                    { 0.25, -0.80, -0.85 }, // brief dead stop
                    { 0.29,  1.00,  0.05 }, // explosive burst from rest
                    { 0.34, -1.00, -0.10 }, // instant 180-deg snap
                    { 0.38,  0.20,  1.00 }, // sharp 90-deg turn down
                    { 0.42, -0.25, -1.00 }, // instant 180-deg snap up
                    { 0.48,  0.90, -0.75 }, // fast diagonal burst
                    { 0.52, -0.90,  0.75 }, // instant reversal
                    { 0.57,  0.95,  0.30 },
                    { 0.62, -0.95, -0.30 },
                    { 0.67,  0.00,  0.95 },
                    { 0.71,  0.00, -0.95 },
                    { 0.76,  0.95,  0.70 },
                    { 0.81, -0.85, -0.60 },
                    { 0.87,  0.70, -0.80 },
                    { 0.93, -0.50,  0.50 },
                    { 1.00,  0.00,  0.00 },
                };
                constexpr int kNWp = static_cast<int>(sizeof(kWp) / sizeof(kWp[0]));
                auto eval_wp = [&](double f, double rx, double ry, int& ox, int& oy) {
                    for (int k = 0; k < kNWp - 1; ++k) {
                        if (f <= kWp[k + 1][0] || k == kNWp - 2) {
                            const double span = std::max(1e-6, kWp[k + 1][0] - kWp[k][0]);
                            const double t = std::clamp((f - kWp[k][0]) / span, 0.0, 1.0);
                            const double nx = kWp[k][1] + (kWp[k + 1][1] - kWp[k][1]) * t;
                            const double ny = kWp[k][2] + (kWp[k + 1][2] - kWp[k][2]) * t;
                            ox = static_cast<int>(std::lround(nx * rx));
                            oy = static_cast<int>(std::lround(ny * ry));
                            return;
                        }
                    }
                    ox = 0; oy = 0;
                };
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    int dx = 0, dy = 0;
                    eval_wp(frac, 340.0, 210.0, dx, dy);
                    if (use_pm) {
                        if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(cli_c.x + dx, cli_c.y + dy));
                    } else {
                        send_mouse_abs(cx + dx, cy + dy);
                    }
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (use_pm) {
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(cli_c.x, cli_c.y));
                } else {
                    send_mouse_abs(cx, cy);
                }
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
            } else if (std::strcmp(mode, "zoom_flick_postmsg") == 0) {
                // Rapid sudden zoom-in / instant zoom-out reversals returning to exact initial scale!
                static constexpr double kZw[][2] = {
                    { 0.00,  0.00 }, { 0.06,  1.00 }, { 0.12, -0.85 }, { 0.18,  0.90 },
                    { 0.25, -0.95 }, { 0.30, -0.95 }, { 0.36,  1.00 }, { 0.43, -0.70 },
                    { 0.50,  0.95 }, { 0.56, -0.90 }, { 0.64,  0.85 }, { 0.72, -0.85 },
                    { 0.80,  1.00 }, { 0.88, -0.75 }, { 0.94,  0.40 }, { 1.00,  0.00 }
                };
                constexpr int kNZw = static_cast<int>(sizeof(kZw) / sizeof(kZw[0]));
                send_key_vk(VK_CONTROL, true);
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    double nx = 0.0;
                    for (int k = 0; k < kNZw - 1; ++k) {
                        if (frac <= kZw[k + 1][0] || k == kNZw - 2) {
                            const double t = std::clamp((frac - kZw[k][0]) / std::max(1e-6, kZw[k + 1][0] - kZw[k][0]), 0.0, 1.0);
                            nx = kZw[k][1] + (kZw[k + 1][1] - kZw[k][1]) * t;
                            break;
                        }
                    }
                    const int tx = cli_c.x + static_cast<int>(std::lround(260.0 * nx));
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_CONTROL, MAKELPARAM(tx, cli_c.y));
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_CONTROL, MAKELPARAM(cli_c.x, cli_c.y));
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
                send_key_vk(VK_CONTROL, false);
            } else if (std::strcmp(mode, "rotate_flick_postmsg") == 0) {
                // Fast whip clockwise / instant counter-clockwise rotation snaps returning to 0 deg!
                static constexpr double kRw[][3] = {
                    { 0.00,  0.00,  0.00 }, { 0.08,  1.00,  0.40 }, { 0.16, -0.95,  0.60 },
                    { 0.24,  0.90, -0.70 }, { 0.32, -1.00, -0.30 }, { 0.40,  1.00,  0.80 },
                    { 0.48, -0.90,  0.85 }, { 0.56,  0.85, -0.80 }, { 0.64, -0.95, -0.50 },
                    { 0.74,  0.95,  0.30 }, { 0.84, -0.80,  0.40 }, { 0.92,  0.40, -0.30 },
                    { 1.00,  0.00,  0.00 }
                };
                constexpr int kNRw = static_cast<int>(sizeof(kRw) / sizeof(kRw[0]));
                send_key_vk(VK_SHIFT, true);
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    double nx = 0.0, ny = 0.0;
                    for (int k = 0; k < kNRw - 1; ++k) {
                        if (frac <= kRw[k + 1][0] || k == kNRw - 2) {
                            const double t = std::clamp((frac - kRw[k][0]) / std::max(1e-6, kRw[k + 1][0] - kRw[k][0]), 0.0, 1.0);
                            nx = kRw[k][1] + (kRw[k + 1][1] - kRw[k][1]) * t;
                            ny = kRw[k][2] + (kRw[k + 1][2] - kRw[k][2]) * t;
                            break;
                        }
                    }
                    const int tx = cli_c.x + static_cast<int>(std::lround(280.0 * nx));
                    const int ty = cli_c.y + static_cast<int>(std::lround(170.0 * ny));
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, MAKELPARAM(tx, ty));
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, MAKELPARAM(cli_c.x, cli_c.y));
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
                send_key_vk(VK_SHIFT, false);
            } else if (std::strcmp(mode, "brush_flick") == 0) {
                // 4 rapid separate strokes with explosive flicks & sharp 180-deg zigzag reversals!
                // Captures BOTH stroke-start pen-down stalls AND high-velocity dab chains!
                // Auto-undone cleanly (4x Ctrl+Z) at end of test.
                constexpr int kNumStrokes = 4;
                const uint32_t steps_per_stroke = std::max<uint32_t>(30u, total_steps / static_cast<uint32_t>(kNumStrokes));
                static constexpr double kZig[][2] = {
                    { -0.95, -0.55 }, {  0.95, -0.20 }, { -0.85,  0.25 },
                    {  0.90,  0.60 }, { -0.75, -0.65 }, {  0.85,  0.40 },
                    { -0.90,  0.00 }, {  0.70, -0.45 }
                };
                constexpr int kNZig = static_cast<int>(sizeof(kZig) / sizeof(kZig[0]));
                for (int s = 0; s < kNumStrokes && !stop_.load(std::memory_order_relaxed); ++s) {
                    const int y_off = (s - 1) * 45;
                    const int sx0 = cx + static_cast<int>(std::lround(340.0 * kZig[0][0]));
                    const int sy0 = cy + y_off + static_cast<int>(std::lround(180.0 * kZig[0][1]));
                    send_mouse_abs(sx0, sy0);
                    Sleep(20);
                    send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                    Sleep(10);
                    uint64_t next_q = qpc_now();
                    for (uint32_t i = 0; i <= steps_per_stroke && !stop_.load(std::memory_order_relaxed); ++i) {
                        const double f = static_cast<double>(i) / static_cast<double>(steps_per_stroke);
                        const double pos = f * static_cast<double>(kNZig - 1);
                        const int seg = std::clamp(static_cast<int>(pos), 0, kNZig - 2);
                        const double t = pos - static_cast<double>(seg);
                        const double nx = kZig[seg][0] + (kZig[seg + 1][0] - kZig[seg][0]) * t;
                        const double ny = kZig[seg][1] + (kZig[seg + 1][1] - kZig[seg][1]) * t;
                        const int tx = cx + static_cast<int>(std::lround(340.0 * nx));
                        const int ty = cy + y_off + static_cast<int>(std::lround(180.0 * ny));
                        send_mouse_abs(tx, ty);
                        next_q += step_qpc;
                        sleep_until_qpc(next_q);
                    }
                    send_mouse_btn(MOUSEEVENTF_LEFTUP);
                    Sleep(40);
                }
                Sleep(40);
            } else if (std::strcmp(mode, "pan_postmsg") == 0) {
                // Drive CSP pan directly via PostMessageW(WM_MOUSEMOVE) without SendInput cursor moves!
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 2.0 * frac;
                    const int tx = cli_c.x + static_cast<int>(std::lround(260.0 * std::sin(ang)));
                    const int ty = cli_c.y + static_cast<int>(std::lround(140.0 * (1.0 - std::cos(ang))));
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(tx, ty));
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(cli_c.x, cli_c.y));
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
            } else if (std::strcmp(mode, "zoom_postmsg") == 0) {
                send_key_vk(VK_CONTROL, true);
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 2.0 * frac;
                    const int tx = cli_c.x + static_cast<int>(std::lround(220.0 * std::sin(ang)));
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_CONTROL, MAKELPARAM(tx, cli_c.y));
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_CONTROL, MAKELPARAM(cli_c.x, cli_c.y));
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
                send_key_vk(VK_CONTROL, false);
            } else if (std::strcmp(mode, "rotate_postmsg") == 0) {
                send_key_vk(VK_SHIFT, true);
                send_key_vk(VK_SPACE, true);
                Sleep(80);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 1.0 * frac;
                    const int tx = cli_c.x + static_cast<int>(std::lround(240.0 * std::sin(ang)));
                    const int ty = cli_c.y + static_cast<int>(std::lround(120.0 * (1.0 - std::cos(ang))));
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, MAKELPARAM(tx, ty));
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, MAKELPARAM(cli_c.x, cli_c.y));
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
                send_key_vk(VK_SHIFT, false);
            } else if (std::strcmp(mode, "timeline_pan_postmsg") == 0) {
                send_key_vk(VK_SPACE, true);
                Sleep(70);
                send_mouse_btn(MOUSEEVENTF_LEFTDOWN);
                Sleep(20);
                POINT cli_c{ cx, cy };
                if (target_h) ScreenToClient(target_h, &cli_c);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i <= total_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const double frac = static_cast<double>(i) / static_cast<double>(std::max(1u, total_steps));
                    const double ang  = kTwoPi * 2.0 * frac;
                    const int tx = cli_c.x + static_cast<int>(std::lround(320.0 * std::sin(ang)));
                    const int ty = cli_c.y + static_cast<int>(std::lround(45.0 * std::sin(ang * 2.0)));
                    if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(tx, ty));
                    next_q += step_qpc;
                    sleep_until_qpc(next_q);
                }
                if (target_h) PostMessageW(target_h, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(cli_c.x, cli_c.y));
                Sleep(15);
                send_mouse_btn(MOUSEEVENTF_LEFTUP);
                Sleep(20);
                send_key_vk(VK_SPACE, false);
            } else if (std::strcmp(mode, "layer_scroll") == 0) {
                // High-rate smooth wheel scroll down then back up across the Layer Palette (full 120 detent)!
                const uint32_t wh_hz = std::clamp<uint32_t>(rate_hz, 60u, 165u);
                const uint32_t wheel_steps = std::max<uint32_t>(60u, (dur_ms * wh_hz) / 1000u);
                const uint64_t wstep_qpc = qpc_freq() / static_cast<uint64_t>(wh_hz);
                uint64_t next_q = qpc_now();
                for (uint32_t i = 0; i < wheel_steps && !stop_.load(std::memory_order_relaxed); ++i) {
                    const int delta = (i < wheel_steps / 2) ? -120 : 120;
                    send_mouse_btn(MOUSEEVENTF_WHEEL, static_cast<DWORD>(delta));
                    next_q += wstep_qpc;
                    sleep_until_qpc(next_q);
                }
            }

            query_dwm_timing(dwm_t1);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            timeEndPeriod(1);

            if (h_dupl) {
                da.stop.store(true, std::memory_order_release);
                WaitForSingleObject(h_dupl, 5000);
                CloseHandle(h_dupl);
            }
            if (do_profile && cbs_.stop_hotspot_burst) {
                cbs_.stop_hotspot_burst();
            }

            // For brush / brush_flick tests: capture stroke screenshot BEFORE undo (when not profiling),
            // then ALWAYS clean Ctrl+Z undo ALL strokes (even during profile!) so the canvas stays untouched!
            const bool is_brush_mode = (std::strcmp(mode, "brush") == 0 || std::strcmp(mode, "brush_flick") == 0);
            if (is_brush_mode) {
                const int undo_n = (std::strcmp(mode, "brush_flick") == 0) ? 4 : 1;
                if (!do_profile) {
                    char after_buf[512]{};
                    std::snprintf(after_buf, sizeof(after_buf), "%s\\%s_after.bmp", paths::autobench_out_dir_u8(), name);
                    capture_gdi_screenshot(win_rc, after_buf, 2);
                    Sleep(40);
                }
                for (int u = 0; u < undo_n; ++u) {
                    send_key_vk(VK_CONTROL, true);
                    Sleep(15);
                    send_key_vk('Z', true);
                    Sleep(25);
                    send_key_vk('Z', false);
                    Sleep(15);
                    send_key_vk(VK_CONTROL, false);
                    Sleep(60);
                }
            } else if (no_dupl) {
                capture_gdi_screenshot(win_rc, mid_buf, 2);
            }

            if (cbs_.flush_telemetry) cbs_.flush_telemetry();

            char resp[2048]{};
            if (do_profile) {
                std::snprintf(resp, sizeof(resp),
                    "OK profile mode=%s name=%s dur_ms=%u rate_hz=%u hotspots=%s\n",
                    mode, name, dur_ms, rate_hz, hs_buf);
            } else {
                const auto& st = da.stats;
                std::snprintf(resp, sizeof(resp),
                    "OK bench mode=%s name=%s dur_ms=%u rate_hz=%u roi=%d,%d,%d,%d\n"
                    "dxgi_hr=0x%08X step=%u desk=%ux%u mid_shot=%d\n"
                    "dwm_delta: cRefresh=%llu cFrame=%llu cDisp=%llu cDrop=%llu cMiss=%llu rateRefresh=%u/%u\n"
                    "acquires=%u dwm_pres=%u cursor_only=%u roi_dirty=%u roi_unique=%u accum_drop=%u\n"
                    "visual_fps=%.1f elapsed=%.3fs\n"
                    "pres_ms: p50=%.2f(%.1ffps) p90=%.2f(%.1ffps) p95=%.2f p99=%.2f max=%.2f\n"
                    "acq_ms:  p50=%.2f p90=%.2f\n"
                    "buckets: le_8.5ms=%.1f%% le_12ms=%.1f%% gt_16.7ms=%.1f%%\n"
                    "csv=%s\nmid_bmp=%s\n",
                    mode, name, dur_ms, rate_hz, roi.left, roi.top, roi.right, roi.bottom,
                    static_cast<unsigned>(st.init_hr), st.init_step, st.desk_w, st.desk_h,
                    st.mid_shot_saved ? 1 : 0,
                    static_cast<unsigned long long>(dwm_t1.cRefresh - dwm_t0.cRefresh),
                    static_cast<unsigned long long>(dwm_t1.cFrame - dwm_t0.cFrame),
                    static_cast<unsigned long long>(dwm_t1.cFramesDisplayed - dwm_t0.cFramesDisplayed),
                    static_cast<unsigned long long>(dwm_t1.cFramesDropped - dwm_t0.cFramesDropped),
                    static_cast<unsigned long long>(dwm_t1.cFramesMissed - dwm_t0.cFramesMissed),
                    dwm_t1.rateRefresh.uiNumerator, dwm_t1.rateRefresh.uiDenominator,
                    st.total_acquires, st.dwm_presents, st.cursor_only, st.roi_dirty_frames,
                    st.roi_unique_frames, st.accum_dropped,
                    st.visual_fps, st.elapsed_sec,
                    st.pres_p50_ms, (st.pres_p50_ms > 0.01 ? 1000.0 / st.pres_p50_ms : 0.0),
                    st.pres_p90_ms, (st.pres_p90_ms > 0.01 ? 1000.0 / st.pres_p90_ms : 0.0),
                    st.pres_p95_ms, st.pres_p99_ms, st.pres_max_ms,
                    st.acq_p50_ms, st.acq_p90_ms,
                    st.pct_le_8_5ms, st.pct_le_12ms, st.pct_gt_16_7ms,
                    csv_buf, mid_buf
                );
            }
            write_result_atomic(resp);
            return;
        }

        if (std::strcmp(tok[0], "cold_play_bench") == 0) {
            const char* name       = (nt >= 2) ? tok[1] : "cold";
            const int   do_profile = (nt >= 3) ? std::atoi(tok[2]) : 0;
            const int   dump_f     = (nt >= 4) ? std::atoi(tok[3]) : 0;
            char resp[4096]{};
            if (cbs_.run_cold_play_bench) {
                paths::ensure_log_dir();
                CreateDirectoryW(out_dir(), nullptr);
                cbs_.run_cold_play_bench(name, do_profile, dump_f, resp, sizeof(resp));
            } else {
                std::snprintf(resp, sizeof(resp), "ERR no run_cold_play_bench callback\n");
            }
            write_result_atomic(resp);
            return;
        }

        write_result_atomic("ERR unknown command: " + cmd_line + "\n");
    }

    static DWORD WINAPI watcher_entry(LPVOID arg) noexcept {
        reinterpret_cast<AutoBenchHarness*>(arg)->watcher_loop();
        return 0;
    }

    void watcher_loop() noexcept {
        while (!stop_.load(std::memory_order_acquire)) {
            Sleep(200);
            if (stop_.load(std::memory_order_acquire)) break;
            if (GetFileAttributesW(cmd_path()) == INVALID_FILE_ATTRIBUTES) continue;

            // Read and immediately remove command file so it executes once
            FILE* f = nullptr;
            std::string cmd;
            if (_wfopen_s(&f, cmd_path(), L"rb") == 0 && f) {
                char buf[1024]{};
                const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
                buf[n] = '\0';
                cmd = buf;
                std::fclose(f);
            }
            DeleteFileW(cmd_path());
            if (cmd.empty()) continue;

            busy_.store(true, std::memory_order_release);
            handle_command(cmd);
            busy_.store(false, std::memory_order_release);
        }
    }

    AutoBenchCallbacks cbs_{};
    std::atomic<bool>  stop_{false};
    std::atomic<bool>  busy_{false};
    HANDLE             thread_ = nullptr;
};
#endif

} // namespace csp_turbo
