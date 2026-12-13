#pragma once

#include <cstddef>
#include <cstdint>

namespace csp_turbo {

// Exact layout of Planeswalker::PWBlockRender verified from CLIPStudioPaint.exe (SHA-256 6a80a8ff...)
// Constructor @ 0x1433F20C0, Destructor delete size = 0xC8 @ 0x1433F2198.
struct alignas(8) PWBlockRender {
    void*     vtable;               // +0x00 (0x14463D928)
    uint8_t*  src_rgb;              // +0x08
    uint8_t*  src_alpha;            // +0x10
    uint8_t*  dst_rgb;              // +0x18
    uint8_t*  dst_alpha;            // +0x20
    uint8_t*  mask;                 // +0x28 (nullable)
    int32_t   width;                // +0x30 (in source pixels when downsample_step > 1)
    int32_t   height;               // +0x34 (in source pixels when downsample_step > 1)
    int32_t   aligned8;             // +0x38 (1 when x0 & x1 are 8-pixel aligned)
    int32_t   dst_mode;             // +0x3C (downsample_step: 1 = 1:1, 2/4/8... = zoomed-out NxN box filter)
    int32_t   downsample_shift;     // +0x40 (2*log2(downsample_step): 2 for step=2, 4 for step=4, ...)
    int32_t   blend_mode;           // +0x44 (0..37 jump-table index; 0=Normal, 2=Multiply, 30=Copy)
    int32_t   opacity;              // +0x48 (0..256, 0x100 = 100%)
    int32_t   composite_alpha;      // +0x4C (1 = write dst_alpha, 0 = preserve)
    int32_t   use_layer_color;      // +0x50 (1 = Light Table / Onion Skin / Layer Color tint)
    int32_t   sub_color[3];         // +0x54..+0x5C (R,G,B for lum==0 / dark ink)
    int32_t   main_color[3];        // +0x60..+0x68 (R,G,B for lum==255 / light/paper, init 255,255,255)
    int32_t   tone_mode;            // +0x6C (0=Color, 1=Grayscale expr, 2=Monochrome expr)
    int32_t   draw_black;           // +0x70 (Grayscale/Monochrome draw-black flag)
    int32_t   draw_white;           // +0x74 (Grayscale/Monochrome draw-white flag)
    int32_t   tone_flag_78;         // +0x78
    int32_t   color_threshold;      // +0x7C (Monochrome color threshold 0..255)
    int32_t   alpha_threshold;      // +0x80 (Alpha threshold 0..255)
    int32_t   alpha_threshold_en;   // +0x84
    int32_t   tone_flag_88;         // +0x88 (apply opacity before alpha threshold in mono)
    int32_t   mask_threshold_en;    // +0x8C
    int32_t   mask_threshold;       // +0x90
    uint32_t  src_format_flags;     // +0x94 (0x20=RGB, 0x10=Gray)
    uint32_t  dst_format_flags;     // +0x98 (0x21=RGB, 0x10=Gray, 1=Alpha)
    int32_t   field_9C;             // +0x9C
    int32_t   field_A0;             // +0xA0
    int32_t   field_A4;             // +0xA4
    int32_t   src_rgb_stride;       // +0xA8
    int32_t   src_alpha_stride;     // +0xAC
    int32_t   dst_rgb_stride;       // +0xB0
    int32_t   dst_alpha_stride;     // +0xB4
    int32_t   mask_stride;          // +0xB8
    int32_t   src_bpp;              // +0xBC
    int32_t   dst_bpp;              // +0xC0
    int32_t   pad_C4;               // +0xC4
};

static_assert(sizeof(PWBlockRender) == 0xC8, "PWBlockRender must be exactly 0xC8 bytes");
static_assert(offsetof(PWBlockRender, width) == 0x30);
static_assert(offsetof(PWBlockRender, dst_mode) == 0x3C);
static_assert(offsetof(PWBlockRender, downsample_shift) == 0x40);
static_assert(offsetof(PWBlockRender, blend_mode) == 0x44);
static_assert(offsetof(PWBlockRender, opacity) == 0x48);
static_assert(offsetof(PWBlockRender, composite_alpha) == 0x4C);
static_assert(offsetof(PWBlockRender, use_layer_color) == 0x50);
static_assert(offsetof(PWBlockRender, sub_color) == 0x54);
static_assert(offsetof(PWBlockRender, main_color) == 0x60);
static_assert(offsetof(PWBlockRender, tone_mode) == 0x6C);
static_assert(offsetof(PWBlockRender, draw_black) == 0x70);
static_assert(offsetof(PWBlockRender, color_threshold) == 0x7C);
static_assert(offsetof(PWBlockRender, alpha_threshold_en) == 0x84);
static_assert(offsetof(PWBlockRender, mask_threshold_en) == 0x8C);
static_assert(offsetof(PWBlockRender, src_format_flags) == 0x94);
static_assert(offsetof(PWBlockRender, dst_format_flags) == 0x98);
static_assert(offsetof(PWBlockRender, src_rgb_stride) == 0xA8);
static_assert(offsetof(PWBlockRender, src_bpp) == 0xBC);
static_assert(offsetof(PWBlockRender, dst_bpp) == 0xC0);

// Phase 1 reference scalar kernels matching CLIPStudioPaint.exe disassembly instruction-for-instruction
void ref_normal_rgb_100_alpha1(PWBlockRender* br);
void ref_normal_rgb_100_alpha0(PWBlockRender* br);
void ref_normal_rgb_opacity(PWBlockRender* br);
void ref_normal_rgb_masked(PWBlockRender* br);
void ref_multiply_rgb_fast(PWBlockRender* br);
void ref_template_blend_rgb(PWBlockRender* br, int32_t blend_mode);

// Phase 2 reference scalar kernels (Light Table / Layer Color, Grayscale, Copy Mode 30, Zoom-out, Alpha-only)
void ref_normal_rgb_layer_color(PWBlockRender* br);
uint32_t ref_rgb_luminance_exported(uint32_t r, uint32_t g, uint32_t b); // 0x1421267E0 (PR 1D T8)
uint32_t ref_rgb_luminance_round_exported(uint32_t r, uint32_t g, uint32_t b); // span 0x142533780 (PR 2A T9)
void ref_normal_gray_plain(PWBlockRender* br);
void ref_normal_gray_layer_color(PWBlockRender* br);
void ref_copy_mode30_full(PWBlockRender* br);
void ref_copy_mode30_blend(PWBlockRender* br);
void ref_normal_zoomout_rgb(PWBlockRender* br);
void ref_copy_mode30_zoomout_rgb(PWBlockRender* br);
void ref_normal_alpha_only(PWBlockRender* br);
void ref_alpha_only_to_rgb(PWBlockRender* br);
void ref_alpha_only_to_rgb_behind(PWBlockRender* br);

// Phase 1 optimized AVX2 + LUT kernels (arbitrary width supported!)
void init_turbo_luts();
void avx2_normal_rgb_100_alpha1(PWBlockRender* br);
void avx2_normal_rgb_100_alpha0(PWBlockRender* br);
void avx2_normal_rgb_opacity(PWBlockRender* br);
void avx2_normal_rgb_masked(PWBlockRender* br);
void avx2_multiply_rgb_fast(PWBlockRender* br);
bool avx2_template_blend_rgb(PWBlockRender* br, int32_t blend_mode);

// Phase 2 optimized AVX2 + LUT kernels (bit-exact with Phase 2 references)
void avx2_normal_rgb_layer_color(PWBlockRender* br);
void avx2_normal_gray_plain(PWBlockRender* br);
void avx2_normal_gray_layer_color(PWBlockRender* br);
void avx2_copy_mode30_full(PWBlockRender* br);
void avx2_copy_mode30_blend(PWBlockRender* br);
void avx2_normal_zoomout_rgb(PWBlockRender* br);
void avx2_copy_mode30_zoomout_rgb(PWBlockRender* br);
void avx2_normal_alpha_only(PWBlockRender* br);
void avx2_alpha_only_to_rgb(PWBlockRender* br);
void avx2_alpha_only_to_rgb_behind(PWBlockRender* br);

// Helper: returns true if blend_mode is accelerated by avx2_template_blend_rgb
inline bool is_accelerated_template_mode(int32_t mode) {
    switch (mode) {
        case 1:  // Darken
        case 4:  // Linear Burn
        case 5:  // Subtract
        case 7:  // Lighten
        case 8:  // Screen
        case 11: // Add
        case 12: // Add (Glow)
        case 14: // Overlay
        case 16: // Hard Light
        case 21: // Difference
            return true;
        default:
            return false;
    }
}

using KernelFn = void(*)(PWBlockRender*);

} // namespace csp_turbo
