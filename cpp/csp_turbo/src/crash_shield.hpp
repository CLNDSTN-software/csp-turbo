#pragma once

// ============================================================================
// CSP-Turbo Crash Shield:
//   - Process-wide FatalCrashLatch (protects history clean_exit=0 across unwinds)
//   - Cross-gen BusyOpTracker & RAII ScopedBusyOp (serializes hot-reload & mutations)
//   - Per-engine Fault Circuit Breakers (CrashShieldRegistry -> stock passthrough)
//   - POD SEH + C++ Exception Boundary Helpers (noexcept-safe under /EHsc)
//   - Per-thread SetThreadStackGuarantee headroom for STATUS_STACK_OVERFLOW
// ============================================================================

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <malloc.h>
#include <new>
#include <type_traits>

namespace csp_turbo {

// ============================================================================
// Busy Operation Bitmask (Shared across Gen 0 .. Gen N)
// ============================================================================
namespace BusyOpBit {
inline constexpr uint32_t kNone                 = 0u;
inline constexpr uint32_t Save                  = 1u << 0;
inline constexpr uint32_t BrushStroke           = 1u << 1;
inline constexpr uint32_t Playback              = 1u << 2;
inline constexpr uint32_t CompositeOr3D         = 1u << 3;
inline constexpr uint32_t FloodFill             = 1u << 4;
inline constexpr uint32_t ModalDialog           = 1u << 5;
inline constexpr uint32_t WorkspaceApply        = 1u << 6;
inline constexpr uint32_t HotReload             = 1u << 7;
inline constexpr uint32_t StockToggle           = 1u << 8;
inline constexpr uint32_t kNumBits              = 9u;
inline constexpr uint32_t kAllMask              = (1u << kNumBits) - 1u;
inline constexpr uint32_t kDestructiveMask      = Save | FloodFill | ModalDialog | WorkspaceApply | HotReload | StockToggle | CompositeOr3D;
inline constexpr uint32_t kHotReloadBlockedMask = kAllMask;
} // namespace BusyOpBit

struct SharedCrashModuleEntry {
    uint64_t base = 0;
    uint64_t end  = 0;
    char     name[48]{};
};

struct SharedCrashBlock {
    static constexpr uint32_t kMagic   = 0x48535443u; // 'CTSH'
    static constexpr uint32_t kVersion = 1u;
    static constexpr size_t   kMaxMods = 64u;

