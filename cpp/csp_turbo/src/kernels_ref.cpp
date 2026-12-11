#include "pw_block_render.hpp"

#include <cstring>

namespace csp_turbo {

// Exact reference matching CLIPStudioPaint.exe @ 0x143402B10
void ref_normal_rgb_100_alpha1(PWBlockRender* br) {
    const int64_t groups = br->width >> 3;
    if (br->height <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0, da8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            std::memcpy(&da8, dst_a_row + g * 8, 8);
            if (da8 == 0) {
                std::memcpy(dst_rgb_row + g * 32, src_rgb_row + g * 32, 32);
                std::memcpy(dst_a_row + g * 8, &sa8, 8);
                continue;
            }
            if (sa8 == 0xFFFFFFFFFFFFFFFFULL) {
                std::memcpy(dst_rgb_row + g * 32, src_rgb_row + g * 32, 32);
                uint64_t ones = 0xFFFFFFFFFFFFFFFFULL;
                std::memcpy(dst_a_row + g * 8, &ones, 8);
                continue;
            }
            const int64_t x0 = g * 8;
            for (int64_t x = x0; x < x0 + 8; ++x) {
                const uint32_t sa = src_a_row[x];
                if (sa == 0) continue;
                const uint8_t* sp = src_rgb_row + x * 4;
                uint8_t*       dp = dst_rgb_row + x * 4;
                if (sa == 255) {
                    dst_a_row[x] = 255;
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    continue;
                }
                const uint32_t da = dst_a_row[x];
                if (da == 0) {
                    dst_a_row[x] = static_cast<uint8_t>(sa);
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    continue;
                }
                uint32_t t = (sa * 257u + 1u) >> 1;
                if (da < 255) {
                    const uint32_t t255 = t * 255u;
                    const uint32_t out_a = ((32768u - t) * da + t255) >> 15;
                    t = t255 / out_a;
                    dst_a_row[x] = static_cast<uint8_t>(out_a);
                }
                const uint32_t inv_t = 32768u - t;
                dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv_t + 16384u) >> 15);
                dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv_t + 16384u) >> 15);
                dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv_t + 16384u) >> 15);
            }
        }
        for (int64_t x = groups * 8; x < br->width; ++x) {
            const uint32_t sa = src_a_row[x];
            if (sa == 0) continue;
            const uint8_t* sp = src_rgb_row + x * 4;
            uint8_t*       dp = dst_rgb_row + x * 4;
            if (sa == 255) {
                dst_a_row[x] = 255;
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                continue;
            }
            const uint32_t da = dst_a_row[x];
            if (da == 0) {
                dst_a_row[x] = static_cast<uint8_t>(sa);
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                continue;
            }
            uint32_t t = (sa * 257u + 1u) >> 1;
            if (da < 255) {
                const uint32_t t255 = t * 255u;
                const uint32_t out_a = ((32768u - t) * da + t255) >> 15;
                t = t255 / out_a;
                dst_a_row[x] = static_cast<uint8_t>(out_a);
            }
            const uint32_t inv_t = 32768u - t;
            dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv_t + 16384u) >> 15);
            dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv_t + 16384u) >> 15);
            dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv_t + 16384u) >> 15);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// Exact reference matching CLIPStudioPaint.exe @ 0x143402860
