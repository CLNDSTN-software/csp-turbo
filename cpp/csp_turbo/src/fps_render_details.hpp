#pragma once
// FPS Render Details (v1.0.4, Experimental / Performance -> Animation playback)
//
// One unified, high-contrast readout drawn in the bottom-right corner of the canvas view, on top of
// Clip Studio Paint's own grey "%0.1f fps" pill (PWCanvasView::OnDraw: PWOffscreen::FillRect grey pill
// RGBA(66,66,66,AA) + PWFont::DrawTextCore white text). While the option is on, CSP's pill is covered
// and CSP's "NN.N fps" text is not drawn; the FPS number is re-drawn by us from CSP's own string, on
// our own cadence, next to the render mode and frame time:
//
//     [3D 12 ms] [VRAM 112 MB] [Proof] [LOD 0] [24 tiles] | # GPU Play | 1.4 ms | 24.0 fps
//
// Everything here is pure and headless-testable (csp_turbo_tests.exe, run_fps_render_details_tests):
//   * is_csp_fps_readout_text() / parse_csp_fps_tenths() - CSP's "NN.N fps" string (and nothing else)
//   * Smoother          - EMA + fixed cadence, 3-sample mode debounce, 3 s 3D hold, deadbands
//   * HudTheme          - opaque dark / light tokens (primary text >= 7:1, secondary >= 4.5:1)
//   * hud_metrics()     - Segoe UI 15 px semibold / 12 px regular, scaled by max(pill, DPI)
//   * WidthLatch        - widths grow at once and shrink only after 2 s
//   * layout_hud()      - right-anchored layout: FPS and ms never move; details drop from the left
//   * record_hud_gpu()  - D3D11 overlay rects + text sprites (no shader change)
//   * build_alpha_runs() / AlphaRunCache / draw_hud_cpu() - CPU frames: cached GDI coverage sprites
//                         blitted as runs of equal coverage through CSP's own FillRect
//   * CpuBudget         - 3 frames over 800 us -> sticky fallback to CSP's stock readout
//   * format()          - one-line telemetry / log string ("GPU Play | 1.4 ms | ...")
// This file is pure ASCII on purpose: no separator glyph is drawn, columns are 1 px rules.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>

namespace fps_details {

enum class RenderKind : uint8_t {
    Cpu         = 0, // stock CPU CanvasViewRenderer::Paint
    CpuFallback = 1, // GPU playback was requested but the scene went back to the CPU
    GpuPlay     = 2, // Engine 82 GPU playback
    GpuScrub    = 3, // Engine 82 interactive scrub
    GpuPan      = 4, // Engine 82 interactive pan / zoom / rotate
    GpuBrush    = 5, // Engine 82 live brush
    GpuVp       = 6, // Engine 72v2 GPU viewport transform of the CPU-composited canvas
};

inline const wchar_t* kind_label(RenderKind k) noexcept {
    switch (k) {
        case RenderKind::CpuFallback: return L"CPU Fallback";
        case RenderKind::GpuPlay:     return L"GPU Play";
        case RenderKind::GpuScrub:    return L"GPU Scrub";
        case RenderKind::GpuPan:      return L"GPU Pan";
        case RenderKind::GpuBrush:    return L"GPU Brush";
        case RenderKind::GpuVp:       return L"GPU View";
        case RenderKind::Cpu:
        default:                      return L"CPU";
    }
}

// Stock Mode (live_enabled = false) or the panel option unchecked: CSP's own readout, 100 % stock.
inline bool feature_active(bool live_enabled, bool option_on) noexcept {
    return live_enabled && option_on;
}

inline bool is_gpu_e82(RenderKind k) noexcept {
    return k == RenderKind::GpuPlay || k == RenderKind::GpuScrub ||
           k == RenderKind::GpuPan  || k == RenderKind::GpuBrush;
}

// CSP formats the readout with "%0.1f fps": one or more digits, '.', exactly one digit, " fps".
inline bool is_csp_fps_readout_text(const wchar_t* s, int32_t len) noexcept {
    if (!s || len < 7 || len > 16) return false; // "0.0 fps" .. "9999999.9 fps"
    if (s[len - 4] != L' ' || s[len - 3] != L'f' || s[len - 2] != L'p' || s[len - 1] != L's') return false;
    const int32_t num_len = len - 4;
    if (num_len < 3) return false;
    if (s[num_len - 2] != L'.') return false;
    if (s[num_len - 1] < L'0' || s[num_len - 1] > L'9') return false;
    for (int32_t i = 0; i < num_len - 2; ++i) {
        if (s[i] < L'0' || s[i] > L'9') return false;
    }
    return true;
}

// "23.5 fps" -> 235. Returns -1 when s is not CSP's readout (or the value is absurdly large).
inline int32_t parse_csp_fps_tenths(const wchar_t* s, int32_t len) noexcept {
    if (!is_csp_fps_readout_text(s, len)) return -1;
    int64_t v = 0;
    for (int32_t i = 0; i < len - 6; ++i) {
        v = v * 10 + (s[i] - L'0');
        if (v > 99999) return -1;
    }
    return static_cast<int32_t>(v * 10 + (s[len - 5] - L'0'));
}

// One raw per-paint telemetry sample.
struct Sample {
    RenderKind kind       = RenderKind::Cpu;
    double     frame_ms   = -1.0;  // < 0 = unknown
    bool       reuse      = false; // E82 presented the previous GPU frame unchanged
    bool       has_tiles  = false;
    uint32_t   tiles      = 0u;    // E82 tiles dispatched by this frame
    bool       has_lod    = false;
    uint32_t   lod        = 0u;    // E82 composite LOD (0 = full res, 1+ = scrub / zoomed-out preview)
    uint64_t   vram_bytes = 0u;    // E82 page pool VRAM
    bool       proof      = false; // Color Profile Proofing LUT applied on the GPU
    double     mat_ms     = 0.0;   // E82 lazy 3D / CSP-materialize pass this frame (0 = none)
    int32_t    fps_tenths = -1;    // CSP's own "NN.N fps" readout this paint (-1 = none)
};

// Latched, smoothed values actually shown on screen.
struct Display {
    RenderKind kind       = RenderKind::Cpu;
    bool       has_ms     = false;
    double     ms         = 0.0;
    bool       reuse      = false;
    bool       has_tiles  = false;
    uint32_t   tiles      = 0u;
    bool       has_lod    = false;
    uint32_t   lod        = 0u;
    uint32_t   vram_mb    = 0u;
    bool       proof      = false;
    bool       has_mat    = false;
    double     mat_ms     = 0.0;
    bool       has_fps    = false;
    int32_t    fps_tenths = 0;

