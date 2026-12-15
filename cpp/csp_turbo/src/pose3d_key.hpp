#pragma once
// ============================================================================
// pose3d_key.hpp: shared 3D pose-key helpers (Engine 51v4 RAM cache + Engine 82 pose keys)
//
// Pure helpers plus SEH-guarded CSP property readers, shared by gl_state_turbo.hpp (Engine 51) and
// gpu_playback_renderer.hpp (Engine 82), so the E82 scene reader never depends on Engine 51 being enabled.
//
// Verified against CSP 5.2.1.0:
//   * Prefer Speed playback hands EmitFrame / ApplyTimelineFrame (0x1430EFE50..0x1430F00C1,
//     0x142BBCDD9..0x142BBCDF9) raw wall-clock fractional frame doubles (14.0318.. on one loop,
//     14.0843.. on the next), while CSP itself evaluates tracks on the floored frame:
//         (f < 0.0) ? (int64_t)(f - 0.99999999) : (int64_t)(f + 1e-8)
//     Hashing the raw IEEE-754 bits therefore never hits; canonical_frame_key_from_bits() snaps first.
//   * PWResizableImageInfo (prop 0x0834) holds `double core[8]` at +0x40..+0x7F only:
//         core[0..1] = scale x/y, core[2] = rotation (deg), core[3] = 0.0 for affine,
//         core[4..5] = position px, core[6..7] = pivot px
//     (LayerAffine2x3::from_csp_resizable_info). +0x80..+0x9F are int32 filter / flag fields
//     (gp::kf_resample_filter reads xf+0x80 / +0x90), never doubles. angle (deg) is at +0x258,
//     submat (2x3: a b tx c d ty) at +0x2B0..+0x2DF.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "csp_symbol_table.hpp"

