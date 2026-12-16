"""Build-time HLSL SM 5.0 -> DXBC compiler for CSP-Turbo Full GPU Playback Renderer.

Reads `cpp/csp_turbo/src/gpu_playback/gp_blend_kernels.inl` (dual-compiled C++/HLSL
single source of truth), compiles `cs_tile_vm`, `cs_resample_affine` and the PR 2B
Color Profile Proofing viewport pixel shader `vp_proof_ps` via Windows'
built-in `d3dcompiler_47.dll` (`D3DCOMPILE_OPTIMIZATION_LEVEL3 | WARNINGS_ARE_ERRORS`),
and emits static DXBC bytecode + source SHA-256 into
`cpp/csp_turbo/src/gpu_playback/gp_shaders_dxbc.hpp`.
"""
from __future__ import annotations

import ctypes
import hashlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[1]
GP_DIR = REPO_ROOT / "cpp" / "csp_turbo" / "src" / "gpu_playback"
KERNELS_INL = GP_DIR / "gp_blend_kernels.inl"
OUT_HEADER = GP_DIR / "gp_shaders_dxbc.hpp"

HLSL_PAGE_HELPERS = r"""
// Unified 32-bit PageRef layout:
//   bits 28..31: kind (0=Transparent, 1=Solid, 2=SrcArena, 3=MemoArena, 4=MaskArena, 5=SolidMask)
//   Solid:       bits 0..27 = index into g_solid_palette (I-SOLID-PAL: per-dispatch BGRA palette)
//   bits 24..25: arena index (0..3 for SrcArena)
//   bits  6..17: slice index inside 2048x2048 Texture2DArray (0..4095)
//   bits  3.. 5: tile row inside slice (0..7)
//   bits  0.. 2: tile col inside slice (0..7)

static const uint GP_PAGE_TRANSPARENT = 0u;
static const uint GP_PAGE_SOLID       = 1u;
static const uint GP_PAGE_SRC         = 2u;
static const uint GP_PAGE_MEMO        = 3u;
static const uint GP_PAGE_MASK        = 4u;
static const uint GP_PAGE_SOLID_MASK  = 5u;

uint gp_solid_idx(uint ref) { return ref & 0x0FFFFFFFu; }

int3 gp_page_coord(uint ref, uint2 lp) {
    uint tx = ref & 7u;
    uint ty = (ref >> 3) & 7u;
    uint sl = (ref >> 6) & 0xFFFu;
    return int3(int((tx << 8) | (lp.x & 255u)), int((ty << 8) | (lp.y & 255u)), int(sl));
}
"""

