"""Build-time HLSL SM 5.0 -> DXBC compiler for CSP-Turbo Full GPU Playback Renderer.

Reads `cpp/csp_turbo/src/gpu_playback/gp_blend_kernels.inl` (dual-compiled C++/HLSL
single source of truth), compiles `cs_tile_vm` and `cs_resample_affine` via Windows'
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
    uint solid_bgra;           // used when PageRef kind == GP_PAGE_SOLID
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

RWTexture2DArray<uint>     g_memo  : register(u0);
RWTexture2D<unorm float4>  g_frame : register(u1);

uint load_color_page(uint ref, uint2 lp, uint solid_bgra) {
    uint kind = (ref >> 28) & 0xFu;
    if (kind == GP_PAGE_TRANSPARENT) return 0u;
    if (kind == GP_PAGE_SOLID) return solid_bgra;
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
    return load_color_page(ref, uint2(sx & 255u, sy & 255u), o.solid_bgra);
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
            acc = load_color_page(o.quad0, p, o.solid_bgra);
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
            int slot = int(o.org_xy & 0xFFFFu);
            uint li = gp_adjust_luma_index(acc, flags);
            uint e_b = g_lut1d.Load(int3(int(acc & 0xFFu), slot, 0));
            uint e_g = g_lut1d.Load(int3(int((acc >> 8) & 0xFFu), slot, 0));
            uint e_r = g_lut1d.Load(int3(int((acc >> 16) & 0xFFu), slot, 0));
            uint e_l = g_lut1d.Load(int3(int(li), slot, 0));
            src = gp_adjust_apply(blend, e_b, e_g, e_r, e_l);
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
    uint  src_solid_bgra;   // fallback for GP_PAGE_SOLID entries
    uint  flags;            // bit 0 = nearest instead of Keys bicubic
    // Inverse affine: dst tile pixel (px, py) -> source offscreen pixel (sx, sy)
    //   sx = inv_m0 * (px + 0.5) + inv_m1 * (py + 0.5) + inv_m2
    //   sy = inv_m3 * (px + 0.5) + inv_m4 * (py + 0.5) + inv_m5
    float inv_m0;
    float inv_m1;
    float inv_m2;
    float inv_m3;
    float inv_m4;
    float inv_m5;
    float pad0;
    float pad1;
};

StructuredBuffer<ResampleJob> g_rjobs      : register(t0);
StructuredBuffer<uint>        g_page_table : register(t1);
Texture2DArray<uint>          g_src0       : register(t2);
Texture2DArray<uint>          g_src1       : register(t3);
Texture2DArray<uint>          g_src2       : register(t4);
Texture2DArray<uint>          g_src3       : register(t5);

RWTexture2DArray<uint>        g_memo       : register(u0);

uint fetch_src_xy(ResampleJob jb, int x, int y) {
    if (x < 0 || y < 0 || x >= jb.src_w || y >= jb.src_h) return 0u;
    int tx = x >> 8;
    int ty = y >> 8;
    if (tx < 0 || ty < 0 || tx >= jb.src_tiles_x || ty >= jb.src_tiles_y) return 0u;
    uint ref = g_page_table[jb.page_table_base + uint(ty * jb.src_tiles_x + tx)];
    uint kind = (ref >> 28) & 0xFu;
    if (kind == GP_PAGE_TRANSPARENT) return 0u;
    if (kind == GP_PAGE_SOLID) return jb.src_solid_bgra;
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

    uint out_px = 0x00FFFFFFu;
    if ((jb.flags & 1u) != 0u) {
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

    src_hash = hashlib.sha256((kernels_src + HLSL_PAGE_HELPERS + HLSL_TILE_VM_CS_BODY + HLSL_RESAMPLE_AFFINE_CS_BODY).encode("utf-8")).hexdigest()

    dxbc_vm = compile_hlsl(vm_hlsl, "gp_tile_vm.hlsl", "main", "cs_5_0")
    print(f"  [OK] kDxbcGpTileVmCS (cs_5_0): {len(dxbc_vm)} bytes DXBC")
    dxbc_rs = compile_hlsl(rs_hlsl, "gp_resample_affine.hlsl", "main", "cs_5_0")
    print(f"  [OK] kDxbcGpResampleAffineCS (cs_5_0): {len(dxbc_rs)} bytes DXBC")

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
        "} // namespace csp_turbo::gp::dxbc",
        "",
    ]
    OUT_HEADER.write_text("\n".join(parts), encoding="utf-8")
    print(f"Wrote {OUT_HEADER} ({OUT_HEADER.stat().st_size} bytes, sha256={src_hash[:16]}...)")


if __name__ == "__main__":
    main()
