#pragma once
// FPS Render Details (v1.0.4, Experimental / Performance -> Animation playback)
//
// Pure, dependency-free helpers for the small info pill drawn to the LEFT of Clip Studio Paint's own
// "%0.1f fps" playback readout (PWCanvasView::OnDraw: PWOffscreen::FillRect grey pill RGBA(66,66,66,AA)
// + PWFont::DrawTextCore white text). Everything here is unit-tested headless in csp_turbo_tests.exe:
//   * is_csp_fps_readout_text()  - recognises CSP's "NN.N fps" string (and nothing else)
//   * Smoother                   - EMA + fixed display cadence so the numbers stay readable at 60-165 Hz
//                                  and the text sprite LRU cache stays hot
//   * format()                   - one compact line: "GPU Play · 1.4 ms · 24 tiles · LOD0 · VRAM 112MB"
//   * place_left_of()            - geometry: pill left-adjacent to CSP's pill, clamped inside the viewport clip

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cwchar>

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
        case RenderKind::CpuFallback: return L"CPU (fallback)";
        case RenderKind::GpuPlay:     return L"GPU Play";
        case RenderKind::GpuScrub:    return L"GPU Scrub";
        case RenderKind::GpuPan:      return L"GPU Pan";
        case RenderKind::GpuBrush:    return L"GPU Brush";
        case RenderKind::GpuVp:       return L"GPU VP";
        case RenderKind::Cpu:
        default:                      return L"CPU";
    }
}

// Stock Mode (live_enabled = false) or the panel option unchecked: draw nothing beyond CSP's own readout.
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
};

// Latched, smoothed values actually shown on screen.
struct Display {
    RenderKind kind      = RenderKind::Cpu;
    bool       has_ms    = false;
    double     ms        = 0.0;
    bool       reuse     = false;
    bool       has_tiles = false;
    uint32_t   tiles     = 0u;
    bool       has_lod   = false;
    uint32_t   lod       = 0u;
    uint32_t   vram_mb   = 0u;
    bool       proof     = false;
    double     mat_ms    = 0.0;

    bool operator==(const Display& o) const noexcept {
        return kind == o.kind && has_ms == o.has_ms && ms == o.ms && reuse == o.reuse &&
               has_tiles == o.has_tiles && tiles == o.tiles && has_lod == o.has_lod && lod == o.lod &&
               vram_mb == o.vram_mb && proof == o.proof && mat_ms == o.mat_ms;
    }
    bool operator!=(const Display& o) const noexcept { return !(*this == o); }
};

// Rounds the frame time to what format() prints, so an unchanged printed value keeps the same sprite.
inline double quantize_ms(double ms) noexcept {
    if (!(ms >= 0.0)) return 0.0;
    if (ms >= 100.0) return std::floor(ms + 0.5);
    return std::floor(ms * 10.0 + 0.5) / 10.0;
}

// EMA + display cadence. A new value is shown at most every refresh_ms (default 250 ms = 4 updates/s),
// immediately when the render mode changes, and the EMA restarts after a pause or a mode change so
// CPU-vs-GPU magnitudes never smear into each other.
class Smoother {
public:
    static constexpr double   kAlpha       = 0.25;
    static constexpr uint64_t kStaleResetMs = 1000u;