namespace csp_turbo::pose3d {

// Same mixing as DualHasher128 (composite_tile_cache.hpp), kept local so this header stays light.
struct PoseMix {
    uint64_t a = 14695981039346656037ULL;
    uint64_t b = 0x243F6A8885A308D3ULL;
    void add_u64(uint64_t v) noexcept {
        a ^= v;
        a *= 1099511628211ULL;
        b ^= (v + 0x9E3779B97F4A7C15ULL + (b << 6) + (b >> 2));
        b *= 0xBF58476D1CE4E5B9ULL;
        b ^= (b >> 31);
    }
    void add_u32(uint32_t v) noexcept { add_u64(static_cast<uint64_t>(v)); }
    uint64_t finish_nonzero() const noexcept {
        const uint64_t out = a ^ (b * 0x9E3779B97F4A7C15ULL);
        return out ? out : 1ULL;
    }
};

// Snap a timeline frame double to the integer frame CSP evaluates its tracks on, and return the IEEE-754
// bits of that integer as a double (-0.0 folds into +0.0). Sentinel, NaN and Inf input -> no_frame_sentinel.
// The result is always a finite double's bits, so it never equals a NaN sentinel such as
// Timeline3DState::kNoFrame (0x7FF8000000000001).
inline uint64_t canonical_frame_key_from_bits(uint64_t raw_bits, uint64_t no_frame_sentinel) noexcept {
    if (raw_bits == no_frame_sentinel) return no_frame_sentinel;
    double f = 0.0;
    std::memcpy(&f, &raw_bits, sizeof(f));
    if (!std::isfinite(f)) return no_frame_sentinel;
    double snapped = f; // |f| >= 9e15 is already integral
    if (std::fabs(f) < 9.0e15) {
        const int64_t snap = (f < 0.0) ? static_cast<int64_t>(f - 0.99999999) : static_cast<int64_t>(f + 1e-8);
        snapped = static_cast<double>(snap);
    }
    if (snapped == 0.0) snapped = 0.0; // -0.0 -> +0.0
    uint64_t out = 0ULL;
    std::memcpy(&out, &snapped, sizeof(out));
    return out;
}

// Quantization steps for the 0x0834 transform hash. Sub-step float drift (Bezier / sub-frame
// interpolation noise) folds into one key; a real move or scale / rotation change gives a new key.
static constexpr double kPxSteps  = 256.0;    // pixel positions / offsets: 1/256 px
static constexpr double kLinSteps = 65536.0;  // scale, rotation (deg), matrix elements: 1/65536
static constexpr double kQuantMax = 1.0e12;   // beyond this, hash the exact bits (no llround overflow)

inline void add_quantized(PoseMix& h, double d, double steps) noexcept {
    if (d == 0.0) d = 0.0;
    if (std::fabs(d) <= kQuantMax) {
        h.add_u64(static_cast<uint64_t>(std::llround(d * steps)));
    } else {
        uint64_t bits = 0ULL;
        std::memcpy(&bits, &d, sizeof(bits));
        h.add_u64(0x5155414E54424947ULL); // "QUANTBIG": keeps huge values apart from quantized ones
        h.add_u64(bits);
    }
}

// Hash of one affine PWResizableImageInfo. Returns 0 (unusable: the caller keys per frame) for a
// non-affine mode, a perspective core[3], a null input or any non-finite value.
inline uint64_t hash_3d_affine_0834_transform_core8(
    int32_t      mode,
    const double core8[8],
    double       angle,
    const double submat6[6],
    int32_t      pos_x,
    int32_t      pos_y
) noexcept {
    if (!core8 || !submat6 || (mode != 0 && mode != 1) || core8[3] != 0.0) return 0ULL;
    for (int i = 0; i < 8; ++i) if (!std::isfinite(core8[i])) return 0ULL;
    for (int i = 0; i < 6; ++i) if (!std::isfinite(submat6[i])) return 0ULL;
    if (!std::isfinite(angle)) return 0ULL;
    PoseMix h;
    h.add_u64(0x3D834AFF00000002ULL); // v2: quantized core[8] layout
    h.add_u32(static_cast<uint32_t>(mode));
    h.add_u32(static_cast<uint32_t>(pos_x));
    h.add_u32(static_cast<uint32_t>(pos_y));
    add_quantized(h, core8[0], kLinSteps); // scale x
    add_quantized(h, core8[1], kLinSteps); // scale y
    add_quantized(h, core8[2], kLinSteps); // rotation (deg)
    add_quantized(h, core8[4], kPxSteps);  // position x
    add_quantized(h, core8[5], kPxSteps);  // position y
    add_quantized(h, core8[6], kPxSteps);  // pivot x
    add_quantized(h, core8[7], kPxSteps);  // pivot y
    add_quantized(h, angle,    kLinSteps); // scale-axis angle (deg)
    add_quantized(h, submat6[0], kLinSteps);
    add_quantized(h, submat6[1], kLinSteps);
    add_quantized(h, submat6[2], kPxSteps);
    add_quantized(h, submat6[3], kLinSteps);
    add_quantized(h, submat6[4], kLinSteps);
    add_quantized(h, submat6[5], kPxSteps);
    return h.finish_nonzero();
}

inline uint64_t combine_3d_0834_hashes(uint64_t acc, int hop, uint64_t node_h) noexcept {
    if (node_h == 0ULL) return 0ULL;
    PoseMix h;
    h.add_u64(acc ? acc : 0x3D834C4A1ULL);
    h.add_u32(static_cast<uint32_t>(hop));
    h.add_u64(node_h);
    return h.finish_nonzero();
}

struct RawSharedPtr {
    void*    ptr  = nullptr;
    uint8_t* ctrl = nullptr;
};

struct PropFns {
    int32_t (__fastcall* get_int)(void*, int32_t, int32_t*)     = nullptr; // PropBag::GetInt32
    int32_t (__fastcall* get_sp)(void*, int32_t, RawSharedPtr*) = nullptr; // PWLayer::GetPropSp
    void    (__fastcall* sp_dtor)(void*)                        = nullptr; // SharedPtr::Dtor