HLSL_TILE_VM_CS_BODY = r"""
// GP_OP_* opcode constants come from GP_OPCODES(X) in gp_blend_kernels.inl (single source of truth).

struct TileHdr {
    uint op_begin;
    uint op_count;
    uint dst_xy;   // low 16 = dst_tile_x_px, high 16 = dst_tile_y_px
    uint flags;    // bit 0 = premultiply output for vp_ps_; bits 16..31 = clip_w/h encoded via cb
};

// Exact 32-byte TileOp mirrored by static_assert in C++
struct TileOp {
    uint op_blend_flags_shift; // [0..7] op, [8..15] blend, [16..23] flags, [24..31] shift
    uint opacity_rsv;          // [0..15] opacity (0..256)
    uint org_xy;               // [0..15] org_x, [16..31] org_y (0..511 inside 2x2 quad)
    uint solid_bgra;           // GP_OP_COLORIZE MainColor only (Solid pages read g_solid_palette)
    uint quad0;
    uint quad1;
    uint quad2;
    uint quad3;
};

cbuffer FrameCB : register(b0) {
    uint frame_w;
    uint frame_h;
    uint pad0;
    uint pad1;
};

StructuredBuffer<TileHdr>  g_hdr   : register(t0);
StructuredBuffer<TileOp>   g_ops   : register(t1);
Texture2DArray<uint>       g_src0  : register(t2);
Texture2DArray<uint>       g_src1  : register(t3);
Texture2DArray<uint>       g_src2  : register(t4);
Texture2DArray<uint>       g_src3  : register(t5);
Texture2DArray<uint>       g_mask0 : register(t6);
Texture2D<uint>            g_lut1d : register(t7); // PR 2A: LutBank atlas, row = slot, 256 x B|G<<8|R<<16
Texture2D<uint>            g_lut3d : register(t8); // PR 2B: Lut3DBank atlas, 4096 wide, GP_LUT3D_SLOT_ROWS rows / slot
StructuredBuffer<uint>     g_solid_palette : register(t9); // I-SOLID-PAL: FramePlan::solid_palette (BGRA)

uint lut3d_fetch(uint base, uint idx) {
    uint w = base + idx;
    return g_lut3d.Load(int3(int(w & (GP_LUT3D_ATLAS_W - 1u)), int(w >> 12), 0));
}

RWTexture2DArray<uint>     g_memo  : register(u0);
RWTexture2D<unorm float4>  g_frame : register(u1);

uint load_color_page(uint ref, uint2 lp) {
    uint kind = (ref >> 28) & 0xFu;
    if (kind == GP_PAGE_TRANSPARENT) return 0u;
    if (kind == GP_PAGE_SOLID) return g_solid_palette[gp_solid_idx(ref)];
    int3 c = gp_page_coord(ref, lp);
    if (kind == GP_PAGE_MEMO) {
        return g_memo[c];
    }
    if (kind == GP_PAGE_SRC) {
        uint arena = (ref >> 24) & 3u;
        if (arena == 0u) return g_src0.Load(int4(c, 0));
        if (arena == 1u) return g_src1.Load(int4(c, 0));
        if (arena == 2u) return g_src2.Load(int4(c, 0));
        return g_src3.Load(int4(c, 0));
    }
    return 0u;
}

uint load_mask_page(uint ref, uint2 lp) {
    uint kind = (ref >> 28) & 0xFu;
    if (kind == GP_PAGE_TRANSPARENT) return 0u;
    if (kind == GP_PAGE_SOLID_MASK) return ref & 0xFFu;
    int3 c = gp_page_coord(ref, lp);
    if (kind == GP_PAGE_MASK) {
        return g_mask0.Load(int4(c, 0)) & 0xFFu;
    }
    if (kind == GP_PAGE_MEMO) {
        return (g_memo[c] >> 24) & 0xFFu;
    }
    if (kind == GP_PAGE_SRC) {
        uint arena = (ref >> 24) & 3u;
        uint px = 0u;
        if (arena == 0u) px = g_src0.Load(int4(c, 0));
        else if (arena == 1u) px = g_src1.Load(int4(c, 0));
        else if (arena == 2u) px = g_src2.Load(int4(c, 0));
        else px = g_src3.Load(int4(c, 0));
        return (px >> 24) & 0xFFu;
    }
    return 255u;
}

uint pick_quad_ref(TileOp o, uint qidx) {
    if (qidx == 0u) return o.quad0;
    if (qidx == 1u) return o.quad1;
    if (qidx == 2u) return o.quad2;
    return o.quad3;
}

uint fetch_color_quad(TileOp o, uint2 p, uint shift) {
    uint ox = o.org_xy & 0xFFFFu;
    uint oy = (o.org_xy >> 16) & 0xFFFFu;
    uint sx = (ox + p.x) >> shift;
    uint sy = (oy + p.y) >> shift;
    uint qidx = (((sy >> 8) & 1u) << 1) | ((sx >> 8) & 1u);
    uint ref = pick_quad_ref(o, qidx);
    return load_color_page(ref, uint2(sx & 255u, sy & 255u));
}

uint fetch_mask_quad(TileOp o, uint2 p, uint shift) {
    uint ox = o.org_xy & 0xFFFFu;
    uint oy = (o.org_xy >> 16) & 0xFFFFu;
    uint sx = (ox + p.x) >> shift;
    uint sy = (oy + p.y) >> shift;
    uint qidx = (((sy >> 8) & 1u) << 1) | ((sx >> 8) & 1u);
    uint ref = pick_quad_ref(o, qidx);
    return load_mask_page(ref, uint2(sx & 255u, sy & 255u));
}

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    TileHdr h = g_hdr[gid.z];
    uint2 p = gid.xy * 16u + tid.xy;
    uint dst_x = (h.dst_xy & 0xFFFFu) + p.x;
    uint dst_y = ((h.dst_xy >> 16) & 0xFFFFu) + p.y;

    uint acc = 0x00FFFFFFu;
    uint src = 0u;
    uint mk1 = 255u;
    uint mk2 = 255u;
    uint sp  = 0u;
    uint stack[32];
    [unroll] for (uint s = 0u; s < 32u; ++s) stack[s] = 0x00FFFFFFu;

    [loop]
    for (uint i = 0u; i < h.op_count; ++i) {
        TileOp o = g_ops[h.op_begin + i];
        uint op    = o.op_blend_flags_shift & 0xFFu;
        uint blend = (o.op_blend_flags_shift >> 8) & 0xFFu;
        uint flags = (o.op_blend_flags_shift >> 16) & 0xFFu;
        uint shift = (o.op_blend_flags_shift >> 24) & 0xFFu;

        if (op == GP_OP_SRC) {
            src = fetch_color_quad(o, p, shift);
            mk1 = 255u;
            mk2 = 255u;
        } else if (op == GP_OP_MASK) {
            uint mv = fetch_mask_quad(o, p, shift);
            if ((flags & 2u) == 0u) mk1 = mv;
            else                    mk2 = mv;
        } else if (op == GP_OP_BLEND) {
            uint opacity = o.opacity_rsv & 0xFFFFu;
            uint comp_a  = flags & 1u;
            acc = gp_blend_pixel(acc, src, blend, opacity, mk1, mk2, comp_a);
        } else if (op == GP_OP_PUSH) {
            if (sp < 32u) {
                stack[sp] = acc;
                sp += 1u;
                if ((flags & 1u) == 0u) {
                    acc = 0x00FFFFFFu;
                }
            }
        } else if (op == GP_OP_POP_SRC) {
            if (sp > 0u) {
                src = acc;
                sp -= 1u;
                acc = stack[sp];
                mk1 = 255u;
                mk2 = 255u;
            }
        } else if (op == GP_OP_LOAD_ACC) {
            acc = load_color_page(o.quad0, p);
        } else if (op == GP_OP_SAVE_ACC) {
            if (((o.quad0 >> 28) & 0xFu) == GP_PAGE_MEMO) {
                g_memo[gp_page_coord(o.quad0, p)] = acc;
            }
        } else if (op == GP_OP_SAVE_SRC) {
            if (((o.quad0 >> 28) & 0xFu) == GP_PAGE_MEMO) {
                g_memo[gp_page_coord(o.quad0, p)] = src;
            }
        } else if (op == GP_OP_COLORIZE) {
            // PR 1D: straight-alpha Expression Color / Layer Color tint (quad0 == 0, SubColor in quad1).
            src = gp_colorize_pixel(src, blend, flags, shift, o.opacity_rsv & 0xFFFFu,
                                    (o.opacity_rsv >> 16) & 0xFFu, o.solid_bgra, o.quad1);
        } else if (op == GP_OP_ADJUST) {
            // PR 2A: straight-alpha 1D RGB / Luma LUT over acc (quad0 == 0, slot in org_xy). I-SRC-RESET.
            // PR 2B: blend = 3D kind -> clamped tetrahedral LUT of Lut3DBank slot org_xy (I-LUT-CLAMP).
            if (blend == GP_LUT_KIND_3D18 || blend == GP_LUT_KIND_3D52) {
                uint n3 = gp_lut3d_n_of_kind(blend);
                uint base = (o.org_xy & 0xFFFFu) * (GP_LUT3D_ATLAS_W * GP_LUT3D_SLOT_ROWS);
                uint c0, c1, c2, f1, f2, f3;
                gp_lut3d_cell(acc, n3, c0, c1, c2, f1, f2, f3);
                uint sb = 0u, sg = 0u, sr = 0u;
                [loop] for (uint k = 0u; k < 4u; ++k) {
                    gp_lut3d_accum(sb, sg, sr, lut3d_fetch(base, gp_lut3d_vidx(k, n3, c0, c1, c2)),
                                   gp_lut3d_vweight(k, f1, f2, f3));
                }
                src = gp_lut3d_finish(sb, sg, sr);
            } else {
                int slot = int(o.org_xy & 0xFFFFu);
                uint li = gp_adjust_luma_index(acc, flags);
                uint e_b = g_lut1d.Load(int3(int(acc & 0xFFu), slot, 0));
                uint e_g = g_lut1d.Load(int3(int((acc >> 8) & 0xFFu), slot, 0));
                uint e_r = g_lut1d.Load(int3(int((acc >> 16) & 0xFFu), slot, 0));
                uint e_l = g_lut1d.Load(int3(int(li), slot, 0));
                src = gp_adjust_apply(blend, e_b, e_g, e_r, e_l);
            }
            mk1 = 255u;
            mk2 = 255u;
        } else if (op == GP_OP_STORE) {
            if (dst_x < frame_w && dst_y < frame_h) {
                float b = float(acc & 0xFFu) * (1.0f / 255.0f);
                float g = float((acc >> 8) & 0xFFu) * (1.0f / 255.0f);
                float r = float((acc >> 16) & 0xFFu) * (1.0f / 255.0f);
                float a = float((acc >> 24) & 0xFFu) * (1.0f / 255.0f);
                if ((h.flags & 1u) != 0u) {
                    g_frame[uint2(dst_x, dst_y)] = float4(r * a, g * a, b * a, a);
                } else {
                    g_frame[uint2(dst_x, dst_y)] = float4(r, g, b, a);
                }
            }
        }
    }
}
"""