    // Returns true when the shown Display changed.
    bool update(const Sample& s, uint64_t now_ms, uint32_t refresh_ms) noexcept {
        const bool stale       = !has_any_ || now_ms < last_sample_ms_ || (now_ms - last_sample_ms_) > kStaleResetMs;
        const bool kind_change = !has_any_ || s.kind != cur_kind_;
        if (stale || kind_change) {
            ema_ms_ = -1.0; ema_tiles_ = -1.0;
            win_reuse_ = 0u; win_rendered_ = 0u; win_mat_ms_ = 0.0;
        }
        cur_kind_       = s.kind;
        last_sample_ms_ = now_ms;
        has_any_        = true;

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
        win_mat_ms_ = std::max(win_mat_ms_, s.mat_ms);
        last_ = s;

        const uint32_t cadence = std::clamp<uint32_t>(refresh_ms, 50u, 2000u);
        const bool due = kind_change || stale || !latched_ ||
                         now_ms < last_latch_ms_ || (now_ms - last_latch_ms_) >= cadence;
        if (!due) return false;

        Display d{};
        d.kind      = cur_kind_;
        d.has_ms    = (ema_ms_ >= 0.0);
        d.ms        = d.has_ms ? quantize_ms(ema_ms_) : 0.0;
        const bool e82 = is_gpu_e82(cur_kind_);
        d.reuse     = e82 && win_reuse_ > win_rendered_;
        d.has_tiles = e82 && !d.reuse && ema_tiles_ >= 0.0;
        d.tiles     = d.has_tiles ? static_cast<uint32_t>(ema_tiles_ + 0.5) : 0u;
        d.has_lod   = e82 && last_.has_lod;
        d.lod       = d.has_lod ? last_.lod : 0u;
        d.vram_mb   = e82 ? static_cast<uint32_t>((last_.vram_bytes + (512ull * 1024ull)) / (1024ull * 1024ull)) : 0u;
        d.proof     = last_.proof;
        d.mat_ms    = (win_mat_ms_ > 0.0) ? quantize_ms(win_mat_ms_) : 0.0;
        win_reuse_ = 0u; win_rendered_ = 0u; win_mat_ms_ = 0.0;
        last_latch_ms_ = now_ms;
        latched_ = true;
        if (d != shown_ || gen_ == 0u) {
            shown_ = d;
            ++gen_;
            return true;
        }
        return false;
    }

    const Display& display() const noexcept { return shown_; }
    uint64_t       gen()     const noexcept { return gen_; }
    bool           has_display() const noexcept { return gen_ != 0u; }
    void reset() noexcept { *this = Smoother{}; }

private:
    bool       has_any_        = false;
    bool       latched_        = false;
    RenderKind cur_kind_       = RenderKind::Cpu;
    uint64_t   last_sample_ms_ = 0u;
    uint64_t   last_latch_ms_  = 0u;
    double     ema_ms_         = -1.0;
    double     ema_tiles_      = -1.0;
    uint32_t   win_reuse_      = 0u;
    uint32_t   win_rendered_   = 0u;
    double     win_mat_ms_     = 0.0;
    Sample     last_{};
    Display    shown_{};
    uint64_t   gen_            = 0u;
};

static constexpr int32_t kDefaultMaxChars = 56;
static constexpr wchar_t kSep[] = L" · "; // " · " (Latin-1 middle dot: present in every CSP UI font)

inline void fmt_ms(wchar_t* buf, size_t cap, double ms) noexcept {
    if (ms >= 100.0) std::swprintf(buf, cap, L"%.0f ms", ms);
    else             std::swprintf(buf, cap, L"%.1f ms", ms);
}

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
    if (d.has_ms) { fmt_ms(b, 32, d.ms); push(b); }
    if (d.reuse) {
        push(L"Reuse");
    } else if (d.has_tiles) {
        std::swprintf(b, 32, (d.tiles == 1u) ? L"%u tile" : L"%u tiles", static_cast<unsigned>(d.tiles));
        push(b);
    }
    if (d.has_lod) { std::swprintf(b, 32, L"LOD%u", static_cast<unsigned>(d.lod)); push(b); }
    if (d.proof) push(L"Proof");
    if (d.mat_ms > 0.0) {
        if (d.mat_ms >= 10.0) std::swprintf(b, 32, L"3D %.0f ms", d.mat_ms);
        else                  std::swprintf(b, 32, L"3D %.1f ms", d.mat_ms);
        push(b);
    }
    if (d.vram_mb > 0u) { std::swprintf(b, 32, L"VRAM %uMB", static_cast<unsigned>(d.vram_mb)); push(b); }
    return n;
}

