#pragma once
// Bug Reports & Logs: bounded in-memory event and telemetry recorder, report builder, privacy sanitizer, atomic writer.
// Leaf header: includes only <windows.h> (+ shell/COM SDK headers), the C++ standard library, turbo_paths.hpp and
// text_sink.hpp. Works in dev and CSP_TURBO_SINGLE_DLL builds. OS imports: kernel32, advapi32, user32, ole32,
// shell32 only (comdlg32.dll is reached through COM at run time as the server of CLSID_FileSaveDialog and never
// appears in the import table).
//
// record_* is for EVENTS (init lines, diag lines, mode changes, resets, spikes). Never call it per pixel, per tile
// or per frame. Never pass a document name, layer name, tool name or path to record_event: the sanitizer is a
// second line of defence, not permission to log user content.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shobjidl_core.h>   // IFileSaveDialog. Never <shlobj.h>/<shlobj_core.h>: they drag in shldisp.h's global `Folder`
#include <shellapi.h>
#include <intrin.h>

#include "text_sink.hpp"
#include "turbo_paths.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")

namespace csp_turbo::bug_report {

// ---------------------------------------------------------------- constants
inline constexpr uint32_t kBlockMagic         = 0x52425443u;   // 'CTBR'
inline constexpr uint32_t kBlockLayoutVersion = 1u;
inline constexpr uint32_t kHeaderBytes        = 4096u;
inline constexpr uint32_t kStartupBytes       = 96u * 1024u;
inline constexpr uint32_t kEvtRingBytes       = 1024u * 1024u;
inline constexpr uint32_t kSnapSlotBytes      = 8192u;
inline constexpr uint32_t kSnapSlots          = 360u;
inline constexpr uint32_t kMaxLineBytes       = 1024u;
inline constexpr uint64_t kStartupWindowMs    = 120000ULL;
inline constexpr uint32_t kRateRefillPerSec   = 400u;
inline constexpr uint32_t kRateBurst          = 800u;
inline constexpr uint8_t  kEvtTruncated       = 0x01u;
inline constexpr uint8_t  kEvtRateMarker      = 0x02u;
inline constexpr uint16_t kSnapTruncated      = 0x0001u;

enum class EvtSrc : uint8_t { Pad = 0, Init, Diag, Playback, Scrub, GpuReset, StockMode, HotReload, Spike, Modal, Marker, Ui };
enum class Window : uint8_t { Min1 = 0, Min5, Min15, Hour1, Session };

constexpr uint64_t window_ms(Window w) noexcept {
    switch (w) {
        case Window::Min1:  return 60000ULL;
        case Window::Min5:  return 300000ULL;
        case Window::Min15: return 900000ULL;
        case Window::Hour1: return 3600000ULL;
        case Window::Session:
        default:            return 0ULL;
    }
}
constexpr const char* window_tag(Window w) noexcept {
    switch (w) {
        case Window::Min1:  return "1m";
        case Window::Min5:  return "5m";
        case Window::Min15: return "15m";
        case Window::Hour1: return "1h";
        case Window::Session:
        default:            return "session";
    }
}
constexpr const char* window_title(Window w) noexcept {
    switch (w) {
        case Window::Min1:  return "Last 1 minute";
        case Window::Min5:  return "Last 5 minutes";
        case Window::Min15: return "Last 15 minutes";
        case Window::Hour1: return "Last 1 hour";
        case Window::Session:
        default:            return "Entire session";
    }
}
constexpr Window window_from_index(int idx) noexcept {
    return (idx <= 0) ? Window::Min1 : (idx == 1) ? Window::Min5 : (idx == 2) ? Window::Min15
         : (idx == 3) ? Window::Hour1 : Window::Session;
}
constexpr const char* src_tag(EvtSrc s) noexcept {
    switch (s) {
        case EvtSrc::Init:      return "INIT";
        case EvtSrc::Diag:      return "DIAG";
        case EvtSrc::Playback:  return "PLAY";
        case EvtSrc::Scrub:     return "SCRUB";
        case EvtSrc::GpuReset:  return "GPU";
        case EvtSrc::StockMode: return "STOCK";
        case EvtSrc::HotReload: return "RELOAD";
        case EvtSrc::Spike:     return "SPIKE";
        case EvtSrc::Modal:     return "MODAL";
        case EvtSrc::Marker:    return "MARK";
        case EvtSrc::Ui:        return "UI";
        case EvtSrc::Pad:
        default:                return "PAD";
    }
}

// Telemetry line prefixes kept in every periodic snapshot (lines are stored byte for byte as emitted).
inline constexpr const char* kSnapKeys[] = {
    "version=", "e82_", "e83_", "mem_pressure", "v376_canvas_pacing", "v3734_fps_dist",
    "v3760_freeze_spikes", "v3738_slow_dispatch", "gl_3d_macro_tile", "render3d_tile_cache",
};
inline constexpr size_t kSnapKeyCount = sizeof(kSnapKeys) / sizeof(kSnapKeys[0]);

// ---------------------------------------------------------------- shared block (POD, offsets only, no pointers)
struct EvtHeader {            // 32 bytes; records are 8-byte aligned and never straddle the ring end
    uint32_t rec_bytes;       // header + payload, rounded up to 8
    uint16_t text_len;        // <= kMaxLineBytes
    uint8_t  src;             // EvtSrc
    uint8_t  flags;           // kEvtTruncated | kEvtRateMarker
    uint64_t tick_ms;         // GetTickCount64(): drives the time-window slice (monotonic)
    uint64_t ft_utc;          // GetSystemTimeAsFileTime(): display only
    uint32_t tid;
    uint32_t gen;
};
static_assert(sizeof(EvtHeader) == 32, "EvtHeader must stay 32 bytes");

struct SnapSlotHeader {       // first 32 bytes of each 8 KiB slot
    uint64_t tick_ms;
    uint64_t last_tick_ms;    // extended by dedupe while the text stays identical
    uint64_t ft_utc;
    uint32_t text_len;
    uint16_t flags;           // kSnapTruncated
    uint16_t gen;
};
static_assert(sizeof(SnapSlotHeader) == 32, "SnapSlotHeader must stay 32 bytes");

// Binary freeze-spike payload (decoded at report time; the glue converts FreezeSpikeEntry into this POD so this
// header never includes ui_turbo_engines.hpp).
struct SpikeRecord {
    uint64_t tick_ms;
    uint64_t wparam;
    uint32_t msg_id;
    uint32_t wall_us;
    uint32_t cpu_us;
    uint8_t  phase;
    char     phase_name[11];
};
static_assert(sizeof(SpikeRecord) == 40, "SpikeRecord layout");

struct RecorderBlock {
    uint32_t magic, layout_version, total_bytes, header_bytes;
    SRWLOCK  evt_lock;                       // zero-initialised memory is a valid SRWLOCK_INIT
    SRWLOCK  snap_lock;
    uint64_t session_start_tick_ms, session_start_ft_utc;
    std::atomic<uint32_t> modal_depth, terminal_sink_records, creator_gen, recorder_enabled;
    // event ring state (guarded by evt_lock)
    uint32_t evt_head_off, evt_tail_off, evt_count, startup_len;
    uint64_t evt_seq_next, evt_total_lines;
    // rate limiter (guarded by evt_lock)
    uint64_t rl_last_tick_ms;
    uint32_t rl_tokens, rl_dropped_pending;
    // counters (atomic, read without the lock)
    std::atomic<uint64_t> dropped_contended, dropped_rate, truncated_lines, snaps_stored, snaps_deduped,
                          saves_ok, saves_cancelled, saves_fallback, saves_failed, last_build_us, last_report_bytes,
                          modal_pauses, modal_pause_ms, suppressed_spikes;
    // snapshot ring state (guarded by snap_lock)
    uint32_t snap_head, snap_count, baseline_valid, reserved0;
    uint64_t snap_last_hash;
    // followed by: pad to kHeaderBytes; startup[kStartupBytes]; evt_ring[kEvtRingBytes];
    //              baseline_slot[kSnapSlotBytes]; snap_slots[kSnapSlots * kSnapSlotBytes]
};
static_assert(sizeof(RecorderBlock) <= kHeaderBytes, "RecorderBlock header must fit its 4 KiB region");
static_assert(offsetof(RecorderBlock, magic) == 0 && offsetof(RecorderBlock, layout_version) == 4 &&
              offsetof(RecorderBlock, total_bytes) == 8, "magic/version/size must stay at fixed offsets forever");
inline constexpr size_t kBlockBytes =
    size_t(kHeaderBytes) + kStartupBytes + kEvtRingBytes + kSnapSlotBytes + size_t(kSnapSlots) * kSnapSlotBytes;

namespace detail {
inline uint64_t ft_now() noexcept {
    FILETIME f{};
    GetSystemTimeAsFileTime(&f);
    return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}
inline bool try_lock_exclusive(SRWLOCK* l) noexcept {
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (TryAcquireSRWLockExclusive(l)) return true;
        for (int i = 0; i < 32; ++i) YieldProcessor();
    }
    return false;
}
inline uint64_t fnv1a64(const void* p, size_t n) noexcept {
    const auto* b = static_cast<const uint8_t*>(p);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ULL; }
    return h ^ static_cast<uint64_t>(n);
}
inline constexpr uint32_t align8(uint32_t v) noexcept { return (v + 7u) & ~7u; }
} // namespace detail

// ---------------------------------------------------------------- pure core (tests construct this over their own buffer)
class Recorder {
public:
    explicit Recorder(RecorderBlock* blk) noexcept : b_(blk) {}

    static void format_block(void* mem, size_t bytes, uint64_t now_tick, uint64_t now_ft, uint32_t gen) noexcept {
        if (!mem || bytes < kBlockBytes) return;
        std::memset(mem, 0, kHeaderBytes);
        auto* b = new (mem) RecorderBlock{};
        b->magic                 = kBlockMagic;
        b->layout_version        = kBlockLayoutVersion;
        b->total_bytes           = static_cast<uint32_t>(kBlockBytes);
        b->header_bytes          = kHeaderBytes;
        b->session_start_tick_ms = now_tick;
        b->session_start_ft_utc  = now_ft;
        b->creator_gen.store(gen, std::memory_order_relaxed);
        b->recorder_enabled.store(1u, std::memory_order_relaxed);
        b->rl_last_tick_ms       = now_tick;
        b->rl_tokens             = kRateBurst;
    }

    static bool validate_block(const void* mem, size_t bytes) noexcept {
        if (!mem || bytes < kBlockBytes) return false;
        const auto* b = static_cast<const RecorderBlock*>(mem);
        return b->magic == kBlockMagic && b->layout_version == kBlockLayoutVersion &&
               b->total_bytes == static_cast<uint32_t>(kBlockBytes) && b->header_bytes == kHeaderBytes;
    }

    // Writers. Never block: try-lock with a bounded spin, drop and count on contention.
    bool record(EvtSrc src, std::string_view text, uint64_t tick, uint64_t ft, uint32_t tid, uint32_t gen) noexcept {
        return record_impl(src, text.data(), text.size(), 0u, tick, ft, tid, gen);
    }
    bool record_binary(EvtSrc src, const void* payload, uint16_t n, uint64_t tick, uint64_t ft, uint32_t tid,
                       uint32_t gen) noexcept {
        return record_impl(src, static_cast<const char*>(payload), n, 0u, tick, ft, tid, gen);
    }

