#include "pw_block_render.hpp"

#include <cstdint>
#include <cstring>

// Compiled at SSE2 (no AVX2/FMA) matching CLIPStudioPaint.exe instruction-for-instruction!
#pragma float_control(precise, on)
#pragma fp_contract(off)

namespace csp_turbo {

// Exact match to 0x1421267E0 + caller's `* 255.0` -> cvttsd2si
static inline uint32_t ref_rgb_luminance(uint32_t r, uint32_t g, uint32_t b) {
    double g_term = static_cast<double>(g) * 0.586611;
    double r_term = static_cast<double>(r) * 0.298912;
    double sum    = g_term + r_term;
    double b_term = static_cast<double>(b) * 0.114478;
    sum = (sum + b_term) / 255.0;
    if (sum > 1.0) sum = 1.0;
    else if (sum < 0.0) sum = 0.0;
    return static_cast<uint32_t>(static_cast<int64_t>(sum * 255.0));
}

// Exported for the PR 1D exhaustive gp_lum_bt601_csp test (T8): same TU, same SSE2 double codegen.
uint32_t ref_rgb_luminance_exported(uint32_t r, uint32_t g, uint32_t b) {
    return ref_rgb_luminance(r, g, b);
}

// PR 2A (T9): exact replica of the CSP luminance span kernel 0x142533780: 0x1421B2F80 (same double
// luminance, clamped to [0, 1]) * 255.0 (0x144B56278), then +/- 0.50000001 (0x144B54E38) and cvttsd2si.
uint32_t ref_rgb_luminance_round_exported(uint32_t r, uint32_t g, uint32_t b) {
    double g_term = static_cast<double>(g) * 0.586611;
    double r_term = static_cast<double>(r) * 0.298912;
    double sum    = g_term + r_term;
    double b_term = static_cast<double>(b) * 0.114478;
    sum = (sum + b_term) / 255.0;
    if (sum > 1.0) sum = 1.0;
    else if (sum < 0.0) sum = 0.0;
    double v = sum * 255.0;
    if (0.0 > v) v -= 0.50000001; else v += 0.50000001;
    return static_cast<uint32_t>(static_cast<int32_t>(v));
}

// Exact match to 0x1433F7970 (RGB Layer Color helper)
static inline void ref_layer_color_rgb_eval(
    const PWBlockRender* br,
    uint32_t& alpha_inout,
    uint32_t& lum_out,
    uint32_t r,
    uint32_t g,
    uint32_t b
) {
    const int32_t mode = br->tone_mode;
    if (mode == 2) {
        if (br->tone_flag_88) {
            uint32_t a = (static_cast<uint32_t>(br->opacity) * alpha_inout) >> 8;
            alpha_inout = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
        } else {
            uint32_t a = (static_cast<uint32_t>(br->alpha_threshold) <= alpha_inout) ? 255u : 0u;
            alpha_inout = (a * static_cast<uint32_t>(br->opacity)) >> 8;
        }
        if (alpha_inout == 0) {
            lum_out = 255u;
        } else if (br->tone_flag_78 == 0 && br->draw_black != br->draw_white) {
            alpha_inout = 255u;
            lum_out = (br->draw_black != 0) ? 0u : 255u;
        } else {
            uint32_t lum = ref_rgb_luminance(r, g, b);
            lum_out = (static_cast<uint32_t>(br->color_threshold) <= lum) ? 255u : 0u;
            if (br->draw_black == 0) {
                if (static_cast<uint32_t>(br->color_threshold) > lum) {
                    alpha_inout = 0u;
                    lum_out = 255u;
                }
            } else if (br->draw_white == 0) {
                if (static_cast<uint32_t>(br->color_threshold) <= lum) {
                    alpha_inout = 0u;
                    lum_out = 255u;
                }
            }
        }
    } else {
        alpha_inout = (static_cast<uint32_t>(br->opacity) * alpha_inout) >> 8;
        if (mode == 1) {
            if (alpha_inout == 0) {
                lum_out = 255u;
            } else if (br->tone_flag_78 == 0 && br->draw_black != br->draw_white) {
                if (br->draw_black == 0) lum_out = 255u;
                else if (br->draw_white == 0) lum_out = 0u;
            } else {
                uint32_t lum = ref_rgb_luminance(r, g, b);
                lum_out = lum;
                if (br->draw_black == 0) {
                    alpha_inout = static_cast<uint32_t>((static_cast<uint64_t>(lum * alpha_inout) * 0x80808081ULL) >> 39);
                    lum_out = 255u;
                } else if (br->draw_white == 0) {
                    alpha_inout = static_cast<uint32_t>((static_cast<uint64_t>((255u - lum) * alpha_inout) * 0x80808081ULL) >> 39);
                    lum_out = 0u;
                }
            }
        } else {
            lum_out = ref_rgb_luminance(r, g, b);
        }
    }
    if (br->alpha_threshold_en) {
        alpha_inout = (static_cast<uint32_t>(br->alpha_threshold) <= alpha_inout) ? 255u : 0u;
    }
}

// Exact match to 0x1433F7830 (Grayscale Layer Color helper)
static inline void ref_layer_color_gray_eval(
    const PWBlockRender* br,
    uint32_t& alpha_inout,
    uint32_t& lum_inout
) {
    const int32_t mode = br->tone_mode;
    if (mode == 2) {
        if (br->tone_flag_88) {
            uint32_t a = (static_cast<uint32_t>(br->opacity) * alpha_inout) >> 8;
            alpha_inout = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
        } else {
            uint32_t a = (static_cast<uint32_t>(br->alpha_threshold) <= alpha_inout) ? 255u : 0u;
            alpha_inout = (a * static_cast<uint32_t>(br->opacity)) >> 8;
        }
        if (alpha_inout == 0) {
            lum_inout = 255u;
        } else if (br->tone_flag_78 == 0 && br->draw_black != br->draw_white) {
            if (br->draw_black == 0) lum_inout = 255u;
            else if (br->draw_white == 0) lum_inout = 0u;
        } else {
            uint32_t orig_lum = lum_inout;
            lum_inout = (static_cast<uint32_t>(br->color_threshold) <= orig_lum) ? 255u : 0u;
            if (br->draw_black == 0) {
                if (static_cast<uint32_t>(br->color_threshold) > orig_lum) {
                    alpha_inout = 0u;
                    lum_inout = 255u;
                }
            } else if (br->draw_white == 0) {
                if (static_cast<uint32_t>(br->color_threshold) <= orig_lum) {
                    alpha_inout = 0u;
                    lum_inout = 255u;
                }
            }
        }
    } else {
        alpha_inout = (static_cast<uint32_t>(br->opacity) * alpha_inout) >> 8;
        if (alpha_inout == 0) {
            lum_inout = 255u;
        } else if (br->tone_flag_78 == 0 && br->draw_black != br->draw_white) {
            if (br->draw_black == 0) lum_inout = 255u;
            else if (br->draw_white == 0) lum_inout = 0u;
        } else if (br->draw_black == 0) {
            alpha_inout = static_cast<uint32_t>((static_cast<uint64_t>(alpha_inout * lum_inout) * 0x80808081ULL) >> 39);
            lum_inout = 255u;
        } else if (br->draw_white == 0) {
            alpha_inout = static_cast<uint32_t>((static_cast<uint64_t>(alpha_inout * (255u - lum_inout)) * 0x80808081ULL) >> 39);
            lum_inout = 0u;
        }
    }
    if (br->alpha_threshold_en) {
        alpha_inout = (static_cast<uint32_t>(br->alpha_threshold) <= alpha_inout) ? 255u : 0u;
    }
}

static inline void ref_tint_from_lum(const PWBlockRender* br, uint32_t lum, uint32_t& out_r, uint32_t& out_g, uint32_t& out_b) {
    if (lum == 0) {
        out_r = static_cast<uint32_t>(br->sub_color[0]);
        out_g = static_cast<uint32_t>(br->sub_color[1]);
        out_b = static_cast<uint32_t>(br->sub_color[2]);
    } else if (lum >= 255u) {
        out_r = static_cast<uint32_t>(br->main_color[0]);
        out_g = static_cast<uint32_t>(br->main_color[1]);
        out_b = static_cast<uint32_t>(br->main_color[2]);
    } else {
        const uint32_t t   = ((lum * 0x101u) + 1u) >> 1;
        const uint32_t inv = 0x8000u - t;
        out_r = (t * static_cast<uint32_t>(br->main_color[0]) + inv * static_cast<uint32_t>(br->sub_color[0]) + 0x4000u) >> 15;
        out_g = (t * static_cast<uint32_t>(br->main_color[1]) + inv * static_cast<uint32_t>(br->sub_color[1]) + 0x4000u) >> 15;
        out_b = (t * static_cast<uint32_t>(br->main_color[2]) + inv * static_cast<uint32_t>(br->sub_color[2]) + 0x4000u) >> 15;
    }
}

static inline void ref_normal_blend_px(
    uint8_t* dp,
    uint8_t* da_p,
    uint32_t sr,
    uint32_t sg,
    uint32_t sb,
    uint32_t sa,
    int32_t comp_a
) {
    if (sa == 0) return;
    if (sa >= 255u) {
        if (comp_a) *da_p = static_cast<uint8_t>(sa);
        dp[2] = static_cast<uint8_t>(sr);
        dp[1] = static_cast<uint8_t>(sg);
        dp[0] = static_cast<uint8_t>(sb);
        return;
    }
    const uint32_t da = *da_p;
    if (da == 0) {
        if (comp_a) {
            *da_p = static_cast<uint8_t>(sa);
            dp[2] = static_cast<uint8_t>(sr);
            dp[1] = static_cast<uint8_t>(sg);
            dp[0] = static_cast<uint8_t>(sb);
        }
        return;
    }
    uint32_t t = ((sa * 0x101u) + 1u) >> 1;
    if (comp_a && da < 255u) {
        const uint32_t t255 = t * 255u;
        const uint32_t oa   = ((0x8000u - t) * da + t255) >> 15;
        t = t255 / oa;
        *da_p = static_cast<uint8_t>(oa);
    }
    const uint32_t inv = 0x8000u - t;
    dp[0] = static_cast<uint8_t>((t * sb + inv * dp[0] + 0x4000u) >> 15);
    dp[1] = static_cast<uint8_t>((t * sg + inv * dp[1] + 0x4000u) >> 15);
    dp[2] = static_cast<uint8_t>((t * sr + inv * dp[2] + 0x4000u) >> 15);
}

// Reference for 0x143402E00 (unmasked) and 0x143403380 (masked) — Normal RGB Layer Color (Light Table / Onion Skin)
void ref_normal_rgb_layer_color(PWBlockRender* br) {
    const uint8_t* src_rgb = br->src_rgb;
    const uint8_t* src_a   = br->src_alpha;
    uint8_t*       dst_rgb = br->dst_rgb;
    uint8_t*       dst_a   = br->dst_alpha;
    const uint8_t* mask    = br->mask;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            uint32_t a = src_a[x];
            if (a == 0) continue;
            uint32_t lum = 255u;
            const uint8_t* sp = src_rgb + x * 4;
            if (mask) {
                const uint32_t mk = mask[x];
                if (mk == 0) continue;
                if (br->mask_threshold_en) {
                    if (static_cast<uint32_t>(br->mask_threshold) > mk) {
                        a = 0;
                        lum = 255u;
                    } else {
                        ref_layer_color_rgb_eval(br, a, lum, sp[2], sp[1], sp[0]);
                    }
                } else {
                    ref_layer_color_rgb_eval(br, a, lum, sp[2], sp[1], sp[0]);
                    a = static_cast<uint32_t>((static_cast<uint64_t>(a * mk) * 0x80808081ULL) >> 39);
                }
                if (br->alpha_threshold_en) {
                    a = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
                }
            } else {
                ref_layer_color_rgb_eval(br, a, lum, sp[2], sp[1], sp[0]);
            }
            if (a == 0) continue;
            uint32_t tr, tg, tb;
            ref_tint_from_lum(br, lum, tr, tg, tb);
            ref_normal_blend_px(dst_rgb + x * 4, dst_a + x, tr, tg, tb, a, br->composite_alpha);
        }
        src_rgb += br->src_rgb_stride;
        src_a   += br->src_alpha_stride;
        dst_rgb += br->dst_rgb_stride;
        dst_a   += br->dst_alpha_stride;
        if (mask) mask += br->mask_stride;
    }
}