void ref_normal_rgb_100_alpha0(PWBlockRender* br) {
    const int64_t groups = br->width >> 3;
    if (br->height <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    const uint8_t* dst_a_row   = br->dst_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0, da8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            std::memcpy(&da8, dst_a_row + g * 8, 8);
            if (da8 == 0) continue;
            if (sa8 == 0xFFFFFFFFFFFFFFFFULL) {
                std::memcpy(dst_rgb_row + g * 32, src_rgb_row + g * 32, 32);
                continue;
            }
            const int64_t x0 = g * 8;
            for (int64_t x = x0; x < x0 + 8; ++x) {
                const uint32_t sa = src_a_row[x];
                if (sa == 0 || dst_a_row[x] == 0) continue;
                const uint8_t* sp = src_rgb_row + x * 4;
                uint8_t*       dp = dst_rgb_row + x * 4;
                if (sa == 255) {
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                } else {
                    const uint32_t t = (sa * 257u + 1u) >> 1;
                    const uint32_t inv_t = 32768u - t;
                    dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv_t + 16384u) >> 15);
                    dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv_t + 16384u) >> 15);
                    dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv_t + 16384u) >> 15);
                }
            }
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// Exact reference matching CLIPStudioPaint.exe @ 0x143402290 (alpha_threshold_en == 0)
void ref_normal_rgb_opacity(PWBlockRender* br) {
    const int64_t groups = br->width >> 3;
    if (br->height <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const int32_t  opacity     = br->opacity;
    const int32_t  comp_a      = br->composite_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            const int64_t x0 = g * 8;
            for (int64_t x = x0; x < x0 + 8; ++x) {
                const uint32_t raw_sa = src_a_row[x];
                if (raw_sa == 0) continue;
                const uint32_t sa = static_cast<uint32_t>((static_cast<int32_t>(raw_sa) * opacity) / 256);
                const uint8_t* sp = src_rgb_row + x * 4;
                uint8_t*       dp = dst_rgb_row + x * 4;
                if (sa >= 255u) {
                    if (comp_a) dst_a_row[x] = static_cast<uint8_t>(sa);
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    continue;
                }
                const uint32_t da = dst_a_row[x];
                if (da == 0) {
                    if (comp_a) {
                        dst_a_row[x] = static_cast<uint8_t>(sa);
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                    }
                    continue;
                }
                uint32_t t = (sa * 257u + 1u) >> 1;
                if (comp_a && da < 255u) {
                    const uint32_t t255 = t * 255u;
                    const uint32_t out_a = ((32768u - t) * da + t255) >> 15;
                    t = t255 / out_a;
                    dst_a_row[x] = static_cast<uint8_t>(out_a);
                }
                const uint32_t inv_t = 32768u - t;
                dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv_t + 16384u) >> 15);
                dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv_t + 16384u) >> 15);
                dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv_t + 16384u) >> 15);
            }
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// Exact reference matching CLIPStudioPaint.exe @ 0x143402510 (mask_threshold_en == 0, alpha_threshold_en == 0)
void ref_normal_rgb_masked(PWBlockRender* br) {
    const int64_t groups = br->width >> 3;
    if (br->height <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;
    const int32_t  opacity     = br->opacity;
    const int32_t  comp_a      = br->composite_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0, mk8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            std::memcpy(&mk8, mask_row + g * 8, 8);
            if (mk8 == 0) continue;
            const int64_t x0 = g * 8;
            for (int64_t x = x0; x < x0 + 8; ++x) {
                const uint32_t raw_sa = src_a_row[x];
                if (raw_sa == 0) continue;
                const uint32_t mk = mask_row[x];
                if (mk == 0) continue;
                uint32_t sa = static_cast<uint32_t>((static_cast<int32_t>(raw_sa) * opacity) / 256);
                sa = (sa * mk) / 255u; // exact match for mul 0x80808081; shr edx, 7
                const uint8_t* sp = src_rgb_row + x * 4;
                uint8_t*       dp = dst_rgb_row + x * 4;
                if (sa >= 255u) {
                    if (comp_a) dst_a_row[x] = static_cast<uint8_t>(sa);
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    continue;
                }
                const uint32_t da = dst_a_row[x];
                if (da == 0) {
                    if (comp_a) {
                        dst_a_row[x] = static_cast<uint8_t>(sa);
                        dp[0] = sp[0];
                        dp[1] = sp[1];
                        dp[2] = sp[2];
                    }
                    continue;
                }
                uint32_t t = (sa * 257u + 1u) >> 1;
                if (comp_a && da < 255u) {
                    const uint32_t t255 = t * 255u;
                    const uint32_t out_a = ((32768u - t) * da + t255) >> 15;
                    t = t255 / out_a;
                    dst_a_row[x] = static_cast<uint8_t>(out_a);
                }
                const uint32_t inv_t = 32768u - t;
                dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv_t + 16384u) >> 15);
                dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv_t + 16384u) >> 15);
                dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv_t + 16384u) >> 15);
            }
        }
        for (int64_t x = groups * 8; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0) continue;
            const uint32_t mk = mask_row[x];
            if (mk == 0) continue;
            uint32_t sa = static_cast<uint32_t>((static_cast<int32_t>(raw_sa) * opacity) / 256);
            sa = (sa * mk) / 255u;
            if (sa == 0) continue;
            const uint8_t* sp = src_rgb_row + x * 4;
            uint8_t*       dp = dst_rgb_row + x * 4;
            if (sa >= 255u) {
                if (comp_a) dst_a_row[x] = static_cast<uint8_t>(sa);
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                continue;
            }
            const uint32_t da = dst_a_row[x];
            if (da == 0) {
                if (comp_a) {
                    dst_a_row[x] = static_cast<uint8_t>(sa);
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                }
                continue;
            }
            uint32_t t = (sa * 257u + 1u) >> 1;
            if (comp_a && da < 255u) {
                const uint32_t t255 = t * 255u;
                const uint32_t out_a = ((32768u - t) * da + t255) >> 15;
                t = t255 / out_a;
                dst_a_row[x] = static_cast<uint8_t>(out_a);
            }
            const uint32_t inv_t = 32768u - t;
            dp[0] = static_cast<uint8_t>((sp[0] * t + dp[0] * inv_t + 16384u) >> 15);
            dp[1] = static_cast<uint8_t>((sp[1] * t + dp[1] * inv_t + 16384u) >> 15);
            dp[2] = static_cast<uint8_t>((sp[2] * t + dp[2] * inv_t + 16384u) >> 15);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        mask_row    += br->mask_stride;
    }
}

