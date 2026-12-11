#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// CSP-Turbo Soft-Tone UI Sound Synthesizer
//
// Pure in-memory 44.1kHz 16-bit stereo PCM WAV synthesizer producing short,
// mellow notes: a sine with a touch of 2nd harmonic and a brief octave partial,
// a soft 3ms attack and a 23-26ms decay. Each sound is a small gesture of one
// to four such notes on E major (E5 = 660 Hz).
//
// Soft-tone profile tuned for subtle, quiet cues (peaks 1800-2200 PCM16,
// about -25..-23 dBFS) with no harsh upper harmonics (nothing sounds above
// ~2 kHz, rounded off by a 4.8 kHz low-pass). Five minor UI events default to
// muted (see kSndPresets).
//
// Master chain: tiny early-reflection "desk" micro-space -> warm low-pass ->
// DC block -> tanh soft limiter -> automatic tail trim -> exact peak
// normalization. No noise sources, so output is fully deterministic. 14ms
// silent USB DAC wake lead-in, 16ms silent tail.
//
// Played asynchronously off CSP's UI thread through CSP's own WASAPI stream
// via winmm!PlaySoundW(SND_MEMORY | SND_ASYNC | SND_NODEFAULT), avoiding both
// kernel32!Beep() (muted/clipped on USB DACs) and MessageBeep() (jarring OS
// system chimes).
// ============================================================================
enum class TurboSoundId : uint32_t {
    Activate      = 0,  // Turbo ON (Ctrl+Alt+Home / Panel toggle)
    Deactivate    = 1,  // Turbo OFF (Ctrl+Alt+Home / Panel toggle)
    Refresh       = 2,  // Canvas Render Refresh (Ctrl+Alt+Insert / Refresh button)
    HotReloadOk   = 3,  // Live Hot-Reload succeeded (#gN attached)
    HotReloadFail = 4,  // Live Hot-Reload failed
    PanelToggle   = 5,  // Turbo Panel show/hide (Ctrl+Alt+T)
    ProfileStart  = 6,  // Legacy forward profiler capture start
    ProfileSaved  = 7,  // Instant 30s flight-recorder / profile saved (Ctrl+Alt+End)
    RedoRecover   = 8,  // Redo Recovery restored archived branch
    TempLoopOn    = 9,  // Timeline Temp Loop enabled (Ctrl+Alt+L / toolbar button)
    TempLoopOff   = 10, // Timeline Temp Loop disabled
};