// Reference for 0x1434007C0 / 0x143400540 / 0x143400330 / 0x1433FE820 — Normal Grayscale Plain
void ref_normal_gray_plain(PWBlockRender* br) {
    const uint8_t* src_g   = br->src_rgb;
    const uint8_t* src_a   = br->src_alpha;
    uint8_t*       dst_rgb = br->dst_rgb;
    uint8_t*       dst_a   = br->dst_alpha;
    const uint8_t* mask    = br->mask;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            uint32_t sa = src_a[x];
            if (sa == 0) continue;
            sa = (sa * static_cast<uint32_t>(br->opacity)) >> 8;
            if (mask) {
                const uint32_t mk = mask[x];
                if (mk == 0) continue;
                sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
            }
            if (sa == 0) continue;
            const uint32_t g = src_g[x];
            ref_normal_blend_px(dst_rgb + x * 4, dst_a + x, g, g, g, sa, br->composite_alpha);
        }
        src_g   += br->src_rgb_stride;
        src_a   += br->src_alpha_stride;
        dst_rgb += br->dst_rgb_stride;
        dst_a   += br->dst_alpha_stride;
        if (mask) mask += br->mask_stride;
    }
}

// Reference for 0x143401170 / 0x143400E90 / 0x1433FF520 — Normal Grayscale Layer Color
void ref_normal_gray_layer_color(PWBlockRender* br) {
    const uint8_t* src_g   = br->src_rgb;
    const uint8_t* src_a   = br->src_alpha;
    uint8_t*       dst_rgb = br->dst_rgb;
    uint8_t*       dst_a   = br->dst_alpha;
    const uint8_t* mask    = br->mask;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            uint32_t a   = src_a[x];
            if (a == 0) continue;
            uint32_t lum = src_g[x];
            if (mask) {
                const uint32_t mk = mask[x];
                if (mk == 0) continue;
                if (br->mask_threshold_en) {
                    if (static_cast<uint32_t>(br->mask_threshold) > mk) {
                        a = 0;
                        lum = 255u;
                    } else {
                        ref_layer_color_gray_eval(br, a, lum);
                    }
                } else {
                    ref_layer_color_gray_eval(br, a, lum);
                    a = static_cast<uint32_t>((static_cast<uint64_t>(a * mk) * 0x80808081ULL) >> 39);
                }
                if (br->alpha_threshold_en) {
                    a = (static_cast<uint32_t>(br->alpha_threshold) <= a) ? 255u : 0u;
                }
            } else {
                ref_layer_color_gray_eval(br, a, lum);
            }
            if (a == 0) continue;
            uint32_t tr, tg, tb;
            ref_tint_from_lum(br, lum, tr, tg, tb);
            ref_normal_blend_px(dst_rgb + x * 4, dst_a + x, tr, tg, tb, a, br->composite_alpha);
        }
        src_g   += br->src_rgb_stride;
        src_a   += br->src_alpha_stride;
        dst_rgb += br->dst_rgb_stride;
        dst_a   += br->dst_alpha_stride;
        if (mask) mask += br->mask_stride;
    }
}