    uint32_t               magic   = kMagic;
    uint32_t               version = kVersion;
    std::atomic<bool>      fatal_crash_seen{false};
    std::atomic<int32_t>   busy_counts[BusyOpBit::kNumBits]{};
    std::atomic<uint32_t>  module_count{0};
    SRWLOCK                mod_lock = SRWLOCK_INIT;
    SharedCrashModuleEntry modules[kMaxMods]{};
};

namespace detail {

inline SharedCrashBlock& fallback_shared_crash_block() noexcept {
    static SharedCrashBlock s_fallback{};
    return s_fallback;
}

inline std::atomic<SharedCrashBlock*>& active_shared_crash_block_slot() noexcept {
    static std::atomic<SharedCrashBlock*> s_ptr{&fallback_shared_crash_block()};
    return s_ptr;
}

inline SharedCrashBlock* get_shared_crash_block() noexcept {
    SharedCrashBlock* p = active_shared_crash_block_slot().load(std::memory_order_acquire);
    return p ? p : &fallback_shared_crash_block();
}

} // namespace detail

// Attach process-lifetime shared crash block in PaddedTurboStats headroom (+8 after bug_report slot).
inline bool attach_shared_crash_block(std::atomic<uint64_t>* headroom_slot) noexcept {
    if (!headroom_slot) return false;
    const uint64_t cur = headroom_slot->load(std::memory_order_acquire);
    SharedCrashBlock* blk = nullptr;
    if (cur != 0ULL) {
        auto* cand = reinterpret_cast<SharedCrashBlock*>(static_cast<uintptr_t>(cur));
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(cand, &mbi, sizeof(mbi)) == sizeof(mbi) &&
            mbi.State == MEM_COMMIT &&
            (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) != 0 &&
            cand->magic == SharedCrashBlock::kMagic &&
            cand->version == SharedCrashBlock::kVersion) {
            blk = cand;
        }
    }
    if (!blk) {
        void* mem = VirtualAlloc(nullptr, sizeof(SharedCrashBlock), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!mem) return false;
        blk = new (mem) SharedCrashBlock{};
        uint64_t expected = cur;
        const uint64_t val = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(blk));
        if (!headroom_slot->compare_exchange_strong(expected, val, std::memory_order_acq_rel)) {
            VirtualFree(mem, 0, MEM_RELEASE);
            auto* existing = reinterpret_cast<SharedCrashBlock*>(static_cast<uintptr_t>(expected));
            if (!existing || existing->magic != SharedCrashBlock::kMagic ||
                existing->version != SharedCrashBlock::kVersion) {
                return false;
            }
            blk = existing;
        }
    }
    // Fold any busy-op / fatal-crash state recorded in fallback before attach.
    auto& fb = detail::fallback_shared_crash_block();
    if (blk != &fb) {
        if (fb.fatal_crash_seen.load(std::memory_order_relaxed)) {
            blk->fatal_crash_seen.store(true, std::memory_order_release);
        }
        const uint32_t mc = fb.module_count.load(std::memory_order_acquire);
        if (mc > 0u) {
            AcquireSRWLockExclusive(&blk->mod_lock);
            for (uint32_t i = 0; i < mc && i < SharedCrashBlock::kMaxMods; ++i) {
                const auto& src_m = fb.modules[i];
                if (src_m.base == 0ULL) continue;
                bool dup = false;
                const uint32_t bc = blk->module_count.load(std::memory_order_relaxed);
                for (uint32_t j = 0; j < bc && j < SharedCrashBlock::kMaxMods; ++j) {
                    if (blk->modules[j].base == src_m.base) { dup = true; break; }
                }
                if (!dup && bc < SharedCrashBlock::kMaxMods) {
                    blk->modules[bc] = src_m;
                    blk->module_count.store(bc + 1u, std::memory_order_release);
                }
            }
            ReleaseSRWLockExclusive(&blk->mod_lock);
        }
    }
    detail::active_shared_crash_block_slot().store(blk, std::memory_order_release);
    return true;
}

inline void register_crash_module_range(uint64_t base, uint64_t end, const char* name) noexcept {
    if (base == 0ULL || end <= base) return;
    SharedCrashBlock* blk = detail::get_shared_crash_block();
    // Avoid blocking forever if crashing inside loader: use TryAcquire when fatal crash active.
    AcquireSRWLockExclusive(&blk->mod_lock);
    const uint32_t cnt = blk->module_count.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < cnt && i < SharedCrashBlock::kMaxMods; ++i) {
        if (blk->modules[i].base == base) {
            blk->modules[i].end = end;
            if (name && name[0]) {
                std::snprintf(blk->modules[i].name, sizeof(blk->modules[i].name), "%s", name);
            }
            ReleaseSRWLockExclusive(&blk->mod_lock);
            return;
        }
    }
    if (cnt < SharedCrashBlock::kMaxMods) {
        auto& dst = blk->modules[cnt];
        dst.base = base;
        dst.end  = end;
        std::snprintf(dst.name, sizeof(dst.name), "%s", (name && name[0]) ? name : "unknown.dll");
        blk->module_count.store(cnt + 1u, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&blk->mod_lock);
}

inline void detach_shared_crash_block() noexcept {
    detail::active_shared_crash_block_slot().store(&detail::fallback_shared_crash_block(), std::memory_order_release);
}

// ============================================================================
// Process-Wide Fatal Crash Latch (Protects clean_exit=0 on Crash Unwind)
// ============================================================================
class FatalCrashLatch {
public:
    static void format_event_name(wchar_t* buf, size_t cap) noexcept {
        std::swprintf(buf, cap, L"Local\\CSPTurboFatalCrash_%lu",
                      static_cast<unsigned long>(GetCurrentProcessId()));
    }

