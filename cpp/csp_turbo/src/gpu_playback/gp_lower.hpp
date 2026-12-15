#pragma once

// Engine 82 Universal GPU Playback Renderer: single layer-lowering policy seam (PR 1A).
//
// Pure C++20: no Win32, no D3D11, no CSP struct offsets. Everything the scene walker learns about a
// layer is packed into a POD `LayerFacts`; `plan_layer()` is the ONLY place that decides whether a
// layer is composited natively, needs a future rung (LUT / lazy / proxy), is skipped, or forces the
// whole frame back to stock CSP. `FeaturePolicy` carries the per-feature rung caps and the INI
// kill-switch mask (`gpu_playback_feature_mask`), and folds both into a deterministic `policy_hash()`.
//
// PR 1A contract: `FeaturePolicy::pr1a_default()` caps every not-yet-implemented feature to
// `Rung::Stock`, so `plan_layer` reproduces the legacy walker's IneligibleBit mask exactly.

#include <bit>
#include <cstddef>
#include <cstdint>

namespace csp_turbo::gp {

// Eligibility failure reasons (bitmask). Values are stable: they are reported through
// GpuPlaybackTelemetry::last_reject_mask and the E82 log.
enum IneligibleBit : uint32_t {
    kIneligNone            = 0u,
    kIneligUnsupportedMode = 1u << 0,
    kIneligCorrectionLayer = 1u << 1,
    kIneligLayerFx5DE      = 1u << 2,
    kIneligCustomProp640   = 1u << 3,
    kIneligMeshKeyframe    = 1u << 4,
    kIneligUnmatSpecial    = 1u << 5, // unmaterialized 3D/Vector/Text/CustomCB
    kIneligColorProof      = 1u << 6, // PWRender proof predicate (+0x138/+0x68/+0x132C&1/+0x38), +0x1338 subset, +0x1330
    kIneligNonRgb8         = 1u << 7,
    kIneligDeepNesting     = 1u << 8, // tree depth > 64 or isolated/clip stack depth >= 32
    kIneligTooLarge        = 1u << 9, // > 8192x8192
    kIneligDpiNotOne       = 1u << 10,
    kIneligNoRoot          = 1u << 11,
    kIneligSehFault        = 1u << 12,
    kIneligPolicyOff       = 1u << 13, // a Native feature was switched off via gpu_playback_feature_mask
    kIneligBudgetTooSmall  = 1u << 14, // VRAM budget < FrameWindow + LUT + minimum arenas (I-VRAM-ORDER)
};

// Lowering ladder, cheapest first. A feature's effective rung is the max of its default rung and
// the policy cap; Stock means "this frame falls back to CSP's own renderer".
enum class Rung : uint8_t {
    Native = 0u,
    Lut    = 1u,
    Lazy   = 2u,
    Proxy  = 3u,
    Stock  = 4u,
};
static constexpr uint32_t kRungCount = 5u;

// X(Name, IneligBit, DefaultRung, IniBit)
//   IneligBit: legacy rejection bit this feature lifts once it graduates from Stock.
//   IniBit:    bit index in TurboConfigExt::gpu_playback_feature_mask (cleared bit = force Stock).
#define GP_LAYER_FEATURES(X) \
    X(RasterRgb,          kIneligNone,            Rung::Native, 0)  \
    X(Paper,              kIneligNone,            Rung::Native, 1)  \
    X(Folder,             kIneligNone,            Rung::Native, 2)  \
    X(AffineKeyframe,     kIneligNone,            Rung::Native, 3)  \
    X(LargeCanvas,        kIneligTooLarge,        Rung::Native, 4)  \
    X(HiDpiView,          kIneligDpiNotOne,       Rung::Native, 5)  \
    X(BlankWhiteView,     kIneligColorProof,      Rung::Native, 6)  \
    X(LazyStatic3D,       kIneligUnmatSpecial,    Rung::Lazy,   7)  \
    X(LazyAnimated3D,     kIneligUnmatSpecial,    Rung::Lazy,   8)  \
    X(LazyVectorText,     kIneligUnmatSpecial,    Rung::Lazy,   9)  \
    X(KeyframedMask,      kIneligUnmatSpecial,    Rung::Lazy,   10) \
    X(NonAffineKeyframe,  kIneligMeshKeyframe,    Rung::Lazy,   11) \
    X(ExprGrayMono,       kIneligNonRgb8,         Rung::Native, 12) \
    X(LayerColorTint,     kIneligLayerFx5DE,      Rung::Native, 13) \
    X(TonalCorrection,    kIneligCorrectionLayer, Rung::Lut,    14) \
    X(ColorProofView,     kIneligColorProof,      Rung::Lut,    15) \
    X(SpatialCb20Fill,    kIneligCorrectionLayer, Rung::Proxy,  16) \
    X(LeafLayerFx,        kIneligLayerFx5DE,      Rung::Proxy,  17) \
    X(FolderLayerFx,      kIneligLayerFx5DE,      Rung::Proxy,  18) \
    X(LazyFillLayer,      kIneligUnmatSpecial,    Rung::Lazy,   19)

enum class FeatureId : uint8_t {
#define GP_FEAT_ENUM(Name, Bit, DefRung, IniBit) Name,
    GP_LAYER_FEATURES(GP_FEAT_ENUM)
#undef GP_FEAT_ENUM
    Count,
    None = 0xFFu, // rejection with no graduating feature (e.g. unsupported blend mode, PropID 0x640)
};
static constexpr uint32_t kFeatureCount = static_cast<uint32_t>(FeatureId::Count);
static_assert(kFeatureCount <= 32u, "feature kill-switch mask is 32-bit");

constexpr uint32_t feature_inelig_bit(FeatureId f) noexcept {
    switch (f) {
#define GP_FEAT_CASE(Name, Bit, DefRung, IniBit) case FeatureId::Name: return static_cast<uint32_t>(Bit);
        GP_LAYER_FEATURES(GP_FEAT_CASE)
#undef GP_FEAT_CASE
        default: return kIneligNone;
    }
}

constexpr Rung feature_default_rung(FeatureId f) noexcept {
    switch (f) {
#define GP_FEAT_CASE(Name, Bit, DefRung, IniBit) case FeatureId::Name: return DefRung;
        GP_LAYER_FEATURES(GP_FEAT_CASE)
#undef GP_FEAT_CASE
        default: return Rung::Stock;
    }
}

constexpr uint32_t feature_ini_bit(FeatureId f) noexcept {
    switch (f) {
#define GP_FEAT_CASE(Name, Bit, DefRung, IniBit) case FeatureId::Name: return static_cast<uint32_t>(IniBit);
        GP_LAYER_FEATURES(GP_FEAT_CASE)
#undef GP_FEAT_CASE
        default: return 0xFFu;
    }
}

// IniBit column must equal the enum order (dense 0..kFeatureCount-1) so mask bit i == FeatureId i.
#define GP_FEAT_DENSE(Name, Bit, DefRung, IniBit) \
    static_assert(static_cast<uint32_t>(FeatureId::Name) == static_cast<uint32_t>(IniBit), "GP_LAYER_FEATURES IniBit must match enum order");
GP_LAYER_FEATURES(GP_FEAT_DENSE)
#undef GP_FEAT_DENSE

enum class XformKind : uint8_t {
    Identity    = 0u,
    Affine      = 1u,
    Homography  = 2u, // PR 4
    RenderCache = 3u, // PR 1C (non-affine / mesh keyframes rendered by CSP)
};

enum class SurfaceOrigin : uint8_t {
    CspEager  = 0u, // resident PWOffscreen tiles read directly
    CspLazy   = 1u, // PR 1C: 3D / vector / text render cache, materialized on demand
    ProxyCb20 = 2u, // PR 3A: spatial correction fill proxies
    ProxyFx   = 3u, // PR 3B: layer-effect proxies
    Canon3D   = 4u, // E82 canonical 3D: virtual film-plane surface, pixels only in PagePool (never a CSP offscreen)
};

enum class TileState : uint8_t {
    Absent = 0u, // no pixels (and no default fill) at this tile
    Ready  = 1u, // resident & clean: safe to read from any thread
    Stale  = 2u, // dirty or unrasterized: needs materialize() on the UI thread
};

// PR 3A (Gate G5 C7): lazy-raster fill layers. SetDrawToRender (0x1423E3780) stores the generator in PropID
// 0x1E and its render type in PropID 0x1F; the generator renders into [layer+0xB8] at LOD 0 on demand, exactly
// like the 3D / vector caches the CspLazy rung already materializes (PWLayer::EnsureRendered + IsTileValid).
//   0x3C Gradient fill   generator 0x1424BA320, settings PropID 0x320 (shared_ptr<PWGradationFillInfo>)
//   0x14 Image material  generator 0x14244CC10, settings PropID 0x64 (ResizableImageInfo)
// NOTE: render type 0x14 (PropID 0x1F) is unrelated to PropID 0x14 (the vector-layer marker) and to the
// SpecialRenderType (PropID 0x21) kind 0x14 of Paper::Cb20.
static constexpr int32_t kPropDrawToRenderType = 0x1F;
static constexpr int32_t kPropGradationFill    = 0x320;
static constexpr int32_t kPropImageMaterial    = 0x64;
static constexpr int32_t kDrawTypeGradient     = 0x3C;
static constexpr int32_t kDrawTypeImageMat     = 0x14;

enum class FillKind : uint8_t {
    None          = 0u,
    Gradient      = 1u, // render type 0x3C + PropID 0x320
    ImageMaterial = 2u, // render type 0x14 + PropID 0x64
};

// Both the render type AND its settings holder must be present: a stray type without its blob (or a blob
// without the generator) is not a verified lazy-raster fill -> legacy path.
constexpr FillKind classify_fill_layer(bool has_type, int32_t render_type, bool has_320, bool has_64) noexcept {
    if (!has_type) return FillKind::None;
    if (render_type == kDrawTypeGradient && has_320) return FillKind::Gradient;
    if (render_type == kDrawTypeImageMat && has_64)  return FillKind::ImageMaterial;
    return FillKind::None;
}

// Verified @ 0x1425ACCA3 -> 0x1424E2B70 (0x142465760 / 0x1424656F0):
// CompositeLayerStackIntoOffscreen skips any layer carrying PropID 0x0708 or 0x0709 (File Object /
// Light Table / Frame) when PropID 0x07DA != 0, regardless of the view's hide_draft flag.
constexpr bool is_layer_hidden_by_7da(int32_t prop_7da, int32_t hide_draft, bool has_708, bool has_709) noexcept {
    return prop_7da != 0 && (hide_draft != 0 || has_708 || has_709);
}

// Gate G5 C8 (I-KEY-COMPLETE): CSP layers have NO revision counter (prop setters swap a fresh boost::any holder
// into [layer+0x68] and nothing increments). The fill identity therefore combines every cheap observable that
// changes on an edit: layer pointer, render type (0x1F), [layer+0x160] flags, the settings holder pointer
// (cand+0x28 of PropID 0x320 / 0x64) and the shared_ptr payload it holds. Holder addresses can be reused (ABA),
// so this key is NEVER the only invalidation: pixels are read only from tiles CSP itself reports clean
// (IsTileValid + content_gen / tile_write_seq epochs), and Stale tiles are re-materialized via EnsureRendered.
constexpr uint64_t fill_content_key(FillKind kind, uintptr_t layer, int32_t render_type, uint32_t flags160,
                                    uintptr_t holder, uintptr_t payload0) noexcept {
    if (kind == FillKind::None) return 0ULL;
    uint64_t h = 0x46494C4C4B455933ULL; // "FILLKEY3"
    const uint64_t w[5] = { static_cast<uint64_t>(layer),
                            static_cast<uint64_t>(static_cast<uint32_t>(render_type)) | (static_cast<uint64_t>(kind) << 32),
                            static_cast<uint64_t>(flags160), static_cast<uint64_t>(holder), static_cast<uint64_t>(payload0) };
    for (uint64_t v : w) {
        h ^= v;
        h *= 0x100000001B3ULL;
        h ^= h >> 29;
    }
    return h | 1ULL; // never 0 for a fill layer
}

// PR 1D payload for OpCode::Colorize: the resolved PWBlockRender layer-color / tone fields CSP feeds its
// layer-color kernels (0x1433F7970 RGB eval, 0x1433F7830 gray eval, ref_tint_from_lum). Built by
// resolve_colorize() from the Gate G3 property table (see gpu_playback_renderer.hpp). Pure POD; every
// field is hashed into the scope / folder / frame / pre-plan keys via key() (I-KEY-COMPLETE).
struct ColorizeSpec {
    uint8_t  mode        = 0u; // 0 = none (plain path, no Colorize op); 1 = active (PWBlockRender +0x50 use_layer_color)
    uint8_t  use_main    = 0u; // SetMainColor (0x14349A9F0) was called (Layer Sub Color, PropID 0x0B)
    uint8_t  use_sub     = 0u; // SetSubColor (0x14349A710) was called (Layer Color 0x0A / white-ink 0x5DD)
    uint8_t  alpha_only  = 0u; // 1 = tone eval may change alpha vs. (opacity * a) >> 8  (I-COLORIZE-ALPHA)
    uint8_t  mono_thresh = 128u; // +0x7C color_threshold (Mono)
    uint8_t  tone_mode   = 0u;   // +0x6C: 0 Color, 1 Gray, 2 Mono
    uint8_t  ink_flags   = 0x0Fu; // [0] +0x70 draw_black, [1] +0x74 draw_white, [2] +0x78, [3] +0x88 (Init defaults 1)
    uint8_t  alpha_thresh = 128u; // +0x80 alpha_threshold
    uint8_t  src_gray    = 0u;   // 1 = gray source plane (rbpp == 1) -> gray eval
    uint8_t  alpha_thr_en = 0u;  // +0x84 (lowered only for alpha-only sources, src_alpha == 1)
    uint8_t  src_alpha   = 0u;   // PR 1E: 1 = alpha-only source plane (Mono rbpp == 0) -> 0x143491D50: RGB = sub_color
    uint8_t  rsv[1]{};
    uint32_t main_bgra   = 0xFFFFFFFFu; // +0x60..+0x68 (lum == 255), B | G<<8 | R<<16 (A ignored)
    uint32_t sub_bgra    = 0xFF000000u; // +0x54..+0x5C (lum == 0)