// Reference for Mode 30 Copy unmasked 100% (0x143406A0A)
void ref_copy_mode30_full(PWBlockRender* br) {
    const uint8_t* src_rgb = br->src_rgb;
    const uint8_t* src_a   = br->src_alpha;
    uint8_t*       dst_rgb = br->dst_rgb;
    uint8_t*       dst_a   = br->dst_alpha;
    const size_t   a_bytes = static_cast<size_t>(br->width);
    const size_t   c_bytes = static_cast<size_t>(br->width) * static_cast<size_t>(br->dst_bpp);

    for (int32_t y = 0; y < br->height; ++y) {
        std::memcpy(dst_a, src_a, a_bytes);
        std::memcpy(dst_rgb, src_rgb, c_bytes);
        src_rgb += br->src_rgb_stride;
        src_a   += br->src_alpha_stride;
        dst_rgb += br->dst_rgb_stride;
        dst_a   += br->dst_alpha_stride;
    }
}

// Reference for Mode 30 Copy masked/opacity (0x14340A600)
void ref_copy_mode30_blend(PWBlockRender* br) {
    const uint8_t* src_rgb = br->src_rgb;
    const uint8_t* src_a   = br->src_alpha;
    uint8_t*       dst_rgb = br->dst_rgb;
    uint8_t*       dst_a   = br->dst_alpha;
    const uint8_t* mask    = br->mask;
    const uint32_t t_base  = (static_cast<uint32_t>(br->opacity) << 15) >> 8;

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            uint32_t t = t_base;
            if (mask) {
                const uint32_t mk = mask[x];
                if (mk == 0) continue;
                if (br->mask_threshold_en) {
                    t = (static_cast<uint32_t>(br->mask_threshold) <= mk) ? t_base : 0u;
                } else {
                    t = static_cast<uint32_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
                }
            }
            const uint8_t* sp = src_rgb + x * 4;
            uint8_t*       dp = dst_rgb + x * 4;
            if (t >= 0x8000u) {
                dst_a[x] = src_a[x];
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                continue;
            }
            const uint32_t da = dst_a[x];
            if (da == 0) {
                dst_a[x] = static_cast<uint8_t>((static_cast<uint32_t>(src_a[x]) * t + 0x4000u) >> 15);
                dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2];
                continue;
            }
            uint32_t rgb_t = t;
            if (da < 255u) {
                const uint32_t st = static_cast<uint32_t>(src_a[x]) * t;
                const uint32_t oa = (st + (0x8000u - t) * da + 0x4000u) >> 15;
                rgb_t = (oa != 0) ? (st / oa) : 0u;
                dst_a[x] = static_cast<uint8_t>(oa);
            }
            const uint32_t inv = 0x8000u - rgb_t;
            dp[2] = static_cast<uint8_t>((sp[2] * rgb_t + dp[2] * inv + 0x4000u) >> 15);
            dp[1] = static_cast<uint8_t>((sp[1] * rgb_t + dp[1] * inv + 0x4000u) >> 15);
            dp[0] = static_cast<uint8_t>((sp[0] * rgb_t + dp[0] * inv + 0x4000u) >> 15);
        }
        src_rgb += br->src_rgb_stride;
        src_a   += br->src_alpha_stride;
        dst_rgb += br->dst_rgb_stride;
        dst_a   += br->dst_alpha_stride;
        if (mask) mask += br->mask_stride;
    }
}

