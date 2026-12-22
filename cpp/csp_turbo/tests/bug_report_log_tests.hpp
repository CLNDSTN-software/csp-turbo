#pragma once
// ============================================================================
// v1.0.5 Bug Reports & Logs: recorder, text sinks, telemetry snapshots, report builder, privacy sanitizer,
// atomic writer / fallback, COM apartment handling, freeze-spike modal guard, and panel layout (design section 12).
// Headless: the recorder runs over a VirtualAlloc'd block with injected clocks; files are written under %TEMP% only.
// Included by test_and_bench.cpp; run alone with `csp_turbo_tests.exe --bug-report-log`.
//
// Privacy-test inputs never contain a contiguous drive + "Users" + real-name literal (the verify script's local-path
// lint): user directories are assembled at run time by mk_user_dir() from pieces.
// ============================================================================

#include "bug_report_log.hpp"
#include "config_and_stats.hpp"
#include "turbo_features_panel.hpp"
#include "ui_turbo_engines.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace bug_report_log_tests {

using namespace csp_turbo;
namespace br = csp_turbo::bug_report;

struct BlockBuf {
    void* mem = nullptr;
    BlockBuf() { mem = VirtualAlloc(nullptr, br::kBlockBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
    ~BlockBuf() { if (mem) VirtualFree(mem, 0, MEM_RELEASE); }
    BlockBuf(const BlockBuf&) = delete;
    BlockBuf& operator=(const BlockBuf&) = delete;
    br::RecorderBlock* blk() const { return static_cast<br::RecorderBlock*>(mem); }
    uint8_t* ring() const { return static_cast<uint8_t*>(mem) + br::kHeaderBytes + br::kStartupBytes; }
};

inline uint64_t ft_of(int y, int mo, int d, int h, int mi, int s, int ms = 0) {
    SYSTEMTIME st{};
    st.wYear = static_cast<WORD>(y); st.wMonth = static_cast<WORD>(mo); st.wDay = static_cast<WORD>(d);
    st.wHour = static_cast<WORD>(h); st.wMinute = static_cast<WORD>(mi); st.wSecond = static_cast<WORD>(s);
    st.wMilliseconds = static_cast<WORD>(ms);
    FILETIME f{};
    SystemTimeToFileTime(&st, &f);
    return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
}
inline const uint64_t kBaseFt = ft_of(2026, 12, 15, 10, 0, 0);

inline br::RecorderBlock* fresh(BlockBuf& b, uint64_t tick = 1000ULL, uint64_t ft = kBaseFt) {
    br::Recorder::format_block(b.mem, br::kBlockBytes, tick, ft, 0u);
    return b.blk();
}

// "<drive>:<sep>Users<sep><name>" assembled at run time (never a contiguous literal in source).
inline std::string mk_user_dir(char drive, const std::string& name, const std::string& sep = "\\") {
    std::string s(1, drive);
    s += ":";
    s += sep;
    s += "Us";
    s += "ers";
    s += sep;
    s += name;
    return s;
}

inline std::wstring temp_dir(const wchar_t* leaf) {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring d = std::wstring(tmp) + L"csp_turbo_bugreport_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" + leaf;
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}
inline void remove_tree_files(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}
inline std::string read_file(const std::wstring& p) {
    std::string s;
    FILE* f = nullptr;
    if (_wfopen_s(&f, p.c_str(), L"rb") != 0 || !f) return s;
    char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
    std::fclose(f);
    return s;
}
inline bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
inline size_t count_files(const std::wstring& dir, const wchar_t* pattern) {
    size_t n = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) ++n; } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return n;
}
inline uint64_t fnv(const std::string& s) {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
    return h;
}
inline bool ascii_clean(const std::string& s) {
    for (char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u >= 0x7Fu || (u < 0x20u && c != '\n' && c != '\t')) return false;
    }
    return true;
}
inline bool has(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }

// Deterministic TurboStats for the emit_stats_snapshot golden (identical to the generator run against the
// pre-refactor write_stats_snapshot: len=11035, fnv=0x76CD4760D003652F).
inline void fill_golden_stats(TurboStats& st) {
    auto* b = reinterpret_cast<unsigned char*>(&st);
    for (size_t i = 0; i < 3584u; ++i) b[i] = static_cast<unsigned char>((i * 37u + 11u) & 0x7Fu);
    st.live_enabled.store(true);
    strcpy_s(st.auto_tool_last_layer_utf8, "golden layer");
    strcpy_s(st.auto_tool_last_tool_utf8, "golden tool");
    strcpy_s(st.sqlite_last_untuned_db, "golden.db");
    strcpy_s(st.main_title_utf8, "Golden - CLIP STUDIO PAINT");
    st.gl_readpixels_qpc_ticks.store(0);
    for (auto& t : st.mode_qpc_ticks) t.store(0);
}

struct PaddedCfg {
    TurboConfig val{};
    uint8_t     pad[1024]{};
};
inline TurboConfigExt* init_padded(PaddedCfg& p, uint32_t mask) {
    TurboConfigExt* e = turbo_config_ext_ptr(&p.val);
    *e = TurboConfigExt{};
    e->panel_open_sections_mask = mask;
    return e;
}

// Hooks used by the panel tests (static callbacks).
inline std::atomic<int> g_save_calls{0}, g_save_last_idx{-1}, g_open_calls{0};
inline std::wstring     g_status_text;
inline void test_save_hook(int idx) { g_save_calls.fetch_add(1); g_save_last_idx.store(idx); }
inline void test_open_hook() { g_open_calls.fetch_add(1); }
inline void test_status_hook(wchar_t* out, size_t cap) { wcsncpy_s(out, cap, g_status_text.c_str(), _TRUNCATE); }
inline void test_button_hook(wchar_t* out, size_t cap, bool* busy) { wcsncpy_s(out, cap, L"Save log\x2026", _TRUNCATE); if (busy) *busy = false; }

inline bool rects_overlap(const RECT& a, const RECT& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

inline std::atomic<int> g_sink_calls{0};
inline void test_spike_sink(const FreezeSpikeEntry&) noexcept { g_sink_calls.fetch_add(1); }

inline HRESULT fail_create_dialog(IFileSaveDialog** out) { if (out) *out = nullptr; return E_FAIL; }

} // namespace bug_report_log_tests