    constexpr bool active() const noexcept { return mode != 0u; }

    // VM encoding (OpCode::Colorize, see gp_colorize_pixel): blend byte / flags byte.
    constexpr uint8_t mode_bits() const noexcept {
        return static_cast<uint8_t>((tone_mode & 3u) | ((src_gray & 1u) << 2) | ((alpha_thr_en & 1u) << 3) |
                                    ((src_alpha & 1u) << 4));
    }
    constexpr uint8_t ink_bits() const noexcept {
        return static_cast<uint8_t>((ink_flags & 0x0Fu) | ((use_main & 1u) << 4) | ((use_sub & 1u) << 5));
    }

    // True when the eval can make a pixel more transparent than (opacity * a) >> 8, or binarize alpha:
    // such a layer can never be an occluder (I-COLORIZE-ALPHA).
    constexpr bool alters_alpha() const noexcept {
        return active() && (tone_mode != 0u || alpha_thr_en != 0u);
    }

    // Deterministic 64-bit content key over every field that changes Colorize output (I-KEY-COMPLETE).
    constexpr uint64_t key() const noexcept {
        if (!active()) return 0ULL;
        uint64_t h = 0x434F4C4F52495A45ULL; // "COLORIZE"
        const uint64_t w0 = static_cast<uint64_t>(mode_bits()) | (static_cast<uint64_t>(ink_bits()) << 8) |
                            (static_cast<uint64_t>(mono_thresh) << 16) | (static_cast<uint64_t>(alpha_thresh) << 24) |
                            (static_cast<uint64_t>(alpha_only) << 32);
        const uint64_t w1 = static_cast<uint64_t>(main_bgra & 0x00FFFFFFu) | (static_cast<uint64_t>(sub_bgra & 0x00FFFFFFu) << 32);
        h ^= w0; h *= 0x100000001B3ULL; h ^= h >> 29;
        h ^= w1; h *= 0x100000001B3ULL; h ^= h >> 31;
        return h | 1ULL; // never 0 for an active spec
    }
    friend constexpr bool operator==(const ColorizeSpec& a, const ColorizeSpec& b) noexcept {
        return a.mode == b.mode && a.use_main == b.use_main && a.use_sub == b.use_sub && a.alpha_only == b.alpha_only &&
               a.mono_thresh == b.mono_thresh && a.tone_mode == b.tone_mode && a.ink_flags == b.ink_flags &&
               a.alpha_thresh == b.alpha_thresh && a.src_gray == b.src_gray && a.alpha_thr_en == b.alpha_thr_en &&
               a.src_alpha == b.src_alpha &&
               (a.main_bgra & 0x00FFFFFFu) == (b.main_bgra & 0x00FFFFFFu) && (a.sub_bgra & 0x00FFFFFFu) == (b.sub_bgra & 0x00FFFFFFu);
    }
};

// Raw CSP 5.2.1.0 layer-color / tone inputs, read by the walker (Gate G3 property table, I-PROP-TABLE).
// PWColor channels are 32-bit fixed point; the 8-bit value is the top byte (raw >> 24, 0x142198080).
struct ColorizeInputs {
    bool     layer_color_on = false; // PropID 0x000C (PropBag::GetInt32) != 0
    bool     has_color_0a   = false; // PropID 0x000A (PropBag::GetColor) present  -> sub_color
    bool     has_color_0b   = false; // PropID 0x000B (PropBag::GetColor) present  -> main_color
    uint8_t  c0a[3]{};               // R, G, B (raw >> 24)
    uint8_t  c0b[3]{};
    bool     fmt_has_color  = false; // ([layer+0x88]->+0x98 & 0x70) != 0  (RGB / Gray offscreen; Mono = no)
    bool     has_5dd        = false; // PropID 0x05DD {expr, draw_black, draw_white} (default {0,1,1})
    int32_t  expr = 0, expr_black = 1, expr_white = 1;
    bool     tone_on        = false; // PropID 0x05DE (PropBag::GetInt32) != 0  -> 0x5DC tone spec gate
    bool     has_5dc        = false; // PropID 0x05DC 32-byte tone spec (0x1423DB080)
    int32_t  tone[8]{ 0, 1, 1, 1, static_cast<int32_t>(0x80000000u), static_cast<int32_t>(0x80000000u), 1, 0 };
    bool     flag160_1      = false; // ([layer+0x160] & 1) (0x14233C070)
    bool     is_vector      = false; // has PropID 0x14 (0x142409580)
    bool     flag168_400    = false; // ([layer+0x168] & 0x400) (0x14233C060): tone also applies at mip LOD > 0
    bool     has_fx_12c     = false; // PropID 0x12C layer effect (0x1424CF970 may suppress the tone)
    bool     mask_thr_src   = false; // PropID 0x5E0 != 0 or 0x5E1 == 1 (mask threshold source, 0x1423D9BF0)
    uint32_t rbpp           = 4u;    // color surface Level-0 rbpp (4 RGB, 1 Gray, 0 alpha-only)
    bool     has_mask       = false; // an enabled layer mask is applied
    bool     multi_mask     = false; // two distinct enabled masks (m0 && m1)
    uint16_t opacity        = 256u;
    uint8_t  blend_mode     = 0u;
};

enum class ColorizeVerdict : uint8_t {
    Plain   = 0u, // use_layer_color == 0: CSP's plain kernels (no Colorize op)
    Lowered = 1u, // fully represented by OpCode::Colorize
    Stock   = 2u, // representable only by CSP (unverified CSP path): whole frame -> Stock
};

namespace detail {
constexpr uint32_t bgra_of(uint8_t r, uint8_t g, uint8_t b) noexcept {
    return 0xFF000000u | static_cast<uint32_t>(b) | (static_cast<uint32_t>(g) << 8) | (static_cast<uint32_t>(r) << 16);
}
} // namespace detail

// Pure replica of CSP 5.2.1.0's per-layer PWBlockRender layer-color setup (verified disassembly):
//   PWLayerRenderer::GetLayerColor (vtable 0x144D29610 slot +0x18 = 0x1425A97D0): 0x0C on -> sub = 0x0A,
//     main = 0x0B only if the [+0x88] offscreen format has a color plane (& 0x70); 0x0C off -> if 0x5DD
//     {expr != 0, !draw_black, draw_white} then sub = white.
//   Tone reader 0x1425A7180: 0x5DE gates the 0x5DC spec; it applies iff ([+0x160]&1 || vector) && mode in
//     {1,2} && (mip LOD == 0 || [+0x168]&0x400) && no 0x12C effect veto, or alpha_threshold_en.
//   SetToneParams 0x14349A7B0: thresholds = max(1, raw >> 24); modes 1/2 force use_layer_color with
//     black/white defaults when no layer color was set. PWBlockRender::Init 0x14348DAA0 resets every field.
// Anything whose CSP behavior was not fully pinned down returns Stock (never a silent approximation):
// folders/passthrough (caller), non-Normal blends, masked / Mono-tone alpha-only sources, RGB/Gray alpha threshold,
// LOD-dependent tone (no [+0x168]&0x400), 0x12C effects, mask thresholds, and the Mono opacity override.
constexpr ColorizeVerdict resolve_colorize(const ColorizeInputs& in, ColorizeSpec& out) noexcept {
    out = ColorizeSpec{};
    // --- GetLayerColor ---
    bool use_sub = false, use_main = false;
    uint8_t sub[3]{ 0u, 0u, 0u }, mainc[3]{ 255u, 255u, 255u };
    if (in.layer_color_on) {
        if (in.has_color_0a) { use_sub = true; sub[0] = in.c0a[0]; sub[1] = in.c0a[1]; sub[2] = in.c0a[2]; }
        if (in.fmt_has_color && in.has_color_0b) { use_main = true; mainc[0] = in.c0b[0]; mainc[1] = in.c0b[1]; mainc[2] = in.c0b[2]; }
    } else if (in.has_5dd && in.expr != 0 && in.expr_black == 0 && in.expr_white != 0) {
        use_sub = true; sub[0] = sub[1] = sub[2] = 255u;
    }
    // --- Tone reader (0x1425A7180) ---
    const bool    spec   = in.tone_on && in.has_5dc;
    const int32_t mode   = in.tone[0];

    // --- PR 1E / 1F / Issue #109: alpha-only source plane (Mono abpp 1 / rbpp 0, 8-bit or 1-bit L0) ---
    // PWBlockRender::Render 0x143498C90:
    //   - Unmasked Normal: 0x143491D50 (tone_mode != 2) computes RGB = sub_color, eff = (raw * opacity) >> 8,
    //     optional alpha threshold (+0x84), then Normal blend (== ref_alpha_only_to_rgb).
    //   - Single-masked Normal (PR 1F): 0x143491540 / 0x1434919A0 without alpha threshold or mask threshold
    //     compute eff = ((raw * opacity) >> 8) * mk1 / 255 -> Normal blend, matching TileVmCS
    //     Src -> Colorize(opacity) -> Mask -> Blend(op=256) bit-for-bit. (With alpha threshold, CSP thresholds
    //     AFTER masking whereas Colorize runs before Mask, so has_mask && alpha_thr_en stays Stock.)
    //   - Non-Normal supported blend modes (excluding Copy mode 30, which weights by opacity separately from
    //     source alpha): every non-30 blend kernel in gp_blend_non30_pixel computes sa = (raw_a * op) >> 8 then
    //     modulates by mask, so Colorize(opacity) -> Mask -> Blend(mode, op=256) matches 0 LSB.
    // The plain path (no Colorize op) would composite the packed 0x00FFFFFF RGB (white ink, Issue #93), so an
    // alpha-only source ALWAYS lowers to Colorize (src_alpha) or falls back to Stock, never Plain.
    if (in.rbpp == 0u) {
        if (in.blend_mode == 30u) return ColorizeVerdict::Stock;           // Copy mode 30 separates opacity from src_a
        if (in.mask_thr_src) return ColorizeVerdict::Stock;                // mask-threshold source (+0x8C)
        if (in.multi_mask) return ColorizeVerdict::Stock;                  // 2 distinct masks on alpha-only unverified
        if (spec && (mode < 0 || mode > 2)) return ColorizeVerdict::Stock;
        if (spec && mode == 2) return ColorizeVerdict::Stock;              // Mono tone: 0x1434923D0 not modelled
        if (in.has_mask && spec && in.tone[7] != 0) return ColorizeVerdict::Stock; // alpha threshold runs after mask
        if (spec && mode == 1) {
            if (in.blend_mode != 0u) return ColorizeVerdict::Stock;        // Gray tone + non-Normal unverified
            if (in.has_mask && !(in.tone[1] == 1 && in.tone[2] == 1)) return ColorizeVerdict::Stock;
        }
        // PR 1F (Gate G5 §4.1): masked + Layer Color (use_layer_color +0x50) dispatches to 0x1434919A0, whose tone
        // evaluator 0x143489D80 applies the 0x5DC draw_black / draw_white inks. Only both-inks-on (rgb = sub,
        // alpha unchanged for g = 0) is verified -> a single-ink tone spec with tint stays Stock.
        if (in.has_mask && spec && (use_sub || use_main) && !(in.tone[1] == 1 && in.tone[2] == 1)) {
            return ColorizeVerdict::Stock;
        }
        out.mode      = 1u;
        out.src_alpha = 1u;
        out.use_sub   = use_sub ? 1u : 0u;
        out.sub_bgra  = detail::bgra_of(sub[0], sub[1], sub[2]);
        if (spec && in.tone[7] != 0) {
            const uint32_t at = static_cast<uint32_t>(in.tone[5]) >> 24;
            out.alpha_thr_en = 1u;
            out.alpha_thresh = static_cast<uint8_t>(at < 1u ? 1u : at);
        }
        out.alpha_only = out.alters_alpha() ? 1u : 0u;
        return ColorizeVerdict::Lowered;
    }

    const uint32_t ink_black = static_cast<uint32_t>(in.tone[1]), ink_white = static_cast<uint32_t>(in.tone[2]);
    const uint32_t f78 = static_cast<uint32_t>(in.tone[3]), f88 = static_cast<uint32_t>(in.tone[6]);
    if (spec && (mode < 0 || mode > 2)) return ColorizeVerdict::Stock;
    if (spec && in.tone[7] != 0) return ColorizeVerdict::Stock;          // alpha threshold (re-thresholded after masks)
    // 0x1425A72A4..0x1425A7372: Mono + tone_flag_88 may force the layer opacity to 0x100 (conditions depend on
    // PropID 0x64 / 0x1423C93D0 / mip LOD) -> only representable when the opacity already is 0x100.
    if (spec && mode == 2 && f88 != 0u && in.opacity < 256u) return ColorizeVerdict::Stock;
    const bool a_base = spec && (mode == 1 || mode == 2) && (in.flag160_1 || in.is_vector);
    if (a_base && in.has_fx_12c) return ColorizeVerdict::Stock;          // 0x1424CF970 veto not modelled
    if (a_base && !in.flag168_400) return ColorizeVerdict::Stock;        // tone on at LOD 0 only: LOD-dependent
    const bool tone_active = a_base;
    // NOTE: 0x1425B0F08..0x1425B1085 (gray / threshold conversion of the layer colors) is dead on this path:
    // the tone reader zeroes its 6th out-param (0x1425A7273) before anything can set it, so the colors are
    // passed to SetSubColor / SetMainColor unconverted.

    if (!use_sub && !use_main && !tone_active) return ColorizeVerdict::Plain;

    // --- Everything below uses CSP's layer-color kernels ---
    // Issue #109: for Layer Color / white-ink tint without tone_active, Colorize tints RGB and computes
    // (a * opacity) >> 8, matching all non-30 blend modes in gp_blend_non30_pixel bit-for-bit.
    // Copy mode 30 and tone_active non-Normal blends stay Stock.
    if (in.blend_mode == 30u) return ColorizeVerdict::Stock;
    if (tone_active && in.blend_mode != 0u) return ColorizeVerdict::Stock;
    if (in.rbpp != 4u && in.rbpp != 1u) return ColorizeVerdict::Stock;   // unknown source plane
    if (in.has_mask && in.mask_thr_src) return ColorizeVerdict::Stock;   // mask threshold re-binarizes
    if (tone_active && (ink_black > 1u || ink_white > 1u || f78 > 1u || f88 > 1u)) return ColorizeVerdict::Stock;
    out.mode      = 1u;
    out.use_sub   = use_sub ? 1u : 0u;
    out.use_main  = use_main ? 1u : 0u;
    out.src_gray  = (in.rbpp == 1u) ? 1u : 0u;
    out.sub_bgra  = detail::bgra_of(sub[0], sub[1], sub[2]);
    out.main_bgra = detail::bgra_of(mainc[0], mainc[1], mainc[2]);
    if (tone_active) {
        out.tone_mode = static_cast<uint8_t>(mode);
        out.ink_flags = static_cast<uint8_t>((ink_black & 1u) | ((ink_white & 1u) << 1) | ((f78 & 1u) << 2) | ((f88 & 1u) << 3));
        if (mode == 2) {
            const uint32_t ct = static_cast<uint32_t>(in.tone[4]) >> 24, at = static_cast<uint32_t>(in.tone[5]) >> 24;
            out.mono_thresh  = static_cast<uint8_t>(ct < 1u ? 1u : ct);
            out.alpha_thresh = static_cast<uint8_t>(at < 1u ? 1u : at);
        }
    }
    out.alpha_only = out.alters_alpha() ? 1u : 0u;
    return ColorizeVerdict::Lowered;
}

// ============================================================================
// PR 3B: ProxyFx leaf layer effects (Border / Watercolor Edge / Tone / Extract Line), Gate G5B
// ============================================================================
//
// CompositeSingleLayer (0x1425AE920) reaches the effect tail CompositeLayerFx (0x1425B0780, call 0x1425AFC4B)
// ONLY when the layer has no active mask (renderer vtbl+0x20 = 0x1425A70B0 == 0 at 0x1425AF892); masked effect
// layers take the separate path 0x1425B1540 (EnsureMask + its own cb50 / cb46 calls with the mask threaded into
// cb46). cb46 (0x1424C8390 -> PWLayerEffectInfo::Render 0x142620C80) composites the effect pieces SEQUENTIALLY onto
// the destination with the layer's own opacity / blend (legacy edge UNDER, then the layer re-composited on top),
// so only opacity 256 + Normal is separable into "render the effect onto a transparent scratch at (256, Normal,
// comp_a 1), then Blend in TileVmCS". Everything else stays Stock in PR 3B (documented, never approximated).

// Canonical PWLayerEffectInfo parameter scalars needed for the halo (Gate G5B §3 / §4).
struct FxInfoParams {
    int32_t border_on    = 0;   // +0x28 EffectEdge
    int32_t watercolor   = 0;   // +0x2C EffectWaterEdge (1 = watercolor edge)
    int32_t edge_new     = 0;   // +0x50 LayerEffectEdgeNewRender
    int32_t water_smooth = 0;   // +0x60 smooth-algorithm flag
    int32_t xline_on     = 0;   // +0xA0 EffectLine
    int32_t tone_on      = 0;   // +0x108 EffectTone
    int32_t suppress     = 0;   // +0x14 Render: nonzero suppresses Border
    double  width        = 0.0; // +0x38 edge width (px @ 100 %)
    double  range        = 0.0; // +0x58 watercolor range (px)
    double  blur         = 0.0; // +0x78 watercolor blur width (px)
};

namespace detail {
constexpr int32_t ceil_pos(double v) noexcept {
    if (!(v > 0.0)) return 0;              // NaN / <= 0 -> 0
    if (v > 1.0e6) return 1000000;
    const int32_t t = static_cast<int32_t>(v);
    return (static_cast<double>(t) < v) ? t + 1 : t;
}
} // namespace detail

// Conservative halo (px at mip `mip`) >= CSP's own cb52 / GetAffectedRect (0x1426228D0) and every cb50 prep read
// (Gate G5B §3): s = 1 / 2^mip; Edge new ceil((w + 0.5) s), legacy ceil(w s) + 1; Watercolor smooth ceil(s range),
// legacy ceil(s range + 1) + ceil(s blur); Extract Line: kernel radius max(2, ceil(3 s')) + source lock +3 + final
// inflate +1 at its processing mip s', which is never coarser than the composite mip (0x1426236FC converts rects by
// <</>> delta-mip), so <= 7 px at the composite mip -> 8 (processing-mip choice r14d still UNVERIFIED); Tone 0. The
// max of the new / legacy edge formulas is used so the (expression-mode dependent) EdgeNew gate never under-reports.
constexpr int32_t fx_halo_px(const FxInfoParams& p, uint32_t mip) noexcept {
    if (mip > 7u) mip = 7u;
    const double s = 1.0 / static_cast<double>(1u << mip);
    int32_t halo = 0;
    if (p.border_on != 0) {
        if (p.watercolor == 1) {
            const int32_t smooth = detail::ceil_pos(s * p.range - 1e-8);
            const int32_t legacy = detail::ceil_pos(s * p.range + 1.0) + detail::ceil_pos(s * p.blur);
            halo = (p.water_smooth == 1) ? smooth : ((p.water_smooth == 0) ? legacy : 0);
            if (halo < smooth) halo = smooth;
        } else {
            const int32_t nw = detail::ceil_pos((p.width + 0.5) * s);
            const int32_t lg = detail::ceil_pos(p.width * s) + 1;
            halo = (nw > lg) ? nw : lg;
        }
    }
    if (p.xline_on != 0) {
        constexpr int32_t xl = 8;      // <= 3 + 3 + 1 px at a processing mip never coarser than `mip`
        if (halo < xl) halo = xl;
    }
    return halo;
}

enum class FxProxyVerdict : uint8_t {
    None  = 0u, // no active PropID 0x12C PWLayerEffectInfo: not an effect layer
    Proxy = 1u, // static unmasked unclipped Normal 100 % leaf raster: CompositeLayerFx -> scratch -> PagePool
    Stock = 2u, // effect layer whose CSP path is not separable / not verified: whole frame Stock
};

enum class FxProxyReject : uint8_t {
    None = 0u, ForeignCb50, Folder, Special, Animated, Masked, Clipped, Opacity, Blend, Tone5DE, Prop640, Unreadable,
};

struct FxProxyInputs {
    bool     has_fx_info     = false; // PropID 0x12C shared_ptr<PWLayerEffectInfo> non-null
    bool     cb50_is_fx      = false; // PropID 0x50 == LayerEffect::Cb50 (0x1424C91C0)
    bool     is_folder       = false; // FolderLayerFx (kill bit 18) stays Stock in PR 3B
    bool     is_paper        = false;
    bool     is_special      = false; // 3D / vector / text / correction / fill layer (own cb50 / lazy cache)
    bool     animated        = false; // own or inherited keyframes / 2D camera (transform x halo unverified)
    bool     has_mask        = false; // active mask -> CSP takes 0x1425B1540 (mask threaded into cb46)
    bool     clipped         = false; // Clip to Layer Below (clip coupling with the effect tail unverified)
    uint16_t opacity         = 256u;
    uint8_t  blend           = 0u;
    bool     tone_5de        = false; // PropID 0x5DE expression tone (0x1425A7180 interplay with cb46 unverified)
    bool     prop_640        = false;
    bool     info_readable   = true;  // canonical parameter hash read without an SEH fault
    FxProxyReject reject     = FxProxyReject::None; // out: first failing gate (telemetry)
};

constexpr FxProxyVerdict classify_leaf_fx(FxProxyInputs& in) noexcept {
    in.reject = FxProxyReject::None;
    if (!in.has_fx_info) return FxProxyVerdict::None;
    FxProxyReject r = FxProxyReject::None;
    if (!in.cb50_is_fx)               r = FxProxyReject::ForeignCb50;
    else if (in.is_folder)            r = FxProxyReject::Folder;
    else if (in.is_paper || in.is_special) r = FxProxyReject::Special;
    else if (in.animated)             r = FxProxyReject::Animated;
    else if (in.has_mask)             r = FxProxyReject::Masked;
    else if (in.clipped)              r = FxProxyReject::Clipped;
    else if (in.opacity != 256u)      r = FxProxyReject::Opacity;
    else if (in.blend != 0u)          r = FxProxyReject::Blend;
    else if (in.tone_5de)             r = FxProxyReject::Tone5DE;
    else if (in.prop_640)             r = FxProxyReject::Prop640;
    else if (!in.info_readable)       r = FxProxyReject::Unreadable;
    in.reject = r;
    return (r == FxProxyReject::None) ? FxProxyVerdict::Proxy : FxProxyVerdict::Stock;
}

// ---- Canonical PWLayerEffectInfo parameter hash (Gate G5B §4 / §5, CopyParams 0x14261D090) ----
// Exactly the fields CopyParams copies (verified field-by-field in this PR): every volatile cache / runtime slot
// (+0x18/+0x20 Edge chain, +0x90/+0x98 Extract-Line chain, +0xF8/+0x100 Tone chain, +0x160, +0x190..+0x1DF,
// +0x9E0/+0x9E8) and all struct padding are excluded, so a cache rebuild never changes the key while ANY Border /
// Watercolor / Tone / Extract Line parameter edit does.
//   vector<u64> at +0xB0 and +0x128 ({first, last, end}); std::map<int,int> at +0xD8 ({head, size}, MSVC node:
//   left +0, parent +8, right +0x10, isnil +0x19, pair<const int,int> at +0x1C; OperatorNew(0x28) in the ctor).
static constexpr uint32_t kFxInfoBytes = 0xA10u;
static constexpr uint16_t kFxCanonI32[] = {
    0x08, 0x0C, 0x10, 0x14, 0x28, 0x2C, 0x30, 0x48, 0x4C, 0x50, 0x60, 0xA0, 0xA4, 0xA8, 0xAC, 0xC8, 0xCC, 0xD0, 0xD4,
    0x108, 0x118, 0x11C, 0x120, 0x124, 0x148, 0x14C, 0x150, 0x168, 0x16C, 0x17C, 0x180, 0x184, 0x188,
};
static constexpr uint16_t kFxCanonI64[] = {
    0x38, 0x40, 0x58, 0x68, 0x70, 0x78, 0x80, 0x88, 0xE8, 0xF0, 0x110, 0x140, 0x158, 0x170, 0x9F0, 0x9F8, 0xA00, 0xA08,
};
static constexpr uint16_t kFxTableOff[2] = { 0x1E0, 0x5E0 }; // 2 x 1 KB tables (memcpy 0x400 in CopyParams)
static constexpr uint32_t kFxTableBytes  = 0x400u;
static constexpr uint32_t kFxVecB0   = 0xB0u;
static constexpr uint32_t kFxVec128  = 0x128u;
static constexpr uint32_t kFxMapD8   = 0xD8u;
static constexpr uint32_t kFxMaxVecElems = 512u;
static constexpr uint32_t kFxMaxMapNodes = 256u;

struct FxHash64 {
    uint64_t h = 0x46585041524D5331ULL; // "FXPARMS1"
    constexpr void add(uint64_t v) noexcept {
        h ^= v + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
        h *= 0x100000001B3ULL;
        h ^= h >> 29;
    }
};

namespace detail {
inline uint64_t load_le(const uint8_t* p, uint32_t n) noexcept {
    uint64_t v = 0ULL;
    for (uint32_t i = 0u; i < n; ++i) v |= static_cast<uint64_t>(p[i]) << (8u * i);
    return v;
}
} // namespace detail

// Pure hash over an already-captured snapshot: `raw` = the 0xA10-byte object, `vec_b0` / `vec_128` = the vector
// elements, `map_kv` = in-order (key, value) pairs. Called by hash_layer_effect_info_seh (gp_csp_sandbox.hpp).
inline uint64_t hash_fx_info_canonical(const uint8_t* raw, const uint64_t* vec_b0, uint32_t n_b0,
                                       const uint64_t* vec_128, uint32_t n_128,
                                       const int32_t* map_kv, uint32_t n_map) noexcept {
    FxHash64 h{};
    for (uint16_t o : kFxCanonI32) h.add(detail::load_le(raw + o, 4u) | (static_cast<uint64_t>(o) << 40));
    for (uint16_t o : kFxCanonI64) h.add(detail::load_le(raw + o, 8u) ^ (static_cast<uint64_t>(o) * 0xBF58476D1CE4E5B9ULL));
    for (uint16_t t : kFxTableOff) {
        h.add(0x5441424C45000000ULL | t);
        for (uint32_t i = 0u; i < kFxTableBytes; i += 8u) h.add(detail::load_le(raw + t + i, 8u));
    }
    h.add(0x5645434230000000ULL | n_b0);
    for (uint32_t i = 0u; i < n_b0; ++i) h.add(vec_b0[i]);
    h.add(0x5645433132380000ULL | n_128);
    for (uint32_t i = 0u; i < n_128; ++i) h.add(vec_128[i]);
    h.add(0x4D41504438000000ULL | n_map);
    for (uint32_t i = 0u; i < n_map; ++i) {
        h.add(static_cast<uint64_t>(static_cast<uint32_t>(map_kv[2u * i])) |
              (static_cast<uint64_t>(static_cast<uint32_t>(map_kv[2u * i + 1u])) << 32));
    }
    return h.h | 1ULL; // never 0 for a readable effect info
}

// Halo-relevant scalars of a captured snapshot.
inline FxInfoParams fx_info_params_of(const uint8_t* raw) noexcept {
    FxInfoParams p{};
    auto i32 = [&](uint32_t o) noexcept { return static_cast<int32_t>(detail::load_le(raw + o, 4u)); };
    auto f64 = [&](uint32_t o) noexcept { return std::bit_cast<double>(detail::load_le(raw + o, 8u)); };
    p.suppress = i32(0x14); p.border_on = i32(0x28); p.watercolor = i32(0x2C); p.edge_new = i32(0x50);
    p.water_smooth = i32(0x60); p.xline_on = i32(0xA0); p.tone_on = i32(0x108);
    p.width = f64(0x38); p.range = f64(0x58); p.blur = f64(0x78);
    return p;
}

// Layer Color / expression props CSP's cb50 / cb46 read (PropID 0x0C on, 0x0A / 0x0B colors, 0x5DC / 0x5DE tone,
// 0x640) folded into the ProxyFx key (Gate G5B §4: Layer Colour is NOT inside the info object).
struct FxColorProps {
    int32_t  p0c = 0, p5de = 0, p640 = 0;
    uint32_t c0a[3]{}, c0b[3]{};
    int32_t  t5dc[8]{};
    uint32_t renderer_flags = 0u; // [PWLayerRenderer+0xB8] | [+0xBC] << 1 (layer flag 0x1000 inside CompositeLayerFx)
};
constexpr uint64_t fx_color_props_key(const FxColorProps& c) noexcept {
    FxHash64 h{};
    h.h = 0x4658434F4C4F5253ULL; // "FXCOLORS"
    h.add(static_cast<uint32_t>(c.p0c)); h.add(static_cast<uint32_t>(c.p5de)); h.add(static_cast<uint32_t>(c.p640));
    for (int k = 0; k < 3; ++k) { h.add(c.c0a[k]); h.add(c.c0b[k]); }
    for (int k = 0; k < 8; ++k) h.add(static_cast<uint32_t>(c.t5dc[k]));
    h.add(c.renderer_flags);
    return h.h;
}

// The walker evaluates a layer in stages because later facts (mask / color surface registration)
// are only gathered once the header checks pass, and the legacy rejection order must be preserved.
enum class PlanStage : uint8_t {
    Header = 0u, // property-bag facts, before any surface registration
    Masks  = 1u, // after mask surfaces were registered (Raster, Paper, Folder)
    Leaf   = 2u, // leaf raster: draw-callback / FX checks + color surface registration
    Final  = 3u, // leaf raster: transform x mask combination
};

struct LayerFacts {
    PlanStage stage = PlanStage::Header;

