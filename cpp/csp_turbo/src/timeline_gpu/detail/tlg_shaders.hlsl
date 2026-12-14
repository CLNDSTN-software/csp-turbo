// Engine 83 (GPU Timeline) — SM 5.0 shader source. Compiled at build time by
// scripts/compile_timeline_gpu_shaders.py into tlg_shaders_dxbc.hpp (SHA-256 checked by verify_csp_turbo_dll.py).
//
// Exactness rules (audit P0-2 / P1-1):
//   * No linear sampling anywhere: every texel is fetched with Load() at an integer coordinate.
//   * UNORM8 -> float -> round(v * 255) recovers the stored byte exactly; c / 255 written to a UNORM8 RTV
//     stores c exactly.
//   * Every blend is CSP's integer BlendPixel opaque-destination branch: c = floor((d*(255-a) + s*a) / 255).
//   * Every pass that writes the frame writes A = 255 explicitly.

cbuffer TlgCB : register(b0) {
    int4  g_dst;     // destination rect of the bound source texture (visual-local): x0, y0, x1, y1
    int4  g_src;     // source extent: cw, ch, 0, 0
    int4  g_band;    // band_x0, band_x1 (exclusive), line_x0, line_x1 (exclusive)
    int4  g_ph;      // y0, y1, band_on, 0
    uint4 g_cols;    // band_rgb (0x00RRGGBB), band_a, line_rgb, line_a
    uint4 g_solid;   // solid_rgb (0x00RRGGBB), 0, 0, 0
    int4  g_src_vp;  // PR 3 overscan window: src_off_x, src_off_y, vp_w, vp_h (viewport extent inside the source)
};

Texture2D<float4> t_src   : register(t0);   // ruler cache / Body cache / dim source
Texture2D<float4> t_under : register(t1);   // Under RT (opaque ruler + playhead) / dim destination

float4 vs_main(uint id : SV_VertexID) : SV_Position {
    const float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

uint3 tlg_u8x3(float3 v) { return (uint3)round(saturate(v) * 255.0); }
uint  tlg_u8(float v)    { return (uint)round(saturate(v) * 255.0); }
uint3 tlg_unpack(uint rgb) { return uint3((rgb >> 16) & 255u, (rgb >> 8) & 255u, rgb & 255u); }
float4 tlg_out(uint3 c)  { return float4(float3(c) / 255.0, 1.0); }

// BlendPixel (0x34AC900 / 0x34AC660) opaque-dst branch: playhead FillRect & stretched fractional-DPI blits.
uint3 tlg_blend(uint3 d, uint3 s, uint a) { return (d * (255u - a) + s * a) / 255u; }

// PWBlockRender Normal 100% (0x3494C70 / 0x3494F10) opaque-dst branch: 1:1 Body blits via vtbl+0x1B0 (0x1B0D500).
uint3 tlg_blend_q15(uint3 d, uint3 s, uint a) {
    const uint w = (a * 257u + 1u) >> 1;
    return (d * (32768u - w) + s * w + 16384u) >> 15;
}

int tlg_nn(int rel, int src_ext, int dst_ext) {
    if (dst_ext <= 0 || src_ext <= 0 || rel < 0) return 0;
    if (src_ext == dst_ext) return rel;
    return min(int((uint(rel) * uint(src_ext)) / uint(dst_ext)), src_ext - 1);
}

// The destination maps onto the viewport window [off, off + vp) of the (possibly overscan) source exactly as CSP's
// blit maps it onto its own viewport cache; panning inside the overscan only moves g_src_vp.xy.
int2 tlg_src_coord(int2 p) {
    const int2 rel = p - g_dst.xy;
    const int2 q = int2(tlg_nn(rel.x, g_src_vp.z, g_dst.z - g_dst.x), tlg_nn(rel.y, g_src_vp.w, g_dst.w - g_dst.y)) + g_src_vp.xy;
    return clamp(q, int2(0, 0), max(g_src.xy - 1, int2(0, 0)));
}

bool tlg_inside_dst(int2 p) { return p.x >= g_dst.x && p.y >= g_dst.y && p.x < g_dst.z && p.y < g_dst.w; }

// Pass 2: harvested [bar+0x318] ruler strip into the Under RT (opaque).
float4 ruler_ps(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    return tlg_out(tlg_u8x3(t_src.Load(int3(tlg_src_coord(p), 0)).rgb));
}

// Pass 3: playhead band + line into the Under RT, UNDER the Body (audit P0-1). d is re-read from the ruler
// source (identical to what pass 2 wrote at this pixel), so no framebuffer fetch is needed.
float4 playhead_ps(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    uint3 c = tlg_u8x3(t_src.Load(int3(tlg_src_coord(p), 0)).rgb);
    if (g_ph.z != 0 && p.x >= g_band.x && p.x < g_band.y) c = tlg_blend(c, tlg_unpack(g_cols.x), g_cols.y);
    if (p.x >= g_band.z && p.x < g_band.w)                c = tlg_blend(c, tlg_unpack(g_cols.z), g_cols.w);
    return tlg_out(c);
}

// Pass 4: straight-alpha Body over the opaque Under RT; writes A = 255.
// 1:1 blit matches vtbl+0x1B0 -> PWBlockRender (Q15); stretched fractional-DPI blit matches 0x1B06350 -> BlendPixel.
float4 composite_ps(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    const uint3 d = tlg_u8x3(t_under.Load(int3(p, 0)).rgb);
    if (!tlg_inside_dst(p)) return tlg_out(d);
    const float4 b = t_src.Load(int3(tlg_src_coord(p), 0));
    const uint3 s = tlg_u8x3(b.rgb);
    const uint  a = tlg_u8(b.a);
    // 1:1 = the viewport window (not the whole overscan texture) matches the destination: Q15 stays bit-exact.
    const bool is_1to1 = (g_src_vp.z == (g_dst.z - g_dst.x)) && (g_src_vp.w == (g_dst.w - g_dst.y));
    return tlg_out(is_1to1 ? tlg_blend_q15(d, s, a) : tlg_blend(d, s, a));
}

// Pass 5: opaque solid primitive (Temp Loop bracket / handles from temp_loop_prims()).
float4 solid_ps(float4 pos : SV_Position) : SV_Target {
    return tlg_out(tlg_unpack(g_solid.x));
}

// PR 3 procedural-rung kernel, golden-tested now: out-of-range dimming 0x3494690 (opacity 127/256, Normal,
// destination alpha preserved, empty cells skipped). t_under = destination (rgb, dA), t_src = dim source (rgb, sA).
float4 dim_ps(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    const float4 dv = t_under.Load(int3(p, 0));
    const float4 sv = t_src.Load(int3(p, 0));
    const uint3 d = tlg_u8x3(dv.rgb);
    const uint  da = tlg_u8(dv.a);
    const uint3 s = tlg_u8x3(sv.rgb);
    const uint  sa = tlg_u8(sv.a);
    uint3 c = d;
    if (sa != 0u && da != 0u) {
        const uint a = (sa * 127u) >> 8;
        const uint w = (a * 257u + 1u) >> 1;
        c = (d * (32768u - w) + s * w + 16384u) >> 15;
    }
    return float4(float3(c) / 255.0, float(da) / 255.0);
}