namespace detail {

inline constexpr double kSndPi    = 3.14159265358979323846;
inline constexpr double kSndTwoPi = 6.28318530717958647692;

// Timing / mastering constants (milliseconds unless noted).
inline constexpr double kSndLeadMs     = 14.0;   // silent USB DAC wake lead-in
inline constexpr double kSndTailMs     = 16.0;   // silent tail after the fade-out
inline constexpr double kSndCapacityMs = 300.0;  // hard cap on the sounding part
inline constexpr double kSndMinBodyMs  = 24.0;   // shortest sounding part
inline constexpr double kSndFadeMs     = 8.0;    // raised-cosine fade to exact zero
inline constexpr double kSndTrimRatio  = 0.004;  // trim where the decay passes -48 dB of peak

// Voice constants.
inline constexpr double kSndRootHz       = 660.0;  // E5; note pitches are ratios of this
inline constexpr double kSndDecayMs      = 20.0;   // note decay = this + kSndDecayPerWeightMs * weight
inline constexpr double kSndDecayPerWeightMs = 6.0;
inline constexpr double kSndOctaveGain   = 0.12;   // brief octave partial that gives the attack its definition
inline constexpr double kSndOctaveDecayMs = 12.0;
inline constexpr double kSndSoftLimitDrive = 0.8;
inline constexpr double kSndSpace        = 0.9;
inline constexpr double kSndToneLpHz     = 4800.0;

// One note of a gesture.
struct SndNote {
    double at_ms;   // onset after the lead-in
    double pitch;   // frequency / kSndRootHz (1.0 = E5, 1.25 = G#5, 1.5 = B5, 0.75 = B4)
    double weight;  // 0..1: level, and a slightly longer decay for the main note
    double pan;     // -1 left .. 0 centre .. +1 right
};

struct SndPreset {
    bool     enabled;  // false = muted by default: no WAV, no playback
    bool     low;      // an octave down, rounder, no octave partial (the "blocked" sound)
    double   peak;     // PCM16 peak after limiting
    uint32_t count;
    SndNote  notes[4];
};

// Indexed by TurboSoundId. The five disabled presets keep their gesture so that
// switching one back on is a one-word change here.
inline constexpr SndPreset kSndPresets[] = {
    // Activate: rising fifth, E5 -> B5
    { true,  false, 2100.0, 2, { {0.0, 1.0, 0.50, -0.10}, {36.0, 1.5, 1.00, 0.06} } },
    // Deactivate: falling fifth, B5 -> E5
    { true,  false, 2050.0, 2, { {0.0, 1.5, 0.50, 0.08}, {33.0, 1.0, 1.00, 0.0} } },
    // Refresh: light quick run left to right, E5 -> G#5 -> B5
    { true,  false, 1800.0, 3, { {0.0, 1.0, 0.30, -0.20}, {21.0, 1.25, 0.38, 0.0}, {42.0, 1.5, 0.55, 0.20} } },
    // HotReloadOk: three steps up, B4 -> E5 (main) -> B5
    { true,  false, 2200.0, 3, { {0.0, 0.75, 0.45, -0.15}, {54.0, 1.0, 1.00, 0.0}, {126.0, 1.5, 0.60, 0.14} } },
    // HotReloadFail: two low rounded notes stepping down, B3 -> A3
    { true,  true,  2050.0, 2, { {0.0, 0.75, 1.00, -0.10}, {120.0, 0.667, 0.85, 0.10} } },
    // PanelToggle (off): single E5
    { false, false, 1800.0, 1, { {0.0, 1.0, 0.55, 0.0} } },
    // ProfileStart (off): A5 twice
    { false, false, 1800.0, 2, { {0.0, 1.333, 0.50, -0.12}, {39.0, 1.333, 0.80, 0.12} } },
    // ProfileSaved (off): F#5 -> B5
    { false, false, 2000.0, 2, { {0.0, 1.125, 0.85, -0.14}, {84.0, 1.5, 1.00, 0.14} } },
    // RedoRecover: quick climbing run into a firm top note, B4 -> E5 -> G#5 -> B5
    { true,  false, 1950.0, 4, { {0.0, 0.75, 0.30, -0.20}, {22.5, 1.0, 0.40, -0.10}, {40.5, 1.25, 0.50, 0.0}, {60.0, 1.5, 1.00, 0.08} } },
    // TempLoopOn (off): single A5
    { false, false, 1800.0, 1, { {0.0, 1.333, 0.80, 0.0} } },
    // TempLoopOff (off): single C#5
    { false, false, 1800.0, 1, { {0.0, 0.833, 0.80, 0.0} } },
};
static_assert(sizeof(kSndPresets) / sizeof(kSndPresets[0]) == 11u, "one preset per TurboSoundId");

// Trapezoidal state-variable filter (used for the master low-pass).
struct SndSvf {
    double k = 1.0, a1 = 0.0, a2 = 0.0, a3 = 0.0, ic1 = 0.0, ic2 = 0.0;
    struct Out { double lp, bp, hp; };

    void set(double fc_hz, double q, double sr) noexcept {
        fc_hz = std::clamp(fc_hz, 20.0, sr * 0.45);
        q     = std::clamp(q, 0.3, 30.0);
        const double g = std::tan(kSndPi * fc_hz / sr);
        k  = 1.0 / q;
        a1 = 1.0 / (1.0 + g * (g + k));
        a2 = g * a1;
        a3 = g * a2;
    }
    Out tick(double x) noexcept {
        const double v3 = x - ic2;
        const double v1 = a1 * ic1 + a2 * v3;
        const double v2 = ic2 + a2 * ic1 + a3 * v3;
        ic1 = 2.0 * v1 - ic1;
        ic2 = 2.0 * v2 - ic2;
        return { v2, k * v1, x - k * v1 - v2 };
    }
};

struct SndCanvas {
    double              sr;
    uint32_t            lead;  // frames of leading silence
    std::vector<double> l, r;