HLSL_RESAMPLE_AFFINE_CS_BODY = r"""
// 2D Affine Keyframe Resampler -> Memo Atlas Page (Keys a=-1.0 bicubic, alpha-weighted)
struct ResampleJob {
    uint  dst_page_ref;     // GP_PAGE_MEMO destination 256x256 page
    uint  page_table_base;  // start offset in g_page_table
    int   src_w;
    int   src_h;
    int   src_tiles_x;
    int   src_tiles_y;
    uint  reserved0;        // was src_solid_bgra: Solid page-table entries index g_solid_palette
    uint  flags;            // bit 0 = nearest instead of Keys bicubic
                            // bit 1 = projective (PR 4): normalized inverse 3x3 homography (inv_m8 = 1)
                            // bit 2 = projective w sign is negated (tile origin lies past the horizon)
    // Inverse map: dst tile pixel (px, py) -> source offscreen pixel (sx, sy), dx = px + 0.5, dy = py + 0.5
    //   affine:     sx = inv_m0 * dx + inv_m1 * dy + inv_m2
    //               sy = inv_m3 * dx + inv_m4 * dy + inv_m5
    //   projective: w  = inv_m6 * dx + inv_m7 * dy + 1      (visible iff sign-corrected w > 1e-6)
    //               sx = (inv_m0 * dx + inv_m1 * dy + inv_m2) / w,  sy = (inv_m3 * dx + inv_m4 * dy + inv_m5) / w
    float inv_m0;
    float inv_m1;
    float inv_m2;
    float inv_m3;
    float inv_m4;
    float inv_m5;
    float inv_m6;           // PR 4 (was pad0): 0 for affine jobs
    float inv_m7;           // PR 4 (was pad1): 0 for affine jobs
};

StructuredBuffer<ResampleJob> g_rjobs      : register(t0);
StructuredBuffer<uint>        g_page_table : register(t1);
Texture2DArray<uint>          g_src0       : register(t2);
Texture2DArray<uint>          g_src1       : register(t3);
Texture2DArray<uint>          g_src2       : register(t4);
Texture2DArray<uint>          g_src3       : register(t5);
StructuredBuffer<uint>        g_solid_palette : register(t6); // I-SOLID-PAL: resample palette (BGRA)

RWTexture2DArray<uint>        g_memo       : register(u0);

uint fetch_src_xy(ResampleJob jb, int x, int y) {
    if (x < 0 || y < 0 || x >= jb.src_w || y >= jb.src_h) return 0u;
    int tx = x >> 8;
    int ty = y >> 8;
    if (tx < 0 || ty < 0 || tx >= jb.src_tiles_x || ty >= jb.src_tiles_y) return 0u;
    uint ref = g_page_table[jb.page_table_base + uint(ty * jb.src_tiles_x + tx)];
    uint kind = (ref >> 28) & 0xFu;
    if (kind == GP_PAGE_TRANSPARENT) return 0u;
    if (kind == GP_PAGE_SOLID) return g_solid_palette[gp_solid_idx(ref)];
    int3 c = gp_page_coord(ref, uint2(uint(x & 255), uint(y & 255)));
    if (kind == GP_PAGE_MEMO) {
        return g_memo[c];
    }
    if (kind == GP_PAGE_SRC) {
        uint arena = (ref >> 24) & 3u;
        if (arena == 0u) return g_src0.Load(int4(c, 0));
        if (arena == 1u) return g_src1.Load(int4(c, 0));
        if (arena == 2u) return g_src2.Load(int4(c, 0));
        return g_src3.Load(int4(c, 0));
    }
    return 0u;
}

float4 keys_w(float f) {
    float f2 = f * f;
    float f3 = f2 * f;
    return float4(
        -f3 + 2.0f * f2 - f,
         f3 - 2.0f * f2 + 1.0f,
        -f3 + f2 + f,
         f3 - f2
    );
}

[numthreads(16, 16, 1)]
void main(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID) {
    ResampleJob jb = g_rjobs[gid.z];
    uint2 p = gid.xy * 16u + tid.xy;
    float dx = float(p.x) + 0.5f;
    float dy = float(p.y) + 0.5f;
    float fx = jb.inv_m0 * dx + jb.inv_m1 * dy + jb.inv_m2;
    float fy = jb.inv_m3 * dx + jb.inv_m4 * dy + jb.inv_m5;
    bool  vis = true;
    if ((jb.flags & 2u) != 0u) {
        // PR 4: projective homography. Past the horizon (w <= 1e-6 after the sign fix) -> transparent,
        // never a NaN / Inf / mirrored "behind the camera" sample.
        float w  = jb.inv_m6 * dx + jb.inv_m7 * dy + 1.0f;
        float ws = ((jb.flags & 4u) != 0u) ? -w : w;
        if (ws > 1e-6f) {
            fx = fx / w;
            fy = fy / w;
        } else {
            vis = false;
            fx = -16.0f;
            fy = -16.0f;
        }
    }

    uint out_px = 0x00FFFFFFu;
    if (!vis) {
        out_px = 0x00FFFFFFu;
    } else if ((jb.flags & 1u) != 0u) {
        uint px = fetch_src_xy(jb, int(floor(fx)), int(floor(fy)));
        out_px = ((px >> 24) == 0u) ? 0x00FFFFFFu : px;
    } else {
        float sx = fx - 0.5f;
        float sy = fy - 0.5f;
        int ix = int(floor(sx));
        int iy = int(floor(sy));
        if (ix + 2 >= 0 && iy + 2 >= 0 && ix - 1 < jb.src_w && iy - 1 < jb.src_h) {
            float4 wx4 = keys_w(sx - float(ix));
            float4 wy4 = keys_w(sy - float(iy));
            float wx[4] = { wx4.x, wx4.y, wx4.z, wx4.w };
            float wy[4] = { wy4.x, wy4.y, wy4.z, wy4.w };

            float a_sum = 0.0f;
            float b_sum = 0.0f, g_sum = 0.0f, r_sum = 0.0f;
            bool any_nz = false;
            [unroll]
            for (int j = 0; j < 4; ++j) {
                int y = iy - 1 + j;
                float wj = wy[j];
                [unroll]
                for (int i = 0; i < 4; ++i) {
                    int x = ix - 1 + i;
                    uint px = fetch_src_xy(jb, x, y);
                    uint a = (px >> 24) & 0xFFu;
                    if (a == 0u) continue;
                    any_nz = true;
                    float w = wj * wx[i];
                    float wa = w * float(a);
                    a_sum += wa;
                    b_sum += float(px & 0xFFu) * wa;
                    g_sum += float((px >> 8) & 0xFFu) * wa;
                    r_sum += float((px >> 16) & 0xFFu) * wa;
                }
            }
            if (any_nz && a_sum > 0.5f) {
                float inv_a = 1.0f / a_sum;
                uint oa  = uint(clamp(floor(a_sum + 0.5f), 0.0f, 255.0f));
                uint ob  = uint(clamp(floor(b_sum * inv_a + 0.5f), 0.0f, 255.0f));
                uint og  = uint(clamp(floor(g_sum * inv_a + 0.5f), 0.0f, 255.0f));
                uint or_ = uint(clamp(floor(r_sum * inv_a + 0.5f), 0.0f, 255.0f));
                out_px = ob | (og << 8) | (or_ << 16) | (oa << 24);
            }
        }
    }

    if (((jb.dst_page_ref >> 28) & 0xFu) == GP_PAGE_MEMO) {
        g_memo[gp_page_coord(jb.dst_page_ref, p)] = out_px;
    }
}
"""