// Exact box-filter downsample helpers matching 0x1433F38B0 & 0x1433F76C0
static inline uint32_t ref_box_u8(const uint8_t* p, int32_t stride, int32_t step, int32_t shift) {
    uint32_t sum = 0;
    for (int32_t sy = 0; sy < step; ++sy) {
        for (int32_t sx = 0; sx < step; ++sx) {
            sum += p[sx];
        }
        p += stride;
    }
    return sum >> shift;
}

static inline void ref_box_rgb(const uint8_t* p, int32_t stride, int32_t step, int32_t shift, uint32_t& r, uint32_t& g, uint32_t& b) {
    uint32_t sr = 0, sg = 0, sb = 0;
    for (int32_t sy = 0; sy < step; ++sy) {
        const uint8_t* row = p;
        for (int32_t sx = 0; sx < step; ++sx) {
            sb += row[0];
            sg += row[1];
            sr += row[2];
            row += 4;
        }
        p += stride;
    }
    r = sr >> shift;
    g = sg >> shift;
    b = sb >> shift;
}

// Reference for 0x1433FED30 (Zoomed-out Normal RGB with step > 1, plain RGB)
void ref_normal_zoomout_rgb(PWBlockRender* br) {
    const int32_t step  = br->dst_mode;
    const int32_t shift = br->downsample_shift;
    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    for (int32_t sy = 0; sy < br->height; sy += step) {
        int32_t dx = 0;
        for (int32_t sx = 0; sx < br->width; sx += step, ++dx) {
            uint32_t sa = ref_box_u8(src_a_row + sx, br->src_alpha_stride, step, shift);
            if (sa == 0) continue;
            uint32_t mk = 255u;
            if (mask_row) {
                mk = ref_box_u8(mask_row + sx, br->mask_stride, step, shift);
                if (mk == 0) continue;
            }
            sa = (sa * static_cast<uint32_t>(br->opacity)) >> 8;
            if (mask_row) {
                sa = static_cast<uint32_t>((static_cast<uint64_t>(sa * mk) * 0x80808081ULL) >> 39);
            }
            if (sa == 0) continue;
            uint32_t r, g, b;
            ref_box_rgb(src_rgb_row + sx * 4, br->src_rgb_stride, step, shift, r, g, b);
            ref_normal_blend_px(dst_rgb_row + dx * 4, dst_a_row + dx, r, g, b, sa, br->composite_alpha);
        }
        src_rgb_row += static_cast<int64_t>(step) * br->src_rgb_stride;
        src_a_row   += static_cast<int64_t>(step) * br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += static_cast<int64_t>(step) * br->mask_stride;
    }
}