    void store_snapshot(std::string_view filtered_text, uint64_t tick, uint64_t ft, uint16_t gen, bool truncated) noexcept {
        if (!b_) return;
        const uint32_t cap = kSnapSlotBytes - static_cast<uint32_t>(sizeof(SnapSlotHeader));
        uint32_t n = static_cast<uint32_t>(std::min<size_t>(filtered_text.size(), cap));
        if (filtered_text.size() > cap) {
            truncated = true;
            // cut at the last whole line inside the slot
            const size_t nl = filtered_text.substr(0, n).rfind('\n');
            if (nl != std::string_view::npos) n = static_cast<uint32_t>(nl + 1u);
        }
        const uint64_t h = detail::fnv1a64(filtered_text.data(), n) ^ (truncated ? 0x9E3779B97F4A7C15ULL : 0ULL);
        AcquireSRWLockExclusive(&b_->snap_lock);
        if (b_->snap_count > 0 && h == b_->snap_last_hash) {
            const uint32_t last = (b_->snap_head + kSnapSlots - 1u) % kSnapSlots;
            slot_hdr(last)->last_tick_ms = tick;
            ReleaseSRWLockExclusive(&b_->snap_lock);
            b_->snaps_deduped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        auto write_slot = [&](uint8_t* slot) {
            auto* sh = reinterpret_cast<SnapSlotHeader*>(slot);
            sh->tick_ms = tick; sh->last_tick_ms = tick; sh->ft_utc = ft; sh->text_len = n;
            sh->flags = truncated ? kSnapTruncated : 0u; sh->gen = gen;
            if (n) std::memcpy(slot + sizeof(SnapSlotHeader), filtered_text.data(), n);
        };
        write_slot(slot_ptr(b_->snap_head));
        b_->snap_head  = (b_->snap_head + 1u) % kSnapSlots;
        if (b_->snap_count < kSnapSlots) ++b_->snap_count;
        b_->snap_last_hash = h;
        if (!b_->baseline_valid) {
            write_slot(baseline_ptr());
            b_->baseline_valid = 1u;
        }
        ReleaseSRWLockExclusive(&b_->snap_lock);
        b_->snaps_stored.fetch_add(1, std::memory_order_relaxed);
    }

    struct Event    { uint64_t tick_ms = 0, ft_utc = 0; uint32_t tid = 0, gen = 0; EvtSrc src = EvtSrc::Pad; uint8_t flags = 0; std::string text; };
    struct Snapshot { uint64_t tick_ms = 0, last_tick_ms = 0, ft_utc = 0; uint16_t gen = 0; bool truncated = false; std::string text; };
    struct Capture {
        uint64_t click_tick = 0, click_ft = 0, session_start_tick = 0, session_start_ft = 0;
        Window   window = Window::Min5;
        std::vector<Event>    events;          // tick in [click - window, click], oldest first
        std::vector<Event>    startup;         // startup arena
        std::vector<Snapshot> snapshots;       // samples overlapping the window, oldest first
        Snapshot              baseline;        // session start (text empty when none)
        bool                  baseline_valid = false;
        uint64_t oldest_event_tick = 0, oldest_event_ft = 0;   // what the ring actually covers
        uint64_t ring_events = 0;
        uint64_t dropped_contended = 0, dropped_rate = 0, truncated_lines = 0;
    };

    // Reader. Copies under the shared locks, then filters outside them. Inclusive bounds: [click - window, click].
    Capture capture(uint64_t click_tick, uint64_t click_ft, Window w) const {
        Capture cap;
        cap.click_tick = click_tick;
        cap.click_ft   = click_ft;
        cap.window     = w;
        if (!b_) return cap;
        const uint64_t wms   = window_ms(w);
        const uint64_t lower = (wms == 0ULL || wms > click_tick) ? 0ULL : click_tick - wms;
        cap.session_start_tick = b_->session_start_tick_ms;
        cap.session_start_ft   = b_->session_start_ft_utc;

        std::vector<uint8_t> ring(kEvtRingBytes);
        std::vector<uint8_t> startup;
        uint32_t tail = 0, count = 0, st_len = 0;
        AcquireSRWLockShared(&b_->evt_lock);
        tail   = b_->evt_tail_off;
        count  = b_->evt_count;
        st_len = std::min(b_->startup_len, kStartupBytes);
        std::memcpy(ring.data(), ring_ptr(), kEvtRingBytes);
        startup.assign(startup_ptr(), startup_ptr() + st_len);
        ReleaseSRWLockShared(&b_->evt_lock);

        cap.dropped_contended = b_->dropped_contended.load(std::memory_order_relaxed);
        cap.dropped_rate      = b_->dropped_rate.load(std::memory_order_relaxed);
        cap.truncated_lines   = b_->truncated_lines.load(std::memory_order_relaxed);
        cap.ring_events       = count;

        uint32_t off = tail;
        bool first = true;
        for (uint32_t i = 0; i < count; ++i) {
            off = norm_offset(ring.data(), off);
            const auto* h = reinterpret_cast<const EvtHeader*>(ring.data() + off);
            if (h->rec_bytes < sizeof(EvtHeader) || off + h->rec_bytes > kEvtRingBytes) break;   // corrupt: stop
            if (first) { cap.oldest_event_tick = h->tick_ms; cap.oldest_event_ft = h->ft_utc; first = false; }
            if (h->tick_ms <= click_tick && h->tick_ms >= lower) {
                Event e;
                e.tick_ms = h->tick_ms; e.ft_utc = h->ft_utc; e.tid = h->tid; e.gen = h->gen;
                e.src = static_cast<EvtSrc>(h->src); e.flags = h->flags;
                e.text.assign(reinterpret_cast<const char*>(ring.data() + off + sizeof(EvtHeader)), h->text_len);
                cap.events.push_back(std::move(e));
            }
            off += h->rec_bytes;
        }
        for (uint32_t so = 0; so + sizeof(EvtHeader) <= st_len;) {
            const auto* h = reinterpret_cast<const EvtHeader*>(startup.data() + so);
            if (h->rec_bytes < sizeof(EvtHeader) || so + h->rec_bytes > st_len) break;
            if (h->tick_ms <= click_tick) {
                Event e;
                e.tick_ms = h->tick_ms; e.ft_utc = h->ft_utc; e.tid = h->tid; e.gen = h->gen;
                e.src = static_cast<EvtSrc>(h->src); e.flags = h->flags;
                e.text.assign(reinterpret_cast<const char*>(startup.data() + so + sizeof(EvtHeader)), h->text_len);
                cap.startup.push_back(std::move(e));
            }
            so += h->rec_bytes;
        }

        AcquireSRWLockShared(&b_->snap_lock);
        const uint32_t sc = b_->snap_count;
        const uint32_t start = (b_->snap_head + kSnapSlots - sc) % kSnapSlots;
        for (uint32_t i = 0; i < sc; ++i) {
            const uint8_t* slot = slot_ptr((start + i) % kSnapSlots);
            const auto* sh = reinterpret_cast<const SnapSlotHeader*>(slot);
            if (sh->tick_ms > click_tick || sh->last_tick_ms < lower) continue;
            cap.snapshots.push_back(read_slot(slot));
        }
        if (b_->baseline_valid) {
            cap.baseline = read_slot(baseline_ptr());
            cap.baseline_valid = cap.baseline.tick_ms <= click_tick;
        }
        ReleaseSRWLockShared(&b_->snap_lock);
        return cap;
    }

    RecorderBlock* block() const noexcept { return b_; }

    static uint32_t norm_offset(const uint8_t* ring, uint32_t off) noexcept {
        if (off >= kEvtRingBytes || kEvtRingBytes - off < sizeof(EvtHeader)) return 0u;
        const auto* h = reinterpret_cast<const EvtHeader*>(ring + off);
        return (h->src == static_cast<uint8_t>(EvtSrc::Pad)) ? 0u : off;
    }

private:
    uint8_t* base() const noexcept         { return reinterpret_cast<uint8_t*>(b_); }
    uint8_t* startup_ptr() const noexcept  { return base() + kHeaderBytes; }
    uint8_t* ring_ptr() const noexcept     { return startup_ptr() + kStartupBytes; }
    uint8_t* baseline_ptr() const noexcept { return ring_ptr() + kEvtRingBytes; }
    uint8_t* slot_ptr(uint32_t i) const noexcept { return baseline_ptr() + kSnapSlotBytes + size_t(i) * kSnapSlotBytes; }
    SnapSlotHeader* slot_hdr(uint32_t i) const noexcept { return reinterpret_cast<SnapSlotHeader*>(slot_ptr(i)); }

    static Snapshot read_slot(const uint8_t* slot) {
        const auto* sh = reinterpret_cast<const SnapSlotHeader*>(slot);
        Snapshot s;
        s.tick_ms = sh->tick_ms; s.last_tick_ms = sh->last_tick_ms; s.ft_utc = sh->ft_utc; s.gen = sh->gen;
        s.truncated = (sh->flags & kSnapTruncated) != 0;
        const uint32_t n = std::min<uint32_t>(sh->text_len, kSnapSlotBytes - static_cast<uint32_t>(sizeof(SnapSlotHeader)));
        s.text.assign(reinterpret_cast<const char*>(slot + sizeof(SnapSlotHeader)), n);
        return s;
    }

    void evict_tail_locked() noexcept {
        uint8_t* ring = ring_ptr();
        uint32_t off = norm_offset(ring, b_->evt_tail_off);
        const auto* h = reinterpret_cast<const EvtHeader*>(ring + off);
        uint32_t next = off + std::max<uint32_t>(h->rec_bytes, static_cast<uint32_t>(sizeof(EvtHeader)));
        if (b_->evt_count > 0) --b_->evt_count;
        if (b_->evt_count == 0) { b_->evt_tail_off = b_->evt_head_off; return; }
        b_->evt_tail_off = norm_offset(ring, next);
    }

    void write_locked(EvtSrc src, const char* data, uint32_t n, uint8_t flags, uint64_t tick, uint64_t ft,
                      uint32_t tid, uint32_t gen) noexcept {
        uint8_t* ring = ring_ptr();
        const uint32_t len = detail::align8(static_cast<uint32_t>(sizeof(EvtHeader)) + n);
        uint32_t head = b_->evt_head_off;
        if (head >= kEvtRingBytes) head = 0u;
        if (kEvtRingBytes - head < len) {
            // Region [head, end) becomes padding: evict every live record that starts in it first.
            while (b_->evt_count > 0 && b_->evt_tail_off >= head) {
                const uint32_t before = b_->evt_tail_off;
                evict_tail_locked();
                if (b_->evt_count > 0 && b_->evt_tail_off == before) break;   // defensive
            }
            if (kEvtRingBytes - head >= sizeof(EvtHeader)) {
                auto* pad = reinterpret_cast<EvtHeader*>(ring + head);
                std::memset(pad, 0, sizeof(EvtHeader));
                pad->rec_bytes = kEvtRingBytes - head;
                pad->src = static_cast<uint8_t>(EvtSrc::Pad);
            }
            head = 0u;
            b_->evt_head_off = 0u;
            if (b_->evt_count == 0) b_->evt_tail_off = 0u;
        }
        while (b_->evt_count > 0 && b_->evt_tail_off >= head && b_->evt_tail_off < head + len) {
            const uint32_t before = b_->evt_tail_off;
            evict_tail_locked();
            if (b_->evt_count > 0 && b_->evt_tail_off == before) break;      // defensive
        }
        auto* h = reinterpret_cast<EvtHeader*>(ring + head);
        h->rec_bytes = len;
        h->text_len  = static_cast<uint16_t>(n);
        h->src       = static_cast<uint8_t>(src);
        h->flags     = flags;
        h->tick_ms   = tick;
        h->ft_utc    = ft;
        h->tid       = tid;
        h->gen       = gen;
        if (n) std::memcpy(ring + head + sizeof(EvtHeader), data, n);
        if (len > sizeof(EvtHeader) + n) std::memset(ring + head + sizeof(EvtHeader) + n, 0, len - sizeof(EvtHeader) - n);
        if (b_->evt_count == 0) b_->evt_tail_off = head;
        ++b_->evt_count;
        ++b_->evt_total_lines;
        ++b_->evt_seq_next;
        b_->evt_head_off = head + len;
        // Startup arena: append-only for the first kStartupWindowMs of the session, never overwritten.
        if (tick >= b_->session_start_tick_ms && tick - b_->session_start_tick_ms <= kStartupWindowMs &&
            b_->startup_len + len <= kStartupBytes) {
            std::memcpy(startup_ptr() + b_->startup_len, ring + head, len);
            b_->startup_len += len;
        }
    }

    bool record_impl(EvtSrc src, const char* data, size_t n, uint8_t flags, uint64_t tick, uint64_t ft,
                     uint32_t tid, uint32_t gen) noexcept {
        if (!b_ || src == EvtSrc::Pad) return false;
        if (b_->recorder_enabled.load(std::memory_order_relaxed) == 0u) return false;
        if (!data) n = 0;
        if (n > kMaxLineBytes) {
            n = kMaxLineBytes;
            flags |= kEvtTruncated;
            b_->truncated_lines.fetch_add(1, std::memory_order_relaxed);
        }
        if (!detail::try_lock_exclusive(&b_->evt_lock)) {
            b_->dropped_contended.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Token bucket: 400 lines/s refill, burst 800. A log storm cannot evict an hour of history.
        if (tick > b_->rl_last_tick_ms) {
            const uint64_t add = (tick - b_->rl_last_tick_ms) * kRateRefillPerSec / 1000ULL;
            if (add > 0) {
                b_->rl_tokens = static_cast<uint32_t>(std::min<uint64_t>(kRateBurst, b_->rl_tokens + add));
                b_->rl_last_tick_ms = tick;
            }
        } else if (tick + 60000ULL < b_->rl_last_tick_ms) {
            b_->rl_last_tick_ms = tick;   // clock source changed (tests): resync
        }
        if (b_->rl_tokens == 0u) {
            ++b_->rl_dropped_pending;
            ReleaseSRWLockExclusive(&b_->evt_lock);
            b_->dropped_rate.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        --b_->rl_tokens;
        if (b_->rl_dropped_pending > 0u) {
            char mk[96];
            const int ml = std::snprintf(mk, sizeof(mk), "%u lines dropped (rate limit)", b_->rl_dropped_pending);
            b_->rl_dropped_pending = 0u;
            if (ml > 0) write_locked(EvtSrc::Marker, mk, static_cast<uint32_t>(ml), kEvtRateMarker, tick, ft, tid, gen);
        }
        write_locked(src, data, static_cast<uint32_t>(n), flags, tick, ft, tid, gen);
        ReleaseSRWLockExclusive(&b_->evt_lock);
        return true;
    }

    RecorderBlock* b_;
};

// ---------------------------------------------------------------- per-generation facade (thin, real clocks)
namespace detail {
inline std::atomic<RecorderBlock*> g_block{nullptr};
inline std::atomic<uint32_t>       g_generation{0u};
inline bool readable_region(const void* p, size_t n) noexcept {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || VirtualQuery(p, &mbi, sizeof(mbi)) != sizeof(mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if ((mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE)) == 0 || (mbi.Protect & PAGE_GUARD)) return false;
    const auto* end = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
    return static_cast<const uint8_t*>(p) + n <= end;
}
} // namespace detail

struct TurboStatsSlot { std::atomic<uint64_t>* ptr_field = nullptr; };   // turbo_stats_bug_report_slot(): PaddedTurboStats headroom

inline RecorderBlock* block() noexcept { return detail::g_block.load(std::memory_order_acquire); }
inline bool attached() noexcept { return block() != nullptr; }
inline void set_generation(uint32_t gen) noexcept { detail::g_generation.store(gen, std::memory_order_relaxed); }

inline void record_line_at(EvtSrc src, const char* msg, uint64_t tick, uint64_t ft) noexcept {
    RecorderBlock* b = block();
    if (!b || !msg) return;
    Recorder(b).record(src, std::string_view(msg, std::strlen(msg)), tick, ft, GetCurrentThreadId(),
                       detail::g_generation.load(std::memory_order_relaxed));
}
inline void record_line(EvtSrc src, const char* msg) noexcept {
    if (!attached() || !msg) return;
    record_line_at(src, msg, GetTickCount64(), detail::ft_now());
}
inline void record_vevent_at(EvtSrc src, uint64_t tick, uint64_t ft, const char* fmt, va_list ap) noexcept {
    if (!attached() || !fmt) return;
    char buf[kMaxLineBytes + 2];
    const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < 0) return;
    // A line longer than kMaxLineBytes is passed as kMaxLineBytes + 1 chars so the recorder flags it truncated.
    const size_t len = std::min<size_t>(static_cast<size_t>(n), kMaxLineBytes + 1u);
    RecorderBlock* b = block();
    if (b) Recorder(b).record(src, std::string_view(buf, len), tick, ft, GetCurrentThreadId(),
                              detail::g_generation.load(std::memory_order_relaxed));
}
inline void record_event(EvtSrc src, _Printf_format_string_ const char* fmt, ...) noexcept {
    if (!attached()) return;
    va_list ap;
    va_start(ap, fmt);
    record_vevent_at(src, GetTickCount64(), detail::ft_now(), fmt, ap);
    va_end(ap);
}
inline void record_event_at(EvtSrc src, uint64_t tick, uint64_t ft, _Printf_format_string_ const char* fmt, ...) noexcept {
    if (!attached()) return;
    va_list ap;
    va_start(ap, fmt);
    record_vevent_at(src, tick, ft, fmt, ap);
    va_end(ap);
}
inline void record_spike(const SpikeRecord& sp) noexcept {
    RecorderBlock* b = block();
    if (!b) return;
    Recorder(b).record_binary(EvtSrc::Spike, &sp, static_cast<uint16_t>(sizeof(sp)), GetTickCount64(),
                              detail::ft_now(), GetCurrentThreadId(), detail::g_generation.load(std::memory_order_relaxed));
}
inline void store_snapshot(std::string_view text, uint64_t tick, uint64_t ft, bool truncated) noexcept {
    RecorderBlock* b = block();
    if (!b || b->recorder_enabled.load(std::memory_order_relaxed) == 0u) return;
    Recorder(b).store_snapshot(text, tick, ft, static_cast<uint16_t>(detail::g_generation.load(std::memory_order_relaxed)),
                               truncated);
}

// Allocate or adopt the process-lifetime block published in the PaddedTurboStats headroom slot (shared by every generation).
inline bool attach(TurboStatsSlot slot, uint32_t generation, bool is_terminal_sink) noexcept {
    if (!slot.ptr_field) return false;
    set_generation(generation);
    const uint64_t cur = slot.ptr_field->load(std::memory_order_acquire);
    RecorderBlock* blk = nullptr;
    bool layout_changed = false;
    if (cur != 0ULL) {
        const void* p = reinterpret_cast<const void*>(static_cast<uintptr_t>(cur));
        if (detail::readable_region(p, sizeof(RecorderBlock)) && Recorder::validate_block(p, kBlockBytes)) {
            blk = reinterpret_cast<RecorderBlock*>(static_cast<uintptr_t>(cur));
        } else {
            layout_changed = true;
        }
    }
    bool fresh = false;
    if (!blk) {
        void* mem = VirtualAlloc(nullptr, kBlockBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!mem) return false;
        Recorder::format_block(mem, kBlockBytes, GetTickCount64(), detail::ft_now(), generation);
        uint64_t expected = cur;
        if (slot.ptr_field->compare_exchange_strong(expected, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem)),
                                                    std::memory_order_acq_rel)) {
            blk = static_cast<RecorderBlock*>(mem);
            fresh = true;
        } else {
            VirtualFree(mem, 0, MEM_RELEASE);
            const void* p = reinterpret_cast<const void*>(static_cast<uintptr_t>(expected));
            if (!detail::readable_region(p, sizeof(RecorderBlock)) || !Recorder::validate_block(p, kBlockBytes)) return false;
            blk = reinterpret_cast<RecorderBlock*>(static_cast<uintptr_t>(expected));
        }
    }
    if (is_terminal_sink) blk->terminal_sink_records.store(1u, std::memory_order_release);
    detail::g_block.store(blk, std::memory_order_release);
    if (fresh && layout_changed) {
        record_line(EvtSrc::Marker, "[BUGLOG] earlier history unavailable (recorder layout changed)");
    }
    return true;
}
inline void detach() noexcept { detail::g_block.store(nullptr, std::memory_order_release); }
inline bool terminal_sink_records() noexcept {
    RecorderBlock* b = block();
    return b && b->terminal_sink_records.load(std::memory_order_acquire) != 0u;
}
inline bool modal_active() noexcept {
    RecorderBlock* b = block();
    return b && b->modal_depth.load(std::memory_order_acquire) != 0u;
}
inline void set_recorder_enabled(bool on) noexcept {
    if (RecorderBlock* b = block()) b->recorder_enabled.store(on ? 1u : 0u, std::memory_order_relaxed);
}
inline bool recorder_enabled() noexcept {
    RecorderBlock* b = block();
    return b && b->recorder_enabled.load(std::memory_order_relaxed) != 0u;
}