HLSL_VP_PROOF_PS_BODY = r"""
// PR 2B: D3D11FlipPresenter vp_ps_ with Color Profile Proofing (Gate G5 C3 / N-4 order).
// CanvasVpCB layout == D3D11FlipPresenter::CanvasVpCBData (+ proof). The canvas texture is the E82
// premultiplied frame; proofing runs on the STRAIGHT 8-bit RGB (CSP's PWColorTranslation::Convert never
// reads alpha), then the result is composited over the transparency checkerboard by alpha.
cbuffer CanvasVpCB : register(b0) {
    float4 m_row0;
    float4 m_row1;
    float4 geom;
    float4 geom2;
    float4 surround_rgb;
    float4 checker_a;
    float4 checker_b;
    float4 proof;        // x = proof LUT grid N (0 = off), y = AreaBox width F (texels/px), z = box origin offset
};
Texture2D       g_canvas : register(t0);
Texture2D<uint> g_proof  : register(t1); // 52^3 tetrahedral nodes, 4096-wide R32_UINT (one Lut3DBank slot)
SamplerState g_sam_tri : register(s0);
SamplerState g_sam_pt  : register(s1);

float4 sample_areabox_canvas(float u, float v, float F_in, float box_off) {
    float F = max(F_in, 1e-4f);
    float bx = u + box_off;
    float by = v + box_off;
    float max_x = max(0.5f, geom2.x - 0.5f);
    float max_y = max(0.5f, geom2.y - 0.5f);

    // Zoom >= 100% (F <= 1.0): exact CSP E70 sub-texel Area-Box in 1 bilinear tap (unrotated & rotated).
    float4 result = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (F <= 1.0005f) {
        float ix = floor(bx);
        float iy = floor(by);
        float tx = saturate((bx - ix + F - 1.0f) / F);
        float ty = saturate((by - iy + F - 1.0f) / F);
        float sx = clamp(ix + 0.5f + tx, 0.5f, max_x);
        float sy = clamp(iy + 0.5f + ty, 0.5f, max_y);
        float2 uv = float2((sx - m_row0.w) * geom.z, (sy - m_row1.w) * geom.w);
        result = g_canvas.SampleLevel(g_sam_tri, uv, 0.0f);
    } else {
        // Downscale (1.0 < F <= 3.0 -> covers 100% of CSP E70b flt=257..512): exact 4x4 separable Area-Box
        // collapsed into 4 Mip-0 bilinear taps (zero Mip-1 trilinear washout, zero pan shimmer).
        // Deep zoom-out (F > 3.0, rare LOD-capped): step to discrete integer mip with zero trilinear bleed.
        float mip = 0.0f;
        float sc  = 1.0f;
        float inv_w_m = geom.z;
        float inv_h_m = geom.w;
        if (F > 3.0f) {
            uint mw0 = 1u, mh0 = 1u, n_mips = 1u;
            g_canvas.GetDimensions(0u, mw0, mh0, n_mips);
            float max_mip = float(max(1u, n_mips) - 1u);
            mip = min(floor(log2(F * (1.0f / 1.5f))), max_mip);
            if (mip > 0.0f) {
                uint mw = 1u, mh = 1u, nm = 1u;
                g_canvas.GetDimensions(uint(mip), mw, mh, nm);
                sc = exp2(-mip);
                inv_w_m = 1.0f / float(max(1u, mw));
                inv_h_m = 1.0f / float(max(1u, mh));
            }
        }
        float Fm = min(F * sc, 3.0f);
        float bxm = (bx - m_row0.w) * sc;
        float bym = (by - m_row1.w) * sc;
        float lo_x = (0.0f - m_row0.w) * sc + 0.5f;
        float lo_y = (0.0f - m_row1.w) * sc + 0.5f;
        float hi_x = max(lo_x, (geom2.x - m_row0.w) * sc - 0.5f);
        float hi_y = max(lo_y, (geom2.y - m_row1.w) * sc - 0.5f);

        float ix = floor(bxm);
        float wx0 = 1.0f - (bxm - ix);
        float rx1 = Fm - wx0;
        float wx1 = min(1.0f, rx1);
        float rx2 = rx1 - wx1;
        float wx2 = min(1.0f, rx2);
        float wx3 = max(0.0f, rx2 - wx2);
        float Wa = wx0 + wx1;
        float Wb = wx2 + wx3;
        float xa = clamp(ix + 0.5f + wx1 / max(Wa, 1e-6f), lo_x, hi_x);
        float xb = clamp(ix + 2.5f + ((Wb > 1e-6f) ? (wx3 / Wb) : 0.0f), lo_x, hi_x);

        float iy = floor(bym);
        float wy0 = 1.0f - (bym - iy);
        float ry1 = Fm - wy0;
        float wy1 = min(1.0f, ry1);
        float ry2 = ry1 - wy1;
        float wy2 = min(1.0f, ry2);
        float wy3 = max(0.0f, ry2 - wy2);
        float Ha = wy0 + wy1;
        float Hb = wy2 + wy3;
        float ya = clamp(iy + 0.5f + wy1 / max(Ha, 1e-6f), lo_y, hi_y);
        float yb = clamp(iy + 2.5f + ((Hb > 1e-6f) ? (wy3 / Hb) : 0.0f), lo_y, hi_y);

        float ua = xa * inv_w_m;
        float ub = xb * inv_w_m;
        float va = ya * inv_h_m;
        float vb = yb * inv_h_m;
        float4 s00 = g_canvas.SampleLevel(g_sam_tri, float2(ua, va), mip);
        float4 s10 = g_canvas.SampleLevel(g_sam_tri, float2(ub, va), mip);
        float4 s01 = g_canvas.SampleLevel(g_sam_tri, float2(ua, vb), mip);
        float4 s11 = g_canvas.SampleLevel(g_sam_tri, float2(ub, vb), mip);
        result = (s00 * (Wa * Ha) + s10 * (Wb * Ha) + s01 * (Wa * Hb) + s11 * (Wb * Hb)) * (1.0f / (Fm * Fm));
    }
    return result;
}

uint proof_fetch(uint idx) {
    return g_proof.Load(int3(int(idx & (GP_LUT3D_ATLAS_W - 1u)), int(idx >> 12), 0));
}

// Straight RGB in [0, 1] -> proofed straight RGB (exact integer tetrahedral path == gp::lut3d_eval).
float3 proof_straight_rgb(float3 c, uint n) {
    uint r = uint(saturate(c.r) * 255.0f + 0.5f);
    uint g = uint(saturate(c.g) * 255.0f + 0.5f);
    uint b = uint(saturate(c.b) * 255.0f + 0.5f);
    uint px = b | (g << 8) | (r << 16);
    uint c0, c1, c2, f1, f2, f3;
    gp_lut3d_cell(px, n, c0, c1, c2, f1, f2, f3);
    uint sb = 0u, sg = 0u, sr = 0u;
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        gp_lut3d_accum(sb, sg, sr, proof_fetch(gp_lut3d_vidx(k, n, c0, c1, c2)), gp_lut3d_vweight(k, f1, f2, f3));
    }
    uint o = gp_lut3d_finish(sb, sg, sr);
    return float3(float((o >> 16) & 0xFFu), float((o >> 8) & 0xFFu), float(o & 0xFFu)) * (1.0f / 255.0f);
}

float4 main(float4 pos : SV_Position) : SV_Target {
    if (geom2.w > 0.5) {
        return float4(surround_rgb.rgb, 1.0);
    }
    float dx = floor(pos.x) - geom.x;
    float dy = floor(pos.y) - geom.y;
    float u = m_row0.x * dx + m_row0.y * dy + m_row0.z;
    float v = m_row1.x * dx + m_row1.y * dy + m_row1.z;
    if (u < 0.0 || u >= geom2.x || v < 0.0 || v >= geom2.y) {
        return float4(surround_rgb.rgb, 1.0);
    }
    if (checker_b.w > 1.5) {
        return float4(1.0, 1.0, 1.0, 1.0); // blank-white view (+0x1330)
    }
    float4 tex = sample_areabox_canvas(u, v, proof.y, proof.z);
    uint pn = uint(proof.x + 0.5f);
    if (pn >= 2u) {
        // N-4: unpremultiply (a > 1e-4), proof the straight RGB, re-premultiply by alpha.
        float3 straight = (tex.a > 1e-4f) ? saturate(tex.rgb / tex.a) : float3(1.0f, 1.0f, 1.0f);
        tex.rgb = proof_straight_rgb(straight, pn) * tex.a;
    }
    if (tex.a < 0.996) {
        // Align checkerboard phase to window client origin using period-(2*csz) phase packed in proof.w.
        uint csz = uint(max(1, (int)geom2.z));
        uint chk_pack = (uint)(proof.w + 0.5f);
        uint chk_ox = chk_pack & 4095u;
        uint chk_oy = chk_pack >> 12u;
        uint ix = (uint(floor(pos.x)) + chk_ox) / csz;
        uint iy = (uint(floor(pos.y)) + chk_oy) / csz;
        float3 chk = (((ix ^ iy) & 1u) != 0u) ? checker_b.rgb : checker_a.rgb;
        return float4(tex.rgb + chk * (1.0 - tex.a), 1.0);
    }
    return float4(tex.rgb, 1.0);
}
"""