// Reference for 0x14340A2A0 (Zoomed-out Copy Mode 30 RGB with step > 1)
void ref_copy_mode30_zoomout_rgb(PWBlockRender* br) {
    const int32_t step  = br->dst_mode;
    const int32_t shift = br->downsample_shift;
    const uint32_t t_base = (static_cast<uint32_t>(br->opacity) << 15) >> 8;
    const uint8_t* src_rgb_row = br->src_rgb;
    const uint8_t* src_a_row   = br->src_alpha;
    uint8_t*       dst_rgb_row = br->dst_rgb;
    uint8_t*       dst_a_row   = br->dst_alpha;
    const uint8_t* mask_row    = br->mask;

    for (int32_t sy = 0; sy < br->height; sy += step) {
        int32_t dx = 0;
        for (int32_t sx = 0; sx < br->width; sx += step, ++dx) {
            uint32_t mk = 255u;
            if (mask_row) {
                mk = ref_box_u8(mask_row + sx, br->mask_stride, step, shift);
                if (mk == 0) continue;
            }
            const uint32_t sa = ref_box_u8(src_a_row + sx, br->src_alpha_stride, step, shift);
            const uint32_t t  = static_cast<uint32_t>((static_cast<uint64_t>(mk * t_base) * 0x80808081ULL) >> 39);
            uint32_t r, g, b;
            ref_box_rgb(src_rgb_row + sx * 4, br->src_rgb_stride, step, shift, r, g, b);
            uint8_t* dp = dst_rgb_row + dx * 4;
            if (t >= 0x8000u) {
                dst_a_row[dx] = static_cast<uint8_t>(sa);
                dp[2] = static_cast<uint8_t>(r);
                dp[1] = static_cast<uint8_t>(g);
                dp[0] = static_cast<uint8_t>(b);
                continue;
            }
            const uint32_t da = dst_a_row[dx];
            if (da == 0) {
                dst_a_row[dx] = static_cast<uint8_t>((sa * t + 0x4000u) >> 15);
                dp[2] = static_cast<uint8_t>(r);
                dp[1] = static_cast<uint8_t>(g);
                dp[0] = static_cast<uint8_t>(b);
                continue;
            }
            uint32_t rgb_t = t;
            if (da < 255u) {
                const uint32_t st = sa * t;
                const uint32_t oa = (st + (0x8000u - t) * da + 0x4000u) >> 15;
                rgb_t = (oa != 0) ? (st / oa) : 0u;
                dst_a_row[dx] = static_cast<uint8_t>(oa);
            }
            const uint32_t inv = 0x8000u - rgb_t;
            dp[2] = static_cast<uint8_t>((r * rgb_t + dp[2] * inv + 0x4000u) >> 15);
            dp[1] = static_cast<uint8_t>((g * rgb_t + dp[1] * inv + 0x4000u) >> 15);
            dp[0] = static_cast<uint8_t>((b * rgb_t + dp[0] * inv + 0x4000u) >> 15);
        }
        src_rgb_row += static_cast<int64_t>(step) * br->src_rgb_stride;
        src_a_row   += static_cast<int64_t>(step) * br->src_alpha_stride;
        dst_rgb_row += br->dst_rgb_stride;
        dst_a_row   += br->dst_alpha_stride;
        if (mask_row) mask_row += static_cast<int64_t>(step) * br->mask_stride;
    }
}