    // --- Header stage ---
    bool     is_folder         = false;
    bool     is_paper          = false;
    bool     inactive_cel      = false; // walked only for census; never composited
    bool     has_layer_fx_5de  = false; // PropID 0x5DE != 0
    bool     has_prop_640      = false; // PropID 0x640 != 0 (Show Mask Area / custom overlay)
    bool     is_3d             = false;
    bool     is_vector         = false;
    bool     is_text           = false;
    bool     is_correction     = false; // flag 0x10 with a non-paper cb20 on a non-folder layer
    bool     is_nonvisual      = false; // audio / guide track: no pixels at all
    bool     has_keyframes     = false; // PropID 0x840 != 0
    bool     kf_affine_ok      = false; // keyframe transform decoded and affine
    bool     kf_homography_ok  = false; // PR 4: decoded projective (mode 2/3) map, unmasked, invertible, all w > 0
    bool     blend_supported   = true;
    uint8_t  blend_mode        = 0u;

    // --- Masks stage ---
    bool     mask_format_bad   = false;

    // --- Leaf stage ---
    bool     leaf_fx_unsupported = false; // non-noop cb50 draw callback or PropID 0x12C effect
    bool     has_color_mipmap    = false;
    bool     color_format_bad    = false;
    bool     color_registered    = false;