HLSL_VP_STD_BODY = r"""
cbuffer CanvasVpCB : register(b0) {
    float4 m_row0;
    float4 m_row1;
    float4 geom;
    float4 geom2;
    float4 surround_rgb;
    float4 checker_a;
    float4 checker_b;
    float4 proof;        // y = AreaBox width F (texels/px), z = box origin offset
};
Texture2D g_canvas : register(t0);
SamplerState g_sam_tri : register(s0);
SamplerState g_sam_pt  : register(s1);

float4 sample_areabox_canvas(float u, float v, float F_in, float box_off) {
    float F = max(F_in, 1e-4f);
    float bx = u + box_off;
    float by = v + box_off;
    float max_x = max(0.5f, geom2.x - 0.5f);
    float max_y = max(0.5f, geom2.y - 0.5f);

    // Zoom >= 100% (F <= 1.0): exact CSP E70 sub-texel Area-Box in 1 bilinear tap (unrotated & rotated).
    float4 result = float4(0.0f, 0.0f, 0.0f, 0.0f);
    if (F <= 1.0005f) {
        float ix = floor(bx);
        float iy = floor(by);
        float tx = saturate((bx - ix + F - 1.0f) / F);
        float ty = saturate((by - iy + F - 1.0f) / F);
        float sx = clamp(ix + 0.5f + tx, 0.5f, max_x);
        float sy = clamp(iy + 0.5f + ty, 0.5f, max_y);
        float2 uv = float2((sx - m_row0.w) * geom.z, (sy - m_row1.w) * geom.w);
        result = g_canvas.SampleLevel(g_sam_tri, uv, 0.0f);
    } else {
        // Downscale (1.0 < F <= 3.0 -> covers 100% of CSP E70b flt=257..512): exact 4x4 separable Area-Box
        // collapsed into 4 Mip-0 bilinear taps (zero Mip-1 trilinear washout, zero pan shimmer).
        // Deep zoom-out (F > 3.0, rare LOD-capped): step to discrete integer mip with zero trilinear bleed.
        float mip = 0.0f;
        float sc  = 1.0f;
        float inv_w_m = geom.z;
        float inv_h_m = geom.w;
        if (F > 3.0f) {
            uint mw0 = 1u, mh0 = 1u, n_mips = 1u;
            g_canvas.GetDimensions(0u, mw0, mh0, n_mips);
            float max_mip = float(max(1u, n_mips) - 1u);
            mip = min(floor(log2(F * (1.0f / 1.5f))), max_mip);
            if (mip > 0.0f) {
                uint mw = 1u, mh = 1u, nm = 1u;
                g_canvas.GetDimensions(uint(mip), mw, mh, nm);
                sc = exp2(-mip);
                inv_w_m = 1.0f / float(max(1u, mw));
                inv_h_m = 1.0f / float(max(1u, mh));
            }
        }
        float Fm = min(F * sc, 3.0f);
        float bxm = (bx - m_row0.w) * sc;
        float bym = (by - m_row1.w) * sc;
        float lo_x = (0.0f - m_row0.w) * sc + 0.5f;
        float lo_y = (0.0f - m_row1.w) * sc + 0.5f;
        float hi_x = max(lo_x, (geom2.x - m_row0.w) * sc - 0.5f);
        float hi_y = max(lo_y, (geom2.y - m_row1.w) * sc - 0.5f);

        float ix = floor(bxm);
        float wx0 = 1.0f - (bxm - ix);
        float rx1 = Fm - wx0;
        float wx1 = min(1.0f, rx1);
        float rx2 = rx1 - wx1;
        float wx2 = min(1.0f, rx2);
        float wx3 = max(0.0f, rx2 - wx2);
        float Wa = wx0 + wx1;
        float Wb = wx2 + wx3;
        float xa = clamp(ix + 0.5f + wx1 / max(Wa, 1e-6f), lo_x, hi_x);
        float xb = clamp(ix + 2.5f + ((Wb > 1e-6f) ? (wx3 / Wb) : 0.0f), lo_x, hi_x);

        float iy = floor(bym);
        float wy0 = 1.0f - (bym - iy);
        float ry1 = Fm - wy0;
        float wy1 = min(1.0f, ry1);
        float ry2 = ry1 - wy1;
        float wy2 = min(1.0f, ry2);
        float wy3 = max(0.0f, ry2 - wy2);
        float Ha = wy0 + wy1;
        float Hb = wy2 + wy3;
        float ya = clamp(iy + 0.5f + wy1 / max(Ha, 1e-6f), lo_y, hi_y);
        float yb = clamp(iy + 2.5f + ((Hb > 1e-6f) ? (wy3 / Hb) : 0.0f), lo_y, hi_y);

        float ua = xa * inv_w_m;
        float ub = xb * inv_w_m;
        float va = ya * inv_h_m;
        float vb = yb * inv_h_m;
        float4 s00 = g_canvas.SampleLevel(g_sam_tri, float2(ua, va), mip);
        float4 s10 = g_canvas.SampleLevel(g_sam_tri, float2(ub, va), mip);
        float4 s01 = g_canvas.SampleLevel(g_sam_tri, float2(ua, vb), mip);
        float4 s11 = g_canvas.SampleLevel(g_sam_tri, float2(ub, vb), mip);
        result = (s00 * (Wa * Ha) + s10 * (Wb * Ha) + s01 * (Wa * Hb) + s11 * (Wb * Hb)) * (1.0f / (Fm * Fm));
    }
    return result;
}

float4 VSMain(uint vid : SV_VertexID) : SV_Position {
    float2 p = float2((vid == 1u) ? 3.0 : -1.0, (vid == 2u) ? -3.0 : 1.0);
    return float4(p, 0.0, 1.0);
}

float4 PSMain(float4 pos : SV_Position) : SV_Target {
    if (geom2.w > 0.5) {
        return float4(surround_rgb.rgb, 1.0);
    }
    float dx = floor(pos.x) - geom.x;
    float dy = floor(pos.y) - geom.y;
    float u = m_row0.x * dx + m_row0.y * dy + m_row0.z;
    float v = m_row1.x * dx + m_row1.y * dy + m_row1.z;
    if (u < 0.0 || u >= geom2.x || v < 0.0 || v >= geom2.y) {
        return float4(surround_rgb.rgb, 1.0);
    }
    if (checker_b.w > 1.5) {
        return float4(1.0, 1.0, 1.0, 1.0);
    }
    float4 tex = sample_areabox_canvas(u, v, proof.y, proof.z);
    if (tex.a < 0.996) {
        uint csz = uint(max(1, (int)geom2.z));
        uint chk_pack = (uint)(proof.w + 0.5f);
        uint chk_ox = chk_pack & 4095u;
        uint chk_oy = chk_pack >> 12u;
        uint ix = (uint(floor(pos.x)) + chk_ox) / csz;
        uint iy = (uint(floor(pos.y)) + chk_oy) / csz;
        float3 chk = (((ix ^ iy) & 1u) != 0u) ? checker_b.rgb : checker_a.rgb;
        return float4(tex.rgb + chk * (1.0 - tex.a), 1.0);
    }
    return float4(tex.rgb, 1.0);
}
"""