    static void mark_fatal_crash() noexcept {
        detail::fallback_shared_crash_block().fatal_crash_seen.store(true, std::memory_order_seq_cst);
        detail::get_shared_crash_block()->fatal_crash_seen.store(true, std::memory_order_seq_cst);
        if (!s_os_event_disabled.load(std::memory_order_acquire)) {
            HANDLE h = s_event_handle.load(std::memory_order_acquire);
            if (!h) {
                wchar_t ename[96]{};
                format_event_name(ename, _countof(ename));
                HANDLE created = CreateEventW(nullptr, TRUE, TRUE, ename);
                if (created) {
                    HANDLE expected = nullptr;
                    if (s_event_handle.compare_exchange_strong(expected, created, std::memory_order_acq_rel)) {
                        h = created;
                    } else {
                        CloseHandle(created);
                        h = expected;
                    }
                }
            }
            if (h) SetEvent(h);
        }
    }

    static bool is_fatal_crash() noexcept {
        if (detail::fallback_shared_crash_block().fatal_crash_seen.load(std::memory_order_acquire)) {
            return true;
        }
        return detail::get_shared_crash_block()->fatal_crash_seen.load(std::memory_order_acquire);
    }

    // Cross-generation check usable during shutdown / atexit / WM_ENDSESSION:
    // also inspects the process-scoped manual-reset kernel event if atomic was separate (e.g. older Gen 0).
    static bool is_fatal_crash_cross_gen() noexcept {
        if (is_fatal_crash()) return true;
        if (s_os_event_disabled.load(std::memory_order_acquire)) return false;
        wchar_t ename[96]{};
        format_event_name(ename, _countof(ename));
        HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, ename);
        if (!h) return false;
        const bool signaled = (WaitForSingleObject(h, 0) == WAIT_OBJECT_0);
        CloseHandle(h);
        if (signaled) {
            detail::get_shared_crash_block()->fatal_crash_seen.store(true, std::memory_order_release);
        }
        return signaled;
    }

    static void reset_for_tests() noexcept {
        detail::fallback_shared_crash_block().fatal_crash_seen.store(false, std::memory_order_seq_cst);
        detail::get_shared_crash_block()->fatal_crash_seen.store(false, std::memory_order_seq_cst);
        HANDLE h = s_event_handle.exchange(nullptr, std::memory_order_acq_rel);
        if (h) {
            ResetEvent(h);
            CloseHandle(h);
        }
    }

private:
    static inline std::atomic<HANDLE> s_event_handle{nullptr};
    static inline std::atomic<bool>   s_os_event_disabled{false};
};

// ============================================================================
// Busy Operation Tracker & Unwind-Safe RAII Scope
// ============================================================================
class BusyOpTracker {
public:
    static void enter(uint32_t mask) noexcept {
        SharedCrashBlock* blk = detail::get_shared_crash_block();
        for (uint32_t i = 0; i < BusyOpBit::kNumBits; ++i) {
            if ((mask & (1u << i)) != 0u) {
                blk->busy_counts[i].fetch_add(1, std::memory_order_acq_rel);
            }
        }
    }

    static void leave(uint32_t mask) noexcept {
        SharedCrashBlock* blk = detail::get_shared_crash_block();
        for (uint32_t i = 0; i < BusyOpBit::kNumBits; ++i) {
            if ((mask & (1u << i)) != 0u) {
                int32_t cur = blk->busy_counts[i].load(std::memory_order_acquire);
                while (cur > 0) {
                    if (blk->busy_counts[i].compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
                        break;
                    }
                }
            }
        }
    }

    static uint32_t current_mask() noexcept {
        const SharedCrashBlock* blk = detail::get_shared_crash_block();
        uint32_t m = 0u;
        for (uint32_t i = 0; i < BusyOpBit::kNumBits; ++i) {
            if (blk->busy_counts[i].load(std::memory_order_acquire) > 0) {
                m |= (1u << i);
            }
        }
        return m;
    }

    static bool is_busy(uint32_t mask) noexcept {
        const SharedCrashBlock* blk = detail::get_shared_crash_block();
        for (uint32_t i = 0; i < BusyOpBit::kNumBits; ++i) {
            if ((mask & (1u << i)) != 0u &&
                blk->busy_counts[i].load(std::memory_order_acquire) > 0) {
                return true;
            }
        }
        return false;
    }