    // --- Final stage ---
    bool     has_world_xform   = false; // composed world transform is not identity
    bool     has_world_homography = false; // PR 4: the composed world transform is projective (XformKind::Homography)
    bool     has_mask_surface  = false;

    // --- PR 1C (Header stage) ---
    bool     has_enabled_mask  = false; // IsMaskEnabled && ([+0xC8] || [+0x98]) on this layer itself
    // --- PR 1C (Final stage) --- the Header plan's lazy feature (FeatureId::None for eager layers)
    FeatureId lazy_feature     = FeatureId::None;

    // --- PR 1D (Header stage) --- Layer Color (PropID 0x0C) on a folder / passthrough folder: CSP's folder
    // layer-color path is not verified (Gate G3) -> Stock via LayerColorTint.
    bool     folder_layer_color = false;
    // --- Issue #113 (Header stage) --- keyframed folder (PropID 0x083F != 0) with an enabled mask:
    // CSP transforms [folder+0xC8] via KF_RenderMask, which Engine 82 does not yet materialize lazily -> Stock.
    bool     folder_kf_mask     = false;
    // --- PR 2A (Header stage) --- tonal correction layer: PropID 0x21 kind 0x0D with cb20 == Correction::Cb20
    // (0x1424B6580, Gate G4). Other cb20 kinds (0x0A/0x0B/0x0C/0x0E gradient / fill / tone / pattern) are
    // spatial fills (SpatialCb20Fill, PR 3A).
    bool     correction_tonal  = false;
    // --- PR 1D (Final stage) --- resolve_colorize() verdict for a leaf raster (Plain when never resolved).
    ColorizeVerdict colorize_verdict = ColorizeVerdict::Plain;
    bool     colorize_tone     = false; // PropID 0x5DE tone gate set (ExprGrayMono, kill bit 12)
    bool     colorize_tint     = false; // Layer Color / white-ink sub color in use (LayerColorTint, kill bit 13)
    bool     colorize_mono     = false; // PR 1E: alpha-only (Mono rbpp 0) source plane (ExprGrayMono, kill bit 12)