HLSL_LINE_BODY = r"""
cbuffer LineCB : register(b0) {
    float inv_w;
    float inv_h;
    float pad0;
    float pad1;
};
struct VSIn {
    float2 pos  : POSITION;
    float4 col  : COLOR;
};
struct PSIn {
    float4 pos  : SV_Position;
    float4 col  : COLOR;
};
PSIn VSMain(VSIn i) {
    PSIn o;
    o.pos = float4(i.pos.x * inv_w * 2.0 - 1.0, 1.0 - i.pos.y * inv_h * 2.0, 0.0, 1.0);
    o.col = i.col;
    return o;
}
float4 PSMain(PSIn i) : SV_Target {
    return i.col;
}
"""

HLSL_OVERLAY_TEX_BODY = r"""
cbuffer LineCB : register(b0) {
    float inv_w;
    float inv_h;
    float pad0;
    float pad1;
};
Texture2D<float4> g_tex : register(t0);
SamplerState      g_sam : register(s0);
struct VSIn {
    float2 pos : POSITION;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR;
};
struct PSIn {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
    float4 col : COLOR;
};
PSIn VSMain(VSIn i) {
    PSIn o;
    o.pos = float4(i.pos.x * inv_w * 2.0 - 1.0, 1.0 - i.pos.y * inv_h * 2.0, 0.0, 1.0);
    o.uv  = i.uv;
    o.col = i.col;
    return o;
}
float4 PSMain(PSIn i) : SV_Target {
    float a = g_tex.Sample(g_sam, i.uv).a * i.col.a;
    return float4(i.col.rgb, a);
}
"""