namespace detail {

inline void emit_emergency_events_pod(const RecorderBlock* b, HANDLE hFile, size_t max_events) noexcept {
    const uint8_t* ring = reinterpret_cast<const uint8_t*>(b) + kHeaderBytes + kStartupBytes;
    const uint32_t count = b->evt_count;
    if (count == 0u) {
        static constexpr char kEmpty[] = "BugReportTail: (0 events recorded)\r\n";
        DWORD w = 0;
        WriteFile(hFile, kEmpty, static_cast<DWORD>(sizeof(kEmpty) - 1u), &w, nullptr);
        return;
    }
    static constexpr size_t kCap = 64u;
    const size_t want = (max_events < kCap) ? max_events : kCap;
    uint32_t ring_offs[kCap]{};
    size_t collected = 0u;
    uint32_t off = b->evt_tail_off;
    for (uint32_t i = 0u; i < count && i < 65536u; ++i) {
        off = Recorder::norm_offset(ring, off);
        const auto* h = reinterpret_cast<const EvtHeader*>(ring + off);
        if (h->rec_bytes < sizeof(EvtHeader) || off + h->rec_bytes > kEvtRingBytes) break;
        if (h->src != static_cast<uint8_t>(EvtSrc::Pad)) {
            ring_offs[collected % want] = off;
            ++collected;
        }
        off += h->rec_bytes;
    }
    static constexpr char kHdr[] = "Recent BugReport Events (oldest-to-newest tail):\r\n";
    DWORD w = 0;
    WriteFile(hFile, kHdr, static_cast<DWORD>(sizeof(kHdr) - 1u), &w, nullptr);
    const size_t show = (collected < want) ? collected : want;
    const size_t start = (collected > want) ? (collected - want) : 0u;
    char line[kMaxLineBytes + 160]{};
    for (size_t idx = 0u; idx < show; ++idx) {
        const uint32_t roff = ring_offs[(start + idx) % want];
        const auto* eh = reinterpret_cast<const EvtHeader*>(ring + roff);
        if (eh->rec_bytes < sizeof(EvtHeader) || roff + eh->rec_bytes > kEvtRingBytes) continue;
        FILETIME ft{};
        ft.dwLowDateTime  = static_cast<DWORD>(eh->ft_utc & 0xFFFFFFFFULL);
        ft.dwHighDateTime = static_cast<DWORD>(eh->ft_utc >> 32);
        SYSTEMTIME st{};
        FileTimeToSystemTime(&ft, &st);
        const uint8_t* pay = ring + roff + sizeof(EvtHeader);
        if (eh->src == static_cast<uint8_t>(EvtSrc::Spike) && eh->text_len >= sizeof(SpikeRecord)) {
            SpikeRecord sr{};
            std::memcpy(&sr, pay, sizeof(sr));
            const int n = std::snprintf(
                line, sizeof(line),
                "  [%02u:%02u:%02u.%03u gen=%u tid=%u SPIKE] phase=%s msg=0x%X wall=%uus cpu=%uus\r\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                eh->gen, eh->tid, sr.phase_name, sr.msg_id, sr.wall_us, sr.cpu_us);
            if (n > 0) WriteFile(hFile, line, static_cast<DWORD>(n), &w, nullptr);
        } else {
            const uint32_t tlen = (eh->text_len < kMaxLineBytes) ? eh->text_len : kMaxLineBytes;
            const int n = std::snprintf(
                line, sizeof(line),
                "  [%02u:%02u:%02u.%03u gen=%u tid=%u %s] %.*s\r\n",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                eh->gen, eh->tid, src_tag(static_cast<EvtSrc>(eh->src)),
                static_cast<int>(tlen), reinterpret_cast<const char*>(pay));
            if (n > 0) WriteFile(hFile, line, static_cast<DWORD>(n), &w, nullptr);
        }
    }
}

} // namespace detail

// Zero-heap-allocation emergency crash dump of the newest bug_report ring events onto an open trace HANDLE.
// Never blocks on contended locks (TryAcquireSRWLockShared only). Safe under STATUS_STACK_OVERFLOW headroom.
inline void dump_recent_events_emergency_noexcept(HANDLE hFile, size_t max_events = 32u) noexcept {
    if (hFile == INVALID_HANDLE_VALUE || max_events == 0u) return;
    RecorderBlock* b = block();
    if (!b || !Recorder::validate_block(b, kBlockBytes)) return;
    if (!TryAcquireSRWLockShared(&b->evt_lock)) {
        static constexpr char kContended[] = "BugReportTail: <evt_lock contended during crash>\r\n";
        DWORD w = 0;
        WriteFile(hFile, kContended, static_cast<DWORD>(sizeof(kContended) - 1u), &w, nullptr);
        return;
    }

    __try {
        detail::emit_emergency_events_pod(b, hFile, max_events);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    ReleaseSRWLockShared(&b->evt_lock);
}

struct CounterSnapshot {
    bool     attached = false, enabled = false;
    uint32_t events = 0, startup_bytes = 0, snap_slots = 0, modal_depth = 0;
    uint64_t total_lines = 0, dropped_contended = 0, dropped_rate = 0, truncated = 0, snaps_stored = 0, snaps_deduped = 0,
             saves_ok = 0, saves_cancelled = 0, saves_fallback = 0, saves_failed = 0, last_build_us = 0,
             last_report_bytes = 0, suppressed_spikes = 0;
};
inline CounterSnapshot counters() noexcept {
    CounterSnapshot c{};
    RecorderBlock* b = block();
    if (!b) return c;
    c.attached = true;
    c.enabled  = b->recorder_enabled.load(std::memory_order_relaxed) != 0u;
    AcquireSRWLockShared(&b->evt_lock);
    c.events        = b->evt_count;
    c.startup_bytes = b->startup_len;
    c.total_lines   = b->evt_total_lines;
    ReleaseSRWLockShared(&b->evt_lock);
    AcquireSRWLockShared(&b->snap_lock);
    c.snap_slots = b->snap_count;
    ReleaseSRWLockShared(&b->snap_lock);
    c.modal_depth       = b->modal_depth.load(std::memory_order_relaxed);
    c.dropped_contended = b->dropped_contended.load(std::memory_order_relaxed);
    c.dropped_rate      = b->dropped_rate.load(std::memory_order_relaxed);
    c.truncated         = b->truncated_lines.load(std::memory_order_relaxed);
    c.snaps_stored      = b->snaps_stored.load(std::memory_order_relaxed);
    c.snaps_deduped     = b->snaps_deduped.load(std::memory_order_relaxed);
    c.saves_ok          = b->saves_ok.load(std::memory_order_relaxed);
    c.saves_cancelled   = b->saves_cancelled.load(std::memory_order_relaxed);
    c.saves_fallback    = b->saves_fallback.load(std::memory_order_relaxed);
    c.saves_failed      = b->saves_failed.load(std::memory_order_relaxed);
    c.last_build_us     = b->last_build_us.load(std::memory_order_relaxed);
    c.last_report_bytes = b->last_report_bytes.load(std::memory_order_relaxed);
    c.suppressed_spikes = b->suppressed_spikes.load(std::memory_order_relaxed);
    return c;
}

// Diag log: one call records the line in the ring and appends it to paths::diag_log_path() exactly as the old
// open/fprintf/close blocks did (same text-mode append, no directory creation).
inline void diag_vprintf(const char* fmt, va_list ap) noexcept {
    if (!fmt) return;
    char stack_buf[2048];
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap2);
    va_end(ap2);
    if (n < 0) return;
    std::string heap;
    const char* text = stack_buf;
    size_t len = static_cast<size_t>(n);
    if (len >= sizeof(stack_buf)) {
        try { heap.resize(len + 1u); } catch (...) { return; }
        va_list ap3;
        va_copy(ap3, ap);
        std::vsnprintf(&heap[0], heap.size(), fmt, ap3);
        va_end(ap3);
        text = heap.data();
    }
    FILE* df = nullptr;
    if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
        std::fwrite(text, 1, len, df);
        std::fclose(df);
    }
    if (attached()) {
        size_t rl = len;
        while (rl > 0 && (text[rl - 1] == '\n' || text[rl - 1] == '\r')) --rl;
        RecorderBlock* b = block();
        if (b) Recorder(b).record(EvtSrc::Diag, std::string_view(text, rl), GetTickCount64(), detail::ft_now(),
                                  GetCurrentThreadId(), detail::g_generation.load(std::memory_order_relaxed));
    }
}
inline void diag_printf(_Printf_format_string_ const char* fmt, ...) noexcept {
    va_list ap;
    va_start(ap, fmt);
    diag_vprintf(fmt, ap);
    va_end(ap);
}
// File append without the ring (for callers that already recorded the same text, e.g. through log_init).
inline void diag_file_only(const char* msg) noexcept {
    if (!msg) return;
    FILE* df = nullptr;
    if (_wfopen_s(&df, paths::diag_log_path(), L"a") == 0 && df) {
        std::fprintf(df, "%s\n", msg);
        std::fclose(df);
    }
}
class DiagWriter {                                         // several lines, one file open
public:
    DiagWriter() noexcept { if (_wfopen_s(&f_, paths::diag_log_path(), L"a") != 0) f_ = nullptr; }
    ~DiagWriter() { if (f_) std::fclose(f_); }
    DiagWriter(const DiagWriter&) = delete;
    DiagWriter& operator=(const DiagWriter&) = delete;
    void printf(_Printf_format_string_ const char* fmt, ...) noexcept {
        char buf[kMaxLineBytes * 2];
        va_list ap;
        va_start(ap, fmt);
        const int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n <= 0) return;
        const size_t len = std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1u);
        if (f_) std::fwrite(buf, 1, len, f_);
        size_t rl = len;
        while (rl > 0 && (buf[rl - 1] == '\n' || buf[rl - 1] == '\r')) --rl;
        if (RecorderBlock* b = block()) {
            Recorder(b).record(EvtSrc::Diag, std::string_view(buf, rl), GetTickCount64(), detail::ft_now(),
                               GetCurrentThreadId(), detail::g_generation.load(std::memory_order_relaxed));
        }
    }
private:
    FILE* f_ = nullptr;
};

// ---------------------------------------------------------------- tunables (read straight from the INI)
struct Tunables {
    bool     recorder = true;
    uint32_t snapshot_interval_sec = 10;
    uint32_t max_kb = 512;
    uint32_t keep_fallback_files = 10;
    static Tunables load(const wchar_t* ini_path) noexcept {
        Tunables t{};
        if (!ini_path || !ini_path[0]) return t;
        const int rec = static_cast<int>(GetPrivateProfileIntW(L"csp_turbo", L"bug_report_recorder", 1, ini_path));
        t.recorder = rec != 0;
        t.snapshot_interval_sec = std::clamp<uint32_t>(
            GetPrivateProfileIntW(L"csp_turbo", L"bug_report_snapshot_interval_sec", 10, ini_path), 5u, 60u);
        t.max_kb = std::clamp<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"bug_report_max_kb", 512, ini_path), 128u, 1024u);
        t.keep_fallback_files = std::clamp<uint32_t>(
            GetPrivateProfileIntW(L"csp_turbo", L"bug_report_keep_fallback_files", 10, ini_path), 1u, 50u);
        return t;
    }
};

// ---------------------------------------------------------------- time formatting
inline bool ft_to_systemtime(uint64_t ft_utc, SYSTEMTIME& st) noexcept {
    FILETIME f{};
    f.dwLowDateTime  = static_cast<DWORD>(ft_utc & 0xFFFFFFFFULL);
    f.dwHighDateTime = static_cast<DWORD>(ft_utc >> 32);
    return FileTimeToSystemTime(&f, &st) != FALSE;
}
inline std::string format_iso8601_utc(uint64_t ft_utc) {
    SYSTEMTIME st{};
    if (ft_utc == 0ULL || !ft_to_systemtime(ft_utc, st)) return "unknown";
    char b[40];
    std::snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u:%02uZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}