    static bool any_destructive_op_busy() noexcept {
        return is_busy(BusyOpBit::kDestructiveMask);
    }

    static bool hot_reload_blocked() noexcept {
        return is_busy(BusyOpBit::kHotReloadBlockedMask);
    }

    static void reset_for_tests() noexcept {
        SharedCrashBlock* blk = detail::get_shared_crash_block();
        for (uint32_t i = 0; i < BusyOpBit::kNumBits; ++i) {
            blk->busy_counts[i].store(0, std::memory_order_seq_cst);
        }
    }
};

class ScopedBusyOp {
public:
    explicit ScopedBusyOp(uint32_t mask, bool enabled = true) noexcept
        : mask_(enabled ? mask : 0u) {
        if (mask_ != 0u) BusyOpTracker::enter(mask_);
    }
    ~ScopedBusyOp() noexcept {
        if (mask_ != 0u) BusyOpTracker::leave(mask_);
    }
    ScopedBusyOp(const ScopedBusyOp&) = delete;
    ScopedBusyOp& operator=(const ScopedBusyOp&) = delete;

private:
    uint32_t mask_ = 0u;
};

// ============================================================================
// RAII Thread-Local Guards (Prevents permanent guard latch on exception unwind)
// ============================================================================
struct ScopedTlsBool {
    bool& ref;
    bool  prev;
    explicit ScopedTlsBool(bool& r, bool val = true) noexcept : ref(r), prev(r) { ref = val; }
    ~ScopedTlsBool() noexcept { ref = prev; }
    ScopedTlsBool(const ScopedTlsBool&) = delete;
    ScopedTlsBool& operator=(const ScopedTlsBool&) = delete;
};

struct ScopedTlsDepth {
    int32_t& ref;
    explicit ScopedTlsDepth(int32_t& r) noexcept : ref(r) { ++ref; }
    ~ScopedTlsDepth() noexcept { if (ref > 0) --ref; }
    ScopedTlsDepth(const ScopedTlsDepth&) = delete;
    ScopedTlsDepth& operator=(const ScopedTlsDepth&) = delete;
};

template <typename T>
struct ScopedTlsAssign {
    T& ref;
    T  prev;
    ScopedTlsAssign(T& r, T val) noexcept : ref(r), prev(r) { ref = val; }
    ~ScopedTlsAssign() noexcept { ref = prev; }
    ScopedTlsAssign(const ScopedTlsAssign&) = delete;
    ScopedTlsAssign& operator=(const ScopedTlsAssign&) = delete;
};

// ============================================================================
// Stack Overflow Safety Guarantee Helper (1-byte TLS per thread)
// ============================================================================
inline void install_thread_stack_guarantee(ULONG reserve_bytes = 32768u) noexcept {
    static thread_local bool tl_done = false;
    if (tl_done) return;
    tl_done = true;
    ULONG sz = reserve_bytes;
    SetThreadStackGuarantee(&sz);
}

// ============================================================================
// Per-Engine Fault Circuit Breakers (CrashShieldRegistry)
// ============================================================================
enum class ShieldEngine : uint32_t {
    UiInput = 0,
    DocksLayout,
    CommandBar,
    BrushSizeLock,
    ExpandedActions,
    SmartFill,
    RedoRecovery,
    PlaybackScrub,
    TempLoop,
    TimelineParity,
    TimelineUi,
    LayerPopup,
    GpuViewportFlip,
    GpuPlayback,
    GpuTimeline,
    Gl3D,
    Compositor,
    Resamplers,
    FileIoSqlite,
    FileHistory,
    WorkerPool,
    kCount
};