// Reference for 0x1433F65A0 (Normal Alpha-only, dst_format_flags == 1, mask == nullptr)
void ref_normal_alpha_only(PWBlockRender* br) {
    const uint8_t* src_a = br->src_alpha;
    uint8_t*       dst_a = br->dst_alpha;
    const uint32_t op    = static_cast<uint32_t>(br->opacity);

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            const uint32_t raw_sa = src_a[x];
            if (raw_sa == 0) continue;
            const uint32_t sa = (raw_sa * op) >> 8;
            const uint32_t da = dst_a[x];
            const uint32_t oa = da + static_cast<uint32_t>((static_cast<uint64_t>((255u - da) * sa + 127u) * 0x80808081ULL) >> 39);
            dst_a[x] = static_cast<uint8_t>(oa);
        }
        src_a += br->src_alpha_stride;
        dst_a += br->dst_alpha_stride;
    }
}

// Reference for 0x1433FFAC0 (Normal Alpha-only src_fmt=0x1 -> dst_fmt=0x21 BGRX, constant sub_color RGB)
void ref_alpha_only_to_rgb(PWBlockRender* br) {
    const uint8_t* src_a = br->src_alpha;
    uint8_t*       dst_c = br->dst_rgb;
    uint8_t*       dst_a = br->dst_alpha;
    const uint32_t op    = static_cast<uint32_t>(br->opacity);
    const bool write_a   = (br->composite_alpha != 0);
    const bool use_thr   = (br->alpha_threshold_en != 0);
    const uint32_t thr   = static_cast<uint32_t>(br->alpha_threshold);
    const uint32_t sr    = static_cast<uint32_t>(br->sub_color[0] & 0xFF);
    const uint32_t sg    = static_cast<uint32_t>(br->sub_color[1] & 0xFF);
    const uint32_t sb    = static_cast<uint32_t>(br->sub_color[2] & 0xFF);

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            const uint32_t raw_sa = src_a[x];
            if (raw_sa == 0) continue;
            uint32_t eff = (raw_sa * op) >> 8;
            if (use_thr) {
                eff = (eff >= thr) ? 255u : 0u;
            }
            uint8_t* dp = dst_c + static_cast<size_t>(x) * 4u;
            if (eff >= 255u) {
                if (write_a) dst_a[x] = static_cast<uint8_t>(eff);
                dp[0] = static_cast<uint8_t>(sb);
                dp[1] = static_cast<uint8_t>(sg);
                dp[2] = static_cast<uint8_t>(sr);
            } else {
                const uint32_t da = dst_a[x];
                if (da == 0) {
                    if (write_a) {
                        dst_a[x] = static_cast<uint8_t>(eff);
                        dp[0] = static_cast<uint8_t>(sb);
                        dp[1] = static_cast<uint8_t>(sg);
                        dp[2] = static_cast<uint8_t>(sr);
                    }
                } else {
                    uint32_t t = (eff * 0x101u + 1u) >> 1;
                    if (write_a && da < 255u) {
                        const uint32_t num = t * 255u;
                        const uint32_t oa  = ((0x8000u - t) * da + num) >> 15;
                        dst_a[x] = static_cast<uint8_t>(oa);
                        t = (oa != 0) ? (num / oa) : 0u;
                    }
                    const uint32_t inv = 0x8000u - t;
                    dp[0] = static_cast<uint8_t>((dp[0] * inv + sb * t + 0x4000u) >> 15);
                    dp[1] = static_cast<uint8_t>((dp[1] * inv + sg * t + 0x4000u) >> 15);
                    dp[2] = static_cast<uint8_t>((dp[2] * inv + sr * t + 0x4000u) >> 15);
                }
            }
        }
        src_a += br->src_alpha_stride;
        dst_c += br->dst_rgb_stride;
        dst_a += br->dst_alpha_stride;
    }
}

