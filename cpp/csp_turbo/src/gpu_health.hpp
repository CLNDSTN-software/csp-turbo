#pragma once

// ============================================================================
// CSP-Turbo GPU rendering switch and health verdict.
//
//   gpu_rendering=1  GPU engines may draw (Engine 72, 81c, 82, 83 and the OpenGL driver tweaks 32, 32b, 38)
//   gpu_rendering=0  every one of them is off and the CPU engines draw everything
//
// GpuHealth is the second input: when this PC's graphics driver keeps failing, the engines report it here and the
// session switches itself to the CPU. Both inputs meet in gpu_rendering_allowed(), so no engine decides alone and
// the user's own per-engine choices are never overwritten.
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "config_and_stats.hpp"

namespace csp_turbo {

enum class GpuFault : uint32_t {
    None            = 0,
    DeviceLost      = 1,  // the driver reset or removed the device
    DeviceCreate    = 2,  // no device could be created
    EngineCrash     = 3,  // an exception inside a GPU engine
    WrongPixels     = 4,  // the self-check drew something else than the CPU reference
    SoftwareAdapter = 5,  // Windows only offers its software renderer (no usable GPU, remote session)
    PresentFailed   = 6,  // a finished frame could not be put on the screen
};
inline constexpr uint32_t kGpuFaultKinds = 7u;

inline constexpr const char* gpu_fault_name(GpuFault f) noexcept {
    switch (f) {
        case GpuFault::DeviceLost:      return "device-lost";
        case GpuFault::DeviceCreate:    return "device-create";
        case GpuFault::EngineCrash:     return "engine-crash";
        case GpuFault::WrongPixels:     return "wrong-pixels";
        case GpuFault::SoftwareAdapter: return "software-adapter";
        case GpuFault::PresentFailed:   return "present-failed";
        default:                        return "none";
    }
}

// Panel wording for "why did this switch by itself". Plain sentences, no codes.
inline constexpr const wchar_t* gpu_fault_user_text(GpuFault f) noexcept {
    switch (f) {
        case GpuFault::DeviceLost:      return L"Using the CPU for now: the graphics driver kept restarting. Click GPU to try again.";
        case GpuFault::DeviceCreate:    return L"Using the CPU for now: the graphics card could not be started. Click GPU to try again.";
        case GpuFault::EngineCrash:     return L"Using the CPU for now: GPU drawing ran into an error. Click GPU to try again.";
        case GpuFault::WrongPixels:     return L"Using the CPU for now: this graphics card drew wrong colors in a test. Click GPU to try again.";
        case GpuFault::PresentFailed:   return L"Using the CPU for now: GPU drawing could not reach the screen. Click GPU to try again.";
        case GpuFault::SoftwareAdapter: return L"Using the CPU for now: Windows reports no graphics card to draw with. Click GPU to try again.";
        default:                        return L"";
    }
}

class GpuHealth {
public:
    using LatchFn = void (*)(GpuFault) noexcept;
    static constexpr uint32_t kMaxTracked  = 16u;
    static constexpr uint64_t kSameEventMs = 3000ULL;

    static GpuHealth& get() noexcept { static GpuHealth inst; return inst; }

    void configure(bool auto_fallback, uint32_t max_faults, uint32_t window_ms) noexcept {
        auto_fallback_.store(auto_fallback, std::memory_order_relaxed);
        max_faults_.store(std::clamp<uint32_t>(max_faults, 1u, kMaxTracked), std::memory_order_relaxed);
        window_ms_.store(std::max<uint32_t>(window_ms, 1000u), std::memory_order_relaxed);
    }
    void set_latch_fn(LatchFn fn) noexcept { latch_fn_.store(fn, std::memory_order_release); }