    bool operator==(const Display& o) const noexcept {
        return kind == o.kind && has_ms == o.has_ms && ms == o.ms && reuse == o.reuse &&
               has_tiles == o.has_tiles && tiles == o.tiles && has_lod == o.has_lod && lod == o.lod &&
               vram_mb == o.vram_mb && proof == o.proof && has_mat == o.has_mat && mat_ms == o.mat_ms &&
               has_fps == o.has_fps && fps_tenths == o.fps_tenths;
    }
    bool operator!=(const Display& o) const noexcept { return !(*this == o); }
};

// Rounds the frame time to what the readout prints, so an unchanged printed value keeps the same sprite.
inline double quantize_ms(double ms) noexcept {
    if (!(ms >= 0.0)) return 0.0;
    if (ms >= 100.0) return std::floor(ms + 0.5);
    return std::floor(ms * 10.0 + 0.5) / 10.0;
}

// Deadband: the shown ms only changes when the new value differs by >= 0.2 ms (below 10 ms) or by
// >= 2 % (10 ms and above). Returns true when the shown value must be kept.
inline bool ms_within_deadband(double shown, double next) noexcept {
    const double d = std::fabs(next - shown);
    if (shown < 10.0) return d < 0.2 - 1e-6;
    return d < shown * 0.02 - 1e-9;
}

// EMA + display cadence + debounce. A new value is shown at most every refresh_ms (default 400 ms),
// immediately on the first sample, after a pause, or when a new render mode is adopted. A new mode is
// adopted only after kKindSettleSamples consecutive samples, and samples of a not-yet-adopted mode stay
// out of the EMA, so a frame-by-frame GPU / CPU alternation neither flickers the label nor smears CPU
// frame times into GPU frame times.
class Smoother {
public:
    static constexpr double   kAlpha             = 0.25;
    static constexpr uint64_t kStaleResetMs      = 1000u;
    static constexpr uint32_t kKindSettleSamples = 3u;
    static constexpr uint64_t kMatHoldMs         = 3000u;
    static constexpr uint32_t kTilesDeadband     = 2u;

    // Returns true when the shown Display changed.
    bool update(const Sample& s, uint64_t now_ms, uint32_t refresh_ms) noexcept {
        const bool stale = !has_any_ || now_ms < last_sample_ms_ || (now_ms - last_sample_ms_) > kStaleResetMs;
        last_sample_ms_ = now_ms;
        has_any_        = true;
        bool adopted    = false;
        if (stale) {
            restart_(s.kind);
            win_fps_sum_ = 0; win_fps_n_ = 0u;
            mat_last_ms_ = 0u;
            fresh_   = true;
            new_session_ = true;
            adopted  = true;
        } else if (s.kind != cur_kind_) {
            if (cand_n_ == 0u || s.kind != cand_kind_) { cand_kind_ = s.kind; cand_n_ = 1u; }
            else                                        { ++cand_n_; }
            if (cand_n_ < kKindSettleSamples) {
                // Not adopted yet: CSP's FPS is independent of the render mode, everything else waits.
                if (s.fps_tenths >= 0) { win_fps_sum_ += s.fps_tenths; ++win_fps_n_; }
                return false;
            }
            restart_(s.kind);
            fresh_  = true;
            adopted = true;
        } else {
            cand_n_ = 0u;
        }

        if (s.frame_ms >= 0.0) {
            ema_ms_ = (ema_ms_ < 0.0) ? s.frame_ms : (ema_ms_ + kAlpha * (s.frame_ms - ema_ms_));
        }
        if (s.reuse) {
            ++win_reuse_;
        } else {
            ++win_rendered_;
            if (s.has_tiles) {
                const double t = static_cast<double>(s.tiles);
                ema_tiles_ = (ema_tiles_ < 0.0) ? t : (ema_tiles_ + kAlpha * (t - ema_tiles_));
            }
        }
        if (s.mat_ms > 0.0) {
            win_mat_ms_  = std::max(win_mat_ms_, s.mat_ms);
            mat_last_ms_ = now_ms ? now_ms : 1u;
        }
        if (s.fps_tenths >= 0) { win_fps_sum_ += s.fps_tenths; ++win_fps_n_; }
        last_ = s;

        const uint32_t cadence = std::clamp<uint32_t>(refresh_ms, 50u, 2000u);
        const bool due = adopted || !latched_ || now_ms < last_latch_ms_ || (now_ms - last_latch_ms_) >= cadence;
        if (!due) return false;

        const Display d = build_display_(now_ms);
        win_reuse_ = 0u; win_rendered_ = 0u; win_mat_ms_ = 0.0;
        win_fps_sum_ = 0; win_fps_n_ = 0u;
        fresh_ = false; new_session_ = false;
        last_latch_ms_ = now_ms;
        latched_ = true;
        if (d != shown_ || gen_ == 0u) {
            shown_ = d;
            ++gen_;
            return true;
        }
        return false;
    }

    const Display& display()     const noexcept { return shown_; }
    uint64_t       gen()         const noexcept { return gen_; }
    bool           has_display() const noexcept { return gen_ != 0u; }
    RenderKind     current_kind() const noexcept { return cur_kind_; }
    void reset() noexcept { *this = Smoother{}; }

private:
    void restart_(RenderKind k) noexcept {
        cur_kind_  = k;
        cand_n_    = 0u;
        ema_ms_    = -1.0; ema_tiles_ = -1.0;
        win_reuse_ = 0u; win_rendered_ = 0u; win_mat_ms_ = 0.0;
    }

    Display build_display_(uint64_t now_ms) const noexcept {
        Display d{};
        d.kind   = cur_kind_;
        d.has_ms = (ema_ms_ >= 0.0);
        d.ms     = d.has_ms ? quantize_ms(ema_ms_) : 0.0;
        if (!fresh_ && d.has_ms && shown_.has_ms && shown_.kind == d.kind && ms_within_deadband(shown_.ms, d.ms)) {
            d.ms = shown_.ms;
        }
        const bool e82 = is_gpu_e82(cur_kind_);
        d.reuse     = e82 && win_reuse_ > win_rendered_;
        d.has_tiles = e82 && !d.reuse && ema_tiles_ >= 0.0;
        d.tiles     = d.has_tiles ? static_cast<uint32_t>(ema_tiles_ + 0.5) : 0u;
        if (!fresh_ && d.has_tiles && shown_.has_tiles && shown_.kind == d.kind) {
            const uint32_t diff = (d.tiles > shown_.tiles) ? (d.tiles - shown_.tiles) : (shown_.tiles - d.tiles);
            if (diff < kTilesDeadband) d.tiles = shown_.tiles;
        }
        d.has_lod = e82 && last_.has_lod;
        d.lod     = d.has_lod ? last_.lod : 0u;
        d.vram_mb = e82 ? static_cast<uint32_t>((last_.vram_bytes + (512ull * 1024ull)) / (1024ull * 1024ull)) : 0u;
        d.proof   = last_.proof;
        if (win_mat_ms_ > 0.0) {
            d.has_mat = true;
            d.mat_ms  = quantize_ms(win_mat_ms_);
        } else if (shown_.has_mat && mat_last_ms_ != 0u && now_ms >= mat_last_ms_ && (now_ms - mat_last_ms_) <= kMatHoldMs) {
            d.has_mat = true;
            d.mat_ms  = shown_.mat_ms;
        }
        if (win_fps_n_ > 0u) {
            d.has_fps    = true;
            d.fps_tenths = static_cast<int32_t>((win_fps_sum_ + static_cast<int64_t>(win_fps_n_ / 2u)) /
                                                static_cast<int64_t>(win_fps_n_));
        } else if (!new_session_) {
            d.has_fps    = shown_.has_fps;
            d.fps_tenths = shown_.fps_tenths;
        }
        return d;
    }

