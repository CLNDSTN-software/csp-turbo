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
    kIneligColorProof      = 1u << 6, // +0x132C / +0x138 / +0x1330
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
    X(FolderLayerFx,      kIneligLayerFx5DE,      Rung::Proxy,  18)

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
};

enum class TileState : uint8_t {
    Absent = 0u, // no pixels (and no default fill) at this tile
    Ready  = 1u, // resident & clean: safe to read from any thread
    Stale  = 2u, // dirty or unrasterized: needs materialize() on the UI thread
};

// PR 1D payload for OpCode::Colorize (expression color / layer color). Inactive in PR 1A.
struct ColorizeSpec {
    uint8_t  mode        = 0u; // 0 = none
    uint8_t  use_main    = 0u;
    uint8_t  use_sub     = 0u;
    uint8_t  alpha_only  = 0u;
    uint8_t  mono_thresh = 0u;
    uint8_t  rsv[3]{};
    uint32_t main_bgra   = 0u;
    uint32_t sub_bgra    = 0u;
    constexpr bool active() const noexcept { return mode != 0u; }
};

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
    bool     has_mask_surface  = false;

    // --- PR 1C (Header stage) ---
    bool     has_enabled_mask  = false; // IsMaskEnabled && ([+0xC8] || [+0x98]) on this layer itself
    // --- PR 1C (Final stage) --- the Header plan's lazy feature (FeatureId::None for eager layers)
    FeatureId lazy_feature     = FeatureId::None;

    ColorizeSpec colorize{};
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

    // The policy the shipping renderer uses.
    static constexpr FeaturePolicy current_default(uint32_t mask = 0xFFFFFFFFu, bool sandbox_tripped = false) noexcept {
        return pr1c_default(mask, sandbox_tripped);
    }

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
        if (lazy_disabled && r == Rung::Lazy) return Rung::Stock; // I-SEH-LATCH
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
                const FeatureId fx = f.is_folder ? FeatureId::FolderLayerFx : FeatureId::LeafLayerFx;
                if (pol.effective(fx) == Rung::Stock) return plan_reject(fx, kIneligLayerFx5DE, pol);
            }
            if (f.has_prop_640) return plan_reject(FeatureId::None, kIneligCustomProp640, pol);
            FeatureId lazy_feat = FeatureId::None;
            if (f.is_3d || f.is_vector || f.is_text) {
                // LazyStatic3D (prop_840 == 0) and LazyAnimated3D (prop_840 != 0) are separate kill switches.
                const FeatureId lz = f.is_3d ? (f.has_keyframes ? FeatureId::LazyAnimated3D : FeatureId::LazyStatic3D)
                                             : FeatureId::LazyVectorText;
                if (pol.effective(lz) == Rung::Stock) return plan_reject(lz, kIneligUnmatSpecial, pol);
                lazy_feat = lz;
            }
            if (f.is_correction && pol.effective(FeatureId::TonalCorrection) == Rung::Stock) {
                return plan_reject(FeatureId::TonalCorrection, kIneligCorrectionLayer, pol);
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
            if (f.mask_format_bad && pol.effective(FeatureId::ExprGrayMono) == Rung::Stock) {
                return plan_reject(FeatureId::ExprGrayMono, kIneligNonRgb8, pol);
            }
            const FeatureId kind = f.is_paper ? FeatureId::Paper : (f.is_folder ? FeatureId::Folder : FeatureId::RasterRgb);
            out.feature = kind;
            out.rung    = pol.effective(kind);
            return out;
        }
        case PlanStage::Leaf: {
            if (f.leaf_fx_unsupported && pol.effective(FeatureId::LeafLayerFx) == Rung::Stock) {
                return plan_reject(FeatureId::LeafLayerFx, kIneligUnmatSpecial, pol);
            }
            if (!f.has_color_mipmap) return detail::plan_skip();
            if (f.color_format_bad && pol.effective(FeatureId::ExprGrayMono) == Rung::Stock) {
                return plan_reject(FeatureId::ExprGrayMono, kIneligNonRgb8, pol);
            }
            if (!f.color_registered) return detail::plan_skip();
            out.feature = FeatureId::RasterRgb;
            out.rung    = pol.effective(FeatureId::RasterRgb);
            return out;
        }
        case PlanStage::Final: {
            // Lazy layers read CSP's canvas-space caches and never take our world transform: one with an
            // inherited (ancestor folder) transform cannot be represented -> Stock with its legacy bit.
            if (f.lazy_feature != FeatureId::None) {
                if (f.has_world_xform) return plan_reject(f.lazy_feature, feature_inelig_bit(f.lazy_feature), pol);
                out.feature = f.lazy_feature;
                out.rung    = pol.effective(f.lazy_feature);
                out.origin  = SurfaceOrigin::CspLazy;
                if (out.rung == Rung::Stock) return plan_reject(f.lazy_feature, feature_inelig_bit(f.lazy_feature), pol);
                return out;
            }
            if (f.has_world_xform) {
                out.xform = XformKind::Affine;
                // Eager raster path only affine-transforms color, never masks: until KeyframedMask is Native,
                // any masked non-RenderCache child inheriting a parent folder transform stays Stock.
                if (f.has_mask_surface && pol.effective(FeatureId::KeyframedMask) != Rung::Native) {
                    return plan_reject(FeatureId::KeyframedMask, kIneligUnmatSpecial, pol);
                }
            }
            out.feature = FeatureId::RasterRgb;
            out.rung    = pol.effective(FeatureId::RasterRgb);
            return out;
        }
    }
    return plan_reject(FeatureId::None, kIneligSehFault, pol); // unreachable: stage out of range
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

// View-level gate (HiDpiView / BlankWhiteView / ColorProofView). `color_proof` = renderer +0x132C or
// +0x138 set; `blank_white` = renderer +0x1330 set. Color proofing stays Stock until PR 2B.
constexpr LayerPlan plan_view(double dpi_scale, bool blank_white, bool color_proof, const FeaturePolicy& pol) noexcept {
    LayerPlan out{};
    if (color_proof && pol.effective(FeatureId::ColorProofView) == Rung::Stock) {
        return detail::plan_reject(FeatureId::ColorProofView, kIneligColorProof, pol);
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
