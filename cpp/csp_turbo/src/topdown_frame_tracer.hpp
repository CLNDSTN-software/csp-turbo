#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dxgi1_2.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "hotspot_profiler.hpp"
#include "turbo_paths.hpp"

namespace csp_turbo {

// ============================================================================
// TOP-DOWN OUTPUT-FRAME FLIGHT RECORDER + WM_PAINT RESIDUAL SAMPLER (v3.7.42)
//
// Traces from the FINAL OUTPUT FRAME backwards to isolate the exact source of
// visual choppiness with zero guesswork:
//   Layer 0 (Monitor/DWM): DXGI_FRAME_STATISTICS (PresentCount, PresentRefreshCount,
//                          SyncRefreshCount, SyncQPCTime) on every Present1().
//   Layer 1 (Output Pixels): L3-hot probe of center-viewport 16x16 pixel grid
//                          (vp_hash, vp_diff_px 0..256) + 128-px horizontal strip
//                          1D shift estimator (vp_dx in [-48..+48] px) + outer
//                          chrome probe (chrome_hash).
//   Layer 2 (Blit/Present): rect (x,y:wxh), path (E72/E71/GDI), copy_us, pres_us.
//   Layer 3 (WM_PAINT):    render_us, render_cpu_us, pfor_c, mt(clr/cmpr/fill/copy),
//                          ov_us, resid_us, near_tiles, e69_flushed.
//   Layer 4 (Input):       wait_in_us, proc_in_us, wait_p_us, in_m, in_wt, in_8002,
//                          cursor (mx, my) & delta (mdx, mdy).
//   Bonus: After a clean unperturbed 256-frame burst is written to
//          tmp/csp_topdown_trace.log, a one-shot background thread samples
//          g_canvas_blit_tid STRICTLY while inside WM_PAINT (<=600 samples)
//          and writes tmp/csp_wmpaint_hotspots.log to unmask rem_resid!
// ============================================================================

struct ViewportPixelProbe {
    static constexpr int32_t kGridN     = 16;   // 16x16 = 256 interior pixels
    static constexpr int32_t kGridTotal = kGridN * kGridN;
    static constexpr int32_t kStripLen  = 160;  // 160-px horizontal strip at viewport center
    static constexpr int32_t kMaxShift  = 48;   // search dx in [-48..+48] px

    // Probe geometry (set before band copy, read-only inside workers)
    int32_t grid_x0 = 0, grid_y0 = 0, grid_step_x = 1, grid_step_y = 1;
    int32_t strip_x0 = 0, strip_y = 0;
    int32_t chrome_x = 0, chrome_y = 0;
    bool    active = false;

    // Captured outputs (each pixel belongs to exactly one tile -> disjoint writes across workers!)
    uint32_t grid_px[kGridTotal]{};
    uint8_t  grid_hit[kGridTotal]{};
    uint32_t strip_px[kStripLen]{};
    uint8_t  strip_hit[kStripLen]{};
    uint32_t chrome_px[8]{};
    uint8_t  chrome_hit[8]{};

    void configure_for_rect(int32_t x0, int32_t y0, int32_t x1, int32_t y1) noexcept {
        active = false;
        const int32_t w = x1 - x0;
        const int32_t h = y1 - y0;
        if (w < 256 || h < 256) return;
        const int32_t cx = x0 + (w / 2);
        const int32_t cy = y0 + (h / 2);
        const int32_t span_x = std::min<int32_t>(w / 2, 768);
        const int32_t span_y = std::min<int32_t>(h / 2, 512);
        grid_step_x = std::max<int32_t>(1, span_x / kGridN);
        grid_step_y = std::max<int32_t>(1, span_y / kGridN);
        grid_x0 = cx - (grid_step_x * kGridN) / 2;
        grid_y0 = cy - (grid_step_y * kGridN) / 2;
        strip_x0 = cx - (kStripLen / 2);
        strip_y  = cy;
        chrome_x = x0 + 16;
        chrome_y = y0 + 12;
        std::memset(grid_hit, 0, sizeof(grid_hit));
        std::memset(strip_hit, 0, sizeof(strip_hit));
        std::memset(chrome_hit, 0, sizeof(chrome_hit));
        active = true;
    }

    // Called inside L3-hot tile copy loop BEFORE writing to WC staging memory (zero WC reads!).
    // tile_rgb points to screen pixel (ix0, iy0) with row stride rgb_stride bytes (4 Bpp BGRX).
    void sample_tile(
        const uint8_t* tile_rgb, int32_t rgb_stride,
        int32_t ix0, int32_t iy0, int32_t w, int32_t h
    ) noexcept {
        if (!active || !tile_rgb || w <= 0 || h <= 0) return;
        const int32_t ix1 = ix0 + w;
        const int32_t iy1 = iy0 + h;

        // 1. Center horizontal strip at y == strip_y
        if (strip_y >= iy0 && strip_y < iy1) {
            const int32_t sx0 = std::max<int32_t>(ix0, strip_x0);
            const int32_t sx1 = std::min<int32_t>(ix1, strip_x0 + kStripLen);
            if (sx0 < sx1) {
                const auto* row = reinterpret_cast<const uint32_t*>(
                    tile_rgb + static_cast<ptrdiff_t>(strip_y - iy0) * rgb_stride);
                for (int32_t x = sx0; x < sx1; ++x) {
                    const int32_t idx = x - strip_x0;
                    strip_px[idx]  = row[x - ix0] & 0x00FFFFFFu;
                    strip_hit[idx] = 1u;
                }
            }
        }

        // 2. 16x16 interior grid (check y overlap first so non-center tiles exit in 2 branches!)
        const int32_t gy_end = grid_y0 + (kGridN - 1) * grid_step_y;
        const int32_t gx_end = grid_x0 + (kGridN - 1) * grid_step_x;
        if (iy1 > grid_y0 && iy0 <= gy_end && ix1 > grid_x0 && ix0 <= gx_end) {
            for (int32_t gy = 0; gy < kGridN; ++gy) {
                const int32_t py = grid_y0 + gy * grid_step_y;
                if (py < iy0 || py >= iy1) continue;
                const auto* row = reinterpret_cast<const uint32_t*>(
                    tile_rgb + static_cast<ptrdiff_t>(py - iy0) * rgb_stride);
                for (int32_t gx = 0; gx < kGridN; ++gx) {
                    const int32_t px = grid_x0 + gx * grid_step_x;
                    if (px < ix0 || px >= ix1) continue;
                    const int32_t idx = gy * kGridN + gx;
                    grid_px[idx]  = row[px - ix0] & 0x00FFFFFFu;
                    grid_hit[idx] = 1u;
                }
            }
        }

        // 3. Outer ruler/chrome strip (8 pixels spaced by 16px along top edge of blit rect)
        if (chrome_y >= iy0 && chrome_y < iy1) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                tile_rgb + static_cast<ptrdiff_t>(chrome_y - iy0) * rgb_stride);
            for (int32_t k = 0; k < 8; ++k) {
                const int32_t px = chrome_x + k * 16;
                if (px >= ix0 && px < ix1) {
                    chrome_px[k]  = row[px - ix0] & 0x00FFFFFFu;
                    chrome_hit[k] = 1u;
                }
            }
        }
    }
};