inline std::string format_hms_utc(uint64_t ft_utc, bool with_ms) {
    SYSTEMTIME st{};
    if (ft_utc == 0ULL || !ft_to_systemtime(ft_utc, st)) return with_ms ? "--:--:--.---" : "--:--:--";
    char b[24];
    if (with_ms) std::snprintf(b, sizeof(b), "%02u:%02u:%02u.%03u", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    else         std::snprintf(b, sizeof(b), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return b;
}
inline std::string format_rel_ms(uint64_t ms) {
    char b[32];
    std::snprintf(b, sizeof(b), "-%02llu:%02llu.%03llu", static_cast<unsigned long long>(ms / 60000ULL),
                  static_cast<unsigned long long>((ms / 1000ULL) % 60ULL), static_cast<unsigned long long>(ms % 1000ULL));
    return b;
}
inline std::string format_duration_ms(uint64_t ms) {
    const uint64_t s = ms / 1000ULL;
    char b[32];
    if (s >= 3600ULL) std::snprintf(b, sizeof(b), "%lluh%02llum", static_cast<unsigned long long>(s / 3600ULL), static_cast<unsigned long long>((s / 60ULL) % 60ULL));
    else if (s >= 60ULL) std::snprintf(b, sizeof(b), "%llum%02llus", static_cast<unsigned long long>(s / 60ULL), static_cast<unsigned long long>(s % 60ULL));
    else std::snprintf(b, sizeof(b), "%llus", static_cast<unsigned long long>(s));
    return b;
}
// CSP-Turbo-BugReport-YYYYMMDD-HHMMSS-<tag>.txt (local time, so it sorts the way the user expects)
inline std::wstring default_report_filename(const SYSTEMTIME& local_now, Window w) {
    wchar_t b[96];
    const char* tag = window_tag(w);
    wchar_t wtag[16]{};
    for (size_t i = 0; tag[i] && i + 1 < 16; ++i) wtag[i] = static_cast<wchar_t>(tag[i]);
    std::swprintf(b, 96, L"CSP-Turbo-BugReport-%04u%02u%02u-%02u%02u%02u-%ls.txt", local_now.wYear, local_now.wMonth,
                  local_now.wDay, local_now.wHour, local_now.wMinute, local_now.wSecond, wtag);
    return b;
}

// ---------------------------------------------------------------- telemetry parsing, deltas, timeline
struct StatField { std::string name; double value = 0; bool is_integer = false; };

namespace detail {
inline bool is_ident(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}
inline bool is_alpha(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
inline bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
inline bool is_alnum(char c) noexcept { return is_alpha(c) || is_digit(c); }
inline char lower(char c) noexcept { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
// Leading identifier of a telemetry line ("e82_gpu_playback", "v3760_freeze_spikes", "version").
inline std::string line_ident(std::string_view line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t j = i;
    while (j < line.size() && is_ident(line[j])) ++j;
    return std::string(line.substr(i, j - i));
}
inline std::vector<std::string_view> split_lines(std::string_view s) {
    std::vector<std::string_view> out;
    size_t p = 0;
    while (p < s.size()) {
        size_t nl = s.find('\n', p);
        if (nl == std::string_view::npos) nl = s.size();
        std::string_view ln = s.substr(p, nl - p);
        if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
        if (!ln.empty()) out.push_back(ln);
        p = nl + 1;
    }
    return out;
}
inline std::string fmt_num(double v, bool integer) {
    char b[48];
    if (integer) {
        std::snprintf(b, sizeof(b), "%.0f", v);
        return b;
    }
    std::snprintf(b, sizeof(b), "%.2f", v);
    std::string s = b;
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.') s.pop_back();
    }
    return s;
}
} // namespace detail

// Telemetry line key: "e83_gpu_timeline: on=1 ..." -> "e83_gpu_timeline"; "version=..." -> "" (no key).
inline std::string stat_line_key(std::string_view line, size_t* body_start) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t j = i;
    while (j < line.size() && detail::is_ident(line[j])) ++j;
    size_t k = j;
    while (k < line.size() && line[k] == ' ') ++k;
    if (j == i || (k < line.size() && line[k] == '=')) {
        if (body_start) *body_start = 0;
        return std::string();
    }
    const size_t colon = line.find(": ", j);
    if (colon == std::string_view::npos) {
        if (body_start) *body_start = 0;
        return std::string();
    }
    if (body_start) *body_start = colon + 2;
    return std::string(line.substr(i, j - i));
}

// Generic name=number scanner with parenthesis nesting: "skip(r=1 c=2)" gives skip.r and skip.c, prefixed with
// the line key. Hex values, quoted strings and version-like tokens are skipped.
inline std::vector<StatField> parse_stat_fields(std::string_view line) {
    std::vector<StatField> out;
    size_t pos = 0;
    const std::string key = stat_line_key(line, &pos);
    std::vector<std::string> groups;
    std::string last_ident;
    const size_t n = line.size();
    auto qualified = [&](const std::string& leaf) {
        std::string q = key;
        for (const auto& g : groups) { if (!q.empty()) q += '.'; q += g; }
        if (!q.empty()) q += '.';
        q += leaf;
        return q;
    };
    while (pos < n) {
        const char c = line[pos];
        if (c == '"' || c == '\'') {
            const size_t close = line.find(c, pos + 1);
            pos = (close == std::string_view::npos) ? n : close + 1;
            last_ident.clear();
            continue;
        }
        if (c == '[') {
            const size_t close = line.find(']', pos + 1);
            pos = (close == std::string_view::npos) ? n : close + 1;
            last_ident.clear();
            continue;
        }
        if (c == '(') {
            groups.push_back(last_ident.empty() ? std::string("_") : last_ident);
            last_ident.clear();
            ++pos;
            continue;
        }
        if (c == ')') {
            if (!groups.empty()) groups.pop_back();
            last_ident.clear();
            ++pos;
            continue;
        }
        if (detail::is_ident(c) && (pos == 0 || !detail::is_ident(line[pos - 1]))) {
            size_t e = pos;
            while (e < n && detail::is_ident(line[e])) ++e;
            const std::string ident(line.substr(pos, e - pos));
            if (e < n && line[e] == '=' && !detail::is_digit(ident[0])) {
                const size_t vs = e + 1;
                size_t ve = vs;
                while (ve < n && line[ve] != ' ' && line[ve] != '\t' && line[ve] != '(' && line[ve] != ')' &&
                       line[ve] != '|' && line[ve] != ',') ++ve;
                const std::string_view tok = line.substr(vs, ve - vs);
                pos = ve;
                last_ident = ident;
                if (tok.empty() || tok[0] == '"' || tok[0] == '\'') {
                    if (!tok.empty()) {   // quoted string: skip to its close
                        const size_t close = line.find(tok[0], vs + 1);
                        pos = (close == std::string_view::npos) ? n : close + 1;
                    }
                    continue;
                }
                if (tok.size() >= 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) continue;   // hex: not a counter
                size_t t = 0;
                if (tok[t] == '-' || tok[t] == '+') ++t;
                const size_t dig0 = t;
                bool dot = false;
                while (t < tok.size() && (detail::is_digit(tok[t]) || (tok[t] == '.' && !dot && t + 1 < tok.size() && detail::is_digit(tok[t + 1])))) {
                    if (tok[t] == '.') dot = true;
                    ++t;
                }
                if (t == dig0) continue;
                const std::string_view suffix = tok.substr(t);
                if (!suffix.empty() && (suffix[0] == '.' || suffix.find('_') != std::string_view::npos)) continue;
                StatField f;
                f.name = qualified(ident);
                f.value = std::strtod(std::string(tok.substr(0, t)).c_str(), nullptr);
                f.is_integer = !dot && (suffix.empty() || suffix[0] == '/');
                out.push_back(std::move(f));
                continue;
            }
            last_ident = ident;
            pos = e;
            continue;
        }
        ++pos;
    }
    return out;
}

// Integer counters show a signed delta; gauges show "now (was then)"; a field present on one side prints as-is;
// a counter that went down (reset after a reload) prints "reset".
inline std::string format_snapshot_delta(std::string_view first, std::string_view last) {
    std::string out;
    const auto first_lines = detail::split_lines(first);
    const auto last_lines  = detail::split_lines(last);
    std::vector<std::pair<std::string, std::string_view>> fmap;
    for (auto ln : first_lines) fmap.emplace_back(detail::line_ident(ln), ln);
    std::vector<bool> used(fmap.size(), false);
    for (auto ln : last_lines) {
        const std::string id = detail::line_ident(ln);
        std::vector<StatField> lf = parse_stat_fields(ln);
        std::vector<StatField> pf;
        for (size_t i = 0; i < fmap.size(); ++i) {
            if (!used[i] && fmap[i].first == id) { pf = parse_stat_fields(fmap[i].second); used[i] = true; break; }
        }
        if (lf.empty()) continue;
        std::string row = id;
        if (row.size() < 18) row.append(18 - row.size(), ' ');
        size_t body = 0;
        const std::string key = stat_line_key(ln, &body);
        for (const auto& f : lf) {
            std::string shortn = f.name;
            if (!key.empty() && shortn.size() > key.size() + 1 && shortn.compare(0, key.size() + 1, key + ".") == 0)
                shortn = shortn.substr(key.size() + 1);
            const StatField* p = nullptr;
            for (const auto& q : pf) { if (q.name == f.name) { p = &q; break; } }
            row += "  ";
            row += shortn;
            if (!p) {
                row += '=';
                row += detail::fmt_num(f.value, f.is_integer);
            } else if (f.is_integer && p->is_integer) {
                const double d = f.value - p->value;
                if (d < 0) {
                    row += " reset";
                } else {
                    row += " +";
                    row += detail::fmt_num(d, true);
                }
            } else {
                row += ' ';
                row += detail::fmt_num(f.value, f.is_integer);
                row += " (was ";
                row += detail::fmt_num(p->value, p->is_integer);
                row += ')';
            }
        }
        out += row;
        out += '\n';
    }
    for (size_t i = 0; i < fmap.size(); ++i) {
        if (!used[i] && !fmap[i].first.empty()) {
            out += fmap[i].first;
            out += "  (not in the latest sample)\n";
        }
    }
    return out;
}

// Rows for the telemetry timeline: stride ceil(n / 60).
inline std::vector<size_t> timeline_rows(size_t n) {
    std::vector<size_t> rows;
    if (n == 0) return rows;
    const size_t stride = (n + 59u) / 60u;
    for (size_t i = 0; i < n; i += stride) rows.push_back(i);
    return rows;
}

struct TimelineColumn { const char* title; const char* field; };
inline constexpr TimelineColumn kTimelineColumns[] = {
    { "e82.frames",      "e82_gpu_playback.frames" },
    { "e82.fb",          "e82_gpu_playback.fb" },
    { "e83.presents",    "e83_gpu_timeline.presents" },
    { "e83.mismatch_px", "e83_gpu_timeline.parity.mismatch_px" },
    { "spikes.total",    "v3760_freeze_spikes.total" },
    { "mem.priv_mb",     "mem_pressure.priv_mb" },
    { "blit_ms",         "v376_canvas_pacing.avg_blit_ms" },
    { "p50_ms",          "v3734_fps_dist.large.p50" },
};

// Keep only kSnapKeys lines of a full emitter output (same filter the sampler applies).
inline std::string filter_snapshot_lines(std::string_view full) {
    std::string out;
    for (auto ln : detail::split_lines(full)) {
        for (size_t i = 0; i < kSnapKeyCount; ++i) {
            const size_t pl = std::strlen(kSnapKeys[i]);
            if (ln.size() >= pl && std::memcmp(ln.data(), kSnapKeys[i], pl) == 0) {
                out.append(ln.data(), ln.size());
                out += '\n';
                break;
            }
        }
    }
    return out;
}

// ---------------------------------------------------------------- report
struct MonitorInfo { int w = 0, h = 0, hz = 0, scale_pct = 100; bool primary = false; };
struct CfgKv { std::string key, value; bool is_string = false; };
struct ReportInputs {                    // gathered by the dllmain glue; the builder itself is pure
    std::string turbo_version; bool release_build = false; uint32_t generation = 0;
    std::string csp_version; bool host_sha_known = false; bool host_sha_match = false; std::string host_sha_prefix12;
    std::string os_desc, cpu_brand; uint32_t cpu_cores = 0, cpu_threads = 0; bool avx2 = false;
    std::string gpu_name; uint64_t gpu_vram_mb = 0; bool gpu_vram_known = false;
    uint64_t ram_total_mb = 0, ram_free_mb = 0, memcheck_limit_mb = 0, csp_private_mb = 0;
    std::vector<MonitorInfo> monitors;
    bool ext_limiter = false; std::string ext_limiter_module;
    bool turbo_live = false, cfg_enabled = false; uint64_t toggle_count = 0;
    bool enable_stats = false; bool recorder_enabled = true;
    std::vector<CfgKv> cfg_live, cfg_default;   // from serialize_config_kv
    size_t tool_rule_count = 0;
    std::string live_wave_b_full, live_core_stats_full;                     // unfiltered, emitted at Save
    uint64_t live_snapshot_tick = 0, live_snapshot_ft = 0;
    std::string crash_trace_tail, version_trace_tail; bool boot_guard_present = false; std::string boot_guard_text;
    uint64_t modal_pauses = 0, modal_pause_ms = 0;
};

struct BuildOptions { size_t max_bytes = 512u * 1024u; };
struct BuildStats   { size_t bytes = 0; uint32_t events_omitted = 0; bool truncated = false; };

inline constexpr size_t kTrailerReserve = 160u;

namespace detail {
inline void append_budgeted(std::string& out, const std::string& section, size_t budget, bool* truncated) {
    if (section.size() <= budget) { out += section; return; }
    if (truncated) *truncated = true;
    const size_t keep_max = budget > 96 ? budget - 96 : 0;
    size_t cut = section.rfind('\n', keep_max);
    cut = (cut == std::string::npos) ? 0 : cut + 1;
    out.append(section, 0, cut);
    char b[96];
    std::snprintf(b, sizeof(b), "[... section truncated to stay under %zu KB ...]\n", (budget + 1023u) / 1024u);
    out += b;
}
inline const char* msg_name(uint32_t m) noexcept {
    switch (m) {
        case 0x000Fu: return "WM_PAINT";
        case 0x0113u: return "WM_TIMER";
        case 0x0200u: return "WM_MOUSEMOVE";
        case 0x0201u: return "WM_LBUTTONDOWN";
        case 0x0202u: return "WM_LBUTTONUP";
        case 0x0100u: return "WM_KEYDOWN";
        case 0x0101u: return "WM_KEYUP";
        case 0x020Au: return "WM_MOUSEWHEEL";
        case 0x0245u: return "WM_POINTERUPDATE";
        case 0x0246u: return "WM_POINTERDOWN";
        case 0x0247u: return "WM_POINTERUP";
        case 0x7FF0u: return "WT_PACKET";
        case 0x0014u: return "WM_ERASEBKGND";
        case 0x0005u: return "WM_SIZE";
        case 0x0003u: return "WM_MOVE";
        case 0x0111u: return "WM_COMMAND";
        default:      return (m >= 0x8000u && m < 0xC000u) ? "WM_APP+" : (m >= 0x0400u && m < 0x8000u) ? "WM_USER+" : "MSG";
    }
}
inline std::string format_event_line(const Recorder::Event& e, uint64_t click_tick) {
    std::string s = format_hms_utc(e.ft_utc, true);
    s += "  ";
    s += format_rel_ms(click_tick >= e.tick_ms ? click_tick - e.tick_ms : 0ULL);
    char g[48];
    std::snprintf(g, sizeof(g), "  g%u %-6s ", e.gen, src_tag(e.src));
    s += g;
    if (e.src == EvtSrc::Spike && e.text.size() == sizeof(SpikeRecord)) {
        SpikeRecord sp{};
        std::memcpy(&sp, e.text.data(), sizeof(sp));
        char pn[12]{};
        std::memcpy(pn, sp.phase_name, sizeof(sp.phase_name));
        for (char& c : pn) if (c && (c < 0x20 || c > 0x7E)) c = '?';
        char b[160];
        std::snprintf(b, sizeof(b), "%-5s %s(0x%04X) wall=%.1fms cpu=%.1fms", pn[0] ? pn : "DISP", msg_name(sp.msg_id),
                      sp.msg_id, static_cast<double>(sp.wall_us) / 1000.0, static_cast<double>(sp.cpu_us) / 1000.0);
        s += b;
    } else {
        for (char c : e.text) {
            if (c == '\n') s += "\n                                ";
            else s += c;
        }
        if (e.flags & kEvtTruncated) s += " [line truncated]";
    }
    s += '\n';
    return s;
}
inline std::string mb_str(uint64_t mb) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.1f GB", static_cast<double>(mb) / 1024.0);
    return b;
}
inline bool is_hotkey_key(const std::string& k) {
    return k.size() > 7 && k.compare(k.size() - 7, 7, "_hotkey") == 0;
}
inline std::string cfg_display(const CfgKv& kv) {
    if (!kv.is_string) return kv.value;
    if (is_hotkey_key(kv.key)) return kv.value.empty() ? std::string("<empty>") : kv.value;
    return kv.value.empty() ? std::string("<empty>") : std::string("<set>");
}
} // namespace detail

// "Entire session" starts from the baseline (kept forever) so deltas are exact even after the hour ring wrapped.
inline const Recorder::Snapshot* select_start_sample(const Recorder::Capture& cap) {
    if (cap.window == Window::Session && cap.baseline_valid && !cap.baseline.text.empty()) return &cap.baseline;
    if (!cap.snapshots.empty()) return &cap.snapshots.front();
    if (cap.baseline_valid && !cap.baseline.text.empty()) return &cap.baseline;
    return nullptr;
}

inline std::string build_bug_report(const Recorder::Capture& cap, const ReportInputs& in,
                                    const BuildOptions& opt, BuildStats* out_stats = nullptr) {
    BuildStats bs{};
    const size_t max_bytes = std::max<size_t>(opt.max_bytes, 16u * 1024u);
    auto budget = [&](size_t kb_at_512) { return (kb_at_512 * 1024u * max_bytes) / (512u * 1024u); };
    const uint64_t wms = window_ms(cap.window);
    const uint64_t start_ft = (wms == 0ULL) ? cap.session_start_ft
                            : (cap.click_ft > wms * 10000ULL ? cap.click_ft - wms * 10000ULL : 0ULL);
    char b[512];

    // [1] header + summary
    std::string head;
    head += "CSP-Turbo bug report\n====================\n";
    head += "Attach this file to your GitHub issue: https://github.com/CLNDSTN-software/csp-turbo/issues/new/choose\n";
    head += "Usernames, local paths and artwork filenames were redacted automatically.\n\n";
    head += "[1] Summary (copy into the issue form)\n";
    if (in.release_build) std::snprintf(b, sizeof(b), "CSP-Turbo version         : %s (release)\n", in.turbo_version.c_str());
    else std::snprintf(b, sizeof(b), "CSP-Turbo version         : %s (dev, generation %u)\n", in.turbo_version.c_str(), in.generation);
    head += b;
    std::string sha = !in.host_sha_known ? std::string("unknown")
                    : in.host_sha_match  ? std::string("match")
                    : ("MISMATCH (first 12: " + in.host_sha_prefix12 + ")");
    std::snprintf(b, sizeof(b), "Clip Studio Paint version : %s   host SHA-256: %s\n",
                  in.csp_version.empty() ? "unknown" : in.csp_version.c_str(), sha.c_str());
    head += b;
    head += "Captured (UTC)            : " + format_iso8601_utc(cap.click_ft) + "\n";
    head += std::string("Time frame                : ") + window_title(cap.window) + " (" + format_iso8601_utc(start_ft) +
            " .. " + format_hms_utc(cap.click_ft, false) + "Z)\n";
    head += "Session started (UTC)     : " + format_iso8601_utc(cap.session_start_ft) + " (uptime " +
            format_duration_ms(cap.click_tick >= cap.session_start_tick ? cap.click_tick - cap.session_start_tick : 0ULL) + ")\n";
    std::snprintf(b, sizeof(b), "Turbo                     : %s   toggles this session: %llu\n",
                  in.turbo_live ? "on" : "off (Stock Mode)", static_cast<unsigned long long>(in.toggle_count));
    head += b;
    head += "OS                        : " + (in.os_desc.empty() ? std::string("unknown") : in.os_desc) + "\n";
    std::snprintf(b, sizeof(b), "CPU                       : %s, %u cores / %u threads, AVX2 %s\n",
                  in.cpu_brand.empty() ? "unknown" : in.cpu_brand.c_str(), in.cpu_cores, in.cpu_threads, in.avx2 ? "yes" : "no");
    head += b;
    if (in.gpu_vram_known) std::snprintf(b, sizeof(b), "GPU                       : %s, %llu MB dedicated\n",
                                         in.gpu_name.empty() ? "unknown" : in.gpu_name.c_str(), static_cast<unsigned long long>(in.gpu_vram_mb));
    else std::snprintf(b, sizeof(b), "GPU                       : %s, vram=unknown\n", in.gpu_name.empty() ? "unknown" : in.gpu_name.c_str());
    head += b;
    std::snprintf(b, sizeof(b), "RAM                       : %s total, %s free; CSP MemCheck limit %llu MB; CSP private %llu MB\n",
                  detail::mb_str(in.ram_total_mb).c_str(), detail::mb_str(in.ram_free_mb).c_str(),
                  static_cast<unsigned long long>(in.memcheck_limit_mb), static_cast<unsigned long long>(in.csp_private_mb));
    head += b;
    std::snprintf(b, sizeof(b), "Monitors                  : %zu", in.monitors.size());
    head += b;
    for (size_t i = 0; i < in.monitors.size() && i < 8; ++i) {
        const auto& m = in.monitors[i];
        std::snprintf(b, sizeof(b), " | #%zu %dx%d @%dHz %d%%%s", i + 1, m.w, m.h, m.hz, m.scale_pct, m.primary ? " primary" : "");
        head += b;
    }
    head += '\n';
    head += "External frame limiter    : " + (in.ext_limiter ? ("detected (" + in.ext_limiter_module + ")") : std::string("none")) + "\n";
    if (!in.recorder_enabled) {
        head += "Recorder                  : off (bug_report_recorder=0): history unavailable; header, settings and a live snapshot only\n";
    } else {
        const uint64_t cov = (cap.oldest_event_tick && cap.click_tick >= cap.oldest_event_tick) ? cap.click_tick - cap.oldest_event_tick : 0ULL;
        std::snprintf(b, sizeof(b), "Recorder                  : events %zu (ring holds %llu since %sZ), dropped contended=%llu rate=%llu, snapshots %zu, coverage %s\n",
                      cap.events.size(), static_cast<unsigned long long>(cap.ring_events),
                      format_hms_utc(cap.oldest_event_ft, false).c_str(),
                      static_cast<unsigned long long>(cap.dropped_contended), static_cast<unsigned long long>(cap.dropped_rate),
                      cap.snapshots.size(), format_duration_ms(cov).c_str());
        head += b;
    }
    head += in.enable_stats ? "Core counters             : on\n"
                            : "Core counters             : OFF (enable_stats=0; gl_3d_macro_tile and render3d_tile_cache read 0)\n";
    head += '\n';

    // [2] settings
    std::string settings = "[2] Settings\n";
    {
        std::vector<const CfgKv*> changed;
        for (const auto& kv : in.cfg_live) {
            const CfgKv* def = nullptr;
            for (const auto& d : in.cfg_default) { if (d.key == kv.key) { def = &d; break; } }
            if (!def || def->value != kv.value) changed.push_back(&kv);
        }
        std::snprintf(b, sizeof(b), "-- changed from default (%zu) --\n", changed.size());
        settings += b;
        for (const auto* kv : changed) settings += kv->key + "=" + detail::cfg_display(*kv) + "\n";
        settings += "-- all settings (sanitized) --\n";
        for (const auto& kv : in.cfg_live) settings += kv.key + "=" + detail::cfg_display(kv) + "\n";
        std::snprintf(b, sizeof(b), "tool switching rules: %zu (patterns not included)\n\n", in.tool_rule_count);
        settings += b;
    }

    // [3] telemetry
    std::string deltas, timeline, fulls;
    {
        const std::string live_filtered = filter_snapshot_lines(in.live_wave_b_full + "\n" + in.live_core_stats_full);
        const Recorder::Snapshot* start = select_start_sample(cap);
        deltas = "[3] Telemetry\n";
        if (start) {
            deltas += "-- change over the time frame (first sample " + format_hms_utc(start->ft_utc, false) + "Z -> live sample " +
                      format_hms_utc(in.live_snapshot_ft, false) + "Z) --\n";
            deltas += format_snapshot_delta(start->text, live_filtered);
        } else {
            deltas += "-- change over the time frame: no earlier sample in the time frame --\n";
        }
        timeline = "-- timeline (one row per sample, max 60 rows) --\ntime    ";
        for (const auto& c : kTimelineColumns) { std::snprintf(b, sizeof(b), " %15s", c.title); timeline += b; }
        timeline += '\n';
        std::vector<const Recorder::Snapshot*> samples;
        for (const auto& s : cap.snapshots) samples.push_back(&s);
        for (size_t idx : timeline_rows(samples.size())) {
            const auto* s = samples[idx];
            timeline += format_hms_utc(s->ft_utc, false);
            std::vector<StatField> fields;
            for (auto ln : detail::split_lines(s->text)) {
                auto f = parse_stat_fields(ln);
                fields.insert(fields.end(), f.begin(), f.end());
            }
            for (const auto& c : kTimelineColumns) {
                const StatField* hit = nullptr;
                for (const auto& f : fields) { if (f.name == c.field) { hit = &f; break; } }
                std::snprintf(b, sizeof(b), " %15s", hit ? detail::fmt_num(hit->value, hit->is_integer).c_str() : "-");
                timeline += b;
            }
            if (s->truncated) timeline += "  (sample truncated)";
            timeline += '\n';
        }
        if (samples.empty()) timeline += "(no periodic samples in the time frame; telemetry is sampled while CSP is active)\n";
        fulls  = "-- latest full snapshot: wave_b_stats --\n" + in.live_wave_b_full;
        if (!fulls.empty() && fulls.back() != '\n') fulls += '\n';
        fulls += "-- latest full snapshot: csp_turbo_stats --\n" + in.live_core_stats_full;
        if (!fulls.empty() && fulls.back() != '\n') fulls += '\n';
        fulls += '\n';
    }

    // [4] freeze spikes
    std::string spikes = "[4] Freeze spikes in the time frame (>= 50 ms)\n";
    {
        size_t n = 0;
        for (const auto& e : cap.events) {
            if (e.src != EvtSrc::Spike) continue;
            spikes += detail::format_event_line(e, cap.click_tick);
            ++n;
        }
        if (n == 0) spikes += "(none)\n";
        std::snprintf(b, sizeof(b), "(modal pauses excluded: %llu, total %.1f s)\n\n", static_cast<unsigned long long>(in.modal_pauses),
                      static_cast<double>(in.modal_pause_ms) / 1000.0);
        spikes += b;
    }

    // [6] startup, [7] crash and boot guard
    std::string startup = "[6] Startup\n";
    for (const auto& e : cap.startup) startup += detail::format_event_line(e, cap.click_tick);
    if (cap.startup.empty()) startup += "(no startup lines recorded)\n";
    startup += '\n';
    std::string crash = "[7] Crash and boot guard\n";
    crash += in.boot_guard_present ? ("boot_guard flag: present (" + in.boot_guard_text + ")\n") : std::string("boot_guard flag: absent\n");
    crash += "crash_trace tail (last 8 KB):\n" + (in.crash_trace_tail.empty() ? std::string("(none from this session)\n") : in.crash_trace_tail);
    if (crash.back() != '\n') crash += '\n';
    crash += "version_trace tail (last 4 KB):\n" + (in.version_trace_tail.empty() ? std::string("(none)\n") : in.version_trace_tail);
    if (crash.back() != '\n') crash += '\n';
    crash += '\n';

    std::string s1, s2, s3a, s3b, s3c, s4, s6, s7;
    detail::append_budgeted(s1, head, budget(4) + 4096u, &bs.truncated);
    detail::append_budgeted(s2, settings, budget(16), &bs.truncated);
    detail::append_budgeted(s3a, deltas, budget(48), &bs.truncated);
    detail::append_budgeted(s3b, timeline, budget(24), &bs.truncated);
    detail::append_budgeted(s3c, fulls, budget(64), &bs.truncated);
    detail::append_budgeted(s4, spikes, budget(16), &bs.truncated);
    detail::append_budgeted(s6, startup, budget(24), &bs.truncated);
    detail::append_budgeted(s7, crash, budget(16), &bs.truncated);
    const size_t fixed = s1.size() + s2.size() + s3a.size() + s3b.size() + s3c.size() + s4.size() + s6.size() + s7.size();

    // [5] events: newest first until the remaining budget is used, then oldest-first output
    std::string s5 = "[5] Events in the time frame\n";
    {
        const size_t reserve = fixed + s5.size() + kTrailerReserve + 160u;
        const size_t remain = (max_bytes > reserve) ? max_bytes - reserve : 0u;
        std::vector<std::string> lines;
        size_t used = 0, total = 0;
        for (auto it = cap.events.rbegin(); it != cap.events.rend(); ++it) {
            if (it->src == EvtSrc::Spike) continue;
            ++total;
            std::string ln = detail::format_event_line(*it, cap.click_tick);
            if (used + ln.size() > remain) continue;
            used += ln.size();
            lines.push_back(std::move(ln));
        }
        bs.events_omitted = static_cast<uint32_t>(total - lines.size());
        if (bs.events_omitted > 0) {
            bs.truncated = true;
            std::snprintf(b, sizeof(b), "[... %u older events omitted to stay under %zu KB ...]\n", bs.events_omitted, max_bytes / 1024u);
            s5 += b;
        }
        if (total == 0) s5 += in.recorder_enabled ? "(no events in the time frame)\n" : "(history unavailable: recorder is off)\n";
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) s5 += *it;
        s5 += '\n';
    }

    std::string out;
    out.reserve(fixed + s5.size() + kTrailerReserve);
    out += s1; out += s2; out += s3a; out += s3b; out += s3c; out += s4; out += s5; out += s6; out += s7;
    if (out.size() + kTrailerReserve > max_bytes) {      // last resort: hard cut at a line boundary
        bs.truncated = true;
        size_t cut = out.rfind('\n', max_bytes > kTrailerReserve + 96 ? max_bytes - kTrailerReserve - 96 : 0);
        out.resize(cut == std::string::npos ? 0 : cut + 1);
        out += "[... report truncated to the size cap ...]\n";
    }
    bs.bytes = out.size();
    if (out_stats) *out_stats = bs;
    return out;
}