    bool       has_any_        = false;
    bool       latched_        = false;
    bool       fresh_          = false;
    bool       new_session_    = false;
    RenderKind cur_kind_       = RenderKind::Cpu;
    RenderKind cand_kind_      = RenderKind::Cpu;
    uint32_t   cand_n_         = 0u;
    uint64_t   last_sample_ms_ = 0u;
    uint64_t   last_latch_ms_  = 0u;
    uint64_t   mat_last_ms_    = 0u;
    double     ema_ms_         = -1.0;
    double     ema_tiles_      = -1.0;
    uint32_t   win_reuse_      = 0u;
    uint32_t   win_rendered_   = 0u;
    double     win_mat_ms_     = 0.0;
    int64_t    win_fps_sum_    = 0;
    uint32_t   win_fps_n_      = 0u;
    Sample     last_{};
    Display    shown_{};
    uint64_t   gen_            = 0u;
};

// ---- Segment text (ASCII only) -------------------------------------------------------------------
inline void fmt_fps_num(wchar_t* b, size_t n, int32_t tenths) noexcept {
    if (tenths < 0) tenths = 0;
    std::swprintf(b, n, L"%d.%d", tenths / 10, tenths % 10);
}
inline void fmt_ms_num(wchar_t* b, size_t n, double ms) noexcept {
    std::swprintf(b, n, ms >= 100.0 ? L"%.0f" : L"%.1f", ms);
}
inline void fmt_tiles(wchar_t* b, size_t n, const Display& d) noexcept {
    if (d.reuse)            std::swprintf(b, n, L"Reuse");
    else if (d.tiles == 1u) std::swprintf(b, n, L"1 tile");
    else if (d.tiles >= 10000u) std::swprintf(b, n, L"%.1fk tiles", static_cast<double>(d.tiles) / 1000.0);
    else                    std::swprintf(b, n, L"%u tiles", static_cast<unsigned>(d.tiles));
}
inline void fmt_lod(wchar_t* b, size_t n, uint32_t lod) noexcept { std::swprintf(b, n, L"LOD %u", static_cast<unsigned>(lod)); }
inline void fmt_vram(wchar_t* b, size_t n, uint32_t mb) noexcept { std::swprintf(b, n, L"VRAM %u MB", static_cast<unsigned>(mb)); }
inline void fmt_mat(wchar_t* b, size_t n, double ms) noexcept {
    std::swprintf(b, n, ms >= 10.0 ? L"3D %.0f ms" : L"3D %.1f ms", ms);
}

// ---- One-line telemetry / log string --------------------------------------------------------------
static constexpr int32_t kDefaultMaxChars = 72;
static constexpr wchar_t kSepLog[] = L" | ";

// Builds the ordered token list (highest value first). Returns the number of tokens written.
inline int32_t build_tokens(const Display& d, wchar_t (*tok)[32], int32_t max_tok) noexcept {
    int32_t n = 0;
    auto push = [&](const wchar_t* s) noexcept {
        if (n >= max_tok) return;
        int32_t i = 0;
        for (; i < 31 && s[i]; ++i) tok[n][i] = s[i];
        tok[n][i] = L'\0';
        ++n;
    };
    push(kind_label(d.kind));
    wchar_t b[32]{};
    wchar_t v[24]{};
    if (d.has_ms) { fmt_ms_num(v, 24, d.ms); std::swprintf(b, 32, L"%ls ms", v); push(b); }
    if (d.has_fps) { fmt_fps_num(v, 24, d.fps_tenths); std::swprintf(b, 32, L"%ls fps", v); push(b); }
    if (d.reuse || d.has_tiles) { fmt_tiles(b, 32, d); push(b); }
    if (d.has_lod) { fmt_lod(b, 32, d.lod); push(b); }
    if (d.proof) push(L"Proof");
    if (d.has_mat) { fmt_mat(b, 32, d.mat_ms); push(b); }
    if (d.vram_mb > 0u) { fmt_vram(b, 32, d.vram_mb); push(b); }
    return n;
}

inline int32_t token_count(const Display& d) noexcept {
    wchar_t tok[10][32]{};
    return build_tokens(d, tok, 10);
}

// Formats at most max_tokens tokens (the render mode is always kept), separated by " | ", and drops
// trailing tokens until the line fits max_chars. Returns the string length (0 when cap is too small).
inline int32_t format(const Display& d, int32_t max_tokens, int32_t max_chars, wchar_t* out, size_t cap) noexcept {
    if (!out || cap == 0u) return 0;
    out[0] = L'\0';
    wchar_t tok[10][32]{};
    int32_t n = build_tokens(d, tok, 10);
    if (max_tokens < 1) max_tokens = 1;
    n = std::min(n, max_tokens);
    const size_t sep_len = std::wcslen(kSepLog);
    for (; n >= 1; --n) {
        size_t len = 0u;
        for (int32_t i = 0; i < n; ++i) len += std::wcslen(tok[i]) + (i ? sep_len : 0u);
        if (n == 1 || static_cast<int32_t>(len) <= max_chars) break;
    }
    size_t w = 0u;
    for (int32_t i = 0; i < n; ++i) {
        const wchar_t* parts[2] = { i ? kSepLog : L"", tok[i] };
        for (const wchar_t* part : parts) {
            for (const wchar_t* c = part; *c; ++c) {
                if (w + 1u >= cap) { out[w] = L'\0'; return static_cast<int32_t>(w); }
                out[w++] = *c;
            }
        }
    }
    out[w] = L'\0';
    return static_cast<int32_t>(w);
}

// ---- Colour tokens ----------------------------------------------------------------------------------
// Opaque surface (alpha 255): every ratio holds over any artwork, and CSP's own grey pill underneath is
// fully covered (no seam between the part over CSP's pill and the rest).
struct Rgb {
    uint8_t r = 0u, g = 0u, b = 0u;
    bool operator==(const Rgb& o) const noexcept { return r == o.r && g == o.g && b == o.b; }
};
struct HudTheme {
    Rgb surface, border, sep, primary, unit, secondary;
    Rgb acc_gpu, acc_vp, acc_cpu, acc_fallback, fallback_text;
    Rgb lbl_3d, lbl_vram, lbl_proof, lbl_lod;   // keyword hues, >= 5:1 on surface
};
inline constexpr HudTheme kHudDark{
    {0x16, 0x18, 0x1C}, {0x4A, 0x4F, 0x57}, {0x3A, 0x3F, 0x46}, {0xFF, 0xFF, 0xFF}, {0xC9, 0xCE, 0xD6}, {0xB4, 0xBA, 0xC3},
    {0x4E, 0xB8, 0x7A}, {0x8F, 0xB4, 0xE8}, {0xA9, 0xAF, 0xB8}, {0xE0, 0xAE, 0x62}, {0xF0, 0xC2, 0x7A},
    {0xE6, 0x9D, 0x83}, {0xA9, 0x9A, 0xEA}, {0xEC, 0xA6, 0xC4}, {0x7D, 0xCF, 0xE3} };
inline constexpr HudTheme kHudLight{
    {0xF7, 0xF8, 0xFA}, {0x8A, 0x90, 0x99}, {0xC5, 0xCA, 0xD1}, {0x10, 0x12, 0x16}, {0x3A, 0x3F, 0x47}, {0x47, 0x4D, 0x56},
    {0x1B, 0x7A, 0x46}, {0x2A, 0x5D, 0xA8}, {0x5C, 0x63, 0x6D}, {0x9A, 0x5A, 0x00}, {0x7A, 0x46, 0x00},
    {0x9C, 0x45, 0x25}, {0x5C, 0x44, 0x9E}, {0x8A, 0x34, 0x60}, {0x0C, 0x6C, 0x80} };
inline const HudTheme& hud_theme(bool is_dark) noexcept { return is_dark ? kHudDark : kHudLight; }
inline Rgb accent_for(const HudTheme& t, RenderKind k) noexcept {
    if (is_gpu_e82(k))                return t.acc_gpu;
    if (k == RenderKind::GpuVp)       return t.acc_vp;
    if (k == RenderKind::CpuFallback) return t.acc_fallback;
    return t.acc_cpu;
}
inline Rgb mode_text_color(const HudTheme& t, RenderKind k) noexcept {
    return (k == RenderKind::CpuFallback) ? t.fallback_text : t.primary;
}

// WCAG 2.x relative-luminance contrast ratio (1 .. 21).
inline double srgb_channel_to_linear(uint8_t c) noexcept {
    const double v = static_cast<double>(c) / 255.0;
    return (v <= 0.04045) ? (v / 12.92) : std::pow((v + 0.055) / 1.055, 2.4);
}
inline double relative_luminance(Rgb c) noexcept {
    return 0.2126 * srgb_channel_to_linear(c.r) + 0.7152 * srgb_channel_to_linear(c.g) +
           0.0722 * srgb_channel_to_linear(c.b);
}
inline double wcag_contrast(Rgb a, Rgb b) noexcept {
    const double la = relative_luminance(a), lb = relative_luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

// ---- Metrics ----------------------------------------------------------------------------------------
enum class HudFont : uint8_t { Primary = 0, Secondary = 1 };
struct HudFontMetrics { int32_t ascent = 0, descent = 0, internal_leading = 0; };
struct HudMetrics {
    double  s = 1.0;
    int32_t h = 29, pad_x = 10, sep_gap = 9, sep_w = 1, sep_inset = 7, unit_gap = 4, sec_gap = 12;
    int32_t bar_w = 3, bar_gap = 6, bar_pad_y = 2, border = 1;
    int32_t primary_px = 15, secondary_px = 12;
};
inline int32_t hud_px(double base, double s, int32_t lo = 1) noexcept {
    return std::max<int32_t>(lo, static_cast<int32_t>(std::floor(base * s + 0.5)));
}
// s = clamp(max(pill / 29, dpi / 96), 1, 4): follows CSP's own interface scale, and stays physically
// readable when CSP's pill does not scale with the monitor DPI.
inline HudMetrics hud_metrics(int32_t csp_pill_h, uint32_t dpi) noexcept {
    HudMetrics m{};
    const double ph = static_cast<double>(std::max<int32_t>(csp_pill_h, 0));
    m.s = std::clamp(std::max(ph / 29.0, static_cast<double>(dpi ? dpi : 96u) / 96.0), 1.0, 4.0);
    m.h = std::max(csp_pill_h, hud_px(29, m.s));
    m.pad_x = hud_px(10, m.s); m.sep_gap = hud_px(9, m.s); m.sep_w = hud_px(1, m.s); m.sep_inset = hud_px(7, m.s);
    m.unit_gap = hud_px(4, m.s); m.sec_gap = hud_px(12, m.s);
    m.bar_w = hud_px(3, m.s, 2); m.bar_gap = hud_px(6, m.s); m.bar_pad_y = hud_px(2, m.s);
    m.border = std::max<int32_t>(1, static_cast<int32_t>(m.s));
    m.primary_px = hud_px(15, m.s); m.secondary_px = hud_px(12, m.s);
    return m;
}

// ---- Width latch: grow now, shrink after hold_ms ------------------------------------------------------
class WidthLatch {
public:
    static constexpr uint32_t kWidthShrinkDelayMs = 2000u;
    int32_t update(int32_t want, uint64_t now_ms, uint32_t hold_ms = kWidthShrinkDelayMs) noexcept {
        if (want >= shown_) { shown_ = want; below_since_ = 0u; below_max_ = 0; return shown_; }
        if (below_since_ == 0u || now_ms < below_since_) { below_since_ = now_ms ? now_ms : 1u; below_max_ = want; }
        else below_max_ = std::max(below_max_, want);
        if (now_ms >= below_since_ && (now_ms - below_since_) >= hold_ms) {
            shown_ = below_max_; below_since_ = 0u; below_max_ = 0;
        }
        return shown_;
    }
    // True when a pending shrink is due, so the caller can rebuild its layout without a value change.
    bool shrink_due(uint64_t now_ms, uint32_t hold_ms = kWidthShrinkDelayMs) const noexcept {
        return below_since_ != 0u && now_ms >= below_since_ && (now_ms - below_since_) >= hold_ms;
    }
    int32_t shown() const noexcept { return shown_; }
    void reset() noexcept { *this = WidthLatch{}; }
private:
    int32_t  shown_ = 0, below_max_ = 0;
    uint64_t below_since_ = 0u;
};

// ---- Layout -------------------------------------------------------------------------------------------
// Appended roles keep existing enum values; Mat / Vram / Lod name the value run, *Label names the tinted keyword.
enum class HudRole : uint8_t { FpsNum, FpsUnit, MsNum, MsUnit, Mode, Tiles, Lod, Proof, Vram, Mat,
                               MatLabel, VramLabel, LodLabel };
enum class HudRectKind : uint8_t { Surface, Border, Rule, Bar };
struct HudText {
    HudRole role  = HudRole::FpsNum;
    HudFont font  = HudFont::Primary;
    Rgb     color{};
    int32_t x = 0, y = 0;            // GDI cell top-left (window_off coords)
    int32_t len = 0;
    wchar_t text[24]{};
};
struct HudRect {
    int32_t     x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    Rgb         color{};
    HudRectKind kind = HudRectKind::Surface;
};
static constexpr int32_t kHudMaxRects = 10;
static constexpr int32_t kHudMaxTexts = 16;   // full readout uses 13 runs (3 split keyword/value pairs)
static constexpr int32_t kHudDropNoLabel = 6; // drop levels 0..5 drop secondary items, 6 drops the mode label
struct HudLayout {
    bool     ok = false;
    int32_t  rc[4]{};            // x0, y0, x1, y1 (window_off coords); always contains CSP's pill
    HudRect  rects[kHudMaxRects]{};
    int32_t  n_rects = 0;        // [0] = surface, then border x4, column rules, accent bar
    HudText  texts[kHudMaxTexts]{};
    int32_t  n_texts = 0;
    int32_t  drop_level = 0;     // 0 = everything, k = first k of {3D, VRAM, Proof, LOD, tiles} dropped,
                                 // 6 = no secondary and no mode label (accent bar stays)
    int32_t  baseline = 0;
    int32_t  text_clip[4]{};     // rc inset by the border
    const HudText* find(HudRole r) const noexcept {
        for (int32_t i = 0; i < n_texts; ++i) if (texts[i].role == r) return &texts[i];
        return nullptr;
    }
};
// Advance width in px of text in font, < 0 on failure.
using HudMeasureFn = int32_t (*)(void* ctx, HudFont font, const wchar_t* text, int32_t len);

// Reserved template widths, measured once per font pair (Pre* = keyword + space advance).
enum HudTpl : int32_t { kTplNum = 0, kTplFpsUnit, kTplMsUnit, kTplTiles, kTplReuse, kTplLod, kTplProof, kTplVram, kTplMat,
                        kTplPreMat, kTplPreVram, kTplPreLod, kTplCount };

struct HudLatches {          // one per UI thread, reset with the Smoother (new playback session)
    WidthLatch total, mode;
    int32_t fps_slot = 0, ms_slot = 0;   // grow-only per session
    int32_t tpl_key  = 0;
    int32_t tpl_w[kTplCount]{};
    void reset() noexcept { *this = HudLatches{}; }
};

inline HudLayout layout_hud(
    const Display& d, const HudTheme& t, const HudMetrics& m,
    const HudFontMetrics& fp, const HudFontMetrics& fs,
    const int32_t csp_pill[4], const int32_t clip[4],
    HudLatches& latch, uint64_t now_ms, HudMeasureFn measure, void* ctx
) noexcept {
    HudLayout L{};
    // 0. Reject.
    if (!csp_pill || !clip || !measure || !d.has_fps) return L;
    if (csp_pill[2] <= csp_pill[0] || csp_pill[3] <= csp_pill[1]) return L;
    if (clip[2] <= clip[0] || clip[3] <= clip[1]) return L;
    const int32_t x1 = csp_pill[2], y1 = csp_pill[3];
    const int32_t h  = std::max(m.h, csp_pill[3] - csp_pill[1]);
    const int32_t y0 = y1 - h;
    if (x1 > clip[2] || y1 > clip[3] || y0 < clip[1] || x1 <= clip[0]) return L;
    if (fp.ascent <= 0 || fs.ascent <= 0) return L;

    // 1. Vertical: one shared baseline, caps centred, descenders clear of the bottom edge.
    const int32_t cap_h    = std::max<int32_t>(1, fp.ascent - fp.internal_leading);
    const int32_t baseline = y0 + (h + cap_h + 1) / 2;
    const int32_t prim_y   = baseline - fp.ascent;
    const int32_t sec_y    = baseline - fs.ascent;
    if (baseline + fp.descent > y1 - m.border - m.bar_pad_y) return L;

    auto wlen = [&](HudFont f, const wchar_t* s) noexcept -> int32_t {
        return measure(ctx, f, s, static_cast<int32_t>(std::wcslen(s)));
    };

    // 2. Slot widths.
    const int32_t tkey = m.primary_px * 1000 + m.secondary_px;
    if (latch.tpl_key != tkey) {
        const int32_t w_d8 = wlen(HudFont::Secondary, L"8");
        const int32_t w[kTplCount] = {
            wlen(HudFont::Primary, L"88.8"),       wlen(HudFont::Secondary, L"fps"),
            wlen(HudFont::Secondary, L"ms"),       wlen(HudFont::Secondary, L"888 tiles"),
            wlen(HudFont::Secondary, L"Reuse"),    wlen(HudFont::Secondary, L"LOD 8"),
            wlen(HudFont::Secondary, L"Proof"),    wlen(HudFont::Secondary, L"VRAM 8888 MB"),
            wlen(HudFont::Secondary, L"3D 88 ms"),
            wlen(HudFont::Secondary, L"3D 8")   - w_d8,
            wlen(HudFont::Secondary, L"VRAM 8") - w_d8,
            wlen(HudFont::Secondary, L"LOD 8")  - w_d8 };
        if (w_d8 <= 0) return L;
        for (int32_t i = 0; i < kTplCount; ++i) if (w[i] <= 0) return L;
        std::memcpy(latch.tpl_w, w, sizeof(w));
        latch.tpl_key = tkey;
    }
    const int32_t* tw = latch.tpl_w;

    wchar_t fps_txt[24]{}, ms_txt[24]{};
    fmt_fps_num(fps_txt, 24, d.fps_tenths);
    if (d.has_ms) fmt_ms_num(ms_txt, 24, d.ms);
    else          std::swprintf(ms_txt, 24, L"--");
    const int32_t w_fps = wlen(HudFont::Primary, fps_txt);
    const int32_t w_ms  = wlen(HudFont::Primary, ms_txt);
    const wchar_t* label = kind_label(d.kind);
    const int32_t w_label = wlen(HudFont::Primary, label);
    if (w_fps <= 0 || w_ms <= 0 || w_label <= 0) return L;
    latch.fps_slot = std::max({ latch.fps_slot, tw[kTplNum], w_fps });
    latch.ms_slot  = std::max({ latch.ms_slot,  tw[kTplNum], w_ms });
    const int32_t fps_slot = latch.fps_slot, ms_slot = latch.ms_slot;
    const int32_t mode_w   = latch.mode.update(w_label, now_ms);

    // Secondary items, leftmost first (= drop order). Keyword tinted, numeric value neutral.
    struct Sec {
        bool on; HudRole role; HudRole lbl_role; bool right; int32_t slot; int32_t w;
        int32_t pre_len; int32_t pre_w; Rgb lbl; wchar_t text[24];
    };
    Sec sec[5]{};
    sec[0].role = HudRole::Mat;   sec[0].lbl_role = HudRole::MatLabel;  sec[0].right = true;
    sec[0].pre_len = 3; sec[0].pre_w = tw[kTplPreMat];  sec[0].lbl = t.lbl_3d;
    sec[1].role = HudRole::Vram;  sec[1].lbl_role = HudRole::VramLabel; sec[1].right = true;
    sec[1].pre_len = 5; sec[1].pre_w = tw[kTplPreVram]; sec[1].lbl = t.lbl_vram;
    sec[2].role = HudRole::Proof; sec[2].right = false; sec[2].lbl = t.lbl_proof;
    sec[3].role = HudRole::Lod;   sec[3].lbl_role = HudRole::LodLabel;  sec[3].right = false;
    sec[3].pre_len = 4; sec[3].pre_w = tw[kTplPreLod];  sec[3].lbl = t.lbl_lod;
    sec[4].role = HudRole::Tiles; sec[4].right = true;  sec[4].lbl = t.secondary;
    if (d.has_mat)       { sec[0].on = true; fmt_mat(sec[0].text, 24, d.mat_ms); sec[0].slot = tw[kTplMat]; }
    if (d.vram_mb > 0u)  { sec[1].on = true; fmt_vram(sec[1].text, 24, d.vram_mb); sec[1].slot = tw[kTplVram]; }
    if (d.proof)         { sec[2].on = true; std::swprintf(sec[2].text, 24, L"Proof"); sec[2].slot = tw[kTplProof]; }
    if (d.has_lod)       { sec[3].on = true; fmt_lod(sec[3].text, 24, d.lod); sec[3].slot = tw[kTplLod]; }
    if (d.reuse || d.has_tiles) {
        sec[4].on = true; fmt_tiles(sec[4].text, 24, d); sec[4].slot = std::max(tw[kTplTiles], tw[kTplReuse]);
    }
    for (auto& e : sec) {
        if (!e.on) continue;
        e.w = wlen(HudFont::Secondary, e.text);
        if (e.w <= 0) return L;
        e.slot = std::max(e.slot, e.w);
    }

    const int32_t sep_total = m.sep_gap + m.sep_w + m.sep_gap;
    const int32_t fps_grp   = fps_slot + m.unit_gap + tw[kTplFpsUnit];
    const int32_t ms_grp    = ms_slot + m.unit_gap + tw[kTplMsUnit];
    const int32_t pill_w    = csp_pill[2] - csp_pill[0];
    auto width_for = [&](int32_t level) noexcept -> int32_t {
        int32_t w = m.pad_x + fps_grp + sep_total + ms_grp + sep_total + m.bar_w;
        if (level < kHudDropNoLabel) w += m.bar_gap + mode_w;
        int32_t n_sec = 0, sec_w = 0;
        for (int32_t i = std::min<int32_t>(level, 5); i < 5; ++i) {
            if (!sec[i].on) continue;
            sec_w += sec[i].slot + (n_sec ? m.sec_gap : 0);
            ++n_sec;
        }
        if (n_sec) w += sep_total + sec_w;
        w += m.pad_x;
        return std::max(w, pill_w);
    };

    // 3. Fit: drop from the left until it fits inside the clip.
    int32_t level = 0, W = 0;
    for (; level <= kHudDropNoLabel; ++level) {
        W = width_for(level);
        if (x1 - W >= clip[0]) break;
    }
    if (level > kHudDropNoLabel) return L;

    // 4. Width latch on the left edge (grow now, shrink after 2 s).
    const int32_t W_latched = latch.total.update(W, now_ms);
    if (x1 - W_latched >= clip[0]) W = W_latched;

    // 5. Rect.
    const int32_t x0 = x1 - W;
    L.rc[0] = x0; L.rc[1] = y0; L.rc[2] = x1; L.rc[3] = y1;
    L.baseline   = baseline;
    L.drop_level = level;
    const int32_t b = std::max<int32_t>(1, m.border);
    L.text_clip[0] = x0 + b; L.text_clip[1] = y0 + b; L.text_clip[2] = x1 - b; L.text_clip[3] = y1 - b;

    auto add_rect = [&](int32_t rx0, int32_t ry0, int32_t rx1, int32_t ry1, Rgb c, HudRectKind k) noexcept {
        if (L.n_rects >= kHudMaxRects || rx1 <= rx0 || ry1 <= ry0) return;
        HudRect& r = L.rects[L.n_rects++];
        r.x0 = rx0; r.y0 = ry0; r.x1 = rx1; r.y1 = ry1; r.color = c; r.kind = k;
    };
    auto add_text = [&](HudRole role, HudFont f, Rgb c, int32_t tx, int32_t ty, const wchar_t* s) noexcept {
        if (L.n_texts >= kHudMaxTexts) return;
        HudText& tt = L.texts[L.n_texts++];
        tt.role = role; tt.font = f; tt.color = c; tt.x = tx; tt.y = ty;
        int32_t i = 0;
        for (; i < 23 && s[i]; ++i) tt.text[i] = s[i];
        tt.text[i] = L'\0';
        tt.len = i;
    };
    add_rect(x0, y0, x1, y1, t.surface, HudRectKind::Surface);
    add_rect(x0, y0, x1, y0 + b, t.border, HudRectKind::Border);
    add_rect(x0, y1 - b, x1, y1, t.border, HudRectKind::Border);
    add_rect(x0, y0 + b, x0 + b, y1 - b, t.border, HudRectKind::Border);
    add_rect(x1 - b, y0 + b, x1, y1 - b, t.border, HudRectKind::Border);
    auto add_rule = [&](int32_t& r) noexcept {
        r -= m.sep_gap;
        add_rect(r - m.sep_w, y0 + m.sep_inset, r, y1 - m.sep_inset, t.sep, HudRectKind::Rule);
        r -= m.sep_w + m.sep_gap;
    };

    // 6. Emit right to left.
    int32_t r = x1 - m.pad_x;
    add_text(HudRole::FpsUnit, HudFont::Secondary, t.unit, r - tw[kTplFpsUnit], sec_y, L"fps");
    r -= tw[kTplFpsUnit] + m.unit_gap;
    add_text(HudRole::FpsNum, HudFont::Primary, t.primary, r - w_fps, prim_y, fps_txt);
    r -= fps_slot;
    add_rule(r);
    add_text(HudRole::MsUnit, HudFont::Secondary, t.unit, r - tw[kTplMsUnit], sec_y, L"ms");
    r -= tw[kTplMsUnit] + m.unit_gap;
    add_text(HudRole::MsNum, HudFont::Primary, t.primary, r - w_ms, prim_y, ms_txt);
    r -= ms_slot;
    add_rule(r);
    if (level < kHudDropNoLabel) {
        add_text(HudRole::Mode, HudFont::Primary, mode_text_color(t, d.kind), r - mode_w, prim_y, label);
        r -= mode_w + m.bar_gap;
    }
    add_rect(r - m.bar_w, baseline - cap_h - m.bar_pad_y, r, baseline + m.bar_pad_y, accent_for(t, d.kind), HudRectKind::Bar);
    r -= m.bar_w;
    bool first_sec = true;
    for (int32_t i = 4; i >= std::min<int32_t>(level, 5); --i) {
        if (!sec[i].on) continue;
        if (first_sec) { add_rule(r); first_sec = false; }
        else           { r -= m.sec_gap; }
        const int32_t tx = sec[i].right ? (r - sec[i].w) : (r - sec[i].slot);
        if (sec[i].pre_len > 0) {
            wchar_t kw[8]{};
            std::wmemcpy(kw, sec[i].text, static_cast<size_t>(sec[i].pre_len - 1));
            add_text(sec[i].lbl_role, HudFont::Secondary, sec[i].lbl, tx, sec_y, kw);
            add_text(sec[i].role, HudFont::Secondary, t.secondary, tx + sec[i].pre_w, sec_y, sec[i].text + sec[i].pre_len);
        } else {
            add_text(sec[i].role, HudFont::Secondary, sec[i].lbl, tx, sec_y, sec[i].text);
        }
        r -= sec[i].slot;
    }
    L.ok = (r - m.pad_x >= x0);
    return L;
}

// ---- GPU frames: D3D11 overlay rects + text sprites ------------------------------------------------------
// Pres needs overlay_capacity(), record_gpu_overlay_rect() and record_gpu_overlay_text() (D3D11FlipPresenter).
// Records nothing and returns false when the overlay lists cannot take the whole readout, so the caller
// records CSP's own text instead.
template <class Pres, class FontT>
inline bool record_hud_gpu(Pres& p, const HudLayout& L, const int32_t clip[4], void* target_off,
                           FontT font_primary, FontT font_secondary) noexcept {
    if (!L.ok || !clip) return false;
    if (!p.overlay_capacity(static_cast<uint32_t>(L.n_rects), static_cast<uint32_t>(L.n_texts))) return false;
    for (int32_t i = 0; i < L.n_rects; ++i) {
        const HudRect& rc = L.rects[i];
        const int32_t x0 = std::max(rc.x0, clip[0]), y0 = std::max(rc.y0, clip[1]);
        const int32_t x1 = std::min(rc.x1, clip[2]), y1 = std::min(rc.y1, clip[3]);
        if (x1 <= x0 || y1 <= y0) continue;
        if (!p.record_gpu_overlay_rect(x0, y0, x1, y1, rc.color.r, rc.color.g, rc.color.b, 255u, target_off, true)) {
            return false;
        }
    }
    const int32_t tclip[4] = {
        std::max(L.text_clip[0], clip[0]), std::max(L.text_clip[1], clip[1]),
        std::min(L.text_clip[2], clip[2]), std::min(L.text_clip[3], clip[3]) };
    if (tclip[2] <= tclip[0] || tclip[3] <= tclip[1]) return false;
    for (int32_t i = 0; i < L.n_texts; ++i) {
        const HudText& tx = L.texts[i];
        if (!p.record_gpu_overlay_text(static_cast<float>(tx.x), static_cast<float>(tx.y), tclip, tx.text, tx.len,
                                       0, 0, 0, nullptr, tx.font == HudFont::Primary ? font_primary : font_secondary,
                                       tx.color.r, tx.color.g, tx.color.b, 255u, target_off)) {
            return false;
        }
    }
    return true;
}

// ---- CPU frames: glyph coverage runs -------------------------------------------------------------------
struct AlphaRun { int16_t x = 0, y = 0, len = 0; uint8_t a = 0u; };
static constexpr uint8_t kAlphaRunMin = 16u;

// Quantizes coverage to 16 levels (0, 17, 34 .. 255) and merges horizontal neighbours with equal
// coverage; skips coverage < 16. Round trip is within one 17-level step.
inline uint8_t quantize_coverage(uint8_t a) noexcept {
    return static_cast<uint8_t>(((static_cast<uint32_t>(a) * 15u + 127u) / 255u) * 17u);
}
inline void build_alpha_runs(const uint8_t* a8, int32_t w, int32_t h, std::vector<AlphaRun>& out) noexcept {
    out.clear();
    if (!a8 || w <= 0 || h <= 0 || w > 32767 || h > 32767) return;
    for (int32_t y = 0; y < h; ++y) {
        const uint8_t* row = a8 + static_cast<size_t>(y) * static_cast<size_t>(w);
        int32_t x = 0;
        while (x < w) {
            if (row[x] < kAlphaRunMin) { ++x; continue; }
            const uint8_t q = quantize_coverage(row[x]);
            int32_t e = x + 1;
            while (e < w && row[e] >= kAlphaRunMin && quantize_coverage(row[e]) == q) ++e;
            AlphaRun run{};
            run.x = static_cast<int16_t>(x); run.y = static_cast<int16_t>(y);
            run.len = static_cast<int16_t>(e - x); run.a = q;
            out.push_back(run);
            x = e;
        }
    }
}

// Run lists per (text, font, px), built once from the presenter's cached GDI coverage sprite.
class AlphaRunCache {
public:
    static constexpr int32_t kCap = 24;
    struct Entry {
        bool     used = false;
        uint8_t  font = 0u;
        int32_t  px   = 0;
        int32_t  len  = 0;
        wchar_t  text[24]{};
        int32_t  ox = 0, oy = 0;      // sprite origin relative to the text anchor
        uint64_t last_use = 0u;
        std::vector<AlphaRun> runs;
    };
    // build(text, len, font, a8, w, h, ox, oy) -> bool
    template <class BuildFn>
    const Entry* get(const wchar_t* text, int32_t len, HudFont font, int32_t px, BuildFn&& build) noexcept {
        if (!text || len <= 0 || len > 23) return nullptr;
        const uint8_t fi = static_cast<uint8_t>(font);
        for (auto& e : e_) {
            if (e.used && e.font == fi && e.px == px && e.len == len &&
                std::wmemcmp(e.text, text, static_cast<size_t>(len)) == 0) {
                e.last_use = ++clock_;
                ++hits_;
                return &e;
            }
        }
        Entry* pick = &e_[0];
        for (auto& e : e_) {
            if (!e.used) { pick = &e; break; }
            if (e.last_use < pick->last_use) pick = &e;
        }
        std::vector<uint8_t> a8;
        int32_t w = 0, h = 0, ox = 0, oy = 0;
        if (!build(text, len, font, a8, w, h, ox, oy) || w <= 0 || h <= 0 ||
            a8.size() < static_cast<size_t>(w) * static_cast<size_t>(h)) {
            return nullptr;
        }
        pick->used = true; pick->font = fi; pick->px = px; pick->len = len;
        std::wmemcpy(pick->text, text, static_cast<size_t>(len));
        pick->text[len] = L'\0';
        pick->ox = ox; pick->oy = oy;
        build_alpha_runs(a8.data(), w, h, pick->runs);
        pick->last_use = ++clock_;
        ++misses_;
        return pick;
    }
    void clear() noexcept { for (auto& e : e_) { e.used = false; e.runs.clear(); e.runs.shrink_to_fit(); } }
    uint64_t hits()   const noexcept { return hits_; }
    uint64_t misses() const noexcept { return misses_; }
private:
    Entry    e_[kCap]{};
    uint64_t clock_ = 0u, hits_ = 0u, misses_ = 0u;
};

// Draws a layout through a FillRect-like callback: rects first, then each text as runs of equal coverage.
//   fill(const int32_t rc[4], Rgb color, uint8_t alpha) -> bool    (straight-alpha blend, like CSP's FillRect)
//   runs_for(const HudText&) -> const AlphaRunCache::Entry*
// Returns the number of fill calls, or -1 when anything failed (the caller then draws CSP's stock text).
template <class FillFn, class RunsFn>
inline int32_t draw_hud_cpu(const HudLayout& L, const int32_t clip[4], FillFn&& fill, RunsFn&& runs_for) noexcept {
    if (!L.ok || !clip) return -1;
    int32_t calls = 0;
    for (int32_t i = 0; i < L.n_rects; ++i) {
        const HudRect& rc = L.rects[i];
        const int32_t r[4] = { std::max(rc.x0, clip[0]), std::max(rc.y0, clip[1]),
                               std::min(rc.x1, clip[2]), std::min(rc.y1, clip[3]) };
        if (r[2] <= r[0] || r[3] <= r[1]) continue;
        if (!fill(r, rc.color, static_cast<uint8_t>(255u))) return -1;
        ++calls;
    }
    const int32_t tc[4] = {
        std::max(L.text_clip[0], clip[0]), std::max(L.text_clip[1], clip[1]),
        std::min(L.text_clip[2], clip[2]), std::min(L.text_clip[3], clip[3]) };
    if (tc[2] <= tc[0] || tc[3] <= tc[1]) return -1;
    for (int32_t i = 0; i < L.n_texts; ++i) {
        const HudText& tx = L.texts[i];
        const AlphaRunCache::Entry* e = runs_for(tx);
        if (!e) return -1;
        const int32_t bx = tx.x + e->ox, by = tx.y + e->oy;
        for (const AlphaRun& run : e->runs) {
            const int32_t y = by + run.y;
            if (y < tc[1] || y >= tc[3]) continue;
            const int32_t rx0 = std::max(bx + run.x, tc[0]);
            const int32_t rx1 = std::min(bx + run.x + run.len, tc[2]);
            if (rx1 <= rx0) continue;
            const int32_t r[4] = { rx0, y, rx1, y + 1 };
            if (!fill(r, tx.color, run.a)) return -1;
            ++calls;
        }
    }
    return calls;
}

// 3 consecutive CPU frames over 800 us trip a sticky fallback to CSP's stock readout (until settings change).
struct CpuBudget {
    static constexpr uint64_t kBudgetUs   = 800u;
    static constexpr uint32_t kTripFrames = 3u;
    uint32_t over    = 0u;
    bool     tripped = false;
    // Records one timed frame. Returns true exactly on the frame that trips the fallback.
    bool note(uint64_t us) noexcept {
        if (tripped) return false;
        if (us > kBudgetUs) {
            if (++over >= kTripFrames) { tripped = true; return true; }
        } else {
            over = 0u;
        }
        return false;
    }
    void reset() noexcept { over = 0u; tripped = false; }
};

// Runs one budgeted CPU draw: draw() -> bool, elapsed_us() -> uint64_t (time of that draw).
// Returns true when our readout was drawn (CSP's text must then not be drawn).
template <class DrawFn, class ElapsedFn>
inline bool cpu_hud_budgeted_draw(CpuBudget& b, uint64_t& trips, DrawFn&& draw, ElapsedFn&& elapsed_us) noexcept {
    if (b.tripped) return false;
    const bool ok = draw();
    if (b.note(elapsed_us())) ++trips;
    return ok;
}

// Whether our readout replaces CSP's "NN.N fps" text this paint. Stock Mode or the option off: never.
inline bool hud_should_replace(bool live_enabled, bool option_on, bool readout_matched,
                               bool on_gpu, bool cpu_tripped) noexcept {
    return feature_active(live_enabled, option_on) && readout_matched && (on_gpu || !cpu_tripped);
}

// Measures through the presenter's shared sprite cache (the same GDI sprites the readout then draws).
template <class Pres, class FontT>
struct HudPresenterMeasure {
    Pres* pres = nullptr;
    FontT fonts[2]{};
    static int32_t fn(void* ctx, HudFont f, const wchar_t* s, int32_t len) noexcept {
        auto* c = static_cast<HudPresenterMeasure*>(ctx);
        int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        if (!c || !c->pres || !c->pres->measure_overlay_text(s, len, 0, 0, 0, nullptr,
                                                            c->fonts[f == HudFont::Primary ? 0 : 1], x0, y0, x1, y1)) {
            return -1;
        }
        return x1 - x0;
    }
};

} // namespace fps_details

#if defined(_WIN32) && defined(_WINDOWS_)
namespace fps_details {

// Segoe UI pair for the readout: semibold values / mode, regular units / details. Grayscale antialiasing
// (not ClearType): the sprite rasterizer turns white-on-black luma into coverage, and ClearType would
// give colour-fringe luma. Recreated when the scale changes; release() in teardown.
struct HudFonts {
    HFONT   primary = nullptr, secondary = nullptr;
    int32_t primary_px = 0, secondary_px = 0;
    HudFontMetrics fp{}, fs{};