    ColorizeSpec colorize{};

    // --- PR 3A (Header stage) --- lazy-raster Gradient / Image Material fill layer (Gate G5 C7).
    FillKind fill_kind     = FillKind::None;
    bool     fill_animated = false; // own or inherited keyframes (PropID 0x0840 / 0x083F): legacy path, unverified

    // --- PR 3B (Leaf / Final stage) --- classify_leaf_fx() verdict of an active PropID 0x12C layer effect.
    // Proxy -> the leaf lowers as SurfaceOrigin::ProxyFx (LeafLayerFx, kill bit 17); never consulted unless
    // leaf_fx_unsupported is set.
    FxProxyVerdict fx_proxy = FxProxyVerdict::None;
};

// PR 2A: outcome of the UI-thread LUT bake / recheck of one tonal correction layer (LutBaker + LutBank).
enum class AdjustVerdict : uint8_t {
    Pending       = 0u, // not probed yet (census / pre-resolve): never rendered
    Lowered       = 1u, // certified 1D RGB or Luma table resident in a LutBank slot
    Coupled3D     = 2u, // color-coupled correction (Hue/Saturation, Color Balance): PR 2B
    Spatial       = 3u, // output depends on position: PR 3A
    AlphaCoupled  = 4u, // RGB depends on source alpha: not an RGB LUT
    ProbeFailed   = 5u, // probe refused / faulted / kernel wrote nothing
    SlotExhausted = 6u, // every LutBank slot referenced within kRetireFrames
    Uncertified3D = 7u, // PR 2B: 3D LUT (18^3 / 52^3) exceeded the 2 LSB certification bound
};

// PR 2B: Color Profile Proofing LUT state of the current view (UI-thread ProofBaker, Gate G5 §1).
enum class ProofVerdict : uint8_t {
    Off         = 0u, // proof predicate false: nothing to apply
    Ready       = 1u, // certified 52^3 LUT resident for the live PWRender proof key
    Baking      = 2u, // chunked bake in progress (Stock until certified)
    Uncertified = 3u, // tetrahedral model > 2 LSB (stepped CMYK ink curves) -> Stock for this key
    ProbeFailed = 4u, // IsReady / Convert refused or faulted
    NotSettled  = 5u, // [r+0x78] / [r+0x7C] dirty: CSP has not pushed the new settings yet
    Unsupported = 6u, // restricted layer subset (+0x1338), display-only re-composite, blank-white + proof
};

enum class PlanAction : uint8_t {
    Accept = 0u, // continue lowering this layer at `rung`
    Skip   = 1u, // drop this layer silently (non-visual / no pixels / unregistrable surface)
    Reject = 2u, // whole frame falls back to Stock (`inelig` / `blend_mask` say why)
};

struct LayerPlan {
    PlanAction    action     = PlanAction::Accept;
    Rung          rung       = Rung::Native;
    FeatureId     feature    = FeatureId::None;
    uint32_t      inelig     = kIneligNone;
    uint64_t      blend_mask = 0ULL;
    XformKind     xform      = XformKind::Identity;
    SurfaceOrigin origin     = SurfaceOrigin::CspEager;

    constexpr bool lazy()     const noexcept { return origin == SurfaceOrigin::CspLazy; }
    constexpr bool accepted() const noexcept { return action == PlanAction::Accept; }
    constexpr bool rejected() const noexcept { return action == PlanAction::Reject; }
    constexpr bool skipped()  const noexcept { return action == PlanAction::Skip; }
};

struct FeaturePolicy {
    uint32_t feature_mask = 0xFFFFFFFFu; // bit i = FeatureId i enabled
    Rung     cap[kFeatureCount]{};       // max rung the build supports for each feature
    // I-SEH-LATCH: once CspSandbox faulted inside a CSP callee, every Rung::Lazy feature is Stock for
    // the rest of the process (no further EnsureRendered / EnsureMask calls).
    bool     lazy_disabled = false;
    // PR 2B: color-coupled tonal corrections may bake tetrahedral 3D LUTs (TonalCorrection, kill bit 14).
    bool     lut3d = false;
    // PR 4: projective (mode 2/3) keyframes resample natively in ResampleCS (XformKind::Homography) instead of
    // the CspLazy RenderCache; still gated by NonAffineKeyframe (kill bit 11).
    bool     homography = false;
    // PR 4: bounded materialize-ahead of static CspLazy layers on inactive cels during playback.
    bool     materialize_ahead = false;

    // Today's capability: the four native features run natively, everything else is Stock.
    static constexpr FeaturePolicy pr1a_default(uint32_t mask = 0xFFFFFFFFu) noexcept {
        FeaturePolicy p{};
        p.feature_mask = mask;
        for (uint32_t i = 0u; i < kFeatureCount; ++i) p.cap[i] = Rung::Stock;
        p.cap[static_cast<uint32_t>(FeatureId::RasterRgb)]      = Rung::Native;
        p.cap[static_cast<uint32_t>(FeatureId::Paper)]          = Rung::Native;
        p.cap[static_cast<uint32_t>(FeatureId::Folder)]         = Rung::Native;
        p.cap[static_cast<uint32_t>(FeatureId::AffineKeyframe)] = Rung::Native;
        return p;
    }