    explicit SndCanvas(uint32_t sample_rate)
        : sr(static_cast<double>(sample_rate)),
          lead(static_cast<uint32_t>(static_cast<double>(sample_rate) * kSndLeadMs / 1000.0)) {
        const size_t n = static_cast<size_t>(lead)
                       + static_cast<size_t>(sr * kSndCapacityMs / 1000.0);
        l.assign(n, 0.0);
        r.assign(n, 0.0);
    }
};

inline double snd_ms_to_frames(double ms, double sr) noexcept {
    return std::max(0.0, ms) * sr / 1000.0;
}

inline double snd_peak(const std::vector<double>& a, const std::vector<double>& b) noexcept {
    double pk = 0.0;
    for (double v : a) pk = std::max(pk, std::abs(v));
    for (double v : b) pk = std::max(pk, std::abs(v));
    return pk;
}

// Constant-power pan: -1 left .. 0 centre .. +1 right.
inline void snd_pan(double pan, double& gl, double& gr) noexcept {
    const double a = (std::clamp(pan, -1.0, 1.0) * 0.5 + 0.5) * (kSndPi * 0.5);
    gl = std::cos(a);
    gr = std::sin(a);
}

// One partial of a note: sine (+ optional 2nd harmonic) with a raised-cosine
// attack and exponential decay, peak-normalized to `gain` and added at `at_ms`.
struct SndPartial {
    double at_ms     = 0.0;
    double f_hz      = 660.0;
    double attack_ms = 3.0;
    double decay_ms  = 24.0;
    double h2        = 0.0;  // 2nd harmonic: warmth without brightness
    double gain      = 1.0;
    double pan       = 0.0;
};

inline void snd_partial(SndCanvas& c, const SndPartial& p) {
    const double sr  = c.sr;
    const double att = std::max(1.0, snd_ms_to_frames(p.attack_ms, sr));
    const double tau = std::max(2.0, snd_ms_to_frames(p.decay_ms, sr));
    const size_t n   = static_cast<size_t>(att + tau * 8.0) + 1u;
    const double f   = std::clamp(p.f_hz, 30.0, sr * 0.45);
    double gl, gr;
    snd_pan(p.pan, gl, gr);

    std::vector<double> tl(n), tr(n);
    double ph = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double kf  = static_cast<double>(i);
        const double env = (kf < att) ? 0.5 * (1.0 - std::cos(kSndPi * kf / att))
                                      : std::exp(-(kf - att) / tau);
        const double s = (std::sin(ph) + p.h2 * std::sin(2.0 * ph)) * env;
        tl[i] = s * gl;
        tr[i] = s * gr;
        ph += kSndTwoPi * f / sr;
    }
    const double pk = snd_peak(tl, tr);
    if (pk < 1e-12) return;
    const double s     = p.gain / pk;
    const size_t start = static_cast<size_t>(c.lead)
                       + static_cast<size_t>(snd_ms_to_frames(p.at_ms, sr) + 0.5);
    const size_t total = c.l.size();
    for (size_t i = 0; i < n && start + i < total; ++i) {
        c.l[start + i] += tl[i] * s;
        c.r[start + i] += tr[i] * s;
    }
}

inline void snd_render_preset(SndCanvas& c, const SndPreset& p) {
    const double octave = p.low ? 0.5 : 1.0;
    for (uint32_t i = 0; i < p.count; ++i) {
        const SndNote& n = p.notes[i];
        const double   f = kSndRootHz * n.pitch * octave;
        snd_partial(c, { .at_ms = n.at_ms, .f_hz = f, .attack_ms = p.low ? 4.0 : 3.0,
                         .decay_ms = kSndDecayMs + kSndDecayPerWeightMs * n.weight,
                         .h2 = p.low ? 0.20 : 0.12, .gain = n.weight, .pan = n.pan });
        if (!p.low) {
            snd_partial(c, { .at_ms = n.at_ms, .f_hz = 2.0 * f, .attack_ms = 2.0, .decay_ms = kSndOctaveDecayMs,
                             .gain = kSndOctaveGain * n.weight, .pan = n.pan });
        }
    }
}