// Exact instruction-for-instruction match of CLIPStudioPaint.exe Behind (mode 29) @ 0x143485F10
// for alpha-only src (src_format_flags == 1, mask == nullptr) -> 32-bit BGRX dst!
void ref_alpha_only_to_rgb_behind(PWBlockRender* br) {
    const uint8_t* src_a = br->src_alpha;
    uint8_t*       dst_c = br->dst_rgb;
    uint8_t*       dst_a = br->dst_alpha;
    const uint32_t op    = static_cast<uint32_t>(br->opacity);
    const bool write_a   = (br->composite_alpha != 0);
    const bool use_thr   = (br->alpha_threshold_en != 0);
    const uint32_t thr   = static_cast<uint32_t>(br->alpha_threshold);
    const uint32_t sr    = static_cast<uint32_t>(br->sub_color[0] & 0xFF);
    const uint32_t sg    = static_cast<uint32_t>(br->sub_color[1] & 0xFF);
    const uint32_t sb    = static_cast<uint32_t>(br->sub_color[2] & 0xFF);

    for (int32_t y = 0; y < br->height; ++y) {
        for (int32_t x = 0; x < br->width; ++x) {
            const uint32_t raw_sa = src_a[x];
            if (raw_sa == 0) continue;
            uint32_t eff = (raw_sa * op) >> 8;
            if (use_thr) {
                eff = (eff >= thr) ? 255u : 0u;
            }
            const uint32_t da = dst_a[x];
            if (da >= 255u) continue;
            uint8_t* dp = dst_c + static_cast<size_t>(x) * 4u;
            if (eff == 0u) {
                if (!write_a) {
                    dp[0] = static_cast<uint8_t>(sb);
                    dp[1] = static_cast<uint8_t>(sg);
                    dp[2] = static_cast<uint8_t>(sr);
                }
                continue;
            }
            uint32_t t = (da * 0x101u + 1u) >> 1;
            uint32_t out_a = eff;
            if (write_a && eff < 255u) {
                const uint32_t num = t * 255u;
                const uint32_t oa  = ((0x8000u - t) * eff + num) >> 15;
                out_a = oa;
                t = (oa != 0u) ? (num / oa) : 0u;
            }
            const uint32_t inv = 0x8000u - t;
            dp[0] = static_cast<uint8_t>((dp[0] * t + sb * inv + 0x4000u) >> 15);
            dp[1] = static_cast<uint8_t>((dp[1] * t + sg * inv + 0x4000u) >> 15);
            dp[2] = static_cast<uint8_t>((dp[2] * t + sr * inv + 0x4000u) >> 15);
            if (write_a) dst_a[x] = static_cast<uint8_t>(out_a);
        }
        src_a += br->src_alpha_stride;
        dst_c += br->dst_rgb_stride;
        dst_a += br->dst_alpha_stride;
    }
}

} // namespace csp_turbo