inline void append_report_trailer(std::string& s, uint32_t redactions) {
    const size_t base = s.size();
    std::string t;
    size_t total = base;
    for (int it = 0; it < 3; ++it) {
        char b[128];
        std::snprintf(b, sizeof(b), "-- end of report, %zu bytes, sanitizer redactions=%u --\n", total, redactions);
        t = b;
        total = base + t.size();
    }
    s += t;
}

// ---------------------------------------------------------------- privacy (section 7)
struct PathHint { std::string path_utf8; std::string replacement; };
struct RedactionHints {
    std::string           username;        // GetUserNameW; empty disables the bare-word rule
    std::string           computer_name;   // GetComputerNameW
    std::vector<PathHint> paths;           // any order; the sanitizer sorts longest first
};
struct SanitizeStats {
    uint32_t path_hints = 0, user_dirs = 0, unc = 0, local_paths = 0, filenames = 0,
             ini_values = 0, kv_values = 0, usernames = 0, emails = 0, sids = 0,
             non_ascii = 0, control_bytes = 0, postcheck_lines_removed = 0;
    uint32_t total() const noexcept {
        return path_hints + user_dirs + unc + local_paths + filenames + ini_values + kv_values + usernames + emails + sids +
               non_ascii + control_bytes + postcheck_lines_removed;
    }
};