// Four quiet, low-passed early reflections (about -22 dB and below, 6-13 ms):
// enough for a note to sit on a desk in front of the listener instead of
// inside the head on headphones, far too little to read as an effect.
inline void snd_micro_space(SndCanvas& c, double amount) {
    amount = std::clamp(amount, 0.0, 1.5);
    if (amount <= 0.0) return;
    const double sr = c.sr;
    const size_t n  = c.l.size();
    std::vector<double> wl(n), wr(n);
    const double a = 1.0 - std::exp(-kSndTwoPi * 2600.0 / sr);  // absorbent surface
    double yl = 0.0, yr = 0.0;
    for (size_t i = 0; i < n; ++i) {
        yl += a * (c.l[i] - yl);
        yr += a * (c.r[i] - yr);
        wl[i] = yl;
        wr[i] = yr;
    }
    const size_t d_lr = static_cast<size_t>(snd_ms_to_frames(6.1, sr));   // R -> L
    const size_t d_rl = static_cast<size_t>(snd_ms_to_frames(8.7, sr));   // L -> R
    const size_t d_ll = static_cast<size_t>(snd_ms_to_frames(13.3, sr));
    const size_t d_rr = static_cast<size_t>(snd_ms_to_frames(11.2, sr));
    for (size_t i = 0; i < n; ++i) {
        double el = 0.0, er = 0.0;
        if (i >= d_lr) el += 0.080 * wr[i - d_lr];
        if (i >= d_ll) el += 0.040 * wl[i - d_ll];
        if (i >= d_rl) er += 0.072 * wl[i - d_rl];
        if (i >= d_rr) er += 0.044 * wr[i - d_rr];
        c.l[i] += amount * el;
        c.r[i] += amount * er;
    }
}