    // PR 1B capability: fixed-capacity FrameWindow (LargeCanvas), unified ViewMap (HiDpiView) and the
    // blank-white view (BlankWhiteView) run natively; each keeps its kill-switch bit.
    static constexpr FeaturePolicy pr1b_default(uint32_t mask = 0xFFFFFFFFu) noexcept {
        FeaturePolicy p = pr1a_default(mask);
        p.cap[static_cast<uint32_t>(FeatureId::LargeCanvas)]    = Rung::Native;
        p.cap[static_cast<uint32_t>(FeatureId::HiDpiView)]      = Rung::Native;
        p.cap[static_cast<uint32_t>(FeatureId::BlankWhiteView)] = Rung::Native;
        return p;
    }

    // PR 1C capability: CSP-materialized lazy surfaces (CspSandbox + ScopedCspMaterializeOp). Static and
    // animated 3D, vector/text/balloon, keyframed masked layers and non-affine/mesh keyframes (RenderCache)
    // lower at Rung::Lazy; each keeps its kill-switch bit (7..11) and `sandbox_tripped` forces all to Stock.
    static constexpr FeaturePolicy pr1c_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr1b_default(mask);
        p.cap[static_cast<uint32_t>(FeatureId::LazyStatic3D)]      = Rung::Lazy;
        p.cap[static_cast<uint32_t>(FeatureId::LazyAnimated3D)]    = Rung::Lazy;
        p.cap[static_cast<uint32_t>(FeatureId::LazyVectorText)]    = Rung::Lazy;
        p.cap[static_cast<uint32_t>(FeatureId::KeyframedMask)]     = Rung::Lazy;
        p.cap[static_cast<uint32_t>(FeatureId::NonAffineKeyframe)] = Rung::Lazy;
        p.lazy_disabled = sandbox_tripped;
        return p;
    }

    // PR 1D capability: OpCode::Colorize (straight alpha, zero VRAM). Expression-color tone (PropID 0x5DE /
    // 0x5DC, Gray/Mono inks) lowers via ExprGrayMono (kill bit 12); Layer Color (0x0C / 0x0A / 0x0B and the
    // 0x5DD white-ink sub color) via LayerColorTint (kill bit 13). Non-layer-color effects stay Stock.
    static constexpr FeaturePolicy pr1d_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr1c_default(mask, sandbox_tripped);
        p.cap[static_cast<uint32_t>(FeatureId::ExprGrayMono)]   = Rung::Native;
        p.cap[static_cast<uint32_t>(FeatureId::LayerColorTint)] = Rung::Native;
        return p;
    }

    // PR 2A capability: 1D per-channel RGB and Luma tonal corrections (Brightness/Contrast, Level, Tone Curve,
    // Invert, Posterization, Binarization, Gradient Map) lower as OpCode::Adjust over a certified LutBank table
    // (TonalCorrection, kill bit 14, Rung::Lut). 3D-coupled and spatial cb20 layers stay Stock (PR 2B / 3A).
    static constexpr FeaturePolicy pr2a_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr1d_default(mask, sandbox_tripped);
        p.cap[static_cast<uint32_t>(FeatureId::TonalCorrection)] = Rung::Lut;
        return p;
    }

    // PR 2B capability: 3D-coupled tonal corrections (Hue/Saturation/Luminosity, Color Balance, Channel Mixer,
    // ...) lower as OpCode::Adjust over a certified tetrahedral Lut3DBank table (still TonalCorrection, kill
    // bit 14), and Color Profile Proofing runs in vp_ps_ over a certified 52^3 proof LUT (ColorProofView, kill
    // bit 15, Rung::Lut). Spatial cb20 fills and layer effects stay Stock (PR 3A / 3B).
    static constexpr FeaturePolicy pr2b_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr2a_default(mask, sandbox_tripped);
        p.cap[static_cast<uint32_t>(FeatureId::ColorProofView)] = Rung::Lut;
        p.lut3d = true;
        return p;
    }

    // PR 3A capability (Gate G5 C7): Gradient (render type 0x3C) and Image Material (0x14) lazy-raster fill
    // layers lower through the CspLazy rung (EnsureRendered + IsTileValid; LazyFillLayer, kill bit 19). Spatial
    // cb20 comic-frame kinds (SpatialCb20Fill) and layer effects stay Stock.
    static constexpr FeaturePolicy pr3a_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr2b_default(mask, sandbox_tripped);
        p.cap[static_cast<uint32_t>(FeatureId::LazyFillLayer)] = Rung::Lazy;
        return p;
    }

    // PR 3B capability (Gate G5B): static, unmasked, unclipped Normal 100 % leaf rasters carrying an active PropID
    // 0x12C PWLayerEffectInfo (cb50 == LayerEffect::Cb50) lower through the transient-scratch ProxyFx rung
    // (CompositeLayerFx -> scratch PWOffscreen -> PagePool; LeafLayerFx, kill bit 17, Rung::Proxy). Folder effects
    // (FolderLayerFx, bit 18) and spatial cb20 fills (SpatialCb20Fill, bit 16) stay Stock.
    static constexpr FeaturePolicy pr3b_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr3a_default(mask, sandbox_tripped);
        p.cap[static_cast<uint32_t>(FeatureId::LeafLayerFx)] = Rung::Proxy;
        return p;
    }

    // PR 4 capability: projective keyframes (Free Transform / Perspective, ResizableImageInfo mode 2/3) on unmasked
    // leaf rasters lower as XformKind::Homography (ResampleCS projective jobs, still NonAffineKeyframe kill bit 11:
    // killed -> Stock); masked / inherited / degenerate ones keep the CspLazy RenderCache. Materialize-ahead pre-warms
    // static CspLazy layers of inactive cels inside a <= 1 ms leftover budget (never while sandbox-tripped).
    static constexpr FeaturePolicy pr4_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        FeaturePolicy p = pr3b_default(mask, sandbox_tripped);
        p.homography        = true;
        p.materialize_ahead = true;
        return p;
    }

    // The policy the shipping renderer uses.
    static constexpr FeaturePolicy current_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        return pr4_default(mask, sandbox_tripped);
    }

    // PR 4: may a projective keyframe lower natively under this policy?
    constexpr bool homography_enabled() const noexcept {
        return homography && effective(FeatureId::NonAffineKeyframe) != Rung::Stock;
    }
    // PR 4: may the renderer pre-materialize static CspLazy layers ahead of playback (I-SEH-LATCH respected)?
    constexpr bool materialize_ahead_enabled() const noexcept { return materialize_ahead && !lazy_disabled; }

    // PR 2B: may a color-coupled correction bake a 3D LUT under this policy?
    constexpr bool lut3d_enabled() const noexcept { return lut3d && effective(FeatureId::TonalCorrection) != Rung::Stock; }

    constexpr bool enabled(FeatureId f) const noexcept {
        return f != FeatureId::None && static_cast<uint32_t>(f) < kFeatureCount &&
               ((feature_mask >> static_cast<uint32_t>(f)) & 1u) != 0u;
    }

    // Effective rung: Stock when killed or unknown, else max(default rung, cap).
    constexpr Rung effective(FeatureId f) const noexcept {
        if (!enabled(f)) return Rung::Stock;
        const Rung d = feature_default_rung(f);
        const Rung c = cap[static_cast<uint32_t>(f)];
        const Rung r = (static_cast<uint8_t>(c) > static_cast<uint8_t>(d)) ? c : d;
        if (lazy_disabled && (r == Rung::Lazy || r == Rung::Proxy)) return Rung::Stock; // I-SEH-LATCH (PR 3B: Proxy too)
        // I-SEH-LATCH: LUT bakes probe CSP's correction kernel / color converter through the same CspSandbox.
        if (lazy_disabled && (f == FeatureId::TonalCorrection || f == FeatureId::ColorProofView)) return Rung::Stock;
        return r;
    }

    // Deterministic FNV-1a over the *effective* rung table, so two policies that lower every
    // feature identically hash identically (folded into scope/frame cache keys in PR 1B+).
    constexpr uint64_t policy_hash() const noexcept {
        uint64_t h = 0xCBF29CE484222325ULL;
        for (uint32_t i = 0u; i < kFeatureCount; ++i) {
            h ^= static_cast<uint64_t>(static_cast<uint8_t>(effective(static_cast<FeatureId>(i)))) | (static_cast<uint64_t>(i) << 8);
            h *= 0x100000001B3ULL;
        }
        h ^= kFeatureCount;
        h *= 0x100000001B3ULL;
        h ^= lut3d_enabled() ? 0x3DULL : 0ULL; // PR 2B: 3D LUT capability changes what a correction lowers to
        h *= 0x100000001B3ULL;
        h ^= homography_enabled() ? 0x4F4DULL : 0ULL; // PR 4: projective keyframes lower natively vs RenderCache
        h *= 0x100000001B3ULL;
        return h;
    }
};

namespace detail {
constexpr LayerPlan plan_reject(FeatureId f, uint32_t bit, const FeaturePolicy& pol) noexcept {
    LayerPlan p{};
    p.action  = PlanAction::Reject;
    p.feature = f;
    p.rung    = Rung::Stock;
    p.inelig  = bit;
    (void)pol;
    return p;
}
constexpr LayerPlan plan_skip() noexcept {
    LayerPlan p{};
    p.action = PlanAction::Skip;
    return p;
}
// A feature that is supported natively but switched off by the kill-switch mask.
constexpr bool native_killed(FeatureId f, const FeaturePolicy& pol) noexcept {
    return pol.effective(f) == Rung::Stock;
}
} // namespace detail