HLSL_EDGE_MIP_CS_BODY = r"""
cbuffer CB : register(b0) {
    int vx0; int vy0; int vx1; int vy1;
    uint dst_w; uint dst_h; uint p0; uint p1;
};
Texture2D<float4> g_src : register(t0);
RWTexture2D<unorm float4> g_dst : register(u0);
[numthreads(8, 8, 1)]
void CSMain(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= dst_w || tid.y >= dst_h) return;
    int2 mn = int2(vx0, vy0);
    int2 mx = int2(max(vx0, vx1 - 1), max(vy0, vy1 - 1));
    int2 b = int2(tid.xy) * 2;
    float4 c00 = g_src.Load(int3(clamp(b + int2(0, 0), mn, mx), 0));
    float4 c10 = g_src.Load(int3(clamp(b + int2(1, 0), mn, mx), 0));
    float4 c01 = g_src.Load(int3(clamp(b + int2(0, 1), mn, mx), 0));
    float4 c11 = g_src.Load(int3(clamp(b + int2(1, 1), mn, mx), 0));
    g_dst[tid.xy] = 0.25 * (c00 + c10 + c01 + c11);
}
"""


class ID3DBlobVtbl(ctypes.Structure):
    _fields_ = [
        ("QueryInterface", ctypes.c_void_p),
        ("AddRef", ctypes.c_void_p),
        ("Release", ctypes.WINFUNCTYPE(ctypes.c_ulong, ctypes.c_void_p)),
        ("GetBufferPointer", ctypes.WINFUNCTYPE(ctypes.c_void_p, ctypes.c_void_p)),
        ("GetBufferSize", ctypes.WINFUNCTYPE(ctypes.c_size_t, ctypes.c_void_p)),
    ]


class ID3DBlob(ctypes.Structure):
    _fields_ = [("lpVtbl", ctypes.POINTER(ID3DBlobVtbl))]


def compile_hlsl(source: str, name: str, entry: str, target: str) -> bytes:
    d3dc = ctypes.WinDLL("d3dcompiler_47.dll")
    d3dc.D3DCompile.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p,
        ctypes.c_void_p, ctypes.c_void_p,
        ctypes.c_char_p, ctypes.c_char_p,
        ctypes.c_uint, ctypes.c_uint,
        ctypes.POINTER(ctypes.c_void_p), ctypes.POINTER(ctypes.c_void_p),
    ]
    d3dc.D3DCompile.restype = ctypes.c_long

    src_b = source.encode("utf-8")
    code_ptr = ctypes.c_void_p()
    err_ptr = ctypes.c_void_p()
    D3DCOMPILE_OPTIMIZATION_LEVEL3 = (1 << 15)
    D3DCOMPILE_WARNINGS_ARE_ERRORS = (1 << 18)

    hr = d3dc.D3DCompile(
        src_b, len(src_b), name.encode("ascii"),
        None, None,
        entry.encode("ascii"), target.encode("ascii"),
        D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0,
        ctypes.byref(code_ptr), ctypes.byref(err_ptr),
    )

    err_msg = ""
    if err_ptr.value:
        eb = ctypes.cast(err_ptr, ctypes.POINTER(ID3DBlob)).contents
        e_sz = eb.lpVtbl.contents.GetBufferSize(err_ptr)
        e_buf = eb.lpVtbl.contents.GetBufferPointer(err_ptr)
        err_msg = ctypes.string_at(e_buf, e_sz).decode("utf-8", "replace")
        eb.lpVtbl.contents.Release(err_ptr)

    if hr < 0 or not code_ptr.value:
        raise RuntimeError(f"D3DCompile failed for {name} ({target}) hr=0x{hr & 0xFFFFFFFF:08X}:\n{err_msg}")

    cb = ctypes.cast(code_ptr, ctypes.POINTER(ID3DBlob)).contents
    c_sz = cb.lpVtbl.contents.GetBufferSize(code_ptr)
    c_buf = cb.lpVtbl.contents.GetBufferPointer(code_ptr)
    dxbc = ctypes.string_at(c_buf, c_sz)
    cb.lpVtbl.contents.Release(code_ptr)
    return dxbc