// Master: micro-space -> warm low-pass -> DC block -> soft limit -> trim -> WAV
inline std::vector<uint8_t> snd_finish_wav(SndCanvas& c, double target_peak, uint32_t sample_rate) {
    const double sr = c.sr;
    const size_t n  = c.l.size();

    snd_micro_space(c, kSndSpace);

    // Warm roll-off + DC block (both causal, so the lead-in stays exactly zero).
    SndSvf tone_l, tone_r;
    tone_l.set(kSndToneLpHz, 0.60, sr);
    tone_r = tone_l;
    const double dc_r = 1.0 - kSndTwoPi * 22.0 / sr;
    double xl1 = 0.0, yl1 = 0.0, xr1 = 0.0, yr1 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        const double xl = tone_l.tick(c.l[i]).lp;
        const double xr = tone_r.tick(c.r[i]).lp;
        yl1 = xl - xl1 + dc_r * yl1;
        yr1 = xr - xr1 + dc_r * yr1;
        xl1 = xl;
        xr1 = xr;
        c.l[i] = yl1;
        c.r[i] = yr1;
    }

    // Soft limiter: scale the peak to the drive level, then tanh.
    const double pre_peak = snd_peak(c.l, c.r);
    if (pre_peak < 1e-9) return {};
    const double drive = std::clamp(kSndSoftLimitDrive, 0.2, 2.5);
    const double pre_g = drive / pre_peak;
    for (size_t i = 0; i < n; ++i) {
        c.l[i] = std::tanh(c.l[i] * pre_g);
        c.r[i] = std::tanh(c.r[i] * pre_g);
    }

    // Trim where the decay has fallen below -48 dB of peak, then fade to zero.
    const double thr = std::tanh(drive) * kSndTrimRatio;
    size_t last = c.lead;
    for (size_t i = n; i-- > c.lead;) {
        if (std::abs(c.l[i]) > thr || std::abs(c.r[i]) > thr) { last = i; break; }
    }
    const size_t fade     = std::max<size_t>(8u, static_cast<size_t>(snd_ms_to_frames(kSndFadeMs, sr)));
    const size_t min_end  = static_cast<size_t>(c.lead) + static_cast<size_t>(snd_ms_to_frames(kSndMinBodyMs, sr));
    const size_t body_end = std::min(n, std::max(last + 1u + fade, min_end));
    for (size_t i = body_end - fade; i < body_end; ++i) {
        const double u = static_cast<double>(i - (body_end - fade) + 1u) / static_cast<double>(fade);
        const double w = 0.5 * (1.0 + std::cos(kSndPi * u));
        c.l[i] *= w;
        c.r[i] *= w;
    }

    double peak = 0.0;
    for (size_t i = 0; i < body_end; ++i) {
        peak = std::max(peak, std::max(std::abs(c.l[i]), std::abs(c.r[i])));
    }
    if (peak < 1e-9) return {};
    const double norm = std::clamp(target_peak, 800.0, 12000.0) / peak;

    const uint32_t tail_frames  = static_cast<uint32_t>(sr * kSndTailMs / 1000.0);
    const uint32_t total_frames = static_cast<uint32_t>(body_end) + tail_frames;
    const uint32_t data_bytes   = total_frames * 4u;  // 2 channels * 2 bytes/sample
    std::vector<uint8_t> wav(44u + static_cast<size_t>(data_bytes), 0u);

    auto put_u16 = [&](size_t off, uint16_t val) noexcept {
        wav[off + 0] = static_cast<uint8_t>(val & 0xFFu);
        wav[off + 1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
    };
    auto put_u32 = [&](size_t off, uint32_t val) noexcept {
        wav[off + 0] = static_cast<uint8_t>(val & 0xFFu);
        wav[off + 1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
        wav[off + 2] = static_cast<uint8_t>((val >> 16) & 0xFFu);
        wav[off + 3] = static_cast<uint8_t>((val >> 24) & 0xFFu);
    };

    std::memcpy(wav.data() + 0,  "RIFF", 4);
    put_u32(4, 36u + data_bytes);
    std::memcpy(wav.data() + 8,  "WAVE", 4);
    std::memcpy(wav.data() + 12, "fmt ", 4);
    put_u32(16, 16u);
    put_u16(20, 1u);                // WAVE_FORMAT_PCM
    put_u16(22, 2u);                // stereo
    put_u32(24, sample_rate);
    put_u32(28, sample_rate * 4u);  // byte rate
    put_u16(32, 4u);                // block align
    put_u16(34, 16u);               // bits per sample
    std::memcpy(wav.data() + 36, "data", 4);
    put_u32(40, data_bytes);

    for (size_t i = 0; i < body_end; ++i) {  // the tail stays zero-filled
        const double sl = std::clamp(c.l[i] * norm, -32767.0, 32767.0);
        const double sv = std::clamp(c.r[i] * norm, -32767.0, 32767.0);
        const size_t off = 44u + i * 4u;
        put_u16(off + 0u, static_cast<uint16_t>(static_cast<int16_t>(std::lrint(sl))));
        put_u16(off + 2u, static_cast<uint16_t>(static_cast<int16_t>(std::lrint(sv))));
    }
    return wav;
}

} // namespace detail

// False for an out-of-range id and for events muted by default;
// those build no WAV and play nothing.
inline bool turbo_sound_enabled(TurboSoundId id) noexcept {
    const uint32_t i = static_cast<uint32_t>(id);
    return i < sizeof(detail::kSndPresets) / sizeof(detail::kSndPresets[0]) && detail::kSndPresets[i].enabled;
}

// Returns an empty vector when the sound is switched off (see turbo_sound_enabled).
inline std::vector<uint8_t> build_turbo_sound_wav(
    TurboSoundId id,
    uint32_t     sample_rate = 44100u
) noexcept {
    if (!turbo_sound_enabled(id)) return {};
    if (sample_rate < 8000u || sample_rate > 96000u) sample_rate = 44100u;
    try {
        const detail::SndPreset& preset = detail::kSndPresets[static_cast<uint32_t>(id)];
        detail::SndCanvas c(sample_rate);
        detail::snd_render_preset(c, preset);
        return detail::snd_finish_wav(c, preset.peak, sample_rate);
    } catch (...) {
        return {};  // out of memory: stay silent rather than take CSP down
    }
}