// Single, pure, total rejection site. For each stage the checks run in the exact order the legacy
// walker used, so the first failing check decides the reported IneligibleBit. A feature whose
// effective rung is not Stock would be lowered instead of rejected (PR 1B+); with pr1a_default()
// every such feature is Stock, reproducing the legacy behavior bit-for-bit.
constexpr LayerPlan plan_layer(const LayerFacts& f, const FeaturePolicy& pol) noexcept {
    using detail::plan_reject;
    LayerPlan out{};
    switch (f.stage) {
        case PlanStage::Header: {
            if (f.has_layer_fx_5de) {
                // PR 1D (Gate G3): PropID 0x5DE is the expression-color tone gate (0x1423DB6A0 -> 0x5DC spec,
                // tone reader 0x1425A7180). An eager leaf raster defers to the Final-stage colorize verdict when
                // ExprGrayMono is live; folders, paper and lazy layers keep the legacy Stock path.
                const bool defer = !f.is_folder && !f.is_paper && !f.is_3d && !f.is_vector && !f.is_text &&
                                   pol.effective(FeatureId::ExprGrayMono) != Rung::Stock;
                const FeatureId fx = f.is_folder ? FeatureId::FolderLayerFx : FeatureId::LeafLayerFx;
                // PR 3B: the ProxyFx rung (LeafLayerFx = Proxy) renders PropID 0x12C effects, never the 0x5DE
                // expression tone, so a non-deferred 0x5DE layer stays Stock whatever LeafLayerFx lowers to.
                if (!defer) return plan_reject(fx, kIneligLayerFx5DE, pol);
            }
            if (f.folder_layer_color) return plan_reject(FeatureId::LayerColorTint, kIneligLayerFx5DE, pol);
            if (f.folder_kf_mask)     return plan_reject(FeatureId::KeyframedMask, kIneligUnmatSpecial, pol);
            if (f.has_prop_640) return plan_reject(FeatureId::None, kIneligCustomProp640, pol);
            FeatureId lazy_feat = FeatureId::None;
            if (f.is_3d || f.is_vector || f.is_text) {
                // LazyStatic3D (prop_840 == 0) and LazyAnimated3D (prop_840 != 0) are separate kill switches.
                const FeatureId lz = f.is_3d ? (f.has_keyframes ? FeatureId::LazyAnimated3D : FeatureId::LazyStatic3D)
                                             : FeatureId::LazyVectorText;
                if (pol.effective(lz) == Rung::Stock) return plan_reject(lz, kIneligUnmatSpecial, pol);
                lazy_feat = lz;
            }
            if (lazy_feat == FeatureId::None && f.fill_kind != FillKind::None && !f.is_folder && !f.is_paper &&
                !f.is_correction && !f.fill_animated) {
                // PR 3A: static Gradient / Image Material -> CspLazy ([layer+0xB8] materialized by EnsureRendered,
                // read only where IsTileValid). Killed (bit 19) or sandbox-tripped -> Stock. Keyframed fills keep
                // the legacy path (CSP bakes 0x0834 into [+0xB8]; the fill-generator + 0x0848 interplay is unverified).
                if (pol.effective(FeatureId::LazyFillLayer) == Rung::Stock) {
                    return plan_reject(FeatureId::LazyFillLayer, kIneligUnmatSpecial, pol);
                }
                lazy_feat = FeatureId::LazyFillLayer;
            }
            if (f.is_correction) {
                // PR 2A: tonal (kind 0x0D) corrections lower via OpCode::Adjust; spatial cb20 fills stay Stock.
                const FeatureId cf = f.correction_tonal ? FeatureId::TonalCorrection : FeatureId::SpatialCb20Fill;
                if (pol.effective(cf) == Rung::Stock) return plan_reject(cf, kIneligCorrectionLayer, pol);
                // Keyframed corrections, 0x5DE tone/effect and unsupported modes: not verified -> Stock.
                if (f.has_keyframes || f.has_layer_fx_5de || f.is_folder || f.is_paper) {
                    return plan_reject(cf, kIneligCorrectionLayer, pol);
                }
                if (!f.blend_supported) {
                    LayerPlan r = plan_reject(FeatureId::None, kIneligUnsupportedMode, pol);
                    if (f.blend_mode < 64u) r.blend_mask = (1ULL << f.blend_mode);
                    return r;
                }
                out.feature = cf;
                out.rung    = pol.effective(cf);
                return out;
            }
            if (f.is_nonvisual) return detail::plan_skip();
            if (lazy_feat != FeatureId::None) {
                // 3D / vector / text: CSP's canvas-space render cache [layer+0xB8] read as CspLazy. Keyframes
                // on such layers are baked into that cache by CSP (RenderCache: never re-transformed by us).
                out.origin = SurfaceOrigin::CspLazy;
                out.xform  = f.has_keyframes ? XformKind::RenderCache : XformKind::Identity;
            } else if (f.has_keyframes) {
                if (!f.kf_affine_ok) {
                    if (pol.effective(FeatureId::NonAffineKeyframe) == Rung::Stock) {
                        return plan_reject(FeatureId::NonAffineKeyframe, kIneligMeshKeyframe, pol);
                    }
                }
                if (!f.kf_affine_ok && f.kf_homography_ok && !f.has_enabled_mask && !f.is_folder && !f.is_paper &&
                    pol.homography_enabled()) {
                    // PR 4: native projective resample of the untransformed 0x0848 source (eager origin).
                    out.xform = XformKind::Homography;
                } else if (!f.kf_affine_ok) {
                    lazy_feat  = FeatureId::NonAffineKeyframe;
                    out.xform  = XformKind::RenderCache;
                    out.origin = SurfaceOrigin::CspLazy;
                } else if (f.has_enabled_mask && !f.is_folder && !f.is_paper &&
                           pol.effective(FeatureId::KeyframedMask) == Rung::Lazy) {
                    // Keyframed masked raster: CSP-transformed color [+0xB8] (EnsureRendered) and mask [+0xC8]
                    // (EnsureMask) are read untransformed -> stock-identical for linked AND unlinked masks.
                    lazy_feat  = FeatureId::KeyframedMask;
                    out.xform  = XformKind::RenderCache;
                    out.origin = SurfaceOrigin::CspLazy;
                } else {
                    out.xform = XformKind::Affine;
                }
            }
            if (!f.blend_supported) {
                LayerPlan r = plan_reject(FeatureId::None, kIneligUnsupportedMode, pol);
                if (f.blend_mode < 64u) r.blend_mask = (1ULL << f.blend_mode);
                return r;
            }
            // Kill switches for natively supported features (default mask: never fires).
            const FeatureId kind = f.is_paper ? FeatureId::Paper : (f.is_folder ? FeatureId::Folder : FeatureId::RasterRgb);
            if (detail::native_killed(kind, pol)) return plan_reject(kind, kIneligPolicyOff, pol);
            if (out.xform == XformKind::Affine && detail::native_killed(FeatureId::AffineKeyframe, pol)) {
                return plan_reject(FeatureId::AffineKeyframe, kIneligPolicyOff, pol);
            }
            if (lazy_feat != FeatureId::None) {
                out.feature = lazy_feat;
                out.rung    = Rung::Lazy;
                return out;
            }
            out.feature = kind;
            out.rung    = pol.effective(kind);
            return out;
        }
        case PlanStage::Masks: {
            // Unsupported mask bit depth (abpp != 1): no rung represents it (PR 1D lifts tone/tint only).
            if (f.mask_format_bad) return plan_reject(FeatureId::ExprGrayMono, kIneligNonRgb8, pol);
            const FeatureId kind = f.is_paper ? FeatureId::Paper : (f.is_folder ? FeatureId::Folder : FeatureId::RasterRgb);
            out.feature = kind;
            out.rung    = pol.effective(kind);
            return out;
        }
        case PlanStage::Leaf: {
            if (f.leaf_fx_unsupported) {
                // PR 3B: only a classify_leaf_fx() Proxy verdict under a live LeafLayerFx rung is representable.
                if (f.fx_proxy != FxProxyVerdict::Proxy || pol.effective(FeatureId::LeafLayerFx) != Rung::Proxy) {
                    return plan_reject(FeatureId::LeafLayerFx, kIneligUnmatSpecial, pol);
                }
                if (!f.has_color_mipmap) return detail::plan_skip();
                if (f.color_format_bad) return plan_reject(FeatureId::LeafLayerFx, kIneligUnmatSpecial, pol);
                if (!f.color_registered) return plan_reject(FeatureId::LeafLayerFx, kIneligUnmatSpecial, pol); // identity needs the source
                out.feature = FeatureId::LeafLayerFx;
                out.rung    = Rung::Proxy;
                out.origin  = SurfaceOrigin::ProxyFx;
                return out;
            }
            if (!f.has_color_mipmap) return detail::plan_skip();
            // Unsupported color plane layout: no rung represents it (PR 1D lifts tone/tint only).
            if (f.color_format_bad) return plan_reject(FeatureId::ExprGrayMono, kIneligNonRgb8, pol);
            if (!f.color_registered) return detail::plan_skip();
            out.feature = FeatureId::RasterRgb;
            out.rung    = pol.effective(FeatureId::RasterRgb);
            return out;
        }
        case PlanStage::Final: {
            if (f.is_correction) {
                // PR 2A: the corrected image is CSP's own composite of correction(acc) (no layer pixels).
                // Effects, Layer Color / tone and masks under an inherited transform are not verified -> Stock.
                const FeatureId cf = f.correction_tonal ? FeatureId::TonalCorrection : FeatureId::SpatialCb20Fill;
                if (pol.effective(cf) == Rung::Stock || f.leaf_fx_unsupported ||
                    f.colorize_verdict != ColorizeVerdict::Plain || ((f.has_world_xform || f.has_world_homography) && f.has_mask_surface)) {
                    return plan_reject(cf, kIneligCorrectionLayer, pol);
                }
                out.feature = cf;
                out.rung    = pol.effective(cf);
                return out;
            }
            // PR 3B: ProxyFx leaf. CSP's CompositeLayerFx bakes the effect AND the Layer Color (renderer vtbl+0x18
            // inside cb46) into the scratch render, so no Colorize op is ever applied on top; any transform / mask /
            // clip / non-proxy verdict is Stock (classify_leaf_fx already gates them; re-checked here).
            if (f.leaf_fx_unsupported) {
                if (f.fx_proxy != FxProxyVerdict::Proxy || pol.effective(FeatureId::LeafLayerFx) != Rung::Proxy ||
                    (f.has_world_xform || f.has_world_homography) || f.has_mask_surface || f.lazy_feature != FeatureId::None ||
                    f.has_layer_fx_5de || f.colorize_tone) {
                    return plan_reject(FeatureId::LeafLayerFx, kIneligUnmatSpecial, pol);
                }
                out.feature = FeatureId::LeafLayerFx;
                out.rung    = Rung::Proxy;
                out.origin  = SurfaceOrigin::ProxyFx;
                return out;
            }
            // Lazy layers read CSP's canvas-space caches and never take our world transform: one with an
            // inherited (ancestor folder) transform cannot be represented -> Stock with its legacy bit.
            if (f.lazy_feature != FeatureId::None) {
                if ((f.has_world_xform || f.has_world_homography)) return plan_reject(f.lazy_feature, feature_inelig_bit(f.lazy_feature), pol);
                out.feature = f.lazy_feature;
                out.rung    = pol.effective(f.lazy_feature);
                out.origin  = SurfaceOrigin::CspLazy;
                if (out.rung == Rung::Stock) return plan_reject(f.lazy_feature, feature_inelig_bit(f.lazy_feature), pol);
                return out;
            }
            if (f.has_world_homography) {
                // PR 4: projective world transform. Eager raster masks are never projectively resampled, so a
                // masked one (cannot come from plan Header, which routes masked keyframes to RenderCache) is Stock.
                if (!pol.homography_enabled()) return plan_reject(FeatureId::NonAffineKeyframe, kIneligMeshKeyframe, pol);
                if (f.has_mask_surface) return plan_reject(FeatureId::KeyframedMask, kIneligUnmatSpecial, pol);
                out.xform = XformKind::Homography;
            } else if (f.has_world_xform) {
                out.xform = XformKind::Affine;
                // Eager raster path only affine-transforms color, never masks: until KeyframedMask is Native,
                // any masked non-RenderCache child inheriting a parent folder transform stays Stock.
                if (f.has_mask_surface && pol.effective(FeatureId::KeyframedMask) != Rung::Native) {
                    return plan_reject(FeatureId::KeyframedMask, kIneligUnmatSpecial, pol);
                }
            }
            // PR 1D: tone (0x5DE) and Layer Color tint. Unverified CSP paths and killed features -> Stock with
            // the legacy kIneligLayerFx5DE bit (what the pre-PR-1D walker reported for PropID 0x5DE).
            if (f.has_layer_fx_5de && !f.colorize_tone && pol.effective(FeatureId::ExprGrayMono) != Rung::Stock) {
                return plan_reject(FeatureId::LeafLayerFx, kIneligLayerFx5DE, pol); // deferred but never resolved
            }
            if (f.colorize_tone || f.colorize_tint || f.colorize_mono || f.colorize_verdict != ColorizeVerdict::Plain) {
                const bool gm = f.colorize_tone || f.colorize_mono;
                const FeatureId cf = gm ? FeatureId::ExprGrayMono : FeatureId::LayerColorTint;
                // PR 1E: an alpha-only source keeps the legacy kIneligNonRgb8 bit (what Issue #93 reported).
                const uint32_t cbit = (f.colorize_mono && !f.colorize_tone) ? kIneligNonRgb8 : kIneligLayerFx5DE;
                if (f.colorize_verdict == ColorizeVerdict::Stock) return plan_reject(cf, cbit, pol);
                if (f.colorize_mono && f.colorize_verdict == ColorizeVerdict::Plain) return plan_reject(cf, cbit, pol); // never white ink
                if (gm && pol.effective(FeatureId::ExprGrayMono) == Rung::Stock) {
                    return plan_reject(FeatureId::ExprGrayMono, cbit, pol);
                }
                if (f.colorize_tint && pol.effective(FeatureId::LayerColorTint) == Rung::Stock) {
                    return plan_reject(FeatureId::LayerColorTint, kIneligLayerFx5DE, pol);
                }
                if (f.colorize_verdict == ColorizeVerdict::Lowered) {
                    out.feature = cf;
                    out.rung    = pol.effective(cf);
                    return out;
                }
            }
            out.feature = FeatureId::RasterRgb;
            out.rung    = pol.effective(FeatureId::RasterRgb);
            return out;
        }
    }
    return plan_reject(FeatureId::None, kIneligSehFault, pol); // unreachable: stage out of range
}