inline int32_t token_count(const Display& d) noexcept {
    wchar_t tok[8][32]{};
    return build_tokens(d, tok, 8);
}

// Formats at most max_tokens tokens (the render mode is always kept) and drops trailing tokens until
// the line fits max_chars. Returns the string length (0 when cap is too small).
inline int32_t format(const Display& d, int32_t max_tokens, int32_t max_chars, wchar_t* out, size_t cap) noexcept {
    if (!out || cap == 0u) return 0;
    out[0] = L'\0';
    wchar_t tok[8][32]{};
    int32_t n = build_tokens(d, tok, 8);
    if (max_tokens < 1) max_tokens = 1;
    n = std::min(n, max_tokens);
    const size_t sep_len = std::wcslen(kSep);
    for (; n >= 1; --n) {
        size_t len = 0u;
        for (int32_t i = 0; i < n; ++i) len += std::wcslen(tok[i]) + (i ? sep_len : 0u);
        if (n == 1 || static_cast<int32_t>(len) <= max_chars) break;
    }
    size_t w = 0u;
    for (int32_t i = 0; i < n; ++i) {
        const wchar_t* parts[2] = { i ? kSep : L"", tok[i] };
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

struct PillGeom {
    bool    ok     = false;
    int32_t x0 = 0, y0 = 0, x1 = 0, y1 = 0; // details pill rect (window_off coords)
    float   text_x = 0.0f;                  // anchor x to pass to DrawTextCore (same y / flags as CSP's text)
};

// Places the details pill flush left of CSP's FPS pill, reusing CSP's own text padding so both pills
// read as one native strip.
//   fps_pill     CSP's grey pill {x0, y0, x1, y1}
//   fps_text_x   anchor x CSP passed to DrawTextCore for "NN.N fps"
//   fps_rel_x0/1 ink box of CSP's text relative to its anchor (measure_overlay_text)
//   our_rel_x0/1 ink box of our text relative to its anchor
//   clip         viewport clip {x0, y0, x1, y1}; the pill must lie fully inside it
// Fails (ok=false) when the pill would cross the clip's left edge or the FPS pill is outside the clip,
// so the caller can retry with fewer tokens.
inline PillGeom place_left_of(
    const int32_t fps_pill[4], float fps_text_x,
    int32_t fps_rel_x0, int32_t fps_rel_x1,
    int32_t our_rel_x0, int32_t our_rel_x1,
    const int32_t clip[4]
) noexcept {
    PillGeom g{};
    if (!fps_pill || !clip) return g;
    const int32_t ph = fps_pill[3] - fps_pill[1];
    if (fps_pill[2] <= fps_pill[0] || ph <= 0 || our_rel_x1 <= our_rel_x0) return g;
    if (clip[2] <= clip[0] || clip[3] <= clip[1]) return g;
    const int32_t fps_ink_l = static_cast<int32_t>(std::floor(fps_text_x)) + fps_rel_x0;
    const int32_t fps_ink_r = static_cast<int32_t>(std::floor(fps_text_x)) + fps_rel_x1;
    const int32_t pad_l = std::clamp<int32_t>(fps_ink_l - fps_pill[0], 2, 32);
    const int32_t pad_r = std::clamp<int32_t>(fps_pill[2] - fps_ink_r, 2, 32);
    const int32_t gap   = std::max<int32_t>(2, (ph + 3) / 6);
    const int32_t width = pad_l + (our_rel_x1 - our_rel_x0) + pad_r;
    g.x1 = fps_pill[0] - gap;
    g.x0 = g.x1 - width;
    g.y0 = fps_pill[1];
    g.y1 = fps_pill[3];
    g.text_x = static_cast<float>(g.x0 + pad_l - our_rel_x0);
    g.ok = (g.x0 >= clip[0]) && (g.x1 <= clip[2]) && (g.y0 >= clip[1]) && (g.y1 <= clip[3]);
    return g;
}

} // namespace fps_details