namespace detail {

using PlaySoundWFn = BOOL(WINAPI*)(LPCWSTR, HMODULE, DWORD);

inline PlaySoundWFn resolve_play_sound_w() noexcept {
    static PlaySoundWFn s_fn = []() noexcept -> PlaySoundWFn {
        HMODULE hm = GetModuleHandleW(L"winmm.dll");
        if (!hm) hm = LoadLibraryW(L"winmm.dll");
        return hm ? reinterpret_cast<PlaySoundWFn>(GetProcAddress(hm, "PlaySoundW")) : nullptr;
    }();
    return s_fn;
}

struct TurboSoundRuntime {
    std::mutex             mu;
    std::vector<uint8_t>   active_wav;
    std::atomic<uint64_t>  seq{0ULL};
    std::atomic<bool>      ever_played{false};
};

inline TurboSoundRuntime& sound_runtime() noexcept {
    static TurboSoundRuntime s_rt;
    return s_rt;
}

struct SoundDispatchArgs {
    TurboSoundId id;
    uint64_t     seq;
};

inline DWORD WINAPI sound_worker_proc(LPVOID p) {
    auto* a = reinterpret_cast<SoundDispatchArgs*>(p);
    if (!a) return 0;
    const TurboSoundId id  = a->id;
    const uint64_t     seq = a->seq;
    delete a;

    auto& rt = sound_runtime();
    if (rt.seq.load(std::memory_order_acquire) != seq) return 0;

    std::vector<uint8_t> wav = build_turbo_sound_wav(id);
    if (wav.size() <= 44u) return 0;

    PlaySoundWFn fn = resolve_play_sound_w();
    if (!fn) return 0;

    constexpr DWORD kSndSync      = 0x0000u;
    constexpr DWORD kSndAsync     = 0x0001u;
    constexpr DWORD kSndNoDefault = 0x0002u;
    constexpr DWORD kSndMemory    = 0x0004u;

    std::lock_guard<std::mutex> lk(rt.mu);
    if (rt.seq.load(std::memory_order_acquire) != seq) return 0;

    // Synchronously stop any prior async sound before replacing the backing WAV buffer
    if (rt.ever_played.load(std::memory_order_relaxed)) {
        fn(nullptr, nullptr, 0u);
    }
    rt.active_wav = std::move(wav);
    rt.ever_played.store(true, std::memory_order_release);
    const BOOL ok = fn(reinterpret_cast<LPCWSTR>(rt.active_wav.data()), nullptr,
                       kSndMemory | kSndAsync | kSndNoDefault);
    if (!ok) {
        fn(reinterpret_cast<LPCWSTR>(rt.active_wav.data()), nullptr,
           kSndMemory | kSndSync | kSndNoDefault);
    }
    return 0;
}

} // namespace detail

inline void play_turbo_sound_async(TurboSoundId id) noexcept {
    // A switched-off sound does nothing at all: it must not bump the sequence
    // number, or it would cancel an audible sound that was just queued.
    if (!turbo_sound_enabled(id)) return;
    auto& rt = detail::sound_runtime();
    const uint64_t my_seq = rt.seq.fetch_add(1ULL, std::memory_order_acq_rel) + 1ULL;
    auto* a = new (std::nothrow) detail::SoundDispatchArgs{ id, my_seq };
    if (!a) return;
    if (!QueueUserWorkItem(&detail::sound_worker_proc, a, WT_EXECUTEDEFAULT)) {
        HANDLE h = CreateThread(nullptr, 0, &detail::sound_worker_proc, a, 0, nullptr);
        if (h) CloseHandle(h);
        else delete a;
    }
}

inline void stop_turbo_sounds_on_unload() noexcept {
    auto& rt = detail::sound_runtime();
    rt.seq.fetch_add(1ULL, std::memory_order_acq_rel);
    if (!rt.ever_played.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(rt.mu);
    if (auto fn = detail::resolve_play_sound_w()) {
        fn(nullptr, nullptr, 0u);
    }
    rt.active_wav.clear();
}

} // namespace csp_turbo