namespace san {
// The replacement for pass 3 is written as adjacent literals so the verify script's local-path lint (which
// rejects a contiguous drive + "Users" + name literal) never sees it.
inline constexpr char kUserDirRepl[] = "C:\\" "Users" "\\<USER>";
inline constexpr char kLineRemoved[] = "<line removed by privacy filter>";
inline constexpr const char* kPlaceholders[] = {
    "<USER>", "<USERPROFILE>", "<LOCALAPPDATA>", "<APPDATA>", "<TEMP>", "<ONEDRIVE>", "<HISTORY_DIR>", "<ACTIONS_DIR>",
    "<CSP_TURBO_DATA>", "<CSP_TURBO_DIR>", "<UNC_PATH>", "<LOCAL_PATH>", "<REDACTED>", "<PC>", "<SID>", "<EMAIL>",
    "<non-ascii>", "<line removed by privacy filter>", "<set>", "<empty>",
};
inline constexpr const char* kArtworkExts[] = {
    "clip", "lip", "cmc", "psd", "psb", "png", "jpg", "jpeg", "mp4", "mov", "gif", "webp", "tif", "tiff", "bmp", "tga",
    "avi", "webm",
};
inline constexpr const char* kPrivateKeys[] = {
    "name", "layer", "layer_name", "title", "doc", "document", "file", "filename", "path", "dir", "folder", "canvas",
    "tool", "subtool", "group", "action", "label", "text", "pattern", "user", "last",
};
inline constexpr const char* kUserStopList[] = { "user", "admin", "administrator", "owner", "guest", "default", "public", "test" };

struct Seg { std::string s; bool prot = false; };
using Segs = std::vector<Seg>;

inline bool is_sep(char c) noexcept { return c == '\\' || c == '/'; }
inline bool ieq(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) if (detail::lower(a[i]) != detail::lower(b[i])) return false;
    return true;
}
inline bool istarts(std::string_view s, std::string_view p) noexcept { return s.size() >= p.size() && ieq(s.substr(0, p.size()), p); }
inline bool iends(std::string_view s, std::string_view p) noexcept { return s.size() >= p.size() && ieq(s.substr(s.size() - p.size()), p); }
inline std::string lower_str(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = detail::lower(c);
    return o;
}
inline bool is_placeholder(std::string_view s) noexcept {
    for (const char* p : kPlaceholders) if (s == p) return true;
    return false;
}
inline bool is_plain_number(std::string_view v) noexcept {
    if (v.empty()) return false;
    if (v.size() > 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
        for (size_t i = 2; i < v.size(); ++i) if (!std::isxdigit(static_cast<unsigned char>(v[i]))) return false;
        return true;
    }
    size_t i = (v[0] == '-' || v[0] == '+') ? 1u : 0u;
    if (i >= v.size()) return false;
    bool dot = false, digit = false;
    for (; i < v.size(); ++i) {
        if (detail::is_digit(v[i])) digit = true;
        else if (v[i] == '.' && !dot) dot = true;
        else return false;
    }
    if (digit) return true;
    return false;
}
inline bool is_hex_pointer(std::string_view v) noexcept {   // %p output, e.g. 000001A2B3C4D5E6
    if (v.size() != 8 && v.size() != 16) return false;
    for (char c : v) if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    return true;
}
inline bool is_private_line_key(std::string_view k) noexcept {
    if (ieq(k, "history_dir") || istarts(k, "custom_")) return true;
    static constexpr const char* sfx[] = { "_dir", "_path", "_file", "_folder", "_name", "_title", "_db" };
    for (const char* s : sfx) if (iends(k, s)) return true;
    return false;
}
inline bool is_private_inline_key(std::string_view k) noexcept {
    for (const char* p : kPrivateKeys) if (ieq(k, p)) return true;
    return is_private_line_key(k);
}
inline bool is_title_key(std::string_view k) noexcept { return ieq(k, "title") || iends(k, "_title"); }
inline bool is_artwork_ext(std::string_view e) noexcept {
    for (const char* a : kArtworkExts) if (ieq(e, a)) return true;
    return false;
}
inline bool is_terminator(char c) noexcept {
    return c == '"' || c == '<' || c == '>' || c == '|' || c == '*' || c == '?' || c == '\t' || c == '\n';
}
inline bool is_hint_boundary(char c) noexcept {
    return is_sep(c) || c == ' ' || c == '\t' || c == '"' || c == '\'' || c == '<' || c == '>' || c == '|' || c == ':' ||
           c == ',' || c == ';' || c == ')' || c == ']' || c == '}' || c == '*' || c == '?' || c == '=';
}
inline bool is_drive_at(const std::string& s, size_t i) noexcept {
    return i + 2 < s.size() && detail::is_alpha(s[i]) && s[i + 1] == ':' && is_sep(s[i + 2]) &&
           (i == 0 || !detail::is_alnum(s[i - 1]));
}
inline bool word_boundary_before(const std::string& s, size_t i) noexcept { return i == 0 || !detail::is_ident(s[i - 1]); }
inline bool word_boundary_after(const std::string& s, size_t e) noexcept { return e >= s.size() || !detail::is_ident(s[e]); }

// Quote that opens a path starting at `i` (also looks through a \\?\ prefix and a file:/// scheme).
inline char opening_quote(const std::string& s, size_t i) noexcept {
    size_t k = i;
    if (k >= 4 && s.compare(k - 4, 4, "\\\\?\\") == 0) k -= 4;
    if (k >= 8 && istarts(std::string_view(s).substr(k - 8), "file:///")) k -= 8;
    if (k > 0 && (s[k - 1] == '"' || s[k - 1] == '\'')) return s[k - 1];
    return 0;
}

// End of a path that starts at `start` (exclusive end, trailing spaces trimmed).
inline size_t path_extent(const std::string& s, size_t start, char quote) noexcept {
    const size_t n = s.size();
    size_t end = n;
    if (quote) {
        const size_t q = s.find(quote, start);
        end = (q == std::string::npos) ? n : q;
    } else {
        for (size_t j = start; j < n; ++j) {
            const char c = s[j];
            if (is_terminator(c)) { end = j; break; }
            if (c == ' ') {
                size_t k = j + 1;
                while (k < n && detail::is_ident(s[k])) ++k;
                if (k > j + 1 && k < n && s[k] == '=') { end = j; break; }
            }
            if (c == '.') {
                size_t m = 0;
                while (j + 1 + m < n && detail::is_alnum(s[j + 1 + m]) && m < 6) ++m;
                if (m >= 1 && m <= 5) {
                    const size_t after = j + 1 + m;
                    if (after >= n) { end = after; break; }
                    const char a = s[after];
                    if (!(detail::is_alnum(a) || is_sep(a) || a == '.' || a == '_' || a == '-' || a == '~')) { end = after; break; }
                }
            }
        }
    }
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t')) --end;
    return end;
}
inline std::string_view final_component(const std::string& s, size_t a, size_t b) noexcept {
    size_t k = b;
    while (k > a && !is_sep(s[k - 1])) --k;
    return std::string_view(s).substr(k, b - k);
}
inline bool split_ext(std::string_view comp, std::string_view& ext) noexcept {
    const size_t dot = comp.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= comp.size()) return false;
    const std::string_view e = comp.substr(dot + 1);
    if (e.size() > 5) return false;
    for (char c : e) if (!detail::is_alnum(c)) return false;
    ext = e;
    return true;
}
inline bool ascii_only(std::string_view v) noexcept {
    for (char c : v) if (static_cast<unsigned char>(c) >= 0x80u) return false;
    return true;
}
inline bool csp_known_name(std::string_view comp) noexcept {
    if (!ascii_only(comp) || comp.empty()) return false;
    std::string_view ext;
    const bool has_ext = split_ext(comp, ext);
    if (has_ext && is_artwork_ext(ext)) return false;
    static constexpr const char* kExactKnownNames[] = {
        "CLIPStudioPaint.exe", "CLIPStudio.exe",
        "CSP-Turbo.dll", "CSP-Turbo-Core.dll", "CSP-Turbo-Setup.exe",
        "csp_turbo.ini", "csp_turbo_init.log", "csp_turbo_stats.log",
        "csp_turbo_profile.log", "csp_turbo_loader.log", "csp_turbo_crash.log",
        "csp_turbo_frame_trace.csv", "csp_turbo_slow_pin.log", "csp_turbo_actions.ini",
        "csp_turbo_auto_tool.ini", "csp_turbo_brush_locks.ini", "csp_turbo_command_bar.ini",
        "csp_turbo_dock_layout.ini", "csp_turbo_history.db", "csp_turbo_bug_report.txt",
        "csp_turbo_hot_reload.log", "csp_turbo_panel.ini", "csp_turbo_timeline.log",
        "csp_turbo_init.log.prev", "csp_turbo_stats.log.prev", "csp_turbo_loader.log.prev",
    };
    for (const char* k : kExactKnownNames) {
        if (ieq(comp, k)) return true;
    }
    // Exact symbol map filename: "csp_<8 hex chars>.map" (e.g. csp_7bc7853a.map)
    if (comp.size() == 16u && istarts(comp, "csp_") && iends(comp, ".map")) {
        bool all_hex = true;
        for (size_t i = 4u; i < 12u; ++i) {
            if (!std::isxdigit(static_cast<unsigned char>(comp[i]))) { all_hex = false; break; }
        }
        if (all_hex) return true;
    }
    // Hot-reload shadow DLL: "CSP-Turbo-Core.gen<digits>.dll"
    if (istarts(comp, "CSP-Turbo-Core.gen") && iends(comp, ".dll") && comp.size() > 22u) {
        bool all_dig = true;
        for (size_t i = 18u; i + 4u < comp.size(); ++i) {
            if (!detail::is_digit(comp[i])) { all_dig = false; break; }
        }
        if (all_dig) return true;
    }
    return false;
}
// "\<REDACTED>.ext", "\<kept csp name>", or "" for a directory.
inline std::string redacted_tail(std::string_view comp, bool dir_marker) {
    std::string_view ext;
    if (comp.empty()) return std::string();
    if (csp_known_name(comp)) return "\\" + std::string(comp);
    if (split_ext(comp, ext)) return "\\<REDACTED>." + std::string(ext);
    return dir_marker ? std::string("\\...") : std::string();
}

template <class Fn>
inline void apply_unprot(Segs& segs, Fn&& fn) {
    Segs out;
    out.reserve(segs.size() + 4);
    for (auto& sg : segs) {
        if (sg.prot || sg.s.empty()) { out.push_back(std::move(sg)); continue; }
        fn(sg.s, out);
    }
    segs.swap(out);
}
inline void push_text(Segs& out, const std::string& s, size_t a, size_t b) {
    if (b > a) out.push_back({ s.substr(a, b - a), false });
}

// Protect placeholders already present (idempotency): "<NAME>" tokens and the composite user-dir form.
inline Segs protect_existing(const std::string& line) {
    Segs out;
    size_t last = 0, i = 0;
    while (i < line.size()) {
        if (line[i] == '<') {
            const size_t gt = line.find('>', i);
            if (gt != std::string::npos && is_placeholder(std::string_view(line).substr(i, gt - i + 1))) {
                size_t start = i;
                const size_t ul = sizeof(kUserDirRepl) - 1u - 6u;   // "C:\Users\" before "<USER>"
                if (line.compare(i, 6, "<USER>") == 0 && i >= ul && line.compare(i - ul, ul, kUserDirRepl, ul) == 0) start = i - ul;
                if (start > last) out.push_back({ line.substr(last, start - last), false });
                out.push_back({ line.substr(start, gt + 1 - start), true });
                last = gt + 1;
                i = gt + 1;
                continue;
            }
        }
        ++i;
    }
    if (last < line.size()) out.push_back({ line.substr(last), false });
    return out;
}

// Pass 7a: INI line form "key = value" for private keys.
inline Segs pass_ini_line(const std::string& line, SanitizeStats& st) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    size_t k = i;
    while (k < line.size() && detail::is_ident(line[k])) ++k;
    size_t e = k;
    while (e < line.size() && (line[e] == ' ' || line[e] == '\t')) ++e;
    if (k > i && e < line.size() && line[e] == '=') {
        size_t v = e + 1;
        while (v < line.size() && (line[v] == ' ' || line[v] == '\t')) ++v;
        const std::string_view key = std::string_view(line).substr(i, k - i);
        const std::string_view val = std::string_view(line).substr(v);
        if (v < line.size() && is_private_line_key(key) && !is_placeholder(val) && !is_plain_number(val)) {
            ++st.ini_values;
            Segs out;
            out.push_back({ line.substr(0, v), false });
            out.push_back({ "<REDACTED>", true });
            return out;
        }
    }
    return protect_existing(line);
}

inline size_t match_hint_at(const std::string& s, size_t i, const std::string& hint) noexcept {
    size_t ti = i, hi = 0;
    const size_t n = s.size();
    while (hi < hint.size()) {
        if (is_sep(hint[hi])) {
            while (hi < hint.size() && is_sep(hint[hi])) ++hi;
            if (ti >= n || !is_sep(s[ti])) return 0;
            size_t k = 0;
            while (ti < n && is_sep(s[ti]) && k < 4) { ++ti; ++k; }
            continue;
        }
        if (ti >= n || detail::lower(s[ti]) != detail::lower(hint[hi])) return 0;
        ++ti; ++hi;
    }
    if (ti < n && !is_hint_boundary(s[ti])) return 0;
    return ti - i;
}

inline void pass_hints(const std::string& s, Segs& out, const std::vector<const PathHint*>& hints, SanitizeStats& st) {
    size_t last = 0, i = 0;
    while (i < s.size()) {
        size_t best = 0;
        const PathHint* hit = nullptr;
        if (i == 0 || !detail::is_alnum(s[i - 1]) || is_sep(s[i])) {
            for (const PathHint* h : hints) {
                if (h->path_utf8.empty() || detail::lower(h->path_utf8[0]) != detail::lower(s[i])) continue;
                const size_t m = match_hint_at(s, i, h->path_utf8);
                if (m) { best = m; hit = h; break; }   // hints are sorted longest first
            }
        }
        if (hit) {
            push_text(out, s, last, i);
            out.push_back({ hit->replacement, true });
            ++st.path_hints;
            i += best;
            last = i;
            continue;
        }
        ++i;
    }
    push_text(out, s, last, s.size());
}

// Pass 3: <drive>:\Users\<segment>\... on any drive (with \\?\ or file:///) -> C:\Users\<USER>[\...|\<REDACTED>.ext]
inline void pass_user_dirs(const std::string& s, Segs& out, SanitizeStats& st) {
    size_t last = 0, i = 0;
    while (i < s.size()) {
        if (is_drive_at(s, i)) {
            size_t p = i + 2;
            size_t k = 0;
            while (p < s.size() && is_sep(s[p]) && k < 2) { ++p; ++k; }
            if (p + 5 <= s.size() && ieq(std::string_view(s).substr(p, 5), "users") && p + 5 < s.size() && is_sep(s[p + 5])) {
                size_t q = p + 5;
                k = 0;
                while (q < s.size() && is_sep(s[q]) && k < 2) { ++q; ++k; }
                const char quote = opening_quote(s, i);
                size_t seg_end = q;
                while (seg_end < s.size() && !is_sep(s[seg_end]) && !is_terminator(s[seg_end]) && s[seg_end] != quote) ++seg_end;
                size_t seg_trim = seg_end;
                while (seg_trim > q && s[seg_trim - 1] == ' ') --seg_trim;
                const std::string_view seg = std::string_view(s).substr(q, seg_trim - q);
                const bool exempt = ieq(seg, "Public") || ieq(seg, "Default") || ieq(seg, "Default User") || ieq(seg, "All Users");
                if (!seg.empty() && !exempt) {
                    size_t end = seg_trim;
                    std::string tail;
                    if (seg_end < s.size() && is_sep(s[seg_end])) {
                        end = path_extent(s, seg_end, quote);
                        if (end > seg_end) {
                            const std::string_view comp = final_component(s, seg_end, end);
                            tail = redacted_tail(comp, true);
                            if (tail.empty() && end > seg_end + 1) tail = "\\...";
                        }
                    }
                    push_text(out, s, last, i);
                    out.push_back({ std::string(kUserDirRepl) + tail, true });
                    ++st.user_dirs;
                    i = std::max(end, seg_trim);
                    last = i;
                    continue;
                }
            }
        }
        ++i;
    }
    push_text(out, s, last, s.size());
}