// Exact reference matching CLIPStudioPaint.exe @ 0x1433FDEE0 (Mode 2: Multiply RGB fast path)
void ref_multiply_rgb_fast(PWBlockRender* br) {
    const int64_t groups = br->width >> 3;
    if (br->height <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const int32_t  opacity     = br->opacity;
    const int32_t  comp_a      = br->composite_alpha;

    for (int32_t y = 0; y < br->height; ++y) {
        auto blend_px = [&](int64_t x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0) return;
            const int32_t sa = (static_cast<int32_t>(raw_sa) * opacity) / 256;
            const uint32_t da = dst_a_row[x];
            const uint8_t* sp = src_rgb_row + x * 4;
            uint8_t*       dp = dst_rgb_row + x * 4;
            if (da == 0) {
                if (comp_a) {
                    dp[2] = sp[2];
                    dp[1] = sp[1];
                    dp[0] = sp[0];
                    dst_a_row[x] = static_cast<uint8_t>(sa);
                }
                return;
            }
            const int32_t eff_da = comp_a ? static_cast<int32_t>(da) : 255;
            if (sa >= 255) {
                for (int c = 2; c >= 0; --c) {
                    const int32_t s = sp[c];
                    const int32_t d = dp[c];
                    const uint32_t v = static_cast<uint32_t>(((d - 255) * eff_da + 65025) * s + 32512);
                    dp[c] = static_cast<uint8_t>(v / 65025u);
                }
                if (comp_a) dst_a_row[x] = 255;
            } else {
                const int32_t out_a = eff_da + ((255 - eff_da) * sa + 127) / 255;
                if (comp_a) dst_a_row[x] = static_cast<uint8_t>(out_a);
                const int64_t denom = static_cast<int64_t>(out_a) * 65025LL;
                const int64_t half  = denom >> 1;
                for (int c = 2; c >= 0; --c) {
                    const int32_t s = sp[c];
                    const int32_t d = dp[c];
                    const int32_t term = s * 65025 - ((s - 255) * sa + 65025) * d;
                    const int64_t num  = static_cast<int64_t>(term) * eff_da + half;
                    const int32_t q    = static_cast<int32_t>(num / denom);
                    const int32_t res  = s - q;
                    dp[c] = (res < 255) ? static_cast<uint8_t>(res) : 255;
                }
            }
        };
        for (int64_t g = 0; g < groups; ++g) {
            uint64_t sa8 = 0;
            std::memcpy(&sa8, src_a_row + g * 8, 8);
            if (sa8 == 0) continue;
            const int64_t x0 = g * 8;
            for (int64_t x = x0; x < x0 + 8; ++x) {
                blend_px(x);
            }
        }
        for (int64_t x = groups * 8; x < br->width; ++x) {
            blend_px(x);
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
    }
}

// Exact scalar reference matching CLIPStudioPaint.exe template blend modes
// (1=Darken, 4=Linear Burn, 5=Subtract, 7=Lighten, 8=Screen, 11=Add, 12=Add Glow,
//  14=Overlay, 16=Hard Light, 21=Difference)
static inline uint32_t ref_blend_channel(int32_t mode, uint32_t s, uint32_t d) {
    switch (mode) {
        case 1:  return (s < d) ? s : d;                                               // Darken
        case 4:  return (s + d > 255u) ? (s + d - 255u) : 0u;                          // Linear Burn
        case 5:  return (d > s) ? (d - s) : 0u;                                        // Subtract
        case 7:  return (s > d) ? s : d;                                               // Lighten
        case 8:  return s + d - ((s * d + 127u) / 255u);                               // Screen
        case 11: return (s + d < 255u) ? (s + d) : 255u;                               // Add
        case 12: return s + d;                                                         // Add (Glow) - clamped after step 1
        case 14:                                                                       // Overlay
            if (d < 128u) return (2u * s * d + 127u) / 255u;
            return 2u * (s + d - ((s * d + 127u) / 255u)) - 255u;
        case 16:                                                                       // Hard Light
            if (s < 128u) return (2u * s * d + 127u) / 255u;
            return 2u * (s + d - ((s * d + 127u) / 255u)) - 255u;
        case 21: return (d > s) ? (d - s) : (s - d);                                   // Difference
        default: return s;
    }
}

void ref_template_blend_rgb(PWBlockRender* br, int32_t blend_mode) {
    if (br->height <= 0 || br->width <= 0) return;

    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;
    const int32_t  opacity     = br->opacity;
    const int32_t  comp_a      = br->composite_alpha;
    const bool     additive_a  = (blend_mode == 8 || blend_mode == 16);
    const bool     clamp_after = (blend_mode == 12);

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            const uint32_t raw_sa = src_a_row[x];
            if (raw_sa == 0) continue;
            uint32_t mk = 255u;
            if (mask_row) {
                mk = mask_row[x];
                if (mk == 0) continue;
            }
            uint32_t sa = static_cast<uint32_t>((static_cast<int32_t>(raw_sa) * opacity) / 256);
            if (mask_row) {
                sa = (sa * mk) / 255u;
            }

            const uint8_t* sp = src_rgb_row + x * 4;
            uint8_t*       dp = dst_rgb_row + x * 4;
            const uint32_t da = dst_a_row[x];

            if (da == 0) {
                if (comp_a) {
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                    dst_a_row[x] = static_cast<uint8_t>(sa);
                }
                continue;
            }

            uint32_t b0 = ref_blend_channel(blend_mode, sp[0], dp[0]);
            uint32_t b1 = ref_blend_channel(blend_mode, sp[1], dp[1]);
            uint32_t b2 = ref_blend_channel(blend_mode, sp[2], dp[2]);

            if (da >= 255u || comp_a == 0) {
                if (sa >= 255u) {
                    dp[0] = static_cast<uint8_t>(b0 > 255u ? 255u : b0);
                    dp[1] = static_cast<uint8_t>(b1 > 255u ? 255u : b1);
                    dp[2] = static_cast<uint8_t>(b2 > 255u ? 255u : b2);
                } else {
                    const uint32_t t = (sa * 257u + 1u) >> 1;
                    const uint32_t inv_t = 32768u - t;
                    uint32_t o0 = (b0 * t + dp[0] * inv_t + 16384u) >> 15;
                    uint32_t o1 = (b1 * t + dp[1] * inv_t + 16384u) >> 15;
                    uint32_t o2 = (b2 * t + dp[2] * inv_t + 16384u) >> 15;
                    if (clamp_after) {
                        if (o0 > 255u) o0 = 255u;
                        if (o1 > 255u) o1 = 255u;
                        if (o2 > 255u) o2 = 255u;
                    }
                    dp[0] = static_cast<uint8_t>(o0);
                    dp[1] = static_cast<uint8_t>(o1);
                    dp[2] = static_cast<uint8_t>(o2);
                }
            } else {
                const uint32_t oa = (sa * 255u + (255u - sa) * da + 127u) / 255u;
                const uint32_t w1 = (sa << 15) / oa;
                const uint32_t iw1 = 32768u - w1;
                uint32_t m0 = (b0 * w1 + dp[0] * iw1 + 16384u) >> 15;
                uint32_t m1 = (b1 * w1 + dp[1] * iw1 + 16384u) >> 15;
                uint32_t m2 = (b2 * w1 + dp[2] * iw1 + 16384u) >> 15;
                if (clamp_after) {
                    if (m0 > 255u) m0 = 255u;
                    if (m1 > 255u) m1 = 255u;
                    if (m2 > 255u) m2 = 255u;
                }
                const uint32_t w2 = (da << 15) / oa;
                const uint32_t iw2 = 32768u - w2;
                dp[0] = static_cast<uint8_t>((m0 * w2 + sp[0] * iw2 + 16384u) >> 15);
                dp[1] = static_cast<uint8_t>((m1 * w2 + sp[1] * iw2 + 16384u) >> 15);
                dp[2] = static_cast<uint8_t>((m2 * w2 + sp[2] * iw2 + 16384u) >> 15);
                if (additive_a) {
                    const uint32_t sum_a = sa + da;
                    dst_a_row[x] = static_cast<uint8_t>(sum_a < 255u ? sum_a : 255u);
                } else {
                    dst_a_row[x] = static_cast<uint8_t>(oa);
                }
            }
        }
        src_rgb_row += br->src_rgb_stride;
        src_a_row   += br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += br->mask_stride;
    }
}

} // namespace csp_turbo