// Pure testable 1D horizontal shift estimator: finds dx in [-max_shift..+max_shift]
// such that curr[i + dx] best matches prev[i] (i.e. canvas shifted right by +dx pixels!).
// Returns 999 if strip is flat/uniform or no confident match exists.
inline int32_t estimate_strip_shift_dx(
    const uint32_t* prev_strip,
    const uint32_t* curr_strip,
    int32_t         len,
    int32_t         max_shift
) noexcept {
    if (!prev_strip || !curr_strip || len <= 2 * max_shift + 16 || max_shift <= 0) return 999;
    const int32_t cmp_x0 = max_shift;
    const int32_t cmp_x1 = len - max_shift;
    const int32_t cmp_n  = cmp_x1 - cmp_x0;
    if (cmp_n < 16) return 999;

    // Check if strip has enough visual contrast (otherwise flat white/gray canvas has ambiguous shift!)
    uint32_t min_l = 255u, max_l = 0u;
    uint64_t grad_sum = 0ULL;
    auto luma = [](uint32_t bgr) noexcept -> uint32_t {
        const uint32_t b =  bgr        & 0xFFu;
        const uint32_t g = (bgr >>  8) & 0xFFu;
        const uint32_t r = (bgr >> 16) & 0xFFu;
        return (r * 77u + g * 150u + b * 29u) >> 8;
    };
    uint32_t prev_l = luma(prev_strip[cmp_x0]);
    for (int32_t i = cmp_x0; i < cmp_x1; ++i) {
        const uint32_t l = luma(prev_strip[i]);
        if (l < min_l) min_l = l;
        if (l > max_l) max_l = l;
        grad_sum += (l > prev_l) ? (l - prev_l) : (prev_l - l);
        prev_l = l;
    }
    if ((max_l - min_l) < 8u || grad_sum < 16ULL) return 999;

    // Exact match check at dx=0 first (fast path for static frames!)
    uint64_t sad0 = 0ULL;
    for (int32_t i = cmp_x0; i < cmp_x1; ++i) {
        const uint32_t a = prev_strip[i];
        const uint32_t b = curr_strip[i];
        const int32_t db = static_cast<int32_t>(a & 0xFFu) - static_cast<int32_t>(b & 0xFFu);
        const int32_t dg = static_cast<int32_t>((a >> 8) & 0xFFu) - static_cast<int32_t>((b >> 8) & 0xFFu);
        const int32_t dr = static_cast<int32_t>((a >> 16) & 0xFFu) - static_cast<int32_t>((b >> 16) & 0xFFu);
        sad0 += static_cast<uint64_t>((db < 0 ? -db : db) + (dg < 0 ? -dg : dg) + (dr < 0 ? -dr : dr));
    }
    if (sad0 == 0ULL) return 0;

    int32_t  best_dx  = 0;
    uint64_t best_sad = sad0;
    uint64_t sum_sad  = 0ULL;
    int32_t  cand_cnt = 0;
    for (int32_t dx = -max_shift; dx <= max_shift; ++dx) {
        uint64_t sad = 0ULL;
        for (int32_t i = cmp_x0; i < cmp_x1; ++i) {
            const uint32_t a = prev_strip[i];
            const uint32_t b = curr_strip[i + dx];
            const int32_t db = static_cast<int32_t>(a & 0xFFu) - static_cast<int32_t>(b & 0xFFu);
            const int32_t dg = static_cast<int32_t>((a >> 8) & 0xFFu) - static_cast<int32_t>((b >> 8) & 0xFFu);
            const int32_t dr = static_cast<int32_t>((a >> 16) & 0xFFu) - static_cast<int32_t>((b >> 16) & 0xFFu);
            sad += static_cast<uint64_t>((db < 0 ? -db : db) + (dg < 0 ? -dg : dg) + (dr < 0 ? -dr : dr));
            if (sad >= best_sad && dx != 0) break;
        }
        sum_sad += sad;
        ++cand_cnt;
        if (sad < best_sad || (sad == best_sad && std::abs(dx) < std::abs(best_dx))) {
            best_sad = sad;
            best_dx  = dx;
        }
    }
    // Require clear match (avg per-pixel RGB diff <= 12) so vertical-only pans or zooms return 999
    if (best_sad > static_cast<uint64_t>(cmp_n) * 12ULL) return 999;
    return best_dx;
}