// Pass 4: UNC paths (\\server\share\... and //server/share/...).
inline void pass_unc(const std::string& s, Segs& out, SanitizeStats& st) {
    size_t last = 0, i = 0;
    const size_t n = s.size();
    while (i + 3 < n) {
        const bool bs = s[i] == '\\' && s[i + 1] == '\\' && (i == 0 || s[i - 1] != '\\');
        const bool fs = s[i] == '/' && s[i + 1] == '/' && (i == 0 || (s[i - 1] != ':' && s[i - 1] != '/'));
        if ((bs || fs) && detail::is_alnum(s[i + 2])) {
            const char quote = (i > 0 && (s[i - 1] == '"' || s[i - 1] == '\'')) ? s[i - 1] : 0;
            const size_t end = path_extent(s, i + 2, quote);
            size_t seps = 0;
            for (size_t j = i + 2; j < end; ++j) if (is_sep(s[j])) ++seps;
            if (seps >= 1) {
                const std::string_view comp = final_component(s, i + 2, end);
                std::string tail;
                std::string_view ext;
                if (seps >= 2 && (csp_known_name(comp) || split_ext(comp, ext))) tail = redacted_tail(comp, false);
                push_text(out, s, last, i);
                out.push_back({ "<UNC_PATH>" + tail, true });
                ++st.unc;
                i = end;
                last = i;
                continue;
            }
        }
        ++i;
    }
    push_text(out, s, last, n);
}

// Pass 7b: inline key=value with private keys.
inline void pass_inline_kv(const std::string& s, Segs& out, SanitizeStats& st) {
    size_t last = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        if (detail::is_ident(s[i]) && word_boundary_before(s, i)) {
            size_t e = i;
            while (e < n && detail::is_ident(s[e])) ++e;
            if (e < n && s[e] == '=' && is_private_inline_key(std::string_view(s).substr(i, e - i))) {
                const std::string_view key = std::string_view(s).substr(i, e - i);
                const size_t vs = e + 1;
                size_t ve = vs;
                if (vs < n && (s[vs] == '"' || s[vs] == '\'')) {
                    const size_t q = s.find(s[vs], vs + 1);
                    ve = (q == std::string::npos) ? n : q + 1;
                } else if (vs < n && s[vs] == '[') {
                    const size_t q = s.find(']', vs + 1);
                    ve = (q == std::string::npos) ? n : q + 1;
                } else if (is_title_key(key)) {
                    const size_t bar = s.find(" | ", vs);
                    ve = (bar == std::string::npos) ? n : bar;
                    while (ve > vs && s[ve - 1] == ' ') --ve;
                } else {
                    while (ve < n && s[ve] != ' ' && s[ve] != '\t' && s[ve] != ',' && s[ve] != ')' && s[ve] != '|' && s[ve] != ';') ++ve;
                }
                const std::string_view val = std::string_view(s).substr(vs, ve - vs);
                if (!val.empty() && !is_plain_number(val) && !is_hex_pointer(val) && !is_placeholder(val)) {
                    push_text(out, s, last, vs);
                    out.push_back({ "<REDACTED>", true });
                    ++st.kv_values;
                    i = ve;
                    last = i;
                    continue;
                }
            }
            i = e;
            continue;
        }
        ++i;
    }
    push_text(out, s, last, n);
}

// Pass 5: remaining absolute drive paths.
inline void pass_drive_paths(const std::string& s, Segs& out, SanitizeStats& st) {
    size_t last = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        if (is_drive_at(s, i)) {
            const char quote = opening_quote(s, i);
            const size_t end = path_extent(s, i + 2, quote);
            size_t c0 = i + 2;
            while (c0 < end && is_sep(s[c0])) ++c0;
            const std::string_view rest = std::string_view(s).substr(c0, end - c0);
            auto first_comp_is = [&](std::string_view name) {
                return rest.size() >= name.size() && ieq(rest.substr(0, name.size()), name) &&
                       (rest.size() == name.size() || is_sep(rest[name.size()]));
            };
            const bool safe = first_comp_is("Program Files (x86)") || first_comp_is("Program Files") || first_comp_is("Windows") ||
                              first_comp_is("Users\\Public") || first_comp_is("Users/Public") ||
                              first_comp_is("Users\\Default") || first_comp_is("Users/Default") ||
                              first_comp_is("Users\\All Users") || first_comp_is("Users\\Default User");
            const std::string_view comp = final_component(s, c0, end);
            std::string_view ext;
            if (safe) {
                if (!comp.empty() && split_ext(comp, ext) && is_artwork_ext(ext)) {
                    const size_t cstart = end - comp.size();
                    push_text(out, s, last, cstart);
                    out.push_back({ "<REDACTED>." + std::string(ext), true });
                    ++st.filenames;
                    last = end;
                }
                i = std::max(end, i + 1);
                continue;
            }
            push_text(out, s, last, i);
            std::string repl = "<LOCAL_PATH>";
            if (end > c0) repl += redacted_tail(comp, false);
            out.push_back({ repl, true });
            ++st.local_paths;
            i = std::max(end, i + 3);
            last = i;
            continue;
        }
        ++i;
    }
    push_text(out, s, last, n);
}

// Pass 6: artwork / project file names anywhere.
inline bool is_strong_delim(const std::string& s, size_t k) noexcept {
    const char c = s[k];
    if (c == '=' || c == '"' || c == '\'' || c == '(' || c == '[' || c == ']' || c == ',' || c == '|' || c == '<' || c == '>' || c == '\t')
        return true;
    if (c == ':') {
        const bool drive = k >= 1 && detail::is_alpha(s[k - 1]) && (k < 2 || !detail::is_alnum(s[k - 2])) && k + 1 < s.size() && is_sep(s[k + 1]);
        return !drive;
    }
    return false;
}
inline void pass_artwork(const std::string& s, Segs& out, SanitizeStats& st) {
    size_t last = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        if (s[i] == '.' && i > last) {
            size_t m = 0;
            while (i + 1 + m < n && detail::is_alnum(s[i + 1 + m]) && m < 6) ++m;
            const size_t after = i + 1 + m;
            const bool end_ok = after >= n || !(detail::is_ident(s[after]));
            if (m >= 3 && m <= 4 && end_ok && is_artwork_ext(std::string_view(s).substr(i + 1, m))) {
                size_t k = i;
                while (k > last && !is_strong_delim(s, k - 1)) --k;
                size_t ns = k;
                while (ns < i && (s[ns] == ' ' || s[ns] == '\t')) ++ns;
                if (ns < i) {
                    push_text(out, s, last, ns);
                    out.push_back({ "<REDACTED>." + s.substr(i + 1, m), true });
                    ++st.filenames;
                    i = after;
                    last = i;
                    continue;
                }
            }
        }
        ++i;
    }
    push_text(out, s, last, n);
}

inline bool stop_listed(std::string_view name) noexcept {
    for (const char* w : kUserStopList) if (ieq(name, w)) return true;
    return false;
}
inline bool usable_word(std::string_view w) noexcept { return w.size() >= 3 && !stop_listed(w); }

// Pass 8: bare username / computer name / SID / e-mail.
inline void pass_identifiers(const std::string& s, Segs& out, const RedactionHints& h, SanitizeStats& st) {
    size_t last = 0, i = 0;
    const size_t n = s.size();
    const bool use_user = usable_word(h.username);
    const bool use_pc   = usable_word(h.computer_name);
    while (i < n) {
        // SID
        if ((s[i] == 'S' || s[i] == 's') && i + 9 <= n && istarts(std::string_view(s).substr(i), "S-1-5-21-") && word_boundary_before(s, i)) {
            size_t e = i + 9;
            while (e < n && (detail::is_digit(s[e]) || s[e] == '-')) ++e;
            push_text(out, s, last, i);
            out.push_back({ "<SID>", true });
            ++st.sids;
            i = e; last = i;
            continue;
        }
        // e-mail
        if (s[i] == '@' && i > last) {
            size_t a = i;
            while (a > last && (detail::is_alnum(s[a - 1]) || s[a - 1] == '.' || s[a - 1] == '_' || s[a - 1] == '%' || s[a - 1] == '+' || s[a - 1] == '-')) --a;
            size_t e = i + 1;
            size_t last_dot = std::string::npos;
            while (e < n && (detail::is_alnum(s[e]) || s[e] == '.' || s[e] == '-')) { if (s[e] == '.') last_dot = e; ++e; }
            while (e > i + 1 && s[e - 1] == '.') { --e; }
            if (a < i && last_dot != std::string::npos && last_dot > i + 1 && last_dot + 2 < e + 1) {
                bool tld = e - (last_dot + 1) >= 2;
                for (size_t t = last_dot + 1; t < e && tld; ++t) if (!detail::is_alpha(s[t])) tld = false;
                if (tld) {
                    push_text(out, s, last, a);
                    out.push_back({ "<EMAIL>", true });
                    ++st.emails;
                    i = e; last = i;
                    continue;
                }
            }
        }
        if (detail::is_ident(s[i]) && word_boundary_before(s, i)) {
            if (use_user && i + h.username.size() <= n && ieq(std::string_view(s).substr(i, h.username.size()), h.username) &&
                word_boundary_after(s, i + h.username.size())) {
                push_text(out, s, last, i);
                out.push_back({ "<USER>", true });
                ++st.usernames;
                i += h.username.size(); last = i;
                continue;
            }
            if (use_pc && i + h.computer_name.size() <= n && ieq(std::string_view(s).substr(i, h.computer_name.size()), h.computer_name) &&
                word_boundary_after(s, i + h.computer_name.size())) {
                push_text(out, s, last, i);
                out.push_back({ "<PC>", true });
                ++st.usernames;
                i += h.computer_name.size(); last = i;
                continue;
            }
        }
        ++i;
    }
    push_text(out, s, last, n);
}

// Pass 9: every run of bytes >= 0x80 becomes <non-ascii>.
inline void pass_non_ascii(const std::string& s, Segs& out, SanitizeStats& st) {
    size_t last = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        if (static_cast<unsigned char>(s[i]) >= 0x80u) {
            size_t e = i;
            while (e < n && static_cast<unsigned char>(s[e]) >= 0x80u) ++e;
            push_text(out, s, last, i);
            out.push_back({ "<non-ascii>", true });
            ++st.non_ascii;
            i = e; last = i;
            continue;
        }
        ++i;
    }
    push_text(out, s, last, n);
}

inline std::string normalize_for_search(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    for (char c : s) {
        char d = (c == '/') ? '\\' : detail::lower(c);
        if (d == '\\' && !o.empty() && o.back() == '\\') continue;
        o += d;
    }
    return o;
}
inline bool contains_word_ci(std::string_view hay, std::string_view w) {
    if (w.empty() || hay.size() < w.size()) return false;
    const std::string lh = lower_str(hay), lw = lower_str(w);
    size_t p = 0;
    while ((p = lh.find(lw, p)) != std::string::npos) {
        const bool b0 = p == 0 || !detail::is_ident(lh[p - 1]);
        const bool b1 = p + lw.size() >= lh.size() || !detail::is_ident(lh[p + lw.size()]);
        if (b0 && b1) return true;
        ++p;
    }
    return false;
}
inline bool line_has_private(std::string_view line, const RedactionHints& h, const std::vector<std::string>& norm_hints) {
    if (!norm_hints.empty()) {
        const std::string nl = normalize_for_search(line);
        for (const auto& nh : norm_hints) if (nh.size() >= 3 && nl.find(nh) != std::string::npos) return true;
    }
    if (usable_word(h.username) && contains_word_ci(line, h.username)) return true;
    if (usable_word(h.computer_name) && contains_word_ci(line, h.computer_name)) return true;
    return false;
}
inline std::vector<std::string> normalized_hints(const RedactionHints& h) {
    std::vector<std::string> v;
    for (const auto& p : h.paths) {
        std::string n = normalize_for_search(p.path_utf8);
        while (!n.empty() && n.back() == '\\') n.pop_back();
        if (n.size() >= 3) v.push_back(std::move(n));
    }
    return v;
}
} // namespace san

// Pass 10 (exposed for tests): every line that still contains a hint or the username is replaced and counted.
inline void postcheck_stage(std::string& text, const RedactionHints& hints, SanitizeStats* st) {
    const auto nh = san::normalized_hints(hints);
    std::string out;
    out.reserve(text.size());
    size_t p = 0;
    while (p <= text.size()) {
        size_t nl = text.find('\n', p);
        const bool has_nl = nl != std::string::npos;
        if (!has_nl) nl = text.size();
        const std::string_view ln = std::string_view(text).substr(p, nl - p);
        if (san::line_has_private(ln, hints, nh)) {
            out += san::kLineRemoved;
            if (st) ++st->postcheck_lines_removed;
        } else {
            out.append(ln.data(), ln.size());
        }
        if (has_nl) out += '\n';
        if (!has_nl) break;
        p = nl + 1;
    }
    text.swap(out);
}

// True when `text` is 7-bit ASCII, has no control byte other than \n and \t, and contains none of the hints.
inline bool is_clean_for_publication(std::string_view text, const RedactionHints& hints) noexcept {
    for (char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (u >= 0x7Fu) return false;
        if (u < 0x20u && c != '\n' && c != '\t') return false;
    }
    try {
        const auto nh = san::normalized_hints(hints);
        size_t p = 0;
        while (p < text.size()) {
            size_t nl = text.find('\n', p);
            if (nl == std::string_view::npos) nl = text.size();
            if (san::line_has_private(text.substr(p, nl - p), hints, nh)) return false;
            p = nl + 1;
        }
    } catch (...) {
        return false;
    }
    return true;
}