def format_c_array(name: str, data: bytes) -> str:
    lines = [f"static constexpr uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in data[i:i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main() -> None:
    kernels_src = KERNELS_INL.read_text(encoding="utf-8")
    vm_hlsl = "#define GP_HLSL 1\n" + kernels_src + "\n" + HLSL_PAGE_HELPERS + "\n" + HLSL_TILE_VM_CS_BODY
    rs_hlsl = "#define GP_HLSL 1\n" + HLSL_PAGE_HELPERS + "\n" + HLSL_RESAMPLE_AFFINE_CS_BODY
    vp_hlsl = "#define GP_HLSL 1\n" + kernels_src + "\n" + HLSL_VP_PROOF_PS_BODY

    src_hash = hashlib.sha256((kernels_src + HLSL_PAGE_HELPERS + HLSL_TILE_VM_CS_BODY + HLSL_RESAMPLE_AFFINE_CS_BODY +
                               HLSL_VP_PROOF_PS_BODY + HLSL_VP_STD_BODY + HLSL_LINE_BODY + HLSL_OVERLAY_TEX_BODY +
                               HLSL_EDGE_MIP_CS_BODY).encode("utf-8")).hexdigest()

    dxbc_vm = compile_hlsl(vm_hlsl, "gp_tile_vm.hlsl", "main", "cs_5_0")
    print(f"  [OK] kDxbcGpTileVmCS (cs_5_0): {len(dxbc_vm)} bytes DXBC")
    dxbc_rs = compile_hlsl(rs_hlsl, "gp_resample_affine.hlsl", "main", "cs_5_0")
    print(f"  [OK] kDxbcGpResampleAffineCS (cs_5_0): {len(dxbc_rs)} bytes DXBC")
    dxbc_vp = compile_hlsl(vp_hlsl, "gp_vp_proof.hlsl", "main", "ps_5_0")
    print(f"  [OK] kVpProofPS (ps_5_0): {len(dxbc_vp)} bytes DXBC")
    dxbc_vp_vs = compile_hlsl(HLSL_VP_STD_BODY, "gp_vp_std.hlsl", "VSMain", "vs_5_0")
    print(f"  [OK] kVpVS (vs_5_0): {len(dxbc_vp_vs)} bytes DXBC")
    dxbc_vp_ps = compile_hlsl(HLSL_VP_STD_BODY, "gp_vp_std.hlsl", "PSMain", "ps_5_0")
    print(f"  [OK] kVpPS (ps_5_0): {len(dxbc_vp_ps)} bytes DXBC")
    dxbc_ln_vs = compile_hlsl(HLSL_LINE_BODY, "gp_line.hlsl", "VSMain", "vs_5_0")
    print(f"  [OK] kLineVS (vs_5_0): {len(dxbc_ln_vs)} bytes DXBC")
    dxbc_ln_ps = compile_hlsl(HLSL_LINE_BODY, "gp_line.hlsl", "PSMain", "ps_5_0")
    print(f"  [OK] kLinePS (ps_5_0): {len(dxbc_ln_ps)} bytes DXBC")
    dxbc_ot_vs = compile_hlsl(HLSL_OVERLAY_TEX_BODY, "gp_overlay_tex.hlsl", "VSMain", "vs_5_0")
    print(f"  [OK] kOverlayTexVS (vs_5_0): {len(dxbc_ot_vs)} bytes DXBC")
    dxbc_ot_ps = compile_hlsl(HLSL_OVERLAY_TEX_BODY, "gp_overlay_tex.hlsl", "PSMain", "ps_5_0")
    print(f"  [OK] kOverlayTexPS (ps_5_0): {len(dxbc_ot_ps)} bytes DXBC")
    dxbc_em_cs = compile_hlsl(HLSL_EDGE_MIP_CS_BODY, "gp_edge_mip.hlsl", "CSMain", "cs_5_0")
    print(f"  [OK] kEdgeMipCS (cs_5_0): {len(dxbc_em_cs)} bytes DXBC")

    parts = [
        "#pragma once",
        "// Auto-generated by scripts/compile_gpu_playback_shaders.py via d3dcompiler_47.dll",
        "// Precompiled SM 5.0 DXBC shaders for CSP-Turbo Full GPU Playback Renderer (0 ms cold compile!)",
        "#include <cstdint>",
        "",
        "namespace csp_turbo::gp::dxbc {",
        f'static constexpr const char* kSourceSha256 = "{src_hash}";',
        "",
        format_c_array("kTileVmCS", dxbc_vm),
        "",
        format_c_array("kResampleAffineCS", dxbc_rs),
        "",
        "// PR 2B: D3D11FlipPresenter vp_ps_ + Color Profile Proofing (N-4: straight RGB -> proof LUT -> checker)",
        format_c_array("kVpProofPS", dxbc_vp),
        "",
        "// Precompiled D3D11FlipPresenter viewport/overlay shaders + GpuPlaybackEngine edge-mip CS (0 runtime D3DCompile!)",
        format_c_array("kVpVS", dxbc_vp_vs),
        "",
        format_c_array("kVpPS", dxbc_vp_ps),
        "",
        format_c_array("kLineVS", dxbc_ln_vs),
        "",
        format_c_array("kLinePS", dxbc_ln_ps),
        "",
        format_c_array("kOverlayTexVS", dxbc_ot_vs),
        "",
        format_c_array("kOverlayTexPS", dxbc_ot_ps),
        "",
        format_c_array("kEdgeMipCS", dxbc_em_cs),
        "",
        "} // namespace csp_turbo::gp::dxbc",
        "",
    ]
    OUT_HEADER.write_text("\n".join(parts), encoding="utf-8")
    print(f"Wrote {OUT_HEADER} ({OUT_HEADER.stat().st_size} bytes, sha256={src_hash[:16]}...)")


if __name__ == "__main__":
    main()