inline uint64_t fnv1a_u32_array(const uint32_t* p, int32_t n) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (int32_t i = 0; i < n; ++i) {
        h ^= static_cast<uint64_t>(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

struct TopDownFrameRec {
    uint32_t seq          = 0;
    uint64_t t_end_qpc    = 0;
    uint32_t dt_us        = 0;
    uint8_t  path         = 0;  // 0=GDI, 1=E71, 2=E72
    uint8_t  live_on      = 0;
    uint8_t  e69_driven   = 0;
    uint8_t  full_sync    = 0;

    // Layer 0: DXGI / DWM FrameStatistics
    uint32_t dxgi_hr      = 0;
    uint32_t dxgi_p_cnt   = 0;
    uint32_t dxgi_p_ref   = 0;
    uint32_t dxgi_s_ref   = 0;
    int32_t  dxgi_d_ref   = 0;
    uint64_t dxgi_sync_q  = 0;

    // Layer 1: Final Output Pixel Content (center canvas + chrome)
    uint64_t vp_hash      = 0;
    uint16_t vp_diff_px   = 0;
    uint8_t  vp_changed   = 0;
    uint8_t  chrome_chg   = 0;
    int16_t  vp_shift_dx  = 999;
    uint8_t  probe_valid  = 0;
    uint8_t  pad1         = 0;

    // Layer 2: Blit rect & timings
    int32_t  rx = 0, ry = 0, rw = 0, rh = 0;
    uint32_t blit_us      = 0;
    uint32_t copy_us      = 0;
    uint32_t pres_us      = 0;

    // Layer 3: WM_PAINT breakdown
    uint32_t render_us    = 0;
    uint32_t render_cpu   = 0;
    uint16_t pfor_c       = 0;
    uint16_t near_tiles   = 0;
    uint32_t mt_clr_us    = 0;
    uint32_t mt_cmpr_us   = 0;
    uint32_t mt_fill_us   = 0;
    uint32_t mt_copy_us   = 0;
    uint32_t ov_us        = 0;
    uint32_t resid_us     = 0;

    // Layer 4: Input & queue wait
    uint32_t wait_in_us   = 0;
    uint32_t proc_in_us   = 0;
    uint32_t wait_p_us    = 0;
    uint16_t in_mouse     = 0;
    uint16_t in_wt        = 0;
    uint16_t in_8002      = 0;
    int16_t  mouse_dx     = 0;
    int16_t  mouse_dy     = 0;
    int32_t  mouse_x      = 0;
    int32_t  mouse_y      = 0;
};

class TopDownFrameTracer {
public:
    static constexpr uint32_t kRingSize = 256u;

    void reset() noexcept {
        write_idx_.store(0, std::memory_order_relaxed);
        vp_write_idx_.store(0, std::memory_order_relaxed);
        have_prev_probe_ = false;
        prev_vp_hash_ = 0;
        prev_chrome_hash_ = 0;
        prev_dxgi_p_ref_ = 0;
        have_prev_dxgi_ = false;
        prev_mx_ = 0;
        prev_my_ = 0;
        have_prev_mouse_ = false;
        last_flush_tick_.store(0, std::memory_order_relaxed);
        unique_vp_frames_.store(0, std::memory_order_relaxed);
        dup_vp_frames_.store(0, std::memory_order_relaxed);
        total_probed_frames_.store(0, std::memory_order_relaxed);
    }

    void note_input_msg(UINT mm, int32_t mx, int32_t my) noexcept {
        if (mm == WM_MOUSEMOVE) {
            cur_in_mouse_.fetch_add(1, std::memory_order_relaxed);
            cur_mouse_x_.store(mx, std::memory_order_relaxed);
            cur_mouse_y_.store(my, std::memory_order_relaxed);
            cur_mouse_valid_.store(true, std::memory_order_relaxed);
        } else if (mm == 0x7FF0u) {
            cur_in_wt_.fetch_add(1, std::memory_order_relaxed);
        } else if (mm == 0x8002u) {
            cur_in_8002_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void record_frame(
        TopDownFrameRec& rec,
        const ViewportPixelProbe* probe,
        uint64_t qpc_freq
    ) noexcept {
        // Compute pixel content deltas strictly on UI thread (single writer)
        if (probe && probe->active) {
            int32_t g_ok = 0, s_ok = 0, c_ok = 0;
            for (int32_t i = 0; i < ViewportPixelProbe::kGridTotal; ++i) g_ok += probe->grid_hit[i];
            for (int32_t i = 0; i < ViewportPixelProbe::kStripLen; ++i)  s_ok += probe->strip_hit[i];
            for (int32_t i = 0; i < 8; ++i) c_ok += probe->chrome_hit[i];
            if (g_ok >= 192) {
                const uint64_t h  = fnv1a_u32_array(probe->grid_px, ViewportPixelProbe::kGridTotal);
                const uint64_t ch = (c_ok >= 4) ? fnv1a_u32_array(probe->chrome_px, 8) : prev_chrome_hash_;
                rec.vp_hash     = h;
                rec.probe_valid = 1u;
                if (have_prev_probe_) {
                    uint16_t diffs = 0;
                    for (int32_t i = 0; i < ViewportPixelProbe::kGridTotal; ++i) {
                        if (probe->grid_px[i] != prev_grid_px_[i]) ++diffs;
                    }
                    rec.vp_diff_px = diffs;
                    rec.vp_changed = (h != prev_vp_hash_) ? 1u : 0u;
                    rec.chrome_chg = (ch != prev_chrome_hash_) ? 1u : 0u;
                    if (s_ok == ViewportPixelProbe::kStripLen && prev_strip_valid_) {
                        rec.vp_shift_dx = static_cast<int16_t>(estimate_strip_shift_dx(
                            prev_strip_px_, probe->strip_px,
                            ViewportPixelProbe::kStripLen, ViewportPixelProbe::kMaxShift));
                    }
                    if (rec.vp_changed) {
                        unique_vp_frames_.fetch_add(1, std::memory_order_relaxed);
                        const uint64_t up = prev_uniq_qpc_.exchange(rec.t_end_qpc, std::memory_order_relaxed);
                        if (up > 0 && rec.t_end_qpc > up && qpc_freq > 0) {
                            const uint64_t ugap = ((rec.t_end_qpc - up) * 1000000ULL) / qpc_freq;
                            if (ugap > 0 && ugap <= 150000ULL) {
                                const uint32_t s = uniq_ring_wr_.fetch_add(1, std::memory_order_relaxed) & 127u;
                                uniq_ring_[s].store(static_cast<uint32_t>(ugap), std::memory_order_relaxed);
                            }
                        }
                    } else {
                        dup_vp_frames_.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    rec.vp_changed = 1u;
                    prev_uniq_qpc_.store(rec.t_end_qpc, std::memory_order_relaxed);
                }
                std::memcpy(prev_grid_px_, probe->grid_px, sizeof(prev_grid_px_));
                if (s_ok == ViewportPixelProbe::kStripLen) {
                    std::memcpy(prev_strip_px_, probe->strip_px, sizeof(prev_strip_px_));
                    prev_strip_valid_ = true;
                } else {
                    prev_strip_valid_ = false;
                }
                prev_vp_hash_     = h;
                prev_chrome_hash_ = ch;
                have_prev_probe_  = true;
                total_probed_frames_.fetch_add(1, std::memory_order_relaxed);
            }
        }

        if (rec.dxgi_hr == 0u && rec.dxgi_p_ref > 0u) {
            if (have_prev_dxgi_) {
                rec.dxgi_d_ref = static_cast<int32_t>(rec.dxgi_p_ref - prev_dxgi_p_ref_);
            }
            prev_dxgi_p_ref_ = rec.dxgi_p_ref;
            have_prev_dxgi_  = true;
        }

        // Consume input counters for this frame
        rec.in_mouse = static_cast<uint16_t>(std::min<uint32_t>(cur_in_mouse_.exchange(0, std::memory_order_relaxed), 65535u));
        rec.in_wt    = static_cast<uint16_t>(std::min<uint32_t>(cur_in_wt_.exchange(0, std::memory_order_relaxed), 65535u));
        rec.in_8002  = static_cast<uint16_t>(std::min<uint32_t>(cur_in_8002_.exchange(0, std::memory_order_relaxed), 65535u));
        if (cur_mouse_valid_.load(std::memory_order_relaxed)) {
            const int32_t mx = cur_mouse_x_.load(std::memory_order_relaxed);
            const int32_t my = cur_mouse_y_.load(std::memory_order_relaxed);
            rec.mouse_x = mx;
            rec.mouse_y = my;
            if (have_prev_mouse_) {
                rec.mouse_dx = static_cast<int16_t>(std::clamp<int32_t>(mx - prev_mx_, -32000, 32000));
                rec.mouse_dy = static_cast<int16_t>(std::clamp<int32_t>(my - prev_my_, -32000, 32000));
            }
            prev_mx_ = mx;
            prev_my_ = my;
            have_prev_mouse_ = true;
        }

        const uint32_t seq = write_idx_.fetch_add(1, std::memory_order_relaxed);
        rec.seq = seq + 1u;
        ring_[seq & (kRingSize - 1u)] = rec;
        // v3.7.43: Dedicated viewport-active ring so hover/palette moves after a capture never overwrite pan/zoom/brush frames!
        if ((rec.rw >= 800 && rec.rh >= 500) || rec.vp_changed != 0u) {
            const uint32_t vseq = vp_write_idx_.fetch_add(1, std::memory_order_relaxed);
            vp_ring_[vseq & (kRingSize - 1u)] = rec;
        }
    }

    static const char* topdown_path_name(uint8_t path) noexcept {
        switch (path) {
            case 1u: return "E71";
            case 2u: return "E72";
            case 3u: return "GPU";
            case 4u: return "E82";
            case 5u: return "E83";
            default: return "GDI";
        }
    }

    void maybe_flush_log(const char* path, uint64_t qpc_freq, bool force = false) noexcept {
        const uint32_t total = write_idx_.load(std::memory_order_relaxed);
        if (total < 16u) return;
        const uint64_t now_ms = GetTickCount64();
        uint64_t prev_ms = last_flush_tick_.load(std::memory_order_relaxed);
        if (!force && (now_ms - prev_ms < 2500ULL)) return;
        if (!last_flush_tick_.compare_exchange_strong(prev_ms, now_ms, std::memory_order_relaxed)) return;

        // Prefer dedicated viewport-active ring when available so pan/zoom/brush bursts survive cursor-to-IDE moves!
        const uint32_t vp_total = vp_write_idx_.load(std::memory_order_relaxed);
        const bool use_vp_ring  = (vp_total >= 16u);
        const TopDownFrameRec* src_ring = use_vp_ring ? vp_ring_ : ring_;
        const uint32_t src_total        = use_vp_ring ? vp_total : total;

        // Compute unique-viewport-change p50/p90
        uint32_t ubuf[128]{};
        const uint32_t uw = uniq_ring_wr_.load(std::memory_order_relaxed);
        const uint32_t un = (uw < 128u) ? uw : 128u;
        for (uint32_t i = 0; i < un; ++i) ubuf[i] = uniq_ring_[i].load(std::memory_order_relaxed);
        double up50 = 0.0, up90 = 0.0;
        if (un > 0) {
            std::sort(ubuf, ubuf + un);
            up50 = static_cast<double>(ubuf[un / 2u]) / 1000.0;
            up90 = static_cast<double>(ubuf[(un * 9u) / 10u]) / 1000.0;
        }
        const uint64_t ucnt = unique_vp_frames_.load(std::memory_order_relaxed);
        const uint64_t dcnt = dup_vp_frames_.load(std::memory_order_relaxed);
        const double dup_pct = (ucnt + dcnt > 0) ? (100.0 * static_cast<double>(dcnt) / static_cast<double>(ucnt + dcnt)) : 0.0;

        auto write_ring_file = [&](const char* fpath, const TopDownFrameRec* r_ptr, uint32_t r_total, const char* r_label) {
            const uint32_t cnt   = (r_total < kRingSize) ? r_total : kRingSize;
            const uint32_t start = r_total - cnt;
            FILE* f = nullptr;
            if (fopen_s(&f, fpath, "wb") != 0 || !f) return;

            std::fprintf(f, "# CSP-Turbo v3.7.46 Top-Down Final-Output-Frame Trace (%s last %u of %u; all=%u)\n",
                r_label, cnt, r_total, total);
            std::fprintf(f, "summary: probed=%llu unique_vp=%llu dup_vp=%llu (dup=%.1f%%) unique_vp_fps(n=%u p50=%.2fms/%.1ffps p90=%.2fms/%.1ffps)\n",
                static_cast<unsigned long long>(total_probed_frames_.load(std::memory_order_relaxed)),
                static_cast<unsigned long long>(ucnt),
                static_cast<unsigned long long>(dcnt),
                dup_pct, un,
                up50, (up50 > 0.05 ? 1000.0 / up50 : 0.0),
                up90, (up90 > 0.05 ? 1000.0 / up90 : 0.0));
            std::fprintf(f, "seq,t_ms,dt_ms,path,on,e69,fs_hr,pCnt,pRef,sRef,dRef,vpChg,vpDiff,vpDx,chrChg,rect,blit_ms,copy_ms,pres_ms,rend_ms,rcpu_ms,pfor,nearT,clr_ms,cmpr_ms,fill_ms,copyM_ms,ov_ms,resid_ms,win_ms,pin_ms,wp_ms,inM,inWT,in82,mDx,mDy\n");

            const uint64_t t0 = r_ptr[start & (kRingSize - 1u)].t_end_qpc;
            const double inv_ms = (qpc_freq > 0) ? (1000.0 / static_cast<double>(qpc_freq)) : 0.0001;
            for (uint32_t i = 0; i < cnt; ++i) {
                const auto& r = r_ptr[(start + i) & (kRingSize - 1u)];
                const double t_ms = (r.t_end_qpc >= t0) ? (static_cast<double>(r.t_end_qpc - t0) * inv_ms) : 0.0;
                const char* pstr = topdown_path_name(r.path);
                std::fprintf(f,
                    "%u,%.2f,%.2f,%s,%u,%u,0x%X,%u,%u,%u,%d,%u,%u,%d,%u,%d:%d:%dx%d,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%d,%d\n",
                    r.seq, t_ms, r.dt_us / 1000.0, pstr, r.live_on, r.e69_driven,
                    r.dxgi_hr, r.dxgi_p_cnt, r.dxgi_p_ref, r.dxgi_s_ref, r.dxgi_d_ref,
                    r.vp_changed, r.vp_diff_px, static_cast<int>(r.vp_shift_dx), r.chrome_chg,
                    r.rx, r.ry, r.rw, r.rh,
                    r.blit_us / 1000.0, r.copy_us / 1000.0, r.pres_us / 1000.0,
                    r.render_us / 1000.0, r.render_cpu / 1000.0,
                    r.pfor_c, r.near_tiles,
                    r.mt_clr_us / 1000.0, r.mt_cmpr_us / 1000.0, r.mt_fill_us / 1000.0, r.mt_copy_us / 1000.0,
                    r.ov_us / 1000.0, r.resid_us / 1000.0,
                    r.wait_in_us / 1000.0, r.proc_in_us / 1000.0, r.wait_p_us / 1000.0,
                    r.in_mouse, r.in_wt, r.in_8002,
                    static_cast<int>(r.mouse_dx), static_cast<int>(r.mouse_dy));
            }
            std::fclose(f);
        };

        write_ring_file(path, src_ring, src_total, use_vp_ring ? "vp_active" : "all");
        write_ring_file(paths::topdown_all_u8(), ring_, total, "all");
    }

    uint64_t unique_count() const noexcept { return unique_vp_frames_.load(std::memory_order_relaxed); }
    uint64_t dup_count()    const noexcept { return dup_vp_frames_.load(std::memory_order_relaxed); }
    uint32_t total_frames() const noexcept { return write_idx_.load(std::memory_order_relaxed); }

    void get_unique_p50_p90(uint32_t& out_n, double& out_p50_ms, double& out_p90_ms) const noexcept {
        uint32_t ubuf[128]{};
        const uint32_t uw = uniq_ring_wr_.load(std::memory_order_relaxed);
        out_n = (uw < 128u) ? uw : 128u;
        if (out_n == 0u) { out_p50_ms = 0.0; out_p90_ms = 0.0; return; }
        for (uint32_t i = 0; i < out_n; ++i) ubuf[i] = uniq_ring_[i].load(std::memory_order_relaxed);
        std::sort(ubuf, ubuf + out_n);
        out_p50_ms = static_cast<double>(ubuf[out_n / 2u]) / 1000.0;
        out_p90_ms = static_cast<double>(ubuf[(out_n * 9u) / 10u]) / 1000.0;
    }

private:
    TopDownFrameRec       ring_[kRingSize]{};
    TopDownFrameRec       vp_ring_[kRingSize]{};
    std::atomic<uint32_t> write_idx_{0};
    std::atomic<uint32_t> vp_write_idx_{0};
    std::atomic<uint64_t> last_flush_tick_{0};

    std::atomic<uint32_t> cur_in_mouse_{0};
    std::atomic<uint32_t> cur_in_wt_{0};
    std::atomic<uint32_t> cur_in_8002_{0};
    std::atomic<int32_t>  cur_mouse_x_{0};
    std::atomic<int32_t>  cur_mouse_y_{0};
    std::atomic<bool>     cur_mouse_valid_{false};
    int32_t               prev_mx_ = 0;
    int32_t               prev_my_ = 0;
    bool                  have_prev_mouse_ = false;

    uint32_t              prev_grid_px_[ViewportPixelProbe::kGridTotal]{};
    uint32_t              prev_strip_px_[ViewportPixelProbe::kStripLen]{};
    bool                  prev_strip_valid_ = false;
    bool                  have_prev_probe_  = false;
    uint64_t              prev_vp_hash_     = 0;
    uint64_t              prev_chrome_hash_ = 0;
    uint32_t              prev_dxgi_p_ref_  = 0;
    bool                  have_prev_dxgi_   = false;

    std::atomic<uint64_t> total_probed_frames_{0};
    std::atomic<uint64_t> unique_vp_frames_{0};
    std::atomic<uint64_t> dup_vp_frames_{0};
    std::atomic<uint64_t> prev_uniq_qpc_{0};
    std::atomic<uint32_t> uniq_ring_[128]{};
    std::atomic<uint32_t> uniq_ring_wr_{0};
};

// ============================================================================
// ONE-SHOT WM_PAINT RESIDUAL CALL-STACK SAMPLER (v3.7.42)
// Runs ONLY once after 280 full-viewport frames (so the first 256-frame flight
// recorder is 100% unperturbed!), samples UI thread ONLY while inside WM_PAINT
// (up to 450 samples, ~1.5s total), writes tmp/csp_wmpaint_hotspots.log, and exits!
// ============================================================================
#ifdef CSP_TURBO_SINGLE_DLL
// Standalone single-DLL releases omit the dev-only WM_PAINT thread sampler so
// CreateToolhelp32Snapshot / OpenThread / SuspendThread / GetThreadContext / ResumeThread
// are never imported into the public release binary.
class WmPaintResidualSampler {
public:
    void set_in_wmpaint(bool) noexcept {}
    void maybe_launch_once(DWORD, uint64_t, uint32_t) noexcept {}
    void launch_custom(DWORD, uint64_t, const char*, uint32_t = 600u, uint32_t = 6000u, bool = false) noexcept {}
    void stop_and_wait() noexcept {}
};
#else
class WmPaintResidualSampler {
public:
    void set_in_wmpaint(bool active) noexcept {
        in_wmpaint_.store(active ? 1u : 0u, std::memory_order_release);
    }

    void maybe_launch_once(DWORD ui_tid, uint64_t exe_base, uint32_t recorded_frames) noexcept {
        if (recorded_frames < 280u || ui_tid == 0u) return;
        if (launched_.exchange(true, std::memory_order_acq_rel)) return;
        launch_custom(ui_tid, exe_base, paths::wmpaint_hotspots_u8(), 450u, 25000u, false);
    }

    void launch_custom(DWORD ui_tid, uint64_t exe_base, const char* out_path,
                       uint32_t max_samples = 600u, uint32_t timeout_ms = 6000u,
                       bool sample_any_msg = false) noexcept {
        if (ui_tid == 0u || !out_path) return;
        stop_and_wait();
        ui_tid_         = ui_tid;
        exe_base_       = exe_base;
        out_path_       = out_path;
        max_samples_    = std::clamp<uint32_t>(max_samples, 50u, 4000u);
        timeout_ms_     = std::clamp<uint32_t>(timeout_ms, 500u, 30000u);
        sample_any_msg_ = sample_any_msg;
        stop_.store(false, std::memory_order_release);
        HANDLE h = CreateThread(nullptr, 0, &thread_entry, this, 0, nullptr);
        if (h) {
            SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL);
            thread_ = h;
        }
    }

    void stop_and_wait() noexcept {
        stop_.store(true, std::memory_order_release);
        if (thread_) {
            WaitForSingleObject(thread_, 2000);
            CloseHandle(thread_);
            thread_ = nullptr;
        }
    }

private:
    static DWORD WINAPI thread_entry(LPVOID arg) noexcept {
        reinterpret_cast<WmPaintResidualSampler*>(arg)->run();
        return 0;
    }

    static std::string fmt_addr(uint64_t addr, const std::vector<ModSnapshot>& mods, uint64_t exe_base) {
        char buf[160];
        for (const auto& m : mods) {
            if (addr >= m.base && addr < m.end) {
                const uint64_t off = addr - m.base;
                if (m.base == exe_base) {
                    std::snprintf(buf, sizeof(buf), "CSP+0x%llX (0x%llX)",
                                  static_cast<unsigned long long>(off),
                                  static_cast<unsigned long long>(0x140000000ULL + off));
                } else {
                    std::snprintf(buf, sizeof(buf), "%s+0x%llX", m.name, static_cast<unsigned long long>(off));
                }
                return buf;
            }
        }
        std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(addr));
        return buf;
    }

    void run() noexcept {
        std::vector<ModSnapshot> mods;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
        if (snap != INVALID_HANDLE_VALUE) {
            MODULEENTRY32W me{};
            me.dwSize = sizeof(me);
            if (Module32FirstW(snap, &me)) {
                do {
                    ModSnapshot ms{};
                    ms.base = reinterpret_cast<uint64_t>(me.modBaseAddr);
                    ms.end  = ms.base + static_cast<uint64_t>(me.modBaseSize);
                    WideCharToMultiByte(CP_UTF8, 0, me.szModule, -1, ms.name, sizeof(ms.name), nullptr, nullptr);
                    read_mod_pdata_seh(&ms);
                    mods.push_back(ms);
                } while (Module32NextW(snap, &me));
            }
            CloseHandle(snap);
        }
        if (mods.empty()) return;

        HANDLE h_ui = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, ui_tid_);
        if (!h_ui) return;

        const uint32_t kMaxSamples = max_samples_ ? max_samples_ : 450u;
        const uint64_t kTimeoutMs  = timeout_ms_  ? static_cast<uint64_t>(timeout_ms_) : 25000ULL;
        const bool     kAnyMsg     = sample_any_msg_;
        std::vector<RawStackSample> samples;
        samples.reserve(kMaxSamples);

        const uint64_t t_start = GetTickCount64();
        while (!stop_.load(std::memory_order_acquire) &&
               samples.size() < kMaxSamples &&
               (GetTickCount64() - t_start) < kTimeoutMs) {
            if (!kAnyMsg && in_wmpaint_.load(std::memory_order_acquire) == 0u) {
                Sleep(1);
                continue;
            }
            if (SuspendThread(h_ui) != static_cast<DWORD>(-1)) {
                RawStackSample s{};
                bool got = false;
                // Re-check after suspend; ZERO heap allocs or locks while h_ui is suspended!
                if (kAnyMsg || in_wmpaint_.load(std::memory_order_acquire) != 0u) {
                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                    if (GetThreadContext(h_ui, &ctx)) {
                        s.depth = capture_stack_seh(&ctx, mods.data(), mods.size(), s.frames, 12u);
                        if (s.depth > 0) {
                            for (uint32_t k = 0; k < s.depth; ++k) {
                                s.frames[k] = find_pdata_fn_va_seh(mods.data(), mods.size(), s.frames[k]);
                            }
                            got = true;
                        }
                    }
                }
                ResumeThread(h_ui);
                if (got) {
                    samples.push_back(s);
                }
            }
            Sleep(1);
        }
        CloseHandle(h_ui);
        if (samples.empty()) return;

        std::unordered_map<uint64_t, uint32_t> leaf_cnt;
        std::unordered_map<uint64_t, uint32_t> incl_cnt;
        std::unordered_map<std::string, uint32_t> stack_cnt;

        for (const auto& s : samples) {
            leaf_cnt[s.frames[0]]++;
            uint64_t seen[12]{};
            uint32_t sn = 0;
            std::string chain;
            const uint32_t lim = (s.depth < 8u) ? s.depth : 8u;
            for (uint32_t k = 0; k < s.depth; ++k) {
                bool dup = false;
                for (uint32_t j = 0; j < sn; ++j) if (seen[j] == s.frames[k]) { dup = true; break; }
                if (!dup && sn < 12u) { seen[sn++] = s.frames[k]; incl_cnt[s.frames[k]]++; }
                if (k < lim) {
                    if (k > 0) chain += " <- ";
                    chain += fmt_addr(s.frames[k], mods, exe_base_);
                }
            }
            stack_cnt[chain]++;
        }

        const char* dst_path = out_path_.empty() ? paths::wmpaint_hotspots_u8() : out_path_.c_str();
        FILE* f = nullptr;
        if (fopen_s(&f, dst_path, "wb") != 0 || !f) return;
        const double denom = static_cast<double>(samples.size());
        std::fprintf(f, "# CSP-Turbo %s Live Call-Stack Profile (samples=%zu, ui_tid=%lu, exe=0x%llX)\n\n",
                     kAnyMsg ? "Full-UI" : "WM_PAINT-Only",
                     samples.size(), static_cast<unsigned long>(ui_tid_), static_cast<unsigned long long>(exe_base_));

        auto dump_map = [&](const char* title, const std::unordered_map<uint64_t, uint32_t>& mp) {
            std::vector<std::pair<uint64_t, uint32_t>> v(mp.begin(), mp.end());
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            std::fprintf(f, "=== %s ===\n", title);
            const size_t n = std::min<size_t>(v.size(), 25u);
            for (size_t i = 0; i < n; ++i) {
                const auto s = fmt_addr(v[i].first, mods, exe_base_);
                std::fprintf(f, "  %5.1f%% (%4u)  %s\n", (100.0 * v[i].second) / denom, v[i].second, s.c_str());
            }
            std::fprintf(f, "\n");
        };
        dump_map("TOP SELF (LEAF) INSIDE WM_PAINT", leaf_cnt);
        dump_map("TOP INCLUSIVE INSIDE WM_PAINT", incl_cnt);

        std::vector<std::pair<std::string, uint32_t>> sv(stack_cnt.begin(), stack_cnt.end());
        std::sort(sv.begin(), sv.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        std::fprintf(f, "=== TOP CALL STACKS INSIDE WM_PAINT ===\n");
        const size_t sn = std::min<size_t>(sv.size(), 25u);
        for (size_t i = 0; i < sn; ++i) {
            std::fprintf(f, "  %5.1f%% (%4u)  %s\n", (100.0 * sv[i].second) / denom, sv[i].second, sv[i].first.c_str());
        }
        std::fclose(f);
    }

    std::atomic<uint32_t> in_wmpaint_{0};
    std::atomic<bool>     launched_{false};
    std::atomic<bool>     stop_{false};
    DWORD                 ui_tid_         = 0;
    uint64_t              exe_base_       = 0;
    uint32_t              max_samples_    = 450u;
    uint32_t              timeout_ms_     = 25000u;
    bool                  sample_any_msg_ = false;
    std::string           out_path_;
    HANDLE                thread_         = nullptr;
};
#endif

// ============================================================================
// ZERO-OVERHEAD SLOW-PIN FORENSIC EVENT RECORDER (v3.7.44)
// Captures the exact microsecond-by-microsecond timeline (MSG arrival + msg->time
// + prev wall/CPU us + InvalidateRectInner rect & top-2 CSP caller RVAs + E69
// decisions + WM_PAINT entry) inside slow canvas Pan, Brush, and UI frames,
// plus fast baselines, into 5 isolated rings so pan/brush/UI never overwrite
// each other! Writes csp_slow_pin_trace.log on background flush.
// ============================================================================
struct SlowPinEvent {
    uint32_t dt_us;        // us since previous canvas blit end
    uint32_t msg_id;       // MSG: msg->message | INV: is_first_dirty | E69: pm_id | PAINT: e69_driven
    uint32_t wp_lo;        // MSG: wParam low32 | INV: (x0<<16)|(y0&0xFFFF) | E69: since_start_us
    uint32_t aux;          // MSG: (age_ms<<16)|flags | INV: (w<<16)|(h&0xFFFF) | E69: (should<<24)|(did<<16)|(since_end&0xFFFF)
    int16_t  px;           // MSG: msg->pt.x
    int16_t  py;           // MSG: msg->pt.y
    uint32_t msg_time_ms;  // MSG: msg->time | INV: caller_rva_0 | E69: vblank_target_us
    uint32_t prev_wall_us; // MSG: wall us since prev PreTranslate exit | INV: caller_rva_1
    uint32_t prev_cpu_us;  // MSG: thread CPU us since prev PreTranslate exit
    uint8_t  kind;         // 1=MSG, 2=INV, 3=E69, 4=PAINT
    uint8_t  pad[3];
};

struct SlowPinFrame {
    static constexpr uint32_t kMaxEvents = 64u;

    uint32_t seq;
    uint32_t dt_us;
    uint32_t wait_in_us;
    uint32_t proc_in_us;
    uint32_t wait_p_us;
    uint32_t render_us;
    uint32_t blit_us;
    int32_t  rx, ry, rw, rh;
    uint16_t in_m;
    uint16_t in_wt;
    uint16_t in_82;
    int16_t  mdx;
    int16_t  mdy;
    uint8_t  e69_driven;
    uint8_t  vp_changed;
    uint32_t ev_wr;        // total events pushed (ring holds last min(ev_wr, 64))
    uint32_t inv_bt_count;
    uint64_t frame_start_qpc;
    uint32_t valid;
    uint32_t pad0;
    SlowPinEvent events[kMaxEvents];
};

class SlowPinForensicRecorder {
public:
    static constexpr uint32_t kSlowCap = 8u;
    static constexpr uint32_t kFastCap = 2u;
    static constexpr uint32_t kTotalSlots = kSlowCap * 3u + kFastCap * 2u; // 28 slots

    SlowPinForensicRecorder() noexcept {
        std::memset(this, 0, sizeof(*this));
    }

    void reset() noexcept {
        while (lock_.test_and_set(std::memory_order_acquire)) {}
        std::memset(&cur_, 0, sizeof(cur_));
        std::memset(slots_, 0, sizeof(slots_));
        std::memset(wr_, 0, sizeof(wr_));
        total_saved_.store(0, std::memory_order_relaxed);
        last_flush_saved_.store(0, std::memory_order_relaxed);
        last_flush_tick_.store(0, std::memory_order_relaxed);
        lock_.clear(std::memory_order_release);
    }

    // Strictly UI thread (single writer to cur_)
    void note_msg(
        uint64_t now_qpc, uint64_t qpc_freq,
        UINT mm, uint32_t wp_lo, int32_t px, int32_t py,
        uint32_t msg_time_ms, uint32_t now_tick_ms,
        uint16_t flags, uint32_t prev_wall_us, uint32_t prev_cpu_us
    ) noexcept {
        if (cur_.frame_start_qpc == 0ULL) cur_.frame_start_qpc = now_qpc;
        SlowPinEvent ev{};
        ev.kind         = 1u;
        ev.dt_us        = qpc_dt_us(now_qpc, cur_.frame_start_qpc, qpc_freq);
        ev.msg_id       = static_cast<uint32_t>(mm);
        ev.wp_lo        = wp_lo;
        const uint32_t age_ms = (now_tick_ms >= msg_time_ms && (now_tick_ms - msg_time_ms) < 60000u)
            ? (now_tick_ms - msg_time_ms) : 0u;
        ev.aux          = ((std::min<uint32_t>(age_ms, 65535u)) << 16) | static_cast<uint32_t>(flags);
        ev.px           = static_cast<int16_t>(std::clamp<int32_t>(px, -32768, 32767));
        ev.py           = static_cast<int16_t>(std::clamp<int32_t>(py, -32768, 32767));
        ev.msg_time_ms  = msg_time_ms;
        ev.prev_wall_us = prev_wall_us;
        ev.prev_cpu_us  = prev_cpu_us;
        push_event(ev);
    }

    void note_inv(
        uint64_t now_qpc, uint64_t qpc_freq,
        int32_t x0, int32_t y0, int32_t w, int32_t h,
        bool is_first_dirty, uint64_t exe_base, uint64_t exe_end,
        bool capture_bt = false
    ) noexcept {
        if (cur_.frame_start_qpc == 0ULL) cur_.frame_start_qpc = now_qpc;
        uint32_t rva0 = 0u, rva1 = 0u;
        if (is_first_dirty) cur_.inv_bt_count = 0u;
        // v3.8.6 FIX: Never run 4x RtlCaptureStackBackTrace(10 frames) unconditionally on every brush dab!
        // Live trace proved INV #1..#4 burned ~100-120us (35-45% of WT_PACKET CPU) per dab!
        if (capture_bt && exe_base != 0ULL && exe_end > exe_base && (is_first_dirty || cur_.inv_bt_count < 4u)) {
            ++cur_.inv_bt_count;
            void* bt[10]{};
            const USHORT n = RtlCaptureStackBackTrace(1u, 10u, bt, nullptr);
            for (USHORT i = 0; i < n; ++i) {
                const uint64_t ra = reinterpret_cast<uint64_t>(bt[i]);
                if (ra >= exe_base && ra < exe_end) {
                    const uint32_t rva = static_cast<uint32_t>(ra - exe_base);
                    if (rva0 == 0u) rva0 = rva;
                    else if (rva1 == 0u) { rva1 = rva; break; }
                }
            }
        }
        SlowPinEvent ev{};
        ev.kind         = 2u;
        ev.dt_us        = qpc_dt_us(now_qpc, cur_.frame_start_qpc, qpc_freq);
        ev.msg_id       = is_first_dirty ? 1u : 0u;
        ev.wp_lo        = (static_cast<uint32_t>(static_cast<uint16_t>(x0)) << 16) |
                           static_cast<uint32_t>(static_cast<uint16_t>(y0));
        ev.aux          = (static_cast<uint32_t>(static_cast<uint16_t>(w)) << 16) |
                           static_cast<uint32_t>(static_cast<uint16_t>(h));
        ev.msg_time_ms  = rva0;
        ev.prev_wall_us = rva1;
        push_event(ev);
    }

    void note_e69(
        uint64_t now_qpc, uint64_t qpc_freq,
        UINT pm_id, uint64_t since_start_us, uint64_t since_end_us,
        uint64_t vblank_target_us, bool should_flush, bool did_flush
    ) noexcept {
        if (cur_.frame_start_qpc == 0ULL) cur_.frame_start_qpc = now_qpc;
        SlowPinEvent ev{};
        ev.kind         = 3u;
        ev.dt_us        = qpc_dt_us(now_qpc, cur_.frame_start_qpc, qpc_freq);
        ev.msg_id       = static_cast<uint32_t>(pm_id);
        ev.wp_lo        = static_cast<uint32_t>(std::min<uint64_t>(since_start_us, 999999ULL));
        ev.aux          = ((should_flush ? 1u : 0u) << 24) | ((did_flush ? 1u : 0u) << 16) |
                           static_cast<uint32_t>(std::min<uint64_t>(since_end_us, 65535ULL));
        ev.msg_time_ms  = static_cast<uint32_t>(std::min<uint64_t>(vblank_target_us, 999999ULL));
        push_event(ev);
    }

    void note_paint_enter(uint64_t now_qpc, uint64_t qpc_freq, bool e69_driven) noexcept {
        if (cur_.frame_start_qpc == 0ULL) cur_.frame_start_qpc = now_qpc;
        SlowPinEvent ev{};
        ev.kind   = 4u;
        ev.dt_us  = qpc_dt_us(now_qpc, cur_.frame_start_qpc, qpc_freq);
        ev.msg_id = e69_driven ? 1u : 0u;
        push_event(ev);
    }

    // Called on UI thread right after TopDownFrameTracer::record_frame(rec, ...)
    void finish_frame(const TopDownFrameRec& rec, uint64_t end_qpc) noexcept {
        // Classify active non-idle frames (ignore >150ms pauses between gestures)
        if (rec.dt_us > 0u && rec.dt_us <= 150000u && rec.live_on != 0u && cur_.ev_wr > 0u) {
            const bool is_canvas_full = (rec.ry < 400 && rec.rw >= 2400 && rec.rh >= 1100);
            const bool is_ui_panel    = (rec.ry >= 1470 || (rec.ry >= 1400 && rec.rw >= 800 && rec.rh < 500));
            const bool is_canvas_part = (!is_canvas_full && !is_ui_panel &&
                                         rec.ry < 1470 && rec.rw >= 24 && rec.rh >= 24);
            const bool is_slow        = (rec.proc_in_us >= 5000u || rec.dt_us >= 10000u);
            const bool is_fast_base   = (rec.proc_in_us < 2000u && rec.dt_us >= 1000u && rec.dt_us < 8000u &&
                                         (rec.in_mouse > 0u || rec.in_wt > 0u));

            int bucket = -1;
            if (is_canvas_full)      bucket = is_slow ? 0 : (is_fast_base ? 3 : -1);
            else if (is_canvas_part) bucket = is_slow ? 1 : (is_fast_base ? 4 : -1);
            else if (is_ui_panel)    bucket = is_slow ? 2 : -1;

            if (bucket >= 0) {
                cur_.seq        = rec.seq;
                cur_.dt_us      = rec.dt_us;
                cur_.wait_in_us = rec.wait_in_us;
                cur_.proc_in_us = rec.proc_in_us;
                cur_.wait_p_us  = rec.wait_p_us;
                cur_.render_us  = rec.render_us;
                cur_.blit_us    = rec.blit_us;
                cur_.rx         = rec.rx;
                cur_.ry         = rec.ry;
                cur_.rw         = rec.rw;
                cur_.rh         = rec.rh;
                cur_.in_m       = rec.in_mouse;
                cur_.in_wt      = rec.in_wt;
                cur_.in_82      = rec.in_8002;
                cur_.mdx        = rec.mouse_dx;
                cur_.mdy        = rec.mouse_dy;
                cur_.e69_driven = rec.e69_driven;
                cur_.vp_changed = rec.vp_changed;
                cur_.valid      = 1u;

                // Try-lock so UI thread NEVER waits on background log flusher!
                if (!lock_.test_and_set(std::memory_order_acquire)) {
                    const uint32_t base = bucket_base(bucket);
                    const uint32_t cap  = bucket_cap(bucket);
                    const uint32_t slot = base + (wr_[bucket] % cap);
                    ++wr_[bucket];
                    slots_[slot] = cur_;
                    lock_.clear(std::memory_order_release);
                    total_saved_.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
        // Reset scratch for next frame
        cur_.ev_wr           = 0u;
        cur_.inv_bt_count    = 0u;
        cur_.frame_start_qpc = end_qpc;
        cur_.valid           = 0u;
    }

    void maybe_flush_log(const char* path, bool force = false) noexcept {
        const uint32_t saved = total_saved_.load(std::memory_order_relaxed);
        if (saved == 0u) return;
        const uint64_t now_ms = GetTickCount64();
        uint64_t prev_ms = last_flush_tick_.load(std::memory_order_relaxed);
        if (!force && (now_ms - prev_ms < 2500ULL)) return;
        if (!force && saved == last_flush_saved_.load(std::memory_order_relaxed)) return;
        if (!last_flush_tick_.compare_exchange_strong(prev_ms, now_ms, std::memory_order_relaxed)) return;
        last_flush_saved_.store(saved, std::memory_order_relaxed);

        // Snapshot 28 slots under brief spinlock (~15us), format lock-free!
        std::vector<SlowPinFrame> snap(kTotalSlots);
        uint32_t wr_snap[5]{};
        while (lock_.test_and_set(std::memory_order_acquire)) {}
        std::memcpy(snap.data(), slots_, sizeof(slots_));
        std::memcpy(wr_snap, wr_, sizeof(wr_));
        lock_.clear(std::memory_order_release);

        FILE* f = nullptr;
        if (fopen_s(&f, path, "wb") != 0 || !f) return;
        std::fprintf(f, "# CSP-Turbo v3.7.45 Microsecond Slow-Pin Forensic Trace (total_saved=%u)\n", saved);
        std::fprintf(f, "# Flags on MSG: S=SpaceHeld L=LMBDown C=CanvasHwnd D=DirtyPend | age=GetTickCount()-msg->time(ms)\n");
        std::fprintf(f, "# INV rva0/rva1: CLIPStudioPaint.exe VA = 0x140000000 + rva\n\n");

        static const char* kBucketNames[5] = {
            "CANVAS_PAN_SLOW (full_vp, pin>=5ms or dt>=10ms)",
            "CANVAS_BRUSH_SLOW (partial canvas, pin>=5ms or dt>=10ms)",
            "UI_PANEL_SLOW (timeline/palette, pin>=5ms or dt>=10ms)",
            "CANVAS_PAN_FAST_BASELINE (full_vp, pin<2ms & dt<8ms)",
            "CANVAS_BRUSH_FAST_BASELINE (partial canvas, pin<2ms & dt<8ms)"
        };

        for (int b = 0; b < 5; ++b) {
            const uint32_t base = bucket_base(b);
            const uint32_t cap  = bucket_cap(b);
            const uint32_t tot  = wr_snap[b];
            const uint32_t cnt  = (tot < cap) ? tot : cap;
            std::fprintf(f, "==================== %s (captured=%u/%u total=%u) ====================\n",
                         kBucketNames[b], cnt, cap, tot);
            if (cnt == 0u) {
                std::fprintf(f, "  (none yet)\n\n");
                continue;
            }
            const uint32_t start = tot - cnt;
            for (uint32_t k = 0; k < cnt; ++k) {
                const SlowPinFrame& fr = snap[base + ((start + k) % cap)];
                if (!fr.valid) continue;
                std::fprintf(f,
                    "--- FRAME seq=%u dt=%.2fms rect=%d:%d:%dx%d e69=%u vpChg=%u | win=%.2f pin=%.2f wp=%.2f rend=%.2f blit=%.2f | inM=%u inWT=%u in82=%u mD=(%d,%d) evs=%u ---\n",
                    fr.seq, fr.dt_us / 1000.0, fr.rx, fr.ry, fr.rw, fr.rh,
                    fr.e69_driven, fr.vp_changed,
                    fr.wait_in_us / 1000.0, fr.proc_in_us / 1000.0, fr.wait_p_us / 1000.0,
                    fr.render_us / 1000.0, fr.blit_us / 1000.0,
                    fr.in_m, fr.in_wt, fr.in_82, static_cast<int>(fr.mdx), static_cast<int>(fr.mdy),
                    fr.ev_wr);
                const uint32_t ev_cnt   = (fr.ev_wr < SlowPinFrame::kMaxEvents) ? fr.ev_wr : SlowPinFrame::kMaxEvents;
                const uint32_t ev_start = fr.ev_wr - ev_cnt;
                uint32_t prev_msg_time = 0u;
                bool have_prev_mt = false;
                for (uint32_t i = 0; i < ev_cnt; ++i) {
                    const SlowPinEvent& e = fr.events[(ev_start + i) & (SlowPinFrame::kMaxEvents - 1u)];
                    if (e.kind == 1u) {
                        const uint32_t age_ms = (e.aux >> 16) & 0xFFFFu;
                        const uint32_t fl     = e.aux & 0xFFFFu;
                        const int32_t dmt = have_prev_mt ? static_cast<int32_t>(e.msg_time_ms - prev_msg_time) : 0;
                        prev_msg_time = e.msg_time_ms;
                        have_prev_mt  = true;
                        std::fprintf(f,
                            "  +%7.2fms MSG %-10s(0x%04X) wp=0x%04X pt=(%4d,%4d) mt=%u(d=%+dms age=%ums) fl=%c%c%c%c prev(w=%.2f c=%.2f)\n",
                            e.dt_us / 1000.0, msg_name(e.msg_id), e.msg_id, e.wp_lo,
                            static_cast<int>(e.px), static_cast<int>(e.py),
                            e.msg_time_ms, dmt, age_ms,
                            (fl & 1u) ? 'S' : '.', (fl & 2u) ? 'L' : '.',
                            (fl & 4u) ? 'C' : '.', (fl & 8u) ? 'D' : '.',
                            e.prev_wall_us / 1000.0, e.prev_cpu_us / 1000.0);
                    } else if (e.kind == 2u) {
                        const int16_t ix = static_cast<int16_t>((e.wp_lo >> 16) & 0xFFFFu);
                        const int16_t iy = static_cast<int16_t>(e.wp_lo & 0xFFFFu);
                        const int16_t iw = static_cast<int16_t>((e.aux >> 16) & 0xFFFFu);
                        const int16_t ih = static_cast<int16_t>(e.aux & 0xFFFFu);
                        std::fprintf(f,
                            "  +%7.2fms INV %s rect=%d:%d:%dx%d callers=0x%llX,0x%llX\n",
                            e.dt_us / 1000.0, (e.msg_id ? "FIRST_DIRTY" : "dirty      "),
                            static_cast<int>(ix), static_cast<int>(iy), static_cast<int>(iw), static_cast<int>(ih),
                            e.msg_time_ms ? (0x140000000ULL + e.msg_time_ms) : 0ULL,
                            e.prev_wall_us ? (0x140000000ULL + e.prev_wall_us) : 0ULL);
                    } else if (e.kind == 3u) {
                        const uint32_t sh = (e.aux >> 24) & 1u;
                        const uint32_t df = (e.aux >> 16) & 1u;
                        const uint32_t se = e.aux & 0xFFFFu;
                        std::fprintf(f,
                            "  +%7.2fms E69 pm=0x%04X sinceStart=%.2fms sinceEnd=%.2fms tgt=%.2fms should=%u did=%u\n",
                            e.dt_us / 1000.0, e.msg_id, e.wp_lo / 1000.0, se / 1000.0,
                            e.msg_time_ms / 1000.0, sh, df);
                    } else if (e.kind == 4u) {
                        std::fprintf(f,
                            "  +%7.2fms PAINT_ENTER e69=%u\n",
                            e.dt_us / 1000.0, e.msg_id);
                    }
                }
                std::fprintf(f, "\n");
            }
        }
        std::fclose(f);
    }

    uint32_t total_saved() const noexcept { return total_saved_.load(std::memory_order_relaxed); }

private:
    static uint32_t bucket_base(int b) noexcept {
        static constexpr uint32_t kBases[5] = { 0u, 8u, 16u, 24u, 26u };
        return kBases[b];
    }
    static uint32_t bucket_cap(int b) noexcept {
        return (b < 3) ? kSlowCap : kFastCap;
    }
    static uint32_t qpc_dt_us(uint64_t now_qpc, uint64_t start_qpc, uint64_t qpc_freq) noexcept {
        if (now_qpc <= start_qpc || qpc_freq == 0ULL) return 0u;
        const uint64_t us = ((now_qpc - start_qpc) * 1000000ULL) / qpc_freq;
        return static_cast<uint32_t>(std::min<uint64_t>(us, 9999999ULL));
    }
    static const char* msg_name(uint32_t mm) noexcept {
        switch (mm) {
            case WM_MOUSEMOVE:   return "MOUSEMOVE";
            case WM_LBUTTONDOWN: return "LBTNDOWN";
            case WM_LBUTTONUP:   return "LBTNUP";
            case WM_RBUTTONDOWN: return "RBTNDOWN";
            case WM_MBUTTONDOWN: return "MBTNDOWN";
            case WM_MOUSEWHEEL:  return "WHEEL";
            case WM_PAINT:       return "WM_PAINT";
            case WM_TIMER:       return "WM_TIMER";
            case WM_SETCURSOR:   return "SETCURSOR";
            case WM_KEYDOWN:     return "KEYDOWN";
            case WM_KEYUP:       return "KEYUP";
            case WM_INPUT:       return "WM_INPUT";
            case 0x0245u:        return "PTR_UPD";
            case 0x7FF0u:        return "WT_PACKET";
            case 0x8002u:        return "CSP_8002";
            case 0x800Cu:        return "CSP_800C";
            default:             return "OTHER";
        }
    }
    void push_event(const SlowPinEvent& ev) noexcept {
        const uint32_t idx = cur_.ev_wr++;
        cur_.events[idx & (SlowPinFrame::kMaxEvents - 1u)] = ev;
    }

    SlowPinFrame          cur_;
    SlowPinFrame          slots_[kTotalSlots];
    uint32_t              wr_[5];
    std::atomic_flag      lock_;
    std::atomic<uint32_t> total_saved_;
    std::atomic<uint32_t> last_flush_saved_;
    std::atomic<uint64_t> last_flush_tick_;
};

} // namespace csp_turbo
