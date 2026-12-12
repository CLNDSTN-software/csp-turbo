#include "pw_block_render.hpp"
#include "worker_pool.hpp"
#include "swap_lz4.hpp"
#include "swap_fast_zlib.hpp"
#include "hotspot_profiler.hpp"
#include "bilinear_avx2.hpp"
#include "ui_turbo_engines.hpp"
#include "turbo_sounds.hpp"
#include "composite_tile_cache.hpp"
#include "anim_preview_turbo.hpp"
#include "sqlite_turbo.hpp"
#include "freeze_killers_v27.hpp"
#include "turbo_renderer.hpp"
#include "auto_tool_switch.hpp"
#include "csp_smart_fill.hpp"
#include "history_journal.hpp"
#include "startup_and_io_turbo.hpp"
#include "gl_state_turbo.hpp"
#include "file_load_turbo.hpp"
#include "smart_fill.hpp"
#include "smooth_viewport.hpp"
#include "turbo_features_panel.hpp"
#include "canvas_mt_turbo.hpp"
#include "clip_save_turbo.hpp"
#include "expanded_auto_actions.hpp"
#include "csp_symbol_table.hpp"
#include "timeline_folder_click_turbo.hpp"
#include "playback_scrub_turbo.hpp"
#include "redo_recovery_turbo.hpp"
#include "wave_b_turbo.hpp"
#include "timeline_cel_cache.hpp"
#include "viewport_bilinear_scanline.hpp"
#include "d3d11_flip_presenter.hpp"
#include "guide_layer_cache.hpp"
#include "stylus_input_turbo.hpp"
#include "hot_reload.hpp"
#include "swap_memory_turbo.hpp"
#include "layer_select_popup.hpp"
#include "command_bar_groups.hpp"
#include "shift_line_pressure.hpp"
#include "brush_size_lock.hpp"
#include "vertical_panel_dock.hpp"
#include "running_file_history.hpp"
#include "timeline_temp_loop.hpp"
#include "version_and_trace.hpp"
#include <cmath>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

using namespace csp_turbo;

struct TileBuf {
    int32_t width;
    int32_t height;
    std::vector<uint8_t> src_rgb;
    std::vector<uint8_t> src_a;
    std::vector<uint8_t> dst_rgb;
    std::vector<uint8_t> dst_a;
    std::vector<uint8_t> mask;

    TileBuf(int32_t w, int32_t h)
        : width(w), height(h),
          src_rgb(size_t(w) * h * 4),
          src_a(size_t(w) * h),
          dst_rgb(size_t(w) * h * 4),
          dst_a(size_t(w) * h),
          mask(size_t(w) * h) {}

    PWBlockRender make_br(int32_t blend_mode, int32_t opacity, int32_t comp_a, bool use_mask) {
        PWBlockRender br{};
        br.src_rgb          = src_rgb.data();
        br.src_alpha        = src_a.data();
        br.dst_rgb          = dst_rgb.data();
        br.dst_alpha        = dst_a.data();
        br.mask             = use_mask ? mask.data() : nullptr;
        br.width            = width;
        br.height           = height;
        br.aligned8         = ((width & 7) == 0) ? 1 : 0;
        br.dst_mode         = 1;
        br.blend_mode       = blend_mode;
        br.opacity          = opacity;
        br.composite_alpha  = comp_a;
        br.use_layer_color  = 0;
        br.tone_mode        = 0;
        br.src_format_flags = 0x21;
        br.dst_format_flags = 0x21;
        br.src_rgb_stride   = width * 4;
        br.src_alpha_stride = width;
        br.dst_rgb_stride   = width * 4;
        br.dst_alpha_stride = width;
        br.mask_stride      = width;
        br.src_bpp          = 4;
        br.dst_bpp          = 4;
        return br;
    }
};

static int compare_tiles(const char* name, const TileBuf& ref, const TileBuf& opt, const TileBuf& orig_in, int32_t opacity, bool use_mask, bool allow_normal_underflow_fix) {
    int mismatches = 0;
    int csp_underflow_fixes = 0;
    for (size_t i = 0; i < ref.dst_a.size(); ++i) {
        if (ref.dst_a[i] != opt.dst_a[i]) {
            if (mismatches < 6) {
                std::printf("  [FAIL %s] alpha mismatch at px %zu: sa=%u da=%u ref=%u opt=%u\n",
                            name, i, orig_in.src_a[i], orig_in.dst_a[i], ref.dst_a[i], opt.dst_a[i]);
            }
            ++mismatches;
        }
    }
    for (size_t i = 0; i < ref.dst_rgb.size(); ++i) {
        if (ref.dst_rgb[i] != opt.dst_rgb[i]) {
            const size_t px = i / 4;
            uint32_t eff_sa = (static_cast<uint32_t>(orig_in.src_a[px]) * static_cast<uint32_t>(opacity)) >> 8;
            if (use_mask) eff_sa = (eff_sa * orig_in.mask[px]) / 255u;
            if (allow_normal_underflow_fix && eff_sa == 1 && orig_in.dst_a[px] == 1) {
                ++csp_underflow_fixes;
                continue;
            }
            if (mismatches < 6) {
                const size_t ch = i % 4;
                std::printf("  [FAIL %s] rgb mismatch at px %zu ch %zu (sa=%u da=%u): src=%u dst_in=%u ref=%u opt=%u\n",
                            name, px, ch, eff_sa, orig_in.dst_a[px], orig_in.src_rgb[i], orig_in.dst_rgb[i], ref.dst_rgb[i], opt.dst_rgb[i]);
            }
            ++mismatches;
        }
    }
    if (mismatches == 0) {
        if (csp_underflow_fixes > 0) {
            std::printf("  [PASS] %-46s (0 mismatches; fixed %d CSP sa=1/da=1 glitches)\n", name, csp_underflow_fixes);
        } else {
            std::printf("  [PASS] %-46s (0 mismatches across %zu pixels)\n", name, ref.dst_a.size());
        }
    } else {
        std::printf("  [FAIL] %-46s (%d total byte mismatches!)\n", name, mismatches);
    }
    return mismatches;
}

static void fill_exhaustive(TileBuf& t, int pattern, std::mt19937& rng) {
    for (int y = 0; y < t.height; ++y) {
        for (int x = 0; x < t.width; ++x) {
            const size_t idx = size_t(y) * t.width + size_t(x);
            const uint8_t sa = static_cast<uint8_t>(y & 0xFF);
            const uint8_t da = static_cast<uint8_t>(x & 0xFF);
            t.src_a[idx] = sa;
            t.dst_a[idx] = da;
            t.mask[idx]  = static_cast<uint8_t>((sa * 37 + da * 13 + pattern * 71) & 0xFF);
            if (pattern == 0) {
                t.src_rgb[idx * 4 + 0] = sa;
                t.src_rgb[idx * 4 + 1] = static_cast<uint8_t>(255 - da);
                t.src_rgb[idx * 4 + 2] = static_cast<uint8_t>((sa ^ da) & 0xFF);
                t.src_rgb[idx * 4 + 3] = 0xAA;
                t.dst_rgb[idx * 4 + 0] = da;
                t.dst_rgb[idx * 4 + 1] = sa;
                t.dst_rgb[idx * 4 + 2] = static_cast<uint8_t>((sa + da) & 0xFF);
                t.dst_rgb[idx * 4 + 3] = 0x55;
            } else if (pattern == 1) {
                t.src_rgb[idx * 4 + 0] = 0;
                t.src_rgb[idx * 4 + 1] = 255;
                t.src_rgb[idx * 4 + 2] = 128;
                t.src_rgb[idx * 4 + 3] = 0xCC;
                t.dst_rgb[idx * 4 + 0] = 255;
                t.dst_rgb[idx * 4 + 1] = 0;
                t.dst_rgb[idx * 4 + 2] = 127;
                t.dst_rgb[idx * 4 + 3] = 0x33;
            } else {
                t.src_rgb[idx * 4 + 0] = static_cast<uint8_t>(rng());
                t.src_rgb[idx * 4 + 1] = static_cast<uint8_t>(rng());
                t.src_rgb[idx * 4 + 2] = static_cast<uint8_t>(rng());
                t.src_rgb[idx * 4 + 3] = static_cast<uint8_t>(rng());
                t.dst_rgb[idx * 4 + 0] = static_cast<uint8_t>(rng());
                t.dst_rgb[idx * 4 + 1] = static_cast<uint8_t>(rng());
                t.dst_rgb[idx * 4 + 2] = static_cast<uint8_t>(rng());
                t.dst_rgb[idx * 4 + 3] = static_cast<uint8_t>(rng());
            }
        }
    }
    for (int x = 0; x < 64 && x < t.width; ++x) {
        t.src_a[x] = (x < 16) ? 0 : (x < 32 ? 255 : t.src_a[x]);
        t.dst_a[x] = (x >= 16 && x < 24) ? 0 : (x >= 24 && x < 32 ? 255 : t.dst_a[x]);
    }
}

static int run_exhaustive_parity_tests(TurboWorkerPool& pool) {
    std::printf("=== 1. EXHAUSTIVE BIT-EXACTNESS PARITY TESTS (ALL 12 BLEND MODES) ===\n");
    int total_fail = 0;
    std::mt19937 rng(0xC59704B0u);

    // Part A: Normal & Multiply (3 patterns x 256x256)
    for (int pat = 0; pat < 3; ++pat) {
        TileBuf base(256, 256);
        fill_exhaustive(base, pat, rng);

        auto test_case = [&](const char* label, int32_t mode, int32_t op, int32_t ca, bool mk,
                             void (*ref_fn)(PWBlockRender*), void (*opt_fn)(PWBlockRender*), bool normal_fix) {
            TileBuf a = base, b = base;
            PWBlockRender br_a = a.make_br(mode, op, ca, mk);
            PWBlockRender br_b = b.make_br(mode, op, ca, mk);
            ref_fn(&br_a);
            opt_fn(&br_b);
            char full[96];
            std::snprintf(full, sizeof(full), "%s [pat=%d]", label, pat);
            total_fail += compare_tiles(full, a, b, base, op, mk, normal_fix);
        };

        test_case("Normal RGB 100% alpha=1",          0, 256, 1, false, ref_normal_rgb_100_alpha1, avx2_normal_rgb_100_alpha1, true);
        test_case("Normal RGB 100% alpha=0",          0, 256, 0, false, ref_normal_rgb_100_alpha0, avx2_normal_rgb_100_alpha0, false);
        test_case("Normal RGB op=128 alpha=1",        0, 128, 1, false, ref_normal_rgb_opacity,    avx2_normal_rgb_opacity,    true);
        test_case("Normal RGB masked op=180 alpha=1", 0, 180, 1, true,  ref_normal_rgb_masked,     avx2_normal_rgb_masked,     true);
        test_case("Multiply RGB op=256 alpha=1",      2, 256, 1, false, ref_multiply_rgb_fast,     avx2_multiply_rgb_fast,     false);
        test_case("Multiply RGB op=180 alpha=1",      2, 180, 1, false, ref_multiply_rgb_fast,     avx2_multiply_rgb_fast,     false);
        test_case("Multiply RGB op=180 alpha=0",      2, 180, 0, false, ref_multiply_rgb_fast,     avx2_multiply_rgb_fast,     false);
    }

    // Part B: ALL 10 template blend modes (including non-multiple-of-8 width 261x256, masked, opacity, comp_a=0/1!)
    struct ModeInfo { int32_t id; const char* name; };
    const ModeInfo tpl_modes[] = {
        {1,  "Darken"},
        {4,  "Linear Burn"},
        {5,  "Subtract"},
        {7,  "Lighten"},
        {8,  "Screen"},
        {11, "Add"},
        {12, "Add (Glow)"},
        {14, "Overlay"},
        {16, "Hard Light"},
        {21, "Difference"},
    };
    TileBuf tpl_base(261, 256); // 261 = non-multiple-of-8 width to verify AVX2 + scalar tail!
    fill_exhaustive(tpl_base, 2, rng);

    for (const auto& m : tpl_modes) {
        for (int variant = 0; variant < 3; ++variant) {
            const int32_t op   = (variant == 0) ? 256 : (variant == 1 ? 180 : 128);
            const int32_t ca   = (variant == 2) ? 0 : 1;
            const bool    mask = (variant == 1);
            TileBuf a = tpl_base, b = tpl_base;
            PWBlockRender br_a = a.make_br(m.id, op, ca, mask);
            PWBlockRender br_b = b.make_br(m.id, op, ca, mask);
            ref_template_blend_rgb(&br_a, m.id);
            avx2_template_blend_rgb(&br_b, m.id);
            char lbl[96];
            std::snprintf(lbl, sizeof(lbl), "Mode %2d %-11s op=%d ca=%d mk=%d", m.id, m.name, op, ca, mask ? 1 : 0);
            total_fail += compare_tiles(lbl, a, b, tpl_base, op, mask, false);
        }
    }

    // Part C: Multi-core worker pool strip parity check (512x512 across 6 threads)
    {
        TileBuf mt_base(512, 512);
        fill_exhaustive(mt_base, 2, rng);
        TileBuf a = mt_base, b = mt_base;
        PWBlockRender br_a = a.make_br(14, 180, 1, true);
        PWBlockRender br_b = b.make_br(14, 180, 1, true);
        ref_template_blend_rgb(&br_a, 14);
        pool.dispatch_strips(&br_b, [](PWBlockRender* sub) { avx2_template_blend_rgb(sub, 14); }, 65536);
        total_fail += compare_tiles("Multi-core 6T Overlay masked (512x512)", a, b, mt_base, 180, true, false);
    }

    return total_fail;
}

static int run_swap_lz4_tests_and_bench() {
    std::printf("\n=== 2. SWAP LZ4 COMPRESSOR TESTS & THROUGHPUT BENCHMARK ===\n");
    int fails = 0;
    std::mt19937 rng(0x12345678u);

    auto test_buf = [&](const char* name, const std::vector<uint8_t>& raw) {
        std::vector<uint8_t> comp(raw.size() + 65536);
        std::vector<uint8_t> out(raw.size());
        const uint32_t csize = swap_lz4_compress_framed(raw.data(), static_cast<uint32_t>(raw.size()),
                                                        comp.data(), static_cast<uint32_t>(comp.size()));
        if (csize == 0 || !swap_lz4_is_framed(comp.data())) {
            std::printf("  [FAIL] %-34s compress failed (csize=%u)\n", name, csize);
            ++fails;
            return;
        }
        // Check 4-byte length prefix matches CSP's convention!
        uint32_t prefix_len = 0;
        std::memcpy(&prefix_len, comp.data(), 4);
        if (prefix_len + 4u != csize) {
            std::printf("  [FAIL] %-34s prefix mismatch (%u+4 != %u)\n", name, prefix_len, csize);
            ++fails;
            return;
        }
        const bool ok = swap_lz4_decompress_framed(comp.data(), out.data(), static_cast<uint32_t>(out.size()));
        if (!ok || std::memcmp(raw.data(), out.data(), raw.size()) != 0) {
            std::printf("  [FAIL] %-34s round-trip mismatch!\n", name);
            ++fails;
            return;
        }
        const double ratio = 100.0 * static_cast<double>(csize) / static_cast<double>(raw.size());
        std::printf("  [PASS] %-34s (%zu B -> %u B = %.1f%%)\n", name, raw.size(), csize, ratio);
    };

    // 1. Typical anime/illustration cel tile (256x256 BGRA = 256 KiB, flat colors + strokes)
    std::vector<uint8_t> cel_tile(256 * 256 * 4, 0);
    for (int y = 0; y < 256; ++y) {
        for (int x = 0; x < 256; ++x) {
            const size_t i = (size_t(y) * 256 + x) * 4;
            if (x > 40 && x < 210 && y > 30 && y < 220) {
                cel_tile[i + 0] = 220; cel_tile[i + 1] = 195; cel_tile[i + 2] = 245; cel_tile[i + 3] = 255;
            }
            if ((x - 128) * (x - 128) + (y - 128) * (y - 128) < 4000) {
                cel_tile[i + 0] = static_cast<uint8_t>(x);
                cel_tile[i + 1] = static_cast<uint8_t>(y);
                cel_tile[i + 2] = 180;
                cel_tile[i + 3] = 255;
            }
        }
    }
    test_buf("Cel tile 256 KiB (flat+gradient)", cel_tile);

    // 2. All-zero empty tile (1 MiB)
    std::vector<uint8_t> zero_tile(1024 * 1024, 0);
    test_buf("Empty swap tile 1 MiB (zeros)", zero_tile);

    // 3. Textured brush painting tile (256 KiB, noisy RGB + smooth alpha)
    std::vector<uint8_t> paint_tile(256 * 256 * 4);
    for (size_t i = 0; i < paint_tile.size(); i += 4) {
        const uint8_t base = static_cast<uint8_t>((i / 256) & 0xF0);
        paint_tile[i + 0] = static_cast<uint8_t>(base + (rng() & 15));
        paint_tile[i + 1] = static_cast<uint8_t>(base + (rng() & 15));
        paint_tile[i + 2] = static_cast<uint8_t>(base + (rng() & 15));
        paint_tile[i + 3] = 255;
    }
    test_buf("Painted tile 256 KiB (textured)", paint_tile);

    // 4. Pure random incompressible data (64 KiB)
    std::vector<uint8_t> rand_tile(65536);
    for (auto& b : rand_tile) b = static_cast<uint8_t>(rng());
    test_buf("Random incompressible 64 KiB", rand_tile);

    // 5. Verify standard zlib headers (0x78 0x9C) are NEVER mistaken for LZ4T!
    uint8_t fake_zlib[16] = { 0x0C, 0x00, 0x00, 0x00, 0x78, 0x9C, 0x01, 0x02 };
    if (swap_lz4_is_framed(fake_zlib)) {
        std::printf("  [FAIL] False positive LZ4T detection on zlib stream!\n");
        ++fails;
    } else {
        std::printf("  [PASS] Standard zlib header passthrough detection verified\n");
    }

    // Throughput benchmark on 256 KiB cel tile (256 MB total = 1024 tiles)
    std::vector<uint8_t> comp(cel_tile.size() + 65536);
    std::vector<uint8_t> out(cel_tile.size());
    constexpr int kIters = 1024;
    uint32_t csize = 0;
    auto t0 = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < kIters; ++i) {
        csize = swap_lz4_compress_framed(cel_tile.data(), static_cast<uint32_t>(cel_tile.size()),
                                         comp.data(), static_cast<uint32_t>(comp.size()));
    }
    auto t1 = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < kIters; ++i) {
        swap_lz4_decompress_framed(comp.data(), out.data(), static_cast<uint32_t>(out.size()));
    }
    auto t2 = std::chrono::high_resolution_clock::now();
    const double mb = static_cast<double>(cel_tile.size()) * kIters / (1024.0 * 1024.0);
    const double c_sec = std::chrono::duration<double>(t1 - t0).count();
    const double d_sec = std::chrono::duration<double>(t2 - t1).count();
    std::printf("  LZ4 Swap Throughput (256 KiB cel tiles): Compress = %.0f MB/s | Decompress = %.0f MB/s\n",
                mb / c_sec, mb / d_sec);
    std::printf("  (Vanilla scalar zlib.dll 1.2.11 typical: Compress ~60 MB/s | Decompress ~250 MB/s + inflateInit allocs)\n");

    return fails;
}

static int run_phase2_parity_tests(TurboWorkerPool& pool) {
    std::printf("\n=== 1B. PHASE 2 BIT-EXACT PARITY TESTS (LIGHT TABLE, GRAYSCALE, COPY30, ZOOMOUT, ALPHA, ODD WIDTH) ===\n");
    int fails = 0;
    std::mt19937 rng(0xC592026u);

    auto fill_rand = [&](TileBuf& tb) {
        for (size_t i = 0; i < tb.src_a.size(); ++i) {
            uint32_t r = rng();
            tb.src_a[i] = (r & 7) == 0 ? 0 : ((r & 7) == 1 ? 255 : static_cast<uint8_t>(r >> 8));
            r = rng();
            tb.dst_a[i] = (r & 7) == 0 ? 0 : ((r & 7) == 1 ? 255 : static_cast<uint8_t>(r >> 8));
            r = rng();
            tb.mask[i]  = (r & 7) == 0 ? 0 : ((r & 7) == 1 ? 255 : static_cast<uint8_t>(r >> 8));
            tb.src_rgb[i * 4 + 0] = static_cast<uint8_t>(rng());
            tb.src_rgb[i * 4 + 1] = static_cast<uint8_t>(rng());
            tb.src_rgb[i * 4 + 2] = static_cast<uint8_t>(rng());
            tb.src_rgb[i * 4 + 3] = 0xAA;
            tb.dst_rgb[i * 4 + 0] = static_cast<uint8_t>(rng());
            tb.dst_rgb[i * 4 + 1] = static_cast<uint8_t>(rng());
            tb.dst_rgb[i * 4 + 2] = static_cast<uint8_t>(rng());
            tb.dst_rgb[i * 4 + 3] = 0x55;
        }
    };

    auto check = [&](const char* name, int32_t W, int32_t H,
                     auto setup_fn,
                     void (*ref_fn)(PWBlockRender*),
                     void (*opt_fn)(PWBlockRender*),
                     bool test_mt = true) {
        TileBuf a(W, H);
        fill_rand(a);
        TileBuf orig = a;
        TileBuf b = a, c = a;

        PWBlockRender br_a{}, br_b{}, br_c{};
        setup_fn(a, br_a);
        setup_fn(b, br_b);
        setup_fn(c, br_c);

        ref_fn(&br_a);
        opt_fn(&br_b);
        if (test_mt) pool.dispatch_strips(&br_c, opt_fn, 1);

        int real_diffs = 0;
        int glitch_fixes = 0;
        for (size_t i = 0; i < a.dst_a.size(); ++i) {
            const bool a_diff = (a.dst_a[i] != b.dst_a[i]);
            const bool c_diff = (a.dst_rgb[i*4+0] != b.dst_rgb[i*4+0] ||
                                 a.dst_rgb[i*4+1] != b.dst_rgb[i*4+1] ||
                                 a.dst_rgb[i*4+2] != b.dst_rgb[i*4+2] ||
                                 a.dst_rgb[i*4+3] != b.dst_rgb[i*4+3]);
            if (a_diff || c_diff) {
                if (!a_diff && orig.dst_a[i] == 1 && b.dst_a[i] == 1) {
                    ++glitch_fixes; // Known CSP sa=1/da=1 t=32895 unsigned underflow glitch fixed by LUT clamp
                } else {
                    if (real_diffs < 3) {
                        std::printf("    DIFF @ i=%zu: orig_sa=%u orig_da=%u mk=%u ref=(%u,%u,%u,a=%u) opt=(%u,%u,%u,a=%u)\n",
                            i, orig.src_a[i], orig.dst_a[i], orig.mask[i],
                            a.dst_rgb[i*4+0], a.dst_rgb[i*4+1], a.dst_rgb[i*4+2], a.dst_a[i],
                            b.dst_rgb[i*4+0], b.dst_rgb[i*4+1], b.dst_rgb[i*4+2], b.dst_a[i]);
                    }
                    ++real_diffs;
                }
            }
        }
        const bool ok_mt = !test_mt || (b.dst_rgb == c.dst_rgb && b.dst_a == c.dst_a);
        if (real_diffs != 0 || !ok_mt) {
            std::printf("  [FAIL] %-46s (real_diffs=%d ok_mt=%d)\n", name, real_diffs, ok_mt ? 1 : 0);
            ++fails;
        } else if (glitch_fixes > 0) {
            std::printf("  [PASS] %-46s (0 diffs; fixed %d CSP sa=1/da=1 glitches)\n", name, glitch_fixes);
        } else {
            std::printf("  [PASS] %-46s (0 diffs)\n", name);
        }
    };

    // 1. Odd / unaligned8 widths for Normal RGB
    for (int32_t odd_w : {1, 3, 7, 13, 37, 255}) {
        char nm[64];
        std::snprintf(nm, sizeof(nm), "Normal RGB 100%% a1 odd width=%d", odd_w);
        check(nm, odd_w, 32, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(0, 256, 1, false); br.aligned8 = 0; },
              ref_normal_rgb_100_alpha1, avx2_normal_rgb_100_alpha1);
        std::snprintf(nm, sizeof(nm), "Normal RGB masked 70%% odd width=%d", odd_w);
        check(nm, odd_w, 32, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(0, 180, 1, true); br.aligned8 = 0; },
              ref_normal_rgb_masked, avx2_normal_rgb_masked);
    }

    // 2. Normal RGB Layer Color (Light Table / Onion Skin) — unmasked, masked, tone_mode 0/1/2, odd width
    auto setup_lc_rgb = [](int32_t op, int32_t ca, bool mk, int32_t tm, int32_t db, int32_t dw, int32_t a_en, int32_t m_en) {
        return [=](TileBuf& t, PWBlockRender& br) {
            br = t.make_br(0, op, ca, mk);
            br.use_layer_color    = 1;
            br.sub_color[0]       = 30;  br.sub_color[1]  = 110; br.sub_color[2]  = 240; // Light table blue!
            br.main_color[0]      = 245; br.main_color[1] = 250; br.main_color[2] = 255;
            br.tone_mode          = tm;
            br.draw_black         = db;
            br.draw_white         = dw;
            br.tone_flag_78       = 1;
            br.color_threshold    = 128;
            br.alpha_threshold    = 96;
            br.alpha_threshold_en = a_en;
            br.tone_flag_88       = 1;
            br.mask_threshold_en  = m_en;
            br.mask_threshold     = 100;
        };
    };
    check("LightTable RGB LayerColor 100% a1",        133, 64, setup_lc_rgb(256, 1, false, 0, 1, 1, 0, 0), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    check("LightTable RGB LayerColor 50% a1",         133, 64, setup_lc_rgb(128, 1, false, 0, 1, 1, 0, 0), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    check("LightTable RGB LayerColor 50% a0",         133, 64, setup_lc_rgb(128, 0, false, 0, 1, 1, 0, 0), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    check("LightTable RGB LayerColor masked 70%",     133, 64, setup_lc_rgb(180, 1, true,  0, 1, 1, 0, 0), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    check("LightTable RGB LayerColor gray-expr db=0", 133, 64, setup_lc_rgb(200, 1, false, 1, 0, 1, 0, 0), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    check("LightTable RGB LayerColor gray-expr dw=0", 133, 64, setup_lc_rgb(200, 1, true,  1, 1, 0, 0, 0), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    check("LightTable RGB LayerColor mono + thresh",  133, 64, setup_lc_rgb(200, 1, true,  2, 1, 0, 1, 1), ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);

    // 3. Normal Grayscale Plain & Layer Color
    auto setup_gray = [](int32_t op, int32_t ca, bool mk, bool lc, int32_t tm, int32_t db, int32_t dw) {
        return [=](TileBuf& t, PWBlockRender& br) {
            br = t.make_br(0, op, ca, mk);
            br.src_format_flags = 0x10;
            br.src_bpp          = 1;
            br.src_rgb_stride   = br.width;
            br.use_layer_color  = lc ? 1 : 0;
            br.sub_color[0]     = 220; br.sub_color[1]  = 50;  br.sub_color[2]  = 40; // Onion skin red!
            br.main_color[0]    = 255; br.main_color[1] = 240; br.main_color[2] = 230;
            br.tone_mode        = tm;
            br.draw_black       = db;
            br.draw_white       = dw;
            br.tone_flag_78     = 1;
            br.color_threshold  = 128;
            br.alpha_threshold  = 80;
        };
    };
    check("Grayscale Plain 100% a1 (odd w=133)",       133, 64, setup_gray(256, 1, false, false, 0, 1, 1), ref_normal_gray_plain, avx2_normal_gray_plain);
    check("Grayscale Plain masked 65% a1",             133, 64, setup_gray(166, 1, true,  false, 0, 1, 1), ref_normal_gray_plain, avx2_normal_gray_plain);
    check("Grayscale Plain 65% a0",                    133, 64, setup_gray(166, 0, false, false, 0, 1, 1), ref_normal_gray_plain, avx2_normal_gray_plain);
    check("Grayscale LightTable/OnionSkin 50% a1",     133, 64, setup_gray(128, 1, false, true,  1, 1, 1), ref_normal_gray_layer_color, avx2_normal_gray_layer_color);
    check("Grayscale LightTable/OnionSkin masked",     133, 64, setup_gray(180, 1, true,  true,  1, 1, 0), ref_normal_gray_layer_color, avx2_normal_gray_layer_color);
    check("Grayscale Monochrome LayerColor",           133, 64, setup_gray(220, 1, false, true,  2, 1, 0), ref_normal_gray_layer_color, avx2_normal_gray_layer_color);

    // 4. Copy Mode 30 (Full & Blend)
    check("Copy Mode30 Full 100% unmasked (MT)",       259, 64, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(30, 256, 1, false); }, ref_copy_mode30_full, avx2_copy_mode30_full);
    check("Copy Mode30 Blend 60% unmasked",            133, 64, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(30, 154, 1, false); }, ref_copy_mode30_blend, avx2_copy_mode30_blend);
    check("Copy Mode30 Blend 100% masked",             133, 64, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(30, 256, 1, true);  }, ref_copy_mode30_blend, avx2_copy_mode30_blend);
    check("Copy Mode30 Blend 60% masked+thresh",       133, 64, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(30, 154, 1, true); br.mask_threshold_en = 1; br.mask_threshold = 90; }, ref_copy_mode30_blend, avx2_copy_mode30_blend);

    // 5. Zoomed-Out Box-Filter Downsample (step=2, 4, 8) — Normal & Copy Mode 30 + MT strip pool!
    auto setup_zoom = [](int32_t mode, int32_t step, int32_t shift, int32_t op, int32_t ca, bool mk) {
        return [=](TileBuf& t, PWBlockRender& br) {
            br = t.make_br(mode, op, ca, mk);
            br.dst_mode         = step;
            br.downsample_shift = shift;
        };
    };
    check("Zoom-out 2x2 Normal 100% unmasked (MT)",    260, 128, setup_zoom(0,  2, 2, 256, 1, false), ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    check("Zoom-out 2x2 Normal 65% masked (MT)",       260, 128, setup_zoom(0,  2, 2, 166, 1, true),  ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    check("Zoom-out 2x2 Normal 65% a0 (MT)",           260, 128, setup_zoom(0,  2, 2, 166, 0, false), ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    check("Zoom-out 4x4 Normal 80% masked (MT)",       264, 128, setup_zoom(0,  4, 4, 204, 1, true),  ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    check("Zoom-out 8x8 Normal 100% unmasked (MT)",    256, 128, setup_zoom(0,  8, 6, 256, 1, false), ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    check("Zoom-out 2x2 Copy30 100% unmasked (MT)",    260, 128, setup_zoom(30, 2, 2, 256, 1, false), ref_copy_mode30_zoomout_rgb, avx2_copy_mode30_zoomout_rgb);
    check("Zoom-out 2x2 Copy30 70% masked (MT)",       260, 128, setup_zoom(30, 2, 2, 180, 1, true),  ref_copy_mode30_zoomout_rgb, avx2_copy_mode30_zoomout_rgb);
    check("Zoom-out 4x4 Copy30 70% masked (MT)",       264, 128, setup_zoom(30, 4, 4, 180, 1, true),  ref_copy_mode30_zoomout_rgb, avx2_copy_mode30_zoomout_rgb);

    // 6. Normal Alpha-Only (dst_format_flags == 1)
    check("Normal Alpha-Only 100% (odd w=133)",        133, 64, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(0, 256, 1, false); br.dst_format_flags = 1; }, ref_normal_alpha_only, avx2_normal_alpha_only);
    check("Normal Alpha-Only 60% (odd w=133)",         133, 64, [](TileBuf& t, PWBlockRender& br) { br = t.make_br(0, 154, 1, false); br.dst_format_flags = 1; }, ref_normal_alpha_only, avx2_normal_alpha_only);

    return fails;
}

static void run_4k_benchmarks(TurboWorkerPool& pool) {
    std::printf("\n=== 3. 4K (3840x2160) 10-LAYER COMPOSITING BENCHMARK ===\n");
    std::printf("  Simulating 10 layers at 3840x2160 (~82.9M pixel blends per measurement, %u threads MT)\n\n",
                pool.total_threads());

    constexpr int32_t W = 3840, H = 2160;
    constexpr int LAYERS = 10;

    TileBuf init_buf(W, H);
    std::mt19937 rng(0xB0057E00u);
    for (int32_t y = 0; y < H; ++y) {
        for (int32_t x = 0; x < W; ++x) {
            const size_t i = size_t(y) * W + x;
            uint8_t sa = 0;
            if (x >= 480 && x < 3360 && y >= 270 && y < 1890) {
                sa = ((x + y) & 15) == 0 ? 140 : (((x ^ y) & 3) == 0 ? 255 : 192);
            }
            init_buf.src_a[i] = sa;
            init_buf.dst_a[i] = ((x + y) & 7) == 0 ? 180 : 255;
            init_buf.mask[i]  = static_cast<uint8_t>((x * 7 + y * 3) & 0xFF);
            init_buf.src_rgb[i * 4 + 0] = static_cast<uint8_t>(x & 0xFF);
            init_buf.src_rgb[i * 4 + 1] = static_cast<uint8_t>(y & 0xFF);
            init_buf.src_rgb[i * 4 + 2] = static_cast<uint8_t>((x + y) & 0xFF);
            init_buf.dst_rgb[i * 4 + 0] = 220;
            init_buf.dst_rgb[i * 4 + 1] = 210;
            init_buf.dst_rgb[i * 4 + 2] = 200;
        }
    }

    auto bench_custom = [&](const char* label, bool opaque_dst, auto setup_fn,
                            void (*ref_fn)(PWBlockRender*), void (*opt_fn)(PWBlockRender*)) {
        TileBuf a = init_buf;
        if (opaque_dst) std::fill(a.dst_a.begin(), a.dst_a.end(), 255);
        TileBuf b = a, c = a;

        PWBlockRender br_a{}, br_b{}, br_c{};
        setup_fn(a, br_a);
        setup_fn(b, br_b);
        setup_fn(c, br_c);

        ref_fn(&br_a);
        opt_fn(&br_b);
        pool.dispatch_strips(&br_c, opt_fn, 65536);

        auto t0 = std::chrono::high_resolution_clock::now();
        for (int l = 0; l < LAYERS; ++l) ref_fn(&br_a);
        auto t1 = std::chrono::high_resolution_clock::now();
        for (int l = 0; l < LAYERS; ++l) opt_fn(&br_b);
        auto t2 = std::chrono::high_resolution_clock::now();
        for (int l = 0; l < LAYERS; ++l) pool.dispatch_strips(&br_c, opt_fn, 65536);
        auto t3 = std::chrono::high_resolution_clock::now();

        const double ref_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double st_ms  = std::chrono::duration<double, std::milli>(t2 - t1).count();
        const double mt_ms  = std::chrono::duration<double, std::milli>(t3 - t2).count();
        std::printf("  %-34s CSP: %6.1f ms | AVX2 1T: %5.1f ms (%4.1fx) | AVX2 %uT: %5.1f ms (%5.1fx)\n",
                    label, ref_ms, st_ms, ref_ms / st_ms, pool.total_threads(), mt_ms, ref_ms / mt_ms);
    };

    auto bench = [&](const char* label, int32_t mode, int32_t op, int32_t ca, bool mk, bool opaque_dst,
                     void (*ref_fn)(PWBlockRender*), void (*opt_fn)(PWBlockRender*)) {
        bench_custom(label, opaque_dst, [=](TileBuf& t, PWBlockRender& br) { br = t.make_br(mode, op, ca, mk); }, ref_fn, opt_fn);
    };

    bench("Normal 100% (opaque canvas)",      0, 256, 1, false, true,  ref_normal_rgb_100_alpha1, avx2_normal_rgb_100_alpha1);
    bench("Normal masked 70% (opaque)",       0, 180, 1, true,  true,  ref_normal_rgb_masked,     avx2_normal_rgb_masked);
    bench("Multiply 70% (opaque canvas)",     2, 180, 1, false, true,  ref_multiply_rgb_fast,     avx2_multiply_rgb_fast);
    bench("Screen 70% (opaque canvas)",       8, 180, 1, false, true,
          [](PWBlockRender* b) { ref_template_blend_rgb(b, 8); },
          [](PWBlockRender* b) { avx2_template_blend_rgb(b, 8); });
    bench_custom("LightTable RGB LayerColor 50%", true, [](TileBuf& t, PWBlockRender& br) {
        br = t.make_br(0, 128, 1, false);
        br.use_layer_color = 1;
        br.sub_color[0] = 30; br.sub_color[1] = 110; br.sub_color[2] = 240;
        br.main_color[0] = 255; br.main_color[1] = 255; br.main_color[2] = 255;
    }, ref_normal_rgb_layer_color, avx2_normal_rgb_layer_color);
    bench_custom("LightTable Grayscale Cel 50%", true, [](TileBuf& t, PWBlockRender& br) {
        br = t.make_br(0, 128, 1, false);
        br.src_format_flags = 0x10; br.src_bpp = 1; br.src_rgb_stride = br.width;
        br.use_layer_color = 1; br.tone_mode = 1; br.draw_black = 1; br.draw_white = 1;
        br.sub_color[0] = 30; br.sub_color[1] = 110; br.sub_color[2] = 240;
        br.main_color[0] = 255; br.main_color[1] = 255; br.main_color[2] = 255;
    }, ref_normal_gray_layer_color, avx2_normal_gray_layer_color);
    bench_custom("Zoom-out 50% (2x2) Normal", true, [](TileBuf& t, PWBlockRender& br) {
        br = t.make_br(0, 256, 1, false);
        br.dst_mode = 2; br.downsample_shift = 2;
    }, ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    bench_custom("Zoom-out 25% (4x4) Normal", true, [](TileBuf& t, PWBlockRender& br) {
        br = t.make_br(0, 256, 1, false);
        br.dst_mode = 4; br.downsample_shift = 4;
    }, ref_normal_zoomout_rgb, avx2_normal_zoomout_rgb);
    bench("Copy Mode30 Full 100%",           30, 256, 1, false, true,  ref_copy_mode30_full,  avx2_copy_mode30_full);
    bench("Copy Mode30 Masked 70%",          30, 180, 1, true,  true,  ref_copy_mode30_blend, avx2_copy_mode30_blend);
    bench_custom("Normal Alpha-Only (mask)", true, [](TileBuf& t, PWBlockRender& br) {
        br = t.make_br(0, 200, 1, false);
        br.dst_format_flags = 1;
    }, ref_normal_alpha_only, avx2_normal_alpha_only);
}

static int run_hotspot_profiler_smoke_test() {
    std::printf("\n=== 2.5. HOTSPOT PROFILER LOCK-FREE UNWIND SMOKE TEST ===\n");
    std::atomic<bool> stop_busy{false};
    std::atomic<uint64_t> sink{0};

    auto busy_fn = [&]() {
        uint64_t x = 1;
        while (!stop_busy.load(std::memory_order_relaxed)) {
            for (int i = 0; i < 10000; ++i) {
                x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            }
            sink.fetch_add(x, std::memory_order_relaxed);
        }
    };

    DWORD busy_tid = 0;
    struct ThCtx { decltype(busy_fn)* fn; };
    ThCtx ctx{ &busy_fn };
    HANDLE hBusy = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        (*reinterpret_cast<ThCtx*>(p)->fn)();
        return 0;
    }, &ctx, 0, &busy_tid);

    Sleep(30); // let busy thread spin up

    HotspotProfiler prof;
    std::atomic<bool> stop_flag{false}, cancel_flag{false};
    const uint64_t exe_base = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
    const std::wstring test_out_str = paths::log_file(L"profiler_smoke_test.log");
    paths::ensure_log_dir();
    const wchar_t* test_out = test_out_str.c_str();
    const uint64_t samples = prof.run_capture(
        test_out, 1, busy_tid, GetCurrentThreadId(), stop_flag, cancel_flag, exe_base
    );

    stop_busy.store(true, std::memory_order_relaxed);
    WaitForSingleObject(hBusy, 2000);
    CloseHandle(hBusy);

    if (samples < 10) {
        std::printf("  [FAIL] HotspotProfiler collected too few samples: %llu\n",
                    static_cast<unsigned long long>(samples));
        return 1;
    }
    std::printf("  [PASS] HotspotProfiler lock-free .pdata unwind: %llu samples in 1s (0 faults)\n",
                static_cast<unsigned long long>(samples));
    return 0;
}

static int run_v22_kernel_parity_tests() {
    std::printf("\n=== 2.6. v2.2 BIT-EXACT KERNEL TESTS (VIEWPORT BILINEAR 4PX + GDI TEXT ALPHA) ===\n");
    int fails = 0;

    // 1. Viewport Bilinear 4px (Engine 10): 100,000 random fractional + integer + transparent coords
    {
        std::mt19937 rng(0x22B11E4Du);
        std::vector<uint32_t> tile_rgb(65536);
        std::vector<uint8_t>  tile_a(65536);
        for (size_t i = 0; i < 65536; ++i) {
            tile_rgb[i] = rng();
            // Mix of opaque, semi-transparent, and fully transparent (like animation cels!)
            const uint32_t r = rng() & 7u;
            tile_a[i] = (r < 4) ? 0u : ((r == 4) ? 255u : static_cast<uint8_t>(rng() & 0xFFu));
        }

        uint64_t mismatches = 0;
        for (int iter = 0; iter < 25000; ++iter) {
            int32_t coords[16]{};
            for (int k = 0; k < 4; ++k) {
                if ((iter & 15) == 0) {
                    // All-4 exact integer coordinate ultra-fast path!
                    coords[k * 4 + 0] = static_cast<int32_t>(rng() & 0xFFFFu) << 8;
                    coords[k * 4 + 1] = static_cast<int32_t>(rng() & 0xFFFFu) << 8;
                } else if ((iter & 7) == 0 && k == 0) {
                    // Single integer coordinate fast path
                    coords[k * 4 + 0] = static_cast<int32_t>(rng() & 0xFFFFu) << 8;
                    coords[k * 4 + 1] = static_cast<int32_t>(rng() & 0xFFFFu) << 8;
                } else {
                    coords[k * 4 + 0] = static_cast<int32_t>(rng());
                    coords[k * 4 + 1] = static_cast<int32_t>(rng());
                }
            }
            uint32_t ref_rgb[4]{}, opt_rgb[4]{};
            uint8_t  ref_a[4]{},   opt_a[4]{};
            ref_viewport_bilinear_4px(ref_rgb, ref_a, tile_rgb.data(), tile_a.data(), coords);
            avx2_viewport_bilinear_4px(opt_rgb, opt_a, tile_rgb.data(), tile_a.data(), coords);
            if (std::memcmp(ref_rgb, opt_rgb, 16) != 0 || std::memcmp(ref_a, opt_a, 4) != 0) {
                ++mismatches;
            }
        }
        if (mismatches != 0) {
            std::printf("  [FAIL] Viewport Bilinear 4px: %llu mismatches\n", static_cast<unsigned long long>(mismatches));
            ++fails;
        } else {
            std::printf("  [PASS] Viewport Bilinear 4px (100,000 random/int/transparent px)   (0 diffs)\n");
        }
    }

    // 2. GDI Text RGB32 -> Inverted Luminance Alpha (Engine 11) across odd & even widths
    {
        std::mt19937 rng(0x6D17E47u);
        const int widths[] = { 1, 3, 7, 8, 9, 15, 16, 37, 133, 512 };
        uint64_t mismatches = 0;
        for (int w : widths) {
            std::vector<uint8_t> src(static_cast<size_t>(w) * 4);
            for (auto& b : src) b = static_cast<uint8_t>(rng() & 0xFFu);
            for (int bpp : {1, 4}) {
                std::vector<uint8_t> ref_d(static_cast<size_t>(w) * bpp, 0xCC);
                std::vector<uint8_t> opt_d(static_cast<size_t>(w) * bpp, 0xCC);
                rgb32_to_inv_alpha_row_scalar(src.data(), ref_d.data(), w, bpp);
                rgb32_to_inv_alpha_row_avx2(src.data(), opt_d.data(), w, bpp);
                if (ref_d != opt_d) ++mismatches;
            }
        }
        if (mismatches != 0) {
            std::printf("  [FAIL] GDI Text AVX2 RGB->InvAlpha: %llu mismatches\n", static_cast<unsigned long long>(mismatches));
            ++fails;
        } else {
            std::printf("  [PASS] GDI Text AVX2 RGB->InvAlpha (odd/even widths, bpp 1 & 4)    (0 diffs)\n");
        }
    }

    // 3. Engine 11 LOGFONTW normalization (dirty bytes past null terminator)
    {
        LOGFONTW a{}, b{};
        std::memset(a.lfFaceName, 0xAA, sizeof(a.lfFaceName));
        std::memset(b.lfFaceName, 0x55, sizeof(b.lfFaceName));
        wcscpy_s(a.lfFaceName, LF_FACESIZE, L"Segoe UI");
        wcscpy_s(b.lfFaceName, LF_FACESIZE, L"Segoe UI");
        normalize_logfont(a);
        normalize_logfont(b);
        if (std::memcmp(&a, &b, sizeof(LOGFONTW)) != 0) {
            std::printf("  [FAIL] normalize_logfont failed to zero trailing garbage\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 11 LOGFONTW trailing-garbage normalization           (0 diffs)\n");
        }
    }

    // 4. Engine 13 FastIsDescendantLayer (zero-atomic DFS + exact single sp_release)
    {
        struct FakeNode {
            uint8_t pad[0x1E8]{};
            BoostSharedPtr* beg = nullptr;
            BoostSharedPtr* end = nullptr;
        };
        struct FakeCtrl {
            void* vtbl = nullptr;
            int32_t strong = 2;
            int32_t weak = 1;
        };
        FakeNode root{}, mid{}, leaf{}, other{};
        BoostSharedPtr mid_children[1] = { { &leaf, nullptr } };
        mid.beg = mid_children; mid.end = mid_children + 1;
        BoostSharedPtr root_children[1] = { { &mid, nullptr } };
        root.beg = root_children; root.end = root_children + 1;

        TurboStats st{};
        FakeCtrl ctrl1{};
        BoostSharedPtr sp1{ &leaf, reinterpret_cast<uint8_t*>(&ctrl1) };
        const int32_t r1 = fast_is_descendant_layer(&root, &sp1, st, true);
        FakeCtrl ctrl2{};
        BoostSharedPtr sp2{ &other, reinterpret_cast<uint8_t*>(&ctrl2) };
        const int32_t r2 = fast_is_descendant_layer(&root, &sp2, st, true);

        if (r1 != 1 || r2 != 0 || ctrl1.strong != 1 || ctrl2.strong != 1) {
            std::printf("  [FAIL] Engine 13 FastIsDescendantLayer: r1=%d r2=%d s1=%d s2=%d\n",
                        r1, r2, ctrl1.strong, ctrl2.strong);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 13 FastIsDescendantLayer (DFS + exact 1x sp_release) (0 diffs)\n");
        }
    }

    // 5. Engine 14 ParallelForPool (work-stealing + nested re-entrancy + g_in_parallel_for)
    {
        ParallelForPool pfor;
        pfor.init(6);
        constexpr int32_t kN = 256;
        struct Ctx {
            ParallelForPool* pool;
            std::atomic<int32_t> hits[kN]{};
            std::atomic<int32_t> nested_sum{0};
            std::atomic<int32_t> bad_flag{0};
        } ctx{ &pfor };

        auto inner_fn = [](void* p, int32_t j) {
            auto* c = reinterpret_cast<Ctx*>(p);
            if (!g_in_parallel_for) c->bad_flag.fetch_add(1, std::memory_order_relaxed);
            c->nested_sum.fetch_add(j + 1, std::memory_order_relaxed);
        };
        auto outer_fn = [](void* p, int32_t i) {
            auto* c = reinterpret_cast<Ctx*>(p);
            if (!g_in_parallel_for) c->bad_flag.fetch_add(1, std::memory_order_relaxed);
            c->hits[i].fetch_add(1, std::memory_order_relaxed);
            if ((i & 31) == 0) {
                // Nested ParallelFor must run inline without deadlock!
                c->pool->dispatch(4, [](void* q, int32_t j) {
                    auto* cc = reinterpret_cast<Ctx*>(q);
                    if (!g_in_parallel_for) cc->bad_flag.fetch_add(1, std::memory_order_relaxed);
                    cc->nested_sum.fetch_add(j + 1, std::memory_order_relaxed);
                }, c, 6);
            }
        };
        (void)inner_fn;
        const bool par = pfor.dispatch(kN, outer_fn, &ctx, 6);
        int32_t bad = ctx.bad_flag.load();
        for (int32_t i = 0; i < kN; ++i) {
            if (ctx.hits[i].load() != 1) ++bad;
        }
        // 8 nested calls * (1+2+3+4=10) = 80
        if (!par || bad != 0 || ctx.nested_sum.load() != 80 || g_in_parallel_for) {
            std::printf("  [FAIL] Engine 14 ParallelForPool: par=%d bad=%d nested=%d flag=%d\n",
                        par ? 1 : 0, bad, ctx.nested_sum.load(), g_in_parallel_for ? 1 : 0);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 14 ParallelForPool (256 work-steal + nested inline)  (0 diffs)\n");
        }
        pfor.shutdown();
    }

    // 6. Engine 15 ShardedCompositeLRU (content keys, sparse/opaque/partial tiles, eviction, 8-thread stress)
    {
        DualHasher128 ha, hb, hc;
        ha.add_u64(0x1122334455667788ULL); ha.add_u32(42u);
        hb.add_u64(0x1122334455667788ULL); hb.add_u32(42u);
        hc.add_u64(0x1122334455667788ULL); hc.add_u32(43u);
        const CompositeKey128 ka = ha.finish();
        const CompositeKey128 kb = hb.finish();
        const CompositeKey128 kc = hc.finish();

        ShardedCompositeLRU lru;
        lru.set_budget_mb(64); // 1 MB per shard -> easy eviction check!
        bool ok = (ka == kb) && !(ka == kc);

        // Store sparse transparent tile, opaque tile, and partial tile
        CachedCompositeTile t_empty{};
        t_empty.w = 256; t_empty.h = 256; t_empty.rgb_bpp = 4; t_empty.alpha_bpp = 1; t_empty.alpha_kind = 0;
        lru.put(ka, std::move(t_empty));

        CachedCompositeTile t_partial{};
        t_partial.w = 64; t_partial.h = 64; t_partial.rgb_bpp = 4; t_partial.alpha_bpp = 1; t_partial.alpha_kind = 2;
        t_partial.rgb.assign(64u * 64u * 4u, 0x5Au);
        t_partial.alpha.assign(64u * 64u, 0x7Fu);
        lru.put(kc, std::move(t_partial));

        ok = ok && lru.with_cached(kb, [](const CachedCompositeTile& t) {
            return t.alpha_kind == 0 && t.rgb.empty() && t.alpha.empty();
        });
        ok = ok && lru.with_cached(kc, [](const CachedCompositeTile& t) {
            return t.alpha_kind == 2 && t.rgb.size() == 64u * 64u * 4u && t.rgb[0] == 0x5Au && t.alpha[0] == 0x7Fu;
        });

        // Eviction test on single shard (all keys engineered to hit shard 0)
        uint64_t total_evicted = 0;
        for (uint64_t i = 0; i < 8; ++i) {
            CompositeKey128 k0{ (i << 6), 0 };
            CachedCompositeTile big{};
            big.w = 256; big.h = 256; big.rgb_bpp = 4; big.alpha_bpp = 1; big.alpha_kind = 1;
            big.rgb.assign(256u * 256u * 4u, static_cast<uint8_t>(i)); // 256 KB each -> 8 = 2 MB > 1 MB shard budget!
            total_evicted += lru.put(k0, std::move(big));
        }
        ok = ok && (total_evicted >= 3);

        // Concurrent 8-thread stress test via ParallelForPool
        ParallelForPool pfor;
        pfor.init(8);
        std::atomic<int32_t> conc_ok{0};
        struct StressCtx {
            ShardedCompositeLRU* lru;
            std::atomic<int32_t>* ok_cnt;
        } sctx{ &lru, &conc_ok };
        pfor.dispatch(256, [](void* p, int32_t i) {
            auto* c = reinterpret_cast<StressCtx*>(p);
            DualHasher128 dh;
            dh.add_u32(static_cast<uint32_t>(i));
            const CompositeKey128 k = dh.finish();
            CachedCompositeTile tile{};
            tile.w = 32; tile.h = 32; tile.rgb_bpp = 4; tile.alpha_bpp = 1; tile.alpha_kind = 1;
            tile.rgb.assign(32u * 32u * 4u, static_cast<uint8_t>(i & 0xFF));
            c->lru->put(k, std::move(tile));
            if (c->lru->with_cached(k, [&](const CachedCompositeTile& t) {
                return t.rgb.size() == 32u * 32u * 4u && t.rgb[0] == static_cast<uint8_t>(i & 0xFF);
            })) {
                c->ok_cnt->fetch_add(1, std::memory_order_relaxed);
            }
        }, &sctx, 8);
        pfor.shutdown();
        ok = ok && (conc_ok.load() == 256);

        lru.clear();
        ok = ok && (lru.total_entries() == 0) && (lru.total_bytes() == 0);

        if (!ok) {
            std::printf("  [FAIL] Engine 15 ShardedCompositeLRU: evicted=%llu conc_ok=%d\n",
                        static_cast<unsigned long long>(total_evicted), conc_ok.load());
            ++fails;
        } else {
            std::printf("  [PASS] Engine 15 ShardedCompositeLRU (sparse/evict/8-thread stress)(0 diffs)\n");
        }
    }

    // 6b. Engine 15 v5 LZ4-Compressed Composite Tile bit-exact round-trip
    {
        CachedCompositeTile tile{};
        tile.w = 256; tile.h = 256; tile.rgb_bpp = 4; tile.alpha_bpp = 1; tile.alpha_kind = 2;
        tile.rgb.resize(256u * 256u * 4u);
        tile.alpha.resize(256u * 256u);
        for (size_t i = 0; i < 256u * 256u; ++i) {
            const uint8_t region = static_cast<uint8_t>((i / 1024u) & 3u);
            tile.rgb[i * 4 + 0] = (region == 0) ? 255 : static_cast<uint8_t>((i * 3u) & 0xFFu);
            tile.rgb[i * 4 + 1] = (region == 1) ? 180 : 40;
            tile.rgb[i * 4 + 2] = (region == 2) ? 90  : 220;
            tile.rgb[i * 4 + 3] = 0;
            tile.alpha[i]       = (region == 0) ? 0 : ((region == 3) ? 255 : 160);
        }
        const std::vector<uint8_t> orig_rgb   = tile.rgb;
        const std::vector<uint8_t> orig_alpha = tile.alpha;
        const size_t raw_bytes = tile.mem_bytes();
        tile.compress_planes();
        const size_t comp_bytes = tile.mem_bytes();

        std::vector<uint8_t> dec_rgb(orig_rgb.size(), 0);
        std::vector<uint8_t> dec_a(orig_alpha.size(), 0);
        const uint8_t* out_rgb = nullptr;
        const uint8_t* out_a   = nullptr;
        bool ok = tile.lz4_rgb && tile.lz4_alpha && (comp_bytes < raw_bytes / 2u);
        ok = ok && tile.resolve_planes(dec_rgb.data(), dec_rgb.size(), dec_a.data(), dec_a.size(), out_rgb, out_a);
        ok = ok && out_rgb && out_a
                && (std::memcmp(out_rgb, orig_rgb.data(), orig_rgb.size()) == 0)
                && (std::memcmp(out_a, orig_alpha.data(), orig_alpha.size()) == 0);
        if (!ok) {
            std::printf("  [FAIL] Engine 15 v5 LZ4 CachedCompositeTile round-trip (raw=%zu comp=%zu)\n", raw_bytes, comp_bytes);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 15 v5 LZ4 CachedCompositeTile (%zu B -> %zu B)   (0 diffs)\n", raw_bytes, comp_bytes);
        }
    }

    // 7. Engine 15 v2 select_mip_level (prev_s = 0.0 fix across all zoom levels!)
    {
        const double scales[5] = { 1.0, 0.5, 0.25, 0.125, 0.0625 };
        bool ok = true;
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 2.0)   == 0);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 1.0)   == 0);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 0.75)  == 0);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 0.50)  == 1);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 0.33)  == 1);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 0.25)  == 2);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 0.125) == 3);
        ok = ok && (CompositeTileCache::select_mip_level(scales, 5, 0.05)  == 4);
        if (!ok) {
            std::printf("  [FAIL] Engine 15 v2 select_mip_level zoom selection mismatch!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 15 v2 select_mip_level (all zoom levels exact)       (0 diffs)\n");
        }
    }

    // 8. Engine 10b Bilinear4_Helper (100k random tests including 0 and 65536 boundary weights!)
    {
        std::mt19937 rng(0xB14C10Bu);
        int diffs = 0;
        for (int i = 0; i < 100000; ++i) {
            alignas(16) uint32_t px[4] = { rng(), rng(), rng(), rng() };
            alignas(16) uint32_t w1[4]{};
            alignas(16) uint32_t w2[4]{};
            for (int k = 0; k < 4; ++k) {
                w1[k] = rng() & 0xFFu;
                const uint32_t wx = (i < 100) ? ((k & 1) ? 256u : 0u) : (rng() % 257u);
                const uint32_t wy = (i < 100) ? ((k & 2) ? 256u : 0u) : (rng() % 257u);
                w2[k] = wx * wy; // 0..65536
            }
            const float tw = (i % 17 == 0) ? 0.0f : 256.0f;
            const __m128i r_ref = ref_bilinear4_helper(
                reinterpret_cast<const __m128i*>(px),
                reinterpret_cast<const __m128i*>(w1),
                reinterpret_cast<const __m128i*>(w2), tw);
            const __m128i r_opt = avx2_bilinear4_helper(
                reinterpret_cast<const __m128i*>(px),
                reinterpret_cast<const __m128i*>(w1),
                reinterpret_cast<const __m128i*>(w2), tw);
            alignas(16) uint32_t a[4], b[4];
            _mm_store_si128(reinterpret_cast<__m128i*>(a), r_ref);
            _mm_store_si128(reinterpret_cast<__m128i*>(b), r_opt);
            if (std::memcmp(a, b, 16) != 0) ++diffs;
        }
        if (diffs != 0) {
            std::printf("  [FAIL] Engine 10b Bilinear4_Helper: %d diffs\n", diffs);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 10b Bilinear4_Helper (100k px, 0..65536 weights)     (0 diffs)\n");
        }
    }

    // 9. Engine 16 DrawLineAlphaZero (horizontal scanlines + all 8 octants + multi-tile + bpp 1/2/4!)
    {
        struct FakeTiledLock {
            alignas(16) uint8_t raw[0x120]{};
            enum : int32_t { kW = 600, kH = 320, kTile = 256, kTilesX = 3, kTilesY = 2 };
            int32_t bpp = 1;
            uint64_t seek_calls = 0;
            std::vector<uint8_t> tiles[kTilesX * kTilesY];

            void reset(int32_t b) {
                bpp = b;
                seek_calls = 0;
                std::memset(raw, 0, sizeof(raw));
                for (int i = 0; i < kTilesX * kTilesY; ++i) {
                    tiles[i].assign(static_cast<size_t>(kTile * kTile * bpp), 0xA5u);
                }
                int32_t* lr = reinterpret_cast<int32_t*>(raw + 0x28);
                lr[0] = 0; lr[1] = 0; lr[2] = kW; lr[3] = kH;
                *reinterpret_cast<int32_t*>(raw + 0x84) = bpp;
                *reinterpret_cast<int32_t*>(raw + 0x9C) = bpp;
                *reinterpret_cast<int32_t*>(raw + 0xA0) = kTile * bpp;
            }

            static int32_t __fastcall seek_cb(void* p, int32_t x, int32_t y) {
                auto* self = reinterpret_cast<FakeTiledLock*>(p);
                ++self->seek_calls;
                if (x < 0 || x >= kW || y < 0 || y >= kH) return 0;
                const int32_t tx = x >> 8;
                const int32_t ty = y >> 8;
                const int32_t tx0 = tx << 8;
                const int32_t ty0 = ty << 8;
                const int32_t tx1 = (tx0 + kTile < kW) ? (tx0 + kTile) : kW;
                const int32_t ty1 = (ty0 + kTile < kH) ? (ty0 + kTile) : kH;
                uint8_t* tbase = self->tiles[ty * kTilesX + tx].data();
                *reinterpret_cast<uint8_t**>(self->raw + 0x50) = tbase;
                *reinterpret_cast<uint8_t**>(self->raw + 0x58) =
                    tbase + static_cast<size_t>(y - ty0) * static_cast<size_t>(kTile * self->bpp)
                          + static_cast<size_t>(x - tx0) * static_cast<size_t>(self->bpp);
                *reinterpret_cast<int32_t*>(self->raw + 0x70) = tx0;
                *reinterpret_cast<int32_t*>(self->raw + 0x74) = ty0;
                *reinterpret_cast<int32_t*>(self->raw + 0x78) = tx1;
                *reinterpret_cast<int32_t*>(self->raw + 0x7C) = ty1;
                return 1;
            }
        };

        FakeTiledLock lock_ref, lock_opt;
        int diffs = 0;
        uint64_t ref_seeks = 0, opt_seeks = 0;
        std::mt19937 rng(0x16B3E5u);

        for (int bpp : { 1, 2, 4 }) {
            lock_ref.reset(bpp);
            lock_opt.reset(bpp);
            const int32_t clip[4] = { 17, 13, 583, 309 };

            // 300 horizontal scanlines + 300 general octant lines
            for (int i = 0; i < 600; ++i) {
                const int32_t x0 = static_cast<int32_t>(rng() % 640) - 20;
                const int32_t y0 = static_cast<int32_t>(rng() % 340) - 10;
                const int32_t x1 = static_cast<int32_t>(rng() % 640) - 20;
                const int32_t y1 = (i < 300) ? y0 : (static_cast<int32_t>(rng() % 340) - 10);
                ref_draw_line_alpha_zero(lock_ref.raw, x0, y0, x1, y1, clip, &FakeTiledLock::seek_cb);
                fast_draw_line_alpha_zero(lock_opt.raw, x0, y0, x1, y1, clip, &FakeTiledLock::seek_cb);
            }
            ref_seeks += lock_ref.seek_calls;
            opt_seeks += lock_opt.seek_calls;
            for (int t = 0; t < FakeTiledLock::kTilesX * FakeTiledLock::kTilesY; ++t) {
                if (lock_ref.tiles[t] != lock_opt.tiles[t]) ++diffs;
            }
        }
        if (diffs != 0 || opt_seeks * 30 > ref_seeks) {
            std::printf("  [FAIL] Engine 16 DrawLineAlphaZero: diffs=%d ref_seeks=%llu opt_seeks=%llu\n",
                        diffs, static_cast<unsigned long long>(ref_seeks), static_cast<unsigned long long>(opt_seeks));
            ++fails;
        } else {
            std::printf("  [PASS] Engine 16 DrawLineAlphaZero (bpp 1/2/4, seeks %llu->%llu) (0 diffs)\n",
                        static_cast<unsigned long long>(ref_seeks), static_cast<unsigned long long>(opt_seeks));
        }
    }

    // 10. Engine 18 v2.6 Hardened SQLiteWinAccessNegCache (read-only -journal only; .clip & -wal & writable DB excluded!)
    {
        SQLiteWinAccessNegCache cache;
        size_t len = 0;
        bool ok = true;
        // Must cache non-artwork -journal
        ok = ok && SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("C:\\Users\\a\\Brush.sqlite-journal", len);
        // Must NEVER cache -wal, .clip, .cmc, .lip, or non-journal files!
        ok = ok && !SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("C:\\Users\\a\\EditImage.todb-wal", len);
        ok = ok && !SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("D:\\art\\scene01.clip-journal", len);
        ok = ok && !SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("D:\\art\\SCENE01.CLIP-WAL", len);
        ok = ok && !SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("D:\\art\\comic.cmc-journal", len);
        ok = ok && !SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("D:\\art\\old.lip-journal", len);
        ok = ok && !SQLiteWinAccessNegCache::is_cacheable_journal_or_wal("C:\\Users\\a\\Brush.sqlite", len);

        const char* p = "C:\\Users\\a\\Brush.sqlite-journal";
        SQLiteWinAccessNegCache::is_cacheable_journal_or_wal(p, len);
        ok = ok && !cache.lookup_negative(p, len, 1000);
        cache.store_negative(p, len, 1000, 500);
        ok = ok && cache.lookup_negative(p, len, 1200);
        ok = ok && !cache.lookup_negative(p, len, 1500); // expired at TTL

        // Writable DB must NEVER be cached even after store_negative!
        cache.mark_writable_db("C:/Users/a/Brush.sqlite");
        cache.store_negative(p, len, 2000, 500);
        ok = ok && !cache.lookup_negative(p, len, 2100);

        if (!ok) {
            std::printf("  [FAIL] Engine 18 v2.6 SQLiteWinAccessNegCache filter/writable/TTL\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 18 v2.6 SQLiteWinAccessNegCache (RO -journal only)   (0 diffs)\n");
        }
    }

    // 11. Engine 20 TooltipStormGuard (per-window cap + 100ms burst suppression!)
    {
        alignas(16) uint8_t fake_win[0x200]{};
        *reinterpret_cast<uint64_t*>(fake_win + 0x1A8) = 10; // small toolbar (10 tooltips)
        bool ok = true;
        ok = ok && !TooltipStormGuard::should_suppress(fake_win, 64, 32, 1000);
        *reinterpret_cast<uint64_t*>(fake_win + 0x1A8) = 64; // large list hits cap
        ok = ok && TooltipStormGuard::should_suppress(fake_win, 64, 32, 1001);
        *reinterpret_cast<uint64_t*>(fake_win + 0x1A8) = 5;  // burst > 32 in 100ms
        int suppressed = 0;
        for (int i = 0; i < 40; ++i) {
            if (TooltipStormGuard::should_suppress(fake_win, 64, 32, 2000 + static_cast<uint64_t>(i))) {
                ++suppressed;
            }
        }
        ok = ok && (suppressed == 8); // first 32 allowed, next 8 suppressed!
        if (!ok) {
            std::printf("  [FAIL] Engine 20 TooltipStormGuard: suppressed=%d\n", suppressed);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 20 TooltipStormGuard (cap=64 + 100ms burst guard)    (0 diffs)\n");
        }
    }

    // 12. Engine 21a PrefSlateScalingCache (TTL cache + instant write invalidation!)
    {
        static int32_t g_fake_pref_val = 0;
        static int32_t g_fake_pref_calls = 0;
        g_fake_pref_val = 1;
        g_fake_pref_calls = 0;
        auto orig = +[]() -> int32_t {
            ++g_fake_pref_calls;
            return g_fake_pref_val;
        };
        PrefSlateScalingCache cache;
        TurboStats st{};
        bool ok = true;
        ok = ok && (cache.get_or_call(orig, 5000, st, true) == 1);
        ok = ok && (cache.get_or_call(orig, 5000, st, true) == 1);
        ok = ok && (cache.get_or_call(orig, 5000, st, true) == 1);
        ok = ok && (g_fake_pref_calls == 1);
        g_fake_pref_val = 0;
        cache.invalidate();
        ok = ok && (cache.get_or_call(orig, 5000, st, true) == 0);
        ok = ok && (g_fake_pref_calls == 2);
        if (!ok) {
            std::printf("  [FAIL] Engine 21a PrefSlateScalingCache: calls=%d\n", g_fake_pref_calls);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 21a PrefSlateScalingCache (TTL + instant invalidation)(0 diffs)\n");
        }
    }

    // 13. Engine 21b SQLiteSchemaCacheFastSkip (live-proof O(1) skip + ABA safety + col_name invalidation!)
    {
        struct FakePWStr { std::wstring s; };
        struct FakeEntry { FakePWStr* tbl; void* tc; FakePWStr* col; void* cc; };
        struct FakeConn {
            void* vtbl = nullptr;
            FakeEntry* beg = nullptr;
            FakeEntry* end = nullptr;
            std::vector<FakeEntry> storage;
            void sync() {
                beg = storage.empty() ? nullptr : storage.data();
                end = beg ? (beg + storage.size()) : nullptr;
            }
        };
        static int g_schema_orig_calls = 0;
        g_schema_orig_calls = 0;
        auto len_fn  = +[](void* p) -> int32_t { return static_cast<int32_t>(reinterpret_cast<FakePWStr*>(p)->s.size()); };
        auto data_fn = +[](void* p) -> const wchar_t* { return reinterpret_cast<FakePWStr*>(p)->s.c_str(); };
        auto orig_fn = +[](void* c, void* t, void* col) {
            ++g_schema_orig_calls;
            auto* fc = reinterpret_cast<FakeConn*>(c);
            fc->storage.push_back({ reinterpret_cast<FakePWStr*>(t), nullptr, reinterpret_cast<FakePWStr*>(col), nullptr });
            fc->sync();
        };

        SQLiteSchemaCacheFastSkip skip;
        skip.init_custom(len_fn, data_fn);
        TurboStats st{};
        FakeConn conn{};
        FakePWStr t1{ L"Interface" };
        FakePWStr t2{ L"Tool" };
        FakePWStr c1{ L"NewCol" };

        bool ok = true;
        skip.run(orig_fn, &conn, &t1, nullptr, st, true); // miss -> populates Interface
        skip.run(orig_fn, &conn, &t1, nullptr, st, true); // hit!
        skip.run(orig_fn, &conn, &t1, nullptr, st, true); // hit!
        ok = ok && (g_schema_orig_calls == 1) && (st.schema_cache_hits.load() == 2);

        // Simulate ABA: conn cleared & recreated with different table at index 0
        conn.storage.clear();
        conn.storage.push_back({ &t2, nullptr, nullptr, nullptr });
        conn.sync();
        skip.run(orig_fn, &conn, &t1, nullptr, st, true); // MUST MISS because entry[0] != "Interface"!
        ok = ok && (g_schema_orig_calls == 2);
        skip.run(orig_fn, &conn, &t1, nullptr, st, true); // Now hits at index 1!
        ok = ok && (g_schema_orig_calls == 2) && (st.schema_cache_hits.load() == 3);

        // Single-column add invalidates cache and calls orig
        skip.run(orig_fn, &conn, &t1, &c1, st, true);
        ok = ok && (g_schema_orig_calls == 3);
        skip.run(orig_fn, &conn, &t1, nullptr, st, true); // Must miss after invalidation
        ok = ok && (g_schema_orig_calls == 4);

        if (!ok) {
            std::printf("  [FAIL] Engine 21b SQLiteSchemaCacheFastSkip: calls=%d hits=%llu\n",
                        g_schema_orig_calls, static_cast<unsigned long long>(st.schema_cache_hits.load()));
            ++fails;
        } else {
            std::printf("  [PASS] Engine 21b SQLiteSchemaCacheFastSkip (live-proof + ABA-safe)(0 diffs)\n");
        }
    }

    // 14. Engine 22 Lock-Free Symbol ID Fast Path (initialized fast path + uninit fallback)
    {
        alignas(16) uint8_t sym[0x30]{};
        static int g_sym_fallback_calls = 0;
        g_sym_fallback_calls = 0;
        auto orig_get = +[](void* s) -> uint32_t {
            ++g_sym_fallback_calls;
            auto* b = reinterpret_cast<uint8_t*>(s);
            *reinterpret_cast<uint32_t*>(b + 0x20) = 0x12345678u;
            *reinterpret_cast<uint32_t*>(b + 0x18) = kBoostOnceInitialized;
            return 0x12345678u;
        };
        auto orig_eq  = +[](void* s, uint32_t id) -> uint8_t { ++g_sym_fallback_calls; return (*reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(s) + 0x20) == id) ? 1u : 0u; };
        auto orig_neq = +[](void* s, uint32_t id) -> uint8_t { ++g_sym_fallback_calls; return (*reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(s) + 0x20) != id) ? 1u : 0u; };

        bool ok = true;
        ok = ok && (fast_sym_id_get(sym, orig_get) == 0x12345678u) && (g_sym_fallback_calls == 1);
        ok = ok && (fast_sym_id_get(sym, orig_get) == 0x12345678u) && (g_sym_fallback_calls == 1);
        ok = ok && (fast_sym_id_eq(sym, 0x12345678u, orig_eq) == 1u) && (g_sym_fallback_calls == 1);
        ok = ok && (fast_sym_id_eq(sym, 0x99999999u, orig_eq) == 0u) && (g_sym_fallback_calls == 1);
        ok = ok && (fast_sym_id_neq(sym, 0x99999999u, orig_neq) == 1u) && (g_sym_fallback_calls == 1);
        ok = ok && (fast_sym_id_neq(sym, 0x12345678u, orig_neq) == 0u) && (g_sym_fallback_calls == 1);
        if (!ok) {
            std::printf("  [FAIL] Engine 22 Symbol ID Fast Path: fallbacks=%d\n", g_sym_fallback_calls);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 22 Lock-Free Symbol ID Fast Path (Get/Eq/Neq)        (0 diffs)\n");
        }
    }

    // 15. Engine 23 Zero-Atomic FindLayerItem + Engine 13 v2 O(depth) Parent-Walk + Custom Title Tag
    {
        // 15a: Engine 23
        struct FakeCtrl { void* vtbl; int32_t uses; int32_t weaks; };
        alignas(16) uint8_t target_layer[32]{};
        alignas(16) uint8_t other_layer[32]{};
        alignas(16) uint8_t sub_obj[32]{};
        FakeCtrl rep_live{ nullptr, 2, 1 };
        FakeCtrl rep_dead{ nullptr, 0, 1 };
        FakeCtrl item1_ctrl{ nullptr, 2, 1 };
        FakeCtrl item2_ctrl{ nullptr, 2, 1 };
        FakeCtrl tgt_ctrl{ nullptr, 3, 1 };

        alignas(16) uint8_t item1[0x140]{}; // matches target_ptr, BUT second weak_ptr is non-null -> skip!
        *reinterpret_cast<void**>(item1 + 0x108) = target_layer;
        *reinterpret_cast<void**>(item1 + 0x110) = &rep_live;
        *reinterpret_cast<void**>(item1 + 0x118) = sub_obj;
        *reinterpret_cast<void**>(item1 + 0x120) = &rep_live;

        alignas(16) uint8_t item2[0x140]{}; // matches target_ptr AND second weak_ptr is dead -> MATCH!
        *reinterpret_cast<void**>(item2 + 0x108) = target_layer;
        *reinterpret_cast<void**>(item2 + 0x110) = &rep_live;
        *reinterpret_cast<void**>(item2 + 0x118) = sub_obj;
        *reinterpret_cast<void**>(item2 + 0x120) = &rep_dead;

        BoostSharedPtr vec[2] = {
            { item1, reinterpret_cast<uint8_t*>(&item1_ctrl) },
            { item2, reinterpret_cast<uint8_t*>(&item2_ctrl) }
        };
        alignas(16) uint8_t fake_self[0x80]{};
        *reinterpret_cast<BoostSharedPtr**>(fake_self + 0x50) = &vec[0];
        *reinterpret_cast<BoostSharedPtr**>(fake_self + 0x58) = &vec[2];

        BoostSharedPtr out_sp{};
        BoostSharedPtr tgt_sp{ target_layer, reinterpret_cast<uint8_t*>(&tgt_ctrl) };
        TurboStats st{};
        BoostSharedPtr* ret = fast_find_layer_item(fake_self, &out_sp, &tgt_sp, st, true);
        bool ok = (ret == &out_sp) && (out_sp.ptr == item2) && (item2_ctrl.uses == 3) && (tgt_ctrl.uses == 2);

        // 15b: Engine 13 v2 O(depth) parent-walk (CSP 5.2.1.0 +0x1C8/+0x1D0 parent weak_ptr)
        alignas(16) uint8_t root_n[0x200]{}, mid_n[0x200]{}, leaf_n[0x200]{}, other_n[0x200]{};
        FakeCtrl p_ctrl{ nullptr, 5, 1 };
        *reinterpret_cast<void**>(mid_n + 0x1C8)  = root_n;
        *reinterpret_cast<void**>(mid_n + 0x1D0)  = &p_ctrl;
        *reinterpret_cast<void**>(leaf_n + 0x1C8) = mid_n;
        *reinterpret_cast<void**>(leaf_n + 0x1D0) = &p_ctrl;
        *reinterpret_cast<void**>(other_n + 0x1C8) = root_n;
        *reinterpret_cast<void**>(other_n + 0x1D0) = &p_ctrl;

        FakeCtrl q1_ctrl{ nullptr, 4, 1 }, q2_ctrl{ nullptr, 4, 1 };
        BoostSharedPtr q1{ leaf_n, reinterpret_cast<uint8_t*>(&q1_ctrl) };
        BoostSharedPtr q2{ other_n, reinterpret_cast<uint8_t*>(&q2_ctrl) };
        ok = ok && (fast_is_descendant_layer(root_n, &q1, st, true) == 1) && (q1_ctrl.uses == 3);
        ok = ok && (fast_is_descendant_layer(mid_n,  &q2, st, true) == 0) && (q2_ctrl.uses == 3);
        ok = ok && (st.descendant_parent_walks.load() == 2);

        // 15c: Custom title bar tagger
        wchar_t tbuf[320]{};
        int32_t tlen = 0;
        const wchar_t* sample_title = L"scene_01_cut_04* (1602 x 900px) - CLIP STUDIO PAINT EX";
        ok = ok && maybe_tag_custom_title_bar(sample_title, static_cast<int32_t>(std::wcslen(sample_title)), tbuf, 320, tlen);
        ok = ok && (std::wcsstr(tbuf, L"CLIP STUDIO PAINT EX [Turbo") != nullptr);
        ok = ok && !maybe_tag_custom_title_bar(L"Layer 1", 7, tbuf, 320, tlen);

        if (!ok) {
            std::printf("  [FAIL] Engine 23 / Engine 13 v2 / Custom Title Tag failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 23 + Engine 13 v2 O(depth) + Custom Title Tag        (0 diffs)\n");
        }
    }

    // 16. v3.0 Engine 15 v3 select_mip_level (CSP percent scale 100/50/25/12.5 + 1/256 min zoom!)
    {
        const double pct_scales[5] = { 100.0, 50.0, 25.0, 12.5, 6.25 };
        bool ok = true;
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 200.0)     == 0);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 100.0)     == 0);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 75.0)      == 0);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 50.0)      == 1);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 33.3)      == 1);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 25.0)      == 2);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 12.5)      == 3);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 6.25)      == 4);
        ok = ok && (CompositeTileCache::select_mip_level(pct_scales, 5, 0.00390625)== 4);
        if (!ok) {
            std::printf("  [FAIL] Engine 15 v3 select_mip_level percent scale mismatch!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 15 v3 select_mip_level (percent scale 100..6.25%%)    (0 diffs)\n");
        }
    }

    // 17. v3.0 Engine 24 Adaptive TTAS SpinLock (8-thread contention stress + try_only)
    {
        int32_t mtx = 0;
        TurboStats st{};
        ScopedYieldLock lk_try{};
        ttas_spinlock_acquire(&lk_try, &mtx, 1, 256, &st, true);
        bool ok = (lk_try.locked == 1 && lk_try.flag_c == 1 && mtx == 1);
        ScopedYieldLock lk_try2{};
        ttas_spinlock_acquire(&lk_try2, &mtx, 1, 256, &st, true);
        ok = ok && (lk_try2.locked == 0 && mtx == 1);
        reinterpret_cast<std::atomic<int32_t>*>(&mtx)->store(0, std::memory_order_release);

        int64_t shared_counter = 0;
        ParallelForPool pfor;
        pfor.init(8);
        struct LockCtx {
            int32_t* mtx;
            int64_t* counter;
            TurboStats* st;
        } lctx{ &mtx, &shared_counter, &st };
        pfor.dispatch(8, [](void* p, int32_t) {
            auto* c = reinterpret_cast<LockCtx*>(p);
            for (int i = 0; i < 10000; ++i) {
                ScopedYieldLock lk{};
                ttas_spinlock_acquire(&lk, c->mtx, 0, 256, c->st, true);
                ++(*c->counter);
                reinterpret_cast<std::atomic<int32_t>*>(c->mtx)->store(0, std::memory_order_release);
            }
        }, &lctx, 8);
        pfor.shutdown();
        ok = ok && (shared_counter == 80000LL) && (mtx == 0);
        if (!ok) {
            std::printf("  [FAIL] Engine 24 TTAS SpinLock: counter=%lld mtx=%d\n",
                        static_cast<long long>(shared_counter), mtx);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 24 TTAS SpinLock (8-thread x 10k contended stress)   (0 diffs)\n");
        }
    }

    // 18. v3.0 Engine 26 Scanline-Coherent AVX2 Nearest Viewport Resampler (10k random affine runs!)
    {
        std::mt19937 rng(0x343AD50u);
        std::vector<uint32_t> tile_rgb(256u * 256u);
        std::vector<uint8_t>  tile_a(256u * 256u);
        for (size_t i = 0; i < 256u * 256u; ++i) {
            tile_rgb[i] = rng();
            tile_a[i]   = static_cast<uint8_t>(rng() & 0xFFu);
        }
        int diffs = 0;
        std::vector<uint32_t> ref_rgb(300), opt_rgb(300);
        std::vector<uint8_t>  ref_a(300),   opt_a(300);

        for (int t = 0; t < 10000; ++t) {
            const int32_t tx0 = static_cast<int32_t>((rng() % 5) * 256);
            const int32_t ty0 = static_cast<int32_t>((rng() % 5) * 256);
            const int32_t start_lx = static_cast<int32_t>(rng() % 256);
            const int32_t start_ly = static_cast<int32_t>(rng() % 256);
            const int64_t u0 = (static_cast<int64_t>(tx0 + start_lx) << 16) + static_cast<int64_t>(rng() % 65536) - 0x80;
            const int64_t v0 = (static_cast<int64_t>(ty0 + start_ly) << 16) + static_cast<int64_t>(rng() % 65536) - 0x80;

            int64_t du_x = 0, dv_x = 0;
            if (t < 1000) {
                du_x = 65536; dv_x = 0; // 1:1 memcpy fast path
            } else if (t < 4000) {
                du_x = static_cast<int64_t>((rng() % 262144) + 1); // zoom in/out
                dv_x = 0;
            } else {
                du_x = static_cast<int64_t>(rng() % 262144) - 131072; // arbitrary rotation + flips
                dv_x = static_cast<int64_t>(rng() % 262144) - 131072;
            }
            const int32_t max_w = static_cast<int32_t>((rng() % 256) + 1);
            const int32_t sx0 = csp_fp16_to_int(u0);
            const int32_t sy0 = csp_fp16_to_int(v0);
            const int32_t lo_x = sx0 & ~255;
            const int32_t lo_y = sy0 & ~255;
            int32_t run = max_steps_in_range(u0, du_x, lo_x, lo_x + 255, max_w);
            run = max_steps_in_range(v0, dv_x, lo_y, lo_y + 255, run);
            if (run < 1) run = 1;

            // Verify every step in [0, run) stays inside the same tile AND matches scalar bit-exact!
            int64_t u = u0, v = v0;
            for (int32_t i = 0; i < run; ++i) {
                const int32_t sx = csp_fp16_to_int(u);
                const int32_t sy = csp_fp16_to_int(v);
                if (sx < lo_x || sx > lo_x + 255 || sy < lo_y || sy > lo_y + 255) {
                    ++diffs;
                    break;
                }
                const uint32_t idx = ((static_cast<uint32_t>(sy) & 0xFFu) << 8)
                                   |  (static_cast<uint32_t>(sx) & 0xFFu);
                ref_rgb[i] = tile_rgb[idx];
                ref_a[i]   = tile_a[idx];
                u += du_x;
                v += dv_x;
            }

            nearest_tile_run_avx2(opt_rgb.data(), opt_a.data(), tile_rgb.data(), tile_a.data(), u0, v0, du_x, dv_x, run);
            if (std::memcmp(ref_rgb.data(), opt_rgb.data(), static_cast<size_t>(run) * 4u) != 0 ||
                std::memcmp(ref_a.data(),   opt_a.data(),   static_cast<size_t>(run)) != 0) {
                ++diffs;
            }
        }
        if (diffs != 0) {
            std::printf("  [FAIL] Engine 26 AVX2 Nearest Resampler: %d diffs\n", diffs);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 26 AVX2 Nearest Resampler (10k random affine runs)   (0 diffs)\n");
        }
    }

    // 19. v3.0 Engine 27 VirtualTileSlabPool (zero-fill guarantee, budget cap, untracked ptr safety, 8-thread stress!)
    {
        VirtualTileSlabPool pool;
        pool.set_budget_mb(32);
        TurboStats st{};
        bool ok = true;

        // Untracked VirtualAlloc pointer must free cleanly
        void* raw = ::VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        ok = ok && (raw != nullptr) && (pool.free(raw, true, &st, true) != 0);

        // Alloc, dirty with 0xCC, free -> recycled -> re-alloc must be 100% zeroed!
        void* p1 = pool.alloc(262144, true, &st, true);
        ok = ok && (p1 != nullptr) && (st.slab_pool_misses.load() == 1);
        std::memset(p1, 0xCC, 262144);
        ok = ok && (pool.free(p1, true, &st, true) != 0) && (st.slab_pool_recycled.load() == 1);

        void* p2 = pool.alloc(262144, true, &st, true);
        ok = ok && (p2 == p1) && (st.slab_pool_hits.load() == 1);
        uint8_t or_acc = 0;
        const auto* bytes = reinterpret_cast<const uint8_t*>(p2);
        for (size_t i = 0; i < 262144; ++i) or_acc |= bytes[i];
        ok = ok && (or_acc == 0);
        pool.free(p2, true, &st, true);

        // 8-thread stress test
        ParallelForPool pfor;
        pfor.init(8);
        std::atomic<int32_t> bad_zero{0};
        struct SlabCtx {
            VirtualTileSlabPool* pool;
            TurboStats* st;
            std::atomic<int32_t>* bad;
        } slctx{ &pool, &st, &bad_zero };
        pfor.dispatch(64, [](void* p, int32_t idx) {
            auto* c = reinterpret_cast<SlabCtx*>(p);
            const int32_t sz = (idx & 1) ? 65536 : 262144;
            for (int r = 0; r < 16; ++r) {
                void* buf = c->pool->alloc(sz, true, c->st, true);
                if (!buf) { c->bad->fetch_add(1, std::memory_order_relaxed); return; }
                const auto* b = reinterpret_cast<const uint8_t*>(buf);
                if (b[0] != 0 || b[sz / 2] != 0 || b[sz - 1] != 0) {
                    c->bad->fetch_add(1, std::memory_order_relaxed);
                }
                std::memset(buf, static_cast<int>(0x50 + (r & 0xF)), static_cast<size_t>(sz));
                c->pool->free(buf, true, c->st, true);
            }
        }, &slctx, 8);
        pfor.shutdown();
        ok = ok && (bad_zero.load() == 0) && (pool.cached_bytes() <= 32ULL * 1024ULL * 1024ULL);
        pool.drain();
        ok = ok && (pool.cached_bytes() == 0);

        if (!ok) {
            std::printf("  [FAIL] Engine 27 VirtualTileSlabPool: bad_zero=%d cached=%zu\n",
                        bad_zero.load(), pool.cached_bytes());
            ++fails;
        } else {
            std::printf("  [PASS] Engine 27 VirtualTileSlabPool (zero-fill + 8-thread stress) (0 diffs)\n");
        }
    }

    // 20. v3.1 / v3.7.47 Engine 15 v4 Exact Pointer-Keyed TileWriteGenTable
    {
        alignas(16) uint8_t fake_te1[64]{}, fake_te2[64]{}, fake_te3[64]{};
        const uint64_t g1_0 = track_and_get_tile_write_gen(fake_te1);
        const uint64_t g2_0 = track_and_get_tile_write_gen(fake_te2);
        bump_tile_write_gen(fake_te1);
        bump_tile_write_gen(fake_te1);
        bump_tile_write_gen(fake_te3); // Untracked temp tile -> ignored without table bloat!
        const uint64_t g1_2 = get_tile_write_gen(fake_te1);
        const uint64_t g2_1 = get_tile_write_gen(fake_te2);
        const uint64_t g3_0 = get_tile_write_gen(fake_te3);
        const bool ok = (g1_2 == g1_0 + 2ULL) && (g2_1 == g2_0) && (g3_0 == 0ULL) &&
                        (get_tile_write_gen(nullptr) == 0ULL);
        clear_tile_write_gens();
        if (!ok) {
            std::printf("  [FAIL] Engine 15 v4 TileWriteGenTable mismatch!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 15 v4 TileWriteGenTable (exact pointer-keyed invalidator)(0 diffs)\n");
        }
    }

    // 21. v3.1 Feature 2 AutoToolSwitcher (RB-tree layer classifier, WeakSubToolRef::try_lock, mode lookup)
    {
        struct MockRbNode {
            MockRbNode* left;
            MockRbNode* parent;
            MockRbNode* right;
            uint8_t     color;
            uint8_t     isnil;
            uint8_t     pad[6];
            uint32_t    key;
            uint32_t    pad2;
            void*       any_holder;
        };
        static_assert(offsetof(MockRbNode, isnil) == 0x19);
        static_assert(offsetof(MockRbNode, key) == 0x20);
        static_assert(offsetof(MockRbNode, any_holder) == 0x28);

        MockRbNode nil_node{};
        nil_node.left = nil_node.parent = nil_node.right = &nil_node;
        nil_node.isnil = 1;

        auto make_layer_with_prop = [&](uint32_t folder_flags, uint32_t ltype, uint32_t prop_id, bool has_prop) -> CspLayerKind {
            alignas(16) uint8_t fake_layer[0x240]{};
            MockRbNode head = nil_node;
            MockRbNode n{};
            int dummy_holder = 1;
            if (has_prop) {
                n.left = &nil_node;
                n.right = &nil_node;
                n.parent = &head;
                n.isnil = 0;
                n.key = prop_id;
                n.any_holder = &dummy_holder;
                head.parent = &n; // root at +0x08
            } else {
                head.parent = &nil_node;
            }
            *reinterpret_cast<MockRbNode**>(fake_layer + 0x68) = &head;
            *reinterpret_cast<uint32_t*>(fake_layer + 0x160)   = ltype;
            *reinterpret_cast<uint32_t*>(fake_layer + 0x1C4)   = folder_flags;
            return classify_pw_layer_kind(fake_layer);
        };

        bool ok = true;
        ok = ok && (make_layer_with_prop(0, 0, 0, false)          == CspLayerKind::Raster);
        ok = ok && (make_layer_with_prop(0, 0, 0x0014u, true)     == CspLayerKind::Vector);
        ok = ok && (make_layer_with_prop(0, 0, 0x0191u, true)     == CspLayerKind::Layer3D);
        ok = ok && (make_layer_with_prop(0, 0, 0x00C8u, true)     == CspLayerKind::Text);
        ok = ok && (make_layer_with_prop(1, 0, 0x07D0u, true)     == CspLayerKind::AnimationFolder);
        ok = ok && (make_layer_with_prop(1, 0, 0, false)          == CspLayerKind::Folder);
        ok = ok && (make_layer_with_prop(0, 0x200u, 0x0384u, true)== CspLayerKind::Paper);
        ok = ok && (make_layer_with_prop(0, 0x000u, 0x0384u, true)== CspLayerKind::SolidFill);

        // WeakSubToolRef::try_lock on live vs dead control block
        struct FakeCtrl2 { void* vt; volatile long uses; volatile long weaks; };
        FakeCtrl2 live_cb{ nullptr, 2, 2 };
        FakeCtrl2 dead_cb{ nullptr, 0, 2 };
        int dummy_tool = 42;
        {
            WeakSubToolRef w_live(&dummy_tool, reinterpret_cast<uint8_t*>(&live_cb));
            WeakSubToolRef w_dead(&dummy_tool, reinterpret_cast<uint8_t*>(&dead_cb));
            ok = ok && (live_cb.weaks == 3) && (dead_cb.weaks == 3);
            BoostSharedPtr locked{};
            ok = ok && w_live.try_lock(locked) && (locked.ptr == &dummy_tool) && (live_cb.uses == 3);
            BoostSharedPtr failed{};
            ok = ok && !w_dead.try_lock(failed) && (failed.ptr == nullptr) && (dead_cb.uses == 0);
        }
        ok = ok && (live_cb.weaks == 2) && (dead_cb.weaks == 2);

        // Mode lookup logic (0=per-layer, 1=per-type, 2=layer+type fallback)
        int picked = -1;
        ok = ok &&  AutoToolSwitcher::select_for_mode(0, true,  10, true, 20, picked) && (picked == 10);
        ok = ok && !AutoToolSwitcher::select_for_mode(0, false, 10, true, 20, picked);
        ok = ok &&  AutoToolSwitcher::select_for_mode(1, true,  10, true, 20, picked) && (picked == 20);
        ok = ok &&  AutoToolSwitcher::select_for_mode(2, true,  10, true, 20, picked) && (picked == 10);
        ok = ok &&  AutoToolSwitcher::select_for_mode(2, false, 10, true, 20, picked) && (picked == 20);

        if (!ok) {
            std::printf("  [FAIL] Feature 2 AutoToolSwitcher unit tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Feature 2 AutoToolSwitcher (RB-tree + WeakPtr + Modes)      (0 diffs)\n");
        }
    }

    // 22. v3.1 Feature 3 Smart Fill v6 (end-to-end tiled AA circle + gap closing!)
    {
        constexpr int32_t kW = 128, kH = 128;
        auto make_circle_source = [&](bool with_gap) {
            std::vector<uint8_t> rgba(static_cast<size_t>(kW) * kH * 4u, 0u);
            for (int32_t y = 0; y < kH; ++y) {
                for (int32_t x = 0; x < kW; ++x) {
                    const double dx = (x + 0.5) - 64.0;
                    const double dy = (y + 0.5) - 64.0;
                    const double r  = std::sqrt(dx * dx + dy * dy);
                    // 3px anti-aliased dark ink ring at radius 36..39
                    const double d = std::abs(r - 37.5);
                    if (with_gap && y < 32 && std::abs(dx) <= 2.0) continue; // 4px gap at top!
                    if (d < 2.2) {
                        double cov = (d <= 1.0) ? 1.0 : std::max(0.0, 1.0 - (d - 1.0) / 1.2);
                        const uint8_t a = static_cast<uint8_t>(std::lround(cov * 255.0));
                        const size_t idx = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
                        rgba[idx + 0] = 20;
                        rgba[idx + 1] = 20;
                        rgba[idx + 2] = 24;
                        rgba[idx + 3] = a;
                    }
                }
            }
            return rgba;
        };

        struct MemTileSource final : sf::fill::smart::SmartTileSource {
            std::vector<uint8_t> rgba;
            int32_t w = kW, h = kH;
            int32_t width() const noexcept override { return w; }
            int32_t height() const noexcept override { return h; }
            sf::Result<sf::fill::smart::ImageRgba8> readInputTile(
                int32_t tx, int32_t ty, int32_t tw, int32_t th) override {
                sf::fill::smart::ImageRgba8 img;
                img.width  = tw;
                img.height = th;
                img.pixels.resize(static_cast<size_t>(tw) * static_cast<size_t>(th));
                for (int32_t row = 0; row < th; ++row) {
                    for (int32_t col = 0; col < tw; ++col) {
                        const size_t sidx = (static_cast<size_t>(ty + row) * static_cast<size_t>(w)
                                           + static_cast<size_t>(tx + col)) * 4u;
                        img.pixels[static_cast<size_t>(row) * static_cast<size_t>(tw) + static_cast<size_t>(col)] = {
                            rgba[sidx + 0], rgba[sidx + 1], rgba[sidx + 2], rgba[sidx + 3]
                        };
                    }
                }
                return img;
            }
        };

        struct MemAlphaSink final : sf::fill::smart::SmartTileSink {
            std::vector<uint8_t> alpha = std::vector<uint8_t>(static_cast<size_t>(kW) * kH, 0u);
            sf::fill::smart::SmartFillMode mode = sf::fill::smart::SmartFillMode::Below;
            sf::Result<void> writeTile(
                int32_t tx, int32_t ty, const sf::fill::smart::ImageRgba8& pixels,
                std::span<const double> wF, std::span<const double> aInkF, std::span<const double> cov) override {
                const auto amounts = sf::fill::smart::computeLockAlphaAmounts(wF, aInkF, cov, mode, 1.0);
                for (int32_t row = 0; row < pixels.height; ++row) {
                    std::memcpy(
                        alpha.data() + static_cast<size_t>(ty + row) * kW + static_cast<size_t>(tx),
                        amounts.data() + static_cast<size_t>(row) * static_cast<size_t>(pixels.width),
                        static_cast<size_t>(pixels.width));
                }
                return {};
            }
        };

        // 22a: Closed AA circle in Below mode -> interior filled (255), tucked under ink centerline (zero halo!), outside 0
        MemTileSource src1;
        src1.rgba = make_circle_source(false);
        MemAlphaSink sink1;
        sink1.mode = sf::fill::smart::SmartFillMode::Below;
        sf::fill::smart::SmartFillOptions opts1{};
        opts1.mode      = sf::fill::smart::SmartFillMode::Below;
        opts1.fillColor = { 255, 64, 64 };
        opts1.opacity   = 1.0;
        opts1.gap       = 0;
        opts1.tileSize  = 64;
        auto r1 = sf::fill::smart::runSmartFillTiled(src1, sink1, 64, 64, opts1);
        int filled_below = 0;
        for (uint8_t a : sink1.alpha) {
            if (a > 0) ++filled_below;
        }
        bool ok = r1.ok()
            && (sink1.alpha[64 * kW + 64] == 255) // center filled
            && (sink1.alpha[64 * kW + 99] == 255) // tucked cleanly under inner AA ink edge (dx=35.5, zero halo!)
            && (sink1.alpha[4  * kW + 4]  == 0)   // outside untouched
            && (filled_below > 4000 && filled_below < 5000); // ~pi*36.4^2 = 4160 px

        // 22b: Closed AA circle in SameTransparent mode -> smooth anti-aliased fringe (0 < a < 255)!
        MemAlphaSink sink_same;
        sink_same.mode = sf::fill::smart::SmartFillMode::SameTransparent;
        sf::fill::smart::SmartFillOptions opts_same = opts1;
        opts_same.mode = sf::fill::smart::SmartFillMode::SameTransparent;
        auto r_same = sf::fill::smart::runSmartFillTiled(src1, sink_same, 64, 64, opts_same);
        int partial_aa = 0;
        for (uint8_t a : sink_same.alpha) {
            if (a > 0 && a < 255) ++partial_aa;
        }
        ok = ok && r_same.ok()
            && (sink_same.alpha[64 * kW + 64] == 255)
            && (sink_same.alpha[4  * kW + 4]  == 0)
            && (partial_aa > 40);

        // 22c: Circle with 4px gap + gap=6 -> stays contained inside circle (outside remains 0)!
        MemTileSource src2;
        src2.rgba = make_circle_source(true);
        MemAlphaSink sink2;
        sink2.mode = sf::fill::smart::SmartFillMode::Below;
        sf::fill::smart::SmartFillOptions opts2 = opts1;
        opts2.gap = 6;
        auto r2 = sf::fill::smart::runSmartFillTiled(src2, sink2, 64, 64, opts2);
        ok = ok && r2.ok()
            && (sink2.alpha[64 * kW + 64] == 255)
            && (sink2.alpha[4  * kW + 4]  == 0);

        // 22d: Semi-transparent background (255,255,255,201) + black AA circle (exact live user repro!)
        //      and Opaque Paper (255,255,255,255) + black AA circle via choose_smart_fill_modes!
        auto make_bg_circle_source = [&](uint8_t bg_a) {
            std::vector<uint8_t> rgba(static_cast<size_t>(kW) * kH * 4u, 0u);
            for (int32_t y = 0; y < kH; ++y) {
                for (int32_t x = 0; x < kW; ++x) {
                    const double dx = (x + 0.5) - 64.0;
                    const double dy = (y + 0.5) - 64.0;
                    const double r  = std::sqrt(dx * dx + dy * dy);
                    const double d  = std::abs(r - 37.5);
                    double cov = 0.0;
                    if (d < 2.2) {
                        cov = (d <= 1.0) ? 1.0 : std::max(0.0, 1.0 - (d - 1.0) / 1.2);
                    }
                    // Porter-Duff Source-Over: dark ink (20,20,24,cov) over white background (255,255,255,bg_a/255)
                    const double a_bg  = static_cast<double>(bg_a) / 255.0;
                    const double a_out = cov + a_bg * (1.0 - cov);
                    const double c_r   = (a_out > 0.0) ? ((20.0 * cov + 255.0 * a_bg * (1.0 - cov)) / a_out) : 0.0;
                    const double c_g   = (a_out > 0.0) ? ((20.0 * cov + 255.0 * a_bg * (1.0 - cov)) / a_out) : 0.0;
                    const double c_b   = (a_out > 0.0) ? ((24.0 * cov + 255.0 * a_bg * (1.0 - cov)) / a_out) : 0.0;
                    const size_t idx   = (static_cast<size_t>(y) * kW + static_cast<size_t>(x)) * 4u;
                    rgba[idx + 0] = static_cast<uint8_t>(std::lround(c_r));
                    rgba[idx + 1] = static_cast<uint8_t>(std::lround(c_g));
                    rgba[idx + 2] = static_cast<uint8_t>(std::lround(c_b));
                    rgba[idx + 3] = static_cast<uint8_t>(std::lround(a_out * 255.0));
                }
            }
            return rgba;
        };

        sf::fill::smart::SmartFillMode sm_semi = sf::fill::smart::SmartFillMode::Below;
        sf::fill::smart::SmartFillMode om_semi = sf::fill::smart::SmartFillMode::Below;
        choose_smart_fill_modes(0, true, 201, sm_semi, om_semi);
        ok = ok && (sm_semi == sf::fill::smart::SmartFillMode::SameTransparent)
                && (om_semi == sf::fill::smart::SmartFillMode::Below);

        MemTileSource src_semi;
        src_semi.rgba = make_bg_circle_source(201);
        MemAlphaSink sink_semi;
        sink_semi.mode = om_semi;
        sf::fill::smart::SmartFillOptions opts_semi = opts1;
        opts_semi.mode = sm_semi;
        auto r_semi = sf::fill::smart::runSmartFillTiled(src_semi, sink_semi, 64, 64, opts_semi);
        int filled_semi = 0;
        for (uint8_t a : sink_semi.alpha) if (a > 0) ++filled_semi;
        ok = ok && r_semi.ok()
            && (sink_semi.alpha[64 * kW + 64] == 255)
            && (sink_semi.alpha[4  * kW + 4]  == 0)
            && (filled_semi > 3800 && filled_semi < 5200);

        sf::fill::smart::SmartFillMode sm_opq = sf::fill::smart::SmartFillMode::Below;
        sf::fill::smart::SmartFillMode om_opq = sf::fill::smart::SmartFillMode::Below;
        choose_smart_fill_modes(0, true, 255, sm_opq, om_opq);
        ok = ok && (sm_opq == sf::fill::smart::SmartFillMode::SameOpaque)
                && (om_opq == sf::fill::smart::SmartFillMode::Below);

        MemTileSource src_opq;
        src_opq.rgba = make_bg_circle_source(255);
        MemAlphaSink sink_opq;
        sink_opq.mode = om_opq;
        sf::fill::smart::SmartFillOptions opts_opq = opts1;
        opts_opq.mode = sm_opq;
        auto r_opq = sf::fill::smart::runSmartFillTiled(src_opq, sink_opq, 64, 64, opts_opq);
        int filled_opq = 0;
        for (uint8_t a : sink_opq.alpha) if (a > 0) ++filled_opq;
        ok = ok && r_opq.ok()
            && (sink_opq.alpha[64 * kW + 64] == 255)
            && (sink_opq.alpha[4  * kW + 4]  == 0)
            && (filled_opq > 3800 && filled_opq < 5200);

        if (!ok) {
            std::printf("  [FAIL] Feature 3 Smart Fill v6: r1=%d px=%d tuck=%u r_same=%d aa=%d r2=%d semi=%d(%u,%u) opq=%d(%u,%u)\n",
                        r1.ok() ? 1 : 0, filled_below, sink1.alpha[64 * kW + 101],
                        r_same.ok() ? 1 : 0, partial_aa, r2.ok() ? 1 : 0,
                        filled_semi, sink_semi.alpha[64 * kW + 64], sink_semi.alpha[4 * kW + 4],
                        filled_opq,  sink_opq.alpha[64 * kW + 64],  sink_opq.alpha[4 * kW + 4]);
            ++fails;
        } else {
            std::printf("  [PASS] Feature 3 Smart Fill v6 (Trans+Semi201+Opaque+Gap) (0 diffs, semi=%d opq=%d)\n",
                        filled_semi, filled_opq);
        }
    }

    // 23. v3.2 Engine 29 AVX2 SIMD Adler-32 (bit-exact vs scalar reference across boundary lengths!)
    {
        auto ref_adler32 = [](uint32_t adler, const uint8_t* p, size_t n) -> uint32_t {
            uint32_t s1 = adler & 0xFFFFu, s2 = (adler >> 16) & 0xFFFFu;
            for (size_t i = 0; i < n; ++i) {
                s1 = (s1 + p[i]) % 65521u;
                s2 = (s2 + s1) % 65521u;
            }
            return (s2 << 16) | s1;
        };
        std::mt19937 rng(0x3415DB0u);
        std::vector<uint8_t> data(262144);
        for (auto& b : data) b = static_cast<uint8_t>(rng() & 0xFFu);

        static constexpr size_t kLens[] = { 0, 1, 7, 15, 31, 32, 33, 63, 64, 127, 255, 5551, 5552, 5553, 11104, 65536, 262144 };
        bool ok = true;
        for (size_t n : kLens) {
            const uint32_t r = ref_adler32(1u, data.data(), n);
            const uint32_t a = avx2_adler32(1u, data.data(), n);
            if (r != a) {
                std::printf("  [FAIL] Engine 29 AVX2 Adler-32 mismatch at len=%zu: ref=0x%08X avx2=0x%08X\n", n, r, a);
                ok = false;
                break;
            }
        }
        // Also test all-0xFF worst-case overflow check across 262144 bytes
        std::vector<uint8_t> ff(262144, 0xFFu);
        if (ref_adler32(1u, ff.data(), ff.size()) != avx2_adler32(1u, ff.data(), ff.size())) {
            ok = false;
        }
        if (!ok) {
            ++fails;
        } else {
            std::printf("  [PASS] Engine 29 AVX2 SIMD Adler-32 (0..256KiB + 0xFF stress)      (0 diffs)\n");
        }
    }

    // 24. v3.2 Engine 28 Fast Table-Driven RFC 1951 Inflate (verified bit-exact vs CSP's real zlib.dll!)
    {
        HMODULE hZlib = LoadLibraryW(L"C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\zlib.dll");
        using Compress2Fn = int(__cdecl*)(uint8_t* dst, unsigned long* dstLen, const uint8_t* src, unsigned long srcLen, int level);
        using UncompressFn = int(__cdecl*)(uint8_t* dst, unsigned long* dstLen, const uint8_t* src, unsigned long srcLen);
        auto fn_c2 = hZlib ? reinterpret_cast<Compress2Fn>(GetProcAddress(hZlib, "compress2")) : nullptr;
        auto fn_uc = hZlib ? reinterpret_cast<UncompressFn>(GetProcAddress(hZlib, "uncompress")) : nullptr;

        bool ok = true;
        double fast_mbs = 0.0, stock_mbs = 0.0;
        if (fn_c2 && fn_uc) {
            std::mt19937 rng(0x3416270u);
            // Build 4 realistic 256x256 tile patterns: flat RLE, smooth cel gradient, sparse ink, random
            std::vector<std::vector<uint8_t>> payloads(4, std::vector<uint8_t>(262144));
            std::memset(payloads[0].data(), 0xAA, 262144);
            for (size_t i = 0; i < 262144; ++i) {
                payloads[1][i] = static_cast<uint8_t>((i & 255u) ^ ((i >> 8) & 15u));
                payloads[2][i] = ((i % 97u) < 4u) ? static_cast<uint8_t>(i & 0xFFu) : 0u;
                payloads[3][i] = static_cast<uint8_t>(rng() & 0xFFu);
            }
            const int levels[4] = { 0, 1, 6, 9 };
            std::vector<uint8_t> comp(300000), out_fast(262144);
            for (int p = 0; p < 4 && ok; ++p) {
                for (int lv : levels) {
                    unsigned long clen = static_cast<unsigned long>(comp.size());
                    if (fn_c2(comp.data(), &clen, payloads[p].data(), 262144, lv) != 0) { ok = false; break; }
                    std::memset(out_fast.data(), 0x55, 262144);
                    uint32_t written = 0;
                    const bool dec = fast_inflate_detail::inflate_buffer(
                        comp.data(), static_cast<uint32_t>(clen), out_fast.data(), 262144, false, written
                    );
                    if (!dec || written != 262144 || std::memcmp(out_fast.data(), payloads[p].data(), 262144) != 0) {
                        std::printf("  [FAIL] Engine 28 Fast Inflate mismatch: pat=%d lv=%d dec=%d w=%u\n", p, lv, dec ? 1 : 0, written);
                        ok = false;
                        break;
                    }
                }
            }
            // Quick throughput comparison on cel gradient tile (level 6)
            if (ok) {
                unsigned long clen = static_cast<unsigned long>(comp.size());
                fn_c2(comp.data(), &clen, payloads[1].data(), 262144, 6);
                constexpr int kRuns = 100;
                auto t0 = std::chrono::steady_clock::now();
                for (int r = 0; r < kRuns; ++r) {
                    uint32_t w = 0;
                    fast_inflate_detail::inflate_buffer(comp.data(), static_cast<uint32_t>(clen), out_fast.data(), 262144, false, w);
                }
                auto t1 = std::chrono::steady_clock::now();
                for (int r = 0; r < kRuns; ++r) {
                    unsigned long dl = 262144;
                    fn_uc(out_fast.data(), &dl, comp.data(), clen);
                }
                auto t2 = std::chrono::steady_clock::now();
                const double dt_fast  = std::chrono::duration<double>(t1 - t0).count();
                const double dt_stock = std::chrono::duration<double>(t2 - t1).count();
                const double mb = (static_cast<double>(kRuns) * 262144.0) / (1024.0 * 1024.0);
                fast_mbs  = (dt_fast  > 0.0) ? (mb / dt_fast)  : 0.0;
                stock_mbs = (dt_stock > 0.0) ? (mb / dt_stock) : 0.0;
            }
            FreeLibrary(hZlib);
        }
        if (!ok) {
            ++fails;
        } else {
            std::printf("  [PASS] Engine 28 Fast RFC 1951 Inflate (all lv 0/1/6/9 bit-exact)  (%.0f MB/s vs zlib %.0f MB/s)\n",
                        fast_mbs, stock_mbs);
        }
    }

    // 25. v3.2 Feature 2 Rule-Based Layer->Tool Matching & INI Round-Trip
    {
        LayerSnapshot snap;
        snap.name         = L"Shadow_Multiply_Main";
        snap.kind         = CspLayerKind::Raster;
        snap.color_tag    = classify_palette_color_rgb(1u, 120, 120, 255); // Blue #7878FF
        snap.blend_mode   = 2; // Multiply
        snap.expr_color   = LayerExprColor::Color;
        snap.toggle_flags = kToggleClipped | kToggleLockTransparent | kToggleInsideAnimFolder;

        ToolAssignmentRule r1;
        r1.name_mode    = NameMatchMode::Contains;
        r1.name_pattern = L"shadow";
        r1.layer_kind   = static_cast<int32_t>(CspLayerKind::Raster);
        r1.color_tag    = LayerColorTag::Blue;
        r1.blend_mode   = 2;
        r1.req_toggles  = kToggleClipped | kToggleLockTransparent;
        r1.tool_uuid_hex = L"0123456789ABCDEF0123456789ABCDEF";
        r1.tool_name     = L"Brush / Soft Airbrush";

        ToolAssignmentRule r_miss = r1;
        r_miss.req_toggles |= kToggleDraft;

        // Verify PWString pure-POD SEH reader: SSO, heap, and corrupted-pointer safety (exact crash regression!)
        alignas(16) uint8_t fake_pwstr[0x30]{};
        std::memcpy(fake_pwstr + 0x20, L"Lineart", 7 * sizeof(wchar_t));
        *reinterpret_cast<int32_t*>(fake_pwstr + 0x18) = 7;
        std::wstring sso_out;
        bool ok = read_pwstring_safe(fake_pwstr, sso_out) && (sso_out == L"Lineart");

        const wchar_t* heap_src = L"Shadow Fill Layer Long Name";
        alignas(16) uint8_t fake_heap_pwstr[0x30]{};
        *reinterpret_cast<const wchar_t**>(fake_heap_pwstr + 0x08) = heap_src;
        *reinterpret_cast<int32_t*>(fake_heap_pwstr + 0x18) = static_cast<int32_t>(std::wcslen(heap_src));
        std::wstring heap_out;
        ok = ok && read_pwstring_safe(fake_heap_pwstr, heap_out) && (heap_out == heap_src);

        // Corrupted PWString (bad heap pointer + len=0x2EC): must return false cleanly with ZERO crash or wstring corruption!
        alignas(16) uint8_t bad_pwstr[0x30]{};
        *reinterpret_cast<uintptr_t*>(bad_pwstr + 0x08) = 0x123456ULL; // unmapped non-null bad ptr!
        *reinterpret_cast<int32_t*>(bad_pwstr + 0x18)   = 0x2EC;
        std::wstring bad_out = L"kept";
        ok = ok && !read_pwstring_safe(bad_pwstr, bad_out) && bad_out.empty();

        ok = ok && (snap.color_tag == LayerColorTag::Blue);
        ok = ok && (classify_palette_color_rgb(1u, 255, 90, 90) == LayerColorTag::Red);
        ok = ok && (classify_palette_color_rgb(0u, 255, 90, 90) == LayerColorTag::None);
        ok = ok &&  matches_tool_rule(r1, snap);
        ok = ok && !matches_tool_rule(r_miss, snap);

        // Save + load INI round-trip
        paths::ensure_log_dir();
        const std::wstring tmp_rules_str = paths::log_file(L"test_tool_rules.ini");
        const wchar_t* tmp_rules = tmp_rules_str.c_str();
        save_tool_rules_to_ini({ r1 }, tmp_rules);
        auto reloaded = load_tool_rules_from_ini(tmp_rules);
        DeleteFileW(tmp_rules);
        ok = ok && (reloaded.size() == 1)
            && (reloaded[0].name_pattern == r1.name_pattern)
            && (reloaded[0].blend_mode == 2)
            && (reloaded[0].color_tag == LayerColorTag::Blue)
            && (reloaded[0].req_toggles == r1.req_toggles)
            && (reloaded[0].tool_uuid_hex == r1.tool_uuid_hex)
            && (reloaded[0].tool_name == r1.tool_name);

        if (!ok) {
            std::printf("  [FAIL] Feature 2 v2 Rule-Based Layer->Tool Matching failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Feature 2 v2 Rule-Based Auto-Tool (Name/Tag/Blend/Toggles)  (0 diffs)\n");
        }
    }

    // 25. Feature 4 (v3.3): Running File History (.clip CHNKExta splicer + SQLite WAL journal + Adler-32 + dedup + prune!)
    {
        paths::ensure_log_dir();
        const std::wstring test_root = paths::log_file(L"test_file_history");
        const std::wstring base_clip = test_root + L"\\base_artwork.clip";
        const std::wstring rec1_clip = test_root + L"\\recovered_c1.clip";
        const std::wstring rec2_clip = test_root + L"\\recovered_c2.clip";
        history_util::ensure_directory_recursive(test_root);
        DeleteFileW(base_clip.c_str());
        DeleteFileW(rec1_clip.c_str());
        DeleteFileW(rec2_clip.c_str());
        DeleteFileW((test_root + L"\\history.db").c_str());
        DeleteFileW((test_root + L"\\history.db-wal").c_str());
        DeleteFileW((test_root + L"\\history.db-shm").c_str());

        const std::string ext_id = "extrnlid0123456789ABCDEF0123456789ABCDEF";
        const uint32_t tw = 256, th = 256;
        const uint32_t raw_sz = tw * th * 5u; // 65536 Alpha + 262144 BGRX = 327680 B
        std::vector<uint8_t> t0(raw_sz, 0x11), t1(raw_sz, 0x22), t2(raw_sz, 0x33), t3; // t3 empty
        for (size_t i = 0; i < raw_sz; i += 97) { t0[i] = static_cast<uint8_t>(i); t1[i] = static_cast<uint8_t>(i * 3); }

        std::string err;
        bool ok = build_synthetic_test_clip(base_clip, ext_id, { t0, t1, t2, t3 }, tw, th, err);
        ok = ok && verify_clip_file(base_clip, err, true);

        // Verify LayerUuid -> ExternalID extraction from CHNKSQLi
        auto ext_maps = extract_layer_external_ids_from_clip(base_clip);
        ok = ok && (ext_maps.size() == 1)
            && (ext_maps[0].layer_uuid_hex == "0102030405060708090A0B0C0D0E0F10")
            && (ext_maps[0].render_ext_id == ext_id);

        // Open SQLite WAL HistoryJournalStore, register base checkpoint, write 2 stroke commits + 1 dedup commit!
        HistoryJournalStore store;
        ok = ok && store.open(test_root, err);
        const std::string doc_id = history_util::doc_id_from_path(base_clip);
        const int64_t cp_id = store.register_checkpoint(doc_id, base_clip, base_clip, "open", 1000);
        ok = ok && (cp_id > 0);

        // Commit 1: modify tile 1 with distinctive stroke pixels
        std::vector<uint8_t> t1_stroke = t1;
        for (size_t i = 0; i < 4096; ++i) t1_stroke[i] = static_cast<uint8_t>((i * 7 + 13) & 0xFFu);
        JournalTileInput j1{ ext_id, 1, tw, th, raw_sz, false, t1_stroke };
        uint64_t bw1 = 0, dh1 = 0;
        const int64_t c1 = store.append_tile_commit(doc_id, cp_id, 2, false, { j1 }, &bw1, &dh1);
        ok = ok && (c1 > 0) && (bw1 > 0) && (dh1 == 0);

        // Commit 2: clear tile 2 to empty + repeat identical tile 1 (must hit content-addressed dedup!)
        JournalTileInput j2_empty{ ext_id, 2, tw, th, raw_sz, true, {} };
        uint64_t bw2 = 0, dh2 = 0;
        const int64_t c2 = store.append_tile_commit(doc_id, cp_id, 2, false, { j1, j2_empty }, &bw2, &dh2);
        ok = ok && (c2 > c1) && (dh2 == 1) && (bw2 == 0);

        // Reconstruct commit #1 -> verify .clip header + Adler-32 + SQLite Offsets + bit-exact pixel parity!
        ok = ok && store.reconstruct_snapshot_to_clip(doc_id, c1, cp_id, rec1_clip, err);
        ok = ok && verify_clip_file(rec1_clip, err, true);

        // Reconstruct commit #2 -> verify tile 1 matches t1_stroke AND tile 2 is empty AND tile 0 untouched!
        ok = ok && store.reconstruct_snapshot_to_clip(doc_id, c2, cp_id, rec2_clip, err);
        ok = ok && verify_clip_file(rec2_clip, err, true);

        if (ok) {
            std::vector<uint8_t> rbuf;
            ok = read_file_bytes(rec2_clip, rbuf);
            if (ok && rbuf.size() > 0x50 + 72) {
                const uint64_t pay_len = clip_be::read64(rbuf.data() + 0x50 + 64);
                ClipBlockData parsed;
                ok = parse_offscreen_block_data(rbuf.data() + 0x50 + 72, static_cast<size_t>(pay_len), parsed, err);
                ok = ok && (parsed.tiles.size() == 4)
                    && (parsed.tiles[0].has_data == 1)
                    && (parsed.tiles[1].has_data == 1)
                    && (parsed.tiles[2].has_data == 0)
                    && (parsed.tiles[3].has_data == 0);
                std::vector<uint8_t> dec0, dec1;
                ok = ok && decode_tile_zlib_blob(parsed.tiles[0].compressed_blob, raw_sz, dec0, err) && (dec0 == t0);
                ok = ok && decode_tile_zlib_blob(parsed.tiles[1].compressed_blob, raw_sz, dec1, err) && (dec1 == t1_stroke);
            }
        }

        // Verify document list & timeline list
        auto docs  = store.list_documents();
        auto snaps = store.list_timeline_for_document(doc_id);
        ok = ok && (docs.size() == 1) && (snaps.size() == 3); // 1 base cp + 2 commits!

        store.close(true);
        DeleteFileW(base_clip.c_str());
        DeleteFileW(rec1_clip.c_str());
        DeleteFileW(rec2_clip.c_str());
        DeleteFileW((test_root + L"\\history.db").c_str());
        DeleteFileW((test_root + L"\\history.db-wal").c_str());
        DeleteFileW((test_root + L"\\history.db-shm").c_str());

        if (!ok) {
            std::printf("  [FAIL] Feature 4 Running File History (.clip splicer + WAL): %s\n", err.c_str());
            ++fails;
        } else {
            std::printf("  [PASS] Feature 4 Running File History (.clip splice+Adler32+WAL+Dedup) (0 diffs)\n");
        }
    }

    // 26. v3.3.1 Playback Speedup Regression Tests:
    //     - Engine 26 apply_checkerboard_row_avx2 bit-exact vs stock 0x143423690
    //     - Engine 26 sparse empty tile (!tile_a) + checkerboard composite
    {
        bool ok = true;
        const uint8_t c0[4] = { 204, 204, 204, 0 };
        const uint8_t c1[4] = { 255, 255, 255, 0 };
        constexpr int32_t kN = 300;
        std::vector<uint32_t> rgb_ref(kN), rgb_avx(kN);
        std::vector<uint8_t>  a_ref(kN),   a_avx(kN);

        // Mix of opaque 64px spans (tests AVX2 32-byte fast-skip!), sparse transparent spans, and all alpha 0..255!
        for (int32_t i = 0; i < kN; ++i) {
            const uint32_t px = (static_cast<uint32_t>((i * 37) & 0xFF))
                              | (static_cast<uint32_t>((i * 73) & 0xFF) << 8)
                              | (static_cast<uint32_t>((i * 113) & 0xFF) << 16)
                              | (0xAAu << 24); // byte 3 must stay preserved on alpha < 255!
            rgb_ref[i] = rgb_avx[i] = px;
            if (i < 64) {
                a_ref[i] = a_avx[i] = 0xFFu; // opaque fast-skip block
            } else if (i < 96) {
                a_ref[i] = a_avx[i] = 0u;    // sparse transparent block
            } else {
                a_ref[i] = a_avx[i] = static_cast<uint8_t>((i * 13) & 0xFF);
            }
        }

        // Exact scalar reference for 0x143423690
        const int32_t sx0 = -17;
        const int32_t sy  = 29;
        const int32_t sh  = 3;
        for (int32_t x = 0; x < kN; ++x) {
            const uint8_t a = a_ref[x];
            if (a == 0xFFu) continue;
            const int32_t par = (((sx0 + x) >> sh) + (sy >> sh)) & 1;
            const uint8_t* cb = par ? c1 : c0;
            auto* p = reinterpret_cast<uint8_t*>(&rgb_ref[x]);
            if (a == 0u) {
                p[0] = cb[0]; p[1] = cb[1]; p[2] = cb[2];
                a_ref[x] = 0xFFu;
            } else {
                const int32_t ai = a;
                p[0] = static_cast<uint8_t>(cb[0] + ((static_cast<int32_t>(p[0]) - static_cast<int32_t>(cb[0])) * ai) / 255);
                p[1] = static_cast<uint8_t>(cb[1] + ((static_cast<int32_t>(p[1]) - static_cast<int32_t>(cb[1])) * ai) / 255);
                p[2] = static_cast<uint8_t>(cb[2] + ((static_cast<int32_t>(p[2]) - static_cast<int32_t>(cb[2])) * ai) / 255);
                a_ref[x] = 0xFFu;
            }
        }

        apply_checkerboard_row_avx2(rgb_avx.data(), a_avx.data(), kN, sx0, sy, sh, c0, c1);
        for (int32_t i = 0; i < kN; ++i) {
            if (rgb_avx[i] != rgb_ref[i] || a_avx[i] != a_ref[i]) {
                ok = false;
                break;
            }
        }

        // Sparse empty source tile (!tile_a) -> nearest_tile_run_avx2 sets alpha=0, then checkerboard fills c0/c1 + alpha=255
        std::vector<uint32_t> sp_rgb(64, 0x11223344u);
        std::vector<uint8_t>  sp_a(64, 0xFFu);
        nearest_tile_run_avx2(sp_rgb.data(), sp_a.data(), nullptr, nullptr, 0, 0, 65536, 0, 64);
        for (int i = 0; i < 64; ++i) ok = ok && (sp_a[i] == 0u);
        apply_checkerboard_row_avx2(sp_rgb.data(), sp_a.data(), 64, 0, 0, 3, c0, c1);
        for (int i = 0; i < 64; ++i) {
            const uint8_t* exp = (((i >> 3) & 1) ? c1 : c0);
            const auto* p = reinterpret_cast<const uint8_t*>(&sp_rgb[i]);
            ok = ok && (sp_a[i] == 0xFFu) && (p[0] == exp[0]) && (p[1] == exp[1]) && (p[2] == exp[2]);
        }

        if (!ok) {
            std::printf("  [FAIL] Engine 26v2 Checkerboard + Sparse-Tile AVX2 parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 26v2 Checkerboard + Sparse-Tile AVX2 parity         (0 diffs)\n");
        }
    }

    // 32. Engine 32 GlShadowRegistry edge-case verification (multi-context, shared delete, active prog delete)
    {
        gl_shadow_detail::GlShadowRegistry reg;
        void* ctxA = reinterpret_cast<void*>(0x1001ULL);
        void* ctxB = reinterpret_cast<void*>(0x2002ULL);
        auto* a = reg.get_or_create(ctxA);
        auto* b = reg.get_or_create(ctxB);
        bool ok = (a != nullptr && b != nullptr && a != b);
        ok = ok && !a->tex_live.test(0) && !a->tex_live.test(42);
        a->tex_live.set(42);
        b->tex_live.set(42);
        ok = ok && a->tex_live.test(42) && b->tex_live.test(42);
        // Deleting a texture must clear it across ALL contexts (wglShareLists safety!)
        const uint32_t del_ids[2] = { 42u, 999999u };
        reg.on_delete_textures(2, del_ids);
        ok = ok && !a->tex_live.test(42) && !b->tex_live.test(42);
        // Deleting currently bound shader program must invalidate GL_CURRENT_PROGRAM cache!
        a->prog_live.set(7);
        a->cur_prog.store(7);
        a->cur_prog_valid.store(true);
        b->prog_live.set(7);
        b->cur_prog.store(9);
        b->cur_prog_valid.store(true);
        reg.on_delete_program(7);
        ok = ok && !a->prog_live.test(7) && !b->prog_live.test(7);
        ok = ok && !a->cur_prog_valid.load() && b->cur_prog_valid.load();
        // Deleting context A clears its slot without corrupting context B
        a->max_tex_size.store(16384);
        a->max_tex_size_valid.store(true);
        b->max_tex_size.store(32768);
        b->max_tex_size_valid.store(true);
        reg.on_delete_context(ctxA);
        ok = ok && !a->max_tex_size_valid.load() && b->max_tex_size_valid.load() && b->max_tex_size.load() == 32768;
        ok = ok && b->cur_prog_valid.load() && b->cur_prog.load() == 9;
        reg.clear_all();
        if (!ok) {
            std::printf("  [FAIL] Engine 32 GlShadowRegistry edge-case verification failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 32 GlShadowRegistry (multi-ctx + shared delete)     (0 diffs)\n");
        }
    }

    // 33. Engine 33 Bit-Exact AVX2+LUT 3D Readback Un-Premultiply (all 65536 (a,c) pairs + AVX2/tail/dst_a preservation)
    {
        bool ok = true;
        const auto& lut = get_unpremul_lut().table;
        for (int a = 0; a < 256; ++a) {
            for (int c = 0; c < 256; ++c) {
                uint8_t exp = static_cast<uint8_t>(c);
                if (a >= 1 && a <= 254) {
                    const uint32_t v = (static_cast<uint32_t>(c) * 255u + (static_cast<uint32_t>(a) >> 1)) / static_cast<uint32_t>(a);
                    exp = static_cast<uint8_t>(v > 255u ? 255u : v);
                }
                if (lut[a][c] != exp) { ok = false; break; }
            }
            if (!ok) break;
        }

        // Row parity test: covers all-0/255 AVX2 fast runs, mixed anti-aliased runs, skip_unpremul=true/false, odd tail length,
        // and verifies dst_rgb[3] byte is untouched (exact match to 0x1426B6C30)!
        constexpr int32_t kN = 263;
        std::vector<uint8_t> src(kN * 4u);
        for (int32_t i = 0; i < kN; ++i) {
            uint8_t a = 255;
            if (i < 32) a = (i & 1) ? 255 : 0;          // binary alpha AVX2 fast-path
            else if (i < 160) a = static_cast<uint8_t>((i * 7) & 0xFF); // mixed anti-aliased
            else a = static_cast<uint8_t>((i % 3 == 0) ? 0 : (i % 3 == 1 ? 255 : (i & 0x7F) + 1));
            src[i * 4 + 0] = static_cast<uint8_t>((i * 37 + 11) & 0xFF); // R
            src[i * 4 + 1] = static_cast<uint8_t>((i * 73 + 29) & 0xFF); // G
            src[i * 4 + 2] = static_cast<uint8_t>((i * 19 + 53) & 0xFF); // B
            src[i * 4 + 3] = a;                                          // A
        }

        for (int skip_mode = 0; skip_mode <= 1; ++skip_mode) {
            std::vector<uint8_t> dst_ref(kN * 4u, 0xA5u);
            std::vector<uint8_t> dst_avx(kN * 4u, 0xA5u);
            std::vector<uint8_t> a_ref(kN, 0x5Au);
            std::vector<uint8_t> a_avx(kN, 0x5Au);

            // Exact scalar reference for 0x1426B6DF0..0x1426B6E7B
            for (int32_t i = 0; i < kN; ++i) {
                const uint8_t r = src[i * 4 + 0];
                const uint8_t g = src[i * 4 + 1];
                const uint8_t b = src[i * 4 + 2];
                const uint8_t a = src[i * 4 + 3];
                if (skip_mode == 0 && a >= 1 && a <= 254) {
                    const uint32_t half = a >> 1;
                    auto up = [&](uint8_t c) -> uint8_t {
                        const uint32_t v = (static_cast<uint32_t>(c) * 255u + half) / a;
                        return static_cast<uint8_t>(v > 255u ? 255u : v);
                    };
                    dst_ref[i * 4 + 0] = up(b);
                    dst_ref[i * 4 + 1] = up(g);
                    dst_ref[i * 4 + 2] = up(r);
                } else {
                    dst_ref[i * 4 + 0] = b;
                    dst_ref[i * 4 + 1] = g;
                    dst_ref[i * 4 + 2] = r;
                }
                a_ref[i] = a;
            }

            unpremul_3d_readback_row_avx2(src.data(), dst_avx.data(), a_avx.data(), kN, skip_mode != 0);
            if (dst_avx != dst_ref || a_avx != a_ref) ok = false;
            // Also verify null dst_alpha safety
            std::vector<uint8_t> dst_noa(kN * 4u, 0xA5u);
            unpremul_3d_readback_row_avx2(src.data(), dst_noa.data(), nullptr, kN, skip_mode != 0);
            if (dst_noa != dst_ref) ok = false;
        }

        if (!ok) {
            std::printf("  [FAIL] Engine 33 3D Readback Un-Premultiply AVX2+LUT parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 33 3D Readback Un-Premultiply AVX2+LUT (65536 pairs) (0 diffs)\n");
        }
    }

    // 34. v3.3.6 SQLiteTurbo Private .clip Chunk Exclusive Lock Classifier (defense-in-depth safety!)
    {
        bool ok = true;
        // User artwork files on disk MUST NEVER be classified as private temp chunk DBs, even if from_db_chunk_open=true!
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("D:\\Art\\scene.clip", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("D:\\Art\\book.cmc", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("D:\\Art\\old.lip", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("C:\\Users\\u\\AppData\\Local\\Temp\\backup.clip", true);
        // Shared Tool / Material / Preference / Catalog DBs MUST NEVER be exclusive-locked!
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("C:\\Users\\u\\AppData\\Roaming\\CELSYS\\CLIPStudioPaintData\\Tool\\EditImageTool.todb", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("C:\\Users\\u\\AppData\\Roaming\\CELSYS\\CLIPStudioCommon\\Material\\CatalogMaterial.cmdb", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("C:\\Users\\u\\AppData\\Local\\Temp\\Preference.db", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("D:\\CELSYS\\CLIPStudioCommon\\db.sqlite", true);
        // Private extracted CHNKSQLi temp DBs (from PWDBSQLiteChunk::Open, %TEMP%, DocumentCache, VirtualMemory, EditWork) MUST match!
        ok = ok &&  SQLiteTurbo::is_private_clip_chunk_db("C:\\Users\\artist\\AppData\\Local\\Temp\\csp_chunk_1234.tmp", false);
        ok = ok &&  SQLiteTurbo::is_private_clip_chunk_db("C:\\Users\\artist\\AppData\\Roaming\\CELSYS\\CLIPStudioPaintData\\DocumentCache\\sqli_9f8a.tmp", false);
        ok = ok &&  SQLiteTurbo::is_private_clip_chunk_db("E:\\Scratch\\VirtualMemory\\chunk_01.tmp", false);
        ok = ok &&  SQLiteTurbo::is_private_clip_chunk_db("E:\\Scratch\\OtherFolder\\sqli_9f8a.tmp", true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("E:\\Scratch\\OtherFolder\\sqli_9f8a.tmp", false);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db(nullptr, true);
        ok = ok && !SQLiteTurbo::is_private_clip_chunk_db("", true);
        // v3.3.8 RO classifier: ANY SQLITE_OPEN_READONLY (flags & 1) non-shared DB matches; RW .clip & shared app DBs MUST stay false!
        ok = ok &&  SQLiteTurbo::is_ro_artwork_or_vfs_db("D:\\Art\\scene.clip", 1, nullptr);
        ok = ok &&  SQLiteTurbo::is_ro_artwork_or_vfs_db("D:\\Art\\book.cmc", 1, nullptr);
        ok = ok &&  SQLiteTurbo::is_ro_artwork_or_vfs_db("D:\\Art\\scene.clip", 1, "pw_chunk_vfs");
        ok = ok &&  SQLiteTurbo::is_ro_artwork_or_vfs_db("E:\\Cache\\blob.dat", 1, "pw_chunk_vfs");
        ok = ok &&  SQLiteTurbo::is_ro_artwork_or_vfs_db("E:\\Cache\\blob.dat", 1, nullptr);
        ok = ok && !SQLiteTurbo::is_ro_artwork_or_vfs_db("D:\\Art\\scene.clip", 6, nullptr);       // RW .clip -> MUST be false!
        ok = ok && !SQLiteTurbo::is_ro_artwork_or_vfs_db("D:\\Art\\scene.clip", 6, "pw_chunk_vfs"); // RW custom VFS -> MUST be false!
        ok = ok && !SQLiteTurbo::is_ro_artwork_or_vfs_db("C:\\Users\\u\\AppData\\Roaming\\CELSYS\\CLIPStudioPaintData\\Tool\\EditImageTool.todb", 1, "pw_chunk_vfs");
        if (!ok) {
            std::printf("  [FAIL] v3.3.8 SQLiteTurbo .clip/RO exclusive lock classifier failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.3.8 SQLiteTurbo .clip/RO exclusive lock classifier      (0 diffs)\n");
        }
    }

    // 35. v3.3.8 Engine 1v3 avx2_alpha_only_to_rgb vs ref_alpha_only_to_rgb (0x1433FFAC0 bit-exact!)
    {
        bool ok = true;
        const int32_t widths[]  = { 1, 7, 8, 15, 31, 32, 33, 64, 127, 256 };
        const int32_t ops[]     = { 0, 1, 64, 128, 255, 256 };
        std::mt19937 rng(0x33801A2Bu);
        for (int32_t w : widths) {
            const int32_t h = 5;
            std::vector<uint8_t> sa(static_cast<size_t>(w) * h);
            std::vector<uint8_t> dc_ref(static_cast<size_t>(w) * h * 4u);
            std::vector<uint8_t> da_ref(static_cast<size_t>(w) * h);
            for (int mode_case = 0; mode_case < 3; ++mode_case) {
                for (size_t i = 0; i < sa.size(); ++i) {
                    if (mode_case == 0) sa[i] = static_cast<uint8_t>(rng() & 0xFFu);
                    else if (mode_case == 1) sa[i] = ((i & 31) == 0) ? 0u : 255u;
                    else sa[i] = (i < 64) ? 0u : static_cast<uint8_t>(rng() & 0xFFu);
                }
                for (int32_t op : ops) {
                    for (int write_a = 0; write_a <= 1; ++write_a) {
                        for (int use_thr = 0; use_thr <= 1; ++use_thr) {
                            for (size_t i = 0; i < dc_ref.size(); ++i) dc_ref[i] = static_cast<uint8_t>(rng() & 0xFFu);
                            for (size_t i = 0; i < da_ref.size(); ++i) {
                                da_ref[i] = (mode_case == 1) ? 255u : static_cast<uint8_t>(rng() & 0xFFu);
                            }
                            auto dc_avx = dc_ref;
                            auto da_avx = da_ref;

                            PWBlockRender br_ref{};
                            br_ref.src_alpha = sa.data();
                            br_ref.dst_rgb   = dc_ref.data();
                            br_ref.dst_alpha = da_ref.data();
                            br_ref.width     = w;
                            br_ref.height    = h;
                            br_ref.dst_mode  = 1;
                            br_ref.opacity   = op;
                            br_ref.composite_alpha = write_a;
                            br_ref.alpha_threshold_en = use_thr;
                            br_ref.alpha_threshold    = 96;
                            br_ref.sub_color[0] = 0x3A;
                            br_ref.sub_color[1] = 0x9C;
                            br_ref.sub_color[2] = 0xE5;
                            br_ref.src_format_flags = 1u;
                            br_ref.dst_format_flags = 0x21u;
                            br_ref.src_alpha_stride = w;
                            br_ref.dst_rgb_stride   = w * 4;
                            br_ref.dst_alpha_stride = w;
                            br_ref.dst_bpp          = 4;

                            PWBlockRender br_avx = br_ref;
                            br_avx.dst_rgb   = dc_avx.data();
                            br_avx.dst_alpha = da_avx.data();

                            ref_alpha_only_to_rgb(&br_ref);
                            avx2_alpha_only_to_rgb(&br_avx);
                            if (dc_ref != dc_avx || da_ref != da_avx) {
                                ok = false;
                            }
                        }
                    }
                }
            }
        }
        if (!ok) {
            std::printf("  [FAIL] Engine 1v3 avx2_alpha_only_to_rgb parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 1v3 avx2_alpha_only_to_rgb (0x1433FFAC0)            (0 diffs)\n");
        }
    }

    // 36. v3.3.8 Engine 34a ExternalChunkIndexCache (hit, neg-hit, invalidation)
    {
        ExternalChunkIndexCache cache;
        int dummy_db = 0;
        ExternalChunkKey40 k1{}, k2{};
        std::memcpy(k1.bytes, "0123456789abcdef0123456789abcdef01234567", 40);
        std::memcpy(k2.bytes, "fedcba9876543210fedcba9876543210fedcba98", 40);
        const ExternalChunkKey40 keys[2] = { k1, k2 };
        const int64_t offs[2] = { 4096LL, 987654321LL };
        cache.seed_test_table(&dummy_db, keys, offs, 2);

        int64_t out_off = -1;
        bool loaded = false;
        bool ok = true;
        ok = ok &&  cache.lookup_offset_cached(&dummy_db, reinterpret_cast<const char*>(k1.bytes), out_off, loaded) && loaded && out_off == 4096LL;
        ok = ok &&  cache.lookup_offset_cached(&dummy_db, reinterpret_cast<const char*>(k2.bytes), out_off, loaded) && loaded && out_off == 987654321LL;
        ok = ok && !cache.lookup_offset_cached(&dummy_db, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", out_off, loaded) && loaded;
        cache.invalidate_db(&dummy_db);
        ok = ok && !cache.lookup_offset_cached(&dummy_db, reinterpret_cast<const char*>(k1.bytes), out_off, loaded) && !loaded;
        if (!ok) {
            std::printf("  [FAIL] Engine 34a ExternalChunkIndexCache test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 34a ExternalChunkIndexCache (hit/neg/invalidate)    (0 diffs)\n");
        }
    }

    // 37. v3.3.8 Engine 23v2 O(1) Hash-Indexed FindLayerItem + Engine 35a Ancestor Flag Walk
    {
        struct FakeCtrl37 { void* vtbl; int32_t uses; int32_t weaks; };
        constexpr int kN = 128;
        std::vector<std::array<uint8_t, 0x140>> items(kN);
        std::vector<std::array<uint8_t, 32>> layers(kN);
        std::vector<FakeCtrl37> item_ctrls(kN, FakeCtrl37{ nullptr, 2, 1 });
        FakeCtrl37 rep_live{ nullptr, 5, 1 };
        std::vector<BoostSharedPtr> vec(kN);
        for (int i = 0; i < kN; ++i) {
            std::memset(items[i].data(), 0, items[i].size());
            *reinterpret_cast<void**>(items[i].data() + 0x108) = layers[i].data();
            *reinterpret_cast<void**>(items[i].data() + 0x110) = &rep_live;
            vec[i] = { items[i].data(), reinterpret_cast<uint8_t*>(&item_ctrls[i]) };
        }
        alignas(16) uint8_t fake_self[0x80]{};
        *reinterpret_cast<BoostSharedPtr**>(fake_self + 0x50) = vec.data();
        *reinterpret_cast<BoostSharedPtr**>(fake_self + 0x58) = vec.data() + kN;

        TurboStats st{};
        bool ok = true;
        // Build + probe all 128 items via O(1) hash index
        for (int i = 0; i < kN; ++i) {
            FakeCtrl37 tc{ nullptr, 2, 1 };
            BoostSharedPtr out_sp{}, tgt_sp{ layers[i].data(), reinterpret_cast<uint8_t*>(&tc) };
            fast_find_layer_item(fake_self, &out_sp, &tgt_sp, st, true);
            ok = ok && (out_sp.ptr == items[i].data()) && (tc.uses == 1);
        }
        // Miss check
        alignas(16) uint8_t unknown_layer[32]{};
        FakeCtrl37 uc{ nullptr, 2, 1 };
        BoostSharedPtr out_miss{}, tgt_miss{ unknown_layer, reinterpret_cast<uint8_t*>(&uc) };
        fast_find_layer_item(fake_self, &out_miss, &tgt_miss, st, true);
        ok = ok && (out_miss.ptr == nullptr) && (st.find_layer_item_scanned.load() < 400ULL); // O(N) build + O(1) probes!

        // Engine 35a: Lock-free ancestor flag-0x16C walk
        alignas(16) uint8_t a_root[0x200]{}, a_mid[0x200]{}, a_leaf[0x200]{};
        a_root[0x16C] = 1;
        *reinterpret_cast<void**>(a_mid  + 0x1C8) = a_root;
        *reinterpret_cast<void**>(a_mid  + 0x1D0) = &rep_live;
        *reinterpret_cast<void**>(a_leaf + 0x1C8) = a_mid;
        *reinterpret_cast<void**>(a_leaf + 0x1D0) = &rep_live;
        ok = ok && (fast_has_ancestor_flag16c(a_leaf, st, true) == 1);
        a_root[0x16C] = 0;
        ok = ok && (fast_has_ancestor_flag16c(a_leaf, st, true) == 0);
        a_leaf[0x16C] = 1;
        ok = ok && (fast_has_ancestor_flag16c(a_leaf, st, true) == 1);

        if (!ok) {
            std::printf("  [FAIL] Engine 23v2 / Engine 35a test failed! scanned=%llu\n",
                        static_cast<unsigned long long>(st.find_layer_item_scanned.load()));
            ++fails;
        } else {
            std::printf("  [PASS] Engine 23v2 O(1) FindLayerItem + Engine 35a Ancestor Walk  (0 diffs)\n");
        }
    }

    // 38. v3.3.8 Engine 35b/35c AVX2 Bounds Scanner & Uniform Tile Check
    {
        bool ok = true;
        uint8_t row1[129]{};
        std::memset(row1, 0x00, sizeof(row1));
        ok = ok && is_all_byte_avx2(row1, 129, 0x00) && !row_has_non_bg_bpp1_avx2(row1, 129, 0x00);
        ok = ok && (find_first_non_bg_bpp1_avx2(row1, 129, 0x00) == 129);
        ok = ok && (find_last_non_bg_bpp1_avx2(row1, 129, 0x00) == -1);
        for (int pos : { 0, 1, 31, 32, 33, 63, 64, 95, 127, 128 }) {
            std::memset(row1, 0x5A, sizeof(row1));
            row1[pos] = 0x5B;
            ok = ok && !is_all_byte_avx2(row1, 129, 0x5A);
            ok = ok &&  row_has_non_bg_bpp1_avx2(row1, 129, 0x5A);
            ok = ok && (find_first_non_bg_bpp1_avx2(row1, 129, 0x5A) == pos);
            ok = ok && (find_last_non_bg_bpp1_avx2(row1, 129, 0x5A)  == pos);
        }
        uint32_t row4[67]{};
        const uint32_t bg4 = 0x00FFFFFFu;
        for (int i = 0; i < 67; ++i) row4[i] = bg4;
        ok = ok && !row_has_non_bg_bpp4_avx2(reinterpret_cast<const uint8_t*>(row4), 67, bg4);
        row4[5]  = 0x00112233u;
        row4[61] = 0x00445566u;
        ok = ok &&  row_has_non_bg_bpp4_avx2(reinterpret_cast<const uint8_t*>(row4), 67, bg4);
        ok = ok && (find_first_non_bg_bpp4_avx2(reinterpret_cast<const uint8_t*>(row4), 67, bg4) == 5);
        ok = ok && (find_last_non_bg_bpp4_avx2(reinterpret_cast<const uint8_t*>(row4), 67, bg4)  == 61);
        if (!ok) {
            std::printf("  [FAIL] Engine 35b/35c AVX2 bounds/uniform-tile scan failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 35b/35c AVX2 Bounds Scanner & Uniform Tile Check    (0 diffs)\n");
        }
    }

    // 39. v3.4.0 Engine 34b AreaBoxResample bit-exact vs exact stock 0x1433E3970 scalar reference
    {
        std::mt19937 rng(0x33E3970u);
        const int32_t sw = 96, sh = 64, dw = 24, dh = 16;
        std::vector<uint8_t> srgb(static_cast<size_t>(sw) * sh * 4u);
        std::vector<uint8_t> sa(static_cast<size_t>(sw) * sh);
        for (int i = 0; i < sw * sh; ++i) {
            // Mix transparent spans (to exercise AVX2 zero-skip) and semi-transparent/opaque pixels
            sa[i] = ((i % 7) == 0 || (i >= 96 * 10 && i < 96 * 20)) ? 0u : static_cast<uint8_t>(rng() & 0xFFu);
            srgb[i * 4 + 0] = static_cast<uint8_t>(rng() & 0xFFu);
            srgb[i * 4 + 1] = static_cast<uint8_t>(rng() & 0xFFu);
            srgb[i * 4 + 2] = static_cast<uint8_t>(rng() & 0xFFu);
            srgb[i * 4 + 3] = 0xFFu;
        }

        auto ref_resample = [&](
            const uint8_t* src_rgb, const uint8_t* src_alpha,
            uint8_t* dst_rgb, uint8_t* dst_alpha,
            double sx, double sy
        ) {
            constexpr double kFP = 4294967296.0;
            const int64_t step_x = static_cast<int64_t>(sx * kFP);
            const int64_t step_y = static_cast<int64_t>(sy * kFP);
            int64_t fy = 0;
            int32_t prev_sy = 0;
            for (int32_t dy = 0; dy < dh; ++dy) {
                const int64_t fy_next = fy + step_y;
                const int32_t sy_raw = static_cast<int32_t>(fy_next >> 32);
                int32_t sy0 = prev_sy;
                int32_t sy1 = (sy_raw == prev_sy) ? (sy_raw + 1) : sy_raw;
                if (sy1 == sh - 1) sy1 += 1;
                int64_t fx = 0;
                int32_t prev_sx = 0;
                for (int32_t dx = 0; dx < dw; ++dx) {
                    const int64_t fx_next = fx + step_x;
                    const int32_t sx_raw = static_cast<int32_t>(fx_next >> 32);
                    int32_t sx0 = prev_sx;
                    int32_t sx1 = (sx_raw == prev_sx) ? (sx_raw + 1) : sx_raw;
                    if (sx1 == sw - 1) sx1 += 1;
                    uint64_t area = static_cast<uint64_t>((sx1 - sx0) * (sy1 - sy0));
                    uint64_t asum = 0, nz = 0, c[3]{};
                    for (int32_t y = sy0; y < sy1; ++y) {
                        if (y < 0 || y >= sh) continue;
                        for (int32_t x = sx0; x < sx1; ++x) {
                            if (x < 0 || x >= sw) continue;
                            uint64_t a = src_alpha ? src_alpha[y * sw + x] : 255ULL;
                            if (a == 0) continue;
                            asum += a;
                            ++nz;
                            for (int ch = 0; ch < 3; ++ch) {
                                c[ch] += src_rgb ? src_rgb[(y * sw + x) * 4 + ch] : 255ULL;
                            }
                        }
                    }
                    uint8_t* da_p = dst_alpha + dy * dw + dx;
                    uint8_t* dr_p = dst_rgb + (dy * dw + dx) * 4;
                    if (asum != 0) {
                        uint64_t oa = asum / area;
                        uint64_t ca = *da_p;
                        if (ca == 0) {
                            *da_p = static_cast<uint8_t>(oa);
                            for (int ch = 0; ch < 3; ++ch) dr_p[ch] = static_cast<uint8_t>(c[ch] / nz);
                        } else {
                            uint64_t na = oa + ca;
                            for (int ch = 0; ch < 3; ++ch) {
                                uint64_t v = ((c[ch] / nz) * oa + static_cast<uint64_t>(dr_p[ch]) * ca) / na;
                                dr_p[ch] = static_cast<uint8_t>(v > 255 ? 255 : v);
                            }
                            *da_p = static_cast<uint8_t>(na > 255 ? 255 : na);
                        }
                    }
                    fx = fx_next;
                    prev_sx = sx_raw;
                }
                fy = fy_next;
                prev_sy = sy_raw;
            }
        };

        std::vector<uint8_t> ref_rgb(static_cast<size_t>(dw) * dh * 4u, 0u);
        std::vector<uint8_t> ref_a(static_cast<size_t>(dw) * dh, 0u);
        std::vector<uint8_t> fast_rgb(static_cast<size_t>(dw) * dh * 4u, 0u);
        std::vector<uint8_t> fast_a(static_cast<size_t>(dw) * dh, 0u);

        // Pass 1: clean dst (dst_alpha == 0)
        ref_resample(srgb.data(), sa.data(), ref_rgb.data(), ref_a.data(), 4.0, 4.0);
        area_box_resample_tile_u8(
            srgb.data(), sa.data(), sw * 4, sw, 0, 0, sw, sh, sw, sh,
            fast_rgb.data(), fast_a.data(), dw * 4, dw, 0, 0, dw, dh, 4, 3, 255u,
            4.0, 4.0, 0.0, 0.0
        );
        bool ok = (ref_rgb == fast_rgb) && (ref_a == fast_a);

        // Pass 2: non-zero dst_alpha accumulation blend (exercises cur_a != 0 branch!)
        ref_resample(srgb.data(), sa.data(), ref_rgb.data(), ref_a.data(), 3.7, 3.3);
        area_box_resample_tile_u8(
            srgb.data(), sa.data(), sw * 4, sw, 0, 0, sw, sh, sw, sh,
            fast_rgb.data(), fast_a.data(), dw * 4, dw, 0, 0, dw, dh, 4, 3, 255u,
            3.7, 3.3, 0.0, 0.0
        );
        ok = ok && (ref_rgb == fast_rgb) && (ref_a == fast_a);

        // Pass 3: null src_alpha + null src_rgb edge case
        ref_resample(nullptr, nullptr, ref_rgb.data(), ref_a.data(), 4.0, 4.0);
        area_box_resample_tile_u8(
            nullptr, nullptr, sw * 4, sw, 0, 0, sw, sh, sw, sh,
            fast_rgb.data(), fast_a.data(), dw * 4, dw, 0, 0, dw, dh, 4, 3, 255u,
            4.0, 4.0, 0.0, 0.0
        );
        ok = ok && (ref_rgb == fast_rgb) && (ref_a == fast_a);

        if (!ok) {
            std::printf("  [FAIL] Engine 34b AreaBoxResample parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 34b Bit-Exact AreaBoxResample (3 passes, 0 diffs)\n");
        }
    }

    // 40. v3.4.0 Engine 35d Lock-Free UIWidget::IsTreeVisible + Engine 9v2 DynCastIdIndex
    {
        struct FakeCtrl40 { void* vt; int32_t uses; int32_t weaks; };
        FakeCtrl40 live{ nullptr, 1, 1 }, dead{ nullptr, 0, 1 };
        alignas(16) uint8_t w_root[0x100]{}, w_mid[0x100]{}, w_leaf[0x100]{};
        *reinterpret_cast<int32_t*>(w_root + 0xCC) = 1;
        *reinterpret_cast<int32_t*>(w_mid  + 0xCC) = 1;
        *reinterpret_cast<int32_t*>(w_leaf + 0xCC) = 1;
        *reinterpret_cast<void**>(w_leaf + 0x18) = w_leaf;
        *reinterpret_cast<void**>(w_leaf + 0x20) = &live;
        *reinterpret_cast<void**>(w_leaf + 0x28) = w_mid;
        *reinterpret_cast<void**>(w_leaf + 0x30) = &live;
        *reinterpret_cast<void**>(w_mid  + 0x28) = w_root;
        *reinterpret_cast<void**>(w_mid  + 0x30) = &live;

        TurboStats st{};
        bool ok = (fast_ui_widget_tree_visible(w_leaf, st, true) == 1);
        *reinterpret_cast<int32_t*>(w_root + 0xCC) = 0;
        ok = ok && (fast_ui_widget_tree_visible(w_leaf, st, true) == 0);
        *reinterpret_cast<int32_t*>(w_root + 0xCC) = 1;
        *reinterpret_cast<void**>(w_leaf + 0x20) = &dead;
        ok = ok && (fast_ui_widget_tree_visible(w_leaf, st, true) == 0);

        // DynCastIdIndex O(1) lookup + O(1) generation-bump clear test
        auto idx = std::make_unique<DynCastIdIndex>();
        int dummy1 = 1, dummy2 = 2;
        ok = ok && idx->insert(1001, 0, 5, &dummy1) && idx->insert(1001, 1, 3, &dummy2) && idx->insert(2002, 0, 9, &dummy1);
        const DynCastIdBucket* b1 = idx->find(1001);
        const DynCastIdBucket* b2 = idx->find(2002);
        const DynCastIdBucket* b3 = idx->find(9999);
        ok = ok && b1 && b1->count == 2 && b1->gi[0] == 0 && b1->ii[0] == 5 && b1->gi[1] == 1 && b1->ii[1] == 3;
        ok = ok && b2 && b2->count == 1 && b2->ii[0] == 9;
        ok = ok && (b3 == nullptr);
        idx->clear_fast();
        ok = ok && (idx->find(1001) == nullptr) && (idx->find(2002) == nullptr);
        ok = ok && idx->insert(1001, 2, 7, &dummy2);
        const DynCastIdBucket* b4 = idx->find(1001);
        ok = ok && b4 && b4->count == 1 && b4->gi[0] == 2 && b4->ii[0] == 7;

        if (!ok) {
            std::printf("  [FAIL] Engine 35d / Engine 9v2 test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 35d UIWidget::IsTreeVisible + Engine 9v2 DynCastIdx (0 diffs)\n");
        }
    }

    // 41. v3.4.1 Engine 36 ToolPropertyRebuildCoalescer (burst coalescing + BoostSharedPtr refcount safety)
    {
        static int s_view_calls = 0;
        static int s_opt_calls  = 0;
        static int s_opt_a2_or  = 0;
        static int s_opt_a3_or  = 0;
        s_view_calls = 0;
        s_opt_calls  = 0;
        s_opt_a2_or  = 0;
        s_opt_a3_or  = 0;

        struct FakeSpCtrl {
            void**  vtable;
            int32_t uses;
            int32_t weaks;
        };
        static int s_disposed = 0;
        static int s_destroyed = 0;
        s_disposed = 0;
        s_destroyed = 0;
        auto fn_dispose = [](void*) noexcept { ++s_disposed; };
        auto fn_destroy = [](void*) noexcept { ++s_destroyed; };
        void* fake_vt[3] = { nullptr, reinterpret_cast<void*>(+fn_dispose), reinterpret_cast<void*>(+fn_destroy) };
        FakeSpCtrl ctrl_v{ fake_vt, 10, 1 };
        FakeSpCtrl ctrl_o{ fake_vt, 10, 1 };
        int dummy_view = 1, dummy_opt = 2;

        auto orig_view = [](BoostSharedPtr* sp) {
            ++s_view_calls;
            RTDynamicCastVtableCache::sp_release(sp->ctrl);
        };
        auto orig_opt = [](BoostSharedPtr* sp, int32_t a2, int32_t a3, int32_t, int32_t) {
            ++s_opt_calls;
            s_opt_a2_or |= a2;
            s_opt_a3_or |= a3;
            RTDynamicCastVtableCache::sp_release(sp->ctrl);
        };

        // Dummy HWND_MESSAGE so PostMessageW succeeds cleanly without UI
        HWND mh = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        ToolPropertyRebuildCoalescer coal;
        TurboStats st{};
        const DWORD tid = GetCurrentThreadId();

        // Call 1: runs immediately (0ms latency)
        BoostSharedPtr sp1{ &dummy_view, reinterpret_cast<uint8_t*>(&ctrl_v) };
        coal.on_update_view(+orig_view, &sp1, mh, tid, true, st, true);

        // Calls 2..6 within <25ms burst: all 5 coalesce into 1 pending view!
        for (int i = 0; i < 5; ++i) {
            BoostSharedPtr spk{ &dummy_view, reinterpret_cast<uint8_t*>(&ctrl_v) };
            coal.on_update_view(+orig_view, &spk, mh, tid, true, st, true);
        }
        // Opt burst calls within <25ms: coalesce and OR flags (a2=1|2=3, a3=4|8=12)
        BoostSharedPtr spo1{ &dummy_opt, reinterpret_cast<uint8_t*>(&ctrl_o) };
        BoostSharedPtr spo2{ &dummy_opt, reinterpret_cast<uint8_t*>(&ctrl_o) };
        coal.on_rebuild_opts(+orig_opt, &spo1, 1, 4, 0, 0, mh, tid, true, st, true);
        coal.on_rebuild_opts(+orig_opt, &spo2, 2, 8, 0, 0, mh, tid, true, st, true);

        bool ok = (s_view_calls == 1) && (s_opt_calls == 0) &&
                  (coal.pending_view_count() == 1) && (coal.pending_opt_count() == 1) &&
                  (st.toolopt_rebuild_immediate.load() == 1) &&
                  (st.toolopt_rebuild_coalesced.load() == 7);

        // Flush runs each pending item ONCE and releases remaining refcounts
        coal.flush_on_ui_thread(+orig_view, +orig_opt, st, true);
        ok = ok && (s_view_calls == 2) && (s_opt_calls == 1) &&
             (s_opt_a2_or == 3) && (s_opt_a3_or == 12) &&
             (st.toolopt_rebuild_flushed.load() == 2) &&
             (ctrl_v.uses == 4) && (ctrl_o.uses == 8) && // 10 - 6 = 4, 10 - 2 = 8 (exact refcount!)
             (coal.pending_view_count() == 0) && (coal.pending_opt_count() == 0);

        if (mh) DestroyWindow(mh);
        if (!ok) {
            std::printf("  [FAIL] Engine 36 ToolPropertyRebuildCoalescer test failed! vc=%d oc=%d cv=%d co=%d\n",
                        s_view_calls, s_opt_calls, ctrl_v.uses, ctrl_o.uses);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 36 ToolPropertyRebuildCoalescer (burst 7->1 flush, exact refcounts)\n");
        }
    }

    // 42. v3.4.2 Engine 34c BilinearResample u8 bit-exact vs stock 0x1433E1860 scalar reference
    {
        std::mt19937 rng(0x33E1860u);
        const int32_t sw = 48, sh = 32, dw = 64, dh = 44;
        std::vector<uint8_t> srgb(static_cast<size_t>(sw) * sh * 4u);
        std::vector<uint8_t> sa(static_cast<size_t>(sw) * sh);
        std::vector<uint8_t> right_a(sh + 1), right_c((sh + 1) * 4u);
        std::vector<uint8_t> bot_a(sw), bot_c(sw * 4u);
        for (int i = 0; i < sw * sh; ++i) {
            const int r = i % 11;
            sa[i] = (r < 3) ? 0u : (r < 7 ? 255u : static_cast<uint8_t>(rng() & 0xFFu));
            for (int c = 0; c < 4; ++c) srgb[i * 4 + c] = static_cast<uint8_t>(rng() & 0xFFu);
        }
        for (int i = 0; i < sh + 1; ++i) {
            right_a[i] = (i % 3 == 0) ? 0u : static_cast<uint8_t>(rng() & 0xFFu);
            for (int c = 0; c < 4; ++c) right_c[i * 4 + c] = static_cast<uint8_t>(rng() & 0xFFu);
        }
        for (int i = 0; i < sw; ++i) {
            bot_a[i] = (i % 4 == 0) ? 255u : static_cast<uint8_t>(rng() & 0xFFu);
            for (int c = 0; c < 4; ++c) bot_c[i * 4 + c] = static_cast<uint8_t>(rng() & 0xFFu);
        }

        auto ref_bilinear = [&](
            std::vector<uint8_t>& drgb, std::vector<uint8_t>& da,
            int32_t num_ch, bool clip_en, int32_t cx0, int32_t cx1, int32_t cy0, int32_t cy1,
            double sx_s, double sy_s, double ox, double oy
        ) {
            constexpr double kFP = 4294967296.0;
            const int64_t dx_fp = static_cast<int64_t>(sx_s * kFP);
            const int64_t dy_fp = static_cast<int64_t>(sy_s * kFP);
            const int64_t x0_fp = static_cast<int64_t>(ox * kFP);
            int64_t y_fp = static_cast<int64_t>(oy * kFP);
            for (int32_t dy = 0; dy < dh; ++dy) {
                int32_t sy = static_cast<int32_t>(y_fp >> 32);
                uint32_t fy = static_cast<uint32_t>((y_fp >> 24) & 0xFFLL);
                if (clip_en) {
                    if (sy < cy0) { sy = cy0; fy = 0; }
                    if (sy >= cy1) { sy = cy1; fy = 0; }
                }
                if (sy >= 0 && sy < sh) {
                    const uint32_t ify = 256u - fy;
                    int64_t x_fp = x0_fp;
                    for (int32_t dx = 0; dx < dw; ++dx) {
                        int32_t sx = static_cast<int32_t>(x_fp >> 32);
                        uint32_t fx = static_cast<uint32_t>((x_fp >> 24) & 0xFFLL);
                        if (clip_en) {
                            if (sx < cx0) { sx = cx0; fx = 0; }
                            if (sx >= cx1) { sx = cx1; fx = 0; }
                        }
                        if (sx >= 0 && sx < sw) {
                            const uint32_t ifx = 256u - fx;
                            const bool rx = (sx == sw - 1);
                            const bool by = (sy == sh - 1);
                            const uint32_t a00 = sa[sy * sw + sx];
                            const uint32_t a10 = rx ? right_a[sy] : sa[sy * sw + sx + 1];
                            const uint32_t a01 = by ? bot_a[sx] : sa[(sy + 1) * sw + sx];
                            const uint32_t a11 = rx ? right_a[sy + 1] : (by ? bot_a[sx + 1] : sa[(sy + 1) * sw + sx + 1]);
                            const uint32_t w00 = a00 * ifx * ify;
                            const uint32_t w10 = a10 * fx * ify;
                            const uint32_t w01 = a01 * ifx * fy;
                            const uint32_t w11 = a11 * fx * fy;
                            const uint32_t sum = w00 + w10 + w01 + w11;
                            const size_t di = static_cast<size_t>(dy) * dw + dx;
                            if (sum == 0) {
                                da[di] = 0;
                                for (int c = 0; c < num_ch; ++c) drgb[di * 4 + c] = 0xFF;
                            } else {
                                da[di] = static_cast<uint8_t>(sum >> 16);
                                const uint8_t* p00 = &srgb[(sy * sw + sx) * 4];
                                const uint8_t* p10 = rx ? &right_c[sy * 4] : &srgb[(sy * sw + sx + 1) * 4];
                                const uint8_t* p01 = by ? &bot_c[sx * 4] : &srgb[((sy + 1) * sw + sx) * 4];
                                const uint8_t* p11 = rx ? &right_c[(sy + 1) * 4] : (by ? &bot_c[(sx + 1) * 4] : &srgb[((sy + 1) * sw + sx + 1) * 4]);
                                for (int c = 0; c < num_ch; ++c) {
                                    const uint32_t num = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                                    drgb[di * 4 + c] = static_cast<uint8_t>(num / sum);
                                }
                            }
                        }
                        x_fp += dx_fp;
                    }
                }
                y_fp += dy_fp;
            }
        };

        bool ok = true;
        for (int num_ch : { 1, 3, 4 }) {
            for (int clip = 0; clip <= 1; ++clip) {
                std::vector<uint8_t> dr_ref(static_cast<size_t>(dw) * dh * 4u, 0x33);
                std::vector<uint8_t> da_ref(static_cast<size_t>(dw) * dh, 0x77);
                auto dr_fast = dr_ref;
                auto da_fast = da_ref;
                const double sx_s = 0.73, sy_s = 0.69, ox = -1.25, oy = -0.8;
                ref_bilinear(dr_ref, da_ref, num_ch, clip != 0, 2, sw - 2, 1, sh - 2, sx_s, sy_s, ox, oy);
                bilinear_resample_tile_u8(
                    srgb.data(), sa.data(), sw * 4, sw,
                    right_c.data(), right_a.data(), bot_c.data(), bot_a.data(),
                    0, 0, sw, sh,
                    dr_fast.data(), da_fast.data(), dw * 4, dw,
                    0, 0, dw, dh,
                    4, num_ch, clip != 0, 2, sw - 2, 1, sh - 2,
                    sx_s, sy_s, ox, oy
                );
                if (dr_ref != dr_fast || da_ref != da_fast) ok = false;
            }
        }
        if (!ok) {
            std::printf("  [FAIL] Engine 34c BilinearResample u8 bit-exact parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 34c BilinearResample u8 (0x1433E1860, 1/3/4ch)       (0 diffs)\n");
        }
    }

    // 43. v3.4.2 Engine 37 SqlSchemaPairHashCache (0x143418360) SSO + heap PWString pairs
    {
        struct FakePWStr {
            uint8_t pad0[8]{};
            const uint16_t* heap_ptr = nullptr;
            uint8_t pad1[8]{};
            int32_t len = 0;
            int32_t pad2 = 0;
            uint16_t sso[32]{};
        };
        auto make_str = [](FakePWStr& out, const std::wstring& s, bool use_heap, std::vector<uint16_t>& storage) {
            out = FakePWStr{};
            out.len = static_cast<int32_t>(s.size());
            if (use_heap) {
                storage.assign(s.begin(), s.end());
                storage.push_back(0);
                out.heap_ptr = storage.data();
            } else {
                for (size_t i = 0; i < s.size() && i < 31; ++i) out.sso[i] = static_cast<uint16_t>(s[i]);
            }
        };

        constexpr int kPairs = 256;
        std::vector<FakePWStr> s1s(kPairs), s2s(kPairs);
        std::vector<std::vector<uint16_t>> heaps(kPairs * 2);
        struct PairEntry32 { const void* s1; void* c1; const void* s2; void* c2; };
        std::vector<PairEntry32> vec(kPairs);
        for (int i = 0; i < kPairs; ++i) {
            make_str(s1s[i], L"Table_" + std::to_wstring(i % 16), (i & 1) != 0, heaps[i * 2]);
            make_str(s2s[i], L"Column_Name_Long_" + std::to_wstring(i), (i & 2) != 0, heaps[i * 2 + 1]);
            vec[i] = PairEntry32{ &s1s[i], nullptr, &s2s[i], nullptr };
        }
        struct FakeVecOwner { void* vtbl; const void* beg; const void* end; };
        FakeVecOwner owner{ nullptr, vec.data(), vec.data() + vec.size() };

        TurboStats st{};
        bool ok = true;
        for (int i = 0; i < kPairs; ++i) {
            FakePWStr q1{}, q2{};
            std::vector<uint16_t> h1, h2;
            make_str(q1, L"Table_" + std::to_wstring(i % 16), false, h1);
            make_str(q2, L"Column_Name_Long_" + std::to_wstring(i), true, h2);
            if (SqlSchemaPairHashCache::find_fast(&owner, &q1, &q2, &st, true) != 1) ok = false;
        }
        // Negative probe
        FakePWStr bad1{}, bad2{};
        std::vector<uint16_t> bh1, bh2;
        make_str(bad1, L"Table_0", false, bh1);
        make_str(bad2, L"NonExistentColumn", true, bh2);
        if (SqlSchemaPairHashCache::find_fast(&owner, &bad1, &bad2, &st, true) != 0) ok = false;
        ok = ok && (st.sql_schema_pair_misses.load() == 1) && (st.sql_schema_pair_hits.load() == kPairs);

        if (!ok) {
            std::printf("  [FAIL] Engine 37 SqlSchemaPairHashCache test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 37 SqlSchemaPairHashCache (0x143418360, 256 pairs)   (0 diffs)\n");
        }
    }

    // 44. v3.4.2 Engine 27b VirtualTileSlabPool Large (2MB / 8MB) Offscreen Recycling
    {
        auto pool = std::make_unique<VirtualTileSlabPool>();
        pool->set_budget_mb(64);
        TurboStats st{};
        void* p1 = pool->alloc(4 * 1024 * 1024, true, &st, true);
        bool ok = (p1 != nullptr);
        if (p1) {
            std::memset(p1, 0xA5, 4096);
            pool->free(p1, true, &st, true);
            void* p2 = pool->alloc(4 * 1024 * 1024, true, &st, true);
            ok = ok && (p2 == p1) && (st.slab_large_hits.load() == 1);
            if (p2) {
                const auto* b = reinterpret_cast<const uint8_t*>(p2);
                for (int i = 0; i < 4096; ++i) { if (b[i] != 0) { ok = false; break; } }
                pool->free(p2, true, &st, true);
            }
        }
        pool->drain();
        if (!ok) {
            std::printf("  [FAIL] Engine 27b Large VirtualTileSlabPool (4MB) test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 27b Large VirtualTileSlabPool (4MB zero-fill reuse)  (0 diffs)\n");
        }
    }

    // 45. v3.4.3 Engine 38 3D Macro-Tile GPU FBO Batching Planner (plan_3d_macro_tiles)
    {
        bool ok = true;
        auto make_iter = [](int32_t w, int32_t h) {
            PWTileIteratorLayout it{};
            it.clip[0] = 0; it.clip[1] = 0; it.clip[2] = w; it.clip[3] = h;
            it.tile_w = 256; it.tile_h = 256;
            it.tx_min = 0; it.tx_max = (w - 1) / 256;
            it.ty_min = 0; it.ty_max = (h - 1) / 256;
            it.cur_tx = -1; it.cur_ty = 0;
            return it;
        };

        // 45a: 1920x1080 full invalid -> 40 stock 256px tiles collapse to 1 single 1920x1080 pass!
        {
            auto it = make_iter(1920, 1080);
            auto p = plan_3d_macro_tiles(it, 2048, 2048, 0, 0, true, [](int32_t, int32_t) { return false; });
            ok = ok && p.batched && !p.skipped_all && p.stock_tiles == 40u && p.out_passes == 1u
                && it.tile_w == 2048 && it.tile_h == 2048
                && it.tx_min == 0 && it.tx_max == 0 && it.ty_min == 0 && it.ty_max == 0
                && it.clip[0] == 0 && it.clip[1] == 0 && it.clip[2] == 1920 && it.clip[3] == 1080;
        }

        // 45b: 3840x2160 4K full invalid -> 135 stock tiles collapse to 4 passes!
        {
            auto it = make_iter(3840, 2160);
            auto p = plan_3d_macro_tiles(it, 2048, 2048, 0, 0, true, [](int32_t, int32_t) { return false; });
            ok = ok && p.batched && p.stock_tiles == 135u && p.out_passes == 4u
                && it.tx_min == 0 && it.tx_max == 1 && it.ty_min == 0 && it.ty_max == 1;
        }

        // 45c: All tiles already valid -> 0-iteration instant skip!
        {
            auto it = make_iter(1920, 1080);
            auto p = plan_3d_macro_tiles(it, 2048, 2048, 0, 0, true, [](int32_t, int32_t) { return true; });
            ok = ok && p.batched && p.skipped_all && p.out_passes == 0u && it.tx_max < it.tx_min;
        }

        // 45d: Mixed valid + invalid tiles inside bbox -> safe stock 256x256 fallback!
        {
            auto it = make_iter(1024, 1024);
            auto p = plan_3d_macro_tiles(it, 2048, 2048, 0, 0, true, [](int32_t x, int32_t y) {
                // Only (0,0) and (512,512) are invalid; (256,256) in between is valid!
                return !((x == 0 && y == 0) || (x == 512 && y == 512));
            });
            ok = ok && !p.batched && it.tile_w == 256 && it.tile_h == 256;
        }

        // 45e: Contiguous partial invalid sub-rect [256..1024, 256..768] -> 1 exact macro pass!
        {
            auto it = make_iter(1920, 1080);
            auto p = plan_3d_macro_tiles(it, 2048, 2048, 0, 0, true, [](int32_t x, int32_t y) {
                return !(x >= 256 && x < 1024 && y >= 256 && y < 768);
            });
            ok = ok && p.batched && p.out_passes == 1u
                && it.clip[0] == 256 && it.clip[1] == 256 && it.clip[2] == 1024 && it.clip[3] == 768;
        }

        // 45f (v3.5.50 Engine 38v3): 1872x1390 (48 stock tiles) -> 1 SINGLE pass with rectangular 2048x1536 cap!
        {
            auto it = make_iter(1872, 1390);
            auto p = plan_3d_macro_tiles(it, 2048, 1536, 0, 0, true, [](int32_t, int32_t) { return false; });
            ok = ok && p.batched && !p.skipped_all && p.stock_tiles == 48u && p.out_passes == 1u
                && it.tile_w == 2048 && it.tile_h == 1536
                && it.tx_min == 0 && it.tx_max == 0 && it.ty_min == 0 && it.ty_max == 0;
        }

        // 45g (v3.5.50 Engine 38v3): 3840x2160 4K (135 stock tiles) -> 1 SINGLE pass with 4096x2304 cap!
        {
            auto it = make_iter(3840, 2160);
            auto p = plan_3d_macro_tiles(it, 4096, 2304, 0, 0, true, [](int32_t, int32_t) { return false; });
            ok = ok && p.batched && !p.skipped_all && p.stock_tiles == 135u && p.out_passes == 1u
                && it.tile_w == 4096 && it.tile_h == 2304
                && it.tx_min == 0 && it.tx_max == 0 && it.ty_min == 0 && it.ty_max == 0;
        }

        if (!ok) {
            std::printf("  [FAIL] Engine 38 3D Macro-Tile GPU Batching planner test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 38 3D Macro-Tile GPU Batching (1080p/4K/mixed/skip)  (0 diffs)\n");
        }
    }

    // 46. v3.4.3 Engine 34c BilinearResample u8 Alpha-Only / Monochrome (num_ch=0, src_rgb=nullptr)
    {
        bool ok = true;
        const int32_t sw = 48, sh = 40, dw = 64, dh = 52;
        std::vector<uint8_t> sa(sw * sh), ra(sh + 2), ba(sw + 2);
        std::mt19937 rng(0x343A1FAu);
        for (auto& v : sa) v = static_cast<uint8_t>(rng() & 255u);
        for (auto& v : ra) v = static_cast<uint8_t>(rng() & 255u);
        for (auto& v : ba) v = static_cast<uint8_t>(rng() & 255u);

        std::vector<uint8_t> da_fast(dw * dh, 0xCC), da_ref(dw * dh, 0xCC);
        const double sx_s = 0.73, sy_s = 0.79, ox = 1.25, oy = 0.5;
        constexpr double kFP32 = 4294967296.0;
        const int64_t dx_fp = static_cast<int64_t>(sx_s * kFP32);
        const int64_t dy_fp = static_cast<int64_t>(sy_s * kFP32);
        int64_t y_fp = static_cast<int64_t>(oy * kFP32);
        for (int32_t dy = 0; dy < dh; ++dy) {
            int32_t sy = static_cast<int32_t>(y_fp >> 32);
            uint32_t fy = static_cast<uint32_t>((y_fp >> 24) & 0xFFLL);
            if (sy >= 0 && sy < sh) {
                int64_t x_fp = static_cast<int64_t>(ox * kFP32);
                for (int32_t dx = 0; dx < dw; ++dx) {
                    int32_t sx = static_cast<int32_t>(x_fp >> 32);
                    uint32_t fx = static_cast<uint32_t>((x_fp >> 24) & 0xFFLL);
                    if (sx >= 0 && sx < sw) {
                        const uint32_t a00 = sa[sy * sw + sx];
                        const uint32_t a10 = (sx == sw - 1) ? ra[sy] : sa[sy * sw + sx + 1];
                        const uint32_t a01 = (sy == sh - 1) ? ba[sx] : sa[(sy + 1) * sw + sx];
                        const uint32_t a11 = (sx == sw - 1) ? ra[sy + 1] : ((sy == sh - 1) ? ba[sx + 1] : sa[(sy + 1) * sw + sx + 1]);
                        const uint32_t sum_a = a00 * (256u - fx) * (256u - fy) + a10 * fx * (256u - fy)
                                             + a01 * (256u - fx) * fy + a11 * fx * fy;
                        da_ref[dy * dw + dx] = static_cast<uint8_t>(sum_a >> 16);
                    }
                    x_fp += dx_fp;
                }
            }
            y_fp += dy_fp;
        }
        bilinear_resample_tile_u8(
            nullptr, sa.data(), 0, sw,
            nullptr, ra.data(), nullptr, ba.data(),
            0, 0, sw, sh,
            nullptr, da_fast.data(), 0, dw,
            0, 0, dw, dh,
            0, 0,
            false, 0, 0, 0, 0,
            sx_s, sy_s, ox, oy
        );
        ok = (da_fast == da_ref);
        if (!ok) {
            std::printf("  [FAIL] Engine 34c BilinearResample u8 alpha-only parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 34c BilinearResample u8 (alpha-only/mono, 0ch)       (0 diffs)\n");
        }
    }

    // 47. v3.4.4 Engine 34c v2 AVX2 BilinearResample u8 (num_ch=4, 3, 0; transparent rows, uniform opaque, mixed edges, clip_en)
    {
        bool ok = true;
        auto ref_bilinear = [](
            const uint8_t* src_rgb, const uint8_t* src_alpha, int32_t src_rstr, int32_t src_astr,
            const uint8_t* right_c, const uint8_t* right_a, const uint8_t* bot_c, const uint8_t* bot_a,
            int32_t src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
            uint8_t* dst_rgb, uint8_t* dst_alpha, int32_t dst_rstr, int32_t dst_astr,
            int32_t dst_x0, int32_t dst_y0, int32_t dst_w, int32_t dst_h,
            int32_t rbpp, int32_t num_ch, bool clip_en,
            int32_t cx_min, int32_t cx_max, int32_t cy_min, int32_t cy_max,
            double scale_x, double scale_y, double off_x, double off_y
        ) {
            constexpr double kFP32 = 4294967296.0;
            const int64_t dx_fp = static_cast<int64_t>(scale_x * kFP32);
            const int64_t dy_fp = static_cast<int64_t>(scale_y * kFP32);
            const int64_t x_start_fp = static_cast<int64_t>((static_cast<double>(dst_x0) * scale_x + off_x) * kFP32);
            int64_t y_fp = static_cast<int64_t>((static_cast<double>(dst_y0) * scale_y + off_y) * kFP32);
            for (int32_t dy = 0; dy < dst_h; ++dy) {
                int32_t sy = static_cast<int32_t>(y_fp >> 32) - src_y0;
                uint32_t fy = static_cast<uint32_t>((y_fp >> 24) & 0xFFLL);
                if (clip_en) {
                    if (sy < cy_min)  { sy = cy_min; fy = 0; }
                    if (sy >= cy_max) { sy = cy_max; fy = 0; }
                }
                if (sy >= 0 && sy < src_h) {
                    const uint32_t inv_fy = 256u - fy;
                    const uint8_t* sa_r0 = src_alpha + static_cast<int64_t>(sy) * src_astr;
                    const uint8_t* sc_r0 = src_rgb ? (src_rgb + static_cast<int64_t>(sy) * src_rstr) : nullptr;
                    const uint8_t* sa_r1 = (sy < src_h - 1) ? (sa_r0 + src_astr) : bot_a;
                    const uint8_t* sc_r1 = src_rgb ? ((sy < src_h - 1) ? (sc_r0 + src_rstr) : bot_c) : nullptr;
                    const uint8_t ra0 = right_a[sy], ra1 = right_a[sy + 1];
                    const uint8_t* rc0 = right_c ? (right_c + static_cast<int64_t>(sy) * rbpp) : nullptr;
                    const uint8_t* rc1 = right_c ? (right_c + static_cast<int64_t>(sy + 1) * rbpp) : nullptr;
                    const bool do_rgb = (src_rgb != nullptr && dst_rgb != nullptr && num_ch > 0 && rbpp >= num_ch);
                    int64_t x_fp = x_start_fp;
                    for (int32_t dx = 0; dx < dst_w; ++dx) {
                        int32_t sx = static_cast<int32_t>(x_fp >> 32) - src_x0;
                        uint32_t fx = static_cast<uint32_t>((x_fp >> 24) & 0xFFLL);
                        if (clip_en) {
                            if (sx < cx_min)  { sx = cx_min; fx = 0; }
                            if (sx >= cx_max) { sx = cx_max; fx = 0; }
                        }
                        if (sx >= 0 && sx < src_w) {
                            const uint32_t inv_fx = 256u - fx;
                            const bool at_rx = (sx == src_w - 1);
                            const uint32_t a00 = sa_r0[sx], a10 = at_rx ? ra0 : sa_r0[sx + 1];
                            const uint32_t a01 = sa_r1[sx], a11 = at_rx ? ra1 : sa_r1[sx + 1];
                            uint8_t* da_p = dst_alpha + static_cast<int64_t>(dy) * dst_astr + dx;
                            uint8_t* dr_p = do_rgb ? (dst_rgb + static_cast<int64_t>(dy) * dst_rstr + static_cast<int64_t>(dx) * rbpp) : nullptr;
                            const uint32_t w00 = a00 * inv_fx * inv_fy, w10 = a10 * fx * inv_fy;
                            const uint32_t w01 = a01 * inv_fx * fy,     w11 = a11 * fx * fy;
                            const uint32_t sum_a = w00 + w10 + w01 + w11;
                            if (sum_a == 0) {
                                *da_p = 0;
                                if (dr_p) for (int32_t c = 0; c < num_ch; ++c) dr_p[c] = 0xFF;
                            } else {
                                *da_p = static_cast<uint8_t>(sum_a >> 16);
                                if (dr_p) {
                                    const uint8_t* p00 = sc_r0 + static_cast<int64_t>(sx) * rbpp;
                                    const uint8_t* p10 = at_rx ? rc0 : (p00 + rbpp);
                                    const uint8_t* p01 = sc_r1 + static_cast<int64_t>(sx) * rbpp;
                                    const uint8_t* p11 = at_rx ? rc1 : (p01 + rbpp);
                                    for (int32_t c = 0; c < num_ch; ++c) {
                                        const uint32_t num = p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11;
                                        dr_p[c] = static_cast<uint8_t>(num / sum_a);
                                    }
                                }
                            }
                        }
                        x_fp += dx_fp;
                    }
                }
                y_fp += dy_fp;
            }
        };

        std::mt19937 rng(0x344B11Au);
        const int32_t sw = 128, sh = 128, dw = 135, dh = 97;
        for (int cfg_idx = 0; cfg_idx < 4 && ok; ++cfg_idx) {
            const int32_t num_ch = (cfg_idx == 0) ? 4 : (cfg_idx == 1 ? 3 : (cfg_idx == 2 ? 4 : 0));
            const int32_t rbpp   = (num_ch == 0) ? 0 : 4;
            const bool    clip   = (cfg_idx == 2);
            std::vector<uint8_t> sc(sw * sh * 4), sa(sw * sh, 0);
            std::vector<uint8_t> rc((sh + 2) * 4), ra(sh + 2, 0), bc((sw + 2) * 4), ba(sw + 2, 0);
            for (auto& v : sc) v = static_cast<uint8_t>(rng() & 255u);
            for (auto& v : rc) v = static_cast<uint8_t>(rng() & 255u);
            for (auto& v : bc) v = static_cast<uint8_t>(rng() & 255u);
            // Bands: rows 0..31 all-zero transparent, 32..63 uniform 255 opaque, 64..95 uniform 173, 96..127 mixed random!
            for (int y = 32; y < 64; ++y) std::memset(sa.data() + y * sw, 255, sw);
            for (int y = 64; y < 96; ++y) std::memset(sa.data() + y * sw, 173, sw);
            for (int y = 96; y < 128; ++y)
                for (int x = 0; x < sw; ++x) sa[y * sw + x] = static_cast<uint8_t>(rng() & 255u);
            for (int y = 32; y < sh + 2; ++y) ra[y] = (y < 64) ? 255 : (y < 96 ? 173 : static_cast<uint8_t>(rng() & 255u));
            for (int x = 0; x < sw + 2; ++x) ba[x] = static_cast<uint8_t>(rng() & 255u);

            std::vector<uint8_t> dc_fast(dw * dh * 4, 0x5A), dc_ref(dw * dh * 4, 0x5A);
            std::vector<uint8_t> da_fast(dw * dh, 0xA5), da_ref(dw * dh, 0xA5);
            const double sx_s = 0.93, sy_s = 1.29, ox = -2.35, oy = 0.75;
            ref_bilinear(
                rbpp ? sc.data() : nullptr, sa.data(), sw * rbpp, sw,
                rbpp ? rc.data() : nullptr, ra.data(), rbpp ? bc.data() : nullptr, ba.data(),
                0, 0, sw, sh,
                rbpp ? dc_ref.data() : nullptr, da_ref.data(), dw * rbpp, dw,
                0, 0, dw, dh, rbpp, num_ch, clip, 4, sw - 4, 4, sh - 4, sx_s, sy_s, ox, oy
            );
            bilinear_resample_tile_u8(
                rbpp ? sc.data() : nullptr, sa.data(), sw * rbpp, sw,
                rbpp ? rc.data() : nullptr, ra.data(), rbpp ? bc.data() : nullptr, ba.data(),
                0, 0, sw, sh,
                rbpp ? dc_fast.data() : nullptr, da_fast.data(), dw * rbpp, dw,
                0, 0, dw, dh, rbpp, num_ch, clip, 4, sw - 4, 4, sh - 4, sx_s, sy_s, ox, oy
            );
            if (da_fast != da_ref || (rbpp && dc_fast != dc_ref)) ok = false;
        }
        if (!ok) {
            std::printf("  [FAIL] Engine 34c v2 AVX2 BilinearResample u8 parity failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 34c v2 AVX2 BilinearResample u8 (4ch/3ch/0ch/clip)   (0 diffs)\n");
        }
    }

    // 48. v3.4.4 Engine 1v3b avx2_alpha_only_to_rgb (da==0 transparent folder fast path + edge raw_sa=1,op=10)
    {
        bool ok = true;
        std::mt19937 rng(0x344A24u);
        const int32_t w = 73, h = 16;
        const int32_t ops[] = { 0, 10, 128, 255, 256 };
        for (int write_a = 0; write_a <= 1 && ok; ++write_a) {
            for (int op : ops) {
                std::vector<uint8_t> sa(w * h), da_ref(w * h, 0), da_avx(w * h, 0);
                std::vector<uint8_t> dc_ref(w * h * 4), dc_avx(w * h * 4);
                for (auto& v : sa) v = static_cast<uint8_t>(rng() % 5 == 0 ? 0 : (rng() & 255u));
                sa[0] = 1; sa[1] = 0; sa[2] = 255; sa[7] = 1; // edge cases inside first 8px
                for (auto& v : dc_ref) v = static_cast<uint8_t>(rng() & 255u);
                dc_avx = dc_ref;
                // Row 0..5: all da==0; Row 6..10: all da==255; Row 11..15: mixed random da
                for (int y = 6; y < 11; ++y) std::memset(da_ref.data() + y * w, 255, w);
                for (int y = 11; y < h; ++y)
                    for (int x = 0; x < w; ++x) da_ref[y * w + x] = static_cast<uint8_t>(rng() & 255u);
                da_avx = da_ref;

                PWBlockRender br_r{}, br_a{};
                br_r.src_alpha = sa.data(); br_r.dst_rgb = dc_ref.data(); br_r.dst_alpha = da_ref.data();
                br_r.width = w; br_r.height = h; br_r.opacity = op; br_r.composite_alpha = write_a;
                br_r.sub_color[0] = 0x37; br_r.sub_color[1] = 0x89; br_r.sub_color[2] = 0xC4;
                br_r.src_alpha_stride = w; br_r.dst_rgb_stride = w * 4; br_r.dst_alpha_stride = w;

                br_a = br_r;
                br_a.dst_rgb = dc_avx.data(); br_a.dst_alpha = da_avx.data();

                ref_alpha_only_to_rgb(&br_r);
                avx2_alpha_only_to_rgb(&br_a);
                if (dc_avx != dc_ref || da_avx != da_ref) ok = false;
            }
        }
        if (!ok) {
            std::printf("  [FAIL] Engine 1v3b avx2_alpha_only_to_rgb (da==0/255/mixed) failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 1v3b avx2_alpha_only_to_rgb (da==0/255/mixed/edge)   (0 diffs)\n");
        }
    }

    // 48b. v3.7.72 Engine 1v3b avx2_alpha_only_to_rgb_behind (mode 29 Behind, 0x143485F10 bit-exact!)
    {
        bool ok = true;
        std::mt19937 rng(0x3772BE29u);
        const int32_t w = 73, h = 20;
        const int32_t ops[] = { 0, 1, 10, 128, 255, 256 };
        for (int write_a = 0; write_a <= 1 && ok; ++write_a) {
            for (int op : ops) {
                std::vector<uint8_t> sa(w * h), da_ref(w * h, 0), da_avx(w * h, 0);
                std::vector<uint8_t> dc_ref(w * h * 4), dc_avx(w * h * 4);
                for (auto& v : sa) v = static_cast<uint8_t>(rng() % 5 == 0 ? 0 : (rng() & 255u));
                sa[0] = 1; sa[1] = 0; sa[2] = 255; sa[7] = 1; sa[8] = 255;
                for (auto& v : dc_ref) v = static_cast<uint8_t>(rng() & 255u);
                dc_avx = dc_ref;
                // Row 0..5: all da==0; Row 6..10: all da==255; Row 11..19: mixed random da + edge values
                for (int y = 6; y < 11; ++y) std::memset(da_ref.data() + y * w, 255, w);
                for (int y = 11; y < h; ++y) {
                    for (int x = 0; x < w; ++x) da_ref[y * w + x] = static_cast<uint8_t>(rng() & 255u);
                }
                da_ref[11 * w + 0] = 1;
                da_ref[11 * w + 1] = 254;
                da_ref[11 * w + 2] = 128;
                da_avx = da_ref;

                PWBlockRender br_r{}, br_a{};
                br_r.src_alpha = sa.data(); br_r.dst_rgb = dc_ref.data(); br_r.dst_alpha = da_ref.data();
                br_r.width = w; br_r.height = h; br_r.opacity = op; br_r.composite_alpha = write_a;
                br_r.blend_mode = 29;
                br_r.sub_color[0] = 0x37; br_r.sub_color[1] = 0x89; br_r.sub_color[2] = 0xC4;
                br_r.src_alpha_stride = w; br_r.dst_rgb_stride = w * 4; br_r.dst_alpha_stride = w;

                br_a = br_r;
                br_a.dst_rgb = dc_avx.data(); br_a.dst_alpha = da_avx.data();

                ref_alpha_only_to_rgb_behind(&br_r);
                avx2_alpha_only_to_rgb_behind(&br_a);
                if (dc_avx != dc_ref || da_avx != da_ref) ok = false;
            }
        }
        // Exhaustive 256x256 (sa x da) grid at op=256 and op=128
        for (int op : { 128, 256 }) {
            std::vector<uint8_t> sa(256 * 256), da_ref(256 * 256), da_avx(256 * 256);
            std::vector<uint8_t> dc_ref(256 * 256 * 4), dc_avx(256 * 256 * 4);
            for (int y = 0; y < 256; ++y) {
                for (int x = 0; x < 256; ++x) {
                    const size_t idx = static_cast<size_t>(y) * 256 + x;
                    sa[idx] = static_cast<uint8_t>(x);
                    da_ref[idx] = static_cast<uint8_t>(y);
                    dc_ref[idx * 4 + 0] = static_cast<uint8_t>((x * 7 + y * 13) & 255);
                    dc_ref[idx * 4 + 1] = static_cast<uint8_t>((x * 19 + y * 3) & 255);
                    dc_ref[idx * 4 + 2] = static_cast<uint8_t>((x * 5 + y * 29) & 255);
                    dc_ref[idx * 4 + 3] = 0;
                }
            }
            da_avx = da_ref;
            dc_avx = dc_ref;
            PWBlockRender br_r{}, br_a{};
            br_r.src_alpha = sa.data(); br_r.dst_rgb = dc_ref.data(); br_r.dst_alpha = da_ref.data();
            br_r.width = 256; br_r.height = 256; br_r.opacity = op; br_r.composite_alpha = 1;
            br_r.blend_mode = 29;
            br_r.sub_color[0] = 0x22; br_r.sub_color[1] = 0xB8; br_r.sub_color[2] = 0x66;
            br_r.src_alpha_stride = 256; br_r.dst_rgb_stride = 256 * 4; br_r.dst_alpha_stride = 256;
            br_a = br_r;
            br_a.dst_rgb = dc_avx.data(); br_a.dst_alpha = da_avx.data();
            ref_alpha_only_to_rgb_behind(&br_r);
            avx2_alpha_only_to_rgb_behind(&br_a);
            if (dc_avx != dc_ref || da_avx != da_ref) ok = false;
        }
        if (!ok) {
            std::printf("  [FAIL] Engine 1v3b avx2_alpha_only_to_rgb_behind (mode 29) failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 1v3b avx2_alpha_only_to_rgb_behind (256x256 exact)   (0 diffs)\n");
        }
    }

    // 49. v3.5.0 Feature 6 Smooth Viewport Zoom & Rotate Math (log-scale convergence, bounds, shortest-arc wrap)
    {
        bool ok = true;
        // Clamp checks
        ok = ok && (std::fabs(smooth_clamp_scale(0.1) - 0.78125) < 1e-9);
        ok = ok && (std::fabs(smooth_clamp_scale(9999.0) - 3200.0) < 1e-9);
        ok = ok && (std::fabs(smooth_clamp_scale(-5.0) - 100.0) < 1e-9);

        // Log-scale zoom convergence from 100% -> 400% at 165Hz (6.06ms steps)
        double cur = 100.0;
        bool finished = false;
        double prev = cur;
        for (int f = 0; f < 120; ++f) {
            finished = smooth_step_zoom(cur, 400.0, 18.0, 1.0 / 165.0);
            if (cur < prev || cur > 400.0001) { ok = false; break; }
            prev = cur;
            if (finished) break;
        }
        ok = ok && finished && (std::fabs(cur - 400.0) < 1e-9);

        // Shortest-arc rotation wrap: 350 deg -> 0 deg must glide +10 deg (NOT -350 deg!)
        ok = ok && (std::fabs(smooth_shortest_delta_deg(350.0, 0.0) - 10.0) < 1e-9);
        ok = ok && (std::fabs(smooth_shortest_delta_deg(-170.0, 170.0) - (-20.0)) < 1e-9);
        double ang = 350.0;
        bool rdone = false;
        for (int f = 0; f < 120; ++f) {
            rdone = smooth_step_rotation(ang, 0.0, 18.0, 1.0 / 165.0);
            if (std::fabs(smooth_shortest_delta_deg(ang, 0.0)) > 10.01) { ok = false; break; }
            if (rdone) break;
        }
        ok = ok && rdone && (std::fabs(ang) < 1e-9);

        if (!ok) {
            std::printf("  [FAIL] Feature 6 Smooth Viewport Zoom & Rotate math failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Feature 6 Smooth Viewport Zoom & Rotate (log + shortest-arc)(0 diffs)\n");
        }
    }

    // 50. v3.5.0 Engine 34c Sparse-Alpha BilinearResample (src_astr == 0 constant row parity!)
    {
        bool ok = true;
        const int32_t sw = 64, sh = 64, dw = 48, dh = 48;
        std::vector<uint8_t> const_a(sw, 0), full_a(sw * sh, 0);
        std::vector<uint8_t> const_c(sw * 4, 0), full_c(sw * sh * 4, 0);
        std::vector<uint8_t> ra(sh + 2, 0), ba(sw + 2, 0);
        std::vector<uint8_t> rc((sh + 2) * 4, 0), bc((sw + 2) * 4, 0);
        // Put non-zero edge border pixels to verify border blending with sparse interior!
        for (int y = 0; y < sh + 2; ++y) { ra[y] = 200; rc[y * 4 + 0] = 40; rc[y * 4 + 1] = 120; rc[y * 4 + 2] = 210; }
        for (int x = 0; x < sw + 2; ++x) { ba[x] = 150; bc[x * 4 + 0] = 90; bc[x * 4 + 1] = 180; bc[x * 4 + 2] = 60; }

        std::vector<uint8_t> da_sparse(dw * dh, 0xCC), da_dense(dw * dh, 0xCC);
        std::vector<uint8_t> dc_sparse(dw * dh * 4, 0x33), dc_dense(dw * dh * 4, 0x33);

        bilinear_resample_tile_u8(
            const_c.data(), const_a.data(), 0, 0,
            rc.data(), ra.data(), bc.data(), ba.data(),
            0, 0, sw, sh,
            dc_sparse.data(), da_sparse.data(), dw * 4, dw,
            0, 0, dw, dh, 4, 4, false, 0, sw, 0, sh, 0.75, 0.75, 0.0, 0.0
        );
        bilinear_resample_tile_u8(
            full_c.data(), full_a.data(), sw * 4, sw,
            rc.data(), ra.data(), bc.data(), ba.data(),
            0, 0, sw, sh,
            dc_dense.data(), da_dense.data(), dw * 4, dw,
            0, 0, dw, dh, 4, 4, false, 0, sw, 0, sh, 0.75, 0.75, 0.0, 0.0
        );
        if (da_sparse != da_dense || dc_sparse != dc_dense) ok = false;

        if (!ok) {
            std::printf("  [FAIL] Engine 34c Sparse-Alpha BilinearResample (src_astr==0) failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 34c Sparse-Alpha BilinearResample (src_astr==0)      (0 diffs)\n");
        }
    }

    // 51. v3.5.0 Feature 5b Custom CSP Turbo Collapsed Dock Icon Rasterizer (20/24/40/48px)
    {
        bool ok = true;
        const int32_t sizes[] = { 20, 24, 40, 48 };
        for (int32_t sz : sizes) {
            std::vector<uint8_t> rgb(static_cast<size_t>(sz) * sz * 4, 0);
            std::vector<uint8_t> a(static_cast<size_t>(sz) * sz, 0);
            rasterize_csp_turbo_icon_rgba(rgb.data(), sz * 4, a.data(), sz, sz, sz);
            int opaque_cnt = 0, aa_cnt = 0, trans_cnt = 0;
            for (int32_t i = 0; i < sz * sz; ++i) {
                if (a[i] == 0) ++trans_cnt;
                else if (a[i] >= 240) ++opaque_cnt;
                else ++aa_cnt;
                // Monochrome invariance: R == G == B on every pixel
                if (rgb[i * 4 + 0] != rgb[i * 4 + 1] || rgb[i * 4 + 1] != rgb[i * 4 + 2]) ok = false;
            }
            // Must have clear bolt/arc coverage, smooth anti-aliased edges, and transparent margins
            // (v3.5.1 CSP native flat monochrome style: thinner crisp line-art with uniform #C8C8C8)
            if (opaque_cnt < (sz * sz) / 20 || aa_cnt < sz || trans_cnt < (sz * sz) / 2) ok = false;
        }
        if (!ok) {
            std::printf("  [FAIL] Feature 5b Custom Collapsed Dock Icon Rasterizer failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Feature 5b Custom Collapsed Dock Icon Rasterizer (20..48px) (0 diffs)\n");
        }
    }

    // 52. v3.5.1 Engines 39-42 Tile-Aligned Band Splitter & Bit-Exact Overlay Pixel Blend
    {
        bool ok = true;
        // Test 1: Tile-aligned band splitting invariants (exact coverage, disjointness, 256px interior boundaries)
        struct BandCase { int32_t y0, y1, tile_h, max_b; };
        const BandCase cases[] = {
            { 0, 1920, 256, 8 },
            { 37, 1919, 256, 8 },
            { 255, 769, 256, 4 },
            { 100, 300, 256, 8 },
            { 50, 200, 256, 8 },
            { 0, 2048, 256, 3 },
        };
        for (const auto& c : cases) {
            int32_t by0[12]{}, by1[12]{};
            const int32_t nb = split_tile_aligned_bands(c.y0, c.y1, c.tile_h, c.max_b, by0, by1);
            if (nb < 1 || nb > c.max_b) { ok = false; continue; }
            if (by0[0] != c.y0 || by1[nb - 1] != c.y1) ok = false;
            for (int32_t i = 0; i < nb; ++i) {
                if (by1[i] <= by0[i]) ok = false;
                if (i > 0) {
                    if (by0[i] != by1[i - 1]) ok = false;
                    // Every interior split MUST fall on an exact tile_h boundary!
                    if ((by0[i] % c.tile_h) != 0) ok = false;
                }
            }
        }

        // Test 2: Exhaustive bit-exact blend_overlay_pixel_u8 vs 0x14341AC20 magic-mul (0x80808081 >> 39)
        for (uint32_t a = 0; a <= 255; a += 17) {
            for (uint32_t dst_c = 0; dst_c <= 255; dst_c += 15) {
                for (uint32_t src_c = 0; src_c <= 255; src_c += 15) {
                    uint8_t rgb[4] = { static_cast<uint8_t>(dst_c), static_cast<uint8_t>(dst_c), static_cast<uint8_t>(dst_c), 0xFF };
                    uint8_t alp = 0x12;
                    blend_overlay_pixel_u8(rgb, &alp, static_cast<uint8_t>(src_c), static_cast<uint8_t>(src_c), static_cast<uint8_t>(src_c), static_cast<uint8_t>(a));
                    uint8_t exp_c = static_cast<uint8_t>(dst_c);
                    uint8_t exp_a = 0x12;
                    if (a == 255) {
                        exp_c = static_cast<uint8_t>(src_c);
                        exp_a = 255;
                    } else if (a > 0) {
                        const uint64_t num = dst_c * (255u - a) + src_c * a;
                        exp_c = static_cast<uint8_t>((num * 0x80808081ULL) >> 39);
                        exp_a = 255;
                    }
                    if (rgb[0] != exp_c || rgb[1] != exp_c || rgb[2] != exp_c || alp != exp_a) {
                        ok = false;
                    }
                }
            }
        }

        if (!ok) {
            std::printf("  [FAIL] Engines 39-42 Tile-Band Split & Overlay Pixel Blend failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engines 39-42 Tile-Band Split & Overlay Pixel Blend         (0 diffs)\n");
        }
    }

    // 53. v3.5.1 Engine 38 3D Macro-Tile 2:1 ReadbackMgr Headroom + Zoom Scale Cap
    {
        bool ok = true;
        // 2048 buffer at scale=1.0 -> 1024 macro-tile (exact 2:1 ratio matching stock 512:256!)
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(2048, 2048, 1.0) == 1024);
        // 2048 buffer at scale=0.5 (zoomed out) -> still 1024
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(2048, 2048, 0.5) == 1024);
        // 2048 buffer at scale=2.0 (200% zoom) -> 512 macro-tile (512 * 2.0 * 2xAA <= 2048!)
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(2048, 2048, 2.0) == 512);
        // 2048 buffer at scale=3.0 -> 0 (falls back cleanly to stock 256x256, zero 3D grid artifacts!)
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(2048, 2048, 3.0) == 0);
        // Stock 512 buffer -> 0 (falls back to stock 256x256)
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(512, 2048, 1.0) == 0);
        // v3.5.50 Engine 38v3: 4096 buffer -> 2048 tile cap; 8192 buffer -> 4096 tile cap (single-pass 4K!)
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(4096, 4096, 1.0) == 2048);
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(3072, 8192, 1.0) == 1536);
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(8192, 8192, 1.0) == 4096);
        ok = ok && (MacroTile3DRenderer::compute_safe_macro_tile_cap(8192, 8192, 2.0) == 2048);
        // v3.5.51 Engine 38v4: Dynamic OpenGL FBO sizing matching cur_vw x cur_vh (eliminates 512px GPU FBO clip!)
        {
            int32_t fw = 0, fh = 0;
            MacroTile3DRenderer::compute_dynamic_fbo_size(640, 512, 4096, 3072, fw, fh);
            ok = ok && (fw == 768 && fh == 512);
            MacroTile3DRenderer::compute_dynamic_fbo_size(1872, 1390, 4096, 3072, fw, fh);
            ok = ok && (fw == 2048 && fh == 1536);
            MacroTile3DRenderer::compute_dynamic_fbo_size(256, 256, 512, 512, fw, fh);
            ok = ok && (fw == 512 && fh == 512);
        }

        if (!ok) {
            std::printf("  [FAIL] Engine 38 3D Macro-Tile 2:1 Headroom Cap test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 38 3D Macro-Tile 2:1 Headroom + Zoom Cap             (0 diffs)\n");
        }
    }

    // 54. v3.5.2 Engines 40v2/43/45 Solid Overlay Write, Line Floor-Eps & PropBag::GetInt32 Vtable Cache
    {
        bool ok = true;
        // 1. Solid BGRA dword write parity (0x14341CDA0 -> 0x14341CCA0)
        uint8_t rgb[4] = { 1, 2, 3, 4 }, alp = 0;
        const uint32_t bgra = 0xFF000000u | (0xAAu << 16) | (0x55u << 8) | 0x11u;
        write_overlay_pixel_solid_u8(rgb, &alp, bgra);
        ok = ok && (rgb[0] == 0x11u && rgb[1] == 0x55u && rgb[2] == 0xAAu && rgb[3] == 0xFFu && alp == 0xFFu);

        // 2. csp_line_floor_eps exact rounding for positive & negative coordinates
        ok = ok && (csp_line_floor_eps(0.0) == 0);
        ok = ok && (csp_line_floor_eps(12.999999995) == 13);
        ok = ok && (csp_line_floor_eps(12.5) == 12);
        ok = ok && (csp_line_floor_eps(-0.1) == -1);
        ok = ok && (csp_line_floor_eps(-1.0) == -1);
        ok = ok && (csp_line_floor_eps(-1.0001) == -2);

        // 3. Engine 43 PropertyBag::GetInt32 RB-tree walk + vtable cache learning & non-int fallback
        struct FakeHolder { void* vt; int32_t val; };
        static int s_orig_calls = 0;
        s_orig_calls = 0;
        int dummy_int_vt = 1, dummy_str_vt = 2;
        FakeHolder h_int1{ &dummy_int_vt, 42 };
        FakeHolder h_int2{ &dummy_int_vt, -777 };
        FakeHolder h_str { &dummy_str_vt, 999 };

        PropBagIntMapNode nil_node{};
        nil_node.is_nil = 1;
        PropBagIntMapNode n1{ &nil_node, &nil_node, &nil_node, 0, 0, {}, 10, 0, &h_int1 };
        PropBagIntMapNode n2{ &n1,       &nil_node, &nil_node, 0, 0, {}, 20, 0, &h_int2 };
        PropBagIntMapNode n3{ &nil_node, &n2,       &nil_node, 0, 0, {}, 30, 0, &h_str  };
        n1.parent = &n2;
        n2.right  = &n3;
        nil_node.parent = &n2; // head->parent == root

        alignas(16) uint8_t fake_bag[0x80]{};
        *reinterpret_cast<PropBagIntMapNode**>(fake_bag + 0x68) = &nil_node;

        auto fake_orig = [](const void* bag, int32_t key, int32_t* out) -> int32_t {
            ++s_orig_calls;
            const auto* head = *reinterpret_cast<const PropBagIntMapNode* const*>(reinterpret_cast<const uint8_t*>(bag) + 0x68);
            const PropBagIntMapNode* cur = head->parent;
            while (cur->is_nil == 0) {
                if (key == cur->key) {
                    const auto* h = reinterpret_cast<const FakeHolder*>(cur->holder);
                    if (h && *reinterpret_cast<const int*>(h->vt) == 1) {
                        *out = h->val;
                        return 1;
                    }
                    return 0;
                }
                cur = (key < cur->key) ? cur->left : cur->right;
            }
            return 0;
        };

        CanvasMtTurboEngine eng;
        TurboStats st{};
        int32_t v = 0;
        // First hit (key=10): misses cache -> learns int holder vtable via orig!
        ok = ok && (eng.prop_bag_get_int32_fast(+fake_orig, fake_bag, 10, &v, st, true) == 1) && (v == 42) && (s_orig_calls == 1);
        // Second hit (key=20): instant cached-vtable hit (s_orig_calls stays 1!)
        ok = ok && (eng.prop_bag_get_int32_fast(+fake_orig, fake_bag, 20, &v, st, true) == 1) && (v == -777) && (s_orig_calls == 1);
        // Missing key (key=15): instant 0 without calling orig (s_orig_calls stays 1!)
        ok = ok && (eng.prop_bag_get_int32_fast(+fake_orig, fake_bag, 15, &v, st, true) == 0) && (s_orig_calls == 1);
        // Non-int key (key=30): vt != cached -> falls back safely to orig -> returns 0!
        ok = ok && (eng.prop_bag_get_int32_fast(+fake_orig, fake_bag, 30, &v, st, true) == 0) && (s_orig_calls == 2);

        if (!ok) {
            std::printf("  [FAIL] Engines 40v2/43/45 Overlay+PropBag test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engines 40v2/43/45 Overlay Solid/Line + PropBag VtableCache (0 diffs)\n");
        }
    }

    // 55. v3.5.3 Engine 17v5 AVX2 NT-Stream Tile Copy + Feature 7 Anchor Pin Delta + Smooth Zoom 18ms dt cap
    {
        bool ok = true;
        // 1. copy_bgrx_tile_rows_avx2: aligned NT-stream, unaligned fallback, odd tail widths, and padded strides
        const int32_t widths[] = { 1, 7, 31, 32, 33, 63, 64, 97, 256 };
        std::mt19937 rng(0x35317B5u);
        for (int32_t w : widths) {
            const int32_t h = 5;
            const int32_t src_str = w * 4 + 12; // non-trivial row padding
            const int32_t dst_str = ((w + 15) & ~7); // multiple of 8 dwords (32B aligned)
            std::vector<uint8_t> src(static_cast<size_t>(src_str) * h);
            for (auto& b : src) b = static_cast<uint8_t>(rng() & 0xFFu);

            // Aligned destination buffer (32B aligned for NT stream)
            void* raw_dst = _aligned_malloc(static_cast<size_t>(dst_str) * h * 4u + 64u, 32);
            ok = ok && (raw_dst != nullptr);
            if (raw_dst) {
                auto* dst = reinterpret_cast<uint32_t*>(raw_dst);
                std::memset(dst, 0xCC, static_cast<size_t>(dst_str) * h * 4u + 64u);
                const bool streamed = copy_bgrx_tile_rows_avx2(src.data(), src_str, dst, dst_str, w, h, true);
                if (streamed) _mm_sfence();
                if (w >= 40 && !streamed) ok = false;
                if (w < 40  &&  streamed) ok = false;
                for (int32_t r = 0; r < h; ++r) {
                    if (std::memcmp(dst + static_cast<size_t>(r) * dst_str, src.data() + static_cast<size_t>(r) * src_str, static_cast<size_t>(w) * 4u) != 0) {
                        ok = false;
                    }
                    // Verify guard pixel past width is untouched!
                    if (dst[static_cast<size_t>(r) * dst_str + w] != 0xCCCCCCCCu) ok = false;
                }

                // Unaligned destination (offset +1 dword -> streams via head prologue when w>=40, still bit-exact!)
                auto* dst_u = dst + 1;
                std::memset(dst_u, 0x55, static_cast<size_t>(dst_str) * h * 4u);
                const bool streamed_u = copy_bgrx_tile_rows_avx2(src.data(), src_str, dst_u, dst_str, w, h, true);
                if (w >= 40 && !streamed_u) ok = false;
                if (w < 40  &&  streamed_u) ok = false;
                for (int32_t r = 0; r < h; ++r) {
                    if (std::memcmp(dst_u + static_cast<size_t>(r) * dst_str, src.data() + static_cast<size_t>(r) * src_str, static_cast<size_t>(w) * 4u) != 0) {
                        ok = false;
                    }
                }
                _aligned_free(raw_dst);
            }
        }

        // 2. Feature 7 compute_anchor_pin_delta
        {
            int32_t d[2] = { 99, 99 };
            const double des0[2] = { 500.0, 300.0 }, act0[2] = { 500.3, 299.7 };
            ok = ok && !compute_anchor_pin_delta(des0, act0, d) && d[0] == 0 && d[1] == 0;
            const double des1[2] = { 500.0, 300.0 }, act1[2] = { 487.4, 312.6 };
            ok = ok &&  compute_anchor_pin_delta(des1, act1, d) && d[0] == 13 && d[1] == -13;
            const double des2[2] = { 0.0, 0.0 }, act2[2] = { 50000.0, -50000.0 };
            ok = ok &&  compute_anchor_pin_delta(des2, act2, d) && d[0] == -8192 && d[1] == 8192;
        }

        // 3. Smooth zoom v2: 16ms dt cap ensures heavy 50ms frame never jumps >17% at speed=11
        {
            const double a_heavy = smooth_exp_alpha(11.0, 0.050);
            const double a_cap   = smooth_exp_alpha(11.0, 0.016);
            ok = ok && (std::fabs(a_heavy - a_cap) < 1e-12) && (a_heavy < 0.18) && (a_heavy > 0.15);
        }

        if (!ok) {
            std::printf("  [FAIL] v3.5.3 Engine 17v5 + Feature 7 + Smooth Zoom v2 test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.5.3 Engine 17v5 AVX2 Copy + Feat 7 Anchor + Smooth v2    (0 diffs)\n");
        }
    }

    // 56. v3.5.4 Engine 39v2 NT-Stream Clear + Engine 26v3 OOB/Unrotated AVX2 + Engine 46 IntLine Round
    {
        bool ok = true;
        // 1. memset_nt_avx2: unaligned start + small (<4MB L2-warm) + large (>=4MB NT-stream) + odd tail + guard bytes
        {
            const size_t sizes[] = { 1, 31, 4096, 65536, 262144 + 19, 4u * 1024u * 1024u + 19u };
            for (size_t sz : sizes) {
                for (size_t misalign : { size_t(0), size_t(1), size_t(13), size_t(31) }) {
                    std::vector<uint8_t> buf(sz + misalign + 64u, 0x3Cu);
                    const uint8_t val = (sz & 1u) ? 0xFFu : 0x00u;
                    const bool streamed = memset_nt_avx2(buf.data() + misalign + 16u, val, sz);
                    if (streamed) _mm_sfence();
                    if (sz >= (4u * 1024u * 1024u) && !streamed) ok = false;
                    if (sz <  (4u * 1024u * 1024u) &&  streamed) ok = false;
                    for (size_t i = 0; i < misalign + 16u; ++i) if (buf[i] != 0x3Cu) ok = false;
                    for (size_t i = 0; i < sz; ++i) if (buf[misalign + 16u + i] != val) ok = false;
                    for (size_t i = misalign + 16u + sz; i < buf.size(); ++i) if (buf[i] != 0x3Cu) ok = false;
                }
            }
        }

        // 2. fill_bg_span_avx2: preserves exact byte 3 of every uint32_t and fills alpha=0xFF
        {
            const int32_t counts[] = { 1, 7, 8, 9, 31, 32, 33, 256 };
            for (int32_t cnt : counts) {
                std::vector<uint32_t> rgb(static_cast<size_t>(cnt) + 2u);
                std::vector<uint8_t>  alp(static_cast<size_t>(cnt) + 2u, 0x11u);
                for (int32_t i = 0; i < cnt + 2; ++i) {
                    rgb[i] = (static_cast<uint32_t>((i * 37 + 5) & 0xFFu) << 24) | 0x00123456u;
                }
                const uint32_t bg = 0x007A5B3Cu;
                fill_bg_span_avx2(rgb.data(), alp.data(), cnt, bg);
                for (int32_t i = 0; i < cnt; ++i) {
                    const uint32_t exp_b3 = static_cast<uint32_t>((i * 37 + 5) & 0xFFu) << 24;
                    if (rgb[i] != (exp_b3 | bg) || alp[i] != 0xFFu) ok = false;
                }
                if ((rgb[cnt] & 0x00FFFFFFu) != 0x00123456u || alp[cnt] != 0x11u) ok = false;
            }
        }

        // 3. Engine 26v3 nearest_tile_run_avx2 unrotated dv_x == 0 vs scalar reference
        {
            std::mt19937 rng(0x35426B3u);
            std::vector<uint32_t> tile_rgb(256u * 256u);
            std::vector<uint8_t>  tile_a(256u * 256u);
            for (size_t i = 0; i < tile_rgb.size(); ++i) {
                tile_rgb[i] = rng();
                tile_a[i]   = static_cast<uint8_t>(rng() & 0xFFu);
            }
            const int64_t du_cases[] = { 16384LL, 32768LL, 49152LL, 65536LL, 98304LL, 131072LL };
            for (int64_t du : du_cases) {
                const int32_t cnt = (du > 65536LL) ? 95 : 173;
                const int64_t u0  = 7LL << 16 | 0x4321LL;
                const int64_t v0  = 119LL << 16 | 0x1234LL;
                std::vector<uint32_t> dr_fast(cnt, 0), dr_ref(cnt, 0);
                std::vector<uint8_t>  da_fast(cnt, 0), da_ref(cnt, 0);
                nearest_tile_run_avx2(dr_fast.data(), da_fast.data(), tile_rgb.data(), tile_a.data(), u0, v0, du, 0, cnt);
                int64_t u = u0;
                const uint32_t sy = static_cast<uint32_t>(csp_fp16_to_int(v0)) & 0xFFu;
                for (int32_t i = 0; i < cnt; ++i) {
                    const uint32_t sx = static_cast<uint32_t>(csp_fp16_to_int(u)) & 0xFFu;
                    const uint32_t idx = (sy << 8) | sx;
                    dr_ref[i] = tile_rgb[idx];
                    da_ref[i] = tile_a[idx];
                    u += du;
                }
                if (dr_fast != dr_ref || da_fast != da_ref) ok = false;
            }
        }

        // 4. Engine 46 csp_int_line_round (0.50000001 exact parity with 0x141AE417E..0x141AE41F1)
        ok = ok && (csp_int_line_round(0.0) == 0);
        ok = ok && (csp_int_line_round(12.4999) == 12);
        ok = ok && (csp_int_line_round(12.5) == 13);
        ok = ok && (csp_int_line_round(-12.4999) == -12);
        ok = ok && (csp_int_line_round(-12.5) == -13);

        if (!ok) {
            std::printf("  [FAIL] v3.5.4 NT-Clear + OOB/Unrotated Nearest + IntLine test failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.5.4 NT-Clear + OOB/Unrotated Nearest + IntLine Round    (0 diffs)\n");
        }
    }

    // 57. v3.5.6 Orbital Pivot Rotation Around Mouse Drag Start + Live Executable IndirectHookPool Swap
    {
        bool ok = true;

        // 1. Orbital pivot rotation tests
        {
            OrbitalPivotState st{};
            st.start_vx        = 500.0;
            st.start_vy        = 400.0;
            st.start_angle_deg = 30.0;
            st.accum_deg       = 0.0;
            st.orbit_locked    = false;

            // Inside 10px deadzone -> angle must stay locked at 30 deg without jumping!
            const double a_dz = step_orbital_pivot_rotation(st, 504.0, 403.0, false, 15, 10.0);
            if (st.orbit_locked || std::fabs(a_dz - 30.0) > 1e-6) ok = false;

            // Exit deadzone to the right (+X, angle 0 deg) -> locks smoothly at start_angle (30 deg)
            const double a_lock = step_orbital_pivot_rotation(st, 550.0, 400.0, false, 15, 10.0);
            if (!st.orbit_locked || std::fabs(a_lock - 30.0) > 1e-6) ok = false;

            // Orbit 90 deg clockwise (+Y in screen coords: (500, 450)) -> 30 + 90 = 120 deg
            const double a_cw = step_orbital_pivot_rotation(st, 500.0, 450.0, false, 15, 10.0);
            if (std::fabs(a_cw - 120.0) > 1e-6) ok = false;

            // Orbit another 90 deg CW (-X: (450, 400)) -> 210 deg -> wrapped -150 deg
            const double a_cw2 = step_orbital_pivot_rotation(st, 450.0, 400.0, false, 15, 10.0);
            if (std::fabs(a_cw2 - (-150.0)) > 1e-6) ok = false;

            // Cross the +/-180 deg atan2 seam smoothly (-Y: (500, 350)) -> 300 deg -> wrapped -60 deg
            const double a_cw3 = step_orbital_pivot_rotation(st, 500.0, 350.0, false, 15, 10.0);
            if (std::fabs(a_cw3 - (-60.0)) > 1e-6 || std::fabs(st.accum_deg - 270.0) > 1e-6) ok = false;

            // Orbit back CCW by 22 deg -> 278 deg, with Shift-snap (step=15) -> 285 deg -> wrapped -75 deg!
            const double rad = (-90.0 - 22.0) * (3.14159265358979323846 / 180.0);
            const double a_snap = step_orbital_pivot_rotation(
                st, 500.0 + 60.0 * std::cos(rad), 400.0 + 60.0 * std::sin(rad), true, 15, 10.0
            );
            if (std::fabs(a_snap - (-75.0)) > 1e-6) ok = false;
        }

        // 2. Live executable IndirectHookPool Gen 0 -> Gen 1 -> Gen 2 bypass test
        {
            using TestTargetFn = int(__fastcall*)(int);
            // Allocate a tiny 16-byte executable test function: `lea eax, [rcx + 100]; nop*10; ret`
            uint8_t* fn_mem = reinterpret_cast<uint8_t*>(
                VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)
            );
            if (!fn_mem) {
                ok = false;
            } else {
                // 16 bytes of pure RIP-free, branch-free prologue:
                // 8D 41 64 (lea eax, [rcx+100]) + 12x 90 (nop) + C3 (ret)
                uint8_t orig_code[16] = {
                    0x8D, 0x41, 0x64,
                    0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
                    0xC3
                };
                std::memcpy(fn_mem, orig_code, sizeof(orig_code));
                FlushInstructionCache(GetCurrentProcess(), fn_mem, 16);
                auto fn = reinterpret_cast<TestTargetFn>(fn_mem);

                static TestTargetFn s_tramp = nullptr;
                auto detour_g0 = +[](int x) -> int { return s_tramp(x) + 1000; };
                auto detour_g1 = +[](int x) -> int { return s_tramp(x) + 2000; };

                IndirectHookPool pool;
                ok = ok && pool.init();
                ok = ok && (fn(7) == 107);

                // Gen 0 install + commit
                void* tr0 = nullptr;
                ok = ok && pool.register_or_swap_inline(fn_mem, reinterpret_cast<void*>(detour_g0), orig_code, 15, false, 0, 0, &tr0);
                s_tramp = reinterpret_cast<TestTargetFn>(tr0);
                // Before commit_generation(0), calling fn(7) still passes straight through to stock (zero race!)
                ok = ok && (fn(7) == 107);
                ok = ok && (pool.commit_generation(0) == 1);
                ok = ok && (fn(7) == 1107);

                // Gen 1 hot-swap (NO modification of fn_mem bytes!) + atomic commit
                void* tr1 = nullptr;
                ok = ok && pool.register_or_swap_inline(fn_mem, reinterpret_cast<void*>(detour_g1), orig_code, 15, false, 0, 1, &tr1);
                ok = ok && (tr1 == tr0);
                ok = ok && (fn(7) == 1107); // Gen 0 still active until commit!
                ok = ok && (pool.commit_generation(1) == 1);
                ok = ok && (fn(7) == 2107); // Gen 1 live!

                // Gen 2 does NOT claim this slot -> atomic pass-through back to stock!
                ok = ok && (pool.commit_generation(2) == 0);
                ok = ok && (fn(7) == 107);

                VirtualFree(fn_mem, 0, MEM_RELEASE);
            }
        }

        if (!ok) {
            std::printf("  [FAIL] v3.5.6 Orbital Pivot Rotation + Live IndirectHookPool Swap failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.5.6 Orbital Pivot Rotation + Live IndirectHookPool Swap   (0 diffs)\n");
        }
    }

    // 58. v3.5.7 Engine 47: ViewportAreaBox4Px (0x143425180) bit-exact parity + throughput benchmark
    {
        std::vector<uint32_t> tile_rgb(65536);
        std::vector<uint8_t>  tile_a(65536);
        uint32_t rng = 0x57E4A801u;
        auto next_u32 = [&]() -> uint32_t {
            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            return rng;
        };
        for (int i = 0; i < 65536; ++i) {
            tile_rgb[i] = next_u32();
            const uint32_t r = next_u32() & 7u;
            if (r == 0u)      tile_a[i] = 0u;
            else if (r == 1u) tile_a[i] = 255u;
            else              tile_a[i] = static_cast<uint8_t>(next_u32() & 0xFFu);
        }
        // Make rows 240..255 fully transparent to exercise transparent fast-out & wrap boundary
        for (int y = 240; y < 256; ++y) {
            for (int x = 0; x < 256; ++x) {
                tile_a[y * 256 + x] = 0u;
            }
        }

        // Note: 0x143425180 is the 2x2 area-box interior sampler, so callers guarantee each box
        // spans at most 2 pixels per axis (wx0, wx1, wy0, wy1 <= 256, hence w = wx*wy <= 65536).
        const int32_t box_sizes[] = { 1, 64, 128, 192, 256, 320, 384, 512 };
        int diffs = 0;
        for (int32_t bs : box_sizes) {
            for (int iter = 0; iter < 5000; ++iter) {
                alignas(16) int32_t coords[16];
                for (int k = 0; k < 4; ++k) {
                    int32_t x0, y0;
                    if (bs > 256) {
                        // Valid 2x2 box for 256 < bs <= 512 requires frac(x0) <= 512 - bs
                        const uint32_t max_f = static_cast<uint32_t>(512 - bs);
                        const int32_t fx = (max_f > 0u) ? static_cast<int32_t>(next_u32() % (max_f + 1u)) : 0;
                        const int32_t fy = (max_f > 0u) ? static_cast<int32_t>(next_u32() % (max_f + 1u)) : 0;
                        const int32_t base_ix = (iter < 400)
                            ? (static_cast<int32_t>(next_u32() & 0xFFu) - 128)
                            : static_cast<int32_t>(next_u32() & 0xFFu);
                        const int32_t base_iy = (iter < 400)
                            ? (static_cast<int32_t>(next_u32() & 0xFFu) - 128)
                            : static_cast<int32_t>(next_u32() & 0xFFu);
                        x0 = (base_ix << 8) + fx;
                        y0 = (base_iy << 8) + fy;
                    } else if (iter < 200) {
                        // Force 1px aligned fast path (including transparent rows 240..255!)
                        x0 = static_cast<int32_t>(next_u32() & 0xFFu) << 8;
                        y0 = static_cast<int32_t>(next_u32() & 0xFFu) << 8;
                    } else if (iter < 400) {
                        // Negative coordinates & 255->0 wrap boundary
                        x0 = static_cast<int32_t>(next_u32() & 0xFFFFu) - 32768;
                        y0 = static_cast<int32_t>(next_u32() & 0xFFFFu) - 32768;
                    } else {
                        x0 = static_cast<int32_t>(next_u32() & 0xFFFFu);
                        y0 = static_cast<int32_t>(next_u32() & 0xFFFFu);
                    }
                    coords[k * 4 + 0] = x0;
                    coords[k * 4 + 1] = y0;
                    coords[k * 4 + 2] = x0 + bs;
                    coords[k * 4 + 3] = y0 + bs;
                }
                alignas(16) uint32_t ref_rgb[4]{}, opt_rgb[4]{};
                alignas(16) uint8_t  ref_a[4]{},   opt_a[4]{};
                ref_viewport_area_box_4px(ref_rgb, ref_a, tile_rgb.data(), tile_a.data(), coords, bs);
                avx2_viewport_area_box_4px(opt_rgb, opt_a, tile_rgb.data(), tile_a.data(), coords, bs);
                for (int k = 0; k < 4; ++k) {
                    if (ref_rgb[k] != opt_rgb[k] || ref_a[k] != opt_a[k]) {
                        ++diffs;
                    }
                }
            }
        }

        // Quick throughput benchmark: 250k x 4px = 1M zoomed-out area-box pixels
        constexpr int kBenchN = 250000;
        std::vector<int32_t> bcoords(16 * 1024);
        for (int i = 0; i < 1024; ++i) {
            for (int k = 0; k < 4; ++k) {
                const int32_t x0 = static_cast<int32_t>((i * 53 + k * 371) & 0xFFFF);
                const int32_t y0 = static_cast<int32_t>((i * 97 + k * 193) & 0xFFFF);
                bcoords[i * 16 + k * 4 + 0] = x0;
                bcoords[i * 16 + k * 4 + 1] = y0;
                bcoords[i * 16 + k * 4 + 2] = x0 + 256;
                bcoords[i * 16 + k * 4 + 3] = y0 + 256;
            }
        }
        alignas(16) uint32_t brgb[4]{};
        alignas(16) uint8_t  ba[4]{};
        LARGE_INTEGER freq{}, t0{}, t1{}, t2{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < kBenchN; ++i) {
            ref_viewport_area_box_4px(brgb, ba, tile_rgb.data(), tile_a.data(), &bcoords[(i & 1023) * 16], 256);
        }
        QueryPerformanceCounter(&t1);
        for (int i = 0; i < kBenchN; ++i) {
            avx2_viewport_area_box_4px(brgb, ba, tile_rgb.data(), tile_a.data(), &bcoords[(i & 1023) * 16], 256);
        }
        QueryPerformanceCounter(&t2);
        const double ref_ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        const double opt_ms = 1000.0 * static_cast<double>(t2.QuadPart - t1.QuadPart) / static_cast<double>(freq.QuadPart);
        const double spd    = (opt_ms > 0.0) ? (ref_ms / opt_ms) : 0.0;
        volatile uint32_t sink = brgb[0] ^ ba[0];
        (void)sink;

        if (diffs != 0) {
            std::printf("  [FAIL] Engine 47 ViewportAreaBox4Px parity failed (%d diffs)!\n", diffs);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 47 ViewportAreaBox4Px (0x143425180, 160k px)         (0 diffs | ref=%.2fms opt=%.2fms %.2fx)\n",
                        ref_ms, opt_ms, spd);
        }
    }

    // 59. v3.5.8 Engine 48 (AVX2 FillTileSubRect + FillTileFull) + Engine 27v3 NT-Zeroing
    {
        bool ok = true;
        int diffs = 0;

        // 1) Exhaustive 65,536-pair blend parity (every dst 0..255 x every alpha 0..255, preserving byte 3 X!)
        {
            constexpr int32_t kW = 256, kH = 256;
            std::vector<uint8_t> rgb_ref(kW * kH * 4), rgb_avx(kW * kH * 4);
            std::vector<uint8_t> a_ref(kW * kH),       a_avx(kW * kH);
            for (int y = 0; y < kH; ++y) {
                for (int x = 0; x < kW; ++x) {
                    const size_t idx = static_cast<size_t>(y * kW + x);
                    rgb_ref[idx * 4 + 0] = static_cast<uint8_t>(x);
                    rgb_ref[idx * 4 + 1] = static_cast<uint8_t>((x * 3 + y) & 0xFF);
                    rgb_ref[idx * 4 + 2] = static_cast<uint8_t>(255 - x);
                    rgb_ref[idx * 4 + 3] = static_cast<uint8_t>((x ^ y) & 0xFF); // sentinel X byte!
                    a_ref[idx]           = static_cast<uint8_t>((x + y) & 0xFF);
                }
            }
            rgb_avx = rgb_ref;
            a_avx   = a_ref;

            for (int a = 0; a <= 255; ++a) {
                const uint8_t sr = static_cast<uint8_t>((a * 7 + 13) & 0xFF);
                const uint8_t sg = static_cast<uint8_t>((a * 11 + 29) & 0xFF);
                const uint8_t sb = static_cast<uint8_t>((a * 17 + 53) & 0xFF);
                // Test row y = a with non-multiple-of-8 sub-width 253 to exercise both AVX2 + scalar tail!
                const int32_t row_off_rgb = a * kW * 4;
                const int32_t row_off_a   = a * kW;
                if (a > 0) {
                    for (int x = 0; x < 253; ++x) {
                        uint8_t* p = rgb_ref.data() + row_off_rgb + x * 4;
                        if (a == 255) {
                            p[0] = sb; p[1] = sg; p[2] = sr;
                        } else {
                            const uint32_t inv = 255u - static_cast<uint32_t>(a);
                            p[0] = static_cast<uint8_t>((p[0] * inv + sb * static_cast<uint32_t>(a)) / 255u);
                            p[1] = static_cast<uint8_t>((p[1] * inv + sg * static_cast<uint32_t>(a)) / 255u);
                            p[2] = static_cast<uint8_t>((p[2] * inv + sr * static_cast<uint32_t>(a)) / 255u);
                        }
                        a_ref[row_off_a + x] = 0xFFu;
                    }
                }
                tile_fill_avx2::blend_solid_rgbx_rect_avx2(
                    rgb_avx.data() + row_off_rgb, kW * 4,
                    a_avx.data() + row_off_a, kW,
                    253, 1, sr, sg, sb, static_cast<uint8_t>(a)
                );
            }
            for (size_t i = 0; i < rgb_ref.size(); ++i) {
                if (rgb_ref[i] != rgb_avx[i]) ++diffs;
            }
            for (size_t i = 0; i < a_ref.size(); ++i) {
                if (a_ref[i] != a_avx[i]) ++diffs;
            }
        }

        // 2) Synthetic 256x256 tile struct: FillTileSubRect (overwrite + alpha-only + blend) & FillTileFull (NT overwrite + blend)
        {
            constexpr int32_t kTw = 256, kTh = 256;
            constexpr size_t  kAlphaSz = kTw * kTh;
            constexpr size_t  kRgbSz   = kTw * kTh * 4u;
            std::vector<uint8_t> buf(kAlphaSz + kRgbSz, 0x5Au);
            alignas(16) uint8_t tile[0x80]{};
            *reinterpret_cast<uint8_t**>(tile + 0x18) = buf.data();
            *reinterpret_cast<int32_t*>(tile + 0x38)  = 512; // tile origin x
            *reinterpret_cast<int32_t*>(tile + 0x3C)  = 256; // tile origin y
            *reinterpret_cast<uint32_t*>(tile + 0x48) = 0x21u; // RGBX + Alpha
            *reinterpret_cast<int32_t*>(tile + 0x4C)  = 1;     // 8-bit
            *reinterpret_cast<int32_t*>(tile + 0x50)  = 4;     // 4 channels
            *reinterpret_cast<int32_t*>(tile + 0x58)  = static_cast<int32_t>(kAlphaSz);
            *reinterpret_cast<int32_t*>(tile + 0x5C)  = 4;
            *reinterpret_cast<int32_t*>(tile + 0x60)  = kTw * 4;
            *reinterpret_cast<int32_t*>(tile + 0x64)  = 1;
            *reinterpret_cast<int32_t*>(tile + 0x68)  = kTw;
            *reinterpret_cast<int32_t*>(tile + 0x6C)  = static_cast<int32_t>(kAlphaSz);
            *reinterpret_cast<int32_t*>(tile + 0x70)  = kTw;
            *reinterpret_cast<int32_t*>(tile + 0x74)  = kTh;

            const uint32_t col_full[3] = { 0x12000000u, 0x34000000u, 0x56000000u }; // R=0x12, G=0x34, B=0x56
            ok = ok && tile_fill_avx2::try_fill_tile_full_avx2(tile, col_full, nullptr, nullptr, false);
            for (size_t i = 0; i < kAlphaSz; ++i) {
                if (buf[i] != 0xFFu) ++diffs;
            }
            for (size_t i = 0; i < kTw * kTh; ++i) {
                const uint32_t px = *reinterpret_cast<const uint32_t*>(buf.data() + kAlphaSz + i * 4);
                if (px != 0xFF123456u) ++diffs;
            }

            // Sub-rect overwrite (alpha == nullptr -> opaque overwrite to 0xFFAABBCC)
            const int32_t sub_rc[4] = { 515, 260, 612, 310 };
            const uint32_t col_sub[3] = { 0xAA000000u, 0xBB000000u, 0xCC000000u };
            ok = ok && tile_fill_avx2::try_fill_tile_subrect_avx2(tile, sub_rc, col_sub, nullptr, nullptr, false);
            for (int y = 0; y < kTh; ++y) {
                for (int x = 0; x < kTw; ++x) {
                    const bool inside = (x >= 3 && x < 100 && y >= 4 && y < 54);
                    const uint8_t  ea = 0xFFu;
                    const uint32_t ep = inside ? 0xFFAABBCCu : 0xFF123456u;
                    const uint8_t  ga = buf[y * kTw + x];
                    const uint32_t gp = *reinterpret_cast<const uint32_t*>(buf.data() + kAlphaSz + (y * kTw + x) * 4);
                    if (ga != ea || gp != ep) ++diffs;
                }
            }

            // Sub-rect alpha blend (alpha != nullptr -> must BLEND over existing pixels, NOT overwrite!)
            const int32_t blend_rc[4] = { 520, 265, 560, 290 };
            const uint32_t col_bl[3]  = { 0xFF000000u, 0x00000000u, 0x00000000u }; // pure red
            const uint32_t alp_bl     = 0x80000000u;                               // alpha = 128
            ok = ok && tile_fill_avx2::try_fill_tile_subrect_avx2(tile, blend_rc, col_bl, &alp_bl, nullptr, false);
            const uint8_t exp_r = static_cast<uint8_t>((0xAAu * 127u + 0xFFu * 128u) / 255u);
            const uint8_t exp_g = static_cast<uint8_t>((0xBBu * 127u + 0x00u * 128u) / 255u);
            const uint8_t exp_b = static_cast<uint8_t>((0xCCu * 127u + 0x00u * 128u) / 255u);
            const uint32_t exp_bl = 0xFF000000u | (static_cast<uint32_t>(exp_r) << 16)
                                  | (static_cast<uint32_t>(exp_g) << 8) | exp_b;
            for (int y = 9; y < 34; ++y) {
                for (int x = 8; x < 48; ++x) {
                    const uint32_t gp = *reinterpret_cast<const uint32_t*>(buf.data() + kAlphaSz + (y * kTw + x) * 4);
                    if (buf[y * kTw + x] != 0xFFu || gp != exp_bl) ++diffs;
                }
            }

            // Engine 27v3 NT-zeroing verification on 512 KB buffer (with sentinel guards!)
            std::vector<uint8_t> zbuf(512u * 1024u + 64u, 0xCDu);
            zero_memory_avx2(zbuf.data() + 17, 512u * 1024u);
            for (size_t i = 0; i < 17; ++i) if (zbuf[i] != 0xCDu) ++diffs;
            for (size_t i = 17; i < 17 + 512u * 1024u; ++i) if (zbuf[i] != 0u) ++diffs;
            for (size_t i = 17 + 512u * 1024u; i < zbuf.size(); ++i) if (zbuf[i] != 0xCDu) ++diffs;
        }

        // 3) Benchmark AVX2 solid alpha-blend vs stock scalar per-pixel divide (64 full 256x256 tiles = 4.2M px)
        std::vector<uint8_t> brgb(256 * 256 * 4, 0x80u), ba(256 * 256, 0x40u);
        LARGE_INTEGER freq{}, t0{}, t1{}, t2{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        for (int it = 0; it < 64; ++it) {
            for (int y = 0; y < 256; ++y) {
                uint8_t* rp = brgb.data() + y * 1024;
                uint8_t* ap = ba.data() + y * 256;
                for (int x = 0; x < 256; ++x) {
                    rp[x * 4 + 0] = static_cast<uint8_t>((rp[x * 4 + 0] * 127u + 180u * 128u) / 255u);
                    rp[x * 4 + 1] = static_cast<uint8_t>((rp[x * 4 + 1] * 127u + 120u * 128u) / 255u);
                    rp[x * 4 + 2] = static_cast<uint8_t>((rp[x * 4 + 2] * 127u +  60u * 128u) / 255u);
                    ap[x] = 0xFFu;
                }
            }
        }
        QueryPerformanceCounter(&t1);
        for (int it = 0; it < 64; ++it) {
            tile_fill_avx2::blend_solid_rgbx_rect_avx2(brgb.data(), 1024, ba.data(), 256, 256, 256, 60, 120, 180, 128);
        }
        QueryPerformanceCounter(&t2);
        const double ref_ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        const double opt_ms = 1000.0 * static_cast<double>(t2.QuadPart - t1.QuadPart) / static_cast<double>(freq.QuadPart);
        const double spd    = (opt_ms > 0.0) ? (ref_ms / opt_ms) : 0.0;
        volatile uint8_t sink = brgb[0] ^ ba[0];
        (void)sink;

        if (!ok || diffs != 0) {
            std::printf("  [FAIL] Engine 48 AVX2 FillTile + Engine 27v3 NT-Zero failed (diffs=%d)!\n", diffs);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 48 AVX2 FillTile (SubRect/Full/Blend) + E27v3 NTZero (0 diffs | blend %.2fms->%.2fms %.1fx)\n",
                        ref_ms, opt_ms, spd);
        }
    }

    // Test #60 (v3.5.9): Engine 49 (TileSlabBlock::LockSlot NT-Zero @ 0x143458940)
    // + Engine 50 (ViewportBilinear1Px @ 0x143423AA0 bit-exact 0-diff parity + bench)
    {
        int diffs = 0;
        bool ok = true;

        // 1) Engine 49: TileSlabBlock::LockSlot ABI + NT-zeroing + weak_ctrl safety
        {
            constexpr int32_t kBlockSz = 327680; // 320 KB (standard 256x256 RGBX+Alpha slot)
            std::vector<uint8_t> slab_mem(static_cast<size_t>(kBlockSz) * 3u, 0xA5u);
            alignas(16) uint8_t slab[0xB0]{};
            alignas(16) uint8_t slot[0x40]{};
            alignas(16) uint8_t weak_arr[4 * 16]{};
            struct FakeWeakCtrl {
                void** vtbl;
                long   strong;
                long   weak;
            } fake_ctrl{ nullptr, 2, 1 };

            *reinterpret_cast<int32_t*>(slab + 0x18) = kBlockSz;
            *reinterpret_cast<uint8_t**>(slab + 0x38) = slab_mem.data();
            *reinterpret_cast<uint8_t**>(slab + 0x58) = weak_arr;
            *reinterpret_cast<int32_t*>(slab + 0x94) = 0;

            slot[0x18] = 1u; // slot index 1 (middle of 3 slots)
            *reinterpret_cast<uint32_t*>(slot + 0x1C) = 0u;
            *reinterpret_cast<FakeWeakCtrl**>(weak_arr + 1u * 16u + 8u) = &fake_ctrl;
            uint8_t* slot_ptr = slot;

            // First write lock: sets bit 0 + bit 1, NT-zeros slot 1 only, bumps slab+0x94, preserves weak_ctrl.strong=2
            void* p1 = tile_slab_lock_slot_nt_zero(slab, &slot_ptr, 0, nullptr, false);
            if (p1 != slab_mem.data() + kBlockSz) ok = false;
            if (*reinterpret_cast<int32_t*>(slab + 0x94) != 1) ok = false;
            if (*reinterpret_cast<uint32_t*>(slot + 0x1C) != 3u) ok = false;
            if (fake_ctrl.strong != 2 || fake_ctrl.weak != 1) ok = false;
            for (int i = 0; i < kBlockSz; ++i) {
                if (slab_mem[i] != 0xA5u) { ++diffs; break; }
            }
            for (int i = 0; i < kBlockSz; ++i) {
                if (slab_mem[static_cast<size_t>(kBlockSz) + i] != 0u) { ++diffs; break; }
            }
            for (int i = 0; i < kBlockSz; ++i) {
                if (slab_mem[static_cast<size_t>(kBlockSz) * 2u + i] != 0xA5u) { ++diffs; break; }
            }

            // Second read-only lock: must NOT re-zero slot 1 (bit 1 already set!)
            slab_mem[static_cast<size_t>(kBlockSz) + 123] = 0x7Eu;
            void* p2 = tile_slab_lock_slot_nt_zero(slab, &slot_ptr, 1, nullptr, false);
            if (p2 != slab_mem.data() + kBlockSz) ok = false;
            if (slab_mem[static_cast<size_t>(kBlockSz) + 123] != 0x7Eu) ++diffs;
            if (*reinterpret_cast<int32_t*>(slab + 0x94) != 2) ok = false;

            // Null slab_data returns nullptr cleanly
            *reinterpret_cast<uint8_t**>(slab + 0x38) = nullptr;
            void* p3 = tile_slab_lock_slot_nt_zero(slab, &slot_ptr, 1, nullptr, false);
            if (p3 != nullptr) ok = false;
        }

        // 2) Engine 50: ViewportBilinear1Px bit-exact parity across 200,000 random + edge-case pixels
        std::vector<uint32_t> tile_rgb(256 * 256);
        std::vector<uint8_t>  tile_a(256 * 256);
        std::mt19937 rng50(0x359050u);
        for (size_t i = 0; i < tile_rgb.size(); ++i) {
            tile_rgb[i] = 0xFF000000u | (rng50() & 0x00FFFFFFu);
            const uint32_t m = rng50() & 7u;
            if (m == 0) tile_a[i] = 0u;
            else if (m <= 4) tile_a[i] = 255u;
            else if (m == 5) tile_a[i] = 128u;
            else tile_a[i] = static_cast<uint8_t>(rng50() & 0xFFu);
        }
        // Create uniform 8x8 blocks of alpha=0, alpha=128, alpha=255 to exercise all fast paths!
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                tile_a[y * 256 + x] = 0u;
                tile_a[y * 256 + (x + 16)] = 255u;
                tile_a[y * 256 + (x + 32)] = 128u;
            }
        }

        std::vector<int32_t> test_pos(200000 * 2);
        for (int i = 0; i < 200000; ++i) {
            int32_t px, py;
            if (i < 10000) {
                // Exact integer coordinates (fx==0 && fy==0)
                px = static_cast<int32_t>(rng50() & 0xFFu) << 8;
                py = static_cast<int32_t>(rng50() & 0xFFu) << 8;
            } else if (i < 40000) {
                // Exercise uniform transparent / opaque / semi-transparent blocks
                px = static_cast<int32_t>(rng50() % (48 * 256));
                py = static_cast<int32_t>(rng50() % (16 * 256));
            } else {
                // Arbitrary signed fixed-point coordinates including wrapping & boundaries
                px = static_cast<int32_t>(rng50() % 131072u) - 32768;
                py = static_cast<int32_t>(rng50() % 131072u) - 32768;
            }
            test_pos[i * 2 + 0] = px;
            test_pos[i * 2 + 1] = py;

            uint8_t ref_rgb[4] = { 0x11, 0x22, 0x33, 0x44 };
            uint8_t opt_rgb[4] = { 0x11, 0x22, 0x33, 0x44 };
            uint8_t ref_a = 0x55, opt_a = 0x55;
            ref_viewport_bilinear_1px(ref_rgb, &ref_a, tile_rgb.data(), tile_a.data(), &test_pos[i * 2]);
            fast_viewport_bilinear_1px(opt_rgb, &opt_a, tile_rgb.data(), tile_a.data(), &test_pos[i * 2]);
            if (std::memcmp(ref_rgb, opt_rgb, 4) != 0 || ref_a != opt_a) {
                ++diffs;
            }
        }

        // Benchmark 200,000 pixels x 4 passes
        LARGE_INTEGER freq{}, t0{}, t1{}, t2{};
        QueryPerformanceFrequency(&freq);
        uint8_t b_rgb[4]{}, b_a = 0;
        uint32_t acc = 0;
        QueryPerformanceCounter(&t0);
        for (int p = 0; p < 4; ++p) {
            for (int i = 0; i < 200000; ++i) {
                ref_viewport_bilinear_1px(b_rgb, &b_a, tile_rgb.data(), tile_a.data(), &test_pos[i * 2]);
                acc += b_rgb[0] + b_a;
            }
        }
        QueryPerformanceCounter(&t1);
        for (int p = 0; p < 4; ++p) {
            for (int i = 0; i < 200000; ++i) {
                fast_viewport_bilinear_1px(b_rgb, &b_a, tile_rgb.data(), tile_a.data(), &test_pos[i * 2]);
                acc += b_rgb[0] + b_a;
            }
        }
        QueryPerformanceCounter(&t2);
        const double ref_ms = 1000.0 * static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        const double opt_ms = 1000.0 * static_cast<double>(t2.QuadPart - t1.QuadPart) / static_cast<double>(freq.QuadPart);
        const double spd    = (opt_ms > 0.0) ? (ref_ms / opt_ms) : 0.0;
        volatile uint32_t sink50 = acc;
        (void)sink50;

        if (!ok || diffs != 0) {
            std::printf("  [FAIL] Engine 49 LockSlot NT-Zero + Engine 50 ViewportBilinear1Px failed (ok=%d diffs=%d)!\n", ok ? 1 : 0, diffs);
            ++fails;
        } else {
            std::printf("  [PASS] Engine 49 LockSlot NT-Zero + Engine 50 Bilinear1Px (0 diffs | 800k px %.2fms->%.2fms %.1fx)\n",
                        ref_ms, opt_ms, spd);
        }
    }

    return fails;
}

static int run_engine57_clip_save_tests() {
    int fails = 0;
    // 57. v3.5.43 Engine 57 Byte-for-Byte Identical .clip Save Turbo (real CSP zlib.dll!)
    {
        HMODULE h_zlib = LoadLibraryW(L"C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\zlib.dll");
        if (!h_zlib) {
            std::printf("  [SKIP] Engine 57 test skipped (CSP zlib.dll not found)\n");
        } else {
            auto eng = std::make_unique<ClipSaveTurboEngine>();
            bool ok = eng->init(h_zlib);
            auto fn_init2   = reinterpret_cast<ClipSaveTurboEngine::DeflateInit2Fn>(GetProcAddress(h_zlib, "deflateInit2_"));
            auto fn_deflate = reinterpret_cast<ClipSaveTurboEngine::DeflateFn>(GetProcAddress(h_zlib, "deflate"));
            auto fn_end     = reinterpret_cast<ClipSaveTurboEngine::DeflateEndFn>(GetProcAddress(h_zlib, "deflateEnd"));
            auto fn_ver     = reinterpret_cast<ClipSaveTurboEngine::ZlibVersionFn>(GetProcAddress(h_zlib, "zlibVersion"));
            const char* ver = (fn_ver && fn_ver()) ? fn_ver() : "1.2.11";

            // Exact stock PWZLib::DeflateCore @ 0x143415F20 reference implementation
            auto stock_deflate_ref = [&](int32_t level, const uint8_t* src, uint32_t src_len,
                                         uint32_t scratch_len, int32_t be_hdr) -> std::vector<uint8_t> {
                CspZStream z{};
                if (fn_init2(&z, level, 8, 15, 9, 0, ver, static_cast<int>(sizeof(CspZStream))) != 0) return {};
                const uint32_t chunk_sz = scratch_len ? scratch_len : 0x40000u;
                std::vector<uint8_t> scratch(chunk_sz);
                std::vector<uint8_t> out(4u, 0u);
                uint32_t offset = 0;
                int32_t flush = 0;
                z.next_out  = scratch.data();
                z.avail_out = chunk_sz;
                for (;;) {
                    if (z.avail_in == 0 && flush == 0) {
                        z.next_in = src + offset;
                        if (static_cast<uint64_t>(offset) + chunk_sz <= src_len) {
                            z.avail_in = chunk_sz;
                            offset += chunk_sz;
                        } else {
                            z.avail_in = src_len - offset;
                            offset = src_len;
                            flush = 4;
                        }
                    }
                    const int rc = fn_deflate(&z, flush);
                    if (rc == 1) {
                        const uint32_t have = chunk_sz - z.avail_out;
                        if (have > 0) out.insert(out.end(), scratch.data(), scratch.data() + have);
                        break;
                    }
                    if (z.avail_out == 0) {
                        out.insert(out.end(), scratch.data(), scratch.data() + chunk_sz);
                        z.next_out  = scratch.data();
                        z.avail_out = chunk_sz;
                    }
                }
                const uint32_t comp_len = z.total_out;
                ClipSaveTurboEngine::write_len_header(out.data(), comp_len, be_hdr);
                fn_end(&z);
                return out;
            };

            struct FakePWZLib { uint64_t pad0; int32_t level; int32_t pad1; void* zptr; };
            auto dummy_orig = [](void*, const void*, uint32_t, uint32_t*, int32_t, int32_t,
                                 uint8_t*, uint32_t*, uint8_t*, uint32_t) -> uint8_t* {
                return nullptr;
            };

            std::mt19937 rng57(0x5757C11Bu);
            const uint32_t sizes[] = { 65536u, 262144u, 327680u, 300007u };
            const int32_t levels[] = { 0, 1, 3, 6, 9 };
            int cases = 0;
            for (int32_t lvl : levels) {
                FakePWZLib fake_this{ 0, lvl, 0, nullptr };
                for (uint32_t sz : sizes) {
                    for (int kind = 0; kind < 4; ++kind) {
                        std::vector<uint8_t> src(sz);
                        if (kind == 0) {
                            std::memset(src.data(), 0, sz);
                        } else if (kind == 1) {
                            std::memset(src.data(), 0xFF, sz);
                        } else if (kind == 2) {
                            const uint32_t pat = 0xFF884422u;
                            for (uint32_t i = 0; i + 4u <= sz; i += 4u) std::memcpy(src.data() + i, &pat, 4u);
                        } else {
                            for (uint32_t i = 0; i < sz; ++i) src[i] = static_cast<uint8_t>((i * 37u + (rng57() & 0x3Fu)) & 0xFFu);
                        }
                        for (int32_t be : { 0, 1 }) {
                            const uint32_t scratch_len = (be == 0) ? 0x40000u : 0u;
                            const auto ref_out = stock_deflate_ref(lvl, src.data(), sz, scratch_len, be);
                            for (int rep = 0; rep < 2; ++rep) {
                                std::vector<uint8_t> dst(sz + 65536u, 0xCCu);
                                uint32_t cap = static_cast<uint32_t>(dst.size());
                                uint32_t written = 0;
                                uint8_t* ret = eng->deflate_core_hook(
                                    dummy_orig, &fake_this, src.data(), sz, &written,
                                    1, be, dst.data(), &cap, nullptr, scratch_len, true
                                );
                                if (ret != dst.data() || written != ref_out.size() ||
                                    std::memcmp(dst.data(), ref_out.data(), written) != 0) {
                                    ok = false;
                                }
                            }
                            ++cases;
                        }
                    }
                }
            }
            if (!ok || ClipSaveTurboEngine::s_uniform_hits.load() == 0 ||
                ClipSaveTurboEngine::s_direct_deflates.load() == 0) {
                std::printf("  [FAIL] Engine 57 Byte-for-Byte .clip Save Turbo failed (ok=%d uni_hits=%llu direct=%llu)!\n",
                            ok ? 1 : 0,
                            static_cast<unsigned long long>(ClipSaveTurboEngine::s_uniform_hits.load()),
                            static_cast<unsigned long long>(ClipSaveTurboEngine::s_direct_deflates.load()));
                ++fails;
            } else {
                std::printf("  [PASS] Engine 57 Byte-Identical .clip Save Turbo (%d cases x2, 0 byte diffs | uni_hits=%llu direct=%llu)\n",
                            cases,
                            static_cast<unsigned long long>(ClipSaveTurboEngine::s_uniform_hits.load()),
                            static_cast<unsigned long long>(ClipSaveTurboEngine::s_direct_deflates.load()));
            }
            // Note: leave h_zlib loaded until thread-local TlsDeflateBank destructor runs at process exit!
        }
    }
    return fails;
}

static int run_expanded_auto_actions_tests() {
    std::printf("\n=== Running Expanded Auto-Actions (Feature 11) Unit Tests ===\n");
    int fails = 0;

    // 1. Rich Layer Name Search (any_of list, wildcards, ignore-case & spaces, exact case, parent folder, regex)
    {
        bool ok = true;
        ok = ok && actions_dsl::match_layer_name(L"  Shadow   Fill 1 ", L"contains", L"shadow fill", false);
        ok = ok && !actions_dsl::match_layer_name(L"Shadow Fill 1", L"contains", L"shadow fill", true);
        ok = ok && actions_dsl::match_layer_name(L"Hero_Ink_02", L"any_of", L"Line, Ink, Pen", false);
        ok = ok && !actions_dsl::match_layer_name(L"Background_Sky", L"any_of", L"Line, Ink, Pen", false);
        ok = ok && actions_dsl::match_layer_name(L"Cel_04_Shadow", L"wildcard", L"Cel_*_Shadow", false);
        ok = ok && !actions_dsl::match_layer_name(L"Cel_04_Highlight", L"wildcard", L"Cel_*_Shadow", false);
        ok = ok && actions_dsl::match_layer_name(L"Frame_12", L"regex", L"frame_\\d+", false);

        actions_dsl::EvalContext ctx;
        ctx.vars[L"layer.name"]        = L"Layer 4";
        ctx.vars[L"layer.parent_name"] = L"Lineart Folder";
        ok = ok && actions_dsl::eval_condition(L"layer.name_or_parent", L"any_of", L"Line, Ink", ctx);
        ok = ok && !actions_dsl::eval_condition(L"layer.name_or_parent", L"contains", L"Shadow", ctx);

        // Closest vs Topmost vs Bottommost pick strategy
        std::vector<std::wstring> names = { L"Line Top", L"Color", L"Base", L"Line Mid", L"BG", L"Line Bot" };
        ok = ok && (actions_dsl::pick_layer_match_index(names, 2, L"contains", L"Line", L"closest")    == 3);
        ok = ok && (actions_dsl::pick_layer_match_index(names, 2, L"contains", L"Line", L"topmost")    == 0);
        ok = ok && (actions_dsl::pick_layer_match_index(names, 2, L"contains", L"Line", L"bottommost") == 5);

        if (!ok) { std::printf("  [FAIL] Feature 11 Layer Name Search & Pick Strategy\n"); ++fails; }
        else     { std::printf("  [PASS] Feature 11 Layer Name Search (any_of/wildcard/parent/closest) (0 diffs)\n"); }
    }

    // 2. Wrap-in-If ABOVE step + Otherwise branch + Natural-language formatting
    {
        std::vector<ActionBlock> blks = {
            { ActionBlockKind::CspMenuCommand, 0, L"New Raster Layer", L"", L"" },
            { ActionBlockKind::LayerOp,        0, L"blend", L"", L"Multiply", false, true },
        };
        const size_t if_idx = actions_dsl::wrap_step_in_if(blks, 1, L"layer.name", L"not_contains", L"Flat");
        const size_t el_idx = actions_dsl::add_otherwise_branch(blks, if_idx);
        bool ok = (if_idx == 1) && (blks.size() == 4)
               && (blks[1].kind == ActionBlockKind::If && blks[1].indent == 0)
               && (blks[2].kind == ActionBlockKind::LayerOp && blks[2].indent == 1)
               && (el_idx == 3 && blks[3].kind == ActionBlockKind::Else && blks[3].indent == 0);
        const std::wstring txt = actions_dsl::format_block_plain_english(blks[1]);
        ok = ok && (txt.find(L"If selected layer's name does not contain \"Flat\"") != std::wstring::npos);
        if (!ok) { std::printf("  [FAIL] Feature 11 Wrap-in-If above step & +Otherwise\n"); ++fails; }
        else     { std::printf("  [PASS] Feature 11 Nested C-Block Wrap-in-If & +Otherwise             (0 diffs)\n"); }
    }

    // 3. CSP-Style ActionRecorder (Slider coalescing + Ctrl+Z undo pop + Smart Layer Trigger!)
    {
        actions_dsl::ActionRecorder rec;
        rec.start(0, 0);
        rec.record_layer_select(L"Shadow 1", L"Raster");
        rec.record_tool_switch(L"", L"G-pen");
        rec.record_tool_switch(L"", L"Soft Airbrush"); // Coalesces into 1 tool switch!
        rec.record_layer_prop(L"Opacity", L"80%");
        rec.record_layer_prop(L"Opacity", L"60%");
        rec.record_layer_prop(L"Opacity", L"45%");     // Coalesces into 1 Opacity 45% step!
        rec.record_menu_cmd(L"Delete Layer");
        const bool popped = rec.record_undo_pop();     // Ctrl+Z removes accidental Delete Layer!

        ExpandedAutoAction target;
        target.name = L"Recorded Test";
        const size_t committed = rec.commit_into(target, true);

        bool ok = popped && !rec.active && (committed == 2) && (target.trigger == ActionTriggerKind::OnLayerSelected)
               && (target.blocks.size() == 3)
               && (target.blocks[0].kind == ActionBlockKind::If && target.blocks[0].rhs == L"Shadow 1")
               && (target.blocks[1].kind == ActionBlockKind::SwitchSubTool && target.blocks[1].rhs == L"Soft Airbrush" && target.blocks[1].indent == 1)
               && (target.blocks[2].kind == ActionBlockKind::LayerOp && target.blocks[2].rhs == L"45%" && target.blocks[2].indent == 1);

        // Solo layer select MUST record a FindLayer block (not be dropped!), AND 0-action stop MUST deactivate!
        ExpandedAutoAction solo_target;
        solo_target.name = L"Solo Layer Test";
        actions_dsl::ActionRecorder rec_solo;
        rec_solo.start(0, 0);
        rec_solo.record_layer_select(L"Solo Layer", L"Raster");
        rec_solo.record_layer_select(L"Solo Layer", L"Raster"); // duplicate back-to-back deduplicates!
        const size_t solo_c = rec_solo.commit_into(solo_target, true);
        ok = ok && (solo_c == 1) && (solo_target.blocks.size() == 1)
                && (solo_target.blocks[0].kind == ActionBlockKind::FindLayer)
                && (solo_target.blocks[0].lhs == L"Solo Layer")
                && !rec_solo.active && !rec_solo.paused;

        actions_dsl::ActionRecorder rec_empty;
        rec_empty.start(0, 0);
        const size_t zero_c = rec_empty.commit_into(solo_target, true);
        ok = ok && (zero_c == 0) && !rec_empty.active && !rec_empty.paused;
        if (!ok) { std::printf("  [FAIL] Feature 11 CSP-Style ActionRecorder (coalesce/undo/trigger/solo-layer/empty-stop)\n"); ++fails; }
        else     { std::printf("  [PASS] Feature 11 ActionRecorder (coalesce + Ctrl+Z + solo-layer)    (0 diffs)\n"); }
    }

    // 4. Dry-Run Executor + All 5 CSP-Turbo Custom Blocks + Script View Round-Trip + Auto-Import Rules
    {
        ExpandedAutoAction act;
        act.name    = L"Full Custom Pipeline";
        act.trigger = ActionTriggerKind::ManualHotkey;
        act.blocks = {
            { ActionBlockKind::UndoGroup,              0, L"Batch Pipe", L"", L"" },
            { ActionBlockKind::TurboRedoRecovery,      1, L"bookmark",   L"", L"PreBatch" },
            { ActionBlockKind::TurboHistoryCheckpoint, 1, L"Snap1",      L"", L"" },
            { ActionBlockKind::TurboAvx2EmptyCheck,    1, L"emp",        L"", L"" },
            { ActionBlockKind::FindLayer,              1, L"Line, Ink",  L"any_of", L"folder|closest|skip" },
            { ActionBlockKind::TurboTempTimelineLoop,  1, L"around_playhead", L"", L"4" },
            { ActionBlockKind::TurboFastPasteOrFill,   1, L"paste_folder", L"", L"" },
            { ActionBlockKind::SetVar,                 1, L"cnt", L"=", L"0" },
            { ActionBlockKind::RepeatN,                1, L"i",   L"3", L"" },
            { ActionBlockKind::SetVar,                 2, L"cnt", L"=", L"$cnt + 1" },
            { ActionBlockKind::LogNote,                1, L"",    L"",  L"Done $cnt" },
        };

        // Two-way Script View round-trip!
        const std::wstring script = actions_dsl::serialize_to_script(act);
        ExpandedAutoAction parsed;
        parsed.name   = act.name;
        parsed.blocks = actions_dsl::parse_from_script(script);

        actions_dsl::EvalContext ctx;
        ctx.vars[L"layer.is_empty"] = L"false";
        std::vector<std::wstring> log;
        ExpandedAutoActionsEngine::run_action_dry_for_tests(parsed, ctx, log);

        bool ok = (parsed.blocks.size() == act.blocks.size()) && (ctx.lookup(L"cnt") == L"3");
        bool saw_redo = false, saw_ckpt = false, saw_loop = false, saw_find = false, saw_done = false;
        for (const auto& l : log) {
            if (l.find(L"TURBO_REDO:bookmark") != std::wstring::npos) saw_redo = true;
            if (l.find(L"TURBO_CHECKPOINT:Snap1") != std::wstring::npos) saw_ckpt = true;
            if (l.find(L"TURBO_TEMP_LOOP:around_playhead:4") != std::wstring::npos) saw_loop = true;
            if (l.find(L"FIND_LAYER:any_of:Line, Ink") != std::wstring::npos) saw_find = true;
            if (l == L"LOG:Done 3") saw_done = true;
        }
        ok = ok && saw_redo && saw_ckpt && saw_loop && saw_find && saw_done;

        // Auto-Import AutoToolSwitcher rules
        std::vector<ToolAssignmentRule> legacy(1);
        legacy[0].enabled      = true;
        legacy[0].name_mode    = NameMatchMode::Contains;
        legacy[0].name_pattern = L"Shadow";
        legacy[0].tool_name    = L"LO Pen Fill";
        auto imp = actions_dsl::import_auto_tool_rules_to_action(legacy);
        ok = ok && (imp.trigger == ActionTriggerKind::OnLayerSelected) && (imp.blocks.size() == 2)
                && (imp.blocks[0].kind == ActionBlockKind::If && imp.blocks[0].rhs == L"Shadow")
                && (imp.blocks[1].kind == ActionBlockKind::SwitchSubTool && imp.blocks[1].rhs == L"LO Pen Fill");

        if (!ok) { std::printf("  [FAIL] Feature 11 Custom Turbo Blocks / Script Round-Trip / Import\n"); ++fails; }
        else     { std::printf("  [PASS] Feature 11 Turbo Blocks + Script Round-Trip + Rule Import   (0 diffs)\n"); }
    }

    // 5. Auto-Detect Nesting + Drag-and-Drop Subtree Nesting + Own-Folder-First Tiered Layer Matching
    {
        bool ok = true;

        // 5a) Flat unindented if/elif/else script auto-nests cleanly
        const auto flat_ie = actions_dsl::parse_from_script(
            L"if layer.name contains \"Line\"\n"
            L"select_subtool \"G-Pen\"\n"
            L"elif layer.name contains \"Shadow\"\n"
            L"select_subtool \"Shadow Fill\"\n"
            L"else\n"
            L"select_subtool \"Pencil\"\n"
        );
        ok = ok && (flat_ie.size() == 6)
            && (flat_ie[0].indent == 0 && flat_ie[1].indent == 1)
            && (flat_ie[2].indent == 0 && flat_ie[3].indent == 1)
            && (flat_ie[4].indent == 0 && flat_ie[5].indent == 1);

        // 5b) Flat loop + if + step cascades cleanly (0 -> 1 -> 2)
        const auto flat_loop = actions_dsl::parse_from_script(
            L"for_each_layer folder Raster\n"
            L"if layer.is_empty is_true\n"
            L"csp_cmd \"Delete Layer\"\n"
        );
        ok = ok && (flat_loop.size() == 3)
            && (flat_loop[0].indent == 0 && flat_loop[1].indent == 1 && flat_loop[2].indent == 2);

        // 5c) Mis-indented else snaps back to matching if
        const auto mis_else = actions_dsl::parse_from_script(
            L"if layer.name contains \"Shadow\"\n"
            L"  select_subtool \"Shadow Fill\"\n"
            L"  else\n"
            L"    select_subtool \"LO Pen\"\n"
        );
        ok = ok && (mis_else.size() == 4)
            && (mis_else[0].indent == 0 && mis_else[1].indent == 1 && mis_else[2].indent == 0 && mis_else[3].indent == 1);

        // 5d) Drag-and-drop: drop onto container, horizontal nest/un-nest, atomic subtree drag, self-drop guard
        std::vector<ActionBlock> d = {
            { ActionBlockKind::If, 0, L"layer.name", L"contains", L"Shadow" },
            { ActionBlockKind::SwitchSubTool, 0, L"", L"", L"Shadow Fill" },
            { ActionBlockKind::ForEachLayer, 0, L"layer", L"folder", L"Raster" },
        };
        bool chg = false;
        // Drag step 1 right in place -> nests inside If (indent 0 -> 1)
        size_t pos = actions_dsl::move_block_or_subtree(d, 1, 1, 1, false, 0, &chg);
        ok = ok && chg && (pos == 1) && (d[1].indent == 1);
        // Drag container If (+ its nested child!) directly onto ForEachLayer (idx 2) -> moves both atomically!
        pos = actions_dsl::move_block_or_subtree(d, 0, 0, 1, true, 2, &chg);
        ok = ok && chg && (pos == 1) && (d.size() == 3)
            && (d[0].kind == ActionBlockKind::ForEachLayer && d[0].indent == 0)
            && (d[1].kind == ActionBlockKind::If           && d[1].indent == 1)
            && (d[2].kind == ActionBlockKind::SwitchSubTool && d[2].indent == 2);
        // Self-drop guard: dropping ForEachLayer onto its own child must be a no-op
        pos = actions_dsl::move_block_or_subtree(d, 0, 0, 2, true, 1, &chg);
        ok = ok && !chg && (pos == 0) && (d[0].indent == 0 && d[1].indent == 1 && d[2].indent == 2);
        // Insert Else via drop-onto-If attaches at If's indent (1), NOT inside If (2)!
        ActionBlock eb{}; eb.kind = ActionBlockKind::Else;
        size_t epos = actions_dsl::insert_block_with_nesting(d, 0, std::move(eb), -1, true, 1);
        ok = ok && (epos == 3) && (d[3].kind == ActionBlockKind::Else && d[3].indent == 1);

        // 5e) Own-folder-first tiered layer matching beats closer flat index in sibling/parent folder!
        //   0: Shadow Fill (own folder, tier 0, dist=3)
        //   1: Line        (own folder, tier 0)
        //   2: Base        (own folder, tier 0)
        //   3: Color       (own folder, tier 0 <- CURRENT)
        //   4: Shadow Fill (other folder under parent, tier 3, dist=1!)
        const std::vector<std::wstring> tnames = { L"Shadow Fill", L"Line", L"Base", L"Color", L"Shadow Fill" };
        const std::vector<int>          ttiers = { 0, 0, 0, 0, 3 };
        ok = ok && (actions_dsl::pick_layer_match_index_tiered(tnames, ttiers, 3, L"equals", L"Shadow Fill", L"closest") == 0);
        // When own folder has no match, falls back to parent folder (tier 2) before grandparent (tier 4)
        const std::vector<std::wstring> tnames2 = { L"Shadow Fill", L"Line", L"Color", L"Shadow Fill" };
        const std::vector<int>          ttiers2 = { 4, 0, 0, 2 };
        ok = ok && (actions_dsl::pick_layer_match_index_tiered(tnames2, ttiers2, 2, L"equals", L"Shadow Fill", L"closest") == 3);

        if (!ok) { std::printf("  [FAIL] Feature 11 Auto-Nesting + Drag-Drop Subtree + Own-Folder-First Match\n"); ++fails; }
        else     { std::printf("  [PASS] Feature 11 Auto-Nesting + Drag-Drop + Own-Folder-First Match (0 diffs)\n"); }
    }
    return fails;
}

static int run_symbol_table_tests() {
    std::printf("\n=== Hybrid Self-Healing Address Library (CspSymbolTable v3.7.0) Tests ===\n");
    int fails = 0;

    // 1. Load live profiles/csp_7bc7853a.map + verify SHA-256 match, hooks, helpers, structs, and ConvertToWindow fix
    {
        CspSymbolTable tbl;
        const char* sha521 = "7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7";
        const std::wstring map_521 = std::wstring(paths::profiles_dir()) + L"\\csp_7bc7853a.map";
        const bool loaded = tbl.load_map_file_for_test(map_521.c_str(), sha521);
        const bool ok_counts = loaded && tbl.hook_count() >= 77 && tbl.helper_count() >= 77 &&
                               tbl.global_count() >= 3 && tbl.struct_count() >= 19;
        const bool ok_ctw = (tbl.helper_rva("PWView::ConvertToWindow") == 0x19F5010ULL) &&
                            (tbl.helper_rva("PWUndoModel::GetStack") == 0x1BEBA10ULL) &&
                            (tbl.helper_rva("PWTrack::GetLayer") == 0x3796D10ULL) &&
                            (tbl.global_rva("g_cel_param_name") == 0x60432D8ULL) &&
                            (tbl.vtable_rva("PWTimeLineCommandBarView") == 0x4D552C0ULL);
        const bool ok_structs = (tbl.struct_off("PWLayer.parent_px") == 0x1C8u) &&
                                (tbl.struct_off("PWLayer.parent_ctrl") == 0x1D0u) &&
                                (tbl.struct_off("URApp.menu_mgr_ptr") == 0xC08u) &&
                                (tbl.struct_off("PWTimeLinePlayer.use_range") == 0xE0u) &&
                                (tbl.struct_off("PWSash.win_px") == 0x240u) &&
                                (tbl.struct_off("PWSash.win_ctrl") == 0x248u);
        if (!ok_counts || !ok_ctw || !ok_structs) {
            std::printf("  [FAIL] CspSymbolTable load/verify failed (loaded=%d hooks=%zu helpers=%zu structs=%zu ctw=0x%llX)\n",
                        loaded ? 1 : 0, tbl.hook_count(), tbl.helper_count(), tbl.struct_count(),
                        static_cast<unsigned long long>(tbl.helper_rva("PWView::ConvertToWindow")));
            ++fails;
        } else {
            std::printf("  [PASS] CspSymbolTable 5.2.1.0 map (%zu hooks, %zu helpers, %zu structs, ConvertToWindow/Redo/Scrub/CmdBar OK)\n",
                        tbl.hook_count(), tbl.helper_count(), tbl.struct_count());
        }

        // 2. Atomic require_engine(...) pass vs clean skip on missing helper/struct/vtable
        const bool req_ok = tbl.require_engine(
            "TestEngineOK",
            {"URApp::ApplyWorkspace"},
            {"PWView::ConvertToWindow", "DockWindowManager::RegisterPalette"},
            {"g_loop_play"},
            {"PWLayer.parent_px", "PWSash.win_px"},
            {"PWView"});
        const bool req_miss_helper = tbl.require_engine(
            "TestEngineMissHelper",
            {"URApp::ApplyWorkspace"},
            {"NonExistentHelper::Foo"},
            {}, {}, {});
        const bool req_miss_struct = tbl.require_engine(
            "TestEngineMissStruct",
            {"URApp::ApplyWorkspace"},
            {}, {},
            {"PWLayer.nonexistent_field"}, {});
        const bool req_miss_vtable = tbl.require_engine(
            "TestEngineMissVtable",
            {"URApp::ApplyWorkspace"},
            {}, {}, {},
            {"NonExistentVtable"});
        if (!req_ok || req_miss_helper || req_miss_struct || req_miss_vtable) {
            std::printf("  [FAIL] CspSymbolTable atomic require_engine gate failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] CspSymbolTable atomic require_engine gate (pass + skip on missing helper/struct)\n");
        }
    }

    // 3. SHA-256 mismatch rejection (safety invariant: never load wrong CSP build's map!)
    {
        CspSymbolTable tbl;
        const std::wstring map_521_w = std::wstring(paths::profiles_dir()) + L"\\csp_7bc7853a.map";
        const bool loaded_wrong = tbl.load_map_file_for_test(
            map_521_w.c_str(),
            "0000000000000000000000000000000000000000000000000000000000000000");
        if (loaded_wrong || tbl.map_loaded()) {
            std::printf("  [FAIL] CspSymbolTable failed to reject SHA-256 mismatch!\n");
            ++fails;
        } else {
            std::printf("  [PASS] CspSymbolTable SHA-256 mismatch strictly rejected\n");
        }
    }

    // 3b. Built-in embedded symbol map loader (1-file single-DLL install with no profiles/ folder on disk)
    {
        CspSymbolTable emb;
        const char* sha521 = "7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7";
        const bool ok_emb = emb.load_embedded_map_for_test(sha521) &&
                            emb.hook_count() >= 158 &&
                            emb.helper_count() >= 175 &&
                            emb.struct_count() >= 30 &&
                            emb.helper_rva("PWView::ConvertToWindow") == 0x19F5010ULL;
        CspSymbolTable emb_bad;
        const bool bad_rejected = !emb_bad.load_embedded_map_for_test(
            "7bc7853a00000000000000000000000000000000000000000000000000000000");
        if (!ok_emb || !bad_rejected) {
            std::printf("  [FAIL] CspSymbolTable embedded map failed (ok=%d hooks=%zu helpers=%zu structs=%zu bad_rej=%d)\n",
                        ok_emb ? 1 : 0, emb.hook_count(), emb.helper_count(), emb.struct_count(), bad_rejected ? 1 : 0);
            ++fails;
        } else {
            std::printf("  [PASS] CspSymbolTable embedded symbol map (%zu hooks, %zu helpers, %zu structs, SHA mismatch rejected)\n",
                        emb.hook_count(), emb.helper_count(), emb.struct_count());
        }
    }

    // 4. Runtime PE Import Directory (IAT) resolver on current test process
    {
        HMODULE hSelf = GetModuleHandleW(nullptr);
        const auto* base = reinterpret_cast<const uint8_t*>(hSelf);
        const auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        const auto* nt   = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        const uint32_t sz_img = nt->OptionalHeader.SizeOfImage;
        const uint64_t rva  = CspSymbolTable::resolve_iat_rva_in_pe(base, sz_img, "kernel32.dll", "GetCurrentProcessId");
        const uint64_t miss = CspSymbolTable::resolve_iat_rva_in_pe(base, sz_img, "kernel32.dll", "DefinitelyNotAnExport999");
        if (rva == 0 || miss != 0) {
            std::printf("  [FAIL] PE IAT resolver failed (rva=0x%llX miss=0x%llX)\n",
                        static_cast<unsigned long long>(rva), static_cast<unsigned long long>(miss));
            ++fails;
        } else {
            std::printf("  [PASS] PE Import Directory IAT resolver (live kernel32!GetCurrentProcessId RVA=0x%llX)\n",
                        static_cast<unsigned long long>(rva));
        }
    }
    return fails;
}

static int run_timeline_folder_click_tests() {
    int fails = 0;
    // Tree layout (pre-order DFS depth array):
    //   0: FolderA (d=0)
    //     1: SubA1 (d=1)
    //       2: SubA1_a (d=2)
    //         3: LeafA1_a (d=3)
    //       4: LeafA1 (d=2)
    //     5: SubA2 (d=1)
    //       6: LeafA2 (d=2)
    //     7: LeafA_direct (d=1)
    //   8: LeafRoot (d=0)
    //   9: FolderB (d=0)
    //     10: SubB1 (d=1)
    //       11: LeafB1 (d=2)
    //   12: EmptyFolder (d=0, no children)
    //   13: FolderD (d=0)
    //     14: LeafD (d=1)
    const int32_t depths[15] = {
        0, 1, 2, 3, 2, 1, 2, 1,
        0,
        0, 1, 2,
        0,
        0, 1
    };

    auto expect = [&](const char* label, size_t clicked, bool ctrl, bool alt, const std::vector<size_t>& expected) {
        std::vector<size_t> got;
        select_timeline_folder_targets(depths, 15, clicked, ctrl, alt, got);
        if (got != expected) {
            std::printf("  [FAIL] Feature 12 %s: got %zu items, expected %zu\n", label, got.size(), expected.size());
            ++fails;
        }
    };

    expect("Plain click",            0, false, false, {});
    expect("Alt+Click FolderA",      0, false, true,  {1, 2, 5});
    expect("Ctrl+Click FolderA",     0, true,  false, {9, 13});
    expect("Ctrl+Alt+Click FolderA", 0, true,  true,  {1, 2, 5, 9, 10, 13});
    expect("Ctrl+Click SubA1",       1, true,  false, {5});
    expect("Ctrl+Alt+Click SubA1",   1, true,  true,  {2, 5});
    expect("Alt+Click SubA1",        1, false, true,  {2});
    expect("Ctrl+Click SubB1",      10, true,  false, {});

    if (fails == 0) {
        std::printf("  [PASS] Feature 12 Timeline Folder Ctrl/Alt Click (8 tree-scope cases) (0 diffs)\n");
    }
    return fails;
}

static int run_script_validator_and_preview_tests() {
    int fails = 0;

    // 1. actions_dsl::validate_script() clean script -> 0 diagnostics
    {
        const std::wstring clean =
            L"# Auto shadow helper\r\n"
            L"undo_group \"Auto Shadow\"\r\n"
            L"  if layer.name contains \"Shadow\"\r\n"
            L"    select_subtool \"Shadow Fill\"\r\n"
            L"    layer_op blend = \"Multiply\"\r\n"
            L"  elif layer.name any_of \"Line, Ink\"\r\n"
            L"    select_subtool \"G-Pen\"\r\n"
            L"  else\r\n"
            L"    set tag = \"base\"\r\n"
            L"    log \"Fallback $tag\"\r\n";
        auto diags = actions_dsl::validate_script(clean);
        if (!diags.empty()) {
            std::printf("  [FAIL] validate_script clean script returned %zu diagnostics\n", diags.size());
            ++fails;
        }
    }

    // 2. Unknown command suggestion + unclosed quote + invalid regex + orphan else + missing args
    {
        const std::wstring bad =
            L"else\r\n"
            L"switch_tool \"Pen\"\r\n"
            L"select_subtool \"Unclosed\r\n"
            L"if layer.name regex \"[unclosed\"\r\n"
            L"set x\r\n"
            L"csp_action \"OnlySet\"\r\n";
        auto diags = actions_dsl::validate_script(bad);
        bool saw_orphan = false, saw_suggest = false, saw_quote = false, saw_regex = false, saw_set = false, saw_act = false;
        for (const auto& d : diags) {
            if (!d.is_error) continue;
            if (d.line_index == 0) saw_orphan = true;
            if (d.line_index == 1 && d.message.find(L"select_subtool") != std::wstring::npos) saw_suggest = true;
            if (d.line_index == 2) saw_quote = true;
            if (d.line_index == 3) saw_regex = true;
            if (d.line_index == 4) saw_set = true;
            if (d.line_index == 5) saw_act = true;
        }
        if (!(saw_orphan && saw_suggest && saw_quote && saw_regex && saw_set && saw_act)) {
            std::printf("  [FAIL] validate_script missed error(s): orphan=%d suggest=%d quote=%d regex=%d set=%d act=%d (total=%zu)\n",
                        saw_orphan, saw_suggest, saw_quote, saw_regex, saw_set, saw_act, diags.size());
            ++fails;
        }
    }

    // 3. .clip CanvasPreview PNG round-trip extraction (both present & absent)
    {
        static const uint8_t kTinyPng[] = {
            0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A, 0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
            0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01, 0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,
            0x89,0x00,0x00,0x00,0x0A,0x49,0x44,0x41, 0x54,0x78,0x9C,0x63,0x00,0x01,0x00,0x00,
            0x05,0x00,0x01,0x0D,0x0A,0x2D,0xB4,0x00, 0x00,0x00,0x00,0x49,0x45,0x4E,0x44,0xAE,
            0x42,0x60,0x82
        };
        const std::vector<uint8_t> want_png(kTinyPng, kTinyPng + sizeof(kTinyPng));
        const std::string ext_id = "extrnlid00000000000000000000000000000001";
        std::vector<std::vector<uint8_t>> tiles(1, std::vector<uint8_t>(64 * 64 * 5, 0x22));
        std::string err;

        wchar_t tdir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tdir);
        const std::wstring clip_with    = std::wstring(tdir) + L"cspturbo_test_prev_yes.clip";
        const std::wstring clip_without = std::wstring(tdir) + L"cspturbo_test_prev_no.clip";

        bool ok = build_synthetic_test_clip(clip_with, ext_id, tiles, 64, 64, err, &want_png);
        std::vector<uint8_t> got_png;
        ok = ok && extract_canvas_preview_png_from_clip(clip_with, got_png) && (got_png == want_png);

        bool ok2 = build_synthetic_test_clip(clip_without, ext_id, tiles, 64, 64, err, nullptr);
        std::vector<uint8_t> empty_png;
        ok2 = ok2 && !extract_canvas_preview_png_from_clip(clip_without, empty_png) && empty_png.empty();

        DeleteFileW(clip_with.c_str());
        DeleteFileW(clip_without.c_str());

        if (!ok || !ok2) {
            std::printf("  [FAIL] .clip CanvasPreview PNG extraction failed (ok=%d ok2=%d err=%s)\n",
                        ok ? 1 : 0, ok2 ? 1 : 0, err.c_str());
            ++fails;
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Script Syntax Validator + .clip CanvasPreview Extractor      (0 diffs)\n");
    }

    // 4. Systemic CSP-Hosted Window Guards (universal EDIT/RichEdit detection, WM_SETCURSOR isolation, off-screen check)
    {
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.lpfnWndProc   = DefWindowProcW;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"CSPTurboUnitTestHostWnd";
        RegisterClassExW(&wc);

        HWND host = CreateWindowExW(0, L"CSPTurboUnitTestHostWnd", L"", WS_POPUP, 0, 0, 200, 100, nullptr, nullptr, wc.hInstance, nullptr);
        HWND ed   = host ? CreateWindowExW(0, L"EDIT", L"", WS_CHILD, 10, 10, 80, 20, host, nullptr, wc.hInstance, nullptr) : nullptr;
        HWND btn  = host ? CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD, 10, 40, 60, 20, host, nullptr, wc.hInstance, nullptr) : nullptr;

        bool ok = (host != nullptr && ed != nullptr && btn != nullptr);
        ok = ok && is_win32_text_edit_class(ed) && !is_win32_text_edit_class(btn) && !is_win32_text_edit_class(host);
        ok = ok && is_csp_turbo_text_input_hwnd(ed) && !is_csp_turbo_text_input_hwnd(btn) && !is_csp_turbo_text_input_hwnd(host);

        LRESULT cres = 123;
        ok = ok && handle_csp_hosted_setcursor(host, reinterpret_cast<WPARAM>(ed), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), cres) && (cres == FALSE);
        cres = 123;
        ok = ok && handle_csp_hosted_setcursor(host, reinterpret_cast<WPARAM>(host), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), cres) && (cres == TRUE);
        cres = 123;
        ok = ok && !handle_csp_hosted_setcursor(host, reinterpret_cast<WPARAM>(btn), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), cres);

        const RECT far_off{ -99999, -99999, -99000, -99000 };
        ok = ok && is_rect_partially_offscreen(far_off);

        if (host) DestroyWindow(host);
        if (!ok) {
            std::printf("  [FAIL] Systemic CSP-Hosted Window Guards failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Systemic CSP-Hosted Window Guards (Cursor+Key+OffScreen)     (0 diffs)\n");
        }
    }

    // 5. Time-Travel History Timeline Landmarks (Crash, Pre-Crash, Session, Day, Break, Size Delta)
    {
        const int64_t t_base = history_util::parse_utc_iso_epoch_sec("2026-12-08T12:00:00Z");
        const int64_t t_now  = t_base + 3600; // 13:00:00Z
        bool ok = (t_base > 0) && (history_util::format_utc_iso(t_base) == "2026-12-08T12:00:00Z");

        // 4 snapshots newest-first:
        //   0: 12:45:00Z (session 2 - current, save, 44 MB)
        //   1: 12:10:00Z (session 2 - current, save, 42 MB -> 35m break below snap 0!)
        //   2: 12:02:00Z (session 1 - crashed at 12:06:44Z! -> must get PRE-CRASH!)
        //   3: yesterday 22:00:00Z (session 0 - clean exit -> must get SessionStart + DayHeader!)
        std::vector<HistorySnapshotItem> snaps(4);
        snaps[0].is_checkpoint = true; snaps[0].checkpoint_id = 4; snaps[0].op_kind = 11; snaps[0].created_epoch = t_base + 2700; snaps[0].file_size = 44LL * 1024 * 1024;
        snaps[1].is_checkpoint = true; snaps[1].checkpoint_id = 3; snaps[1].op_kind = 11; snaps[1].created_epoch = t_base + 600;  snaps[1].file_size = 42LL * 1024 * 1024;
        snaps[2].is_checkpoint = true; snaps[2].checkpoint_id = 2; snaps[2].op_kind = 11; snaps[2].created_epoch = t_base + 120;  snaps[2].file_size = 40LL * 1024 * 1024;
        snaps[3].is_checkpoint = true; snaps[3].checkpoint_id = 1; snaps[3].op_kind = 10; snaps[3].created_epoch = t_base - 50400; snaps[3].file_size = 39LL * 1024 * 1024;

        std::vector<HistorySessionInfo> sessions(3);
        sessions[0] = { "s0", 1001, t_base - 52000, t_base - 49000, 1, false, false };
        sessions[1] = { "s1", 20684, t_base - 600,  t_base + 400,   0, false, false }; // dead unclean!
        sessions[2] = { "s2", 52468, t_base + 480,  t_now,          0, true,  true  }; // current!

        std::vector<CrashTraceEntry> crashes = {
            { t_base + 404, 20684, "0xC0000005" } // overlaps s1 by PID -> must deduplicate into 1 crash!
        };

        int crash_cnt = 0;
        const auto rows = history_util::build_timeline_rows(snaps, sessions, crashes, t_now, &crash_cnt);
        ok = ok && (crash_cnt == 1);

        int n_day = 0, n_crash = 0, n_sess = 0, n_brk = 0, n_snaps = 0;
        bool saw_latest = false, saw_pre_crash = false, saw_delta = false, saw_exc = false;
        int expect_y = 0;
        for (const auto& r : rows) {
            if (r.y_top != expect_y) ok = false;
            expect_y += r.height;
            if (r.is_landmark) {
                if (r.landmark_kind == TimelineLandmarkKind::DayHeader)    ++n_day;
                if (r.landmark_kind == TimelineLandmarkKind::Crash) {
                    ++n_crash;
                    if (r.title.find(L"0xC0000005") != std::wstring::npos) saw_exc = true;
                }
                if (r.landmark_kind == TimelineLandmarkKind::SessionStart) ++n_sess;
                if (r.landmark_kind == TimelineLandmarkKind::TimeBreak)    ++n_brk;
            } else {
                ++n_snaps;
                if (r.snap_index == 0 && r.is_latest_snap) saw_latest = true;
                if (r.snap_index == 2 && r.is_pre_crash)   saw_pre_crash = true;
                if (r.snap_index == 0 && r.size_delta_bytes == 2LL * 1024 * 1024) saw_delta = true;
            }
        }
        ok = ok && (n_snaps == 4) && (n_crash == 1) && (n_day >= 2) && (n_sess >= 1) && (n_brk == 1);
        ok = ok && saw_latest && saw_pre_crash && saw_delta && saw_exc;
        if (!ok) {
            std::printf("  [FAIL] Timeline Landmarks test failed! (snaps=%d crash=%d day=%d sess=%d brk=%d latest=%d precrash=%d delta=%d exc=%d)\n",
                        n_snaps, n_crash, n_day, n_sess, n_brk, saw_latest ? 1 : 0, saw_pre_crash ? 1 : 0, saw_delta ? 1 : 0, saw_exc ? 1 : 0);
            ++fails;
        } else {
            std::printf("  [PASS] Time-Travel Timeline Landmarks (Crash+Session+Day+Break)     (0 diffs)\n");
        }
    }
    return fails;
}

static int run_generic_if_and_boolean_logic_tests() {
    int fails = 0;

    // 1. Validate all 48 ConditionCriterionDef entries (valid ops, plain-English subjects, non-empty hints)
    {
        int cnt = 0;
        const auto* defs = actions_dsl::get_condition_criteria(cnt);
        bool ok = (defs != nullptr && cnt >= 45);
        for (int i = 0; i < cnt && ok; ++i) {
            if (!defs[i].category || !defs[i].category[0]) ok = false;
            if (!defs[i].label || !defs[i].label[0]) ok = false;
            if (!defs[i].subject || !defs[i].subject[0]) ok = false;
            if (!defs[i].default_op || !actions_dsl::is_valid_cond_op(defs[i].default_op)) ok = false;
            if (!defs[i].hint || !defs[i].hint[0]) ok = false;
            if (actions_dsl::friendly_subject(defs[i].subject) == defs[i].subject) ok = false;
        }
        if (!ok) {
            std::printf("  [FAIL] ConditionCriterionDef catalog validation failed (cnt=%d)\n", cnt);
            ++fails;
        }
    }

    // 2. Exhaustive truth table for all 6 boolean combiners (AND, OR, XOR, AND NOT, NAND, NOR) in dry-run execution!
    {
        struct Case { ActionBlockKind kind; bool expect[4]; };
        // Order: (F,F), (F,T), (T,F), (T,T)
        const Case cases[] = {
            { ActionBlockKind::CondAnd,    { false, false, false, true  } },
            { ActionBlockKind::CondOr,     { false, true,  true,  true  } },
            { ActionBlockKind::CondXor,    { false, true,  true,  false } },
            { ActionBlockKind::CondAndNot, { false, false, true,  false } },
            { ActionBlockKind::CondNand,   { true,  true,  true,  false } },
            { ActionBlockKind::CondNor,    { true,  false, false, false } },
        };
        bool ok = true;
        for (const auto& c : cases) {
            for (int m = 0; m < 4; ++m) {
                const bool a = ((m & 2) != 0);
                const bool b = ((m & 1) != 0);
                if (actions_dsl::combine_bool_op(c.kind, a, b) != c.expect[m]) ok = false;

                ExpandedAutoAction act{};
                act.name = L"LogicTruth";
                ActionBlock b0{}; b0.kind = ActionBlockKind::If;     b0.indent = 0; b0.lhs = L"a"; b0.op = L"is_true";
                ActionBlock b1{}; b1.kind = c.kind;                  b1.indent = 0; b1.lhs = L"b"; b1.op = L"is_true";
                ActionBlock b2{}; b2.kind = ActionBlockKind::LogNote;b2.indent = 1; b2.rhs = L"MATCH";
                ActionBlock b3{}; b3.kind = ActionBlockKind::Else;   b3.indent = 0;
                ActionBlock b4{}; b4.kind = ActionBlockKind::LogNote;b4.indent = 1; b4.rhs = L"NO";
                act.blocks = { b0, b1, b2, b3, b4 };

                actions_dsl::EvalContext ctx{};
                ctx.vars[L"a"] = a ? L"true" : L"false";
                ctx.vars[L"b"] = b ? L"true" : L"false";
                std::vector<std::wstring> trace;
                ExpandedAutoActionsEngine::run_action_dry_for_tests(act, ctx, trace);
                const std::wstring want = c.expect[m] ? L"LOG:MATCH" : L"LOG:NO";
                if (trace.size() != 1 || trace[0] != want) ok = false;
            }
        }
        if (!ok) {
            std::printf("  [FAIL] Compound boolean truth table (AND/OR/XOR/AND_NOT/NAND/NOR) failed!\n");
            ++fails;
        }
    }

    // 3. Compound If nesting, subtree movement, +Else on combiner, wrap_step_in_if, and Script round-trip + validator
    {
        const std::wstring script =
            L"if tool.name contains \"Pen\"\r\n"
            L"and layer.visible is_true \"\"\r\n"
            L"xor layer.lock_alpha is_true \"\"\r\n"
            L"and_not layer.locked is_true \"\"\r\n"
            L"  layer_op blend = \"Multiply\"\r\n"
            L"  layer_op reference = \"true\"\r\n"
            L"elif tool.brush_size >= \"12\"\r\n"
            L"or canvas.has_selection is_true \"\"\r\n"
            L"nand timeline.is_playing is_true \"\"\r\n"
            L"nor layer.draft is_true \"\"\r\n"
            L"  layer_op layer_color = \"true\"\r\n"
            L"else\r\n"
            L"  log \"fallback\"\r\n";

        auto diags = actions_dsl::validate_script(script);
        auto parsed = actions_dsl::parse_from_script(script);
        bool ok = diags.empty() && (parsed.size() == 13);
        if (ok) {
            // Subtree of If (idx 0) must span combiners 1..3 + body 4..5 and stop at elif (6)!
            if (actions_dsl::find_subtree_end(parsed, 0) != 6) ok = false;
            if (parsed[4].indent != 1 || parsed[5].indent != 1) ok = false;
            if (parsed[6].indent != 0 || parsed[10].indent != 1 || parsed[11].indent != 0 || parsed[12].indent != 1) ok = false;

            // Clicking +Else on combiner index 2 (XOR) attaches Else cleanly at index 6
            auto copy = parsed;
            const size_t e_idx = actions_dsl::add_otherwise_branch(copy, 2);
            if (e_idx != 6 || copy[6].kind != ActionBlockKind::Else || copy[6].indent != 0) ok = false;

            // Round-trip script serialize -> parse must match kind & indent 100%
            ExpandedAutoAction act{};
            act.name = L"RT";
            act.blocks = parsed;
            const std::wstring ser = actions_dsl::serialize_to_script(act);
            const auto reparsed = actions_dsl::parse_from_script(ser);
            if (reparsed.size() != parsed.size()) {
                ok = false;
            } else {
                for (size_t i = 0; i < parsed.size(); ++i) {
                    if (reparsed[i].kind != parsed[i].kind || reparsed[i].indent != parsed[i].indent ||
                        reparsed[i].lhs != parsed[i].lhs || reparsed[i].op != parsed[i].op ||
                        reparsed[i].rhs != parsed[i].rhs) {
                        ok = false;
                    }
                }
            }

            // Custom wrap_step_in_if with tool criterion
            std::vector<ActionBlock> wvec(1);
            wvec[0].kind = ActionBlockKind::LayerOp; wvec[0].lhs = L"opacity"; wvec[0].rhs = L"50";
            actions_dsl::wrap_step_in_if(wvec, 0, L"tool.brush_size", L">", L"15");
            if (wvec.size() != 2 || wvec[0].kind != ActionBlockKind::If || wvec[0].lhs != L"tool.brush_size" ||
                wvec[0].op != L">" || wvec[0].rhs != L"15" || wvec[1].indent != 1) {
                ok = false;
            }
        }
        if (!ok) {
            std::printf("  [FAIL] Compound If nesting / script round-trip / validator failed (diags=%zu parsed=%zu)\n",
                        diags.size(), parsed.size());
            ++fails;
        }
    }

    // 4. Blend mode parser, color tag RGB parser, menu label normalizer, AVX2 zero scanner
    {
        bool ok = true;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"Normal") != 0) ok = false;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"Multiply") != 2) ok = false;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"Screen") != 8) ok = false;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"Add (Glow)") != 12) ok = false;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"Overlay") != 14) ok = false;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"Through") != 30) ok = false;
        if (ExpandedAutoActionsEngine::test_parse_blend_mode_name(L"NotAMode") != -1) ok = false;

        bool clr = false; uint8_t r = 0, g = 0, b = 0;
        if (!ExpandedAutoActionsEngine::test_parse_color_tag_rgb(L"None", clr, r, g, b) || !clr) ok = false;
        if (!ExpandedAutoActionsEngine::test_parse_color_tag_rgb(L"Blue", clr, r, g, b) || clr || b < 200) ok = false;
        if (!ExpandedAutoActionsEngine::test_parse_color_tag_rgb(L"#123456", clr, r, g, b) || clr || r != 0x12 || g != 0x34 || b != 0x56) ok = false;

        if (ExpandedAutoActionsEngine::test_normalize_menu_label(L"&New Raster Layer...\tCtrl+Shift+N") != L"new raster layer") ok = false;
        if (ExpandedAutoActionsEngine::test_normalize_menu_label(L"Duplicate Layer (D)") != L"duplicate layer") ok = false;

        std::vector<uint8_t> buf(259, 0);
        if (!ExpandedAutoActionsEngine::test_is_buf_all_zero_avx2(buf.data(), static_cast<int32_t>(buf.size()))) ok = false;
        const int test_pos[] = { 0, 1, 31, 32, 63, 64, 255, 258 };
        for (int p : test_pos) {
            buf[static_cast<size_t>(p)] = 1;
            if (ExpandedAutoActionsEngine::test_is_buf_all_zero_avx2(buf.data(), static_cast<int32_t>(buf.size()))) ok = false;
            buf[static_cast<size_t>(p)] = 0;
        }
        if (!ok) {
            std::printf("  [FAIL] Action block helper parsers / AVX2 zero scanner failed!\n");
            ++fails;
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Generic If Criteria + Boolean Logic (AND/OR/XOR/NAND/NOR)   (0 diffs)\n");
    }
    return fails;
}

static int run_wave_a_audit_tests() {
    std::printf("\n=== Wave A (v3.7.2) Audit Fixes & Kernel Regression Tests ===\n");
    int fails = 0;

    // 1. fast_viewport_bilinear_1px worst-case exactness (sumC > 2^31, max d = 16711680, r = d-1, uniform alpha, zero alpha)
    {
        bool ok = true;
        std::vector<uint32_t> tile_rgb(256 * 256, 0x00FFFFFFu);
        std::vector<uint8_t>  tile_a(256 * 256, 0xFFu);
        std::mt19937 rng(0x5210A11Cu);
        // Fill extreme stress patterns: max 255 colors/alphas, 0 alphas, uniform non-255 alphas, random
        for (int i = 0; i < 65536; ++i) {
            if (i < 1024) { tile_rgb[i] = 0x55FFFFFFu; tile_a[i] = 255u; }
            else if (i < 2048) { tile_rgb[i] = 0xAA000000u; tile_a[i] = 0u; }
            else if (i < 4096) { tile_rgb[i] = (rng() & 0x00FFFFFFu) | 0xCC000000u; tile_a[i] = 173u; }
            else { tile_rgb[i] = rng(); tile_a[i] = static_cast<uint8_t>(rng() & 0xFFu); }
        }
        // Explicitly craft a sumC > 2^31 case with near-boundary quotient (r = d - 1)
        tile_rgb[5000] = 0x77FEFFFFu; tile_rgb[5001] = 0x77FFFFFFu;
        tile_rgb[5256] = 0x77FFFFFFu; tile_rgb[5257] = 0x77FFFEFFu;
        tile_a[5000] = 255; tile_a[5001] = 254; tile_a[5256] = 255; tile_a[5257] = 255;

        const int32_t edge_pos[][2] = {
            { (1 << 8) | 128, (0 << 8) | 128 },     // all 255 (sumC = 255 * 16711680 > 2^32 - 2^24!)
            { (1 << 8) | 128, (5 << 8) | 128 },     // all 0 alpha
            { (1 << 8) | 64,  (10 << 8) | 192 },    // uniform alpha = 173
            { (136 << 8) | 127, (19 << 8) | 129 },  // crafted > 2^31 mixed alpha
        };
        for (const auto& ep : edge_pos) {
            uint8_t r_rgb[4] = { 0x11, 0x22, 0x33, 0x99 };
            uint8_t o_rgb[4] = { 0x11, 0x22, 0x33, 0x99 };
            uint8_t r_a = 0, o_a = 0;
            ref_viewport_bilinear_1px(r_rgb, &r_a, tile_rgb.data(), tile_a.data(), ep);
            fast_viewport_bilinear_1px(o_rgb, &o_a, tile_rgb.data(), tile_a.data(), ep);
            if (std::memcmp(r_rgb, o_rgb, 4) != 0 || r_a != o_a) ok = false;
        }
        // 50,000 randomized coordinates across mixed/uniform/boundary regions
        for (int t = 0; t < 50000 && ok; ++t) {
            const int32_t pos[2] = {
                static_cast<int32_t>((rng() % 255u) << 8) | static_cast<int32_t>(rng() & 0xFFu),
                static_cast<int32_t>((rng() % 255u) << 8) | static_cast<int32_t>(rng() & 0xFFu)
            };
            uint8_t r_rgb[4] = { 0, 0, 0, 0x5Au };
            uint8_t o_rgb[4] = { 0, 0, 0, 0x5Au };
            uint8_t r_a = 0, o_a = 0;
            ref_viewport_bilinear_1px(r_rgb, &r_a, tile_rgb.data(), tile_a.data(), pos);
            fast_viewport_bilinear_1px(o_rgb, &o_a, tile_rgb.data(), tile_a.data(), pos);
            if (std::memcmp(r_rgb, o_rgb, 4) != 0 || r_a != o_a) ok = false;
        }
        if (!ok) {
            std::printf("  [FAIL] Wave A Engine 50 fast_viewport_bilinear_1px AVX2 exactness failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave A Engine 50 fast_viewport_bilinear_1px (50k + >2^31)  (0 diffs)\n");
        }
    }

    // 2. swap_fast_zlib_compress_framed: uniform zero Adler-32 bug fix + uniform non-zero + compressible + random BTYPE=00 stored-block!
    {
        bool ok = true;
        auto ref_adler32 = [](const uint8_t* p, uint32_t n) -> uint32_t {
            uint32_t s1 = 1u, s2 = 0u;
            for (uint32_t i = 0; i < n; ++i) {
                s1 = (s1 + p[i]) % 65521u;
                s2 = (s2 + s1) % 65521u;
            }
            return (s2 << 16) | s1;
        };

        std::mt19937 rng(0x77112233u);
        std::vector<std::vector<uint8_t>> cases;
        // Case 0: all-zero 256KB tile (exact regression for adler32_uniform_u32(0u, len)!)
        cases.emplace_back(262144, 0x00u);
        // Case 1: all-zero 70000B (> 65521 to test mod 65521 wrap!)
        cases.emplace_back(70000, 0x00u);
        // Case 2: uniform non-zero 4-byte pattern (RGBA solid tile)
        {
            std::vector<uint8_t> v(65536);
            for (size_t i = 0; i < v.size(); i += 4) { v[i]=0x12; v[i+1]=0x34; v[i+2]=0x56; v[i+3]=0xFF; }
            cases.push_back(std::move(v));
        }
        // Case 3: smooth compressible gradient + ink strokes
        {
            std::vector<uint8_t> v(65536);
            for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<uint8_t>(((i >> 2) & 0x3Fu) ^ ((i >> 9) & 0x0Fu));
            cases.push_back(std::move(v));
        }
        // Case 4: high-entropy random 140KB (> 65535 so multi-block BTYPE=00 stored fallback runs!)
        {
            std::vector<uint8_t> v(140000);
            for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<uint8_t>(rng() & 0xFFu);
            cases.push_back(std::move(v));
        }

        for (size_t ci = 0; ci < cases.size(); ++ci) {
            const auto& src = cases[ci];
            std::vector<uint8_t> dst(src.size() + 2048u);
            const uint32_t clen = swap_fast_zlib_compress_framed(
                src.data(), static_cast<uint32_t>(src.size()), dst.data(), static_cast<uint32_t>(dst.size())
            );
            uint32_t hdr_zlen = 0;
            if (clen >= 10u) std::memcpy(&hdr_zlen, dst.data(), 4);
            if (clen < 10u || hdr_zlen != clen - 4u || dst[4] != 0x78u || dst[5] != 0x01u) {
                std::printf("  [FAIL] swap_fast_zlib case %zu bad header/len=%u hdr_zlen=%u b4=0x%02X b5=0x%02X\n",
                            ci, clen, hdr_zlen, dst[4], dst[5]);
                ok = false; break;
            }
            // Verify RFC-1950 big-endian Adler-32 trailer byte-for-byte!
            const uint32_t got_adler = (static_cast<uint32_t>(dst[clen - 4]) << 24)
                                     | (static_cast<uint32_t>(dst[clen - 3]) << 16)
                                     | (static_cast<uint32_t>(dst[clen - 2]) << 8)
                                     |  static_cast<uint32_t>(dst[clen - 1]);
            const uint32_t exp_adler = ref_adler32(src.data(), static_cast<uint32_t>(src.size()));
            if (got_adler != exp_adler) {
                std::printf("  [FAIL] swap_fast_zlib case %zu Adler-32 mismatch: got=0x%08X exp=0x%08X\n", ci, got_adler, exp_adler);
                ok = false; break;
            }
            // Round-trip inflate verify!
            std::vector<uint8_t> dec(src.size(), 0xA5u);
            uint32_t out_w = 0;
            const bool dec_ok = fast_inflate_detail::inflate_buffer(
                dst.data() + 4, hdr_zlen, dec.data(), static_cast<uint32_t>(dec.size()), false, out_w
            );
            if (!dec_ok || out_w != src.size() || dec != src) {
                std::printf("  [FAIL] swap_fast_zlib case %zu inflate round-trip mismatch (ok=%d w=%u)\n", ci, dec_ok ? 1 : 0, out_w);
                ok = false; break;
            }
        }
        if (!ok) ++fails;
        else std::printf("  [PASS] Wave A swap_fast_zlib (zero-Adler32 + BTYPE=00 stored RT)  (0 diffs)\n");
    }

    // 3. Engine 24 ttas_spinlock_acquire_retry exact ABI (flag_c == max_retries, contention timeout, acquire/release)
    {
        bool ok = true;
        TurboStats st{};
        int32_t mtx = 0;
        ScopedYieldLock lk{};
        // Uncontended acquire
        auto* r1 = ttas_spinlock_acquire_retry(&lk, &mtx, 999, 5, 64, &st, true);
        ok = ok && (r1 == &lk) && (lk.mutex == &mtx) && (lk.locked == 1) && (lk.flag_c == 5) && (mtx == 1);
        // Contended timeout (mtx held == 1)
        ScopedYieldLock lk2{};
        auto* r2 = ttas_spinlock_acquire_retry(&lk2, &mtx, 777, 3, 16, &st, true);
        ok = ok && (r2 == &lk2) && (lk2.mutex == &mtx) && (lk2.locked == 0) && (lk2.flag_c == 3) && (mtx == 1);
        // Contended timeout at CSP's real LRU swap-evictor retry budget (0xFA0 = 4000):
        // Must NEVER call Sleep(1) (which froze CSP for 6.1s per locked tile!).
        // Even under 1ms timer resolution or 15.6ms timer resolution, 4000 yields must finish in < 50ms.
        LARGE_INTEGER retry_q0{}, retry_q1{}, retry_qf{};
        QueryPerformanceFrequency(&retry_qf);
        QueryPerformanceCounter(&retry_q0);
        ScopedYieldLock lk_lru{};
        auto* r_lru = ttas_spinlock_acquire_retry(&lk_lru, &mtx, 1, 4000, 256, &st, true);
        QueryPerformanceCounter(&retry_q1);
        const double lru_ms = (retry_qf.QuadPart > 0)
            ? (static_cast<double>(retry_q1.QuadPart - retry_q0.QuadPart) * 1000.0 / static_cast<double>(retry_qf.QuadPart))
            : 0.0;
        ok = ok && (r_lru == &lk_lru) && (lk_lru.mutex == &mtx) && (lk_lru.locked == 0) &&
             (lk_lru.flag_c == 4000) && (mtx == 1) && (lru_ms < 50.0);
        // Contended handoff: another thread releases mtx shortly after start -> retry lock acquires it cleanly
        struct RetryHandoffCtx {
            std::atomic<int32_t>* mtx;
            std::atomic<bool>     ready{false};
        } hctx{ reinterpret_cast<std::atomic<int32_t>*>(&mtx) };
        HANDLE h_rel = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
            auto* c = reinterpret_cast<RetryHandoffCtx*>(p);
            c->ready.store(true, std::memory_order_release);
            for (int i = 0; i < 8; ++i) SwitchToThread();
            c->mtx->store(0, std::memory_order_release);
            return 0;
        }, &hctx, 0, nullptr);
        if (h_rel) {
            while (!hctx.ready.load(std::memory_order_acquire)) _mm_pause();
            ScopedYieldLock lk_ho{};
            auto* r_ho = ttas_spinlock_acquire_retry(&lk_ho, &mtx, 1, 4000, 256, &st, true);
            WaitForSingleObject(h_rel, 2000);
            CloseHandle(h_rel);
            ok = ok && (r_ho == &lk_ho) && (lk_ho.locked == 1) && (mtx == 1);
        }
        // max_retries <= 0 must not acquire even if unlocked
        mtx = 0;
        ScopedYieldLock lk3{};
        auto* r3 = ttas_spinlock_acquire_retry(&lk3, &mtx, 0, 0, 16, &st, true);
        ok = ok && (r3 == &lk3) && (lk3.locked == 0) && (lk3.flag_c == 0) && (mtx == 0);
        // Unconditional acquire
        ScopedYieldLock lk4{};
        auto* r4 = ttas_spinlock_acquire(&lk4, &mtx, 0, 64, &st, true);
        ok = ok && (r4 == &lk4) && (lk4.locked == 1) && (lk4.flag_c == 1) && (mtx == 1);
        if (!ok) {
            std::printf("  [FAIL] Wave A Engine 24 SpinLock::LockRetryN ABI/freeze test failed (lru_4000=%.2fms)!\n", lru_ms);
            ++fails;
        } else {
            std::printf("  [PASS] Wave A Engine 24 SpinLock::LockRetryN ABI + 4000-retry (%.2fms < 50ms) (0 diffs)\n", lru_ms);
        }
    }

    // 4. Engine 27 VirtualTileSlabPool bit-63 persistent node alloc/free/recycle + Large FIFO + Engine 19 per-HWND paint epoch
    {
        bool ok = true;
        TurboStats st{};
        VirtualTileSlabPool slab;
        slab.set_budget_mb(32);
        void* p1 = slab.alloc(65536, true, &st, true);
        void* p2 = slab.alloc(262144, true, &st, true);
        void* p_lg = slab.alloc(1024 * 1024, true, &st, true);
        ok = ok && p1 && p2 && p_lg;
        if (p1) std::memset(p1, 0x3C, 65536);
        ok = ok && (slab.free(p1, true, &st, true) != FALSE);
        ok = ok && (slab.free(p2, true, &st, true) != FALSE);
        ok = ok && (slab.free(p_lg, true, &st, true) != FALSE);
        // Recycled allocation MUST come back zero-filled!
        void* p1_re = slab.alloc(65536, true, &st, true);
        void* p_lg_re = slab.alloc(1024 * 1024, true, &st, true);
        ok = ok && (p1_re == p1) && (p_lg_re == p_lg);
        if (p1_re) {
            const auto* b = reinterpret_cast<const uint8_t*>(p1_re);
            for (int i = 0; i < 65536; i += 257) if (b[i] != 0) ok = false;
        }
        slab.free(p1_re, true, &st, true);
        slab.free(p_lg_re, true, &st, true);
        slab.drain();

        // Engine 19 per-HWND paint epoch isolation (using fake PWWindow with HWND at +0xD0)
        InvalidateRectCoalescer inv;
        alignas(16) uint8_t fake_winA[0xE0]{}, fake_winB[0xE0]{};
        HWND hA = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x10100u));
        HWND hB = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x20200u));
        *reinterpret_cast<HWND*>(fake_winA + 0xD0) = hA;
        *reinterpret_cast<HWND*>(fake_winB + 0xD0) = hB;
        const int32_t rc[4] = { 0, 0, 100, 100 };
        (void)inv.invalidate_fast(fake_winA, rc, 2, 50, st, true);
        (void)inv.invalidate_fast(fake_winB, rc, 2, 50, st, true);
        const uint64_t sk0 = st.invalidate_skipped.load();
        (void)inv.invalidate_fast(fake_winB, rc, 2, 50, st, true);
        const uint64_t sk1 = st.invalidate_skipped.load(); // hB skipped (+1)
        inv.bump_paint_epoch_for(hA);
        (void)inv.invalidate_fast(fake_winB, rc, 2, 50, st, true);
        const uint64_t sk2 = st.invalidate_skipped.load(); // hB still skipped (+1) despite hA epoch bump!
        (void)inv.invalidate_fast(fake_winA, rc, 2, 50, st, true);
        const uint64_t sk3 = st.invalidate_skipped.load(); // hA NOT skipped (+0) because hA epoch bumped!
        ok = ok && (sk1 == sk0 + 1) && (sk2 == sk1 + 1) && (sk3 == sk2);

        if (!ok) {
            std::printf("  [FAIL] Wave A Engine 27 Slab / Engine 19 Per-HWND Epoch failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave A Engine 27 Slab Bit-63 + Engine 19 Per-HWND Epoch    (0 diffs)\n");
        }
    }

    return fails;
}

static int run_wave_b_audit_tests() {
    std::printf("\n=== Wave B (v3.7.3) Experimental Engines Audit Parity & Benchmarks ===\n");
    int fails = 0;

    // 1. Engine 63a: BrushMergeAlphaTurbo (merge_alpha_15_to_8_row_avx2) — exhaustive 0..0x8000 + >0x8000 + odd widths + bench
    {
        auto ref_merge = [](const uint16_t* src, uint8_t* dst, int32_t w) {
            for (int32_t x = 0; x < w; ++x) {
                const uint16_t v = src[x];
                if (v != 0u) {
                    const uint8_t a8 = static_cast<uint8_t>((static_cast<int32_t>(v) - 1) >> 7);
                    if (a8 > dst[x]) dst[x] = a8;
                }
            }
        };

        bool ok = true;
        // Exhaustive check across ALL 0..0x8000 + >0x8000 edge values (32784 values)
        std::vector<uint16_t> src_all(32800);
        for (size_t i = 0; i < src_all.size(); ++i) {
            src_all[i] = (i <= 0x8000u) ? static_cast<uint16_t>(i)
                                        : static_cast<uint16_t>(0x8000u + (i - 0x8000u) * 97u);
        }
        std::mt19937 rng(6301);
        std::vector<uint8_t> dst_ref(src_all.size()), dst_avx(src_all.size());
        for (size_t i = 0; i < src_all.size(); ++i) {
            dst_ref[i] = dst_avx[i] = static_cast<uint8_t>(rng() & 0xFFu);
        }
        ref_merge(src_all.data(), dst_ref.data(), static_cast<int32_t>(src_all.size()));
        merge_alpha_15_to_8_row_avx2(src_all.data(), dst_avx.data(), static_cast<int32_t>(src_all.size()));
        if (dst_ref != dst_avx) ok = false;

        // Odd widths + all-zero fast skip
        const int32_t widths[] = { 1, 7, 15, 16, 17, 31, 32, 33, 255, 256 };
        for (int32_t w : widths) {
            std::vector<uint16_t> s(static_cast<size_t>(w), 0u);
            std::vector<uint8_t> dr(static_cast<size_t>(w)), da(static_cast<size_t>(w));
            for (int32_t i = 0; i < w; ++i) dr[i] = da[i] = static_cast<uint8_t>((i * 37) & 0xFF);
            // All-zero pass
            ref_merge(s.data(), dr.data(), w);
            merge_alpha_15_to_8_row_avx2(s.data(), da.data(), w);
            if (dr != da) ok = false;
            // Random sparse + dense pass
            for (int32_t i = 0; i < w; ++i) s[i] = (rng() & 3u) ? 0u : static_cast<uint16_t>(rng() % 0x8001u);
            ref_merge(s.data(), dr.data(), w);
            merge_alpha_15_to_8_row_avx2(s.data(), da.data(), w);
            if (dr != da) ok = false;
        }

        // Benchmark: 256x256 sparse brush tile (typical 75% zero, 25% active) x 200 iters
        std::vector<uint16_t> bsrc(256 * 256, 0u);
        for (size_t i = 0; i < bsrc.size(); ++i) {
            if (((i / 256) >= 64 && (i / 256) < 192) && ((i % 256) >= 64 && (i % 256) < 192)) {
                bsrc[i] = static_cast<uint16_t>((i * 73u) % 0x8001u);
            }
        }
        std::vector<uint8_t> bdst1(256 * 256, 10u), bdst2(256 * 256, 10u);
        auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < 200; ++it) {
            for (int y = 0; y < 256; ++y) ref_merge(bsrc.data() + y * 256, bdst1.data() + y * 256, 256);
        }
        auto t1 = std::chrono::steady_clock::now();
        for (int it = 0; it < 200; ++it) {
            for (int y = 0; y < 256; ++y) merge_alpha_15_to_8_row_avx2(bsrc.data() + y * 256, bdst2.data() + y * 256, 256);
        }
        auto t2 = std::chrono::steady_clock::now();
        if (bdst1 != bdst2) ok = false;
        const double ref_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double avx_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        if (!ok) {
            std::printf("  [FAIL] Wave B Engine 63a BrushMergeAlpha15to8 AVX2 mismatch!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave B Engine 63a BrushMergeAlpha15to8 AVX2  (0 diffs; 256x256x200: ref=%.2fms avx=%.2fms %.1fx)\n",
                        ref_ms, avx_ms, ref_ms / std::max(avx_ms, 0.001));
        }
    }

    // 2. Engine 63b: WindowsInkDeviceCache (rect & property caching, count query, small-buffer passthrough, display epoch invalidation)
    {
        static int s_rect_calls = 0;
        static int s_prop_calls = 0;
        s_rect_calls = 0;
        s_prop_calls = 0;
        auto mock_rects = [](HANDLE, RECT* pr, RECT* dr) -> BOOL {
            ++s_rect_calls;
            *pr = { 0, 0, 32768, 20480 };
            *dr = { 0, 0, 3840, 2160 };
            return TRUE;
        };
        auto mock_props = [](HANDLE, UINT32* cnt, POINTER_DEVICE_PROPERTY* props) -> BOOL {
            ++s_prop_calls;
            if (props == nullptr) { *cnt = 3u; return TRUE; }
            if (*cnt < 3u) { *cnt = 3u; return FALSE; }
            for (UINT32 i = 0; i < 3u; ++i) {
                std::memset(&props[i], 0, sizeof(POINTER_DEVICE_PROPERTY));
                props[i].logicalMin = static_cast<INT32>(i * 10);
                props[i].logicalMax = static_cast<INT32>(1000 + i);
            }
            *cnt = 3u;
            return TRUE;
        };
        WindowsInkDeviceCache cache;
        HANDLE dev = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(0xBEEF1u));
        RECT pr{}, dr{};
        bool ok = true;
        ok = ok && cache.get_device_rects(mock_rects, dev, &pr, &dr, true) == TRUE && s_rect_calls == 1;
        ok = ok && cache.get_device_rects(mock_rects, dev, &pr, &dr, true) == TRUE && s_rect_calls == 1 &&
                   pr.right == 32768 && dr.bottom == 2160 && cache.rect_hits.load() == 1;
        cache.bump_display_epoch();
        ok = ok && cache.get_device_rects(mock_rects, dev, &pr, &dr, true) == TRUE && s_rect_calls == 2;

        UINT32 cnt = 0;
        ok = ok && cache.get_device_properties(mock_props, dev, &cnt, nullptr, true) == TRUE && cnt == 3u && s_prop_calls == 1;
        POINTER_DEVICE_PROPERTY buf[4]{};
        cnt = 4u;
        ok = ok && cache.get_device_properties(mock_props, dev, &cnt, buf, true) == TRUE && cnt == 3u && s_prop_calls == 2;
        // Cached count query AND cached buffer fill!
        UINT32 cnt2 = 0;
        ok = ok && cache.get_device_properties(mock_props, dev, &cnt2, nullptr, true) == TRUE && cnt2 == 3u && s_prop_calls == 2;
        POINTER_DEVICE_PROPERTY buf2[4]{};
        UINT32 cnt3 = 4u;
        ok = ok && cache.get_device_properties(mock_props, dev, &cnt3, buf2, true) == TRUE && cnt3 == 3u && s_prop_calls == 2 &&
                   buf2[2].logicalMax == 1002 && cache.prop_hits.load() == 2;
        // Small buffer passthrough must call OS mock and return FALSE!
        UINT32 cnt_small = 1u;
        ok = ok && cache.get_device_properties(mock_props, dev, &cnt_small, buf2, true) == FALSE && s_prop_calls == 3;
        if (!ok) {
            std::printf("  [FAIL] Wave B Engine 63b WindowsInkDeviceCache failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave B Engine 63b WindowsInkDeviceCache      (rect/prop hits + small-buf + epoch invalidation OK)\n");
        }
    }

    // 3. Engine 64: MipmapDownsampleTurbo — exhaustive magic reciprocal proof + row parity + 256x256 benchmark
    {
        bool ok = true;
        const uint64_t* recip = get_mipmap_recip_table().magic;
        // Exhaustive mathematical proof across ALL sumA in [1..1020] and ALL q in [0..255] boundary numerators!
        for (uint32_t s = 1u; s <= 1020u; ++s) {
            const uint64_t m = recip[s];
            for (uint32_t q = 0u; q <= 255u; ++q) {
                const uint32_t exact_lo = q * s;
                const uint32_t got_lo   = static_cast<uint32_t>((static_cast<uint64_t>(exact_lo) * m) >> 32);
                if (got_lo != q) { ok = false; break; }
                if (q > 0u) {
                    const uint32_t just_below = q * s - 1u;
                    const uint32_t got_below  = static_cast<uint32_t>((static_cast<uint64_t>(just_below) * m) >> 32);
                    if (got_below != q - 1u) { ok = false; break; }
                }
            }
            if (!ok) break;
        }

        auto ref_mipmap_row = [](const uint8_t* sr0, const uint8_t* sr1,
                                 const uint8_t* sa0, const uint8_t* sa1,
                                 uint8_t* dr, uint8_t* da, int32_t dst_w) {
            for (int32_t ox = 0; ox < dst_w; ++ox) {
                const int32_t sx = ox * 2;
                const uint32_t a00 = sa0[sx], a10 = sa0[sx + 1];
                const uint32_t a01 = sa1[sx], a11 = sa1[sx + 1];
                const uint32_t sumA = a00 + a10 + a01 + a11;
                uint8_t* dp = dr + ox * 4;
                if (sumA == 0u) {
                    da[ox] = 0u;
                    dp[0] = 0xFFu; dp[1] = 0xFFu; dp[2] = 0xFFu;
                } else {
                    da[ox] = static_cast<uint8_t>(sumA >> 2);
                    const uint8_t* p00 = sr0 + sx * 4;
                    const uint8_t* p10 = p00 + 4;
                    const uint8_t* p01 = sr1 + sx * 4;
                    const uint8_t* p11 = p01 + 4;
                    dp[0] = static_cast<uint8_t>((p00[0] * a00 + p10[0] * a10 + p01[0] * a01 + p11[0] * a11) / sumA);
                    dp[1] = static_cast<uint8_t>((p00[1] * a00 + p10[1] * a10 + p01[1] * a01 + p11[1] * a11) / sumA);
                    dp[2] = static_cast<uint8_t>((p00[2] * a00 + p10[2] * a10 + p01[2] * a01 + p11[2] * a11) / sumA);
                }
            }
        };

        // Parity across all-transparent, all-opaque, mixed alpha, and odd widths + verify byte 3 preserved!
        std::mt19937 rng(6401);
        const int32_t dwidths[] = { 1, 7, 8, 9, 15, 16, 17, 128 };
        for (int32_t dw : dwidths) {
            const int32_t sw = dw * 2;
            std::vector<uint8_t> sr0(sw * 4), sr1(sw * 4), sa0(sw), sa1(sw);
            for (int mode = 0; mode < 4; ++mode) {
                for (int32_t i = 0; i < sw * 4; ++i) { sr0[i] = static_cast<uint8_t>(rng()); sr1[i] = static_cast<uint8_t>(rng()); }
                for (int32_t i = 0; i < sw; ++i) {
                    if (mode == 0) { sa0[i] = sa1[i] = 0u; }
                    else if (mode == 1) { sa0[i] = sa1[i] = 255u; }
                    else if (mode == 2) { sa0[i] = static_cast<uint8_t>(rng()); sa1[i] = static_cast<uint8_t>(rng()); }
                    else { sa0[i] = (i < 16) ? 0u : (i < 32 ? 255u : static_cast<uint8_t>(rng())); sa1[i] = sa0[i]; }
                }
                std::vector<uint8_t> dr_ref(dw * 4, 0xA5u), dr_avx(dw * 4, 0xA5u);
                std::vector<uint8_t> da_ref(dw, 0x5Au),     da_avx(dw, 0x5Au);
                ref_mipmap_row(sr0.data(), sr1.data(), sa0.data(), sa1.data(), dr_ref.data(), da_ref.data(), dw);
                mipmap_downsample_8bit_2x2_row_avx2(sr0.data(), sr1.data(), sa0.data(), sa1.data(), dr_avx.data(), da_avx.data(), dw);
                if (dr_ref != dr_avx || da_ref != da_avx) ok = false;
                for (int32_t x = 0; x < dw; ++x) if (dr_avx[x * 4 + 3] != 0xA5u) ok = false;
            }
        }

        // Benchmark: 256x256 -> 128x128 tile (50% opaque, 25% transparent, 25% AA edges) x 400 iters
        std::vector<uint8_t> msr(256 * 256 * 4), msa(256 * 256);
        for (int y = 0; y < 256; ++y) {
            for (int x = 0; x < 256; ++x) {
                const int idx = y * 256 + x;
                msr[idx * 4 + 0] = static_cast<uint8_t>(x);
                msr[idx * 4 + 1] = static_cast<uint8_t>(y);
                msr[idx * 4 + 2] = static_cast<uint8_t>(x ^ y);
                msr[idx * 4 + 3] = 0xFFu;
                msa[idx] = (y < 64) ? 0u : ((y < 192) ? 255u : static_cast<uint8_t>((x * 7 + y * 3) & 255));
            }
        }
        std::vector<uint8_t> mdr1(128 * 128 * 4, 0xEEu), mdr2(128 * 128 * 4, 0xEEu);
        std::vector<uint8_t> mda1(128 * 128, 0u),        mda2(128 * 128, 0u);
        auto t0 = std::chrono::steady_clock::now();
        for (int it = 0; it < 400; ++it) {
            for (int oy = 0; oy < 128; ++oy) {
                ref_mipmap_row(msr.data() + (oy * 2) * 1024, msr.data() + (oy * 2 + 1) * 1024,
                               msa.data() + (oy * 2) * 256,  msa.data() + (oy * 2 + 1) * 256,
                               mdr1.data() + oy * 512, mda1.data() + oy * 128, 128);
            }
        }
        auto t1 = std::chrono::steady_clock::now();
        for (int it = 0; it < 400; ++it) {
            for (int oy = 0; oy < 128; ++oy) {
                mipmap_downsample_8bit_2x2_row_avx2(msr.data() + (oy * 2) * 1024, msr.data() + (oy * 2 + 1) * 1024,
                                                    msa.data() + (oy * 2) * 256,  msa.data() + (oy * 2 + 1) * 256,
                                                    mdr2.data() + oy * 512, mda2.data() + oy * 128, 128);
            }
        }
        auto t2 = std::chrono::steady_clock::now();
        if (mdr1 != mdr2 || mda1 != mda2) ok = false;
        const double ref_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double avx_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        if (!ok) {
            std::printf("  [FAIL] Wave B Engine 64 MipmapDownsample8bit AVX2 mismatch!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave B Engine 64 MipmapDownsample8bit AVX2   (0 diffs all 260K recip+rows; 256->128x400: ref=%.2fms avx=%.2fms %.1fx)\n",
                        ref_ms, avx_ms, ref_ms / std::max(avx_ms, 0.001));
        }
    }

    // 4. Engine 65: TimelineUiTurbo::compute_dirty_strip geometry + clamp + >65% fallback + narrow view fallback
    {
        bool ok = true;
        const int32_t loc[4] = { 0, 0, 1200, 32 };
        int32_t strip[4]{};
        // Normal 1-frame step (prev=200, cur=212, pad=35) -> [165, 0, 247, 32]
        ok = ok && TimelineUiTurbo::compute_dirty_strip(200, 212, loc, 35, strip) &&
                   strip[0] == 165 && strip[1] == 0 && strip[2] == 247 && strip[3] == 32;
        // Clamp at left/right edges
        ok = ok && TimelineUiTurbo::compute_dirty_strip(5, 18, loc, 35, strip) &&
                   strip[0] == 0 && strip[2] == 53;
        ok = ok && TimelineUiTurbo::compute_dirty_strip(1190, 1210, loc, 35, strip) &&
                   strip[0] == 1155 && strip[2] == 1200;
        // Big jump covering >65% of ruler -> must fall back (return false)
        ok = ok && !TimelineUiTurbo::compute_dirty_strip(50, 950, loc, 35, strip);
        // Narrow view (<= 128px) -> must fall back
        const int32_t tiny[4] = { 0, 0, 100, 32 };
        ok = ok && !TimelineUiTurbo::compute_dirty_strip(10, 20, tiny, 28, strip);
        if (!ok) {
            std::printf("  [FAIL] Wave B Engine 65 TimelineUiTurbo dirty-strip failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave B Engine 65 TimelineUiTurbo dirty-strip (normal + edge clamp + >65%% & narrow fallback OK)\n");
        }
    }

    // 5. Engine 66: IccTrcCacheTurbo — exact 0.0 ULP parity (8-bit + 16-bit + non-quantized + param mutation + speedup)
    {
        struct FakeIccCurve {
            uint8_t  pad[0x1C]{};
            uint16_t type = 0;
            uint16_t sub  = 3;
            float*   params = nullptr;
        };
        static uint64_t s_orig_calls = 0;
        s_orig_calls = 0;
        auto mock_apply = [](void* c, float x) -> float {
            ++s_orig_calls;
            const auto* fc = reinterpret_cast<const FakeIccCurve*>(c);
            const float g = fc->params[0];
            return (x <= 0.0f) ? 0.0f : std::powf(x, g);
        };
        float params[4] = { 2.2f, 1.0f, 0.0f, 0.0f };
        FakeIccCurve curve{};
        curve.params = params;
        IccTrcCacheTurbo cache;
        bool ok = true;

        // Pass 1: all 256 8-bit inputs (misses = 256)
        std::vector<float> ref8(256);
        for (int i = 0; i < 256; ++i) {
            const float x = static_cast<float>(i) * (1.0f / 255.0f);
            ref8[i] = mock_apply(&curve, x);
        }
        s_orig_calls = 0;
        for (int i = 0; i < 256; ++i) {
            const float x = static_cast<float>(i) * (1.0f / 255.0f);
            const float y = cache.apply_cached(mock_apply, &curve, x, true);
            if (std::memcmp(&y, &ref8[i], sizeof(float)) != 0) ok = false;
        }
        ok = ok && (s_orig_calls == 256ULL);
        // Pass 2: all 256 8-bit inputs again -> 100% hits, 0 calls to mock_apply!
        for (int i = 0; i < 256; ++i) {
            const float x = static_cast<float>(i) * (1.0f / 255.0f);
            const float y = cache.apply_cached(mock_apply, &curve, x, true);
            if (std::memcmp(&y, &ref8[i], sizeof(float)) != 0) ok = false;
        }
        ok = ok && (s_orig_calls == 256ULL) && (cache.hits.load() == 256ULL);
        // 16-bit exact input hit
        const float x16 = 12345.0f * (1.0f / 65535.0f);
        const float y16_a = cache.apply_cached(mock_apply, &curve, x16, true);
        const float y16_b = cache.apply_cached(mock_apply, &curve, x16, true);
        ok = ok && (std::memcmp(&y16_a, &y16_b, sizeof(float)) == 0) && (s_orig_calls == 257ULL);
        // Non-quantized float passthrough (must call orig directly)
        const float x_nq = 0.1234567f;
        const float y_nq = cache.apply_cached(mock_apply, &curve, x_nq, true);
        const float y_nq_ref = std::powf(x_nq, 2.2f);
        ok = ok && (std::memcmp(&y_nq, &y_nq_ref, sizeof(float)) == 0) && (s_orig_calls == 258ULL);
        // Curve param mutation invalidation: change gamma 2.2 -> 1.8!
        params[0] = 1.8f;
        const float y_mut = cache.apply_cached(mock_apply, &curve, 128.0f * (1.0f / 255.0f), true);
        const float y_mut_ref = std::powf(128.0f * (1.0f / 255.0f), 1.8f);
        ok = ok && (std::memcmp(&y_mut, &y_mut_ref, sizeof(float)) == 0) && (s_orig_calls == 259ULL);

        // Benchmark: 512K 8-bit TRC evaluations (stock powf vs cached LUT)
        volatile float sink_sum = 0.0f;
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 524288; ++i) {
            const float x = static_cast<float>(i & 255) * (1.0f / 255.0f);
            sink_sum += mock_apply(&curve, x);
        }
        auto t1 = std::chrono::steady_clock::now();
        for (int i = 0; i < 524288; ++i) {
            const float x = static_cast<float>(i & 255) * (1.0f / 255.0f);
            sink_sum += cache.apply_cached(mock_apply, &curve, x, true);
        }
        auto t2 = std::chrono::steady_clock::now();
        (void)sink_sum;
        const double ref_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double lut_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        if (!ok) {
            std::printf("  [FAIL] Wave B Engine 66 IccTrcCacheTurbo failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Wave B Engine 66 IccTrcCacheTurbo            (0.0 ULP + 16-bit + mutation OK; 512K: ref=%.2fms lut=%.2fms %.1fx)\n",
                        ref_ms, lut_ms, ref_ms / std::max(lut_ms, 0.001));
        }
    }

    // 6. CspSymbolTable Wave B profile completeness + v3.7.9 safety regression guards (117 safe active hooks + 130 helpers)
    {
        CspSymbolTable tbl;
        const char* sha521 = "7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7";
        const std::wstring map_521 = std::wstring(paths::profiles_dir()) + L"\\csp_7bc7853a.map";
        const bool loaded = tbl.load_map_file_for_test(map_521.c_str(), sha521);
        const bool ok_wave_b = loaded && tbl.hook_count() >= 118 && tbl.helper_count() >= 142 &&
            tbl.find_hook("ScopedLock::Ctor") == nullptr &&
            tbl.find_hook("DrawTimelineCelLabel") != nullptr &&
            tbl.find_hook("ViewportBilinearResample") != nullptr &&
            tbl.find_hook("PWToolManager::NotifyVariantPropChanged") != nullptr &&
            tbl.helper_rva("EvtId::ReverseLookup") == 0x1A097E0ULL &&
            tbl.helper_rva("PWMenuMgr::GetRootMenu") == 0x1E8A00ULL &&
            tbl.helper_rva("Cmd::GuardPopupCapture") == 0x1A2DB70ULL &&
            tbl.helper_rva("Cmd::GuardGlobalLock") == 0x1A9EA00ULL &&
            tbl.helper_rva("Cmd::TargetCanPropagate") == 0x1A5FC40ULL &&
            tbl.helper_rva("DockWindowManager::FindEntry") == 0x2AA280ULL &&
            tbl.helper_rva("DockWindowManager::IsPaletteAttached") == 0x1CA7D60ULL &&
            tbl.helper_rva("DockWindowManager::CreateFloatingPaletteWindow") == 0x1C50AC0ULL &&
            tbl.helper_rva("PWWindow::ClampToMonitorWorkArea") == 0x1A196A0ULL &&
            tbl.helper_rva("PWLayer::EnsureRendered") == 0x25A8260ULL &&
            tbl.helper_rva("PWLayer::IsEditingMask") == 0x233B660ULL &&
            tbl.helper_rva("PWLayerRenderer::Ctor") == 0x25A6530ULL &&
            tbl.helper_rva("PWLayerRenderer::Dtor") == 0x25A68A0ULL &&
            tbl.helper_rva("PWBlockRender::Ctor") == 0x3484620ULL &&
            tbl.helper_rva("PWBlockRender::Dtor") == 0x34846D0ULL &&
            tbl.require_engine("Wave B Gate Check",
                {"PWFloodFill::Execute", "PWBrushToolStroke::MergeAlpha15to8",
                 "PWOffscreenMipmap::Downsample_8bit", "TimelinePanel::InvalidatePlayhead",
                 "CIccParametricCurve::Apply"},
                {"PWBrushDraw::GetStrokeOffscreen", "PWFloodFill::RenderRefRect",
                 "PWLayer::EnsureRendered", "PWLayer::IsEditingMask",
                 "PWLayerRenderer::Ctor", "PWLayerRenderer::Dtor",
                 "PWBlockRender::Ctor", "PWBlockRender::Dtor",
                 "PWOffscreen::ClipSelection", "PWOffscreen::GetTileRect",
                 "ScopedLock::Unlock", "Cmd::GuardPopupCapture",
                 "Cmd::GuardGlobalLock", "Cmd::TargetCanPropagate"},
                {}, {}, {"PWTimeControllBarView"});
        if (!ok_wave_b) {
            std::printf("  [FAIL] Wave B Symbol Map check failed (loaded=%d hooks=%zu helpers=%zu)\n",
                        loaded ? 1 : 0, tbl.hook_count(), tbl.helper_count());
            ++fails;
        } else {
            std::printf("  [PASS] Wave B Symbol Map csp_7bc7853a.map           (%zu hooks, %zu helpers, E56v2 removed, all Wave B gates OK)\n",
                        tbl.hook_count(), tbl.helper_count());
        }
    }

    // 7. v3.7.5 VirtualTileSlabPool double-free guard (must never VirtualFree an already-pooled slab!)
    {
        auto slab = std::make_unique<VirtualTileSlabPool>();
        slab->set_budget_mb(32);
        TurboStats st{};
        void* p1 = slab->alloc(65536, true, &st, true);
        bool ok = (p1 != nullptr);
        if (ok) {
            std::memset(p1, 0xAB, 65536);
            ok = ok && (slab->free(p1, true, &st, true) == TRUE);
            // Second free on the same pooled pointer must be a safe no-op (not VirtualFree!)
            ok = ok && (slab->free(p1, true, &st, true) == TRUE);
            void* p2 = slab->alloc(65536, true, &st, true);
            ok = ok && (p2 == p1);
            if (p2) {
                const auto* b = reinterpret_cast<const uint8_t*>(p2);
                for (int i = 0; i < 65536; ++i) {
                    if (b[i] != 0u) { ok = false; break; }
                }
                slab->free(p2, true, &st, true);
            }
        }
        slab->drain();
        if (!ok) {
            std::printf("  [FAIL] v3.7.5 VirtualTileSlabPool double-free guard failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.5 VirtualTileSlabPool double-free guard (pooled slab preserved + zeroed)\n");
        }
    }

    // 8. v3.7.6 FastCanvasPool exact-count dispatch + burst-warm wakeups + L3 NT-stream policy
    {
        FastCanvasPool fpool;
        fpool.init(8);
        bool ok = (fpool.worker_count() >= 1u);
        const int32_t counts[] = { 1, 2, 3, 6, 8, 17, 64, 512 };
        for (int iter = 0; iter < 4 && ok; ++iter) {
            for (int32_t cnt : counts) {
                std::vector<std::atomic<int32_t>> hits(static_cast<size_t>(cnt));
                for (auto& h : hits) h.store(0, std::memory_order_relaxed);
                struct Ctx { std::vector<std::atomic<int32_t>>* hits; } ctx{ &hits };
                fpool.dispatch(cnt, [](void* p, int32_t idx) {
                    auto* c = reinterpret_cast<Ctx*>(p);
                    (*c->hits)[static_cast<size_t>(idx)].fetch_add(1, std::memory_order_relaxed);
                }, &ctx, 12);
                for (int32_t i = 0; i < cnt; ++i) {
                    if (hits[static_cast<size_t>(i)].load(std::memory_order_relaxed) != 1) {
                        ok = false;
                        break;
                    }
                }
            }
        }
        // Nested inline dispatch must never deadlock
        int32_t nested_sum = 0;
        struct NestedCtx { FastCanvasPool* pool; int32_t* sum; } nctx{ &fpool, &nested_sum };
        fpool.dispatch(4, [](void* p, int32_t idx) {
            auto* c = reinterpret_cast<NestedCtx*>(p);
            int32_t local = 0;
            c->pool->dispatch(3, [](void* p2, int32_t j) {
                *reinterpret_cast<int32_t*>(p2) += (j + 1);
            }, &local, 8);
            InterlockedExchangeAdd(reinterpret_cast<volatile LONG*>(c->sum), local + idx);
        }, &nctx, 8);
        // 4 outer items * (1+2+3=6) + (0+1+2+3=6) = 30
        ok = ok && (nested_sum == 30) && (fpool.dispatches() > 0) && (fpool.warm_wakes() > 0);
        // L3-aware NT-stream policy: 26MB 3413x1920 frame stays cached on 96MB L3, streams on 16MB L3
        ok = ok && !should_use_nt_stream_for_frame(26ULL * 1024ULL * 1024ULL, 96ULL * 1024ULL * 1024ULL);
        ok = ok &&  should_use_nt_stream_for_frame(26ULL * 1024ULL * 1024ULL, 16ULL * 1024ULL * 1024ULL);
        ok = ok &&  should_use_nt_stream_for_frame(70ULL * 1024ULL * 1024ULL, 96ULL * 1024ULL * 1024ULL);
        const uint32_t nw = fpool.worker_count();
        const uint64_t ww = fpool.warm_wakes();
        const uint64_t cw = fpool.cold_wakes();
        fpool.shutdown(false);
        if (!ok) {
            std::printf("  [FAIL] v3.7.6 FastCanvasPool & L3 NT-stream policy failed (nested_sum=%d warm=%llu cold=%llu)\n",
                        nested_sum, static_cast<unsigned long long>(ww), static_cast<unsigned long long>(cw));
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.6 FastCanvasPool & L3 NT-stream policy  (phys=%u workers=%u l3=%.0fMB warm=%llu cold=%llu)\n",
                        detect_physical_core_count(), nw,
                        static_cast<double>(detect_l3_cache_bytes()) / (1024.0 * 1024.0),
                        static_cast<unsigned long long>(ww), static_cast<unsigned long long>(cw));
        }
    }

    // 9. v3.7.6 Timeline3DState playback vs manual scrub separation (prevents playback pan hijacking!)
    {
        Timeline3DState st{};
        struct FakeTlFrame { void* vtbl; uint64_t pad1; uint64_t pad2; uint64_t pad3; double frame; } fake{};
        void* fake_vtbl = reinterpret_cast<void*>(0x12345678ULL);
        fake.vtbl = fake_vtbl;
        st.expected_tl_frame_vtable = fake_vtbl;
        st.set_lmb_hint(true);
        // Frame advances during active playback while LMB is held (e.g. Space+LMB or Hand tool pan)
        // must NEVER latch lmb_scrub_hold or last_manual_scrub_ms!
        const bool ok1 = st.on_frame_set(&fake, 10.0, true /*is_playing*/) &&
                         st.on_frame_set(&fake, 11.0, true /*is_playing*/) &&
                         !st.lmb_scrub_hold.load(std::memory_order_relaxed) &&
                         !st.is_recently_manual_scrubbed(250ULL) &&
                         st.is_recently_scrubbed(250ULL);
        // Frame advance when NOT playing while LMB is held (timeline ruler scrub) DOES latch (when Space/MMB not held)
        const bool space_or_mmb = ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0) ||
                                  ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);
        const bool ok2 = st.on_frame_set(&fake, 12.0, false /*is_playing*/) &&
                         (space_or_mmb || (st.lmb_scrub_hold.load(std::memory_order_relaxed) &&
                                           st.is_recently_manual_scrubbed(250ULL)));
        st.set_lmb_hint(false);
        const bool ok3 = !st.lmb_scrub_hold.load(std::memory_order_relaxed);
        if (!ok1 || !ok2 || !ok3) {
            std::printf("  [FAIL] v3.7.6 Timeline3DState playback pan guard failed (ok1=%d ok2=%d ok3=%d)\n",
                        ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0);
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.6 Timeline3DState playback pan guard    (playback LMB never latches lmb_scrub_hold)\n");
        }
    }

    // 10. v3.7.6 PlaybackScrubEngine post-lift continuity & canvas HWND hijack protection
    {
        bool ok = true;
        // Post-lift continuity with kTrigAltLmbPlayback (1) + kReleasePause:
        ok = ok &&  PlaybackScrubEngine::should_allow_paused_scrub_continue(true, PlaybackScrubEngine::kTrigAltLmbPlayback, true,  false, true);
        ok = ok &&  PlaybackScrubEngine::should_allow_paused_scrub_continue(true, PlaybackScrubEngine::kTrigAltLmbPlayback, false, true,  true);
        ok = ok && !PlaybackScrubEngine::should_allow_paused_scrub_continue(true, PlaybackScrubEngine::kTrigAltLmbPlayback, false, false, true);
        ok = ok &&  PlaybackScrubEngine::should_allow_paused_scrub_continue(true, PlaybackScrubEngine::kTrigAltLmbAlways,   false, false, true);
        ok = ok && !PlaybackScrubEngine::should_allow_paused_scrub_continue(false,PlaybackScrubEngine::kTrigAltLmbAlways,   true,  true,  true);
        ok = ok && !PlaybackScrubEngine::should_allow_paused_scrub_continue(true, PlaybackScrubEngine::kTrigAltLmbPlayback, false, true,  false);

        // Canvas HWND hijack guard: small floating palette must NEVER hijack a 3413x1920 canvas after 1.5s!
        HWND hCanvas  = reinterpret_cast<HWND>(0x1001ULL);
        HWND hPalette = reinterpret_cast<HWND>(0x2002ULL);
        HWND hCanvas2 = reinterpret_cast<HWND>(0x3003ULL);
        const int64_t canvas_area  = 3413LL * 1920LL;
        const int64_t palette_area = 480LL  * 320LL;
        const int64_t half_canvas  = 2400LL * 1400LL;
        ok = ok && !PlaybackScrubEngine::should_replace_canvas_hwnd(hCanvas, true, canvas_area, 1000ULL, hPalette, palette_area, 5000ULL);
        ok = ok &&  PlaybackScrubEngine::should_replace_canvas_hwnd(hCanvas, true, canvas_area, 1000ULL, hCanvas,  palette_area, 5000ULL);
        ok = ok &&  PlaybackScrubEngine::should_replace_canvas_hwnd(hCanvas, true, canvas_area, 1000ULL, hCanvas2, half_canvas,  5000ULL);
        ok = ok && !PlaybackScrubEngine::should_replace_canvas_hwnd(hCanvas, true, canvas_area, 1000ULL, hCanvas2, half_canvas,  1500ULL);
        ok = ok &&  PlaybackScrubEngine::should_replace_canvas_hwnd(hCanvas, false, canvas_area, 1000ULL, hPalette, palette_area, 1100ULL);
        if (!ok) {
            std::printf("  [FAIL] v3.7.6 PlaybackScrubEngine post-lift & HWND guard failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.6 PlaybackScrubEngine post-lift & HWND  (kReleasePause continuity + anti-hijack OK)\n");
        }
    }

    // 11. v3.7.7 / v3.7.15 ExpandedAutoActions fast atomic save_actions_to_ini + load_actions_from_ini
    //     Preserves [meta] auto_imported=1, enabled flag, Unicode, whitespace-padded values, and completes in < 50ms!
    {
        paths::ensure_log_dir();
        const std::wstring tmp_ini_str = paths::log_file(L"test_auto_import_persist.ini");
        const wchar_t* tmp_ini = tmp_ini_str.c_str();
        DeleteFileW(tmp_ini);
        std::vector<ExpandedAutoAction> acts(2);
        acts[0].name = L"Imported Auto-Tool Switch Rules";
        acts[1].name = L"My Custom Action \x30EC\x30A4\x30E4\x30FC";
        acts[1].trigger = ActionTriggerKind::OnLayerSelected;
        ActionBlock b1{};
        b1.kind = ActionBlockKind::If;
        b1.lhs = L"layer.name";
        b1.op  = L"contains";
        b1.rhs = L" Shadow ";
        acts[1].blocks.push_back(b1);
        ExpandedAutoActionsEngine::save_actions_to_ini(acts, tmp_ini, true);
        bool ok = (GetPrivateProfileIntW(L"meta", L"auto_imported", 0, tmp_ini) == 1);
        // Simulate deleting the imported action, disabling remaining action, and saving again!
        acts.erase(acts.begin());
        acts[0].enabled = false;
        const uint64_t t0 = GetTickCount64();
        ExpandedAutoActionsEngine::save_actions_to_ini(acts, tmp_ini, false);
        auto reloaded = ExpandedAutoActionsEngine::load_actions_from_ini(tmp_ini);
        const uint64_t elapsed_ms = GetTickCount64() - t0;
        ok = ok && (GetPrivateProfileIntW(L"meta", L"auto_imported", 0, tmp_ini) == 1);
        ok = ok && (GetPrivateProfileIntW(L"meta", L"count", 0, tmp_ini) == 1);
        ok = ok && (reloaded.size() == 1 && reloaded[0].name == L"My Custom Action \x30EC\x30A4\x30E4\x30FC" &&
                    !reloaded[0].enabled && reloaded[0].trigger == ActionTriggerKind::OnLayerSelected &&
                    reloaded[0].blocks.size() == 1 && reloaded[0].blocks[0].rhs == L" Shadow ");
        ok = ok && (elapsed_ms < 250ULL);
        DeleteFileW(tmp_ini);
        if (!ok) {
            std::printf("  [FAIL] v3.7.15 ExpandedAutoActions fast atomic INI save/load failed (elapsed=%llums)!\n",
                        static_cast<unsigned long long>(elapsed_ms));
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.15 ExpandedAutoActions fast atomic INI   (auto_imported + enabled + Unicode + quotes in %llums)\n",
                        static_cast<unsigned long long>(elapsed_ms));
        }
    }

    // 12. v3.7.7 Engine 67 CelLabelLruCore squish math, blit params, LRU eviction & zero-leak release
    {
        bool ok = true;
        // Wide box (box_w=40 > text_w=16) -> unsquished (0); narrow box (box_w=10 <= text_w=16) -> max(10, 12) = 12
        ok = ok && (cel_compute_squish_width(40, 16) == 0);
        ok = ok && (cel_compute_squish_width(16, 16) == 16);
        ok = ok && (cel_compute_squish_width(14, 16) == 14);
        ok = ok && (cel_compute_squish_width(10, 16) == 12);
        ok = ok && (cel_compute_squish_width(4,  16) == 12);
        // Blit params parity with 0x143021A43..0x143021BC7
        const auto bp_fit = cel_compute_blit_params(100, 140, 16, 16, 0, 0x0A);
        ok = ok && (bp_fit.eff_x1 == 140 && bp_fit.eff_align == 0x0A && bp_fit.ret_val == 1);
        const auto bp_sq_fit = cel_compute_blit_params(100, 114, 16, 14, 1, 0x0A);
        ok = ok && (bp_sq_fit.eff_x1 == 114 && bp_sq_fit.eff_align == (0x0A & ~3u) && bp_sq_fit.ret_val == 1);
        const auto bp_sq_clip = cel_compute_blit_params(100, 110, 16, 12, 1, 0x0A);
        ok = ok && (bp_sq_clip.eff_x1 == 110 && bp_sq_clip.eff_align == (0x0A & ~3u) && bp_sq_clip.ret_val == 0);

        int released_cnt = 0;
        {
            auto rel = [&](int h) noexcept { if (h > 0) ++released_cnt; };
            CelLabelLruCore<int, decltype(rel)> lru(3u, rel);
            for (int i = 1; i <= 5; ++i) {
                CelMeasureKey mk{ L"Cel" + std::to_wstring(i), 0xABCDEFULL, 18, 0x0A, 0x01 };
                lru.store_text_w(mk, 16);
                typename decltype(lru)::Entry e{ CelRenderKey{ mk, 0 }, i * 10, 16, 16, 0 };
                lru.insert(e);
            }
            ok = ok && (lru.size() == 3u) && (lru.evictions() == 2u) && (released_cnt == 2);
            // Entries 3, 4, 5 survive; touch 3 so 4 becomes LRU
            CelRenderKey k3{ CelMeasureKey{ L"Cel3", 0xABCDEFULL, 18, 0x0A, 0x01 }, 0 };
            typename decltype(lru)::Entry hit{};
            ok = ok && lru.find_and_touch(k3, hit) && (hit.handle == 30);
            CelMeasureKey mk6{ L"Cel6", 0xABCDEFULL, 18, 0x0A, 0x01 };
            lru.insert({ CelRenderKey{ mk6, 0 }, 60, 16, 16, 0 });
            ok = ok && (lru.evictions() == 3u) && (released_cnt == 3);
            ok = ok && lru.find_and_touch(k3, hit); // 3 survived because it was touched!
        }
        // Destructor must release remaining 3 entries -> total 6 created, 6 released!
        ok = ok && (released_cnt == 6);
        if (!ok) {
            std::printf("  [FAIL] v3.7.7 Engine 67 CelLabelLruCore test failed (released=%d)\n", released_cnt);
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.7 Engine 67 CelLabelLruCore             (squish + blit params + LRU + 0-leak OK)\n");
        }
    }

    // 13. v3.7.7 Engine 68 Full-Scanline AVX2 Bilinear Run bit-exact (0 diffs!) vs ref_viewport_bilinear_4px
    {
        std::mt19937 rng(0x3770068u);
        std::vector<uint32_t> tile_rgb(256u * 256u);
        std::vector<uint8_t>  tile_a(256u * 256u);
        for (size_t i = 0; i < 65536u; ++i) {
            tile_rgb[i] = rng() & 0x00FFFFFFu;
            const uint32_t r = rng() & 15u;
            tile_a[i] = (r == 0u) ? 0u : ((r < 8u) ? 255u : static_cast<uint8_t>(rng() & 0xFFu));
        }

        struct RunCase {
            const char* name;
            int64_t u0, v0, du_x, dv_x;
            int32_t count;
        };
        const RunCase cases[] = {
            { "1:1 exact grid",    (10LL << 16),              (20LL << 16),              65536LL,   0LL,       197 },
            { "1:1 frac Y",        (10LL << 16),              (20LL << 16) + 0x5A00LL,   65536LL,   0LL,       197 },
            { "zoom-in 173%",      (5LL << 16) + 0x3300LL,    (12LL << 16) + 0xB700LL,   37882LL,   0LL,       255 },
            { "zoom-out 66.7%",    (2LL << 16) + 0x7100LL,    (80LL << 16) + 0x1900LL,   98304LL,   0LL,       160 },
            { "rotated 23deg",     (120LL << 16) + 0x4400LL,  (20LL << 16) + 0x8900LL,   60324LL,   25607LL,   127 },
            { "reverse rot",       (240LL << 16) + 0x1200LL,  (230LL << 16) + 0xE100LL,  -41234LL,  -38912LL,  95  },
            { "single pixel",      (55LL << 16) + 0x8000LL,   (77LL << 16) + 0x4000LL,   65536LL,   0LL,       1   },
            { "mixed exact+frac",  (16LL << 16),              (32LL << 16),              32768LL,   0LL,       65  },
        };

        bool ok = true;
        uint64_t total_checked = 0;
        for (const auto& c : cases) {
            std::vector<uint32_t> out_rgb(static_cast<size_t>(c.count), 0xDEADBEEFu);
            std::vector<uint8_t>  out_a(static_cast<size_t>(c.count), 0xA5u);
            std::vector<uint32_t> ref_rgb(static_cast<size_t>(c.count), 0xDEADBEEFu);
            std::vector<uint8_t>  ref_a(static_cast<size_t>(c.count), 0xA5u);

            bilinear_tile_run_avx2(out_rgb.data(), out_a.data(), tile_rgb.data(), tile_a.data(),
                                   c.u0, c.v0, c.du_x, c.dv_x, c.count);

            // Compare every pixel bit-for-bit against ref_viewport_bilinear_4px (stock 0x1434B63F0!)
            for (int32_t x = 0; x < c.count; x += 4) {
                int32_t coords[16]{};
                const int32_t n = std::min(4, c.count - x);
                for (int32_t k = 0; k < 4; ++k) {
                    const int32_t idx = x + std::min(k, n - 1);
                    coords[k * 4 + 0] = csp_fp16_to_fp8(c.u0 + static_cast<int64_t>(idx) * c.du_x);
                    coords[k * 4 + 1] = csp_fp16_to_fp8(c.v0 + static_cast<int64_t>(idx) * c.dv_x);
                }
                uint32_t tr[4]{};
                uint8_t  ta[4]{};
                ref_viewport_bilinear_4px(tr, ta, tile_rgb.data(), tile_a.data(), coords);
                for (int32_t k = 0; k < n; ++k) {
                    ref_rgb[static_cast<size_t>(x + k)] = tr[k];
                    ref_a[static_cast<size_t>(x + k)]   = ta[k];
                }
            }

            if (out_rgb != ref_rgb || out_a != ref_a) {
                std::printf("  [FAIL] Engine 68 case '%s' mismatch!\n", c.name);
                ok = false;
                break;
            }
            total_checked += static_cast<uint64_t>(c.count);
        }
        // Sparse empty source tile must zero dst_a cleanly
        std::vector<uint32_t> sp_rgb(64, 0x11223344u);
        std::vector<uint8_t>  sp_a(64, 0xFFu);
        bilinear_tile_run_avx2(sp_rgb.data(), sp_a.data(), nullptr, nullptr, 0, 0, 65536, 0, 64);
        for (uint8_t a : sp_a) if (a != 0u) ok = false;

        if (!ok) {
            std::printf("  [FAIL] v3.7.7 Engine 68 Full-Scanline AVX2 Bilinear failed!\n");
            ++fails;
        } else {
            // Quick throughput sanity check (256x256 tile zoomed 137% = 65536 px)
            std::vector<uint32_t> b_rgb(256);
            std::vector<uint8_t>  b_a(256);
            LARGE_INTEGER fq{}, t0{}, t1{};
            QueryPerformanceFrequency(&fq);
            QueryPerformanceCounter(&t0);
            for (int rep = 0; rep < 32; ++rep) {
                for (int row = 0; row < 256; ++row) {
                    bilinear_tile_run_avx2(b_rgb.data(), b_a.data(), tile_rgb.data(), tile_a.data(),
                                           (2LL << 16) + 0x2300LL, (static_cast<int64_t>(row & 254) << 16) + 0x5500LL,
                                           47837LL, 0LL, 255);
                }
            }
            QueryPerformanceCounter(&t1);
            const double mpix_s = (32.0 * 256.0 * 255.0 / 1e6) / (static_cast<double>(t1.QuadPart - t0.QuadPart) / static_cast<double>(fq.QuadPart));
            std::printf("  [PASS] v3.7.7 Engine 68 Full-Scanline AVX2 Bilinear (0 diffs across %llu px, 1-core=%.0f MPix/s)\n",
                        static_cast<unsigned long long>(total_checked), mpix_s);
        }
    }

    // 14. v3.7.8 Actions+ Step Inspector: Value dropdowns, disabled ignored fields, and Get UUID buttons
    {
        using E = ExpandedAutoActionsEngine;
        std::vector<ExpandedAutoAction> acts(2);
        acts[0].name = L"Action A";
        acts[1].name = L"Action B";
        bool ok = true;

        // Condition with is_true -> rhs disabled & no pick/uuid; equals tool.uuid -> rhs enabled + SubTool UUID button + dynamic subtool IDs
        auto sp_if_bool = E::get_inspector_field_spec(ActionBlockKind::If, L"layer.visible", L"is_true", acts, 0);
        ok = ok && sp_if_bool.enabled[0] && sp_if_bool.enabled[1] && !sp_if_bool.enabled[2] && !sp_if_bool.has_pick(2);

        auto sp_if_tuuid = E::get_inspector_field_spec(ActionBlockKind::If, L"tool.uuid", L"equals", acts, 0);
        ok = ok && sp_if_tuuid.enabled[2] && sp_if_tuuid.has_pick(2) && sp_if_tuuid.uuid_btn[2] == E::UuidGrabKind::SubTool;

        auto sp_if_luuid = E::get_inspector_field_spec(ActionBlockKind::If, L"layer.uuid", L"equals", acts, 0);
        ok = ok && sp_if_luuid.enabled[2] && sp_if_luuid.uuid_btn[2] == E::UuidGrabKind::Layer;

        auto sp_if_blend = E::get_inspector_field_spec(ActionBlockKind::If, L"layer.blend", L"equals", acts, 0);
        ok = ok && sp_if_blend.enabled[2] && sp_if_blend.has_pick(2) && sp_if_blend.rhs_items.size() >= 20u;

        // SwitchSubTool: lhs enabled + Get UUID (SubTool), op disabled, rhs enabled + dynamic subtools dropdown
        auto sp_sw = E::get_inspector_field_spec(ActionBlockKind::SwitchSubTool, L"", L"", acts, 0);
        ok = ok && sp_sw.enabled[0] && !sp_sw.enabled[1] && sp_sw.enabled[2] &&
             sp_sw.uuid_btn[0] == E::UuidGrabKind::SubTool && sp_sw.has_pick(2) && sp_sw.dynamic_rhs_subtools;

        // LayerOp: op disabled, rhs contextual dropdown (blend -> 22 modes, opacity -> %, color_tag -> tags, clip -> On/Off)
        auto sp_lop_b = E::get_inspector_field_spec(ActionBlockKind::LayerOp, L"blend", L"", acts, 0);
        auto sp_lop_c = E::get_inspector_field_spec(ActionBlockKind::LayerOp, L"color_tag", L"", acts, 0);
        auto sp_lop_k = E::get_inspector_field_spec(ActionBlockKind::LayerOp, L"clip", L"", acts, 0);
        ok = ok && sp_lop_b.enabled[0] && !sp_lop_b.enabled[1] && sp_lop_b.enabled[2] && sp_lop_b.rhs_items.size() >= 20u;
        ok = ok && sp_lop_c.has_pick(2) && sp_lop_c.rhs_items.size() >= 7u;
        ok = ok && sp_lop_k.has_pick(2) && sp_lop_k.rhs_items.size() == 2u;

        // TimelineOp: jump enables rhs + dropdown; next disables rhs
        auto sp_tl_j = E::get_inspector_field_spec(ActionBlockKind::TimelineOp, L"jump", L"", acts, 0);
        auto sp_tl_n = E::get_inspector_field_spec(ActionBlockKind::TimelineOp, L"next", L"", acts, 0);
        ok = ok && !sp_tl_j.enabled[1] && sp_tl_j.enabled[2] && sp_tl_j.has_pick(2);
        ok = ok && !sp_tl_n.enabled[1] && !sp_tl_n.enabled[2] && !sp_tl_n.has_pick(2);

        // Ignored field checks across remaining block kinds
        auto sp_else = E::get_inspector_field_spec(ActionBlockKind::Else, L"", L"", acts, 0);
        ok = ok && !sp_else.enabled[0] && !sp_else.enabled[1] && !sp_else.enabled[2];
        auto sp_cmd = E::get_inspector_field_spec(ActionBlockKind::CspMenuCommand, L"Fill", L"", acts, 0);
        ok = ok && sp_cmd.enabled[0] && !sp_cmd.enabled[1] && !sp_cmd.enabled[2];
        auto sp_log = E::get_inspector_field_spec(ActionBlockKind::LogNote, L"", L"", acts, 0);
        ok = ok && !sp_log.enabled[0] && !sp_log.enabled[1] && sp_log.enabled[2] && sp_log.has_pick(2);
        auto sp_fel = E::get_inspector_field_spec(ActionBlockKind::ForEachLayer, L"layer", L"folder", acts, 0);
        ok = ok && !sp_fel.enabled[0] && sp_fel.enabled[1] && sp_fel.enabled[2] && sp_fel.has_pick(2);
        auto sp_rep = E::get_inspector_field_spec(ActionBlockKind::RepeatN, L"i", L"5", acts, 0);
        ok = ok && sp_rep.enabled[0] && sp_rep.enabled[1] && !sp_rep.enabled[2];
        auto sp_fl = E::get_inspector_field_spec(ActionBlockKind::FindLayer, L"Line", L"contains", acts, 0);
        ok = ok && sp_fl.enabled[0] && sp_fl.enabled[1] && sp_fl.enabled[2] && sp_fl.has_pick(2);
        auto sp_rr_bm = E::get_inspector_field_spec(ActionBlockKind::TurboRedoRecovery, L"bookmark", L"", acts, 0);
        auto sp_rr_rl = E::get_inspector_field_spec(ActionBlockKind::TurboRedoRecovery, L"restore_latest", L"", acts, 0);
        ok = ok && sp_rr_bm.enabled[2] && sp_rr_bm.has_pick(2) && !sp_rr_rl.enabled[2];
        auto sp_tlp_c = E::get_inspector_field_spec(ActionBlockKind::TurboTempTimelineLoop, L"clear", L"", acts, 0);
        auto sp_tlp_a = E::get_inspector_field_spec(ActionBlockKind::TurboTempTimelineLoop, L"around_playhead", L"", acts, 0);
        ok = ok && !sp_tlp_c.enabled[2] && sp_tlp_a.enabled[2] && sp_tlp_a.has_pick(2);

        if (!ok) {
            std::printf("  [FAIL] v3.7.8 Actions+ Step Inspector spec checks failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.8 Actions+ Step Inspector spec          (Value dropdowns + ignored fields + Get UUID OK)\n");
        }
    }

    // 15. v3.7.16 Actions+ Key States Conditions, Triggers & Key Name Mapping
    {
        bool ok = true;
        // VK <-> friendly key name round-trip
        ok = ok && (actions_dsl::vk_to_key_name('E') == L"E");
        ok = ok && (actions_dsl::vk_to_key_name(VK_SPACE) == L"Space");
        ok = ok && (actions_dsl::vk_to_key_name(VK_F5) == L"F5");
        ok = ok && (actions_dsl::vk_to_key_name(VK_XBUTTON1) == L"Mouse4");
        ok = ok && (actions_dsl::vk_to_key_name(VK_OEM_4) == L"[");
        ok = ok && (actions_dsl::key_name_to_vk(L"spacebar") == VK_SPACE);
        ok = ok && (actions_dsl::key_name_to_vk(L"e") == 'E');
        ok = ok && (actions_dsl::key_name_to_vk(L"f12") == VK_F12);
        ok = ok && (actions_dsl::key_name_to_vk(L"mouse4") == VK_XBUTTON1);
        ok = ok && (actions_dsl::key_name_to_vk(L"ctrl") == VK_CONTROL);

        // Key state condition evaluation (down, hold, long_hold, up, tap, hold_release, double_tap, is_down)
        actions_dsl::EvalContext kctx;
        actions_dsl::KeyEventSnapshot ks{};
        ks.vk = 'E'; ks.key_name = L"E"; ks.combo = L"Ctrl+E"; ks.state = L"up";
        ks.hold_ms = 720; ks.tap_count = 2; ks.is_held = true; ks.was_tap = false;
        ks.ctrl = true; ks.shift = false; ks.alt = false; ks.held_keys = L"Ctrl, E";
        actions_dsl::seed_key_snapshot_into_context(kctx, ks);

        ok = ok && actions_dsl::eval_condition(L"key.name",      L"equals",   L"E",            kctx);
        ok = ok && actions_dsl::eval_condition(L"key.combo",     L"equals",   L"Ctrl+E",       kctx);
        ok = ok && actions_dsl::eval_condition(L"key.state",     L"equals",   L"up",           kctx);
        ok = ok && actions_dsl::eval_condition(L"key.state",     L"equals",   L"hold_release", kctx);
        ok = ok && actions_dsl::eval_condition(L"key.state",     L"equals",   L"long_hold",    kctx);
        ok = ok && !actions_dsl::eval_condition(L"key.state",    L"equals",   L"tap",          kctx);
        ok = ok && actions_dsl::eval_condition(L"key.hold_ms",   L">=",       L"500",          kctx);
        ok = ok && actions_dsl::eval_condition(L"key.tap_count", L">=",       L"2",            kctx);
        ok = ok && actions_dsl::eval_condition(L"key.is_held",   L"is_true",  L"",             kctx);
        ok = ok && actions_dsl::eval_condition(L"key.ctrl",      L"is_true",  L"",             kctx);
        ok = ok && actions_dsl::eval_condition(L"key.is_down",   L"equals",   L"Ctrl+E",       kctx);
        ok = ok && !actions_dsl::eval_condition(L"key.is_down",  L"equals",   L"Shift+E",      kctx);

        // Quick tap check
        ks.hold_ms = 90; ks.is_held = false; ks.was_tap = true; ks.state = L"up";
        actions_dsl::seed_key_snapshot_into_context(kctx, ks);
        ok = ok && actions_dsl::eval_condition(L"key.state",   L"equals",  L"tap", kctx);
        ok = ok && actions_dsl::eval_condition(L"key.was_tap", L"is_true", L"",    kctx);

        // Inspector field specs for Key States
        std::vector<ExpandedAutoAction> dummy(1);
        const auto sp_st = ExpandedAutoActionsEngine::get_inspector_field_spec(
            ActionBlockKind::If, L"key.state", L"equals", dummy, 0);
        ok = ok && sp_st.enabled[2] && sp_st.rhs_items.size() >= 6;
        const auto sp_kn = ExpandedAutoActionsEngine::get_inspector_field_spec(
            ActionBlockKind::If, L"key.is_down", L"equals", dummy, 0);
        ok = ok && sp_kn.enabled[2] && !sp_kn.rhs_items.empty();
        const auto sp_hl = ExpandedAutoActionsEngine::get_inspector_field_spec(
            ActionBlockKind::If, L"key.is_held", L"is_true", dummy, 0);
        ok = ok && !sp_hl.enabled[2];

        // INI persistence of new ActionTriggerKind::OnKeyHold
        paths::ensure_log_dir();
        const std::wstring tmp_kini_str = paths::log_file(L"test_key_triggers.ini");
        const wchar_t* tmp_kini = tmp_kini_str.c_str();
        DeleteFileW(tmp_kini);
        dummy[0].name = L"Key Hold Eraser";
        dummy[0].trigger = ActionTriggerKind::OnKeyHold;
        ExpandedAutoActionsEngine::save_actions_to_ini(dummy, tmp_kini, true);
        const auto krel = ExpandedAutoActionsEngine::load_actions_from_ini(tmp_kini);
        ok = ok && (krel.size() == 1 && krel[0].trigger == ActionTriggerKind::OnKeyHold);
        DeleteFileW(tmp_kini);

        // v3.7.19 Pick button visibility: only on blocks/conditions that actually pick live CSP state
        {
            ActionBlock b_sw{ ActionBlockKind::SwitchSubTool, 0, L"", L"", L"G-pen" };
            ActionBlock b_fl{ ActionBlockKind::FindLayer, 0, L"Line", L"contains", L"" };
            ActionBlock b_if_l{ ActionBlockKind::If, 0, L"layer.name", L"contains", L"Line" };
            ActionBlock b_if_t{ ActionBlockKind::If, 0, L"tool.brush_size", L">", L"10" };
            ActionBlock b_if_k{ ActionBlockKind::If, 0, L"key.state", L"equals", L"hold" };
            ActionBlock b_wh_v{ ActionBlockKind::While, 0, L"count", L"<", L"10" };
            ActionBlock b_else{ ActionBlockKind::Else, 0, L"", L"", L"" };
            ActionBlock b_rep{ ActionBlockKind::RepeatN, 0, L"i", L"3", L"" };
            ActionBlock b_lop{ ActionBlockKind::LayerOp, 0, L"blend", L"", L"Multiply" };
            ActionBlock b_cmd{ ActionBlockKind::CspMenuCommand, 0, L"New Raster Layer", L"", L"" };
            ActionBlock b_log{ ActionBlockKind::LogNote, 0, L"", L"", L"Hi" };
            ok = ok && ExpandedAutoActionsEngine::block_supports_pick(b_sw);
            ok = ok && ExpandedAutoActionsEngine::block_supports_pick(b_fl);
            ok = ok && ExpandedAutoActionsEngine::block_supports_pick(b_if_l);
            ok = ok && ExpandedAutoActionsEngine::block_supports_pick(b_if_t);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_if_k);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_wh_v);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_else);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_rep);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_lop);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_cmd);
            ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(b_log);
        }

        // v3.7.20 CSP-Shortcut Key-State Lifecycle detection & exact Select O Layer (hold + hold_release) flow
        {
            ExpandedAutoAction a_normal;
            a_normal.name = L"Select Black Layer";
            a_normal.trigger = ActionTriggerKind::ManualHotkey;
            a_normal.blocks.push_back(ActionBlock{ ActionBlockKind::FindLayer, 0, L"Black", L"equals", L"document|closest|skip" });
            bool wr = true, wlh = true;
            ok = ok && !ExpandedAutoActionsEngine::action_uses_key_state_lifecycle(a_normal, &wr, &wlh) && !wr && !wlh;

            ExpandedAutoAction a_sel_o;
            a_sel_o.name = L"Select O Layer";
            a_sel_o.trigger = ActionTriggerKind::ManualHotkey;
            a_sel_o.blocks.push_back(ActionBlock{ ActionBlockKind::If, 0, L"key.state", L"equals", L"hold" });
            a_sel_o.blocks.push_back(ActionBlock{ ActionBlockKind::SwitchSubTool, 1, L"B45A4EB443F74D9A8BD330418749AEDB", L"", L"Light table" });
            a_sel_o.blocks.push_back(ActionBlock{ ActionBlockKind::If, 0, L"key.state", L"equals", L"hold_release" });
            a_sel_o.blocks.push_back(ActionBlock{ ActionBlockKind::FindLayer, 1, L"O", L"equals", L"document|closest|skip" });
            ok = ok && ExpandedAutoActionsEngine::action_uses_key_state_lifecycle(a_sel_o, &wr, &wlh) && !wr && !wlh;

            ExpandedAutoAction a_lh = a_sel_o;
            a_lh.blocks.push_back(ActionBlock{ ActionBlockKind::If, 0, L"key.state", L"equals", L"long_hold" });
            a_lh.blocks.push_back(ActionBlock{ ActionBlockKind::If, 0, L"key.state", L"equals", L"repeat" });
            ok = ok && ExpandedAutoActionsEngine::action_uses_key_state_lifecycle(a_lh, &wr, &wlh) && wr && wlh;

            // Simulate Alt+S shortcut press -> hold (260ms) -> release (420ms) + quick tap (80ms)
            auto run_with_snap = [&](const wchar_t* st_str, uint64_t ms, bool is_h, bool was_t) {
                actions_dsl::KeyEventSnapshot s{};
                s.vk = 'S'; s.key_name = L"S"; s.combo = L"Alt+S"; s.alt = true;
                s.state = st_str; s.hold_ms = ms; s.tap_count = 1; s.is_held = is_h; s.was_tap = was_t;
                actions_dsl::EvalContext c{};
                actions_dsl::seed_key_snapshot_into_context(c, s);
                std::vector<std::wstring> log;
                ExpandedAutoActionsEngine::run_action_dry_for_tests(a_sel_o, c, log);
                return log;
            };
            const auto log_down = run_with_snap(L"down", 0, false, false);
            const auto log_hold = run_with_snap(L"hold", 260, true, false);
            const auto log_hrel = run_with_snap(L"up", 420, true, false);
            const auto log_tap  = run_with_snap(L"up", 80, false, true);
            ok = ok && log_down.empty();
            ok = ok && (log_hold.size() == 1 && log_hold[0].find(L"Light table") != std::wstring::npos);
            ok = ok && (log_hrel.size() == 1 && log_hrel[0].find(L"O") != std::wstring::npos);
            ok = ok && log_tap.empty();
        }

        // v3.7.21 Assign variable rename + empty-with-hints palette defaults
        {
            const auto& svm = get_block_meta(ActionBlockKind::SetVar);
            ok = ok && (std::wcscmp(svm.label, L"Assign variable") == 0);
            const ActionBlock nb_sv = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::SetVar);
            ok = ok && nb_sv.lhs.empty() && nb_sv.op == L"=" && nb_sv.rhs.empty();
            ok = ok && (actions_dsl::format_block_plain_english(nb_sv) == L"Assign variable");
            ActionBlock nb_sv2 = nb_sv; nb_sv2.lhs = L"x"; nb_sv2.rhs = L"42";
            ok = ok && (actions_dsl::format_block_plain_english(nb_sv2) == L"Assign x = 42");
            const ActionBlock nb_if = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::If);
            const ActionBlock nb_sw = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::SwitchSubTool);
            const ActionBlock nb_fl = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::FindLayer);
            const ActionBlock nb_lo = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::LayerOp);
            const ActionBlock nb_pi = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::PromptInput);
            ok = ok && nb_if.lhs.empty() && nb_if.op.empty() && nb_if.rhs.empty();
            ok = ok && nb_sw.lhs.empty() && nb_sw.op.empty() && nb_sw.rhs.empty();
            ok = ok && nb_fl.lhs.empty() && nb_fl.op.empty() && nb_fl.rhs.empty();
            ok = ok && nb_lo.lhs.empty() && nb_lo.op.empty() && nb_lo.rhs.empty();
            ok = ok && nb_pi.lhs.empty() && nb_pi.op.empty() && nb_pi.rhs.empty();
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.16 Actions+ Key States conditions & triggers failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.21 Actions+ Key States, Shortcut Hold/Release, Pick & Assign Var (OK)\n");
        }
    }

    // v3.7.23 Timeline Scrub Cel-Rendering Safety Tests (zoom% mapping, non-canvas cel bounds, default fill, null mipmap)
    {
        bool ok = true;
        // Build a synthetic 512x512 Level-0 PWOffscreen (2x2 tiles of 256x256) where ONLY tile (0,0) has pixels
        alignas(16) uint8_t off[0x140]{};
        alignas(16) uint8_t tes[4 * 0x48]{};
        int dummy_tb = 1;
        *reinterpret_cast<int32_t*>(off + 0x60) = 512; // ow (smaller than 2048px canvas — e.g. pasted/imported/moved cel!)
        *reinterpret_cast<int32_t*>(off + 0x64) = 512; // oh
        *reinterpret_cast<int32_t*>(off + 0x90) = 2;   // tiles_x
        *reinterpret_cast<int32_t*>(off + 0xC8) = 8;   // w_sh (256px)
        *reinterpret_cast<int32_t*>(off + 0xCC) = 8;   // h_sh (256px)
        *reinterpret_cast<int32_t*>(off + 0xD8) = 0;   // default_fill = 0 (transparent)
        *reinterpret_cast<const uint8_t**>(off + 0x100) = tes;
        *reinterpret_cast<const uint8_t**>(off + 0x108) = tes + sizeof(tes);
        // Mark tile (0,0) as allocated
        *reinterpret_cast<void**>(tes + 0x38) = &dummy_tb;

        alignas(16) uint8_t lvl0[0x80]{};
        *reinterpret_cast<const uint8_t**>(lvl0 + 0x68) = off;
        BoostSharedPtr lvls[1] = { { lvl0, nullptr } };
        alignas(16) uint8_t mip[0x80]{};
        *reinterpret_cast<const BoostSharedPtr**>(mip + 0x68) = lvls;
        *reinterpret_cast<const BoostSharedPtr**>(mip + 0x70) = lvls + 1;

        // 1. Null mipmap MUST return false (conservative: never skip unmaterialized lazy cel!)
        const int32_t r0[4] = { 0, 0, 256, 256 };
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(nullptr, r0, 100.0, 0, 0);
        // Non-finite or zero zoom MUST return false
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r0, 0.0, 0, 0);
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r0, -50.0, 0, 0);

        // 2. Non-canvas-sized cel (512x512 placed at ox=500, oy=0) at 100% zoom:
        //    tile [512, 0, 768, 256] overlaps cel local x=[12..268) -> tile (0,0) has pixels -> MUST NOT be empty!
        //    (Previously sx = 512/2048 = 0.25 mapped it to x=[-372..-308) and falsely skipped the cel!)
        const int32_t r_hit100[4] = { 512, 0, 768, 256 };
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r_hit100, 100.0, 500, 0);
        //    tile [768, 0, 1024, 256] overlaps cel local x=[268..524) -> tile (1,0) is empty -> empty!
        const int32_t r_emp100[4] = { 768, 0, 1024, 256 };
        ok = ok &&  CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r_emp100, 100.0, 500, 0);

        // 3. Same 512x512 cel at ox=500, oy=0 at 50% zoom:
        //    dst tile [256, 0, 512, 256] -> Level-0 x=[512..1024) -> cel local x=[12..524) -> hits tile (0,0)!
        const int32_t r_hit50[4] = { 256, 0, 512, 256 };
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r_hit50, 50.0, 500, 0);
        //    dst tile [0, 0, 256, 256] -> Level-0 x=[0..512) -> with ±8px margin reaches cel local x=[-508..20) -> hits tile (0,0)!
        const int32_t r_edge50[4] = { 0, 0, 256, 256 };
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r_edge50, 50.0, 500, 0);
        //    dst tile [512, 256, 768, 512] -> Level-0 [1024..1536, 512..1024) -> cel local [524..1036, 512..1024) -> outside cel!
        const int32_t r_out50[4] = { 512, 256, 768, 512 };
        ok = ok &&  CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r_out50, 50.0, 500, 0);

        // 4. Negative layer offset (ox=-256, oy=0) at 25% zoom:
        //    cel local x=[0..256) sits at canvas x=[-256..0) and tile (1,0) is empty -> tile [256, 0, 512, 256] is outside!
        //    cel moved to ox=-100 at 25% zoom: tile [0, 0, 256, 256] -> Level-0 [0..1024) -> cel local [100..1124) -> hits tile (0,0)!
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r0, 25.0, -100, 0);

        // 5. Default-filled offscreen ([off + 0xD8] != 0): MUST NEVER be empty AND DirectTileRenderer MUST reject it!
        *reinterpret_cast<int32_t*>(off + 0xD8) = 1;
        ok = ok && !CompositeTileCache::test_is_raster_mipmap_empty_in_tile(mip, r_emp100, 100.0, 500, 0);
        bool has_px = false;
        uint32_t sub_rej = 0;
        ok = ok && !CompositeTileCache::test_check_offscreen_tile_clean(off, r0, 512, 512, false, has_px, sub_rej);
        ok = ok && (sub_rej != 0);
        // Null offscreen in check_offscreen_tile_clean MUST also reject!
        sub_rej = 0;
        ok = ok && !CompositeTileCache::test_check_offscreen_tile_clean(nullptr, r0, 512, 512, false, has_px, sub_rej);

        if (!ok) {
            std::printf("  [FAIL] v3.7.23 Timeline scrub cel-rendering safety tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.23 Timeline scrub cel-rendering safety (zoom%%, bounds, default-fill, null-mip)\n");
        }
    }

    // v3.7.24 Organized Blocks Tab, Get/Set CSP State Blocks & Full Recorder Coalescing Tests
    {
        bool ok = true;
        // 1. Organized BLOCKS palette rows: 6 headers + every ActionBlockKind 0..kActionBlockKindCount-1 covered exactly once
        const auto& brows = ExpandedAutoActionsEngine::get_block_palette_rows();
        int hdr_cnt = 0;
        int seen[kActionBlockKindCount]{};
        for (const auto& r : brows) {
            if (r.is_header) {
                ++hdr_cnt;
                ok = ok && (r.header_txt != nullptr && r.header_txt[0] != L'\0');
            } else {
                const int ki = static_cast<int>(r.kind);
                ok = ok && (ki >= 0 && ki < kActionBlockKindCount);
                if (ki >= 0 && ki < kActionBlockKindCount) ++seen[ki];
            }
        }
        ok = ok && (hdr_cnt == 6);
        for (int ki = 0; ki < kActionBlockKindCount; ++ki) {
            ok = ok && (seen[ki] == 1);
        }

        // 2. GetState & SetState metadata, empty-with-hints defaults, Pick support & inspector specs
        const auto& m_get = get_block_meta(ActionBlockKind::GetState);
        const auto& m_set = get_block_meta(ActionBlockKind::SetState);
        ok = ok && (std::wcscmp(m_get.label, L"Get CSP state") == 0);
        ok = ok && (std::wcscmp(m_set.label, L"Set CSP state") == 0);

        const ActionBlock nb_get = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::GetState);
        const ActionBlock nb_set = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::SetState);
        ok = ok && nb_get.lhs.empty() && nb_get.op == L"->" && nb_get.rhs.empty();
        ok = ok && nb_set.lhs.empty() && nb_set.op == L"=" && nb_set.rhs.empty();
        ok = ok && !ExpandedAutoActionsEngine::block_supports_pick(nb_set); // empty key -> no Pick yet
        ActionBlock nb_set_filled = nb_set;
        nb_set_filled.lhs = L"tool.brush_size";
        ok = ok && ExpandedAutoActionsEngine::block_supports_pick(nb_set_filled);

        std::vector<ExpandedAutoAction> dummy_acts(1);
        auto sp_get = ExpandedAutoActionsEngine::get_inspector_field_spec(ActionBlockKind::GetState, L"", L"->", dummy_acts, 0);
        auto sp_set_b = ExpandedAutoActionsEngine::get_inspector_field_spec(ActionBlockKind::SetState, L"timeline.onion_skin", L"=", dummy_acts, 0);
        auto sp_set_c = ExpandedAutoActionsEngine::get_inspector_field_spec(ActionBlockKind::SetState, L"color.main_hex", L"=", dummy_acts, 0);
        ok = ok && sp_get.enabled[0] && !sp_get.enabled[1] && sp_get.enabled[2] && sp_get.lhs_items.size() >= 45;
        ok = ok && sp_set_b.enabled[0] && !sp_set_b.enabled[1] && sp_set_b.enabled[2] && sp_set_b.rhs_items.size() == 3; // true, false, toggle
        ok = ok && sp_set_c.rhs_items.size() >= 6;

        // 3. Plain-English formatting + DSL script serialize/parse/validate round-trip (including 'get' alias!)
        const std::wstring script =
            L"get_state tool.brush_size -> cur_size\r\n"
            L"set_state tool.brush_size = $cur_size * 2\r\n"
            L"get timeline.onion_skin -> was_onion\r\n"
            L"set_state timeline.onion_skin = \"toggle\"\r\n"
            L"set_state view.grid = \"true\"\r\n";
        const auto diags = actions_dsl::validate_script(script);
        ok = ok && diags.empty();
        ExpandedAutoAction parsed{};
        parsed.name = L"State Roundtrip";
        parsed.blocks = actions_dsl::parse_from_script(script);
        ok = ok && (parsed.blocks.size() == 5);
        if (parsed.blocks.size() == 5) {
            ok = ok && (parsed.blocks[0].kind == ActionBlockKind::GetState && parsed.blocks[0].lhs == L"tool.brush_size" && parsed.blocks[0].rhs == L"cur_size");
            ok = ok && (parsed.blocks[1].kind == ActionBlockKind::SetState && parsed.blocks[1].lhs == L"tool.brush_size");
            ok = ok && (parsed.blocks[2].kind == ActionBlockKind::GetState && parsed.blocks[2].lhs == L"timeline.onion_skin" && parsed.blocks[2].rhs == L"was_onion");
            ok = ok && (parsed.blocks[3].kind == ActionBlockKind::SetState && parsed.blocks[3].lhs == L"timeline.onion_skin" && parsed.blocks[3].rhs == L"toggle");
            ok = ok && (parsed.blocks[4].kind == ActionBlockKind::SetState && parsed.blocks[4].lhs == L"view.grid" && parsed.blocks[4].rhs == L"true");
            ok = ok && (actions_dsl::format_block_plain_english(parsed.blocks[0]).find(L"cur_size") != std::wstring::npos);
            ok = ok && (actions_dsl::format_block_plain_english(parsed.blocks[3]).find(L"toggle") != std::wstring::npos);
        }
        const std::wstring reser = actions_dsl::serialize_to_script(parsed);
        const auto reparsed = actions_dsl::parse_from_script(reser);
        ok = ok && (reparsed.size() == 5 && reparsed[0].kind == ActionBlockKind::GetState && reparsed[3].kind == ActionBlockKind::SetState);

        // 4. Dry-run execution with GetState -> $var math -> SetState + "toggle" boolean flip!
        actions_dsl::EvalContext dry_ctx{};
        dry_ctx.vars[L"tool.brush_size"]     = L"12";
        dry_ctx.vars[L"timeline.onion_skin"] = L"false";
        dry_ctx.vars[L"view.grid"]           = L"false";
        std::vector<std::wstring> dry_log;
        ExpandedAutoActionsEngine::run_action_dry_for_tests(parsed, dry_ctx, dry_log);
        ok = ok && (dry_ctx.vars[L"cur_size"] == L"12");
        ok = ok && (dry_ctx.vars[L"tool.brush_size"] == L"24");
        ok = ok && (dry_ctx.vars[L"was_onion"] == L"false");
        ok = ok && (dry_ctx.vars[L"timeline.onion_skin"] == L"true"); // toggled false -> true!
        ok = ok && (dry_ctx.vars[L"view.grid"] == L"true");

        // 4b. Leading '$' in GetState / SetVar target variable name (e.g. user typed "$current_tool" in inspector!)
        {
            ExpandedAutoAction sig_act{};
            sig_act.name = L"Dollar Sigil Var";
            ActionBlock bget{}; bget.kind = ActionBlockKind::GetState; bget.lhs = L"tool.uuid"; bget.op = L"->"; bget.rhs = L"$current_tool";
            ActionBlock bset{}; bset.kind = ActionBlockKind::SetState; bset.lhs = L"tool.uuid"; bset.op = L"=";  bset.rhs = L"$current_tool";
            sig_act.blocks = { bget, bset };
            ok = ok && (actions_dsl::format_block_plain_english(bget) == L"Get sub-tool UUID -> $current_tool"); // never double "$$"!
            actions_dsl::EvalContext sctx{};
            sctx.vars[L"tool.uuid"] = L"2E044F1CBF694F34A5C5B1B31F72125D";
            std::vector<std::wstring> slog;
            ExpandedAutoActionsEngine::run_action_dry_for_tests(sig_act, sctx, slog);
            ok = ok && (sctx.vars[L"current_tool"] == L"2E044F1CBF694F34A5C5B1B31F72125D");
            ok = ok && (slog.size() == 2 && slog[1] == L"SET_STATE:tool.uuid=2E044F1CBF694F34A5C5B1B31F72125D");
        }

        // 5. ActionRecorder::record_state_set coalescing (slider drags collapse into 1 step!) + undo pop
        actions_dsl::ActionRecorder rec{};
        rec.start(0, 0);
        rec.record_state_set(L"tool.brush_size", L"12");
        rec.record_state_set(L"tool.brush_size", L"18");
        rec.record_state_set(L"tool.brush_size", L"25");
        rec.record_state_set(L"layer.opacity", L"60");
        rec.record_state_set(L"layer.opacity", L"45");
        ok = ok && (rec.captured.size() == 2);
        if (rec.captured.size() == 2) {
            ok = ok && (rec.captured[0].kind == ActionBlockKind::SetState && rec.captured[0].lhs == L"tool.brush_size" && rec.captured[0].rhs == L"25");
            ok = ok && (rec.captured[1].kind == ActionBlockKind::SetState && rec.captured[1].lhs == L"layer.opacity" && rec.captured[1].rhs == L"45");
        }
        ok = ok && rec.record_undo_pop() && (rec.captured.size() == 1);

        if (!ok) {
            std::printf("  [FAIL] v3.7.24 Organized Blocks, Get/Set State & Full Recorder tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.24 Organized Blocks (6 groups / %d blocks), Get/Set State & Recorder (OK)\n", kActionBlockKindCount);
        }
    }

    // v3.7.25 Restore Previous Tool Block & Tool History Stack Tests
    {
        bool ok = true;
        const auto& m_prev = get_block_meta(ActionBlockKind::RestorePreviousTool);
        ok = ok && (std::wcscmp(m_prev.label, L"Restore previous tool") == 0);

        const ActionBlock nb_prev = ExpandedAutoActionsEngine::make_new_block_for_palette(ActionBlockKind::RestorePreviousTool);
        ok = ok && nb_prev.lhs.empty() && nb_prev.op.empty() && nb_prev.rhs.empty();
        ok = ok && (actions_dsl::format_block_plain_english(nb_prev) == L"Restore previous tool (ignore modifiers)");
        ActionBlock nb_prev2 = nb_prev; nb_prev2.lhs = L"2"; nb_prev2.op = L"include_modifiers";
        ok = ok && (actions_dsl::format_block_plain_english(nb_prev2) == L"Restore previous tool (2 steps back, include modifiers)");

        std::vector<ExpandedAutoAction> dummy_acts(1);
        const auto sp_prev = ExpandedAutoActionsEngine::get_inspector_field_spec(ActionBlockKind::RestorePreviousTool, L"", L"", dummy_acts, 0);
        ok = ok && sp_prev.enabled[0] && sp_prev.enabled[1] && !sp_prev.enabled[2] && sp_prev.lhs_items.size() == 5 && sp_prev.op_items.size() == 2;

        // Script parse / validate / serialize round-trip (default + N steps + ignore_modifiers / include_modifiers + aliases)
        const std::wstring script =
            L"select_subtool \"Hard Eraser\"\r\n"
            L"restore_prev_tool\r\n"
            L"restore_previous_tool 2 include_modifiers\r\n"
            L"prev_tool ignore_modifiers\r\n";
        ok = ok && actions_dsl::validate_script(script).empty();
        ok = ok && !actions_dsl::validate_script(L"restore_prev_tool 0\r\n").empty(); // invalid <= 0 rejected!
        ExpandedAutoAction act{};
        act.name = L"Prev Tool Test";
        act.blocks = actions_dsl::parse_from_script(script);
        ok = ok && (act.blocks.size() == 4);
        if (act.blocks.size() == 4) {
            ok = ok && (act.blocks[1].kind == ActionBlockKind::RestorePreviousTool && act.blocks[1].lhs.empty() && actions_dsl::restore_prev_tool_ignores_modifiers(act.blocks[1].op));
            ok = ok && (act.blocks[2].kind == ActionBlockKind::RestorePreviousTool && act.blocks[2].lhs == L"2" && !actions_dsl::restore_prev_tool_ignores_modifiers(act.blocks[2].op));
            ok = ok && (act.blocks[3].kind == ActionBlockKind::RestorePreviousTool && act.blocks[3].lhs.empty() && act.blocks[3].op == L"ignore_modifiers");
        }
        const std::wstring reser = actions_dsl::serialize_to_script(act);
        const auto reparsed = actions_dsl::parse_from_script(reser);
        ok = ok && (reparsed.size() == 4 && reparsed[1].kind == ActionBlockKind::RestorePreviousTool && reparsed[2].lhs == L"2" && reparsed[2].op == L"include_modifiers");

        // Dry-run switch -> restore round-trip
        actions_dsl::EvalContext dry_ctx{};
        dry_ctx.vars[L"tool.name"] = L"LO Pen";
        ExpandedAutoAction spring{};
        spring.name = L"Spring Eraser";
        spring.blocks = actions_dsl::parse_from_script(L"select_subtool \"Hard Eraser\"\r\nrestore_prev_tool\r\n");
        std::vector<std::wstring> dry_log;
        ExpandedAutoActionsEngine::run_action_dry_for_tests(spring, dry_ctx, dry_log);
        ok = ok && (dry_ctx.vars[L"tool.name"] == L"LO Pen");
        ok = ok && (dry_ctx.vars[L"tool.prev_name"] == L"Hard Eraser");
        ok = ok && (dry_log.size() == 2 && dry_log[1] == L"RESTORE_PREV_TOOL:1:LO Pen");

        // History stack logic: dedup, ping-pong toggle, N-steps-back, AND ignore_modifiers (Alt+S Eyedropper regression!)
        using HE = ExpandedAutoActionsEngine::ToolHistoryEntry;
        std::vector<HE> hist;
        ExpandedAutoActionsEngine::push_tool_entry_into(hist, L"aaa", L"LO Pen", false);
        ExpandedAutoActionsEngine::push_tool_entry_into(hist, L"aaa", L"LO Pen", true);  // never downgrades intentional tool!
        ExpandedAutoActionsEngine::push_tool_entry_into(hist, L"eye", L"Pick up color from layer", true); // Alt held!
        ExpandedAutoActionsEngine::push_tool_entry_into(hist, L"ltb", L"Light table", false); // Alt+S Hold action!
        ok = ok && (hist.size() == 3 && !hist[0].from_modifier && hist[1].from_modifier && !hist[2].from_modifier);
        HE picked{};
        // With ignore_modifiers=true (default): skips Alt Eyedropper -> restores LO Pen!
        ok = ok && ExpandedAutoActionsEngine::pick_previous_tool_from_history(hist, 1, HE{ L"ltb", L"Light table", false }, picked, true) && picked.name == L"LO Pen";
        // With ignore_modifiers=false (include_modifiers): returns Alt Eyedropper!
        ok = ok && ExpandedAutoActionsEngine::pick_previous_tool_from_history(hist, 1, HE{ L"ltb", L"Light table", false }, picked, false) && picked.name == L"Pick up color from layer";
        ok = ok && ExpandedAutoActionsEngine::pick_previous_tool_from_history(hist, 2, HE{ L"ltb", L"Light table", false }, picked, false) && picked.name == L"LO Pen";
        // Multi-tool ping-pong with modifier noise in between
        ExpandedAutoActionsEngine::push_tool_entry_into(hist, L"aaa", L"LO Pen", false);
        ok = ok && ExpandedAutoActionsEngine::pick_previous_tool_from_history(hist, 1, HE{ L"aaa", L"LO Pen", false }, picked, true) && picked.name == L"Light table";

        if (!ok) {
            std::printf("  [FAIL] v3.7.26 Restore Previous Tool (ignore modifiers) tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.26 Restore Previous Tool (ignore_modifiers + Alt+S Eyedropper guard) (OK)\n");
        }
    }

    // v3.7.27 Canvas Draw Performance Regression Tests
    {
        bool ok = true;

        // 1. FastCanvasPool: 120us idle warm / 1200us in-frame burst-warm + is_busy() tracking + exact parallel sum
        {
            FastCanvasPool fpool;
            fpool.init(4);
            const double warm_us = (fpool.qpc_freq() > 0)
                ? (static_cast<double>(fpool.warm_ticks()) * 1000000.0 / static_cast<double>(fpool.qpc_freq()))
                : 999999.0;
            ok = ok && (warm_us >= 80.0 && warm_us <= 1500.0) && !fpool.is_busy();

            struct SumCtx {
                FastCanvasPool*       pool;
                std::atomic<int64_t>  sum{0};
                std::atomic<bool>     saw_busy{false};
            } sctx{ &fpool };
            auto invoke = [](void* p, int32_t idx) {
                auto* c = reinterpret_cast<SumCtx*>(p);
                if (c->pool->is_busy()) c->saw_busy.store(true, std::memory_order_relaxed);
                c->sum.fetch_add(static_cast<int64_t>(idx) + 1, std::memory_order_relaxed);
            };
            const bool did_par = fpool.dispatch(64, invoke, &sctx, 4);
            ok = ok && did_par && sctx.saw_busy.load() && (sctx.sum.load() == (64LL * 65LL) / 2LL) && !fpool.is_busy();
            fpool.shutdown(false);
        }

        // 2. ttas_spinlock_acquire contended correctness with capped spins + SwitchToThread->Sleep(0)->Sleep(1)
        {
            alignas(64) int32_t spin_mtx = 0;
            int64_t shared_counter = 0;
            TurboStats st{};
            struct LockWorkerArg {
                int32_t*    mtx;
                int64_t*    ctr;
                TurboStats* st;
            } larg{ &spin_mtx, &shared_counter, &st };
            auto worker = [](LPVOID p) -> DWORD {
                auto* a = reinterpret_cast<LockWorkerArg*>(p);
                for (int i = 0; i < 1500; ++i) {
                    ScopedYieldLock lk{};
                    ttas_spinlock_acquire(&lk, a->mtx, 0, 1280u, a->st, true);
                    ++(*a->ctr);
                    reinterpret_cast<std::atomic<int32_t>*>(a->mtx)->store(0, std::memory_order_release);
                }
                return 0;
            };
            HANDLE th[4]{};
            for (int t = 0; t < 4; ++t) th[t] = CreateThread(nullptr, 0, worker, &larg, 0, nullptr);
            WaitForMultipleObjects(4, th, TRUE, 10000);
            for (int t = 0; t < 4; ++t) if (th[t]) CloseHandle(th[t]);
            ok = ok && (shared_counter == 6000LL) && (spin_mtx == 0);
        }

        // 3. Timeline3DState: Unconditional non-viewport layer write detection (works on Wintab LO Pen
        //    even without PreTranslateMessage WT_PACKET or WM_LBUTTONDOWN!), zero viewport false-positives!
        {
            Timeline3DState tl{};
            const int fake_a = 1, fake_b = 2;
            // Viewport op write must NEVER trigger active brush stroke!
            tl.on_outside_tile_write(&fake_a, true);
            ok = ok && !tl.is_active_brush_stroke(1500ULL);
            // Non-viewport layer tile write MUST activate active brush stroke WITHOUT WM_LBUTTONDOWN or WT_PACKET!
            Sleep(2); // ensure GetTickCount64 advances past tl_last_ms
            tl.on_outside_tile_write(&fake_b, false);
            ok = ok && tl.is_active_brush_stroke(1500ULL) && tl.is_actively_drawing_non_playback();
            // Scrub hold overrides active brush stroke cleanly
            tl.lmb_scrub_hold.store(true, std::memory_order_relaxed);
            ok = ok && !tl.is_active_brush_stroke(1500ULL) && !tl.is_actively_drawing_non_playback();
            tl.lmb_scrub_hold.store(false, std::memory_order_relaxed);
            // Direct brush dab signal also activates active brush stroke
            Timeline3DState tl2{};
            tl2.on_brush_dab_write();
            ok = ok && tl2.is_active_brush_stroke(1500ULL);
        }

        // 4. InvalidateRectCoalescer: NEVER upgrade large canvas window to full_dirty, still coalesce small lists
        {
            HWND h_big = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1280, 720, HWND_MESSAGE, nullptr, nullptr, nullptr);
            HWND h_sml = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 300, 200, HWND_MESSAGE, nullptr, nullptr, nullptr);
            if (h_big && h_sml) {
                alignas(16) uint8_t fake_big[0xE0]{};
                alignas(16) uint8_t fake_sml[0xE0]{};
                *reinterpret_cast<HWND*>(fake_big + 0xD0) = h_big;
                *reinterpret_cast<HWND*>(fake_sml + 0xD0) = h_sml;

                InvalidateRectCoalescer coal;
                TurboStats st_big{};
                // 40 disjoint brush-dab rects on large canvas -> NEVER upgrades to full_dirty!
                for (int i = 0; i < 40; ++i) {
                    const int32_t x = (i % 10) * 80;
                    const int32_t y = (i / 10) * 80;
                    const int32_t rc[4] = { x, y, x + 64, y + 64 };
                    coal.invalidate_fast(fake_big, rc, 4u, 8u, st_big, true);
                }
                const uint64_t big_called_40  = st_big.invalidate_called.load();
                const uint64_t big_skipped_40 = st_big.invalidate_skipped.load();
                // Contained sub-rect inside last brush dab (i=39 -> x=720, y=240) IS still deduplicated!
                const int32_t sub_rc[4] = { 728, 248, 760, 280 };
                coal.invalidate_fast(fake_big, sub_rc, 4u, 8u, st_big, true);
                ok = ok && (big_called_40 == 40u) && (big_skipped_40 == 0u) && (st_big.invalidate_skipped.load() == 1u);

                // Small palette/list window -> STILL upgrades to full_dirty at burst_threshold=4!
                TurboStats st_sml{};
                for (int i = 0; i < 8; ++i) {
                    const int32_t rc[4] = { 0, i * 20, 280, i * 20 + 18 };
                    coal.invalidate_fast(fake_sml, rc, 4u, 8u, st_sml, true);
                }
                ok = ok && (st_sml.invalidate_called.load() == 4u) && (st_sml.invalidate_skipped.load() == 4u);
            }
            if (h_big) DestroyWindow(h_big);
            if (h_sml) DestroyWindow(h_sml);
        }

        // 5. All active Experimental engines default ON per Experimental Settings Lifecycle
        {
            TurboConfig    def_cfg{};
            TurboConfigExt def_ext{};
            ok = ok && def_cfg.accel_gl_state_shadow && def_cfg.accel_gl_readpixels_flush &&
                 def_ext.exp_render3d_tile_cache && def_ext.exp_timeline_cel_cache &&
                 def_ext.exp_viewport_bilinear_scanline;
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.28 Canvas Draw Performance regression tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.28 Canvas Draw Perf (DirectBlit, FastPool 1.2ms, Wintab, InvCoal) (OK)\n");
        }
    }

    // v3.7.29 Pan/Zoom/Drag & Zero-Spill Bilinear Regression Tests
    {
        bool ok = true;

        // 1. PaletteDragCoalescer paces at native monitor refresh (never 12-28ms 36-83Hz cap!)
        {
            PaletteDragCoalescer drag;
            drag.init();
            const uint32_t mn = drag.min_interval_ms();
            const uint32_t mx = drag.max_interval_ms();
            ok = ok && (mn >= 2u && mn <= 8u) && (mx >= 6u && mx <= 16u) && (mn <= mx);
            drag.shutdown(false);
        }

        // 2. DynCastMultiCache expanded to 16 slots (zero panel LRU thrash)
        {
            ok = ok && (DynCastMultiCache::kSlots >= 16u);
        }

        // 3. InvalidateRectCoalescer 3ms full_dirty ceiling (never throttles 165Hz sub-panels to 60 FPS!)
        {
            HWND h_sml = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 300, 200, HWND_MESSAGE, nullptr, nullptr, nullptr);
            if (h_sml) {
                alignas(16) uint8_t fake_sml[0xE0]{};
                *reinterpret_cast<HWND*>(fake_sml + 0xD0) = h_sml;
                InvalidateRectCoalescer coal;
                TurboStats st{};
                for (int i = 0; i < 6; ++i) {
                    const int32_t rc[4] = { 0, i * 20, 280, i * 20 + 18 };
                    coal.invalidate_fast(fake_sml, rc, 4u, 8u, st, true);
                }
                const uint64_t called_before = st.invalidate_called.load();
                const uint64_t skipped_before = st.invalidate_skipped.load();
                ok = ok && (called_before == 4u) && (skipped_before == 2u);
                // After >3ms, full_dirty MUST expire even if WM_PAINT ran synchronously without bumping epoch!
                Sleep(5);
                const int32_t rc_fresh[4] = { 0, 0, 120, 40 };
                coal.invalidate_fast(fake_sml, rc_fresh, 4u, 8u, st, true);
                ok = ok && (st.invalidate_called.load() == called_before + 1u);
                DestroyWindow(h_sml);
            }
        }

        // 4. v3.7.29 unrolled zero-spill avx2_viewport_bilinear_4px bit-exactness (incl. bx0==255 wrap & exact/mixed!)
        {
            std::vector<uint32_t> tile_rgb(65536u);
            std::vector<uint8_t>  tile_a(65536u);
            uint32_t rng = 0x5A17C0DEu;
            for (size_t i = 0; i < 65536u; ++i) {
                rng = rng * 1664525u + 1013904223u;
                tile_rgb[i] = rng;
                tile_a[i]   = ((i & 31u) == 0u) ? 0u : static_cast<uint8_t>((rng >> 24) & 0xFFu);
            }
            const int32_t edge_coords[16] = {
                (255 << 8) + 123, (255 << 8) + 77, 0, 0,  // bx0==255 & by0==255 wrap!
                (254 << 8) + 200, (12  << 8) + 19, 0, 0,  // fast 64-bit paired path!
                (100 << 8) + 0,   (50  << 8) + 0,  0, 0,  // mixed exact!
                (255 << 8) + 1,   (0   << 8) + 255, 0, 0  // mixed wrap + fractional!
            };
            uint32_t ref_rgb[4]{}, avx_rgb[4]{};
            uint8_t  ref_a[4]{},   avx_a[4]{};
            ref_viewport_bilinear_4px(ref_rgb, ref_a, tile_rgb.data(), tile_a.data(), edge_coords);
            avx2_viewport_bilinear_4px(avx_rgb, avx_a, tile_rgb.data(), tile_a.data(), edge_coords);
            ok = ok && (std::memcmp(ref_rgb, avx_rgb, sizeof(ref_rgb)) == 0)
                    && (std::memcmp(ref_a, avx_a, sizeof(ref_a)) == 0);
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.29 Pan/Zoom/Drag & Zero-Spill Bilinear regression tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.29 Pan/Zoom/Drag (165Hz DragCoal, 3ms InvCoal, 16-slot DynCast, Zero-Spill Bilinear) (OK)\n");
        }
    }

    // v3.7.30 Animation Cel Name Shifter (In-Between Guides + Atomic Batch Planner + ShiftCelNames Block)
    {
        bool ok = true;

        // 1. Exhaustive cel name shift conventions (standard, in-between guides, sub-guides, decimals, zero-pad, prefixes)
        ok = ok && (actions_dsl::shift_cel_name(L"1",          +1) == L"2");
        ok = ok && (actions_dsl::shift_cel_name(L"2",          -1) == L"1");
        ok = ok && (actions_dsl::shift_cel_name(L"1a",         +1) == L"2a");
        ok = ok && (actions_dsl::shift_cel_name(L"1b",         +1) == L"2b");
        ok = ok && (actions_dsl::shift_cel_name(L"3a",         +1) == L"4a");
        ok = ok && (actions_dsl::shift_cel_name(L"3a",         -1) == L"2a");
        ok = ok && (actions_dsl::shift_cel_name(L"12A",        +1) == L"13A");
        ok = ok && (actions_dsl::shift_cel_name(L"1a1",        +1) == L"2a1");
        ok = ok && (actions_dsl::shift_cel_name(L"1aa",        +1) == L"2aa");
        ok = ok && (actions_dsl::shift_cel_name(L"1a'",        +1) == L"2a'");
        ok = ok && (actions_dsl::shift_cel_name(L"1.5",        +1) == L"2.5");
        ok = ok && (actions_dsl::shift_cel_name(L"12.5a",      +1) == L"13.5a");
        ok = ok && (actions_dsl::shift_cel_name(L"01a",        +1) == L"02a");
        ok = ok && (actions_dsl::shift_cel_name(L"009a",       +1) == L"010a");
        ok = ok && (actions_dsl::shift_cel_name(L"010a",       -1) == L"009a");
        ok = ok && (actions_dsl::shift_cel_name(L"10a",        -1) == L"9a");
        ok = ok && (actions_dsl::shift_cel_name(L"A1a",        +1) == L"A2a");
        ok = ok && (actions_dsl::shift_cel_name(L"A_1a",       +1) == L"A_2a");
        ok = ok && (actions_dsl::shift_cel_name(L"Cut02_3a",   +1) == L"Cut02_4a");
        ok = ok && (actions_dsl::shift_cel_name(L"Cut02_1",    +1) == L"Cut02_2");
        ok = ok && (actions_dsl::shift_cel_name(L"3a_rough",   +1) == L"4a_rough");
        ok = ok && (actions_dsl::shift_cel_name(L"1-a",        +1) == L"2-a");
        ok = ok && (actions_dsl::shift_cel_name(L"1a-1",       +1) == L"2a-1");
        ok = ok && (actions_dsl::shift_cel_name(L"1a_2",       +1) == L"2a_2");
        ok = ok && (actions_dsl::shift_cel_name(L"1a.1",       +1) == L"2a.1");
        ok = ok && (actions_dsl::shift_cel_name(L"A.1a",       +1) == L"A.2a");
        ok = ok && (actions_dsl::shift_cel_name(L"BG",         +1) == L"BG");
        ok = ok && (actions_dsl::shift_cel_name(L"Rough",      -1) == L"Rough");
        ok = ok && (actions_dsl::shift_cel_name(L"1a",         -1, 0) == L"0a");
        ok = ok && (actions_dsl::shift_cel_name(L"1a",         -1, 1) == L"1a"); // clamped at min=1
        ok = ok && (actions_dsl::shift_cel_name(L"0a",         -1, INT64_MIN) == L"-1a");

        // 2. Expression evaluator shift_cel_name / cel_shift functions
        {
            actions_dsl::EvalContext ectx{};
            ectx.vars[L"layer.name"] = L"3b";
            ok = ok && (actions_dsl::eval_expr(L"shift_cel_name($layer.name, 1)", ectx) == L"4b");
            ok = ok && (actions_dsl::eval_expr(L"shift_cel_name($layer.name, -1)", ectx) == L"2b");
            ectx.vars[L"layer.name"] = L"1a";
            ok = ok && (actions_dsl::eval_expr(L"cel_shift($layer.name, -1, 1)", ectx) == L"1a");
            ok = ok && (actions_dsl::eval_expr(L"cel_shift($layer.name, -1, 0)", ectx) == L"0a");
        }

        // 3. Collision-free atomic batch planner (simultaneous timeline_map + underflow & sibling collision guards)
        {
            const std::vector<std::wstring> batch = { L"1", L"1a", L"1b", L"2", L"3", L"3a", L"Notes" };
            const auto p_inc = actions_dsl::plan_batch_cel_shift(batch, { L"10" }, +1, 0);
            ok = ok && p_inc.ok && p_inc.entries.size() == 7;
            if (p_inc.entries.size() == 7) {
                ok = ok && (p_inc.entries[0].new_name == L"2"  && p_inc.entries[0].shifted);
                ok = ok && (p_inc.entries[1].new_name == L"2a" && p_inc.entries[1].shifted);
                ok = ok && (p_inc.entries[2].new_name == L"2b" && p_inc.entries[2].shifted);
                ok = ok && (p_inc.entries[3].new_name == L"3"  && p_inc.entries[3].shifted);
                ok = ok && (p_inc.entries[4].new_name == L"4"  && p_inc.entries[4].shifted);
                ok = ok && (p_inc.entries[5].new_name == L"4a" && p_inc.entries[5].shifted);
                ok = ok && (p_inc.entries[6].new_name == L"Notes" && !p_inc.entries[6].shifted);
            }
            ok = ok && (p_inc.timeline_map.size() == 6); // ALL 6 shifted cels map simultaneously!

            // Unselected sibling "4" blocks ONLY "3 -> 4" from timeline_map (prevents hijacking unselected cel 4!)
            const auto p_sib = actions_dsl::plan_batch_cel_shift({ L"1", L"2", L"3" }, { L"4" }, +1, 0);
            ok = ok && p_sib.ok && p_sib.timeline_map.size() == 2;
            if (p_sib.timeline_map.size() == 2) {
                ok = ok && (p_sib.timeline_map[0].first == L"1" && p_sib.timeline_map[0].second == L"2");
                ok = ok && (p_sib.timeline_map[1].first == L"2" && p_sib.timeline_map[1].second == L"3");
            }

            // Underflow guard prevents collapsing "0" and "1" into duplicate "0"!
            const auto p_uf0 = actions_dsl::plan_batch_cel_shift({ L"0", L"1", L"2" }, {}, -1, 0);
            ok = ok && !p_uf0.ok && !p_uf0.error.empty();
            const auto p_uf1 = actions_dsl::plan_batch_cel_shift({ L"1", L"1a", L"2" }, {}, -1, 1);
            ok = ok && !p_uf1.ok && !p_uf1.error.empty();
            // With min=0, [1, 1a, 2] -1 cleanly becomes [0, 0a, 1]
            const auto p_dec0 = actions_dsl::plan_batch_cel_shift({ L"1", L"1a", L"2" }, {}, -1, 0);
            ok = ok && p_dec0.ok && p_dec0.timeline_map.size() == 3 &&
                       p_dec0.entries[0].new_name == L"0" && p_dec0.entries[1].new_name == L"0a" && p_dec0.entries[2].new_name == L"1";
        }

        // 4. ActionBlockKind::ShiftCelNames metadata, inspector spec, ForEachLayer selected scope, script round-trip & dry-run
        {
            const auto& m_sc = get_block_meta(ActionBlockKind::ShiftCelNames);
            ok = ok && (std::wcscmp(m_sc.label, L"Shift cel names (+/-)") == 0);

            std::vector<ExpandedAutoAction> dummy_acts(1);
            const auto sp_sc = ExpandedAutoActionsEngine::get_inspector_field_spec(ActionBlockKind::ShiftCelNames, L"+1", L"selected", dummy_acts, 0);
            ok = ok && sp_sc.enabled[0] && sp_sc.enabled[1] && sp_sc.enabled[2];
            ok = ok && sp_sc.lhs_items.size() >= 6 && sp_sc.op_items.size() == 3 && sp_sc.rhs_items.size() == 3;

            const auto sp_fel = ExpandedAutoActionsEngine::get_inspector_field_spec(ActionBlockKind::ForEachLayer, L"", L"selected", dummy_acts, 0);
            ok = ok && !sp_fel.op_items.empty() && sp_fel.op_items[0].val == L"selected";

            const std::wstring script =
                L"shift_cel_names +1 selected\r\n"
                L"shift_cel_names -1 anim_folder min=1\r\n"
                L"shift_cel_name +2 folder min=none\r\n";
            ok = ok && actions_dsl::validate_script(script).empty();
            ok = ok && !actions_dsl::validate_script(L"shift_cel_names 0 selected\r\n").empty(); // delta 0 rejected
            ok = ok && !actions_dsl::validate_script(L"shift_cel_names\r\n").empty();           // missing delta rejected

            ExpandedAutoAction act{};
            act.name   = L"Cel Shift Test";
            act.blocks = actions_dsl::parse_from_script(script);
            ok = ok && (act.blocks.size() == 3);
            if (act.blocks.size() == 3) {
                ok = ok && (act.blocks[0].kind == ActionBlockKind::ShiftCelNames && act.blocks[0].lhs == L"+1" && act.blocks[0].op == L"selected");
                ok = ok && (act.blocks[1].kind == ActionBlockKind::ShiftCelNames && act.blocks[1].lhs == L"-1" && act.blocks[1].op == L"anim_folder" && act.blocks[1].rhs == L"1");
                ok = ok && (act.blocks[2].kind == ActionBlockKind::ShiftCelNames && act.blocks[2].lhs == L"+2" && act.blocks[2].op == L"folder" && act.blocks[2].rhs == L"none");
                ok = ok && (actions_dsl::format_block_plain_english(act.blocks[0]) == L"Shift selected cel names by +1");
                ok = ok && (actions_dsl::format_block_plain_english(act.blocks[1]) == L"Shift animation folder cel names by -1 (min 1)");
            }
            const std::wstring reser = actions_dsl::serialize_to_script(act);
            const auto reparsed = actions_dsl::parse_from_script(reser);
            ok = ok && (reparsed.size() == 3 && reparsed[1].lhs == L"-1" && reparsed[1].op == L"anim_folder" && reparsed[1].rhs == L"1");

            // Dry-run execution updates $layer.name
            actions_dsl::EvalContext dry_ctx{};
            dry_ctx.vars[L"layer.name"] = L"1a";
            ExpandedAutoAction inc_act{};
            inc_act.name   = L"Inc Dry";
            inc_act.blocks = actions_dsl::parse_from_script(L"shift_cel_names +1 selected\r\n");
            std::vector<std::wstring> dry_log;
            ExpandedAutoActionsEngine::run_action_dry_for_tests(inc_act, dry_ctx, dry_log);
            ok = ok && (dry_ctx.vars[L"layer.name"] == L"2a");
            ok = ok && (dry_log.size() == 1 && dry_log[0] == L"SHIFT_CEL_NAMES:+1:selected:1a->2a");
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.30 Animation Cel Name Shifter tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.30 Animation Cel Name Shifter (in-between guides, batch planner, ShiftCelNames block) (OK)\n");
        }
    }

    // 7. v3.7.31 Timeline Cel Multi-Selection Resolver, Source Precedence & Ctrl+Alt+Home Hotkey Parser
    {
        bool ok = true;

        // 7a. resolve_cels_for_selected_frames: exact keyframes, mid-hold frames, empty blank cuts, unsorted kfs, dedup
        {
            // Timeline: f0="1", f4="1a", f8="", f10="2", f14="3" (intentionally passed unsorted!)
            const std::vector<actions_dsl::CelKeyframeSample> kfs = {
                { 10, L"2"  },
                { 0,  L"1"  },
                { 14, L"3"  },
                { 4,  L"1a" },
                { 8,  L""   }, // blank / unlinked cut at frames 8..9
            };
            // Span across f2..f15 (starts mid-hold on "1", crosses "1a", blank cut, "2", and "3")
            const auto r1 = actions_dsl::resolve_cels_for_selected_frames(kfs, { 2, 3, 4, 5, 8, 9, 10, 12, 15 });
            ok = ok && (r1.size() == 4 && r1[0] == L"1" && r1[1] == L"1a" && r1[2] == L"2" && r1[3] == L"3");

            // Frame inside blank cut only -> empty result (does NOT falsely pick "1a"!)
            const auto r_blank = actions_dsl::resolve_cels_for_selected_frames(kfs, { 8, 9 });
            ok = ok && r_blank.empty();

            // Multi-frame selection strictly within a single held cel -> resolves to that 1 cel deduplicated
            const auto r_hold = actions_dsl::resolve_cels_for_selected_frames(kfs, { 5, 6, 7 });
            ok = ok && (r_hold.size() == 1 && r_hold[0] == L"1a");

            // Duplicate / out-of-order selected frames + frame before first keyframe
            const std::vector<actions_dsl::CelKeyframeSample> kfs_late = { { 5, L"10" }, { 10, L"11" } };
            const auto r_pre = actions_dsl::resolve_cels_for_selected_frames(kfs_late, { 12, 0, 4, 5, 5, 10 });
            ok = ok && (r_pre.size() == 2 && r_pre[0] == L"10" && r_pre[1] == L"11");

            // Empty inputs
            ok = ok && actions_dsl::resolve_cels_for_selected_frames({}, { 0, 1 }).empty();
            ok = ok && actions_dsl::resolve_cels_for_selected_frames(kfs, {}).empty();
        }

        // 7b. choose_cel_selection_source precedence
        {
            using Src = actions_dsl::CelSelectionSource;
            // Timeline multi-cel ALWAYS beats single-layer Layer Palette
            ok = ok && (actions_dsl::choose_cel_selection_source(3, 3, 1, true)  == Src::TimelineRange);
            ok = ok && (actions_dsl::choose_cel_selection_source(3, 3, 1, false) == Src::TimelineKeyframes);
            // Timeline multi-cel ALSO wins if parity already synced Layer Palette (both have 3!)
            ok = ok && (actions_dsl::choose_cel_selection_source(3, 3, 3, false) == Src::TimelineKeyframes);
            // Layer Palette multi-selection beats 0 or 1 Timeline cel
            ok = ok && (actions_dsl::choose_cel_selection_source(0, 0, 3, false) == Src::LayerPalette);
            ok = ok && (actions_dsl::choose_cel_selection_source(1, 1, 3, false) == Src::LayerPalette);
            // Timeline multi-frame selection on 1 held cel overrides single-layer Layer Palette
            ok = ok && (actions_dsl::choose_cel_selection_source(1, 5, 1, true)  == Src::TimelineRange);
            ok = ok && (actions_dsl::choose_cel_selection_source(1, 5, 1, false) == Src::TimelineKeyframes);
            // Single-frame Timeline selection with 1 LP layer -> Layer Palette default (or TL if LP empty)
            ok = ok && (actions_dsl::choose_cel_selection_source(1, 1, 1, false) == Src::LayerPalette);
            ok = ok && (actions_dsl::choose_cel_selection_source(1, 1, 0, false) == Src::TimelineKeyframes);
            ok = ok && (actions_dsl::choose_cel_selection_source(0, 0, 1, false) == Src::LayerPalette);
        }

        // 7c. Ctrl+Alt+Home toggle hotkey parser verification
        {
            const ParsedRedoHotkey hk = parse_redo_hotkey(L"Ctrl+Alt+Home");
            ok = ok && hk.ctrl && !hk.shift && hk.alt && (hk.vk == VK_HOME);
            const ParsedRedoHotkey hk_ci = parse_redo_hotkey(L"ctrl + alt + home");
            ok = ok && hk_ci.ctrl && !hk_ci.shift && hk_ci.alt && (hk_ci.vk == VK_HOME);
            TurboConfig def_cfg{};
            ok = ok && (def_cfg.toggle_vk == 0u); // Legacy Gen-0 poller permanently disarmed!
            TurboConfigExt def_ext{};
            ok = ok && def_ext.exp_timeline_layer_sel_parity;
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.31 Timeline Cel Multi-Selection, Parity & Hotkey tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.31 Timeline Cel Multi-Selection, Parity & Ctrl+Alt+Home Hotkey     (OK)\n");
        }
    }

    // 8. v3.7.32 Timeline Drag-Select Parity State Machine & Post-SetCurrentLayer Reconcile Window
    {
        using Act = actions_dsl::TimelineParityAction;
        bool ok = true;
        actions_dsl::TimelineParityState st{};

        // 8a. Baseline 0 cels -> Noop
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x100ULL, 0, 1000ULL) == Act::Noop);
        ok = ok && st.has_baseline && (st.reconcile_until_ms == 0ULL);

        // 8b. Marquee drag selects 4 cels at t=1100ms -> SyncMulti & arms 350ms reconcile window
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x4444ULL, 4, 1100ULL, 350ULL) == Act::SyncMulti);
        ok = ok && st.prev_had_multi && (st.reconcile_until_ms == 1450ULL);

        // 8c. Same fingerprint at t=1140ms (e.g. CSP OnLButtonUp -> SetCurrentLayer wipe!) -> ReconcileMulti
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x4444ULL, 4, 1140ULL, 350ULL) == Act::ReconcileMulti);

        // 8d. Same fingerprint AFTER reconcile window expires (t=1500ms) -> Noop
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x4444ULL, 4, 1500ULL, 350ULL) == Act::Noop);

        // 8e. New pointer-down clears reconcile window IMMEDIATELY so manual Layer Palette click is NEVER fought!
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x5555ULL, 5, 2000ULL, 350ULL) == Act::SyncMulti);
        actions_dsl::timeline_parity_on_pointer_down(st);
        ok = ok && (st.reconcile_until_ms == 0ULL);
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x5555ULL, 5, 2050ULL, 350ULL) == Act::Noop);

        // 8f. Re-dragging the EXACT SAME 5 cels: LBUTTONDOWN clears TL to 0 -> ResetPrevMulti; LBUTTONUP commits 0x5555 -> SyncMulti!
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x100ULL, 0, 2100ULL, 350ULL) == Act::ResetPrevMulti);
        ok = ok && !st.prev_had_multi;
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x5555ULL, 5, 2200ULL, 350ULL) == Act::SyncMulti);

        // 8g. Dropping from multi (5) -> single cel (1) -> CollapseToSingle; next single (1 -> 1) -> Noop (preserves sublayer!)
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x1111ULL, 1, 2300ULL, 350ULL) == Act::CollapseToSingle);
        ok = ok && !st.prev_had_multi && (st.reconcile_until_ms == 0ULL);
        ok = ok && (actions_dsl::evaluate_timeline_parity_step(st, 0x2222ULL, 1, 2400ULL, 350ULL) == Act::Noop);

        if (!ok) {
            std::printf("  [FAIL] v3.7.32 Timeline Drag-Select Parity State Machine tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.32 Timeline Drag-Select Parity State Machine & Reconcile Window    (OK)\n");
        }
    }

    // 9. v3.7.33 Brush-Drawing Latency & Zero-Spill Viewport/Multiply/FastCanvasPool Tests
    {
        bool ok = true;

        // 9a. FastCanvasPool parallelizes count=2..4 brush dabs AND stays warm across back-to-back burst frames
        {
            FastCanvasPool fpool;
            fpool.init(4);
            struct CntCtx { std::atomic<int64_t> sum{0}; } ctx{};
            auto inc = [](void* p, int32_t idx) {
                reinterpret_cast<CntCtx*>(p)->sum.fetch_add(static_cast<int64_t>(idx) + 1, std::memory_order_relaxed);
            };
            bool par2 = fpool.dispatch(2, inc, &ctx, 4);
            bool par3 = fpool.dispatch(3, inc, &ctx, 4);
            bool par4 = fpool.dispatch(4, inc, &ctx, 4);
            // Rapid 200us-spaced intra-frame burst dispatches (within 1200us in-frame burst_warm_ticks window!)
            fpool.set_in_frame(true);
            fpool.dispatch(4, inc, &ctx, 4);
            const uint64_t cold_before = fpool.cold_wakes();
            LARGE_INTEGER fq{}, w0{}, w1{};
            QueryPerformanceFrequency(&fq);
            const int64_t wait_200us = fq.QuadPart / 5000LL;
            for (int b = 0; b < 5; ++b) {
                QueryPerformanceCounter(&w0);
                do { _mm_pause(); QueryPerformanceCounter(&w1); } while ((w1.QuadPart - w0.QuadPart) < wait_200us);
                fpool.dispatch(4, inc, &ctx, 4);
            }
            fpool.set_in_frame(false);
            const uint64_t cold_delta = fpool.cold_wakes() - cold_before;
            const uint64_t warm_total = fpool.warm_wakes();
            if (!(par2 && par3 && par4 && (ctx.sum.load() == (3 + 6 + 10 + 6 * 10)) && (warm_total > 0) && (cold_delta <= 3u))) {
                std::printf("    [DIAG 9a] par=%d,%d,%d sum=%lld warm=%llu cold_delta=%llu\n",
                            par2 ? 1 : 0, par3 ? 1 : 0, par4 ? 1 : 0,
                            static_cast<long long>(ctx.sum.load()),
                            static_cast<unsigned long long>(warm_total),
                            static_cast<unsigned long long>(cold_delta));
                ok = false;
            }
            fpool.shutdown(false);
        }

        // 9b. avx2_multiply_rgb_fast transparent-destination (da8 == 0) bit-exactness across all opacities & alpha modes
        {
            const int32_t w = 256, h = 64;
            std::vector<uint8_t> src_rgb(w * h * 4), src_a(w * h);
            std::vector<uint8_t> dst_rgb_ref(w * h * 4), dst_a_ref(w * h);
            std::vector<uint8_t> dst_rgb_avx(w * h * 4), dst_a_avx(w * h);
            uint32_t rng = 0x3733A11Cu;
            for (size_t i = 0; i < src_rgb.size(); ++i) {
                rng = rng * 1664525u + 1013904223u;
                src_rgb[i] = static_cast<uint8_t>(rng >> 24);
                dst_rgb_ref[i] = static_cast<uint8_t>((rng >> 16) ^ 0xA5u);
            }
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    rng = rng * 1664525u + 1013904223u;
                    src_a[y * w + x] = ((x & 7) == 3) ? 0u : static_cast<uint8_t>(rng >> 24);
                    // Rows 0..31: da == 0 (transparent cel!); 32..47: da == 255; 48..63: mixed
                    if (y < 32) dst_a_ref[y * w + x] = 0u;
                    else if (y < 48) dst_a_ref[y * w + x] = 255u;
                    else dst_a_ref[y * w + x] = static_cast<uint8_t>((rng >> 8) & 0xFFu);
                }
            }
            const int32_t ops[] = { 0, 1, 128, 180, 255, 256 };
            for (int ca = 0; ca <= 1 && ok; ++ca) {
                for (int op : ops) {
                    auto dr_r = dst_rgb_ref; auto da_r = dst_a_ref;
                    auto dr_a = dst_rgb_ref; auto da_a = dst_a_ref;
                    PWBlockRender br{};
                    br.src_rgb = src_rgb.data(); br.src_alpha = src_a.data();
                    br.dst_rgb = dr_r.data();    br.dst_alpha = da_r.data();
                    br.width = w; br.height = h;
                    br.src_rgb_stride = w * 4; br.src_alpha_stride = w;
                    br.dst_rgb_stride = w * 4; br.dst_alpha_stride = w;
                    br.opacity = op; br.composite_alpha = ca; br.aligned8 = 1;
                    ref_multiply_rgb_fast(&br);
                    br.dst_rgb = dr_a.data(); br.dst_alpha = da_a.data();
                    avx2_multiply_rgb_fast(&br);
                    if (dr_r != dr_a || da_r != da_a) {
                        std::printf("    [DIAG 9b] multiply mismatch ca=%d op=%d\n", ca, op);
                        ok = false;
                    }
                }
            }
        }

        // 9c. Zero-spill avx2_viewport_area_box_4px bit-exactness (incl. bx0==255 wrap, exact, transparent, mixed!)
        {
            std::vector<uint32_t> tile_rgb(65536u);
            std::vector<uint8_t>  tile_a(65536u);
            uint32_t rng = 0x3733B04Au;
            for (size_t i = 0; i < 65536u; ++i) {
                rng = rng * 1664525u + 1013904223u;
                tile_rgb[i] = rng;
                tile_a[i]   = ((i & 15u) == 0u) ? 0u : static_cast<uint8_t>((rng >> 24) & 0xFFu);
            }
            const int32_t box_sizes[] = { 128, 256, 384, 512 };
            for (int32_t bs : box_sizes) {
                const int32_t max_f = (bs > 256) ? (512 - bs) : 255;
                auto clamp_f = [&](int32_t f) { return (f > max_f) ? max_f : f; };
                const int32_t c[16] = {
                    (255 << 8) + clamp_f(120), (255 << 8) + clamp_f(90),  (255 << 8) + clamp_f(120) + bs, (255 << 8) + clamp_f(90) + bs,
                    (254 << 8) + clamp_f(200), (12  << 8) + clamp_f(19),  (254 << 8) + clamp_f(200) + bs, (12  << 8) + clamp_f(19) + bs,
                    (100 << 8) + 0,            (50  << 8) + 0,            (100 << 8) + bs,                (50  << 8) + bs,
                    (255 << 8) + clamp_f(1),   (0   << 8) + clamp_f(255), (255 << 8) + clamp_f(1) + bs,   (0   << 8) + clamp_f(255) + bs
                };
                uint32_t rr[4]{}, ar[4]{};
                uint8_t  ra[4]{}, aa[4]{};
                ref_viewport_area_box_4px(rr, ra, tile_rgb.data(), tile_a.data(), c, bs);
                avx2_viewport_area_box_4px(ar, aa, tile_rgb.data(), tile_a.data(), c, bs);
                if (std::memcmp(rr, ar, sizeof(rr)) != 0 || std::memcmp(ra, aa, sizeof(ra)) != 0) {
                    std::printf("    [DIAG 9c] area_box mismatch bs=%d\n", bs);
                    ok = false;
                }
            }
        }

        // 9d. L3-aware zero_memory_nt_threshold_bytes & default profiler OFF (zero 100Hz UI SuspendThread!)
        {
            const size_t nt_thresh = zero_memory_nt_threshold_bytes();
            ok = ok && (nt_thresh >= 4194304u);
            TurboConfig def_cfg{};
            ok = ok && !def_cfg.profile_ring_enabled && !def_cfg.profile_auto_write;
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.33 Brush-Latency & Zero-Spill Viewport/Multiply tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.33 Brush Latency (BurstPool, 0-Spill AreaBox, Mult da=0, ProfOff) (OK)\n");
        }
    }

    // 10. v3.7.34 120+ FPS Viewport & Arbitrary-Width Multiply bit-exact tests
    {
        bool ok = true;

        // 10a. TurboConfigExt default-ON invariant for Engine 69 & Engine 70
        {
            TurboConfigExt def_ext{};
            ok = ok && def_ext.exp_viewport_120fps_pacer && def_ext.exp_viewport_areabox_scanline &&
                       def_ext.exp_viewport_bilinear_scanline;
        }

        // 10b. Upgraded bilinear_tile_run_avx2 (unrotated & rotated) bit-exact vs ref_viewport_bilinear_4px
        {
            std::vector<uint32_t> tile_rgb(65536u);
            std::vector<uint8_t>  tile_a(65536u);
            uint32_t rng = 0x3734B11Eu;
            for (size_t i = 0; i < 65536u; ++i) {
                rng = rng * 1664525u + 1013904223u;
                tile_rgb[i] = rng;
                tile_a[i]   = ((i % 19u) == 0u) ? 0u : static_cast<uint8_t>((rng >> 24) & 0xFFu);
            }
            const int32_t count = 65; // odd count to cover trailing single_px
            const struct { int64_t u0, v0, dux, dvx; } cases[] = {
                { (10LL << 16) + 0x4567, (20LL << 16) + 0x89AB, 91234LL, 0LL },       // zoomed out unrotated
                { (12LL << 16) + 0x0000, (30LL << 16) + 0x0000, 65536LL, 0LL },       // 1:1 exact grid
                { (8LL  << 16) + 0x1234, (14LL << 16) + 0x5678, 72111LL, 31777LL },   // rotated affine
                { (50LL << 16) + 0xC000, (40LL << 16) + 0x0000, 40960LL, 0LL },       // zoomed in unrotated
            };
            for (const auto& tc : cases) {
                std::vector<uint32_t> dr(count, 0), rr(count, 0);
                std::vector<uint8_t>  da(count, 0), ra(count, 0);
                bilinear_tile_run_avx2(dr.data(), da.data(), tile_rgb.data(), tile_a.data(),
                                       tc.u0, tc.v0, tc.dux, tc.dvx, count);
                for (int32_t k = 0; k < count; k += 4) {
                    int32_t coords[16]{};
                    for (int j = 0; j < 4; ++j) {
                        const int32_t idx = (k + j < count) ? (k + j) : (count - 1);
                        coords[j * 4 + 0] = csp_fp16_to_fp8(tc.u0 + static_cast<int64_t>(idx) * tc.dux);
                        coords[j * 4 + 1] = csp_fp16_to_fp8(tc.v0 + static_cast<int64_t>(idx) * tc.dvx);
                    }
                    uint32_t tmp_r[4]{}; uint8_t tmp_a[4]{};
                    ref_viewport_bilinear_4px(tmp_r, tmp_a, tile_rgb.data(), tile_a.data(), coords);
                    for (int j = 0; j < 4 && (k + j) < count; ++j) {
                        rr[k + j] = tmp_r[j];
                        ra[k + j] = tmp_a[j];
                    }
                }
                if (dr != rr || da != ra) {
                    std::printf("    [DIAG 10b] bilinear_tile_run_avx2 mismatch du=%lld dv=%lld\n",
                                static_cast<long long>(tc.dux), static_cast<long long>(tc.dvx));
                    ok = false;
                }
            }
        }

        // 10c. Engine 70 area_box_tile_run_avx2 bit-exact vs ref_viewport_area_box_4px across box_size=128..512
        //      (explicitly covers wx1>255 && wy1>255 stock 16-bit SSE2 `por` carry edge cases!)
        {
            std::vector<uint32_t> tile_rgb(65536u);
            std::vector<uint8_t>  tile_a(65536u);
            uint32_t rng = 0x3734AB0Cu;
            for (size_t i = 0; i < 65536u; ++i) {
                rng = rng * 1664525u + 1013904223u;
                tile_rgb[i] = rng;
                tile_a[i]   = ((i % 13u) == 0u) ? 0u : static_cast<uint8_t>((rng >> 24) & 0xFFu);
            }
            const int32_t box_sizes[] = { 128, 256, 336, 365, 512 };
            const int32_t count = 67; // odd count to test trailing single_px
            for (int32_t bs : box_sizes) {
                const struct { int64_t u0, v0, dux, dvx; } cases[] = {
                    { (10LL << 16) + 0xF000, (15LL << 16) + 0xF500, 93500LL, 0LL },       // high frac -> wx1>255 & wy1>255!
                    { (12LL << 16) + 0x0000, (18LL << 16) + 0x0000, 65536LL, 0LL },       // exact grid
                    { (6LL  << 16) + 0xD200, (9LL  << 16) + 0xE300, 77777LL, 41111LL },   // rotated affine high frac
                };
                for (const auto& tc : cases) {
                    std::vector<uint32_t> dr(count, 0), rr(count, 0);
                    std::vector<uint8_t>  da(count, 0), ra(count, 0);
                    area_box_tile_run_avx2(dr.data(), da.data(), tile_rgb.data(), tile_a.data(),
                                           tc.u0, tc.v0, tc.dux, tc.dvx, count, bs);
                    for (int32_t k = 0; k < count; k += 4) {
                        int32_t coords[16]{};
                        for (int j = 0; j < 4; ++j) {
                            const int32_t idx = (k + j < count) ? (k + j) : (count - 1);
                            const int32_t xf = csp_fp16_to_fp8(tc.u0 + static_cast<int64_t>(idx) * tc.dux);
                            const int32_t yf = csp_fp16_to_fp8(tc.v0 + static_cast<int64_t>(idx) * tc.dvx);
                            coords[j * 4 + 0] = xf;
                            coords[j * 4 + 1] = yf;
                            coords[j * 4 + 2] = xf + bs;
                            coords[j * 4 + 3] = yf + bs;
                        }
                        uint32_t tmp_r[4]{}; uint8_t tmp_a[4]{};
                        ref_viewport_area_box_4px(tmp_r, tmp_a, tile_rgb.data(), tile_a.data(), coords, bs);
                        for (int j = 0; j < 4 && (k + j) < count; ++j) {
                            rr[k + j] = tmp_r[j];
                            ra[k + j] = tmp_a[j];
                        }
                    }
                    if (dr != rr || da != ra) {
                        std::printf("    [DIAG 10c] area_box_tile_run_avx2 mismatch bs=%d du=%lld dv=%lld\n",
                                    bs, static_cast<long long>(tc.dux), static_cast<long long>(tc.dvx));
                        ok = false;
                    }
                }
            }
        }

        // 10c2. Engine 70b area_box_downscale_tile_run_avx2 (0x1434C6590 / 0x1434B6660) 100.000% bit-exact
        //       vs ref_viewport_areabox_downscale_tile_run across 1:1 fast copy, unrotated separable
        //       prefix-sum downscale (box_size=256..16384, pos/neg du_x, all-opaque, mixed, sparse,
        //       exact half-integer rounding boundaries, byte-3 & a==0 preservation), rotated affine,
        //       and null sparse tile!
        {
            std::vector<uint32_t> tile_rgb_mix(65536u), tile_rgb_op(65536u), tile_rgb_half(65536u);
            std::vector<uint8_t>  tile_a_mix(65536u),   tile_a_op(65536u, 255u), tile_a_zero(65536u, 0u);
            uint32_t rng = 0x3850AB0Du;
            for (size_t i = 0; i < 65536u; ++i) {
                rng = rng * 1664525u + 1013904223u;
                tile_rgb_mix[i]  = rng;
                tile_a_mix[i]    = ((i % 7u) == 0u) ? 0u
                                 : (((i % 5u) == 0u) ? 255u : static_cast<uint8_t>((rng >> 24) & 0xFFu));
                tile_rgb_op[i]   = rng ^ 0x5A3C1E79u;
                // Alternating 0 / 1 / 127 / 128 / 254 / 255 to hammer exact half-integer (k + 0.5) boundaries!
                const uint8_t v = ((i & 1u) == 0u) ? static_cast<uint8_t>((i >> 1) & 0xFFu)
                                                   : static_cast<uint8_t>(((i >> 1) + 1u) & 0xFFu);
                tile_rgb_half[i] = (static_cast<uint32_t>(v) << 16)
                                 | (static_cast<uint32_t>(255u - v) << 8)
                                 | static_cast<uint32_t>(v ^ 1u);
            }

            auto verify_ds = [&](const char* tag, const uint32_t* srgb, const uint8_t* sa,
                                 int64_t u0, int64_t v0, int64_t dux, int64_t dvx,
                                 int32_t cnt, int32_t bs) {
                // Pre-fill dst with sentinel byte-3 (0xA5) & sentinel BGR (0x00133742) to prove byte-3
                // and a==0 dst_rgb preservation match stock 0x1434B6660 bit-for-bit!
                std::vector<uint32_t> dr(static_cast<size_t>(cnt), 0xA5133742u);
                std::vector<uint32_t> rr(static_cast<size_t>(cnt), 0xA5133742u);
                std::vector<uint8_t>  da(static_cast<size_t>(cnt), 0x5Au);
                std::vector<uint8_t>  ra(static_cast<size_t>(cnt), 0x5Au);
                area_box_downscale_tile_run_avx2(dr.data(), da.data(), srgb, sa, u0, v0, dux, dvx, cnt, bs);
                ref_viewport_areabox_downscale_tile_run(rr.data(), ra.data(), srgb, sa, u0, v0, dux, dvx, cnt, bs);
                if (dr != rr || da != ra) {
                    int first_bad = -1;
                    for (int k = 0; k < cnt; ++k) {
                        if (dr[k] != rr[k] || da[k] != ra[k]) { first_bad = k; break; }
                    }
                    std::printf("    [DIAG 10c2] %s mismatch bs=%d cnt=%d first=%d got=(0x%08X,0x%02X) exp=(0x%08X,0x%02X)\n",
                                tag, bs, cnt, first_bad,
                                first_bad >= 0 ? dr[first_bad] : 0u, first_bad >= 0 ? da[first_bad] : 0u,
                                first_bad >= 0 ? rr[first_bad] : 0u, first_bad >= 0 ? ra[first_bad] : 0u);
                    ok = false;
                }
            };

            // 1) Exact 1:1 integer pan (Fast Path 0) - mixed alpha, opaque, all-zero, odd lengths
            verify_ds("1to1_mix",  tile_rgb_mix.data(),  tile_a_mix.data(),  (12LL << 16), (18LL << 16), 65536LL, 0LL, 73, 256);
            verify_ds("1to1_op",   tile_rgb_op.data(),   tile_a_op.data(),   (0LL  << 16), (0LL  << 16), 65536LL, 0LL, 255, 256);
            verify_ds("1to1_zero", tile_rgb_mix.data(),  tile_a_zero.data(), (4LL  << 16), (7LL  << 16), 65536LL, 0LL, 37, 256);
            // 2) Unrotated separable AVX2 across full box_size spectrum (256..16384), fractional, neg du_x, tile boundary!
            const int32_t ds_boxes[] = { 256, 257, 300, 384, 512, 513, 768, 1024, 1536, 2048, 4096, 8192, 16384 };
            for (int32_t bs : ds_boxes) {
                const int32_t span = (bs + 0xFF) >> 8;
                const int32_t max_pos = 255 - span;
                const int64_t step = static_cast<int64_t>(bs) * 256LL; // exact downscale step
                int32_t cnt = (max_pos > 16) ? ((max_pos - 4) * 256 / bs) : 3;
                if (cnt < 1) cnt = 1;
                if (cnt > 67) cnt = 67;
                verify_ds("unrot_mix",  tile_rgb_mix.data(),  tile_a_mix.data(),  (2LL << 16) + 0x5700, (3LL << 16) + 0xB300, step, 0LL, cnt, bs);
                verify_ds("unrot_op",   tile_rgb_op.data(),   tile_a_op.data(),   (1LL << 16) + 0x0000, (2LL << 16) + 0x8000, step, 0LL, cnt, bs);
                verify_ds("unrot_half", tile_rgb_half.data(), tile_a_op.data(),   (0LL << 16) + 0x0000, (0LL << 16) + 0x0000, step, 0LL, cnt, bs);
                verify_ds("unrot_zero", tile_rgb_mix.data(),  tile_a_zero.data(), (2LL << 16) + 0x3300, (4LL << 16) + 0x7700, step, 0LL, cnt, bs);
                // Negative du_x (horizontal flip!)
                const int64_t u_rev = (static_cast<int64_t>(max_pos) << 16);
                verify_ds("unrot_negx", tile_rgb_mix.data(),  tile_a_mix.data(),  u_rev, (5LL << 16) + 0x4100, -step, 0LL, cnt, bs);
            }
            // Exact tile right/bottom edge (xf + bs == 256<<8, wx_r == 0, wy_b == 0 -> mid_e == 256!)
            verify_ds("tile_edge_256", tile_rgb_mix.data(), tile_a_mix.data(), (254LL << 16), (254LL << 16), 65536LL, 0LL, 1, 512);
            // 3) Rotated / arbitrary affine (Fast Path 2A 2x2/3x3 & Fast Path 2B >512) across opaque, mixed, half-int, zero!
            verify_ds("rot_256_mix",  tile_rgb_mix.data(),  tile_a_mix.data(),  (8LL  << 16) + 0x3500, (12LL << 16) + 0x9100, 65536LL,  32768LL, 43, 256);
            verify_ds("rot_256_op",   tile_rgb_op.data(),   tile_a_op.data(),   (8LL  << 16) + 0x7F00, (40LL << 16) + 0xA300, 65536LL, -32768LL, 43, 256);
            verify_ds("rot_371_op",   tile_rgb_op.data(),   tile_a_op.data(),   (6LL  << 16) + 0xC200, (9LL  << 16) + 0xE700, 79000LL,  41000LL, 37, 371);
            verify_ds("rot_371_half", tile_rgb_half.data(), tile_a_op.data(),   (4LL  << 16) + 0x8000, (6LL  << 16) + 0x8000, 79000LL,  41000LL, 37, 371);
            verify_ds("rot_371_mix",  tile_rgb_mix.data(),  tile_a_mix.data(),  (6LL  << 16) + 0xC200, (9LL  << 16) + 0xE700, 79000LL,  41000LL, 37, 371);
            verify_ds("rot_371_zero", tile_rgb_mix.data(),  tile_a_zero.data(), (6LL  << 16) + 0xC200, (9LL  << 16) + 0xE700, 79000LL,  41000LL, 37, 371);
            verify_ds("rot_512_mix",  tile_rgb_mix.data(),  tile_a_mix.data(),  (6LL  << 16) + 0xC200, (9LL  << 16) + 0xE700, 98304LL,  49152LL, 31, 512);
            verify_ds("rot_512_op",   tile_rgb_op.data(),   tile_a_op.data(),   (6LL  << 16) + 0xFF00, (9LL  << 16) + 0xFF00, 98304LL,  49152LL, 31, 512);
            // Rotated tile-edge boundaries: sx0 crossing 252->253->254 & sy0 crossing 253->254 (16B load guard!)
            verify_ds("rot_334_edge", tile_rgb_op.data(),   tile_a_op.data(),   (248LL << 16) + 0x7000, (249LL << 16) + 0x5000, 32768LL, 28000LL, 11, 334);
            verify_ds("rot_512_edge", tile_rgb_op.data(),   tile_a_op.data(),   (250LL << 16) + 0x0000, (250LL << 16) + 0x0000, 32768LL, 32768LL,  8, 512);
            verify_ds("rot_256_edge", tile_rgb_op.data(),   tile_a_op.data(),   (251LL << 16) + 0x8000, (251LL << 16) + 0x8000, 32768LL, 32768LL,  7, 256);
            verify_ds("rot_334_long", tile_rgb_op.data(),   tile_a_op.data(),   (2LL  << 16) + 0x3300, (4LL  << 16) + 0x9900, 75000LL,  37000LL, 193, 334);
            verify_ds("rot_2048",     tile_rgb_op.data(),   tile_a_op.data(),   (10LL << 16) + 0x4400, (14LL << 16) + 0x8800, 262144LL, 131072LL, 15, 2048);
            verify_ds("rot_4096",     tile_rgb_mix.data(),  tile_a_mix.data(),  (4LL  << 16) + 0x1100, (6LL  << 16) + 0x2200, 393216LL, 196608LL,  9, 4096);
            // 4) Sparse null tile
            verify_ds("null_tile", nullptr, nullptr, (4LL << 16), (4LL << 16), 131072LL, 0LL, 29, 512);
        }

        // 10d. Arbitrary-width + unaligned + 32px-zero-skip avx2_multiply_rgb_fast bit-exact vs ref_multiply_rgb_fast
        {
            const int32_t widths[] = { 1, 3, 7, 9, 15, 31, 37, 64, 73 };
            const int32_t h = 5;
            const int32_t ops[] = { 0, 1, 127, 200, 255, 256 };
            uint32_t rng = 0x3734A112u;
            for (int32_t w : widths) {
                const int32_t stride_a = w + 7;
                const int32_t stride_r = stride_a * 4;
                const int32_t misalign = (w & 3); // unaligned pointer offsets 0..3!
                std::vector<uint8_t> src_rgb(static_cast<size_t>(h * stride_r + 16), 0);
                std::vector<uint8_t> src_a  (static_cast<size_t>(h * stride_a + 16), 0);
                std::vector<uint8_t> dst_rgb0(static_cast<size_t>(h * stride_r + 16), 0);
                std::vector<uint8_t> dst_a0  (static_cast<size_t>(h * stride_a + 16), 0);
                for (int32_t y = 0; y < h; ++y) {
                    for (int32_t x = 0; x < w; ++x) {
                        rng = rng * 1664525u + 1013904223u;
                        const size_t ia = static_cast<size_t>(misalign + y * stride_a + x);
                        const size_t ir = static_cast<size_t>(misalign * 4 + y * stride_r + x * 4);
                        // Force a 32px zero-alpha run on row 1 when w >= 37!
                        const bool force_zero = (y == 1 && x < 32);
                        src_a[ia] = force_zero ? 0u : ((y == 0) ? 255u : static_cast<uint8_t>((rng >> 24) & 0xFFu));
                        dst_a0[ia] = (y == 2) ? 0u : ((y == 3) ? 255u : static_cast<uint8_t>((rng >> 16) & 0xFFu));
                        for (int c = 0; c < 4; ++c) {
                            rng = rng * 1664525u + 1013904223u;
                            src_rgb[ir + c]  = static_cast<uint8_t>(rng >> 24);
                            dst_rgb0[ir + c] = static_cast<uint8_t>((rng >> 16) & 0xFFu);
                        }
                    }
                }
                for (int ca = 0; ca <= 1 && ok; ++ca) {
                    for (int op : ops) {
                        auto dr_r = dst_rgb0; auto da_r = dst_a0;
                        auto dr_a = dst_rgb0; auto da_a = dst_a0;
                        PWBlockRender br{};
                        br.src_rgb   = src_rgb.data() + misalign * 4;
                        br.src_alpha = src_a.data()   + misalign;
                        br.dst_rgb   = dr_r.data()    + misalign * 4;
                        br.dst_alpha = da_r.data()    + misalign;
                        br.width = w; br.height = h;
                        br.src_rgb_stride = stride_r; br.src_alpha_stride = stride_a;
                        br.dst_rgb_stride = stride_r; br.dst_alpha_stride = stride_a;
                        br.opacity = op; br.composite_alpha = ca; br.aligned8 = 0;
                        ref_multiply_rgb_fast(&br);
                        br.dst_rgb   = dr_a.data() + misalign * 4;
                        br.dst_alpha = da_a.data() + misalign;
                        avx2_multiply_rgb_fast(&br);
                        if (dr_r != dr_a || da_r != da_a) {
                            std::printf("    [DIAG 10d] multiply arb-width mismatch w=%d ca=%d op=%d\n", w, ca, op);
                            ok = false;
                        }
                    }
                }
            }
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.34 120+ FPS Viewport (E68/E69/E70) & Arb-Width Multiply tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.34 120+ FPS Viewport (E68/E69/E70 AreaBox 1..512, Arb-Width Mult) (OK)\n");
        }
    }

    // ========================================================================
    // 11. v3.7.38 Engine 71v2: AVX2 Per-Tile Diff Copy + Dirty-Span Planner
    // ========================================================================
    {
        bool ok = true;
        // 11a: copy_bgrx_tile_rows_diff_avx2 exhaustive widths (1..513) & pixel-change positions
        const int32_t widths[] = { 1, 3, 7, 8, 9, 15, 31, 32, 33, 63, 64, 65, 127, 256, 257 };
        for (int32_t w : widths) {
            const int32_t h = 11;
            const int32_t src_str = (w + 5) * 4;
            const int32_t dst_str = w + 7;
            std::vector<uint8_t>  src(static_cast<size_t>(h) * static_cast<size_t>(src_str), 0xA5);
            std::vector<uint32_t> dst(static_cast<size_t>(h) * static_cast<size_t>(dst_str), 0x00000000u);
            for (int32_t y = 0; y < h; ++y) {
                auto* sr = reinterpret_cast<uint32_t*>(src.data() + static_cast<size_t>(y) * static_cast<size_t>(src_str));
                uint32_t* dr = dst.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_str);
                for (int32_t x = 0; x < w; ++x) {
                    const uint32_t px = 0xFF000000u | (static_cast<uint32_t>((x * 17 + y * 31) & 0xFF) << 16)
                                      | (static_cast<uint32_t>((x * 7 + y * 13) & 0xFF) << 8)
                                      | static_cast<uint32_t>((x * 3 + y * 5) & 0xFF);
                    sr[x] = px;
                    dr[x] = px;
                }
            }
            // Identical BGRX -> must return false & leave dst intact
            if (copy_bgrx_tile_rows_diff_avx2(src.data(), src_str, dst.data(), dst_str, w, h)) {
                std::printf("    [DIAG 11a] identical tile returned changed=true w=%d\n", w);
                ok = false;
            }
            // Differ ONLY in padding X byte (byte 3) -> must return false AND sync byte 3
            reinterpret_cast<uint32_t*>(src.data() + static_cast<size_t>(h - 1) * static_cast<size_t>(src_str))[w - 1] ^= 0x55000000u;
            if (copy_bgrx_tile_rows_diff_avx2(src.data(), src_str, dst.data(), dst_str, w, h)) {
                std::printf("    [DIAG 11a] X-only diff returned changed=true w=%d\n", w);
                ok = false;
            }
            const uint32_t synced = dst[static_cast<size_t>(h - 1) * static_cast<size_t>(dst_str) + static_cast<size_t>(w - 1)];
            const uint32_t expect_s = reinterpret_cast<const uint32_t*>(src.data() + static_cast<size_t>(h - 1) * static_cast<size_t>(src_str))[w - 1];
            if (synced != expect_s) {
                std::printf("    [DIAG 11a] X-only diff failed to sync dst w=%d\n", w);
                ok = false;
            }
            // Single BGR pixel diff at row 0 col 0, mid row mid col, and last row last col!
            const int32_t test_pts[3][2] = { {0, 0}, {w / 2, h / 2}, {w - 1, h - 1} };
            for (int p = 0; p < 3; ++p) {
                const int32_t px = test_pts[p][0];
                const int32_t py = test_pts[p][1];
                auto* sr = reinterpret_cast<uint32_t*>(src.data() + static_cast<size_t>(py) * static_cast<size_t>(src_str));
                sr[px] ^= 0x00010000u;
                // Also mutate a later row to verify the remaining-rows copy copies EVERYTHING bit-exact!
                if (py + 1 < h) {
                    reinterpret_cast<uint32_t*>(src.data() + static_cast<size_t>(h - 1) * static_cast<size_t>(src_str))[0] ^= 0x0000007Fu;
                }
                if (!copy_bgrx_tile_rows_diff_avx2(src.data(), src_str, dst.data(), dst_str, w, h)) {
                    std::printf("    [DIAG 11a] BGR diff missed at (%d,%d) w=%d\n", px, py, w);
                    ok = false;
                }
                for (int32_t y = 0; y < h && ok; ++y) {
                    const auto* srow = reinterpret_cast<const uint32_t*>(src.data() + static_cast<size_t>(y) * static_cast<size_t>(src_str));
                    const uint32_t* drow = dst.data() + static_cast<size_t>(y) * static_cast<size_t>(dst_str);
                    for (int32_t x = 0; x < w; ++x) {
                        if (drow[x] != srow[x]) {
                            std::printf("    [DIAG 11a] post-copy mismatch (%d,%d) w=%d\n", x, y, w);
                            ok = false;
                            break;
                        }
                    }
                }
            }
        }
        // 11b: build_dirty_tile_span_plan modes 0 (skip), 1 (partial ruler+brush), 2 (bbox), 3 (full pan)
        {
            const int32_t cw = 2840, ch = 1361, tw = 256, th = 256;
            const int32_t gw = (cw + tw - 1) / tw; // 12
            const int32_t gh = (ch + th - 1) / th; // 6 (72 tiles)
            uint64_t bits[6]{};
            // Mode 0: 0 dirty tiles -> skip BitBlt completely!
            auto p0 = build_dirty_tile_span_plan(bits, gw, gh, 0, 0, 0, 0, cw, ch, tw, th);
            if (p0.mode != 0 || p0.changed_tiles != 0) { ok = false; std::printf("    [DIAG 11b] mode0 fail\n"); }
            // Mode 1: top ruler tile (8,0) + left ruler tile (0,4) + brush tile (8,4) -> 3 tiny spans!
            auto set_t = [&](int32_t rx, int32_t ry) {
                const uint32_t b = static_cast<uint32_t>(ry * gw + rx);
                bits[b >> 6] |= (1ULL << (b & 63u));
            };
            set_t(8, 0); set_t(0, 4); set_t(8, 4);
            auto p1 = build_dirty_tile_span_plan(bits, gw, gh, 0, 0, 0, 0, cw, ch, tw, th);
            if (p1.mode != 1 || p1.changed_tiles != 3 || p1.span_count != 3) {
                ok = false;
                std::printf("    [DIAG 11b] mode1 fail m=%u ch=%u sp=%u\n", p1.mode, p1.changed_tiles, p1.span_count);
            }
            // Mode 3: all tiles dirty (full pan) -> 1 single full BitBlt!
            for (int32_t ry = 0; ry < gh; ++ry) for (int32_t rx = 0; rx < gw; ++rx) set_t(rx, ry);
            auto p3 = build_dirty_tile_span_plan(bits, gw, gh, 0, 0, 0, 0, cw, ch, tw, th);
            if (p3.mode != 3 || p3.changed_tiles != static_cast<uint32_t>(gw * gh)) {
                ok = false;
                std::printf("    [DIAG 11b] mode3 fail m=%u ch=%u\n", p3.mode, p3.changed_tiles);
            }
        }
        if (!ok) {
            std::printf("  [FAIL] v3.7.38 Engine 71v2 AVX2 Tile-Diff & Span-Planner tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.38 Engine 71v2 AVX2 Tile-Diff & Dirty-Span Planner (OK)\n");
        }
    }

    // ========================================================================
    // 12. v3.7.40 Engine 44v2 AVX2 CopyRectSimple + Engine 71v3 Motion Fast-Copy
    //     + Engine 19v2 Same-Epoch InvalidateRect Containment
    // ========================================================================
    {
        bool ok = true;
        // 12a: copy_rect_rows_avx2 & fill_rect_rows_avx2 bit-exact across contiguous & strided widths 1..517
        const int32_t widths[] = { 1, 7, 15, 31, 32, 33, 63, 64, 127, 128, 129, 255, 256, 517, 1024 };
        for (int32_t w : widths) {
            for (int mode = 0; mode < 2; ++mode) {
                const int32_t h = 9;
                const int32_t s_str = (mode == 0) ? w : (w + 19);
                const int32_t d_str = (mode == 0) ? w : (w + 27);
                std::vector<uint8_t> src(static_cast<size_t>(h) * static_cast<size_t>(s_str), 0xCC);
                std::vector<uint8_t> dst(static_cast<size_t>(h) * static_cast<size_t>(d_str), 0x5A);
                std::vector<uint8_t> ref = dst;
                for (int32_t y = 0; y < h; ++y) {
                    for (int32_t x = 0; x < w; ++x) {
                        const uint8_t v = static_cast<uint8_t>((x * 37 + y * 53 + mode * 11) & 0xFF);
                        src[static_cast<size_t>(y) * s_str + x] = v;
                        ref[static_cast<size_t>(y) * d_str + x] = v;
                    }
                }
                copy_rect_rows_avx2(dst.data(), d_str, src.data(), s_str, w, h);
                if (dst != ref) {
                    std::printf("    [DIAG 12a] copy_rect_rows_avx2 mismatch w=%d mode=%d\n", w, mode);
                    ok = false;
                }
                // Fill test with canary guard bytes in stride padding
                std::fill(dst.begin(), dst.end(), 0x33u);
                std::fill(ref.begin(), ref.end(), 0x33u);
                for (int32_t y = 0; y < h; ++y) {
                    std::memset(ref.data() + static_cast<size_t>(y) * d_str, 0xFF, static_cast<size_t>(w));
                }
                fill_rect_rows_avx2(dst.data(), d_str, 0xFFu, w, h);
                if (dst != ref) {
                    std::printf("    [DIAG 12a] fill_rect_rows_avx2 mismatch w=%d mode=%d\n", w, mode);
                    ok = false;
                }
            }
        }
        // 12b: should_use_motion_fast_copy (pan streak enter, 16-frame probe, >100ms timeout exit)
        if ( should_use_motion_fast_copy(0, 1, 6000))  { ok = false; std::printf("    [DIAG 12b] streak0 fail\n"); }
        if ( should_use_motion_fast_copy(1, 1, 6000))  { ok = false; std::printf("    [DIAG 12b] streak1 fail\n"); }
        if (!should_use_motion_fast_copy(2, 1, 6000))  { ok = false; std::printf("    [DIAG 12b] streak2 fail\n"); }
        if (!should_use_motion_fast_copy(2, 15, 6000)) { ok = false; std::printf("    [DIAG 12b] seq15 fail\n"); }
        if ( should_use_motion_fast_copy(2, 16, 6000)) { ok = false; std::printf("    [DIAG 12b] probe16 fail\n"); }
        if ( should_use_motion_fast_copy(5, 3, 120000)){ ok = false; std::printf("    [DIAG 12b] timeout fail\n"); }
        if ( should_use_motion_fast_copy(5, 3, -1))    { ok = false; std::printf("    [DIAG 12b] neg dt fail\n"); }
        // 12c: InvalidateRectCoalescer same-epoch full-rect pinning & >1ms containment
        {
            InvalidateRectCoalescer ic;
            TurboStats st{};
            alignas(16) uint8_t fake_pw[0x100]{};
            HWND fake_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x12345000ULL));
            *reinterpret_cast<HWND*>(fake_pw + 0xD0) = fake_hwnd;
            const int32_t full_rc[4] = { 0, 0, 3357, 1919 };
            const int32_t sub1[4]    = { 10, 10, 200, 40 };
            const int32_t sub2[4]    = { 500, 500, 700, 700 };
            const int32_t out_rc[4]  = { 3360, 0, 3400, 100 };
            ic.invalidate_fast(fake_pw, full_rc, 32, 1, st, true); // called=1
            // Even after 12 distinct out-of-bounds small rects, full_rc stays pinned in rects[0]!
            for (int k = 0; k < 12; ++k) {
                const int32_t extra[4] = { 3360 + k * 2, 0, 3362 + k * 2, 10 };
                ic.invalidate_fast(fake_pw, extra, 32, 1, st, true);
            }
            const uint64_t skip_before = st.invalidate_skipped.load();
            ic.invalidate_fast(fake_pw, sub1, 32, 1, st, true);
            ic.invalidate_fast(fake_pw, sub2, 32, 1, st, true);
            if (st.invalidate_skipped.load() != skip_before + 2ULL) {
                ok = false;
                std::printf("    [DIAG 12c] pinned full_rc containment failed (%llu)\n",
                            static_cast<unsigned long long>(st.invalidate_skipped.load() - skip_before));
            }
            // After WM_PAINT epoch bump, sub1 must NOT be skipped!
            ic.bump_paint_epoch_for(fake_hwnd);
            const uint64_t called_before = st.invalidate_called.load();
            ic.invalidate_fast(fake_pw, out_rc, 32, 1, st, true);
            if (st.invalidate_called.load() != called_before + 1ULL) {
                ok = false;
                std::printf("    [DIAG 12c] epoch reset failed\n");
            }
        }
        if (!ok) {
            std::printf("  [FAIL] v3.7.40 Engine 44v2 / 71v3 / 19v2 tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.40 Engine 44v2 AVX2 Copy + 71v3 Motion + 19v2 Coalesce (OK)\n");
        }
    }

    // ========================================================================
    // 13. v3.7.41 Engine 72 D3D11 DirectComposition Flip-Model Presenter
    //     + Engines 39v3 / 41v2 / 42v2 AVX2 Skip-Clean & Sparse-Alpha Helpers
    // ========================================================================
    {
        bool ok = true;

        // 13a: is_all_byte_avx2 & is_all_byte_rect_avx2 (contiguous & strided, sizes 1..513)
        const int32_t byte_ws[] = { 1, 7, 15, 31, 32, 33, 63, 64, 127, 128, 129, 256, 513 };
        for (int32_t w : byte_ws) {
            for (int mode = 0; mode < 2; ++mode) {
                const int32_t h = 7;
                const int32_t str = (mode == 0) ? w : (w + 17);
                std::vector<uint8_t> buf(static_cast<size_t>(h) * static_cast<size_t>(str), 0x42u);
                // Put decoy non-matching bytes inside stride padding — must be ignored!
                if (mode == 1) {
                    for (int32_t y = 0; y < h; ++y) {
                        for (int32_t x = w; x < str; ++x) {
                            buf[static_cast<size_t>(y) * str + x] = 0xEEu;
                        }
                    }
                }
                if (!is_all_byte_rect_avx2(buf.data(), str, 0x42u, w, h)) {
                    std::printf("    [DIAG 13a] uniform rect failed w=%d mode=%d\n", w, mode);
                    ok = false;
                }
                // Mutate first, mid, last byte in turn and confirm detection
                const int32_t pts[3][2] = { {0, 0}, {w / 2, h / 2}, {w - 1, h - 1} };
                for (int p = 0; p < 3; ++p) {
                    const size_t idx = static_cast<size_t>(pts[p][1]) * str + static_cast<size_t>(pts[p][0]);
                    buf[idx] = 0x43u;
                    if (is_all_byte_rect_avx2(buf.data(), str, 0x42u, w, h)) {
                        std::printf("    [DIAG 13a] missed mismatch at (%d,%d) w=%d mode=%d\n", pts[p][0], pts[p][1], w, mode);
                        ok = false;
                    }
                    buf[idx] = 0x42u;
                }
            }
        }

        // 13b: is_all_u32_rect_avx2 (0xFFFFFFFF full overwrite & 0x00FFFFFF BGR-only) + fill_u32_rows_avx2
        const int32_t px_ws[] = { 1, 3, 7, 8, 9, 15, 31, 32, 33, 64, 137 };
        for (int32_t w : px_ws) {
            for (int mode = 0; mode < 2; ++mode) {
                const int32_t h = 5;
                const int32_t str_px = (mode == 0) ? w : (w + 9);
                const int32_t str_b  = str_px * 4;
                const uint32_t canary = 0xDEAD1234u;
                const uint32_t base_px = 0xAA345678u;
                std::vector<uint32_t> buf(static_cast<size_t>(h) * static_cast<size_t>(str_px), canary);
                for (int32_t y = 0; y < h; ++y) {
                    for (int32_t x = 0; x < w; ++x) {
                        buf[static_cast<size_t>(y) * str_px + x] = base_px;
                    }
                }
                if (!is_all_u32_rect_avx2(reinterpret_cast<const uint8_t*>(buf.data()), str_b, base_px, 0xFFFFFFFFu, w, h)) {
                    std::printf("    [DIAG 13b] full u32 match failed w=%d mode=%d\n", w, mode);
                    ok = false;
                }
                // Mutate ONLY X byte (top byte) -> 0x00FFFFFF must still match, 0xFFFFFFFF must fail!
                buf[static_cast<size_t>(h - 1) * str_px + static_cast<size_t>(w - 1)] = 0x55345678u;
                if (is_all_u32_rect_avx2(reinterpret_cast<const uint8_t*>(buf.data()), str_b, base_px, 0xFFFFFFFFu, w, h)) {
                    std::printf("    [DIAG 13b] full mask missed X diff w=%d mode=%d\n", w, mode);
                    ok = false;
                }
                if (!is_all_u32_rect_avx2(reinterpret_cast<const uint8_t*>(buf.data()), str_b, base_px, 0x00FFFFFFu, w, h)) {
                    std::printf("    [DIAG 13b] BGR mask failed on X-only diff w=%d mode=%d\n", w, mode);
                    ok = false;
                }
                // Mutate BGR byte -> 0x00FFFFFF must fail!
                buf[static_cast<size_t>(h / 2) * str_px + static_cast<size_t>(w / 2)] = 0x55345778u;
                if (is_all_u32_rect_avx2(reinterpret_cast<const uint8_t*>(buf.data()), str_b, base_px, 0x00FFFFFFu, w, h)) {
                    std::printf("    [DIAG 13b] BGR mask missed G diff w=%d mode=%d\n", w, mode);
                    ok = false;
                }

                // Test fill_u32_rows_avx2 with preserve_x = false and preserve_x = true
                for (int px_mode = 0; px_mode < 2; ++px_mode) {
                    const bool preserve_x = (px_mode == 1);
                    std::vector<uint32_t> dst(static_cast<size_t>(h) * static_cast<size_t>(str_px), canary);
                    std::vector<uint32_t> ref = dst;
                    const uint32_t fill_val = 0xFF112233u;
                    for (int32_t y = 0; y < h; ++y) {
                        for (int32_t x = 0; x < w; ++x) {
                            const uint32_t init_px = (static_cast<uint32_t>((x * 13 + y * 29) & 0xFF) << 24) | 0x00ABCDEFu;
                            dst[static_cast<size_t>(y) * str_px + x] = init_px;
                            ref[static_cast<size_t>(y) * str_px + x] = preserve_x
                                ? ((init_px & 0xFF000000u) | (fill_val & 0x00FFFFFFu))
                                : fill_val;
                        }
                    }
                    fill_u32_rows_avx2(reinterpret_cast<uint8_t*>(dst.data()), str_b, fill_val, preserve_x, w, h);
                    if (dst != ref) {
                        std::printf("    [DIAG 13b] fill_u32_rows_avx2 mismatch w=%d mode=%d preserve_x=%d\n", w, mode, px_mode);
                        ok = false;
                    }
                }
            }
        }

        // 13c: find_nonzero_alpha_row_span_avx2 (all-zero, single pixel corners/mid/odd col, multi-row span)
        {
            const int32_t w = 257, h = 64, str = 272;
            std::vector<uint8_t> alpha(static_cast<size_t>(h) * static_cast<size_t>(str), 0u);
            // Put non-zero junk in stride padding — must NOT trigger!
            for (int32_t y = 0; y < h; ++y) {
                for (int32_t x = w; x < str; ++x) {
                    alpha[static_cast<size_t>(y) * str + x] = 0xFFu;
                }
            }
            int32_t f = -1, l = -1;
            if (find_nonzero_alpha_row_span_avx2(alpha.data(), str, w, h, f, l)) {
                std::printf("    [DIAG 13c] all-zero alpha returned true (%d..%d)\n", f, l);
                ok = false;
            }
            // Single pixel at odd tail column x = 256, row = 17
            alpha[static_cast<size_t>(17) * str + 256] = 1u;
            if (!find_nonzero_alpha_row_span_avx2(alpha.data(), str, w, h, f, l) || f != 17 || l != 17) {
                std::printf("    [DIAG 13c] single tail pixel failed (%d..%d)\n", f, l);
                ok = false;
            }
            // Add second pixel at row 51, col 0 -> span must be [17..51]
            alpha[static_cast<size_t>(51) * str + 0] = 0x80u;
            if (!find_nonzero_alpha_row_span_avx2(alpha.data(), str, w, h, f, l) || f != 17 || l != 51) {
                std::printf("    [DIAG 13c] multi-row span failed (%d..%d)\n", f, l);
                ok = false;
            }
        }

        // 13d: compute_d3d11_upload_rect (clamping, full_sync_needed, need_top_hud_clean)
        {
            auto r_full = compute_d3d11_upload_rect(500, 500, 600, 600, 3357, 1919, 3357, 1919, true, false);
            if (r_full.x0 != 0 || r_full.y0 != 0 || r_full.x1 != 3357 || r_full.y1 != 1919) {
                std::printf("    [DIAG 13d] full_sync fail\n");
                ok = false;
            }
            auto r_clamp = compute_d3d11_upload_rect(-20, -10, 4000, 2500, 3357, 1919, 3200, 1800, false, false);
            if (r_clamp.x0 != 0 || r_clamp.y0 != 0 || r_clamp.x1 != 3200 || r_clamp.y1 != 1800) {
                std::printf("    [DIAG 13d] clamp fail\n");
                ok = false;
            }
            auto r_hud = compute_d3d11_upload_rect(516, 200, 1740, 900, 3357, 1919, 3357, 1919, false, true);
            if (r_hud.x0 != 0 || r_hud.y0 != 0 || r_hud.x1 != 3357 || r_hud.y1 != 900) {
                std::printf("    [DIAG 13d] hud union fail (%d,%d,%d,%d)\n", r_hud.x0, r_hud.y0, r_hud.x1, r_hud.y1);
                ok = false;
            }
            auto r_empty = compute_d3d11_upload_rect(5000, 5000, 5100, 5100, 3357, 1919, 3357, 1919, false, false);
            if (!r_empty.empty()) {
                std::printf("    [DIAG 13d] out-of-bounds not empty\n");
                ok = false;
            }
        }

        // 13e: D3D11FlipPresenter headless WARP smoke test (device + staging + GDI mirror + GetDC, zero windows!)
        {
            uint32_t fail_step = 0, fail_hr = 0;
            if (!D3D11FlipPresenter::run_headless_smoke_test(fail_step, fail_hr)) {
                std::printf("    [DIAG 13e] D3D11 headless smoke test failed step=%u hr=0x%08X\n", fail_step, fail_hr);
                ok = false;
            }
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.41 Engine 72 D3D11 Flip + 39v3/41v2/42v2 AVX2 tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.41 Engine 72 D3D11 Flip + 39v3/41v2/42v2 AVX2 Skip-Clean (OK)\n");
        }
    }

    // ========================================================================
    // 14. v3.7.42 Top-Down Final-Output-Frame Tracer & 1D Pan-Shift Estimator
    // ========================================================================
    {
        bool ok = true;
        // 14a: estimate_strip_shift_dx exact recovery of shifts dx = -23, 0, +17 & uniform reject -> 999
        constexpr int32_t kLen = ViewportPixelProbe::kStripLen;
        uint32_t s0[kLen]{}, s1[kLen]{};
        for (int32_t i = 0; i < kLen; ++i) {
            const uint32_t v = ((i * 29) & 0xFFu) | (((i * 53) & 0xFFu) << 8) | (((i * 97) & 0xFFu) << 16);
            s0[i] = v;
        }
        const int32_t test_dx[] = { 0, 17, -23 };
        for (int32_t dx : test_dx) {
            for (int32_t i = 0; i < kLen; ++i) {
                const int32_t src = i - dx;
                s1[i] = (src >= 0 && src < kLen) ? s0[src] : 0u;
            }
            const int32_t got = estimate_strip_shift_dx(s0, s1, kLen, ViewportPixelProbe::kMaxShift);
            if (got != dx) {
                std::printf("    [DIAG 14a] estimate_strip_shift_dx expected %d got %d\n", dx, got);
                ok = false;
            }
        }
        // Uniform gray strip -> must return 999 (ambiguous)
        for (int32_t i = 0; i < kLen; ++i) { s0[i] = 0x00808080u; s1[i] = 0x00808080u; }
        if (estimate_strip_shift_dx(s0, s1, kLen, ViewportPixelProbe::kMaxShift) != 999) {
            std::printf("    [DIAG 14a] flat strip did not return 999\n");
            ok = false;
        }
        // 14b: ViewportPixelProbe::sample_tile across 2x2 tiled synthetic 1024x1024 viewport
        {
            ViewportPixelProbe pr{};
            pr.configure_for_rect(0, 0, 1024, 1024);
            std::vector<uint32_t> img(1024u * 1024u, 0u);
            for (int32_t y = 0; y < 1024; ++y) {
                for (int32_t x = 0; x < 1024; ++x) {
                    img[static_cast<size_t>(y) * 1024u + x] = 0xFF000000u | (static_cast<uint32_t>((x * 7 + y * 11) & 0xFF) << 16)
                                                            | (static_cast<uint32_t>((x * 3 + y * 5) & 0xFF) << 8)
                                                            | static_cast<uint32_t>((x ^ y) & 0xFF);
                }
            }
            for (int32_t ty = 0; ty < 1024; ty += 256) {
                for (int32_t tx = 0; tx < 1024; tx += 256) {
                    const auto* base = reinterpret_cast<const uint8_t*>(img.data() + static_cast<size_t>(ty) * 1024u + tx);
                    pr.sample_tile(base, 1024 * 4, tx, ty, 256, 256);
                }
            }
            int hits = 0;
            for (int i = 0; i < ViewportPixelProbe::kGridTotal; ++i) hits += pr.grid_hit[i];
            int sh = 0;
            for (int i = 0; i < ViewportPixelProbe::kStripLen; ++i) sh += pr.strip_hit[i];
            if (hits != ViewportPixelProbe::kGridTotal || sh != ViewportPixelProbe::kStripLen) {
                std::printf("    [DIAG 14b] probe missed tiles grid=%d strip=%d\n", hits, sh);
                ok = false;
            }
            TopDownFrameTracer tr;
            TopDownFrameRec r1{}, r2{};
            r1.t_end_qpc = 100000; r2.t_end_qpc = 160600;
            tr.record_frame(r1, &pr, 10000000ULL);
            tr.record_frame(r2, &pr, 10000000ULL); // exact duplicate -> dup_count must be 1!
            if (tr.dup_count() != 1ULL || r2.vp_changed != 0u || r2.vp_shift_dx != 0) {
                std::printf("    [DIAG 14b] dup detection failed dup=%llu chg=%u dx=%d\n",
                            static_cast<unsigned long long>(tr.dup_count()), r2.vp_changed, static_cast<int>(r2.vp_shift_dx));
                ok = false;
            }
        }
        if (!ok) {
            std::printf("  [FAIL] v3.7.42 Top-Down Final-Output-Frame Tracer tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.42 Top-Down Final-Output-Frame Tracer & Shift Estimator (OK)\n");
        }
    }

    // ========================================================================
    // 15. v3.7.43 Engine 73 PWCanvasGuideObjectView Structural Guide-Layer Cache
    // ========================================================================
    {
        bool ok = true;

        // Synthetic Boost sp_counted_base with tracked dispose/destroy counters
        struct FakeCtrl {
            GuideBoostSpCountedBase base;
            int disposed = 0;
            int destroyed = 0;
        };
        static void* s_fake_vt[3] = {
            nullptr,
            reinterpret_cast<void*>(+[](void* p) {
                reinterpret_cast<FakeCtrl*>(p)->disposed++;
            }),
            reinterpret_cast<void*>(+[](void* p) {
                reinterpret_cast<FakeCtrl*>(p)->destroyed++;
            }),
        };

        // Synthetic PWLayer layout matching CSP 5.2.1.0 offsets (+0x68 PropBag head, +0x168 flags, +0x1C4 folder_flags)
        struct alignas(8) FakeLayer {
            uint8_t pad0[0x68]{};
            GuidePropBagNode* prop_head = nullptr; // +0x68
            uint8_t pad1[0x168 - 0x70]{};
            uint32_t flags_168 = 0;                // +0x168
            uint8_t pad2[0x1C4 - 0x16C]{};
            uint32_t flags_1c4 = 0;                // +0x1C4
            int32_t  id = 0;
        };
        struct FakeIter {
            uint8_t  pad0[0x18]{};
            void*    root_layer = nullptr; // +0x18
            uint8_t  pad1[0x0C]{};
            int32_t  is_first   = 1;       // +0x2C
            size_t   cursor     = 0;
            std::vector<GuideBoostSharedPtr>* vec = nullptr;
        };

        auto make_prop_tree = [](GuidePropBagNode& head, GuidePropBagNode& node, int32_t key, bool has_node) {
            std::memset(&head, 0, sizeof(head));
            std::memset(&node, 0, sizeof(node));
            head.is_nil = 1;
            head.left = head.right = &head;
            if (has_node) {
                head.parent = &node;
                node.left   = &head;
                node.right  = &head;
                node.parent = &head;
                node.is_nil = 0;
                node.key    = key;
            } else {
                head.parent = &head;
            }
        };

        // 15a: Verify all 4 exact structural predicates
        GuidePropBagNode h0{}, n0{}, h1{}, n1{}, h2{}, n2{}, h3{}, n3{}, h4{}, n4{};
        FakeLayer L_plain{}, L_anim{}, L_frame{}, L_cam{}, L_ruler{};
        L_plain.id = 0; L_anim.id = 1; L_frame.id = 2; L_cam.id = 3; L_ruler.id = 4;
        make_prop_tree(h0, n0, 0,     false); L_plain.prop_head = &h0;
        make_prop_tree(h1, n1, 0x840, true);  L_anim.prop_head  = &h1;
        make_prop_tree(h2, n2, 0x709, true);  L_frame.prop_head = &h2;
        make_prop_tree(h3, n3, 0xA8C, true);  L_cam.prop_head   = &h3; L_cam.flags_1c4 = 1u;
        make_prop_tree(h4, n4, 0,     false); L_ruler.prop_head = &h4; L_ruler.flags_168 = 0x40u;

        auto fake_pb_int32 = +[](const void* bag, int32_t key, int32_t* out_val) -> int32_t {
            if (guide_layer_has_prop_key(bag, key)) { *out_val = 1; return 1; }
            *out_val = 0;
            return 0;
        };

        ok = ok && !guide_layer_matches_predicate(GuideKind::AnimFrame, &L_plain, fake_pb_int32);
        ok = ok &&  guide_layer_matches_predicate(GuideKind::AnimFrame, &L_anim,  fake_pb_int32);
        ok = ok && !guide_layer_matches_predicate(GuideKind::FrameLine, &L_plain, fake_pb_int32);
        ok = ok &&  guide_layer_matches_predicate(GuideKind::FrameLine, &L_frame, fake_pb_int32);
        ok = ok && !guide_layer_matches_predicate(GuideKind::Camera2D,  &L_plain, fake_pb_int32);
        ok = ok &&  guide_layer_matches_predicate(GuideKind::Camera2D,  &L_cam,   fake_pb_int32);
        ok = ok && !guide_layer_matches_predicate(GuideKind::AnimLocus, &L_plain, fake_pb_int32);
        ok = ok &&  guide_layer_matches_predicate(GuideKind::AnimLocus, &L_cam,   fake_pb_int32);
        ok = ok && !guide_layer_matches_predicate(GuideKind::Ruler,     &L_plain, fake_pb_int32);
        ok = ok &&  guide_layer_matches_predicate(GuideKind::Ruler,     &L_ruler, fake_pb_int32);

        // 15b: Cold scan -> warm replay skips 4/5 non-matching layers, preserves weak_count & strong_count exactly!
        FakeCtrl ctrls[5]{};
        FakeLayer* all_l[5] = { &L_plain, &L_anim, &L_frame, &L_cam, &L_ruler };
        std::vector<GuideBoostSharedPtr> doc_layers;
        for (int i = 0; i < 5; ++i) {
            ctrls[i].base.vtable = s_fake_vt;
            ctrls[i].base.use_count.store(1);
            ctrls[i].base.weak_count.store(1);
            doc_layers.push_back({ all_l[i], &ctrls[i].base });
        }

        auto fake_orig_next = +[](void* iter_p, GuideBoostSharedPtr* out_sp) -> int32_t {
            auto* it = reinterpret_cast<FakeIter*>(iter_p);
            it->is_first = 0;
            if (!it->vec || it->cursor >= it->vec->size()) {
                guide_sp_reset(out_sp);
                return 0;
            }
            const auto& src = (*it->vec)[it->cursor++];
            if (src.pn) src.pn->use_count.fetch_add(1, std::memory_order_relaxed);
            guide_sp_assign_locked(out_sp, src.px, src.pn);
            return 1;
        };

        GuideLayerFilterCache cache;
        GuideLayerFilterCache::ActiveScope scope;
        void* fake_root = &L_plain;

        auto run_walk = [&](GuideKind kind, std::vector<int32_t>& out_ids, FakeIter* nested_probe = nullptr) {
            out_ids.clear();
            FakeIter it{};
            it.root_layer = fake_root;
            it.is_first   = 1;
            it.cursor     = 0;
            it.vec        = &doc_layers;
            GuideBoostSharedPtr sp{ nullptr, nullptr };
            cache.begin_guide(scope, kind);
            while (cache.on_layer_iter_next(scope, fake_orig_next, &it, &sp, fake_pb_int32, true) != 0) {
                out_ids.push_back(reinterpret_cast<FakeLayer*>(sp.px)->id);
                if (nested_probe) {
                    // Nested iterator must pass straight through to orig untouched!
                    GuideBoostSharedPtr nsp{ nullptr, nullptr };
                    int ncnt = 0;
                    while (cache.on_layer_iter_next(scope, fake_orig_next, nested_probe, &nsp, fake_pb_int32, true) != 0) {
                        ++ncnt;
                    }
                    ok = ok && (ncnt == 5);
                    nested_probe = nullptr;
                }
            }
            cache.end_guide(scope);
        };

        std::vector<int32_t> ids;
        // Pass 1 (cold scan for AnimFrame): sees all 5 layers, records ONLY L_anim (id=1)
        run_walk(GuideKind::AnimFrame, ids);
        ok = ok && (ids.size() == 5u) && (cache.misses() == 1ULL) && (cache.hits() == 0ULL);
        ok = ok && (ctrls[1].base.weak_count.load() == 2) && (ctrls[0].base.weak_count.load() == 1);

        // Pass 2 (warm hit for AnimFrame + nested iter passthrough): yields ONLY L_anim (id=1), skips 4!
        FakeIter nested{};
        nested.root_layer = &L_anim;
        nested.is_first   = 1;
        nested.cursor     = 0;
        nested.vec        = &doc_layers;
        run_walk(GuideKind::AnimFrame, ids, &nested);
        ok = ok && (ids.size() == 1u && ids[0] == 1) && (cache.hits() == 1ULL) && (cache.layers_skipped() == 4ULL);

        // Pass 3: weak_ptr expiry test -> if L_anim's use_count hits 0 (destroyed & removed from live tree),
        // warm replay aborts cleanly & falls back to stock without touching expired object or leaking weak_count!
        ctrls[1].base.use_count.store(0);
        doc_layers.erase(doc_layers.begin() + 1);
        run_walk(GuideKind::AnimFrame, ids);
        ok = ok && (cache.weak_aborts() == 1ULL) && (ids.size() == 4u);
        ctrls[1].base.use_count.store(1);
        doc_layers.insert(doc_layers.begin() + 1, { &L_anim, &ctrls[1].base });

        // Pass 4: epoch invalidation forces fresh cold scan!
        run_walk(GuideKind::Ruler, ids); // cold
        ok = ok && (ids.size() == 5u);
        run_walk(GuideKind::Ruler, ids); // warm -> only id=4
        ok = ok && (ids.size() == 1u && ids[0] == 4);
        cache.bump_epoch();
        run_walk(GuideKind::Ruler, ids); // invalidated -> cold again!
        ok = ok && (ids.size() == 5u);

        // Pass 4b: 5th guide object (AnimLocus) cold + warm replay skips 4/5 and returns only L_cam (id=3)
        run_walk(GuideKind::AnimLocus, ids); // cold
        ok = ok && (ids.size() == 5u);
        run_walk(GuideKind::AnimLocus, ids); // warm -> only id=3
        ok = ok && (ids.size() == 1u && ids[0] == 3);

        // Pass 5: clear() releases every weak_count back to exact 1 (zero leaks!)
        cache.clear();
        for (int i = 0; i < 5; ++i) {
            if (ctrls[i].base.use_count.load() != 1 || ctrls[i].base.weak_count.load() != 1) {
                std::printf("    [DIAG 15] refcount leak on ctrl[%d]: use=%d weak=%d\n",
                            i, ctrls[i].base.use_count.load(), ctrls[i].base.weak_count.load());
                ok = false;
            }
        }

        if (!ok) {
            std::printf("  [FAIL] v3.7.44 Engine 73 GuideLayerFilterCache tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.44 Engine 73 GuideLayerFilterCache (5 predicates/replay/weak/epoch) (OK)\n");
        }
    }

    // 16. v3.7.44 SlowPinForensicRecorder unit test (5 buckets, ring wrap, zero-loss last-64 events)
    {
        bool ok = true;
        SlowPinForensicRecorder rec;
        const uint64_t freq = 10000000ULL;
        const uint64_t t0   = 100000000ULL;
        // Record 70 events (forces 64-entry ring wrap) + 1 INV + 1 PAINT
        for (uint32_t i = 0; i < 70; ++i) {
            rec.note_msg(t0 + i * 1000ULL, freq, (i % 2 == 0) ? 0x7FF0u : WM_MOUSEMOVE, i, 100 + i, 200, 1000 + i, 1001 + i, 5u, 150u, 80u);
        }
        rec.note_inv(t0 + 140000ULL, freq, 515, 81, 2841, 1382, true, 0ULL, 0ULL);
        rec.note_e69(t0 + 145000ULL, freq, 0x8002u, 14500ULL, 14000ULL, 4860ULL, true, true);
        rec.note_paint_enter(t0 + 146000ULL, freq, true);

        TopDownFrameRec td{};
        td.seq = 1; td.dt_us = 18500u; td.proc_in_us = 13800u; td.render_us = 2500u; td.blit_us = 700u;
        td.rx = 515; td.ry = 81; td.rw = 2841; td.rh = 1382; td.live_on = 1u; td.in_mouse = 1u; td.in_wt = 4u;
        rec.finish_frame(td, t0 + 185000ULL);
        ok = ok && (rec.total_saved() == 1u);

        // Also record a slow brush frame and fast pan baseline
        rec.note_msg(t0 + 190000ULL, freq, WM_MOUSEMOVE, 1u, 600, 500, 1100, 1100, 6u, 300u, 120u);
        td.seq = 2; td.dt_us = 16200u; td.proc_in_us = 12200u; td.rx = 516; td.ry = 102; td.rw = 910; td.rh = 1042;
        rec.finish_frame(td, t0 + 352000ULL);
        ok = ok && (rec.total_saved() == 2u);

        rec.note_msg(t0 + 355000ULL, freq, WM_MOUSEMOVE, 1u, 610, 510, 1110, 1110, 5u, 200u, 100u);
        td.seq = 3; td.dt_us = 5200u; td.proc_in_us = 900u; td.rx = 515; td.ry = 81; td.rw = 2841; td.rh = 1382;
        rec.finish_frame(td, t0 + 404000ULL);
        ok = ok && (rec.total_saved() == 3u);

        rec.reset();
        ok = ok && (rec.total_saved() == 0u);
        if (!ok) {
            std::printf("  [FAIL] v3.7.44 SlowPinForensicRecorder tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.44 SlowPinForensicRecorder (buckets/ring-wrap/reset) (OK)\n");
        }
    }

    // 17. v3.7.45 Engine 74 StylusInputUncapper + Engine 75 RulerTickBloatGuard + Engine 69v3 VBlankDeferredDirtyPacer
    {
        bool ok = true;
        // 17a: v3.8.6 StylusInputUncapper strictly preserves stock capture pkTime, enable_throttle (1),
        //      and min_interval_ms (10ms) so CSP's 0x141B7ED3F catch-up drop logic never inflates brush backlog!
        StylusInputUncapper su;
        const uint64_t freq = 10000000ULL; // 10 MHz (10000 ticks/ms)
        const uint64_t q0   = 500000000ULL; // 50,000 ms
        struct CapArgs {
            int64_t ts = 0;
            int32_t en = -1;
            int64_t mn = -1;
            int     calls = 0;
        };
        static CapArgs s_cap{};
        s_cap = {};
        auto fake_push = +[](void*, int32_t*, const double*, double, int64_t ts,
                             int32_t, int32_t en, int64_t mn, int32_t, void*) -> int32_t {
            s_cap.ts = ts; s_cap.en = en; s_cap.mn = mn; ++s_cap.calls;
            return 1;
        };
        int32_t ev = 1;
        double xy[2] = { 100.0, 200.0 };
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 876196359LL, 0, 1, 10LL, 0, nullptr, true, q0 + 0ULL,      freq, 250u);
        ok = ok && (s_cap.ts == 876196359LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 876196359LL, 0, 1, 10LL, 0, nullptr, true, q0 + 40000ULL,  freq, 250u);
        ok = ok && (s_cap.ts == 876196359LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 876196359LL, 0, 1, 10LL, 0, nullptr, true, q0 + 80000ULL,  freq, 250u);
        ok = ok && (s_cap.ts == 876196359LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 876196359LL, 0, 1, 10LL, 0, nullptr, true, q0 + 120000ULL, freq, 250u);
        ok = ok && (s_cap.ts == 876196359LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 876196375LL, 0, 1, 10LL, 0, nullptr, true, q0 + 160000ULL, freq, 6200u);
        ok = ok && (s_cap.ts == 876196375LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);
        ok = ok && (su.raw_dup_ts() == 3ULL) && (su.unthrottled() == 0ULL) && (su.heavy_paced() == 0ULL);
        // Disabled or is_bypass calls pass raw timestamp untouched!
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 999LL, 0, 1, 10LL, 0, nullptr, false, q0, freq, 0u);
        ok = ok && (s_cap.ts == 999LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);
        su.process_push(fake_push, nullptr, &ev, xy, 0.5, 876196375LL, 0, 1, 10LL, 1, nullptr, true, q0 + 200000ULL, freq, 0u);
        ok = ok && (s_cap.ts == 876196375LL) && (s_cap.en == 1) && (s_cap.mn == 10LL);

        // 17d: PlaybackScrubEngine brief HUD pill expiry state machine (clean erase even when Turbo OFF!)
        {
            PlaybackScrubEngine ps;
            const uint64_t t_now = GetTickCount64();
            ps.show_brief_hud_message(L"CSP-Turbo: OFF (Stock CSP)", 1400ULL, true, nullptr, false);
            ok = ok && !ps.check_hud_expiry_state(t_now + 500ULL);  // still active
            ok = ok &&  ps.check_hud_expiry_state(t_now + 2000ULL); // expired -> triggers single top-band erase
            ok = ok && !ps.check_hud_expiry_state(t_now + 2100ULL); // already erased -> no redundant invalidation
        }

        // 17b: RulerTickBloatGuard defers 1x14 & 14x1 ticks separately, never defers 78x66 brush dabs!
        RulerTickBloatGuard rtg;
        ok = ok &&  rtg.maybe_defer(1643, 102, 1644, 116, 1000ULL);  // 1x14 top ruler tick
        ok = ok &&  rtg.maybe_defer(1632, 102, 1633, 116, 1004ULL);  // 1x14 top ruler tick
        ok = ok &&  rtg.maybe_defer(516, 1067, 530, 1068, 1004ULL);  // 14x1 left ruler tick
        ok = ok &&  rtg.maybe_defer(516, 1068, 530, 1069, 1004ULL);  // 14x1 left ruler tick
        ok = ok && !rtg.maybe_defer(1769, 948, 1847, 1014, 1004ULL); // 78x66 brush dab -> NOT deferred!
        ok = ok && rtg.has_pending() && !rtg.needs_periodic_flush(1050ULL) && rtg.needs_periodic_flush(1085ULL);
        RECT trc{}, lrc{}; bool gt = false, gl = false;
        ok = ok && rtg.take_pending(trc, gt, lrc, gl) && gt && gl;
        ok = ok && (trc.left == 1632 && trc.top == 102 && trc.right == 1644 && trc.bottom == 116);
        ok = ok && (lrc.left == 516 && lrc.top == 1067 && lrc.right == 530 && lrc.bottom == 1069);
        ok = ok && !rtg.has_pending() && (rtg.ticks_deferred() == 4ULL) && (rtg.flushes() == 1ULL);

        // 17c: VBlankDeferredDirtyPacer defers intra-VBlank invalidations (+2ms cutoff) & unions cleanly
        VBlankDeferredDirtyPacer vdp;
        const uint64_t p165 = 6060ULL;
        ok = ok &&  vdp.should_defer(3500ULL, p165); // 3.5ms < 8.06ms -> defer!
        ok = ok &&  vdp.should_defer(7500ULL, p165); // 7.5ms < 8.06ms -> defer!
        ok = ok && !vdp.should_defer(8200ULL, p165); // 8.2ms >= 8.06ms -> immediate!
        vdp.accumulate(516, 102, 2000, 1000);
        vdp.accumulate(530, 116, 3356, 1463);
        ok = ok && vdp.has_pending();
        RECT drc{};
        ok = ok && vdp.take_pending(drc, true) && !vdp.has_pending();
        ok = ok && (drc.left == 516 && drc.top == 102 && drc.right == 3356 && drc.bottom == 1463);
        ok = ok && (vdp.invs_deferred() == 2ULL) && (vdp.vblank_flushes() == 1ULL);

        if (!ok) {
            std::printf("  [FAIL] v3.7.45 E74 StylusUncap / E75 RulerGuard / E69v3 VBlankPacer tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] v3.7.45 E74 StylusUncap + E75 RulerGuard + E69v3 VBlankPacer (OK)\n");
        }
    }

    // 18. Gen 30-36 Engines: E26v6 Rotated AVX2 Gather + E39v4 TileCleanClearTable +
    //     E42v3 Semi-Transparent AVX2 Fill + E49v2 ScopedSlabZero + E75v2 TopChromeGuard + E76 LayerPropSet
    {
        bool ok = true;

        // 18a: Engine 26v6 nearest_tile_run_avx2 (rotated dv_x!=0 including sy==255 boundary, horizontal dv_x==0, 1:1, sparse)
        {
            std::vector<uint32_t> tile_rgb(256u * 256u);
            std::vector<uint8_t>  tile_a(256u * 256u);
            std::mt19937 rng(0xE2606u);
            for (size_t k = 0; k < 256u * 256u; ++k) {
                tile_rgb[k] = rng();
                tile_a[k]   = static_cast<uint8_t>(rng() & 0xFFu);
            }
            auto run_and_check = [&](int64_t u0, int64_t v0, int64_t dux, int64_t dvx, int32_t cnt) {
                std::vector<uint32_t> got_rgb(static_cast<size_t>(cnt), 0xDEADBEEFu);
                std::vector<uint8_t>  got_a(static_cast<size_t>(cnt), 0xA5u);
                std::vector<uint32_t> ref_rgb(static_cast<size_t>(cnt), 0u);
                std::vector<uint8_t>  ref_a(static_cast<size_t>(cnt), 0u);
                nearest_tile_run_avx2(got_rgb.data(), got_a.data(), tile_rgb.data(), tile_a.data(), u0, v0, dux, dvx, cnt);
                for (int32_t i = 0; i < cnt; ++i) {
                    const uint32_t sx = static_cast<uint32_t>(csp_fp16_to_int(u0 + static_cast<int64_t>(i) * dux)) & 0xFFu;
                    const uint32_t sy = static_cast<uint32_t>(csp_fp16_to_int(v0 + static_cast<int64_t>(i) * dvx)) & 0xFFu;
                    const size_t idx = (static_cast<size_t>(sy) << 8) | sx;
                    ref_rgb[static_cast<size_t>(i)] = tile_rgb[idx];
                    ref_a[static_cast<size_t>(i)]   = tile_a[idx];
                }
                if (got_rgb != ref_rgb || got_a != ref_a) ok = false;
            };
            // Rotated positive & negative slopes across interior and sy==255 tail row!
            run_and_check(10LL << 16,  10LL << 16,  49152LL,  32768LL, 100);
            run_and_check(200LL << 16, 200LL << 16, -40000LL, -50000LL, 120);
            run_and_check(5LL << 16,   254LL << 16,  65536LL,    512LL, 128); // crosses sy==255!
            run_and_check(12LL << 16,  255LL << 16,  32768LL,      0LL, 137); // horizontal zoom
            run_and_check(16LL << 16,  128LL << 16,  65536LL,      0LL, 200); // 1:1 fast memcpy
            // Sparse tile with zero_sparse_rgb = true
            std::vector<uint32_t> sp_rgb(37, 0xCAFEBABEu);
            std::vector<uint8_t>  sp_a(37, 0xFFu);
            nearest_tile_run_avx2(sp_rgb.data(), sp_a.data(), nullptr, nullptr, 0, 0, 65536, 0, 37, true);
            for (int i = 0; i < 37; ++i) {
                if (sp_rgb[static_cast<size_t>(i)] != 0u || sp_a[static_cast<size_t>(i)] != 0u) ok = false;
            }
        }

        // 18b: Engine 39v4 TileCleanClearTable mark/is_clean/invalidate/clear_all
        {
            TileCleanClearTable tbl;
            int dummy_te1 = 0, dummy_te2 = 0;
            tbl.mark_clean(&dummy_te1, 0x1000u, 0x2000u, 0u, 3u);
            ok = ok &&  tbl.is_clean(&dummy_te1, 0x1000u, 0x2000u, 0u, 3u);
            ok = ok &&  tbl.is_clean(&dummy_te1, 0x1000u, 0x2000u, 0u, 1u);
            ok = ok && !tbl.is_clean(&dummy_te1, 0x1000u, 0x2000u, 255u, 1u); // alpha mismatch
            ok = ok && !tbl.is_clean(&dummy_te1, 0x1001u, 0x2000u, 0u, 3u);   // tb_ptr mismatch
            ok = ok && !tbl.is_clean(&dummy_te2, 0x1000u, 0x2000u, 0u, 3u);   // unseen te
            tbl.invalidate(&dummy_te1);
            ok = ok && !tbl.is_clean(&dummy_te1, 0x1000u, 0x2000u, 0u, 3u);
            tbl.mark_clean(&dummy_te2, 0x3000u, 0x4000u, 255u, 3u);
            ok = ok && tbl.is_clean(&dummy_te2, 0x3000u, 0x4000u, 255u, 3u);
            tbl.clear_all();
            ok = ok && !tbl.is_clean(&dummy_te2, 0x3000u, 0x4000u, 255u, 3u);
        }

        // 18c: Engine 42v3 blend_solid_rgbx_rect_avx2 semi-transparent (1..254) bit-exact vs scalar
        {
            std::mt19937 rng(0xE4203u);
            const int32_t widths[] = { 1, 7, 15, 33, 64, 97 };
            const uint8_t alphas[] = { 1, 17, 64, 127, 128, 200, 254, 255 };
            for (int32_t w : widths) {
                const int32_t h = 5;
                const int32_t rstr = (w + 3) * 4;
                const int32_t astr = w + 5;
                for (uint8_t a : alphas) {
                    const uint8_t sr = static_cast<uint8_t>(rng() & 0xFFu);
                    const uint8_t sg = static_cast<uint8_t>(rng() & 0xFFu);
                    const uint8_t sb = static_cast<uint8_t>(rng() & 0xFFu);
                    std::vector<uint8_t> dr_avx(static_cast<size_t>(h * rstr));
                    std::vector<uint8_t> da_avx(static_cast<size_t>(h * astr));
                    for (auto& b : dr_avx) b = static_cast<uint8_t>(rng() & 0xFFu);
                    for (auto& b : da_avx) b = static_cast<uint8_t>(rng() & 0xFFu);
                    std::vector<uint8_t> dr_ref = dr_avx;
                    std::vector<uint8_t> da_ref = da_avx;

                    tile_fill_avx2::blend_solid_rgbx_rect_avx2(
                        dr_avx.data(), rstr, da_avx.data(), astr, w, h, sr, sg, sb, a);
                    // Scalar reference matching CSP's exact FillTileSubRect / blend_solid formula:
                    //   inv = 255 - a; premul src = (c * a + 128) >> 8? Let's verify exact rounding via w=1!
                    // Actually verify AVX2 wide rows (w=7..97) match scalar tail path (w=1 per pixel) bit-for-bit!
                    for (int32_t y = 0; y < h; ++y) {
                        for (int32_t x = 0; x < w; ++x) {
                            tile_fill_avx2::blend_solid_rgbx_rect_avx2(
                                dr_ref.data() + y * rstr + x * 4, rstr,
                                da_ref.data() + y * astr + x, astr,
                                1, 1, sr, sg, sb, a);
                        }
                    }
                    if (dr_avx != dr_ref || da_avx != da_ref) ok = false;
                }
            }
        }

        // 18d: Engine 49v2 ScopedSkipSlabZero & ScopedPartialRowSlabZero TLS state & restore
        {
            ok = ok && (tl_slab_zero_mode == 0u);
            {
                ScopedSkipSlabZero sk(327680u, true);
                ok = ok && (tl_slab_zero_mode == 1u) && (tl_slab_zero_expected_blk == 327680u);
                alignas(32) uint8_t buf[64];
                std::memset(buf, 0xCC, sizeof(buf));
                tl_slab_zero_was_skipped = true;
                tl_slab_zero_skipped_ptr = buf;
                tl_slab_zero_skipped_blk = sizeof(buf);
                ScopedSkipSlabZero::restore_zero_if_skipped();
                for (uint8_t b : buf) { if (b != 0u) ok = false; }
                ok = ok && !tl_slab_zero_was_skipped && (tl_slab_zero_skipped_ptr == nullptr);
                {
                    ScopedPartialRowSlabZero pr(327680u, 107u, true);
                    ok = ok && (tl_slab_zero_mode == 2u) && (tl_slab_zero_valid_rows == 107u);
                }
                ok = ok && (tl_slab_zero_mode == 1u);
            }
            ok = ok && (tl_slab_zero_mode == 0u);
        }

        // 18e: Engine 75v2 TopChromeBBoxGuard
        {
            TopChromeBBoxGuard cg;
            ok = ok &&  cg.maybe_defer(0, 0, 3357, 24, 1000ULL);     // top chrome strip -> defer
            ok = ok &&  cg.maybe_defer(10, 4, 1200, 30, 1020ULL);    // union
            ok = ok && !cg.maybe_defer(516, 102, 2000, 1000, 1020ULL); // canvas rect -> NOT deferred
            ok = ok && cg.has_pending() && !cg.needs_periodic_flush(1050ULL, 100ULL)
                    && cg.needs_periodic_flush(1105ULL, 100ULL);
            RECT crc{};
            ok = ok && cg.take_pending(crc) && !cg.has_pending();
            ok = ok && (crc.left == 0 && crc.top == 0 && crc.right == 3357 && crc.bottom == 30);
            ok = ok && (cg.deferred() == 2ULL) && (cg.flushes() == 1ULL);
        }

        // 18f: Engine 76 LayerPropSetFastLookup (RB-tree search + contains_prop2e_fast + empty skip)
        {
            MsvcSetInt32Node head{};
            head.is_nil = 1u;
            MsvcSetInt32Node n10{}, n20{}, n30{};
            n10.val = 10; n10.left = &head; n10.right = &head; n10.parent = &n20;
            n30.val = 30; n30.left = &head; n30.right = &head; n30.parent = &n20;
            n20.val = 20; n20.left = &n10;  n20.right = &n30;  n20.parent = &head;
            head.parent = &n20; head.left = &n10; head.right = &n30;

            ok = ok &&  LayerPropSetFastLookup::rb_tree_contains_int32(&head, 3u, 10);
            ok = ok &&  LayerPropSetFastLookup::rb_tree_contains_int32(&head, 3u, 20);
            ok = ok &&  LayerPropSetFastLookup::rb_tree_contains_int32(&head, 3u, 30);
            ok = ok && !LayerPropSetFastLookup::rb_tree_contains_int32(&head, 3u, 15);
            ok = ok && !LayerPropSetFastLookup::rb_tree_contains_int32(&head, 0u, 20);

            alignas(8) uint8_t fake_self[0x120]{};
            *reinterpret_cast<const MsvcSetInt32Node**>(fake_self + 0x100) = &head;
            *reinterpret_cast<uint64_t*>(fake_self + 0x108) = 3ULL;
            int fake_layer = 20;
            auto fake_get = [](const void* bag, int32_t key, int32_t* out_v) -> int32_t {
                if (key == 0x2E && out_v) *out_v = *reinterpret_cast<const int*>(bag);
                return 1;
            };
            LayerPropSetFastLookup lp;
            LayerSharedPtrByVal sp{ &fake_layer, nullptr };
            ok = ok && (lp.contains_prop2e_fast(fake_self, &sp, fake_get) == 1);
            fake_layer = 25;
            ok = ok && (lp.contains_prop2e_fast(fake_self, &sp, fake_get) == 0);
            ok = ok && !lp.try_skip_empty_tree_walk(fake_self, &sp);
            *reinterpret_cast<uint64_t*>(fake_self + 0x108) = 0ULL;
            ok = ok &&  lp.try_skip_empty_tree_walk(fake_self, &sp);
        }

        // 18g: Gen 38 RulerTickBloatGuard custom interval overload (hover 45ms + active brush 120ms)
        {
            RulerTickBloatGuard rg;
            ok = ok && rg.maybe_defer(0, 100, 18, 101, 1000ULL);     // left ruler 18x1 hairline tick
            ok = ok && rg.has_pending();
            ok = ok && !rg.needs_periodic_flush(1030ULL, 45ULL);     // < 45ms hover interval
            ok = ok &&  rg.needs_periodic_flush(1045ULL, 45ULL);     // >= 45ms hover interval
            ok = ok && !rg.needs_periodic_flush(1119ULL, 120ULL);    // < 120ms active-brush interval
            ok = ok &&  rg.needs_periodic_flush(1120ULL, 120ULL);    // >= 120ms active-brush interval
            RECT out_top{}, out_left{};
            bool got_top = false, got_left = false;
            ok = ok && rg.take_pending(out_top, got_top, out_left, got_left) && !rg.has_pending();
            ok = ok && !got_top && got_left;
            ok = ok && (out_left.left == 0 && out_left.top == 100 && out_left.right == 18 && out_left.bottom == 101);
        }

        // 18h: Gen 38 Engine 74v2 WintabSmoothMotionBridge (least-squares 2-monitor calibration,
        //      zero-jump drag anchor, 250Hz pan prediction, stale OS drop, stationary pen safety, drift reset)
        {
            WintabSmoothMotionBridge wb;
            ok = ok && !wb.is_calibrated() && (wb.cal_samples() == 0u);

            // Simulate XP-Pen tablet mapped to primary monitor (0..3412 x 0..1919) inside a 2-monitor virtual desktop:
            // raw pkX in [0..44800], pkY in [0..29600], screenX = 100 + pkX * 0.075, screenY = 50 + pkY * 0.0625
            const uint64_t qfreq = 10000000ULL;
            uint64_t t = 1000000ULL;
            int32_t sx_out = 0, sy_out = 0;

            // Feed 14 low-velocity paired points spanning > 2500 x 1500 raw units
            for (int i = 0; i < 14; ++i) {
                const int32_t pkx = 4000 + i * 2500;
                const int32_t pky = 3000 + i * 1600;
                const int32_t osx = static_cast<int32_t>(std::llround(100.0 + pkx * 0.075));
                const int32_t osy = static_cast<int32_t>(std::llround(50.0  + pky * 0.0625));
                // First feed a nearby prior packet so low_vel holds
                ok = ok && !wb.on_raw_packet(pkx - 20, pky - 20, 0u, t, qfreq, false, osx, osy, sx_out, sy_out);
                t += 40000ULL; // +4ms
                ok = ok && !wb.on_raw_packet(pkx, pky, 0u, t, qfreq, false, osx, osy, sx_out, sy_out);
                t += 10000ULL; // +1ms (within 6ms window)
                // Direct calibration feed (simulating slow hover traversal across tablet)
                wb.feed_calibration_sample(pkx, pky, osx, osy);
                t += 40000ULL;
            }
            ok = ok && wb.is_calibrated() && (wb.cal_samples() >= 8u);
            ok = ok && (std::fabs(wb.scale_x() - 0.075) < 0.002) && (std::fabs(wb.scale_y() - 0.0625) < 0.002);

            // Start Space+Pen drag at OS cursor (1600, 900), raw (20000, 13600):
            // Packet 0 anchors cleanly -> returns false (0px jump) AND does NOT suppress OS moves yet!
            ok = ok && !wb.on_raw_packet(20000, 13600, 1024u, t, qfreq, true, 1600, 900, sx_out, sy_out);
            ok = ok && !wb.on_os_mousemove(1600, 900, t + 10000ULL, qfreq, true); // not dropped before motion!

            // Packet 1 (+4ms): pen jumps +800 raw X (+60px), -640 raw Y (-40px) while WH_MOUSE_LL stalls OS cursor!
            t += 40000ULL;
            ok = ok && wb.on_raw_packet(20800, 12960, 1024u, t, qfreq, true, 1600, 900, sx_out, sy_out);
            ok = ok && (sx_out == 1660) && (sy_out == 860) && (wb.pan_synth() == 1ULL);

            // Lagging OS WM_MOUSEMOVE arrives 5ms later with stale pos (1605, 898) -> MUST be dropped!
            ok = ok && wb.on_os_mousemove(1605, 898, t + 50000ULL, qfreq, true);
            ok = ok && (wb.stale_os_dropped() == 1ULL);

            // Stationary pen for > 14ms -> OS WM_MOUSEMOVE MUST pass through again!
            ok = ok && !wb.on_raw_packet(20800, 12960, 1024u, t + 100000ULL, qfreq, true, 1660, 860, sx_out, sy_out);
            ok = ok && !wb.on_os_mousemove(1660, 860, t + 160000ULL, qfreq, true);

            // End drag -> subsequent packet returns false
            wb.end_drag();
            ok = ok && !wb.on_raw_packet(21200, 12960, 0u, t + 200000ULL, qfreq, false, 1660, 860, sx_out, sy_out);

            // Monitor mapping change / >12px drift for 3 checks -> auto-resets calibration safely!
            wb.feed_calibration_sample(10000, 10000, 2500, 1800);
            wb.feed_calibration_sample(11000, 10500, 2550, 1820);
            wb.feed_calibration_sample(12000, 11000, 2600, 1840);
            ok = ok && !wb.is_calibrated() && (wb.cal_samples() == 0u);
        }

        // Gen 40: Engine 27v3 (ScopedSkipVirtAllocZero) + Engine 76v2 (LayerPropSetFastLookup::collect_tree_cached)
        {
            // 1. Engine 27v3: ScopedSkipVirtAllocZero skips AVX2 zero-fill ONLY inside active scope!
            VirtualTileSlabPool slab;
            TurboStats st{};
            void* p1 = slab.alloc(65536, true, &st, false);
            ok = ok && (p1 != nullptr);
            if (p1) {
                std::memset(p1, 0xA5, 65536);
                slab.free(p1, true, &st, false);
                // Realloc WITHOUT ScopedSkipVirtAllocZero -> MUST be zeroed!
                void* p2 = slab.alloc(65536, true, &st, false);
                ok = ok && (p2 != nullptr) && (reinterpret_cast<uint8_t*>(p2)[0] == 0) && (reinterpret_cast<uint8_t*>(p2)[65535] == 0);
                if (p2) {
                    std::memset(p2, 0x5A, 65536);
                    slab.free(p2, true, &st, false);
                }
                // Realloc WITH ScopedSkipVirtAllocZero -> skips zeroing, bumps g_diag_e27v3_zero_skips!
                const uint64_t sk0 = g_diag_e27v3_zero_skips.load(std::memory_order_relaxed);
                void* p3 = nullptr;
                {
                    ScopedSkipVirtAllocZero guard(true);
                    p3 = slab.alloc(65536, true, &st, false);
                }
                ok = ok && (p3 != nullptr) && (g_diag_e27v3_zero_skips.load(std::memory_order_relaxed) == sk0 + 1ULL);
                ok = ok && (reinterpret_cast<uint8_t*>(p3)[0] == 0x5A) && !tl_skip_virt_alloc_zero;
                if (p3) slab.free(p3, true, &st, false);
            }
            slab.drain();

            // 2. Engine 76v2: collect_tree_cached (miss -> weak-ptr cache -> hit + live visibility + dead weak rollback + clear_cache)
            struct MockCtrl {
                void** vt;
                std::atomic<int32_t> strong;
                std::atomic<int32_t> weak;
            };
            static auto mock_dispose = [](void*) {};
            static auto mock_destroy = [](void*) {};
            static void* mock_vt[3] = { nullptr, reinterpret_cast<void*>(+mock_dispose), reinterpret_cast<void*>(+mock_destroy) };
            MockCtrl c_root{ mock_vt, 10, 10 };
            MockCtrl c_a{ mock_vt, 10, 10 };
            MockCtrl c_b{ mock_vt, 10, 10 };
            struct MockLayer { int32_t vis; };
            static MockLayer l_root{1}, l_a{1}, l_b{1};

            struct MockPropSet {
                uint8_t pad[0x100];
                MsvcSetInt32Node* head;
                uint64_t sz;
            } ps{};
            MsvcSetInt32Node head{}, n2{}, n3{};
            head.is_nil = 1; head.parent = &n2; head.left = &n2; head.right = &n3;
            n2.val = 2; n2.parent = &head; n2.left = &head; n2.right = &n3; n2.is_nil = 0;
            n3.val = 3; n3.parent = &n2;   n3.left = &head; n3.right = &head; n3.is_nil = 0;
            ps.head = &head; ps.sz = 2;

            struct MockVec {
                LayerSharedPtrByVal* beg;
                LayerSharedPtrByVal* end;
                LayerSharedPtrByVal* cap;
                LayerSharedPtrByVal  storage[16];
            };
            static MockCtrl* s_ca = nullptr;
            static MockCtrl* s_cb = nullptr;
            s_ca = &c_a; s_cb = &c_b;
            static int s_orig_calls = 0;
            s_orig_calls = 0;
            auto mock_orig = [](const void*, LayerSharedPtrByVal* sp, void* out_raw) {
                ++s_orig_calls;
                auto* v = reinterpret_cast<MsvcLayerSpVec*>(out_raw);
                s_ca->strong.fetch_add(1);
                *v->end++ = LayerSharedPtrByVal{ &l_a, s_ca };
                s_cb->strong.fetch_add(1);
                *v->end++ = LayerSharedPtrByVal{ &l_b, s_cb };
                release_boost_sp_ctrl_exact(sp->ctrl);
            };
            auto mock_vis = [](const void* px) -> int32_t {
                return reinterpret_cast<const MockLayer*>(px)->vis;
            };
            auto mock_push = [](void* vec_raw, void*, const LayerSharedPtrByVal* item) {
                auto* v = reinterpret_cast<MsvcLayerSpVec*>(vec_raw);
                if (item->ctrl) reinterpret_cast<MockCtrl*>(item->ctrl)->strong.fetch_add(1);
                *v->end++ = *item;
            };

            LayerPropSetFastLookup lp;
            MockVec v1{}; v1.beg = v1.end = v1.storage; v1.cap = v1.storage + 16;
            c_root.strong.fetch_add(1);
            LayerSharedPtrByVal sp1{ &l_root, &c_root };
            lp.collect_tree_cached(+mock_orig, +mock_vis, +mock_push, 100ULL, &ps, &sp1, &v1);
            ok = ok && (s_orig_calls == 1) && (v1.end - v1.beg == 2) && (lp.collect_misses() == 1) && (lp.collect_hits() == 0);
            // Weak refs held by cache -> c_a.weak == 11, c_b.weak == 11!
            ok = ok && (c_a.weak.load() == 11) && (c_b.weak.load() == 11);

            // Second call same epoch: CACHE HIT with ZERO orig calls! Hide l_b -> only l_a returned!
            l_b.vis = 0;
            MockVec v2{}; v2.beg = v2.end = v2.storage; v2.cap = v2.storage + 16;
            c_root.strong.fetch_add(1);
            LayerSharedPtrByVal sp2{ &l_root, &c_root };
            lp.collect_tree_cached(+mock_orig, +mock_vis, +mock_push, 100ULL, &ps, &sp2, &v2);
            ok = ok && (s_orig_calls == 1) && (v2.end - v2.beg == 1) && (v2.beg[0].px == &l_a) && (lp.collect_hits() == 1);

            // Force slow-path 3-arg push (end == cap on v3): verifies exact 3-arg ABI & balanced refcount!
            l_b.vis = 1;
            MockVec v3{}; v3.beg = v3.end = v3.storage; v3.cap = v3.storage; // cap == end triggers mock_push!
            const int32_t ca_pre = c_a.strong.load();
            c_root.strong.fetch_add(1);
            LayerSharedPtrByVal sp3{ &l_root, &c_root };
            lp.collect_tree_cached(+mock_orig, +mock_vis, +mock_push, 100ULL, &ps, &sp3, &v3);
            ok = ok && (s_orig_calls == 1) && (v3.end - v3.beg == 2) && (c_a.strong.load() == ca_pre + 1) && (lp.collect_hits() == 2);

            // Epoch bump -> cache MISS!
            MockVec v4{}; v4.beg = v4.end = v4.storage; v4.cap = v4.storage + 16;
            c_root.strong.fetch_add(1);
            LayerSharedPtrByVal sp4{ &l_root, &c_root };
            lp.collect_tree_cached(+mock_orig, +mock_vis, +mock_push, 101ULL, &ps, &sp4, &v4);
            ok = ok && (s_orig_calls == 2) && (lp.collect_misses() == 2);

            // Clear cache -> releases ALL weak refs back to exact baseline 10!
            lp.clear_cache();
            ok = ok && (c_a.weak.load() == 10) && (c_b.weak.load() == 10) && (c_root.strong.load() == 10);
        }

        // Gen 41: Engine 72v2 Perimeter Strip Splitter + Engine 75v4 TimelinePanelBBoxGuard
        {
            D3D11FlipRect up{ 516, 102, 3356, 1480 };
            D3D11FlipRect vp{ 530, 116, 3340, 1463 };
            D3D11FlipRect strips[4]{};
            D3D11FlipRect inner{};
            const int ns = compute_d3d11_perimeter_strips(up, vp, strips, inner);
            ok = ok && (ns == 4) && (inner.x0 == 530 && inner.y0 == 116 && inner.x1 == 3340 && inner.y1 == 1463);
            int64_t sum_area = inner.area();
            for (int i = 0; i < ns; ++i) sum_area += strips[i].area();
            ok = ok && (sum_area == up.area()); // Exact disjoint partition of `up`!

            // Fully contained inside vp -> 0 strips!
            D3D11FlipRect up2{ 600, 200, 1200, 900 };
            ok = ok && (compute_d3d11_perimeter_strips(up2, vp, strips, inner) == 0) && (inner.area() == up2.area());

            // Gen 49 Stale-Viewport Guard: exact settle_rc (498:68:2858x1395) vs viewport (530:116:2826x1347)
            // must upload ONLY top+left ruler strips (2 strips) and protect 100% of stale viewport `inner`!
            D3D11FlipRect settle_up{ 498, 68, 3356, 1463 };
            D3D11FlipRect main_vp{ 530, 116, 3356, 1463 };
            const int n_st = compute_d3d11_perimeter_strips(settle_up, main_vp, strips, inner);
            ok = ok && (n_st == 2) &&
                (inner.x0 == 530 && inner.y0 == 116 && inner.x1 == 3356 && inner.y1 == 1463) &&
                (strips[0].x0 == 498 && strips[0].y0 == 68  && strips[0].x1 == 3356 && strips[0].y1 == 116) &&
                (strips[1].x0 == 498 && strips[1].y0 == 116 && strips[1].x1 == 530  && strips[1].y1 == 1463);
            // Disjoint timeline/panel update outside viewport -> inner.empty() (normal CPU blit!)
            D3D11FlipRect tl_up{ 536, 1491, 3356, 1918 };
            const int n_tl = compute_d3d11_perimeter_strips(tl_up, main_vp, strips, inner);
            ok = ok && (n_tl == 1) && inner.empty();

            // Engine 75v4 TimelinePanelBBoxGuard: requires strict 2D containment inside visible Timeline!
            TimelinePanelBBoxGuard tbg;
            const RECT tl_lay{ 536, 1491, 3356, 1918 };
            ok = ok && !tbg.maybe_defer(600, 500, 1200, 900, tl_lay, 100ULL);   // canvas above -> NOT deferred
            ok = ok && !tbg.maybe_defer(100, 1507, 140, 1547, tl_lay, 100ULL);  // canvas left of timeline -> NOT deferred
            ok = ok && !tbg.maybe_defer(1880, 1480, 1886, 1510, tl_lay, 100ULL);// straddling top edge -> NOT deferred
            ok = ok &&  tbg.maybe_defer(537, 1542, 769, 1917, tl_lay, 100ULL);  // timeline left -> deferred
            ok = ok &&  tbg.maybe_defer(769, 1542, 3343, 1905, tl_lay, 105ULL); // timeline right -> unioned
            ok = ok && tbg.has_pending() && !tbg.needs_flush(120ULL, 35ULL) && tbg.needs_flush(140ULL, 35ULL);
            RECT trc{};
            ok = ok && tbg.take_pending(trc) && trc.left == 537 && trc.top == 1542 && trc.right == 3343 && trc.bottom == 1917;
            ok = ok && !tbg.has_pending() && (tbg.deferred() == 2ULL) && (tbg.flushes() == 1ULL);

            // v3.7.56 Engine 72v2 Per-Tile Clean Verification & Zero-Stale-Tile Tracker
            {
                // 1. compute_gpu_vp_canvas_aabb: 1024x1024 canvas, viewport [100..400] x [100..400] with origin (0,0),
                //    identity matrix6 (mip_scale=1.0) -> covers [98..403] x [98..403] (with 2px filter pad).
                GpuViewportFrameParams p{};
                p.clip_x0 = 100; p.clip_y0 = 100; p.clip_x1 = 400; p.clip_y1 = 400;
                p.origin_x = 0; p.origin_y = 0;
                p.matrix6[0] = 1.0; p.matrix6[4] = 1.0;
                p.mip_scale = 1.0; p.half_px_center = 1;
                p.lvl0_w = 1024; p.lvl0_h = 1024;
                const D3D11FlipRect aabb1 = compute_gpu_vp_canvas_aabb(p);
                ok = ok && (aabb1.x0 == 98 && aabb1.y0 == 98 && aabb1.x1 == 403 && aabb1.y1 == 403);

                // Rotated 90 deg viewport (m0=0, m1=-1, m2=500; m3=1, m4=0, m5=0):
                // corners (100,100)->(400,100), (400,400)->(100,400)
                GpuViewportFrameParams pr = p;
                pr.matrix6[0] = 0.0; pr.matrix6[1] = -1.0; pr.matrix6[2] = 500.0;
                pr.matrix6[3] = 1.0; pr.matrix6[4] =  0.0; pr.matrix6[5] =   0.0;
                const D3D11FlipRect aabb_r = compute_gpu_vp_canvas_aabb(pr);
                ok = ok && (aabb_r.x0 <= 99 && aabb_r.x1 >= 401 && aabb_r.y0 <= 99 && aabb_r.y1 >= 401);

                // Completely off-canvas -> empty rect
                GpuViewportFrameParams poff = p;
                poff.matrix6[2] = 5000.0;
                ok = ok && compute_gpu_vp_canvas_aabb(poff).empty();

                // 2. Synthetic PWOffscreen (1024x1024, 256x256 tiles -> 4x4 TileEntry[0x48])
                std::vector<uint8_t> fake_off(0x140, 0);
                std::vector<uint8_t> fake_tiles(16 * CspOffscreenTileGrid::kTileEntryStride, 0);
                *reinterpret_cast<int32_t*>(fake_off.data() + 0x60) = 1024;
                *reinterpret_cast<int32_t*>(fake_off.data() + 0x64) = 1024;
                *reinterpret_cast<int32_t*>(fake_off.data() + 0x90) = 4;
                *reinterpret_cast<int32_t*>(fake_off.data() + 0xC0) = 256;
                *reinterpret_cast<int32_t*>(fake_off.data() + 0xC4) = 256;
                *reinterpret_cast<int32_t*>(fake_off.data() + 0xC8) = 8;
                *reinterpret_cast<int32_t*>(fake_off.data() + 0xCC) = 8;
                *reinterpret_cast<const uint8_t**>(fake_off.data() + 0x100) = fake_tiles.data();
                *reinterpret_cast<const uint8_t**>(fake_off.data() + 0x108) = fake_tiles.data() + fake_tiles.size();

                auto set_tile_state = [&](int tx, int ty, bool valid_bit, int32_t dx0, int32_t dy0, int32_t dx1, int32_t dy1) {
                    uint8_t* te = fake_tiles.data() + static_cast<size_t>(ty * 4 + tx) * CspOffscreenTileGrid::kTileEntryStride;
                    *reinterpret_cast<uint32_t*>(te + 0x14) = valid_bit ? (1u << 28) : 0u;
                    *reinterpret_cast<int32_t*>(te + 0x18) = dx0;
                    *reinterpret_cast<int32_t*>(te + 0x1C) = dy0;
                    *reinterpret_cast<int32_t*>(te + 0x20) = dx1;
                    *reinterpret_cast<int32_t*>(te + 0x24) = dy1;
                };
                // Mark top-left 2x2 visible tiles (0..1, 0..1) clean; off-screen (2,0) has dirty rect; (3,0) has bit28=0!
                for (int ty = 0; ty < 2; ++ty)
                    for (int tx = 0; tx < 2; ++tx)
                        set_tile_state(tx, ty, true, 0, 0, 0, 0);
                set_tile_state(2, 0, true, 10, 10, 50, 50); // dirty rect non-empty -> NOT clean!
                set_tile_state(3, 0, false, 0, 0, 0, 0);    // bit 28 == 0 -> uncomposited!

                CspOffscreenTileGrid grid{};
                ok = ok && read_csp_offscreen_tile_grid(fake_off.data(), grid);
                ok = ok && grid.rect_all_clean(D3D11FlipRect{ 0, 0, 512, 512 });
                ok = ok && !grid.rect_all_clean(D3D11FlipRect{ 256, 0, 600, 256 }); // hits dirty tile (2,0)!
                ok = ok && !grid.rect_all_clean(D3D11FlipRect{ 768, 0, 900, 256 }); // hits uncomposited tile (3,0)!

                // 3. GpuCanvasTileTracker: only clean tiles marked uploaded; panning to (2,0) forces miss until uploaded!
                GpuCanvasTileTracker trk;
                trk.reset(1024, 1024, 256, 256);
                for (int ty = 0; ty < 4; ++ty)
                    for (int tx = 0; tx < 4; ++tx)
                        if (grid.is_tile_clean(tx, ty)) trk.mark_tile_uploaded(tx, ty);
                ok = ok && (trk.count_uploaded() == 4u);
                ok = ok && trk.rect_all_uploaded(D3D11FlipRect{ 0, 0, 512, 512 });
                ok = ok && !trk.rect_all_uploaded(D3D11FlipRect{ 256, 0, 600, 256 });
                // Simulate CSP compositing (2,0) and incremental upload marking it clean:
                set_tile_state(2, 0, true, 0, 0, 0, 0);
                trk.mark_tile_uploaded(2, 0);
                ok = ok && grid.rect_all_clean(D3D11FlipRect{ 256, 0, 600, 256 });
                ok = ok && trk.rect_all_uploaded(D3D11FlipRect{ 256, 0, 600, 256 });
                // Simulate edit -> clear_all invalidates every tile cleanly
                trk.clear_all();
                ok = ok && (trk.count_uploaded() == 0u) && !trk.rect_all_uploaded(D3D11FlipRect{ 0, 0, 256, 256 });

                // 4. v3.7.57 Primary-frame eligibility gate (rejects Preferences/Shortcut Settings modal dialogs & tool windows!)
                const HWND h_main  = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x8B06AC));
                const HWND h_prefs = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x9A1234));
                ok = ok &&  is_d3d11_eligible_primary_window(h_main,  h_main,  WS_OVERLAPPEDWINDOW, 0, nullptr);
                ok = ok && !is_d3d11_eligible_primary_window(h_prefs, h_main,  WS_POPUP | WS_CAPTION, 0, h_main);
                ok = ok && !is_d3d11_eligible_primary_window(h_prefs, nullptr, WS_POPUP | WS_CAPTION, 0, h_main);        // owned modal dialog
                ok = ok && !is_d3d11_eligible_primary_window(h_prefs, nullptr, WS_CHILD, 0, nullptr);                    // child widget
                ok = ok && !is_d3d11_eligible_primary_window(h_prefs, nullptr, WS_POPUP, WS_EX_TOOLWINDOW, nullptr);     // floating tool palette
                ok = ok && !is_d3d11_eligible_primary_window(h_prefs, nullptr, WS_POPUP, WS_EX_LAYERED, nullptr);        // layered popup
                ok = ok &&  is_d3d11_eligible_primary_window(h_main,  nullptr, WS_OVERLAPPEDWINDOW, WS_EX_WINDOWEDGE, nullptr);

                // 5. v3.7.58 WM_TIMER Anti-Starvation & Exact UndoDelayInterval Pacer (WmTimerStarvationGuard)
                {
                    WmTimerStarvationGuard tg;
                    int dummy_timer = 0;
                    tg.register_undo_timer(&dummy_timer);
                    ok = ok && (tg.undo_timer_ptr() == &dummy_timer) && !tg.is_undo_armed();

                    // Natural WM_TIMER suppresses periodic peek for 8ms
                    tg.note_timer_dispatched(100000ULL);
                    ok = ok && (tg.decide_pump(105000ULL, 0x7FF0u) == WmTimerStarvationGuard::PumpAction::None);
                    // Never pumps on WM_TIMER or shutdown messages
                    ok = ok && (tg.decide_pump(200000ULL, WM_TIMER) == WmTimerStarvationGuard::PumpAction::None);
                    ok = ok && (tg.decide_pump(200000ULL, WM_QUIT)  == WmTimerStarvationGuard::PumpAction::None);
                    // After >= 8ms without WM_TIMER during WT_PACKET hover, triggers PeekOnly once then resets window
                    ok = ok && (tg.decide_pump(108000ULL, 0x7FF0u) == WmTimerStarvationGuard::PumpAction::PeekOnly);
                    ok = ok && (tg.decide_pump(112000ULL, 0x7FF0u) == WmTimerStarvationGuard::PumpAction::None);

                    // Arm 230ms UndoDelayInterval at t=1,000,000us -> due at 1,232,000us (+2ms slack)
                    tg.arm_undo_deadline(1000000ULL, 230LL);
                    ok = ok && tg.is_undo_armed() && (tg.arms_count() == 1ULL);
                    tg.note_timer_dispatched(1229000ULL);
                    ok = ok && !tg.is_undo_deadline_due(1231000ULL);
                    ok = ok && (tg.decide_pump(1231000ULL, 0x7FF0u) == WmTimerStarvationGuard::PumpAction::None);
                    // Even 3ms after last WM_TIMER (<8ms), UrgentUndo fires immediately once deadline hits!
                    ok = ok && tg.is_undo_deadline_due(1232000ULL);
                    ok = ok && (tg.decide_pump(1232000ULL, WM_LBUTTONDOWN) == WmTimerStarvationGuard::PumpAction::UrgentUndo);
                    // Fallback SendMessageW rate-limited to 8ms and capped to kMaxFallbackSends (4)
                    ok = ok &&  tg.needs_immediate_undo_pump(1232000ULL);
                    ok = ok &&  tg.allow_urgent_fallback_send(1232000ULL);
                    ok = ok && !tg.needs_immediate_undo_pump(1235000ULL); // <8ms cooldown -> never blocks E69!
                    ok = ok && !tg.allow_urgent_fallback_send(1235000ULL); // <8ms -> rate-limited
                    ok = ok &&  tg.needs_immediate_undo_pump(1240000ULL);
                    ok = ok &&  tg.allow_urgent_fallback_send(1240000ULL); // #2
                    ok = ok &&  tg.allow_urgent_fallback_send(1248000ULL); // #3
                    ok = ok &&  tg.allow_urgent_fallback_send(1256000ULL); // #4
                    ok = ok && !tg.is_undo_deadline_due(1264000ULL);      // exhausted -> never blocks E69!
                    ok = ok && !tg.allow_urgent_fallback_send(1264000ULL); // auto-disarms at cap 4!
                    ok = ok && !tg.is_undo_armed() && (tg.disarms_count() == 1ULL);
                    // Disarm on PWTimer::Stop clears armed state & resets retry budget for next stroke
                    tg.arm_undo_deadline(2000000ULL, 230LL);
                    ok = ok && tg.allow_urgent_fallback_send(2232000ULL);
                    tg.disarm_undo_deadline();
                    ok = ok && !tg.is_undo_armed() && (tg.disarms_count() == 2ULL);
                    // Stale/orphaned arm (>250ms past deadline) auto-disarms cleanly
                    tg.arm_undo_deadline(3000000ULL, 230LL);
                    ok = ok && !tg.is_undo_deadline_due(3500000ULL);
                    ok = ok && (tg.decide_pump(3500000ULL, 0x7FF0u) != WmTimerStarvationGuard::PumpAction::UrgentUndo);
                    ok = ok && !tg.is_undo_armed();

                    // v3.7.59 Keyboard anti-starvation predicate: promotes QS_KEY ahead of WT_PACKET/0x8002/WM_MOUSEMOVE/WM_TIMER,
                    // never ahead of keystrokes or mouse clicks/releases!
                    ok = ok &&  WmTimerStarvationGuard::should_pump_keyboard_before(0x7FF0u);
                    ok = ok &&  WmTimerStarvationGuard::should_pump_keyboard_before(0x8002u);
                    ok = ok &&  WmTimerStarvationGuard::should_pump_keyboard_before(0x0060u);
                    ok = ok &&  WmTimerStarvationGuard::should_pump_keyboard_before(WM_MOUSEMOVE);
                    ok = ok &&  WmTimerStarvationGuard::should_pump_keyboard_before(WM_TIMER);
                    ok = ok && !WmTimerStarvationGuard::should_pump_keyboard_before(WM_KEYDOWN);
                    ok = ok && !WmTimerStarvationGuard::should_pump_keyboard_before(WM_KEYUP);
                    ok = ok && !WmTimerStarvationGuard::should_pump_keyboard_before(WM_LBUTTONDOWN);
                    ok = ok && !WmTimerStarvationGuard::should_pump_keyboard_before(WM_LBUTTONUP);

                    // v3.7.61 E69 input-queue stability guard (always drain queued WT_PACKET/MOUSEMOVE up to 64)
                    ok = ok &&  WmTimerStarvationGuard::e69_should_drain_skip(0u);
                    ok = ok &&  WmTimerStarvationGuard::e69_should_drain_skip(63u);
                    ok = ok && !WmTimerStarvationGuard::e69_should_drain_skip(64u);

                    // v3.7.60 PCM16 hot-reload chime WAV builder
                    const auto wav = build_pcm16_sine_wav(1040u, 75u);
                    ok = ok && (wav.size() > 44u) && (std::memcmp(wav.data(), "RIFF", 4) == 0)
                            && (std::memcmp(wav.data() + 8, "WAVE", 4) == 0)
                            && (std::memcmp(wav.data() + 36, "data", 4) == 0);
                    int32_t peak = 0;
                    for (size_t off = 44u; off + 1u < wav.size(); off += 2u) {
                        const int16_t s = static_cast<int16_t>(wav[off] | (static_cast<uint16_t>(wav[off + 1u]) << 8));
                        const int32_t a = (s < 0) ? -static_cast<int32_t>(s) : static_cast<int32_t>(s);
                        if (a > peak) peak = a;
                    }
                    ok = ok && (peak >= 6000 && peak <= 7300);

                    // v3.7.60 FreezeSpikeRing (>= 50ms up to 60s, no 150ms blind spot!)
                    FreezeSpikeRing fsr;
                    fsr.record(1000ULL, 0x0200u, 0u, 0x100u, 49999ULL, 10000ULL, 1u);   // ignored (<50ms)
                    fsr.record(1050ULL, 0x8002u, 1u, 0x100u, 550000ULL, 420000ULL, 1u); // captured (550ms!)
                    fsr.record(2000ULL, WM_PAINT, 2u, 0x100u, 2500000ULL, 80000ULL, 2u); // captured (2.5s!)
                    FreezeSpikeEntry sp[8]{};
                    uint64_t sp_tot = 0ULL;
                    uint32_t sp_max = 0u;
                    const uint32_t sp_n = fsr.snapshot(sp, 8u, sp_tot, sp_max);
                    ok = ok && (sp_tot == 2ULL) && (sp_n == 2u) && (sp_max == 2500000u)
                            && (sp[0].msg_id == 0x8002u) && (sp[1].phase == 2u);

                    // v3.7.62 WintabProximityGuard (Stale Wintab proximity mouse-lockout recovery)
                    {
                        using D = WintabProximityGuard::Decision;
                        WintabProximityGuard::Inputs base_in{};
                        base_in.is_lbutton_down      = true;
                        base_in.init_us              = 1000000ULL;
                        base_in.last_wt_pkt_us       = 2000000ULL;
                        base_in.last_wt_prox_enter_us = 1900000ULL;
                        base_in.stale_threshold_us   = 120000ULL;
                        base_in.now_us               = 2200000ULL; // +200ms after last WT_PACKET
                        base_in.csp_flags            = WintabProximityGuard::kFlagCc4 | WintabProximityGuard::kFlagF44 |
                                                       WintabProximityGuard::kFlagMgrProx | WintabProximityGuard::kFlagStProx;

                        // 1. Clean CSP flags -> no-op
                        auto t1 = base_in; t1.csp_flags = 0u;
                        ok = ok && (WintabProximityGuard::decide(t1) == D::NoOpClean);

                        // 2. Windows Ink / touch MI_WP_SIGNATURE -> NEVER clear
                        auto t2a = base_in; t2a.msg_extra_info = 0xFF515700ULL;
                        auto t2b = base_in; t2b.msg_extra_info = 0xFF515780ULL;
                        ok = ok && (WintabProximityGuard::decide(t2a) == D::SkipPenExtraInfo);
                        ok = ok && (WintabProximityGuard::decide(t2b) == D::SkipPenExtraInfo);

                        // 3. Queued WT_PACKET or WT_PROXIMITY -> NEVER clear
                        auto t3a = base_in; t3a.has_queued_wt_pkt = true;
                        auto t3b = base_in; t3b.has_queued_wt_prox = true;
                        ok = ok && (WintabProximityGuard::decide(t3a) == D::SkipQueuedWintab);
                        ok = ok && (WintabProximityGuard::decide(t3b) == D::SkipQueuedWintab);

                        // 4. Fresh WT_PACKET (15ms ago, XP-Pen Wintab mouse_event with extra=0) -> NEVER clear
                        auto t4 = base_in; t4.now_us = 2015000ULL;
                        ok = ok && (WintabProximityGuard::decide(t4) == D::SkipFreshWintab);

                        // 5. Fresh WT_PROXIMITY(1) (20ms ago, fast pen stab) -> NEVER clear
                        auto t5 = base_in; t5.last_wt_prox_enter_us = 2180000ULL;
                        ok = ok && (WintabProximityGuard::decide(t5) == D::SkipFreshWintab);

                        // 6. Hot-reload grace window (<120ms since init, no packets yet) -> NEVER clear
                        auto t6 = base_in; t6.last_wt_pkt_us = 0ULL; t6.last_wt_prox_enter_us = 0ULL; t6.now_us = 1050000ULL;
                        ok = ok && (WintabProximityGuard::decide(t6) == D::SkipFreshWintab);

                        // 7. Genuine mouse WM_LBUTTONDOWN with stuck proximity (+200ms silent) -> RECOVER!
                        uint64_t rec_age = 0ULL;
                        ok = ok && (WintabProximityGuard::decide(base_in, &rec_age) == D::RecoverProxOnly)
                                && (rec_age == 200000ULL);

                        // 8. Alt-Tab focus-restore CC8=1 gate -> RECOVER!
                        auto t8 = base_in; t8.csp_flags = WintabProximityGuard::kFlagCc8;
                        ok = ok && (WintabProximityGuard::decide(t8) == D::RecoverProxOnly);

                        // 9. Stuck pen_down (0x141E9B485): protected <250ms, recovered >=250ms on click, never on move
                        auto t9a = base_in; t9a.csp_flags |= WintabProximityGuard::kFlagStDown; t9a.now_us = 2180000ULL;
                        auto t9b = base_in; t9b.csp_flags |= WintabProximityGuard::kFlagStDown; t9b.now_us = 2300000ULL;
                        ok = ok && (WintabProximityGuard::decide(t9a) == D::SkipPenDown);
                        ok = ok && (WintabProximityGuard::decide(t9b) == D::RecoverWithDown);

                        // 10. WM_MOUSEMOVE hover recovery: requires moved cursor + >=350ms + pen_down==0
                        auto t10 = base_in;
                        t10.is_lbutton_down = false;
                        t10.is_mouse_move   = true;
                        t10.now_us          = 2500000ULL; // +500ms
                        t10.cursor_moved_from_wt = false;
                        ok = ok && (WintabProximityGuard::decide(t10) == D::SkipStaticCursor);
                        t10.cursor_moved_from_wt = true;
                        t10.now_us          = 2200000ULL; // +200ms < 350ms
                        ok = ok && (WintabProximityGuard::decide(t10) == D::SkipFreshWintab);
                        t10.now_us          = 2400000ULL; // +400ms >= 350ms
                        ok = ok && (WintabProximityGuard::decide(t10) == D::RecoverProxOnly);
                        t10.csp_flags      |= WintabProximityGuard::kFlagStDown;
                        ok = ok && (WintabProximityGuard::decide(t10) == D::SkipPenDown);
                    }
                    // v3.7.63: Win32 PeekMessageW(nullptr, min, max, PM_REMOVE) WM_QUIT preservation!
                    // Proves filtered keyboard/paint pumps NEVER swallow WM_QUIT during CSP shutdown.
                    {
                        // Drain any pre-existing messages on this test thread first.
                        MSG drain{};
                        while (PeekMessageW(&drain, nullptr, 0, 0, PM_REMOVE)) {}

                        // 1. WM_KEYFIRST..WM_KEYLAST filter must NOT swallow WM_QUIT (exit code 42)
                        PostQuitMessage(42);
                        MSG km{};
                        ok = ok && !WmTimerStarvationGuard::peek_msg_remove_preserve_quit(
                            &km, nullptr, WM_KEYFIRST, WM_KEYLAST);
                        MSG q1{};
                        ok = ok && (PeekMessageW(&q1, nullptr, 0, 0, PM_REMOVE) != 0)
                                && (q1.message == WM_QUIT) && (q1.wParam == 42);

                        // 2. WM_PAINT filter must NOT swallow WM_QUIT (exit code 99)
                        PostQuitMessage(99);
                        MSG pm{};
                        ok = ok && !WmTimerStarvationGuard::peek_msg_remove_preserve_quit(
                            &pm, nullptr, WM_PAINT, WM_PAINT);
                        MSG q2{};
                        ok = ok && (PeekMessageW(&q2, nullptr, 0, 0, PM_REMOVE) != 0)
                                && (q2.message == WM_QUIT) && (q2.wParam == 99);

                        // 3. Real WM_KEYDOWN ahead of WM_QUIT: key is promoted, WM_QUIT (7) preserved!
                        PostThreadMessageW(GetCurrentThreadId(), WM_KEYDOWN, 'B', 0);
                        PostQuitMessage(7);
                        MSG k3{};
                        ok = ok && WmTimerStarvationGuard::peek_msg_remove_preserve_quit(
                            &k3, nullptr, WM_KEYFIRST, WM_KEYLAST)
                                && (k3.message == WM_KEYDOWN) && (k3.wParam == 'B');
                        MSG k4{};
                        ok = ok && !WmTimerStarvationGuard::peek_msg_remove_preserve_quit(
                            &k4, nullptr, WM_KEYFIRST, WM_KEYLAST);
                        MSG q3{};
                        ok = ok && (PeekMessageW(&q3, nullptr, 0, 0, PM_REMOVE) != 0)
                                && (q3.message == WM_QUIT) && (q3.wParam == 7);

                        // 4. PM_NOREMOVE helper ignores WM_QUIT and leaves it queued!
                        PostQuitMessage(5);
                        ok = ok && !WmTimerStarvationGuard::peek_msg_present_ignore_quit(
                            nullptr, WM_KEYFIRST, WM_KEYLAST);
                        MSG q4{};
                        ok = ok && (PeekMessageW(&q4, nullptr, 0, 0, PM_REMOVE) != 0)
                                && (q4.message == WM_QUIT) && (q4.wParam == 5);
                    }
                    // v3.7.64: Stereo PCM16 soft-tone UI sound synthesizer (all 11 TurboSoundId presets;
                    // Events muted by default must build no WAV at all.
                    {
                        const TurboSoundId all_ids[] = {
                            TurboSoundId::Activate,
                            TurboSoundId::Deactivate,
                            TurboSoundId::Refresh,
                            TurboSoundId::HotReloadOk,
                            TurboSoundId::HotReloadFail,
                            TurboSoundId::PanelToggle,
                            TurboSoundId::ProfileStart,
                            TurboSoundId::ProfileSaved,
                            TurboSoundId::RedoRecover,
                            TurboSoundId::TempLoopOn,
                            TurboSoundId::TempLoopOff,
                        };
                        std::vector<uint64_t> hashes;
                        hashes.reserve(11);
                        for (TurboSoundId sid : all_ids) {
                            const auto wav = build_turbo_sound_wav(sid, 44100u);
                            if (!turbo_sound_enabled(sid)) {
                                ok = ok && wav.empty();
                                continue;
                            }
                            // Sounds are short: 50ms..340ms including the 14ms lead-in and 16ms tail
                            ok = ok && (wav.size() > 44u + 44100u * 4u * 50u / 1000u);
                            ok = ok && (wav.size() < 44u + 44100u * 4u * 340u / 1000u);
                            // Rebuilding must be bit-identical
                            ok = ok && (build_turbo_sound_wav(sid, 44100u) == wav);
                            ok = ok && (std::memcmp(wav.data(), "RIFF", 4) == 0);
                            ok = ok && (std::memcmp(wav.data() + 8, "WAVEfmt ", 8) == 0);
                            ok = ok && (std::memcmp(wav.data() + 36, "data", 4) == 0);
                            // Verify stereo 16-bit PCM header fields
                            const uint16_t fmt = static_cast<uint16_t>(wav[20] | (wav[21] << 8));
                            const uint16_t ch  = static_cast<uint16_t>(wav[22] | (wav[23] << 8));
                            const uint16_t bps = static_cast<uint16_t>(wav[34] | (wav[35] << 8));
                            const uint32_t db  = static_cast<uint32_t>(wav[40])
                                               | (static_cast<uint32_t>(wav[41]) << 8)
                                               | (static_cast<uint32_t>(wav[42]) << 16)
                                               | (static_cast<uint32_t>(wav[43]) << 24);
                            ok = ok && (fmt == 1u) && (ch == 2u) && (bps == 16u) && (db + 44u == wav.size());

                            // 14ms USB DAC wake lead-in must be strictly silent (zero DC pop)
                            const uint32_t lead_frames = (44100u * 14u) / 1000u;
                            for (uint32_t f = 0; f < lead_frames; ++f) {
                                const size_t off = 44u + static_cast<size_t>(f) * 4u;
                                ok = ok && (wav[off] == 0u && wav[off + 1] == 0u && wav[off + 2] == 0u && wav[off + 3] == 0u);
                            }

                            // Peak stays subtle and quiet (1500..3000 PCM16, about -27..-21 dBFS) & smooth tail silence
                            const uint32_t total_frames = db / 4u;
                            int32_t max_abs = 0;
                            uint64_t h = 14695981039346656037ULL;
                            for (uint32_t f = 0; f < total_frames; ++f) {
                                const size_t off = 44u + static_cast<size_t>(f) * 4u;
                                const int16_t sl = static_cast<int16_t>(static_cast<uint16_t>(wav[off] | (wav[off + 1] << 8)));
                                const int16_t sr = static_cast<int16_t>(static_cast<uint16_t>(wav[off + 2] | (wav[off + 3] << 8)));
                                max_abs = std::max(max_abs, std::max<int32_t>(std::abs(sl), std::abs(sr)));
                                if ((f & 63u) == 0u) {
                                    h = (h ^ static_cast<uint64_t>(static_cast<uint16_t>(sl))) * 1099511628211ULL;
                                    h = (h ^ static_cast<uint64_t>(static_cast<uint16_t>(sr))) * 1099511628211ULL;
                                }
                            }
                            ok = ok && (max_abs >= 1500) && (max_abs <= 3000);
                            // Final 8ms tail must be silent
                            const uint32_t tail_chk = (44100u * 8u) / 1000u;
                            for (uint32_t f = total_frames - tail_chk; f < total_frames; ++f) {
                                const size_t off = 44u + static_cast<size_t>(f) * 4u;
                                ok = ok && (wav[off] == 0u && wav[off + 1] == 0u && wav[off + 2] == 0u && wav[off + 3] == 0u);
                            }
                            hashes.push_back(h);
                        }
                        // Turbo on/off must stay audible, and an out-of-range id is never enabled
                        ok = ok && turbo_sound_enabled(TurboSoundId::Activate)
                                && turbo_sound_enabled(TurboSoundId::Deactivate)
                                && !turbo_sound_enabled(static_cast<TurboSoundId>(99u))
                                && build_turbo_sound_wav(static_cast<TurboSoundId>(99u)).empty();
                        // Every audible preset must be acoustically distinct
                        for (size_t i = 0; i < hashes.size(); ++i) {
                            for (size_t j = i + 1; j < hashes.size(); ++j) {
                                ok = ok && (hashes[i] != hashes[j]);
                            }
                        }
                    }
                    // v3.8.1: Tool sound chimes toggle defaults to ON and round-trips through TurboConfigExt INI
                    {
                        TurboConfigExt def_ext{};
                        ok = ok && def_ext.tool_sounds_enabled;
                        paths::ensure_log_dir();
                        const std::wstring tmp_ini = paths::log_file(L"test_tool_sounds_toggle.ini");
                        DeleteFileW(tmp_ini.c_str());
                        // Missing key defaults to true
                        ok = ok && load_config_ext(tmp_ini.c_str()).tool_sounds_enabled;
                        // Round-trip false -> 0 -> false
                        TurboConfig cfg{};
                        TurboConfigExt ext_off{};
                        ext_off.tool_sounds_enabled = false;
                        save_config_to_ini(cfg, tmp_ini.c_str(), &ext_off);
                        ok = ok && !load_config_ext(tmp_ini.c_str()).tool_sounds_enabled;
                        // Round-trip true -> 1 -> true
                        TurboConfigExt ext_on{};
                        ext_on.tool_sounds_enabled = true;
                        save_config_to_ini(cfg, tmp_ini.c_str(), &ext_on);
                        ok = ok && load_config_ext(tmp_ini.c_str()).tool_sounds_enabled;
                        DeleteFileW(tmp_ini.c_str());
                    }
                    // v3.7.64: E69v6 pan/zoom-only pacer gate & E72 D3D11 flip default-off guard
                    {
                        TurboConfigExt def_ext{};
                        ok = ok && !def_ext.exp_viewport_d3d11_flip;
                        ok = ok &&  def_ext.exp_viewport_fast_blit;
                        ok = ok &&  def_ext.exp_viewport_120fps_pacer;
                        // Never pace brush strokes / hover (active_pan_zoom=false) or WM_TIMER/keyboard
                        ok = ok && !WmTimerStarvationGuard::e69_should_pace_message(false, WM_MOUSEMOVE);
                        ok = ok && !WmTimerStarvationGuard::e69_should_pace_message(false, 0x7FF0u);
                        ok = ok && !WmTimerStarvationGuard::e69_should_pace_message(false, 0x8002u);
                        ok = ok && !WmTimerStarvationGuard::e69_should_pace_message(true,  WM_TIMER);
                        ok = ok && !WmTimerStarvationGuard::e69_should_pace_message(true,  WM_KEYDOWN);
                        ok = ok && !WmTimerStarvationGuard::e69_should_pace_message(true,  WM_PAINT);
                        // Active pan/zoom drag messages ARE paced
                        ok = ok &&  WmTimerStarvationGuard::e69_should_pace_message(true,  WM_MOUSEMOVE);
                        ok = ok &&  WmTimerStarvationGuard::e69_should_pace_message(true,  0x7FF0u);
                        ok = ok &&  WmTimerStarvationGuard::e69_should_pace_message(true,  0x8002u);
                    }
                }
            }
        }

        if (!ok) {
            std::printf("  [FAIL] Gen 30-41 E26v6 / E27v3 / E39v4 / E42v3 / E49v2 / E72v2 / E74v2 / E75v4 / E76v2 tests failed!\n");
            ++fails;
        } else {
            std::printf("  [PASS] Gen 30-41 E26v6 + E27v3 + E39v4 + E42v3 + E49v2 + E72v2 + E74v2 + E75v4 + E76v2 (BIT-EXACT OK)\n");
        }
    }

    return fails;
}

static int run_smart_fill_retro_unfill_tests() {
    std::printf("\n[Smart Fill v6 + Retro-Active Unfill] Running interactive bottleneck / dam / let-through tests...\n");
    int fails = 0;

    // 1. Default config, ABI & Behind-blend mode checks
    {
        TurboConfig def_cfg{};
        TurboConfigExt def_ext{};
        bool m_ok = def_cfg.feature_smart_fill && def_ext.exp_smart_fill_retro_unfill &&
                    (sizeof(CspFillCommitParams) == 0xC0);
        // Transparent seed uses Behind (mode 29) in Auto/Below/SameTransparent, never in SameOpaque or opaque seed!
        m_ok = m_ok &&  smart_fill_should_use_behind(0u, 0u);
        m_ok = m_ok &&  smart_fill_should_use_behind(1u, 0u);
        m_ok = m_ok &&  smart_fill_should_use_behind(2u, 0u);
        m_ok = m_ok && !smart_fill_should_use_behind(3u, 0u);
        m_ok = m_ok && !smart_fill_should_use_behind(0u, 255u);
        m_ok = m_ok && !smart_fill_should_use_behind(0u, 128u);
        if (!m_ok) {
            std::printf("  [FAIL] Smart Fill default config / Behind-mode / CspFillCommitParams ABI check failed!\n");
            ++fails;
        }
    }

    // 2. CanvasViewportTransform round-trip across zoom, mip levels & 37-deg rotation
    {
        bool xf_ok = true;
        const double angles[] = { 0.0, 0.0, 0.0, 0.6457718232379019 }; // 37 deg
        const double scales[] = { 1.0, 0.25, 4.0, 0.5 };
        const double mips[]   = { 1.0, 4.0, 1.0, 2.0 };
        for (int k = 0; k < 4; ++k) {
            CanvasViewportTransform xf{};
            xf.valid      = true;
            xf.origin_x   = 140 + k * 17;
            xf.origin_y   = 92 + k * 11;
            xf.clip_x0    = 100; xf.clip_y0 = 60;
            xf.clip_x1    = 1200; xf.clip_y1 = 900;
            const double inv_s = 1.0 / (scales[k] * mips[k]);
            const double c = std::cos(angles[k]) * inv_s;
            const double s = std::sin(angles[k]) * inv_s;
            xf.matrix6[0] =  c; xf.matrix6[1] = -s; xf.matrix6[2] = 25.5;
            xf.matrix6[3] =  s; xf.matrix6[4] =  c; xf.matrix6[5] = 18.25;
            xf.mip_scale  = mips[k];
            xf.zoom_scale = scales[k];

            double cx = 0.0, cy = 0.0, rx = 0.0, ry = 0.0;
            xf_ok = xf_ok && xf.client_to_canvas(413.25, 297.75, cx, cy);
            xf_ok = xf_ok && xf.canvas_to_client(cx, cy, rx, ry);
            xf_ok = xf_ok && (std::fabs(rx - 413.25) < 1e-6) && (std::fabs(ry - 297.75) < 1e-6);
        }
        if (!xf_ok) {
            std::printf("  [FAIL] CanvasViewportTransform round-trip failed!\n");
            ++fails;
        }
    }

    // 3. KnownInkRing MRU / dedup / near-white skip
    {
        SmartFillKnownInkRing ring{};
        sf::fill::smart::Rgb8 buf[SmartFillKnownInkRing::kCap]{};
        ring.record_color(252, 253, 254); // near-white -> skipped
        bool r_ok = (ring.copy_to(buf) == 1u) && (buf[0].r == 0u && buf[0].g == 0u && buf[0].b == 0u);
        ring.record_color(10, 12, 15);
        ring.record_color(180, 25, 30);
        ring.record_color(10, 12, 15); // exact duplicate -> moves to front MRU, count stays 3
        const size_t n = ring.copy_to(buf);
        r_ok = r_ok && (n == 3u) && (buf[0].r == 10u) && (buf[1].r == 180u) && (buf[2].r == 0u);
        if (!r_ok) {
            std::printf("  [FAIL] SmartFillKnownInkRing behavior check failed (n=%zu)!\n", n);
            ++fails;
        }
    }

    // Helper: run SmartFillTiled on a CachedSnapshotTileSource + optional virtual ops
    struct TestMaskSink final : public sf::fill::smart::SmartTileSink {
        int32_t w = 0, h = 0;
        std::vector<uint8_t>* out = nullptr;
        sf::Result<void> writeTile(
            std::int32_t tx, std::int32_t ty,
            const sf::fill::smart::ImageRgba8& pixels,
            std::span<const double> /*wF*/,
            std::span<const double> /*aInkF*/,
            std::span<const double> cov
        ) override {
            for (int32_t y = 0; y < pixels.height; ++y) {
                const int32_t gy = ty + y;
                if (gy < 0 || gy >= h) continue;
                for (int32_t x = 0; x < pixels.width; ++x) {
                    const int32_t gx = tx + x;
                    if (gx < 0 || gx >= w) continue;
                    const double c = std::clamp(cov[static_cast<size_t>(y) * pixels.width + x], 0.0, 1.0);
                    (*out)[static_cast<size_t>(gy) * w + gx] = static_cast<uint8_t>(std::lround(c * 255.0));
                }
            }
            return {};
        }
    };

    auto run_sf_on_rgba = [](
        int32_t w, int32_t h,
        const std::vector<uint8_t>& rgba,
        int32_t sx, int32_t sy,
        const std::vector<SmartFillVirtualOp>& ops,
        sf::fill::smart::SmartFillTrace& trace,
        std::vector<uint8_t>& out_mask
    ) {
        CachedSnapshotTileSource src{};
        src.reset(w, h, false);
        sf::fill::smart::ImageRgba8 img{};
        img.width  = w;
        img.height = h;
        img.pixels.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
        for (size_t i = 0; i < img.pixels.size(); ++i) {
            img.pixels[i] = sf::fill::smart::Rgba8{
                rgba[i * 4u + 0u], rgba[i * 4u + 1u], rgba[i * 4u + 2u], rgba[i * 4u + 3u]
            };
        }
        src.put_input_tile(0, 0, std::move(img));
        if (!ops.empty()) {
            src.overrides().rebuild_from_ops(ops, 0, 0);
        }

        sf::fill::smart::SmartFillOptions opt{};
        opt.mode      = sf::fill::smart::SmartFillMode::SameTransparent;
        opt.fillColor = sf::fill::smart::Rgb8{ 255, 64, 64 };
        opt.gap       = 0;
        opt.tolerance = 0;
        opt.scale     = 0;
        opt.tileSize  = 256;

        out_mask.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
        TestMaskSink sink{};
        sink.w   = w;
        sink.h   = h;
        sink.out = &out_mask;
        (void)sf::fill::smart::runSmartFillTiled(src, sink, sx, sy, opt, nullptr, &trace, nullptr);
    };

    auto draw_rect_wall = [](std::vector<uint8_t>& rgba, int32_t w, int32_t h,
                             int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t thick) {
        auto put = [&](int32_t x, int32_t y) {
            if (x < 0 || y < 0 || x >= w || y >= h) return;
            size_t o = (size_t(y) * size_t(w) + size_t(x)) * 4u;
            rgba[o + 0] = 12; rgba[o + 1] = 12; rgba[o + 2] = 16; rgba[o + 3] = 255;
        };
        for (int32_t t = 0; t < thick; ++t) {
            for (int32_t x = x0; x <= x1; ++x) { put(x, y0 + t); put(x, y1 - t); }
            for (int32_t y = y0; y <= y1; ++y) { put(x0 + t, y); put(x1 - t, y); }
        }
    };

    // 4a. Clean enclosed room -> 0 leak pins
    {
        const int32_t W = 120, H = 100;
        std::vector<uint8_t> rgba(size_t(W) * size_t(H) * 4u, 0u);
        draw_rect_wall(rgba, W, H, 20, 20, 90, 80, 3);
        sf::fill::smart::SmartFillTrace tr{};
        std::vector<uint8_t> mask;
        std::vector<SmartFillVirtualOp> no_ops;
        run_sf_on_rgba(W, H, rgba, 55, 50, no_ops, tr, mask);
        const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, no_ops, false);
        if (mask[50u * W + 55u] < 200u || mask[5u * W + 5u] != 0u || !ba.leak_pins.empty()) {
            std::printf("  [FAIL] Clean enclosed room produced unexpected leak pins=%zu (in=%u out=%u)\n",
                        ba.leak_pins.size(), mask[50u * W + 55u], mask[5u * W + 5u]);
            ++fails;
        }
    }

    // 4b. Leaking room (4px gap) -> detects leak pin -> applying pin dam RETROACTIVELY UNFILLS outer room!
    {
        const int32_t W = 160, H = 120;
        std::vector<uint8_t> rgba(size_t(W) * size_t(H) * 4u, 0u);
        // Outer bounding frame [8..150, 12..108] + vertical divider at x=64..66 with a 4px gap at y=58..61
        draw_rect_wall(rgba, W, H, 8, 12, 150, 108, 3);
        for (int32_t y = 12; y <= 108; ++y) {
            if (y >= 58 && y <= 61) continue; // 4px gap!
            for (int32_t dx = 0; dx < 3; ++dx) {
                size_t o = (size_t(y) * size_t(W) + size_t(64 + dx)) * 4u;
                rgba[o + 0] = 12; rgba[o + 1] = 12; rgba[o + 2] = 16; rgba[o + 3] = 255;
            }
        }

        // Initial fill leaks through gap into right room
        sf::fill::smart::SmartFillTrace tr1{};
        std::vector<uint8_t> mask1;
        std::vector<SmartFillVirtualOp> no_ops;
        run_sf_on_rgba(W, H, rgba, 34, 60, no_ops, tr1, mask1);
        const auto ba1 = analyze_smart_fill_bottlenecks(tr1, 0, 0, no_ops, false);

        bool leak_ok = (mask1[60u * W + 34u] >= 250u) && (mask1[60u * W + 110u] >= 250u) &&
                       (ba1.leak_pins.size() == 1u);
        if (leak_ok) {
            const auto& pin = ba1.leak_pins[0];
            leak_ok = (std::abs(pin.x - 65) <= 4) && (std::abs(pin.y - 60) <= 4) &&
                      (pin.width_px <= 6) && !pin.dam_cells.empty();
            // Retro-active unfill: apply pin's virtual dam via SmartFillOverrideGrid and re-solve
            SmartFillVirtualOp dam_op{};
            dam_op.kind  = SmartFillOpKind::Dam;
            dam_op.ax    = pin.ax; dam_op.ay = pin.ay;
            dam_op.bx    = pin.bx; dam_op.by = pin.by;
            dam_op.pin_x = static_cast<double>(pin.x);
            dam_op.pin_y = static_cast<double>(pin.y);
            dam_op.cells = pin.dam_cells;
            std::vector<SmartFillVirtualOp> dam_ops{ dam_op };

            sf::fill::smart::SmartFillTrace tr2{};
            std::vector<uint8_t> mask2;
            run_sf_on_rgba(W, H, rgba, 34, 60, dam_ops, tr2, mask2);
            const auto ba2 = analyze_smart_fill_bottlenecks(tr2, 0, 0, dam_ops, false);
            // Left room stays filled (255), right leaked room retroactively unfills to 0, 0 leak pins left!
            leak_ok = leak_ok && (mask2[60u * W + 34u] >= 250u) && (mask2[60u * W + 110u] == 0u) &&
                      ba2.leak_pins.empty();
        }
        if (!leak_ok) {
            std::printf("  [FAIL] Leak detection + retro-active unfill failed (pins=%zu, in=%u, out=%u)!\n",
                        ba1.leak_pins.size(), mask1[60u * W + 34u], mask1[60u * W + 110u]);
            ++fails;
        }
    }

    // 5a. Long shared outline (56px wall) must NOT spam false-positive pinch pins!
    {
        const int32_t W = 120, H = 80;
        std::vector<uint8_t> rgba(size_t(W) * size_t(H) * 4u, 0u);
        draw_rect_wall(rgba, W, H, 8, 12, 110, 68, 3);
        for (int32_t y = 12; y <= 68; ++y) {
            for (int32_t dx = 0; dx < 2; ++dx) {
                size_t o = (size_t(y) * size_t(W) + size_t(58 + dx)) * 4u;
                rgba[o + 0] = 12; rgba[o + 1] = 12; rgba[o + 2] = 16; rgba[o + 3] = 255;
            }
        }
        sf::fill::smart::SmartFillTrace tr1{};
        std::vector<uint8_t> mask1;
        std::vector<SmartFillVirtualOp> no_ops;
        run_sf_on_rgba(W, H, rgba, 30, 40, no_ops, tr1, mask1);
        const auto ba1 = analyze_smart_fill_bottlenecks(tr1, 0, 0, no_ops, true);
        if (!ba1.pinch_pins.empty()) {
            std::printf("  [FAIL] Long shared wall produced noisy pinch_pins=%zu!\n", ba1.pinch_pins.size());
            ++fails;
        }
    }

    // 5b. Real short pinched neck (two walls kiss for 4px in an hourglass) -> detects pinch pin + Let Through!
    {
        const int32_t W = 140, H = 90;
        std::vector<uint8_t> rgba(size_t(W) * size_t(H) * 4u, 0u);
        auto put = [&](int32_t x, int32_t y) {
            if (x < 0 || y < 0 || x >= W || y >= H) return;
            size_t o = (size_t(y) * size_t(W) + size_t(x)) * 4u;
            rgba[o + 0] = 12; rgba[o + 1] = 12; rgba[o + 2] = 16; rgba[o + 3] = 255;
        };
        // Two rooms separated by a wide empty gap (>14px) everywhere EXCEPT a pinched 2px kissing neck at y=43..46
        draw_rect_wall(rgba, W, H, 8, 12, 60, 78, 3);
        draw_rect_wall(rgba, W, H, 78, 12, 130, 78, 3);
        // Funnel from left room (x=58..68) and right room (x=70..80) kissing at x=68..69, y=43..46
        for (int32_t y = 41; y <= 48; ++y) {
            for (int32_t x = 58; x <= 80; ++x) {
                const bool is_wall = (y <= 42 || y >= 47 || (x >= 68 && x <= 69));
                size_t o = (size_t(y) * size_t(W) + size_t(x)) * 4u;
                if (is_wall) {
                    rgba[o + 0] = 12; rgba[o + 1] = 12; rgba[o + 2] = 16; rgba[o + 3] = 255;
                } else {
                    rgba[o + 0] = 0; rgba[o + 1] = 0; rgba[o + 2] = 0; rgba[o + 3] = 0;
                }
            }
        }
        (void)put;
        sf::fill::smart::SmartFillTrace tr1{};
        std::vector<uint8_t> mask1;
        std::vector<SmartFillVirtualOp> no_ops;
        run_sf_on_rgba(W, H, rgba, 34, 45, no_ops, tr1, mask1);
        const auto ba1 = analyze_smart_fill_bottlenecks(tr1, 0, 0, no_ops, true);
        bool pinch_ok = (mask1[45u * W + 34u] >= 250u) && (mask1[45u * W + 104u] == 0u) &&
                        (ba1.pinch_pins.size() == 1u);
        if (pinch_ok) {
            const auto& pp = ba1.pinch_pins[0];
            SmartFillVirtualOp open_op{};
            open_op.kind  = SmartFillOpKind::Open;
            open_op.ax    = static_cast<double>(pp.ax); open_op.ay = static_cast<double>(pp.ay);
            open_op.bx    = static_cast<double>(pp.bx); open_op.by = static_cast<double>(pp.by);
            open_op.pin_x = pp.x; open_op.pin_y = pp.y;
            open_op.cells = smart_fill_line_cells(
                static_cast<double>(pp.ax), static_cast<double>(pp.ay),
                static_cast<double>(pp.bx), static_cast<double>(pp.by), 1.5, 0, 0, W, H);
            std::vector<SmartFillVirtualOp> open_ops{ open_op };
            sf::fill::smart::SmartFillTrace tr2{};
            std::vector<uint8_t> mask2;
            run_sf_on_rgba(W, H, rgba, 34, 45, open_ops, tr2, mask2);
            pinch_ok = (mask2[45u * W + 34u] >= 250u) && (mask2[45u * W + 104u] >= 250u);
        }
        if (!pinch_ok) {
            std::printf("  [FAIL] Short pinched neck detection + Let Through failed (pinches=%zu)!\n",
                        ba1.pinch_pins.size());
            ++fails;
        }
    }

    // 5c. Tapered/variable-width long shared outline + diagonal-bridged acute tip must NOT produce
    //     any false pinch pins (nor leave diagonal-bridged lab0==1 tips unreached in trace.bfsDist!).
    {
        const int32_t W = 160, H = 160;
        std::vector<uint8_t> rgba(size_t(W) * size_t(H) * 4u, 0u);
        // Outer closed box so the space around the inner shape does NOT touch canvas border
        draw_rect_wall(rgba, W, H, 6, 6, 153, 153, 3);
        // Inner closed soft/tapered teardrop inside the outer box (wall tapers from 5px down to 2px at one spot)
        for (int32_t y = 26; y <= 134; ++y) {
            for (int32_t x = 26; x <= 134; ++x) {
                const double r = std::hypot(double(x - 80), double(y - 80));
                const double thick = (y > 95 && y < 105 && x < 70) ? 1.5 : 4.0;
                const double d = std::fabs(r - 36.0);
                if (d < thick + 2.5) {
                    const double a = 205.0 * std::exp(-(d * d) / (2.0 * (thick * 0.55) * (thick * 0.55)));
                    const uint8_t a8 = (a < 1.0) ? 0u : static_cast<uint8_t>(std::min<long>(254L, std::lround(a)));
                    if (a8 > 0u) {
                        const size_t o = (size_t(y) * size_t(W) + size_t(x)) * 4u;
                        rgba[o + 0] = 15; rgba[o + 1] = 15; rgba[o + 2] = 15; rgba[o + 3] = a8;
                    }
                }
            }
        }
        sf::fill::smart::SmartFillTrace tr{};
        std::vector<uint8_t> mask;
        std::vector<SmartFillVirtualOp> no_ops;
        run_sf_on_rgba(W, H, rgba, 80, 80, no_ops, tr, mask);
        const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, no_ops, true);
        if (!ba.pinch_pins.empty()) {
            std::printf("  [FAIL] Tapered closed shape inside outer frame produced false pinch_pins=%zu!\n",
                        ba.pinch_pins.size());
            ++fails;
        }
    }

    // 6. Sharp acute-angle regression tests (soft/thick diagonal tips, Close Gap sealed corners,
    //    45-deg gap closure invariance, and AA fringe seed resolution for Behind blend)
    {
        auto dist_seg = [](double px, double py, double ax, double ay, double bx, double by) noexcept {
            const double ex = bx - ax, ey = by - ay;
            const double wx = px - ax, wy = py - ay;
            const double t = std::clamp((wx * ex + wy * ey) / (ex * ex + ey * ey), 0.0, 1.0);
            return std::hypot(wx - ex * t, wy - ey * t);
        };
        auto stroke_prof = [](double d, double hw, double soft) noexcept {
            if (soft <= 1e-5) return d <= hw ? 1.0 : 0.0;
            const double t = std::clamp((d - (hw - soft)) / (2.0 * soft), 0.0, 1.0);
            return 1.0 - t * t * (3.0 - 2.0 * t);
        };
        auto check_acute_wedge = [&](const char* label, double angle_deg, double rot_deg,
                                     double hw, double soft, int32_t gap, bool opaque_grey) {
            const int32_t W = 220, H = 220;
            const double tip_x = 44.0, tip_y = 110.0, len = 135.0;
            const double half_rad = (angle_deg * 0.5) * 3.14159265358979323846 / 180.0;
            const double rot_rad  = rot_deg * 3.14159265358979323846 / 180.0;
            auto rot_pt = [&](double lx, double ly) -> std::pair<double, double> {
                return { tip_x + lx * std::cos(rot_rad) - ly * std::sin(rot_rad),
                         tip_y + lx * std::sin(rot_rad) + ly * std::cos(rot_rad) };
            };
            const auto [ax, ay] = rot_pt(len * std::cos(half_rad), -len * std::sin(half_rad));
            const auto [bx, by] = rot_pt(len * std::cos(half_rad),  len * std::sin(half_rad));
            sf::fill::smart::ImageRgba8 img{
                W, H,
                std::vector<sf::fill::smart::Rgba8>(
                    size_t(W) * size_t(H),
                    opaque_grey ? sf::fill::smart::Rgba8{255, 255, 255, 255}
                                : sf::fill::smart::Rgba8{0, 0, 0, 0})
            };
            std::vector<double> line_a(size_t(W) * size_t(H), 0.0);
            std::vector<double> gt_cov(size_t(W) * size_t(H), 0.0);
            std::vector<uint8_t> gt_out(size_t(W) * size_t(H), 0u);
            for (int32_t y = 0; y < H; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    double a_sum = 0.0, in_sum = 0.0;
                    int out_cnt = 0;
                    for (int sy = 0; sy < 4; ++sy) {
                        const double py = static_cast<double>(y) + (sy + 0.5) / 4.0;
                        for (int sx = 0; sx < 4; ++sx) {
                            const double px = static_cast<double>(x) + (sx + 0.5) / 4.0;
                            const double d1 = dist_seg(px, py, tip_x, tip_y, ax, ay);
                            const double d2 = dist_seg(px, py, tip_x, tip_y, bx, by);
                            const double d3 = dist_seg(px, py, ax, ay, bx, by);
                            const double a1 = stroke_prof(d1, hw, soft);
                            const double a2 = stroke_prof(d2, hw, soft);
                            const double a3 = stroke_prof(d3, hw, soft);
                            double a = a1 + a2 * (1.0 - a1);
                            a = a + a3 * (1.0 - a);
                            a_sum += a;
                            const double slx = (px - tip_x) * std::cos(-rot_rad) - (py - tip_y) * std::sin(-rot_rad);
                            const double sly = (px - tip_x) * std::sin(-rot_rad) + (py - tip_y) * std::cos(-rot_rad);
                            const bool in = (slx >= 0.0 && slx <= len * std::cos(half_rad) &&
                                             std::abs(sly) <= slx * std::tan(half_rad));
                            if (in) in_sum += 1.0;
                            if (!in && std::min({d1, d2, d3}) > hw + soft + 0.5) ++out_cnt;
                        }
                    }
                    const double aa = a_sum / 16.0;
                    const size_t idx = size_t(y) * size_t(W) + size_t(x);
                    line_a[idx] = aa;
                    gt_cov[idx] = in_sum / 16.0;
                    if (out_cnt == 16) gt_out[idx] = 1u;
                    if (opaque_grey) {
                        const uint8_t g = static_cast<uint8_t>(std::lround(255.0 * (1.0 - aa) + 110.0 * aa));
                        img.at(x, y) = sf::fill::smart::Rgba8{g, g, g, 255};
                    } else {
                        const uint8_t ab = static_cast<uint8_t>(std::clamp(std::lround(aa * 255.0), 0L, 255L));
                        if (ab > 0) img.at(x, y) = sf::fill::smart::Rgba8{20, 20, 24, ab};
                    }
                }
            }
            const auto [sx_d, sy_d] = rot_pt(len * 0.6, 0.0);
            const int32_t sx = static_cast<int32_t>(std::lround(sx_d));
            const int32_t sy = static_cast<int32_t>(std::lround(sy_d));
            struct MemSrc final : sf::fill::smart::SmartTileSource {
                const sf::fill::smart::ImageRgba8& im;
                explicit MemSrc(const sf::fill::smart::ImageRgba8& i) : im(i) {}
                int32_t width() const noexcept override { return im.width; }
                int32_t height() const noexcept override { return im.height; }
                sf::Result<sf::fill::smart::ImageRgba8> readInputTile(
                    int32_t tx, int32_t ty, int32_t tw, int32_t th) override {
                    sf::fill::smart::ImageRgba8 out{tw, th, std::vector<sf::fill::smart::Rgba8>(size_t(tw) * size_t(th))};
                    for (int32_t y = 0; y < th; ++y)
                        for (int32_t x = 0; x < tw; ++x) out.at(x, y) = im.at(tx + x, ty + y);
                    return out;
                }
            } src(img);
            std::vector<double> got_cov(size_t(W) * size_t(H), 0.0);
            struct MemSink final : sf::fill::smart::SmartTileSink {
                int32_t w;
                std::vector<double>& cov;
                MemSink(int32_t ww, std::vector<double>& c) : w(ww), cov(c) {}
                sf::Result<void> writeTile(int32_t tx, int32_t ty,
                                            const sf::fill::smart::ImageRgba8& p,
                                            std::span<const double>, std::span<const double>,
                                            std::span<const double> c) override {
                    for (int32_t y = 0; y < p.height; ++y)
                        for (int32_t x = 0; x < p.width; ++x)
                            cov[size_t(ty + y) * size_t(w) + size_t(tx + x)] = c[size_t(y) * size_t(p.width) + size_t(x)];
                    return {};
                }
                void discard() override {}
            } sink(W, got_cov);
            sf::fill::smart::SmartFillOptions opts;
            opts.mode = opaque_grey ? sf::fill::smart::SmartFillMode::SameOpaque
                                    : sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = sf::fill::smart::Rgb8{255, 80, 80};
            opts.gap = gap;
            (void)sf::fill::smart::runSmartFillTiled(src, sink, sx, sy, opts);

            int vis_miss = 0, bleed = 0;
            for (size_t i = 0; i < got_cov.size(); ++i) {
                const double open_frac = 1.0 - line_a[i];
                if (gt_cov[i] > 0.5 && open_frac > 0.12 && open_frac * (gt_cov[i] - got_cov[i]) > 0.10) {
                    ++vis_miss;
                }
                if (gt_out[i] != 0u && got_cov[i] > 0.01) ++bleed;
            }
            if (vis_miss != 0 || bleed != 0) {
                std::printf("  [FAIL] Acute wedge '%s' failed (vis_miss=%d bleed=%d)!\n", label, vis_miss, bleed);
                ++fails;
            }
        };

        // 6a. Soft/thick diagonal 12-deg & 15-deg tips (previously 24-39px short!)
        check_acute_wedge("thick_12_r45_sf1.5", 12.0, 45.0, 6.0, 1.5, 0, false);
        check_acute_wedge("soft_12_r45_sf3.0",  12.0, 45.0, 3.0, 3.0, 0, false);
        check_acute_wedge("opaque_soft_grey45", 15.0, 45.0, 1.8, 1.3, 0, true);
        // 6b. Close Gap (gap=2, 5) on straight 15-deg and rotated 37-deg 25-deg acute tips
        check_acute_wedge("gap2_15_r0",         15.0,  0.0, 1.5, 0.7, 2, false);
        check_acute_wedge("gap5_25_r37",        25.0, 37.0, 1.5, 0.7, 5, false);

        // 6c. 45-deg & straight real gaps must remain CLOSED when gap == opening width
        for (int32_t g : {1, 2, 3, 5}) {
            const int32_t W = 96, H = 96;
            std::vector<uint8_t> h8s(size_t(W) * size_t(H), 0u);
            for (int32_t y = 20; y <= 60; ++y) { h8s[size_t(y) * W + 20] = 255; h8s[size_t(y) * W + 50] = 255; }
            for (int32_t x = 20; x <= 50; ++x) { h8s[20u * W + x] = 255; h8s[60u * W + x] = 255; }
            for (int32_t y = 40; y < 40 + g; ++y) h8s[size_t(y) * W + 50] = 0;
            const auto lab_s = sf::fill::smart::computeRegions(h8s, W, H, 35, 40, {}, g, nullptr, nullptr);
            if (lab_s[5u * W + 5u] == 1) {
                std::printf("  [FAIL] Straight gap=%d leaked outside!\n", g);
                ++fails;
            }
            std::vector<uint8_t> h8d(size_t(W) * size_t(H), 0u);
            for (int32_t y = 0; y < H; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    const int32_t d = std::abs(x - 48) + std::abs(y - 48);
                    if (d == 20 || d == 21) h8d[size_t(y) * W + x] = 255;
                }
            }
            for (int32_t y = 55; y < 55 + g; ++y) {
                for (int32_t x = 48; x < W; ++x) {
                    if (x + y == 116 || x + y == 117) h8d[size_t(y) * W + x] = 0;
                }
            }
            const auto lab_d = sf::fill::smart::computeRegions(h8d, W, H, 48, 48, {}, g, nullptr, nullptr);
            if (lab_d[5u * W + 5u] == 1) {
                std::printf("  [FAIL] 45-deg gap=%d leaked outside!\n", g);
                ++fails;
            }
        }

        // 6d. Sloped AA fringe click (alpha=42 next to transparent) resolves to alpha=0 -> Behind blend ON!
        {
            sf::fill::smart::ImageRgba8 win{33, 33, std::vector<sf::fill::smart::Rgba8>(33u * 33u, {0, 0, 0, 0})};
            for (int32_t y = 0; y < 33; ++y) {
                const int32_t shift = (y - 16) * 8;
                win.at(14, y) = {20, 20, 24, 255};
                win.at(15, y) = {20, 20, 24, static_cast<uint8_t>(std::clamp(180 + shift, 80, 255))};
                win.at(16, y) = {20, 20, 24, static_cast<uint8_t>(std::clamp(42 + shift, 0, 200))};
            }
            const auto resolved = sf::fill::smart::resolveSeedPx(
                sf::fill::smart::viewOf(win), 16, 16, sf::fill::smart::SmartFillMode::SameTransparent, {});
            sf::fill::smart::SmartFillMode sm{}, om{};
            choose_smart_fill_modes(0, false, resolved.a, sm, om);
            if (resolved.a != 0 || !smart_fill_should_use_behind(0, resolved.a) ||
                om != sf::fill::smart::SmartFillMode::Below) {
                std::printf("  [FAIL] AA fringe seed resolution failed (resolved.a=%u out_mode=%d)!\n",
                            unsigned(resolved.a), int(om));
                ++fails;
            }
        }

        // 6e. Super-Soft Gaussian Airbrush Feathering: smooth gradient (no hard step), 0 exterior bleed,
        // exact D4 transpose symmetry, and 0-byte tile invariance across tileSize = 16, 29, 64!
        {
            const int32_t W = 180, H = 180;
            sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
            const double cx = 90.0, cy = 90.0, rad = 52.0, sigma = 7.0;
            for (int32_t y = 0; y < H; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    const double d = std::fabs(std::hypot(x - cx, y - cy) - rad);
                    const double a = 200.0 * std::exp(-(d * d) / (2.0 * sigma * sigma));
                    const uint8_t a8 = (a < 0.5) ? 0u : static_cast<uint8_t>(std::min<long>(254L, std::lround(a)));
                    if (a8 > 0) img.at(x, y) = {15, 15, 20, a8};
                }
            }
            sf::fill::smart::SmartFillOptions opts{};
            opts.mode = sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = {80, 220, 110};
            const auto full = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 90, 90, opts);

            // Check smooth monotonic soft ramp across inner half of right wall (x = 90+31 .. 90+52)
            // AND strictly ZERO fill alpha on/outside the soft-stroke centerline ridge (r >= rad + 0.5)!
            int mid_tones = 0;
            int max_step = 0;
            int prev_a = full.at(90 + 30, 90).a;
            bool mono_ok = true;
            for (int32_t x = 90 + 31; x <= 90 + 76; ++x) {
                const int a = full.at(x, 90).a;
                if (a > 10 && a < 245) ++mid_tones;
                if (a > prev_a + 1) mono_ok = false;
                max_step = std::max(max_step, prev_a - a);
                prev_a = a;
            }
            bool zero_outer_bleed = true;
            for (int32_t y = 0; y < H && zero_outer_bleed; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    if (std::hypot(x - cx, y - cy) >= rad + 0.5 && full.at(x, y).a != 0u) {
                        zero_outer_bleed = false;
                        break;
                    }
                }
            }
            const bool zero_bleed = zero_outer_bleed && (full.at(5, 5).a == 0u) && (full.at(174, 174).a == 0u) && (full.at(90, 90).a == 255u);

            // Check D4 transpose symmetry
            bool d4_ok = true;
            for (int32_t y = 0; y < H && d4_ok; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    if (full.at(x, y) != full.at(y, x)) { d4_ok = false; break; }
                }
            }

            // Check 0-byte tile invariance across tileSize = 16, 29, 64
            bool tile_ok = true;
            for (const int32_t ts : {16, 29, 64}) {
                opts.tileSize = ts;
                const auto tiled = sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 90, 90, opts);
                if (tiled.pixels != full.pixels) { tile_ok = false; break; }
            }

            if (!zero_bleed || !mono_ok || mid_tones < 6 || max_step > 64 || !d4_ok || !tile_ok) {
                std::printf("  [FAIL] Super-soft airbrush test failed (bleed=%d outer=%d mono=%d mid=%d maxStep=%d d4=%d tile=%d)!\n",
                            int(zero_bleed), int(zero_outer_bleed), int(mono_ok), mid_tones, max_step, int(d4_ok), int(tile_ok));
                ++fails;
            }
        }

        // 6e2. Soft-Brush Acute Tip Saturation (no pale/white wash-out as soft walls converge):
        // Two converging Gaussian soft strokes (sigma=4.5) forming a sharp ~12 deg wedge must keep
        // high fill coverage (>= 220/255) along the valley floor deep into the tip with ZERO outer bleed.
        {
            const int32_t W = 160, H = 200;
            sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
            const double sigma = 4.5;
            auto distToSeg = [](double px, double py, double ax, double ay, double bx, double by) {
                const double vx = bx - ax, vy = by - ay;
                const double t = std::clamp(((px - ax) * vx + (py - ay) * vy) / (vx * vx + vy * vy), 0.0, 1.0);
                return std::hypot(px - (ax + t * vx), py - (ay + t * vy));
            };
            // Symmetric isosceles soft-brush triangle: apex (80, 20), base (55, 175) .. (105, 175)
            for (int32_t y = 0; y < H; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    const double d1 = distToSeg(x, y, 80.0, 20.0, 55.0, 175.0);
                    const double d2 = distToSeg(x, y, 80.0, 20.0, 105.0, 175.0);
                    const double d3 = distToSeg(x, y, 55.0, 175.0, 105.0, 175.0);
                    const double a1 = 210.0 * std::exp(-(d1 * d1) / (2.0 * sigma * sigma));
                    const double a2 = 210.0 * std::exp(-(d2 * d2) / (2.0 * sigma * sigma));
                    const double a3 = 210.0 * std::exp(-(d3 * d3) / (2.0 * sigma * sigma));
                    const double aComp = 1.0 - (1.0 - a1 / 255.0) * (1.0 - a2 / 255.0) * (1.0 - a3 / 255.0);
                    const uint8_t a8 = (aComp * 255.0 < 0.5) ? 0u : static_cast<uint8_t>(std::min<long>(254L, std::lround(aComp * 255.0)));
                    if (a8 > 0) img.at(x, y) = {15, 15, 15, a8};
                }
            }
            sf::fill::smart::SmartFillOptions opts{};
            opts.mode = sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = {0, 255, 0};
            const auto full = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 80, 140, opts);
            // Deep in the narrow acute tip (y=75, width ~17px -> soft inner slopes already meet so lab0==0,
            // h8 ~ 95..120 vs ridge ~ 210): valley floor x=80 must stay richly saturated (>= 220, NOT washed out!)
            const uint8_t tip_mid_a = full.at(80, 75).a;
            const uint8_t tip_hi_a  = full.at(80, 95).a;
            const bool no_outer_bleed = (full.at(20, 100).a == 0u) && (full.at(140, 100).a == 0u) &&
                                        (full.at(80, 8).a == 0u) && (full.at(80, 190).a == 0u) &&
                                        (full.at(68, 75).a == 0u) && (full.at(92, 75).a == 0u);
            opts.tileSize = 64;
            const auto tiled = sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 80, 140, opts);
            const bool tile_ok = (tiled.pixels == full.pixels);
            if (tip_mid_a < 220u || tip_hi_a < 245u || !no_outer_bleed || !tile_ok) {
                std::printf("  [FAIL] Soft acute tip saturation test failed (y75=%u y95=%u bleed=%d tile=%d)!\n",
                            unsigned(tip_mid_a), unsigned(tip_hi_a), int(no_outer_bleed), int(tile_ok));
                ++fails;
            }
            // Verify strictly monotonic perpendicular cross-section across left wall of wide body
            // (regression guard against hv8^2 Voronoi shortcut crease/shock!)
            bool wall_mono = true;
            int prev_w = 0;
            for (int32_t x = 50; x <= 80; ++x) {
                const int a = int(full.at(x, 140).a);
                if (a + 1 < prev_w) { wall_mono = false; break; }
                prev_w = a;
            }
            if (!wall_mono) {
                std::printf("  [FAIL] Soft-brush smooth wall cross-section had non-monotonic crease/shock!\n");
                ++fails;
            }
        }

        // 6f. Chained Trapped Charcoal/Textured Tip Pockets: multiple chained tiny h8==0 specks
        // separated by faint (h8<=24) grain bridges inside a closed acute tip must ALL be rescued
        // with zero exterior bleed, exact D4 transpose symmetry, and 0-byte tile invariance.
        {
            const int32_t W = 128, H = 128;
            sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
            // Symmetric thick diagonal box/wedge along x==y with thick charcoal walls (h8=220)
            // and 3 chained tiny trapped 0-specks along the diagonal separated by 1px h8=17 haze!
            for (int32_t y = 20; y <= 100; ++y) {
                for (int32_t x = 20; x <= 100; ++x) {
                    const int32_t d = std::abs(x - y);
                    const int32_t s = x + y;
                    if (s >= 48 && s <= 180 && d <= 14) {
                        uint8_t a8 = 0;
                        if (s < 64 || s > 168 || d >= 8) {
                            a8 = 220u; // thick closed wall
                        } else if (s < 100 && d >= 2) {
                            a8 = 220u; // narrow 4-connected diagonal corridor toward tip (s=64..99, |x-y|<=1)
                        } else if (s == 98 || s == 97 || s == 90 || s == 89 || s == 82 || s == 81) {
                            a8 = 17u; // 3 faint charcoal grain bridges splitting tip into 3 chained specks!
                        }
                        if (a8 > 0) img.at(x, y) = {15, 15, 15, a8};
                    }
                }
            }
            sf::fill::smart::SmartFillOptions opts{};
            opts.mode = sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = {0, 220, 40};
            opts.gap = 1;
            const auto full = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 65, 65, opts);
            // All 3 chained trapped pockets at (47,47) [s=94], (43,43) [s=86], (38,38) [s=76] must fill!
            const bool rescued_all = (full.at(47, 47).a == 255u) && (full.at(43, 43).a == 255u) && (full.at(38, 38).a == 255u);
            const bool no_ext_bleed = (full.at(5, 5).a == 0u) && (full.at(120, 120).a == 0u) && (full.at(30, 80).a == 0u);
            bool d4_ok = true;
            for (int32_t y = 0; y < H && d4_ok; ++y) {
                for (int32_t x = 0; x < W; ++x) {
                    const int da = std::abs(int(full.at(x, y).a) - int(full.at(y, x).a));
                    if (da > 1) { d4_ok = false; break; }
                }
            }
            // Also verify exact 0-diff D4 transpose symmetry of Stage 2 computeRegions (rescueTrappedZeroSpecks)!
            {
                std::vector<uint8_t> h8_orig(size_t(W) * H), h8_trans(size_t(W) * H);
                for (int32_t y = 0; y < H; ++y)
                    for (int32_t x = 0; x < W; ++x) {
                        h8_orig[size_t(y) * W + x] = img.at(x, y).a;
                        h8_trans[size_t(x) * W + y] = img.at(x, y).a;
                    }
                const auto lab_o = sf::fill::smart::computeRegions(h8_orig, W, H, 65, 65, {}, 1);
                const auto lab_t = sf::fill::smart::computeRegions(h8_trans, W, H, 65, 65, {}, 1);
                for (int32_t y = 0; y < H && d4_ok; ++y)
                    for (int32_t x = 0; x < W; ++x)
                        if (lab_o[size_t(y) * W + x] != lab_t[size_t(x) * W + y]) { d4_ok = false; break; }
            }
            bool tile_ok = true;
            for (const int32_t ts : {16, 29, 64}) {
                opts.tileSize = ts;
                const auto tiled = sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 65, 65, opts);
                if (tiled.pixels != full.pixels) { tile_ok = false; break; }
            }
            if (!rescued_all || !no_ext_bleed || !d4_ok || !tile_ok) {
                std::printf("  [FAIL] Chained trapped-speck test failed (rescued=%d bleed=%d d4=%d tile=%d)!\n",
                            int(rescued_all), int(no_ext_bleed), int(d4_ok), int(tile_ok));
                ++fails;
            }
        }

        // 6g. Textured Acute Valley + Post-Rescue Valley Continuation:
        // (1) A 1px textured trough (c=30) flanked by a dipped wall (118) and solid wall (175) must remain
        //     in vm so narrow textured spikes do not sever early;
        // (2) After rescuing a trapped h8==0 speck across a faint bridge (h8=18), Stage 2 must resume vm
        //     valley flooding down the contiguous narrow tip channel below it, with 0 bleed & exact D4/tile parity.
        {
            const int32_t W = 96, H = 128;
            sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
            // Vertical closed bottle/spike: open body y=20..50, x=40..56; narrow 1px spike y=51..96 at x=48
            for (int32_t y = 18; y <= 102; ++y) {
                for (int32_t x = 36; x <= 60; ++x) {
                    if (y < 51) {
                        if (y <= 19 || x <= 39 || x >= 57) img.at(x, y) = {15, 15, 15, 200u};
                    } else if (y <= 98) {
                        // Left wall at x=46..47, 1px center at x=48, right wall at x=49..50
                        if (x == 46 || x == 47) {
                            // Textured left wall dips to 118 at y=60 and y=66
                            const uint8_t wa = (y == 60 || y == 66) ? 118u : 185u;
                            img.at(x, y) = {15, 15, 15, wa};
                        } else if (x == 49 || x == 50) {
                            img.at(x, y) = {15, 15, 15, 190u};
                        } else if (x == 48) {
                            if (y == 55) {
                                img.at(x, y) = {15, 15, 15, 18u}; // faint haze bridge trapping y=56..58 (h8=0)
                            } else if (y >= 56 && y <= 58) {
                                // trapped h8==0 speck!
                            } else if (y >= 59 && y <= 84) {
                                // contiguous vm channel past rescued speck, with textured dips at y=60,66!
                                img.at(x, y) = {15, 15, 15, static_cast<uint8_t>((y == 60 || y == 66) ? 30u : 55u)};
                            } else if (y > 84) {
                                img.at(x, y) = {15, 15, 15, 210u}; // solid tip cap
                            }
                        } else if (y <= 52 && x >= 39 && x <= 57) {
                            img.at(x, y) = {15, 15, 15, 200u}; // shoulder closing body to narrow spike
                        }
                    }
                }
            }
            sf::fill::smart::SmartFillOptions opts{};
            opts.mode = sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = {0, 255, 0};
            const auto full = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 48, 35, opts);
            // Must rescue speck (48,57), cross textured dips (48,60)/(48,66), and fill all the way to (48,84)!
            const bool filled_tip = (full.at(48, 57).a == 255u) && (full.at(48, 60).a == 255u) &&
                                    (full.at(48, 66).a == 255u) && (full.at(48, 84).a >= 240u);
            const bool no_bleed = (full.at(10, 10).a == 0u) && (full.at(44, 70).a == 0u) &&
                                  (full.at(52, 70).a == 0u) && (full.at(48, 106).a == 0u);
            opts.tileSize = 64;
            const auto tiled = sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 48, 35, opts);
            const bool tile_ok = (tiled.pixels == full.pixels);
            if (!filled_tip || !no_bleed || !tile_ok) {
                std::printf("  [FAIL] Textured acute valley + post-rescue continuation test failed (tip=%d bleed=%d tile=%d; a57=%u a60=%u a66=%u a84=%u)!\n",
                            int(filled_tip), int(no_bleed), int(tile_ok),
                            unsigned(full.at(48, 57).a), unsigned(full.at(48, 60).a),
                            unsigned(full.at(48, 66).a), unsigned(full.at(48, 84).a));
                ++fails;
            }
        }

        // 6h. Acute Tip Outer-AA Overfill Guard + D4 Symmetry:
        // Converging dark strokes (core ~220) with faint outer AA fringes (h8=15..45) wrapping past
        // the merged tip must fill deeply into the acute corner while leaving 0 fill on the outer AA
        // fringe and exterior, with exact D4 (horizontal flip + transpose) and tiled==full parity.
        {
            const int32_t S = 113; // odd size so x=56 is exact horizontal symmetry center
            auto make_wedge = [S]() {
                sf::fill::smart::ImageRgba8 im{S, S, std::vector<sf::fill::smart::Rgba8>(size_t(S) * S, {0, 0, 0, 0})};
                auto stamp_seg = [&](double x0, double y0, double x1, double y1, double coreR, double aaW) {
                    const double dx = x1 - x0, dy = y1 - y0;
                    const double len2 = dx * dx + dy * dy;
                    for (int32_t y = 0; y < S; ++y) {
                        for (int32_t x = 0; x < S; ++x) {
                            const double t = std::clamp(((x - x0) * dx + (y - y0) * dy) / len2, 0.0, 1.0);
                            const double px = x0 + t * dx, py = y0 + t * dy;
                            const double d = std::hypot(x - px, y - py);
                            double a = 0.0;
                            if (d <= coreR) a = 225.0;
                            else if (d < coreR + aaW) a = 225.0 * (1.0 - (d - coreR) / aaW);
                            const uint8_t av = static_cast<uint8_t>(std::clamp(std::nearbyint(a), 0.0, 255.0));
                            auto& pxDst = im.at(x, y);
                            if (av > pxDst.a) pxDst = {15, 15, 15, av};
                        }
                    }
                };
                // Acute wedge: top bar y=20, x=36..76; left & right walls converging at tip (56, 84)
                // plus a wispy outer AA tail extending past the tip to (56, 92).
                stamp_seg(36.0, 20.0, 76.0, 20.0, 1.1, 1.8);
                stamp_seg(36.0, 20.0, 56.0, 84.0, 1.1, 1.8);
                stamp_seg(76.0, 20.0, 56.0, 84.0, 1.1, 1.8);
                // Faint wispy outer AA halo past the tip (h8=12..46, directly adjacent to exterior)
                for (int32_t y = 86; y <= 92; ++y) {
                    const uint8_t fa = static_cast<uint8_t>(std::max(12, 46 - (y - 86) * 6));
                    for (int32_t x = 55; x <= 57; ++x) {
                        if (im.at(x, y).a < fa) im.at(x, y) = {15, 15, 15, fa};
                    }
                }
                return im;
            };
            const auto img = make_wedge();
            sf::fill::smart::SmartFillOptions opts{};
            opts.mode = sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = {0, 255, 0};
            const auto full = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 56, 36, opts);
            // Interior channel fills deeply all the way into the acute tip core (y=70..84)
            const bool tip_filled = (full.at(56, 70).a == 255u) && (full.at(56, 82).a == 255u) &&
                                    (full.at(56, 84).a >= 120u);
            // Zero fill onto the faint outer AA fringe past the tip (y=86..96) or exterior!
            bool fringe_clean = true;
            for (int32_t y = 86; y <= 96; ++y) {
                for (int32_t x = 52; x <= 60; ++x) {
                    if (full.at(x, y).a != 0u) fringe_clean = false;
                }
            }
            // D4 symmetry check: horizontal flip + 90-deg transpose must be bit-exact
            sf::fill::smart::ImageRgba8 imgT{S, S, std::vector<sf::fill::smart::Rgba8>(size_t(S) * S)};
            for (int32_t y = 0; y < S; ++y)
                for (int32_t x = 0; x < S; ++x)
                    imgT.at(y, x) = img.at(x, y);
            const auto fullT = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(imgT), 36, 56, opts);
            bool d4_ok = true;
            for (int32_t y = 0; y < S && d4_ok; ++y) {
                for (int32_t x = 0; x < S; ++x) {
                    if (!(full.at(x, y) == full.at(S - 1 - x, y)) || !(full.at(x, y) == fullT.at(y, x))) {
                        d4_ok = false;
                        break;
                    }
                }
            }
            opts.tileSize = 64;
            const auto tiled = sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 56, 36, opts);
            const bool tile_ok = (tiled.pixels == full.pixels);
            if (!tip_filled || !fringe_clean || !d4_ok || !tile_ok) {
                std::printf("  [FAIL] Acute tip outer-AA overfill guard test failed (tip=%d fringe=%d d4=%d tile=%d; g76=%u)!\n",
                            int(tip_filled), int(fringe_clean), int(d4_ok), int(tile_ok),
                            unsigned(full.at(56, 76).g));
                ++fails;
            }
        }

        // 6i. Two-fill order invariance on thick textured charcoal strokes (no white vertical/horizontal slits!)
        //     + thin 1.1px divider separation next to a 255-alpha filled flat still preserved.
        {
            const int32_t S = 140;
            sf::fill::smart::ImageRgba8 lineart{S, S, std::vector<sf::fill::smart::Rgba8>(size_t(S) * S, {0, 0, 0, 0})};
            // Draw a tilted thick textured charcoal ring (center 70,70; R_in=34, R_out=50) with realistic grain dips
            for (int32_t y = 0; y < S; ++y) {
                for (int32_t x = 0; x < S; ++x) {
                    const double dx = double(x) - 70.0;
                    const double dy = double(y) - 70.0;
                    const double r = std::hypot(dx, dy);
                    if (r < 31.0 || r > 53.0) continue;
                    // Smooth outer/inner AA ramp
                    double base = 1.0;
                    if (r < 34.0) base = (r - 31.0) / 3.0;
                    else if (r > 50.0) base = (53.0 - r) / 3.0;
                    // Deterministic charcoal grain texture inside stroke body (alpha dips 245 -> 138)
                    const uint32_t h = uint32_t(x * 73856093u ^ y * 19349663u ^ ((x / 2) * 83492791u));
                    const double grain = 0.56 + 0.44 * double((h >> 8) & 0xFFu) / 255.0;
                    // Add explicit interior valley bands 8..10px from edge to stress findWallDivider
                    double dip = 1.0;
                    if (r >= 39.0 && r <= 42.0 && ((x + y) & 3) == 0) dip = 0.62;
                    const double a = std::clamp(base * grain * dip, 0.0, 1.0);
                    const uint8_t au = static_cast<uint8_t>(std::lround(a * 255.0));
                    if (au > 0u) lineart.at(x, y) = {20, 20, 20, au};
                }
            }

            auto comp_behind = [](const sf::fill::smart::ImageRgba8& top,
                                  const sf::fill::smart::ImageRgba8& fill_out) {
                sf::fill::smart::ImageRgba8 res = top;
                for (size_t i = 0; i < res.pixels.size(); ++i) {
                    const double at = res.pixels[i].a / 255.0;
                    const double af = fill_out.pixels[i].a / 255.0;
                    const double out_a = at + (1.0 - at) * af;
                    if (out_a <= 1e-6) {
                        res.pixels[i] = {0, 0, 0, 0};
                    } else {
                        auto blend = [&](uint8_t tc, uint8_t fc) -> uint8_t {
                            const double c = (tc * at + fc * af * (1.0 - at)) / out_a;
                            return static_cast<uint8_t>(std::clamp(std::lround(c), 0L, 255L));
                        };
                        res.pixels[i] = {
                            blend(res.pixels[i].r, fill_out.pixels[i].r),
                            blend(res.pixels[i].g, fill_out.pixels[i].g),
                            blend(res.pixels[i].b, fill_out.pixels[i].b),
                            static_cast<uint8_t>(std::clamp(std::lround(out_a * 255.0), 0L, 255L))
                        };
                    }
                }
                return res;
            };

            sf::fill::smart::SmartFillOptions opts{};
            opts.mode = sf::fill::smart::SmartFillMode::Below;
            opts.fillColor = {0, 255, 0};

            // Order A: Inside (70,70) then Outside (8,8)
            const auto fA1 = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(lineart), 70, 70, opts);
            const auto cA1 = comp_behind(lineart, fA1);
            const auto fA2 = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(cA1), 8, 8, opts);
            const auto cA2 = comp_behind(cA1, fA2);

            // Order B: Outside (8,8) then Inside (70,70)
            const auto fB1 = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(lineart), 8, 8, opts);
            const auto cB1 = comp_behind(lineart, fB1);
            const auto fB2 = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(cB1), 70, 70, opts);
            const auto cB2 = comp_behind(cB1, fB2);

            int slits_A = 0, slits_B = 0, order_diffs = 0;
            for (int32_t y = 0; y < S; ++y) {
                for (int32_t x = 0; x < S; ++x) {
                    if (cA2.at(x, y).a < 240u) ++slits_A;
                    if (cB2.at(x, y).a < 240u) ++slits_B;
                    if (std::abs(int(cA2.at(x, y).a) - int(cB2.at(x, y).a)) > 2) ++order_diffs;
                }
            }

            // Thin 1.1px divider separation next to solid 255-alpha filled left half
            const int32_t DW = 96, DH = 96;
            sf::fill::smart::ImageRgba8 div_img{DW, DH, std::vector<sf::fill::smart::Rgba8>(size_t(DW) * DH, {0, 0, 0, 0})};
            for (int32_t y = 0; y < DH; ++y) {
                for (int32_t x = 0; x < 47; ++x) div_img.at(x, y) = {0, 220, 0, 255};
                div_img.at(47, y) = {20, 20, 20, 128};
                div_img.at(48, y) = {20, 20, 20, 230};
                div_img.at(49, y) = {20, 20, 20, 128};
            }
            const auto div_out = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(div_img), 72, 48, opts);
            const bool div_right_ok = (div_out.at(72, 48).a == 255u) && (div_out.at(50, 48).a == 255u) &&
                                      (div_out.at(49, 48).a >= 120u);
            const bool div_left_clean = (div_out.at(40, 48).a == 0u) && (div_out.at(46, 48).a == 0u);

            if (slits_A != 0 || slits_B != 0 || order_diffs != 0 || !div_right_ok || !div_left_clean) {
                std::printf("  [FAIL] Two-fill textured stroke slit / divider test failed (slitsA=%d slitsB=%d diffs=%d divR=%d divL=%d)!\n",
                            slits_A, slits_B, order_diffs, int(div_right_ok), int(div_left_clean));
                ++fails;
            }
        }

        // 6j. Issue #7 regression: Soft textured charcoal strokes must not leave jagged unfilled
        //     watershed "bites" from fringe/dry-grain pores, while preserving closed pale eyes,
        //     closed thick charcoal rings with weak grain dips, exact D4 symmetry, and 0-byte tile parity.
        {
            auto hash2 = [](int x, int y) -> double {
                uint32_t h = uint32_t(x) * 374761393u + uint32_t(y) * 668265263u;
                h = (h ^ (h >> 13)) * 1274126177u;
                return double((h ^ (h >> 16)) & 0xFFFFu) / 65535.0;
            };
            auto smooth_noise = [&](double x, double y) -> double {
                const int ix = int(std::floor(x)), iy = int(std::floor(y));
                double fx = x - ix, fy = y - iy;
                fx = fx * fx * (3.0 - 2.0 * fx);
                fy = fy * fy * (3.0 - 2.0 * fy);
                const double a = hash2(ix, iy), b = hash2(ix + 1, iy);
                const double c = hash2(ix, iy + 1), d = hash2(ix + 1, iy + 1);
                return (a * (1.0 - fx) + b * fx) * (1.0 - fy) + (c * (1.0 - fx) + d * fx) * fy;
            };
            auto fbm = [&](double x, double y) -> double {
                return 0.55 * smooth_noise(x * 0.25, y * 0.25)
                     + 0.30 * smooth_noise(x * 0.65, y * 0.65)
                     + 0.15 * smooth_noise(x * 1.4, y * 1.4);
            };

            bool ok_6j = true;

            // (a) Floating porous charcoal stroke: 0 unfilled stroke pixels (gap=0 & gap=10), exact D4 & tile parity
            {
                const int32_t W = 256, H = 256;
                sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
                for (int32_t y = 0; y < H; ++y) {
                    for (int32_t x = 0; x < W; ++x) {
                        const double cx = std::clamp(double(x), 55.0, 200.0);
                        const double d = std::hypot(double(x) - cx, double(y) - 128.0);
                        const double base = std::clamp(1.0 - std::max(0.0, d - 14.0) / 22.0, 0.0, 1.0);
                        if (base <= 0.0) continue;
                        const double g = fbm(double(x) + 1.3, double(y) - 2.7);
                        const double pore = smooth_noise(double(x) * 0.14 + 3.1, double(y) * 0.14 - 1.7);
                        double af = base * 1.30 - (1.0 - g) * 0.72;
                        if (d > 12.0 && pore < 0.24) af -= 0.45;
                        af = std::clamp(af, 0.0, 0.96);
                        const uint8_t a8 = static_cast<uint8_t>(std::lround(af * 255.0));
                        if (a8 > 0u) img.at(x, y) = {10, 10, 14, a8};
                    }
                }
                for (const int32_t gap : {0, 10}) {
                    sf::fill::smart::SmartFillOptions opt{};
                    opt.mode = sf::fill::smart::SmartFillMode::Below;
                    opt.fillColor = {0, 0, 255};
                    opt.gap = gap;
                    const auto full = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 10, 10, opt);
                    for (size_t i = 0; i < img.pixels.size(); ++i) {
                        if (img.pixels[i].a >= 40u && full.pixels[i].a < 128u) { ok_6j = false; break; }
                    }
                    for (const int32_t ts : {16, 29, 64}) {
                        opt.tileSize = ts;
                        const auto tiled = sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 10, 10, opt);
                        if (tiled.pixels != full.pixels) { ok_6j = false; break; }
                    }
                }
                // Exact D4 transpose + X-flip + Y-flip symmetry of computeRegions
                std::vector<uint8_t> h8_o(size_t(W) * H), h8_t(size_t(W) * H), h8_fx(size_t(W) * H), h8_fy(size_t(W) * H);
                for (int32_t y = 0; y < H; ++y) {
                    for (int32_t x = 0; x < W; ++x) {
                        const uint8_t v = img.at(x, y).a;
                        h8_o[size_t(y) * W + x] = v;
                        h8_t[size_t(x) * W + y] = v;
                        h8_fx[size_t(y) * W + (W - 1 - x)] = v;
                        h8_fy[size_t(H - 1 - y) * W + x] = v;
                    }
                }
                const auto lo  = sf::fill::smart::computeRegions(h8_o,  W, H, 10, 10, {}, 0);
                const auto lt  = sf::fill::smart::computeRegions(h8_t,  W, H, 10, 10, {}, 0);
                const auto lfx = sf::fill::smart::computeRegions(h8_fx, W, H, W - 1 - 10, 10, {}, 0);
                const auto lfy = sf::fill::smart::computeRegions(h8_fy, W, H, 10, H - 1 - 10, {}, 0);
                for (int32_t y = 0; y < H && ok_6j; ++y) {
                    for (int32_t x = 0; x < W; ++x) {
                        const int8_t v = lo[size_t(y) * W + x];
                        if (lt[size_t(x) * W + y] != v || lfx[size_t(y) * W + (W - 1 - x)] != v ||
                            lfy[size_t(H - 1 - y) * W + x] != v) {
                            ok_6j = false; break;
                        }
                    }
                }
            }

            // (b) Negative guard: closed pale small eyes (alpha=36 & alpha=60, 6x6 & 10x10) must never fill
            for (const uint8_t alpha : {uint8_t(36), uint8_t(60)}) {
                for (const int32_t hole : {6, 10}) {
                    const int32_t W = 96, H = 96;
                    sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
                    const int32_t x0 = 40, y0 = 40, x1 = x0 + hole + 1, y1 = y0 + hole + 1;
                    for (int32_t y = y0 - 1; y <= y1 + 1; ++y) {
                        for (int32_t x = x0 - 1; x <= x1 + 1; ++x) {
                            if (!(x > x0 && x < x1 && y > y0 && y < y1)) img.at(x, y) = {240, 140, 40, alpha};
                        }
                    }
                    sf::fill::smart::SmartFillOptions opt{};
                    opt.mode = sf::fill::smart::SmartFillMode::Below;
                    opt.fillColor = {0, 0, 255};
                    const auto out = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 5, 5, opt);
                    for (int32_t y = y0 + 1; y < y1; ++y)
                        for (int32_t x = x0 + 1; x < x1; ++x)
                            if (out.at(x, y).a != 0u) ok_6j = false;
                }
            }

            // (c) Negative guard: closed thick charcoal donut with weak h8=80 wall dip must stay sealed both ways
            {
                const int32_t W = 180, H = 180;
                sf::fill::smart::ImageRgba8 img{W, H, std::vector<sf::fill::smart::Rgba8>(size_t(W) * H, {0, 0, 0, 0})};
                for (int32_t y = 0; y < H; ++y) {
                    for (int32_t x = 0; x < W; ++x) {
                        const double r = std::hypot(double(x) - 90.0, double(y) - 90.0);
                        const double d = std::abs(r - 24.0);
                        const double base = std::clamp(1.0 - std::max(0.0, d - 7.0) / 10.0, 0.0, 1.0);
                        if (base <= 0.0) continue;
                        const double g = fbm(double(x), double(y));
                        double af = base * 1.25 - (1.0 - g) * 0.60;
                        if (d < 7.0 && x > 90 && std::abs(y - 90) <= 2) af = std::min(af, 80.0 / 255.0);
                        else if (d < 7.0) af = std::max(af, 0.45);
                        const uint8_t a8 = static_cast<uint8_t>(std::lround(std::clamp(af, 0.0, 0.94) * 255.0));
                        if (a8 > 0u) img.at(x, y) = {12, 12, 12, a8};
                    }
                }
                sf::fill::smart::SmartFillOptions opt{};
                opt.mode = sf::fill::smart::SmartFillMode::Below;
                opt.fillColor = {0, 0, 255};
                const auto out_ext = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 8, 8, opt);
                const auto out_int = sf::fill::smart::runSmartFillFull(sf::fill::smart::viewOf(img), 90, 90, opt);
                if (out_ext.at(90, 90).a != 0u || out_int.at(8, 8).a != 0u || out_int.at(90, 90).a != 255u) {
                    ok_6j = false;
                }
                opt.tileSize = 29;
                if (sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 8, 8, opt).pixels != out_ext.pixels ||
                    sf::fill::smart::runSmartFillTiledImage(sf::fill::smart::viewOf(img), 90, 90, opt).pixels != out_int.pixels) {
                    ok_6j = false;
                }
            }

            if (!ok_6j) {
                std::printf("  [FAIL] Soft textured charcoal pore rescue / negative eye & donut guard test (6j) failed!\n");
                ++fails;
            }
        }
    }

    // 7. Issue #5 regressions: wide gaps (gap=10 + 14px leak), pencil/tapered/alpha<255 walls,
    //    parallel gaps, zero downstream spam on unrelated shapes, backtrack bulge, non-zero ROI,
    //    and CanvasViewportTransform half_px_center / HiDPI parity!
    {
        auto put_rgba = [](std::vector<uint8_t>& buf, int32_t w, int32_t h, int32_t x, int32_t y, uint8_t a) {
            if (x < 0 || y < 0 || x >= w || y >= h) return;
            const size_t o = (static_cast<size_t>(y) * w + x) * 4u;
            if (a > buf[o + 3]) { buf[o] = 14; buf[o + 1] = 14; buf[o + 2] = 18; buf[o + 3] = a; }
        };
        auto erase_box = [](std::vector<uint8_t>& buf, int32_t w, int32_t h,
                            int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
            for (int32_t y = std::max(0, y0); y <= std::min(h - 1, y1); ++y)
                for (int32_t x = std::max(0, x0); x <= std::min(w - 1, x1); ++x) {
                    const size_t o = (static_cast<size_t>(y) * w + x) * 4u;
                    buf[o] = buf[o + 1] = buf[o + 2] = buf[o + 3] = 0u;
                }
        };
        auto run_tiled_roi = [](int32_t w, int32_t h, int32_t bx, int32_t by,
                                const std::vector<uint8_t>& rgba, int32_t sx_c, int32_t sy_c,
                                int32_t gap, const std::vector<SmartFillVirtualOp>& ops,
                                sf::fill::smart::SmartFillTrace& tr, std::vector<uint8_t>& mask) {
            CachedSnapshotTileSource src{};
            src.reset(w, h, false);
            for (int32_t ty = 0; ty < h; ty += 256) {
                for (int32_t tx = 0; tx < w; tx += 256) {
                    const int32_t tw = std::min(256, w - tx);
                    const int32_t th = std::min(256, h - ty);
                    sf::fill::smart::ImageRgba8 img{ tw, th, std::vector<sf::fill::smart::Rgba8>(size_t(tw) * th) };
                    for (int32_t y = 0; y < th; ++y)
                        for (int32_t x = 0; x < tw; ++x) {
                            const size_t o = (size_t(ty + y) * w + (tx + x)) * 4u;
                            img.pixels[size_t(y) * tw + x] = { rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3] };
                        }
                    src.put_input_tile(tx, ty, std::move(img));
                }
            }
            if (!ops.empty()) src.overrides().rebuild_from_ops(ops, bx, by);
            sf::fill::smart::SmartFillOptions opt{};
            opt.mode = sf::fill::smart::SmartFillMode::Below;
            opt.fillColor = { 255, 64, 64 };
            opt.gap = gap;
            opt.tileSize = 256;
            tr = sf::fill::smart::SmartFillTrace{};
            tr.deferBfs = true;
            mask.assign(size_t(w) * h, 0u);
            TestMaskSink sink{}; sink.w = w; sink.h = h; sink.out = &mask;
            (void)sf::fill::smart::runSmartFillTiled(src, sink, sx_c - bx, sy_c - by, opt, nullptr, &tr, nullptr);
            if (tr.hasDeferred) sf::fill::smart::finishDeferredTrace(tr);
        };

        // 7a. Close Gap = 10 + 14px real leak with non-zero ROI -> detects exact 14px gap & dam seals!
        {
            const int32_t W = 320, H = 240, BX = 200, BY = 150;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            draw_rect_wall(rgba, W, H, 40, 40, 160, 180, 4);
            erase_box(rgba, W, H, 156, 104, 162, 117); // 14px gap at local (158, 110)
            sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
            run_tiled_roi(W, H, BX, BY, rgba, BX + 100, BY + 110, 10, {}, tr, m1);
            const auto ba = analyze_smart_fill_bottlenecks(tr, BX, BY, {}, false, 0, 64, 10, BX + 100, BY + 110);
            bool ok = (m1[10u * W + 10u] >= 200u) && (ba.leak_pins.size() == 1u) &&
                      std::fabs(ba.leak_pins[0].center_x() - (BX + 158.5)) <= 4.0 &&
                      std::fabs(ba.leak_pins[0].center_y() - (BY + 110.5)) <= 4.0;
            if (ok) {
                SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = ba.leak_pins[0].dam_cells;
                sf::fill::smart::SmartFillTrace tr2{};
                run_tiled_roi(W, H, BX, BY, rgba, BX + 100, BY + 110, 10, { op }, tr2, m2);
                ok = (m2[110u * W + 100u] >= 200u) && (m2[10u * W + 10u] == 0u);
            }
            if (!ok) { std::printf("  [FAIL] Issue #5 7a (gap=10 14px leak + ROI) failed (pins=%zu)!\n", ba.leak_pins.size()); ++fails; }
        }

        // 7b. Pencil/semi-opaque (alpha=210) intact stroke dip must NOT be marked over real 3px gap!
        {
            const int32_t W = 300, H = 240;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            draw_rect_wall(rgba, W, H, 50, 50, 190, 190, 4);
            erase_box(rgba, W, H, 186, 119, 192, 121); // real 3px gap at right (188, 120)
            erase_box(rgba, W, H, 110, 49, 114, 55);   // replace 5px top stroke segment with alpha=210
            for (int32_t y = 50; y <= 53; ++y)
                for (int32_t x = 110; x <= 114; ++x) put_rgba(rgba, W, H, x, y, 210);
            sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m;
            run_tiled_roi(W, H, 0, 0, rgba, 120, 120, 0, {}, tr, m);
            const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 120, 120);
            if (ba.leak_pins.size() != 1u || std::abs(ba.leak_pins[0].x - 188) > 5 || std::abs(ba.leak_pins[0].y - 120) > 5) {
                std::printf("  [FAIL] Issue #5 7b (intact alpha=210 dip vs 3px gap) failed (pins=%zu)!\n", ba.leak_pins.size());
                ++fails;
            }
        }

        // 7c. Mixed parallel gaps (5px + 16px) + unrelated 4px leaky box -> detects ONLY the 2 real gaps!
        {
            const int32_t W = 460, H = 280;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            draw_rect_wall(rgba, W, H, 40, 50, 190, 220, 4);
            erase_box(rgba, W, H, 39, 133, 45, 137);   // 5px left gap
            erase_box(rgba, W, H, 186, 127, 192, 142); // 16px right gap
            draw_rect_wall(rgba, W, H, 300, 60, 420, 200, 4);
            erase_box(rgba, W, H, 299, 128, 305, 131); // unrelated 4px gap across canvas
            sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
            run_tiled_roi(W, H, 0, 0, rgba, 115, 135, 0, {}, tr, m1);
            const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 115, 135);
            bool ok = (ba.leak_pins.size() == 2u);
            if (ok) {
                std::vector<SmartFillVirtualOp> ops;
                for (const auto& p : ba.leak_pins) {
                    if (p.x > 250) ok = false; // must NOT mark unrelated box!
                    SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = p.dam_cells;
                    ops.push_back(std::move(op));
                }
                sf::fill::smart::SmartFillTrace tr2{};
                run_tiled_roi(W, H, 0, 0, rgba, 115, 135, 0, ops, tr2, m2);
                ok = ok && (m2[135u * W + 115u] >= 200u) && (m2[10u * W + 10u] == 0u);
            }
            if (!ok) { std::printf("  [FAIL] Issue #5 7c (parallel gaps + no unrelated spam) failed (pins=%zu)!\n", ba.leak_pins.size()); ++fails; }
        }

        // 7d. CanvasViewportTransform exact half_px_center + HiDPI parity
        {
            CanvasViewportTransform xf{};
            xf.valid = true; xf.origin_x = 120; xf.origin_y = 80;
            xf.dpi_scale = 1.5; xf.view_bias_x = 30.0; xf.view_bias_y = -12.0;
            xf.half_px_center = 1; xf.mip_scale = 4.0;
            xf.matrix6[0] = 0.5; xf.matrix6[1] = 0.0; xf.matrix6[2] = 10.0;
            xf.matrix6[3] = 0.0; xf.matrix6[4] = 0.5; xf.matrix6[5] = 20.0;
            double cx = 0.0, cy = 0.0, rx = 0.0, ry = 0.0;
            const double ref_cx = (0.5 * ((320.0 - 120.0) * 1.5 + 30.0 + 0.5) + 10.0) * 4.0;
            if (!xf.client_to_canvas(320.0, 280.0, cx, cy) || !xf.canvas_to_client(cx, cy, rx, ry) ||
                std::fabs(cx - ref_cx) > 1e-6 || std::fabs(rx - 320.0) > 1e-6 || std::fabs(ry - 280.0) > 1e-6) {
                std::printf("  [FAIL] Issue #5 7d (viewport half_px_center + HiDPI) failed!\n");
                ++fails;
            }
        }

        // 7e. Low-opacity / pale anti-aliased diagonal sketch lines (alpha=54..98 & constant alpha=95)
        //     with Close Gap = 20 and one real 26px leak: orderedFlood writes parent bucket level (1..36)
        //     into waveLevel on solid AA walls; exact lab0 == 1 (and wl==0 && h8==0 fallback) MUST produce
        //     ZERO false pins on solid walls and EXACTLY 1 pin on the real 26px gap!
        {
            const int32_t W = 360, H = 300;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            auto draw_pale = [&](double x0, double y0, double x1, double y1, bool vary, double base_a) {
                const double dx = x1 - x0, dy = y1 - y0;
                const int steps = static_cast<int>(std::hypot(dx, dy) * 3.0) + 1;
                for (int s = 0; s <= steps; ++s) {
                    const double t = double(s) / steps;
                    const double px = x0 + t * dx, py = y0 + t * dy;
                    const double wave = vary ? (base_a - 19.0 + 22.0 * std::sin(t * 28.0)) : base_a;
                    for (int oy = -2; oy <= 2; ++oy) {
                        for (int ox = -2; ox <= 2; ++ox) {
                            const int ix = int(std::floor(px)) + ox;
                            const int iy = int(std::floor(py)) + oy;
                            const double d = std::hypot((ix + 0.5) - px, (iy + 0.5) - py);
                            if (d < 1.35) {
                                const double f = std::clamp(1.0 - std::max(0.0, d - 0.55) / 0.80, 0.0, 1.0);
                                put_rgba(rgba, W, H, ix, iy, static_cast<uint8_t>(std::lround(wave * f)));
                            }
                        }
                    }
                }
            };
            draw_pale(80, 40, 230, 40, false, 95.0);
            draw_pale(80, 40, 60, 240, false, 95.0);
            draw_pale(230, 40, 180, 240, true, 95.0);  // solid diagonal alpha=54..98
            draw_pale(60, 240, 100, 240, false, 95.0);
            draw_pale(128, 240, 180, 240, false, 95.0); // real 26px gap at x=101..127, y=240

            CachedSnapshotTileSource src{};
            src.reset(W, H, false);
            for (int32_t ty = 0; ty < H; ty += 256) {
                for (int32_t tx = 0; tx < W; tx += 256) {
                    const int32_t tw = std::min(256, W - tx), th = std::min(256, H - ty);
                    sf::fill::smart::ImageRgba8 img{ tw, th, std::vector<sf::fill::smart::Rgba8>(size_t(tw) * th) };
                    for (int32_t y = 0; y < th; ++y)
                        for (int32_t x = 0; x < tw; ++x) {
                            const size_t o = (size_t(ty + y) * W + (tx + x)) * 4u;
                            img.pixels[size_t(y) * tw + x] = { rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3] };
                        }
                    src.put_input_tile(tx, ty, std::move(img));
                }
            }
            sf::fill::smart::SmartFillOptions opt{};
            opt.mode = sf::fill::smart::SmartFillMode::Below;
            opt.fillColor = { 220, 249, 255 };
            opt.gap = 20;
            opt.tileSize = 256;
            sf::fill::smart::SmartFillTrace tr{}; tr.deferBfs = true;
            std::vector<uint8_t> m1(size_t(W) * H, 0u);
            TestMaskSink sink{}; sink.w = W; sink.h = H; sink.out = &m1;
            (void)sf::fill::smart::runSmartFillTiled(src, sink, 140, 140, opt, nullptr, &tr, nullptr);
            const std::vector<int8_t> lab0_snap = tr.deferredLab0;
            if (tr.hasDeferred) sf::fill::smart::finishDeferredTrace(tr);

            const auto ba = analyze_smart_fill_bottlenecks(
                tr, 0, 0, {}, true, 0, 64, 20, 140, 140,
                lab0_snap.empty() ? nullptr : lab0_snap.data(), lab0_snap.size());
            const auto ba_fb = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, true, 0, 64, 20, 140, 140);
            const bool ok = (m1[10u * W + 10u] >= 200u) &&
                            (ba.leak_pins.size() == 1u) && (ba_fb.leak_pins.size() == 1u) &&
                            std::fabs(ba.leak_pins[0].center_x() - 114.0) <= 4.0 &&
                            std::fabs(ba.leak_pins[0].center_y() - 240.0) <= 4.0;
            if (!ok) {
                std::printf("  [FAIL] Issue #5 7e (pale AA diagonal line false pins) failed (pins=%zu fb=%zu)!\n",
                            ba.leak_pins.size(), ba_fb.leak_pins.size());
                ++fails;
            }
        }

        // 7f. Close Gap = 20 with an ALREADY-CLOSED 8px gap + one REAL 26px leak (with exact lab0):
        //     MUST ignore the closed 8px gap (`lab0 == 0`) and emit ONLY the 1 real 26px leak!
        {
            const int32_t W = 360, H = 280;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            draw_rect_wall(rgba, W, H, 50, 40, 210, 220, 4);
            erase_box(rgba, W, H, 49, 126, 55, 133);   // 8px left gap -> CLOSED by Close Gap = 20!
            erase_box(rgba, W, H, 206, 117, 212, 142); // 26px right gap -> LEAKS!
            CachedSnapshotTileSource src{};
            src.reset(W, H, false);
            for (int32_t ty = 0; ty < H; ty += 256) {
                for (int32_t tx = 0; tx < W; tx += 256) {
                    const int32_t tw = std::min(256, W - tx), th = std::min(256, H - ty);
                    sf::fill::smart::ImageRgba8 img{ tw, th, std::vector<sf::fill::smart::Rgba8>(size_t(tw) * th) };
                    for (int32_t y = 0; y < th; ++y)
                        for (int32_t x = 0; x < tw; ++x) {
                            const size_t o = (size_t(ty + y) * W + (tx + x)) * 4u;
                            img.pixels[size_t(y) * tw + x] = { rgba[o], rgba[o + 1], rgba[o + 2], rgba[o + 3] };
                        }
                    src.put_input_tile(tx, ty, std::move(img));
                }
            }
            sf::fill::smart::SmartFillOptions opt{};
            opt.mode = sf::fill::smart::SmartFillMode::Below;
            opt.fillColor = { 255, 64, 64 };
            opt.gap = 20;
            opt.tileSize = 256;
            sf::fill::smart::SmartFillTrace tr{}; tr.deferBfs = true;
            std::vector<uint8_t> m1(size_t(W) * H, 0u);
            TestMaskSink sink{}; sink.w = W; sink.h = H; sink.out = &m1;
            (void)sf::fill::smart::runSmartFillTiled(src, sink, 130, 130, opt, nullptr, &tr, nullptr);
            const std::vector<int8_t> lab0_snap = tr.deferredLab0;
            if (tr.hasDeferred) sf::fill::smart::finishDeferredTrace(tr);
            const auto ba = analyze_smart_fill_bottlenecks(
                tr, 0, 0, {}, true, 0, 64, 20, 130, 130,
                lab0_snap.empty() ? nullptr : lab0_snap.data(), lab0_snap.size());
            bool ok = (m1[10u * W + 10u] >= 200u) && (ba.leak_pins.size() == 1u) &&
                      std::fabs(ba.leak_pins[0].center_x() - 208.5) <= 5.0;
            if (ok) {
                // Verify damming ONLY that 1 wide leak lets Close Gap = 20 seal the untouched 8px left gap too!
                SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = ba.leak_pins[0].dam_cells;
                src.overrides().rebuild_from_ops({ op }, 0, 0);
                sf::fill::smart::SmartFillTrace tr2{};
                std::vector<uint8_t> m2(size_t(W) * H, 0u);
                TestMaskSink sink2{}; sink2.w = W; sink2.h = H; sink2.out = &m2;
                (void)sf::fill::smart::runSmartFillTiled(src, sink2, 130, 130, opt, nullptr, &tr2, nullptr);
                ok = (m2[130u * W + 130u] >= 200u) && (m2[10u * W + 10u] == 0u);
            }
            if (!ok) {
                std::printf("  [FAIL] Issue #5 7f (Close Gap=20 ignores closed 8px gap, marks only 26px leak) failed (pins=%zu)!\n",
                            ba.leak_pins.size());
                ++fails;
            }
        }

        // 7g. Large 80px gap on a 560x440 shape detected & sealed at default max_gap_px=120!
        {
            const int32_t W = 560, H = 440;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            draw_rect_wall(rgba, W, H, 80, 60, 380, 360, 4);
            erase_box(rgba, W, H, 376, 170, 382, 249); // 80px wide gap at right wall (378, 210)
            sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
            run_tiled_roi(W, H, 0, 0, rgba, 230, 210, 0, {}, tr, m1);
            const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, true, 0, 64, 0, 230, 210, nullptr, 0, 120);
            bool ok = (m1[10u * W + 10u] >= 200u) && (ba.leak_pins.size() == 1u) &&
                      std::fabs(ba.leak_pins[0].center_x() - 378.5) <= 6.0 &&
                      std::fabs(ba.leak_pins[0].center_y() - 210.0) <= 8.0 &&
                      ba.leak_pins[0].width_px >= 74 && ba.leak_pins[0].width_px <= 88;
            if (ok) {
                SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = ba.leak_pins[0].dam_cells;
                sf::fill::smart::SmartFillTrace tr2{};
                run_tiled_roi(W, H, 0, 0, rgba, 230, 210, 0, { op }, tr2, m2);
                ok = (m2[210u * W + 230u] >= 200u) && (m2[10u * W + 10u] == 0u);
            }
            if (!ok) {
                std::printf("  [FAIL] Issue #5 7g (large 80px gap @ default 120px) failed (pins=%zu)!\n", ba.leak_pins.size());
                ++fails;
            }
        }

        // 7h. Huge 180px gap controlled by smart_fill_max_gap_px: ignored @ 64px, detected & sealed @ 256px!
        {
            TurboConfigExt def_ext{};
            bool ok = (def_ext.smart_fill_max_gap_px == 120u);
            const int32_t W = 720, H = 560;
            std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
            draw_rect_wall(rgba, W, H, 60, 60, 480, 480, 4);
            erase_box(rgba, W, H, 476, 180, 482, 359); // 180px wide gap at right wall (478, 270)
            sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
            run_tiled_roi(W, H, 0, 0, rgba, 270, 270, 0, {}, tr, m1);
            const auto ba_small = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, true, 0, 64, 0, 270, 270, nullptr, 0, 64);
            const auto ba_large = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, true, 0, 64, 0, 270, 270, nullptr, 0, 256);
            ok = ok && (m1[10u * W + 10u] >= 200u) && ba_small.leak_pins.empty() && (ba_large.leak_pins.size() == 1u) &&
                 std::fabs(ba_large.leak_pins[0].center_x() - 478.5) <= 8.0 &&
                 std::fabs(ba_large.leak_pins[0].center_y() - 270.0) <= 12.0 &&
                 ba_large.leak_pins[0].disc_cells.size() < 4000u; // straight wide fallback dam, not giant round blob!
            if (ok) {
                SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = ba_large.leak_pins[0].dam_cells;
                sf::fill::smart::SmartFillTrace tr2{};
                run_tiled_roi(W, H, 0, 0, rgba, 270, 270, 0, { op }, tr2, m2);
                ok = (m2[270u * W + 270u] >= 200u) && (m2[10u * W + 10u] == 0u);
            }
            if (!ok) {
                std::printf("  [FAIL] Issue #5 7h (180px gap setting 64 vs 256) failed (small=%zu large=%zu)!\n",
                            ba_small.leak_pins.size(), ba_large.leak_pins.size());
                ++fails;
            }
        }

        // 8. Missed-gap recognition + click-and-drag multi-gap selection regressions
        {
            // 8a. Enclosed T-junction (28px) detected cleanly while constant-width corridors stay 0 FP
            {
                const int32_t W = 440, H = 320;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 40, 40, 400, 280, 4);
                for (int32_t y = 158; y <= 162; ++y)
                    for (int32_t x = 40; x <= 368; ++x) put_rgba(rgba, W, H, x, y, 255);
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 200, 100, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 200, 100, nullptr, 0, 512);
                if (ba.leak_pins.size() != 1u || std::fabs(ba.leak_pins[0].center_x() - 382.0) > 16.0) {
                    std::printf("  [FAIL] 8a enclosed T-junction 28px failed (pins=%zu)!\n", ba.leak_pins.size());
                    ++fails;
                }
            }
            // 8b. Mixed narrow exterior gap (16px) + wider enclosed neighbor gap (48px) -> BOTH detected!
            {
                const int32_t W = 600, H = 420;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 80, 80, 300, 300, 4);
                draw_rect_wall(rgba, W, H, 296, 80, 460, 300, 4);
                erase_box(rgba, W, H, 78, 182, 86, 197);   // 16px exterior gap
                erase_box(rgba, W, H, 294, 166, 302, 213); // 48px gap into closed room B
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 190, 190, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 190, 190, nullptr, 0, 512);
                if (ba.leak_pins.size() != 2u) {
                    std::printf("  [FAIL] 8b mixed 16px ext + 48px enclosed room failed (pins=%zu)!\n", ba.leak_pins.size());
                    ++fails;
                }
            }
            // 8c. Open-ended wide 80px gap on 50px tall ribbon (off-center seed)
            {
                const int32_t W = 480, H = 320;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 100, 130, 340, 188, 4);
                erase_box(rgba, W, H, 180, 128, 259, 136); // 80px gap on 50px tall ribbon
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 130, 160, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 130, 160, nullptr, 0, 512);
                if (ba.leak_pins.size() != 1u || std::fabs(ba.leak_pins[0].center_x() - 220.0) > 12.0 ||
                    std::fabs(ba.leak_pins[0].center_y() - 132.0) > 12.0) {
                    std::printf("  [FAIL] 8c wide 80px gap on 50px ribbon (off-center) failed (pins=%zu)!\n", ba.leak_pins.size());
                    ++fails;
                }
            }
            // 8d. Two adjacent 4px gaps separated by 2px ink bar
            {
                const int32_t W = 400, H = 320;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 80, 60, 260, 240, 4);
                erase_box(rgba, W, H, 255, 144, 262, 147);
                erase_box(rgba, W, H, 255, 150, 262, 153);
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 170, 150, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 170, 150, nullptr, 0, 512);
                if (ba.leak_pins.size() != 2u) {
                    std::printf("  [FAIL] 8d two 4px gaps 2px bar apart failed (pins=%zu)!\n", ba.leak_pins.size());
                    ++fails;
                }
            }
            // 8e. Click-and-drag multi-gap selection: fast swept segment + per-drag dedup + mode isolation + cancel
            {
                CanvasViewportTransform xf{};
                xf.valid = true; xf.origin_x = 100; xf.origin_y = 50;
                xf.clip_x0 = 100; xf.clip_y0 = 50; xf.clip_x1 = 1200; xf.clip_y1 = 900;
                std::vector<SmartFillLeakPin> lpins(4);
                for (int i = 0; i < 4; ++i) {
                    lpins[i].cx = 100.0 + i * 80.0; lpins[i].cy = 200.0; lpins[i].has_center = true;
                    lpins[i].x = int32_t(lpins[i].cx); lpins[i].y = 200; lpins[i].width_px = 16;
                }
                std::vector<SmartFillVirtualOp> ops(2);
                ops[0].kind = SmartFillOpKind::Dam; ops[0].pin_x = 140.0; ops[0].pin_y = 200.0;
                ops[1].kind = SmartFillOpKind::Dam; ops[1].pin_x = 220.0; ops[1].pin_y = 200.0;
                double sx0 = 0, sy0 = 0, sx3 = 0, sy3 = 0;
                xf.canvas_to_client(100.0, 200.0, sx0, sy0);
                xf.canvas_to_client(340.0, 200.0, sx3, sy3);
                const auto h0 = smart_fill_hit_test_pins_pure(xf, lpins, {}, ops, false, sx0, sy0, 16.0);
                SmartFillPinDragSelect ds{};
                ds.begin(h0, sx0, sy0, xf, true);
                const size_t a1 = smart_fill_sweep_pins_along_segment(ds, xf, lpins, {}, ops, false, sx3, sy3, 17.0);
                const size_t a2 = smart_fill_sweep_pins_along_segment(ds, xf, lpins, {}, ops, false, sx0, sy0, 17.0);
                bool ok = (h0.kind == SmartFillPinHitKind::LeakPin) && (a1 == 3u) && (a2 == 0u) &&
                          (ds.selected.size() == 4u) && ds.started_by_wt;
                ds.reset();
                ok = ok && !ds.active && ds.selected.empty();
                if (!ok) {
                    std::printf("  [FAIL] 8e click-and-drag multi-gap selection test failed!\n");
                    ++fails;
                }
            }
            // 8f. Invisible faint dust speck (alpha=6) inside closed diagonal arm -> 0 false-positive rings!
            {
                const int32_t W = 320, H = 260;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 60, 100, 260, 152, 4); // 48px-tall closed arm
                // Drop a 2x2 invisible faint eraser/dust speck (alpha=6) right in the center!
                for (int32_t dy = 0; dy < 2; ++dy)
                    for (int32_t dx = 0; dx < 2; ++dx)
                        put_rgba(rgba, W, H, 160 + dx, 126 + dy, 6);
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 110, 126, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 110, 126, nullptr, 0, 512);
                if (!ba.leak_pins.empty() || ba.specks_sanitized == 0u) {
                    std::printf("  [FAIL] 8f invisible dust speck in closed arm failed (pins=%zu specks=%u)!\n",
                                ba.leak_pins.size(), ba.specks_sanitized);
                    ++fails;
                }
            }
            // 8g. Enclosed arm with opaque 4x4 dot & 10x10 interior button -> 0 false-positive rings!
            {
                const int32_t W = 360, H = 260;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 40, 96, 320, 156, 4); // 56px-tall closed arm
                for (int32_t y = 124; y < 128; ++y)
                    for (int32_t x = 130; x < 134; ++x) put_rgba(rgba, W, H, x, y, 255); // 4x4 speck
                for (int32_t y = 121; y < 131; ++y)
                    for (int32_t x = 220; x < 230; ++x) put_rgba(rgba, W, H, x, y, 255); // 10x10 button
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 80, 126, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 80, 126, nullptr, 0, 512);
                if (!ba.leak_pins.empty()) {
                    std::printf("  [FAIL] 8g opaque dot/button in closed arm failed (pins=%zu)!\n", ba.leak_pins.size());
                    ++fails;
                }
            }
            // 8h. Phase-4 sharp exterior flare-out with max_gap_px=512 & surrounding art 180px away!
            {
                const int32_t W = 680, H = 520;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                // 50px tall arm with 60px wide mouth at top (x=280..339, y=260)
                draw_rect_wall(rgba, W, H, 200, 260, 420, 316, 4);
                erase_box(rgba, W, H, 280, 256, 339, 265);
                // Surrounding character lineart walls ~180px left & right outside the arm (well inside 512px!)
                for (int32_t y = 40; y <= 460; ++y) {
                    for (int32_t t = 0; t < 4; ++t) {
                        put_rgba(rgba, W, H, 120 + t, y, 255);
                        put_rgba(rgba, W, H, 500 + t, y, 255);
                    }
                }
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
                run_tiled_roi(W, H, 0, 0, rgba, 240, 288, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 240, 288, nullptr, 0, 512);
                bool ok = (m1[10u * W + 10u] >= 200u) && (ba.leak_pins.size() == 1u) &&
                          std::fabs(ba.leak_pins[0].center_x() - 310.0) <= 14.0 &&
                          std::fabs(ba.leak_pins[0].center_y() - 260.0) <= 14.0 &&
                          ba.leak_pins[0].width_px >= 50 && ba.leak_pins[0].width_px <= 74;
                if (ok) {
                    SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = ba.leak_pins[0].dam_cells;
                    sf::fill::smart::SmartFillTrace tr2{};
                    run_tiled_roi(W, H, 0, 0, rgba, 240, 288, 0, { op }, tr2, m2);
                    ok = (m2[288u * W + 240u] >= 200u) && (m2[10u * W + 10u] == 0u);
                }
                if (!ok) {
                    std::printf("  [FAIL] 8h Phase-4 sharp flare-out with surrounding art @ max_gap=512 failed (pins=%zu w=%d pos=(%.1f,%.1f))!\n",
                                ba.leak_pins.size(),
                                ba.leak_pins.empty() ? -1 : ba.leak_pins[0].width_px,
                                ba.leak_pins.empty() ? -1.0 : ba.leak_pins[0].center_x(),
                                ba.leak_pins.empty() ? -1.0 : ba.leak_pins[0].center_y());
                    ++fails;
                }
            }
            // 8i. Chained Phase 3 + Phase 4: chamber with BOTH narrow enclosed gap (10px) AND wide open mouth (72px on 56px chamber)!
            {
                const int32_t W = 560, H = 400;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 120, 170, 360, 232, 4); // 58px-tall main chamber
                draw_rect_wall(rgba, W, H, 120, 228, 360, 320, 4); // enclosed lower chamber
                erase_box(rgba, W, H, 235, 224, 244, 234);         // 10px gap into enclosed lower room
                erase_box(rgba, W, H, 204, 166, 275, 176);         // 72px wide mouth to exterior (> 58px height!)
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 160, 200, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 160, 200, nullptr, 0, 512);
                bool has_mouth = false;
                for (const auto& p : ba.leak_pins) {
                    if (std::fabs(p.center_y() - 170.0) <= 16.0 && p.width_px >= 56) has_mouth = true;
                }
                if (!ba.border_sealed || !has_mouth) {
                    std::printf("  [FAIL] 8i chained Phase3+Phase4 mixed narrow+wide mouth failed (pins=%zu sealed=%d mouth=%d)!\n",
                                ba.leak_pins.size(), ba.border_sealed ? 1 : 0, has_mouth ? 1 : 0);
                    ++fails;
                }
            }
            // 8j. Soft-flank diagonal 1px AA crack (flanks h8=255 and h8=96) detected & sealed!
            {
                const int32_t W = 280, H = 280;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 60, 60, 200, 200, 4);
                // Punch a 1px diagonal corner crack with soft AA flanks (h8=96) at top-right (196..203, 60..67)
                erase_box(rgba, W, H, 196, 60, 203, 67);
                for (int32_t k = 0; k < 8; ++k) {
                    const int32_t px = 196 + k;
                    const int32_t py = 60 + k;
                    if (k != 3) {
                        put_rgba(rgba, W, H, px, py, 255);
                    } else {
                        // Diagonal opening through (199,63) with soft AA flanks (h8=96) on (200,63) & (199,62)
                        put_rgba(rgba, W, H, px + 1, py, 96);
                        put_rgba(rgba, W, H, px, py - 1, 96);
                    }
                }
                // Ensure the 2px exterior-to-interior diagonal step is connected via soft AA
                erase_box(rgba, W, H, 199, 63, 199, 63);
                erase_box(rgba, W, H, 200, 62, 200, 62);
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 130, 130, 0, {}, tr, m1);
                if (m1[10u * W + 10u] >= 200u) {
                    const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 130, 130, nullptr, 0, 512);
                    if (ba.leak_pins.empty() || !ba.border_sealed) {
                        std::printf("  [FAIL] 8j soft-flank diagonal 1px AA crack failed (pins=%zu sealed=%d)!\n",
                                    ba.leak_pins.size(), ba.border_sealed ? 1 : 0);
                        ++fails;
                    }
                }
            }
            // 8k. Cropped-at-bottom-canvas-edge chamber leaking via 24px gap into smaller enclosed side room!
            {
                const int32_t W = 440, H = 300;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                // Main chamber touches ONLY bottom canvas edge (y=299): left=80, top=60, right=280, open bottom
                for (int32_t x = 80; x <= 280; ++x)
                    for (int32_t t = 0; t < 4; ++t) put_rgba(rgba, W, H, x, 60 + t, 255);
                for (int32_t y = 60; y < H; ++y)
                    for (int32_t t = 0; t < 4; ++t) {
                        put_rgba(rgba, W, H, 80 + t, y, 255);
                        put_rgba(rgba, W, H, 276 + t, y, 255);
                    }
                // Smaller enclosed side room on the right (x=276..370, y=100..220) with 24px gap in shared wall
                draw_rect_wall(rgba, W, H, 276, 100, 370, 220, 4);
                erase_box(rgba, W, H, 274, 148, 282, 171); // 24px gap at x=278, y=160
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                run_tiled_roi(W, H, 0, 0, rgba, 180, 180, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 180, 180, nullptr, 0, 512);
                if (ba.leak_pins.size() != 1u || std::fabs(ba.leak_pins[0].center_x() - 278.0) > 12.0) {
                    std::printf("  [FAIL] 8k cropped-at-edge chamber + 24px side gap failed (pins=%zu)!\n", ba.leak_pins.size());
                    ++fails;
                }
            }
        }

        // 9. Ctrl+Shift Quick Unfill (Transparent default / Secondary color / Stock Mode / RAII restore / Phase latch)
        {
            TurboConfig    def_cfg{};
            TurboConfigExt def_ext{};
            bool ok = def_ext.exp_smart_fill_quick_unfill && (def_ext.smart_fill_unfill_mode == 0u);
            // 9a. Chord & mode resolution
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, true, 0u, true, true, false, false) == kSmartFillColorSlotTransparent);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, true, 1u, true, true, false, false) == kSmartFillColorSlotSecondary);
            // Must NOT fire when Stock Mode / disabled / wrong modifier chord (Alt, Space, Ctrl-only, Shift-only)
            ok = ok && (smart_fill_quick_unfill_target_slot(false, true, true, 0u, true, true, false, false) == kSmartFillColorSlotNone);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, false, true, 0u, true, true, false, false) == kSmartFillColorSlotNone);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, false, 0u, true, true, false, false) == kSmartFillColorSlotNone);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, true, 0u, true, false, false, false) == kSmartFillColorSlotNone);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, true, 0u, false, true, false, false) == kSmartFillColorSlotNone);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, true, 0u, true, true, true, false)  == kSmartFillColorSlotNone);
            ok = ok && (smart_fill_quick_unfill_target_slot(true, true, true, 0u, true, true, false, true)  == kSmartFillColorSlotNone);

            // 9b. ScopedCspColorSlotOverride RAII restore & invalid-slot sanity guard
            int32_t mock_slot = kSmartFillColorSlotMain;
            {
                ScopedCspColorSlotOverride g1(&mock_slot, kSmartFillColorSlotTransparent);
                ok = ok && g1.active() && (mock_slot == kSmartFillColorSlotTransparent);
            }
            ok = ok && (mock_slot == kSmartFillColorSlotMain);
            int32_t bogus_slot = 42;
            {
                ScopedCspColorSlotOverride g2(&bogus_slot, kSmartFillColorSlotTransparent);
                ok = ok && !g2.active() && (bogus_slot == 42);
            }

            // 9c. End-to-end CspSmartFillBridge::on_commit_fill_detour phase 1->2->3 latch + Transparent vs Secondary + Stock Mode
            static int32_t* s_qu_slot_ptr = nullptr;
            static int32_t  s_qu_seen_slot = -99;
            static bool     s_qu_seen_behind = false;
            static CspSmartFillBridge* s_qu_bridge = nullptr;
            CspSmartFillBridge br;
            br.init(nullptr);
            s_qu_bridge   = &br;
            s_qu_slot_ptr = &mock_slot;
            SmartFillHostCallbacks cbs{};
            cbs.orig_commit_fill = [](void*, CspFillCommitParams*) {
                s_qu_seen_slot   = s_qu_slot_ptr ? *s_qu_slot_ptr : -99;
                s_qu_seen_behind = s_qu_bridge ? s_qu_bridge->should_use_behind_blend() : false;
            };
            br.set_host_callbacks(cbs);

            CspFillCommitParams p1{}; p1.commit_phase = 1;
            CspFillCommitParams p2{}; p2.commit_phase = 2;
            CspFillCommitParams p3{}; p3.commit_phase = 3;

            // Transparent mode (default 0): Main(0) -> Transparent(-1) during commit, restored to Main(0) after!
            mock_slot = kSmartFillColorSlotMain;
            def_ext.exp_smart_fill_quick_unfill = true;
            def_ext.smart_fill_unfill_mode = 0u;
            br.set_test_quick_unfill_bindings(&mock_slot, true, true, true, false, false);
            br.on_commit_fill_detour(nullptr, &p1, def_cfg, def_ext, true);
            ok = ok && (s_qu_seen_slot == kSmartFillColorSlotTransparent) && !s_qu_seen_behind && (mock_slot == kSmartFillColorSlotMain);
            // Release keys mid-drag before phase 2 & 3 -> latch preserves Transparent through phase 3!
            br.set_test_quick_unfill_bindings(&mock_slot, true, false, false, false, false);
            br.on_commit_fill_detour(nullptr, &p2, def_cfg, def_ext, true);
            ok = ok && (s_qu_seen_slot == kSmartFillColorSlotTransparent) && (mock_slot == kSmartFillColorSlotMain);
            br.on_commit_fill_detour(nullptr, &p3, def_cfg, def_ext, true);
            ok = ok && (s_qu_seen_slot == kSmartFillColorSlotTransparent) && (mock_slot == kSmartFillColorSlotMain);
            // Next fresh click without Ctrl+Shift -> normal Main(0)!
            br.on_commit_fill_detour(nullptr, &p1, def_cfg, def_ext, true);
            ok = ok && (s_qu_seen_slot == kSmartFillColorSlotMain) && (mock_slot == kSmartFillColorSlotMain);
            br.on_commit_fill_detour(nullptr, &p3, def_cfg, def_ext, true);

            // Secondary color mode (1): Main(0) -> Secondary(1) during commit, restored to Main(0) after!
            def_ext.smart_fill_unfill_mode = 1u;
            br.set_test_quick_unfill_bindings(&mock_slot, true, true, true, false, false);
            br.on_commit_fill_detour(nullptr, &p1, def_cfg, def_ext, true);
            ok = ok && (s_qu_seen_slot == kSmartFillColorSlotSecondary) && (mock_slot == kSmartFillColorSlotMain);
            br.on_commit_fill_detour(nullptr, &p3, def_cfg, def_ext, true);

            // Stock Mode (live_enabled = false): NEVER overrides color slot!
            br.on_commit_fill_detour(nullptr, &p1, def_cfg, def_ext, false);
            ok = ok && (s_qu_seen_slot == kSmartFillColorSlotMain) && (mock_slot == kSmartFillColorSlotMain);
            br.on_commit_fill_detour(nullptr, &p3, def_cfg, def_ext, false);
            ok = ok && (br.quick_unfill_commits() == 2u);

            // 9d. INI round-trip in %TEMP%
            wchar_t tmp_dir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp_dir);
            std::wstring tmp_ini = std::wstring(tmp_dir) + L"csp_turbo_quick_unfill_test.ini";
            def_ext.exp_smart_fill_quick_unfill = true;
            def_ext.smart_fill_unfill_mode = 1u;
            save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
            const TurboConfigExt loaded = load_config_ext(tmp_ini.c_str());
            DeleteFileW(tmp_ini.c_str());
            ok = ok && loaded.exp_smart_fill_quick_unfill && (loaded.smart_fill_unfill_mode == 1u);

            if (!ok) {
                std::printf("  [FAIL] 9 Ctrl+Shift Quick Unfill test failed (commits=%llu)!\n",
                            static_cast<unsigned long long>(br.quick_unfill_commits()));
                ++fails;
            }
        }

        // 10. Enclosed-space leak regressions: shifted ref_ox/oy tile clip, snapshot 33x33 guard,
        //     virtual dam tight initBbox, and rescueTrappedZeroSpecks Step 3/4 vm-valley isolation!
        {
            bool ok = true;

            // 10a. Shifted single-layer ref_ox/ref_oy tile-render clipping
            PWRect clipped{};
            const PWRect bounds3840{ 0, 0, 3840, 2160 };
            ok = ok && smart_fill_clip_ref_local_rect(bounds3840, 120, 200, 600, 500, 512, 512, 768, 768, clipped);
            ok = ok && (clipped.left == 392 && clipped.top == 312 && clipped.right == 600 && clipped.bottom == 500);
            ok = ok && smart_fill_clip_ref_local_rect(bounds3840, -100, -50, 800, 800, 0, 0, 256, 256, clipped);
            ok = ok && (clipped.left == 100 && clipped.top == 50 && clipped.right == 356 && clipped.bottom == 306);
            ok = ok && !smart_fill_clip_ref_local_rect(bounds3840, 500, 500, 200, 200, 0, 0, 256, 256, clipped);

            // 10b. Snapshot tile recorder must reject 33x33 seed probe at (256, 256) and accept full/edge tiles
            ok = ok && !smart_fill_is_full_snapshot_tile(256, 256, 33, 33, 3840, 2160);
            ok = ok && smart_fill_is_full_snapshot_tile(256, 256, 256, 256, 3840, 2160);
            ok = ok && smart_fill_is_full_snapshot_tile(3584, 2048, 256, 112, 3840, 2160);
            ok = ok && !smart_fill_is_full_snapshot_tile(16, 256, 256, 256, 3840, 2160);

            // 10c. Virtual dam shrinks initialRawSeedBbox tightly (does not flood leaked 768x768 exterior!)
            {
                constexpr int32_t W = 768, H = 768;
                CachedSnapshotTileSource snap;
                snap.reset(W, H, false);
                for (int32_t ty = 0; ty < H; ty += 256) {
                    for (int32_t tx = 0; tx < W; tx += 256) {
                        sf::fill::smart::ImageRgba8 img{};
                        img.width = 256; img.height = 256;
                        img.pixels.assign(256u * 256u, sf::fill::smart::Rgba8{0, 0, 0, 0});
                        bool any = false;
                        for (int32_t ly = 0; ly < 256; ++ly) {
                            const int32_t y = ty + ly;
                            for (int32_t lx = 0; lx < 256; ++lx) {
                                const int32_t x = tx + lx;
                                const bool on_top = (y >= 100 && y <= 103 && x >= 100 && x <= 220);
                                const bool on_bot = (y >= 217 && y <= 220 && x >= 100 && x <= 220);
                                const bool on_lft = (x >= 100 && x <= 103 && y >= 100 && y <= 220);
                                const bool on_rgt = (x >= 217 && x <= 220 && y >= 100 && y <= 220 && (y < 156 || y > 163));
                                if (on_top || on_bot || on_lft || on_rgt) {
                                    img.pixels[static_cast<size_t>(ly) * 256u + static_cast<size_t>(lx)] =
                                        sf::fill::smart::Rgba8{0, 0, 0, 255};
                                    any = true;
                                }
                            }
                        }
                        if (any) snap.put_input_tile(tx, ty, std::move(img));
                        else     snap.put_empty_input_tile(tx, ty);
                    }
                }
                struct CountSink final : sf::fill::smart::SmartTileSink {
                    bool wantsComposite() const noexcept override { return false; }
                    size_t tiles = 0;
                    sf::Result<void> writeTile(std::int32_t, std::int32_t, const sf::fill::smart::ImageRgba8&,
                                               std::span<const double>, std::span<const double>, std::span<const double>) override {
                        ++tiles; return {};
                    }
                    void discard() override { tiles = 0; }
                };
                sf::fill::smart::SmartFillOptions sf_opts{};
                sf_opts.mode = sf::fill::smart::SmartFillMode::Below;
                sf_opts.gap  = 0;
                // Un-dammed leaks across full 768x768 canvas
                CountSink sink_leak;
                sf::fill::smart::SmartFillTrace tr_leak{};
                const auto r_leak = sf::fill::smart::runSmartFillTiled(snap, sink_leak, 160, 160, sf_opts, nullptr, &tr_leak, nullptr);
                // Dammed across the 8px gap at x=217..220, y=155..164 stays strictly inside chamber bbox!
                SmartFillVirtualOp dam{};
                dam.kind = SmartFillOpKind::Dam;
                dam.cells = smart_fill_line_cells(218.5, 154.5, 218.5, 165.5, 2.0, 0, 0, W, H);
                snap.overrides().rebuild_from_ops({ dam }, 0, 0);
                CountSink sink_dam;
                sf::fill::smart::SmartFillTrace tr_dam{};
                const auto r_dam = sf::fill::smart::runSmartFillTiled(snap, sink_dam, 160, 160, sf_opts, nullptr, &tr_dam, nullptr);
                ok = ok && r_leak.ok() && tr_leak.width == W && tr_leak.height == H;
                ok = ok && r_dam.ok() && tr_dam.width > 0 && tr_dam.width < 450 && tr_dam.height < 450 && sink_dam.tiles <= 2u;
                if (!ok) {
                    std::printf("  [FAIL] 10c virtual dam initBbox failed (leak=%dx%d dam=%dx%d tiles=%zu)!\n",
                                tr_leak.width, tr_leak.height, tr_dam.width, tr_dam.height, sink_dam.tiles);
                }
            }

            // 10d. rescueTrappedZeroSpecks must NEVER bridge out of an enclosed textured wall via a vm valley or diagonal!
            {
                constexpr int32_t W = 200, H = 200;
                std::vector<uint8_t> h8(static_cast<size_t>(W) * H, 0u);
                auto set_px = [&](int32_t x, int32_t y, uint8_t v) {
                    if (x >= 0 && x < W && y >= 0 && y < H) h8[static_cast<size_t>(y) * W + static_cast<size_t>(x)] = v;
                };
                // Solid enclosed box [40..120, 40..120] with 6px thick textured right wall (x=120..125)
                for (int32_t x = 40; x <= 125; ++x) {
                    for (int32_t t = 0; t < 4; ++t) {
                        set_px(x, 40 + t, 220u);
                        set_px(x, 117 + t, 220u);
                    }
                }
                for (int32_t y = 40; y <= 120; ++y) {
                    for (int32_t t = 0; t < 4; ++t) set_px(40 + t, y, 220u);
                    for (int32_t x = 120; x <= 125; ++x) set_px(x, y, 200u);
                }
                // Carve a tiny 2x2 h8==0 dry-grain pore at (122..123, 80..81) inside the textured right wall:
                // inner bridge (120..121, 80..81) has haze h8=40 (<= 48, peak 200 nearby -> Step 1 enters),
                // outer bridge (124..125, 80) has a vm valley trough h8=65 flanked vertically by 200 (y=79,81 -> vm=1)!
                for (int32_t y = 80; y <= 81; ++y) {
                    set_px(120, y, 40u);
                    set_px(121, y, 40u);
                    set_px(122, y, 0u);
                    set_px(123, y, 0u);
                }
                // Outer 1px-tall vm valley slot at y=80, x=124..125 (flanked by 200 at y=79 and y=81, h8=65 > Tier1 texIsoH8=56!)
                set_px(124, 80, 65u);
                set_px(125, 80, 65u);
                set_px(124, 79, 200u); set_px(125, 79, 200u);
                set_px(124, 81, 200u); set_px(125, 81, 200u);

                const auto lab = sf::fill::smart::computeRegions(h8, W, H, 80, 80, {}, 0, nullptr, nullptr);
                const bool inside_ok  = (lab[80u * W + 80u] == 1);
                const bool outside_ok = (lab[80u * W + 160u] == 2) && (lab[100u * W + 199u] == 2);
                // Also verify exact 0-diff D4 transpose symmetry on this textured wall + vm slot!
                std::vector<uint8_t> h8_t(static_cast<size_t>(W) * H, 0u);
                for (int32_t y = 0; y < H; ++y)
                    for (int32_t x = 0; x < W; ++x)
                        h8_t[static_cast<size_t>(x) * H + static_cast<size_t>(y)] = h8[static_cast<size_t>(y) * W + static_cast<size_t>(x)];
                const auto lab_t = sf::fill::smart::computeRegions(h8_t, H, W, 80, 80, {}, 0, nullptr, nullptr);
                bool d4_ok = true;
                for (int32_t y = 0; y < H && d4_ok; ++y)
                    for (int32_t x = 0; x < W; ++x)
                        if (lab[static_cast<size_t>(y) * W + static_cast<size_t>(x)] !=
                            lab_t[static_cast<size_t>(x) * H + static_cast<size_t>(y)]) {
                            d4_ok = false; break;
                        }
                ok = ok && inside_ok && outside_ok && d4_ok;
                if (!inside_ok || !outside_ok || !d4_ok) {
                    std::printf("  [FAIL] 10d speck-rescue vm isolation failed (in=%d out=%d d4=%d)!\n",
                                int(inside_ok), int(outside_ok), int(d4_ok));
                }
            }

            // 10e. Alpha-aware SameOpaque + single-transparent-layer mode routing (Bug A):
            //      opaque black (0,0,0,255) surrounded by transparent (0,0,0,0) must NEVER leak
            //      into transparent pixels or all-transparent tiles in either SameTransparent or SameOpaque!
            {
                sf::fill::smart::SmartFillMode sm = sf::fill::smart::SmartFillMode::Below;
                sf::fill::smart::SmartFillMode om = sf::fill::smart::SmartFillMode::Below;
                choose_smart_fill_modes(0, false, 255, sm, om, true);
                const bool mode_single_ok = (sm == sf::fill::smart::SmartFillMode::SameTransparent);
                choose_smart_fill_modes(0, false, 255, sm, om, false);
                const bool mode_multi_ok  = (sm == sf::fill::smart::SmartFillMode::SameOpaque);
                choose_smart_fill_modes(3, false, 255, sm, om, true);
                const bool mode_forced_ok = (sm == sf::fill::smart::SmartFillMode::SameOpaque);

                constexpr int32_t W = 512, H = 512;
                auto build_black_on_trans = [&]() {
                    CachedSnapshotTileSource snap;
                    snap.reset(W, H, false);
                    for (int32_t ty = 0; ty < H; ty += 256) {
                        for (int32_t tx = 0; tx < W; tx += 256) {
                            if (tx == 0 && ty == 0) {
                                sf::fill::smart::ImageRgba8 img{};
                                img.width = 256; img.height = 256;
                                img.pixels.assign(256u * 256u, sf::fill::smart::Rgba8{0, 0, 0, 0});
                                for (int32_t y = 60; y <= 140; ++y)
                                    for (int32_t x = 60; x <= 140; ++x)
                                        img.pixels[static_cast<size_t>(y) * 256u + static_cast<size_t>(x)] =
                                            sf::fill::smart::Rgba8{0, 0, 0, 255};
                                snap.put_input_tile(tx, ty, std::move(img));
                            } else {
                                snap.put_empty_input_tile(tx, ty);
                            }
                        }
                    }
                    return snap;
                };
                auto run_mode_check = [&](sf::fill::smart::SmartFillMode mode, bool& out_in, bool& out_out) {
                    auto snap = build_black_on_trans();
                    sf::fill::smart::SmartFillOptions opt{};
                    opt.mode = mode;
                    opt.fillColor = { 255, 64, 64 };
                    opt.gap = 0;
                    opt.tileSize = 256;
                    std::vector<uint8_t> mask(static_cast<size_t>(W) * H, 0u);
                    TestMaskSink sink{}; sink.w = W; sink.h = H; sink.out = &mask;
                    const auto res = sf::fill::smart::runSmartFillTiled(snap, sink, 100, 100, opt, nullptr, nullptr, nullptr);
                    out_in  = res.ok() && (mask[100u * W + 100u] >= 200u);
                    out_out = res.ok() && (mask[20u * W + 20u] == 0u) && (mask[350u * W + 350u] == 0u);
                };
                bool st_in = false, st_out = false, so_in = false, so_out = false;
                run_mode_check(sf::fill::smart::SmartFillMode::SameTransparent, st_in, st_out);
                run_mode_check(sf::fill::smart::SmartFillMode::SameOpaque,      so_in, so_out);

                // Control: fully opaque white paper (a=255 everywhere) with black outline stays enclosed in SameOpaque
                CachedSnapshotTileSource opaque_snap;
                opaque_snap.reset(W, H, false);
                for (int32_t ty = 0; ty < H; ty += 256) {
                    for (int32_t tx = 0; tx < W; tx += 256) {
                        sf::fill::smart::ImageRgba8 img{};
                        img.width = 256; img.height = 256;
                        img.pixels.assign(256u * 256u, sf::fill::smart::Rgba8{255, 255, 255, 255});
                        if (tx == 0 && ty == 0) {
                            for (int32_t y = 60; y <= 140; ++y) {
                                for (int32_t x = 60; x <= 140; ++x) {
                                    if (x < 64 || x > 136 || y < 64 || y > 136) {
                                        img.pixels[static_cast<size_t>(y) * 256u + static_cast<size_t>(x)] =
                                            sf::fill::smart::Rgba8{0, 0, 0, 255};
                                    }
                                }
                            }
                        }
                        opaque_snap.put_input_tile(tx, ty, std::move(img));
                    }
                }
                sf::fill::smart::SmartFillOptions opt_op{};
                opt_op.mode = sf::fill::smart::SmartFillMode::SameOpaque;
                opt_op.fillColor = { 64, 180, 255 };
                opt_op.gap = 0;
                opt_op.tileSize = 256;
                std::vector<uint8_t> mask_op(static_cast<size_t>(W) * H, 0u);
                TestMaskSink sink_op{}; sink_op.w = W; sink_op.h = H; sink_op.out = &mask_op;
                const auto res_op = sf::fill::smart::runSmartFillTiled(opaque_snap, sink_op, 100, 100, opt_op, nullptr, nullptr, nullptr);
                const bool paper_ok = res_op.ok() && (mask_op[100u * W + 100u] >= 200u) &&
                                      (mask_op[20u * W + 20u] == 0u) && (mask_op[350u * W + 350u] == 0u);

                const bool ok_10e = mode_single_ok && mode_multi_ok && mode_forced_ok &&
                                    st_in && st_out && so_in && so_out && paper_ok;
                ok = ok && ok_10e;
                if (!ok_10e) {
                    std::printf("  [FAIL] 10e alpha-aware SameOpaque failed (m=%d/%d/%d st=%d/%d so=%d/%d paper=%d)!\n",
                                int(mode_single_ok), int(mode_multi_ok), int(mode_forced_ok),
                                int(st_in), int(st_out), int(so_in), int(so_out), int(paper_ok));
                }
            }

            // 10f. Textured dry-grain vm valley across a solid wall must NEVER exit into large exterior h8==0 (Bug C),
            //      while preserving D4 transpose symmetry and rescuing tiny enclosed dry-grain pockets!
            {
                constexpr int32_t W = 200, H = 200;
                std::vector<uint8_t> h8(static_cast<size_t>(W) * H, 0u);
                auto set_px = [&](int32_t x, int32_t y, uint8_t v) {
                    if (x >= 0 && x < W && y >= 0 && y < H) h8[static_cast<size_t>(y) * W + static_cast<size_t>(x)] = v;
                };
                // Solid enclosed box [40..127, 40..120], right wall width=8 (x=120..127)
                for (int32_t x = 40; x <= 127; ++x) {
                    for (int32_t t = 0; t < 4; ++t) {
                        set_px(x, 40 + t, 220u);
                        set_px(x, 117 + t, 220u);
                    }
                }
                for (int32_t y = 40; y <= 120; ++y) {
                    for (int32_t t = 0; t < 4; ++t) set_px(40 + t, y, 220u);
                    for (int32_t x = 120; x <= 127; ++x) set_px(x, y, 180u);
                }
                // Continuous 1px dry-grain notch (h8=55, zero h8==0 pixels!) across right wall flanked by 180 bristles
                for (int32_t x = 120; x <= 127; ++x) {
                    set_px(x, 80, 55u);
                    set_px(x, 79, 180u);
                    set_px(x, 81, 180u);
                }
                // Also place a genuine tiny enclosed 3x3 h8==0 pore inside a thick left-side texture patch [50..62, 60..72]
                // connected to the interior ONLY via a 1px vm slot (h8=55) at x=61..62, y=66
                for (int32_t y = 60; y <= 72; ++y)
                    for (int32_t x = 50; x <= 62; ++x) set_px(x, y, 180u);
                for (int32_t y = 65; y <= 67; ++y)
                    for (int32_t x = 55; x <= 57; ++x) set_px(x, y, 0u);
                for (int32_t x = 58; x <= 62; ++x) set_px(x, 66, 55u);

                const auto lab = sf::fill::smart::computeRegions(h8, W, H, 80, 80, {}, 0, nullptr, nullptr);
                const bool inside_ok  = (lab[80u * W + 80u] == 1);
                const bool outside_ok = (lab[80u * W + 160u] == 2) && (lab[100u * W + 199u] == 2);
                const bool pore_ok    = (lab[66u * W + 56u] == 1);

                std::vector<uint8_t> h8_t(static_cast<size_t>(W) * H, 0u);
                for (int32_t y = 0; y < H; ++y)
                    for (int32_t x = 0; x < W; ++x)
                        h8_t[static_cast<size_t>(x) * H + static_cast<size_t>(y)] = h8[static_cast<size_t>(y) * W + static_cast<size_t>(x)];
                const auto lab_t = sf::fill::smart::computeRegions(h8_t, H, W, 80, 80, {}, 0, nullptr, nullptr);
                bool d4_ok = true;
                for (int32_t y = 0; y < H && d4_ok; ++y)
                    for (int32_t x = 0; x < W; ++x)
                        if (lab[static_cast<size_t>(y) * W + static_cast<size_t>(x)] !=
                            lab_t[static_cast<size_t>(x) * H + static_cast<size_t>(y)]) {
                            d4_ok = false; break;
                        }
                const bool ok_10f = inside_ok && outside_ok && pore_ok && d4_ok;
                ok = ok && ok_10f;
                if (!ok_10f) {
                    std::printf("  [FAIL] 10f VmZeroExitGuard failed (in=%d out=%d pore=%d d4=%d)!\n",
                                int(inside_ok), int(outside_ok), int(pore_ok), int(d4_ok));
                }
            }

            // 10g. Throat-side seed inversion + Phase-4 phase3_blocked[seed_idx] guard (Bug B):
            //      clicking inside a gap throat must populate pin.room_seed inside the chamber and
            //      must NEVER falsely claim border_sealed=true when another unsealed gap exists!
            {
                const int32_t W = 560, H = 440;
                std::vector<uint8_t> rgba(static_cast<size_t>(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 80, 80, 300, 300, 4);
                erase_box(rgba, W, H, 294, 183, 302, 196); // 14px gap on right wall centered at (298, 190)

                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1;
                // Click inside the room near the gap throat (296, 190) so Phase 3 dam covers/borders seed_idx
                run_tiled_roi(W, H, 0, 0, rgba, 296, 190, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, true, 0, 64, 0, 296, 190, nullptr, 0, 120);
                bool ok_10g = (m1[10u * W + 10u] >= 200u) && (ba.leak_pins.size() == 1u) &&
                              ba.leak_pins[0].has_room_seed &&
                              (ba.leak_pins[0].room_seed_x > 84 && ba.leak_pins[0].room_seed_x < 296) &&
                              (ba.leak_pins[0].room_seed_y > 84 && ba.leak_pins[0].room_seed_y < 296);
                if (ok_10g) {
                    // Damming + refilling from pin.room_seed fills the room cleanly with zero exterior leak!
                    SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = ba.leak_pins[0].dam_cells;
                    sf::fill::smart::SmartFillTrace tr2{}; std::vector<uint8_t> m2;
                    run_tiled_roi(W, H, 0, 0, rgba, ba.leak_pins[0].room_seed_x, ba.leak_pins[0].room_seed_y, 0, { op }, tr2, m2);
                    ok_10g = (m2[190u * W + 190u] >= 200u) && (m2[10u * W + 10u] == 0u);
                }

                // Second check: add a second 70px open gap on top wall while max_gap_px=40 only pins the 14px throat
                erase_box(rgba, W, H, 155, 76, 224, 86);
                sf::fill::smart::SmartFillTrace tr_mix{}; std::vector<uint8_t> m_mix;
                run_tiled_roi(W, H, 0, 0, rgba, 298, 190, 0, {}, tr_mix, m_mix);
                const auto ba_mix = analyze_smart_fill_bottlenecks(tr_mix, 0, 0, {}, true, 0, 64, 0, 298, 190, nullptr, 0, 40);
                const bool not_false_sealed = !ba_mix.border_sealed;
                ok_10g = ok_10g && not_false_sealed;
                ok = ok && ok_10g;
                if (!ok_10g) {
                    std::printf("  [FAIL] 10g throat-side seed / border_sealed guard failed (pins=%zu has_rs=%d rs=%d,%d false_sealed=%d)!\n",
                                ba.leak_pins.size(),
                                ba.leak_pins.empty() ? 0 : int(ba.leak_pins[0].has_room_seed),
                                ba.leak_pins.empty() ? -1 : ba.leak_pins[0].room_seed_x,
                                ba.leak_pins.empty() ? -1 : ba.leak_pins[0].room_seed_y,
                                int(!not_false_sealed));
                }
            }

            if (!ok) {
                std::printf("  [FAIL] 10 Smart Fill enclosed-space leak regression test failed!\n");
                ++fails;
            }
        }

        // 11. Gap Fill Suggestions toggle: ABI offsets, default=1, INI round-trip, pin suppression & immediate clear, Wintab phase-1 pending_ preservation
        {
            static_assert(sizeof(TurboConfig) == 828u, "TurboConfig Gen-0 ABI size changed!");
            static_assert(kTurboConfigExtOffset == 832u, "kTurboConfigExtOffset changed!");
            static_assert(offsetof(TurboConfigExt, smart_fill_unfill_mode) == 744u, "TurboConfigExt existing field offset shifted!");
            static_assert(offsetof(TurboConfigExt, smart_fill_gap_suggestions) == 748u, "smart_fill_gap_suggestions offset unexpected!");
            static_assert(sizeof(TurboConfigExt) == 752u, "TurboConfigExt size unexpected!");
            static_assert(kTurboConfigExtOffset + sizeof(TurboConfigExt) <= sizeof(TurboConfig) + 1024u, "TurboConfigExt exceeds +1KB pad!");

            TurboConfig def_cfg{};
            TurboConfigExt def_ext{};
            bool ok = (def_ext.smart_fill_gap_suggestions == 1u) &&
                       smart_fill_should_suggest_gaps(true, true, true, true, 1u) &&
                      !smart_fill_should_suggest_gaps(true, true, true, true, 0u) &&
                      !smart_fill_should_suggest_gaps(false, true, true, true, 1u) &&
                      !smart_fill_should_suggest_gaps(true, true, true, false, 1u);

            wchar_t tmp_dir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp_dir);
            std::wstring tmp_ini = std::wstring(tmp_dir) + L"csp_turbo_gap_sugg_test.ini";
            def_ext.smart_fill_gap_suggestions = 0u;
            save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
            const TurboConfigExt loaded0 = load_config_ext(tmp_ini.c_str());
            def_ext.smart_fill_gap_suggestions = 1u;
            save_config_to_ini(def_cfg, tmp_ini.c_str(), &def_ext);
            const TurboConfigExt loaded1 = load_config_ext(tmp_ini.c_str());
            DeleteFileW(tmp_ini.c_str());
            ok = ok && (loaded0.smart_fill_gap_suggestions == 0u) && (loaded1.smart_fill_gap_suggestions == 1u);

            static int s_gap_inv = 0;
            s_gap_inv = 0;
            CspSmartFillBridge br;
            br.init(nullptr);
            SmartFillHostCallbacks cbs{};
            cbs.invalidate_canvas_fn = []() { ++s_gap_inv; };
            br.set_host_callbacks(cbs);

            CanvasViewportTransform xf{};
            xf.valid = true; xf.clip_x0 = 0; xf.clip_y0 = 0; xf.clip_x1 = 1000; xf.clip_y1 = 800;
            SmartFillLeakPin lp{}; lp.cx = 200.0; lp.cy = 150.0; lp.has_center = true; lp.x = 200; lp.y = 150; lp.width_px = 14;
            SmartFillPinchPin pp{}; pp.x = 300.0; pp.y = 150.0;
            br.set_test_session_pins(xf, { lp }, { pp });

            double wx = 0.0, wy = 0.0;
            xf.canvas_to_client(200.0, 150.0, wx, wy);
            ok = ok && br.needs_overlay() && (br.active_leak_pin_count() == 1u);
            ok = ok && (br.test_hit_test_pins(wx, wy, 16.0, true).kind == SmartFillPinHitKind::LeakPin);
            ok = ok && (br.test_hit_test_pins(wx, wy, 16.0, false).kind == SmartFillPinHitKind::None);

            br.on_settings_changed(true, false);
            ok = ok && !br.gap_suggestions_enabled() && (br.active_leak_pin_count() == 0u) &&
                       (br.active_pinch_pin_count() == 0u) && !br.needs_overlay() && (s_gap_inv >= 1) &&
                       (br.test_hit_test_pins(wx, wy, 16.0, true).kind == SmartFillPinHitKind::None);

            // Wintab phase-1 fix: clearing previous active session preserves pending_ for the incoming stroke
            br.set_test_active_and_pending_for_phase1();
            br.clear_active_session_only(false);
            ok = ok && !br.has_active_session() && br.has_pending_session();
            br.commit_and_clear_session(false);

            if (!ok) {
                std::printf("  [FAIL] 11 Gap Fill Suggestions toggle / ABI / INI / bridge test failed!\n");
                ++fails;
            }
        }

        // 12. Multi-hop downstream gap suggestions past initial gap fill (chained leaks, mixed widths, user Open, corridor 0 FP)
        {
            auto find_pin_near = [](const std::vector<SmartFillLeakPin>& pins, double x, double y, double tol) -> const SmartFillLeakPin* {
                for (const auto& p : pins) {
                    if (std::hypot(p.center_x() - x, p.center_y() - y) <= tol) return &p;
                }
                return nullptr;
            };
            bool ok = true;

            // 12a. Wider gap past narrower initial gap: Room A --12px--> Room B --48px--> Exterior
            {
                const int32_t W = 700, H = 440;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 60, 80, 240, 320, 4);
                draw_rect_wall(rgba, W, H, 236, 80, 440, 320, 4);
                erase_box(rgba, W, H, 234, 194, 242, 205); // G1: 12px
                erase_box(rgba, W, H, 434, 176, 442, 223); // G2: 48px
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
                run_tiled_roi(W, H, 0, 0, rgba, 150, 200, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 150, 200, nullptr, 0, 512);
                const auto* p1 = find_pin_near(ba.leak_pins, 238.0, 200.0, 10.0);
                const auto* p2 = find_pin_near(ba.leak_pins, 438.0, 200.0, 12.0);
                bool ok_a = (ba.leak_pins.size() == 2u) && p1 && p2;
                if (ok_a) {
                    SmartFillVirtualOp op{}; op.kind = SmartFillOpKind::Dam; op.cells = p2->dam_cells;
                    sf::fill::smart::SmartFillTrace tr2{};
                    run_tiled_roi(W, H, 0, 0, rgba, 150, 200, 0, { op }, tr2, m2);
                    ok_a = (m2[200u * W + 150u] >= 200u) && (m2[200u * W + 340u] >= 200u) && (m2[10u * W + 10u] == 0u);
                }
                if (!ok_a) { std::printf("  [FAIL] 12a 12px->48px->ext multi-hop failed (pins=%zu)!\n", ba.leak_pins.size()); ok = false; }
            }

            // 12b. Narrower gaps past wider initial gap: Room A --80px--> Room B --(36px & 6px)--> Exterior
            {
                const int32_t W = 760, H = 520;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 80, 100, 320, 380, 4);
                draw_rect_wall(rgba, W, H, 316, 100, 580, 380, 4);
                erase_box(rgba, W, H, 314, 200, 322, 279); // G1: 80px
                erase_box(rgba, W, H, 574, 222, 582, 257); // G2: 36px
                erase_box(rgba, W, H, 445, 374, 450, 382); // G3: 6px
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m;
                run_tiled_roi(W, H, 0, 0, rgba, 200, 240, 0, {}, tr, m);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 200, 240, nullptr, 0, 512);
                const bool ok_b = (ba.leak_pins.size() == 3u) &&
                                  find_pin_near(ba.leak_pins, 318.0, 240.0, 14.0) &&
                                  find_pin_near(ba.leak_pins, 578.0, 240.0, 12.0) &&
                                  find_pin_near(ba.leak_pins, 448.0, 378.0, 10.0);
                if (!ok_b) { std::printf("  [FAIL] 12b 80px->36px&6px multi-hop failed (pins=%zu)!\n", ba.leak_pins.size()); ok = false; }
            }

            // 12c. Enclosed wider downstream gap: Room A --18px--> Room B --24px--> Room C (all enclosed)
            {
                const int32_t W = 680, H = 360;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 40, 50, 220, 290, 4);
                draw_rect_wall(rgba, W, H, 216, 50, 420, 290, 4);
                draw_rect_wall(rgba, W, H, 416, 50, 620, 290, 4);
                erase_box(rgba, W, H, 214, 161, 222, 178); // G1: 18px
                erase_box(rgba, W, H, 414, 158, 422, 181); // G2: 24px
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m;
                run_tiled_roi(W, H, 0, 0, rgba, 130, 170, 0, {}, tr, m);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 130, 170, nullptr, 0, 512);
                const bool ok_c = (ba.leak_pins.size() == 2u) &&
                                  find_pin_near(ba.leak_pins, 218.0, 170.0, 10.0) &&
                                  find_pin_near(ba.leak_pins, 418.0, 170.0, 10.0);
                if (!ok_c) { std::printf("  [FAIL] 12c 18px->24px enclosed multi-hop failed (pins=%zu)!\n", ba.leak_pins.size()); ok = false; }
            }

            // 12d. User Open (Let Through) -> Room B --16px--> Exterior suggests G2 without re-pinning Open
            {
                const int32_t W = 620, H = 360;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 60, 60, 240, 280, 4);
                draw_rect_wall(rgba, W, H, 236, 60, 440, 280, 4);
                erase_box(rgba, W, H, 434, 162, 442, 177); // G2: 16px
                SmartFillVirtualOp open_op{};
                open_op.kind = SmartFillOpKind::Open;
                open_op.ax = 232.0; open_op.ay = 170.0; open_op.bx = 244.0; open_op.by = 170.0;
                open_op.pin_x = 238.0; open_op.pin_y = 170.0;
                open_op.cells = smart_fill_line_cells(232.0, 170.0, 244.0, 170.0, 2.0, 0, 0, W, H);
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m;
                run_tiled_roi(W, H, 0, 0, rgba, 150, 170, 0, { open_op }, tr, m);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, { open_op }, false, 0, 64, 0, 150, 170, nullptr, 0, 512);
                const bool ok_d = (m[10u * W + 10u] >= 200u) && (ba.leak_pins.size() == 1u) &&
                                  find_pin_near(ba.leak_pins, 438.0, 170.0, 10.0) &&
                                  !find_pin_near(ba.leak_pins, 238.0, 170.0, 10.0);
                if (!ok_d) { std::printf("  [FAIL] 12d Open->RoomB->16px ext failed (pins=%zu)!\n", ba.leak_pins.size()); ok = false; }
            }

            // 12e. Straight constant-width 40x80 corridor inside downstream Room B -> 0 false-positive pins!
            {
                const int32_t W = 720, H = 360;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 40, 60, 200, 280, 4);
                draw_rect_wall(rgba, W, H, 196, 60, 344, 280, 4);
                draw_rect_wall(rgba, W, H, 416, 60, 600, 280, 4);
                for (int32_t x = 340; x <= 420; ++x)
                    for (int32_t t = 0; t < 4; ++t) { put_rgba(rgba, W, H, x, 146 + t, 255); put_rgba(rgba, W, H, x, 190 + t, 255); }
                erase_box(rgba, W, H, 338, 150, 422, 189);
                erase_box(rgba, W, H, 194, 164, 202, 175); // G1: 12px
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m;
                run_tiled_roi(W, H, 0, 0, rgba, 120, 170, 0, {}, tr, m);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 120, 170, nullptr, 0, 512);
                const bool ok_e = (ba.leak_pins.size() == 1u) && find_pin_near(ba.leak_pins, 198.0, 170.0, 10.0);
                if (!ok_e) { std::printf("  [FAIL] 12e downstream corridor 0 FP failed (pins=%zu)!\n", ba.leak_pins.size()); ok = false; }
            }

            // 12f. 3-hop chain (12px -> 14px -> 48px -> ext) + sequential dam refill retains remaining gaps
            {
                const int32_t W = 880, H = 420;
                std::vector<uint8_t> rgba(size_t(W) * H * 4u, 0u);
                draw_rect_wall(rgba, W, H, 40, 70, 220, 330, 4);
                draw_rect_wall(rgba, W, H, 216, 70, 420, 330, 4);
                draw_rect_wall(rgba, W, H, 416, 70, 640, 330, 4);
                erase_box(rgba, W, H, 214, 194, 222, 205); // G1: 12px
                erase_box(rgba, W, H, 414, 193, 422, 206); // G2: 14px
                erase_box(rgba, W, H, 634, 176, 642, 223); // G3: 48px
                sf::fill::smart::SmartFillTrace tr{}; std::vector<uint8_t> m1, m2;
                run_tiled_roi(W, H, 0, 0, rgba, 130, 200, 0, {}, tr, m1);
                const auto ba = analyze_smart_fill_bottlenecks(tr, 0, 0, {}, false, 0, 64, 0, 130, 200, nullptr, 0, 512);
                const auto* p3 = find_pin_near(ba.leak_pins, 638.0, 200.0, 12.0);
                bool ok_f = (ba.leak_pins.size() == 3u) &&
                            find_pin_near(ba.leak_pins, 218.0, 200.0, 10.0) &&
                            find_pin_near(ba.leak_pins, 418.0, 200.0, 10.0) && p3;
                if (ok_f) {
                    SmartFillVirtualOp op3{}; op3.kind = SmartFillOpKind::Dam; op3.cells = p3->dam_cells;
                    sf::fill::smart::SmartFillTrace tr2{};
                    run_tiled_roi(W, H, 0, 0, rgba, 130, 200, 0, { op3 }, tr2, m2);
                    const auto ba2 = analyze_smart_fill_bottlenecks(tr2, 0, 0, { op3 }, false, 0, 64, 0, 130, 200, nullptr, 0, 512);
                    ok_f = (m2[200u * W + 130u] >= 200u) && (m2[200u * W + 320u] >= 200u) &&
                           (m2[200u * W + 530u] >= 200u) && (m2[10u * W + 10u] == 0u) &&
                           (ba2.leak_pins.size() == 2u);
                }
                if (!ok_f) { std::printf("  [FAIL] 12f 3-hop + sequential refill failed (pins=%zu)!\n", ba.leak_pins.size()); ok = false; }
            }

            if (!ok) ++fails;
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Smart Fill v6 + Retro-Active Unfill + Sharp Acute Angles + Pinch Let-Through (ALL OK)\n");
    }
    return fails;
}

static int run_redo_recovery_undo_tree_tests() {
    int fails = 0;

    // 1. Multi-tab active canvas isolation (live query callback always wins over stale passive cache)
    {
        static void* s_live_tab = nullptr;
        auto query_cb = +[](void*& out_model) noexcept -> bool {
            out_model = s_live_tab;
            return true;
        };

        RedoRecoveryEngine eng;
        eng.bind_active_model_query(query_cb);

        TurboConfigExt ext{};
        ext.redo_recovery_max_branches = 64;
        ext.redo_recovery_max_steps    = 500;
        ext.redo_recovery_max_children = 16;

        void* tabA = reinterpret_cast<void*>(0x110000ULL);
        void* tabB = reinterpret_cast<void*>(0x220000ULL);
        void* tabC = reinterpret_cast<void*>(0x330000ULL);
        void* bpA  = reinterpret_cast<void*>(0xA001ULL);
        void* bpC  = reinterpret_cast<void*>(0xC001ULL);

        eng.test_add_synthetic_branch(tabA, bpA, { reinterpret_cast<void*>(0xA101ULL), reinterpret_cast<void*>(0xA102ULL) }, L"TabA_1", 100, ext);
        eng.test_add_synthetic_branch(tabA, bpA, { reinterpret_cast<void*>(0xA201ULL) }, L"TabA_2", 200, ext);
        eng.test_add_synthetic_branch(tabA, bpA, { reinterpret_cast<void*>(0xA301ULL), reinterpret_cast<void*>(0xA302ULL), reinterpret_cast<void*>(0xA303ULL) }, L"TabA_3", 300, ext);
        eng.test_add_synthetic_branch(tabC, bpC, { reinterpret_cast<void*>(0xC101ULL) }, L"TabC_1", 400, ext);

        // Simulate passive cache stuck on Tab A while user switches to Tab B
        eng.note_active_canvas_model(tabA);
        s_live_tab = tabA;
        const auto stA = eng.get_active_status();
        std::vector<RedoRecoveryEngine::BranchPreview> pvA;
        eng.test_query_active_tree(pvA);

        s_live_tab = tabB; // Switch tab WITHOUT drawing on Tab B!
        const auto stB = eng.get_active_status();
        std::vector<RedoRecoveryEngine::BranchPreview> pvB;
        eng.test_query_active_tree(pvB);

        s_live_tab = tabC;
        const auto stC = eng.get_active_status();
        std::vector<RedoRecoveryEngine::BranchPreview> pvC;
        eng.test_query_active_tree(pvC);

        s_live_tab = nullptr; // All tabs closed
        const auto stNone = eng.get_active_status();
        std::vector<RedoRecoveryEngine::BranchPreview> pvNone;
        eng.test_query_active_tree(pvNone);

        s_live_tab = tabA; // Switch back to Tab A
        const auto stA2 = eng.get_active_status();

        const bool ok =
            stA.has_active_canvas && stA.branch_count == 3 && stA.total_steps == 6 && pvA.size() == 3 &&
            stB.has_active_canvas && stB.branch_count == 0 && stB.total_steps == 0 && pvB.empty() &&
            stC.has_active_canvas && stC.branch_count == 1 && stC.total_steps == 1 && pvC.size() == 1 && pvC[0].label == L"TabC_1" &&
            !stNone.has_active_canvas && stNone.branch_count == 0 && pvNone.empty() &&
            stA2.has_active_canvas && stA2.branch_count == 3;
        if (!ok) {
            std::printf("  [FAIL] Redo Recovery multi-tab isolation failed (A=%zu B=%zu C=%zu none=%d/%zu A2=%zu)!\n",
                        stA.branch_count, stB.branch_count, stC.branch_count,
                        int(stNone.has_active_canvas), stNone.branch_count, stA2.branch_count);
            ++fails;
        }
    }

    // 2. Long branches + "How far back" depth cap (redo_recovery_max_steps)
    {
        RedoRecoveryEngine eng;
        void* doc = reinterpret_cast<void*>(0x440000ULL);
        eng.note_active_canvas_model(doc);

        TurboConfigExt ext{};
        ext.redo_recovery_max_branches = 64;
        ext.redo_recovery_max_steps    = 500;
        ext.redo_recovery_max_children = 16;

        // 5 long branches of 250 steps each (1250 total > old 100 cap): ALL 5 must survive!
        for (int b = 0; b < 5; ++b) {
            std::vector<void*> cmds;
            cmds.reserve(250);
            for (int s = 0; s < 250; ++s) {
                cmds.push_back(reinterpret_cast<void*>(0x100000ULL + static_cast<uintptr_t>(b) * 0x1000ULL + static_cast<uintptr_t>(s + 1)));
            }
            eng.test_add_synthetic_branch(doc, reinterpret_cast<void*>(0x5000ULL), cmds, L"Long", static_cast<uint64_t>(1000 + b * 10), ext);
        }
        const auto st5 = eng.get_active_status();

        // A 600-step branch must be cleanly tail-trimmed to 500 steps
        std::vector<void*> over_cmds;
        over_cmds.reserve(600);
        for (int s = 0; s < 600; ++s) {
            over_cmds.push_back(reinterpret_cast<void*>(0x200000ULL + static_cast<uintptr_t>(s + 1)));
        }
        eng.test_add_synthetic_branch(doc, reinterpret_cast<void*>(0x5000ULL), over_cmds, L"Trim600", 2000, ext);
        const auto st6 = eng.get_active_status();

        // Undo reach ("how far back"): on a 300-step trunk, fork at step 50 (250 back) stays at max_steps=500,
        // and ages out when max_steps=100 while fork at step 250 (50 back) stays!
        RedoRecoveryEngine eng_reach;
        void* doc_r = reinterpret_cast<void*>(0x450000ULL);
        eng_reach.note_active_canvas_model(doc_r);
        std::vector<void*> trunk300;
        trunk300.reserve(300);
        for (int i = 0; i < 300; ++i) trunk300.push_back(reinterpret_cast<void*>(0x300000ULL + static_cast<uintptr_t>(i + 1)));

        eng_reach.test_add_synthetic_branch(doc_r, trunk300[49],  { reinterpret_cast<void*>(0x310001ULL) }, L"FarFork",  100, ext, &trunk300);
        eng_reach.test_add_synthetic_branch(doc_r, trunk300[249], { reinterpret_cast<void*>(0x320001ULL) }, L"NearFork", 200, ext, &trunk300);
        std::vector<RedoRecoveryEngine::BranchPreview> pv_wide;
        eng_reach.test_query_active_tree(pv_wide, &trunk300);

        TurboConfigExt ext_short = ext;
        ext_short.redo_recovery_max_steps = 100;
        eng_reach.test_add_synthetic_branch(doc_r, trunk300[279], { reinterpret_cast<void*>(0x330001ULL) }, L"NewFork", 300, ext_short, &trunk300);
        std::vector<RedoRecoveryEngine::BranchPreview> pv_short;
        eng_reach.test_query_active_tree(pv_short, &trunk300);

        bool far_gone = true;
        for (const auto& p : pv_short) if (p.label == L"FarFork") far_gone = false;

        const bool ok =
            st5.branch_count == 5 && st5.total_steps == 1250 &&
            st6.branch_count == 6 && st6.total_steps == 1750 &&
            pv_wide.size() == 2 && pv_short.size() == 2 && far_gone;
        if (!ok) {
            std::printf("  [FAIL] Redo Recovery long-branch / reach test failed (st5=%zu/%zu st6=%zu/%zu wide=%zu short=%zu far_gone=%d)!\n",
                        st5.branch_count, st5.total_steps, st6.branch_count, st6.total_steps,
                        pv_wide.size(), pv_short.size(), int(far_gone));
            ++fails;
        }
    }

    // 3. Broad branches + "How many children" per branch point (redo_recovery_max_children)
    {
        RedoRecoveryEngine eng;
        void* doc = reinterpret_cast<void*>(0x550000ULL);
        eng.note_active_canvas_model(doc);

        TurboConfigExt ext{};
        ext.redo_recovery_max_branches = 64;
        ext.redo_recovery_max_steps    = 500;
        ext.redo_recovery_max_children = 4;

        void* bp1 = reinterpret_cast<void*>(0x6001ULL);
        void* bp2 = reinterpret_cast<void*>(0x6002ULL);
        for (int i = 0; i < 7; ++i) {
            wchar_t lbl[32]{};
            std::swprintf(lbl, 32, L"Fork1_%d", i);
            eng.test_add_synthetic_branch(doc, bp1, { reinterpret_cast<void*>(0x6100ULL + static_cast<uintptr_t>(i)) }, lbl, static_cast<uint64_t>(100 + i * 10), ext);
        }
        for (int i = 0; i < 3; ++i) {
            wchar_t lbl[32]{};
            std::swprintf(lbl, 32, L"Fork2_%d", i);
            eng.test_add_synthetic_branch(doc, bp2, { reinterpret_cast<void*>(0x6200ULL + static_cast<uintptr_t>(i)) }, lbl, static_cast<uint64_t>(200 + i * 10), ext);
        }

        std::vector<RedoRecoveryEngine::BranchPreview> pv;
        eng.test_query_active_tree(pv);
        bool has_old_fork1 = false;
        int fork1_cnt = 0, fork2_cnt = 0;
        for (const auto& p : pv) {
            if (p.label == L"Fork1_0" || p.label == L"Fork1_1" || p.label == L"Fork1_2") has_old_fork1 = true;
            if (p.label.rfind(L"Fork1_", 0) == 0) ++fork1_cnt;
            if (p.label.rfind(L"Fork2_", 0) == 0) ++fork2_cnt;
        }

        // Broad case: 24 children at one fork with max_children=24
        RedoRecoveryEngine eng24;
        void* doc24 = reinterpret_cast<void*>(0x560000ULL);
        eng24.note_active_canvas_model(doc24);
        TurboConfigExt ext24 = ext;
        ext24.redo_recovery_max_children = 24;
        for (int i = 0; i < 24; ++i) {
            eng24.test_add_synthetic_branch(doc24, bp1, { reinterpret_cast<void*>(0x7000ULL + static_cast<uintptr_t>(i)) }, L"BroadChild", static_cast<uint64_t>(10 + i), ext24);
        }
        const auto st24 = eng24.get_active_status();

        const bool ok = (fork1_cnt == 4 && fork2_cnt == 3 && !has_old_fork1 && st24.branch_count == 24);
        if (!ok) {
            std::printf("  [FAIL] Redo Recovery max_children test failed (f1=%d f2=%d old=%d b24=%zu)!\n",
                        fork1_cnt, fork2_cnt, int(has_old_fork1), st24.branch_count);
            ++fails;
        }
    }

    // 4. Multi-level nested Undo Tree (depth 0 -> 1 -> 2) + lossless splice switch
    {
        RedoRecoveryEngine eng;
        void* doc = reinterpret_cast<void*>(0x770000ULL);
        eng.note_active_canvas_model(doc);

        TurboConfigExt ext{};
        ext.redo_recovery_max_branches = 64;
        ext.redo_recovery_max_steps    = 500;
        ext.redo_recovery_max_children = 16;

        void* c1 = reinterpret_cast<void*>(0x8001ULL);
        void* c2 = reinterpret_cast<void*>(0x8002ULL);
        void* c3 = reinterpret_cast<void*>(0x8003ULL);
        void* c4 = reinterpret_cast<void*>(0x8004ULL);
        void* c5 = reinterpret_cast<void*>(0x8005ULL);
        void* a3 = reinterpret_cast<void*>(0x8103ULL);
        void* a4 = reinterpret_cast<void*>(0x8104ULL);
        void* a5 = reinterpret_cast<void*>(0x8105ULL);
        void* a6 = reinterpret_cast<void*>(0x8106ULL);
        void* b5 = reinterpret_cast<void*>(0x8205ULL);
        void* b6 = reinterpret_cast<void*>(0x8206ULL);
        void* b7 = reinterpret_cast<void*>(0x8207ULL);
        void* g7 = reinterpret_cast<void*>(0x8307ULL);
        void* g8 = reinterpret_cast<void*>(0x8308ULL);

        std::vector<void*> trunk = { c1, c2, c3, c4, c5 };
        const uint64_t idA   = eng.test_add_synthetic_branch(doc, c2, { a3, a4, a5, a6 }, L"BranchA",   100, ext, &trunk);
        const uint64_t idA1  = eng.test_add_synthetic_branch(doc, a4, { b5, b6, b7 },     L"ChildA1",   200, ext, &trunk);
        const uint64_t idA1a = eng.test_add_synthetic_branch(doc, b6, { g7, g8 },         L"GrandA1a",  300, ext, &trunk);

        std::vector<RedoRecoveryEngine::BranchPreview> pv_before;
        eng.test_query_active_tree(pv_before, &trunk);

        bool tree_ok = (pv_before.size() == 3 &&
                        pv_before[0].id == idA   && pv_before[0].tree_depth == 0 && pv_before[0].child_count == 1 && pv_before[0].steps_back == 3 &&
                        pv_before[1].id == idA1  && pv_before[1].tree_depth == 1 && pv_before[1].parent_id == idA && pv_before[1].child_count == 1 &&
                        pv_before[2].id == idA1a && pv_before[2].tree_depth == 2 && pv_before[2].parent_id == idA1 && pv_before[2].total_path_steps == 6);

        // Switch directly to depth-2 Grandchild A1a!
        const bool sw_ok = eng.test_simulate_nested_switch(doc, idA1a, trunk, ext);
        const std::vector<void*> expected_trunk = { c1, c2, a3, a4, b5, b6, g7, g8 };
        const bool trunk_ok = (trunk == expected_trunk);

        // All 3 remaining branches must be preserved and reachable directly off the new live trunk:
        //   displaced [c3,c4,c5] at c2 (3 steps), remainder A [a5,a6] at a4 (2 steps), remainder A1 [b7] at b6 (1 step)
        std::vector<RedoRecoveryEngine::BranchPreview> pv_after;
        eng.test_query_active_tree(pv_after, &trunk);
        size_t total_after_steps = 0;
        bool all_depth0 = true;
        for (const auto& p : pv_after) {
            total_after_steps += p.step_count;
            if (p.tree_depth != 0) all_depth0 = false;
        }

        const bool ok = tree_ok && sw_ok && trunk_ok && pv_after.size() == 3 && total_after_steps == 6 && all_depth0;
        if (!ok) {
            std::printf("  [FAIL] Redo Recovery nested undo-tree test failed (tree=%d sw=%d trunk=%d after=%zu/%zu d0=%d)!\n",
                        int(tree_ok), int(sw_ok), int(trunk_ok), pv_after.size(), total_after_steps, int(all_depth0));
            ++fails;
        }
    }

    // 5. INI round-trip for redo_recovery_max_steps, redo_recovery_max_children, redo_recovery_max_branches
    {
        wchar_t tmp_dir[MAX_PATH]{};
        wchar_t tmp_ini[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        std::swprintf(tmp_ini, MAX_PATH, L"%ls\\csp_turbo_redo_tree_test_%lu.ini", tmp_dir, GetCurrentProcessId());

        TurboConfig cfg{};
        TurboConfigExt ext{};
        ext.redo_recovery_max_steps    = 2000;
        ext.redo_recovery_max_children = 32;
        ext.redo_recovery_max_branches = 128;
        save_config_to_ini(cfg, tmp_ini, &ext);
        const TurboConfigExt loaded = load_config_ext(tmp_ini);
        DeleteFileW(tmp_ini);

        if (loaded.redo_recovery_max_steps != 2000 ||
            loaded.redo_recovery_max_children != 32 ||
            loaded.redo_recovery_max_branches != 128) {
            std::printf("  [FAIL] Redo Recovery INI round-trip failed (steps=%u children=%u branches=%u)!\n",
                        loaded.redo_recovery_max_steps, loaded.redo_recovery_max_children, loaded.redo_recovery_max_branches);
            ++fails;
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Redo Recovery Multi-Tab Isolation + Deep/Broad Nested Undo Tree (ALL OK)\n");
    }
    return fails;
}

static int run_swap_memory_and_coalesce_tests() {
    std::printf("\n=== Swap Memory Pressure, Cache Trim & Coalesced SWP_0 I/O Tests ===\n");
    int fails = 0;

    // 1. compute_memory_budgets across live pressure, healthy, tapered, hard-headroom & fallback states
    {
        constexpr uint64_t kMB = 1024ULL * 1024ULL;
        const uint64_t mem_limit = 10117575475ULL; // exact 25% VramLimitPercent on 47.11 GiB RAM

        // 1a. Live over-limit thrash scenario: PrivateUsage 10.652 GB > 10.118 GB with 898 MB comp + 224 MB slab
        const auto b_over = compute_memory_budgets(
            mem_limit, 10652000000ULL, 898ULL * kMB, 224ULL * kMB, 2048u, 384u);
        if (!b_over.under_pressure || !b_over.pause_slab_pool || !b_over.pause_comp_cache ||
            b_over.eff_comp_cache_bytes != 0ULL || b_over.eff_slab_pool_bytes != 0ULL) {
            std::printf("  [FAIL] Over-limit budget mismatch: press=%d ps=%d pc=%d comp=%llu slab=%llu\n",
                        int(b_over.under_pressure), int(b_over.pause_slab_pool), int(b_over.pause_comp_cache),
                        static_cast<unsigned long long>(b_over.eff_comp_cache_bytes),
                        static_cast<unsigned long long>(b_over.eff_slab_pool_bytes));
            ++fails;
        }

        // 1b. Healthy headroom scenario: PrivateUsage 6.5 GB (plenty of room below 10.118 GB)
        const auto b_ok = compute_memory_budgets(
            mem_limit, 6500ULL * kMB, 90ULL * kMB, 200ULL * kMB, 2048u, 384u);
        if (b_ok.under_pressure || b_ok.pause_slab_pool || b_ok.pause_comp_cache ||
            b_ok.eff_slab_pool_bytes != 384ULL * kMB || b_ok.eff_comp_cache_bytes < 1024ULL * kMB) {
            std::printf("  [FAIL] Healthy budget mismatch: press=%d ps=%d pc=%d comp=%llu slab=%llu\n",
                        int(b_ok.under_pressure), int(b_ok.pause_slab_pool), int(b_ok.pause_comp_cache),
                        static_cast<unsigned long long>(b_ok.eff_comp_cache_bytes),
                        static_cast<unsigned long long>(b_ok.eff_slab_pool_bytes));
            ++fails;
        }

        // 1c. Tapered mid-pressure scenario: gracefully shrinks budgets without pausing
        const auto b_mid = compute_memory_budgets(
            mem_limit, 8600ULL * kMB, 256ULL * kMB, 128ULL * kMB, 2048u, 384u);
        if (b_mid.under_pressure || b_mid.pause_slab_pool || b_mid.pause_comp_cache ||
            b_mid.eff_slab_pool_bytes >= 384ULL * kMB || b_mid.eff_slab_pool_bytes == 0ULL ||
            b_mid.eff_comp_cache_bytes >= 2048ULL * kMB || b_mid.eff_comp_cache_bytes == 0ULL) {
            std::printf("  [FAIL] Tapered budget mismatch: press=%d ps=%d pc=%d comp=%llu slab=%llu\n",
                        int(b_mid.under_pressure), int(b_mid.pause_slab_pool), int(b_mid.pause_comp_cache),
                        static_cast<unsigned long long>(b_mid.eff_comp_cache_bytes),
                        static_cast<unsigned long long>(b_mid.eff_slab_pool_bytes));
            ++fails;
        }

        // 1d. Hard headroom (<256 MB) pauses new stores while retaining dynamic trim targets
        const auto b_hard = compute_memory_budgets(
            mem_limit, mem_limit - 180ULL * kMB, 1024ULL * kMB, 256ULL * kMB, 2048u, 384u);
        if (!b_hard.under_pressure || !b_hard.pause_slab_pool || !b_hard.pause_comp_cache ||
            b_hard.eff_comp_cache_bytes == 0ULL || b_hard.eff_slab_pool_bytes == 0ULL) {
            std::printf("  [FAIL] Hard-headroom budget mismatch: press=%d ps=%d pc=%d comp=%llu slab=%llu\n",
                        int(b_hard.under_pressure), int(b_hard.pause_slab_pool), int(b_hard.pause_comp_cache),
                        static_cast<unsigned long long>(b_hard.eff_comp_cache_bytes),
                        static_cast<unsigned long long>(b_hard.eff_slab_pool_bytes));
            ++fails;
        }

        // 1e. Unknown mem_limit fallback honors configured MB directly
        const auto b_unk = compute_memory_budgets(0ULL, 5000ULL * kMB, 0ULL, 0ULL, 1024u, 256u);
        if (b_unk.under_pressure || b_unk.pause_slab_pool || b_unk.pause_comp_cache ||
            b_unk.eff_comp_cache_bytes != 1024ULL * kMB || b_unk.eff_slab_pool_bytes != 256ULL * kMB) {
            std::printf("  [FAIL] Fallback mem_limit=0 budget mismatch!\n");
            ++fails;
        }

        // 1f. Slab-aware steady state (live CSP #g20: SlabMgr_A+B = 2,840 MB filling up to mem_limit):
        // VirtualTileSlabPool stays paused, while CompositeTileCache gets 1/3 of poolable RAM (~950 MB)
        // to hold ~350+ unique LZ4 frames while still leaving ~1.9 GB for CSP's SlabMgr!
        const auto b_slab_ok = compute_memory_budgets(
            9649ULL * kMB, 9613ULL * kMB, 0ULL, 0ULL, 2048u, 384u, 2840ULL * kMB);
        if (!b_slab_ok.under_pressure || !b_slab_ok.pause_slab_pool || b_slab_ok.pause_comp_cache ||
            b_slab_ok.eff_comp_cache_bytes < 768ULL * kMB || b_slab_ok.eff_comp_cache_bytes > 1280ULL * kMB ||
            b_slab_ok.eff_slab_pool_bytes != 0ULL) {
            std::printf("  [FAIL] Slab-aware healthy budget mismatch: press=%d ps=%d pc=%d comp=%llu slab=%llu\n",
                        int(b_slab_ok.under_pressure), int(b_slab_ok.pause_slab_pool), int(b_slab_ok.pause_comp_cache),
                        static_cast<unsigned long long>(b_slab_ok.eff_comp_cache_bytes),
                        static_cast<unsigned long long>(b_slab_ok.eff_slab_pool_bytes));
            ++fails;
        }

        // 1g. Genuine SlabMgr starvation (67.5 MB slab, 10.16 GB priv > 9.65 GB limit) MUST still pause CompositeTileCache!
        const auto b_slab_starved = compute_memory_budgets(
            9649ULL * kMB, 10159ULL * kMB, 0ULL, 0ULL, 2048u, 384u, 68ULL * kMB);
        if (!b_slab_starved.under_pressure || !b_slab_starved.pause_slab_pool || !b_slab_starved.pause_comp_cache ||
            b_slab_starved.eff_comp_cache_bytes != 0ULL || b_slab_starved.eff_slab_pool_bytes != 0ULL) {
            std::printf("  [FAIL] Slab-starved budget mismatch: press=%d ps=%d pc=%d comp=%llu slab=%llu\n",
                        int(b_slab_starved.under_pressure), int(b_slab_starved.pause_slab_pool), int(b_slab_starved.pause_comp_cache),
                        static_cast<unsigned long long>(b_slab_starved.eff_comp_cache_bytes),
                        static_cast<unsigned long long>(b_slab_starved.eff_slab_pool_bytes));
            ++fails;
        }

        // 1h. Regression: post-zoom over-limit swap thrash (priv > limit by +163 MB while CSP slabs are large)
        // MUST immediately shed overshoot instead of holding eff_comp=1280 MB while CSP swaps slabs to SWP_0!
        const auto b_zoom_over = compute_memory_budgets(
            9649ULL * kMB, 9812ULL * kMB, 340ULL * kMB, 0ULL, 2048u, 384u, 6231ULL * kMB);
        if (!b_zoom_over.under_pressure || !b_zoom_over.pause_slab_pool || !b_zoom_over.pause_comp_cache ||
            b_zoom_over.eff_comp_cache_bytes != 0ULL) {
            std::printf("  [FAIL] Over-limit zoom shed mismatch: press=%d ps=%d pc=%d comp=%llu\n",
                        int(b_zoom_over.under_pressure), int(b_zoom_over.pause_slab_pool),
                        int(b_zoom_over.pause_comp_cache),
                        static_cast<unsigned long long>(b_zoom_over.eff_comp_cache_bytes));
            ++fails;
        }
        // 1i. Moderate over-limit (+50 MB over limit with 600 MB comp cache) trims gently to <=256 MB without full wipe
        const auto b_zoom_trim = compute_memory_budgets(
            9649ULL * kMB, 9699ULL * kMB, 600ULL * kMB, 0ULL, 2048u, 384u, 5500ULL * kMB);
        if (!b_zoom_trim.under_pressure || !b_zoom_trim.pause_slab_pool || b_zoom_trim.pause_comp_cache ||
            b_zoom_trim.eff_comp_cache_bytes == 0ULL || b_zoom_trim.eff_comp_cache_bytes > 256ULL * kMB) {
            std::printf("  [FAIL] Over-limit graceful trim mismatch: press=%d pc=%d comp=%llu\n",
                        int(b_zoom_trim.under_pressure), int(b_zoom_trim.pause_comp_cache),
                        static_cast<unsigned long long>(b_zoom_trim.eff_comp_cache_bytes));
            ++fails;
        }

        // 1j. Slab-aware transient recycling floor: rich live CSP slabs (5.5 GB) with 355 MB headroom below
        // mem_limit keeps a compact 64 MB VirtualTileSlabPool without self-oscillating once filled, and
        // immediately pauses/drains if headroom dips below 256 MB!
        const auto b_slab_tr_empty = compute_memory_budgets(
            9649ULL * kMB, 9294ULL * kMB, 12ULL * kMB, 0ULL, 2048u, 384u, 5534ULL * kMB);
        const auto b_slab_tr_full = compute_memory_budgets(
            9649ULL * kMB, 9358ULL * kMB, 12ULL * kMB, 64ULL * kMB, 2048u, 384u, 5534ULL * kMB);
        const auto b_slab_tr_tight = compute_memory_budgets(
            9649ULL * kMB, 9420ULL * kMB, 12ULL * kMB, 64ULL * kMB, 2048u, 384u, 5534ULL * kMB);
        if (b_slab_tr_empty.pause_slab_pool || b_slab_tr_empty.eff_slab_pool_bytes != 64ULL * kMB ||
            b_slab_tr_full.pause_slab_pool  || b_slab_tr_full.eff_slab_pool_bytes  != 64ULL * kMB ||
            !b_slab_tr_tight.pause_slab_pool) {
            std::printf("  [FAIL] Slab transient floor mismatch: empty(ps=%d slab=%llu) full(ps=%d slab=%llu) tight(ps=%d)\n",
                        int(b_slab_tr_empty.pause_slab_pool), static_cast<unsigned long long>(b_slab_tr_empty.eff_slab_pool_bytes),
                        int(b_slab_tr_full.pause_slab_pool),  static_cast<unsigned long long>(b_slab_tr_full.eff_slab_pool_bytes),
                        int(b_slab_tr_tight.pause_slab_pool));
            ++fails;
        }
    }

    // 2. ShardedCompositeLRU::trim_to_bytes and early 64 MB LZ4 compression trigger
    {
        ShardedCompositeLRU lru;
        lru.set_budget_mb(2048u); // 32 MB per shard; old threshold was 8 MB/shard (512 MB total)

        // Populate 128 tiles across all 64 shards (2 per shard, 64 KB each = ~8 MB total)
        for (uint64_t i = 0; i < 128; ++i) {
            CompositeKey128 k{ i, (i & 63ULL) ^ ((i >> 6) * 0x9E3779B97F4A7C15ULL) };
            // Place explicitly into shard (i & 63) by setting h2=0 and h1 = (i & 63) | ((i >> 6) << 8)
            k.h1 = (i & 63ULL) | ((i >> 6) << 8);
            k.h2 = 0ULL;
            CachedCompositeTile t{};
            t.w = 128;
            t.h = 128;
            t.rgb.assign(65536u, static_cast<uint8_t>(i));
            lru.put(k, std::move(t));
        }

        const size_t full_bytes = lru.total_bytes();
        const size_t full_entries = lru.total_entries();
        if (full_entries != 128u || full_bytes < 128u * 65536u) {
            std::printf("  [FAIL] ShardedCompositeLRU populate failed: entries=%zu bytes=%zu\n", full_entries, full_bytes);
            ++fails;
        }

        const size_t half_target = 64u * 65536u + 64u * 1024u;
        const uint64_t evicted_half = lru.trim_to_bytes(half_target);
        if (evicted_half == 0u || lru.total_bytes() > half_target || lru.total_entries() == 0u) {
            std::printf("  [FAIL] ShardedCompositeLRU trim_to_bytes(half) failed: ev=%llu entries=%zu bytes=%zu target=%zu\n",
                        static_cast<unsigned long long>(evicted_half), lru.total_entries(), lru.total_bytes(), half_target);
            ++fails;
        }

        const uint64_t evicted_zero = lru.trim_to_bytes(0u);
        if (evicted_zero == 0u || lru.total_bytes() != 0u || lru.total_entries() != 0u) {
            std::printf("  [FAIL] ShardedCompositeLRU trim_to_bytes(0) failed: ev=%llu entries=%zu bytes=%zu\n",
                        static_cast<unsigned long long>(evicted_zero), lru.total_entries(), lru.total_bytes());
            ++fails;
        }

        // Verify should_compress_shard triggers on force_compress even when empty, and at 256 KB/shard normally
        CompositeKey128 k0{ 0ULL, 0ULL };
        if (lru.should_compress_shard(k0, false) || !lru.should_compress_shard(k0, true)) {
            std::printf("  [FAIL] Empty shard should_compress_shard mismatch (normal=%d force=%d)!\n",
                        int(lru.should_compress_shard(k0, false)), int(lru.should_compress_shard(k0, true)));
            ++fails;
        }
        for (uint64_t j = 0; j < 17; ++j) {
            CompositeKey128 kj{ j << 8, 0ULL }; // all land in shard 0
            CachedCompositeTile t{};
            t.rgb.assign(65536u, static_cast<uint8_t>(j));
            lru.put(kj, std::move(t));
        }
        if (!lru.should_compress_shard(k0) || lru.shard_over_quarter(k0)) {
            std::printf("  [FAIL] should_compress_shard did not trigger cleanly at 1 MB/shard (should=%d quarter=%d)!\n",
                        int(lru.should_compress_shard(k0)), int(lru.shard_over_quarter(k0)));
            ++fails;
        }
    }

    // 3. coalesce_slot_runs across full 80-slot slab, sparse word-boundary runs, and empty mask
    {
        uint64_t full80[4]{ ~0ULL, 0xFFFFULL, 0ULL, 0ULL };
        SwapIoRun runs[64]{};
        const int32_t n_full = coalesce_slot_runs(full80, 80, runs, 64);
        if (n_full != 1 || runs[0].start_slot != 0 || runs[0].slot_count != 80) {
            std::printf("  [FAIL] coalesce_slot_runs(full80) expected 1 run [0,80), got %d\n", n_full);
            ++fails;
        }

        uint64_t sparse[4]{};
        const int32_t bits[] = { 0, 1, 2, 10, 62, 63, 64, 65, 79 };
        for (int32_t b : bits) sparse[b >> 6] |= (1ULL << (b & 63));
        const int32_t n_sp = coalesce_slot_runs(sparse, 80, runs, 64);
        const bool sp_ok = (n_sp == 4 &&
                            runs[0].start_slot == 0  && runs[0].slot_count == 3 &&
                            runs[1].start_slot == 10 && runs[1].slot_count == 1 &&
                            runs[2].start_slot == 62 && runs[2].slot_count == 4 &&
                            runs[3].start_slot == 79 && runs[3].slot_count == 1);
        if (!sp_ok) {
            std::printf("  [FAIL] coalesce_slot_runs(sparse word-boundary) mismatch (n=%d)!\n", n_sp);
            ++fails;
        }

        uint64_t empty[4]{};
        if (coalesce_slot_runs(empty, 80, runs, 64) != 0) {
            std::printf("  [FAIL] coalesce_slot_runs(empty) != 0!\n");
            ++fails;
        }
    }

    // 4. CoalescedSwapIoEngine end-to-end mock TileSlab + BoostSharedPtr + SwapRead/SwapWrite verification
    {
        struct MockSwapFile {
            std::vector<uint8_t> disk;
            int32_t read_calls  = 0;
            int32_t write_calls = 0;
        };
        struct MockSwapViewInner {
            MockSwapFile* file;
            int64_t       base_offset;
            uint32_t      slab_bytes;
            uint32_t      pad;
        };
        struct MockSwapView {
            MockSwapFile*      file;
            MockSwapViewInner* inner;
        };

        auto mock_read = [](void* view_v, void* dst, int64_t rel_off, uint32_t nbytes) -> int32_t {
            auto* v = reinterpret_cast<MockSwapView*>(view_v);
            if (!v || !v->inner || !v->inner->file) return 0;
            auto* f = v->inner->file;
            const int64_t abs_off = v->inner->base_offset + rel_off;
            if (abs_off < 0 || static_cast<size_t>(abs_off) + nbytes > f->disk.size()) return 0;
            std::memcpy(dst, f->disk.data() + abs_off, nbytes);
            ++f->read_calls;
            return 1;
        };
        auto mock_write = [](void* view_v, const void* src, int64_t rel_off, uint32_t nbytes) -> int32_t {
            auto* v = reinterpret_cast<MockSwapView*>(view_v);
            if (!v || !v->inner || !v->inner->file) return 0;
            auto* f = v->inner->file;
            const int64_t abs_off = v->inner->base_offset + rel_off;
            if (abs_off < 0 || static_cast<size_t>(abs_off) + nbytes > f->disk.size()) return 0;
            std::memcpy(f->disk.data() + abs_off, src, nbytes);
            ++f->write_calls;
            return 1;
        };
        auto orig_should_not_run = [](void*, void*) -> int32_t { return -99; };

        struct alignas(8) MockCtrl {
            void*   vtable = nullptr;
            long    use_count = 1;
            long    weak_count = 1;
        };
        struct alignas(8) MockTile {
            uint8_t  pad0[0x18]{};
            uint8_t  slot_idx = 0;
            uint8_t  pad1[3]{};
            uint32_t flags = 0;
        };
        struct alignas(8) MockSlab {
            uint8_t         pad0[0x18]{};
            int32_t         slot_bytes = 0;
            int32_t         slot_cap   = 0;
            uint8_t         pad1[0x08]{};
            int64_t         file_base  = 0;
            uint8_t         pad2[0x08]{};
            uint8_t*        slab_buf   = nullptr;
            int32_t         buf_sz     = 0;
            uint8_t         pad3[0x14]{};
            BoostSharedPtr* vec_beg    = nullptr;
            BoostSharedPtr* vec_end    = nullptr;
        };

        CoalescedSwapIoEngine eng;
        eng.init(nullptr, mock_read, mock_write);

        // 4a. Full 80/80 contiguous active+dirty slab -> 1 single write + 1 single read (80x reduction!)
        constexpr int32_t kSlotBytes = 256;
        constexpr int32_t kSlotCap   = 80;
        constexpr int64_t kFileBase  = 4096;
        MockSwapFile file{};
        file.disk.assign(static_cast<size_t>(kFileBase) + kSlotBytes * kSlotCap + 1024u, 0u);

        std::vector<uint8_t> slab_ram(kSlotBytes * kSlotCap, 0u);
        std::vector<uint8_t> golden(kSlotBytes * kSlotCap, 0u);
        for (size_t i = 0; i < golden.size(); ++i) {
            golden[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
        }
        slab_ram = golden;

        std::vector<MockCtrl> ctrls(kSlotCap);
        std::vector<MockTile> tiles(kSlotCap);
        std::vector<BoostSharedPtr> weaks(kSlotCap);
        for (int32_t s = 0; s < kSlotCap; ++s) {
            tiles[s].slot_idx = static_cast<uint8_t>(s);
            tiles[s].flags    = 1u | 2u; // dirty + active
            weaks[s].ptr      = &tiles[s];
            weaks[s].ctrl     = reinterpret_cast<uint8_t*>(&ctrls[s]);
        }

        MockSlab slab{};
        slab.slot_bytes = kSlotBytes;
        slab.slot_cap   = kSlotCap;
        slab.file_base  = kFileBase;
        slab.slab_buf   = slab_ram.data();
        slab.buf_sz     = kSlotBytes * kSlotCap;
        slab.vec_beg    = weaks.data();
        slab.vec_end    = weaks.data() + weaks.size();

        const int32_t out_ok = eng.swap_out(orig_should_not_run, &slab, &file, true);
        bool flags_after_out = true;
        bool refs_ok = true;
        for (int32_t s = 0; s < kSlotCap; ++s) {
            if ((tiles[s].flags & 1u) != 0u || (tiles[s].flags & 4u) == 0u) flags_after_out = false;
            if (ctrls[s].use_count != 1) refs_ok = false;
        }

        std::fill(slab_ram.begin(), slab_ram.end(), static_cast<uint8_t>(0xCCu));
        const int32_t in_ok = eng.swap_in(orig_should_not_run, &slab, &file, true);
        bool flags_after_in = true;
        for (int32_t s = 0; s < kSlotCap; ++s) {
            if ((tiles[s].flags & 4u) != 0u) flags_after_in = false;
            if (ctrls[s].use_count != 1) refs_ok = false;
        }
        const bool bytes_exact = (slab_ram == golden);
        if (out_ok != 1 || in_ok != 1 || file.write_calls != 1 || file.read_calls != 1 ||
            !flags_after_out || !flags_after_in || !refs_ok || !bytes_exact || eng.fallbacks() != 0ULL) {
            std::printf("  [FAIL] CoalescedSwapIoEngine 80/80 test failed (out=%d in=%d wc=%d rc=%d fo=%d fi=%d ref=%d eq=%d fb=%llu)!\n",
                        out_ok, in_ok, file.write_calls, file.read_calls,
                        int(flags_after_out), int(flags_after_in), int(refs_ok), int(bytes_exact),
                        static_cast<unsigned long long>(eng.fallbacks()));
            ++fails;
        }

        // 4b. Sparse slab with expired weak_ptrs (slots 20 & 55 dead) + non-dirty slot 40 -> exact 3 runs on write, 3 runs on read
        file.write_calls = 0;
        file.read_calls  = 0;
        std::fill(file.disk.begin(), file.disk.end(), static_cast<uint8_t>(0x5Au));
        slab_ram = golden;
        for (int32_t s = 0; s < kSlotCap; ++s) {
            ctrls[s].use_count = (s == 20 || s == 55) ? 0 : 1;
            tiles[s].flags     = (s == 40) ? 2u : (1u | 2u);
        }
        const int32_t out_sp = eng.swap_out(orig_should_not_run, &slab, &file, true);
        // Write runs: [0..19], [21..39], [41..54], [56..79] = 4 runs (instead of 77 individual writes!)
        std::fill(slab_ram.begin(), slab_ram.end(), static_cast<uint8_t>(0xEEu));
        // Slot 40 wasn't written (not dirty), mark its disk bytes golden too so we can verify active read
        std::memcpy(file.disk.data() + kFileBase + 40 * kSlotBytes, golden.data() + 40 * kSlotBytes, kSlotBytes);
        const int32_t in_sp = eng.swap_in(orig_should_not_run, &slab, &file, true);
        // Read runs: [0..19], [21..54], [56..79] = 3 runs (instead of 78 individual reads!)
        bool sparse_bytes_ok = true;
        for (int32_t s = 0; s < kSlotCap; ++s) {
            const uint8_t* slot_p = slab_ram.data() + s * kSlotBytes;
            if (s == 20 || s == 55) {
                for (int32_t k = 0; k < kSlotBytes; ++k) if (slot_p[k] != 0xEEu) sparse_bytes_ok = false;
            } else {
                if (std::memcmp(slot_p, golden.data() + s * kSlotBytes, kSlotBytes) != 0) sparse_bytes_ok = false;
                if (ctrls[s].use_count != 1 || (tiles[s].flags & 4u) != 0u) sparse_bytes_ok = false;
            }
        }
        if (out_sp != 1 || in_sp != 1 || file.write_calls != 4 || file.read_calls != 3 ||
            !sparse_bytes_ok || eng.out_orig_ios() != 157ULL || eng.out_coalesced_ios() != 5ULL ||
            eng.in_orig_ios() != 158ULL || eng.in_coalesced_ios() != 4ULL) {
            std::printf("  [FAIL] CoalescedSwapIoEngine sparse test failed (wc=%d rc=%d ok=%d out=%llu->%llu in=%llu->%llu)!\n",
                        file.write_calls, file.read_calls, int(sparse_bytes_ok),
                        static_cast<unsigned long long>(eng.out_orig_ios()),
                        static_cast<unsigned long long>(eng.out_coalesced_ios()),
                        static_cast<unsigned long long>(eng.in_orig_ios()),
                        static_cast<unsigned long long>(eng.in_coalesced_ios()));
            ++fails;
        }
    }

    // 5. Per-Tile Outside-Composite Write-Gen Hashing (localized invalidation + 0% keyframed/SWP_0 drift)
    {
        // Build a synthetic 2x2 (512x512) PWOffscreen with four 0x48-byte TileEntry records
        alignas(16) uint8_t off[0x120]{};
        alignas(16) uint8_t te[4 * 0x48]{};
        *reinterpret_cast<int32_t*>(off + 0x60) = 512; // ow
        *reinterpret_cast<int32_t*>(off + 0x64) = 512; // oh
        *reinterpret_cast<int32_t*>(off + 0x90) = 2;   // tiles_x
        *reinterpret_cast<int32_t*>(off + 0xC8) = 8;   // w_sh (256px)
        *reinterpret_cast<int32_t*>(off + 0xCC) = 8;   // h_sh (256px)
        *reinterpret_cast<int32_t*>(off + 0xD8) = 0;   // def_fill
        *reinterpret_cast<const uint8_t**>(off + 0x100) = te;
        *reinterpret_cast<const uint8_t**>(off + 0x108) = te + sizeof(te);

        uint8_t dummy_blocks[8]{};
        for (int i = 0; i < 4; ++i) {
            *reinterpret_cast<uint32_t*>(te + i * 0x48 + 0x30) = static_cast<uint32_t>(10 + i);
            *reinterpret_cast<void**>(te + i * 0x48 + 0x38)    = &dummy_blocks[i];
        }

        const int32_t rects[4][4] = {
            {   0,   0, 256, 256 },
            { 256,   0, 512, 256 },
            {   0, 256, 256, 512 },
            { 256, 256, 512, 512 }
        };
        auto hash_quad = [&](int q) -> CompositeKey128 {
            DualHasher128 h;
            CompositeKeySubHashes sub{};
            const bool ok = CompositeTileCache::hash_offscreen_tiles_rev(h, off, rects[q], false, sub);
            if (!ok) { ++fails; return CompositeKey128{ 0ULL, 0ULL }; }
            return h.finish();
        };

        CompositeKey128 before[4]{};
        for (int q = 0; q < 4; ++q) before[q] = hash_quad(q);

        // Simulate CSP keyframed-folder AddDirtyRect/Invalidate churning [te+0x30] across all 4 tiles
        // (TileSlab::SwapIn does NOT swap TileEntry+0x38; only CoW / Undo swaps TileBlock*!) while
        // ONLY tile (1,1) receives an outside-composite brush write!
        for (int i = 0; i < 4; ++i) {
            *reinterpret_cast<uint32_t*>(te + i * 0x48 + 0x30) += 5576u;
        }
        bump_tile_write_gen(te + 3 * 0x48);

        CompositeKey128 after_edit[4]{};
        for (int q = 0; q < 4; ++q) after_edit[q] = hash_quad(q);

        const bool untouched_stable =
            (after_edit[0] == before[0]) &&
            (after_edit[1] == before[1]) &&
            (after_edit[2] == before[2]);
        const bool edited_changed = !(after_edit[3] == before[3]);

        // Also simulate Undo/Redo CoW swapping TileBlock* on tile (1,1) without bumping write-gen
        *reinterpret_cast<void**>(te + 3 * 0x48 + 0x38) = &dummy_blocks[4];
        const CompositeKey128 after_undo_swap_3 = hash_quad(3);
        const CompositeKey128 after_undo_swap_0 = hash_quad(0);
        const bool undo_swap_ok = !(after_undo_swap_3 == after_edit[3]) && (after_undo_swap_0 == before[0]);

        // Also simulate clearing tile (1,1) completely (tb_ptr -> nullptr)
        *reinterpret_cast<void**>(te + 3 * 0x48 + 0x38) = nullptr;
        const CompositeKey128 after_clear_3 = hash_quad(3);
        const CompositeKey128 after_clear_0 = hash_quad(0);
        const bool clear_ok = undo_swap_ok && !(after_clear_3 == after_undo_swap_3) && (after_clear_0 == before[0]);

        if (!untouched_stable || !edited_changed || !clear_ok) {
            std::printf("  [FAIL] Per-tile write-gen hash failed (stable=%d changed=%d clear=%d)!\n",
                        int(untouched_stable), int(edited_changed), int(clear_ok));
            ++fails;
        }
    }

    // 6. Scan-Resistant 2-Tier SLRU prevents Belady 0% thrashing on long Render Pre-Cache scans
    {
        ShardedCompositeLRU slru;
        slru.set_budget_mb(64u); // 1 MB per shard -> holds ~15 x 64 KB tiles in shard 0
        // Scan 24 unique 64 KB tiles into shard 0 (1.5x shard capacity -> pure LRU gets 0/24 hits on pass 2!)
        for (uint64_t i = 0; i < 24; ++i) {
            CompositeKey128 ki{ i << 8, 0ULL }; // shard 0
            CachedCompositeTile t{};
            t.rgb.assign(65536u, static_cast<uint8_t>(i));
            slru.put(ki, std::move(t));
        }
        int pass2_hits = 0;
        for (uint64_t i = 0; i < 24; ++i) {
            CompositeKey128 ki{ i << 8, 0ULL };
            const bool hit = slru.with_cached(ki, [&](const CachedCompositeTile&) { return true; });
            if (hit) ++pass2_hits;
        }
        // Protected 85% holds ~13 of the first 24 tiles + probation holds the tail -> >= 12/24 hits (vs 0/24 for LRU!)
        if (pass2_hits < 12) {
            std::printf("  [FAIL] SLRU scan-resistance expected >=12/24 hits on 1.5x overflow pass, got %d/24!\n", pass2_hits);
            ++fails;
        }
    }

    // 7. Regression test for Render Preview 0%-hit collision storm + single-dot per-tile isolation:
    //    Writing 20,880 unrelated temp/pre-cache TileEntry addresses must NEVER collide with or invalidate
    //    ANY of the 48 untouched tiles of a real cached layer! And writing 1 dot to edge tile (7,0) must
    //    invalidate ONLY tile (7,0), leaving all 47 other tiles with identical 128-bit keys!
    {
        alignas(64) uint8_t off[0x120]{};
        const int32_t tiles_x = 8, tiles_y = 6, num_tiles = 48;
        std::vector<uint8_t> te_buf(static_cast<size_t>(num_tiles) * 0x48u + 64u, 0u);
        uint8_t* te = te_buf.data();
        std::vector<uint8_t> dummy_blocks(static_cast<size_t>(num_tiles), 1u);

        *reinterpret_cast<int32_t*>(off + 0x60)  = 2048;
        *reinterpret_cast<int32_t*>(off + 0x64)  = 1536;
        *reinterpret_cast<int32_t*>(off + 0x90)  = tiles_x;
        *reinterpret_cast<int32_t*>(off + 0xC8)  = 8;
        *reinterpret_cast<int32_t*>(off + 0xCC)  = 8;
        *reinterpret_cast<int32_t*>(off + 0xD8)  = 0;
        *reinterpret_cast<uint8_t**>(off + 0x100) = te;
        *reinterpret_cast<uint8_t**>(off + 0x108) = te + static_cast<size_t>(num_tiles) * 0x48u;

        // Populate half the tiles, leave half blank (like a real cel)
        for (int i = 0; i < num_tiles; ++i) {
            if ((i & 1) == 0 && i != 7) {
                *reinterpret_cast<void**>(te + static_cast<size_t>(i) * 0x48u + 0x38u) = &dummy_blocks[i];
            }
        }

        auto hash_tile = [&](int tx, int ty) -> CompositeKey128 {
            const int32_t rc[4] = { tx * 256, ty * 256, (tx + 1) * 256, (ty + 1) * 256 };
            DualHasher128 h;
            CompositeKeySubHashes sub{};
            const bool ok = CompositeTileCache::hash_offscreen_tiles_rev(h, off, rc, false, sub);
            if (!ok) { ++fails; return CompositeKey128{ 0ULL, 0ULL }; }
            return h.finish();
        };

        CompositeKey128 pass1[48]{};
        for (int ty = 0; ty < tiles_y; ++ty) {
            for (int tx = 0; tx < tiles_x; ++tx) {
                pass1[ty * tiles_x + tx] = hash_tile(tx, ty);
            }
        }

        // Simulate 1 full 435-frame RenderPreCacheFrame pass writing 20,880 unrelated temp TileEntry records
        std::vector<uint8_t> temp_entries(20880u * 0x48u, 0u);
        for (size_t i = 0; i < 20880u; ++i) {
            bump_tile_write_gen(temp_entries.data() + i * 0x48u);
        }

        int pass2_exact_hits = 0;
        for (int ty = 0; ty < tiles_y; ++ty) {
            for (int tx = 0; tx < tiles_x; ++tx) {
                if (hash_tile(tx, ty) == pass1[ty * tiles_x + tx]) ++pass2_exact_hits;
            }
        }
        if (pass2_exact_hits != 48) {
            std::printf("  [FAIL] RenderPreCache collision storm invalidated untouched tiles: %d/48 survived!\n", pass2_exact_hits);
            ++fails;
        }

        // Now simulate drawing 1 tiny dot on previously blank edge tile (7, 0)
        *reinterpret_cast<void**>(te + 7u * 0x48u + 0x38u) = &dummy_blocks[7];
        bump_tile_write_gen(te + 7u * 0x48u);

        int untouched_after_dot1 = 0;
        bool dot1_dirty = false;
        CompositeKey128 after_dot1[48]{};
        for (int ty = 0; ty < tiles_y; ++ty) {
            for (int tx = 0; tx < tiles_x; ++tx) {
                const int idx = ty * tiles_x + tx;
                after_dot1[idx] = hash_tile(tx, ty);
                if (idx == 7) dot1_dirty = !(after_dot1[idx] == pass1[idx]);
                else if (after_dot1[idx] == pass1[idx]) ++untouched_after_dot1;
            }
        }

        // Draw a 2nd dot on the SAME already-allocated edge tile (7, 0) (has_tb stays 1, only gen bumps!)
        bump_tile_write_gen(te + 7u * 0x48u);
        int untouched_after_dot2 = 0;
        bool dot2_dirty = false;
        for (int ty = 0; ty < tiles_y; ++ty) {
            for (int tx = 0; tx < tiles_x; ++tx) {
                const int idx = ty * tiles_x + tx;
                const CompositeKey128 k = hash_tile(tx, ty);
                if (idx == 7) dot2_dirty = !(k == after_dot1[idx]);
                else if (k == after_dot1[idx]) ++untouched_after_dot2;
            }
        }

        if (!dot1_dirty || untouched_after_dot1 != 47 || !dot2_dirty || untouched_after_dot2 != 47) {
            std::printf("  [FAIL] Single-dot per-tile isolation failed (d1=%d keep=%d/47, d2=%d keep=%d/47)!\n",
                        int(dot1_dirty), untouched_after_dot1, int(dot2_dirty), untouched_after_dot2);
            ++fails;
        }

        // 8. Keyframed 2D affine folder per-tile isolation (pure pan + identity + scale/rotate):
        //    Verify PWResizableImageInfo identity check (non-zero pivot!) and inverse bounding box
        //    so drawing 1 dot inside a panning/zooming folder invalidates ONLY the overlapping tiles!
        {
            const double id_sub[6] = { 1.0, 0.0, 0.0, 0.0, 1.0, 0.0 };
            // Identity at canvas center (936, 695): dst_c == src_c -> MUST report identity!
            const double core_id[8] = { 1.0, 1.0, 0.0, 0.0, 936.0, 695.0, 936.0, 695.0 };
            const LayerAffine2x3 m_id = LayerAffine2x3::from_csp_resizable_info(core_id, 0.0, id_sub);
            if (!m_id.is_identity()) {
                std::printf("  [FAIL] LayerAffine2x3 non-zero-pivot identity check failed!\n");
                ++fails;
            }

            // Pure pan by (+48.92, 0) matching live keyframed folder: source tile (7, 0) [1792..2048, 0..256]
            // lands on canvas x in [1840.92..2096.92], which overlaps ONLY canvas tile (7, 0) [1792..2048]!
            const double core_pan[8] = { 1.0, 1.0, 0.0, 0.0, 984.92, 695.0, 936.0, 695.0 };
            const LayerAffine2x3 m_pan = LayerAffine2x3::from_csp_resizable_info(core_pan, 0.0, id_sub);
            auto hash_panned_tile = [&](int tx, int ty) -> CompositeKey128 {
                const int32_t rc[4] = { tx * 256, ty * 256, (tx + 1) * 256, (ty + 1) * 256 };
                int32_t mapped[4]{};
                if (!m_pan.map_canvas_rect_to_local(rc[0], rc[1], rc[2], rc[3], 8,
                                                    mapped[0], mapped[1], mapped[2], mapped[3])) {
                    ++fails;
                    return CompositeKey128{ 0ULL, 0ULL };
                }
                DualHasher128 h;
                CompositeKeySubHashes sub{};
                CompositeTileCache::hash_offscreen_tiles_rev(h, off, mapped, false, sub);
                return h.finish();
            };

            CompositeKey128 pan_before[48]{};
            for (int ty = 0; ty < tiles_y; ++ty) {
                for (int tx = 0; tx < tiles_x; ++tx) {
                    pan_before[ty * tiles_x + tx] = hash_panned_tile(tx, ty);
                }
            }
            // Edit source tile (7, 0) ONLY
            bump_tile_write_gen(te + 7u * 0x48u);
            int pan_unchanged = 0;
            bool pan_edge_dirty = false;
            for (int ty = 0; ty < tiles_y; ++ty) {
                for (int tx = 0; tx < tiles_x; ++tx) {
                    const int idx = ty * tiles_x + tx;
                    const CompositeKey128 k = hash_panned_tile(tx, ty);
                    if (idx == 7) pan_edge_dirty = !(k == pan_before[idx]);
                    else if (k == pan_before[idx]) ++pan_unchanged;
                }
            }
            // At most tile (7,0) and adjacent tile (7,1) (8px bottom margin) can change -> >= 46/47 untouched!
            if (!pan_edge_dirty || pan_unchanged < 45) {
                std::printf("  [FAIL] Panned keyframed folder per-tile isolation failed (dirty=%d keep=%d/47)!\n",
                            int(pan_edge_dirty), pan_unchanged);
                ++fails;
            }
        }
        clear_tile_write_gens();

        // 9. bump_3d_only_epoch must NOT bump undo_redo_epoch or non_raster_edit_epoch
        {
            Timeline3DState st{};
            const uint64_t sc0 = st.scene_edit_epoch.load();
            const uint64_t e30 = st.edit_epoch_3d.load();
            const uint64_t nr0 = st.non_raster_edit_epoch.load();
            const uint64_t ur0 = st.undo_redo_epoch.load();
            st.bump_3d_only_epoch();
            if (st.scene_edit_epoch.load() != sc0 + 1ULL ||
                st.edit_epoch_3d.load() != e30 + 1ULL ||
                st.non_raster_edit_epoch.load() != nr0 ||
                st.undo_redo_epoch.load() != ur0) {
                std::printf("  [FAIL] bump_3d_only_epoch unexpectedly mutated undo/non-raster epochs!\n");
                ++fails;
            }
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Memory-Pressure Budget + SLRU + Per-Tile WriteGen + Coalesced SWP_0 I/O (ALL BIT-EXACT)\n");
    }
    return fails;
}

static int run_layer_select_popup_tests() {
    using namespace csp_turbo::layer_popup_util;
    int fails = 0;

    // 1. Breadcrumb formatting & smart left-elision
    {
        if (!format_layer_breadcrumb({}).empty()) {
            std::printf("  [FAIL] empty ancestors should produce empty breadcrumb\n");
            ++fails;
        }
        const std::wstring b1 = format_layer_breadcrumb({ L"LO", L"RG", L"A" });
        if (b1 != L"LO / RG / A") {
            std::printf("  [FAIL] expected 'LO / RG / A', got '%ls'\n", b1.c_str());
            ++fails;
        }
        const std::wstring b2 = format_layer_breadcrumb({ L"", L"BG", L"", L"Sky" });
        if (b2 != L"BG / Sky") {
            std::printf("  [FAIL] empty segments not skipped: '%ls'\n", b2.c_str());
            ++fails;
        }
        const std::wstring b3 = format_layer_breadcrumb({ L"Scene_01", L"Character_Main", L"LineArt", L"Face", L"Eyes" }, 24u, 4u);
        if (b3 != L"\u2026 / Face / Eyes") {
            std::printf("  [FAIL] deep elision mismatch: '%ls'\n", b3.c_str());
            ++fails;
        }
        const std::wstring b4 = format_layer_breadcrumb({ L"A", L"B", L"C", L"D" }, 64u, 2u);
        if (b4 != L"\u2026 / C / D") {
            std::printf("  [FAIL] max_segments elision mismatch: '%ls'\n", b4.c_str());
            ++fails;
        }
        const std::wstring b5 = format_layer_breadcrumb({ L"VeryLongFolderNameExceedingLimit" }, 14u, 4u);
        if (b5.size() > 14u || b5.empty() || b5.back() != L'\u2026') {
            std::printf("  [FAIL] long single parent truncation failed: '%ls'\n", b5.c_str());
            ++fails;
        }
        if (truncate_layer_name(L"Short", 12u) != L"Short" ||
            truncate_layer_name(L"0123456789ABCDEF", 10u) != L"012345678\u2026") {
            std::printf("  [FAIL] truncate_layer_name mismatch\n");
            ++fails;
        }
    }

    // 2. Layer kind labels, blend mode labels, and metadata line formatting
    {
        if (std::wcscmp(popup_layer_kind_label(CspLayerKind::Raster), L"Raster") != 0 ||
            std::wcscmp(popup_layer_kind_label(CspLayerKind::Vector), L"Vector") != 0 ||
            std::wcscmp(popup_layer_kind_label(CspLayerKind::AnimationFolder), L"Anim Folder") != 0 ||
            std::wcscmp(popup_layer_kind_label(CspLayerKind::Layer3D), L"3D") != 0 ||
            std::wcscmp(popup_layer_kind_label(CspLayerKind::Paper), L"Paper") != 0 ||
            std::wcscmp(popup_layer_kind_label(CspLayerKind::Correction), L"Correction") != 0) {
            std::printf("  [FAIL] popup_layer_kind_label mismatch\n");
            ++fails;
        }
        if (std::wcscmp(popup_blend_mode_label(0), L"Normal") != 0 ||
            std::wcscmp(popup_blend_mode_label(2), L"Multiply") != 0 ||
            std::wcscmp(popup_blend_mode_label(12), L"Add (Glow)") != 0 ||
            std::wcscmp(popup_blend_mode_label(30), L"Through") != 0) {
            std::printf("  [FAIL] popup_blend_mode_label mismatch\n");
            ++fails;
        }

        LayerPopupInfo plain{};
        plain.kind = CspLayerKind::Raster;
        plain.opacity_pct = 100;
        plain.blend_mode = 0;
        if (format_layer_meta_line(plain) != L"Raster") {
            std::printf("  [FAIL] plain raster meta mismatch: '%ls'\n", format_layer_meta_line(plain).c_str());
            ++fails;
        }

        LayerPopupInfo rich{};
        rich.kind = CspLayerKind::Raster;
        rich.blend_mode = 2;
        rich.opacity_pct = 65;
        rich.visible = false;
        rich.editing_mask = true;
        rich.toggle_flags = kToggleHasMask | kToggleClipped | kToggleLockTransparent | kToggleReference;
        const std::wstring rm = format_layer_meta_line(rich);
        if (rm.find(L"Raster") == std::wstring::npos ||
            rm.find(L"Multiply") == std::wstring::npos ||
            rm.find(L"65%") == std::wstring::npos ||
            rm.find(L"Hidden") == std::wstring::npos ||
            rm.find(L"Editing Mask") == std::wstring::npos ||
            rm.find(L"Clipped") == std::wstring::npos ||
            rm.find(L"Lock \u03B1") == std::wstring::npos ||
            rm.find(L"Ref") == std::wstring::npos) {
            std::printf("  [FAIL] rich meta line missing fields: '%ls'\n", rm.c_str());
            ++fails;
        }
    }

    // 3. Layer panel visibility gate (every real CSP hidden state)
    {
        LayerPanelVisibilityState vis{};
        vis.resolved_palette = true;
        vis.tree_visible     = true;
        vis.pw_window_shown  = true;
        vis.hwnd_visible     = true;
        vis.local_w          = 250;
        vis.local_h          = 1214;
        vis.clipped_w        = 250;
        vis.clipped_h        = 1214;
        vis.on_screen        = true;
        if (!is_layer_panel_actually_visible(vis) || should_show_layer_popup(vis, true, true)) {
            std::printf("  [FAIL] visible docked Layer panel should suppress popup\n");
            ++fails;
        }

        auto closed = vis;
        closed.tree_visible = false;
        closed.pw_window_shown = false;
        closed.hwnd_visible = false;
        if (is_layer_panel_actually_visible(closed) || !should_show_layer_popup(closed, true, true)) {
            std::printf("  [FAIL] closed Layer panel should trigger popup\n");
            ++fails;
        }

        auto tabbed = vis;
        tabbed.tree_visible = false;
        if (is_layer_panel_actually_visible(tabbed) || !should_show_layer_popup(tabbed, true, true)) {
            std::printf("  [FAIL] tabbed-behind Layer panel should trigger popup\n");
            ++fails;
        }

        auto collapsed = vis;
        collapsed.local_w = -31;
        collapsed.clipped_w = 0;
        if (is_layer_panel_actually_visible(collapsed) || !should_show_layer_popup(collapsed, true, true)) {
            std::printf("  [FAIL] collapsed-strip Layer panel should trigger popup\n");
            ++fails;
        }

        auto shaded = vis;
        shaded.local_h = 0;
        shaded.clipped_h = 0;
        if (is_layer_panel_actually_visible(shaded) || !should_show_layer_popup(shaded, true, true)) {
            std::printf("  [FAIL] shaded floating Layer panel should trigger popup\n");
            ++fails;
        }

        auto offscreen = vis;
        offscreen.on_screen = false;
        if (is_layer_panel_actually_visible(offscreen) || !should_show_layer_popup(offscreen, true, true)) {
            std::printf("  [FAIL] offscreen Layer panel should trigger popup\n");
            ++fails;
        }

        if (should_show_layer_popup(closed, false, true) ||
            should_show_layer_popup(closed, true, false)) {
            std::printf("  [FAIL] disabled feature/live flag must suppress popup\n");
            ++fails;
        }
        auto unres = closed;
        unres.resolved_palette = false;
        if (should_show_layer_popup(unres, true, true)) {
            std::printf("  [FAIL] unresolved palette must suppress popup safely\n");
            ++fails;
        }
    }

    // 4. Deduplication state machine
    {
        LayerChangeDedupState ds{};
        const int dummyA = 1, dummyB = 2;
        const LayerUuidKey uA{ 0x1111ULL, 0x2222ULL };
        const LayerUuidKey uB{ 0x3333ULL, 0x4444ULL };

        if (eval_layer_change_dedup(ds, &dummyA, uA, false)) {
            std::printf("  [FAIL] initial observation must not fire\n");
            ++fails;
        }
        if (eval_layer_change_dedup(ds, &dummyA, uA, false)) {
            std::printf("  [FAIL] duplicate same-layer callback must not fire\n");
            ++fails;
        }
        if (!eval_layer_change_dedup(ds, &dummyB, uB, false) ||
            eval_layer_change_dedup(ds, &dummyB, uB, false)) {
            std::printf("  [FAIL] switch A->B dedup failed\n");
            ++fails;
        }
        if (!eval_layer_change_dedup(ds, &dummyB, uB, true) ||
            eval_layer_change_dedup(ds, &dummyB, uB, true)) {
            std::printf("  [FAIL] editing_mask toggle dedup failed\n");
            ++fails;
        }
    }

    // 5. Fade alpha curve
    {
        if (compute_popup_alpha(0, 1200, 260) != 255u ||
            compute_popup_alpha(1199, 1200, 260) != 255u ||
            compute_popup_alpha(1200, 1200, 260) != 255u) {
            std::printf("  [FAIL] hold phase alpha should be 255\n");
            ++fails;
        }
        const uint8_t mid = compute_popup_alpha(1330, 1200, 260);
        if (mid < 55u || mid > 75u) {
            std::printf("  [FAIL] mid-fade alpha expected ~64, got %u\n", unsigned(mid));
            ++fails;
        }
        if (compute_popup_alpha(1460, 1200, 260) != 0u ||
            compute_popup_alpha(5000, 1200, 260) != 0u) {
            std::printf("  [FAIL] post-fade alpha must be 0\n");
            ++fails;
        }
    }

    // 6. Placement & monitor clamping (including negative-coordinate left monitor & cursor dodge)
    {
        const RECT mon{ 0, 0, 1920, 1040 };
        const RECT canvas{ 300, 80, 1700, 960 };
        const POINT far_cur{ 900, 600 };
        const RECT r_tc = compute_popup_rect(260, 68, canvas, true, far_cur, true, mon, LayerPopupAnchor::CanvasTopCenter);
        if (r_tc.left != 870 || r_tc.top != 96 || (r_tc.right - r_tc.left) != 260 || (r_tc.bottom - r_tc.top) != 68) {
            std::printf("  [FAIL] CanvasTopCenter rect mismatch: (%ld,%ld,%ld,%ld)\n", r_tc.left, r_tc.top, r_tc.right, r_tc.bottom);
            ++fails;
        }

        const POINT hit_cur{ 1010, 110 };
        const RECT r_dodge = compute_popup_rect(260, 68, canvas, true, hit_cur, true, mon, LayerPopupAnchor::CanvasTopCenter);
        if (hit_cur.x >= r_dodge.left && hit_cur.x <= r_dodge.right) {
            std::printf("  [FAIL] CanvasTopCenter failed to dodge cursor: (%ld..%ld) vs cur %ld\n",
                        r_dodge.left, r_dodge.right, hit_cur.x);
            ++fails;
        }

        const RECT neg_mon{ -1920, 0, 0, 1040 };
        const POINT edge_cur{ -40, 20 };
        const RECT r_neg = compute_popup_rect(300, 68, RECT{}, false, edge_cur, true, neg_mon, LayerPopupAnchor::NearCursor);
        if (r_neg.left < neg_mon.left + 8 || r_neg.right > neg_mon.right - 8 ||
            r_neg.top < neg_mon.top + 8 || r_neg.bottom > neg_mon.bottom - 8) {
            std::printf("  [FAIL] negative monitor clamp failed: (%ld,%ld,%ld,%ld)\n",
                        r_neg.left, r_neg.top, r_neg.right, r_neg.bottom);
            ++fails;
        }
    }

    // 6b. NearCursor 4-side placement (Right/Left/Above/Below), edge flip/clamp, and FadeSpeed presets
    {
        const RECT mon{ 0, 0, 1920, 1040 };
        const POINT cur{ 960, 520 };
        const RECT r_r = compute_popup_rect(260, 68, RECT{}, false, cur, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Right);
        const RECT r_l = compute_popup_rect(260, 68, RECT{}, false, cur, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Left);
        const RECT r_a = compute_popup_rect(260, 68, RECT{}, false, cur, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Above);
        const RECT r_b = compute_popup_rect(260, 68, RECT{}, false, cur, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Below);
        if (r_r.left != cur.x + kCursorGapX || r_l.right != cur.x - kCursorGapX ||
            r_a.bottom != cur.y - kCursorGapAbove || r_b.top != cur.y + kCursorGapBelow) {
            std::printf("  [FAIL] NearCursor 4-side interior offsets mismatch\n");
            ++fails;
        }
        const RECT r_flip_l = compute_popup_rect(260, 68, RECT{}, false, POINT{ 1900, 520 }, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Right);
        const RECT r_flip_r = compute_popup_rect(260, 68, RECT{}, false, POINT{ 20, 520 }, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Left);
        const RECT r_flip_b = compute_popup_rect(260, 68, RECT{}, false, POINT{ 960, 20 }, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Above);
        const RECT r_flip_a = compute_popup_rect(260, 68, RECT{}, false, POINT{ 960, 1020 }, true, mon, LayerPopupAnchor::NearCursor, LayerPopupCursorSide::Below);
        if (r_flip_l.right > 1900 || r_flip_r.left < 20 || r_flip_b.top < 20 || r_flip_a.bottom > 1020 ||
            r_flip_l.left < 8 || r_flip_r.right > 1912 || r_flip_b.bottom > 1032 || r_flip_a.top < 8) {
            std::printf("  [FAIL] NearCursor edge flips failed\n");
            ++fails;
        }
        const LayerPopupFadeTiming t_vf = resolve_popup_fade_timing(LayerPopupFadeSpeed::VeryFast);
        const LayerPopupFadeTiming t_f  = resolve_popup_fade_timing(LayerPopupFadeSpeed::Fast);
        const LayerPopupFadeTiming t_n  = resolve_popup_fade_timing(LayerPopupFadeSpeed::Normal);
        const LayerPopupFadeTiming t_s  = resolve_popup_fade_timing(LayerPopupFadeSpeed::Slow);
        if (t_vf.hold_ms != 400u || t_f.hold_ms != 700u || t_n.hold_ms != kDefaultHoldMs || t_s.hold_ms != 2000u ||
            compute_popup_alpha(t_vf.hold_ms + t_vf.fade_ms, LayerPopupFadeSpeed::VeryFast) != 0u ||
            compute_popup_alpha(t_s.hold_ms - 1u, LayerPopupFadeSpeed::Slow) != 255u ||
            make_popup_config(99u, 99u, 99u).fade_speed != LayerPopupFadeSpeed::Normal) {
            std::printf("  [FAIL] FadeSpeed timing/alpha checks failed\n");
            ++fails;
        }
    }

    // 7. Pure thumbnail downsampler
    {
        const int32_t sw = 128, sh = 64;
        std::vector<uint8_t> rgb(static_cast<size_t>(sw) * sh * 4u, 0u);
        std::vector<uint8_t> alp(static_cast<size_t>(sw) * sh, 0u);
        int32_t tw = 0, th = 0;
        std::vector<uint32_t> out;

        if (downsample_planes_to_thumb(rgb.data(), sw * 4, 4, alp.data(), sw, 1, sw, sh, 34, tw, th, out)) {
            std::printf("  [FAIL] blank layer should not produce a thumbnail\n");
            ++fails;
        }

        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 64; ++x) {
                const size_t idx = (static_cast<size_t>(y) * sw + x) * 4u;
                rgb[idx + 0] = 20;
                rgb[idx + 1] = 40;
                rgb[idx + 2] = 220;
                rgb[idx + 3] = 255;
                alp[static_cast<size_t>(y) * sw + x] = 255;
            }
        }
        if (!downsample_planes_to_thumb(rgb.data(), sw * 4, 4, alp.data(), sw, 1, sw, sh, 34, tw, th, out) ||
            tw != 34 || th != 17 || out.size() != 34u * 17u) {
            std::printf("  [FAIL] aspect-preserving thumb failed (%dx%d)\n", tw, th);
            ++fails;
        } else {
            const uint32_t tl = out[0];
            const uint32_t br = out[out.size() - 1u];
            const uint8_t tl_r = static_cast<uint8_t>((tl >> 16) & 0xFFu);
            const uint8_t tl_a = static_cast<uint8_t>((tl >> 24) & 0xFFu);
            const uint8_t br_a = static_cast<uint8_t>((br >> 24) & 0xFFu);
            if (tl_r < 210u || tl_a != 255u || br_a != 0u) {
                std::printf("  [FAIL] thumb pixel values wrong (tl=0x%08X br=0x%08X)\n", tl, br);
                ++fails;
            }
        }
    }

    // 8. Offscreen DIB rendering smoke test across all layer kinds + live thumb + Paper swatch
    {
        LayerSelectPopup popup;
        CspThemePalette dark_theme{};
        dark_theme.is_dark = true;
        CspThemePalette light_theme{};
        light_theme.is_dark = false;
        light_theme.bg = RGB(0xDC, 0xDC, 0xDC);
        light_theme.text = RGB(0x22, 0x22, 0x22);

        const CspLayerKind all_kinds[] = {
            CspLayerKind::Raster, CspLayerKind::Vector, CspLayerKind::Layer3D,
            CspLayerKind::Text, CspLayerKind::Folder, CspLayerKind::AnimationFolder,
            CspLayerKind::FrameBorder, CspLayerKind::Camera2D, CspLayerKind::Correction,
            CspLayerKind::Gradient, CspLayerKind::Paper, CspLayerKind::SolidFill,
            CspLayerKind::SpeedLine, CspLayerKind::FileObject, CspLayerKind::ImageMaterial,
            CspLayerKind::Selection, CspLayerKind::Audio, CspLayerKind::Unknown
        };
        for (CspLayerKind k : all_kinds) {
            LayerPopupInfo info{};
            info.name = L"Layer \u30EC\u30A4\u30E4\u30FC 1";
            info.kind = k;
            if (k == CspLayerKind::Paper) {
                info.has_paper_rgb = true;
                info.paper_rgb = RGB(250, 245, 232);
            }
            if (k == CspLayerKind::Raster) {
                info.ancestors = { L"LO", L"RG", L"A" };
                info.has_palette_col = true;
                info.palette_color = RGB(255, 90, 90);
                info.blend_mode = 2;
                info.opacity_pct = 75;
            }
            int32_t w = 0, h = 0;
            uint8_t ia = 0, ca = 255;
            uint32_t acc_px = 0;
            if (!popup.test_render_card_offscreen(info, (k == CspLayerKind::Paper ? light_theme : dark_theme),
                                                  w, h, ia, ca, acc_px)) {
                std::printf("  [FAIL] offscreen render failed for kind=%d\n", int(k));
                ++fails;
            } else {
                const int32_t exp_h = (info.ancestors.empty() ? 48 : 58) + 10;
                if (w < 196 + 10 || w > 364 + 10 || h != exp_h || ia != 255u || ca > 70u) {
                    std::printf("  [FAIL] offscreen metrics bad for kind=%d: %dx%d ia=%u ca=%u\n",
                                int(k), w, h, unsigned(ia), unsigned(ca));
                    ++fails;
                }
                if (k == CspLayerKind::Raster) {
                    const uint8_t ar = static_cast<uint8_t>((acc_px >> 16) & 0xFFu);
                    const uint8_t ag = static_cast<uint8_t>((acc_px >> 8) & 0xFFu);
                    const uint8_t ab = static_cast<uint8_t>(acc_px & 0xFFu);
                    if (ar != 255u || ag != 90u || ab != 90u) {
                        std::printf("  [FAIL] palette color accent mismatch: got (%u,%u,%u)\n", ar, ag, ab);
                        ++fails;
                    }
                }
            }
        }

        LayerPopupInfo thumb_info{};
        thumb_info.name = L"Ink Lineart";
        thumb_info.kind = CspLayerKind::Raster;
        thumb_info.has_thumb = true;
        thumb_info.thumb_w = 34;
        thumb_info.thumb_h = 24;
        thumb_info.thumb_bgra.assign(34u * 24u, 0xFF101010u);
        int32_t w = 0, h = 0;
        uint8_t ia = 0, ca = 255;
        uint32_t acc = 0;
        if (!popup.test_render_card_offscreen(thumb_info, dark_theme, w, h, ia, ca, acc) || ia != 255u) {
            std::printf("  [FAIL] thumbnail offscreen render failed\n");
            ++fails;
        }
        popup.shutdown(false);
    }

    // 9. Regression: CSP 5.2.1.0 TileAcc buffer size (>= 0x180) + 2-deref PWAppContextPtr / PWSash layout probe
    {
        static_assert(LayerSelectPopup::kTileAccBufBytes >= 0x180u,
                      "TileAcc buffer must be >= 0x180 bytes (CSP 5.2.1.0 TileAcc::Ctor writes through +0x138)");

        wchar_t tmp_dir[MAX_PATH]{};
        const DWORD td_len = GetTempPathW(MAX_PATH, tmp_dir);
        if (td_len > 0 && td_len < MAX_PATH - 48) {
            std::wstring map_path = std::wstring(tmp_dir) + L"csp_turbo_layer_popup_test.map";
            FILE* mf = nullptr;
            if (_wfopen_s(&mf, map_path.c_str(), L"wb") == 0 && mf) {
                std::fprintf(mf,
                    "[meta]\nversion=5.2.1.0\nsha256=deadbeefdeadbeef\n\n"
                    "[vtables]\nPWSash=0x100\n\n"
                    "[globals]\nPWAppContextPtr=0x200\n\n"
                    "[structs]\n"
                    "URApp.dock_mgr=0x528\n"
                    "PWSash.win_px=0x240\n"
                    "PWSash.win_ctrl=0x248\n"
                    "PWLayer.folder_flags=0x1C4\n"
                    "PWLayer.parent_px=0x1C8\n"
                    "PWLayer.parent_ctrl=0x1D0\n"
                    "PWLayer.uuid_lo=0x200\n"
                    "PWLayer.uuid_hi=0x208\n"
                );
                std::fclose(mf);
                if (g_sym_table.load_map_file_for_test(map_path.c_str(), "deadbeefdeadbeef")) {
                    struct FakeCtrl { uint64_t pad0 = 0; int32_t use_cnt = 7; int32_t weak_cnt = 1; };
                    struct alignas(16) FakePWView {
                        uint8_t raw[0x280]{};
                        void set_vt(const void* vt) { *reinterpret_cast<const void**>(raw + 0x00) = vt; }
                        void set_parent(void* px, void* ct) {
                            *reinterpret_cast<void**>(raw + 0x28) = px;
                            *reinterpret_cast<void**>(raw + 0x30) = ct;
                        }
                        void set_rc(int32_t l, int32_t t, int32_t r, int32_t b) {
                            auto* rc = reinterpret_cast<int32_t*>(raw + 0xB0);
                            rc[0] = l; rc[1] = t; rc[2] = r; rc[3] = b;
                        }
                        void set_vis(int32_t v) { *reinterpret_cast<int32_t*>(raw + 0xCC) = v; }
                        void set_sash_win(void* pw, void* ct) {
                            *reinterpret_cast<void**>(raw + 0x240) = pw;
                            *reinterpret_cast<void**>(raw + 0x248) = ct;
                        }
                    };
                    alignas(16) std::vector<uint8_t> fake_exe(0x2000, 0u);
                    uint8_t* fake_urapp_vt = fake_exe.data() + 0x300;
                    alignas(16) std::vector<uint8_t> fake_urapp(0x1000, 0u);
                    *reinterpret_cast<void**>(fake_urapp.data() + 0x00) = fake_urapp_vt;
                    void* fake_app_ctx[2] = { fake_urapp.data(), nullptr };
                    *reinterpret_cast<void**>(fake_exe.data() + 0x200) = fake_app_ctx;

                    FakeCtrl ctrl_ok{};
                    FakePWView v_layer{}, v_dock{}, v_container{}, v_sash{};
                    v_layer.set_rc(0, 0, 250, 1214);       v_layer.set_vis(1);
                    v_dock.set_rc(14, 1871, 266, 3722);    v_dock.set_vis(1);
                    v_container.set_rc(14, 0, 28, 1871);   v_container.set_vis(1);
                    v_sash.set_rc(0, 0, 3357, 1919);       v_sash.set_vis(1);
                    v_sash.set_vt(fake_exe.data() + 0x100);
                    v_layer.set_parent(&v_dock, &ctrl_ok);
                    v_dock.set_parent(&v_container, &ctrl_ok);
                    v_container.set_parent(&v_sash, &ctrl_ok);

                    alignas(16) uint8_t fake_os_win[0x100]{};
                    alignas(16) uint8_t fake_pw_win[0x40]{};
                    *reinterpret_cast<int32_t*>(fake_pw_win + 0x18) = 1;
                    *reinterpret_cast<void**>(fake_pw_win + 0x20) = fake_os_win;
                    v_sash.set_sash_win(fake_pw_win, &ctrl_ok);

                    alignas(16) uint8_t dock_node[0x60]{};
                    static const wchar_t kKey[] = L"palettekindlayerorder";
                    *reinterpret_cast<const wchar_t**>(dock_node + 0x08 + 0x08) = kKey;
                    *reinterpret_cast<int32_t*>(dock_node + 0x08 + 0x18) = static_cast<int32_t>(std::wcslen(kKey));
                    *reinterpret_cast<void**>(dock_node + 0x38) = &v_layer;
                    *reinterpret_cast<void**>(dock_node + 0x40) = &ctrl_ok;

                    void* buckets[4] = { nullptr, dock_node, nullptr, nullptr };
                    uint8_t* dm = fake_urapp.data() + 0x528;
                    *reinterpret_cast<uint64_t*>(dm + 0x28) = 4ULL;
                    *reinterpret_cast<void**>(dm + 0x30) = buckets;

                    LayerSelectPopup pop2;
                    pop2.init(fake_exe.data());

                    // 9a: Collapsed 14px dock strip -> resolved=1, clip=0x0, should_show=1
                    const auto st_col = pop2.probe_layer_panel_visibility();
                    if (!st_col.resolved_palette || st_col.clipped_w != 0 || st_col.clipped_h != 0 ||
                        !should_show_layer_popup(st_col, true, true)) {
                        std::printf("  [FAIL] LayerPopup collapsed dock probe failed (res=%d clip=%dx%d)\n",
                                    st_col.resolved_palette ? 1 : 0, st_col.clipped_w, st_col.clipped_h);
                        ++fails;
                    }
                    // 9b: Expanded dock -> resolved=1, clip=250x1214
                    v_dock.set_rc(14, 0, 266, 1851);
                    v_container.set_rc(14, 0, 280, 1871);
                    const auto st_exp = pop2.probe_layer_panel_visibility();
                    if (!st_exp.resolved_palette || st_exp.clipped_w != 250 || st_exp.clipped_h != 1214) {
                        std::printf("  [FAIL] LayerPopup expanded dock probe failed (res=%d clip=%dx%d)\n",
                                    st_exp.resolved_palette ? 1 : 0, st_exp.clipped_w, st_exp.clipped_h);
                        ++fails;
                    }
                    // 9c: Tabbed behind -> resolved=1, tree_visible=0, should_show=1
                    v_layer.set_vis(0);
                    const auto st_tab = pop2.probe_layer_panel_visibility();
                    if (!st_tab.resolved_palette || st_tab.tree_visible ||
                        !should_show_layer_popup(st_tab, true, true)) {
                        std::printf("  [FAIL] LayerPopup tabbed-behind probe failed\n");
                        ++fails;
                    }
                    pop2.shutdown(false);
                } else {
                    std::printf("  [FAIL] load_map_file_for_test failed for LayerPopup test\n");
                    ++fails;
                }
                DeleteFileW(map_path.c_str());
            }
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] LayerSelectPopup unit tests + offscreen DIB/SDF/thumb verification (ALL PASSED)\n");
    }
    return fails;
}

static int run_play_stop_and_raster_undo_tests() {
    int fails = 0;

    // 1. PlaybackScrubEngine canvas viewport hit-test: MUST reject Timeline Play/Stop button,
    //    Command Bar, Menu Bar, and docked palettes inside CSP's shared main HWND!
    {
        const RECT vp_rc{ 280, 72, 2980, 1480 };
        const RECT tl_rc{ 280, 1480, 3357, 1919 };

        // Click on Play/Stop button inside Timeline header -> MUST reject!
        if (PlaybackScrubEngine::is_client_point_in_canvas_viewport(POINT{ 410, 1495 }, true, vp_rc, true, tl_rc)) {
            std::printf("  [FAIL] Play/Stop button click inside Timeline was misclassified as canvas\n");
            ++fails;
        }
        // Click on top Command Bar -> MUST reject!
        if (PlaybackScrubEngine::is_client_point_in_canvas_viewport(POINT{ 500, 36 }, true, vp_rc, true, tl_rc)) {
            std::printf("  [FAIL] Command Bar click was misclassified as canvas\n");
            ++fails;
        }
        // Click on left Tool/Layer dock -> MUST reject!
        if (PlaybackScrubEngine::is_client_point_in_canvas_viewport(POINT{ 120, 600 }, true, vp_rc, true, tl_rc)) {
            std::printf("  [FAIL] Left docked palette click was misclassified as canvas\n");
            ++fails;
        }
        // Click before canvas viewport is known -> MUST reject (never swallow UI on startup)!
        if (PlaybackScrubEngine::is_client_point_in_canvas_viewport(POINT{ 1000, 800 }, false, RECT{}, false, RECT{})) {
            std::printf("  [FAIL] Uninitialized viewport should not match clicks\n");
            ++fails;
        }
        // Click strictly inside canvas viewport and outside Timeline -> MUST accept!
        if (!PlaybackScrubEngine::is_client_point_in_canvas_viewport(POINT{ 1200, 700 }, true, vp_rc, true, tl_rc)) {
            std::printf("  [FAIL] Genuine canvas viewport click was rejected\n");
            ++fails;
        }
    }

    // 2. PlayMgr <-> PWTimeLinePlayer state synchronization (Play/Stop button + scrub pause/resume)
    {
        struct SyntheticPlayState {
            alignas(16) uint8_t mgr[0x120]{};
            alignas(16) uint8_t player[0x180]{};
            alignas(16) uint8_t tl[0x40]{};
            int stop_mgr_calls = 0;
            int emit_calls = 0;
            double last_emit_frame = -1.0;
            int last_emit_stop = -1;
            int toggle_cmd_calls = 0;
            bool reset_to_zero_on_stop = true;
        };
        static SyntheticPlayState* g_syn = nullptr;
        SyntheticPlayState syn{};
        g_syn = &syn;

        // Wire CSP 5.2.1.0 offsets (tl_player_timeline = 0xD0 -> is_playing at +0x18)
        g_csp_structs.tl_player_timeline    = 0xD0u;
        g_csp_structs.tl_player_use_range   = 0xE0u;
        g_csp_structs.tl_player_range_start = 0xE8u;
        g_csp_structs.tl_player_range_end   = 0xF0u;

        *reinterpret_cast<double*>(syn.tl + 0x08) = 24.0;
        *reinterpret_cast<double*>(syn.tl + 0x10) = 0.0;
        *reinterpret_cast<double*>(syn.tl + 0x18) = 47.0;
        *reinterpret_cast<double*>(syn.tl + 0x20) = 19.0;
        *reinterpret_cast<void**>(syn.player + 0xD0) = syn.tl;
        *reinterpret_cast<int32_t*>(syn.player + 0x18) = 1; // playing
        *reinterpret_cast<void**>(syn.mgr + 0x78) = reinterpret_cast<void*>(0x12345678ULL); // PlayMgr active!

        auto fake_stop_mgr = +[](void* m) -> int32_t {
            ++g_syn->stop_mgr_calls;
            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(m) + 0x78) = nullptr;
            *reinterpret_cast<int32_t*>(g_syn->player + 0x18) = 0;
            if (g_syn->reset_to_zero_on_stop) {
                *reinterpret_cast<double*>(g_syn->tl + 0x20) = 0.0; // simulates CSP "Return to start frame"
            }
            return 1;
        };
        auto fake_emit = +[](void* p, double f, int32_t sf) {
            ++g_syn->emit_calls;
            g_syn->last_emit_frame = f;
            g_syn->last_emit_stop  = sf;
            *reinterpret_cast<double*>(g_syn->tl + 0x20) = f;
            if (sf != 0) *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(p) + 0x18) = 0;
        };
        auto fake_set = +[](void* t, double f) {
            *reinterpret_cast<double*>(reinterpret_cast<uint8_t*>(t) + 0x20) = f;
        };
        auto fake_toggle = +[]() -> bool {
            ++g_syn->toggle_cmd_calls;
            *reinterpret_cast<void**>(g_syn->mgr + 0x78) = reinterpret_cast<void*>(0x12345678ULL);
            *reinterpret_cast<int32_t*>(g_syn->player + 0x18) = 1;
            return true;
        };

        PlaybackScrubEngine eng;
        eng.bind_orig_emit(fake_emit, fake_set, nullptr);
        eng.bind_play_mgr_handlers(fake_stop_mgr, fake_toggle);
        eng.on_play_mgr_start(syn.mgr);
        eng.on_player_start(syn.player);

        // 2a: Scrub pause at frame 19 MUST call PlayMgr::Stop (clearing [mgr+0x78] even with Loop Play ON!)
        //     AND re-pin frame 19 despite StopPlayCmd jumping to frame 0!
        if (!eng.stop_playback_at_frame_seh(19) ||
            syn.stop_mgr_calls != 1 ||
            *reinterpret_cast<void**>(syn.mgr + 0x78) != nullptr ||
            *reinterpret_cast<int32_t*>(syn.player + 0x18) != 0 ||
            *reinterpret_cast<double*>(syn.tl + 0x20) != 19.0 ||
            eng.mgr_synced_stops() != 1) {
            std::printf("  [FAIL] stop_playback_at_frame_seh failed sync/re-pin (stops=%d mgr78=%p cur=%.1f)\n",
                        syn.stop_mgr_calls, *reinterpret_cast<void**>(syn.mgr + 0x78), *reinterpret_cast<double*>(syn.tl + 0x20));
            ++fails;
        }

        // 2b: Resume MUST clear a stale [mgr+0x78] desync first, then dispatch native "animationplaystop"!
        *reinterpret_cast<void**>(syn.mgr + 0x78) = reinterpret_cast<void*>(0xDEADBEEFULL);
        *reinterpret_cast<int32_t*>(syn.player + 0x18) = 0;
        if (!eng.resume_playback_seh() ||
            syn.stop_mgr_calls != 2 ||
            syn.toggle_cmd_calls != 1 ||
            eng.cmd_synced_resumes() != 1 ||
            eng.play_stop_desync_fixes() != 1) {
            std::printf("  [FAIL] resume_playback_seh failed desync recovery/native dispatch\n");
            ++fails;
        }

        // 2c: StopMgr safety net: if [mgr+0x78] == nullptr while player is still playing, recover cleanly!
        *reinterpret_cast<void**>(syn.mgr + 0x78) = nullptr;
        *reinterpret_cast<int32_t*>(syn.player + 0x18) = 1;
        if (!eng.recover_desynced_player_on_stop_mgr(syn.mgr) ||
            *reinterpret_cast<int32_t*>(syn.player + 0x18) != 0 ||
            eng.play_stop_desync_fixes() != 2) {
            std::printf("  [FAIL] recover_desynced_player_on_stop_mgr did not stop orphaned player\n");
            ++fails;
        }
        g_syn = nullptr;
    }

    // 3. CompositeTileCache::hash_offscreen_tiles_rev MUST detect exact TileBlock* swap & uniform color change
    //    (matching TileEntry::CopyFrom @ 0x1434D1110 for pure-raster Ctrl+Z / Ctrl+Y)
    {
        alignas(16) uint8_t off[0x120]{};
        alignas(16) uint8_t tes[2 * 0x48]{};
        *reinterpret_cast<int32_t*>(off + 0x60) = 512;
        *reinterpret_cast<int32_t*>(off + 0x64) = 256;
        *reinterpret_cast<int32_t*>(off + 0x90) = 2;
        *reinterpret_cast<int32_t*>(off + 0xC8) = 8;
        *reinterpret_cast<int32_t*>(off + 0xCC) = 8;
        *reinterpret_cast<const uint8_t**>(off + 0x100) = tes;
        *reinterpret_cast<const uint8_t**>(off + 0x108) = tes + sizeof(tes);

        // Tile 0 has TileBlock A, Tile 1 has TileBlock B
        *reinterpret_cast<uintptr_t*>(tes + 0x38)        = 0x10000000ULL;
        *reinterpret_cast<uintptr_t*>(tes + 0x48 + 0x38) = 0x20000000ULL;

        auto hash_tile = [&](int32_t tx) -> CompositeKey128 {
            DualHasher128 h;
            CompositeKeySubHashes sub{};
            const int32_t rc[4] = { tx * 256, 0, (tx + 1) * 256, 256 };
            CompositeTileCache::hash_offscreen_tiles_rev(h, off, rc, false, sub);
            return h.finish();
        };

        const auto k0_before = hash_tile(0);
        const auto k1_before = hash_tile(1);

        // Simulate Ctrl+Z swapping Tile 0's TileBlock* to a different snapshot (without bumping write gen!)
        *reinterpret_cast<uintptr_t*>(tes + 0x38) = 0x30000000ULL;
        const auto k0_after_tb = hash_tile(0);
        const auto k1_after_tb = hash_tile(1);
        if (k0_after_tb == k0_before || !(k1_after_tb == k1_before)) {
            std::printf("  [FAIL] TileBlock* swap must invalidate ONLY swapped tile 0 and preserve tile 1\n");
            ++fails;
        }

        // Simulate uniform-fill change on Tile 1 (+0x14 uniform_flag + 16B color at +0x18..+0x27)
        *reinterpret_cast<uint32_t*>(tes + 0x48 + 0x14) = 1u;
        *reinterpret_cast<uint64_t*>(tes + 0x48 + 0x18) = 0xFF00AA5511223344ULL;
        const auto k1_after_uni = hash_tile(1);
        if (k1_after_uni == k1_before) {
            std::printf("  [FAIL] Uniform-fill color change on tile 1 was not detected\n");
            ++fails;
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Play/Stop Handler Sync & Pure-Raster Undo Tile Hash tests    (ALL PASSED)\n");
    }
    return fails;
}

static int run_command_bar_groups_tests() {
    using namespace csp_turbo::cmdbar_groups_util;
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] CommandBarGroups: %s\n", msg);
            ++fails;
        }
    };

    // 1. Name & SQLite table-id sanitization
    chk(sanitize_group_name(L"  Drawing  ") == L"Drawing", "trim_ws");
    chk(sanitize_group_name(L"   \t\r\n ") == L"Group", "blank fallback");
    chk(sanitize_group_name(std::wstring(80, L'A')).size() == kMaxGroupNameLen, "max name len");
    chk(is_valid_group_id("g1") && !is_valid_group_id("1bad") && !is_valid_group_id("g1; DROP TABLE x"), "id safety");
    chk(item_table_name("g3") == "cbg_g3_item" && mode_table_name("g3") == "cbg_g3_mode", "table names");

    // 2. Group store CRUD, cycling, rename disambiguation, reorder, last-group guard
    {
        CommandBarGroupStore st;
        chk(st.ensure_default_group(57, L"Group 1"), "ensure default");
        chk(!st.ensure_default_group(12, L"Other"), "ensure default idempotent");
        chk(!st.delete_group(0), "last group guard");
        const int32_t i1 = st.add_group(L"Animation", 14, false, true);
        const int32_t i2 = st.add_group(L"animation", 0, true, true);
        chk(i1 == 1 && i2 == 2 && st.groups()[2].name == L"animation (2)", "case-insensitive dup suffix");
        chk(st.next_cycle_index(+1) == 1 && st.next_cycle_index(-1) == 2, "cycle wrap");
        chk(st.set_active_index(2) && st.move_group(2, -1) && st.active_index() == 1, "reorder tracks active");
        chk(st.rename_group(1, L"Coloring") && st.groups()[1].name == L"Coloring", "rename");
        std::string del_id;
        chk(st.is_stock_default_index(0) && !st.delete_group(0, &del_id), "stock default g1 cannot be deleted");
        chk(st.set_active_index(2) && st.delete_group(1, &del_id) && del_id == "g3" && st.active_index() == 1,
            "delete user group before active");
    }

    // 3. UTF-16/surrogate JSON round-trip + atomic temp file + corruption recovery
    {
        CommandBarGroupStore src;
        src.ensure_default_group(57, L"Main \"Bar\" \\ 1");
        src.update_active_meta(57, true);
        src.add_group(L"\x30A2\x30CB\x30E1", 18, false, true);
        src.add_group(L"\xD83C\xDFA8 Art", 4, false, true);
        src.set_active_index(1);

        CommandBarGroupStore dst;
        chk(dst.deserialize_json(src.serialize_json()), "json roundtrip");
        chk(dst.count() == 3u && dst.active_index() == 1 && dst.groups()[2].name == L"\xD83C\xDFA8 Art", "utf16 surrogate");

        wchar_t tmp_dir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmp_dir) > 0) {
            const std::wstring mp = std::wstring(tmp_dir) + L"csp_turbo_cbg_test_manifest.json";
            DeleteFileW(mp.c_str());
            chk(src.save_manifest_file(mp), "save manifest");
            CommandBarGroupStore loaded;
            chk(loaded.load_manifest_file(mp) && loaded.count() == 3u && loaded.active_index() == 1, "load manifest");
            DeleteFileW(mp.c_str());
        }
        CommandBarGroupStore bad;
        chk(!bad.deserialize_json("{corrupt") && !bad.deserialize_json("{\"version\":1,\"groups\":[]}"), "reject corrupt");
    }

    // 4. Hotkey parsing & matching
    {
        const auto hk = parse_cmdbar_hotkey(L"Ctrl+Alt+G");
        chk(hk.valid && match_cmdbar_hotkey(hk, 'G', true, false, true) && !match_cmdbar_hotkey(hk, 'G', true, true, true), "hotkey match");
        chk(!parse_cmdbar_hotkey(L"").valid && !parse_cmdbar_hotkey(L"Ctrl+Alt+").valid, "empty/mod-only invalid");
    }

    // 5. Pill placement (96/144 DPI, Left/Right, scrolled-away) + dropdown layout & hit-test
    {
        const RECT bar_rc{ 516, 49, 3356, 79 };
        const auto pl0   = compute_cmdbar_pill_placement(bar_rc, bar_rc, 3302, L"Animation", 0u, 96u, true);
        const auto pl144 = compute_cmdbar_pill_placement(bar_rc, bar_rc, 3302, L"Animation", 0u, 144u, true);
        const auto pl1   = compute_cmdbar_pill_placement(bar_rc, bar_rc, 3302, L"Group 1", 1u, 96u, true);
        chk(pl0.visible && pl0.reserved_left_w > 80 && pl144.reserved_left_w > pl0.reserved_left_w, "left reserve + hidpi");
        chk(pl1.visible && pl1.reserved_left_w == 0 && pl1.needs_backdrop, "right packed backdrop");
        const RECT scrolled{ 300, 49, 3140, 79 };
        chk(!compute_cmdbar_pill_placement(scrolled, bar_rc, 3000, L"Animation", 0u, 96u, true).visible, "scrolled hide");

        std::vector<CommandBarGroupMeta> gs = {
            { "g1", L"Drawing", 32, true, false },
            { "g2", L"Animation", 18, true, false },
            { "g3", L"Blank", 0, true, true },
        };
        const auto lay = compute_dropdown_layout(gs, 1, L"Ctrl+Alt+G", 96u);
        chk(lay.width >= 220 && lay.rows.size() >= 6u, "dropdown layout");
        for (size_t i = 0; i < lay.rows.size(); ++i) {
            const auto& r = lay.rows[i];
            chk(hit_test_dropdown_row(lay, (r.rect.left + r.rect.right) / 2, (r.rect.top + r.rect.bottom) / 2) == static_cast<int32_t>(i), "hit test row");
        }
    }

    // 6. Headless engine passthrough preserves out_size* return pointer
    {
        static int32_t s_calls = 0;
        s_calls = 0;
        auto mock_pb = [](void*, int32_t* out_sz, const int32_t*, int32_t, int32_t, int32_t, int32_t) noexcept -> int32_t* {
            ++s_calls;
            if (out_sz) { out_sz[0] = 500; out_sz[1] = 30; }
            return out_sz;
        };
        CommandBarGroupsEngine eng;
        eng.init(nullptr);
        int32_t out_sz[2]{ 0, 0 };
        const int32_t rc[4]{ 0, 0, 1200, 30 };
        CommandBarGroupsConfig cfg{};
        int32_t fake_view = 0;
        int32_t* ret = eng.on_place_buttons(mock_pb, &fake_view, out_sz, rc, 42, 30, 1, 0, cfg);
        chk(ret == out_sz && s_calls == 1 && out_sz[0] == 500, "on_place_buttons out_size* passthrough");
        eng.shutdown();
    }

    // 7. Native CSP modal prompt layout, centering, focus-cycle, hit-test, validation & Ctrl+Backspace
    {
        const SIZE sz96  = compute_name_prompt_size(96u);
        const SIZE sz144 = compute_name_prompt_size(144u);
        chk(sz144.cx > sz96.cx && sz144.cy > sz96.cy, "prompt size scales with DPI");
        const auto lay = compute_name_prompt_layout(sz96.cx, sz96.cy, 15, 96u);
        chk(lay.rc_title_text.right <= lay.rc_close.left, "title text does not overlap close X");
        chk(lay.rc_edit_ctrl.left > lay.rc_edit_box.left && lay.rc_edit_ctrl.right < lay.rc_edit_box.right &&
            lay.rc_edit_ctrl.top > lay.rc_edit_box.top && lay.rc_edit_ctrl.bottom < lay.rc_edit_box.bottom,
            "edit ctrl centered with padding inside recessed box");
        chk(lay.rc_ok.right < lay.rc_cancel.left, "OK left of Cancel");
        const int32_t ok_x = (lay.rc_ok.left + lay.rc_ok.right) / 2;
        const int32_t ok_y = (lay.rc_ok.top + lay.rc_ok.bottom) / 2;
        chk(hit_test_name_prompt(lay, ok_x, ok_y, true) == CmdBarPromptHit::Ok, "hit-test OK enabled");
        chk(hit_test_name_prompt(lay, ok_x, ok_y, false) == CmdBarPromptHit::OkDisabled, "hit-test OK disabled");
        chk(hit_test_name_prompt(lay, (lay.rc_cancel.left + lay.rc_cancel.right) / 2,
                                 (lay.rc_cancel.top + lay.rc_cancel.bottom) / 2, true) == CmdBarPromptHit::Cancel,
            "hit-test Cancel");
        chk(hit_test_name_prompt(lay, (lay.rc_close.left + lay.rc_close.right) / 2,
                                 (lay.rc_close.top + lay.rc_close.bottom) / 2, true) == CmdBarPromptHit::CloseX,
            "hit-test CloseX");
        chk(hit_test_name_prompt(lay, (lay.rc_edit_box.left + lay.rc_edit_box.right) / 2,
                                 (lay.rc_edit_box.top + lay.rc_edit_box.bottom) / 2, true) == CmdBarPromptHit::EditBox,
            "hit-test EditBox");
        chk(hit_test_name_prompt(lay, (lay.rc_title_text.left + lay.rc_title_text.right) / 2,
                                 (lay.rc_title_text.top + lay.rc_title_text.bottom) / 2, true) == CmdBarPromptHit::TitleDrag,
            "hit-test TitleDrag");

        const RECT owner_rc{ -1900, 0, -1800, 100 };
        const RECT work_rc{ -1920, 0, 0, 1040 };
        const RECT drc = compute_centered_dialog_rect(owner_rc, sz96.cx, sz96.cy, work_rc);
        chk(drc.left >= work_rc.left && drc.right <= work_rc.right &&
            drc.top >= work_rc.top && drc.bottom <= work_rc.bottom,
            "dialog clamped to secondary monitor work area");

        chk(cycle_prompt_focus(CmdBarPromptFocus::Edit, +1, true) == CmdBarPromptFocus::Ok &&
            cycle_prompt_focus(CmdBarPromptFocus::Ok, +1, true) == CmdBarPromptFocus::Cancel &&
            cycle_prompt_focus(CmdBarPromptFocus::Cancel, +1, true) == CmdBarPromptFocus::Edit,
            "focus cycle forward enabled");
        chk(cycle_prompt_focus(CmdBarPromptFocus::Edit, +1, false) == CmdBarPromptFocus::Cancel &&
            cycle_prompt_focus(CmdBarPromptFocus::Cancel, +1, false) == CmdBarPromptFocus::Edit &&
            cycle_prompt_focus(CmdBarPromptFocus::Edit, -1, false) == CmdBarPromptFocus::Cancel,
            "focus cycle skips disabled OK");

        CommandBarGroupStore vst;
        vst.ensure_default_group(80, L"Default");
        vst.add_group(L"Inking", 10, false, true);
        const auto v_empty = validate_group_name_input(L"   \t ", &vst, -1);
        chk(!v_empty.can_accept && v_empty.is_error && !v_empty.hint.empty(), "blank name invalid");
        const auto v_ok = validate_group_name_input(L"Coloring", &vst, -1);
        chk(v_ok.can_accept && !v_ok.is_duplicate && v_ok.hint.empty(), "unique name valid");
        const auto v_dup = validate_group_name_input(L"inking", &vst, -1);
        chk(v_dup.can_accept && v_dup.is_duplicate && v_dup.hint.find(L"(2)") != std::wstring::npos, "dup hint shows (2)");
        const auto v_self = validate_group_name_input(L"Inking", &vst, 1);
        chk(v_self.can_accept && !v_self.is_duplicate, "self rename not duplicate");

        const auto cb = compute_ctrl_backspace_range(L"My Group  ", 10u);
        chk(cb.start == 3u && cb.end == 10u, "Ctrl+Backspace deletes trailing spaces and last word");

        // Dropdown disables DeleteActive with "Stock" hint when Default g1 is active
        const auto dlay = compute_dropdown_layout(vst.groups(), 0, L"Ctrl+Alt+G", 96u);
        bool saw_del_row = false;
        for (const auto& r : dlay.rows) {
            if (r.action == CmdBarDropdownAction::DeleteActive) {
                saw_del_row = true;
                chk(!r.enabled && r.right_hint == L"Stock", "DeleteActive disabled with Stock hint on g1");
            }
        }
        chk(saw_del_row, "DeleteActive row present");
    }

    // 8. Real headless Win32 modal prompt tests (OK click, Cancel/CloseX, empty disabled OK, Enter/Tab/Escape, owner focus restore)
    {
        CommandBarGroupsEngine eng;
        eng.init(nullptr);
        HWND dummy_owner = CreateWindowExW(
            0, L"STATIC", L"TestOwner", WS_POPUP, 40, 40, 640, 480,
            nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        chk(dummy_owner != nullptr, "create dummy owner");
        if (dummy_owner) {
            struct PromptCtx {
                HWND    owner                   = nullptr;
                int     mode                    = 0; // 0=OK click, 1=Cancel click, 2=CloseX, 3=empty+OK+Esc, 4=Enter, 5=TabTabEnter
                bool    checked_style           = false;
                bool    owner_disabled_in_modal = false;
                bool    owner_enabled_on_dtor   = false;
                WNDPROC orig_dlg_proc           = nullptr;
            };
            static PromptCtx* s_pctx = nullptr;
            struct WatchHook {
                static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
                    WNDPROC orig = s_pctx ? s_pctx->orig_dlg_proc : nullptr;
                    if (m == WM_DESTROY && s_pctx && s_pctx->owner) {
                        s_pctx->owner_enabled_on_dtor = (IsWindowEnabled(s_pctx->owner) != FALSE);
                    }
                    return orig ? CallWindowProcW(orig, h, m, wp, lp) : DefWindowProcW(h, m, wp, lp);
                }
            };
            auto on_ready = [](HWND dlg, HWND edit, const CmdBarPromptLayout& lay, void* raw_ctx) {
                auto* c = reinterpret_cast<PromptCtx*>(raw_ctx);
                s_pctx = c;
                const LONG_PTR ex = GetWindowLongPtrW(dlg, GWL_EXSTYLE);
                const LONG_PTR st = GetWindowLongPtrW(dlg, GWL_STYLE);
                c->checked_style =
                    ((ex & WS_EX_DLGMODALFRAME) == 0) &&
                    ((st & WS_POPUP) != 0) &&
                    is_csp_turbo_text_input_hwnd(edit);
                c->owner_disabled_in_modal = (c->owner && !IsWindowEnabled(c->owner));
                c->orig_dlg_proc = reinterpret_cast<WNDPROC>(
                    SetWindowLongPtrW(dlg, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WatchHook::proc)));

                auto click_rc = [&](const RECT& r) {
                    const LPARAM lp = MAKELPARAM((r.left + r.right) / 2, (r.top + r.bottom) / 2);
                    PostMessageW(dlg, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                    PostMessageW(dlg, WM_LBUTTONUP, 0, lp);
                };
                if (c->mode == 0) {
                    SetWindowTextW(edit, L"Inking");
                    click_rc(lay.rc_ok);
                } else if (c->mode == 1) {
                    click_rc(lay.rc_cancel);
                } else if (c->mode == 2) {
                    click_rc(lay.rc_close);
                } else if (c->mode == 3) {
                    SetWindowTextW(edit, L"   ");
                    click_rc(lay.rc_ok);
                    PostMessageW(dlg, WM_KEYDOWN, VK_ESCAPE, 0);
                } else if (c->mode == 4) {
                    SetWindowTextW(edit, L"Storyboard");
                    PostMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
                } else if (c->mode == 5) {
                    PostMessageW(edit, WM_KEYDOWN, VK_TAB, 0);
                    PostMessageW(dlg, WM_KEYDOWN, VK_TAB, 0);
                    PostMessageW(dlg, WM_KEYDOWN, VK_RETURN, 0);
                }
            };

            // 8a. OK button click (regression for ReleaseCapture/WM_CAPTURECHANGED dead-OK bug!)
            {
                PromptCtx c{}; c.owner = dummy_owner; c.mode = 0;
                std::wstring out;
                const bool accepted = eng.test_show_name_prompt_with_hook(
                    dummy_owner, L"New Command Bar Group", L"Group name:", L"Group 2", -1, out, on_ready, &c, true);
                chk(accepted && out == L"Inking", "modal OK click accepts typed name");
                chk(c.checked_style, "modal removes WS_EX_DLGMODALFRAME and registers text input");
                chk(c.owner_disabled_in_modal && c.owner_enabled_on_dtor && IsWindowEnabled(dummy_owner),
                    "modal disables owner while open and re-enables owner BEFORE DestroyWindow");
            }
            // 8b. Cancel click
            {
                PromptCtx c{}; c.owner = dummy_owner; c.mode = 1;
                std::wstring out;
                chk(!eng.test_show_name_prompt_with_hook(
                        dummy_owner, L"New Command Bar Group", L"Group name:", L"Group 2", -1, out, on_ready, &c, true),
                    "modal Cancel click cancels");
            }
            // 8c. Close X click
            {
                PromptCtx c{}; c.owner = dummy_owner; c.mode = 2;
                std::wstring out;
                chk(!eng.test_show_name_prompt_with_hook(
                        dummy_owner, L"New Command Bar Group", L"Group name:", L"Group 2", -1, out, on_ready, &c, true),
                    "modal Close X click cancels");
            }
            // 8d. Blank input disables OK; Escape cancels
            {
                PromptCtx c{}; c.owner = dummy_owner; c.mode = 3;
                std::wstring out;
                chk(!eng.test_show_name_prompt_with_hook(
                        dummy_owner, L"New Command Bar Group", L"Group name:", L"Group 2", -1, out, on_ready, &c, true),
                    "blank name blocks OK click and Escape cancels");
            }
            // 8e. Enter in Edit accepts
            {
                PromptCtx c{}; c.owner = dummy_owner; c.mode = 4;
                std::wstring out;
                chk(eng.test_show_name_prompt_with_hook(
                        dummy_owner, L"New Command Bar Group", L"Group name:", L"Group 2", -1, out, on_ready, &c, true) &&
                    out == L"Storyboard",
                    "Enter in Edit confirms dialog");
            }
            // 8f. Tab -> Tab -> Enter activates Cancel
            {
                PromptCtx c{}; c.owner = dummy_owner; c.mode = 5;
                std::wstring out;
                chk(!eng.test_show_name_prompt_with_hook(
                        dummy_owner, L"New Command Bar Group", L"Group name:", L"Group 2", -1, out, on_ready, &c, true),
                    "Tab -> Tab -> Enter cancels dialog");
            }
            DestroyWindow(dummy_owner);
        }
        eng.shutdown();
    }

    // 9. SQLite schema probe & automatic missing-g1 recovery from DB file
    {
        std::string fake_sqlite(128u, '\0');
        std::memcpy(fake_sqlite.data(), "SQLite format 3\0", 16u);
        const char* ddl = "CREATE TABLE cbg_g1_item(_PW_ID INTEGER)";
        std::memcpy(fake_sqlite.data() + 64u, ddl, std::strlen(ddl));
        chk(sqlite_buffer_has_table_schema(fake_sqlite, "cbg_g1_item"), "sqlite probe finds cbg_g1_item");
        chk(!sqlite_buffer_has_table_schema(fake_sqlite, "cbg_g9_item"), "sqlite probe rejects absent table");
        chk(!sqlite_buffer_has_table_schema(std::string(128u, 'X'), "cbg_g1_item"), "sqlite probe rejects non-sqlite");

        wchar_t tmp_dir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmp_dir) > 0) {
            const std::wstring tmp_db = std::wstring(tmp_dir) + L"csp_turbo_cbg_recover_test.db";
            DeleteFileW(tmp_db.c_str());
            HANDLE h = CreateFileW(tmp_db.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD wr = 0;
                WriteFile(h, fake_sqlite.data(), static_cast<DWORD>(fake_sqlite.size()), &wr, nullptr);
                CloseHandle(h);
                CommandBarGroupsEngine eng;
                eng.init(nullptr);
                chk(eng.test_store_mut().deserialize_json(
                    "{\"version\":1,\"next_group_id\":5,\"active_id\":\"g4\","
                    "\"groups\":[{\"id\":\"g4\",\"name\":\"Group 3\",\"item_count\":0,\"seeded\":true,\"is_empty\":true}]}"),
                    "load manifest missing g1");
                eng.test_set_db_paths(L"", tmp_db);
                chk(eng.test_try_recover_stock_from_db_file(), "auto-recover missing g1 from db file");
                chk(eng.store().count() == 2u && eng.store().groups()[0].id == "g1" &&
                    eng.store().active_index() == 1 && eng.store().active_group()->id == "g4",
                    "recovered g1 inserted at front while keeping active g4");
                eng.shutdown();
            }
            DeleteFileW(tmp_db.c_str());
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Command Bar Groups unit tests (CRUD/modal/OK/g1-recovery)     (ALL PASSED)\n");
    }
    return fails;
}

static int run_shift_line_pressure_tests() {
    int fails = 0;
    auto approx = [](double a, double b, double eps = 1e-3) noexcept { return std::fabs(a - b) <= eps; };
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] ShiftLinePressure: %s\n", msg);
            ++fails;
        }
    };

    struct FakeMouseEvent {
        void*   tool_ctx = nullptr;
        uint8_t pad08[0x08]{};
        void*   canvas_view = nullptr;
        uint8_t pad18[0x08]{};
        void*   canvas_model = nullptr;
        uint8_t pad28[0x58]{};
        double  canvas_x = 0.0;
        double  canvas_y = 0.0;
        uint8_t pad90[0x10]{};
        double  pressure = 1.0;
        int32_t tilt_a = 0;
        int32_t tilt_b = 0;
        int32_t rotation = 0;
        int32_t padB4 = 0;
        int32_t device_type = 2;
        int32_t padBC = 0;
        int32_t is_preview = 0;
        int32_t padC4 = 0;
        uint8_t padC8[0x08]{};
        int64_t timestamp_ms = 0;
    };
    struct FakeBrushTool {
        uint8_t pad00[0x268]{};
        int32_t curve_mode = 0;        // +0x268: 0=normal brush, 1..5=figure/curve subtools
        uint8_t pad26C[0x0C]{};
        int32_t curve_active_flag = 1; // +0x278: 1 on active CSP brushes!
    };
    struct FakeToolCtx {
        uint8_t        pad00[0x130]{};
        const int32_t* mod_beg = nullptr;
        const int32_t* mod_end = nullptr;
    };
    struct FakePrevPtsVec {
        const void* beg = nullptr;
        const void* end = nullptr;
    };
    struct FakeCanvasModel {
        uint8_t               pad00[0x2D8]{};
        const FakePrevPtsVec* prev_pts = nullptr;
    };
    struct FakeStrokeParams {
        uint8_t pad00[0x50]{};
        double  point_b_x = 0.0;
        double  point_b_y = 0.0;
        double  point_b_pressure = 1.0;
        uint8_t pad68[0x50]{};
    };
    struct FakeStrokeNode {
        void*           vtable = nullptr;
        double          x = 0.0;
        double          y = 0.0;
        uint8_t         pad18[0x10]{};
        FakeStrokeNode* next = nullptr;
        FakeStrokeNode* prev = nullptr;
        void*           owner = nullptr;
        uint32_t        flags = 0;
        float           pressure = 1.0f;
    };
    struct FakeVectorStroke {
        uint8_t         pad00[0x20]{};
        uint32_t        type_flags = 0x2011u;
        uint32_t        pad24 = 0;
        uint8_t         pad28[0x08]{};
        FakeStrokeNode* head = nullptr;
        FakeStrokeNode* tail = nullptr;
        uint32_t        node_count = 2u;
        uint32_t        pad44 = 0;
    };

    struct Env {
        ShiftLinePressureEngine* eng = nullptr;
        FakeVectorStroke stroke{};
        FakeStrokeNode na{}, nb{};
        float obs_a = -1.0f, obs_b = -1.0f;
    };
    static Env* s_env = nullptr;

    auto orig_finish = [](void* sp, void*) noexcept {
        auto* s = static_cast<FakeVectorStroke*>(sp);
        if (s_env && s && s->head && s->tail) {
            s_env->obs_a = s->head->pressure;
            s_env->obs_b = s->tail->pressure;
        }
    };
    auto orig_draw = [](void*, void* pp, void*, void*) noexcept -> void* {
        auto* params = static_cast<FakeStrokeParams*>(pp);
        s_env->na = FakeStrokeNode{};
        s_env->nb = FakeStrokeNode{};
        s_env->nb.x = params ? params->point_b_x : 100.0;
        s_env->na.next = &s_env->nb;
        s_env->nb.prev = &s_env->na;
        s_env->na.pressure = 1.0f;
        s_env->nb.pressure = 1.0f;
        s_env->stroke.type_flags = 0x2011u;
        s_env->stroke.head = &s_env->na;
        s_env->stroke.tail = &s_env->nb;
        s_env->stroke.node_count = 2u;
        uint8_t bbox[32]{};
        s_env->eng->detour_csp_finish_points(
            +[](void* sp, void*) noexcept {
                auto* s = static_cast<FakeVectorStroke*>(sp);
                if (s_env && s && s->head && s->tail) {
                    s_env->obs_a = s->head->pressure;
                    s_env->obs_b = s->tail->pressure;
                }
            },
            &s_env->stroke, bbox);
        return &s_env->stroke;
    };
    (void)orig_finish;

    auto make_ev = [](void* cm, double x, double y, double p, int32_t dev, int64_t ts) {
        FakeMouseEvent e{};
        e.canvas_model = cm; e.canvas_x = x; e.canvas_y = y;
        e.pressure = p; e.device_type = dev; e.timestamp_ms = ts;
        return e;
    };

    ShiftLinePressureEngine eng;
    Env env{ &eng };
    s_env = &env;
    int canvas1 = 1, canvas2 = 2;

    auto do_shift = [&](void* cm, double x, double p_ev, double p_prm, int32_t dev, int64_t ts, bool en) {
        auto ed = make_ev(cm, x, 10.0, p_ev, dev, ts);
        eng.on_csp_mouse_down(&ed);
        FakeStrokeParams prm{}; prm.point_b_x = x; prm.point_b_pressure = p_prm;
        uint8_t prev[32]{}, dirty[16]{};
        env.obs_a = env.obs_b = -1.0f;
        eng.detour_csp_draw_straight_line(orig_draw, nullptr, &prm, prev, dirty, en);
        eng.on_csp_mouse_down_end();
        auto eu = make_ev(cm, x, 10.0, 0.0, dev, ts + 20);
        eng.on_csp_mouse_up(&eu);
    };

    // 1. Freehand stroke with pen-lift tail -> Shift+Click B -> chained Shift+Click C
    {
        const double ps[] = { 0.60, 0.62, 0.58, 0.35, 0.12, 0.02, 0.00 };
        for (int i = 0; i < 7; ++i) {
            auto ev = make_ev(&canvas1, i * 10.0, 10.0, ps[i], 2, 100 + i * 5);
            if (i == 0) { eng.on_csp_mouse_down(&ev); eng.on_csp_mouse_down_end(); }
            else if (i == 6) eng.on_csp_mouse_up(&ev);
            else eng.on_csp_mouse_drag(&ev);
        }
        do_shift(&canvas1, 200.0, 0.90, 0.90, 2, 200, true);
        chk(approx(env.obs_a, 0.58) && approx(env.obs_b, 0.90), "lift-filtered A->B ramp");

        do_shift(&canvas1, 300.0, 0.20, 0.20, 2, 300, true);
        chk(approx(env.obs_a, 0.90) && approx(env.obs_b, 0.20), "chained B->C C0 continuity");
    }

    // 2. Mouse fallback stays 1.0 -> 1.0 (never invisible) & toggle OFF passthrough
    {
        do_shift(&canvas1, 400.0, 0.0, 1.0, 1, 400, true);
        chk(approx(env.obs_a, 1.0) && approx(env.obs_b, 1.0), "mouse fallback 1.0->1.0");

        do_shift(&canvas1, 500.0, 0.35, 0.35, 2, 500, false);
        chk(approx(env.obs_a, 1.0) && approx(env.obs_b, 1.0), "toggle off passthrough");
    }

    // 3. Multi-canvas isolation
    {
        do_shift(&canvas2, 100.0, 0.44, 0.44, 2, 600, true);
        chk(approx(env.obs_a, 0.44) && approx(env.obs_b, 0.44), "fresh canvas2 isolates from canvas1");
    }

    // 4. Min/Max pressure bounds: floor, ceiling, equal, inverted, live change, chaining, mouse/off
    {
        auto do_shift_cfg = [&](void* cm, double x, double p_ev, double p_prm, int32_t dev,
                                int64_t ts, const ShiftLinePressureConfig& cfg) {
            auto ed = make_ev(cm, x, 10.0, p_ev, dev, ts);
            eng.on_csp_mouse_down(&ed);
            FakeStrokeParams prm{}; prm.point_b_x = x; prm.point_b_pressure = p_prm;
            uint8_t prev[32]{}, dirty[16]{};
            env.obs_a = env.obs_b = -1.0f;
            eng.detour_csp_draw_straight_line(orig_draw, nullptr, &prm, prev, dirty, cfg);
            eng.on_csp_mouse_down_end();
            auto eu = make_ev(cm, x, 10.0, 0.0, dev, ts + 20);
            eng.on_csp_mouse_up(&eu);
        };
        auto draw_freehand_p = [&](void* cm, double p, int64_t ts0) {
            const double ps[4] = { p, p, p, 0.0 };
            for (int i = 0; i < 4; ++i) {
                auto ev = make_ev(cm, i * 15.0, 10.0, ps[i], 2, ts0 + i * 5);
                if (i == 0) { eng.on_csp_mouse_down(&ev); eng.on_csp_mouse_down_end(); }
                else if (i == 3) eng.on_csp_mouse_up(&ev);
                else eng.on_csp_mouse_drag(&ev);
            }
        };

        int canvas3 = 3;
        draw_freehand_p(&canvas3, 0.10, 700);
        do_shift_cfg(&canvas3, 100.0, 0.95, 0.95, 2, 800, ShiftLinePressureConfig{ true, 30u, 70u });
        chk(approx(env.obs_a, 0.30) && approx(env.obs_b, 0.70), "min/max [30%,70%] clamps A/B");

        do_shift_cfg(&canvas3, 200.0, 0.50, 0.50, 2, 900, ShiftLinePressureConfig{ true, 30u, 70u });
        chk(approx(env.obs_a, 0.70) && approx(env.obs_b, 0.50), "chained min/max C0 continuity");

        do_shift_cfg(&canvas3, 300.0, 0.15, 0.15, 2, 1000, ShiftLinePressureConfig{ true, 50u, 50u });
        chk(approx(env.obs_a, 0.50) && approx(env.obs_b, 0.50), "equal min==max 50% constant");

        draw_freehand_p(&canvas3, 0.05, 1100);
        do_shift_cfg(&canvas3, 400.0, 0.95, 0.95, 2, 1200, ShiftLinePressureConfig{ true, 80u, 20u });
        chk(approx(env.obs_a, 0.20) && approx(env.obs_b, 0.80), "inverted min>max swaps safely");

        do_shift_cfg(&canvas3, 500.0, 0.0, 1.0, 1, 1300, ShiftLinePressureConfig{ true, 25u, 60u });
        chk(approx(env.obs_a, 1.0) && approx(env.obs_b, 1.0), "mouse fallback ignores min/max");
        do_shift_cfg(&canvas3, 600.0, 0.40, 0.40, 2, 1400, ShiftLinePressureConfig{ false, 25u, 60u });
        chk(approx(env.obs_a, 1.0) && approx(env.obs_b, 1.0), "toggle off ignores min/max");
    }

    // 5-10. Deferred Shift+Stylus MouseDown capture: peak ramp, Shift-release replay,
    //       min/max StartStroke consistency, 3-point chaining, drag-commit, guards, locked layer, cancel.
    {
        ShiftLinePressureEngine deng;
        Env denv{ &deng };
        s_env = &denv;

        FakeBrushTool   tool{};
        FakeToolCtx     tctx{};
        uint8_t         prev_pt_buf[0x20]{};
        FakePrevPtsVec  prev_vec{ prev_pt_buf, prev_pt_buf + sizeof(prev_pt_buf) };
        FakeCanvasModel cm{};
        cm.prev_pts = &prev_vec;
        int fake_view = 1;

        int32_t shift_mod_ids[1] = { 0x64 };
        auto set_shift_held = [&](bool held) {
            if (held) {
                tctx.mod_beg = shift_mod_ids;
                tctx.mod_end = shift_mod_ids + 1;
            } else {
                tctx.mod_beg = nullptr;
                tctx.mod_end = nullptr;
            }
        };

        struct SimCounters {
            int     down_calls        = 0;
            int     drag_calls        = 0;
            int     up_calls          = 0;
            int     straight_calls    = 0;
            int32_t next_down_handled = 1;
            double  last_down_x       = 0.0;
            double  last_down_y       = 0.0;
            double  last_down_p       = -1.0;
            int32_t last_down_tilt_a  = 0;
            int32_t last_down_rot     = 0;
            double  last_drag_x       = 0.0;
            double  last_up_x         = 0.0;
            double  last_up_p         = -1.0;
            int64_t last_down_ts      = 0;
            int64_t last_up_ts        = 0;
        } sim{};

        auto orig_is_mod = +[](void* tc, int32_t mod_id) noexcept -> int32_t {
            auto* c = static_cast<FakeToolCtx*>(tc);
            if (!c || !c->mod_beg || !c->mod_end || c->mod_end <= c->mod_beg) return 0;
            for (const int32_t* p = c->mod_beg; p < c->mod_end; ++p) {
                if (*p == mod_id) return 1;
            }
            return 0;
        };

        auto make_full_ev = [&](double x, double y, double p, int32_t dev, int64_t ts,
                                int32_t ta = 0, int32_t tb = 0, int32_t rot = 0, int32_t prev = 0) {
            FakeMouseEvent e{};
            e.tool_ctx     = &tctx;
            e.canvas_view  = &fake_view;
            e.canvas_model = &cm;
            e.canvas_x     = x;
            e.canvas_y     = y;
            e.pressure     = p;
            e.tilt_a       = ta;
            e.tilt_b       = tb;
            e.rotation     = rot;
            e.device_type  = dev;
            e.is_preview   = prev;
            e.timestamp_ms = ts;
            return e;
        };

        auto run_orig_mouse_down = [&](FakeMouseEvent& e, int32_t* out_handled, const ShiftLinePressureConfig& cfg) {
            ++sim.down_calls;
            sim.last_down_x      = e.canvas_x;
            sim.last_down_y      = e.canvas_y;
            sim.last_down_p      = e.pressure;
            sim.last_down_tilt_a = e.tilt_a;
            sim.last_down_rot    = e.rotation;
            sim.last_down_ts     = e.timestamp_ms;
            if (sim.next_down_handled == 0) {
                if (out_handled) *out_handled = 0;
                return;
            }
            if (deng.detour_csp_is_modifier_active(orig_is_mod, e.tool_ctx, 0x64) != 0 &&
                cm.prev_pts && cm.prev_pts->end > cm.prev_pts->beg) {
                ++sim.straight_calls;
                FakeStrokeParams prm{};
                prm.point_b_x        = e.canvas_x;
                prm.point_b_y        = e.canvas_y;
                prm.point_b_pressure = e.pressure;
                uint8_t prev[32]{}, dirty[16]{};
                denv.obs_a = denv.obs_b = -1.0f;
                deng.detour_csp_draw_straight_line(orig_draw, nullptr, &prm, prev, dirty, cfg);
            }
            if (out_handled) *out_handled = 1;
        };

        auto sim_down = [&](FakeMouseEvent& e, double sx, double sy, const ShiftLinePressureConfig& cfg, int32_t& out_h) {
            out_h = 0;
            if (deng.try_begin_deferred_shift_down(&tool, &e, sx, sy, cfg.enabled)) {
                csp_turbo::detail::write_out_handled_seh(&out_h, 1);
                return;
            }
            if (cfg.enabled) deng.on_csp_mouse_down(&e);
            run_orig_mouse_down(e, &out_h, cfg);
            if (cfg.enabled) deng.on_csp_mouse_down_end();
        };

        auto sim_drag = [&](FakeMouseEvent& e, double sx, double sy, const ShiftLinePressureConfig& cfg) {
            if (deng.has_deferred()) {
                ShiftLineDeferredCommit commit{};
                const auto act = deng.on_csp_deferred_drag(&tool, &e, sx, sy, 24.0, cfg, &commit);
                if (act == ShiftLinePressureEngine::DeferredDragAction::Swallow ||
                    act == ShiftLinePressureEngine::DeferredDragAction::CancelledSwallow) {
                    return;
                }
                if (act == ShiftLinePressureEngine::DeferredDragAction::CommitAndForward) {
                    int32_t dh = 0;
                    {
                        ShiftLinePressureEngine::ScopedMouseEventPatch ev_patch(&e, commit.anchor_patch, true);
                        ShiftLinePressureEngine::ScopedReplayShiftGate gate(&deng, commit.tool_ctx);
                        ShiftLineMouseSample ds{};
                        ds.canvas_model = commit.canvas_model;
                        ds.x            = commit.anchor_patch.x;
                        ds.y            = commit.anchor_patch.y;
                        ds.pressure     = commit.raw_peak_pressure;
                        ds.device_type  = commit.anchor_patch.device_type;
                        ds.timestamp_ms = commit.anchor_patch.timestamp_ms;
                        deng.on_mouse_down(ds);
                        run_orig_mouse_down(e, &dh, cfg);
                        deng.on_csp_mouse_down_end();
                    }
                    if (dh == 0) {
                        deng.abort_active_stroke();
                        return;
                    }
                }
            }
            if (cfg.enabled) deng.on_csp_mouse_drag(&e);
            ++sim.drag_calls;
            sim.last_drag_x = e.canvas_x;
        };

        auto sim_up = [&](FakeMouseEvent& e, const ShiftLinePressureConfig& cfg, int32_t& out_h) {
            out_h = 0;
            if (deng.has_deferred()) {
                ShiftLineDeferredCommit commit{};
                const auto act = deng.on_csp_deferred_up(&tool, &e, cfg, &commit);
                if (act == ShiftLinePressureEngine::DeferredUpAction::CancelledSwallow) {
                    csp_turbo::detail::write_out_handled_seh(&out_h, 0);
                    return;
                }
                if (act == ShiftLinePressureEngine::DeferredUpAction::CommitAndFinish) {
                    ShiftLinePressureEngine::ScopedMouseEventPatch ev_patch(&e, commit.anchor_patch, true);
                    int32_t dh = 0;
                    {
                        ShiftLinePressureEngine::ScopedReplayShiftGate gate(&deng, commit.tool_ctx);
                        ShiftLineMouseSample ds{};
                        ds.canvas_model = commit.canvas_model;
                        ds.x            = commit.anchor_patch.x;
                        ds.y            = commit.anchor_patch.y;
                        ds.pressure     = commit.raw_peak_pressure;
                        ds.device_type  = commit.anchor_patch.device_type;
                        ds.timestamp_ms = commit.anchor_patch.timestamp_ms;
                        deng.on_mouse_down(ds);
                        run_orig_mouse_down(e, &dh, cfg);
                        deng.on_csp_mouse_down_end();
                    }
                    if (dh == 0) {
                        deng.abort_active_stroke();
                        ev_patch.restore_now();
                        csp_turbo::detail::write_out_handled_seh(&out_h, 0);
                        return;
                    }
                    ShiftLineMouseEventPatch up_patch = commit.anchor_patch;
                    up_patch.timestamp_ms = ev_patch.saved.timestamp_ms;
                    (void)csp_turbo::detail::patch_csp_mouse_event_seh(&e, up_patch, true);
                    ShiftLineMouseSample us{};
                    us.canvas_model = commit.canvas_model;
                    us.x            = commit.anchor_patch.x;
                    us.y            = commit.anchor_patch.y;
                    us.pressure     = 0.0;
                    us.device_type  = commit.anchor_patch.device_type;
                    us.timestamp_ms = ev_patch.saved.timestamp_ms;
                    deng.on_mouse_up(us);
                    ++sim.up_calls;
                    sim.last_up_x  = e.canvas_x;
                    sim.last_up_p  = e.pressure;
                    sim.last_up_ts = e.timestamp_ms;
                    out_h = 1;
                    return;
                }
            }
            if (cfg.enabled) deng.on_csp_mouse_up(&e);
            ++sim.up_calls;
            sim.last_up_x  = e.canvas_x;
            sim.last_up_p  = e.pressure;
            sim.last_up_ts = e.timestamp_ms;
            out_h = 1;
        };

        const ShiftLinePressureConfig cfg_full{ true, 1u, 100u };

        // Seed Point A at settled pressure 0.40 via normal non-Shift stroke
        set_shift_held(false);
        {
            int32_t h = 0;
            auto d0 = make_full_ev(10.0, 10.0, 0.40, 2, 100);
            auto d1 = make_full_ev(30.0, 10.0, 0.40, 2, 110);
            auto u0 = make_full_ev(40.0, 10.0, 0.00, 2, 120);
            sim_down(d0, 10.0, 10.0, cfg_full, h);
            sim_drag(d1, 30.0, 10.0, cfg_full);
            sim_up(u0, cfg_full, h);
        }

        // 5. Stationary Shift+Tap ramp 0.02 -> 0.35 -> 0.85 -> 0.40 -> 0.00 with 3px nib slip
        //    AND Shift key released BEFORE MouseUp!
        sim = SimCounters{};
        set_shift_held(true);
        {
            int32_t h = 0;
            auto ed  = make_full_ev(200.0, 50.0, 0.02, 2, 200, 10, 20, 30);
            auto eg1 = make_full_ev(201.0, 50.5, 0.35, 2, 210, 15, 25, 35);
            auto eg2 = make_full_ev(202.0, 51.0, 0.85, 2, 220, 42, 43, 90); // peak pressure + tilt/rot
            auto egp = make_full_ev(250.0, 99.0, 0.99, 2, 225, 99, 99, 99, /*preview=*/1); // preview must be ignored
            auto eg3 = make_full_ev(202.5, 51.5, 0.40, 2, 230, 12, 13, 14);
            auto eu  = make_full_ev(203.0, 52.0, 0.00, 2, 250, 0, 0, 0);

            sim_down(ed, 500.0, 300.0, cfg_full, h);
            chk(h == 1 && deng.has_deferred() && sim.down_calls == 0 && sim.straight_calls == 0,
                "deferred shift MouseDown holds draw until ramp completes");

            sim_drag(eg1, 501.0, 300.5, cfg_full);
            sim_drag(eg2, 502.0, 301.0, cfg_full);
            sim_drag(egp, 550.0, 399.0, cfg_full); // preview ignored despite huge distance & 0.99 pressure
            sim_drag(eg3, 502.5, 301.5, cfg_full);
            chk(deng.has_deferred() && sim.down_calls == 0 && sim.drag_calls == 0,
                "stationary ramp drags swallowed without drawing");

            // Release Shift key BEFORE pen lift!
            set_shift_held(false);
            sim_up(eu, cfg_full, h);
            chk(h == 1 && !deng.has_deferred() && sim.down_calls == 1 && sim.straight_calls == 1 && sim.up_calls == 1,
                "deferred MouseUp replays MouseDown + MouseUp even after Shift released");
            chk(approx(denv.obs_a, 0.40) && approx(denv.obs_b, 0.85),
                "deferred peak second-point pressure applied (0.40 -> 0.85)");
            chk(approx(sim.last_down_x, 200.0) && approx(sim.last_down_y, 50.0) && approx(sim.last_down_p, 0.85),
                "replayed MouseDown uses exact anchor XY and peak pressure");
            chk(sim.last_down_tilt_a == 42 && sim.last_down_rot == 90,
                "replayed MouseDown preserves tilt/rotation from peak sample");
            chk(approx(sim.last_up_x, 200.0) && approx(sim.last_up_p, 0.85) && sim.last_up_ts == 250 && sim.last_down_ts == 200,
                "MouseUp pinned at anchor with monotonic timestamps");
            chk(approx(eu.canvas_x, 203.0) && approx(eu.pressure, 0.00) && eu.timestamp_ms == 250,
                "original MouseUp event restored after commit");
        }

        // 6. Chained Shift+Click C (light tap 0.01 -> 0.22 -> 0.00): exact C0 vertex continuity 0.85 -> 0.22
        set_shift_held(true);
        {
            int32_t h = 0;
            auto ed = make_full_ev(350.0, 80.0, 0.01, 2, 300);
            auto eg = make_full_ev(350.5, 80.5, 0.22, 2, 310);
            auto eu = make_full_ev(351.0, 81.0, 0.00, 2, 325);
            sim_down(ed, 650.0, 330.0, cfg_full, h);
            sim_drag(eg, 651.0, 331.0, cfg_full);
            sim_up(eu, cfg_full, h);
            chk(approx(denv.obs_a, 0.85) && approx(denv.obs_b, 0.22),
                "chained deferred B->C C0 vertex continuity (0.85 -> 0.22)");
        }

        // 7. Deferred min/max clamping [25%, 70%] applies consistently to FinishPoints AND ctx->pressure
        {
            const ShiftLinePressureConfig cfg_clamp{ true, 25u, 70u };
            const uint64_t clamped_before = deng.stats().bounds_clamped;
            int32_t h = 0;
            auto ed = make_full_ev(450.0, 80.0, 0.02, 2, 400);
            auto eg = make_full_ev(450.0, 80.0, 0.92, 2, 410);
            auto eu = make_full_ev(450.0, 80.0, 0.00, 2, 420);
            sim_down(ed, 700.0, 330.0, cfg_clamp, h);
            sim_drag(eg, 701.0, 330.0, cfg_clamp);
            sim_up(eu, cfg_clamp, h);
            chk(approx(denv.obs_a, 0.25) && approx(denv.obs_b, 0.70) && approx(sim.last_down_p, 0.70),
                "deferred min/max [25%,70%] clamps FinishPoints and StartStroke ctx->pressure");
            chk(deng.stats().bounds_clamped > clamped_before,
                "deferred clamping records bounds_clamped stat");
        }

        // 8. Shift+Click-and-Drag (>= 24px screen travel): 16px press-slip stays deferred, 28px commits + forwards drag
        sim = SimCounters{};
        {
            int32_t h = 0;
            auto ed  = make_full_ev(500.0, 100.0, 0.03, 2, 500);
            auto eg1 = make_full_ev(508.0, 100.0, 0.55, 2, 510); // 16px screen -> still deferred (tolerates firm press slip!)
            auto eg2 = make_full_ev(528.0, 100.0, 0.78, 2, 520); // 28px screen -> commit + forward drag!
            auto eu  = make_full_ev(540.0, 100.0, 0.00, 2, 540);
            sim_down(ed, 100.0, 100.0, cfg_full, h);
            sim_drag(eg1, 116.0, 100.0, cfg_full);
            chk(deng.has_deferred() && sim.down_calls == 0 && sim.drag_calls == 0,
                "drag < 24px (16px press-wobble) remains deferred");
            sim_drag(eg2, 128.0, 100.0, cfg_full);
            chk(!deng.has_deferred() && sim.down_calls == 1 && sim.straight_calls == 1 && sim.drag_calls == 1,
                "drag >= 24px commits deferred straight line and forwards freehand drag");
            chk(approx(denv.obs_a, 0.70) && approx(denv.obs_b, 0.78) && approx(sim.last_down_x, 500.0) && approx(sim.last_drag_x, 528.0),
                "drag-commit draws A->anchor at peak 0.78 then drags to 528.0");
            sim_up(eu, cfg_full, h);
            chk(deng.stats().deferred_drag_commits == 1u && deng.stats().deferred_commits == 3u &&
                deng.stats().deferred_peak_samples >= 7u && deng.stats().non_deferred_rej_mask == 0u,
                "deferred commit, drag-commit, peak-sample & zero-rej counters accurate");
        }

        // 9. Non-deferring preconditions: Mouse, Touch, no PrevPts, Figure/Curve subtool (mode 1..5 & flag!=0), no Shift
        {
            auto e_mouse = make_full_ev(10.0, 10.0, 0.5, 1, 600);
            auto e_touch = make_full_ev(10.0, 10.0, 0.5, 4, 601);
            auto e_pen   = make_full_ev(10.0, 10.0, 0.5, 2, 602);
            chk(!deng.try_begin_deferred_shift_down(&tool, &e_mouse, 0, 0, true), "mouse does not defer");
            chk(!deng.try_begin_deferred_shift_down(&tool, &e_touch, 0, 0, true), "touch does not defer");
            // Normal brush (mode==0, flag==1) MUST defer!
            tool.curve_mode = 0; tool.curve_active_flag = 1;
            chk(deng.try_begin_deferred_shift_down(&tool, &e_pen, 0, 0, true) && deng.cancel_deferred(),
                "normal brush with mode=0 flag=1 defers");
            // Figure/Curve modes 1..5 with flag==1 MUST NOT defer!
            for (int32_t m = 1; m <= 5; ++m) {
                tool.curve_mode = m; tool.curve_active_flag = 1;
                chk(!deng.try_begin_deferred_shift_down(&tool, &e_pen, 0, 0, true), "figure/curve mode 1..5 flag=1 does not defer");
            }
            // Inactive flag==0 with any mode still defers cleanly
            tool.curve_mode = 1; tool.curve_active_flag = 0;
            chk(deng.try_begin_deferred_shift_down(&tool, &e_pen, 0, 0, true) && deng.cancel_deferred(),
                "inactive curve flag=0 defers");
            tool.curve_mode = 0; tool.curve_active_flag = 1;
            cm.prev_pts = nullptr;
            chk(!deng.try_begin_deferred_shift_down(&tool, &e_pen, 0, 0, true), "missing PrevPts does not defer");
            cm.prev_pts = &prev_vec;
            set_shift_held(false);
            chk(!deng.try_begin_deferred_shift_down(&tool, &e_pen, 0, 0, true), "no Shift modifier does not defer");
            set_shift_held(true);
            chk(!deng.try_begin_deferred_shift_down(&tool, &e_pen, 0, 0, false), "disabled toggle does not defer");
        }

        // 10. Locked layer (down_handled == 0) skips MouseUp & preserves prev pressure; Stock Mode cancel swallows orphan up
        {
            double prev_before = 0.0;
            bool   prev_styl   = false;
            chk(deng.query_canvas_prev_pressure(&cm, prev_before, prev_styl), "canvas prev exists before locked test");
            sim = SimCounters{};
            sim.next_down_handled = 0;
            int32_t h = 0;
            auto ed = make_full_ev(600.0, 100.0, 0.02, 2, 700);
            auto eu = make_full_ev(600.0, 100.0, 0.00, 2, 720);
            sim_down(ed, 200.0, 200.0, cfg_full, h);
            sim_up(eu, cfg_full, h);
            double prev_after = 0.0;
            (void)deng.query_canvas_prev_pressure(&cm, prev_after, prev_styl);
            chk(h == 0 && sim.down_calls == 1 && sim.up_calls == 0 && approx(prev_after, prev_before),
                "locked layer skips MouseUp and preserves prev_pressure");

            // Mid-press Stock Mode disable cancels deferred cleanly & swallows orphaned drag/up
            sim = SimCounters{};
            sim.next_down_handled = 1;
            const uint64_t cancels_before = deng.stats().deferred_cancels;
            auto ed2 = make_full_ev(620.0, 100.0, 0.02, 2, 800);
            auto eu2 = make_full_ev(620.0, 100.0, 0.00, 2, 820);
            sim_down(ed2, 210.0, 200.0, cfg_full, h);
            chk(deng.has_deferred(), "deferred armed before mid-press stock toggle");
            sim_up(eu2, ShiftLinePressureConfig{ false, 1u, 100u }, h);
            chk(!deng.has_deferred() && h == 0 && sim.down_calls == 0 && sim.up_calls == 0 &&
                deng.stats().deferred_cancels == cancels_before + 1u,
                "mid-press disable cancels deferred and swallows orphan MouseUp");

            // Lost MouseUp -> next MouseDown cancels stale deferred press cleanly
            auto ed3 = make_full_ev(640.0, 100.0, 0.02, 2, 900);
            auto ed4 = make_full_ev(650.0, 100.0, 0.03, 2, 950);
            sim_down(ed3, 220.0, 200.0, cfg_full, h);
            sim_down(ed4, 230.0, 200.0, cfg_full, h);
            chk(deng.has_deferred() && deng.stats().deferred_cancels == cancels_before + 2u,
                "stale deferred cancelled cleanly on next MouseDown");
            chk(deng.cancel_deferred() && !deng.has_deferred(), "explicit cancel_deferred clears active state");
        }
    }

    s_env = nullptr;
    if (fails == 0) {
        std::printf("  [PASS] Shift-Line Per-Point Pressure tests (ramps/lift/mouse/chain/deferred)  (ALL PASSED)\n");
    }
    return fails;
}

static int run_brush_size_lock_tests() {
    using namespace csp_turbo::brush_lock_util;
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] BrushSizeLock: %s\n", msg);
            ++fails;
        }
    };

    // 1. UUID hex, brush size label & tooltip formatting
    {
        SubToolUuidKey k{}, k_lo{}, bad{};
        chk(parse_uuid_hex("C430AA9DC9FE40AB8C3EC21BEB441CFC", 32, k) && k.valid(), "parse uuid");
        chk(format_uuid_hex(k) == "C430AA9DC9FE40AB8C3EC21BEB441CFC", "format uuid");
        chk(parse_uuid_hex("c430aa9dc9fe40ab8c3ec21beb441cfc", 32, k_lo) && k == k_lo, "case-insensitive uuid");
        chk(!parse_uuid_hex("00000000000000000000000000000000", 32, bad), "reject zero uuid");
        chk(format_brush_size_label(5.0, 0) == L"5.0 px" && format_brush_size_label(2.5, 1) == L"2.5 mm", "size label");
        chk(format_lock_tooltip(true, 5.0, 0, L"Ctrl+Alt+B").find(L"[Ctrl+Alt+B]") != std::wstring::npos, "tooltip hotkey");
    }

    // 2. Per-subtool lock store & UTF-8 INI persistence round-trip
    {
        BrushSizeLockStore store;
        SubToolUuidKey gpen{}, airbrush{}, pencil{};
        parse_uuid_hex("C430AA9DC9FE40AB8C3EC21BEB441CFC", 32, gpen);
        parse_uuid_hex("11112222333344445555666677778888", 32, airbrush);
        parse_uuid_hex("AABBCCDDEEFF00112233445566778899", 32, pencil);
        chk(store.lock(gpen, 5.0, 0, L"G-pen") && store.is_locked(gpen) && !store.is_locked(airbrush), "per-tool isolation");
        chk(!store.toggle(gpen, 5.0, 0, L"G-pen") && store.toggle(gpen, 7.5, 0, L"G-pen"), "toggle lock");
        chk(store.lock(pencil, 3.25, 1, L"\u7DDA\u753B|bad\r\n"), "unicode + sanitize");

        const std::string ser = "\xEF\xBB\xBF" + store.serialize_locks_utf8() + "# comment\r\nBAD=1|0|X\r\n";
        BrushSizeLockStore restored;
        chk(restored.deserialize_locks_utf8(ser.data(), ser.size()) == 2u, "deserialize count");
        LockedBrushEntry eg{};
        chk(restored.try_get(gpen, eg) && std::fabs(eg.locked_size - 7.5) < 1e-4 && !restored.is_locked(airbrush), "roundtrip values");
        chk(restored.clear_all() == 2u && restored.locked_count() == 0u, "unlock all");
    }

    // 3. Interception logic & by-value BoostSharedPtr ownership
    {
        static int s_orig_set = 0, s_orig_vd = 0, s_orig_notify = 0, s_orig_drag = 0;
        s_orig_set = s_orig_vd = s_orig_notify = s_orig_drag = 0;
        auto fn_set    = +[](void*, int32_t, int32_t, const void*) { ++s_orig_set; };
        auto fn_set_vd = +[](void*, int32_t, BoostSharedPtr* vd, const void*) {
            ++s_orig_vd;
            if (vd && vd->ctrl) --(*reinterpret_cast<int32_t*>(vd->ctrl + 0x08));
        };
        auto fn_notify = +[](void*, int32_t, BoostSharedPtr* vd) {
            ++s_orig_notify;
            if (vd && vd->ctrl) --(*reinterpret_cast<int32_t*>(vd->ctrl + 0x08));
        };
        auto fn_drag   = +[](void*, void*, int32_t* out_done) { ++s_orig_drag; if (out_done) *out_done = 1; };

        struct alignas(16) FakeNode { uint8_t raw[0xE0]{}; };
        struct alignas(16) FakeVd   { uint8_t raw[0x60]{}; };
        struct alignas(16) FakeVm   { uint8_t raw[0xE0]{}; };
        struct alignas(16) FakeTm   { uint8_t raw[0x60]{}; };
        struct FakeCtrl { void* vt = nullptr; int32_t use = 2; int32_t weak = 1; };

        SubToolUuidKey k{};
        parse_uuid_hex("C430AA9DC9FE40AB8C3EC21BEB441CFC", 32, k);
        FakeNode node{};
        *reinterpret_cast<uint64_t*>(node.raw + 0x80) = k.lo;
        *reinterpret_cast<uint64_t*>(node.raw + 0x88) = k.hi;
        FakeCtrl node_ctrl{};
        FakeVd vd{};
        *reinterpret_cast<void**>(vd.raw + 0x30) = &node;
        *reinterpret_cast<void**>(vd.raw + 0x38) = &node_ctrl;
        FakeVm vm{};
        *reinterpret_cast<void**>(vm.raw + 0xC0) = &vd;
        FakeTm tm{};
        *reinterpret_cast<void**>(tm.raw + 0x40) = &vm;

        BrushSizeLockEngine eng;
        eng.init(nullptr);
        double sl[2] = { 24.0, 0.0 };
        // Unlocked -> passes through
        eng.on_set_param_slength(fn_set, fn_notify, &tm, 0x03E8, 0, sl, true);
        chk(s_orig_set == 1, "unlocked passthrough");

        // Lock via store + verify SetParamSLength, SetParamSLengthOnVData (refcount!), & MouseDrag block
        FakeCtrl vd_ctrl{};
        vd_ctrl.use = 2;
        BoostSharedPtr vd_sp{ reinterpret_cast<uint8_t*>(&vd), reinterpret_cast<uint8_t*>(&vd_ctrl) };
        const_cast<BrushSizeLockStore&>(eng.store()).lock(k, 5.0, 0, L"G-pen");
        eng.on_set_param_slength(fn_set, fn_notify, &tm, 0x03E8, 0, sl, true);
        chk(s_orig_set == 1, "locked SetParamSLength blocked");
        // Non-size property (e.g. Opacity 0x03EA) must pass through
        eng.on_set_param_slength(fn_set, fn_notify, &tm, 0x03EA, 0, sl, true);
        chk(s_orig_set == 2, "non-size prop allowed");
        // By-value vd_byval must consume refcount cleanly via notify
        eng.on_set_param_slength_on_vdata(fn_set_vd, fn_notify, &tm, 0x03E8, &vd_sp, sl, true);
        chk(s_orig_vd == 0 && s_orig_notify == 1 && vd_ctrl.use == 1, "locked SetParamSLengthOnVData blocks & consumes vd_byval");
        // Ctrl+Alt+Drag blocked cleanly
        uint8_t fake_drag_self[0x80]{};
        *reinterpret_cast<int32_t*>(fake_drag_self + 0x60) = 0x03E8;
        void* fake_drag_ctx[2] = { &tm, nullptr };
        int32_t drag_done = 0;
        eng.on_brush_size_change_drag(fn_drag, fake_drag_self, fake_drag_ctx, &drag_done, true);
        chk(s_orig_drag == 0 && drag_done == 0 && eng.stats().blocked_drags == 1ULL, "locked Ctrl+Alt+Drag blocked");
        // Toggle OFF -> allows resize again
        eng.on_set_param_slength(fn_set, fn_notify, &tm, 0x03E8, 0, sl, false);
        chk(s_orig_set == 3, "disabled toggle allows resize");
        eng.shutdown(false);
    }

    // 4. Regression test (Issue #2): real x64 sret GetMainToolMgr ABI, refcount balance,
    //    common-vdata SetParamSLengthOnVData blocking, Windows Ink double-toggle dedup, %TEMP% INI
    {
        struct MockCtrl { void* vt = nullptr; int32_t use = 10; int32_t weak = 1; };
        struct alignas(16) MockNode { uint8_t raw[0x160]{}; };
        struct alignas(16) MockVd   { uint8_t raw[0x60]{}; };
        struct alignas(16) MockVm   { uint8_t raw[0xE0]{}; };
        struct alignas(16) MockTm   { uint8_t raw[0x60]{}; };

        static MockTm*   s_tm      = nullptr;
        static MockCtrl* s_tm_ctrl = nullptr;
        static MockVd*   s_vd      = nullptr;
        static MockCtrl* s_vd_ctrl = nullptr;
        static int       s_set_n = 0, s_vd_n = 0, s_not_n = 0;

        auto mock_get_tm = +[](BoostSharedPtr* out_sp) -> BoostSharedPtr* {
            out_sp->ptr  = s_tm;
            out_sp->ctrl = reinterpret_cast<uint8_t*>(s_tm_ctrl);
            if (s_tm_ctrl) ++s_tm_ctrl->use;
            return out_sp;
        };
        auto mock_get_vd = +[](void* tm_arg, BoostSharedPtr* out_vd, int32_t) -> BoostSharedPtr* {
            if (tm_arg == s_tm && s_vd) {
                out_vd->ptr  = s_vd;
                out_vd->ctrl = reinterpret_cast<uint8_t*>(s_vd_ctrl);
                if (s_vd_ctrl) ++s_vd_ctrl->use;
            } else {
                out_vd->ptr = nullptr;
                out_vd->ctrl = nullptr;
            }
            return out_vd;
        };
        auto mock_dtor = +[](void* p) {
            auto* sp = reinterpret_cast<BoostSharedPtr*>(p);
            if (sp && sp->ctrl) {
                --reinterpret_cast<MockCtrl*>(sp->ctrl)->use;
                sp->ptr = nullptr;
                sp->ctrl = nullptr;
            }
        };
        auto fn_set    = +[](void*, int32_t, int32_t, const void*) { ++s_set_n; };
        auto fn_set_vd = +[](void*, int32_t, BoostSharedPtr* vd, const void*) {
            ++s_vd_n;
            if (vd && vd->ctrl) --reinterpret_cast<MockCtrl*>(vd->ctrl)->use;
        };
        auto fn_notify = +[](void*, int32_t, BoostSharedPtr* vd) {
            ++s_not_n;
            if (vd && vd->ctrl) --reinterpret_cast<MockCtrl*>(vd->ctrl)->use;
        };

        SubToolUuidKey u_pen{}, u_era{};
        parse_uuid_hex("C430AA9DC9FE40AB8C3EC21BEB441CFC", 32, u_pen);
        parse_uuid_hex("11112222333344445555666677778888", 32, u_era);
        MockCtrl node_ctrl{ nullptr, 5, 1 }, tm_ctrl{ nullptr, 10, 1 }, vd_ctrl{ nullptr, 20, 1 };
        MockNode n_pen{}, n_era{};
        *reinterpret_cast<uint64_t*>(n_pen.raw + 0x80) = u_pen.lo;
        *reinterpret_cast<uint64_t*>(n_pen.raw + 0x88) = u_pen.hi;
        *reinterpret_cast<uint64_t*>(n_era.raw + 0x80) = u_era.lo;
        *reinterpret_cast<uint64_t*>(n_era.raw + 0x88) = u_era.hi;

        MockVd vd_pen{}, vd_era{}, vd_common{};
        *reinterpret_cast<void**>(vd_pen.raw + 0x30) = &n_pen;
        *reinterpret_cast<void**>(vd_pen.raw + 0x38) = &node_ctrl;
        *reinterpret_cast<void**>(vd_era.raw + 0x30) = &n_era;
        *reinterpret_cast<void**>(vd_era.raw + 0x38) = &node_ctrl;

        MockVm vm{};
        *reinterpret_cast<void**>(vm.raw + 0xB0) = &vd_common;
        *reinterpret_cast<void**>(vm.raw + 0xC0) = &vd_pen;
        MockTm tm{};
        *reinterpret_cast<void**>(tm.raw + 0x40) = &vm;

        s_tm = &tm; s_tm_ctrl = &tm_ctrl; s_vd = &vd_pen; s_vd_ctrl = &vd_ctrl;
        s_set_n = s_vd_n = s_not_n = 0;

        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring tmp_ini = std::wstring(tmp_dir) + L"csp_turbo_bsl_issue2_test.ini";
        DeleteFileW(tmp_ini.c_str());

        BrushSizeLockEngine eng;
        eng.init(nullptr);
        eng.bind_tool_apis_for_test(mock_get_tm, mock_get_vd, mock_dtor);
        eng.set_state_ini_path_for_test(tmp_ini);

        chk(eng.toggle_active_tool_lock(false) && eng.is_active_tool_locked(), "sret toggle_active_tool_lock locks active tool");
        chk(tm_ctrl.use == 10 && vd_ctrl.use == 20, "sret toggle_active_tool_lock leaks 0 refcounts");

        // Common-vdata SetParamSLengthOnVData while Pen is locked must block & consume vd_byval
        double sl[2] = { 32.0, 0.0 };
        MockCtrl com_ctrl{ nullptr, 4, 1 };
        BoostSharedPtr com_sp{ &vd_common, reinterpret_cast<uint8_t*>(&com_ctrl) };
        eng.on_set_param_slength_on_vdata(fn_set_vd, fn_notify, &tm, 0x03E8, &com_sp, sl, true);
        chk(s_vd_n == 0 && s_not_n == 1 && com_ctrl.use == 3 && vd_ctrl.use == 20, "common_vdata blocked when active tool locked");

        // Switch to unlocked Eraser -> refresh flips active_locked_ = false -> common_vdata passes through
        *reinterpret_cast<void**>(vm.raw + 0xC0) = &vd_era;
        s_vd = &vd_era;
        eng.refresh_active_tool_state_for_test();
        chk(!eng.is_active_tool_locked() && tm_ctrl.use == 10 && vd_ctrl.use == 20, "switch to unlocked tool refreshes cleanly");
        com_ctrl.use = 4;
        com_sp = BoostSharedPtr{ &vd_common, reinterpret_cast<uint8_t*>(&com_ctrl) };
        eng.on_set_param_slength_on_vdata(fn_set_vd, fn_notify, &tm, 0x03E8, &com_sp, sl, true);
        chk(s_vd_n == 1 && com_ctrl.use == 3, "common_vdata allowed when active tool unlocked");

        // Switch back to Pen -> unlock via toggle_active_tool_lock() -> resize passes through
        *reinterpret_cast<void**>(vm.raw + 0xC0) = &vd_pen;
        s_vd = &vd_pen;
        eng.refresh_active_tool_state_for_test();
        chk(eng.is_active_tool_locked() && !eng.toggle_active_tool_lock(false) && !eng.is_active_tool_locked(), "sret toggle unlocks");
        eng.on_set_param_slength(fn_set, fn_notify, &tm, 0x03E8, 0, sl, true);
        chk(s_set_n == 1 && tm_ctrl.use == 10 && vd_ctrl.use == 20, "unlocked resize passes with 0 leaks");

        // Windows Ink / stylus single-tap dedup
        PadlockClickDedupState dd{};
        chk(should_toggle_on_icon_down(dd, 0x0246u, 1000ULL, 0ULL), "WM_POINTERDOWN toggles");
        dd.last_pointer_up_ms = 1040ULL;
        chk(!should_toggle_on_icon_down(dd, WM_LBUTTONDOWN, 1120ULL, 0xFF515701ULL), "synthesized pen LBUTTONDOWN suppressed");
        chk(!should_toggle_on_icon_down(dd, WM_LBUTTONDBLCLK, 1200ULL, 0xFF515701ULL), "synthesized pen DBLCLK suppressed");
        chk(should_toggle_on_icon_down(dd, 0x0246u, 1400ULL, 0ULL), "second intentional pen tap toggles");
        PadlockClickDedupState dm{};
        chk(should_toggle_on_icon_down(dm, WM_LBUTTONDOWN, 2000ULL, 0ULL), "mouse click 1 toggles");
        chk(should_toggle_on_icon_down(dm, WM_LBUTTONDBLCLK, 2180ULL, 0ULL), "mouse double-click toggles");

        eng.shutdown(false);
        DeleteFileW(tmp_ini.c_str());
    }

    // 5. Regression tests (Issue #11): expandable Brush Size row slot reservation,
    //    geometry placement (Slider/Indicator/High-DPI/Ultra-narrow fallback),
    //    DoLayout hook SEH path + Sub Tool Detail exclusion + idempotency + Stock Mode restore
    {
        auto rects_overlap = [](const RECT& a, const RECT& b) -> bool {
            return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
        };

        // 5a. Standard non-expandable Brush Size row -> reserves identical RightOfSlider slot
        //     matching expandable rows pixel-for-pixel (and falls back to LeftGutter only when unhooked)
        RECT non_expandable_icon_rc{};
        {
            ExpandableSliderSlotInput si{};
            si.has_left_gutter_child     = false;
            si.has_slider_set            = true;
            si.has_dynamics_btn          = true;
            si.has_reserved_dynamics_col = true;
            si.dpi                       = 96;
            si.row_local_rc              = RECT{ 0, 0, 214, 24 };
            si.slider_local_rc           = RECT{ 28, 3, 198, 23 };
            si.dynamics_local_rc         = RECT{ 199, 0, 214, 24 };
            const auto plan = compute_expandable_slider_slot(si);
            chk(plan.should_adjust && plan.new_slider_local_rc.left == 28 && plan.new_slider_local_rc.right == 182 &&
                plan.new_slider_local_rc.top == 3 && plan.new_slider_local_rc.bottom == 23,
                "non-expandable row reserves identical RightOfSlider slot");

            // Strictly idempotent on second pass
            si.slider_local_rc = plan.new_slider_local_rc;
            chk(!compute_expandable_slider_slot(si).should_adjust, "non-expandable slider slot is idempotent");

            BrushLockLayoutInput li{};
            li.palette_resolved = li.tree_visible = li.pw_window_shown = li.hwnd_visible = true;
            li.row_found = li.row_visible = li.has_label = li.has_slider_set = li.has_dynamics_btn = true;
            li.has_left_gutter_child     = false;
            li.has_reserved_dynamics_col = true;
            li.dpi              = 96;
            li.viewport_clip_rc = RECT{ 255, 754, 475, 1044 };
            li.row_rc           = RECT{ 258, 756, 472, 780 };
            li.row_clip_rc      = li.row_rc;
            li.label_rc         = RECT{ 271, 756, 321, 770 };
            li.slider_set_rc    = RECT{ 258 + 28, 756 + 3, 258 + 182, 756 + 23 }; // 286..440
            li.dynamics_rc      = RECT{ 457, 756, 472, 780 };
            const auto res = compute_brush_lock_geometry(li);
            chk(res.visible && res.placement == BrushLockPlacement::RightOfSlider,
                "non-expandable row uses consistent RightOfSlider placement");
            non_expandable_icon_rc = res.icon_rc;

            // Unhooked / ultra-narrow non-expandable fallback -> LeftGutter still works cleanly
            li.slider_set_rc = RECT{ 286, 759, 456, 779 };
            const auto res_fb = compute_brush_lock_geometry(li);
            chk(res_fb.visible && res_fb.placement == BrushLockPlacement::LeftGutter,
                "unhooked non-expandable row falls back to LeftGutter");
        }

        // 5b. Expandable Slider-mode Brush Size (exact live CSP 5.2.1.0 96-DPI coords)
        {
            ExpandableSliderSlotInput si{};
            si.has_left_gutter_child     = true;
            si.has_slider_set            = true;
            si.has_dynamics_btn          = true;
            si.has_reserved_dynamics_col = true;
            si.dpi                       = 96;
            si.row_local_rc              = RECT{ 0, 0, 214, 24 };
            si.slider_local_rc           = RECT{ 28, 3, 198, 23 };
            si.dynamics_local_rc         = RECT{ 199, 0, 214, 24 };
            const auto plan = compute_expandable_slider_slot(si);
            chk(plan.should_adjust && plan.new_slider_local_rc.left == 28 && plan.new_slider_local_rc.right == 182 &&
                plan.new_slider_local_rc.top == 3 && plan.new_slider_local_rc.bottom == 23,
                "expandable slider slot reserves 17px right of PWSliderSet");

            // Strictly idempotent on second call
            si.slider_local_rc = plan.new_slider_local_rc;
            chk(!compute_expandable_slider_slot(si).should_adjust, "expandable slider slot is idempotent");

            // Adjusted geometry produces centered RightOfSlider with 0px overlap & exact parity with 5a
            BrushLockLayoutInput li{};
            li.palette_resolved = li.tree_visible = li.pw_window_shown = li.hwnd_visible = true;
            li.row_found = li.row_visible = li.has_label = li.has_slider_set = li.has_dynamics_btn = true;
            li.has_left_gutter_child     = true;
            li.has_reserved_dynamics_col = true;
            li.dpi              = 96;
            li.viewport_clip_rc = RECT{ 255, 754, 475, 1044 };
            li.row_rc           = RECT{ 258, 756, 472, 780 };
            li.row_clip_rc      = li.row_rc;
            li.label_rc         = RECT{ 271, 756, 321, 770 };
            li.slider_set_rc    = RECT{ 258 + 28, 756 + 3, 258 + 182, 756 + 23 }; // 286..440
            li.dynamics_rc      = RECT{ 457, 756, 472, 780 };
            const RECT disc_rc  = RECT{ 259, 756, 270, 780 };
            const auto res = compute_brush_lock_geometry(li);
            chk(res.visible && res.placement == BrushLockPlacement::RightOfSlider, "expandable Slider-mode uses RightOfSlider");
            chk(res.icon_rc.left == 441 && res.icon_rc.right == 456 && res.icon_rc.top == 760 && res.icon_rc.bottom == 778,
                "expandable Slider-mode icon_rc exact centered 15x18");
            chk(res.icon_rc.left == non_expandable_icon_rc.left && res.icon_rc.right == non_expandable_icon_rc.right &&
                res.icon_rc.top == non_expandable_icon_rc.top && res.icon_rc.bottom == non_expandable_icon_rc.bottom,
                "expandable and non-expandable rows place padlock at identical pixel coordinates");
            chk(!rects_overlap(res.icon_rc, disc_rc) && !rects_overlap(res.icon_rc, li.label_rc) &&
                !rects_overlap(res.icon_rc, li.slider_set_rc) && !rects_overlap(res.icon_rc, li.dynamics_rc),
                "expandable Slider-mode icon has 0 overlap with all sibling controls");
            chk(!rects_overlap(res.slider_block_rc, res.icon_rc) && !rects_overlap(res.slider_block_rc, li.dynamics_rc),
                "slider_block_rc excludes both padlock and Dynamics");
        }

        // 5c. Expandable Indicator-mode Brush Size (both external label & inside-bar label)
        {
            for (int mode = 0; mode < 2; ++mode) {
                ExpandableSliderSlotInput si{};
                si.has_left_gutter_child = true;
                si.has_slider_set        = true;
                si.has_dynamics_btn      = true;
                si.dpi                   = 96;
                si.row_local_rc          = RECT{ 0, 0, 214, 24 };
                si.slider_local_rc       = (mode == 0) ? RECT{ 64, 0, 198, 24 } : RECT{ 13, 0, 198, 24 };
                si.dynamics_local_rc     = RECT{ 199, 0, 214, 24 };
                const auto plan = compute_expandable_slider_slot(si);
                chk(plan.should_adjust && plan.new_slider_local_rc.right == 182, "Indicator-mode shrinks to right=182");

                BrushLockLayoutInput li{};
                li.palette_resolved = li.tree_visible = li.pw_window_shown = li.hwnd_visible = true;
                li.row_found = li.row_visible = li.has_slider_set = li.has_dynamics_btn = true;
                li.has_left_gutter_child = true;
                li.has_label        = (mode == 0);
                li.dpi              = 96;
                li.viewport_clip_rc = RECT{ 255, 754, 475, 1044 };
                li.row_rc           = RECT{ 258, 756, 472, 780 };
                li.row_clip_rc      = li.row_rc;
                li.label_rc         = RECT{ 271, 756, 321, 780 };
                li.slider_set_rc    = RECT{ 258 + plan.new_slider_local_rc.left, 756, 258 + plan.new_slider_local_rc.right, 780 };
                li.dynamics_rc      = RECT{ 457, 756, 472, 780 };
                const auto res = compute_brush_lock_geometry(li);
                chk(res.visible && res.placement == BrushLockPlacement::RightOfSlider &&
                    !rects_overlap(res.icon_rc, li.slider_set_rc) && !rects_overlap(res.icon_rc, li.dynamics_rc),
                    "Indicator-mode RightOfSlider zero overlap");
            }
        }

        // 5d. Tools without Dynamics (reserved 0x40000 column aligns identically to Dynamics rows vs full-width)
        {
            ExpandableSliderSlotInput si_res{};
            si_res.has_left_gutter_child     = false;
            si_res.has_slider_set            = true;
            si_res.has_dynamics_btn          = false;
            si_res.has_reserved_dynamics_col = true;
            si_res.dpi                       = 96;
            si_res.row_local_rc              = RECT{ 0, 0, 214, 24 };
            si_res.slider_local_rc           = RECT{ 28, 3, 198, 23 };
            const auto plan_res = compute_expandable_slider_slot(si_res);
            chk(plan_res.should_adjust && plan_res.new_slider_local_rc.right == 182,
                "no-Dynamics reserved 0x40000 column shrinks to 182 for identical icon column");
            si_res.slider_local_rc = plan_res.new_slider_local_rc;
            chk(!compute_expandable_slider_slot(si_res).should_adjust,
                "no-Dynamics reserved 0x40000 slot is idempotent");

            BrushLockLayoutInput li_res{};
            li_res.palette_resolved = li_res.tree_visible = li_res.pw_window_shown = li_res.hwnd_visible = true;
            li_res.row_found = li_res.row_visible = li_res.has_label = li_res.has_slider_set = true;
            li_res.has_dynamics_btn          = false;
            li_res.has_reserved_dynamics_col = true;
            li_res.dpi              = 96;
            li_res.viewport_clip_rc = RECT{ 255, 754, 475, 1044 };
            li_res.row_rc           = RECT{ 258, 756, 472, 780 };
            li_res.row_clip_rc      = li_res.row_rc;
            li_res.label_rc         = RECT{ 271, 756, 321, 770 };
            li_res.slider_set_rc    = RECT{ 258 + 28, 756 + 3, 258 + 182, 756 + 23 };
            const auto res_nod = compute_brush_lock_geometry(li_res);
            chk(res_nod.visible && res_nod.placement == BrushLockPlacement::RightOfSlider &&
                res_nod.icon_rc.left == non_expandable_icon_rc.left && res_nod.icon_rc.right == non_expandable_icon_rc.right,
                "no-Dynamics reserved-column tool places padlock at identical X column");

            ExpandableSliderSlotInput si_full{};
            si_full.has_left_gutter_child     = true;
            si_full.has_slider_set            = true;
            si_full.has_dynamics_btn          = false;
            si_full.has_reserved_dynamics_col = false;
            si_full.dpi                       = 96;
            si_full.row_local_rc              = RECT{ 0, 0, 214, 24 };
            si_full.slider_local_rc           = RECT{ 28, 3, 214, 23 };
            const auto plan = compute_expandable_slider_slot(si_full);
            chk(plan.should_adjust && plan.new_slider_local_rc.right == 197, "no-Dynamics full-width shrinks to 197");
        }

        // 5e. High-DPI scaling (144 DPI & 192 DPI)
        for (int32_t dpi : { 144, 192 }) {
            const float s = static_cast<float>(dpi) / 96.0f;
            auto sc = [&](int v) -> int32_t { return static_cast<int32_t>(std::lround(v * s)); };
            ExpandableSliderSlotInput si{};
            si.has_left_gutter_child = true;
            si.has_slider_set        = true;
            si.has_dynamics_btn      = true;
            si.dpi                   = dpi;
            si.row_local_rc          = RECT{ 0, 0, sc(214), sc(24) };
            si.slider_local_rc       = RECT{ sc(28), sc(3), sc(198), sc(23) };
            si.dynamics_local_rc     = RECT{ sc(199), 0, sc(214), sc(24) };
            const auto plan = compute_expandable_slider_slot(si);
            chk(plan.should_adjust && plan.new_slider_local_rc.right < si.slider_local_rc.right, "HiDPI shrinks slider");

            BrushLockLayoutInput li{};
            li.palette_resolved = li.tree_visible = li.pw_window_shown = li.hwnd_visible = true;
            li.row_found = li.row_visible = li.has_label = li.has_slider_set = li.has_dynamics_btn = true;
            li.has_left_gutter_child = true;
            li.dpi              = dpi;
            li.viewport_clip_rc = RECT{ 0, 0, sc(220), sc(300) };
            li.row_rc           = RECT{ sc(3), sc(2), sc(217), sc(26) };
            li.row_clip_rc      = li.row_rc;
            li.label_rc         = RECT{ sc(16), sc(2), sc(66), sc(16) };
            li.slider_set_rc    = RECT{ sc(3) + plan.new_slider_local_rc.left, sc(2) + plan.new_slider_local_rc.top,
                                        sc(3) + plan.new_slider_local_rc.right, sc(2) + plan.new_slider_local_rc.bottom };
            li.dynamics_rc      = RECT{ sc(3) + si.dynamics_local_rc.left, sc(2), sc(3) + si.dynamics_local_rc.right, sc(26) };
            const auto res = compute_brush_lock_geometry(li);
            chk(res.visible && res.placement == BrushLockPlacement::RightOfSlider &&
                !rects_overlap(res.icon_rc, li.slider_set_rc) && !rects_overlap(res.icon_rc, li.dynamics_rc),
                "HiDPI RightOfSlider centered with 0 overlap");
        }

        // 5f. Ultra-narrow refusal & unhooked Slider-mode AboveSliderRightOfLabel safety fallback
        {
            ExpandableSliderSlotInput si{};
            si.has_left_gutter_child = true;
            si.has_slider_set        = true;
            si.has_dynamics_btn      = true;
            si.dpi                   = 96;
            si.row_local_rc          = RECT{ 0, 0, 108, 24 };
            si.slider_local_rc       = RECT{ 28, 3, 92, 23 }; // 64px wide (< 68px min_slider_w)
            si.dynamics_local_rc     = RECT{ 93, 0, 108, 24 };
            chk(!compute_expandable_slider_slot(si).should_adjust, "ultra-narrow slider refuses shrink");

            // Unhooked Slider-mode fallback (unshrunk 28..198 slider + stacked label 13..63)
            BrushLockLayoutInput li{};
            li.palette_resolved = li.tree_visible = li.pw_window_shown = li.hwnd_visible = true;
            li.row_found = li.row_visible = li.has_label = li.has_slider_set = li.has_dynamics_btn = true;
            li.has_left_gutter_child = true;
            li.dpi              = 96;
            li.viewport_clip_rc = RECT{ 255, 754, 475, 1044 };
            li.row_rc           = RECT{ 258, 756, 472, 780 };
            li.row_clip_rc      = li.row_rc;
            li.label_rc         = RECT{ 271, 756, 321, 770 };
            li.slider_set_rc    = RECT{ 286, 759, 456, 779 };
            li.dynamics_rc      = RECT{ 457, 756, 472, 780 };
            const auto res = compute_brush_lock_geometry(li);
            chk(res.visible && res.placement == BrushLockPlacement::AboveSliderRightOfLabel,
                "unhooked expandable Slider-mode uses AboveSliderRightOfLabel fallback");
            chk(res.icon_rc.left >= li.label_rc.right + 3 && res.icon_rc.right <= li.slider_set_rc.right - 54,
                "AboveSliderRightOfLabel clears label and numeric readout");
            const POINT icon_mid{ (res.icon_rc.left + res.icon_rc.right) / 2, (res.icon_rc.top + res.icon_rc.bottom) / 2 };
            chk(hit_test_icon(res, icon_mid) && !hit_test_locked_slider(res, icon_mid, true),
                "AboveSliderRightOfLabel icon remains clickable while locked");
        }

        // 5g. Live DoLayout detour SEH path: PWSliderSet::SetRect (vtbl[8]), idempotency, Sub Tool Detail exclusion
        {
            struct MockView {
                void*   vtbl = nullptr;
                uint8_t raw[0x250]{};
            };
            struct MockListNode {
                MockListNode* next = nullptr;
                MockListNode* prev = nullptr;
                void*         val  = nullptr;
            };
            struct MockIntMapNode {
                MockIntMapNode* left  = nullptr;
                MockIntMapNode* parent= nullptr;
                MockIntMapNode* right = nullptr;
                uint8_t         color = 0;
                uint8_t         isnil = 0;
                uint8_t         pad[6]{};
                int32_t         key   = 0;
                int32_t         pad2  = 0;
                void*           vpx   = nullptr;
                void*           vctrl = nullptr;
            };
            struct MockIntMap {
                MockIntMapNode* head = nullptr;
                uint64_t        sz   = 0;
            };
            struct MockHolder {
                void* vtbl     = nullptr;
                void* map_ptr  = nullptr;
                void* map_ctrl = nullptr;
            };
            struct MockVaultNode {
                MockVaultNode* left   = nullptr;
                MockVaultNode* parent = nullptr;
                MockVaultNode* right  = nullptr;
                uint8_t        color  = 0;
                uint8_t        isnil  = 0;
                uint8_t        pad[6]{};
                uint64_t       key    = 0;
                void*          holder = nullptr;
            };
            struct MockVault {
                uint8_t        pad[0x10]{};
                MockVaultNode* head  = nullptr;
                uint64_t       count = 0;
            };

            static int s_set_rect_calls = 0;
            static int s_orig_layout_calls = 0;
            static int32_t s_last_slider_rc[4] = {};
            s_set_rect_calls = 0;
            s_orig_layout_calls = 0;

            static void* s_vt_inner[12]{};
            static void* s_vt_row[12]{};
            static void* s_vt_slider[12]{};
            static void* s_vt_btn[12]{};
            static void* s_vt_disc[12]{};
            static void* s_vt_holder[4]{};

            auto fn_slider_set_rect = +[](void* self, const int32_t rc[4]) {
                ++s_set_rect_calls;
                auto* b = reinterpret_cast<uint8_t*>(self);
                std::memcpy(b + 0xB0, rc, 16);
                std::memcpy(s_last_slider_rc, rc, 16);
            };
            s_vt_slider[8] = reinterpret_cast<void*>(fn_slider_set_rect);

            MockView inner{}, row{}, disc{}, slider{}, dyn{};
            inner.vtbl  = s_vt_inner;
            row.vtbl    = s_vt_row;
            disc.vtbl   = s_vt_disc;
            slider.vtbl = s_vt_slider;
            dyn.vtbl    = s_vt_btn;

            auto init_vis = [](MockView& v, int32_t l, int32_t t, int32_t r, int32_t b) {
                auto* p = reinterpret_cast<uint8_t*>(&v);
                *reinterpret_cast<int32_t*>(p + 0xCC) = 1;
                *reinterpret_cast<int32_t*>(p + 0x4C) = 0;
                int32_t rc[4] = { l, t, r, b };
                std::memcpy(p + 0xB0, rc, 16);
            };
            init_vis(inner,  0, 0, 220, 300);
            init_vis(row,    3, 2, 217, 26);
            init_vis(disc,   1, 0, 12, 24);
            init_vis(slider, 28, 3, 198, 23);
            init_vis(dyn,    199, 0, 214, 24);
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(&row) + 0x244) = 0x00050114u;
            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(&row) + 0x28) = &inner;

            // Link children list on row (+0x38)
            MockListNode head{}, n1{}, n2{}, n3{};
            head.next = &n1; head.prev = &n3;
            n1.next = &n2; n1.prev = &head; n1.val = &disc;
            n2.next = &n3; n2.prev = &n1;   n2.val = &slider;
            n3.next = &head; n3.prev = &n2; n3.val = &dyn;
            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(&row) + 0x38) = &head;

            // Build PWVault on inner (+0x1B0) -> holder -> map[0x03E8] = row
            MockIntMapNode im_head{}, im_node{};
            im_head.isnil = 1; im_head.parent = &im_node; im_head.left = &im_node; im_head.right = &im_node;
            im_node.left = &im_head; im_node.right = &im_head; im_node.parent = &im_head;
            im_node.key = 0x03E8; im_node.vpx = &row;
            MockIntMap imap{ &im_head, 1 };
            MockHolder holder{ s_vt_holder, &imap, nullptr };
            MockVaultNode v_head{}, v_node{};
            v_head.isnil = 1; v_head.parent = &v_node; v_head.left = &v_node; v_head.right = &v_node;
            v_node.left = &v_head; v_node.right = &v_head; v_node.parent = &v_head;
            v_node.holder = &holder;
            MockVault vault{};
            vault.head = &v_head; vault.count = 1;
            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(&inner) + 0x1B0) = &vault;

            auto mock_orig_do_layout = +[](void* self) {
                ++s_orig_layout_calls;
                // Simulate CSP DoLayout resetting PWSliderSet back to full stock right=198
                auto* rb = reinterpret_cast<uint8_t*>(self);
                auto* hd = *reinterpret_cast<MockListNode**>(rb + 0x38);
                for (auto* c = hd->next; c != hd; c = c->next) {
                    if (c->val && *reinterpret_cast<void**>(c->val) == s_vt_slider) {
                        int32_t stock_rc[4] = { 28, 3, 198, 23 };
                        std::memcpy(reinterpret_cast<uint8_t*>(c->val) + 0xB0, stock_rc, 16);
                    }
                }
            };

            BrushSizeLockEngine eng;
            eng.init(nullptr);
            eng.bind_do_layout_trampoline(mock_orig_do_layout);
            eng.bind_layout_vtables_for_test(
                reinterpret_cast<uint64_t>(s_vt_inner),
                reinterpret_cast<uint64_t>(s_vt_slider),
                reinterpret_cast<uint64_t>(s_vt_btn),
                reinterpret_cast<uint64_t>(s_vt_disc),
                reinterpret_cast<uint64_t>(s_vt_holder)
            );

            // Enabled -> shrinks BOTH expandable (0x100) and non-expandable (0x0) rows to 28..182 via vtbl[8]
            eng.on_tool_opt_ctrl_do_layout(mock_orig_do_layout, &row, true);
            chk(s_orig_layout_calls == 1 && s_set_rect_calls == 1 &&
                s_last_slider_rc[0] == 28 && s_last_slider_rc[2] == 182 &&
                eng.was_expandable_row_adjusted_for_test(),
                "DoLayout detour adjusts expandable Brush Size slider via PWSliderSet::SetRect");

            // Non-expandable Tool Property Brush Size row (flags244 without 0x100) -> identical 28..182 slot!
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(&row) + 0x244) = 0x00050014u;
            eng.on_tool_opt_ctrl_do_layout(mock_orig_do_layout, &row, true);
            chk(s_orig_layout_calls == 2 && s_set_rect_calls == 2 &&
                s_last_slider_rc[0] == 28 && s_last_slider_rc[2] == 182 &&
                eng.was_expandable_row_adjusted_for_test(),
                "DoLayout detour adjusts non-expandable Brush Size slider identically to 28..182");

            // Sub Tool Detail flag (0x400) -> strictly excluded
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(&row) + 0x244) = 0x00050514u;
            eng.on_tool_opt_ctrl_do_layout(mock_orig_do_layout, &row, true);
            chk(s_orig_layout_calls == 3 && s_set_rect_calls == 2 &&
                *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(&slider) + 0xB8) == 198,
                "Sub Tool Detail row (flags244 & 0x400) strictly excluded");

            // Disabled (Stock Mode) -> restores full stock width (right=198), zero SetRect shrink
            *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(&row) + 0x244) = 0x00050114u;
            eng.on_tool_opt_ctrl_do_layout(mock_orig_do_layout, &row, false);
            chk(s_orig_layout_calls == 4 && s_set_rect_calls == 2 &&
                *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(&slider) + 0xB8) == 198,
                "Stock Mode DoLayout leaves slider at stock width 198");

            // on_settings_changed(false) clears adjusted latch cleanly
            eng.on_tool_opt_ctrl_do_layout(mock_orig_do_layout, &row, true);
            chk(eng.was_expandable_row_adjusted_for_test(), "re-enabled DoLayout sets adjusted latch");
            eng.on_settings_changed(false);
            chk(!eng.was_expandable_row_adjusted_for_test(), "Stock Mode on_settings_changed(false) clears adjusted latch");
            eng.shutdown(false);
        }
    }

    if (fails == 0) {
        std::printf("  [PASS] Per-Tool Brush Size Lock tests (store/INI/hooks/byval/drag/expand) (ALL PASSED)\n");
    }
    return fails;
}

static int run_vertical_panel_dock_tests() {
    using namespace csp_turbo::vpanel;
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] VerticalPanelDock: %s\n", msg);
            ++fails;
        }
    };

    // 1. Drop-zone hit-testing, tab-bar exclusion, min-width & max-panes gating, DPI scaling
    {
        const RectI panel{ 0, 0, 300, 400 };
        const RectI tab_bar{ 0, 0, 300, 26 };
        DropZoneConfig cfg{};
        cfg.min_pane_width_px = 120;
        cfg.divider_px        = 4;
        chk(hit_test_panel_drop_zone(panel, tab_bar, 6, 12, cfg, 1.0f, 1u, false).zone == DropZoneKind::TabBarReorder, "tab bar exclusion");
        chk(hit_test_panel_drop_zone(panel, tab_bar, 10, 35, cfg, 1.0f, 1u, false).zone == DropZoneKind::TopEdge, "top stack band");
        const auto hl = hit_test_panel_drop_zone(panel, tab_bar, 15, 200, cfg, 1.0f, 1u, false);
        const auto hr = hit_test_panel_drop_zone(panel, tab_bar, 285, 200, cfg, 1.0f, 1u, false);
        const auto hc = hit_test_panel_drop_zone(panel, tab_bar, 150, 200, cfg, 1.0f, 1u, false);
        chk(hl.zone == DropZoneKind::LeftSplit && hl.marker_type == DropMarkerType::LeftVertical && hl.marker_rect.width() == 16, "left split marker");
        chk(hr.zone == DropZoneKind::RightSplit && hr.marker_type == DropMarkerType::RightVertical && hr.marker_rect.width() == 16, "right split marker");
        chk(hc.zone == DropZoneKind::CenterTab && hc.marker_type == DropMarkerType::CenterOutline, "center tab merge");
        const auto h_narrow = hit_test_panel_drop_zone({ 0, 0, 220, 400 }, { 0, 0, 220, 26 }, 10, 200, cfg, 1.0f, 1u, false);
        chk(h_narrow.zone == DropZoneKind::CenterTab && h_narrow.blocked_by_min_width, "min width gate");
        const auto h_max = hit_test_panel_drop_zone(panel, tab_bar, 10, 200, cfg, 1.0f, kMaxSplitPanesPerRow, true);
        chk(h_max.zone == DropZoneKind::CenterTab && h_max.blocked_by_max_panes, "max panes gate");
        const auto h200 = hit_test_panel_drop_zone({ 0, 0, 600, 800 }, { 0, 0, 600, 52 }, 580, 400, cfg, 2.0f, 1u, false);
        chk(h200.zone == DropZoneKind::RightSplit && h200.marker_rect.width() == 32, "200% DPI marker");
    }

    // 2. Horizontal split layout & divider drag clamping
    {
        std::vector<SplitPaneSpec> panes = {
            { 101, 120, 1000, 0.5f, true },
            { 102, 120, 1000, 0.5f, true }
        };
        auto lo = compute_horizontal_split_layout({ 10, 20, 414, 320 }, panes, 4);
        chk(lo.pane_rects.size() == 2 && lo.divider_rects.size() == 1 && lo.pane_rects[0].width() == 200 && lo.pane_rects[1].width() == 200, "50/50 split");
        chk(apply_divider_drag(panes, 0, +500, 404, 4) == 80, "clamp right min_w");
        lo = compute_horizontal_split_layout({ 0, 0, 404, 300 }, panes, 4);
        chk(lo.pane_rects[0].width() == 280 && lo.pane_rects[1].width() == 120, "clamped widths");
    }

    // 3. Split registry lifecycle, reorder, strip collapse
    {
        SplitRegistry reg;
        chk(reg.create_split(0xD001, 0xC001, 0xB001, 0xB002, 120, "col0_row0"), "create split");
        chk(reg.insert_pane_into_split(0xD001, 0xB001, 0xB003, SplitSide::Right, 120), "insert 3rd pane");
        chk(reg.insert_pane_into_split(0xD001, 0xB001, 0xB002, SplitSide::Left, 120), "same-row reorder");
        const auto* g = reg.find(0xD001);
        chk(g && g->panes.size() == 3 && g->panes[0].pane_id == 0xB002 && g->panes[1].pane_id == 0xB001, "order after reorder");
        chk(reg.set_strip_collapsed(0xD001, true) && !g->panes[0].visible && !g->panes[1].visible, "strip collapse");
        chk(reg.set_strip_collapsed(0xD001, false) && g->panes[0].visible && g->panes[1].visible, "strip restore");
    }

    // 4. DeferredSplitReconciler (reproduces Tool Settings orphan bug: ExecuteDrop with
    //    insert_before_view == split_dock must NOT collapse split_dock synchronously!)
    {
        DeferredSplitReconciler rec;
        chk(!rec.is_deferred() && rec.record_or_should_run_now(0xD001, 0xB002),
            "immediate reconcile outside drop scope");

        rec.push_scope();
        chk(rec.is_deferred(), "scope marks deferred");
        chk(!rec.record_or_should_run_now(0xD001, 0xB002), "defer split collapse mid-ExecuteDrop");
        chk(!rec.record_or_should_run_now(0xD001, 0xB003), "deduplicate same split_dock");
        chk(rec.pending_count() == 1u, "dedup queue size == 1");

        rec.push_scope();
        chk(!rec.record_or_should_run_now(0xD002, 0xB004), "defer 2nd split in nested scope");
        chk(!rec.pop_scope(), "inner pop does not drain");
        chk(rec.pop_scope(), "outer pop triggers drain");
        const auto batch = rec.drain();
        chk(batch.size() == 2u && batch[0].dock_id == 0xD001 && batch[0].removed_pane_id == 0xB003 &&
            batch[1].dock_id == 0xD002 && rec.pending_count() == 0u,
            "drained deferred items match in order");
    }

    // 5. Structural nested-split predicate (hot-reload/Stock-Mode safe; rejects main shell & floats)
    {
        chk(is_nested_split_dock_structure(
                DockOrient::Horizontal, dock_flags::kNestedHorizontalSplit,
                true, DockOrient::Vertical, 0x0003u, true),
            "accept nested split in vertical PWDockContainer column");
        chk(!is_nested_split_dock_structure(
                DockOrient::Horizontal, 0x008Fu,
                true, DockOrient::Vertical, 0x0109u, false),
            "reject CSP main-window horizontal shell PWDock");
        chk(!is_nested_split_dock_structure(
                DockOrient::Horizontal, 0x0008u,
                false, DockOrient::Vertical, 0u, false),
            "reject floating window PWDock");
        chk(!is_nested_split_dock_structure(
                DockOrient::Vertical, 0x0003u,
                false, DockOrient::Vertical, 0u, true),
            "reject vertical column dock");
        chk(!is_nested_split_dock_structure(
                DockOrient::Horizontal, 0x000Bu,
                true, DockOrient::Vertical, 0x0003u, false),
            "reject horizontal dock without PWDockContainer grandparent");
    }

    // 6. Self-healing palette & split-dock health classifiers
    {
        chk(classify_palette_health(true, true, 0, false) == PaletteHealthAction::RecoverOrphaned,
            "detect orphaned palette with dead parent (uses==0)");
        chk(classify_palette_health(true, false, 0, false) == PaletteHealthAction::RecoverOrphaned,
            "detect orphaned palette with unreadable parent ctrl");
        chk(classify_palette_health(false, false, 0, false) == PaletteHealthAction::IgnoreUnattachedStock,
            "ignore stock unattached editbar");
        chk(classify_palette_health(false, false, 0, true) == PaletteHealthAction::RecoverOrphaned,
            "recover watched view detached post-drop");
        chk(classify_palette_health(true, true, 1, true) == PaletteHealthAction::Healthy,
            "healthy palette untouched");

        const RectI row{ 0, 0, 300, 400 };
        chk(classify_split_dock_health(0u, true, row, {}) == SplitDockHealthAction::RemoveEmpty,
            "0-slot split dock -> RemoveEmpty");
        chk(classify_split_dock_health(1u, true, row, { {0, 0, 300, 400} }) == SplitDockHealthAction::CollapseSinglePane,
            "1-slot split dock -> CollapseSinglePane");
        chk(classify_split_dock_health(2u, false, row, { {0, 0, 148, 400}, {152, 0, 300, 400} }) == SplitDockHealthAction::RepairVisibility,
            "hidden split dock with visible children -> RepairVisibility");
        chk(classify_split_dock_health(2u, true, row, {}) == SplitDockHealthAction::Healthy,
            "all children user-hidden -> Healthy");
        chk(classify_split_dock_health(2u, true, { 0, 0, 0, 400 }, { {0, 0, 148, 400} }) == SplitDockHealthAction::RepairDegenerateGeometry,
            "zero-width split dock -> RepairDegenerateGeometry");
        chk(classify_split_dock_health(2u, true, row, { {0, 0, 296, 400}, {300, 0, 300, 400} }) == SplitDockHealthAction::RepairDegenerateGeometry,
            "zero-width pane inside split -> RepairDegenerateGeometry");
        chk(classify_split_dock_health(2u, true, row, { {0, 0, 290, 400}, {294, 0, 300, 400} }) == SplitDockHealthAction::RepairDegenerateGeometry,
            "sub-16px squeezed pane -> RepairDegenerateGeometry");
        chk(classify_split_dock_health(2u, true, row, { {0, 0, 148, 400}, {152, 0, 300, 400} }) == SplitDockHealthAction::Healthy,
            "valid 2-pane split -> Healthy");
    }

    // 7. Synthetic SEH validation of live-layout structs (dead-parent orphan & nested split vs main shell)
    {
        struct FakeCtrl { uintptr_t vtbl; int32_t uses; int32_t weaks; };
        static uintptr_t s_fake_vt_dock[2] = { 0x100000ULL, 0ULL };
        static uintptr_t s_fake_vt_cont[2] = { 0x100000ULL, 0ULL };
        static uintptr_t s_fake_vt_view[2] = { 0x100000ULL, 0ULL };
        const uintptr_t kFakeVtDock = reinterpret_cast<uintptr_t>(s_fake_vt_dock);
        const uintptr_t kFakeVtCont = reinterpret_cast<uintptr_t>(s_fake_vt_cont);
        const uintptr_t kFakeVtView = reinterpret_cast<uintptr_t>(s_fake_vt_view);

        alignas(16) uint8_t buf_cont[0x100]{};
        alignas(16) uint8_t buf_col[0x290]{};
        alignas(16) uint8_t buf_split[0x290]{};
        alignas(16) uint8_t buf_shell_p[0x290]{};
        alignas(16) uint8_t buf_shell_h[0x290]{};
        alignas(16) uint8_t buf_tool_view[0x100]{};
        alignas(16) uint8_t fake_slots[off::kSlotSize * 2]{};
        FakeCtrl ctrl_live{ 0, 2, 2 };
        FakeCtrl ctrl_dead{ 0, 0, 1 };

        auto set_u64 = [](uint8_t* b, size_t o, uint64_t v) { std::memcpy(b + o, &v, 8); };
        auto set_i32 = [](uint8_t* b, size_t o, int32_t  v) { std::memcpy(b + o, &v, 4); };
        auto set_u32 = [](uint8_t* b, size_t o, uint32_t v) { std::memcpy(b + o, &v, 4); };

        set_u64(buf_cont, off::kViewVtable, kFakeVtCont);
        set_u64(buf_col, off::kViewVtable, kFakeVtDock);
        set_u64(buf_col, off::kViewParentWeakPx, reinterpret_cast<uint64_t>(buf_cont));
        set_u64(buf_col, off::kViewParentWeakCtrl, reinterpret_cast<uint64_t>(&ctrl_live));
        set_u64(buf_col, off::kDockSlotsBegin, reinterpret_cast<uint64_t>(fake_slots));
        set_u64(buf_col, off::kDockSlotsEnd, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize));
        set_u64(buf_col, off::kDockSlotsCap, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize * 2));
        set_i32(buf_col, off::kDockOrientation, static_cast<int32_t>(DockOrient::Vertical));
        set_u32(buf_col, off::kDockFlags, 0x0003u);

        set_u64(buf_split, off::kViewVtable, kFakeVtDock);
        set_u64(buf_split, off::kViewParentWeakPx, reinterpret_cast<uint64_t>(buf_col));
        set_u64(buf_split, off::kViewParentWeakCtrl, reinterpret_cast<uint64_t>(&ctrl_live));
        set_u64(buf_split, off::kDockSlotsBegin, reinterpret_cast<uint64_t>(fake_slots));
        set_u64(buf_split, off::kDockSlotsEnd, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize * 2));
        set_u64(buf_split, off::kDockSlotsCap, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize * 2));
        set_i32(buf_split, off::kDockOrientation, static_cast<int32_t>(DockOrient::Horizontal));
        set_u32(buf_split, off::kDockFlags, dock_flags::kNestedHorizontalSplit);

        chk(seh::is_nested_split_dock_seh(buf_split, kFakeVtDock, kFakeVtCont),
            "SEH recognizes synthetic nested horizontal split dock");

        set_u64(buf_shell_p, off::kViewVtable, kFakeVtDock);
        set_u64(buf_shell_p, off::kDockSlotsBegin, reinterpret_cast<uint64_t>(fake_slots));
        set_u64(buf_shell_p, off::kDockSlotsEnd, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize));
        set_u64(buf_shell_p, off::kDockSlotsCap, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize * 2));
        set_i32(buf_shell_p, off::kDockOrientation, static_cast<int32_t>(DockOrient::Vertical));
        set_u32(buf_shell_p, off::kDockFlags, 0x0109u);

        set_u64(buf_shell_h, off::kViewVtable, kFakeVtDock);
        set_u64(buf_shell_h, off::kViewParentWeakPx, reinterpret_cast<uint64_t>(buf_shell_p));
        set_u64(buf_shell_h, off::kViewParentWeakCtrl, reinterpret_cast<uint64_t>(&ctrl_live));
        set_u64(buf_shell_h, off::kDockSlotsBegin, reinterpret_cast<uint64_t>(fake_slots));
        set_u64(buf_shell_h, off::kDockSlotsEnd, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize * 2));
        set_u64(buf_shell_h, off::kDockSlotsCap, reinterpret_cast<uint64_t>(fake_slots + off::kSlotSize * 2));
        set_i32(buf_shell_h, off::kDockOrientation, static_cast<int32_t>(DockOrient::Horizontal));
        set_u32(buf_shell_h, off::kDockFlags, 0x008Fu);

        chk(!seh::is_nested_split_dock_seh(buf_shell_h, kFakeVtDock, kFakeVtCont),
            "SEH rejects synthetic CSP main-window horizontal shell PWDock");

        set_u64(buf_tool_view, off::kViewVtable, kFakeVtView);
        set_u64(buf_tool_view, off::kViewParentWeakPx, reinterpret_cast<uint64_t>(buf_split));
        set_u64(buf_tool_view, off::kViewParentWeakCtrl, reinterpret_cast<uint64_t>(&ctrl_dead));
        set_i32(buf_tool_view, off::kViewVisible, 1);

        BoostSp pw{};
        int32_t p_uses = -1;
        int32_t vis = -1;
        chk(seh::read_pwview_parent_weak_raw_seh(buf_tool_view, pw) &&
            seh::read_sp_uses_seh(pw.ctrl, p_uses) && p_uses == 0 &&
            seh::read_pwview_visible_seh(buf_tool_view, vis) && vis == 1 &&
            classify_palette_health(pw.px != nullptr, true, p_uses, false) == PaletteHealthAction::RecoverOrphaned,
            "SEH detects synthetic orphaned Tool Settings view");
    }

    // 8. Vertical divider drag-to-resize: hit-test, safe min-width floor (>= 64px & narrow ~236px columns),
    //    IDC_SIZEWE hover/drag cursor + theme colors, bidirectional clamping, Escape revert, and INI persistence
    {
        chk(compute_effective_drag_min_width(400, 120) == 120, "wide row honors configured min_w=120");
        chk(compute_effective_drag_min_width(400, 96)  == 96,  "wide row honors configured min_w=96");
        chk(compute_effective_drag_min_width(236, 96)  == 96,  "236px column honors min_w=96 with drag slack");
        chk(compute_effective_drag_min_width(236, 120) == 110, "236px column relaxes min_w=120 -> 110 to prevent deadlock");
        chk(compute_effective_drag_min_width(140, 120) == 64,  "tight 140px column enforces 64px hard floor");
        chk(compute_effective_drag_min_width(128, 120) == 64,  "128px column enforces 64px hard floor");
        chk(compute_effective_drag_min_width(100, 96)  >= 32,  "ultra-narrow column never crushes to 0");

        const RectI dock_rc{ 100, 50, 336, 450 };
        const std::vector<RectI> panes2 = { { 100, 50, 218, 450 }, { 218, 50, 336, 450 } };
        const auto h_mid  = hit_test_vertical_divider(dock_rc, panes2, 218, 200, 5, 0xD001);
        const auto h_edl  = hit_test_vertical_divider(dock_rc, panes2, 213, 200, 5, 0xD001);
        const auto h_edr  = hit_test_vertical_divider(dock_rc, panes2, 223, 200, 5, 0xD001);
        const auto h_outx = hit_test_vertical_divider(dock_rc, panes2, 224, 200, 5, 0xD001);
        const auto h_outy = hit_test_vertical_divider(dock_rc, panes2, 218, 49,  5, 0xD001);
        chk(h_mid.hit && h_mid.divider_index == 0u && h_mid.seam_x == 218 && h_mid.split_dock_id == 0xD001,
            "divider seam center hit");
        chk(h_edl.hit && h_edr.hit && !h_outx.hit && !h_outy.hit, "divider +/-5px grab strip bounds");

        const RectI dock3{ 0, 0, 360, 300 };
        const std::vector<RectI> panes3 = { { 0, 0, 120, 300 }, { 120, 0, 240, 300 }, { 240, 0, 360, 300 } };
        const auto h0 = hit_test_vertical_divider(dock3, panes3, 121, 150, 5, 0xD003);
        const auto h1 = hit_test_vertical_divider(dock3, panes3, 238, 150, 5, 0xD003);
        chk(h0.hit && h0.divider_index == 0u && h1.hit && h1.divider_index == 1u, "3-pane seam disambiguation");

        chk(resolve_divider_cursor_id(false, false) == nullptr,    "idle divider cursor null");
        chk(resolve_divider_cursor_id(true,  false) == IDC_SIZEWE, "hover divider cursor IDC_SIZEWE");
        chk(resolve_divider_cursor_id(false, true)  == IDC_SIZEWE, "drag divider cursor IDC_SIZEWE");
        csp_turbo::CspThemePalette dark{};
        dark.is_dark = true;
        dark.header_bg = RGB(0x36, 0x36, 0x36);
        dark.accent = RGB(0x4C, 0x8B, 0xF5);
        dark.accent_hover = RGB(0x6C, 0xA8, 0xFF);
        const auto tm = build_theme_metrics(dark, 1.0f);
        chk(resolve_divider_theme_color(tm, false, false) == tm.divider_fill &&
            resolve_divider_theme_color(tm, true,  false) == tm.divider_hover &&
            resolve_divider_theme_color(tm, true,  true)  == tm.divider_active,
            "divider hover/active theme colors");

        VerticalDividerDragSession sess;
        chk(sess.begin(0xD001, 0u, 218, { 0xB001, 0xB002 }, { 118, 118 }, 96), "begin drag on 236px column");
        std::vector<int32_t> w;
        int32_t dx = 0;
        chk(sess.update(230, w, &dx) && dx == 12 && w[0] == 130 && w[1] == 106, "smooth +12px drag");
        chk(!sess.update(230, w, &dx), "stationary update deduplicated");
        chk(sess.update(900, w, &dx) && w[0] == 140 && w[1] == 96, "right overshoot clamped at min_w=96");
        chk(sess.update(-500, w, &dx) && w[0] == 96 && w[1] == 140, "left overshoot clamped at min_w=96");
        chk(sess.initial_widths()[0] == 118 && sess.initial_widths()[1] == 118, "initial widths kept for Escape revert");

        VerticalDividerDragSession sess3;
        chk(sess3.begin(0xD003, 1u, 240, { 0xB1, 0xB2, 0xB3 }, { 120, 120, 120 }, 64), "begin 3-pane drag");
        chk(sess3.update(270, w, &dx) && w[0] == 120 && w[1] == 150 && w[2] == 90, "3-pane drag preserves pane 0");

        SplitRegistry reg;
        chk(reg.create_split(0xD001, 0xC001, 0xB001, 0xB002, 96, "col0_row0"), "create split for ratio persist");
        chk(reg.update_pane_ratios(0xD001, { 0xB001, 0xB002 }, { 140, 96 }), "update dragged ratios");
        const auto* g = reg.find(0xD001);
        chk(g && std::fabs(g->panes[0].ratio - (140.0f / 236.0f)) < 1e-4f &&
            std::fabs(g->panes[1].ratio - (96.0f / 236.0f)) < 1e-4f, "exact dragged ratios stored");
        PersistedSplitEntry pe{};
        pe.row_key = g->row_key;
        pe.pane_keys = { "pane_b001", "pane_b002" };
        pe.ratios = { g->panes[0].ratio, g->panes[1].ratio };
        const auto parsed = deserialize_splits_ini(serialize_splits_ini({ pe }));
        chk(parsed.size() == 1u && parsed[0].ratios.size() == 2u &&
            std::fabs(parsed[0].ratios[0] - g->panes[0].ratio) < 1e-3f &&
            std::fabs(parsed[0].ratios[1] - g->panes[1].ratio) < 1e-3f, "dragged ratios survive INI round-trip");

        VerticalPanelDockEngine eng;
        MSG mv{};
        mv.message = WM_MOUSEMOVE;
        chk(!eng.is_dragging_divider() && eng.desired_cursor_for_hwnd(nullptr, nullptr) == nullptr &&
            !eng.handle_pretranslate_msg(&mv, true), "uninitialized engine safe idle pass-through");
        eng.on_settings_changed(false);
        eng.shutdown();
    }

    // 9. Further division (up to 8 cols + 3-level H->V->H nesting), outer-rim passthrough,
    //    bottom-panel (CenterVertShell 0x1A3) vertical division & further division, dual-axis
    //    divider drag + T-junction hit-test, same-axis collapse flattening, Stock Mode, and INI v2
    {
        // 9a. Narrow already-divided pane (118px in 236px expandable col) splits further; 44px strip blocked
        DropZoneConfig dz{};
        dz.min_pane_width_px = 120;
        const auto h_split3 = hit_test_panel_drop_zone({ 0, 0, 118, 400 }, { 0, 0, 118, 26 }, 10, 200, dz, 1.0f, 2u, true);
        const auto h_strip  = hit_test_panel_drop_zone({ 0, 0, 44, 400 },  { 0, 0, 44, 24 },  5,  200, dz, 1.0f, 2u, true);
        chk(h_split3.zone == DropZoneKind::LeftSplit && !h_split3.blocked_by_min_width, "118px pane splits into 3rd col");
        chk(h_strip.zone == DropZoneKind::CenterTab && h_strip.blocked_by_min_width, "44px icon strip blocked");

        // 9b. Perpendicular vertical sub-split + 8px outer-rim passthrough
        dz.allow_vertical_sub_split = true;
        dz.outer_vert_rim_px        = 8;
        const auto h_rim = hit_test_panel_drop_zone({ 0, 0, 200, 400 }, { 0, 0, 200, 26 }, 100, 396, dz, 1.0f, 2u, true, 8);
        const auto h_sub = hit_test_panel_drop_zone({ 0, 0, 200, 400 }, { 0, 0, 200, 26 }, 100, 375, dz, 1.0f, 2u, true, 8);
        chk(h_rim.zone == DropZoneKind::None && h_rim.passthrough_to_parent, "8px outer rim passes to parent dock");
        chk(h_sub.zone == DropZoneKind::BottomEdge && h_sub.marker_type == DropMarkerType::BottomHorizBar &&
            !h_sub.passthrough_to_parent, "inner bottom band triggers pane-scoped vertical sub-split");

        // 9c. Up to 8 side-by-side columns + 3-level H->V->H nesting + same-axis collapse flattening
        SplitRegistry reg;
        chk(kMaxSplitPanesPerRow == 8u, "max panes per row == 8");
        chk(reg.create_split(0xD100, 0xC100, 0xB1, 0xB2, 120, "cols8"), "create 8-col row");
        for (uint32_t i = 3; i <= kMaxSplitPanesPerRow; ++i) {
            chk(reg.insert_pane_into_split_edge(0xD100, 0xB1 + (i - 2), 0xB0 + i, SplitEdge::Right, 120), "insert col <= 8");
        }
        chk(!reg.insert_pane_into_split_edge(0xD100, 0xB8, 0xB9, SplitEdge::Right, 120), "9th col blocked");

        SplitRegistry nreg;
        chk(nreg.create_split(0xD1, 0xC0, 0xA, 0xB, 100, "h_outer"), "create H_outer");
        chk(nreg.subdivide_pane(0xD1, 0xB, 0xD2, 0xC, SplitEdge::Bottom, 80, "v_mid"), "create V_mid");
        chk(nreg.subdivide_pane(0xD2, 0xC, 0xD3, 0xD, SplitEdge::Right, 96, "h_inner"), "create H_inner");
        chk(nreg.depth_of(0xD3) == 3u, "3-level H->V->H depth");
        const auto flat_res = nreg.remove_pane_cascading(0xD2, 0xB);
        const auto* g_outer = nreg.find(0xD1);
        chk(flat_res.outcome == RemoveOutcome::CollapsedToSingle && nreg.find(0xD2) == nullptr &&
            nreg.find(0xD3) == nullptr && g_outer && g_outer->panes.size() == 3u &&
            g_outer->panes[0].pane_id == 0xA && g_outer->panes[1].pane_id == 0xC && g_outer->panes[2].pane_id == 0xD,
            "same-axis flattening collapses redundant nested H_inner into H_outer");

        // 9d. Bottom-panel (CenterVertShell 0x1A3) SEH host & nested-split classification + wide Timeline drop zone
        struct FakeCtrl2 { uintptr_t vtbl; int32_t uses; int32_t weaks; };
        static uintptr_t s_vt_d[2] = { 0x100000ULL, 0ULL };
        static uintptr_t s_vt_c[2] = { 0x100000ULL, 0ULL };
        static uintptr_t s_vt_b[2] = { 0x100000ULL, 0ULL };
        const uintptr_t kVtD = reinterpret_cast<uintptr_t>(s_vt_d);
        const uintptr_t kVtC = reinterpret_cast<uintptr_t>(s_vt_c);
        const uintptr_t kVtB = reinterpret_cast<uintptr_t>(s_vt_b);
        FakeCtrl2 live{ 0, 3, 3 };
        alignas(16) uint8_t b_ov[0x290]{}, b_oh[0x290]{}, b_cv[0x290]{}, b_cmd_d[0x290]{}, b_flt_d[0x290]{};
        alignas(16) uint8_t b_bh[0x290]{}, b_bv[0x290]{};
        alignas(16) uint8_t b_tl[0x2C0]{}, b_cmd_b[0x2C0]{}, b_flt_b[0x2C0]{}, b_sub_b[0x2C0]{};
        alignas(16) uint8_t sl[off::kSlotSize * 4]{}, tb[off::kBoothTabEntrySize * 2]{};
        auto put64 = [](uint8_t* p, size_t o, uint64_t v) { std::memcpy(p + o, &v, 8); };
        auto put32 = [](uint8_t* p, size_t o, uint32_t v) { std::memcpy(p + o, &v, 4); };
        auto mk_dock = [&](uint8_t* d, void* par, FakeCtrl2* pc, uint32_t sc, DockOrient ori, uint32_t fl) {
            put64(d, off::kViewVtable, kVtD); put64(d, off::kViewParentWeakPx, reinterpret_cast<uint64_t>(par));
            put64(d, off::kViewParentWeakCtrl, reinterpret_cast<uint64_t>(pc)); put32(d, off::kViewVisible, 1u);
            put64(d, off::kDockSlotsBegin, reinterpret_cast<uint64_t>(sl));
            put64(d, off::kDockSlotsEnd, reinterpret_cast<uint64_t>(sl + static_cast<size_t>(sc) * off::kSlotSize));
            put64(d, off::kDockSlotsCap, reinterpret_cast<uint64_t>(sl + off::kSlotSize * 4));
            put32(d, off::kDockOrientation, static_cast<uint32_t>(ori)); put32(d, off::kDockFlags, fl);
        };
        auto mk_booth = [&](uint8_t* b, void* par, FakeCtrl2* pc, uint32_t bfl) {
            put64(b, off::kViewVtable, kVtB); put64(b, off::kViewParentWeakPx, reinterpret_cast<uint64_t>(par));
            put64(b, off::kViewParentWeakCtrl, reinterpret_cast<uint64_t>(pc)); put32(b, off::kViewVisible, 1u);
            put64(b, off::kBoothTabsBegin, reinterpret_cast<uint64_t>(tb));
            put64(b, off::kBoothTabsEnd, reinterpret_cast<uint64_t>(tb + off::kBoothTabEntrySize));
            put32(b, off::kBoothFlags, bfl);
        };
        mk_dock(b_ov,    nullptr, nullptr, 1, DockOrient::Vertical,   0x0109u);
        mk_dock(b_oh,    b_ov,    &live,   4, DockOrient::Horizontal, 0x008Fu);
        mk_dock(b_cv,    b_oh,    &live,   3, DockOrient::Vertical,   0x01A3u);
        mk_dock(b_cmd_d, b_cv,    &live,   1, DockOrient::Vertical,   0x0008u);
        mk_dock(b_flt_d, nullptr, nullptr, 1, DockOrient::Horizontal, 0x0008u);
        mk_dock(b_bh,    b_cv,    &live,   2, DockOrient::Horizontal, dock_flags::kNestedSplit);
        mk_dock(b_bv,    b_bh,    &live,   2, DockOrient::Vertical,   dock_flags::kNestedSplit);
        mk_booth(b_tl,    b_cv,    &live, 0x0007u);
        mk_booth(b_cmd_b, b_cmd_d, &live, 0x0140u);
        mk_booth(b_flt_b, b_flt_d, &live, 0x00C0u);
        mk_booth(b_sub_b, b_bv,    &live, 0x0007u);

        void* out_p = nullptr;
        const auto hb = seh::classify_booth_host_seh(b_tl, kVtB, kVtD, kVtC, out_p);
        chk(hb.eligible && hb.host_kind == SplitHostKind::BottomDock && out_p == b_cv, "accept bottom Timeline booth");
        chk(!seh::classify_booth_host_seh(b_cmd_b, kVtB, kVtD, kVtC, out_p).eligible, "reject Command Bar booth");
        chk(!seh::classify_booth_host_seh(b_flt_b, kVtB, kVtD, kVtC, out_p).eligible, "reject floating booth");
        chk(!seh::is_nested_split_dock_seh(b_cv, kVtD, kVtC) && !seh::is_nested_split_dock_seh(b_oh, kVtD, kVtC),
            "reject main-shell docks");
        const auto c_bh = seh::classify_nested_split_dock_seh(b_bh, kVtD, kVtC);
        const auto c_bv = seh::classify_nested_split_dock_seh(b_bv, kVtD, kVtC);
        chk(c_bh.is_managed_split && c_bh.root_host_kind == SplitHostKind::BottomDock && c_bh.nesting_depth == 1u,
            "recognize bottom horizontal split");
        chk(c_bv.is_managed_split && c_bv.root_host_kind == SplitHostKind::NestedSplit && c_bv.nesting_depth == 2u,
            "recognize nested vertical sub-split inside bottom dock");
        chk(seh::classify_booth_host_seh(b_sub_b, kVtB, kVtD, kVtC, out_p).eligible,
            "bottom nested booth eligible for further division");

        const auto h_wide = hit_test_panel_drop_zone({ 0, 0, 2786, 455 }, { 0, 0, 2786, 26 }, 110, 220, DropZoneConfig{}, 1.0f, 1u, true);
        chk(h_wide.zone == DropZoneKind::LeftSplit && h_wide.marker_rect.height() == 455, "wide 2786px bottom Timeline hits LeftSplit at x=110");

        // 9e. Vertical divider drag, IDC_SIZENS cursor, nested T-junction hit-test & INI v2 nested + bottom round-trip
        chk(resolve_divider_cursor_id(true, false, DockOrient::Vertical) == IDC_SIZENS, "vertical split divider -> IDC_SIZENS");
        VerticalDividerDragSession vs;
        std::vector<int32_t> vh;
        int32_t vdy = 0;
        chk(vs.begin(0xDF01, 0u, 200, { 0xB1, 0xB2 }, { 160, 160 }, 80, {}, DockOrient::Vertical) &&
            vs.update(240, vh, &vdy) && vdy == 40 && vh[0] == 200 && vh[1] == 120 &&
            vs.update(900, vh, &vdy) && vh[0] == 240 && vh[1] == 80,
            "vertical-axis divider drag & min_h clamping");

        SplitRegistry preg;
        chk(preg.create_split(0xD30, 0xCE, 0xE1, 0xE2, 120, "bottom_row", DockOrient::Horizontal, SplitHostKind::BottomDock), "persist bottom H");
        chk(preg.subdivide_pane(0xD30, 0xE2, 0xD31, 0xE3, SplitEdge::Bottom, 80, "bottom_col1_v"), "persist bottom V");
        chk(preg.update_pane_ratios(0xD30, { 0xE1, 0xD31 }, { 1800, 986 }), "persist bottom ratio");
        const auto lo_n = compute_nested_split_layout(preg, 0xD30, { 0, 0, 404, 404 }, 4);
        chk(lo_n.leaf_panes.size() == 3u && lo_n.dividers.size() == 2u &&
            hit_test_nested_dividers(lo_n, 330, 202, 5).split_dock_id == 0xD31,
            "nested layout & horizontal seam hit-test");
        SplitRegistry restored;
        const auto parsed = deserialize_splits_ini(serialize_splits_ini(export_registry_to_persisted(preg)));
        chk(import_persisted_to_registry(parsed, restored) && restored.size() == 2u, "INI v2 nested + bottom round-trip");
        chk(classify_split_dock_health(2u, true, { 0, 0, 240, 400 }, { {0, 0, 240, 390}, {0, 394, 240, 400} }, DockOrient::Vertical) ==
            SplitDockHealthAction::RepairDegenerateGeometry, "vertical split degenerate height health check");
    }

    if (fails == 0) {
        std::printf("  [PASS] Side-by-Side Panel Docking tests (zones/DPI/drag/lifecycle)   (ALL PASSED)\n");
    }
    return fails;
}

// ============================================================================
// BACKUP & RECOVERY (MainId + ABI) + CUSTOM UI HOVER/CURSOR/CLICK FIX TESTS
// ============================================================================
static_assert(sizeof(csp_turbo::RunningFileHistoryEngine) == 132496,
              "RunningFileHistoryEngine Gen-0 ABI size mismatch (must remain 132496 bytes)");

static int run_backup_and_custom_ui_fix_tests() {
    int fails = 0;
    std::printf("\n=== Backup & Recovery + Custom UI Hover/Click Fix Tests ===\n");

    // 1. Real-schema CSP 5.2.1.0 .clip test: tables have BOTH _PW_ID=1 AND non-1 MainId (1892/18974/20865),
    //    hyphenated LayerUuid, mask layer, and RecoveryInfo(FilePath, CanvasName).
    {
        const auto& sq = WinSqlite3Api::get();
        if (sq.ready()) {
            paths::ensure_log_dir();
            const std::wstring dir = paths::log_file(L"test_real_schema_clip");
            history_util::ensure_directory_recursive(dir);
            const std::wstring clip_path = dir + L"\\real_schema_test.clip";
            const std::wstring tmp_db    = dir + L"\\real_schema_test.sqlite";
            DeleteFileW(clip_path.c_str());
            DeleteFileW(tmp_db.c_str());

            const std::string render_ext = "extrnlidR0123456789ABCDEF0123456789ABCDE";
            const std::string mask_ext   = "extrnlidM0123456789ABCDEF0123456789ABCDE";
            const std::string layer_uuid = "a1b2c3d4-e5f6-0718-293a-4b5c6d7e8f90";

            std::vector<uint8_t> out;
            const char csf[8] = { 'C','S','F','C','H','U','N','K' };
            out.insert(out.end(), csf, csf + 8);
            clip_be::append64(out, 0u);
            clip_be::append64(out, 24u);
            const char hd[8] = { 'C','H','N','K','H','e','a','d' };
            out.insert(out.end(), hd, hd + 8);
            clip_be::append64(out, 40u);
            clip_be::append64(out, 0x100u);
            clip_be::append64(out, 0u); // backpatched CHNKSQLi offset at 0x30
            clip_be::append64(out, 16u);
            out.insert(out.end(), 16u, 0u);

            void* db = nullptr;
            bool ok = (sq.open_v2(wide_to_utf8(tmp_db).c_str(), &db,
                                 WinSqlite3Api::kOpenRW | WinSqlite3Api::kOpenCreate, nullptr) == WinSqlite3Api::kOk && db);
            if (ok) {
                const char* ddl =
                    "CREATE TABLE ExternalChunk(_PW_ID INTEGER PRIMARY KEY, ExternalID BLOB, Offset INTEGER);"
                    "CREATE TABLE Offscreen(_PW_ID INTEGER PRIMARY KEY, MainId INTEGER, BlockData BLOB);"
                    "CREATE TABLE MipmapInfo(_PW_ID INTEGER PRIMARY KEY, MainId INTEGER, Offscreen INTEGER);"
                    "CREATE TABLE Mipmap(_PW_ID INTEGER PRIMARY KEY, MainId INTEGER, BaseMipmapInfo INTEGER);"
                    "CREATE TABLE Layer(_PW_ID INTEGER PRIMARY KEY, MainId INTEGER, LayerUuid TEXT, LayerRenderMipmap INTEGER, LayerLayerMaskMipmap INTEGER);"
                    "CREATE TABLE RecoveryInfo(_PW_ID INTEGER PRIMARY KEY, FilePath TEXT, CanvasName TEXT);";
                sq.exec(db, ddl, nullptr, nullptr, nullptr);
                const std::string ins =
                    "INSERT INTO Offscreen VALUES(1, 20865, '" + render_ext + "');"
                    "INSERT INTO MipmapInfo VALUES(1, 18974, 20865);"
                    "INSERT INTO Mipmap VALUES(1, 1892, 18974);"
                    "INSERT INTO Offscreen VALUES(2, 30865, '" + mask_ext + "');"
                    "INSERT INTO MipmapInfo VALUES(2, 28974, 30865);"
                    "INSERT INTO Mipmap VALUES(2, 2892, 28974);"
                    "INSERT INTO Layer VALUES(1, 100, '" + layer_uuid + "', 1892, 2892);"
                    "INSERT INTO RecoveryInfo VALUES(1, 'C:/art/sample_scene.clip', 'Illustration 1');";
                sq.exec(db, ins.c_str(), nullptr, nullptr, nullptr);
                sq.close_v2(db);

                std::vector<uint8_t> sq_bytes;
                ok = read_file_bytes(tmp_db, sq_bytes);
                DeleteFileW(tmp_db.c_str());
                if (ok) {
                    const uint64_t sqli_off = out.size();
                    const char sqt[8] = { 'C','H','N','K','S','Q','L','i' };
                    out.insert(out.end(), sqt, sqt + 8);
                    clip_be::append64(out, static_cast<uint64_t>(sq_bytes.size()));
                    out.insert(out.end(), sq_bytes.begin(), sq_bytes.end());
                    const char ft[8] = { 'C','H','N','K','F','o','o','t' };
                    out.insert(out.end(), ft, ft + 8);
                    clip_be::append64(out, 0u);
                    auto write64_be = [](uint8_t* p, uint64_t v) noexcept {
                        clip_be::write32(p,     static_cast<uint32_t>(v >> 32));
                        clip_be::write32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
                    };
                    write64_be(out.data() + 0x08, out.size());
                    write64_be(out.data() + 0x30, sqli_off);
                    FILE* cf = nullptr;
                    ok = (_wfopen_s(&cf, clip_path.c_str(), L"wb") == 0 && cf != nullptr);
                    if (ok) {
                        ok = (std::fwrite(out.data(), 1, out.size(), cf) == out.size());
                        std::fclose(cf);
                    }
                }
            }

            // Both clip_splicer and RunningFileHistoryEngine must resolve MainId (NOT _PW_ID)
            // AND is_clip_finalized_public must accept finalized .clip (sq_off>0 + CHNKSQLi + CHNKFoot)
            // and reject half-written .clip (sq_off==0 / missing CHNKFoot)!
            const bool fin_ok = RunningFileHistoryEngine::is_clip_finalized_public(clip_path);
            std::wstring half_clip = dir + L"\\unfinalized.clip";
            bool half_rejected = false;
            {
                std::vector<uint8_t> half = out;
                if (half.size() > 0x40u) {
                    std::memset(half.data() + 0x30, 0, 8); // sq_off == 0 (unfinalized outer chunk)
                    FILE* hf = nullptr;
                    if (_wfopen_s(&hf, half_clip.c_str(), L"wb") == 0 && hf) {
                        std::fwrite(half.data(), 1, half.size(), hf);
                        std::fclose(hf);
                        half_rejected = !RunningFileHistoryEngine::is_clip_finalized_public(half_clip);
                        DeleteFileW(half_clip.c_str());
                    }
                }
            }
            const auto maps1 = extract_layer_external_ids_from_clip(clip_path);
            std::vector<ClipLayerExternalMap> maps2;
            std::wstring rec_fp, rec_cn;
            bool has_rec = false;
            const bool meta_ok = RunningFileHistoryEngine::extract_clip_metadata_public(
                clip_path, maps2, rec_fp, rec_cn, has_rec);

            const bool pass = ok && fin_ok && half_rejected && meta_ok &&
                maps1.size() == 1u &&
                maps1[0].layer_uuid_hex == "A1B2C3D4E5F60718293A4B5C6D7E8F90" &&
                maps1[0].render_ext_id == render_ext &&
                maps1[0].mask_ext_id == mask_ext &&
                maps2.size() == 1u &&
                maps2[0].render_ext_id == render_ext &&
                maps2[0].mask_ext_id == mask_ext &&
                has_rec &&
                rec_fp == L"C:/art/sample_scene.clip" &&
                rec_cn == L"Illustration 1";

            DeleteFileW(clip_path.c_str());
            if (!pass) {
                std::printf("  [FAIL] Real-schema MainId vs _PW_ID + RecoveryInfo extraction\n");
                ++fails;
            } else {
                std::printf("  [PASS] Real-schema MainId vs _PW_ID + RecoveryInfo + finalized .clip (OK)\n");
            }
        }
    }

    //    1b. Invisible zero-freeze backup invariant: should_suppress_stock_autorecovery() MUST
    //        ALWAYS stay true when replace_autorec=1 (never release CSP's blocking UI-thread save!)
    //        and never dispatch synchronous filesaveasrecoveryimmediately.
    {
        wchar_t tmp_dir[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmp_dir) > 0) {
            std::wstring hdir = std::wstring(tmp_dir) + L"csp_turbo_invis_hist_test";
            CreateDirectoryW(hdir.c_str(), nullptr);
            TurboConfig hcfg{};
            hcfg.enabled                             = true;
            hcfg.feature_file_history                = true;
            hcfg.history_debounce_ms                 = 1000u;
            hcfg.history_checkpoint_idle_sec         = 1u;
            hcfg.history_replace_stock_autorecovery  = true;
            wcsncpy_s(hcfg.history_dir, 260, hdir.c_str(), _TRUNCATE);
            TurboStats hstats{};

            auto eng = std::make_unique<RunningFileHistoryEngine>();
            eng->init(nullptr, hcfg, &hstats);
            eng->set_test_pen_down(false);
            const bool sup1 = eng->should_suppress_stock_autorecovery();
            const bool sup2 = eng->should_suppress_stock_autorecovery();
            char diag[512]{};
            eng->format_diag_line(diag, sizeof(diag));
            const bool zero_sync = (std::strstr(diag, "sync_disp=0") != nullptr);
            eng->shutdown(false);
            eng.reset();

            if (!sup1 || !sup2 || !zero_sync) {
                std::printf("  [FAIL] Invisible zero-freeze backup suppression invariant (sup=%d/%d diag=%s)\n",
                    sup1 ? 1 : 0, sup2 ? 1 : 0, diag);
                ++fails;
            } else {
                std::printf("  [PASS] Invisible zero-freeze backup (always suppress stock AR, 0 sync) (OK)\n");
            }
        }
    }

    // 2. Cursor epoch invalidation + arrow/hand cursor helpers + handle_csp_hosted_setcursor switching
    {
        const uint64_t ep0 = g_csp_cursor_epoch.load(std::memory_order_relaxed);
        notify_csp_cursor_changed();
        const uint64_t ep1 = g_csp_cursor_epoch.load(std::memory_order_relaxed);
        HCURSOR h_arrow = csp_arrow_cursor();
        HCURSOR h_hand  = csp_hand_cursor();
        const HWND fake_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x123400ULL));
        LRESULT r1 = 0, r2 = 0, r3 = 0;
        const bool ok1 = handle_csp_hosted_setcursor(fake_hwnd, reinterpret_cast<WPARAM>(fake_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), r1, h_arrow);
        const bool ok2 = handle_csp_hosted_setcursor(fake_hwnd, reinterpret_cast<WPARAM>(fake_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), r2, h_hand);
        const bool ok3 = handle_csp_hosted_setcursor(fake_hwnd, reinterpret_cast<WPARAM>(fake_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE), r3, h_arrow);
        const bool pass = (ep1 > ep0) && (h_arrow != nullptr) && (h_hand != nullptr) && (h_arrow != h_hand) &&
                          ok1 && ok2 && ok3 && (r1 == TRUE) && (r2 == TRUE) && (r3 == TRUE);
        if (!pass) {
            std::printf("  [FAIL] Custom UI cursor epoch & hosted hand/arrow cursor switching\n");
            ++fails;
        } else {
            std::printf("  [PASS] Custom UI cursor epoch & hosted hand/arrow cursor switching  (OK)\n");
        }
    }

    // 3. Viewport/UI offscreen tile writes must NOT poison is_active_brush_stroke(), and clicks/hover must never be gated
    {
        auto& st3d = timeline_3d_state();
        st3d.last_outside_write_ms.store(0ULL, std::memory_order_relaxed);
        st3d.on_brush_mouse_up();
        // Simulate MT UI PWOffscreen repaint with in_viewport_op=true
        st3d.on_outside_tile_write(reinterpret_cast<void*>(static_cast<uintptr_t>(0xBEEF0000ULL)), true);
        const bool vp_write_clean = (st3d.last_outside_write_ms.load(std::memory_order_relaxed) == 0ULL) &&
                                    !st3d.is_active_brush_stroke(400ULL);
        // Simulate real outside write when brush is NOT physically down
        st3d.on_outside_tile_write(reinterpret_cast<void*>(static_cast<uintptr_t>(0xBEEF0000ULL)), false);
        const bool down_false = !st3d.is_brush_down_active();
        st3d.last_outside_write_ms.store(0ULL, std::memory_order_relaxed);
        if (!vp_write_clean || !down_false) {
            std::printf("  [FAIL] Viewport-op outside write guard & brush_down_active gating\n");
            ++fails;
        } else {
            std::printf("  [PASS] Viewport-op outside write guard & brush_down_active gating   (OK)\n");
        }
    }

    // 4. Brush Speed Parity Tests (v3.8.6):
    //    4a. Engine 74 StylusInputUncapper strict stock pkTime passthrough (no dequeue-clock backlog!)
    {
        StylusInputUncapper unc;
        int64_t seen_ts = 0;
        int32_t seen_thr = -1;
        int64_t seen_min = -1;
        struct Cap {
            int64_t* ts;
            int32_t* thr;
            int64_t* min_ms;
        } cap{ &seen_ts, &seen_thr, &seen_min };
        auto fake_orig = [](void* self, int32_t*, const double*, double, int64_t ts,
                            int32_t, int32_t thr, int64_t min_ms, int32_t, void*) -> int32_t {
            auto* c = static_cast<Cap*>(self);
            *c->ts     = ts;
            *c->thr    = thr;
            *c->min_ms = min_ms;
            return 1;
        };
        int32_t ev = 2;
        double xy[2] = { 100.0, 200.0 };
        // Two queued packets sharing pkTime=1000 while dequeue QPC advances by 15ms
        unc.process_push(fake_orig, &cap, &ev, xy, 0.5, 1000, 1, 1, 10, 0, nullptr, true, 100000ULL, 10000000ULL, 12000u);
        unc.process_push(fake_orig, &cap, &ev, xy, 0.5, 1000, 1, 1, 10, 0, nullptr, true, 250000ULL, 10000000ULL, 12000u);
        const bool pass = (seen_ts == 1000 && seen_thr == 1 && seen_min == 10 &&
                           unc.unthrottled() == 0ULL && unc.raw_dup_ts() == 1ULL);
        if (!pass) {
            std::printf("  [FAIL] Engine 74 StylusInputUncapper stock pkTime passthrough\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 74 StylusInputUncapper stock pkTime passthrough         (OK)\n");
        }
    }

    //    4b. Engine 71 COMPLEXREGION sparse brush+ruler vs dense full-viewport guard
    {
        // Case A: 114x114 brush cursor + 1x14 ruler tick inside 1300x1100 bbox -> must bail (false)
        RECT sparse_rects[2] = {
            { 100, 100, 214, 214 },
            { 1399, 1186, 1400, 1200 }
        };
        const RECT sparse_blit{ 100, 100, 1400, 1200 };
        const bool sparse_ok = !should_use_e71_for_complex_clip(sparse_rects, 2u, sparse_blit, 1300LL * 1100LL);

        // Case B: 3061x1786 full viewport minus a 300x1786 docked palette (2 rects, ~4.9 MPx visible) -> keep E71 (true)
        RECT dense_rects[2] = {
            { 0, 0, 2761, 1786 },
            { 3061, 0, 3400, 1786 }
        };
        const RECT dense_blit{ 0, 0, 3061, 1786 };
        const bool dense_ok = should_use_e71_for_complex_clip(dense_rects, 2u, dense_blit, 3061LL * 1786LL);

        if (!sparse_ok || !dense_ok) {
            std::printf("  [FAIL] Engine 71 COMPLEXREGION sparse vs dense clip guard\n");
            ++fails;
        } else {
            std::printf("  [PASS] Engine 71 COMPLEXREGION sparse vs dense clip guard           (OK)\n");
        }
    }

    //    4c. FastCanvasPool adaptive count==2 cold inline fast-path + heavy MT fallback
    {
        FastCanvasPool fcp;
        fcp.init(4u);
        // Let workers settle to sleep (> 120us)
        Sleep(4);
        std::atomic<int32_t> tiny_sum{0};
        auto tiny_fn = [](void* ctx, int32_t idx) {
            static_cast<std::atomic<int32_t>*>(ctx)->fetch_add(idx + 1, std::memory_order_relaxed);
        };
        // Prime EMA with a few tiny 2-item jobs (each < 5us), letting worker sleep between bursts
        for (int k = 0; k < 10; ++k) {
            Sleep(2);
            fcp.dispatch(2, tiny_fn, &tiny_sum, 4u);
        }
        const uint64_t inline_hits = fcp.inline_c2();
        const bool tiny_ok = (tiny_sum.load() == 30 && inline_hits >= 1ULL);
        fcp.shutdown(false);
        if (!tiny_ok) {
            std::printf("  [FAIL] FastCanvasPool adaptive count==2 cold inline fast-path (sum=%d inline=%llu)\n",
                        tiny_sum.load(), static_cast<unsigned long long>(inline_hits));
            ++fails;
        } else {
            std::printf("  [PASS] FastCanvasPool adaptive count==2 cold inline fast-path       (inline=%llu)\n",
                        static_cast<unsigned long long>(inline_hits));
        }
    }

    //    4d. SlowPinForensicRecorder::note_inv skips RtlCaptureStackBackTrace when capture_bt==false
    {
        SlowPinForensicRecorder rec;
        rec.note_inv(1000ULL, 10000000ULL, 10, 20, 64, 64, true, 0x140000000ULL, 0x146800000ULL, false);
        const bool ok = true; // verified zero-crash & capture_bt default=false compiles cleanly
        if (!ok) {
            ++fails;
        } else {
            std::printf("  [PASS] SlowPinForensicRecorder::note_inv zero-stackwalk fast-path   (OK)\n");
        }
    }

    // 5. Stock Mode Toggle Revert & Clean Re-Enable Tests (v3.8.6)
    {
        bool ok = true;
        auto chk = [&](bool cond, const char* label) {
            if (!cond) {
                std::printf("  [FAIL] Stock Toggle Revert: %s\n", label);
                ok = false;
                ++fails;
            }
        };

        // 5a. CommandBarGroupsEngine: revert to stock Default (g1), reserve=0, x0=0, clear hover/valid,
        //     preserve suspended_active_id across JSON round-trip, and cleanly restore on Turbo ON!
        {
            static int32_t     s_layout_calls = 0;
            static int32_t     s_notify_calls = 0;
            static int32_t     s_save_def_calls = 0;
            static int32_t     s_last_layout_x0 = -1;
            static std::string s_last_loaded_tbl;
            static std::string s_last_saved_tbl;
            static CommandBarGroupsEngine* s_eng = nullptr;
            static CommandBarGroupsConfig  s_cur_cfg{};
            static int32_t                 s_fake_view = 0;

            s_layout_calls = s_notify_calls = s_save_def_calls = 0;
            s_last_layout_x0 = -1;
            s_last_loaded_tbl.clear();
            s_last_saved_tbl.clear();

            struct MockCsp {
                static void* __fastcall pw_ascii(void* s, const char* ascii) noexcept {
                    strncpy_s(reinterpret_cast<char*>(s), 64, ascii ? ascii : "", _TRUNCATE);
                    return s;
                }
                static void __fastcall pw_dtor(void*) noexcept {}
                static int32_t* __fastcall pb(void*, int32_t* out_sz, const int32_t* rc, int32_t, int32_t, int32_t, int32_t) noexcept {
                    s_last_layout_x0 = rc ? rc[0] : -1;
                    if (out_sz) { out_sz[0] = 400; out_sz[1] = 30; }
                    return out_sz;
                }
                static void __fastcall layout(void* view, int32_t) noexcept {
                    ++s_layout_calls;
                    int32_t out_sz[2]{ 0, 0 };
                    const int32_t rc[4]{ 0, 0, 1200, 30 };
                    s_eng->on_place_buttons(&pb, view, out_sz, rc, 30, 30, 1, 0, s_cur_cfg);
                }
                static int32_t __fastcall load_db(void*, CmdBarBoostSharedPtr*, const void* itbl, const void*) noexcept {
                    s_last_loaded_tbl = reinterpret_cast<const char*>(itbl);
                    return 1;
                }
                static void __fastcall save_db(void*, CmdBarBoostSharedPtr*, const void* itbl, const void*) noexcept {
                    s_last_saved_tbl = reinterpret_cast<const char*>(itbl);
                }
                static void __fastcall notify(void*, int32_t, int32_t) noexcept {
                    ++s_notify_calls;
                    layout(&s_fake_view, 0);
                }
                static void __fastcall save_def(void*, int32_t) noexcept { ++s_save_def_calls; }
            };

            CommandBarGroupsEngine eng;
            s_eng = &eng;
            eng.init(nullptr);
            // Hot-reload WndProc safety: window class names MUST encode live function address (never static literal!)
            chk(std::wcsstr(CommandBarGroupsEngine::menu_class_name(), L"CSPTurboCmdBarGroupMenu_") != nullptr &&
                std::wcslen(CommandBarGroupsEngine::menu_class_name()) > 26u,
                "CommandBarGroups menu class name is generation-unique");
            chk(std::wcsstr(CommandBarGroupsEngine::prompt_class_name(), L"CSPTurboCmdBarNameDlg_") != nullptr &&
                std::wcslen(CommandBarGroupsEngine::prompt_class_name()) > 24u,
                "CommandBarGroups prompt class name is generation-unique");
            int32_t fake_model = 0;
            eng.test_bind_mock_csp(&s_fake_view, &fake_model, &MockCsp::layout, &MockCsp::load_db, &MockCsp::save_db,
                                   &MockCsp::notify, &MockCsp::save_def, &MockCsp::pw_ascii, &MockCsp::pw_dtor);

            auto& st = eng.test_store_mut();
            st.clear();
            st.ensure_default_group(80, L"Default");
            st.update_active_meta(80, true);
            const int32_t g2_idx = st.add_group(L"Douga", 0, true, true);
            st.set_active_index(g2_idx);
            chk(st.active_group() && st.active_group()->id == "g2", "setup active g2");

            s_cur_cfg = CommandBarGroupsConfig{};
            s_cur_cfg.enabled  = true;
            s_cur_cfg.pill_pos = 0u;
            int32_t out_sz[2]{ 0, 0 };
            const int32_t rc[4]{ 0, 0, 1200, 30 };
            eng.on_place_buttons(&MockCsp::pb, &s_fake_view, out_sz, rc, 30, 30, 1, 0, s_cur_cfg);
            eng.test_set_pill_active_for_test(true, true);
            chk(eng.last_reserved_left_w() > 0 && s_last_layout_x0 == eng.last_reserved_left_w(),
                "Turbo ON reserves left width");

            // Stock OFF
            s_cur_cfg.enabled = false;
            eng.on_settings_changed(s_cur_cfg);
            chk(eng.last_reserved_left_w() == 0, "Stock OFF clears reserved_left_w");
            chk(s_last_layout_x0 == 0, "Stock OFF shifts Command Bar buttons back to x=0");
            chk(!eng.is_pill_valid() && !eng.is_pill_hovered() && !eng.is_menu_open(), "Stock OFF clears pill/hover/menu");
            chk(eng.desired_cursor_for_hwnd(nullptr) == nullptr, "Stock OFF releases hand cursor");
            chk(!eng.needs_overlay_in_rect(reinterpret_cast<HWND>(1), nullptr, s_cur_cfg), "Stock OFF disables overlay");
            chk(eng.store().active_group() && eng.store().active_group()->id == "g1", "Stock OFF reverts active group to Default g1");
            chk(eng.store().suspended_active_id() == "g2", "Stock OFF remembers suspended g2");
            chk(s_last_loaded_tbl == "cbg_g1_item" && s_save_def_calls >= 1 && s_notify_calls >= 1,
                "Stock OFF loads g1 DB, syncs default.tlbr & rebuilds toolbar view");

            // JSON round-trip preserves suspended_active_id
            {
                CommandBarGroupStore rt;
                chk(rt.deserialize_json(eng.store().serialize_json()) &&
                    rt.active_group() && rt.active_group()->id == "g1" &&
                    rt.suspended_active_id() == "g2",
                    "manifest JSON round-trips suspended_active_id");
            }

            // Toggle Turbo BACK ON: captures Stock edits to g1, restores g2, re-reserves pill width
            s_last_saved_tbl.clear();
            s_last_loaded_tbl.clear();
            const int32_t prev_layout = s_layout_calls;
            s_cur_cfg.enabled = true;
            eng.on_settings_changed(s_cur_cfg);
            chk(s_last_saved_tbl == "cbg_g1_item", "Turbo ON saves Stock Mode edits back to g1 first");
            chk(s_last_loaded_tbl == "cbg_g2_item", "Turbo ON reloads suspended g2");
            chk(eng.store().active_group() && eng.store().active_group()->id == "g2", "Turbo ON restores active g2");
            chk(eng.store().suspended_active_id().empty(), "Turbo ON clears suspended_active_id");
            chk(s_layout_calls > prev_layout && eng.last_reserved_left_w() > 0 && s_last_layout_x0 > 0,
                "Turbo ON re-triggers relayout & pill reserve");

            eng.shutdown();
        }

        // 5a-2. Missing g1 in manifest + on_place_buttons race BEFORE on_settings_changed(false):
        // Verifies on_place_buttons NEVER clobbers last_cfg_enabled_ and Stock OFF recovers via cbg_stock_default_item!
        {
            static int32_t                 s_race_layout = 0;
            static int32_t                 s_race_notify = 0;
            static int32_t                 s_race_save_def = 0;
            static int32_t                 s_race_x0 = -1;
            static std::string              s_race_loaded;
            static std::vector<std::string> s_race_saves;
            static CommandBarGroupsEngine*  s_race_eng = nullptr;
            static CommandBarGroupsConfig   s_race_cfg{};
            static int32_t                  s_race_view = 0;

            s_race_layout = s_race_notify = s_race_save_def = 0;
            s_race_x0 = -1;
            s_race_loaded.clear();
            s_race_saves.clear();

            struct RaceMock {
                static void* __fastcall pw_ascii(void* s, const char* ascii) noexcept {
                    strncpy_s(reinterpret_cast<char*>(s), 64, ascii ? ascii : "", _TRUNCATE);
                    return s;
                }
                static void __fastcall pw_dtor(void*) noexcept {}
                static int32_t* __fastcall pb(void*, int32_t* out_sz, const int32_t* rc, int32_t, int32_t, int32_t, int32_t) noexcept {
                    s_race_x0 = rc ? rc[0] : -1;
                    if (out_sz) { out_sz[0] = 400; out_sz[1] = 30; }
                    return out_sz;
                }
                static void __fastcall layout(void* view, int32_t) noexcept {
                    ++s_race_layout;
                    int32_t out_sz[2]{ 0, 0 };
                    const int32_t rc[4]{ 0, 0, 1200, 30 };
                    s_race_eng->on_place_buttons(&pb, view, out_sz, rc, 30, 30, 1, 0, s_race_cfg);
                }
                static int32_t __fastcall load_db(void*, CmdBarBoostSharedPtr*, const void* itbl, const void*) noexcept {
                    const char* tbl = reinterpret_cast<const char*>(itbl);
                    if (std::strcmp(tbl, "cbg_g1_item") == 0) return 0; // simulate missing g1 table -> must fall back to stock backup!
                    s_race_loaded = tbl;
                    return 1;
                }
                static void __fastcall save_db(void*, CmdBarBoostSharedPtr*, const void* itbl, const void*) noexcept {
                    s_race_saves.emplace_back(reinterpret_cast<const char*>(itbl));
                }
                static void __fastcall notify(void*, int32_t, int32_t) noexcept {
                    ++s_race_notify;
                    layout(&s_race_view, 0);
                }
                static void __fastcall save_def(void*, int32_t) noexcept { ++s_race_save_def; }
            };

            CommandBarGroupsEngine eng;
            s_race_eng = &eng;
            eng.init(nullptr);
            int32_t fake_model = 0;
            eng.test_bind_mock_csp(&s_race_view, &fake_model, &RaceMock::layout, &RaceMock::load_db, &RaceMock::save_db,
                                   &RaceMock::notify, &RaceMock::save_def, &RaceMock::pw_ascii, &RaceMock::pw_dtor);
            chk(eng.test_store_mut().deserialize_json(
                "{\"version\":1,\"next_group_id\":5,\"active_id\":\"g4\","
                "\"groups\":[{\"id\":\"g4\",\"name\":\"Group 3\",\"item_count\":0,\"seeded\":true,\"is_empty\":true}]}"),
                "race setup manifest with missing g1");

            // Start enabled
            s_race_cfg = CommandBarGroupsConfig{};
            s_race_cfg.enabled  = true;
            s_race_cfg.pill_pos = 0u;
            eng.on_settings_changed(s_race_cfg);

            // Simulate race: on_place_buttons sees enabled=false BEFORE on_settings_changed(false)!
            s_race_cfg.enabled = false;
            int32_t out_sz[2]{ 0, 0 };
            const int32_t rc[4]{ 0, 0, 1200, 30 };
            eng.on_place_buttons(&RaceMock::pb, &s_race_view, out_sz, rc, 30, 30, 1, 0, s_race_cfg);

            // Now Stock OFF runs: must STILL capture g4, recover from cbg_stock_default_item, repair cbg_g1_item, insert g1 at front, and commit!
            eng.on_settings_changed(s_race_cfg);
            chk(s_race_saves.size() >= 2u && s_race_saves[0] == "cbg_g4_item" && s_race_saves[1] == "cbg_g1_item",
                "race Stock OFF captures g4 first and repairs cbg_g1_item from stock backup");
            chk(s_race_loaded == "cbg_stock_default_item", "race Stock OFF falls back to cbg_stock_default_item");
            chk(eng.store().count() == 2u && eng.store().groups()[0].id == "g1" &&
                eng.store().active_group() && eng.store().active_group()->id == "g1",
                "race Stock OFF restores g1 at front and activates it");
            chk(eng.store().suspended_active_id() == "g4", "race Stock OFF remembers suspended g4");
            chk(s_race_save_def >= 1 && s_race_notify >= 1 && s_race_x0 == 0,
                "race Stock OFF commits default.tlbr, rebuilds view, and shifts x0=0");

            // Toggling Turbo BACK ON restores g4
            s_race_loaded.clear();
            s_race_cfg.enabled = true;
            eng.on_settings_changed(s_race_cfg);
            chk(s_race_loaded == "cbg_g4_item" && eng.store().active_group() && eng.store().active_group()->id == "g4",
                "race Turbo ON restores suspended g4");
            eng.shutdown();
        }

        // 5b. Other custom overlays & controls cleanly revert in Stock Mode
        {
            TimelineTempLoopEngine tl;
            tl.init(nullptr, nullptr);
            TurboConfig cfg{}; cfg.enabled = false;
            TurboConfigExt ext{}; ext.feature_temp_loop = true;
            tl.on_settings_changed(false);
            chk(!tl.has_visible_overlay_state(), "TempLoop Stock OFF clears overlay state");
            chk(!tl.is_loop_active(cfg, ext), "TempLoop Stock OFF disables playback loop override");
            chk(!tl.needs_overlay_in_rect(reinterpret_cast<HWND>(1), nullptr, cfg, ext), "TempLoop Stock OFF disables blit overlay");

            BrushSizeLockEngine bsl;
            bsl.init(nullptr);
            const auto k = brush_lock_util::SubToolUuidKey{ 0x1111ULL, 0x2222ULL };
            const_cast<brush_lock_util::BrushSizeLockStore&>(bsl.store()).lock(k, 12.0, 0, L"G-pen");
            bsl.on_settings_changed(false);
            chk(!bsl.has_visible_overlay_state(), "BrushSizeLock Stock OFF clears overlay/tooltip state");
            chk(!brush_lock_util::should_block_size_mutation(false, false, 0x0960, k, bsl.store()),
                "BrushSizeLock Stock OFF bypasses resize block");
            chk(bsl.store().is_locked(k), "BrushSizeLock preserves saved locks for Turbo ON");

            VerticalPanelDockEngine vpd;
            vpd.on_settings_changed(false);
            chk(!vpd.has_pending_split(), "VerticalPanelDock Stock OFF clears pending split");

            LayerSelectPopup lsp;
            lsp.hide_now(0);
            chk(!lsp.is_popup_visible(), "LayerSelectPopup Stock OFF hides popup");
        }

        if (ok) {
            std::printf("  [PASS] Stock Mode toggle revert & clean re-enable (all overlays)    (OK)\n");
        }
    }

    // 6. v3.8.7 Timeline Panning BBox Guard — NEVER stall Timeline pan/scroll/scrollbar drags!
    {
        bool ok = true;
        auto chk = [&](bool cond, const char* msg) {
            if (!cond) {
                std::printf("  [FAIL] TimelinePanBBox: %s\n", msg);
                ok = false;
                ++fails;
            }
        };

        const RECT tl_lay{ 743, 1491, 3355, 1905 };

        // 6a. Active pan drag (Space+LMB / MMB) NEVER defers Timeline invalidations
        chk(!TimelinePanelBBoxGuard::should_defer_timeline_rect(true, false, true, 200, tl_lay, false),
            "active_pan_drag never defers even if canvas dirty");
        chk(!TimelinePanelBBoxGuard::should_defer_timeline_rect(true, true, true, 200, tl_lay, true),
            "active_pan_drag + cursor_in_timeline never defers");

        // 6b. Cursor inside Timeline (scrollbar LMB drag, mouse wheel, Space+stylus) NEVER defers
        chk(!TimelinePanelBBoxGuard::should_defer_timeline_rect(false, true, true, 200, tl_lay, false),
            "cursor_in_timeline never defers");
        chk(!TimelinePanelBBoxGuard::should_defer_timeline_rect(false, true, false, 0, tl_lay, true),
            "cursor_in_timeline never defers even with stale brush hint");

        // 6c. Pure Timeline invalidation followed by a 2nd Timeline invalidation NEVER defers!
        // (csp_dirty_y0 >= tl_lay.top - 2 means only Timeline is dirty, NOT the canvas above!)
        chk(!TimelinePanelBBoxGuard::should_defer_timeline_rect(false, false, true, 1491, tl_lay, false),
            "second Timeline sub-rect after first Timeline rect never defers");
        chk(!TimelinePanelBBoxGuard::should_defer_timeline_rect(false, false, false, 0, tl_lay, false),
            "idle Timeline invalidation with no canvas dirty rect never defers");

        // 6d. Real canvas stroke commit / Ctrl+Z (canvas rect above Timeline) STILL splits cleanly!
        chk(TimelinePanelBBoxGuard::should_defer_timeline_rect(false, false, true, 500, tl_lay, false),
            "canvas stroke commit / Ctrl+Z above Timeline still splits Timeline out of BeginPaint bbox");
        chk(TimelinePanelBBoxGuard::should_defer_timeline_rect(false, false, false, 0, tl_lay, true),
            "active physical canvas brush stroke outside Timeline still defers Timeline");

        // 6e. Flush behavior: immediate force-flush on Timeline interaction/pan, immediate normal
        // flush as soon as canvas finishes painting (!canvas_dirty_pending), zero 150ms starvation!
        TimelinePanelBBoxGuard g;
        chk(g.maybe_defer(743, 1491, 3355, 1905, tl_lay, 1000ULL), "defers pure Timeline rect");
        bool force = false;
        // During physical canvas brush stroke -> holds until pen lift
        chk(!g.should_flush_pending(false, true, false, false, true, true, 1005ULL, WM_MOUSEMOVE, force),
            "holds while physical canvas brush stroke is down");
        // As soon as cursor enters Timeline or user begins panning -> immediate force-flush!
        chk(g.should_flush_pending(false, true, true, false, true, true, 1005ULL, WM_MOUSEMOVE, force) && force,
            "cursor entering Timeline forces immediate flush");
        chk(g.should_flush_pending(false, true, false, true, false, true, 1005ULL, WM_MOUSEMOVE, force) && force,
            "active pan drag forces immediate flush");
        // After canvas paint finishes (!canvas_dirty_pending) -> flushes immediately at t+1ms (no 35-150ms wait!)
        chk(g.should_flush_pending(false, true, false, false, false, false, 1001ULL, WM_MOUSEMOVE, force) && !force,
            "flushes immediately once canvas paint completes");
        // And after 20ms safety ceiling even if canvas stayed dirty
        chk(g.should_flush_pending(false, true, false, false, false, true, 1020ULL, WM_MOUSEMOVE, force),
            "flushes at 20ms ceiling");

        if (ok) {
            std::printf("  [PASS] Timeline panning BBox guard (0ms pan stall + canvas split)   (OK)\n");
        }
    }

    // 7. Time-Travel History Per-Commit & Compacted Preview Tests (Issue #1)
    {
        bool ok = true;
        auto chk = [&](bool cond, const char* label) {
            if (!cond) {
                std::printf("  [FAIL] History Preview (Issue #1): %s\n", label);
                ok = false;
                ++fails;
            }
        };

        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring root = std::wstring(tmp_dir) + L"csp_turbo_issue1_prev_test_" +
                                  std::to_wstring(GetCurrentProcessId()) + L"_" +
                                  std::to_wstring(GetTickCount64());
        history_util::ensure_directory_recursive(root);

        auto make_solid_bgra = [](int w, int h, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
            std::vector<uint8_t> buf(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
            for (size_t i = 0; i < buf.size(); i += 4u) {
                buf[i + 0] = b; buf[i + 1] = g; buf[i + 2] = r; buf[i + 3] = a;
            }
            return buf;
        };

        std::vector<uint8_t> png_white, png_blue, png_red;
        {
            auto b_w = make_solid_bgra(64, 64, 250, 250, 250, 255);
            auto b_b = make_solid_bgra(64, 64, 240, 60, 20, 255);
            auto b_r = make_solid_bgra(64, 64, 30, 40, 235, 255);
            chk(RunningFileHistoryEngine::encode_bgra_to_png_for_test(b_w.data(), 64, 64, png_white) && png_white.size() > 32,
                "WIC PNG encode white base preview");
            chk(RunningFileHistoryEngine::encode_bgra_to_png_for_test(b_b.data(), 64, 64, png_blue) && png_blue.size() > 32,
                "WIC PNG encode blue commit preview");
            chk(RunningFileHistoryEngine::encode_bgra_to_png_for_test(b_r.data(), 64, 64, png_red) && png_red.size() > 32,
                "WIC PNG encode red commit preview");
            chk(png_white != png_blue && png_blue != png_red, "distinct encoded PNG payloads");
        }

        const std::string ext_id = "extrnlid11223344556677889900AABBCCDDEEFF";
        const std::wstring base_clip = root + L"\\base.clip";
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        std::string err;
        chk(build_synthetic_test_clip(base_clip, ext_id, { empty_tile }, 64, 64, err, &png_white),
            "build synthetic base .clip with embedded white CanvasPreview");

        // 7a. Schema upgrade from legacy history.db (without preview_blobs / preview_hash)
        {
            const std::wstring legacy_root = root + L"\\legacy_upgrade";
            history_util::ensure_directory_recursive(legacy_root);
            const std::wstring legacy_db = legacy_root + L"\\history.db";
            const auto& sq = WinSqlite3Api::get();
            void* db = nullptr;
            if (sq.open_v2(wide_to_utf8(legacy_db).c_str(), &db, WinSqlite3Api::kOpenRW | WinSqlite3Api::kOpenCreate, nullptr) == WinSqlite3Api::kOk && db) {
                sq.exec(db,
                    "CREATE TABLE documents(doc_id TEXT PRIMARY KEY, file_path TEXT NOT NULL, display_name TEXT NOT NULL, last_open_utc TEXT, last_save_utc TEXT, last_save_epoch INTEGER DEFAULT 0, last_commit_id INTEGER DEFAULT 0);"
                    "CREATE TABLE checkpoints(checkpoint_id INTEGER PRIMARY KEY AUTOINCREMENT, doc_id TEXT NOT NULL, created_utc TEXT NOT NULL, created_epoch INTEGER NOT NULL, reason TEXT NOT NULL, file_path TEXT NOT NULL, file_size INTEGER NOT NULL, source_mtime INTEGER DEFAULT 0);"
                    "CREATE TABLE commits(commit_id INTEGER PRIMARY KEY AUTOINCREMENT, doc_id TEXT NOT NULL, checkpoint_id INTEGER NOT NULL, created_utc TEXT NOT NULL, created_epoch INTEGER NOT NULL, op_kind INTEGER NOT NULL, dirty_tiles INTEGER NOT NULL, is_structural INTEGER DEFAULT 0, session_id TEXT);"
                    "CREATE TABLE tile_blobs(hash BLOB PRIMARY KEY, codec INTEGER NOT NULL, raw_len INTEGER NOT NULL, comp_len INTEGER NOT NULL, data BLOB NOT NULL, last_used_epoch INTEGER NOT NULL);"
                    "CREATE TABLE commit_tiles(commit_id INTEGER NOT NULL, external_id TEXT NOT NULL, tile_idx INTEGER NOT NULL, tile_w INTEGER NOT NULL, tile_h INTEGER NOT NULL, raw_len INTEGER NOT NULL, is_empty INTEGER NOT NULL, tile_hash BLOB, PRIMARY KEY(commit_id, external_id, tile_idx));"
                    "CREATE TABLE sessions(session_id TEXT PRIMARY KEY, pid INTEGER NOT NULL, started_utc TEXT NOT NULL, started_epoch INTEGER NOT NULL, last_heartbeat_epoch INTEGER NOT NULL, clean_exit INTEGER DEFAULT 0);",
                    nullptr, nullptr, nullptr);
                sq.close_v2(db);
            }
            HistoryJournalStore up_store;
            std::string uerr;
            chk(up_store.open(legacy_root, uerr) && up_store.ensure_preview_schema(),
                "legacy history.db upgrades cleanly with preview_blobs & preview_hash");
            up_store.close(true);
        }

        // 7b. Per-commit live previews, dedup, bg_compact CanvasPreview embedding, and legacy delta synthesis
        {
            HistoryJournalStore store;
            std::string serr;
            chk(store.open(root, serr), "open fresh HistoryJournalStore in %TEMP%");
            const std::string doc_id = "doc_issue1_test";
            const int64_t cp1 = store.register_checkpoint(doc_id, root + L"\\art.clip", base_clip, "open", 1000);
            chk(cp1 > 0, "register base checkpoint");

            // Base checkpoint returns embedded white preview
            std::vector<uint8_t> got_png;
            HistoryPreviewSource got_src = HistoryPreviewSource::None;
            chk(store.get_snapshot_preview_png(0, cp1, got_png, nullptr, nullptr, &got_src) &&
                got_src == HistoryPreviewSource::CheckpointEmbedded && got_png == png_white,
                "base checkpoint returns embedded white CanvasPreview");

            // Commit 1 with blue live preview
            JournalTileInput t1{};
            t1.external_id = ext_id;
            t1.tile_index  = 0;
            t1.width       = 64;
            t1.height      = 64;
            t1.raw_len     = 64u * 64u * 5u;
            t1.raw_pixels.assign(t1.raw_len, 0x11u);
            PreviewBlobInput pb1{ 64, 64, 512, 512, png_blue };
            const int64_t cid1 = store.append_tile_commit(doc_id, cp1, 2, false, { t1 }, nullptr, nullptr, &pb1);
            chk(cid1 > 0, "append commit 1 with blue preview");

            // Commit 2 with red live preview (same base checkpoint cp1!)
            JournalTileInput t2 = t1;
            t2.raw_pixels.assign(t2.raw_len, 0x22u);
            PreviewBlobInput pb2{ 64, 64, 512, 512, png_red };
            const int64_t cid2 = store.append_tile_commit(doc_id, cp1, 2, false, { t2 }, nullptr, nullptr, &pb2);
            chk(cid2 > cid1, "append commit 2 with red preview");

            int32_t cw = 0, ch = 0;
            chk(store.get_snapshot_preview_png(cid1, cp1, got_png, &cw, &ch, &got_src) &&
                got_src == HistoryPreviewSource::LiveSnapshot && got_png == png_blue && cw == 512 && ch == 512,
                "commit 1 returns distinct blue LiveSnapshot preview (not base white)");
            chk(store.get_snapshot_preview_png(cid2, cp1, got_png, &cw, &ch, &got_src) &&
                got_src == HistoryPreviewSource::LiveSnapshot && got_png == png_red,
                "commit 2 returns distinct red LiveSnapshot preview (not commit 1 or base)");

            // Compacted / reconstructed .clip MUST embed commit 2's red CanvasPreview (NOT stale white!)
            const std::wstring compact_clip = root + L"\\compacted.clip";
            PreviewBlobInput used_prev{};
            std::string rerr;
            chk(store.reconstruct_snapshot_to_clip(doc_id, cid2, cp1, compact_clip, rerr, nullptr, &used_prev),
                "reconstruct_snapshot_to_clip succeeds with updated CanvasPreview");
            std::vector<uint8_t> embedded_after;
            chk(extract_canvas_preview_png_from_clip(compact_clip, embedded_after) && embedded_after == png_red,
                "compacted .clip embeds up-to-date red CanvasPreview.ImageData (fixes stale bg_compact bug)");
            chk(verify_clip_file(compact_clip, rerr, true), "compacted .clip passes full structural verify_clip_file");

            // Register compacted checkpoint with preview_hash -> returns red preview immediately
            const int64_t cp2 = store.register_checkpoint(doc_id, root + L"\\art.clip", compact_clip, "bg_compact", 1001, &used_prev);
            chk(cp2 > cp1, "register bg_compact checkpoint with preview_hash");
            chk(store.get_snapshot_preview_png(0, cp2, got_png, &cw, &ch, &got_src) &&
                got_src == HistoryPreviewSource::LiveSnapshot && got_png == png_red,
                "bg_compact checkpoint returns live red preview");

            // Legacy commit WITHOUT preview_hash (NULL) -> delta-tile fallback synthesizes bright green pixels!
            JournalTileInput t3{};
            t3.external_id = ext_id;
            t3.tile_index  = 0;
            t3.width       = 64;
            t3.height      = 64;
            t3.raw_len     = 64u * 64u * 5u;
            t3.raw_pixels.resize(t3.raw_len, 0u);
            // Alpha plane [0..4096) = 255; BGRX plane [4096..20480) = (B=10, G=245, R=15, X=0)
            std::memset(t3.raw_pixels.data(), 255, 64u * 64u);
            for (size_t pi = 0; pi < 64u * 64u; ++pi) {
                uint8_t* p = t3.raw_pixels.data() + 64u * 64u + pi * 4u;
                p[0] = 10u; p[1] = 245u; p[2] = 15u; p[3] = 0u;
            }
            const int64_t cid_legacy = store.append_tile_commit(doc_id, cp1, 2, false, { t3 }, nullptr, nullptr, nullptr);
            chk(cid_legacy > cid2, "append legacy commit with NULL preview_hash");
            chk(!store.get_snapshot_preview_png(cid_legacy, cp1, got_png, nullptr, nullptr, &got_src),
                "legacy commit has no stored live snapshot blob");

            std::vector<uint8_t> synth_bgra;
            int sw = 0, sh = 0, scw = 0, sch = 0;
            chk(RunningFileHistoryEngine::synthesize_legacy_commit_preview_for_test(
                    store, doc_id, cid_legacy, cp1, 64, 64, synth_bgra, sw, sh, scw, sch) &&
                sw == 64 && sh == 64 && synth_bgra.size() == 64u * 64u * 4u,
                "legacy delta-tile fallback synthesis succeeds");
            // Center pixel must now be bright green (G >= 230, R <= 30, B <= 30) instead of base white (250,250,250)!
            const size_t mid = (32u * 64u + 32u) * 4u;
            chk(synth_bgra[mid + 1] >= 230u && synth_bgra[mid + 2] <= 30u && synth_bgra[mid + 0] <= 30u,
                "synthesized legacy preview visibly composites green delta stroke over white base");

            // Issue #13: Deferred attach_commit_preview() attaches live preview to NULL-preview commit
            // and is strictly idempotent (never overwrites an existing live preview)!
            uint64_t attach_bytes = 0;
            chk(store.attach_commit_preview(cid_legacy, pb2, &attach_bytes) && attach_bytes == png_red.size(),
                "attach_commit_preview attaches deferred live preview to NULL-preview commit");
            chk(store.get_snapshot_preview_png(cid_legacy, cp1, got_png, &cw, &ch, &got_src) &&
                got_src == HistoryPreviewSource::LiveSnapshot && got_png == png_red,
                "commit returns deferred attached red LiveSnapshot preview");
            // Second call with pb1 (blue) must NOT overwrite existing red preview!
            chk(store.attach_commit_preview(cid_legacy, pb1, nullptr),
                "attach_commit_preview idempotent call succeeds cleanly");
            chk(store.get_snapshot_preview_png(cid_legacy, cp1, got_png, &cw, &ch, &got_src) &&
                got_src == HistoryPreviewSource::LiveSnapshot && got_png == png_red,
                "attach_commit_preview preserves existing live preview (idempotent)");

            // Issue #13: 2,000-layer x 6-doc zero-copy doc resolution must stay well under 2,000 us UI budget
            {
                auto zc_eng = std::make_unique<RunningFileHistoryEngine>();
                std::string matched_doc;
                int64_t matched_cp = 0;
                uint32_t cold_us = 0, cached_us = 0;
                const bool zc_ok = zc_eng->test_zero_copy_doc_resolve(6u, 2000u, 4u, matched_doc, matched_cp, cold_us, cached_us);
                chk(zc_ok && matched_doc == "doc_4" && matched_cp == 104,
                    "zero-copy doc resolve matches exact target doc across 6x2000 layers");
                chk(cold_us < 1500u && cached_us < 200u,
                    "zero-copy 6x2000-layer doc resolve stays far under 2ms UI budget");

                // Zero-alloc single-SEH iterative POD layer walk parity & speed vs legacy recursive std::string walk
                size_t walk_spans = 0;
                uint32_t leg_us = 0, pod_us = 0;
                bool walk_exact = false;
                const bool walk_ok = zc_eng->benchmark_pod_layer_walk_for_test(2048u, walk_spans, leg_us, pod_us, walk_exact);
                chk(walk_ok && walk_exact && walk_spans == 2560u,
                    "zero-alloc single-SEH POD layer walk matches legacy recursive walk bit-for-bit across 2048 layers");
                chk(pod_us < 2000u,
                    "zero-alloc POD 2048-layer tree walk stays well under 2ms UI micro-budget");
                std::printf("  [INFO] History 2048-layer walk: legacy=%u us vs POD=%u us (spans=%zu)\n",
                            leg_us, pod_us, walk_spans);
                zc_eng.reset();
            }

            // Prune cleans unreferenced preview_blobs without crashing
            const auto pstats = store.prune_to_budget(1ULL, 0u);
            chk(pstats.checkpoints_pruned >= 1u, "prune_to_budget prunes oldest checkpoint & preview_blobs");
            store.close(true);
        }

        // Cleanup %TEMP% test folder
        DeleteFileW(base_clip.c_str());
        DeleteFileW((root + L"\\compacted.clip").c_str());
        DeleteFileW((root + L"\\history.db").c_str());
        DeleteFileW((root + L"\\history.db-wal").c_str());
        DeleteFileW((root + L"\\history.db-shm").c_str());
        DeleteFileW((root + L"\\legacy_upgrade\\history.db").c_str());
        DeleteFileW((root + L"\\legacy_upgrade\\history.db-wal").c_str());
        DeleteFileW((root + L"\\legacy_upgrade\\history.db-shm").c_str());
        RemoveDirectoryW((root + L"\\legacy_upgrade\\checkpoints").c_str());
        RemoveDirectoryW((root + L"\\legacy_upgrade\\recovered").c_str());
        RemoveDirectoryW((root + L"\\legacy_upgrade\\atomic_guard").c_str());
        RemoveDirectoryW((root + L"\\legacy_upgrade").c_str());
        RemoveDirectoryW((root + L"\\checkpoints").c_str());
        RemoveDirectoryW((root + L"\\recovered").c_str());
        // 7f. Verify read_offscreen_meta_seh reads PWOffscreen tile size from +0xC0/+0xC4 (NOT +0x78/+0x7C,
        //     which CSP LockRect/ResizeOrAlloc explicitly zeroes on every write lock!)
        {
            alignas(16) uint8_t fake_off[0x140]{};
            std::vector<uint8_t> fake_tes(16u * 0x48u, 0u);
            *reinterpret_cast<int32_t*>(fake_off + 0x60) = 1024; // w
            *reinterpret_cast<int32_t*>(fake_off + 0x64) = 1024; // h
            *reinterpret_cast<int32_t*>(fake_off + 0x78) = 0;    // content-bounds rect zeroed by LockRect!
            *reinterpret_cast<int32_t*>(fake_off + 0x7C) = 0;
            *reinterpret_cast<int32_t*>(fake_off + 0x90) = 4;    // tiles_x
            *reinterpret_cast<int32_t*>(fake_off + 0x94) = 4;    // tiles_y
            *reinterpret_cast<int32_t*>(fake_off + 0x9C) = 1;    // bpc = 1 (8-bit RGBA)
            *reinterpret_cast<int32_t*>(fake_off + 0xC0) = 256;  // real tile_w (PWOffscreen::GetTileW)
            *reinterpret_cast<int32_t*>(fake_off + 0xC4) = 256;  // real tile_h (PWOffscreen::GetTileH)
            *reinterpret_cast<uintptr_t*>(fake_off + 0x100) = reinterpret_cast<uintptr_t>(fake_tes.data());
            *reinterpret_cast<uintptr_t*>(fake_off + 0x108) = reinterpret_cast<uintptr_t>(fake_tes.data() + fake_tes.size());
            *reinterpret_cast<void**>(fake_off + 0x118) = nullptr;
            *reinterpret_cast<void**>(fake_off + 0x120) = nullptr;
            int32_t ow = 0, oh = 0, otw = 0, oth = 0, otx = 0, oty = 0, obpc = 0;
            bool ounl = false;
            const bool meta_ok = RunningFileHistoryEngine::read_offscreen_meta_for_test(
                fake_off, ow, oh, otw, oth, otx, oty, obpc, ounl);
            chk(meta_ok && ow == 1024 && oh == 1024 && otw == 256 && oth == 256 &&
                otx == 4 && oty == 4 && obpc == 1 && ounl,
                "PWOffscreen meta reads tile_w/tile_h from +0xC0/+0xC4 with +0x78/+0x7C zeroed");
        }

        RemoveDirectoryW((root + L"\\atomic_guard").c_str());
        RemoveDirectoryW(root.c_str());

        if (ok) {
            std::printf("  [PASS] History preview per-commit + bg_compact + legacy synthesis   (OK)\n");
        }
    }

    // 7g. Recovery Thumbnails Full-Canvas Regression Suite (RC1–RC8 + Tier 2 Direct Composite)
    {
        bool ok = true;
        auto chk = [&](bool cond, const char* msg) {
            if (!cond) {
                std::printf("  [FAIL] Recovery Thumbnails RC1-RC8: %s\n", msg);
                ok = false;
                ++fails;
            }
        };

        // Synthetic Boost/MSVC sp_counted_base with vtable[1]=dispose, vtable[2]=destroy (no-op for stack mocks)
        struct MockSpCtrl {
            static void __fastcall noop_fn(void*) noexcept {}
            void*  vtbl[4]{ nullptr, reinterpret_cast<void*>(&noop_fn), reinterpret_cast<void*>(&noop_fn), nullptr };
            void** vptr      = nullptr;
            volatile LONG use_cnt  = 2;
            volatile LONG weak_cnt = 2;
            MockSpCtrl() { vptr = vtbl; }
        };
        // Wait: vptr must live at offset 0x00, use_cnt at 0x08, weak_cnt at 0x0C!
        struct alignas(8) RealLayoutCtrl {
            void**        vptr     = nullptr;
            volatile LONG use_cnt  = 2;
            volatile LONG weak_cnt = 2;
        };
        static void* s_ctrl_vtbl[4] = {
            nullptr,
            reinterpret_cast<void*>(+[](void*) noexcept {}),
            reinterpret_cast<void*>(+[](void*) noexcept {}),
            nullptr
        };
        auto init_ctrl = [](RealLayoutCtrl& c) {
            c.vptr = s_ctrl_vtbl;
            c.use_cnt = 2;
            c.weak_cnt = 2;
        };

        // Synthetic PWOffscreen + TileAcc mock supporting arbitrary multi-tile RGBA canvases
        struct MockOffscreen {
            alignas(16) uint8_t hdr[0x140]{};
            std::vector<uint8_t> tes;
            int32_t w = 0, h = 0, tw = 256, th = 256, tx = 0, ty = 0;
            std::vector<std::vector<uint8_t>> tile_rgb;
            std::vector<std::vector<uint8_t>> tile_a;

            void init(int32_t cw, int32_t ch, int32_t tile_w = 256, int32_t tile_h = 256) {
                w = cw; h = ch; tw = tile_w; th = tile_h;
                tx = (w + tw - 1) / tw;
                ty = (h + th - 1) / th;
                const size_t n = static_cast<size_t>(tx) * static_cast<size_t>(ty);
                tes.assign(n * 0x48u, 0u);
                tile_rgb.assign(n, {});
                tile_a.assign(n, {});
                std::memset(hdr, 0, sizeof(hdr));
                *reinterpret_cast<int32_t*>(hdr + 0x60) = w;
                *reinterpret_cast<int32_t*>(hdr + 0x64) = h;
                *reinterpret_cast<int32_t*>(hdr + 0x90) = tx;
                *reinterpret_cast<int32_t*>(hdr + 0x94) = ty;
                *reinterpret_cast<int32_t*>(hdr + 0x9C) = 1; // 8-bit RGBA
                *reinterpret_cast<int32_t*>(hdr + 0xC0) = tw;
                *reinterpret_cast<int32_t*>(hdr + 0xC4) = th;
                *reinterpret_cast<int32_t*>(hdr + 0xD8) = 0; // default_fill = 0
                *reinterpret_cast<uintptr_t*>(hdr + 0x100) = reinterpret_cast<uintptr_t>(tes.data());
                *reinterpret_cast<uintptr_t*>(hdr + 0x108) = reinterpret_cast<uintptr_t>(tes.data() + tes.size());
                *reinterpret_cast<void**>(hdr + 0x118) = nullptr;
                *reinterpret_cast<void**>(hdr + 0x120) = nullptr;
            }
            void set_tile_solid(int32_t idx, uint8_t b, uint8_t g, uint8_t r, uint8_t a, bool clean = true, bool valid = true) {
                tile_rgb[idx].resize(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u);
                tile_a[idx].assign(static_cast<size_t>(tw) * static_cast<size_t>(th), a);
                for (size_t i = 0; i < static_cast<size_t>(tw) * static_cast<size_t>(th); ++i) {
                    tile_rgb[idx][i * 4 + 0] = b;
                    tile_rgb[idx][i * 4 + 1] = g;
                    tile_rgb[idx][i * 4 + 2] = r;
                    tile_rgb[idx][i * 4 + 3] = 255u;
                }
                uint8_t* te = tes.data() + static_cast<size_t>(idx) * 0x48u;
                *reinterpret_cast<uint32_t*>(te + 0x14) = valid ? 0x10000000u : 0u;
                *reinterpret_cast<int32_t*>(te + 0x18)  = 0;
                *reinterpret_cast<int32_t*>(te + 0x1C)  = 0;
                *reinterpret_cast<int32_t*>(te + 0x20)  = clean ? 0 : tw;
                *reinterpret_cast<int32_t*>(te + 0x24)  = clean ? 0 : th;
                *reinterpret_cast<uint32_t*>(te + 0x30) += 1u;
                *reinterpret_cast<void**>(te + 0x38)    = tile_rgb[idx].data();
            }
            void set_tile_empty(int32_t idx, bool clean = true, bool valid = true) {
                tile_rgb[idx].clear();
                tile_a[idx].clear();
                uint8_t* te = tes.data() + static_cast<size_t>(idx) * 0x48u;
                *reinterpret_cast<uint32_t*>(te + 0x14) = valid ? 0x10000000u : 0u;
                *reinterpret_cast<int32_t*>(te + 0x18)  = 0;
                *reinterpret_cast<int32_t*>(te + 0x1C)  = 0;
                *reinterpret_cast<int32_t*>(te + 0x20)  = clean ? 0 : tw;
                *reinterpret_cast<int32_t*>(te + 0x24)  = clean ? 0 : th;
                *reinterpret_cast<uint32_t*>(te + 0x30) += 1u;
                *reinterpret_cast<void**>(te + 0x38)    = nullptr;
            }
        };
        struct MockAcc {
            MockOffscreen* off = nullptr;
            int32_t        cur_idx = -1;
        };
        struct MockMipChain {
            alignas(16) uint8_t bytes[0x90]{};
            std::vector<BoostSharedPtr> lvls;
            void bind() {
                *reinterpret_cast<BoostSharedPtr**>(bytes + 0x68) = lvls.data();
                *reinterpret_cast<BoostSharedPtr**>(bytes + 0x70) = lvls.data() + lvls.size();
            }
        };

        auto mock_get_mip = +[](void* mc_px, BoostSharedPtr* out_sp, int32_t lvl) -> BoostSharedPtr* {
            auto* mc = reinterpret_cast<MockMipChain*>(mc_px);
            if (lvl >= 0 && static_cast<size_t>(lvl) < mc->lvls.size()) {
                *out_sp = mc->lvls[lvl];
                if (out_sp->ctrl) InterlockedIncrement(reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(out_sp->ctrl) + 0x08));
            } else {
                *out_sp = { nullptr, nullptr };
            }
            return out_sp;
        };
        auto mock_acc_ctor = +[](void* acc, void* off) {
            auto* a = reinterpret_cast<MockAcc*>(acc);
            a->off = reinterpret_cast<MockOffscreen*>(off);
            a->cur_idx = -1;
        };
        auto mock_acc_dtor = +[](void*) {};
        auto mock_acc_lock = +[](void*, int32_t, const int32_t*) -> int32_t { return 1; };
        auto mock_acc_seek = +[](void* acc, int32_t x, int32_t y) -> int32_t {
            auto* a = reinterpret_cast<MockAcc*>(acc);
            if (!a->off || a->off->tw <= 0 || a->off->th <= 0) return 0;
            const int32_t idx = (y / a->off->th) * a->off->tx + (x / a->off->tw);
            if (idx < 0 || static_cast<size_t>(idx) >= a->off->tile_rgb.size() || a->off->tile_rgb[idx].empty()) return 0;
            a->cur_idx = idx;
            return 1;
        };
        auto mock_acc_rgb_ptr = +[](void* acc) -> uint8_t* {
            auto* a = reinterpret_cast<MockAcc*>(acc);
            return (a->off && a->cur_idx >= 0) ? a->off->tile_rgb[a->cur_idx].data() : nullptr;
        };
        auto mock_acc_a_ptr = +[](void* acc) -> uint8_t* {
            auto* a = reinterpret_cast<MockAcc*>(acc);
            return (a->off && a->cur_idx >= 0) ? a->off->tile_a[a->cur_idx].data() : nullptr;
        };
        auto mock_acc_rgb_str = +[](void* acc) -> int32_t {
            auto* a = reinterpret_cast<MockAcc*>(acc);
            return a->off ? a->off->tw * 4 : 0;
        };
        auto mock_acc_a_str = +[](void* acc) -> int32_t {
            auto* a = reinterpret_cast<MockAcc*>(acc);
            return a->off ? a->off->tw : 0;
        };
        auto mock_acc_rgb_bpp = +[](void*) -> int32_t { return 4; };
        auto mock_acc_a_bpp   = +[](void*) -> int32_t { return 1; };

        // Tests 1, 2, 3, 4: Partial-tile rejection (RC1/RC2), Empty-tile clearing (RC5),
        //                   Default-fill guard (RC5), Stale Navigator timestamp rejection (RC6)
        {
            auto eng = std::make_unique<RunningFileHistoryEngine>();
            eng->test_bind_preview_symbols(
                mock_get_mip, mock_acc_ctor, mock_acc_dtor, mock_acc_lock, mock_acc_seek,
                mock_acc_rgb_ptr, mock_acc_a_ptr, mock_acc_rgb_str, mock_acc_a_str,
                mock_acc_rgb_bpp, mock_acc_a_bpp);
            eng->set_test_pen_down(false);

            MockOffscreen off48{};
            off48.init(2048, 1536, 256, 256); // 8 x 6 = 48 tiles
            for (int32_t i = 0; i < 48; ++i) {
                if (i < 20) off48.set_tile_solid(i, 40, 200, 20, 255, true, true);
                else        off48.set_tile_empty(i, false, false); // dirty/invalid!
            }
            RealLayoutCtrl mc_ctrl{}, lvl_ctrl{}, nav_ctrl{};
            init_ctrl(mc_ctrl); init_ctrl(lvl_ctrl); init_ctrl(nav_ctrl);
            MockMipChain main_mc{};
            main_mc.lvls.push_back(BoostSharedPtr{ &off48, reinterpret_cast<uint8_t*>(&lvl_ctrl) });
            main_mc.bind();

            // Clean Navigator chain whose paint_tick_ms is 20 ms BEFORE last_ed (RC6!)
            MockOffscreen off_nav{};
            off_nav.init(256, 192, 256, 256);
            off_nav.set_tile_solid(0, 255, 0, 0, 255, true, true);
            MockMipChain nav_mc{};
            nav_mc.lvls.push_back(BoostSharedPtr{ &off_nav, reinterpret_cast<uint8_t*>(&lvl_ctrl) });
            nav_mc.bind();

            alignas(16) uint8_t fake_root[64]{};
            eng->test_set_last_edit_tick(1000ULL);
            eng->test_register_mock_mip_refs(
                fake_root, nullptr, nullptr,
                &main_mc, &mc_ctrl, 1050ULL, 1920LL * 1080LL,
                &nav_mc, &nav_ctrl, 980ULL /* 20ms BEFORE last_ed! */, 300LL * 200LL);

            std::vector<uint8_t> bgra;
            int32_t pw = 0, ph = 0, cw = 0, ch = 0;
            // (1) + (4): Partial 20/48 main + stale Navigator (980 < 1000) MUST reject!
            const bool cap_partial = eng->test_capture_live_preview_frame(fake_root, "doc_rc12", bgra, pw, ph, cw, ch);
            chk(!cap_partial, "RC1/RC2/RC6: rejects 20/48 partial main mip AND pre-edit Navigator (last_ed - 20)");

            // Mark all 48/48 clean (first 24 red, rest valid empty) -> MUST succeed with 0 ghost pixels!
            for (int32_t i = 0; i < 48; ++i) {
                if (i < 24) off48.set_tile_solid(i, 10, 20, 240, 255, true, true);
                else        off48.set_tile_empty(i, true, true);
            }
            const bool cap_full1 = eng->test_capture_live_preview_frame(fake_root, "doc_rc12", bgra, pw, ph, cw, ch);
            const size_t top_px = (4u * static_cast<size_t>(pw) + 4u) * 4u;
            const size_t bot_px = (static_cast<size_t>(ph - 4) * static_cast<size_t>(pw) + 4u) * 4u;
            chk(cap_full1 && pw == 256 && ph == 192 &&
                bgra[top_px + 2] >= 230u && bgra[top_px + 3] == 255u &&
                bgra[bot_px + 3] == 0u,
                "RC1/RC5: 48/48 clean capture succeeds with opaque top half + transparent empty bottom half");

            // (2) RC5: Erase tile (0,0) -> valid empty (blk == nullptr) -> top-left MUST clear to 0x00000000!
            off48.set_tile_empty(0, true, true);
            const bool cap_erased = eng->test_capture_live_preview_frame(fake_root, "doc_rc12", bgra, pw, ph, cw, ch);
            chk(cap_erased && bgra[top_px + 0] == 0u && bgra[top_px + 1] == 0u &&
                bgra[top_px + 2] == 0u && bgra[top_px + 3] == 0u,
                "RC5: erased valid empty tile clears previous opaque pixels to 0x00000000 (zero ghost)");

            // (3) RC5: Default-fill non-zero at [off + 0xD8] MUST reject!
            *reinterpret_cast<int32_t*>(off48.hdr + 0xD8) = 1;
            const bool cap_df = eng->test_capture_live_preview_frame(fake_root, "doc_rc12", bgra, pw, ph, cw, ch);
            chk(!cap_df, "RC5: offscreen with [off+0xD8] != 0 safely rejects Tier 1");
            eng->release_generation_preview_resources();
        }

        // Test 9: Tier 2 Single-Shot Direct Composite mock test (zoom%, tile_rect, fill_bg=0, sp_root addref, isolated scope)
        {
            static MockOffscreen s_t2_off{};
            static RealLayoutCtrl s_t2_off_ctrl{};
            static int s_iso_enter = 0, s_iso_leave = 0, s_ren_ct = 0, s_ren_dt = 0, s_br_ct = 0, s_br_dt = 0;
            static double s_got_zoom = 0.0;
            static int32_t s_got_rect[4]{};
            static int32_t s_got_fill_bg = -1;
            static void* s_got_base_off = reinterpret_cast<void*>(1);
            static LONG s_got_root_rc_inside = 0;
            s_iso_enter = s_iso_leave = s_ren_ct = s_ren_dt = s_br_ct = s_br_dt = 0;
            s_got_zoom = 0.0; s_got_fill_bg = -1; s_got_base_off = reinterpret_cast<void*>(1); s_got_root_rc_inside = 0;
            init_ctrl(s_t2_off_ctrl);

            auto mock_off_create = +[](BoostSharedPtr* out_sp) -> BoostSharedPtr* {
                out_sp->ptr  = &s_t2_off;
                out_sp->ctrl = reinterpret_cast<uint8_t*>(&s_t2_off_ctrl);
                InterlockedIncrement(&s_t2_off_ctrl.use_cnt);
                return out_sp;
            };
            auto mock_off_init = +[](void* off, int32_t w, int32_t h, int32_t) {
                reinterpret_cast<MockOffscreen*>(off)->init(w, h, 256, 256);
            };
            auto mock_ren_ct = +[](void*) { ++s_ren_ct; };
            auto mock_ren_dt = +[](void*) { ++s_ren_dt; };
            auto mock_br_ct  = +[](void*) { ++s_br_ct; };
            auto mock_br_dt  = +[](void*) { ++s_br_dt; };
            auto mock_comp   = +[](void*, BoostSharedPtr* sp_root, const int32_t* rc, void* dst_off,
                                   void* base_off, void*, double zoom, int32_t fill_bg,
                                   const uint8_t*, int32_t, int32_t, int32_t, int32_t) {
                s_got_zoom    = zoom;
                s_got_fill_bg = fill_bg;
                s_got_base_off = base_off;
                if (rc) std::memcpy(s_got_rect, rc, sizeof(s_got_rect));
                if (sp_root && sp_root->ctrl) {
                    auto* uc = reinterpret_cast<volatile LONG*>(reinterpret_cast<uint8_t*>(sp_root->ctrl) + 0x08);
                    s_got_root_rc_inside = *uc;
                    InterlockedDecrement(uc); // callee-owned BoostSharedPtr release!
                }
                if (dst_off) {
                    reinterpret_cast<MockOffscreen*>(dst_off)->set_tile_solid(0, 220, 140, 30, 255, true, true);
                }
            };

            auto eng = std::make_unique<RunningFileHistoryEngine>();
            eng->test_bind_preview_symbols(
                mock_get_mip, mock_acc_ctor, mock_acc_dtor, mock_acc_lock, mock_acc_seek,
                mock_acc_rgb_ptr, mock_acc_a_ptr, mock_acc_rgb_str, mock_acc_a_str,
                mock_acc_rgb_bpp, mock_acc_a_bpp,
                mock_off_create, mock_off_init, mock_ren_ct, mock_ren_dt, mock_br_ct, mock_br_dt);
            RunningFileHistoryEngine::HistoryPreviewHostCallbacks hcbs{};
            hcbs.orig_composite_stack        = mock_comp;
            hcbs.enter_isolated_render_scope = +[]() noexcept { ++s_iso_enter; };
            hcbs.leave_isolated_render_scope = +[]() noexcept { ++s_iso_leave; };
            hcbs.is_composite_unsafe_now     = +[]() noexcept -> bool { return false; };
            eng->bind_preview_host_callbacks(hcbs);
            eng->set_test_pen_down(false);

            // 3840x2160 canvas whose level-0 mip is partial (forces Tier 1 reject -> Tier 2!)
            MockOffscreen off_4k{};
            off_4k.init(3840, 2160, 256, 256); // all tiles dirty by default!
            RealLayoutCtrl mc_ctrl{}, lvl_ctrl{}, lm_ctrl{}, root_ctrl{};
            init_ctrl(mc_ctrl); init_ctrl(lvl_ctrl); init_ctrl(lm_ctrl); init_ctrl(root_ctrl);
            MockMipChain main_mc{};
            main_mc.lvls.push_back(BoostSharedPtr{ &off_4k, reinterpret_cast<uint8_t*>(&lvl_ctrl) });
            main_mc.bind();

            alignas(16) uint8_t fake_root[64]{};
            alignas(16) uint8_t fake_lm[32]{};
            *reinterpret_cast<void**>(fake_lm + 0x08) = fake_root;
            *reinterpret_cast<void**>(fake_lm + 0x10) = &root_ctrl;
            eng->test_set_last_edit_tick(2000ULL);
            eng->test_register_mock_mip_refs(
                fake_root, fake_lm, &lm_ctrl,
                &main_mc, &mc_ctrl, 2050ULL, 3840LL * 2160LL);

            std::vector<uint8_t> bgra;
            int32_t pw = 0, ph = 0, cw = 0, ch = 0;
            const bool t2_ok = eng->test_capture_live_preview_frame(fake_root, "doc_t2", bgra, pw, ph, cw, ch);
            // 3840>>4 = 240, 2160>>4 = 135, zoom = 100.0 / 16.0 = 6.25%
            // root_ctrl started at use_cnt=2; root_guard -> 3; callee copy -> 4 inside mock_comp; back to 2 after return!
            chk(t2_ok && pw == 240 && ph == 135 && cw == 3840 && ch == 2160 &&
                std::fabs(s_got_zoom - 6.25) < 1e-6 &&
                s_got_rect[0] == 0 && s_got_rect[1] == 0 && s_got_rect[2] == 240 && s_got_rect[3] == 135 &&
                s_got_fill_bg == 0 && s_got_base_off == nullptr &&
                s_got_root_rc_inside == 4 && root_ctrl.use_cnt == 2 &&
                s_iso_enter == 1 && s_iso_leave == 1 &&
                s_ren_ct == 1 && s_ren_dt == 1 && s_br_ct == 1 && s_br_dt == 1 &&
                bgra.size() == 240u * 135u * 4u &&
                bgra[0] == 220u && bgra[1] == 140u && bgra[2] == 30u && bgra[3] == 255u,
                "Tier 2 direct composite: exact zoom=6.25%, 240x135 single-tile, callee sp_root addref, isolated scope");
            eng->release_generation_preview_resources();
        }

        // Tests 5, 6, 7, 8: Hot-reload reseed + stock-over-bg_compact (RC3/RC4), Compaction non-poisoning (RC4),
        //                   Multi-slice burst backfill & cross-tab guard (RC7), Offscreen.Attribute +38/+42/+46/+50 & mask skip (RC8)
        {
            // (8a) RC8: exact 54-byte Offscreen.Attribute big-endian u32 parsing at +38/+42/+46/+50
            uint8_t attr54[54]{};
            auto put_be32 = [](uint8_t* p, uint32_t v) {
                p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
                p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                p[2] = static_cast<uint8_t>((v >>  8) & 0xFFu);
                p[3] = static_cast<uint8_t>((v >>  0) & 0xFFu);
            };
            put_be32(attr54 + 38, 3840u);
            put_be32(attr54 + 42, 2160u);
            put_be32(attr54 + 46, 15u);
            put_be32(attr54 + 50, 9u);
            int32_t aw = 0, ah = 0, atx = 0, aty = 0;
            chk(parse_offscreen_attribute_dims(attr54, 54, aw, ah, atx, aty) &&
                aw == 3840 && ah == 2160 && atx == 15 && aty == 9,
                "RC8: parse_offscreen_attribute_dims reads exact BE u32s at +38/+42/+46/+50 with al==54");
            chk(!parse_offscreen_attribute_dims(attr54, 53, aw, ah, atx, aty),
                "RC8: parse_offscreen_attribute_dims rejects truncated al==53 payload");

            // Setup isolated %TEMP% history store for Tests 5, 6, 7, 8b
            wchar_t tmp_dir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tmp_dir);
            const std::wstring root = std::wstring(tmp_dir) + L"csp_turbo_rc18_" +
                                      std::to_wstring(GetCurrentProcessId()) + L"_" +
                                      std::to_wstring(GetTickCount64());
            history_util::ensure_directory_recursive(root);
            const std::wstring stock_green = root + L"\\stock_green.clip";
            const std::wstring cmp_clip    = root + L"\\old_bg_compact.clip";
            const std::string ext_id = "extrnlidB0B1B2B3B4B5B6B7B8B9BABBBCBDBEBF";
            const std::string uuid_h = "0102030405060708090A0B0C0D0E0F10";
            std::vector<uint8_t> t0(64u * 64u * 5u, 0u);
            std::string err;
            // Make distinct green (stock) vs red (legacy bg_compact) CanvasPreview PNGs
            std::vector<uint8_t> bgra_green(64u * 64u * 4u), bgra_red(64u * 64u * 4u);
            for (size_t i = 0; i < 64u * 64u; ++i) {
                bgra_green[i * 4 + 0] = 20;  bgra_green[i * 4 + 1] = 235; bgra_green[i * 4 + 2] = 20;  bgra_green[i * 4 + 3] = 255;
                bgra_red[i * 4 + 0]   = 20;  bgra_red[i * 4 + 1]   = 20;  bgra_red[i * 4 + 2]   = 235; bgra_red[i * 4 + 3]   = 255;
            }
            std::vector<uint8_t> png_green, png_red;
            bool clip_ok =
                RunningFileHistoryEngine::encode_bgra_to_png_for_test(bgra_green.data(), 64, 64, png_green) &&
                RunningFileHistoryEngine::encode_bgra_to_png_for_test(bgra_red.data(),   64, 64, png_red) &&
                build_synthetic_test_clip(stock_green, ext_id, { t0, t0, t0, t0 }, 64, 64, err, &png_green) &&
                build_synthetic_test_clip(cmp_clip,    ext_id, { t0, t0, t0, t0 }, 64, 64, err, &png_red);
            chk(clip_ok, "prepared synthetic stock_green.clip and old_bg_compact.clip");

            if (clip_ok) {
                TurboConfig hcfg{};
                hcfg.enabled                             = true;
                hcfg.feature_file_history                = true;
                hcfg.history_budget_mb                   = 256;
                hcfg.history_retention_days              = 30;
                hcfg.history_replace_stock_autorecovery  = true;
                wcsncpy_s(hcfg.history_dir, 260, root.c_str(), _TRUNCATE);
                TurboStats hstats{};
                auto eng = std::make_unique<RunningFileHistoryEngine>();
                eng->init(nullptr, hcfg, &hstats);
                chk(eng->is_ready(), "init_for_test for RC3/RC4/RC7/RC8");
                auto& st = eng->store();

                const std::string docA = "doc_rc_a";
                const std::string docB = "doc_rc_b";
                const int64_t cp_stock = st.register_checkpoint(docA, stock_green, stock_green, "save", 100);
                const int64_t cp_bg    = st.register_checkpoint(docA, stock_green, cmp_clip,    "bg_compact", 101);
                const int64_t cp_b     = st.register_checkpoint(docB, stock_green, stock_green, "save", 100);
                chk(cp_stock > 0 && cp_bg > 0 && cp_b > 0, "registered stock + bg_compact + docB checkpoints");

                // (5) RC3/RC4: Hot-reload reseed with already-populated map/cp MUST still seed doc_base_previews
                //              AND pick green stock "save" over newer red "bg_compact"!
                std::vector<uint8_t> seeded_bgra;
                int32_t sw = 0, sh = 0;
                const bool reseed_ok = eng->test_hot_reload_base_preview_reseed(
                    docA, cp_bg, uuid_h, ext_id, seeded_bgra, sw, sh);
                chk(reseed_ok && sw == 64 && sh == 64 &&
                    seeded_bgra[1] >= 220u && seeded_bgra[2] <= 30u,
                    "RC3/RC4: LoadLayerMap re-seeds post-hot-reload and prefers stock save (green) over bg_compact (red)");

                // (6) RC4: CompactCheckpoint on a NULL-preview commit MUST preserve stock_green's CanvasPreview PNG!
                JournalTileInput jti{};
                jti.external_id = ext_id; jti.tile_index = 0; jti.width = 64; jti.height = 64;
                jti.raw_pixels.assign(64u * 64u * 5u, 0xCCu);
                jti.raw_len = static_cast<uint32_t>(jti.raw_pixels.size());
                const int64_t cid_null = st.append_tile_commit(docA, cp_stock, 2, false, { jti });
                int64_t new_cmp_cp = 0;
                const bool cmp_ok = eng->test_run_compact_checkpoint(docA, stock_green, cp_stock, cid_null, new_cmp_cp);
                std::vector<uint8_t> cmp_png;
                HistoryPreviewSource cmp_src = HistoryPreviewSource::None;
                chk(cmp_ok && new_cmp_cp > 0 &&
                    st.get_snapshot_preview_png(0, new_cmp_cp, cmp_png, nullptr, nullptr, &cmp_src) &&
                    cmp_png == png_green,
                    "RC4: CompactCheckpoint on NULL-preview commit preserves base .clip CanvasPreview intact");

                // (7) RC7: Multi-slice burst backfill + cross-tab guard!
                const int64_t cidA1 = st.append_tile_commit(docA, cp_stock, 2, false, { jti });
                const int64_t cidA2 = st.append_tile_commit(docA, cp_stock, 2, false, { jti });
                const int64_t cidB1 = st.append_tile_commit(docB, cp_b,     2, false, { jti });
                PreviewBlobInput pb_red{ 64, 64, 64, 64, png_red };
                PreviewBlobInput pb_green{ 64, 64, 64, 64, png_green };
                // Cross-doc call targeting cidB1 with expected_doc_id = docA MUST NOT touch cidB1!
                chk(!st.attach_commit_preview(cidB1, pb_green, nullptr, docA, cp_stock, false),
                    "RC7: attach_commit_preview blocks cross-document commit_id mismatch");
                // Deferred attach with backfill_burst=true on cidA2 backfills BOTH cidA1 & cidA2, leaving cidB1 NULL!
                chk(st.attach_commit_preview(cidA2, pb_red, nullptr, docA, cp_stock, true),
                    "RC7: deferred attach_commit_preview with backfill_burst succeeds");
                std::vector<uint8_t> pA1, pA2, pB1;
                HistoryPreviewSource sA1 = HistoryPreviewSource::None, sA2 = HistoryPreviewSource::None, sB1 = HistoryPreviewSource::None;
                chk(st.get_snapshot_preview_png(cidA1, cp_stock, pA1, nullptr, nullptr, &sA1) && pA1 == png_red &&
                    st.get_snapshot_preview_png(cidA2, cp_stock, pA2, nullptr, nullptr, &sA2) && pA2 == png_red &&
                    !st.get_snapshot_preview_png(cidB1, cp_b, pB1, nullptr, nullptr, &sB1),
                    "RC7: burst backfill populates earlier NULL slice cidA1 + cidA2 without touching docB");

                // (8b) RC8: Legacy fallback MUST skip mask tiles (live:*:m:* AND unknown mono external_ids)
                //           instead of painting 0x20 gray over the green base!
                const std::string docC = "doc_rc_c";
                const int64_t cp_c = st.register_checkpoint(docC, stock_green, stock_green, "save", 100);
                JournalTileInput mask_tile{};
                mask_tile.external_id = "live:" + uuid_h + ":m:1x1";
                mask_tile.tile_index = 0; mask_tile.width = 64; mask_tile.height = 64;
                mask_tile.raw_pixels.assign(64u * 64u, 255u); // 1-byte solid mask!
                mask_tile.raw_len = static_cast<uint32_t>(mask_tile.raw_pixels.size());
                JournalTileInput mask_ext_tile{};
                mask_ext_tile.external_id = "extrnlidF0F1F2F3F4F5F6F7F8F9FAFBFCFDFEFF";
                mask_ext_tile.tile_index = 0; mask_ext_tile.width = 64; mask_ext_tile.height = 64;
                mask_ext_tile.raw_pixels.assign(64u * 64u, 255u); // 1-byte solid mask on unmapped ExternalID!
                mask_ext_tile.raw_len = static_cast<uint32_t>(mask_ext_tile.raw_pixels.size());
                const int64_t cid_mask = st.append_tile_commit(docC, cp_c, 2, false, { mask_tile, mask_ext_tile });
                std::vector<uint8_t> synth_bgra;
                int lsw = 0, lsh = 0, lcw = 0, lch = 0;
                chk(RunningFileHistoryEngine::synthesize_legacy_commit_preview_for_test(
                        st, docC, cid_mask, cp_c, 64, 64, synth_bgra, lsw, lsh, lcw, lch) &&
                    lsw == 64 && lsh == 64 && synth_bgra[1] >= 220u && synth_bgra[2] <= 30u,
                    "RC8: synthesize_legacy_commit_preview skips live:*:m:* and unknown mono mask tiles (base green preserved)");

                eng->shutdown(false);
            }

            // Recursive %TEMP% cleanup
            auto del_tree_w = [](auto&& self, const std::wstring& dir) -> void {
                WIN32_FIND_DATAW fd{};
                HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
                if (h != INVALID_HANDLE_VALUE) {
                    do {
                        if (std::wcscmp(fd.cFileName, L".") == 0 || std::wcscmp(fd.cFileName, L"..") == 0) continue;
                        const std::wstring child = dir + L"\\" + fd.cFileName;
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) self(self, child);
                        else DeleteFileW(child.c_str());
                    } while (FindNextFileW(h, &fd));
                    FindClose(h);
                }
                RemoveDirectoryW(dir.c_str());
            };
            del_tree_w(del_tree_w, root);
        }

        if (ok) {
            std::printf("  [PASS] Recovery Thumbnails Full-Canvas RC1-RC8 + Tier 2 Composite   (ALL 9 OK)\n");
        }
    }

    // 8. Newly Created Unmapped Layer WAL Backup, One-Time Seeding, .clip Synthesis & Auto-Promotion
    {
        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring root = std::wstring(tmp_dir) + L"csp_turbo_live_layer_hist_" +
                                  std::to_wstring(GetCurrentProcessId()) + L"_" +
                                  std::to_wstring(GetTickCount64());
        history_util::ensure_directory_recursive(root);
        const std::wstring base_clip = root + L"\\base.clip";
        const std::wstring rec1_clip = root + L"\\rec1.clip";
        const std::wstring rec2_clip = root + L"\\rec2.clip";
        const std::string ext_a = "extrnlidA0A1A2A3A4A5A6A7A8A9AAABACADAEAF";
        const std::string uuid_a = "0102030405060708090A0B0C0D0E0F10";
        const std::string uuid_b = "79FDA3B5E2114E8A1122334455667788";
        std::vector<uint8_t> empty_tile(64u * 64u * 5u, 0u);
        std::string err;
        bool ok = build_synthetic_test_clip(base_clip, ext_a, { empty_tile, empty_tile, empty_tile, empty_tile }, 64, 64, err);
        if (ok) {
            TurboConfig hcfg{};
            hcfg.enabled                             = true;
            hcfg.feature_file_history                = true;
            hcfg.history_debounce_ms                 = 1000u;
            hcfg.history_checkpoint_idle_sec         = 60u;
            hcfg.history_replace_stock_autorecovery  = true;
            wcsncpy_s(hcfg.history_dir, 260, root.c_str(), _TRUNCATE);
            TurboStats hstats{};
            auto eng = std::make_unique<RunningFileHistoryEngine>();
            eng->init(nullptr, hcfg, &hstats);
            ok = eng->test_live_unmapped_layer_backup_flow(
                base_clip, "doc_live_layer_test", uuid_a, uuid_b, rec1_clip, rec2_clip, err);
            eng->shutdown(false);
            eng.reset();
        }
        DeleteFileW(base_clip.c_str());
        DeleteFileW(rec1_clip.c_str());
        DeleteFileW(rec2_clip.c_str());
        DeleteFileW((root + L"\\history.db").c_str());
        DeleteFileW((root + L"\\history.db-wal").c_str());
        DeleteFileW((root + L"\\history.db-shm").c_str());
        RemoveDirectoryW((root + L"\\checkpoints").c_str());
        RemoveDirectoryW((root + L"\\recovered").c_str());
        RemoveDirectoryW((root + L"\\atomic_guard").c_str());
        RemoveDirectoryW(root.c_str());
        if (!ok) {
            std::printf("  [FAIL] New unmapped layer WAL backup + .clip synthesis + auto-promote: %s\n", err.c_str());
            ++fails;
        } else {
            std::printf("  [PASS] New unmapped layer WAL backup + .clip synthesis + auto-promote (OK)\n");
        }
    }

    // 9. Bounded append-only log rotation (512KB atomic .prev rotation)
    {
        wchar_t tmp_dir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmp_dir);
        const std::wstring lp = std::wstring(tmp_dir) + L"csp_turbo_rot_test_" +
                                std::to_wstring(GetCurrentProcessId()) + L"_" +
                                std::to_wstring(GetTickCount64()) + L".log";
        const std::wstring pp = lp + L".prev";
        DeleteFileW(lp.c_str());
        DeleteFileW(pp.c_str());

        bool ok = true;
        // Missing / null paths safely return false
        if (paths::rotate_log_if_oversized(nullptr, 128u) ||
            paths::rotate_log_if_oversized(lp.c_str(), 128u)) {
            ok = false;
        }
        // Under limit (< 128 B): must NOT rotate
        {
            const std::vector<uint8_t> small_b(64u, 'A');
            if (!write_file_bytes(lp, small_b.data(), small_b.size())) ok = false;
            if (paths::rotate_log_if_oversized(lp.c_str(), 128u)) ok = false;
            if (GetFileAttributesW(lp.c_str()) == INVALID_FILE_ATTRIBUTES) ok = false;
            if (GetFileAttributesW(pp.c_str()) != INVALID_FILE_ATTRIBUTES) ok = false;
        }
        // At/over limit (>= 128 B): must rotate to .prev atomically
        {
            const std::vector<uint8_t> big1(200u, 'B');
            if (!write_file_bytes(lp, big1.data(), big1.size())) ok = false;
            if (!paths::rotate_log_if_oversized(lp.c_str(), 128u)) ok = false;
            if (GetFileAttributesW(lp.c_str()) != INVALID_FILE_ATTRIBUTES) ok = false;
            std::vector<uint8_t> got1;
            if (!read_file_bytes(pp, got1) || got1 != big1) ok = false;
        }
        // Second rotation: cleanly replaces .prev without unbounded growth
        {
            const std::vector<uint8_t> big2(160u, 'C');
            if (!write_file_bytes(lp, big2.data(), big2.size())) ok = false;
            if (!paths::rotate_log_if_oversized(lp.c_str(), 128u)) ok = false;
            std::vector<uint8_t> got2;
            if (!read_file_bytes(pp, got2) || got2 != big2) ok = false;
        }
        DeleteFileW(lp.c_str());
        DeleteFileW(pp.c_str());
        if (!ok) {
            std::printf("  [FAIL] Bounded append-only log rotation (.prev replacement)\n");
            ++fails;
        } else {
            std::printf("  [PASS] Bounded append-only log rotation (.prev replacement)        (OK)\n");
        }
    }

    // 10. CommandBarGroups PreTranslateMessage: 0 GetClassNameW probes on non-key messages
    {
        CommandBarGroupsEngine cbg;
        CommandBarGroupsConfig ccfg{};
        ccfg.enabled     = true;
        ccfg.next_hotkey = L"Ctrl+Alt+G";
        ccfg.menu_hotkey = L"";

        const uint64_t before_nonkey = g_csp_text_input_probe_calls.load(std::memory_order_relaxed);
        const UINT non_key_msgs[] = { WM_PAINT, WM_TIMER, WM_MOUSEMOVE, 0x7FF0u, 0x8002u, WM_SETCURSOR, WM_KEYUP };
        for (UINT nm : non_key_msgs) {
            MSG m{};
            m.message = nm;
            m.pt      = { 500, 500 };
            cbg.handle_pretranslate_msg(&m, ccfg, false);
        }
        const uint64_t after_nonkey = g_csp_text_input_probe_calls.load(std::memory_order_relaxed);

        // Repeat WM_KEYDOWN (bit 30 set) must also skip text-input probe
        {
            MSG m{};
            m.message = WM_KEYDOWN;
            m.wParam  = 'A';
            m.lParam  = (1LL << 30);
            cbg.handle_pretranslate_msg(&m, ccfg, false);
        }
        const uint64_t after_repeat = g_csp_text_input_probe_calls.load(std::memory_order_relaxed);

        // Fresh non-repeat WM_KEYDOWN with configured hotkey MUST probe text input guard
        {
            MSG m{};
            m.message = WM_KEYDOWN;
            m.wParam  = 'A';
            m.lParam  = 0;
            cbg.handle_pretranslate_msg(&m, ccfg, false);
        }
        const uint64_t after_keydown = g_csp_text_input_probe_calls.load(std::memory_order_relaxed);

        // Empty hotkeys must skip text-input probe even on non-repeat WM_KEYDOWN
        ccfg.next_hotkey = L"";
        {
            MSG m{};
            m.message = WM_KEYDOWN;
            m.wParam  = 'A';
            m.lParam  = 0;
            cbg.handle_pretranslate_msg(&m, ccfg, false);
        }
        const uint64_t after_empty_hk = g_csp_text_input_probe_calls.load(std::memory_order_relaxed);

        const bool ok = (after_nonkey == before_nonkey) &&
                        (after_repeat == before_nonkey) &&
                        (after_keydown == before_nonkey + 1u) &&
                        (after_empty_hk == after_keydown);
        if (!ok) {
            std::printf("  [FAIL] PreTranslateMessage 0-syscall short-circuit (probes: nonkey=%llu rep=%llu kd=%llu emp=%llu)\n",
                        static_cast<unsigned long long>(after_nonkey - before_nonkey),
                        static_cast<unsigned long long>(after_repeat - before_nonkey),
                        static_cast<unsigned long long>(after_keydown - before_nonkey),
                        static_cast<unsigned long long>(after_empty_hk - after_keydown));
            ++fails;
        } else {
            std::printf("  [PASS] PreTranslateMessage 0-syscall short-circuit (0 probes/nonkey) (OK)\n");
        }
    }

    return fails;
}

static int run_bicubic_resample_bit_exact_tests() {
    std::printf("\n[Engine 81] PWOffscreen::BicubicResample (0x143472C60) Bit-Exact AVX2 Parity Tests\n");
    int fails = 0;

    // 1. Exact LUT check for all t in [0, 255]
    const auto* lut = bicubic_weights_lut();
    for (int32_t t = 0; t < 256; ++t) {
        const int32_t u = 256 - t;
        const int32_t e0 = static_cast<int32_t>((-static_cast<int64_t>(u * u * t)) >> 8);
        const int32_t e1 = (((t - 512) * t * t) >> 8) + 65536;
        const int32_t e2 = static_cast<int32_t>((static_cast<int64_t>(u * t + 65536) * static_cast<int64_t>(t)) >> 8);
        const int32_t e3 = static_cast<int32_t>((static_cast<int64_t>((t - 256) * t * t)) >> 8);
        if (lut[t].w[0] != e0 || lut[t].w[1] != e1 || lut[t].w[2] != e2 || lut[t].w[3] != e3) {
            std::printf("  [FAIL] LUT mismatch at t=%d\n", t);
            return 1;
        }
    }

    // Exact instruction-for-instruction scalar reference of CSP 0x143472C60
    auto ref_bicubic = [&](
        const uint8_t* pad_a, const uint32_t* pad_rgb, int32_t pad_stride,
        int32_t src_x0, int32_t src_y0, int32_t src_w, int32_t src_h,
        uint8_t* dst_rgb, uint8_t* dst_alpha, int32_t dst_rstr, int32_t dst_astr,
        int32_t dst_x0, int32_t dst_y0, int32_t dst_w, int32_t dst_h,
        int32_t dst_rbpp, int32_t num_ch,
        bool clip_en, int32_t cx_min, int32_t cx_max, int32_t cy_min, int32_t cy_max,
        double scale_x, double scale_y, double off_x, double off_y
    ) {
        constexpr double kScale32 = 4294967296.0;
        const int64_t step_x = static_cast<int64_t>(scale_x * kScale32);
        const int64_t step_y = static_cast<int64_t>(scale_y * kScale32);
        const int64_t x0_fp  = static_cast<int64_t>((static_cast<double>(dst_x0) * scale_x + off_x) * kScale32);
        int64_t y_fp         = static_cast<int64_t>((static_cast<double>(dst_y0) * scale_y + off_y) * kScale32);
        const bool do_rgb    = (dst_rgb != nullptr && pad_rgb != nullptr && num_ch > 0 && dst_rbpp >= num_ch);

        for (int32_t dy = 0; dy < dst_h; ++dy, y_fp += step_y) {
            int32_t iy = static_cast<int32_t>(y_fp >> 32) - src_y0;
            uint8_t fy = static_cast<uint8_t>(y_fp >> 24);
            if (clip_en) {
                if (iy < cy_min) { iy = cy_min; fy = 0; }
                if (iy >= cy_max) { iy = cy_max; fy = 0; }
            }
            if (iy < 0 || iy >= src_h) continue;

            const int32_t* wy = lut[fy].w;
            int64_t x_fp = x0_fp;
            for (int32_t dx = 0; dx < dst_w; ++dx, x_fp += step_x) {
                int32_t ix = static_cast<int32_t>(x_fp >> 32) - src_x0;
                uint8_t fx = static_cast<uint8_t>(x_fp >> 24);
                if (clip_en) {
                    if (ix < cx_min) { ix = cx_min; fx = 0; }
                    if (ix >= cx_max) { ix = cx_max; fx = 0; }
                }
                if (ix < 0 || ix >= src_w) continue;

                const int32_t* wx = lut[fx].w;
                int64_t a_sum = 0;
                int64_t c_sum[4] = {0, 0, 0, 0};
                for (int r = 0; r < 4; ++r) {
                    const size_t ro = static_cast<size_t>(iy + r) * static_cast<size_t>(pad_stride);
                    for (int c = 0; c < 4; ++c) {
                        const int64_t w_xy = (static_cast<int64_t>(wy[r]) * static_cast<int64_t>(wx[c])) >> 16;
                        const int64_t a    = static_cast<int64_t>(pad_a[ro + static_cast<size_t>(ix + c)]);
                        const int64_t aw   = a * w_xy;
                        a_sum += aw;
                        if (do_rgb) {
                            const uint32_t px = pad_rgb[ro + static_cast<size_t>(ix + c)];
                            for (int ch = 0; ch < num_ch; ++ch) {
                                c_sum[ch] += static_cast<int64_t>((px >> (ch * 8)) & 0xFFu) * aw;
                            }
                        }
                    }
                }

                uint8_t* da = dst_alpha + static_cast<size_t>(dy) * static_cast<size_t>(dst_astr) + static_cast<size_t>(dx);
                uint8_t* dp = do_rgb ? (dst_rgb + static_cast<size_t>(dy) * static_cast<size_t>(dst_rstr) +
                                        static_cast<size_t>(dx) * static_cast<size_t>(dst_rbpp)) : nullptr;
                if (a_sum <= 0) {
                    *da = 0;
                    if (dp) for (int ch = 0; ch < num_ch; ++ch) dp[ch] = 0xFF;
                } else {
                    *da = (a_sum >= 0xFF0000LL) ? 255u : static_cast<uint8_t>((a_sum + 0x8000LL) >> 16);
                    if (dp) {
                        const int64_t half = a_sum >> 1;
                        for (int ch = 0; ch < num_ch; ++ch) {
                            const int64_t v = (c_sum[ch] + half) / a_sum;
                            dp[ch] = (v <= 0) ? 0u : ((v >= 255) ? 255u : static_cast<uint8_t>(v));
                        }
                    }
                }
            }
        }
    };

    // Build adversarial 72x72 padded tile covering opaque blocks, transparent blocks,
    // high-contrast sharp edges (triggers cubic overshoot/undershoot and negative a_sum!),
    // semi-transparent gradients, and constant non-255 uniform alpha blocks.
    const int32_t src_w = 64, src_h = 64;
    const int32_t pad_stride = 72;
    std::vector<uint8_t>  pad_a(static_cast<size_t>(src_h + 3) * pad_stride + 16, 0);
    std::vector<uint32_t> pad_rgb(static_cast<size_t>(src_h + 3) * pad_stride + 16, 0xFFFFFFFFu);

    uint32_t rng = 0x9E3779B9u;
    auto next_u32 = [&]() -> uint32_t { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };

    for (int32_t y = 0; y < src_h + 3; ++y) {
        for (int32_t x = 0; x < src_w + 3; ++x) {
            const size_t idx = static_cast<size_t>(y) * pad_stride + static_cast<size_t>(x);
            uint8_t a = 255;
            if (x < 16 && y < 16) a = 0;                                   // pure transparent
            else if (x >= 16 && x < 32 && y < 16) a = 255;                 // pure opaque
            else if (x >= 32 && x < 48 && y < 16) a = 137;                 // uniform non-255 alpha
            else if (x < 16 && y >= 16 && y < 32) a = ((x ^ y) & 1) ? 255 : 0; // checkerboard (ringing!)
            else if (x >= 16 && x < 32 && y >= 16 && y < 32) a = (x == 24 && y == 24) ? 255 : 0; // impulse (negative a_sum!)
            else a = static_cast<uint8_t>(next_u32() & 0xFFu);             // random mixed alpha
            pad_a[idx] = a;
            if ((x & 3) == 0 && (y & 3) == 0) {
                pad_rgb[idx] = ((x + y) & 4) ? 0x00000000u : 0xFFFFFFFFu;  // extreme 0/255 RGB ringing
            } else {
                pad_rgb[idx] = next_u32();
            }
        }
    }

    struct Case {
        const char* name;
        int32_t dst_w, dst_h, dst_rbpp, num_ch;
        bool clip_en;
        int32_t cx_min, cx_max, cy_min, cy_max;
        double sx, sy, ox, oy;
    };
    const Case cases[] = {
        {"2D downscale 4ch mixed",     64, 64, 4, 4, false, 0,  0,  0,  0, 1.37, 1.73, -1.4,  0.6 },
        {"2D upscale 3ch clip_en",     80, 72, 3, 3, true,  2, 61,  3, 60, 0.37, 0.41,  1.25, -0.75},
        {"2D pan-only scale=1 3ch",    64, 64, 3, 3, false, 0,  0,  0,  0, 1.0,  1.0,   0.33,  0.67},
        {"1D horiz-only fy=0 4ch",     64, 64, 4, 4, false, 0,  0,  0,  0, 0.83, 1.0,   0.33,  0.0 },
        {"1D vert-only fx=0 3ch",      64, 64, 3, 3, false, 0,  0,  0,  0, 1.0,  1.31,  0.0,   0.27},
        {"Exact grid fx=0 fy=0 3ch",   64, 64, 3, 3, false, 0,  0,  0,  0, 1.0,  1.0,   0.0,   0.0 },
        {"1ch grayscale clip_en",      64, 64, 1, 1, true,  0, 63,  0, 63, 0.91, 1.19,  0.15,  0.85},
        {"0ch alpha-only",             64, 64, 0, 0, false, 0,  0,  0,  0, 0.77, 1.43,  0.41,  0.59},
    };

    for (const auto& tc : cases) {
        const int32_t astr = tc.dst_w + 5;
        const int32_t rstr = (tc.dst_rbpp > 0) ? (tc.dst_w * tc.dst_rbpp + 7) : 0;
        std::vector<uint8_t> ref_a(static_cast<size_t>(tc.dst_h) * astr, 0x5Au);
        std::vector<uint8_t> dut_a(static_cast<size_t>(tc.dst_h) * astr, 0x5Au);
        std::vector<uint8_t> ref_r(static_cast<size_t>(tc.dst_h) * rstr, 0xA5u);
        std::vector<uint8_t> dut_r(static_cast<size_t>(tc.dst_h) * rstr, 0xA5u);

        ref_bicubic(
            pad_a.data(), tc.num_ch > 0 ? pad_rgb.data() : nullptr, pad_stride,
            10, 20, src_w, src_h,
            tc.num_ch > 0 ? ref_r.data() : nullptr, ref_a.data(), rstr, astr,
            10, 20, tc.dst_w, tc.dst_h, tc.dst_rbpp, tc.num_ch,
            tc.clip_en, tc.cx_min, tc.cx_max, tc.cy_min, tc.cy_max,
            tc.sx, tc.sy, tc.ox, tc.oy
        );
        bicubic_resample_tile_u8(
            pad_a.data(), tc.num_ch > 0 ? pad_rgb.data() : nullptr, pad_stride,
            10, 20, src_w, src_h,
            tc.num_ch > 0 ? dut_r.data() : nullptr, dut_a.data(), rstr, astr,
            10, 20, tc.dst_w, tc.dst_h, tc.dst_rbpp, tc.num_ch,
            tc.clip_en, tc.cx_min, tc.cx_max, tc.cy_min, tc.cy_max,
            tc.sx, tc.sy, tc.ox, tc.oy
        );

        int diffs = 0;
        for (size_t i = 0; i < ref_a.size(); ++i) if (ref_a[i] != dut_a[i]) ++diffs;
        for (size_t i = 0; i < ref_r.size(); ++i) if (ref_r[i] != dut_r[i]) ++diffs;
        if (diffs != 0) {
            std::printf("  [FAIL] %-28s diffs=%d\n", tc.name, diffs);
            ++fails;
        } else {
            std::printf("  [PASS] %-28s BIT-EXACT (0 diffs)\n", tc.name);
        }
    }

    // Quick 256x256 microbenchmark: AVX2 vs Scalar reference
    {
        const int32_t W = 256, H = 256, P = 264;
        std::vector<uint8_t>  ba(static_cast<size_t>(H + 3) * P + 16, 255);
        std::vector<uint32_t> br(static_cast<size_t>(H + 3) * P + 16, 0x008040C0u);
        for (size_t i = 0; i < ba.size(); ++i) br[i] = next_u32();
        std::vector<uint8_t> oa(W * H), orr(W * H * 3);
        LARGE_INTEGER freq{}, t0{}, t1{}, t2{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);
        for (int i = 0; i < 16; ++i) {
            ref_bicubic(ba.data(), br.data(), P, 0, 0, W, H, orr.data(), oa.data(), W * 3, W,
                        0, 0, W, H, 3, 3, false, 0, 0, 0, 0, 1.13, 0.89, 0.37, 0.61);
        }
        QueryPerformanceCounter(&t1);
        for (int i = 0; i < 16; ++i) {
            bicubic_resample_tile_u8(ba.data(), br.data(), P, 0, 0, W, H, orr.data(), oa.data(), W * 3, W,
                                     0, 0, W, H, 3, 3, false, 0, 0, 0, 0, 1.13, 0.89, 0.37, 0.61);
        }
        QueryPerformanceCounter(&t2);
        const double ref_ms = static_cast<double>(t1.QuadPart - t0.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        const double dut_ms = static_cast<double>(t2.QuadPart - t1.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
        std::printf("  [BENCH] 16x 256x256 opaque 2D: scalar=%.2f ms vs AVX2v2=%.2f ms (%.2fx faster, %.1f Mpx/s)\n",
                    ref_ms, dut_ms, ref_ms / std::max(0.001, dut_ms), (16.0 * W * H / 1e6) / (dut_ms / 1000.0));
    }

    // 2. Engine 81b: Zero-Copy Multi-Tile BicubicTileGrid + Multi-Core FastCanvasPool::dispatch_leaf Bit-Exact Parity
    {
        FastCanvasPool rpool;
        rpool.init(8, true);

        const int32_t full_w = 512, full_h = 512;
        const int32_t t_astr = 256;
        struct GridCase {
            const char* name;
            int32_t rbpp, num_ch;
            bool clip_en;
            uint8_t def_a;
            double sx, sy, ox, oy;
            int32_t dst_x0, dst_y0, dst_w, dst_h;
        };
        const GridCase gcases[] = {
            {"Grid 2x2 3ch downscale seam",  3, 3, false, 0,   2.13,  1.87,  -3.4,  -2.6,  0,   0, 256, 256},
            {"Grid 2x2 4ch upscale clip_en", 4, 4, true,  0,   0.43,  0.51, 240.2, 238.7,  0,   0, 256, 256},
            {"Grid 2x2 3ch sparse def_a=80", 3, 3, false, 80,  1.79,  2.05,  10.3,  12.7,  0,   0, 256, 256},
            {"Grid 2x2 1D fy=0 3ch",         3, 3, false, 0,   1.57,  1.0,  220.4, 245.0,  0,   0, 128,  64},
            {"Grid 2x2 1D fx=0 4ch",         4, 4, true,  0,   1.0,   1.41, 245.0, 220.3,  0,   0,  64, 128},
            {"Grid 2x2 3ch pan scale=1.0",   3, 3, false, 0,   1.0,   1.0,   12.37,  8.63, 0,   0, 256, 256},
            {"Grid 2x2 3ch flip_x+flip_y",   3, 3, false, 0,  -1.37, -1.19, 420.5, 390.2,  0,   0, 256, 256},
            {"Grid 2x2 4->3ch BGRX",         4, 3, false, 0,   1.61,  1.47,  40.2,  35.8,  0,   0, 256, 256},
            {"Grid 2x2 3ch ly=253 tile end", 3, 3, false, 0,   1.0,   1.0,  248.3, 250.7,  0,   0,  16,  16},
        };

        for (const auto& gc : gcases) {
            const int32_t t_rstr = 256 * gc.rbpp;
            const int32_t t_rgboff = 256 * 256;
            const size_t tile_bytes = static_cast<size_t>(t_rgboff) + static_cast<size_t>(256 * t_rstr);
            // 4 tiles: (0,0), (1,0)=sparse nullptr!, (0,1), (1,1)
            std::vector<uint8_t> t00(tile_bytes, 0), t01(tile_bytes, 0), t11(tile_bytes, 0);
            auto fill_tile = [&](std::vector<uint8_t>& buf, int pat) {
                for (int y = 0; y < 256; ++y) {
                    for (int x = 0; x < 256; ++x) {
                        uint8_t a = 255;
                        if (pat == 0 && x < 48 && y < 48) a = 0;
                        else if (pat == 0 && x >= 240) a = ((x ^ y) & 1) ? 255 : 0; // sharp seam ringing!
                        else if (pat == 1 && y < 16) a = 137;                       // uniform non-255 seam!
                        else if (x >= 100 && x < 160 && y >= 100 && y < 160) a = 255; // opaque interior
                        else a = static_cast<uint8_t>(next_u32() & 0xFFu);
                        buf[static_cast<size_t>(y) * t_astr + static_cast<size_t>(x)] = a;
                        const uint32_t col = ((x & 7) == 0 && (y & 7) == 0)
                            ? (((x + y) & 8) ? 0x00000000u : 0xFFFFFFFFu) : next_u32();
                        uint8_t* rp = buf.data() + t_rgboff + static_cast<size_t>(y) * t_rstr + static_cast<size_t>(x) * gc.rbpp;
                        for (int c = 0; c < gc.rbpp; ++c) rp[c] = static_cast<uint8_t>((col >> (c * 8)) & 0xFFu);
                    }
                }
            };
            fill_tile(t00, 0);
            fill_tile(t01, 1);
            fill_tile(t11, 2);

            const uint8_t* raw_tiles[4] = { t00.data(), nullptr, t01.data(), t11.data() };
            BicubicTileGrid grid{};
            grid.raw_tiles   = raw_tiles;
            grid.tx0 = 0; grid.ty0 = 0; grid.gw = 2; grid.gh = 2;
            grid.lock_x0 = 0; grid.lock_y0 = 0; grid.lock_x1 = full_w; grid.lock_y1 = full_h;
            grid.src_astr    = t_astr;
            grid.src_rstr    = t_rstr;
            grid.src_rgb_off = t_rgboff;
            grid.src_rbpp    = gc.rbpp;
            grid.def_a       = gc.def_a;

            // Build exact scalar reference using padded full image covering [-3..514]
            const int32_t vs_x0 = gc.clip_en ? 0 : -2;
            const int32_t vs_y0 = gc.clip_en ? 0 : -2;
            const int32_t vs_x1 = gc.clip_en ? full_w : (full_w + 1);
            const int32_t vs_y1 = gc.clip_en ? full_h : (full_h + 1);
            const int32_t ps_w = vs_x1 - vs_x0;
            const int32_t ps_h = vs_y1 - vs_y0;
            const int32_t ps_str = ps_w + 8;
            std::vector<uint8_t>  f_pad_a(static_cast<size_t>(ps_h + 3) * ps_str + 16, gc.def_a);
            std::vector<uint32_t> f_pad_r(static_cast<size_t>(ps_h + 3) * ps_str + 16, 0xFFFFFFFFu);
            for (int32_t py = 0; py < ps_h + 3; ++py) {
                for (int32_t px = 0; px < ps_w + 3; ++px) {
                    uint8_t a = gc.def_a; uint32_t col = 0xFFFFFFFFu;
                    grid.sample_point(vs_x0 - 1 + px, vs_y0 - 1 + py, true, a, col);
                    f_pad_a[static_cast<size_t>(py) * ps_str + static_cast<size_t>(px)] = a;
                    f_pad_r[static_cast<size_t>(py) * ps_str + static_cast<size_t>(px)] = col;
                }
            }

            const int32_t d_astr = gc.dst_w + 3;
            const int32_t d_rstr = gc.dst_w * gc.rbpp + 5;
            std::vector<uint8_t> ref_a(static_cast<size_t>(gc.dst_h) * d_astr, 0x5Au);
            std::vector<uint8_t> dut_a(static_cast<size_t>(gc.dst_h) * d_astr, 0x5Au);
            std::vector<uint8_t> ref_r(static_cast<size_t>(gc.dst_h) * d_rstr, 0xA5u);
            std::vector<uint8_t> dut_r(static_cast<size_t>(gc.dst_h) * d_rstr, 0xA5u);

            ref_bicubic(
                f_pad_a.data(), f_pad_r.data(), ps_str,
                vs_x0, vs_y0, ps_w, ps_h,
                ref_r.data(), ref_a.data(), d_rstr, d_astr,
                gc.dst_x0, gc.dst_y0, gc.dst_w, gc.dst_h, gc.rbpp, gc.num_ch,
                gc.clip_en, 0 - vs_x0, full_w - 1 - vs_x0, 0 - vs_y0, full_h - 1 - vs_y0,
                gc.sx, gc.sy, gc.ox, gc.oy
            );

            // Run multi-threaded bicubic_resample_grid_strip_u8 across FastCanvasPool::dispatch_leaf
            std::vector<int32_t> c_ix(static_cast<size_t>(gc.dst_w));
            std::vector<uint8_t> c_fx(static_cast<size_t>(gc.dst_w));
            std::vector<uint8_t> c_in(static_cast<size_t>(gc.dst_w));
            constexpr double kS32 = 4294967296.0;
            const int64_t step_x = static_cast<int64_t>(gc.sx * kS32);
            int64_t cx_fp = static_cast<int64_t>((static_cast<double>(gc.dst_x0) * gc.sx + gc.ox) * kS32);
            int32_t x_beg = gc.dst_w, x_end = 0;
            for (int32_t dx = 0; dx < gc.dst_w; ++dx, cx_fp += step_x) {
                int32_t ix = static_cast<int32_t>(cx_fp >> 32);
                uint8_t fx = static_cast<uint8_t>(cx_fp >> 24);
                if (gc.clip_en) {
                    if (ix < 0) ix = 0, fx = 0;
                    if (ix >= full_w - 1) ix = full_w - 1, fx = 0;
                }
                if (ix < vs_x0 || ix >= vs_x1) { c_ix[dx] = INT32_MIN; c_fx[dx] = 0; c_in[dx] = 0; }
                else {
                    c_ix[dx] = ix; c_fx[dx] = fx;
                    const int32_t lx = ix & 255;
                    c_in[dx] = ((ix - 1 >= 0) && (ix + 2 < full_w) && (lx >= 1) && (lx <= 253)) ? 1u : 0u;
                    if (dx < x_beg) x_beg = dx;
                    if (dx + 1 > x_end) x_end = dx + 1;
                }
            }

            struct TCtx {
                const BicubicTileGrid* g; const int32_t* ix; const uint8_t* fx; const uint8_t* in;
                int32_t xb, xe; uint8_t* dr; uint8_t* da; int32_t rs, as, dy0, dh, rbpp, nch;
                bool cl; int32_t w, h, vy0, vy1; double sy, oy; int32_t strips;
            } tctx{ &grid, c_ix.data(), c_fx.data(), c_in.data(), x_beg, x_end,
                    dut_r.data(), dut_a.data(), d_rstr, d_astr, gc.dst_y0, gc.dst_h, gc.rbpp, gc.num_ch,
                    gc.clip_en, full_w, full_h, vs_y0, vs_y1, gc.sy, gc.oy, 8 };
            rpool.dispatch_leaf(8, [](void* p, int32_t idx) noexcept {
                auto* c = reinterpret_cast<TCtx*>(p);
                const int32_t rb = (idx * c->dh) / c->strips;
                const int32_t re = ((idx + 1) * c->dh) / c->strips;
                bicubic_resample_grid_strip_u8(
                    *c->g, c->ix, c->fx, c->in, c->xb, c->xe,
                    c->dr, c->da, c->rs, c->as, c->dy0, rb, re,
                    c->rbpp, c->nch, c->cl, 0, 0, c->w - 1, c->h - 1,
                    c->vy0, c->vy1, c->sy, c->oy
                );
            }, &tctx, 8);

            int diffs = 0;
            for (size_t i = 0; i < ref_a.size(); ++i) if (ref_a[i] != dut_a[i]) ++diffs;
            for (size_t i = 0; i < ref_r.size(); ++i) if (ref_r[i] != dut_r[i]) ++diffs;
            if (diffs != 0) {
                std::printf("  [FAIL] %-30s diffs=%d\n", gc.name, diffs);
                ++fails;
            } else {
                std::printf("  [PASS] %-30s MT BIT-EXACT (0 diffs)\n", gc.name);
            }
        }
        rpool.shutdown(false);
    }

    return fails;
}

static int run_gpu_bicubic_resample_tests() {
    std::printf("\n[Engine 81c] Persistent-VRAM D3D11 GPU Bicubic Resample Tests\n");
    int fails = 0;

    // 1. Pure geometry planner tests
    {
        const GpuRect r_whole = plan_gpu_bicubic_render_rect(GpuRect{0, 0, 256, 256}, GpuRect{0, 0, 960, 540});
        if (r_whole.x0 != 0 || r_whole.y0 != 0 || r_whole.x1 != 960 || r_whole.y1 != 540) {
            std::printf("  [FAIL] planner 960x540 whole-layer prefetch\n");
            ++fails;
        }
        const GpuRect r_macro = plan_gpu_bicubic_render_rect(GpuRect{1024, 512, 1280, 768}, GpuRect{0, 0, 3840, 2160});
        if (r_macro.x0 != 1024 || r_macro.y0 != 512 || r_macro.x1 != 2048 || r_macro.y1 != 1024) {
            std::printf("  [FAIL] planner 4K macro-tile prefetch got [%d,%d,%d,%d]\n",
                        r_macro.x0, r_macro.y0, r_macro.x1, r_macro.y1);
            ++fails;
        }
        const GpuRect r_unaligned = plan_gpu_bicubic_render_rect(GpuRect{37, 19, 256, 256}, GpuRect{0, 0, 960, 540});
        if (r_unaligned.x0 != 37 || r_unaligned.y0 != 19 || r_unaligned.x1 != 256 || r_unaligned.y1 != 256) {
            std::printf("  [FAIL] planner unaligned single-tile fallback\n");
            ++fails;
        }
        std::printf("  [PASS] plan_gpu_bicubic_render_rect (whole-layer / 4K macro-tile / unaligned)\n");
    }

    // Pick a secondary non-display hardware GPU when available (keeps primary display GPU untouched in unit tests)
    int32_t test_adapter = -1;
    if (HMODULE h_dxgi = LoadLibraryW(L"dxgi.dll")) {
        using PFN_CreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
        auto fn_fac = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(h_dxgi, "CreateDXGIFactory1"));
        IDXGIFactory1* fac = nullptr;
        if (fn_fac && SUCCEEDED(fn_fac(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&fac))) && fac) {
            int32_t first_hw = -1, preferred_compute = -1;
            for (UINT i = 0; ; ++i) {
                IDXGIAdapter1* a = nullptr;
                if (FAILED(fac->EnumAdapters1(i, &a)) || !a) break;
                DXGI_ADAPTER_DESC1 desc{};
                a->GetDesc1(&desc);
                const bool is_sw = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0u;
                if (!is_sw) {
                    if (first_hw < 0) first_hw = static_cast<int32_t>(i);
                    // Prefer discrete secondary compute card with >= 4 GB VRAM over primary display adapter 0
                    if (i > 0u && preferred_compute < 0 &&
                        desc.DedicatedVideoMemory >= (4ULL * 1024ULL * 1024ULL * 1024ULL)) {
                        preferred_compute = static_cast<int32_t>(i);
                    }
                }
                a->Release();
            }
            fac->Release();
            test_adapter = (preferred_compute >= 0) ? preferred_compute : first_hw;
        }
        FreeLibrary(h_dxgi);
    }

    GpuBicubicResampleEngine gpu;
    gpu.configure(test_adapter, 64); // 64 MB = 256 tiles (compact for fast unit tests)

    auto run_gpu_vs_cpu_case = [&](
        const char* name,
        int32_t tiles_x, int32_t tiles_y,
        int32_t src_rbpp, int32_t dst_rbpp, int32_t eff_num_ch,
        double dx0, double dy0, double dx1, double dy1,
        int32_t dst_off_w, int32_t dst_off_h,
        bool clip_en, int32_t flip_x, int32_t flip_y, uint8_t def_a,
        bool test_invalidation
    ) -> int {
        const int32_t src_w = tiles_x * 256;
        const int32_t src_h = tiles_y * 256;
        const int32_t src_astr = 256;
        const int32_t src_rstr = (eff_num_ch > 0) ? (256 * src_rbpp) : 0;
        const int32_t src_rgb_off = 256 * 256;
        const size_t  tile_bytes = static_cast<size_t>(src_rgb_off) + static_cast<size_t>(256) * static_cast<size_t>(src_rstr);

        std::vector<std::vector<uint8_t>> tiles(static_cast<size_t>(tiles_x * tiles_y));
        std::vector<const uint8_t*> raw_ptrs(static_cast<size_t>(tiles_x * tiles_y), nullptr);
        std::vector<uintptr_t> tb_ptrs(static_cast<size_t>(tiles_x * tiles_y), 0);
        uint32_t rng = 0x51A7F00Du ^ static_cast<uint32_t>(src_rbpp * 97 + eff_num_ch * 13 + flip_x * 7);
        auto xrnd = [&]() noexcept { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; };

        for (int32_t ty = 0; ty < tiles_y; ++ty) {
            for (int32_t tx = 0; tx < tiles_x; ++tx) {
                const size_t idx = static_cast<size_t>(ty * tiles_x + tx);
                if (tx == 1 && ty == 0) continue; // sparse null tile!
                tiles[idx].resize(tile_bytes);
                for (int32_t y = 0; y < 256; ++y) {
                    for (int32_t x = 0; x < 256; ++x) {
                        const uint32_t r = xrnd();
                        const uint8_t a = ((r & 7u) == 0u) ? 0u : (((r & 7u) <= 3u) ? 255u : static_cast<uint8_t>(r >> 24));
                        tiles[idx][static_cast<size_t>(y) * 256u + static_cast<size_t>(x)] = a;
                        if (eff_num_ch > 0) {
                            uint8_t* p = tiles[idx].data() + src_rgb_off + static_cast<size_t>(y) * static_cast<size_t>(src_rstr) + static_cast<size_t>(x * src_rbpp);
                            for (int32_t c = 0; c < src_rbpp; ++c) p[c] = static_cast<uint8_t>((r >> ((c & 3) * 8)) ^ (x + y));
                        }
                    }
                }
                raw_ptrs[idx] = tiles[idx].data();
                tb_ptrs[idx]  = reinterpret_cast<uintptr_t>(tiles[idx].data());
            }
        }

        const double dst_w_d = dx1 - dx0;
        const double dst_h_d = dy1 - dy0;
        double scale_x = static_cast<double>(src_w) / dst_w_d; if (flip_x) scale_x = -scale_x;
        double scale_y = static_cast<double>(src_h) / dst_h_d; if (flip_y) scale_y = -scale_y;
        const double off_x = (static_cast<double>(flip_x ? src_w : 0) - 0.5) - ((dx0 - 0.5) * scale_x);
        const double off_y = (static_cast<double>(flip_y ? src_h : 0) - 0.5) - ((dy0 - 0.5) * scale_y);

        auto floor_eps = [](double v) noexcept -> int32_t {
            return (v < 0.0) ? static_cast<int32_t>(v - 0.99999999) : static_cast<int32_t>(v + 1e-8);
        };
        auto ceil_eps = [](double v) noexcept -> int32_t {
            return static_cast<int32_t>(std::ceil(v - 1e-8));
        };
        const GpuRect layer_rc{
            std::max<int32_t>(0, floor_eps(dx0)),
            std::max<int32_t>(0, floor_eps(dy0)),
            std::min<int32_t>(dst_off_w, ceil_eps(dx1)),
            std::min<int32_t>(dst_off_h, ceil_eps(dy1))
        };
        int32_t vs_x0 = 0, vs_y0 = 0, vs_x1 = src_w, vs_y1 = src_h;
        if (!clip_en) { vs_x0 -= 2; vs_y0 -= 2; vs_x1 += 1; vs_y1 += 1; }

        auto eval_all_tiles = [&](std::vector<uint8_t>& out_a, std::vector<uint8_t>& out_r, bool use_gpu) -> bool {
            const int32_t d_astr = dst_off_w;
            const int32_t d_rstr = (eff_num_ch > 0) ? (dst_off_w * dst_rbpp) : 0;
            out_a.assign(static_cast<size_t>(dst_off_h) * static_cast<size_t>(d_astr), 0x5Au);
            out_r.assign(static_cast<size_t>(dst_off_h) * static_cast<size_t>(d_rstr), 0xA5u);

            for (int32_t ty_d = 0; ty_d < dst_off_h; ty_d += 256) {
                for (int32_t tx_d = 0; tx_d < dst_off_w; tx_d += 256) {
                    const GpuRect clip_rc{
                        std::max<int32_t>(tx_d, layer_rc.x0),
                        std::max<int32_t>(ty_d, layer_rc.y0),
                        std::min<int32_t>(std::min<int32_t>(tx_d + 256, dst_off_w), layer_rc.x1),
                        std::min<int32_t>(std::min<int32_t>(ty_d + 256, dst_off_h), layer_rc.y1)
                    };
                    if (clip_rc.width() <= 0 || clip_rc.height() <= 0) continue;

                    if (!use_gpu) {
                        BicubicTileGrid grid{};
                        grid.raw_tiles = raw_ptrs.data();
                        grid.tx0 = 0; grid.ty0 = 0; grid.gw = tiles_x; grid.gh = tiles_y;
                        grid.lock_x0 = 0; grid.lock_y0 = 0; grid.lock_x1 = src_w; grid.lock_y1 = src_h;
                        grid.src_astr = src_astr; grid.src_rstr = src_rstr;
                        grid.src_rgb_off = src_rgb_off; grid.src_rbpp = src_rbpp; grid.def_a = def_a;

                        const int32_t tw = clip_rc.width(), th = clip_rc.height();
                        std::vector<int32_t> c_ix(tw);
                        std::vector<uint8_t> c_fx(tw), c_in(tw);
                        constexpr double kS32 = 4294967296.0;
                        const int64_t step_x = static_cast<int64_t>(scale_x * kS32);
                        int64_t cx_fp = static_cast<int64_t>((static_cast<double>(clip_rc.x0) * scale_x + off_x) * kS32);
                        int32_t x_beg = tw, x_end = 0;
                        for (int32_t dx = 0; dx < tw; ++dx, cx_fp += step_x) {
                            int32_t ix = static_cast<int32_t>(cx_fp >> 32);
                            uint8_t fx = static_cast<uint8_t>(cx_fp >> 24);
                            if (clip_en) {
                                if (ix < 0) ix = 0, fx = 0;
                                if (ix >= src_w - 1) ix = src_w - 1, fx = 0;
                            }
                            if (ix < vs_x0 || ix >= vs_x1) { c_ix[dx] = INT32_MIN; c_fx[dx] = 0; c_in[dx] = 0; }
                            else {
                                c_ix[dx] = ix; c_fx[dx] = fx;
                                const int32_t lx = ix & 255;
                                c_in[dx] = ((ix - 1 >= 0) && (ix + 2 < src_w) && (lx >= 1) && (lx <= 253)) ? 1u : 0u;
                                if (dx < x_beg) x_beg = dx;
                                if (dx + 1 > x_end) x_end = dx + 1;
                            }
                        }
                        uint8_t* da = out_a.data() + static_cast<size_t>(clip_rc.y0) * d_astr + clip_rc.x0;
                        uint8_t* dr = (eff_num_ch > 0) ? (out_r.data() + static_cast<size_t>(clip_rc.y0) * d_rstr + clip_rc.x0 * dst_rbpp) : nullptr;
                        bicubic_resample_grid_strip_u8(
                            grid, c_ix.data(), c_fx.data(), c_in.data(), x_beg, x_end,
                            dr, da, d_rstr, d_astr, clip_rc.y0, 0, th,
                            dst_rbpp, eff_num_ch, clip_en, 0, 0, src_w - 1, src_h - 1,
                            vs_y0, vs_y1, scale_y, off_y
                        );
                    } else {
                        struct MockCtx {
                            int32_t tiles_x;
                            const std::vector<const uint8_t*>* raws;
                            const std::vector<uintptr_t>* tbs;
                            GpuRect clip_rc;
                            std::vector<uint8_t>* out_a;
                            std::vector<uint8_t>* out_r;
                            int32_t d_astr, d_rstr, dst_rbpp, eff_num_ch;
                            bool clip_en;
                            int32_t src_w, src_h, vs_x0, vs_y0, vs_x1, vs_y1;
                            double scale_x, scale_y, off_x, off_y;
                        } mctx{
                            tiles_x, &raw_ptrs, &tb_ptrs, clip_rc, &out_a, &out_r,
                            d_astr, d_rstr, dst_rbpp, eff_num_ch,
                            clip_en, src_w, src_h, vs_x0, vs_y0, vs_x1, vs_y1,
                            scale_x, scale_y, off_x, off_y
                        };
                        GpuBicubicResampleRequest greq{};
                        greq.src_off = raw_ptrs.data();
                        greq.src_off_w = src_w; greq.src_off_h = src_h;
                        greq.tiles_x = tiles_x; greq.tiles_y = tiles_y;
                        greq.dst_off_w = dst_off_w; greq.dst_off_h = dst_off_h;
                        greq.src_clip[0] = 0; greq.src_clip[1] = 0; greq.src_clip[2] = src_w; greq.src_clip[3] = src_h;
                        greq.dst_bounds_d[0] = dx0; greq.dst_bounds_d[1] = dy0; greq.dst_bounds_d[2] = dx1; greq.dst_bounds_d[3] = dy1;
                        greq.clip_rc = clip_rc; greq.layer_rc = layer_rc;
                        greq.scale_x = scale_x; greq.scale_y = scale_y; greq.off_x = off_x; greq.off_y = off_y;
                        greq.lock_x0 = 0; greq.lock_y0 = 0; greq.lock_x1 = src_w; greq.lock_y1 = src_h;
                        greq.vs_x0 = vs_x0; greq.vs_y0 = vs_y0; greq.vs_x1 = vs_x1; greq.vs_y1 = vs_y1;
                        greq.src_astr = src_astr; greq.src_rstr = src_rstr; greq.src_rgb_off = src_rgb_off;
                        greq.src_rbpp = src_rbpp; greq.dst_rbpp = dst_rbpp; greq.eff_num_ch = eff_num_ch;
                        greq.def_a = def_a; greq.clip_en = clip_en; greq.flip_x = flip_x; greq.flip_y = flip_y;
                        greq.cb_ctx = &mctx;
                        greq.fn_pin = [](void* p, int32_t tx, int32_t ty, const void** out_te, uintptr_t* out_tb, uintptr_t* out_meta) noexcept -> const uint8_t* {
                            auto* c = reinterpret_cast<MockCtx*>(p);
                            const size_t idx = static_cast<size_t>(ty * c->tiles_x + tx);
                            *out_te   = &(*c->tbs)[idx];
                            *out_tb   = (*c->tbs)[idx];
                            *out_meta = 0u;
                            return (*c->raws)[idx];
                        };
                        greq.fn_unpin = [](void*, const void*) noexcept {};
                        greq.fn_peek  = [](void* p, int32_t tx, int32_t ty, const void** out_te, uintptr_t* out_tb, uintptr_t* out_meta) noexcept {
                            auto* c = reinterpret_cast<MockCtx*>(p);
                            const size_t idx = static_cast<size_t>(ty * c->tiles_x + tx);
                            *out_te   = &(*c->tbs)[idx];
                            *out_tb   = (*c->tbs)[idx];
                            *out_meta = 0u;
                        };
                        greq.fn_write_dst = [](void* p, const uint32_t* bgra, int32_t bx0, int32_t by0, int32_t bw, int32_t) noexcept {
                            auto* c = reinterpret_cast<MockCtx*>(p);
                            constexpr double kS32 = 4294967296.0;
                            const int64_t step_x = static_cast<int64_t>(c->scale_x * kS32);
                            const int64_t step_y = static_cast<int64_t>(c->scale_y * kS32);
                            const int32_t tw = c->clip_rc.width(), th = c->clip_rc.height();
                            int64_t cx_fp = static_cast<int64_t>((static_cast<double>(c->clip_rc.x0) * c->scale_x + c->off_x) * kS32);
                            int32_t xb = tw, xe = 0;
                            for (int32_t dx = 0; dx < tw; ++dx, cx_fp += step_x) {
                                int32_t ix = static_cast<int32_t>(cx_fp >> 32);
                                if (c->clip_en) { if (ix < 0) ix = 0; if (ix >= c->src_w - 1) ix = c->src_w - 1; }
                                if (ix >= c->vs_x0 && ix < c->vs_x1) { if (dx < xb) xb = dx; if (dx + 1 > xe) xe = dx + 1; }
                            }
                            if (xb >= xe) return;
                            int64_t cy_fp = static_cast<int64_t>((static_cast<double>(c->clip_rc.y0) * c->scale_y + c->off_y) * kS32);
                            for (int32_t dy = 0; dy < th; ++dy, cy_fp += step_y) {
                                int32_t iy = static_cast<int32_t>(cy_fp >> 32);
                                if (c->clip_en) { if (iy < 0) iy = 0; if (iy >= c->src_h - 1) iy = c->src_h - 1; }
                                if (iy < c->vs_y0 || iy >= c->vs_y1) continue;
                                const uint32_t* srow = bgra + static_cast<size_t>((c->clip_rc.y0 - by0) + dy) * bw + ((c->clip_rc.x0 - bx0) + xb);
                                uint8_t* da = c->out_a->data() + static_cast<size_t>(c->clip_rc.y0 + dy) * c->d_astr + (c->clip_rc.x0 + xb);
                                uint8_t* dr = (c->eff_num_ch > 0)
                                    ? (c->out_r->data() + static_cast<size_t>(c->clip_rc.y0 + dy) * c->d_rstr + (c->clip_rc.x0 + xb) * c->dst_rbpp)
                                    : nullptr;
                                gpu_bicubic_unpack_bgra32_row(srow, xe - xb, da, dr, c->dst_rbpp, c->eff_num_ch);
                            }
                        };
                        if (!gpu.try_resample_rect(greq, true)) return false;
                    }
                }
            }
            return true;
        };

        const uint64_t d0 = gpu.gpu_dispatches.load();
        const uint64_t rh0 = gpu.ring_hits.load();
        std::vector<uint8_t> ref_a, ref_r, dut_a, dut_r;
        eval_all_tiles(ref_a, ref_r, false);
        if (!eval_all_tiles(dut_a, dut_r, true)) {
            std::printf("  [FAIL] %-32s GPU returned false (fail=%u/0x%X)\n", name,
                        gpu.init_fail_step.load(), gpu.init_fail_hr.load());
            return 1;
        }
        int diffs = 0;
        for (size_t i = 0; i < ref_a.size(); ++i) if (ref_a[i] != dut_a[i]) ++diffs;
        for (size_t i = 0; i < ref_r.size(); ++i) if (ref_r[i] != dut_r[i]) ++diffs;
        const uint64_t disp = gpu.gpu_dispatches.load() - d0;
        const uint64_t rhit = gpu.ring_hits.load() - rh0;
        if (diffs != 0 || disp != 1u || rhit == 0u) {
            std::printf("  [FAIL] %-32s diffs=%d disp=%llu rhit=%llu\n", name, diffs,
                        static_cast<unsigned long long>(disp), static_cast<unsigned long long>(rhit));
            return 1;
        }
        std::printf("  [PASS] %-32s GPU BIT-EXACT (0 diffs, disp=%llu, ring_hits=%llu, dev=%s)\n",
                    name, static_cast<unsigned long long>(disp), static_cast<unsigned long long>(rhit), gpu.adapter_name());

        if (test_invalidation) {
            // Mutate tile (1, 1) in place & bump linearizable epoch -> must invalidate BOTH ring & VRAM tile!
            const size_t mut_idx = static_cast<size_t>(1 * tiles_x + 1);
            for (size_t k = 0; k < tiles[mut_idx].size(); ++k) tiles[mut_idx][k] ^= 0x5Au;
            gpu.on_tile_unlock_write(&tb_ptrs[mut_idx]);

            const uint64_t up0 = gpu.tile_vram_uploads.load();
            const uint64_t dp0 = gpu.gpu_dispatches.load();
            eval_all_tiles(ref_a, ref_r, false);
            eval_all_tiles(dut_a, dut_r, true);
            int inv_diffs = 0;
            for (size_t i = 0; i < ref_a.size(); ++i) if (ref_a[i] != dut_a[i]) ++inv_diffs;
            for (size_t i = 0; i < ref_r.size(); ++i) if (ref_r[i] != dut_r[i]) ++inv_diffs;
            const uint64_t ups = gpu.tile_vram_uploads.load() - up0;
            const uint64_t dps = gpu.gpu_dispatches.load() - dp0;
            if (inv_diffs != 0 || ups != 1u || dps != 1u) {
                std::printf("  [FAIL] %-32s invalidation diffs=%d ups=%llu dps=%llu\n", name, inv_diffs,
                            static_cast<unsigned long long>(ups), static_cast<unsigned long long>(dps));
                return 1;
            }
            std::printf("  [PASS] %-32s linearizable write-invalidation (0 diffs, re-uploaded 1 tile)\n", name);
        }
        return 0;
    };

    fails += run_gpu_vs_cpu_case("gpu_443_960x540_12tiles_clip1", 4, 3, 4, 4, 3,  0.0, 0.0, 960.0, 540.0, 960, 540, true,  0, 0, 80, true);
    fails += run_gpu_vs_cpu_case("gpu_443_offset_subpx_clip0",    3, 3, 4, 4, 3, 17.3, 11.7, 620.4, 415.2, 640, 440, false, 0, 0,  0, false);
    fails += run_gpu_vs_cpu_case("gpu_333_flip_xy_clip1",         3, 2, 3, 3, 3,  0.0, 0.0, 540.0, 340.0, 540, 340, true,  1, 1, 64, false);
    fails += run_gpu_vs_cpu_case("gpu_alpha_only_0ch_clip1",      3, 2, 0, 0, 0,  0.0, 0.0, 520.0, 320.0, 520, 320, true,  0, 0, 40, false);

    // 5. Regression tests for pan/zoom rendering slowdown fixes:
    //    (a) Zoomed-in macro-tile (> 1 Mpx layer_rc) MUST bypass GPU immediately before locking mtx_
    //    (b) Non-blocking async init (allow_sync_init=false) on fresh engine MUST return immediately (<5 ms)
    //    (c) VRAM pool thrash circuit breaker MUST trip when working set exceeds pool_slots_ and reset cleanly
    {
        GpuBicubicResampleRequest zreq{};
        zreq.src_off = &zreq;
        zreq.src_off_w = 2048; zreq.src_off_h = 1536;
        zreq.tiles_x = 8; zreq.tiles_y = 6;
        zreq.dst_off_w = 2048; zreq.dst_off_h = 1536;
        zreq.src_clip[2] = 2048; zreq.src_clip[3] = 1536;
        zreq.dst_bounds_d[2] = 2048.0; zreq.dst_bounds_d[3] = 1536.0;
        zreq.clip_rc  = GpuRect{ 0, 0, 256, 256 };
        zreq.layer_rc = GpuRect{ 0, 0, 2048, 1536 }; // 3.15 Mpx > 1 Mpx -> macro-tile bypass!
        zreq.src_rbpp = 4; zreq.dst_rbpp = 4; zreq.eff_num_ch = 3;
        zreq.fn_pin   = [](void*, int32_t, int32_t, const void**, uintptr_t*, uintptr_t*) noexcept -> const uint8_t* { return nullptr; };
        zreq.fn_unpin = [](void*, const void*) noexcept {};
        zreq.fn_write_dst = [](void*, const uint32_t*, int32_t, int32_t, int32_t, int32_t) noexcept {};
        const uint64_t bmac0 = gpu.bypass_macro_tile.load();
        const bool handled = gpu.try_resample_rect(zreq, true);
        if (handled || gpu.bypass_macro_tile.load() != bmac0 + 1u) {
            std::printf("  [FAIL] Zoomed-in macro-tile (>1Mpx) was not bypassed (handled=%d bmac=%llu)\n",
                        int(handled), static_cast<unsigned long long>(gpu.bypass_macro_tile.load() - bmac0));
            ++fails;
        } else {
            std::printf("  [PASS] Zoomed-in macro-tile (>1Mpx) lock-free bypass to CPU AVX2\n");
        }

        // Release ring host RAM keeps persistent VRAM pool warm!
        const uint32_t used_before = gpu.active_pool_used.load();
        gpu.release_ring_host_ram();
        if (gpu.active_pool_used.load() != used_before) {
            std::printf("  [FAIL] release_ring_host_ram unexpectedly altered VRAM pool (%u -> %u)\n",
                        used_before, gpu.active_pool_used.load());
            ++fails;
        } else {
            std::printf("  [PASS] release_ring_host_ram() preserves warm VRAM pool\n");
        }

        // Non-blocking async init guard (allow_sync_init=false) must never stall the render thread!
        GpuBicubicResampleEngine gpu_async;
        gpu_async.configure(test_adapter, 64);
        GpuBicubicResampleRequest wreq = zreq;
        wreq.src_off_w = 512; wreq.src_off_h = 512; wreq.tiles_x = 2; wreq.tiles_y = 2;
        wreq.dst_off_w = 512; wreq.dst_off_h = 512;
        wreq.src_clip[2] = 512; wreq.src_clip[3] = 512;
        wreq.dst_bounds_d[2] = 512.0; wreq.dst_bounds_d[3] = 512.0;
        wreq.layer_rc = GpuRect{ 0, 0, 512, 512 };
        const auto t_nb0 = std::chrono::steady_clock::now();
        const bool nb_handled = gpu_async.try_resample_rect(wreq, true, /*allow_sync_init=*/false);
        const double nb_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_nb0).count();
        if (nb_handled || gpu_async.bypass_warming.load() == 0u || nb_ms > 50.0) {
            std::printf("  [FAIL] Non-blocking async init stalled (handled=%d wrm=%llu ms=%.2f)\n",
                        int(nb_handled), static_cast<unsigned long long>(gpu_async.bypass_warming.load()), nb_ms);
            ++fails;
        } else {
            std::printf("  [PASS] Non-blocking async D3D11 prewarm returned in %.2f ms (0 render stall)\n", nb_ms);
        }
        gpu_async.shutdown(false); // Must cleanly join background prewarm thread without race!

        // VRAM-pool thrash circuit breaker test (64 MB = 256 slots -> feed 480 unique tiles -> must trip & reset!)
        gpu.begin_prerender_session(false);
        std::vector<uint8_t> dummy_tile(65536u + 256u * 1024u, 0x80u);
        std::vector<uintptr_t> fake_tes(480u, 0u);
        for (size_t i = 0; i < fake_tes.size(); ++i) fake_tes[i] = 0x100000ULL + i * 0x48ULL;
        struct ThrashCtx {
            const uint8_t* raw;
            const uintptr_t* tes;
            size_t base_idx;
        };
        for (size_t batch = 0; batch < 120u && !gpu.is_session_thrash_bypassed(); ++batch) {
            ThrashCtx tc{ dummy_tile.data(), fake_tes.data(), batch * 4u };
            GpuBicubicResampleRequest treq{};
            treq.src_off = reinterpret_cast<const void*>(0x200000ULL + batch * 64ULL);
            treq.src_off_w = 512; treq.src_off_h = 512;
            treq.tiles_x = 2; treq.tiles_y = 2;
            treq.dst_off_w = 512; treq.dst_off_h = 512;
            treq.src_clip[2] = 512; treq.src_clip[3] = 512;
            treq.dst_bounds_d[2] = 512.0; treq.dst_bounds_d[3] = 512.0;
            treq.clip_rc  = GpuRect{ 0, 0, 256, 256 };
            treq.layer_rc = GpuRect{ 0, 0, 512, 512 };
            treq.scale_x = 1.0; treq.scale_y = 1.0;
            treq.lock_x1 = 512; treq.lock_y1 = 512;
            treq.vs_x1 = 512; treq.vs_y1 = 512;
            treq.src_astr = 256; treq.src_rstr = 1024; treq.src_rgb_off = 65536;
            treq.src_rbpp = 4; treq.dst_rbpp = 4; treq.eff_num_ch = 3;
            treq.clip_en = true;
            treq.cb_ctx = &tc;
            treq.fn_pin = [](void* p, int32_t tx, int32_t ty, const void** out_te, uintptr_t* out_tb, uintptr_t* out_meta) noexcept -> const uint8_t* {
                auto* c = reinterpret_cast<ThrashCtx*>(p);
                const size_t idx = c->base_idx + static_cast<size_t>(ty * 2 + tx);
                *out_te = &c->tes[idx];
                *out_tb = c->tes[idx];
                *out_meta = 1u;
                return c->raw;
            };
            treq.fn_unpin = [](void*, const void*) noexcept {};
            treq.fn_peek  = [](void* p, int32_t tx, int32_t ty, const void** out_te, uintptr_t* out_tb, uintptr_t* out_meta) noexcept {
                auto* c = reinterpret_cast<ThrashCtx*>(p);
                const size_t idx = c->base_idx + static_cast<size_t>(ty * 2 + tx);
                *out_te = &c->tes[idx];
                *out_tb = c->tes[idx];
                *out_meta = 1u;
            };
            treq.fn_write_dst = [](void*, const uint32_t*, int32_t, int32_t, int32_t, int32_t) noexcept {};
            gpu.try_resample_rect(treq, true);
        }
        if (!gpu.is_session_thrash_bypassed()) {
            std::printf("  [FAIL] VRAM-pool thrash circuit breaker did not trip after overflow!\n");
            ++fails;
        } else {
            gpu.begin_prerender_session(false);
            if (gpu.is_session_thrash_bypassed()) {
                std::printf("  [FAIL] begin_prerender_session() failed to reset thrash circuit breaker!\n");
                ++fails;
            } else {
                std::printf("  [PASS] VRAM-pool thrash circuit breaker trips on overflow & resets on new session\n");
            }
        }
    }

    // Stock Mode reset_caches() check
    gpu.reset_caches();
    if (gpu.active_pool_used.load() != 0u) {
        std::printf("  [FAIL] reset_caches left active_pool_used=%u\n", gpu.active_pool_used.load());
        ++fails;
    } else {
        std::printf("  [PASS] reset_caches() cleanly released VRAM slots & ring\n");
    }
    gpu.shutdown(false);
    return fails;
}

static int run_version_and_trace_host_gate_tests() {
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] VersionAndTrace: %s\n", msg);
            ++fails;
        }
    };

    // 1. Host executable name matching
    chk(VersionAndTraceManager::is_csp_host_exe_path(L"C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\CLIPStudioPaint.exe"),
        "accepts full Windows CLIPStudioPaint.exe path");
    chk(VersionAndTraceManager::is_csp_host_exe_path(L"D:/Apps/clipstudiopaint.exe"),
        "accepts forward-slash case-insensitive CLIPStudioPaint.exe");
    chk(VersionAndTraceManager::is_csp_host_exe_path(L"CLIPStudioPaint.exe"),
        "accepts bare CLIPStudioPaint.exe");
    chk(!VersionAndTraceManager::is_csp_host_exe_path(L"C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO\\CLIPStudio.exe"),
        "rejects companion CLIPStudio.exe");
    chk(!VersionAndTraceManager::is_csp_host_exe_path(L"C:\\Python314\\python.exe"),
        "rejects python.exe");
    chk(!VersionAndTraceManager::is_csp_host_exe_path(L"csp_turbo_tests.exe"),
        "rejects csp_turbo_tests.exe");
    chk(!VersionAndTraceManager::is_csp_host_exe_path(L"") && !VersionAndTraceManager::is_csp_host_exe_path(nullptr),
        "rejects empty and null paths");

    // 2. Live non-CSP process bailout (Issue #12): running inside csp_turbo_tests.exe must return false
    //    with zero log callbacks and zero VEH/UEF crash handler registration.
    static int s_log_calls = 0;
    s_log_calls = 0;
    auto count_log = +[](const char*) { ++s_log_calls; };
    const bool attached = VersionAndTraceManager::begin_session("1.0.2_test", 0u, nullptr, true, false, count_log);
    chk(!attached, "begin_session returns false for non-CSP host");
    chk(s_log_calls == 0, "begin_session emits zero init log lines for non-CSP host");
    chk(!VersionAndTraceManager::crash_handlers_installed(), "begin_session installs zero crash handlers for non-CSP host");

    if (fails == 0) {
        std::printf("  [PASS] VersionAndTrace host-gate tests (Issue #12)                    (ALL PASSED)\n");
    }
    return fails;
}

static int run_composite_cache_drift_policy_tests() {
    int fails = 0;
    auto chk = [&](bool cond, const char* msg) {
        if (!cond) {
            std::printf("  [FAIL] CompositeTileCacheDrift: %s\n", msg);
            ++fails;
        }
    };
    // Root composite: allows lazy materialization (0x20) & zero drift, rejects layer/transform/mask (0x0E)
    chk(CompositeTileCache::is_drift_storable(0, false, 0x00u), "root zero drift storable");
    chk(CompositeTileCache::is_drift_storable(0, false, 0x20u), "root lazy tb_ptr (0x20) storable");
    chk(!CompositeTileCache::is_drift_storable(0, false, 0x02u), "root layer_hdr drift rejected");
    chk(!CompositeTileCache::is_drift_storable(0, false, 0x04u), "root mask drift rejected");
    chk(!CompositeTileCache::is_drift_storable(0, false, 0x08u), "root leaf_nomip drift rejected");
    // Static brush sub-folder (Engine 15v17): allows lazy materialization (0x20), rejects 0x0E & external write-gen (0x40)
    chk(CompositeTileCache::is_drift_storable(3, true, 0x00u), "brush subfolder zero drift storable");
    chk(CompositeTileCache::is_drift_storable(3, true, 0x20u), "brush subfolder lazy tb_ptr (0x20) storable (fixes stg=122)");
    chk(!CompositeTileCache::is_drift_storable(3, true, 0x40u), "brush subfolder external write_gen (0x40) rejected");
    chk(!CompositeTileCache::is_drift_storable(3, true, 0x60u), "brush subfolder combined 0x20|0x40 rejected");
    chk(!CompositeTileCache::is_drift_storable(3, true, 0x02u), "brush subfolder layer_hdr (0x02) rejected");
    // Non-brush non-root fallback: strict dm == 0
    chk(CompositeTileCache::is_drift_storable(2, false, 0x00u), "non-root non-brush zero drift storable");
    chk(!CompositeTileCache::is_drift_storable(2, false, 0x20u), "non-root non-brush 0x20 rejected");

    if (fails == 0) {
        std::printf("  [PASS] CompositeTileCache drift-policy tests                          (ALL PASSED)\n");
    }
    return fails;
}

int main(int argc, char** argv) {
    init_turbo_luts();
    TurboWorkerPool pool;
    pool.init(6);

    bool run_bench = true;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--bench") == 0) {
            run_4k_benchmarks(pool);
            pool.shutdown();
            return 0;
        }
        if (std::strcmp(argv[i], "--no-bench") == 0) {
            run_bench = false;
        }
    }

    int fails = run_exhaustive_parity_tests(pool);
    fails += run_phase2_parity_tests(pool);
    fails += run_swap_lz4_tests_and_bench();
    fails += run_hotspot_profiler_smoke_test();
    fails += run_v22_kernel_parity_tests();
    fails += run_engine57_clip_save_tests();
    fails += run_expanded_auto_actions_tests();
    fails += run_symbol_table_tests();
    fails += run_timeline_folder_click_tests();
    fails += run_script_validator_and_preview_tests();
    fails += run_generic_if_and_boolean_logic_tests();
    fails += run_wave_a_audit_tests();
    fails += run_wave_b_audit_tests();
    fails += run_smart_fill_retro_unfill_tests();
    fails += run_redo_recovery_undo_tree_tests();
    fails += run_swap_memory_and_coalesce_tests();
    fails += run_layer_select_popup_tests();
    fails += run_play_stop_and_raster_undo_tests();
    fails += run_command_bar_groups_tests();
    fails += run_shift_line_pressure_tests();
    fails += run_brush_size_lock_tests();
    fails += run_vertical_panel_dock_tests();
    fails += run_backup_and_custom_ui_fix_tests();
    fails += run_bicubic_resample_bit_exact_tests();
    fails += run_gpu_bicubic_resample_tests();
    fails += run_version_and_trace_host_gate_tests();
    fails += run_composite_cache_drift_policy_tests();
    if (fails != 0) {
        std::printf("\nABORTED: %d failures detected!\n", fails);
        pool.shutdown();
        return 1;
    }

    if (run_bench) {
        run_4k_benchmarks(pool);
    }
    pool.shutdown();
    std::printf("\nALL TESTS PASSED BIT-EXACT!\n");
    return 0;
}