    static PropFns from_symbols() noexcept {
        PropFns pf{};
        pf.get_int = g_sym_table.helper_fn<decltype(pf.get_int)>("PropBag::GetInt32");
        pf.get_sp  = g_sym_table.helper_fn<decltype(pf.get_sp)>("PWLayer::GetPropSp");
        pf.sp_dtor = g_sym_table.helper_fn<decltype(pf.sp_dtor)>("SharedPtr::Dtor");
        return pf;
    }
};

// Chained 0x0834 hash from the layer up to the root. 0 when unusable: an enabled 2D camera (0x0A8C with
// 0x0AA0 != 0) on the chain, any non-affine node, no 0x0834 at all, a broken parent chain, or a fault.
inline uint64_t read_layer_0834_hash_seh(const PropFns& pf, void* layer_ptr) noexcept {
    if (!layer_ptr || !pf.get_sp || !pf.sp_dtor) return 0ULL;
    uint64_t acc_h = 0ULL;
    int      found_count = 0;
    bool     reached_root = false;
    __try {
        const auto* lb0 = reinterpret_cast<const uint8_t*>(layer_ptr);
        const int32_t self_pos_x = *reinterpret_cast<const int32_t*>(lb0 + 0x180);
        const int32_t self_pos_y = *reinterpret_cast<const int32_t*>(lb0 + 0x184);
        const uint64_t self_pos_tag =
            (static_cast<uint64_t>(static_cast<uint32_t>(self_pos_x)) << 32) |
            static_cast<uint64_t>(static_cast<uint32_t>(self_pos_y));
        acc_h = combine_3d_0834_hashes(0ULL, -1, self_pos_tag ? self_pos_tag : 1ULL);

        void* cur = layer_ptr;
        for (int hop = 0; hop < 16 && cur != nullptr; ++hop) {
            // Enabled 2D Camera folder above (0x0A8C, enabled via 0x0AA0 != 0): exact per-frame keying.
            RawSharedPtr sp_cam{ nullptr, nullptr };
            const int32_t ok_cam = pf.get_sp(cur, 0x0A8C, &sp_cam);
            if (ok_cam != 0 && sp_cam.ptr) {
                pf.sp_dtor(&sp_cam);
                int32_t cam_en = 1;
                if (!pf.get_int || pf.get_int(cur, 0x0AA0, &cam_en) == 0 || cam_en != 0) {
                    return 0ULL;
                }
            } else if (sp_cam.ptr || sp_cam.ctrl) {
                pf.sp_dtor(&sp_cam);
            }

            // Fold EVERY 0x0834 transform along the whole ancestor chain.
            RawSharedPtr sp_xf{ nullptr, nullptr };
            const int32_t ok_xf = pf.get_sp(cur, 0x0834, &sp_xf);
            if (ok_xf != 0 && sp_xf.ptr) {
                const auto* xf = reinterpret_cast<const uint8_t*>(sp_xf.ptr);
                const int32_t mode = *reinterpret_cast<const int32_t*>(xf + 0x10);
                double core8[8]{};
                double angle = 0.0;
                double submat6[6]{};
                std::memcpy(core8,   xf + 0x40,  sizeof(core8));   // +0x40..+0x7F only (+0x80.. are int32 flags)
                std::memcpy(&angle,  xf + 0x258, sizeof(angle));
                std::memcpy(submat6, xf + 0x2B0, sizeof(submat6));
                const auto* cb_pos = reinterpret_cast<const uint8_t*>(cur);
                const int32_t pos_x = *reinterpret_cast<const int32_t*>(cb_pos + 0x180);
                const int32_t pos_y = *reinterpret_cast<const int32_t*>(cb_pos + 0x184);
                const uint64_t node_h = hash_3d_affine_0834_transform_core8(mode, core8, angle, submat6, pos_x, pos_y);
                pf.sp_dtor(&sp_xf);
                if (node_h == 0ULL) return 0ULL; // non-affine (mode 2/3, perspective) -> exact per-frame key
                acc_h = combine_3d_0834_hashes(acc_h, hop, node_h);
                ++found_count;
            } else if (sp_xf.ptr || sp_xf.ctrl) {
                pf.sp_dtor(&sp_xf);
            }

            const auto* cb  = reinterpret_cast<const uint8_t*>(cur);
            const auto* rep = *reinterpret_cast<const uint8_t* const*>(cb + g_csp_structs.pwlayer_parent_ctrl);
            if (!rep || *reinterpret_cast<const int32_t*>(rep + 8) <= 0) {
                reached_root = true;
                break;
            }
            cur = *reinterpret_cast<void* const*>(cb + g_csp_structs.pwlayer_parent_px);
            if (!cur) {
                reached_root = true;
                break;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0ULL;
    }
    return (reached_root && found_count > 0 && acc_h != 0ULL) ? acc_h : 0ULL;
}

// Keyframe inspection (Engine 38 rule): own 0x0840, 0x083F, first ancestor 0x0840; xf_hash is read only
// when the layer has no own 0x0840 and an ancestor does. Returns true when the layer is animated.
// A fault or a missing PropBag::GetInt32 reports "own keyframes" (exact per-frame keying, never stale).
inline bool inspect_layer_kf_seh(
    const PropFns& pf,
    void*          layer_ptr,
    bool&          out_has_own_840,
    bool&          out_has_anc_or_83f,
    uint64_t&      out_xf_hash
) noexcept {
    out_has_own_840    = true;
    out_has_anc_or_83f = false;
    out_xf_hash        = 0ULL;
    if (!layer_ptr || !pf.get_int) return true;
    int32_t ret    = -1;
    int32_t kf     = -1;
    int32_t ret83f = -1;
    int32_t kf83f  = 0;
    int32_t anc_kf = 0;
    bool faulted = false;
    __try {
        int32_t v = 0, v83f = 0;
        ret    = pf.get_int(layer_ptr, 0x840, &v);
        kf     = v;
        ret83f = pf.get_int(layer_ptr, 0x83F, &v83f);
        kf83f  = v83f;
        void* cur = layer_ptr;
        for (int hop = 0; hop < 8 && cur != nullptr; ++hop) {
            const auto* cb  = reinterpret_cast<const uint8_t*>(cur);
            const auto* rep = *reinterpret_cast<const uint8_t* const*>(cb + g_csp_structs.pwlayer_parent_ctrl);
            if (!rep || *reinterpret_cast<const int32_t*>(rep + 8) <= 0) break;
            cur = *reinterpret_cast<void* const*>(cb + g_csp_structs.pwlayer_parent_px);
            if (cur) {
                int32_t av = 0;
                if (pf.get_int(cur, 0x840, &av) != 0 && av != 0) {
                    anc_kf = av;
                    break;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        faulted = true;
    }
    if (faulted) return true;
    out_has_own_840    = (ret != 0 && kf != 0);
    out_has_anc_or_83f = (ret83f != 0 && kf83f != 0) || (anc_kf != 0);
    // Key by the ancestor 0x0834 chain hash only when an ancestor really has 0x0840 keyframes;
    // 0x083F with no keyframed ancestor stays on exact per-frame keying.
    if (!out_has_own_840 && anc_kf != 0) {
        out_xf_hash = read_layer_0834_hash_seh(pf, layer_ptr);
    }
    return out_has_own_840 || out_has_anc_or_83f;
}


// ---- E82 canonical-space 3D cache (canonical design Section 3.2 / 3.4) ----

// Like hash_3d_affine_0834_transform_core8 without the translation carriers (pos_x, pos_y, core[4], core[5],
// submat[2], submat[5]). Returns 0 unless mode is 0/1, core[3] == 0, scale == 1, rotation == 0, angle and the
// submatrix linear part are the identity (quantized at kLinSteps).
inline uint64_t hash_3d_0834_shape_core8(int32_t mode, const double core8[8], double angle, const double submat6[6]) noexcept {
    if (!core8 || !submat6 || (mode != 0 && mode != 1) || core8[3] != 0.0) return 0ULL;
    for (int i = 0; i < 8; ++i) if (!std::isfinite(core8[i])) return 0ULL;
    for (int i = 0; i < 6; ++i) if (!std::isfinite(submat6[i])) return 0ULL;
    if (!std::isfinite(angle)) return 0ULL;
    auto q = [](double v) noexcept -> int64_t { return (std::fabs(v) <= kQuantMax) ? std::llround(v * kLinSteps) : INT64_MIN; };
    const int64_t one = static_cast<int64_t>(kLinSteps);
    if (q(core8[0]) != one || q(core8[1]) != one || q(core8[2]) != 0 || q(angle) != 0) return 0ULL;
    if (q(submat6[0]) != one || q(submat6[1]) != 0 || q(submat6[3]) != 0 || q(submat6[4]) != one) return 0ULL;
    PoseMix h;
    h.add_u64(0x3D834A5E00000001ULL); // shape v1
    h.add_u32(static_cast<uint32_t>(mode));
    add_quantized(h, core8[0], kLinSteps);
    add_quantized(h, core8[1], kLinSteps);
    add_quantized(h, core8[2], kLinSteps);
    add_quantized(h, core8[6], kPxSteps);  // pivot x
    add_quantized(h, core8[7], kPxSteps);  // pivot y
    add_quantized(h, angle,    kLinSteps);
    add_quantized(h, submat6[0], kLinSteps);
    add_quantized(h, submat6[1], kLinSteps);
    add_quantized(h, submat6[3], kLinSteps);
    add_quantized(h, submat6[4], kLinSteps);
    return h.finish_nonzero();
}

// Same walk as read_layer_0834_hash_seh (2D camera check included); the layer's own [+0x180] pair is not hashed and
// no translation carrier is. 0 when unusable: an enabled 2D camera, any node whose 0x0834 is not a pure translation,
// no 0x0834 at all, a broken parent chain, or a fault.
inline uint64_t read_layer_0834_shape_seh(const PropFns& pf, void* layer_ptr) noexcept {
    if (!layer_ptr || !pf.get_sp || !pf.sp_dtor) return 0ULL;
    uint64_t acc_h = 0ULL;
    int      found_count = 0;
    bool     reached_root = false;
    __try {
        void* cur = layer_ptr;
        for (int hop = 0; hop < 16 && cur != nullptr; ++hop) {
            RawSharedPtr sp_cam{ nullptr, nullptr };
            const int32_t ok_cam = pf.get_sp(cur, 0x0A8C, &sp_cam);
            if (ok_cam != 0 && sp_cam.ptr) {
                pf.sp_dtor(&sp_cam);
                int32_t cam_en = 1;
                if (!pf.get_int || pf.get_int(cur, 0x0AA0, &cam_en) == 0 || cam_en != 0) return 0ULL;
            } else if (sp_cam.ptr || sp_cam.ctrl) {
                pf.sp_dtor(&sp_cam);
            }
            RawSharedPtr sp_xf{ nullptr, nullptr };
            const int32_t ok_xf = pf.get_sp(cur, 0x0834, &sp_xf);
            if (ok_xf != 0 && sp_xf.ptr) {
                const auto* xf = reinterpret_cast<const uint8_t*>(sp_xf.ptr);
                const int32_t mode = *reinterpret_cast<const int32_t*>(xf + 0x10);
                double core8[8]{};
                double angle = 0.0;
                double submat6[6]{};
                std::memcpy(core8,   xf + 0x40,  sizeof(core8));
                std::memcpy(&angle,  xf + 0x258, sizeof(angle));
                std::memcpy(submat6, xf + 0x2B0, sizeof(submat6));
                const uint64_t node_h = hash_3d_0834_shape_core8(mode, core8, angle, submat6);
                pf.sp_dtor(&sp_xf);
                if (node_h == 0ULL) return 0ULL;
                acc_h = combine_3d_0834_hashes(acc_h, hop, node_h);
                ++found_count;
            } else if (sp_xf.ptr || sp_xf.ctrl) {
                pf.sp_dtor(&sp_xf);
            }
            const auto* cb  = reinterpret_cast<const uint8_t*>(cur);
            const auto* rep = *reinterpret_cast<const uint8_t* const*>(cb + g_csp_structs.pwlayer_parent_ctrl);
            if (!rep || *reinterpret_cast<const int32_t*>(rep + 8) <= 0) { reached_root = true; break; }
            cur = *reinterpret_cast<void* const*>(cb + g_csp_structs.pwlayer_parent_px);
            if (!cur) { reached_root = true; break; }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0ULL;
    }
    return (reached_root && found_count > 0 && acc_h != 0ULL) ? acc_h : 0ULL;
}

// Phase-locked rendering seam (Section 3.4). CSP 5.2.1.0 never forwards Render3DToOffscreen's offset_xy to the 3D
// camera: it only adds it to the tile rect and truncates it (cvttsd2si) into the destination write rect. The true
// sub-pixel seam is Cam3DExtract2DSimilarity (RVA 0x4702410): its sole caller (0x14242742A inside 0x142426EB0, reached
// once per Render3DToOffscreen at 0x1424261CD and only when render_id == 0) passes the camera's 3x3 matrix; on a uniform
// similarity it returns 1 and writes out[0] = m[6] (tx) and out[1] = m[7] (ty), full-precision destination px of the
// rendered level. A thread-local armed only around one sandboxed EnsureRendered shifts exactly that translation.
struct CanonSnapArm {
    bool      in_canon_render = false; // inside a canonical EnsureRendered (snapped, phase-class or probe): bypass Engine 51
    bool      armed           = false; // a sub-pixel / probe camera shift is requested for layer_ptr
    bool      cam_tx_active   = false; // set by detour_render3d_to_offscreen only around the matching original call
    uintptr_t layer_ptr       = 0u;
    double    off[2]{};                // shift added to out->tx / out->ty (destination px of level k)
    uint32_t  calls           = 0u;    // Render3DToOffscreen calls of layer_ptr while armed
    uint32_t  cam_hits        = 0u;    // camera translations shifted while cam_tx_active (orig returned non-zero)
};
inline thread_local CanonSnapArm t_canon_snap;
// Cam3DExtract2DSimilarity detour installed (dllmain). Without it no render can be phase-locked: the renderer keeps the
// self-test off (phase classes) and ensure_rendered_snapped reports the contract failure (cam_hits == 0).
inline std::atomic<bool> g_canon_cam_seam{ false };

inline uintptr_t read_sp_ptr_seh(const void* sp) noexcept {
    if (!sp) return 0u;
    __try {
        return *reinterpret_cast<const uintptr_t*>(sp);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0u;
    }
}

// Render3DToOffscreen detour half: true (and counted) when this call renders the armed layer. offset_xy is never
// touched, so dst_rect stays tile-aligned and the Engine 38 macro-tile scope stays armed for snapped strips.
inline bool canon_snap_match(const void* layer_sp) noexcept {
    CanonSnapArm& a = t_canon_snap;
    if (!a.armed || a.layer_ptr == 0u || !layer_sp) return false;
    if (read_sp_ptr_seh(layer_sp) != a.layer_ptr) return false;
    ++a.calls;
    return true;
}

// Render3DToOffscreen detour half: cam_tx_active == `on` for exactly the original call (a nested render of another
// layer passes on = false), restored on exit.
class CanonCamTxScope {
public:
    explicit CanonCamTxScope(bool on) noexcept : prev_(t_canon_snap.cam_tx_active) { t_canon_snap.cam_tx_active = on; }
    ~CanonCamTxScope() noexcept { t_canon_snap.cam_tx_active = prev_; }
    CanonCamTxScope(const CanonCamTxScope&)            = delete;
    CanonCamTxScope& operator=(const CanonCamTxScope&) = delete;
private:
    bool prev_;
};

inline bool canon_cam_add_seh(double* out, double ox, double oy) noexcept {
    __try {
        const double tx = out[0] + ox, ty = out[1] + oy;
        if (!std::isfinite(tx) || !std::isfinite(ty)) return false;
        out[0] = tx;
        out[1] = ty;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Cam3DExtract2DSimilarity detour half, after the original returned `ret`: shifts out->tx / out->ty by the armed offset
// only while cam_tx_active (the matching armed Render3DToOffscreen call) and only on a uniform similarity (ret != 0).
inline bool canon_cam_apply(void* out, uint32_t ret) noexcept {
    CanonSnapArm& a = t_canon_snap;
    if (ret == 0u || !a.cam_tx_active || !out) return false;
    const double ox = a.off[0], oy = a.off[1];
    if (!std::isfinite(ox) || !std::isfinite(oy)) return false;
    if (!canon_cam_add_seh(static_cast<double*>(out), ox, oy)) return false;
    ++a.cam_hits;
    return true;
}

// Renderer: marks every canonical EnsureRendered (Engine 51 never caches or LZ4-packs the tiles CanonDriver packs).
class CanonRenderScope {
public:
    CanonRenderScope() noexcept : prev_(t_canon_snap.in_canon_render) { t_canon_snap.in_canon_render = true; }
    ~CanonRenderScope() noexcept { t_canon_snap.in_canon_render = prev_; }
    CanonRenderScope(const CanonRenderScope&)            = delete;
    CanonRenderScope& operator=(const CanonRenderScope&) = delete;
private:
    bool prev_;
};

// Renderer half: arms the camera shift for one phase-locked / probe EnsureRendered of layer_ptr; disarms on scope exit.
// Contract (honored()): exactly one matching Render3DToOffscreen whose camera translation was shifted once.
class CanonSnapScope {
public:
    CanonSnapScope(uintptr_t layer_ptr, double off_x, double off_y) noexcept : prev_in_(t_canon_snap.in_canon_render) {
        CanonSnapArm a{};
        a.in_canon_render = true;
        a.armed = true; a.layer_ptr = layer_ptr; a.off[0] = off_x; a.off[1] = off_y;
        t_canon_snap = a;
    }
    ~CanonSnapScope() noexcept {
        CanonSnapArm& a = t_canon_snap;
        a.armed = false; a.layer_ptr = 0u; a.cam_tx_active = false; a.off[0] = a.off[1] = 0.0;
        a.in_canon_render = prev_in_;
    }
    uint32_t calls()    const noexcept { return t_canon_snap.calls; }
    uint32_t cam_hits() const noexcept { return t_canon_snap.cam_hits; }
    bool     honored()  const noexcept { return calls() == 1u && cam_hits() == 1u; }
    CanonSnapScope(const CanonSnapScope&)            = delete;
    CanonSnapScope& operator=(const CanonSnapScope&) = delete;
private:
    bool prev_in_;
};

} // namespace csp_turbo::pose3d