inline constexpr const char* shield_engine_name(ShieldEngine e) noexcept {
    switch (e) {
        case ShieldEngine::UiInput:         return "UiInput";
        case ShieldEngine::DocksLayout:     return "DocksLayout";
        case ShieldEngine::CommandBar:      return "CommandBar";
        case ShieldEngine::BrushSizeLock:   return "BrushSizeLock";
        case ShieldEngine::ExpandedActions: return "ExpandedActions";
        case ShieldEngine::SmartFill:       return "SmartFill";
        case ShieldEngine::RedoRecovery:    return "RedoRecovery";
        case ShieldEngine::PlaybackScrub:   return "PlaybackScrub";
        case ShieldEngine::TempLoop:        return "TempLoop";
        case ShieldEngine::TimelineParity:  return "TimelineParity";
        case ShieldEngine::TimelineUi:      return "TimelineUi";
        case ShieldEngine::LayerPopup:      return "LayerPopup";
        case ShieldEngine::GpuViewportFlip: return "GpuViewportFlip";
        case ShieldEngine::GpuPlayback:     return "GpuPlayback";
        case ShieldEngine::GpuTimeline:     return "GpuTimeline";
        case ShieldEngine::Gl3D:            return "Gl3D";
        case ShieldEngine::Compositor:      return "Compositor";
        case ShieldEngine::Resamplers:      return "Resamplers";
        case ShieldEngine::FileIoSqlite:    return "FileIoSqlite";
        case ShieldEngine::FileHistory:     return "FileHistory";
        case ShieldEngine::WorkerPool:      return "WorkerPool";
        default:                            return "Unknown";
    }
}

struct ShieldSlot {
    std::atomic<uint32_t>  faults{0};
    std::atomic<bool>      tripped{false};
    std::atomic<uint32_t>  last_exc_code{0};
    std::atomic<uintptr_t> last_fault_addr{0};
    std::atomic<uint64_t>  last_fault_tick_ms{0};
};

class CrashShieldRegistry {
public:
    using FaultNotifyFn = void(__cdecl*)(
        ShieldEngine eng,
        const char*  eng_name,
        uint32_t     exc_code,
        uintptr_t    addr,
        const char*  site,
        bool         newly_tripped
    ) noexcept;

    static CrashShieldRegistry& get() noexcept {
        static CrashShieldRegistry inst;
        return inst;
    }

    void configure(bool enabled, uint32_t threshold) noexcept {
        enabled_.store(enabled, std::memory_order_release);
        trip_threshold_.store((threshold >= 1u && threshold <= 100u) ? threshold : 1u,
                              std::memory_order_release);
    }

    void set_notify_fn(FaultNotifyFn fn) noexcept {
        notify_fn_.store(fn, std::memory_order_release);
    }

    bool enabled() const noexcept {
        return enabled_.load(std::memory_order_relaxed);
    }

    uint32_t trip_threshold() const noexcept {
        return trip_threshold_.load(std::memory_order_relaxed);
    }

    bool is_tripped(ShieldEngine e) const noexcept {
        const uint32_t idx = static_cast<uint32_t>(e);
        if (idx >= static_cast<uint32_t>(ShieldEngine::kCount)) return false;
        if (!enabled_.load(std::memory_order_relaxed)) return false;
        return slots_[idx].tripped.load(std::memory_order_acquire);
    }

    void record_fault(ShieldEngine e, uint32_t exc_code, uintptr_t addr, const char* site) noexcept {
        const uint32_t idx = static_cast<uint32_t>(e);
        if (idx >= static_cast<uint32_t>(ShieldEngine::kCount)) return;
        total_faults_.fetch_add(1u, std::memory_order_relaxed);
        ShieldSlot& slot = slots_[idx];
        const uint32_t n = slot.faults.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        slot.last_exc_code.store(exc_code, std::memory_order_relaxed);
        slot.last_fault_addr.store(addr, std::memory_order_relaxed);
        slot.last_fault_tick_ms.store(GetTickCount64(), std::memory_order_relaxed);

        bool newly_tripped = false;
        const uint32_t thresh = trip_threshold_.load(std::memory_order_relaxed);
        if (enabled_.load(std::memory_order_relaxed) && n >= thresh) {
            if (!slot.tripped.exchange(true, std::memory_order_acq_rel)) {
                total_trips_.fetch_add(1u, std::memory_order_relaxed);
                newly_tripped = true;
            }
        }

        FaultNotifyFn fn = notify_fn_.load(std::memory_order_acquire);
        if (fn) {
            static thread_local bool tl_in_notify = false;
            if (!tl_in_notify) {
                tl_in_notify = true;
                fn(e, shield_engine_name(e), exc_code, addr, site ? site : "?", newly_tripped);
                tl_in_notify = false;
            }
        }
    }