    static bool read_metrics(HFONT f, HudFontMetrics& m) noexcept {
        HDC dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        HGDIOBJ old = SelectObject(dc, f);
        TEXTMETRICW tm{};
        const bool ok = GetTextMetricsW(dc, &tm) != FALSE;
        SelectObject(dc, old);
        DeleteDC(dc);
        if (!ok) return false;
        m.ascent = tm.tmAscent; m.descent = tm.tmDescent; m.internal_leading = tm.tmInternalLeading;
        return m.ascent > 0;
    }
    static HFONT make(int32_t px, int weight) noexcept {
        return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    bool ensure(int32_t ppx, int32_t spx) noexcept {
        if (primary && secondary && ppx == primary_px && spx == secondary_px) return true;
        release();
        if (ppx <= 0 || spx <= 0 || ppx > 200 || spx > 200) return false;
        primary   = make(ppx, FW_SEMIBOLD);
        secondary = make(spx, FW_NORMAL);
        if (!primary || !secondary || !read_metrics(primary, fp) || !read_metrics(secondary, fs)) {
            release();
            return false;
        }
        primary_px = ppx; secondary_px = spx;
        return true;
    }
    void release() noexcept {
        if (primary)   DeleteObject(primary);
        if (secondary) DeleteObject(secondary);
        primary = secondary = nullptr;
        primary_px = secondary_px = 0;
        fp = HudFontMetrics{}; fs = HudFontMetrics{};
    }
};

} // namespace fps_details
#endif