    // Any thread. Returns true when this report switched the session to the CPU.
    // Wrong pixels, a software renderer and a crash inside an engine switch at once (the crash shield turns that engine
    // off anyway, and this way the panel says so). The rest need max_faults reports inside the window, so one driver
    // update or one sleep/resume never costs the GPU path.
    bool note(GpuFault f, uint64_t now_ms) noexcept {
        const uint32_t k = static_cast<uint32_t>(f);
        if (k == 0u || k >= kGpuFaultKinds) return false;
        counts_[k].fetch_add(1u, std::memory_order_relaxed);
        if (!auto_fallback_.load(std::memory_order_relaxed)) return false;
        bool trip = (f == GpuFault::WrongPixels || f == GpuFault::SoftwareAdapter || f == GpuFault::EngineCrash);
        if (!trip) {
            const uint32_t need = max_faults_.load(std::memory_order_relaxed);
            const uint64_t win  = window_ms_.load(std::memory_order_relaxed);
            AcquireSRWLockExclusive(&lock_);
            // One driver reset hits every device we own: reports a few seconds apart are one event.
            if (n_ != 0u && now_ms >= at_[n_ - 1u] && now_ms - at_[n_ - 1u] < kSameEventMs) {
                ReleaseSRWLockExclusive(&lock_);
                return false;
            }
            if (n_ < kMaxTracked) {
                at_[n_++] = now_ms;
            } else {
                for (uint32_t i = 1u; i < kMaxTracked; ++i) at_[i - 1u] = at_[i];
                at_[kMaxTracked - 1u] = now_ms;
            }
            uint32_t in_window = 0u;
            for (uint32_t i = 0u; i < n_; ++i) {
                if (at_[i] <= now_ms && now_ms - at_[i] <= win) ++in_window;
            }
            ReleaseSRWLockExclusive(&lock_);
            trip = (in_window >= need);
        }
        if (!trip) return false;
        uint32_t expected = 0u;
        if (!reason_.compare_exchange_strong(expected, k, std::memory_order_acq_rel)) return false;
        latches_.fetch_add(1u, std::memory_order_relaxed);
        if (LatchFn fn = latch_fn_.load(std::memory_order_acquire)) fn(f);
        return true;
    }

    bool     cpu_forced() const noexcept { return reason_.load(std::memory_order_acquire) != 0u; }
    GpuFault reason() const noexcept { return static_cast<GpuFault>(reason_.load(std::memory_order_acquire)); }
    uint32_t count(GpuFault f) const noexcept {
        const uint32_t k = static_cast<uint32_t>(f);
        return (k < kGpuFaultKinds) ? counts_[k].load(std::memory_order_relaxed) : 0u;
    }
    uint32_t latches() const noexcept { return latches_.load(std::memory_order_relaxed); }

    // The user picked GPU again: forget the verdict and start counting afresh.
    void retry() noexcept {
        AcquireSRWLockExclusive(&lock_);
        n_ = 0u;
        ReleaseSRWLockExclusive(&lock_);
        reason_.store(0u, std::memory_order_release);
        retry_gen_.fetch_add(1u, std::memory_order_acq_rel);
    }
    // Bumped by retry(): engines that shut themselves off for good compare it and give the GPU one more try.
    uint32_t retry_gen() const noexcept { return retry_gen_.load(std::memory_order_acquire); }

private:
    std::atomic<bool>     auto_fallback_{true};
    std::atomic<uint32_t> max_faults_{3u};
    std::atomic<uint32_t> window_ms_{600000u};
    std::atomic<uint32_t> reason_{0u};
    std::atomic<uint32_t> latches_{0u};
    std::atomic<uint32_t> retry_gen_{0u};
    std::atomic<uint32_t> counts_[kGpuFaultKinds]{};
    std::atomic<LatchFn>  latch_fn_{nullptr};
    SRWLOCK               lock_ = SRWLOCK_INIT;
    uint32_t              n_ = 0u;
    uint64_t              at_[kMaxTracked]{};
};

// The one gate every GPU engine asks. The per-engine keys stay as the user left them.
inline bool gpu_rendering_allowed(const TurboConfigExt& e) noexcept {
    return e.gpu_rendering != 0 && !GpuHealth::get().cpu_forced();
}
inline bool gpu_playback_wanted(const TurboConfigExt& e) noexcept { return e.exp_gpu_playback && gpu_rendering_allowed(e); }
inline bool gpu_timeline_wanted(const TurboConfigExt& e) noexcept { return e.exp_gpu_timeline && gpu_rendering_allowed(e); }
inline bool gpu_resample_wanted(const TurboConfigExt& e) noexcept { return e.exp_gpu_bicubic_resample && gpu_rendering_allowed(e); }
inline bool gpu_viewport_flip_wanted(const TurboConfigExt& e) noexcept { return e.exp_viewport_d3d11_flip && gpu_rendering_allowed(e); }

} // namespace csp_turbo