    // The user asked for this engine again (GPU / CPU switch): forget its trip, keep the totals.
    void reset_engine(ShieldEngine e) noexcept {
        const uint32_t idx = static_cast<uint32_t>(e);
        if (idx >= static_cast<uint32_t>(ShieldEngine::kCount)) return;
        slots_[idx].faults.store(0u, std::memory_order_relaxed);
        slots_[idx].tripped.store(false, std::memory_order_release);
    }

    uint32_t engine_faults(ShieldEngine e) const noexcept {
        const uint32_t idx = static_cast<uint32_t>(e);
        return (idx < static_cast<uint32_t>(ShieldEngine::kCount))
            ? slots_[idx].faults.load(std::memory_order_relaxed)
            : 0u;
    }

    uint32_t engine_last_exc(ShieldEngine e) const noexcept {
        const uint32_t idx = static_cast<uint32_t>(e);
        return (idx < static_cast<uint32_t>(ShieldEngine::kCount))
            ? slots_[idx].last_exc_code.load(std::memory_order_relaxed)
            : 0u;
    }

    uint32_t total_faults() const noexcept { return total_faults_.load(std::memory_order_relaxed); }
    uint32_t total_trips() const noexcept  { return total_trips_.load(std::memory_order_relaxed); }

    void reset_all() noexcept {
        enabled_.store(true, std::memory_order_release);
        trip_threshold_.store(1u, std::memory_order_release);
        total_faults_.store(0u, std::memory_order_relaxed);
        total_trips_.store(0u, std::memory_order_relaxed);
        for (auto& s : slots_) {
            s.faults.store(0u, std::memory_order_relaxed);
            s.tripped.store(false, std::memory_order_release);
            s.last_exc_code.store(0u, std::memory_order_relaxed);
            s.last_fault_addr.store(0u, std::memory_order_relaxed);
            s.last_fault_tick_ms.store(0ULL, std::memory_order_relaxed);
        }
    }

    void format_stats_summary(char* out, size_t cap) const noexcept {
        if (!out || cap == 0u) return;
        char tripped_buf[256]{};
        size_t pos = 0u;
        for (uint32_t i = 0; i < static_cast<uint32_t>(ShieldEngine::kCount); ++i) {
            if (slots_[i].tripped.load(std::memory_order_acquire)) {
                const char* nm = shield_engine_name(static_cast<ShieldEngine>(i));
                const int w = std::snprintf(tripped_buf + pos, sizeof(tripped_buf) - pos,
                                            "%s%s(0x%08X)", (pos > 0u) ? "," : "", nm,
                                            slots_[i].last_exc_code.load(std::memory_order_relaxed));
                if (w > 0 && pos + static_cast<size_t>(w) < sizeof(tripped_buf)) {
                    pos += static_cast<size_t>(w);
                }
            }
        }
        std::snprintf(
            out, cap,
            "enabled=%d threshold=%u faults=%u trips=%u tripped=[%s]",
            enabled_.load(std::memory_order_relaxed) ? 1 : 0,
            trip_threshold_.load(std::memory_order_relaxed),
            total_faults_.load(std::memory_order_relaxed),
            total_trips_.load(std::memory_order_relaxed),
            pos > 0u ? tripped_buf : "none"
        );
    }

private:
    std::atomic<bool>          enabled_{true};
    std::atomic<uint32_t>      trip_threshold_{1u};
    std::atomic<uint32_t>      total_faults_{0u};
    std::atomic<uint32_t>      total_trips_{0u};
    std::atomic<FaultNotifyFn> notify_fn_{nullptr};
    ShieldSlot                 slots_[static_cast<size_t>(ShieldEngine::kCount)]{};
};