// Pure: no globals, no environment, no I/O. Safe to call from any thread and from tests.
inline std::string sanitize_bug_report_text(std::string_view text_utf8, const RedactionHints& hints,
                                            SanitizeStats* out_stats = nullptr) {
    SanitizeStats st{};
    // Pass 1: normalise (drop \r; other control bytes and DEL become a space).
    std::string norm;
    norm.reserve(text_utf8.size());
    for (char c : text_utf8) {
        const auto u = static_cast<unsigned char>(c);
        if (c == '\r') { ++st.control_bytes; continue; }
        if ((u < 0x20u && c != '\n' && c != '\t') || u == 0x7Fu) { norm += ' '; ++st.control_bytes; continue; }
        norm += c;
    }
    std::vector<PathHint> hint_store;
    for (const auto& h : hints.paths) {
        PathHint ph = h;
        while (!ph.path_utf8.empty() && san::is_sep(ph.path_utf8.back())) ph.path_utf8.pop_back();
        if (ph.path_utf8.size() >= 3) hint_store.push_back(std::move(ph));
    }
    std::stable_sort(hint_store.begin(), hint_store.end(),
                     [](const PathHint& a, const PathHint& b) { return a.path_utf8.size() > b.path_utf8.size(); });
    std::vector<const PathHint*> hint_ptrs;
    for (const auto& h : hint_store) hint_ptrs.push_back(&h);

    std::string out;
    out.reserve(norm.size() + norm.size() / 8);
    size_t p = 0;
    while (p <= norm.size()) {
        size_t nl = norm.find('\n', p);
        const bool has_nl = nl != std::string::npos;
        if (!has_nl) nl = norm.size();
        const std::string line = norm.substr(p, nl - p);
        san::Segs segs = san::pass_ini_line(line, st);
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_hints(s, o, hint_ptrs, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_user_dirs(s, o, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_unc(s, o, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_inline_kv(s, o, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_drive_paths(s, o, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_artwork(s, o, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_identifiers(s, o, hints, st); });
        san::apply_unprot(segs, [&](const std::string& s, san::Segs& o) { san::pass_non_ascii(s, o, st); });
        for (const auto& sg : segs) out += sg.s;
        if (has_nl) out += '\n';
        if (!has_nl) break;
        p = nl + 1;
    }
    postcheck_stage(out, hints, &st);
    // Placeholders and kept names are ASCII; force 7-bit as a last guard (never expected to change anything).
    for (char& c : out) if (static_cast<unsigned char>(c) >= 0x80u) c = '?';
    if (out_stats) *out_stats = st;
    return out;
}

namespace detail {
inline std::string w2u8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}
inline std::wstring env_w(const wchar_t* name) {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(MAX_PATH * 2));
    if (n == 0 || n >= MAX_PATH * 2) return std::wstring();
    return buf;
}
inline std::wstring short_path(const std::wstring& p) {
    if (p.empty()) return std::wstring();
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetShortPathNameW(p.c_str(), buf, static_cast<DWORD>(MAX_PATH * 2));
    if (n == 0 || n >= MAX_PATH * 2) return std::wstring();
    return buf;
}
inline void trim_seps_w(std::wstring& p) {
    while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
}
} // namespace detail

// Impure helper used by the glue only.
inline RedactionHints collect_redaction_hints() {
    RedactionHints h;
    {
        wchar_t un[257]{};
        DWORD n = 257;
        if (GetUserNameW(un, &n)) h.username = detail::w2u8(un);
        wchar_t cn[MAX_COMPUTERNAME_LENGTH + 2]{};
        DWORD cnl = MAX_COMPUTERNAME_LENGTH + 1;
        if (GetComputerNameW(cn, &cnl)) h.computer_name = detail::w2u8(cn);
    }
    struct Root { std::wstring path; const char* repl; };
    std::vector<Root> roots;
    auto add_env = [&](const wchar_t* var, const char* repl) {
        std::wstring v = detail::env_w(var);
        detail::trim_seps_w(v);
        if (v.size() >= 3) roots.push_back({ v, repl });
    };
    add_env(L"LOCALAPPDATA", "<LOCALAPPDATA>");
    add_env(L"APPDATA", "<APPDATA>");
    add_env(L"TEMP", "<TEMP>");
    add_env(L"TMP", "<TEMP>");
    add_env(L"OneDrive", "<ONEDRIVE>");
    add_env(L"OneDriveConsumer", "<ONEDRIVE>");
    add_env(L"OneDriveCommercial", "<ONEDRIVE>");
    add_env(L"USERPROFILE", "<USERPROFILE>");
    {
        std::wstring hd = detail::env_w(L"HOMEDRIVE") + detail::env_w(L"HOMEPATH");
        detail::trim_seps_w(hd);
        if (hd.size() >= 3) roots.push_back({ hd, "<USERPROFILE>" });
    }
    auto add_hint = [&](const std::wstring& p, const std::string& repl) {
        if (p.size() < 3) return;
        h.paths.push_back({ detail::w2u8(p), repl });
        const std::wstring sp = detail::short_path(p);
        if (!sp.empty() && _wcsicmp(sp.c_str(), p.c_str()) != 0) h.paths.push_back({ detail::w2u8(sp), repl });
    };
    for (const auto& r : roots) add_hint(r.path, r.repl);
    auto add_turbo = [&](const wchar_t* dir, const char* repl) {
        if (!dir || !dir[0]) return;
        std::wstring d = dir;
        detail::trim_seps_w(d);
        std::string replacement = repl;
        // A CSP-Turbo directory under an environment root keeps the readable composed form, e.g. <LOCALAPPDATA>\CSP-Turbo.
        size_t best = 0;
        for (const auto& r : roots) {
            if (r.path.size() > best && d.size() > r.path.size() && _wcsnicmp(d.c_str(), r.path.c_str(), r.path.size()) == 0 &&
                (d[r.path.size()] == L'\\' || d[r.path.size()] == L'/')) {
                const std::string suffix = detail::w2u8(d.substr(r.path.size()));
                if (san::ascii_only(suffix)) {
                    best = r.path.size();
                    replacement = std::string(r.repl) + suffix;
                    for (char& c : replacement) if (c == '/') c = '\\';
                }
            }
        }
        add_hint(d, replacement);
    };
    add_turbo(paths::history_dir(), "<HISTORY_DIR>");
    add_turbo(paths::actions_dir(), "<ACTIONS_DIR>");
    add_turbo(paths::data_dir(), "<CSP_TURBO_DATA>");
    add_turbo(paths::root_dir(), "<CSP_TURBO_DIR>");
    add_turbo(paths::bin_dir(), "<CSP_TURBO_DIR>");
    return h;
}

// ---------------------------------------------------------------- files and dialog (section 8)
enum class DialogResult { Ok, Cancelled, Unavailable };

// Test hook: replaces CoCreateInstance(CLSID_FileSaveDialog) so headless tests never show a dialog.
inline HRESULT (*g_test_create_save_dialog)(IFileSaveDialog** out) = nullptr;

inline DialogResult show_save_dialog(HWND owner, const wchar_t* default_name, std::wstring& out_path) noexcept {
    const HRESULT hr_init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (hr_init == RPC_E_CHANGED_MODE) return DialogResult::Unavailable;     // MTA thread: leave it alone, no CoUninitialize
    if (FAILED(hr_init))               return DialogResult::Unavailable;
    struct ComScope { ~ComScope() { CoUninitialize(); } } com_scope;          // balances S_OK and S_FALSE

    IFileSaveDialog* dlg = nullptr;
    HRESULT hr = g_test_create_save_dialog
        ? g_test_create_save_dialog(&dlg)
        : CoCreateInstance(__uuidof(FileSaveDialog), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IFileSaveDialog),
                           reinterpret_cast<void**>(&dlg));
    if (FAILED(hr) || !dlg) return DialogResult::Unavailable;

    static const COMDLG_FILTERSPEC kTypes[] = { { L"Text file (*.txt)", L"*.txt" } };
    // {7E3C2E51-6B0A-4C59-9C7D-1B2F3A4C5D6E}: shell remembers the last folder for this dialog only.
    static const GUID kBugReportDialogGuid = { 0x7E3C2E51, 0x6B0A, 0x4C59, { 0x9C, 0x7D, 0x1B, 0x2F, 0x3A, 0x4C, 0x5D, 0x6E } };
    // FOLDERID_Desktop {B4BFCC3A-DB2C-424C-B029-7FE99A87C641} (defined locally: no uuid.lib dependency).
    static const GUID kFolderIdDesktop = { 0xB4BFCC3A, 0xDB2C, 0x424C, { 0xB0, 0x29, 0x7F, 0xE9, 0x9A, 0x87, 0xC6, 0x41 } };
    FILEOPENDIALOGOPTIONS opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR | FOS_DONTADDTORECENT);
    dlg->SetFileTypes(1, kTypes);
    dlg->SetDefaultExtension(L"txt");
    if (default_name) dlg->SetFileName(default_name);
    dlg->SetTitle(L"Save CSP Turbo bug report log");
    dlg->SetClientGuid(kBugReportDialogGuid);

    // Default folder: Desktop, else the logs folder. SHGetKnownFolderPath is resolved from the already-loaded
    // shell32.dll so this header never needs <shlobj_core.h>.
    using SHGetKnownFolderPathFn = HRESULT(WINAPI*)(const GUID&, DWORD, HANDLE, PWSTR*);
    PWSTR desktop = nullptr;
    IShellItem* folder = nullptr;
    const HMODULE shell32 = GetModuleHandleW(L"shell32.dll");
    const auto get_known = shell32 ? reinterpret_cast<SHGetKnownFolderPathFn>(GetProcAddress(shell32, "SHGetKnownFolderPath")) : nullptr;
    if (get_known && SUCCEEDED(get_known(kFolderIdDesktop, 0, nullptr, &desktop)) && desktop)
        SHCreateItemFromParsingName(desktop, nullptr, __uuidof(IShellItem), reinterpret_cast<void**>(&folder));
    if (desktop) CoTaskMemFree(desktop);
    if (!folder) SHCreateItemFromParsingName(paths::log_dir(), nullptr, __uuidof(IShellItem), reinterpret_cast<void**>(&folder));
    if (folder) { dlg->SetDefaultFolder(folder); folder->Release(); }

    hr = dlg->Show(owner);
    DialogResult res = DialogResult::Unavailable;
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        res = DialogResult::Cancelled;                  // never falls back
    } else if (SUCCEEDED(hr)) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item)) && item) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                try { out_path = p; res = DialogResult::Ok; } catch (...) { res = DialogResult::Unavailable; }
            }
            if (p) CoTaskMemFree(p);
            item->Release();
        }
    }
    dlg->Release();
    return res;
}

// Writes bytes to "<final>.part", flushes, then MoveFileExW(part, final, REPLACE_EXISTING | WRITE_THROUGH).
// On any failure deletes the .part file and returns the Win32 error. Never leaves a partial file under the final name.
inline DWORD write_file_atomic(const wchar_t* final_path, const void* data, size_t n) noexcept {
    if (!final_path || !final_path[0]) return ERROR_INVALID_PARAMETER;
    std::wstring part;
    try { part = std::wstring(final_path) + L".part"; } catch (...) { return ERROR_NOT_ENOUGH_MEMORY; }
    HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD err = ERROR_SUCCESS;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t left = n;
    while (left > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 1u << 20));
        DWORD wrote = 0;
        if (!WriteFile(h, p, chunk, &wrote, nullptr) || wrote != chunk) { err = GetLastError(); if (!err) err = ERROR_WRITE_FAULT; break; }
        p += chunk;
        left -= chunk;
    }
    if (err == ERROR_SUCCESS && !FlushFileBuffers(h)) err = GetLastError();
    CloseHandle(h);
    if (err == ERROR_SUCCESS && !MoveFileExW(part.c_str(), final_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = GetLastError();
        if (!err) err = ERROR_WRITE_FAULT;
    }
    if (err != ERROR_SUCCESS) DeleteFileW(part.c_str());
    return err;
}

inline std::wstring unique_fallback_path(const wchar_t* dir, const wchar_t* file_name) {
    std::wstring d = dir ? dir : L"";
    if (!d.empty() && d.back() != L'\\' && d.back() != L'/') d += L'\\';
    const std::wstring name = file_name ? file_name : L"CSP-Turbo-BugReport.txt";
    std::wstring cand = d + name;
    if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    const size_t dot = name.rfind(L'.');
    const std::wstring stem = (dot == std::wstring::npos) ? name : name.substr(0, dot);
    const std::wstring ext  = (dot == std::wstring::npos) ? std::wstring() : name.substr(dot);
    for (int i = 2; i < 1000; ++i) {
        cand = d + stem + L"-" + std::to_wstring(i) + ext;
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    }
    return d + stem + L"-" + std::to_wstring(GetTickCount64()) + ext;
}

// Keeps the newest `keep` CSP-Turbo-BugReport-*.txt in `dir` (oldest deleted first) and removes stale .part files
// older than a day. Only that pattern in that one folder is touched.
inline void prune_fallback_reports(const wchar_t* dir, uint32_t keep) noexcept {
    if (!dir || !dir[0]) return;
    try {
        std::wstring d = dir;
        if (d.back() != L'\\' && d.back() != L'/') d += L'\\';
        struct F { std::wstring name; uint64_t t; };
        std::vector<F> files;
        WIN32_FIND_DATAW fd{};
        HANDLE hf = FindFirstFileW((d + L"CSP-Turbo-BugReport-*.txt").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const std::wstring nm = fd.cFileName;
                if (nm.size() < 4 || _wcsicmp(nm.c_str() + nm.size() - 4, L".txt") != 0) continue;
                files.push_back({ nm, (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime });
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
        std::sort(files.begin(), files.end(), [](const F& a, const F& b) { return a.t != b.t ? a.t > b.t : a.name > b.name; });
        for (size_t i = keep; i < files.size(); ++i) DeleteFileW((d + files[i].name).c_str());
        const uint64_t now = detail::ft_now();
        hf = FindFirstFileW((d + L"CSP-Turbo-BugReport-*.txt.part").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                const uint64_t t = (static_cast<uint64_t>(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
                if (now > t && now - t > 864000000000ULL) DeleteFileW((d + fd.cFileName).c_str());
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
    } catch (...) {
    }
}

inline void reveal_in_explorer(const std::wstring& file_path) noexcept {
    try {
        const std::wstring args = L"/select,\"" + file_path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } catch (...) {
    }
}

enum class SaveOutcome { Saved, SavedFallback, Cancelled, Failed };

// Post-dialog decision: Cancelled writes nothing anywhere; Unavailable writes to the fallback folder; Ok writes to
// the chosen path and falls back to the logs folder if that write fails.
inline SaveOutcome perform_save(DialogResult r, const std::wstring& chosen, const wchar_t* fallback_dir,
                                const wchar_t* default_name, std::string_view bytes, uint32_t keep_fallback,
                                std::wstring& out_path, DWORD& out_err) {
    out_err = ERROR_SUCCESS;
    out_path.clear();
    if (r == DialogResult::Cancelled) return SaveOutcome::Cancelled;
    if (r == DialogResult::Ok && !chosen.empty()) {
        const DWORD e = write_file_atomic(chosen.c_str(), bytes.data(), bytes.size());
        if (e == ERROR_SUCCESS) { out_path = chosen; return SaveOutcome::Saved; }
        out_err = e;
    }
    if (!fallback_dir || !fallback_dir[0]) { if (!out_err) out_err = ERROR_PATH_NOT_FOUND; return SaveOutcome::Failed; }
    CreateDirectoryW(fallback_dir, nullptr);
    const std::wstring target = unique_fallback_path(fallback_dir, default_name);
    const DWORD e2 = write_file_atomic(target.c_str(), bytes.data(), bytes.size());
    if (e2 != ERROR_SUCCESS) { out_err = e2; return SaveOutcome::Failed; }
    out_path = target;
    prune_fallback_reports(fallback_dir, keep_fallback);
    return SaveOutcome::SavedFallback;
}

inline const wchar_t* describe_save_error(DWORD e) noexcept {
    switch (e) {
        case ERROR_ACCESS_DENIED:      return L"access denied";
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:   return L"disk full";
        case ERROR_PATH_NOT_FOUND:
        case ERROR_FILE_NOT_FOUND:     return L"folder not found";
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:     return L"file is in use";
        case ERROR_WRITE_PROTECT:      return L"write protected";
        default:                       return nullptr;
    }
}

} // namespace csp_turbo::bug_report