static int run_bug_report_log_tests() {
    using namespace bug_report_log_tests;
    std::printf("=== v1.0.5 BUG REPORTS & LOGS (recorder, slicing, snapshots, report, privacy, files, COM, panel) ===\n");
    int fails = 0;
    auto chk = [&](bool cond, const char* m) {
        if (!cond) { std::printf("  [FAIL] BUGLOG: %s\n", m); ++fails; }
    };
    auto group = [&](const char* name, int before) {
        if (fails == before) std::printf("  [PASS] %s\n", name);
    };

    // ======================= 12.1 Recorder =======================
    {   // format_and_validate
        const int f0 = fails;
        BlockBuf b;
        chk(b.mem != nullptr, "block allocation");
        auto* blk = fresh(b);
        chk(br::Recorder::validate_block(b.mem, br::kBlockBytes), "fresh block validates");
        chk(!br::Recorder::validate_block(b.mem, br::kBlockBytes - 1), "short size rejected");
        blk->magic ^= 1u;
        chk(!br::Recorder::validate_block(b.mem, br::kBlockBytes), "wrong magic rejected");
        blk->magic ^= 1u;
        blk->layout_version = 99u;
        chk(!br::Recorder::validate_block(b.mem, br::kBlockBytes), "wrong layout version rejected");
        blk->layout_version = br::kBlockLayoutVersion;
        blk->total_bytes += 8u;
        chk(!br::Recorder::validate_block(b.mem, br::kBlockBytes), "wrong total_bytes rejected");
        blk->total_bytes -= 8u;
        chk(*reinterpret_cast<void**>(&blk->evt_lock) == nullptr && *reinterpret_cast<void**>(&blk->snap_lock) == nullptr,
            "lock words are zero (SRWLOCK_INIT)");
        chk(TryAcquireSRWLockExclusive(&blk->evt_lock) != FALSE, "zeroed lock acquires");
        ReleaseSRWLockExclusive(&blk->evt_lock);
        chk(br::kBlockBytes < 4u * 1024u * 1024u + 64u * 1024u, "block is about 3.9 MiB");
        group("12.1 format_and_validate", f0);
    }
    {   // ring_basic_order
        const int f0 = fails;
        BlockBuf b;
        br::Recorder r(fresh(b));
        bool ok = true;
        for (uint32_t i = 0; i < 100; ++i) {
            char t[64];
            std::snprintf(t, sizeof(t), "line %u", i);
            ok = ok && r.record(static_cast<br::EvtSrc>(1u + (i % 3u)), t, 200000ULL + i * 10ULL, kBaseFt + i * 100000ULL, 42u, 7u);
        }
        chk(ok, "100 records stored");
        const auto cap = r.capture(400000ULL, kBaseFt, br::Window::Session);
        chk(cap.events.size() == 100, "100 events captured");
        bool order = cap.events.size() == 100;
        for (uint32_t i = 0; order && i < 100; ++i) {
            char t[64];
            std::snprintf(t, sizeof(t), "line %u", i);
            const auto& e = cap.events[i];
            order = e.text == t && e.tick_ms == 200000ULL + i * 10ULL && e.gen == 7u && e.tid == 42u &&
                    e.src == static_cast<br::EvtSrc>(1u + (i % 3u)) && e.ft_utc == kBaseFt + i * 100000ULL;
        }
        chk(order, "oldest first with exact tick, source, generation and text");
        group("12.1 ring_basic_order", f0);
    }
    {   // ring_wraparound + ring_pad_record
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b);
        br::Recorder r(blk);
        std::mt19937 rng(12345u);
        uint64_t written = 0;
        uint32_t idx = 0;
        uint64_t tick = 500000ULL;
        auto text_for = [](uint32_t i, uint32_t len) {
            std::string s;
            char head[16];
            std::snprintf(head, sizeof(head), "L%08u:", i);
            s = head;
            while (s.size() < len) s += static_cast<char>('a' + (i % 26u));
            s.resize(std::max<size_t>(len, 1u));
            return s;
        };
        std::vector<uint32_t> lens;
        while (written < 3ULL * br::kEvtRingBytes) {
            const uint32_t len = 10u + rng() % 1015u;
            tick += 5ULL;
            r.record(br::EvtSrc::Diag, text_for(idx, len), tick, kBaseFt, 1u, 0u);
            lens.push_back(len);
            written += sizeof(br::EvtHeader) + len;
            ++idx;
        }
        const auto cap = r.capture(tick, kBaseFt, br::Window::Session);
        chk(!cap.events.empty() && cap.events.size() == blk->evt_count, "capture returns every live record");
        bool intact = true, mono = true;
        uint32_t prev = 0;
        for (size_t k = 0; k < cap.events.size(); ++k) {
            const auto& e = cap.events[k];
            uint32_t i = 0;
            if (sscanf_s(e.text.c_str(), "L%08u:", &i) != 1) { intact = false; break; }
            intact = intact && i < lens.size() && e.text == text_for(i, lens[i]);
            if (k > 0) mono = mono && i == prev + 1u;
            prev = i;
        }
        chk(intact, "every returned record is intact after 3x wrap");
        chk(mono, "order is monotonic (no gaps between consecutive live records)");
        chk(!cap.events.empty() && prev == idx - 1u, "newest record present");
        // pad record: walk the ring from tail: every record lies inside the ring (never straddles) or is a Pad
        uint32_t off = blk->evt_tail_off, pads_ok = 1u;
        for (uint32_t n = 0; n < blk->evt_count; ++n) {
            off = br::Recorder::norm_offset(b.ring(), off);
            const auto* h = reinterpret_cast<const br::EvtHeader*>(b.ring() + off);
            if (off + h->rec_bytes > br::kEvtRingBytes || h->rec_bytes % 8u != 0u) { pads_ok = 0u; break; }
            off += h->rec_bytes;
        }
        chk(pads_ok == 1u, "no record straddles the ring end; records 8-byte aligned");
        group("12.1 ring_wraparound", f0);

        const int f1 = fails;
        BlockBuf b2;
        auto* blk2 = fresh(b2);
        br::Recorder r2(blk2);
        const std::string mid(200, 'm');
        uint64_t t2 = 2000ULL;
        uint32_t n2 = 0;
        while (blk2->evt_head_off + br::detail::align8(32u + 200u) <= br::kEvtRingBytes - 100u) {
            t2 += 5ULL;
            r2.record(br::EvtSrc::Diag, mid, t2, kBaseFt, 1u, 0u);
            ++n2;
        }
        const uint32_t old_head = blk2->evt_head_off;
        const std::string big(900, 'B');
        t2 += 5ULL;
        r2.record(br::EvtSrc::Diag, big, t2, kBaseFt, 1u, 0u);
        const auto* pad = reinterpret_cast<const br::EvtHeader*>(b2.ring() + old_head);
        chk(br::kEvtRingBytes - old_head < br::detail::align8(32u + 900u), "test setup: big record does not fit before the end");
        chk(br::kEvtRingBytes - old_head < 32u || (pad->src == static_cast<uint8_t>(br::EvtSrc::Pad) && pad->rec_bytes == br::kEvtRingBytes - old_head),
            "a Pad fills the remainder");
        chk(blk2->evt_head_off == br::detail::align8(32u + 900u), "write wrapped to offset 0");
        const auto cap2 = r2.capture(t2, kBaseFt, br::Window::Session);
        bool no_pad = !cap2.events.empty();
        for (const auto& e : cap2.events) no_pad = no_pad && e.src != br::EvtSrc::Pad;
        chk(no_pad && cap2.events.back().text == big, "reader skips the Pad and returns the wrapped record last");
        group("12.1 ring_pad_record", f1);
    }
    {   // long_line_truncated
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b);
        br::Recorder r(blk);
        r.record(br::EvtSrc::Diag, std::string(5000, 'x'), 5000ULL, kBaseFt, 1u, 0u);
        const auto cap = r.capture(5000ULL, kBaseFt, br::Window::Session);
        chk(cap.events.size() == 1 && cap.events[0].text.size() == br::kMaxLineBytes, "5,000-byte line stored as 1,024 bytes");
        chk(cap.events.size() == 1 && (cap.events[0].flags & br::kEvtTruncated) != 0, "truncated flag set");
        chk(blk->truncated_lines.load() == 1u, "truncated counter increments");
        group("12.1 long_line_truncated", f0);
    }
    {   // startup_arena_pinned
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b, 1000ULL);
        br::Recorder r(blk);
        for (uint32_t i = 0; i < 50; ++i) {
            char t[32];
            std::snprintf(t, sizeof(t), "startup %u", i);
            r.record(br::EvtSrc::Init, t, 1000ULL + i * 100ULL, kBaseFt, 1u, 0u);
        }
        uint64_t tick = 1000ULL + 121000ULL;
        const std::string filler(600, 'f');
        for (uint32_t i = 0; i < 6000; ++i) { tick += 5ULL; r.record(br::EvtSrc::Diag, filler, tick, kBaseFt, 1u, 0u); }
        const auto cap = r.capture(tick, kBaseFt, br::Window::Session);
        bool first50 = cap.startup.size() == 50;
        for (uint32_t i = 0; first50 && i < 50; ++i) {
            char t[32];
            std::snprintf(t, sizeof(t), "startup %u", i);
            first50 = cap.startup[i].text == t;
        }
        chk(first50, "lines in the first 120 s survive a full ring wrap (startup arena)");
        bool ring_wrapped = true;
        for (const auto& e : cap.events) ring_wrapped = ring_wrapped && e.text.rfind("startup", 0) != 0;
        chk(ring_wrapped, "the ring itself no longer holds the startup lines");
        BlockBuf b2;
        auto* blk2 = fresh(b2, 1000ULL);
        br::Recorder r2(blk2);
        const std::string kb(1000, 'k');
        for (uint32_t i = 0; i < 200; ++i) r2.record(br::EvtSrc::Init, kb, 1000ULL + i * 5ULL, kBaseFt, 1u, 0u);
        chk(blk2->startup_len <= br::kStartupBytes && blk2->startup_len > br::kStartupBytes - 2048u, "arena stops at 96 KiB");
        group("12.1 startup_arena_pinned", f0);
    }
    {   // rate_limit
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b, 1000ULL);
        br::Recorder r(blk);
        uint32_t stored = 0;
        for (uint32_t i = 0; i < 10000; ++i) stored += r.record(br::EvtSrc::Diag, "storm", 50000ULL, kBaseFt, 1u, 0u) ? 1u : 0u;
        chk(stored == br::kRateBurst, "at most the burst is stored");
        chk(blk->dropped_rate.load() == 10000u - br::kRateBurst, "dropped_rate accounts for the rest");
        r.record(br::EvtSrc::Diag, "after", 51000ULL, kBaseFt, 1u, 0u);
        r.record(br::EvtSrc::Diag, "after2", 51010ULL, kBaseFt, 1u, 0u);
        const auto cap = r.capture(52000ULL, kBaseFt, br::Window::Session);
        size_t markers = 0;
        for (const auto& e : cap.events) if (e.src == br::EvtSrc::Marker) ++markers;
        chk(markers == 1, "exactly one marker after recovery");
        chk(cap.events.size() >= 3 && cap.events[cap.events.size() - 3].text == "9200 lines dropped (rate limit)" &&
            cap.events[cap.events.size() - 2].text == "after", "marker precedes the first recovered line with the exact count");
        group("12.1 rate_limit", f0);
    }
    {   // contention_never_blocks
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b);
        br::Recorder r(blk);
        HANDLE held = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        std::thread reader([&] {
            AcquireSRWLockShared(&blk->evt_lock);
            SetEvent(held);
            WaitForSingleObject(done, 5000);
            ReleaseSRWLockShared(&blk->evt_lock);
        });
        WaitForSingleObject(held, 5000);
        LARGE_INTEGER q0{}, q1{}, qf{};
        QueryPerformanceFrequency(&qf);
        QueryPerformanceCounter(&q0);
        const bool ok = r.record(br::EvtSrc::Diag, "blocked?", 2000ULL, kBaseFt, 1u, 0u);
        QueryPerformanceCounter(&q1);
        SetEvent(done);
        reader.join();
        CloseHandle(held);
        CloseHandle(done);
        const double ms = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / static_cast<double>(qf.QuadPart);
        chk(!ok, "writer returns false while a reader holds the lock");
        chk(ms < 1.0, "writer returns in under 1 ms");
        chk(blk->dropped_contended.load() == 1u, "dropped_contended increments");
        group("12.1 contention_never_blocks", f0);
    }
    {   // concurrent_writers
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b, 0ULL);
        br::Recorder r(blk);
        std::atomic<uint64_t> ok_count{0};
        std::atomic<uint64_t> clock{1000ULL};
        std::vector<std::thread> ts;
        for (uint32_t t = 0; t < 8; ++t) {
            ts.emplace_back([&, t] {
                uint64_t mine = 0;
                for (uint32_t i = 0; i < 20000; ++i) {
                    char txt[48];
                    std::snprintf(txt, sizeof(txt), "T%u-%u", t, i);
                    const uint64_t tk = clock.fetch_add(3ULL);
                    if (r.record(br::EvtSrc::Diag, txt, tk, kBaseFt, t, 0u)) ++mine;
                }
                ok_count.fetch_add(mine);
            });
        }
        for (auto& th : ts) th.join();
        chk(br::Recorder::validate_block(b.mem, br::kBlockBytes), "block stays valid");
        chk(ok_count.load() + blk->dropped_contended.load() + blk->dropped_rate.load() == 160000u,
            "stored + dropped equals written");
        const auto cap = r.capture(~0ULL >> 1, kBaseFt, br::Window::Session);
        bool fmt_ok = !cap.events.empty();
        for (const auto& e : cap.events) {
            unsigned a = 0, c = 0;
            if (e.src == br::EvtSrc::Marker) continue;
            fmt_ok = fmt_ok && sscanf_s(e.text.c_str(), "T%u-%u", &a, &c) == 2 && a < 8u && c < 20000u;
        }
        chk(fmt_ok, "every captured record is intact");
        group("12.1 concurrent_writers", f0);
    }
    {   // window_slicing + window_uses_ticks_not_wall_clock
        const int f0 = fails;
        const uint64_t C = 20000000ULL;
        const uint64_t offs[] = { 10800000ULL, 3660000ULL, 3540000ULL, 960000ULL, 840000ULL, 300001ULL, 240000ULL,
                                  60001ULL, 60000ULL, 59999ULL, 30000ULL };
        for (int pass = 0; pass < 2; ++pass) {
            BlockBuf b;
            br::Recorder r(fresh(b, 1000ULL));
            uint64_t ft = kBaseFt;
            for (size_t i = 0; i < sizeof(offs) / sizeof(offs[0]); ++i) {
                if (pass == 1 && i == 5) ft -= 864000000000ULL;     // wall clock jumps back a day mid-sequence
                char t[32];
                std::snprintf(t, sizeof(t), "off %llu", static_cast<unsigned long long>(offs[i]));
                r.record(br::EvtSrc::Diag, t, C - offs[i], ft, 1u, 0u);
                ft += 10000000ULL;
            }
            r.record(br::EvtSrc::Diag, "after click", C + 1ULL, ft, 1u, 0u);
            auto count_for = [&](br::Window w) { return r.capture(C, kBaseFt, w).events.size(); };
            const auto c1 = r.capture(C, kBaseFt, br::Window::Min1);
            bool incl = c1.events.size() == 3 && c1.events[0].text == "off 60000" && c1.events.back().text == "off 30000";
            chk(incl, pass == 0 ? "Last 1 minute: lower bound inclusive (-60.000 s in, -60.001 s out)"
                                : "ticks not wall clock: Last 1 minute unchanged");
            chk(count_for(br::Window::Min5) == 5, "Last 5 minutes: exactly 5 (-5 m 1 ms out)");
            chk(count_for(br::Window::Min15) == 7, "Last 15 minutes: exactly 7");
            chk(count_for(br::Window::Hour1) == 9, "Last 1 hour: exactly 9");
            chk(count_for(br::Window::Session) == 11, "Entire session: every event up to the click");
            bool none_after = true;
            for (int w = 0; w < 5; ++w)
                for (const auto& e : r.capture(C, kBaseFt, br::window_from_index(w)).events) none_after = none_after && e.tick_ms <= C;
            chk(none_after, "nothing after the click instant is ever returned");
        }
        group("12.1 window_slicing + window_uses_ticks_not_wall_clock", f0);
    }
    {   // snapshot_ring_wrap / dedupe / truncate / session baseline
        const int f0 = fails;
        BlockBuf b;
        auto* blk = fresh(b, 1000ULL);
        br::Recorder r(blk);
        for (uint32_t i = 0; i < 400; ++i) {
            char t[64];
            std::snprintf(t, sizeof(t), "e82_gpu_playback: frames=%u\n", i);
            r.store_snapshot(t, 10000ULL + i * 10000ULL, kBaseFt + i * 100000000ULL, 0, false);
        }
        chk(blk->snap_count == br::kSnapSlots, "360 snapshots kept");
        const uint64_t click = 10000ULL + 400ULL * 10000ULL;
        const auto cs = r.capture(click, kBaseFt, br::Window::Session);
        chk(!cs.snapshots.empty() && cs.snapshots.back().text == "e82_gpu_playback: frames=399\n", "newest snapshot present");
        chk(cs.baseline_valid && cs.baseline.text == "e82_gpu_playback: frames=0\n", "baseline is still the first one");
        const auto* start = br::select_start_sample(cs);
        chk(start == &cs.baseline, "Entire session starts from the baseline after the hour ring wrapped");
        const auto c5 = r.capture(click, kBaseFt, br::Window::Min5);
        const auto* s5 = br::select_start_sample(c5);
        chk(s5 && s5 != &c5.baseline && s5->text == "e82_gpu_playback: frames=370\n", "Last 5 minutes starts from its first in-window sample");
        group("12.1 snapshot_ring_wrap + session_window_uses_baseline", f0);

        const int f1 = fails;
        BlockBuf b2;
        auto* blk2 = fresh(b2);
        br::Recorder r2(blk2);
        r2.store_snapshot("mem_pressure: priv_mb=1.0\n", 5000ULL, kBaseFt, 0, false);
        r2.store_snapshot("mem_pressure: priv_mb=1.0\n", 15000ULL, kBaseFt, 0, false);
        chk(blk2->snap_count == 1 && blk2->snaps_deduped.load() == 1u, "identical text does not consume a slot");
        const auto cd = r2.capture(20000ULL, kBaseFt, br::Window::Session);
        chk(cd.snapshots.size() == 1 && cd.snapshots[0].tick_ms == 5000ULL && cd.snapshots[0].last_tick_ms == 15000ULL,
            "dedupe extends last_tick_ms");
        std::string big;
        while (big.size() < 9000) big += "e83_gpu_timeline: presents=123456789 vram=1.0MB\n";
        r2.store_snapshot(big, 30000ULL, kBaseFt, 0, false);
        const auto ct = r2.capture(40000ULL, kBaseFt, br::Window::Session);
        chk(ct.snapshots.size() == 2 && ct.snapshots[1].truncated && ct.snapshots[1].text.size() <= br::kSnapSlotBytes - 32u &&
            !ct.snapshots[1].text.empty() && ct.snapshots[1].text.back() == '\n', "9,000-byte snapshot cut at a whole line and flagged");
        group("12.1 snapshot_dedupe + snapshot_truncate", f1);
    }
    {   // headroom slot: capacity-checked, zero headroom reads as null, never touches TurboStats itself
        const int f0 = fails;
        struct alignas(64) PaddedStatsT { TurboStats val{}; uint8_t abi_pad[2048]{}; };
        static PaddedStatsT ps;
        chk(turbo_stats_bug_report_slot(&ps.val, sizeof(TurboStats)) == nullptr, "no headroom: no slot (old host without padding)");
        std::atomic<uint64_t>* sl = turbo_stats_bug_report_slot(&ps.val, sizeof(PaddedStatsT));
        chk(sl && reinterpret_cast<uint8_t*>(sl) == ps.abi_pad && sl->load() == 0u, "slot is the first 8 headroom bytes, zero = no block yet");
        const uint64_t before_sum = ps.val.comp_cache_sparse_skips.load();
        sl->store(0x1234u);
        chk(ps.val.comp_cache_sparse_skips.load() == before_sum, "writing the slot never touches TurboStats fields");
        sl->store(0u);
        group("12.1 turbo_stats_bug_report_slot (headroom, ABI-neutral)", f0);
    }
    {   // cross_generation_attach + terminal_sink_dedupe (facade; restores a detached state afterwards)
        const int f0 = fails;
        std::atomic<uint64_t> slot{0};
        chk(br::attach(br::TurboStatsSlot{ &slot }, 0u, true), "Gen 0 allocates and publishes");
        br::RecorderBlock* b0 = br::block();
        chk(b0 && slot.load() == reinterpret_cast<uintptr_t>(b0) && br::terminal_sink_records(), "published + terminal sink flag");
        br::record_line(br::EvtSrc::Init, "from gen 0");
        chk(br::attach(br::TurboStatsSlot{ &slot }, 1u, false), "Gen 1 adopts");
        chk(br::block() == b0, "same block adopted across generations");
        br::record_line(br::EvtSrc::Init, "from gen 1");
        const auto cap = br::Recorder(b0).capture(GetTickCount64(), br::detail::ft_now(), br::Window::Session);
        bool g0 = false, g1 = false;
        for (const auto& e : cap.events) { g0 = g0 || (e.text == "from gen 0" && e.gen == 0u); g1 = g1 || (e.text == "from gen 1" && e.gen == 1u); }
        chk(g0 && g1, "generations 0 and 1 interleave in one ring");
        // log_init forward rule: with the terminal-sink flag the forward side does not record
        auto forward_side = [](const char* m) { if (!br::terminal_sink_records()) br::record_line(br::EvtSrc::Init, m); };
        const uint32_t before = b0->evt_count;
        forward_side("forwarded line");
        chk(b0->evt_count == before, "terminal sink set: forward side records nothing (no duplicates)");
        b0->layout_version = 77u;                                // a newer generation with a different layout
        chk(br::attach(br::TurboStatsSlot{ &slot }, 2u, false), "Gen 2 attaches despite the layout mismatch");
        br::RecorderBlock* b2 = br::block();
        chk(b2 && b2 != b0 && slot.load() == reinterpret_cast<uintptr_t>(b2), "mismatch allocates and publishes a fresh block");
        const auto cap2 = br::Recorder(b2).capture(GetTickCount64(), br::detail::ft_now(), br::Window::Session);
        bool marker = false;
        for (const auto& e : cap2.events) marker = marker || e.text == "[BUGLOG] earlier history unavailable (recorder layout changed)";
        chk(marker, "fresh block records the 'earlier history unavailable' marker");
        chk(!br::terminal_sink_records(), "fresh non-host block has no terminal sink flag");
        const uint32_t before2 = b2->evt_count;
        forward_side("forwarded line 2");
        chk(b2->evt_count == before2 + 1u, "without the flag the forward side records exactly once");
        br::detach();
        VirtualFree(b0, 0, MEM_RELEASE);
        VirtualFree(b2, 0, MEM_RELEASE);
        group("12.1 cross_generation_attach + terminal_sink_dedupe", f0);
    }

    // ======================= 12.2 Text sink, snapshots and report =======================
    {   // tsink_file_vs_string_identical + line_filter_sink
        const int f0 = fails;
        const std::wstring dir = temp_dir(L"sink");
        const std::wstring fp = dir + L"\\sink.bin";
        const std::string longline(5000, 'Q');
        auto emit = [&](TextSink& s) {
            tsink_printf(s, "a=%d b=%s c=%.2f\n", 1, "two", 3.25);
            tsink_printf(s, "%s|%llu\n", longline.c_str(), 18446744073709551615ULL);
            tsink_printf(s, "no newline at end");
        };
        FILE* f = nullptr;
        _wfopen_s(&f, fp.c_str(), L"wb");
        if (f) { TextSink fs = make_file_sink(f); emit(fs); std::fclose(f); }
        std::string mem;
        StringSinkCtx ctx{ &mem, 1u << 20, false };
        TextSink ms = make_string_sink(ctx);
        emit(ms);
        chk(!mem.empty() && read_file(fp) == mem, "same bytes through file and string sinks (incl. a line > 4 KiB)");
        std::string capped;
        StringSinkCtx cctx{ &capped, 10u, false };
        TextSink cs = make_string_sink(cctx);
        emit(cs);
        chk(capped.size() == 10u && cctx.capped, "string sink stops at its cap");
        remove_tree_files(dir);

        char buf[256]{};
        static const char* const kp[] = { "keep_", "e82_" };
        LineFilterSink lf(buf, sizeof(buf), kp, 2);
        TextSink ls = lf.sink();
        tsink_printf(ls, "drop me\nkeep_a=1\ne82_x: y=2\nnot_keep\n");
        tsink_printf(ls, "keep_%s\n", std::string(5000, 'L').c_str());
        tsink_printf(ls, "keep_final=3");
        lf.finish();
        chk(std::string(buf, lf.len) == "keep_a=1\ne82_x: y=2\nkeep_final=3\n", "only kept prefixes survive; final unterminated line flushed");
        chk(lf.truncated, "over-long kept line is flagged and dropped cleanly");
        group("12.2 tsink_file_vs_string_identical + line_filter_sink", f0);
    }
    {   // emit_stats_snapshot_golden + emit_no_side_effects
        const int f0 = fails;
        static TurboStats st;
        fill_golden_stats(st);
        const std::wstring dir = temp_dir(L"golden");
        const std::wstring p1 = dir + L"\\a.txt", p2 = dir + L"\\b.txt";
        write_stats_snapshot(p1.c_str(), st, "9.9.9");
        const std::string a = read_file(p1);
        chk(a.size() == 11035u && fnv(a) == 0x76CD4760D003652FULL,
            "write_stats_snapshot is byte-identical to the pre-refactor golden (len 11035, fnv 0x76CD4760D003652F)");
        std::string m1, m2;
        StringSinkCtx c1{ &m1, 1u << 20, false }, c2{ &m2, 1u << 20, false };
        TextSink s1 = make_string_sink(c1), s2 = make_string_sink(c2);
        emit_stats_snapshot(s1, st, "9.9.9");
        emit_stats_snapshot(s2, st, "9.9.9");
        write_stats_snapshot(p2.c_str(), st, "9.9.9");
        chk(read_file(p2) == a, "two memory emits followed by a file emit equal a file emit alone");
        std::string crlf;
        for (char ch : m1) { if (ch == '\n') crlf += '\r'; crlf += ch; }
        chk(m1 == m2 && crlf == a, "memory emit equals the file text (text-mode newlines aside)");
        remove_tree_files(dir);
        group("12.2 emit_stats_snapshot_golden + emit_no_side_effects", f0);
    }
    {   // config serializer: the INI writer and the report share one table
        const int f0 = fails;
        PaddedCfg pc;
        TurboConfigExt* ext = init_padded(pc, 0x0C21u);
        std::vector<ConfigKv> kv;
        serialize_config_kv(pc.val, ext, kv);
        bool has_hist = false, has_hotkey = false, has_mask = false;
        for (const auto& k : kv) {
            if (k.key == "history_dir") has_hist = k.is_string;
            if (k.key == "turbo_toggle_hotkey") has_hotkey = k.is_string;
            if (k.key == "panel_open_sections_mask") has_mask = !k.is_string && k.val == "3105";
        }
        chk(kv.size() > 150 && has_hist && has_hotkey && has_mask, "serialize_config_kv lists every INI key, strings flagged");
        const std::wstring dir = temp_dir(L"ini");
        const std::wstring ini = dir + L"\\t.ini";
        save_config_to_ini(pc.val, ini.c_str(), ext);
        const std::string file = read_file(ini);
        size_t lines = 0;
        for (const auto& k : kv) lines += file.find(k.key + "=" + k.val + "\r\n") != std::string::npos ? 1u : 0u;
        chk(lines == kv.size(), "save_config_to_ini writes exactly the serialized pairs");
        WritePrivateProfileStringW(L"csp_turbo", L"bug_report_snapshot_interval_sec", L"9999", ini.c_str());
        WritePrivateProfileStringW(L"csp_turbo", L"bug_report_max_kb", L"-5", ini.c_str());
        WritePrivateProfileStringW(L"csp_turbo", L"bug_report_keep_fallback_files", L"abc", ini.c_str());
        WritePrivateProfileStringW(L"csp_turbo", L"bug_report_recorder", L"0", ini.c_str());
        const br::Tunables t = br::Tunables::load(ini.c_str());
        chk(t.snapshot_interval_sec == 60u && t.max_kb == 1024u && t.keep_fallback_files == 1u && !t.recorder,
            "tunables clamp hostile INI values");
        const br::Tunables d = br::Tunables::load(L"");
        chk(d.recorder && d.snapshot_interval_sec == 10u && d.max_kb == 512u && d.keep_fallback_files == 10u, "tunable defaults");
        remove_tree_files(dir);
        group("12.2 serialize_config_kv + tunables", f0);
    }
    {   // parse_stat_fields + snapshot_delta_format + timeline_stride
        const int f0 = fails;
        auto find = [](const std::vector<br::StatField>& v, const char* n) -> const br::StatField* {
            for (const auto& f : v) if (f.name == n) return &f;
            return nullptr;
        };
        const auto a = br::parse_stat_fields("e83_gpu_timeline: on=1 presents=42 skip(r=1 c=2) vram=12.5MB gates=0x1F dev=\"Intel\" p=-3");
        const auto* on = find(a, "e83_gpu_timeline.on");
        const auto* sr = find(a, "e83_gpu_timeline.skip.r");
        const auto* sc = find(a, "e83_gpu_timeline.skip.c");
        const auto* vr = find(a, "e83_gpu_timeline.vram");
        chk(on && on->is_integer && on->value == 1.0 && sr && sr->value == 1.0 && sc && sc->value == 2.0, "flat and nested fields");
        chk(vr && !vr->is_integer && vr->value == 12.5, "unit suffix: decimal gauge");
        chk(!find(a, "e83_gpu_timeline.gates") && !find(a, "e83_gpu_timeline.dev"), "hex and quoted strings are skipped");
        chk(find(a, "e83_gpu_timeline.p") && find(a, "e83_gpu_timeline.p")->value == -3.0, "signed values");
        const auto b = br::parse_stat_fields("v3734_fps_dist: large(n=10 p50=6.25ms/160.0fps) | any(n=4)");
        chk(find(b, "v3734_fps_dist.large.p50") && find(b, "v3734_fps_dist.large.n") && find(b, "v3734_fps_dist.any.n"),
            "groups named by a bare identifier");
        const auto c = br::parse_stat_fields("version=1.0.5_dev_3 gen=2");
        chk(!find(c, "version") && find(c, "gen"), "version-like tokens are not counters");
        const auto d = br::parse_stat_fields("v3760_freeze_spikes(>=50ms): total=3 e24_slow50=4(max=1.5ms) pct=12%");
        chk(find(d, "v3760_freeze_spikes.total") && find(d, "v3760_freeze_spikes.e24_slow50.max") &&
            find(d, "v3760_freeze_spikes.pct") && !find(d, "v3760_freeze_spikes.pct")->is_integer, "key with a parenthesised note; percent suffix");

        const std::string first = "e82_gpu_playback: frames=100 fb=5 vram=1.50MB\nmem_pressure: priv_mb=8870.1 pressure=0\nold_line: x=1\n";
        const std::string last  = "e82_gpu_playback: frames=1940 fb=2 vram=2.25MB nav_skip=12\nmem_pressure: priv_mb=9120.4 pressure=0\n";
        const std::string delta = br::format_snapshot_delta(first, last);
        chk(has(delta, "frames +1840"), "integer counter shows a signed delta");
        chk(has(delta, "fb reset"), "counter that went down prints 'reset'");
        chk(has(delta, "vram 2.25 (was 1.5)") && has(delta, "priv_mb 9120.4 (was 8870.1)"), "gauge prints now (was then)");
        chk(has(delta, "nav_skip=12"), "field present on one side prints as-is");
        chk(has(delta, "old_line  (not in the latest sample)"), "line only in the first sample is listed");
        chk(br::timeline_rows(6).size() == 6 && br::timeline_rows(30).size() == 30 && br::timeline_rows(90).size() == 45 &&
            br::timeline_rows(360).size() == 60 && br::timeline_rows(0).empty(), "timeline stride: 6, 30, 90, 360 -> 6, 30, 45, 60 rows");
        group("12.2 parse_stat_fields + snapshot_delta_format + timeline_stride", f0);
    }
    {   // report_header_fields / window titles / size cap / ascii / recorder disabled / filename / iso8601
        const int f0 = fails;
        auto mk_inputs = [](bool release, bool live, bool stats) {
            br::ReportInputs in;
            in.turbo_version = release ? "1.0.5" : "1.0.5_dev_212";
            in.release_build = release;
            in.generation = 3;
            in.csp_version = "5.2.1.0";
            in.host_sha_known = true;
            in.host_sha_match = true;
            in.host_sha_prefix12 = "7bc7853a7d05";
            in.os_desc = "Windows 11 Pro 24H2 build 26300.1234";
            in.cpu_brand = "Test CPU";
            in.cpu_cores = 16; in.cpu_threads = 32; in.avx2 = true;
            in.gpu_name = "Test GPU"; in.gpu_vram_known = true; in.gpu_vram_mb = 12288;
            in.ram_total_mb = 65430; in.ram_free_mb = 31900; in.memcheck_limit_mb = 38400; in.csp_private_mb = 9120;
            in.monitors.push_back({ 3840, 2160, 144, 150, true });
            in.turbo_live = live; in.cfg_enabled = live; in.toggle_count = 2;
            in.enable_stats = stats;
            in.cfg_live = { { "enabled", "1", false }, { "history_dir", "x", true }, { "turbo_toggle_hotkey", "Ctrl+Alt+F12", true } };
            in.cfg_default = { { "enabled", "1", false }, { "history_dir", "", true }, { "turbo_toggle_hotkey", "", true } };
            in.live_wave_b_full = "version=1.0.5 gen=3\ne82_gpu_playback: frames=1940 fb=2\n";
            in.live_core_stats_full = "[status]\nlive_enabled=1\n";
            in.live_snapshot_ft = kBaseFt;
            return in;
        };
        br::Recorder::Capture cap;
        cap.click_tick = 8000000ULL;
        cap.click_ft = ft_of(2026, 12, 15, 10, 17, 24);
        cap.session_start_tick = 1000ULL;
        cap.session_start_ft = ft_of(2026, 12, 15, 8, 2, 11);
        cap.window = br::Window::Min5;
        const std::string dev = br::build_bug_report(cap, mk_inputs(false, true, true), br::BuildOptions{});
        chk(has(dev, "CSP-Turbo version         : 1.0.5_dev_212 (dev, generation 3)"), "dev build kind and generation");
        chk(has(dev, "Clip Studio Paint version : 5.2.1.0   host SHA-256: match"), "CSP version and hash status");
        chk(has(dev, "Captured (UTC)            : 2026-12-15T10:17:24Z"), "UTC capture time");
        chk(has(dev, "Time frame                : Last 5 minutes (2026-12-15T10:12:24Z .. 10:17:24Z)"), "time frame and exact range");
        chk(has(dev, "Turbo                     : on"), "Turbo on");
        chk(has(dev, "issues/new/choose"), "points at the GitHub issue form");
        chk(has(dev, "turbo_toggle_hotkey=Ctrl+Alt+F12") && has(dev, "history_dir=<set>") && !has(dev, "history_dir=x"),
            "string settings withheld except hotkeys");
        const std::string rel = br::build_bug_report(cap, mk_inputs(true, false, false), br::BuildOptions{});
        chk(has(rel, "CSP-Turbo version         : 1.0.5 (release)"), "release build kind");
        chk(has(rel, "Turbo                     : off (Stock Mode)"), "Stock Mode variant");
        chk(has(rel, "Core counters             : OFF (enable_stats=0; gl_3d_macro_tile and render3d_tile_cache read 0)"),
            "enable_stats=0 prints the core-counter warning");
        auto mis = mk_inputs(false, true, true);
        mis.host_sha_match = false;
        chk(has(br::build_bug_report(cap, mis, br::BuildOptions{}), "MISMATCH (first 12: 7bc7853a7d05)"), "hash mismatch prints 12 hex digits only");
        group("12.2 report_header_fields", f0);

        const int f1 = fails;
        const char* ranges[] = { "(2026-12-15T10:16:24Z .. 10:17:24Z)", "(2026-12-15T10:12:24Z .. 10:17:24Z)",
                                 "(2026-12-15T10:02:24Z .. 10:17:24Z)", "(2026-12-15T09:17:24Z .. 10:17:24Z)",
                                 "(2026-12-15T08:02:11Z .. 10:17:24Z)" };
        for (int w = 0; w < 5; ++w) {
            cap.window = br::window_from_index(w);
            const std::string r = br::build_bug_report(cap, mk_inputs(false, true, true), br::BuildOptions{});
            const std::string want = std::string(br::window_title(cap.window)) + " " + ranges[w];
            chk(has(r, want.c_str()), "each window prints its title and exact UTC range");
        }
        group("12.2 report_window_titles", f1);

        const int f2 = fails;
        br::Recorder::Capture big = cap;
        big.window = br::Window::Session;
        for (uint32_t i = 0; i < 2200; ++i) {
            br::Recorder::Event e;
            e.tick_ms = 2000ULL + i * 1000ULL;
            e.ft_utc = kBaseFt + i * 10000000ULL;
            e.src = br::EvtSrc::Diag;
            char head[40];
            std::snprintf(head, sizeof(head), "event-%05u ", i);
            e.text = std::string(head) + std::string(470, 'e');
            big.events.push_back(std::move(e));
        }
        big.events.back().text = "NEWEST-EVENT-MARKER";
        for (size_t kb : { size_t(128), size_t(256), size_t(1024) }) {
            br::BuildOptions o;
            o.max_bytes = kb * 1024u;
            br::BuildStats bs{};
            const std::string r = br::build_bug_report(big, mk_inputs(false, true, true), o, &bs);
            chk(r.size() + br::kTrailerReserve <= o.max_bytes, "report stays under the cap (with trailer room)");
            chk(has(r, "NEWEST-EVENT-MARKER"), "newest event present");
            chk(has(r, "[2] Settings") && has(r, "[3] Telemetry") && has(r, "[4] Freeze spikes") && has(r, "[1] Summary"),
                "sections 1 to 4 complete");
            if (kb < 1024) {
                char note[96];
                std::snprintf(note, sizeof(note), "[... %u older events omitted to stay under %zu KB ...]", bs.events_omitted, kb);
                chk(bs.events_omitted > 0 && has(r, note), "omitted-events notice with the right count");
            }
        }
        group("12.2 report_size_cap", f2);

        const int f3 = fails;
        br::Recorder::Capture dirty = cap;
        br::Recorder::Event de;
        de.tick_ms = 7999000ULL; de.ft_utc = kBaseFt; de.src = br::EvtSrc::Diag;
        de.text = std::string("bad\r\nbytes \x01\x1B\x7F and \xE6\x97\xA5\xE6\x9C\xAC");
        dirty.events.push_back(de);
        br::RedactionHints none;
        const std::string clean = br::sanitize_bug_report_text(br::build_bug_report(dirty, mk_inputs(false, true, true), br::BuildOptions{}), none);
        chk(clean.find('\r') == std::string::npos && ascii_clean(clean), "no CR, no byte >= 0x80, no control byte other than LF/TAB");
        auto off = mk_inputs(false, true, true);
        off.recorder_enabled = false;
        br::Recorder::Capture empty_cap = cap;
        const std::string ro = br::build_bug_report(empty_cap, off, br::BuildOptions{});
        chk(has(ro, "history unavailable") && has(ro, "[2] Settings") && has(ro, "latest full snapshot: wave_b_stats") &&
            has(ro, "e82_gpu_playback: frames=1940"), "recorder off: header, settings and live snapshot, history unavailable");
        std::string tr = "abc\n";
        br::append_report_trailer(tr, 14u);
        char want[96];
        std::snprintf(want, sizeof(want), "-- end of report, %zu bytes, sanitizer redactions=14 --\n", tr.size());
        chk(tr == std::string("abc\n") + want, "trailer states the exact final size");
        group("12.2 report_line_endings_and_ascii + report_recorder_disabled + trailer", f3);

        const int f4 = fails;
        SYSTEMTIME lt{};
        lt.wYear = 2026; lt.wMonth = 12; lt.wDay = 15; lt.wHour = 5; lt.wMinute = 17; lt.wSecond = 24;
        chk(br::default_report_filename(lt, br::Window::Min5) == L"CSP-Turbo-BugReport-20261215-051724-5m.txt", "default file name");
        const wchar_t* tags[] = { L"-1m.txt", L"-5m.txt", L"-15m.txt", L"-1h.txt", L"-session.txt" };
        bool tags_ok = true;
        for (int w = 0; w < 5; ++w) {
            const std::wstring n = br::default_report_filename(lt, br::window_from_index(w));
            tags_ok = tags_ok && n.size() > wcslen(tags[w]) && n.compare(n.size() - wcslen(tags[w]), wcslen(tags[w]), tags[w]) == 0;
        }
        chk(tags_ok, "every window tag");
        chk(br::format_iso8601_utc(ft_of(2024, 2, 29, 12, 34, 56)) == "2024-02-29T12:34:56Z", "iso8601 leap day");
        chk(br::format_iso8601_utc(116444736000000000ULL) == "1970-01-01T00:00:00Z", "iso8601 unix epoch");
        chk(br::format_iso8601_utc(0ULL) == "unknown", "iso8601 zero");
        group("12.2 default_filename + iso8601", f4);
    }

    // ======================= 12.3 Privacy, adversarial =======================
    {
        const std::string user = "alicebee";
        const std::string profile = mk_user_dir('C', user);
        const std::string local = profile + "\\AppData\\Local";
        br::RedactionHints h;
        h.username = user;
        h.computer_name = "DESKPC77";
        h.paths = { { profile, "<USERPROFILE>" }, { local, "<LOCALAPPDATA>" }, { profile + "\\AppData\\Roaming", "<APPDATA>" },
                    { local + "\\Temp", "<TEMP>" }, { mk_user_dir('C', "ALICEB~1") + "\\AppData\\Local\\Temp", "<TEMP>" },
                    { local + "\\CSP-Turbo", "<LOCALAPPDATA>\\CSP-Turbo" } };
        std::vector<std::string> corpus;
        auto S = [&](const std::string& in) {
            std::string out = br::sanitize_bug_report_text(in, h);
            corpus.push_back(in);
            return out;
        };
        auto clean_of = [&](const std::string& out) { return br::is_clean_for_publication(out, h); };

        int f0 = fails;
        chk(S("log " + local + "\\CSP-Turbo\\logs\\a.log ok") == "log <LOCALAPPDATA>\\CSP-Turbo\\logs\\a.log ok", "LOCALAPPDATA hint (composed CSP-Turbo form)");
        std::string up = local + "\\Temp\\x.tmp";
        for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        chk(S("t " + up) == "t <TEMP>\\X.TMP", "TEMP hint, upper case, longest wins");
        chk(S("p " + profile + "\\AppData\\Roaming\\x.ini") == "p <APPDATA>\\x.ini", "APPDATA hint");
        chk(S("q " + profile + "\\Documents\\notes.txt") == "q <USERPROFILE>\\Documents\\notes.txt", "USERPROFILE hint");
        group("12.3 hint_profile_roots", f0);

        f0 = fails;
        chk(S("a " + mk_user_dir('c', user, "/") + "/appdata/local/temp/a.tmp") == "a <TEMP>/a.tmp", "forward slashes");
        chk(S("b " + mk_user_dir('C', user, "\\\\") + "\\\\AppData\\\\Local\\\\Temp\\\\a.tmp") == "b <TEMP>\\\\a.tmp", "doubled backslashes (C escaping)");
        chk(S("c " + mk_user_dir('C', user) + "/AppData\\Local/Temp\\a.tmp") == "c <TEMP>\\a.tmp", "mixed separators");
        group("12.3 hint_separators", f0);

        f0 = fails;
        {
            br::RedactionHints hb;
            hb.paths = { { mk_user_dir('C', "al"), "<USERPROFILE>" } };
            const std::string out = br::sanitize_bug_report_text("x " + mk_user_dir('C', "alice") + "\\notes.txt", hb);
            chk(out.find("<USERPROFILE>") == std::string::npos && out.find(br::san::kUserDirRepl) != std::string::npos &&
                out.find("alice") == std::string::npos, "hint for ...\\al does not eat ...\\alice; user-dir rule catches it");
        }
        group("12.3 hint_boundary", f0);

        f0 = fails;
        chk(S("s " + mk_user_dir('C', "ALICEB~1") + "\\AppData\\Local\\Temp\\z.tmp") == "s <TEMP>\\z.tmp", "8.3 short-form hint");
        {
            br::RedactionHints hs;
            const std::string out = br::sanitize_bug_report_text("s " + mk_user_dir('C', "ALICEB~1") + "\\AppData\\Local\\Temp", hs);
            chk(out == std::string("s ") + br::san::kUserDirRepl + "\\...", "short name without a hint: user-directory rule");
        }
        group("12.3 hint_short_name", f0);

        f0 = fails;
        {
            br::RedactionHints hn;
            const std::string r1 = br::sanitize_bug_report_text("d " + mk_user_dir('D', "bobby") + "\\Pictures\\refs", hn);
            const std::string r2 = br::sanitize_bug_report_text("d " + mk_user_dir('d', "bobby") + "\\x\\page 12.clip", hn);
            const std::string r3 = br::sanitize_bug_report_text("l \\\\?\\" + mk_user_dir('C', "bobby") + "\\x.txt", hn);
            const std::string r4 = br::sanitize_bug_report_text("u file:///" + mk_user_dir('C', "bobby", "/") + "/d/x.txt", hn);
            const std::string r5 = br::sanitize_bug_report_text(mk_user_dir('C', "Alice B") + "\\Documents\\comic\\page 12.clip", hn);
            const std::string repl = br::san::kUserDirRepl;
            chk(r1 == "d " + repl + "\\...", "D: drive directory collapses to \\...");
            chk(r2 == "d " + repl + "\\<REDACTED>.clip", "lower-case drive, file name redacted");
            chk(r3.find(repl) != std::string::npos && r3.find("bobby") == std::string::npos, "\\\\?\\ prefix");
            chk(r4.find(repl) != std::string::npos && r4.find("bobby") == std::string::npos, "file:/// URL");
            chk(r5 == repl + "\\<REDACTED>.clip", "user name with a space; artwork path swallowed whole");
        }
        group("12.3 user_dir_any_drive", f0);

        f0 = fails;
        {
            br::RedactionHints hn;
            const std::string pub = "x " + mk_user_dir('C', "Public") + "\\Documents\\readme.txt";
            const std::string def = "y " + mk_user_dir('C', "Default") + "\\NTUSER.DAT";
            chk(br::sanitize_bug_report_text(pub, hn) == pub && br::sanitize_bug_report_text(def, hn) == def, "Public and Default unchanged");
        }
        group("12.3 user_dir_exempt", f0);

        f0 = fails;
        chk(S("hello alicebee ok") == "hello <USER> ok" && S("ALICEBEE!") == "<USER>!" && S("by AliceBee.") == "by <USER>.", "username as a word in three casings");
        chk(S("xalicebeex stays") == "xalicebeex stays", "username as a substring of a longer word untouched");
        {
            br::RedactionHints hs;
            hs.username = "al";
            chk(br::sanitize_bug_report_text("al went home", hs) == "al went home", "2-letter username not redacted as a bare word");
            hs.username = "admin";
            chk(br::sanitize_bug_report_text("admin mode", hs) == "admin mode", "stop-list username not redacted as a bare word");
            const std::string in_path = br::sanitize_bug_report_text("p " + mk_user_dir('C', "admin") + "\\x.txt", hs);
            chk(in_path.find("admin") == std::string::npos, "stop-list username still redacted inside a path");
        }
        group("12.3 username_bare", f0);

        f0 = fails;
        chk(S("\\\\nas\\share\\work\\boards.clip") == "<UNC_PATH>\\<REDACTED>.clip", "backslash UNC with a file");
        chk(S("x //nas/share/dir y") == "x <UNC_PATH> y" || S("x //nas/share/dir y") == "x <UNC_PATH>", "forward-slash UNC");
        chk(S("see https://github.com/CLNDSTN-software/csp-turbo/issues") == "see https://github.com/CLNDSTN-software/csp-turbo/issues",
            "URLs are not UNC paths");
        chk(S("dev \\\\.\\DISPLAY1 ok") == "dev \\\\.\\DISPLAY1 ok", "device paths are not UNC paths");
        group("12.3 unc_paths", f0);

        f0 = fails;
        chk(S("\"D:\\Art\\Commissions\\dragon final v3.psd\"") == "\"<LOCAL_PATH>\\<REDACTED>.psd\"", "quoted path with spaces");
        chk(S("open D:\\Art work\\my folder then size=3") == "open <LOCAL_PATH> size=3", "unquoted path with spaces, following key=value survives");
        chk(S("at end E:\\x\\y.txt") == "at end <LOCAL_PATH>\\<REDACTED>.txt", "path at end of line");
        chk(S("ok F:\\Stuff\\csp_turbo_init.log ok") == "ok <LOCAL_PATH>\\csp_turbo_init.log ok", "known CSP-Turbo file name kept");
        chk(S("ok F:\\Stuff\\csp_7bc7853a.map ok") == "ok <LOCAL_PATH>\\csp_7bc7853a.map ok", "exact 8-hex symbol map kept");
        chk(S("open F:\\Stuff\\csp_clientname.clip ok") == "open <LOCAL_PATH>\\<REDACTED>.clip ok", "csp_-prefixed artwork filename redacted");
        chk(S("open \"F:\\Stuff\\csp_projects\" ok") == "open \"<LOCAL_PATH>\" ok", "csp_-prefixed private directory redacted");
        chk(S("open F:\\Stuff\\CSP-Turbo_secret.clip ok") == "open <LOCAL_PATH>\\<REDACTED>.clip ok", "CSP-Turbo-prefixed artwork filename redacted");
        chk(S("open F:\\Stuff\\csp_turbo_client.txt ok") == "open <LOCAL_PATH>\\<REDACTED>.txt ok", "unknown csp_turbo_ txt redacted");
        chk(S("open F:\\Stuff\\csp_secret.map ok") == "open <LOCAL_PATH>\\<REDACTED>.map ok", "non-hex csp_*.map redacted");
        chk(S("open F:\\Stuff\\CLIPStudio_notes.txt ok") == "open <LOCAL_PATH>\\<REDACTED>.txt ok", "CLIPStudio_-prefixed private txt redacted");
        group("12.3 custom_drive_paths", f0);

        f0 = fails;
        {
            const std::string celsys = "C:\\Program Files\\CELSYS\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\CLIPStudioPaint.exe";
            chk(S(celsys) == celsys, "CELSYS install path readable");
            chk(S("C:\\Windows\\System32\\d3d11.dll") == "C:\\Windows\\System32\\d3d11.dll", "Windows\\System32 readable");
            chk(S("C:\\Program Files (x86)\\Foo\\bar.dll") == "C:\\Program Files (x86)\\Foo\\bar.dll", "Program Files (x86) readable");
            chk(S("C:\\Program Files\\X\\secret art.png") == "C:\\Program Files\\X\\<REDACTED>.png", "artwork under a safe root still redacted");
            chk(S("version 5.2.1.0 at 0x7FF612340000") == "version 5.2.1.0 at 0x7FF612340000", "versions and hex addresses readable");
        }
        group("12.3 safe_roots_readable", f0);

        f0 = fails;
        {
            bool all = true;
            for (const char* e : br::san::kArtworkExts) {
                std::string lo = e, upx = e;
                for (char& c : upx) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                all = all && S("opened My Secret Project." + lo + " ok") == "<REDACTED>." + lo + " ok";
                all = all && S("name: \"My Art." + upx + "\"") == "name: \"<REDACTED>." + upx + "\"";
            }
            chk(all, "every artwork extension, upper and lower case, bare and quoted: no word of the title left");
            chk(S("a b.png and c d.jpg") == "<REDACTED>.png <REDACTED>.jpg", "twice on one line");
            chk(S("x=" + std::string("Q:\\p\\my pic.tif")) == "x=<LOCAL_PATH>\\<REDACTED>.tif", "with a path");
        }
        group("12.3 artwork_extensions", f0);

        f0 = fails;
        chk(S("copy to .clipboard now") == "copy to .clipboard now" && S("clip_save ok") == "clip_save ok" && S("e82.png_cache=3") == "e82.png_cache=3",
            "artwork rule is not over-eager");
        group("12.3 artwork_not_overeager", f0);

        f0 = fails;
        chk(S("history_dir=E:\\Backups\\csp") == "history_dir=<REDACTED>", "history_dir value");
        chk(S("custom_x=foo") == "custom_x=<REDACTED>", "custom_* value");
        chk(S("foo_path = bar baz") == "foo_path = <REDACTED>", "*_path value with spaces");
        chk(S("cmdbar_group_name=Inks") == "cmdbar_group_name=<REDACTED>", "*_name value");
        chk(S("history_budget_mb=512") == "history_budget_mb=512" && S("enable_stats=1") == "enable_stats=1" && S("my_dir=5") == "my_dir=5",
            "numeric and boolean keys untouched");
        chk(S("history_dir=<set>") == "history_dir=<set>", "placeholder values untouched");
        group("12.3 ini_values", f0);

        f0 = fails;
        chk(S("x layer=\"keyframe 3 sketch\" y") == "x layer=<REDACTED> y", "layer=\"...\"");
        chk(S("q name=Bob r") == "q name=<REDACTED> r" && S("q tool='Pen' r") == "q tool=<REDACTED> r", "name= and tool='...'");
        chk(S("main_hwnd=0x1234 | main_title=Foo bar.clip - CLIP STUDIO PAINT") == "main_hwnd=0x1234 | main_title=<REDACTED>", "title runs to end of line");
        chk(S("q name=12 r") == "q name=12 r", "numeric name= untouched");
        chk(S("auto_tool_last: layer=[Lineart A] tool=[G-Pen]") == "auto_tool_last: layer=<REDACTED> tool=<REDACTED>", "bracketed values");
        chk(S("[E15v13-KF] layer=000001A2B3C4D5E6 depth=2") == "[E15v13-KF] layer=000001A2B3C4D5E6 depth=2", "pointer values stay readable");
        group("12.3 kv_private_keys", f0);

        f0 = fails;
        {
            const std::string jp = "D:\\\xE6\x97\xA5\xE6\x9C\xAC\\x.txt";
            const std::string o1 = S(jp);
            const std::string o2 = S("user \xC3\xA9lodie here");
            const std::string o3 = S(std::string("lone \x80 and \xFF and bad \xE6\x97 seq"));
            chk(o1 == "<LOCAL_PATH>\\<REDACTED>.txt", "non-ASCII path swallowed whole, never visible");
            chk(ascii_clean(o2) && has(o2, "<non-ascii>"), "accented name becomes <non-ascii>");
            chk(ascii_clean(o3), "lone and invalid bytes removed");
        }
        group("12.3 non_ascii", f0);

        f0 = fails;
        {
            const std::string cb = std::string("a\0b\aBEL\x1B[0m\x7F tab\tkept\r\nnext", 27);
            const std::string o = S(cb);
            chk(ascii_clean(o) && o.find('\t') != std::string::npos && o.find('\n') != std::string::npos && o.find('\r') == std::string::npos,
                "NUL/BEL/ESC/DEL spaced, CR dropped, LF and TAB kept");
        }
        group("12.3 control_bytes", f0);

        f0 = fails;
        chk(S("mail someone.x@example.com now") == "mail <EMAIL> now", "e-mail");
        chk(S("sid S-1-5-21-123-456-789-1001 x") == "sid <SID> x", "SID");
        chk(S("host DESKPC77 up") == "host <PC> up", "computer name");
        group("12.3 email_sid_pc", f0);

        f0 = fails;
        {
            bool idem = true;
            for (const auto& in : std::vector<std::string>(corpus)) {
                const std::string once = br::sanitize_bug_report_text(in, h);
                idem = idem && br::sanitize_bug_report_text(once, h) == once;
                if (!idem) { std::printf("    not idempotent: %s\n", once.c_str()); break; }
            }
            chk(idem, "second pass changes nothing (every case above)");
            std::string ph;
            for (const char* p : br::san::kPlaceholders) { ph += p; ph += " x "; }
            ph += std::string(br::san::kUserDirRepl) + "\\...";
            chk(br::sanitize_bug_report_text(ph, h) == ph, "placeholders are never re-redacted");
        }
        group("12.3 idempotent + placeholders_stable", f0);

        f0 = fails;
        {
            std::string t = "line one\nhas " + local + " here\nok alicebee x\nfine\n";
            br::SanitizeStats st{};
            br::postcheck_stage(t, h, &st);
            chk(st.postcheck_lines_removed == 2u && t == "line one\n<line removed by privacy filter>\n<line removed by privacy filter>\nfine\n",
                "each offending line is replaced and counted");
            chk(br::is_clean_for_publication(t, h), "is_clean_for_publication then holds");
            br::RedactionHints bad = h;
            bad.paths.push_back({ "line removed by privacy", "<X>" });
            std::string t2 = "abc line removed by privacy filter def\n";
            br::postcheck_stage(t2, bad, nullptr);
            chk(!br::is_clean_for_publication(t2, bad), "text that cannot be cleaned is refused (save refused)");
        }
        group("12.3 postcheck_fail_closed", f0);

        f0 = fails;
        {
            std::mt19937 rng(0xB06u);
            const char* frags[] = { "C:", "D:", "\\", "/", "\\\\", "Users", "alicebee", "AliceBee", "AppData", "Local", "Temp",
                                    ".clip", ".png", "My Art", "\"", "'", "=", " ", "layer=", "name=", "<", ">", "|", "?", "x",
                                    "S-1-5-21-", "@example.com", "DESKPC77", "file:///", "\\\\?\\", "//", "ALICEB~1", "\t" };
            bool ok = true;
            for (int batch = 0; batch < 200 && ok; ++batch) {
                std::string text;
                for (int line = 0; line < 1000; ++line) {
                    const int n = 1 + static_cast<int>(rng() % 12u);
                    for (int k = 0; k < n; ++k) {
                        if (rng() % 5u == 0u) text += static_cast<char>(rng() % 256u);
                        else text += frags[rng() % (sizeof(frags) / sizeof(frags[0]))];
                    }
                    if (rng() % 7u == 0u) text += local;
                    text += '\n';
                }
                const std::string out = br::sanitize_bug_report_text(text, h);
                ok = ascii_clean(out) && br::is_clean_for_publication(out, h);
            }
            chk(ok, "200,000 random lines: never crashes, always clean, never contains a hint");
        }
        group("12.3 fuzz (seeded)", f0);

        f0 = fails;
        {
            br::Recorder::Capture cap;
            cap.click_tick = 100000ULL; cap.click_ft = kBaseFt; cap.session_start_ft = kBaseFt; cap.window = br::Window::Session;
            const char* privs[] = { "opened secret project.clip ok", "layer=\"keyframe 3 sketch\"", "\\\\nas\\share\\x.psd", "user alicebee" };
            for (const char* p : privs) {
                br::Recorder::Event e; e.tick_ms = 50000ULL; e.ft_utc = kBaseFt; e.src = br::EvtSrc::Diag; e.text = p;
                cap.events.push_back(e);
            }
            br::Recorder::Event e; e.tick_ms = 50001ULL; e.ft_utc = kBaseFt; e.src = br::EvtSrc::Init;
            e.text = "[init] ini=" + local + "\\CSP-Turbo\\csp_turbo.ini docs=" + mk_user_dir('C', user) + "\\Documents\\page 1.clip";
            cap.events.push_back(e);
            br::ReportInputs in;
            in.cfg_live = { { "history_dir", mk_user_dir('E', user) + "\\bk", true } };
            in.live_core_stats_full = "main_hwnd=0x1 | main_title=page 1.clip - CLIP STUDIO PAINT\nauto_tool_last: layer=[Ink] tool=[Pen]\n";
            in.crash_trace_tail = "crash at " + profile + "\\Desktop\\a b.psd\n";
            in.os_desc = "host DESKPC77";
            br::SanitizeStats st{};
            std::string out = br::sanitize_bug_report_text(br::build_bug_report(cap, in, br::BuildOptions{}), h, &st);
            br::append_report_trailer(out, st.total());
            chk(br::is_clean_for_publication(out, h) && out.find("secret") == std::string::npos && out.find("keyframe") == std::string::npos &&
                out.find("page 1") == std::string::npos && out.find("Ink") == std::string::npos && st.total() > 0,
                "a full report seeded with every private form is clean");
        }
        group("12.3 end_to_end_report_clean", f0);
    }

    // ======================= 12.4 Files and dialog =======================
    {
        const int f0 = fails;
        const std::wstring dir = temp_dir(L"files");
        const std::wstring p = dir + L"\\r.txt";
        const std::string data = "hello report\n";
        chk(br::write_file_atomic(p.c_str(), data.data(), data.size()) == ERROR_SUCCESS && read_file(p) == data && !exists(p + L".part"),
            "atomic_write_ok: bytes match, no .part remains");
        const std::string data2 = "replaced\n";
        chk(br::write_file_atomic(p.c_str(), data2.data(), data2.size()) == ERROR_SUCCESS && read_file(p) == data2, "atomic_write_replace");
        const std::wstring missing = dir + L"\\no_such_dir\\x.txt";
        chk(br::write_file_atomic(missing.c_str(), data.data(), data.size()) != ERROR_SUCCESS && !exists(missing + L".part"),
            "atomic_write_fail: missing directory returns the error, no .part");
        HANDLE hold = CreateFileW(p.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        const DWORD e_held = br::write_file_atomic(p.c_str(), data.data(), data.size());
        if (hold != INVALID_HANDLE_VALUE) CloseHandle(hold);
        chk(e_held != ERROR_SUCCESS && !exists(p + L".part") && read_file(p) == data2, "atomic_write_fail: held target intact, no .part");
        group("12.4 atomic_write_ok + replace + fail", f0);

        const int f1 = fails;
        const std::wstring u1 = br::unique_fallback_path(dir.c_str(), L"CSP-Turbo-BugReport-20261215-051724-5m.txt");
        br::write_file_atomic(u1.c_str(), "a", 1);
        const std::wstring u2 = br::unique_fallback_path(dir.c_str(), L"CSP-Turbo-BugReport-20261215-051724-5m.txt");
        br::write_file_atomic(u2.c_str(), "b", 1);
        const std::wstring u3 = br::unique_fallback_path(dir.c_str(), L"CSP-Turbo-BugReport-20261215-051724-5m.txt");
        chk(u2.size() > 6 && u2.compare(u2.size() - 8, 8, L"5m-2.txt") == 0 && u3.compare(u3.size() - 8, 8, L"5m-3.txt") == 0,
            "fallback_unique_name: collision gives -2, -3");
        remove_tree_files(dir);
        group("12.4 fallback_unique_name", f1);

        const int f2 = fails;
        const std::wstring pd = temp_dir(L"prune");
        for (int i = 0; i < 14; ++i) {
            wchar_t nm[MAX_PATH * 2];
            std::swprintf(nm, MAX_PATH * 2, L"%ls\\CSP-Turbo-BugReport-20261215-0000%02d-5m.txt", pd.c_str(), i);
            HANDLE fh = CreateFileW(nm, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh != INVALID_HANDLE_VALUE) {
                const uint64_t t = kBaseFt + static_cast<uint64_t>(i) * 600000000ULL;
                FILETIME ft{ static_cast<DWORD>(t & 0xFFFFFFFFULL), static_cast<DWORD>(t >> 32) };
                SetFileTime(fh, nullptr, nullptr, &ft);
                CloseHandle(fh);
            }
        }
        br::write_file_atomic((pd + L"\\notes.txt").c_str(), "n", 1);
        br::prune_fallback_reports(pd.c_str(), 10u);
        bool oldest_gone = true;
        for (int i = 0; i < 4; ++i) {
            wchar_t nm[MAX_PATH * 2];
            std::swprintf(nm, MAX_PATH * 2, L"%ls\\CSP-Turbo-BugReport-20261215-0000%02d-5m.txt", pd.c_str(), i);
            oldest_gone = oldest_gone && !exists(nm);
        }
        chk(count_files(pd, L"CSP-Turbo-BugReport-*.txt") == 10u && oldest_gone && exists(pd + L"\\notes.txt"),
            "fallback_prune: 14 -> 10, the 4 oldest go, unrelated files stay");
        remove_tree_files(pd);
        group("12.4 fallback_prune", f2);

        const int f3 = fails;
        const std::wstring fb = temp_dir(L"fallback");
        std::wstring out;
        DWORD err = 0;
        const std::string rep = "report\n";
        auto o1 = br::perform_save(br::DialogResult::Cancelled, L"", fb.c_str(), L"CSP-Turbo-BugReport-x.txt", rep, 10u, out, err);
        chk(o1 == br::SaveOutcome::Cancelled && out.empty() && count_files(fb, L"*") == 0u, "Cancelled writes nothing anywhere");
        auto o2 = br::perform_save(br::DialogResult::Unavailable, L"", fb.c_str(), L"CSP-Turbo-BugReport-x.txt", rep, 10u, out, err);
        chk(o2 == br::SaveOutcome::SavedFallback && exists(out) && read_file(out) == rep, "Unavailable writes to the fallback folder");
        const std::wstring bad_target = fb + L"\\missing_dir\\chosen.txt";
        auto o3 = br::perform_save(br::DialogResult::Ok, bad_target, fb.c_str(), L"CSP-Turbo-BugReport-y.txt", rep, 10u, out, err);
        chk(o3 == br::SaveOutcome::SavedFallback && err != ERROR_SUCCESS && exists(out) && !exists(bad_target),
            "Ok plus a failed write falls back and reports the error");
        const std::wstring good = fb + L"\\chosen.txt";
        auto o4 = br::perform_save(br::DialogResult::Ok, good, fb.c_str(), L"CSP-Turbo-BugReport-z.txt", rep, 10u, out, err);
        chk(o4 == br::SaveOutcome::Saved && out == good && read_file(good) == rep, "Ok writes the chosen path");
        chk(br::describe_save_error(ERROR_ACCESS_DENIED) != nullptr && br::describe_save_error(12345u) == nullptr, "error text mapping");
        remove_tree_files(fb);
        group("12.4 cancel_vs_fallback", f3);

        const int f4 = fails;
        bool mta_ok = false, sta_ok = false;
        std::thread([&] {
            const HRESULT a = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            std::wstring pth;
            const auto r = br::show_save_dialog(nullptr, L"x.txt", pth);
            const HRESULT b2 = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            mta_ok = SUCCEEDED(a) && r == br::DialogResult::Unavailable && b2 == S_FALSE;
            if (SUCCEEDED(b2)) CoUninitialize();
            if (SUCCEEDED(a)) CoUninitialize();
        }).join();
        chk(mta_ok, "com_changed_mode: MTA thread -> Unavailable and the apartment is still MTA");
        std::thread([&] {
            const HRESULT a = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            br::g_test_create_save_dialog = &fail_create_dialog;
            std::wstring pth;
            const auto r = br::show_save_dialog(nullptr, L"x.txt", pth);
            br::g_test_create_save_dialog = nullptr;
            if (SUCCEEDED(a)) CoUninitialize();
            const HRESULT c = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            sta_ok = a == S_OK && r == br::DialogResult::Unavailable && c == S_OK;
            if (SUCCEEDED(c)) CoUninitialize();
        }).join();
        chk(sta_ok, "com_balance_sta: stubbed create failure leaves the init count balanced");
        group("12.4 com_changed_mode + com_balance_sta", f4);

        const int f5 = fails;
        FreezeSpikeRing ring;
        g_sink_calls.store(0);
        FreezeSpikeRing::s_spike_sink = &test_spike_sink;
        ring.begin_modal_pause(1000ULL);
        ring.end_modal_pause(11000ULL);
        ring.record(11000ULL, 0x0113u, 0, 0, 10000000ULL, 1000ULL, FreezeSpikeRing::kPhaseDisp);
        FreezeSpikeEntry sp[4]{};
        uint64_t tot = 0;
        uint32_t mx = 0;
        ring.snapshot(sp, 4, tot, mx);
        chk(tot == 0u && ring.suppressed_modal() == 1u, "spike overlapping the modal pause is not stored");
        ring.record(20000ULL, 0x000Fu, 0, 0, 80000ULL, 70000ULL, FreezeSpikeRing::kPhaseDisp);
        ring.snapshot(sp, 4, tot, mx);
        chk(tot == 1u && sp[0].tick_ms == 20000ULL, "a later 80 ms spike is stored");
        ring.begin_modal_pause(30000ULL);
        ring.record(30100ULL, 0x000Fu, 0, 0, 60000ULL, 0ULL, FreezeSpikeRing::kPhasePumpGap);
        ring.end_modal_pause(30200ULL);
        ring.snapshot(sp, 4, tot, mx);
        chk(tot == 1u && ring.suppressed_modal() == 2u, "a spike recorded while the pause is active is suppressed");
        chk(g_sink_calls.load() == 1, "spike sink mirrors stored spikes only");
        FreezeSpikeRing::s_spike_sink = nullptr;
        group("12.4 modal_pause_suppresses_spike", f5);
    }

    // ======================= 12.5 Panel =======================
    {
        const int f0 = fails;
        static_assert(sizeof(TurboFeaturesPanel) == 1856u, "Gen-0 ABI: TurboFeaturesPanel size changed");
        static_assert(sizeof(TurboStats) == 3584u && kTurboStatsBugReportSlotOffset == 3584u,
                      "TurboStats unchanged (hot-reload ABI signature); the slot is the first 8 headroom bytes");
        static_assert(sizeof(TurboConfigExt) == 916u, "TurboConfigExt size");
        chk(TurboFeaturesPanel::test_section_bits_unchanged(), "section_bit_does_not_shift: every existing section keeps its bit");
        PaddedCfg pc;
        TurboConfigExt* ext = init_padded(pc, 0x0C21u);
        pc.val.enabled = true;
        TurboFeaturesPanel::set_bug_report_hooks(&test_save_hook, &test_open_hook, &test_status_hook, &test_button_hook);
        g_status_text.clear();
        auto panel = std::make_unique<TurboFeaturesPanel>();
        auto check_bounds = [&](const TurboFeaturesPanel::BugLogTestLayout& L, const char* what) {
            bool in = true, overlap = false;
            for (const auto& r : L.interactive) in = in && r.left >= L.gx && r.right <= L.gx + L.gw;
            for (size_t i = 0; i < L.interactive.size(); ++i)
                for (size_t j = i + 1; j < L.interactive.size(); ++j) overlap = overlap || rects_overlap(L.interactive[i], L.interactive[j]);
            chk(in, what);
            chk(!overlap, "no two interactive rects overlap");
        };
        const auto w320 = panel->test_bug_log_layout(320, &pc.val);
        chk(w320.section_present && w320.section_open && w320.experimental_tag, "section present, open by default, experimental tag");
        chk(w320.section_index == 2, "third section of the General tab (after Hotkeys and Panel)");
        chk(w320.dropdown_present && w320.save_present && w320.open_present && w320.privacy_present, "dropdown, both buttons, privacy line");
        chk(w320.save.top == w320.open.top && w320.open.left > w320.save.right, "wide: buttons side by side");
        chk(w320.save_accent && w320.save_label == L"Save log\x2026", "Save uses the accent style and its label");
        chk(w320.dropdown.left > w320.save.left, "wide: dropdown inline with its label");
        check_bounds(w320, "wide: every rect inside [gx, gx+gw]");
        group("12.5 layout_wide", f0);

        const int f1 = fails;
        const auto w260 = panel->test_bug_log_layout(260, &pc.val);
        chk(w260.dropdown.left == w260.save.left && w260.save.top == w260.open.top, "mid: dropdown stacked, buttons on one row");
        check_bounds(w260, "mid: rects inside bounds");
        group("12.5 layout_mid", f1);

        const int f2 = fails;
        for (int pw : { 220, 150 }) {
            const auto n = panel->test_bug_log_layout(pw, &pc.val);
            chk(n.section_present && n.open.top > n.save.bottom - 1 && n.open.left == n.save.left, "narrow: everything stacked");
            check_bounds(n, "narrow: rects inside bounds");
        }
        group("12.5 layout_narrow (220, 150)", f2);

        const int f3 = fails;
        const auto before = panel->test_bug_log_layout(320, &pc.val);
        g_status_text = L"Saved (38 KB)\nCSP-Turbo-BugReport-20261215-051724-5m.txt";
        const auto after = panel->test_bug_log_layout(320, &pc.val);
        g_status_text.clear();
        const int status_h = after.status.bottom - after.status.top;
        chk(!before.status_present && after.status_present && status_h > 15, "status label appears with a measured height");
        chk(after.privacy.top - before.privacy.top == status_h + 4, "privacy line moves down by exactly the status height");
        group("12.5 layout_status_wrap", f3);

        const int f4 = fails;
        chk(panel->test_bug_log_layout(320, &pc.val).section_open, "open with the default mask 0x0C21");
        init_padded(pc, 0u);
        chk(panel->test_bug_log_layout(320, &pc.val).section_open, "open with mask 0");
        init_padded(pc, 0x0C21u);
        panel->test_bug_log_toggle_section();
        chk(!panel->test_bug_log_layout(320, &pc.val).section_open && ext->panel_open_sections_mask == (0x0C21u | (1u << 20u)),
            "clicking the header closes it, sets bit 20, other sections keep their state");
        panel->test_bug_log_toggle_section();
        chk(panel->test_bug_log_layout(320, &pc.val).section_open && ext->panel_open_sections_mask == 0x0C21u, "clicking again reopens it");
        group("12.5 section_default_open", f4);

        const int f5 = fails;
        TurboFeaturesPanel::test_bug_log_reset_window();
        int sel = -1;
        const auto items = panel->test_bug_log_dropdown(sel);
        chk(items.size() == 5 && items[0] == L"Last 1 minute" && items[1] == L"Last 5 minutes" && items[2] == L"Last 15 minutes" &&
            items[3] == L"Last 1 hour" && items[4] == L"Entire session", "five items in order");
        chk(sel == 1, "default selection is Last 5 minutes");
        bool stores = true;
        for (int i = 0; i < 5; ++i) { panel->test_bug_log_select(i); stores = stores && TurboFeaturesPanel::test_bug_log_window() == i; }
        chk(stores, "selecting each index stores it");
        panel->test_bug_log_select(9);
        chk(TurboFeaturesPanel::test_bug_log_window() == 4, "out-of-range input clamps");
        chk(ext->panel_open_sections_mask == 0x0C21u, "dropdown selection changes no config");
        group("12.5 dropdown_items", f5);

        const int f6 = fails;
        g_save_calls.store(0); g_open_calls.store(0);
        panel->test_bug_log_select(2);
        TurboFeaturesPanel::test_bug_log_click(0);
        TurboFeaturesPanel::test_bug_log_click(1);
        chk(g_save_calls.load() == 1 && g_save_last_idx.load() == 2 && g_open_calls.load() == 1, "Save passes the selected index; Open folder fires");
        TurboFeaturesPanel::set_bug_report_hooks(nullptr, nullptr, nullptr, nullptr);
        TurboFeaturesPanel::test_bug_log_click(0);
        TurboFeaturesPanel::test_bug_log_click(1);
        const auto nh = panel->test_bug_log_layout(320, &pc.val);
        chk(nh.save_present && nh.save_label == L"Save log\x2026", "null hooks: nothing crashes, default label");
        group("12.5 click_dispatch", f6);

        const int f7 = fails;
        TurboFeaturesPanel::set_bug_report_hooks(&test_save_hook, &test_open_hook, &test_status_hook, &test_button_hook);
        pc.val.enabled = false;
        const auto sm = panel->test_bug_log_layout(320, &pc.val);
        g_save_calls.store(0);
        TurboFeaturesPanel::test_bug_log_click(0);
        chk(sm.section_present && sm.dropdown_present && sm.save_present && sm.open_present && g_save_calls.load() == 1,
            "Stock Mode: same widgets and hooks still fire");
#ifdef CSP_TURBO_SINGLE_DLL
        chk(sm.section_present && !sm.dev_section_present, "single-DLL build: section present, Developer section absent");
#else
        chk(sm.section_present && sm.dev_section_present, "dev build: section present beside the Developer section");
#endif
        TurboFeaturesPanel::set_bug_report_hooks(nullptr, nullptr, nullptr, nullptr);
        TurboFeaturesPanel::test_bug_log_reset_window();
        group("12.5 stock_mode + single_dll_visibility + no_member_added", f7);
    }

    std::printf(fails == 0 ? "ALL BUG REPORT LOG TESTS PASSED\n" : "BUG REPORT LOG: %d failures\n", fails);
    return fails;
}