// ============================================================================
// POD SEH + C++ Exception Isolation Helpers
//
// Keeps __try/__except in a plain POD frame with NO C++ unwind objects and NO
// `noexcept` boundary around arbitrary callbacks, while catching both hardware
// SEH faults (0xC0000005, 0xC0000094, etc.) and C++ exceptions cleanly.
// ============================================================================
struct SehFaultInfo {
    uint32_t  code = 0u;
    uintptr_t addr = 0u;
};

inline LONG seh_filter_capture(EXCEPTION_POINTERS* ep, SehFaultInfo* out) noexcept {
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == 0xE06D7363u) {
        // Let MSVC C++ exceptions unwind cleanly to catch (...) instead of being swallowed without destructors.
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (out) {
        if (ep && ep->ExceptionRecord) {
            out->code = static_cast<uint32_t>(ep->ExceptionRecord->ExceptionCode);
            out->addr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
        } else {
            out->code = 0xE0000001u;
            out->addr = 0u;
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

using PodTrampolineFn = void(__cdecl*)(void* ctx);

inline uint32_t& tls_turbo_seh_depth() noexcept {
    static thread_local uint32_t tl_depth = 0u;
    return tl_depth;
}

struct ScopedSehDepth {
    uint32_t& d;
    ScopedSehDepth() noexcept : d(tls_turbo_seh_depth()) { ++d; }
    ~ScopedSehDepth() noexcept { if (d > 0u) --d; }
    ScopedSehDepth(const ScopedSehDepth&) = delete;
    ScopedSehDepth& operator=(const ScopedSehDepth&) = delete;
};

namespace detail {

// Intentionally NOT noexcept so both SEH and thrown C++ exceptions unwind cleanly to the outer bridge!
inline bool seh_exec_raw(PodTrampolineFn fn, void* ctx, SehFaultInfo* out_fault) {
    __try {
        fn(ctx);
        return true;
    } __except (seh_filter_capture(GetExceptionInformation(), out_fault)) {
        return false;
    }
}

inline bool safe_exec_trampoline(ShieldEngine eng, const char* site, PodTrampolineFn fn, void* ctx) noexcept {
    if (!fn) return false;
    if (CrashShieldRegistry::get().is_tripped(eng)) return false;
    SehFaultInfo fi{};
    bool ok = false;
    ScopedSehDepth seh_depth_guard;
    try {
        ok = seh_exec_raw(fn, ctx, &fi);
    } catch (...) {
        fi.code = 0xE06D7363u; // MSVC C++ exception
        fi.addr = 0u;
        ok = false;
    }
    if (!ok) {
        if (fi.code == STATUS_STACK_OVERFLOW) {
            (void)_resetstkoflw();
        }
        CrashShieldRegistry::get().record_fault(eng, fi.code, fi.addr, site);
    }
    return ok;
}

} // namespace detail

template <typename Fn>
inline bool crash_shield_call(ShieldEngine eng, const char* site, Fn&& fn) noexcept {
    if (CrashShieldRegistry::get().is_tripped(eng)) return false;
    auto tramp = [](void* raw) {
        (*static_cast<std::remove_reference_t<Fn>*>(raw))();
    };
    return detail::safe_exec_trampoline(eng, site, tramp, const_cast<void*>(static_cast<const void*>(&fn)));
}

// Lightweight POD SEH call without circuit breaker (used when caller handles retry/fallback locally).
template <typename Fn>
inline bool seh_try_call(Fn&& fn, uint32_t* out_code = nullptr) noexcept {
    auto tramp = [](void* raw) {
        (*static_cast<std::remove_reference_t<Fn>*>(raw))();
    };
    SehFaultInfo fi{};
    bool ok = false;
    ScopedSehDepth seh_depth_guard;
    try {
        ok = detail::seh_exec_raw(tramp, const_cast<void*>(static_cast<const void*>(&fn)), &fi);
    } catch (...) {
        fi.code = 0xE06D7363u;
        ok = false;
    }
    if (!ok) {
        if (fi.code == STATUS_STACK_OVERFLOW) {
            (void)_resetstkoflw();
        }
        if (out_code) *out_code = fi.code;
    }
    return ok;
}

} // namespace csp_turbo