// PR 2A: UI-thread LUT resolve verdict of a tonal correction layer (sole decision point for its rung).
constexpr LayerPlan plan_adjust(AdjustVerdict v, const FeaturePolicy& pol) noexcept {
    if (pol.effective(FeatureId::TonalCorrection) == Rung::Stock || v != AdjustVerdict::Lowered) {
        return detail::plan_reject(FeatureId::TonalCorrection, kIneligCorrectionLayer, pol);
    }
    LayerPlan out{};
    out.feature = FeatureId::TonalCorrection;
    out.rung    = pol.effective(FeatureId::TonalCorrection);
    return out;
}

// Canvas-level gate (LargeCanvas feature). Legacy limit: 8192 x 8192 (full-canvas frame texture).
// PR 1B lifts it through the fixed-capacity FrameWindow; 65535 px stays a hard limit (int16 tile coords).
constexpr LayerPlan plan_canvas(int32_t canvas_w, int32_t canvas_h, const FeaturePolicy& pol) noexcept {
    LayerPlan out{};
    if (canvas_w > 65535 || canvas_h > 65535) {
        return detail::plan_reject(FeatureId::LargeCanvas, kIneligTooLarge, pol);
    }
    if ((canvas_w > 8192 || canvas_h > 8192) && pol.effective(FeatureId::LargeCanvas) == Rung::Stock) {
        return detail::plan_reject(FeatureId::LargeCanvas, kIneligTooLarge, pol);
    }
    if (canvas_w > 8192 || canvas_h > 8192) {
        out.feature = FeatureId::LargeCanvas;
        out.rung    = pol.effective(FeatureId::LargeCanvas);
    }
    return out;
}

// View-level gate (HiDpiView / BlankWhiteView / ColorProofView). `color_proof` = the Gate G5 C1 PWRender
// proof predicate ([r+0x138] && [r+0x68] && ([r+0x132C] & 1) && [r+0x38]); `blank_white` = renderer +0x1330.
// PR 2B: an active proof lowers to ColorProofView (Rung::Lut, vp_ps_ proof LUT) unless killed (bit 15);
// the LUT itself is resolved on the UI thread (plan_proof). Blank-white + proof stays Stock (unverified).
constexpr LayerPlan plan_view(double dpi_scale, bool blank_white, bool color_proof, const FeaturePolicy& pol) noexcept {
    LayerPlan out{};
    if (color_proof && (pol.effective(FeatureId::ColorProofView) == Rung::Stock || blank_white)) {
        return detail::plan_reject(FeatureId::ColorProofView, kIneligColorProof, pol);
    }
    if (color_proof) {
        out.feature = FeatureId::ColorProofView;
        out.rung    = pol.effective(FeatureId::ColorProofView);
    }
    if (blank_white) {
        if (pol.effective(FeatureId::BlankWhiteView) == Rung::Stock) {
            return detail::plan_reject(FeatureId::BlankWhiteView, kIneligColorProof, pol);
        }
        out.feature = FeatureId::BlankWhiteView;
        out.rung    = pol.effective(FeatureId::BlankWhiteView);
    }
    const double d = dpi_scale - 1.0;
    const bool hidpi = !(dpi_scale == dpi_scale) || d > 1e-4 || d < -1e-4; // NaN counts as not-1.0
    if (hidpi) {
        if (pol.effective(FeatureId::HiDpiView) == Rung::Stock || !(dpi_scale >= 0.5 && dpi_scale <= 4.5)) {
            return detail::plan_reject(FeatureId::HiDpiView, kIneligDpiNotOne, pol);
        }
        if (out.feature == FeatureId::None) {
            out.feature = FeatureId::HiDpiView;
            out.rung    = pol.effective(FeatureId::HiDpiView);
        }
    }
    return out;
}

// PR 2B: UI-thread proof LUT verdict (sole decision point): only a certified, resident LUT renders.
constexpr LayerPlan plan_proof(ProofVerdict v, const FeaturePolicy& pol) noexcept {
    if (v == ProofVerdict::Off) return LayerPlan{};
    if (pol.effective(FeatureId::ColorProofView) == Rung::Stock || v != ProofVerdict::Ready) {
        return detail::plan_reject(FeatureId::ColorProofView, kIneligColorProof, pol);
    }
    LayerPlan out{};
    out.feature = FeatureId::ColorProofView;
    out.rung    = pol.effective(FeatureId::ColorProofView);
    return out;
}

// Gate G5 C1: the effective "proof is on screen" predicate over raw PWRender fields.
constexpr bool proof_predicate(int32_t f138, uintptr_t conv68, uint32_t mask132c, uintptr_t chain38) noexcept {
    return f138 != 0 && conv68 != 0u && (mask132c & 1u) != 0u && chain38 != 0u;
}

// [layer+0xC8] canvas origin as EnsureMask (0x1425B2DB0) places it (verified disassembly):
//   GetLayerOffset        (0x14233A4D0): L = [+0x180] + [+0x188]
//   GetMaskRelativeOffset (0x142339A20): R = [+0x190] - [+0x188] + [+0x198]
//   EnsureMask translates its rect by -L then -R  =>  origin = [+0x180] + [+0x190] + [+0x198].
// Used by the PR 1C lazy (EnsureMask-materialized) mask path only; the eager path keeps its legacy
// [+0x190] + [+0x198] until the Gate G1 live capture reconciles [+0x180].
constexpr int32_t lazy_mask_origin(int32_t o180, int32_t o188, int32_t o190, int32_t o198) noexcept {
    const int32_t layer_off = o180 + o188;
    const int32_t rel_off   = o190 - o188 + o198;
    return layer_off + rel_off;
}

// Layer mask enable gate (I-MASK-UNIQ): [layer+0x170] bit 1 = mask enabled, [layer+0x168] bit 17 =
// mask disabled override. A disabled mask must never be registered or applied.
constexpr bool is_mask_enabled(uint32_t flags_170, uint32_t flags_168) noexcept {
    return ((flags_170 & 2u) != 0u) && (((flags_168 >> 17) & 1u) == 0u);
}

// [layer+0x98] is a legacy mask object whose +0xB8 holds a mipmap; [layer+0xC8] IS the mask mipmap.
// The +0x98 slot is used only when +0xC8 is null or +0x98 resolves to a DIFFERENT mipmap (I-MASK-UNIQ).
constexpr bool mask98_is_distinct(uintptr_t mask_c8, uintptr_t mip_of_98) noexcept {
    return mask_c8 == 0u || mip_of_98 != mask_c8;
}

// Mask slot dedup (I-MASK-UNIQ): two slots resolving to the same surface would apply one mask twice
// (squared soft edges). Ids are SurfaceId::v values (0 = none). Returns true if a duplicate was dropped.
constexpr bool dedup_mask_ids(uint32_t& m0, uint32_t& m1) noexcept {
    if (m0 == 0u && m1 != 0u) { m0 = m1; m1 = 0u; return false; }
    if (m1 != 0u && m1 == m0) { m1 = 0u; return true; }
    return false;
}

} // namespace csp_turbo::gp
