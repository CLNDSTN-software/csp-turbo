#pragma once

#include "clip_splicer.hpp"
#include "swap_lz4.hpp"
#include "turbo_paths.hpp"
#include "crash_shield.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// Content-Addressed SQLite WAL Running File History Store
//
// Stores:
//   - Base .clip checkpoints (<HistoryRoot>\checkpoints\<doc_id>\<ts>.clip)
//   - Sub-second deduplicated 256x256 raster tile commits in SQLite WAL
//     (<HistoryRoot>\history.db, via isolated Windows winsqlite3.dll)
//   - Atomic Ctrl+S pre-save backups (<HistoryRoot>\atomic_guard\)
//   - Non-destructive recovered .clip outputs (<HistoryRoot>\recovered\)
// ============================================================================

struct JournalTileInput {
    std::string          external_id; // 40B ASCII "extrnlid..."
    uint32_t             tile_index = 0;
    uint32_t             width      = 256;
    uint32_t             height     = 256;
    uint32_t             raw_len    = 0;
    bool                 is_empty   = false;
    std::vector<uint8_t> raw_pixels;  // uncompressed Alpha + Image planes
};

struct PreviewBlobInput {
    int32_t              width    = 0;
    int32_t              height   = 0;
    int32_t              canvas_w = 0;
    int32_t              canvas_h = 0;
    std::vector<uint8_t> png_bytes;
};

enum class HistoryPreviewSource : uint8_t {
    None               = 0,
    LiveSnapshot       = 1,
    CheckpointEmbedded = 2,
    SynthesizedDelta   = 3,
};

struct HistoryDocSummary {
    std::string  doc_id;
    std::wstring file_path;
    std::wstring display_name;
    std::string  last_open_utc;
    std::string  last_save_utc;
    int64_t      commit_count     = 0;
    int64_t      checkpoint_count = 0;
    int64_t      latest_commit_id = 0;
    int64_t      latest_cp_id     = 0;
    int64_t      latest_epoch     = 0;
};

struct HistorySnapshotItem {
    bool        is_checkpoint = false;
    int64_t     commit_id     = 0;  // 0 if pure checkpoint row
    int64_t     checkpoint_id = 0;
    std::string created_utc;
    int64_t     created_epoch = 0;
    int32_t     op_kind       = 0;  // 2=Stroke/Push, 3=Redo, 4=Undo, 5=Group, 10=Open, 11=Save, 12=IdleCheckpoint
    int32_t     dirty_tiles   = 0;
    bool        is_structural = false;
    std::string label;
    int64_t     file_size     = 0;  // checkpoint .clip size in bytes
    std::string session_id;         // originating CSP session_id (commits)
};

struct HistorySessionInfo {
    std::string session_id;
    uint32_t    pid                  = 0;
    int64_t     started_epoch        = 0;
    int64_t     last_heartbeat_epoch = 0;
    int32_t     clean_exit           = 0; // 0=running/unclean, 1=clean, 2=unclean(acked)
    bool        is_current           = false;
    bool        is_alive             = false;
};

struct CrashTraceEntry {
    int64_t     epoch = 0;
    uint32_t    pid   = 0;
    std::string exception_code;
};

enum class TimelineLandmarkKind : int32_t {
    Crash        = 0,
    SessionStart = 1,
    CleanExit    = 2,
    DayHeader    = 3,
    TimeBreak    = 4,
};

struct HistoryTimelineRow {
    bool                 is_landmark      = false;
    TimelineLandmarkKind landmark_kind    = TimelineLandmarkKind::DayHeader;
    int                  snap_index       = -1;
    int64_t              epoch            = 0;
    uint32_t             pid              = 0;
    int                  height           = 36;
    int                  y_top            = 0;
    bool                 is_latest_snap   = false;
    bool                 is_latest_save   = false;
    bool                 is_pre_crash     = false;
    int64_t              size_delta_bytes = 0;
    std::wstring         title;
    std::wstring         detail;
};

struct PendingRecoveryItem {
    std::string  doc_id;
    std::wstring original_path;
    std::wstring display_name;
    int64_t      latest_commit_id     = 0;
    int64_t      latest_checkpoint_id = 0;
    int64_t      commits_after_save   = 0;
    std::string  latest_utc;
    std::wstring atomic_backup_path;  // non-empty if crash occurred mid-Ctrl+S!
};

// Result of the check that every history carries its own drawing's name.
struct HistoryIdentityRepair {
    uint32_t wrong         = 0;     // rows whose path belonged to another drawing
    uint32_t from_rows     = 0;     // right path found in another row
    uint32_t from_recovery = 0;     // right path found in one of its own Clip Studio backups
    uint32_t unknown       = 0;     // rows left without a path
    bool     changed       = false;
    bool     out_of_time   = false;
    std::vector<std::pair<std::string, std::wstring>> found; // id -> right path
};

struct HistoryPruneStats {
    uint64_t total_bytes_before = 0;
    uint64_t total_bytes_after  = 0;
    uint64_t commits_pruned     = 0;
    uint64_t checkpoints_pruned = 0;
    uint64_t blobs_pruned       = 0;
};

namespace history_util {

inline int64_t utc_now_epoch_sec() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui{};
    ui.LowPart  = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    // Windows FILETIME epoch (1601) -> Unix epoch (1970)
    constexpr uint64_t kDiff = 116444736000000000ULL;
    return (ui.QuadPart >= kDiff) ? static_cast<int64_t>((ui.QuadPart - kDiff) / 10000000ULL) : 0;
}

inline int64_t file_mtime_epoch_sec(const std::wstring& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    ULARGE_INTEGER ui{};
    ui.LowPart  = fad.ftLastWriteTime.dwLowDateTime;
    ui.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    constexpr uint64_t kDiff = 116444736000000000ULL;
    return (ui.QuadPart >= kDiff) ? static_cast<int64_t>((ui.QuadPart - kDiff) / 10000000ULL) : 0;
}

inline uint64_t file_size_bytes(const std::wstring& path) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
}

inline std::string format_utc_iso(int64_t epoch_sec) {
    constexpr uint64_t kDiff = 116444736000000000ULL;
    ULARGE_INTEGER ui{};
    ui.QuadPart = kDiff + static_cast<uint64_t>(epoch_sec > 0 ? epoch_sec : 0) * 10000000ULL;
    FILETIME ft{ ui.LowPart, ui.HighPart };
    SYSTEMTIME st{};
    FileTimeToSystemTime(&ft, &st);
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

inline std::wstring format_local_display_time(int64_t epoch_sec) {
    constexpr uint64_t kDiff = 116444736000000000ULL;
    ULARGE_INTEGER ui{};
    ui.QuadPart = kDiff + static_cast<uint64_t>(epoch_sec > 0 ? epoch_sec : 0) * 10000000ULL;
    FILETIME ft{ ui.LowPart, ui.HighPart };
    SYSTEMTIME utc_st{}, loc_st{};
    FileTimeToSystemTime(&ft, &utc_st);
    SystemTimeToTzSpecificLocalTime(nullptr, &utc_st, &loc_st);
    const wchar_t* ampm = (loc_st.wHour >= 12) ? L"PM" : L"AM";
    WORD h12 = loc_st.wHour % 12;
    if (h12 == 0) h12 = 12;
    wchar_t buf[64]{};
    std::swprintf(buf, 64, L"%04u-%02u-%02u %2u:%02u:%02u %s",
                  loc_st.wYear, loc_st.wMonth, loc_st.wDay, h12, loc_st.wMinute, loc_st.wSecond, ampm);
    return std::wstring(buf);
}

inline SYSTEMTIME epoch_to_local_systemtime(int64_t epoch_sec) noexcept {
    constexpr uint64_t kDiff = 116444736000000000ULL;
    ULARGE_INTEGER ui{};
    ui.QuadPart = kDiff + static_cast<uint64_t>(epoch_sec > 0 ? epoch_sec : 0) * 10000000ULL;
    FILETIME ft{ ui.LowPart, ui.HighPart };
    SYSTEMTIME utc_st{}, loc_st{};
    FileTimeToSystemTime(&ft, &utc_st);
    SystemTimeToTzSpecificLocalTime(nullptr, &utc_st, &loc_st);
    return loc_st;
}

inline int64_t parse_utc_iso_epoch_sec(const char* iso) noexcept {
    if (!iso) return 0;
    unsigned y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (sscanf_s(iso, "%4u-%2u-%2uT%2u:%2u:%2uZ", &y, &mo, &d, &h, &mi, &s) != 6) {
        return 0;
    }
    SYSTEMTIME st{};
    st.wYear   = static_cast<WORD>(y);
    st.wMonth  = static_cast<WORD>(mo);
    st.wDay    = static_cast<WORD>(d);
    st.wHour   = static_cast<WORD>(h);
    st.wMinute = static_cast<WORD>(mi);
    st.wSecond = static_cast<WORD>(s);
    FILETIME ft{};
    if (!SystemTimeToFileTime(&st, &ft)) return 0;
    ULARGE_INTEGER ui{};
    ui.LowPart  = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kDiff = 116444736000000000ULL;
    return (ui.QuadPart >= kDiff) ? static_cast<int64_t>((ui.QuadPart - kDiff) / 10000000ULL) : 0;
}

inline std::wstring format_local_clock_time(int64_t epoch_sec, bool include_seconds = true) {
    const SYSTEMTIME loc = epoch_to_local_systemtime(epoch_sec);
    const wchar_t* ampm = (loc.wHour >= 12) ? L"PM" : L"AM";
    WORD h12 = loc.wHour % 12;
    if (h12 == 0) h12 = 12;
    wchar_t buf[32]{};
    if (include_seconds) {
        std::swprintf(buf, 32, L"%u:%02u:%02u %s", h12, loc.wMinute, loc.wSecond, ampm);
    } else {
        std::swprintf(buf, 32, L"%u:%02u %s", h12, loc.wMinute, ampm);
    }
    return std::wstring(buf);
}

inline int local_day_key(int64_t epoch_sec) noexcept {
    const SYSTEMTIME loc = epoch_to_local_systemtime(epoch_sec);
    return static_cast<int>(loc.wYear) * 10000 + static_cast<int>(loc.wMonth) * 100 + static_cast<int>(loc.wDay);
}

inline std::wstring format_day_header(int64_t epoch_sec, int64_t now_epoch) {
    static constexpr const wchar_t* kDow[7] = { L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat" };
    static constexpr const wchar_t* kMon[12] = { L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
                                                 L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec" };
    const SYSTEMTIME loc = epoch_to_local_systemtime(epoch_sec);
    const int key_e = local_day_key(epoch_sec);
    const int key_n = local_day_key(now_epoch);
    const int key_y = local_day_key(now_epoch - 86400LL);
    const wchar_t* dow = (loc.wDayOfWeek < 7) ? kDow[loc.wDayOfWeek] : L"";
    const wchar_t* mon = (loc.wMonth >= 1 && loc.wMonth <= 12) ? kMon[loc.wMonth - 1] : L"";
    wchar_t buf[64]{};
    if (key_e == key_n) {
        std::swprintf(buf, 64, L"TODAY  \x2014  %s, %s %u", dow, mon, loc.wDay);
    } else if (key_e == key_y) {
        std::swprintf(buf, 64, L"YESTERDAY  \x2014  %s, %s %u", dow, mon, loc.wDay);
    } else {
        std::swprintf(buf, 64, L"%s, %s %u, %u", dow, mon, loc.wDay, loc.wYear);
    }
    return std::wstring(buf);
}

inline std::wstring format_duration_short(int64_t delta_sec) {
    if (delta_sec < 0) delta_sec = 0;
    if (delta_sec < 60) return std::to_wstring(delta_sec) + L"s";
    const int64_t mins = delta_sec / 60;
    if (mins < 60) return std::to_wstring(mins) + L"m";
    const int64_t hrs = mins / 60;
    const int64_t rem_m = mins % 60;
    if (hrs < 24) {
        if (rem_m == 0) return std::to_wstring(hrs) + L"h";
        return std::to_wstring(hrs) + L"h " + std::to_wstring(rem_m) + L"m";
    }
    const int64_t days = hrs / 24;
    const int64_t rem_h = hrs % 24;
    if (rem_h == 0) return std::to_wstring(days) + L"d";
    return std::to_wstring(days) + L"d " + std::to_wstring(rem_h) + L"h";
}

inline std::wstring format_relative_age(int64_t epoch_sec, int64_t now_epoch) {
    const int64_t diff = now_epoch - epoch_sec;
    if (diff < 45) return L"just now";
    if (diff < 3600) return std::to_wstring(diff / 60) + L"m ago";
    if (diff < 86400) {
        const int64_t h = diff / 3600;
        const int64_t m = (diff % 3600) / 60;
        if (m == 0 || h >= 6) return std::to_wstring(h) + L"h ago";
        return std::to_wstring(h) + L"h " + std::to_wstring(m) + L"m ago";
    }
    const int64_t d = diff / 86400;
    return std::to_wstring(d) + L"d ago";
}

inline std::vector<CrashTraceEntry> read_crash_trace_entries(
    const wchar_t* path = nullptr
) {
    std::vector<CrashTraceEntry> out;
    if (!path) path = paths::crash_trace_path();
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) return out;
    char line[512]{};
    bool awaiting_exc = false;
    while (std::fgets(line, sizeof(line), f)) {
        if (line[0] == '[' && std::strstr(line, "UNHANDLED CRASH") != nullptr) {
            const int64_t ep = parse_utc_iso_epoch_sec(line + 1);
            uint32_t pid = 0;
            if (const char* pp = std::strstr(line, "pid=")) {
                pid = static_cast<uint32_t>(std::strtoul(pp + 4, nullptr, 10));
            }
            if (ep > 0) {
                CrashTraceEntry ce{};
                ce.epoch = ep;
                ce.pid   = pid;
                out.push_back(std::move(ce));
                awaiting_exc = true;
            }
        } else if (awaiting_exc && std::strncmp(line, "Exception=", 10) == 0 && !out.empty()) {
            const char* p = line + 10;
            const char* e = p;
            while (*e && *e != ' ' && *e != '\r' && *e != '\n') ++e;
            out.back().exception_code.assign(p, static_cast<size_t>(e - p));
            awaiting_exc = false;
        }
    }
    std::fclose(f);
    return out;
}

// Build a rich chronological (newest-first) display list interleaving snapshots with visual
// landmarks: CSP Crashes, New CSP Sessions, Day Headers, and Long Breaks (>= 20 min).
inline std::vector<HistoryTimelineRow> build_timeline_rows(
    const std::vector<HistorySnapshotItem>& snaps,
    const std::vector<HistorySessionInfo>&  sessions,
    const std::vector<CrashTraceEntry>&     crashes,
    int64_t                                 now_epoch,
    int*                                    out_crash_count = nullptr
) {
    static constexpr int kRowSnap    = 36;
    static constexpr int kRowCrash   = 32;
    static constexpr int kRowSession = 24;
    static constexpr int kRowDay     = 24;
    static constexpr int kRowBreak   = 22;

    std::vector<HistoryTimelineRow> rows;
    if (out_crash_count) *out_crash_count = 0;
    if (snaps.empty()) return rows;

    const int64_t newest_ep = snaps.front().created_epoch;
    const int64_t oldest_ep = snaps.back().created_epoch;

    // Sort sessions ascending by started_epoch to map timestamps cleanly to sessions
    std::vector<HistorySessionInfo> sess_asc = sessions;
    std::sort(sess_asc.begin(), sess_asc.end(), [](const HistorySessionInfo& a, const HistorySessionInfo& b) {
        return a.started_epoch < b.started_epoch;
    });

    auto find_session_idx_for_snap = [&](const HistorySnapshotItem& s) -> int {
        if (!s.session_id.empty()) {
            for (size_t i = 0; i < sess_asc.size(); ++i) {
                if (sess_asc[i].session_id == s.session_id) return static_cast<int>(i);
            }
        }
        int best = -1;
        for (size_t i = 0; i < sess_asc.size(); ++i) {
            if (sess_asc[i].started_epoch <= s.created_epoch + 5) {
                best = static_cast<int>(i);
            } else {
                break;
            }
        }
        return best;
    };

    // Collect deduplicated crash landmarks relevant to this document's timeline window
    struct CrashEvent {
        int64_t     epoch = 0;
        uint32_t    pid   = 0;
        std::string exc_code;
    };
    std::vector<CrashEvent> crash_events;

    auto add_crash_dedup = [&](int64_t ep, uint32_t pid, const std::string& exc) {
        if (ep <= 0) return;
        // Include crashes within [oldest_ep, newest_ep], OR within 6 hours after the document's newest snapshot
        if (ep < oldest_ep) return;
        if (ep > newest_ep && (ep - newest_ep) > 6LL * 3600LL) return;
        for (auto& existing : crash_events) {
            const bool same_pid = (pid != 0 && existing.pid == pid);
            const bool near_t   = (std::llabs(existing.epoch - ep) <= 120);
            if (same_pid || near_t) {
                if (existing.exc_code.empty() && !exc.empty()) existing.exc_code = exc;
                if (ep > existing.epoch) existing.epoch = ep;
                if (existing.pid == 0) existing.pid = pid;
                return;
            }
        }
        crash_events.push_back(CrashEvent{ ep, pid, exc });
    };

    // Source 1: Explicit crash trace log entries (exact timestamp + exception code)
    for (const auto& c : crashes) {
        add_crash_dedup(c.epoch, c.pid, c.exception_code);
    }
    // Source 2: Dead unclean sessions in history.db (catches crashes even without UEF trace!)
    for (const auto& s : sess_asc) {
        if (!s.is_current && !s.is_alive && (s.clean_exit == 0 || s.clean_exit == 2)) {
            const int64_t crash_ep = std::max(s.last_heartbeat_epoch, s.started_epoch);
            add_crash_dedup(crash_ep, s.pid, "");
        }
    }
    // Sort crashes newest-first
    std::sort(crash_events.begin(), crash_events.end(), [](const CrashEvent& a, const CrashEvent& b) {
        return a.epoch > b.epoch;
    });

    // Find newest manual Ctrl+S save index and precompute checkpoint size deltas
    int latest_save_idx = -1;
    for (size_t i = 0; i < snaps.size(); ++i) {
        if (snaps[i].op_kind == 11) { latest_save_idx = static_cast<int>(i); break; }
    }
    std::vector<int64_t> size_deltas(snaps.size(), 0);
    int64_t prev_older_cp_sz = 0;
    for (int i = static_cast<int>(snaps.size()) - 1; i >= 0; --i) {
        const auto& s = snaps[static_cast<size_t>(i)];
        if (s.is_checkpoint && s.file_size > 0) {
            if (prev_older_cp_sz > 0) size_deltas[static_cast<size_t>(i)] = s.file_size - prev_older_cp_sz;
            prev_older_cp_sz = s.file_size;
        }
    }

    int last_day_key = -1;
    auto maybe_push_day_header = [&](int64_t ep) {
        const int dk = local_day_key(ep);
        if (dk != last_day_key) {
            last_day_key = dk;
            HistoryTimelineRow dr{};
            dr.is_landmark   = true;
            dr.landmark_kind = TimelineLandmarkKind::DayHeader;
            dr.epoch         = ep;
            dr.height        = kRowDay;
            dr.title         = format_day_header(ep, now_epoch);
            rows.push_back(std::move(dr));
        }
    };

    size_t ci = 0;
    int crash_emitted = 0;
    bool next_snap_is_pre_crash = false;
    int prev_sess_idx = -1;
    int64_t prev_snap_ep = 0;

    auto emit_crash_row = [&](const CrashEvent& ce) {
        maybe_push_day_header(ce.epoch);
        HistoryTimelineRow cr{};
        cr.is_landmark   = true;
        cr.landmark_kind = TimelineLandmarkKind::Crash;
        cr.epoch         = ce.epoch;
        cr.pid           = ce.pid;
        cr.height        = kRowCrash;
        if (!ce.exc_code.empty()) {
            cr.title = L"CSP Crashed (" + utf8_to_wide(ce.exc_code) + L")";
        } else {
            cr.title = L"CSP Crashed Unexpectedly";
        }
        std::wstring det;
        if (ce.pid != 0) det = L"PID " + std::to_wstring(ce.pid) + L"  \x00B7  ";
        det += format_local_clock_time(ce.epoch, true);
        if (now_epoch - ce.epoch < 86400LL) {
            det += L"  \x00B7  " + format_relative_age(ce.epoch, now_epoch);
        }
        cr.detail = std::move(det);
        rows.push_back(std::move(cr));
        ++crash_emitted;
        next_snap_is_pre_crash = true;
    };

    for (size_t i = 0; i < snaps.size(); ++i) {
        const auto& s = snaps[i];
        const int cur_sess_idx = find_session_idx_for_snap(s);

        // Emit any crashes chronologically newer than (or at) this snapshot!
        bool emitted_crash_between = false;
        while (ci < crash_events.size() && crash_events[ci].epoch >= s.created_epoch) {
            emit_crash_row(crash_events[ci]);
            emitted_crash_between = true;
            ++ci;
        }

        // Between two adjacent snapshots (snaps[i-1] newer, snaps[i] older), emit session or break divider
        if (i > 0 && !emitted_crash_between) {
            const int64_t gap_sec = prev_snap_ep - s.created_epoch;
            if (prev_sess_idx != -1 && cur_sess_idx != -1 && prev_sess_idx != cur_sess_idx) {
                const auto& newer_sess = sess_asc[static_cast<size_t>(prev_sess_idx)];
                HistoryTimelineRow sr{};
                sr.is_landmark   = true;
                sr.landmark_kind = TimelineLandmarkKind::SessionStart;
                sr.epoch         = newer_sess.started_epoch;
                sr.pid           = newer_sess.pid;
                sr.height        = kRowSession;
                sr.title         = newer_sess.is_current ? L"Current CSP Session" : L"New CSP Session";
                sr.detail        = L"Started " + format_local_clock_time(newer_sess.started_epoch, false);
                if (gap_sec >= 20LL * 60LL) {
                    sr.detail += L"  \x00B7  " + format_duration_short(gap_sec) + L" gap";
                }
                rows.push_back(std::move(sr));
            } else if (gap_sec >= 20LL * 60LL && local_day_key(prev_snap_ep) == local_day_key(s.created_epoch)) {
                HistoryTimelineRow br{};
                br.is_landmark   = true;
                br.landmark_kind = TimelineLandmarkKind::TimeBreak;
                br.epoch         = s.created_epoch;
                br.height        = kRowBreak;
                br.title         = format_duration_short(gap_sec) + L" break";
                rows.push_back(std::move(br));
            }
        }

        maybe_push_day_header(s.created_epoch);

        HistoryTimelineRow sr{};
        sr.is_landmark      = false;
        sr.snap_index       = static_cast<int>(i);
        sr.epoch            = s.created_epoch;
        sr.height           = kRowSnap;
        sr.is_latest_snap   = (i == 0);
        sr.is_latest_save   = (static_cast<int>(i) == latest_save_idx);
        sr.is_pre_crash     = next_snap_is_pre_crash;
        sr.size_delta_bytes = size_deltas[i];
        next_snap_is_pre_crash = false;
        rows.push_back(std::move(sr));

        prev_sess_idx = cur_sess_idx;
        prev_snap_ep  = s.created_epoch;
    }

    // Assign exact cumulative y_top pixel coordinates for O(1) rendering & hit-testing
    int y = 0;
    for (auto& r : rows) {
        r.y_top = y;
        y += r.height;
    }
    if (out_crash_count) *out_crash_count = crash_emitted;
    return rows;
}

inline void ensure_directory_recursive(const std::wstring& dir) {
    if (dir.empty()) return;
    if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    const size_t pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        ensure_directory_recursive(dir.substr(0, pos));
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

inline std::wstring extract_filename(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? path : path.substr(pos + 1);
}

inline std::wstring strip_extension(const std::wstring& name) {
    const size_t pos = name.find_last_of(L'.');
    return (pos == std::wstring::npos) ? name : name.substr(0, pos);
}

// Fast 128-bit content hash (two independent 64-bit avalanching lanes) for tile deduplication
inline std::array<uint8_t, 16> hash128_bytes(const uint8_t* data, size_t len) noexcept {
    uint64_t h1 = 0x9E3779B97F4A7C15ULL ^ static_cast<uint64_t>(len);
    uint64_t h2 = 0xBF58476D1CE4E5B9ULL ^ (static_cast<uint64_t>(len) * 0x94D049BB133111EBULL);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
#if defined(_M_X64) || defined(__x86_64__)
        const uint64_t v = *reinterpret_cast<const uint64_t*>(data + i);
#else
        uint64_t v = 0;
        std::memcpy(&v, data + i, 8);
#endif
        h1 ^= v * 0xBF58476D1CE4E5B9ULL;
        h1 = (h1 << 27) | (h1 >> 37);
        h1 = h1 * 5u + 0x52DCE729ULL;
        h2 ^= v * 0x94D049BB133111EBULL;
        h2 = (h2 << 31) | (h2 >> 33);
        h2 = h2 * 5u + 0x38495AB5ULL;
    }
    uint64_t tail = 0;
    for (size_t k = 0; i + k < len; ++k) {
        tail |= static_cast<uint64_t>(data[i + k]) << (k * 8u);
    }
    h1 ^= tail;
    h2 ^= tail * 0x9E3779B97F4A7C15ULL;
    auto fmix64 = [](uint64_t x) noexcept -> uint64_t {
        x ^= x >> 30;
        x *= 0xBF58476D1CE4E5B9ULL;
        x ^= x >> 27;
        x *= 0x94D049BB133111EBULL;
        x ^= x >> 31;
        return x;
    };
    h1 = fmix64(h1 ^ (h2 >> 17));
    h2 = fmix64(h2 ^ (h1 >> 19));
    std::array<uint8_t, 16> out{};
    std::memcpy(out.data(),     &h1, 8);
    std::memcpy(out.data() + 8, &h2, 8);
    return out;
}

inline std::string doc_id_from_path(const std::wstring& path) {
    // Normalize lowercase UTF-8 path -> 16-char stable hex doc_id
    std::wstring low = path;
    for (auto& ch : low) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch + 32);
        else if (ch == L'/') ch = L'\\';
    }
    const std::string u8 = wide_to_utf8(low);
    const auto h = hash128_bytes(reinterpret_cast<const uint8_t*>(u8.data()), u8.size());
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(16);
    for (int i = 0; i < 8; ++i) {
        out.push_back(kHex[(h[i] >> 4) & 0xFu]);
        out.push_back(kHex[h[i] & 0xFu]);
    }
    return out;
}

// Shown for a history whose file is not known.
inline constexpr wchar_t kUnknownDrawingName[] = L"Unknown drawing";

// A canvas that was never saved has no file. Its id comes from the name of Clip Studio's own backup of it, and its
// path is only a label for the browser.
inline std::string unsaved_canvas_doc_id(const std::wstring& stem) {
    return doc_id_from_path(L"unsaved://" + stem);
}

inline std::wstring unsaved_canvas_path(const std::wstring& canvas_name) {
    return L"Unsaved\\" + canvas_name + L".clip";
}

inline bool is_unsaved_canvas_path(const std::wstring& path) noexcept {
    static constexpr wchar_t kLow[] = L"unsaved\\";
    static constexpr wchar_t kUp[]  = L"UNSAVED\\";
    static constexpr size_t  kLen   = 8u;
    if (path.size() < kLen) return false;
    for (size_t i = 0; i < kLen; ++i) {
        const wchar_t c = (path[i] == L'/') ? L'\\' : path[i];
        if (c != kLow[i] && c != kUp[i]) return false;
    }
    return true;
}

// The one rule that ties a history to a file: the id is the hash of the path. An unsaved canvas is the exception,
// because its label does not hold the name its id was made from.
inline bool path_matches_doc_id(const std::string& doc_id, const std::wstring& path) {
    if (doc_id.empty() || path.empty()) return false;
    return is_unsaved_canvas_path(path) || doc_id == doc_id_from_path(path);
}

// Name and path as read from the database. Older versions could store another drawing's here, and a wrong name is
// worse than none.
inline void drop_foreign_label(const std::string& doc_id, std::wstring& path, std::wstring& name) {
    if (path_matches_doc_id(doc_id, path)) return;
    path.clear();
    name = kUnknownDrawingName;
}

inline bool is_pid_alive(uint32_t pid) noexcept {
    if (pid == 0) return false;
    if (pid == GetCurrentProcessId()) return true;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return false;
    DWORD code = 0;
    const bool alive = (GetExitCodeProcess(h, &code) != 0 && code == STILL_ACTIVE);
    CloseHandle(h);
    return alive;
}

inline uint32_t crc32_bytes(const void* data, size_t len) noexcept {
    uint32_t crc = 0xFFFFFFFFu;
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        crc ^= p[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
        }
    }
    return ~crc;
}

inline constexpr uint32_t kCtemMagic        = 0x4D455443u; // 'CTEM'
inline constexpr uint32_t kCtemVersion      = 1u;
inline constexpr uint32_t kCtemMaxTileBytes = 512u * 1024u;
inline constexpr uint32_t kCtemMaxFileBytes = 32u * 1024u * 1024u;

struct CtemHeaderPod {
    uint32_t magic         = kCtemMagic;
    uint32_t version       = kCtemVersion;
    uint32_t pid           = 0u;
    uint32_t reserved      = 0u;
    char     doc_id[64]{};
    int64_t  checkpoint_id = 0;
    int64_t  epoch_sec     = 0;
    uint32_t record_count  = 0u;
    uint32_t header_crc32  = 0u;
};

struct CtemRecordPod {
    uint8_t  uuid16[16]{};
    uint8_t  is_mask       = 0u;
    uint8_t  pad[3]{};
    uint32_t tiles_x       = 0u;
    uint32_t tiles_y       = 0u;
    uint32_t tile_idx      = 0u;
    uint32_t tile_w        = 0u;
    uint32_t tile_h        = 0u;
    uint32_t raw_len       = 0u;
    uint32_t payload_crc32 = 0u;
};

} // namespace history_util

// ============================================================================
// HistoryJournalStore — Thread-Safe SQLite WAL Store + Disk Cap Enforcer
// ============================================================================
class HistoryJournalStore {
public:
    HistoryJournalStore() = default;
    ~HistoryJournalStore() { close(true); }

    bool open(const std::wstring& root_dir, std::string& err) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (db_) return true;

        const auto& sq = WinSqlite3Api::get();
        if (!sq.ready()) {
            err = "winsqlite3.dll unavailable";
            return false;
        }

        root_dir_ = root_dir;
        while (!root_dir_.empty() && (root_dir_.back() == L'\\' || root_dir_.back() == L'/')) {
            root_dir_.pop_back();
        }
        checkpoints_dir_  = root_dir_ + L"\\checkpoints";
        recovered_dir_    = root_dir_ + L"\\recovered";
        atomic_guard_dir_ = root_dir_ + L"\\atomic_guard";
        db_path_          = root_dir_ + L"\\history.db";

        history_util::ensure_directory_recursive(root_dir_);
        history_util::ensure_directory_recursive(checkpoints_dir_);
        history_util::ensure_directory_recursive(recovered_dir_);
        history_util::ensure_directory_recursive(atomic_guard_dir_);
        history_util::ensure_directory_recursive(root_dir_ + L"\\emergency_sidecars");

        const std::string db_u8 = wide_to_utf8(db_path_);
        const int rc = sq.open_v2(
            db_u8.c_str(), &db_,
            WinSqlite3Api::kOpenRW | WinSqlite3Api::kOpenCreate | WinSqlite3Api::kOpenFullMtx,
            nullptr
        );
        if (rc != WinSqlite3Api::kOk || !db_) {
            err = "Failed to open history.db";
            db_ = nullptr;
            return false;
        }

        if (sq.busy_timeout) sq.busy_timeout(db_, 3000);

        const char* setup_sql =
            "PRAGMA journal_mode=WAL;"
            "PRAGMA synchronous=NORMAL;"
            "PRAGMA auto_vacuum=INCREMENTAL;"
            "PRAGMA temp_store=MEMORY;"
            "PRAGMA cache_size=-16384;"
            "CREATE TABLE IF NOT EXISTS documents ("
            "  doc_id TEXT PRIMARY KEY,"
            "  file_path TEXT NOT NULL,"
            "  display_name TEXT NOT NULL,"
            "  last_open_utc TEXT,"
            "  last_save_utc TEXT,"
            "  last_save_epoch INTEGER DEFAULT 0,"
            "  last_commit_id INTEGER DEFAULT 0"
            ");"
            "CREATE TABLE IF NOT EXISTS checkpoints ("
            "  checkpoint_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  doc_id TEXT NOT NULL,"
            "  created_utc TEXT NOT NULL,"
            "  created_epoch INTEGER NOT NULL,"
            "  reason TEXT NOT NULL,"
            "  file_path TEXT NOT NULL,"
            "  file_size INTEGER NOT NULL,"
            "  source_mtime INTEGER DEFAULT 0"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_cp_doc ON checkpoints(doc_id, checkpoint_id);"
            "CREATE TABLE IF NOT EXISTS commits ("
            "  commit_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  doc_id TEXT NOT NULL,"
            "  checkpoint_id INTEGER NOT NULL,"
            "  created_utc TEXT NOT NULL,"
            "  created_epoch INTEGER NOT NULL,"
            "  op_kind INTEGER NOT NULL,"
            "  dirty_tiles INTEGER NOT NULL,"
            "  is_structural INTEGER DEFAULT 0,"
            "  session_id TEXT"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_cm_doc ON commits(doc_id, commit_id);"
            "CREATE INDEX IF NOT EXISTS idx_cm_cp  ON commits(checkpoint_id, commit_id);"
            "CREATE TABLE IF NOT EXISTS tile_blobs ("
            "  hash BLOB PRIMARY KEY,"
            "  codec INTEGER NOT NULL,"
            "  raw_len INTEGER NOT NULL,"
            "  comp_len INTEGER NOT NULL,"
            "  data BLOB NOT NULL,"
            "  last_used_epoch INTEGER NOT NULL"
            ");"
            "CREATE TABLE IF NOT EXISTS commit_tiles ("
            "  commit_id INTEGER NOT NULL,"
            "  external_id TEXT NOT NULL,"
            "  tile_idx INTEGER NOT NULL,"
            "  tile_w INTEGER NOT NULL,"
            "  tile_h INTEGER NOT NULL,"
            "  raw_len INTEGER NOT NULL,"
            "  is_empty INTEGER NOT NULL,"
            "  tile_hash BLOB,"
            "  PRIMARY KEY(commit_id, external_id, tile_idx)"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_ct_hash ON commit_tiles(tile_hash);"
            "CREATE TABLE IF NOT EXISTS sessions ("
            "  session_id TEXT PRIMARY KEY,"
            "  pid INTEGER NOT NULL,"
            "  started_utc TEXT NOT NULL,"
            "  started_epoch INTEGER NOT NULL,"
            "  last_heartbeat_epoch INTEGER NOT NULL,"
            "  clean_exit INTEGER DEFAULT 0"
            ");";

        char* em = nullptr;
        if (sq.exec(db_, setup_sql, nullptr, nullptr, &em) != WinSqlite3Api::kOk) {
            err = em ? std::string(em) : std::string("history.db schema init failed");
            if (em && sq.sqlite_free) sq.sqlite_free(em);
            sq.close_v2(db_);
            db_ = nullptr;
            return false;
        }

        ensure_preview_schema_locked();
        ensure_layer_tree_schema_locked();

        // Start session record (clean_exit = 0 until graceful shutdown!)
        static std::atomic<uint64_t> s_sid_seq{0u};
        const uint64_t seq = s_sid_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const int64_t now = history_util::utc_now_epoch_sec();
        const DWORD pid = GetCurrentProcessId();
        char sid[80]{};
        std::snprintf(sid, sizeof(sid), "s_%llu_%u_%llu",
                      static_cast<unsigned long long>(now),
                      static_cast<unsigned>(pid),
                      static_cast<unsigned long long>(seq));
        session_id_ = sid;
        const std::string now_iso = history_util::format_utc_iso(now);

        void* st = nullptr;
        if (sq.prepare_v2(db_, "INSERT OR REPLACE INTO sessions(session_id,pid,started_utc,started_epoch,last_heartbeat_epoch,clean_exit) VALUES(?1,?2,?3,?4,?5,0);", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_int64(st, 2, static_cast<int64_t>(pid));
            sq.bind_text(st, 3, now_iso.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_int64(st, 4, now);
            sq.bind_int64(st, 5, now);
            sq.step(st);
            sq.finalize(st);
        }
        WriteRelease64(reinterpret_cast<volatile LONG64*>(&db_), reinterpret_cast<LONG64>(db_));
        return true;
    }

    void mark_session_running() {
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock() || !db_ || session_id_.empty()) return;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        if (sq.prepare_v2(db_, "UPDATE sessions SET clean_exit = 0, last_heartbeat_epoch = ?1 WHERE session_id = ?2;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_int64(st, 1, history_util::utc_now_epoch_sec());
            sq.bind_text(st, 2, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.step(st);
            sq.finalize(st);
        }
    }

    std::vector<HistorySessionInfo> list_sessions(int limit = 64) const {
        std::vector<HistorySessionInfo> res;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return res;
        const auto& sq = WinSqlite3Api::get();
        const char* q =
            "SELECT session_id, pid, started_epoch, last_heartbeat_epoch, clean_exit "
            "FROM sessions ORDER BY started_epoch DESC LIMIT ?1;";
        void* st = nullptr;
        if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_int(st, 1, limit);
            while (sq.step(st) == WinSqlite3Api::kRow) {
                HistorySessionInfo s{};
                if (const auto* p = sq.column_text(st, 0)) s.session_id = reinterpret_cast<const char*>(p);
                s.pid                  = static_cast<uint32_t>(sq.column_int64(st, 1));
                s.started_epoch        = sq.column_int64(st, 2);
                s.last_heartbeat_epoch = sq.column_int64(st, 3);
                s.clean_exit           = sq.column_int(st, 4);
                s.is_current           = (!session_id_.empty() && s.session_id == session_id_);
                s.is_alive             = s.is_current || history_util::is_pid_alive(s.pid);
                res.push_back(std::move(s));
            }
            sq.finalize(st);
        }
        return res;
    }

    void mark_clean_exit_now() {
        if (FatalCrashLatch::is_fatal_crash_cross_gen()) return;
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock() || !db_ || session_id_.empty()) return;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        if (sq.prepare_v2(db_, "UPDATE sessions SET clean_exit = 1, last_heartbeat_epoch = ?1 WHERE session_id = ?2;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_int64(st, 1, history_util::utc_now_epoch_sec());
            sq.bind_text(st, 2, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.step(st);
            sq.finalize(st);
        }
        sq.exec(db_, "PRAGMA wal_checkpoint(PASSIVE);", nullptr, nullptr, nullptr);
    }

    void close(bool clean_exit) {
        if (FatalCrashLatch::is_fatal_crash_cross_gen()) clean_exit = false;
        std::lock_guard<std::mutex> lk(mtx_);
        void* closing_db = db_;
        if (!closing_db) return;
        // Publish closed state atomically before teardown so UI-thread is_open() sees false immediately.
        WriteRelease64(reinterpret_cast<volatile LONG64*>(&db_), 0LL);
        const auto& sq = WinSqlite3Api::get();
        if (clean_exit && !session_id_.empty()) {
            void* st = nullptr;
            if (sq.prepare_v2(closing_db, "UPDATE sessions SET clean_exit = 1, last_heartbeat_epoch = ?1 WHERE session_id = ?2;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                sq.bind_int64(st, 1, history_util::utc_now_epoch_sec());
                sq.bind_text(st, 2, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.step(st);
                sq.finalize(st);
            }
            sq.exec(closing_db, "PRAGMA wal_checkpoint(TRUNCATE);", nullptr, nullptr, nullptr);
        }
        sq.close_v2(closing_db);
    }

    bool try_checkpoint_wal_passive_nonblocking() noexcept {
        try {
            std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
            if (!lk.owns_lock() || !db_) return false;
            const auto& sq = WinSqlite3Api::get();
            if (!sq.exec) return false;
            return sq.exec(db_, "PRAGMA wal_checkpoint(PASSIVE);", nullptr, nullptr, nullptr) == WinSqlite3Api::kOk;
        } catch (...) {
            return false;
        }
    }

    // Lock-free & Gen-0 ABI-preserving: reads db_ atomically without acquiring mtx_
    // (which the background SQLite worker holds during WAL I/O).
    bool is_open() const noexcept {
        static_assert(sizeof(void*) == sizeof(LONG64), "64-bit pointer required for ReadAcquire64");
        return ReadAcquire64(reinterpret_cast<const volatile LONG64*>(&db_)) != 0LL;
    }

    // Test seam for contention verification in csp_turbo_tests.exe.
    std::unique_lock<std::mutex> lock_for_test() const {
        return std::unique_lock<std::mutex>(mtx_);
    }

    // Safe, idempotent schema upgrade for preview_blobs + preview_hash columns
    // (also called on hot-reload when history.db is already open from Generation 0).
    bool ensure_preview_schema() {
        std::lock_guard<std::mutex> lk(mtx_);
        return ensure_preview_schema_locked();
    }

    std::wstring root_dir() const { return root_dir_; }
    std::wstring checkpoints_dir() const { return checkpoints_dir_; }
    std::wstring recovered_dir() const { return recovered_dir_; }
    std::wstring atomic_guard_dir() const { return atomic_guard_dir_; }
    std::wstring emergency_sidecar_dir() const { return root_dir_.empty() ? std::wstring() : (root_dir_ + L"\\emergency_sidecars"); }

    void touch_heartbeat() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_ || session_id_.empty()) return;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        if (sq.prepare_v2(db_, "UPDATE sessions SET last_heartbeat_epoch = ?1 WHERE session_id = ?2;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_int64(st, 1, history_util::utc_now_epoch_sec());
            sq.bind_text(st, 2, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.step(st);
            sq.finalize(st);
        }
    }

    void upsert_document(const std::string& doc_id, const std::wstring& file_path, bool is_save) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return;
        write_document_row_locked(doc_id, file_path, is_save, history_util::utc_now_epoch_sec());
    }

    // The file a history belongs to, or empty when it is not known.
    std::wstring document_path(const std::string& doc_id) const {
        std::lock_guard<std::mutex> lk(mtx_);
        return own_document_path_locked(doc_id);
    }

    // For the UI thread: gives up instead of waiting while the background writer holds the store.
    bool try_document_path(const std::string& doc_id, std::wstring& out_path) const {
        out_path.clear();
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock()) return false;
        out_path = own_document_path_locked(doc_id);
        return !out_path.empty();
    }

    // Older versions could store the name and path of one drawing in the history of another. This looks for the right
    // path in the other rows and in the RecoveryInfo of the history's own backups. Only a path that hashes to the id
    // counts, so nothing is guessed. What stays unresolved is shown as an unknown drawing until its file is opened again.
    //   read_recovery_info(clip, out_file_path, out_canvas_name) -> false when the file has none
    //   keep_going() -> false when the time is up or the worker has to stop; the next start does the rest. Nothing wrong
    //   is shown until then, because readers check the label too. The lock is never held while a backup is read.
    template <typename ReadRecoveryInfo, typename KeepGoing>
    HistoryIdentityRepair repair_document_identities(ReadRecoveryInfo&& read_recovery_info, KeepGoing&& keep_going) {
        struct Row { std::string id; std::wstring path; std::wstring name; };
        HistoryIdentityRepair res;
        std::vector<Row> rows;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!db_) return res;
            const auto& sq = WinSqlite3Api::get();
            void* st = nullptr;
            if (sq.prepare_v2(db_, "SELECT doc_id, file_path, display_name FROM documents;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    Row r;
                    if (const auto* p = sq.column_text(st, 0)) r.id   = reinterpret_cast<const char*>(p);
                    if (const auto* p = sq.column_text(st, 1)) r.path = utf8_to_wide(reinterpret_cast<const char*>(p));
                    if (const auto* p = sq.column_text(st, 2)) r.name = utf8_to_wide(reinterpret_cast<const char*>(p));
                    if (!r.id.empty()) rows.push_back(std::move(r));
                }
                sq.finalize(st);
            }
        }

        std::unordered_map<std::string, std::wstring> path_of;
        for (const auto& r : rows) {
            if (!r.path.empty() && !history_util::is_unsaved_canvas_path(r.path)) {
                path_of.emplace(history_util::doc_id_from_path(r.path), r.path);
            }
        }

        // First pass: no file is read, so the wrong names are gone quickly.
        std::vector<Row*> wrong_now, unknown_before;
        for (auto& r : rows) {
            const bool unsaved = history_util::is_unsaved_canvas_path(r.path);
            if (!unsaved && history_util::path_matches_doc_id(r.id, r.path)) continue;
            if (!keep_going()) { res.out_of_time = true; return res; }
            const auto hit = path_of.find(r.id);
            if (hit != path_of.end()) {
                ++res.wrong;
                ++res.from_rows;
                if (relabel_document(r.id, r.path, hit->second)) res.changed = true;
                res.found.emplace_back(r.id, hit->second);
                continue;
            }
            // The label of an unsaved canvas cannot be checked any further.
            if (unsaved) continue;
            const bool was_unknown = r.path.empty();
            if (!was_unknown) ++res.wrong;
            if (!was_unknown || r.name != history_util::kUnknownDrawingName) {
                if (relabel_document(r.id, r.path, std::wstring())) res.changed = true;
                r.path.clear();
            }
            (was_unknown ? unknown_before : wrong_now).push_back(&r);
        }

        // Second pass: ask the history's own backups. New cases first, in case the time runs out.
        wrong_now.insert(wrong_now.end(), unknown_before.begin(), unknown_before.end());
        for (Row* r : wrong_now) {
            std::wstring right;
            for (const auto& clip : backup_files_for_identity(r->id)) {
                if (!keep_going()) { res.out_of_time = true; break; }
                std::wstring file, canvas;
                if (!read_recovery_info(clip, file, canvas)) continue;
                if (!file.empty() && !history_util::is_unsaved_canvas_path(file) && history_util::doc_id_from_path(file) == r->id) {
                    right = file;
                } else if (file.empty() && !canvas.empty() && history_util::unsaved_canvas_doc_id(canvas) == r->id) {
                    right = history_util::unsaved_canvas_path(canvas);
                }
                if (!right.empty()) break;
            }
            if (!right.empty()) {
                ++res.from_recovery;
                if (relabel_document(r->id, std::wstring(), right)) res.changed = true;
                res.found.emplace_back(r->id, right);
            } else {
                ++res.unknown;
            }
        }
        return res;
    }

    int64_t register_checkpoint(
        const std::string&      doc_id,
        const std::wstring&     original_file_path,
        const std::wstring&     checkpoint_clip_path,
        const std::string&      reason,
        int64_t                 source_mtime_epoch,
        const PreviewBlobInput* preview = nullptr
    ) {
        bool has_prev = (preview != nullptr && preview->png_bytes.size() >= 16u);
        std::array<uint8_t, 16> prev_hash{};
        if (has_prev) {
            prev_hash = history_util::hash128_bytes(preview->png_bytes.data(), preview->png_bytes.size());
        }

        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return 0;
        const auto& sq = WinSqlite3Api::get();
        const int64_t now = history_util::utc_now_epoch_sec();
        const std::string now_iso = history_util::format_utc_iso(now);
        const std::string cp_u8   = wide_to_utf8(checkpoint_clip_path);
        const int64_t fsz         = static_cast<int64_t>(history_util::file_size_bytes(checkpoint_clip_path));

        // Ensure parent document row exists
        write_document_row_locked(doc_id, original_file_path, reason == "save", now);

        if (has_prev) {
            if (!store_preview_blob_locked(prev_hash, *preview, now)) {
                has_prev = false;
            }
        }

        int64_t cp_id = 0;
        void* st = nullptr;
        const char* sql = has_prev
            ? "INSERT INTO checkpoints(doc_id,created_utc,created_epoch,reason,file_path,file_size,source_mtime,preview_hash) "
              "VALUES(?1,?2,?3,?4,?5,?6,?7,?8);"
            : "INSERT INTO checkpoints(doc_id,created_utc,created_epoch,reason,file_path,file_size,source_mtime) "
              "VALUES(?1,?2,?3,?4,?5,?6,?7);";
        if (sq.prepare_v2(db_, sql, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 2, now_iso.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_int64(st, 3, now);
            sq.bind_text(st, 4, reason.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 5, cp_u8.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_int64(st, 6, fsz);
            sq.bind_int64(st, 7, source_mtime_epoch);
            if (has_prev) {
                sq.bind_blob(st, 8, prev_hash.data(), 16, WinSqlite3Api::transient_dtor());
            }
            if (sq.step(st) == WinSqlite3Api::kDone && sq.last_insert_rowid) {
                cp_id = sq.last_insert_rowid(db_);
            }
            sq.finalize(st);
        }
        return cp_id;
    }

    // Issue #92: O(1) check whether an intact checkpoint already exists for this exact
    // (doc_id, file_size, source_mtime), avoiding redundant 100+ MB copies on atomic save guards
    // and post-save read-only reopens.
    bool has_matching_checkpoint_locked(
        const std::string& doc_id,
        int64_t            file_size,
        int64_t            source_mtime_epoch
    ) {
        if (!db_) return false;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        const char* sql =
            "SELECT file_path FROM checkpoints WHERE doc_id=?1 AND file_size=?2 AND source_mtime=?3 "
            "ORDER BY checkpoint_id DESC LIMIT 1;";
        bool found = false;
        if (sq.prepare_v2(db_, sql, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_int64(st, 2, file_size);
            sq.bind_int64(st, 3, source_mtime_epoch);
            if (sq.step(st) == WinSqlite3Api::kRow) {
                const char* p = reinterpret_cast<const char*>(sq.column_text(st, 0));
                if (p && p[0]) {
                    const std::wstring wp = utf8_to_wide(std::string(p));
                    found = (GetFileAttributesW(wp.c_str()) != INVALID_FILE_ATTRIBUTES);
                }
            }
            sq.finalize(st);
        }
        return found;
    }

    bool has_matching_checkpoint(
        const std::string& doc_id,
        int64_t            file_size,
        int64_t            source_mtime_epoch
    ) {
        if (doc_id.empty() || file_size <= 0 || source_mtime_epoch <= 0) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        return has_matching_checkpoint_locked(doc_id, file_size, source_mtime_epoch);
    }

    // Non-blocking UI-thread variant: if the background worker currently holds mtx_, returns false
    // immediately so Ctrl+S falls back to the <0.2ms NTFS hard-link guard instead of stalling UI.
    bool has_matching_checkpoint_try_lock(
        const std::string& doc_id,
        int64_t            file_size,
        int64_t            source_mtime_epoch
    ) {
        if (doc_id.empty() || file_size <= 0 || source_mtime_epoch <= 0) return false;
        std::unique_lock<std::mutex> lk(mtx_, std::try_to_lock);
        if (!lk.owns_lock()) return false;
        return has_matching_checkpoint_locked(doc_id, file_size, source_mtime_epoch);
    }

    bool ensure_layer_tree_schema() {
        std::lock_guard<std::mutex> lk(mtx_);
        return ensure_layer_tree_schema_locked();
    }

    int64_t append_tile_commit(
        const std::string&                   doc_id,
        int64_t                              checkpoint_id,
        int32_t                              op_kind,
        bool                                 is_structural,
        const std::vector<JournalTileInput>& tiles,
        uint64_t*                            out_bytes_written   = nullptr,
        uint64_t*                            out_dedup_hits      = nullptr,
        const PreviewBlobInput*              preview             = nullptr,
        const char*                          override_session_id = nullptr,
        int64_t                              override_epoch_sec  = 0,
        const std::vector<uint8_t>*          tree_blob           = nullptr,
        bool*                                out_tree_stored     = nullptr
    ) {
        if (out_bytes_written) *out_bytes_written = 0;
        if (out_dedup_hits)    *out_dedup_hits    = 0;
        if (out_tree_stored)   *out_tree_stored   = false;
        const bool has_tree = (tree_blob != nullptr && tree_blob->size() >= 22u);
        if (tiles.empty() && !is_structural && !has_tree) return 0;

        bool has_prev = (preview != nullptr && preview->png_bytes.size() >= 16u);
        std::array<uint8_t, 16> prev_hash{};
        if (has_prev) {
            prev_hash = history_util::hash128_bytes(preview->png_bytes.data(), preview->png_bytes.size());
        }

        std::array<uint8_t, 16> tree_hash{};
        int32_t tree_codec = 0;
        std::vector<uint8_t> tree_payload;
        if (has_tree) {
            tree_hash = history_util::hash128_bytes(tree_blob->data(), tree_blob->size());
            const uint32_t raw_n = static_cast<uint32_t>(tree_blob->size());
            const uint32_t cap = raw_n + (raw_n >> 4) + 64u;
            std::vector<uint8_t> tcomp(cap);
            const uint32_t clen = lz4_compress_block(tree_blob->data(), raw_n, tcomp.data(), cap);
            if (clen > 0u && clen < raw_n) {
                tree_codec = 1;
                tree_payload.assign(tcomp.begin(), tcomp.begin() + clen);
            } else {
                tree_codec = 0;
                tree_payload = *tree_blob;
            }
        }

        // Compress + hash tiles OUTSIDE the SQLite lock!
        struct PreparedTile {
            std::string             ext_id;
            uint32_t                tile_index = 0;
            uint32_t                width      = 256;
            uint32_t                height     = 256;
            uint32_t                raw_len    = 0;
            bool                    is_empty   = false;
            std::array<uint8_t, 16> hash{};
            int32_t                 codec      = 0; // 0=raw, 1=lz4
            std::vector<uint8_t>    payload;
        };
        std::vector<PreparedTile> prepped;
        prepped.reserve(tiles.size());
        std::vector<uint8_t> lz4_scratch;

        for (const auto& t : tiles) {
            PreparedTile pt{};
            pt.ext_id     = t.external_id;
            pt.tile_index = t.tile_index;
            pt.width      = t.width;
            pt.height     = t.height;
            pt.raw_len    = t.raw_len;
            pt.is_empty   = t.is_empty || t.raw_pixels.empty();
            if (!pt.is_empty) {
                pt.raw_len = static_cast<uint32_t>(t.raw_pixels.size());
                pt.hash    = history_util::hash128_bytes(t.raw_pixels.data(), t.raw_pixels.size());
                const uint32_t cap = pt.raw_len + (pt.raw_len >> 4) + 64u;
                if (lz4_scratch.size() < cap) lz4_scratch.resize(cap);
                const uint32_t clen = lz4_compress_block(t.raw_pixels.data(), pt.raw_len, lz4_scratch.data(), cap);
                if (clen > 0 && clen < pt.raw_len) {
                    pt.codec = 1; // LZ4
                    pt.payload.assign(lz4_scratch.begin(), lz4_scratch.begin() + clen);
                } else {
                    pt.codec = 0; // raw fallback
                    pt.payload = t.raw_pixels;
                }
            }
            prepped.push_back(std::move(pt));
        }

        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return 0;
        const auto& sq = WinSqlite3Api::get();

        const int64_t now = (override_epoch_sec > 0) ? override_epoch_sec : history_util::utc_now_epoch_sec();
        const std::string now_iso = history_util::format_utc_iso(now);

        if (sq.exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
            return 0;
        }

        int64_t commit_id = 0;
        bool ok = true;

        // 0. Insert deduplicated preview PNG blob if supplied
        if (has_prev) {
            if (store_preview_blob_locked(prev_hash, *preview, now)) {
                if (out_bytes_written && sq.changes && sq.changes(db_) > 0) {
                    *out_bytes_written += preview->png_bytes.size();
                }
            } else {
                has_prev = false;
            }
        }

        // 0b. Insert deduplicated layer-tree snapshot blob if supplied
        bool store_tree_ref = false;
        if (has_tree && !tree_payload.empty()) {
            if (store_layer_tree_blob_locked(tree_hash, tree_codec, static_cast<uint32_t>(tree_blob->size()), tree_payload, now)) {
                store_tree_ref = true;
                if (out_bytes_written && sq.changes && sq.changes(db_) > 0) {
                    *out_bytes_written += tree_payload.size();
                }
            }
        }

        // 1. Insert commit row
        {
            void* st = nullptr;
            const char* csql =
                "INSERT INTO commits(doc_id,checkpoint_id,created_utc,created_epoch,op_kind,dirty_tiles,is_structural,session_id,preview_hash,tree_hash) "
                "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10);";
            if (sq.prepare_v2(db_, csql, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.bind_int64(st, 2, checkpoint_id);
                sq.bind_text(st, 3, now_iso.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.bind_int64(st, 4, now);
                sq.bind_int(st, 5, op_kind);
                sq.bind_int(st, 6, static_cast<int>(prepped.size()));
                sq.bind_int(st, 7, is_structural ? 1 : 0);
                const char* eff_sid = (override_session_id && override_session_id[0]) ? override_session_id : session_id_.c_str();
                sq.bind_text(st, 8, eff_sid, -1, WinSqlite3Api::transient_dtor());
                if (has_prev) {
                    sq.bind_blob(st, 9, prev_hash.data(), 16, WinSqlite3Api::transient_dtor());
                } else if (sq.bind_null) {
                    sq.bind_null(st, 9);
                } else {
                    sq.bind_blob(st, 9, "", 0, WinSqlite3Api::transient_dtor());
                }
                if (store_tree_ref) {
                    sq.bind_blob(st, 10, tree_hash.data(), 16, WinSqlite3Api::transient_dtor());
                } else if (sq.bind_null) {
                    sq.bind_null(st, 10);
                } else {
                    sq.bind_blob(st, 10, "", 0, WinSqlite3Api::transient_dtor());
                }
                if (sq.step(st) == WinSqlite3Api::kDone && sq.last_insert_rowid) {
                    commit_id = sq.last_insert_rowid(db_);
                } else {
                    ok = false;
                }
                sq.finalize(st);
            } else {
                ok = false;
            }
        }

        // 1b. If this commit captured a verified-complete live preview inline, backfill any
        //     immediately preceding preview-less slices from the same flush burst (<= 16 commits
        //     within 10s on the same doc_id + checkpoint_id) so multi-slice flushes never strand
        //     earlier commits at preview_hash = NULL!
        if (ok && commit_id > 0 && has_prev && checkpoint_id > 0) {
            void* bst = nullptr;
            const char* bsql =
                "UPDATE commits SET preview_hash = ?1 "
                "WHERE commit_id IN ("
                "  SELECT commit_id FROM commits "
                "  WHERE doc_id = ?2 AND checkpoint_id = ?3 AND commit_id < ?4 "
                "    AND preview_hash IS NULL AND created_epoch >= ?5 "
                "  ORDER BY commit_id DESC LIMIT 16"
                ");";
            if (sq.prepare_v2(db_, bsql, -1, &bst, nullptr) == WinSqlite3Api::kOk && bst) {
                sq.bind_blob(bst, 1, prev_hash.data(), 16, WinSqlite3Api::transient_dtor());
                sq.bind_text(bst, 2, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.bind_int64(bst, 3, checkpoint_id);
                sq.bind_int64(bst, 4, commit_id);
                sq.bind_int64(bst, 5, now - 10);
                sq.step(bst);
                sq.finalize(bst);
            }
        }

        // 2. Insert content-addressed tile blobs (OR IGNORE = instant dedup!) + commit_tiles refs
        if (ok && commit_id > 0 && !prepped.empty()) {
            void* st_blob = nullptr;
            void* st_ref  = nullptr;
            ok = (sq.prepare_v2(db_, "INSERT OR IGNORE INTO tile_blobs(hash,codec,raw_len,comp_len,data,last_used_epoch) VALUES(?1,?2,?3,?4,?5,?6);", -1, &st_blob, nullptr) == WinSqlite3Api::kOk && st_blob) &&
                 (sq.prepare_v2(db_, "INSERT OR REPLACE INTO commit_tiles(commit_id,external_id,tile_idx,tile_w,tile_h,raw_len,is_empty,tile_hash) VALUES(?1,?2,?3,?4,?5,?6,?7,?8);", -1, &st_ref, nullptr) == WinSqlite3Api::kOk && st_ref);

            if (ok) {
                for (const auto& pt : prepped) {
                    if (!pt.is_empty) {
                        sq.reset(st_blob);
                        if (sq.clear_bindings) sq.clear_bindings(st_blob);
                        sq.bind_blob(st_blob, 1, pt.hash.data(), 16, WinSqlite3Api::transient_dtor());
                        sq.bind_int(st_blob, 2, pt.codec);
                        sq.bind_int(st_blob, 3, static_cast<int>(pt.raw_len));
                        sq.bind_int(st_blob, 4, static_cast<int>(pt.payload.size()));
                        sq.bind_blob(st_blob, 5, pt.payload.data(), static_cast<int>(pt.payload.size()), WinSqlite3Api::transient_dtor());
                        sq.bind_int64(st_blob, 6, now);
                        if (sq.step(st_blob) != WinSqlite3Api::kDone) { ok = false; break; }
                        if (sq.changes && sq.changes(db_) > 0) {
                            if (out_bytes_written) *out_bytes_written += pt.payload.size();
                        } else {
                            if (out_dedup_hits) *out_dedup_hits += 1;
                        }
                    }

                    sq.reset(st_ref);
                    if (sq.clear_bindings) sq.clear_bindings(st_ref);
                    sq.bind_int64(st_ref, 1, commit_id);
                    sq.bind_text(st_ref, 2, pt.ext_id.c_str(), static_cast<int>(pt.ext_id.size()), WinSqlite3Api::transient_dtor());
                    sq.bind_int(st_ref, 3, static_cast<int>(pt.tile_index));
                    sq.bind_int(st_ref, 4, static_cast<int>(pt.width));
                    sq.bind_int(st_ref, 5, static_cast<int>(pt.height));
                    sq.bind_int(st_ref, 6, static_cast<int>(pt.raw_len));
                    sq.bind_int(st_ref, 7, pt.is_empty ? 1 : 0);
                    if (pt.is_empty) {
                        if (sq.bind_null) sq.bind_null(st_ref, 8);
                        else sq.bind_blob(st_ref, 8, "", 0, WinSqlite3Api::transient_dtor());
                    } else {
                        sq.bind_blob(st_ref, 8, pt.hash.data(), 16, WinSqlite3Api::transient_dtor());
                    }
                    if (sq.step(st_ref) != WinSqlite3Api::kDone) { ok = false; break; }
                }
            }
            if (st_blob) sq.finalize(st_blob);
            if (st_ref)  sq.finalize(st_ref);
        }

        if (ok && commit_id > 0) {
            void* ust = nullptr;
            if (sq.prepare_v2(db_, "UPDATE documents SET last_commit_id = ?1 WHERE doc_id = ?2;", -1, &ust, nullptr) == WinSqlite3Api::kOk && ust) {
                sq.bind_int64(ust, 1, commit_id);
                sq.bind_text(ust, 2, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.step(ust);
                sq.finalize(ust);
            }
            ok = (sq.exec(db_, "COMMIT;", nullptr, nullptr, nullptr) == WinSqlite3Api::kOk);
            if (!ok) {
                sq.exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
                commit_id = 0;
            }
        } else {
            sq.exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
            commit_id = 0;
        }
        if (out_tree_stored) *out_tree_stored = (ok && commit_id > 0 && store_tree_ref);
        return commit_id;
    }

    // Next-boot ingestion of emergency .ctem crash sidecars written lock-free during crashes.
    size_t ingest_emergency_sidecars(bool allow_self_pid_for_test = false) {
        if (!is_open()) return 0u;
        const std::wstring dir = emergency_sidecar_dir();
        if (dir.empty()) return 0u;

        std::vector<std::wstring> files;
        WIN32_FIND_DATAW fd{};
        HANDLE hf = FindFirstFileW((dir + L"\\*.ctem").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                    files.push_back(dir + L"\\" + fd.cFileName);
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
        if (files.empty()) return 0u;

        size_t total_ingested_tiles = 0u;
        const auto& sq = WinSqlite3Api::get();

        struct DecodedCtemTile {
            std::string          uuid_hex;
            bool                 is_mask  = false;
            uint32_t             tiles_x  = 0u;
            uint32_t             tiles_y  = 0u;
            uint32_t             tile_idx = 0u;
            uint32_t             tile_w   = 0u;
            uint32_t             tile_h   = 0u;
            std::vector<uint8_t> pixels;
        };

        for (const auto& full : files) {
            HANDLE fh = CreateFileW(full.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (fh == INVALID_HANDLE_VALUE) continue;
            LARGE_INTEGER fsz{};
            std::vector<uint8_t> buf;
            if (GetFileSizeEx(fh, &fsz) &&
                fsz.QuadPart >= static_cast<LONGLONG>(sizeof(history_util::CtemHeaderPod)) &&
                fsz.QuadPart <= 64LL * 1024LL * 1024LL) {
                buf.resize(static_cast<size_t>(fsz.QuadPart));
                size_t got_tot = 0u;
                while (got_tot < buf.size()) {
                    const DWORD chunk = static_cast<DWORD>(std::min<size_t>(buf.size() - got_tot, 4u * 1024u * 1024u));
                    DWORD got = 0u;
                    if (!ReadFile(fh, buf.data() + got_tot, chunk, &got, nullptr) || got == 0u) break;
                    got_tot += got;
                }
                buf.resize(got_tot);
            }
            CloseHandle(fh);

            if (buf.size() < sizeof(history_util::CtemHeaderPod)) {
                MoveFileExW(full.c_str(), (full + L".corrupt").c_str(), MOVEFILE_REPLACE_EXISTING);
                continue;
            }
            history_util::CtemHeaderPod hdr{};
            std::memcpy(&hdr, buf.data(), sizeof(hdr));
            const uint32_t expect_crc = history_util::crc32_bytes(
                &hdr, offsetof(history_util::CtemHeaderPod, header_crc32));
            if (hdr.magic != history_util::kCtemMagic ||
                hdr.version != history_util::kCtemVersion ||
                hdr.header_crc32 != expect_crc) {
                MoveFileExW(full.c_str(), (full + L".corrupt").c_str(), MOVEFILE_REPLACE_EXISTING);
                continue;
            }
            if (!allow_self_pid_for_test && hdr.pid != 0u &&
                hdr.pid != GetCurrentProcessId() && history_util::is_pid_alive(hdr.pid)) {
                continue;
            }
            size_t did_len = 0u;
            while (did_len < sizeof(hdr.doc_id) && hdr.doc_id[did_len] != '\0') ++did_len;
            const std::string doc_id(hdr.doc_id, did_len);
            if (doc_id.empty()) {
                MoveFileExW(full.c_str(), (full + L".corrupt").c_str(), MOVEFILE_REPLACE_EXISTING);
                continue;
            }

            std::vector<DecodedCtemTile> decoded;
            size_t off = sizeof(history_util::CtemHeaderPod);
            static constexpr char kHex[] = "0123456789ABCDEF";
            for (uint32_t i = 0u; i < hdr.record_count; ++i) {
                if (off + sizeof(history_util::CtemRecordPod) > buf.size()) break;
                history_util::CtemRecordPod rec{};
                std::memcpy(&rec, buf.data() + off, sizeof(rec));
                off += sizeof(rec);
                if (rec.raw_len > history_util::kCtemMaxTileBytes ||
                    rec.tile_w == 0u || rec.tile_w > 1024u ||
                    rec.tile_h == 0u || rec.tile_h > 1024u ||
                    off + rec.raw_len > buf.size()) {
                    break;
                }
                const uint32_t pcrc = (rec.raw_len > 0u)
                    ? history_util::crc32_bytes(buf.data() + off, rec.raw_len)
                    : 0u;
                if (rec.raw_len > 0u && pcrc != rec.payload_crc32) {
                    break; // Keep valid preceding records if tail is torn/corrupt!
                }
                DecodedCtemTile dt{};
                dt.uuid_hex.reserve(32u);
                for (int b = 0; b < 16; ++b) {
                    dt.uuid_hex.push_back(kHex[(rec.uuid16[b] >> 4) & 0xFu]);
                    dt.uuid_hex.push_back(kHex[rec.uuid16[b] & 0xFu]);
                }
                dt.is_mask  = (rec.is_mask != 0u);
                dt.tiles_x  = rec.tiles_x;
                dt.tiles_y  = rec.tiles_y;
                dt.tile_idx = rec.tile_idx;
                dt.tile_w   = rec.tile_w;
                dt.tile_h   = rec.tile_h;
                if (rec.raw_len > 0u) {
                    dt.pixels.assign(buf.data() + off, buf.data() + off + rec.raw_len);
                }
                off += rec.raw_len;
                decoded.push_back(std::move(dt));
            }

            if (decoded.empty()) {
                MoveFileExW(full.c_str(), (full + L".corrupt").c_str(), MOVEFILE_REPLACE_EXISTING);
                continue;
            }

            int64_t cp_id = hdr.checkpoint_id;
            std::wstring cp_path;
            int64_t doc_last_save = 0;
            bool doc_exists = false;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!db_) break;
                if (cp_id > 0) {
                    void* st = nullptr;
                    if (sq.prepare_v2(db_, "SELECT file_path FROM checkpoints WHERE checkpoint_id = ?1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                        sq.bind_int64(st, 1, cp_id);
                        if (sq.step(st) == WinSqlite3Api::kRow) {
                            const auto* p = sq.column_text(st, 0);
                            if (p) {
                                const std::wstring cand = utf8_to_wide(reinterpret_cast<const char*>(p));
                                if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                                    cp_path = cand;
                                }
                            }
                        }
                        sq.finalize(st);
                    }
                }
                if (cp_path.empty()) {
                    void* st = nullptr;
                    if (sq.prepare_v2(db_, "SELECT checkpoint_id, file_path FROM checkpoints WHERE doc_id = ?1 ORDER BY checkpoint_id DESC;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                        sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                        while (sq.step(st) == WinSqlite3Api::kRow) {
                            const auto* p = sq.column_text(st, 1);
                            if (p) {
                                const std::wstring cand = utf8_to_wide(reinterpret_cast<const char*>(p));
                                if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                                    cp_id   = sq.column_int64(st, 0);
                                    cp_path = cand;
                                    break;
                                }
                            }
                        }
                        sq.finalize(st);
                    }
                }
                {
                    void* dst = nullptr;
                    if (sq.prepare_v2(db_, "SELECT last_save_epoch FROM documents WHERE doc_id = ?1;", -1, &dst, nullptr) == WinSqlite3Api::kOk && dst) {
                        sq.bind_text(dst, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                        if (sq.step(dst) == WinSqlite3Api::kRow) {
                            doc_exists    = true;
                            doc_last_save = sq.column_int64(dst, 0);
                        }
                        sq.finalize(dst);
                    }
                }
            }

            std::unordered_map<std::string, std::pair<std::string, std::string>> ext_map;
            if (!cp_path.empty()) {
                const auto extracted = extract_layer_external_ids_from_clip(cp_path);
                for (const auto& r : extracted) {
                    ext_map[r.layer_uuid_hex] = { r.render_ext_id, r.mask_ext_id };
                }
            }

            std::vector<JournalTileInput> jtiles;
            jtiles.reserve(decoded.size());
            for (auto& dt : decoded) {
                JournalTileInput jti{};
                auto eit = ext_map.find(dt.uuid_hex);
                if (eit != ext_map.end()) {
                    const std::string& chosen = dt.is_mask ? eit->second.second : eit->second.first;
                    if (chosen.size() == 40u) {
                        jti.external_id = chosen;
                    }
                }
                if (jti.external_id.empty()) {
                    jti.external_id = make_live_layer_external_key(
                        dt.uuid_hex, dt.is_mask,
                        std::max<uint32_t>(1u, dt.tiles_x),
                        std::max<uint32_t>(1u, dt.tiles_y));
                }
                jti.tile_index = dt.tile_idx;
                jti.width      = dt.tile_w;
                jti.height     = dt.tile_h;
                jti.raw_len    = static_cast<uint32_t>(dt.pixels.size());
                jti.is_empty   = dt.pixels.empty();
                jti.raw_pixels = std::move(dt.pixels);
                jtiles.push_back(std::move(jti));
            }

            const int64_t eff_epoch = (hdr.epoch_sec > 0) ? hdr.epoch_sec : history_util::utc_now_epoch_sec();
            const std::string sid = "ctem_" + std::to_string(eff_epoch) + "_" + std::to_string(hdr.pid);
            const uint32_t sess_pid = (hdr.pid == GetCurrentProcessId()) ? 0u : hdr.pid;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!db_) break;
                if (!doc_exists) {
                    const std::string iso = history_util::format_utc_iso(eff_epoch);
                    void* ist = nullptr;
                    if (sq.prepare_v2(db_, "INSERT OR IGNORE INTO documents(doc_id,file_path,display_name,last_open_utc,last_save_utc,last_save_epoch,last_commit_id) VALUES(?1,?2,?3,?4,'',0,0);", -1, &ist, nullptr) == WinSqlite3Api::kOk && ist) {
                        sq.bind_text(ist, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                        sq.bind_text(ist, 2, "", 0, WinSqlite3Api::transient_dtor());
                        sq.bind_text(ist, 3, wide_to_utf8(history_util::kUnknownDrawingName).c_str(), -1, WinSqlite3Api::transient_dtor());
                        sq.bind_text(ist, 4, iso.c_str(), -1, WinSqlite3Api::transient_dtor());
                        sq.step(ist);
                        sq.finalize(ist);
                    }
                }
                const std::string siso = history_util::format_utc_iso(eff_epoch);
                void* sst = nullptr;
                if (sq.prepare_v2(db_, "INSERT OR REPLACE INTO sessions(session_id,pid,started_utc,started_epoch,last_heartbeat_epoch,clean_exit) VALUES(?1,?2,?3,?4,?5,0);", -1, &sst, nullptr) == WinSqlite3Api::kOk && sst) {
                    sq.bind_text(sst, 1, sid.c_str(), -1, WinSqlite3Api::transient_dtor());
                    sq.bind_int64(sst, 2, static_cast<int64_t>(sess_pid));
                    sq.bind_text(sst, 3, siso.c_str(), -1, WinSqlite3Api::transient_dtor());
                    sq.bind_int64(sst, 4, eff_epoch);
                    sq.bind_int64(sst, 5, eff_epoch);
                    sq.step(sst);
                    sq.finalize(sst);
                }
            }
            const int64_t commit_epoch = (doc_last_save > 0 && eff_epoch < doc_last_save) ? eff_epoch : eff_epoch;
            const int64_t cid = append_tile_commit(
                doc_id, cp_id, /*op_kind=*/13, /*is_structural=*/false, jtiles,
                nullptr, nullptr, nullptr, sid.c_str(), commit_epoch);
            if (cid > 0) {
                total_ingested_tiles += jtiles.size();
                DeleteFileW(full.c_str());
            }
        }
        return total_ingested_tiles;
    }

    // Attach a deferred live preview PNG to an existing commit whose preview_hash is still NULL.
    // Strictly idempotent: never overwrites a commit that already holds a live preview.
    // When `expected_doc_id` is provided, verifies document ownership (prevents cross-tab bleed)
    // and optionally backfills up to 16 preceding NULL-preview slices from the same flush burst.
    bool attach_commit_preview(
        int64_t                 commit_id,
        const PreviewBlobInput& preview,
        uint64_t*               out_bytes_written      = nullptr,
        const std::string&      expected_doc_id        = {},
        int64_t                 expected_checkpoint_id = 0,
        bool                    backfill_burst         = false
    ) {
        if ((commit_id <= 0 && (!backfill_burst || expected_doc_id.empty() || expected_checkpoint_id <= 0)) ||
            preview.png_bytes.size() < 16u) {
            return false;
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return false;
        const auto& sq = WinSqlite3Api::get();
        if (sq.exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) return false;

        const int64_t now = history_util::utc_now_epoch_sec();
        const std::array<uint8_t, 16> prev_hash =
            history_util::hash128_bytes(preview.png_bytes.data(), preview.png_bytes.size());

        bool ok = store_preview_blob_locked(prev_hash, preview, now);
        int total_updated = 0;
        if (ok && commit_id > 0) {
            void* ust = nullptr;
            const char* usql = expected_doc_id.empty()
                ? "UPDATE commits SET preview_hash = ?1 WHERE commit_id = ?2 AND preview_hash IS NULL;"
                : "UPDATE commits SET preview_hash = ?1 WHERE commit_id = ?2 AND doc_id = ?3 AND preview_hash IS NULL;";
            if (sq.prepare_v2(db_, usql, -1, &ust, nullptr) == WinSqlite3Api::kOk && ust) {
                sq.bind_blob(ust, 1, prev_hash.data(), 16, WinSqlite3Api::transient_dtor());
                sq.bind_int64(ust, 2, commit_id);
                if (!expected_doc_id.empty()) {
                    sq.bind_text(ust, 3, expected_doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                }
                ok = (sq.step(ust) == WinSqlite3Api::kDone);
                if (ok && sq.changes) total_updated += sq.changes(db_);
                sq.finalize(ust);
            } else {
                ok = false;
            }
        }
        if (ok && backfill_burst && !expected_doc_id.empty() && expected_checkpoint_id > 0) {
            void* bst = nullptr;
            const char* bsql = (commit_id > 0)
                ? "UPDATE commits SET preview_hash = ?1 "
                  "WHERE commit_id IN ("
                  "  SELECT commit_id FROM commits "
                  "  WHERE doc_id = ?2 AND checkpoint_id = ?3 AND commit_id <= ?4 "
                  "    AND preview_hash IS NULL AND created_epoch >= ?5 "
                  "  ORDER BY commit_id DESC LIMIT 16"
                  ");"
                : "UPDATE commits SET preview_hash = ?1 "
                  "WHERE commit_id IN ("
                  "  SELECT commit_id FROM commits "
                  "  WHERE doc_id = ?2 AND checkpoint_id = ?3 "
                  "    AND preview_hash IS NULL AND created_epoch >= ?4 "
                  "  ORDER BY commit_id DESC LIMIT 16"
                  ");";
            if (sq.prepare_v2(db_, bsql, -1, &bst, nullptr) == WinSqlite3Api::kOk && bst) {
                sq.bind_blob(bst, 1, prev_hash.data(), 16, WinSqlite3Api::transient_dtor());
                sq.bind_text(bst, 2, expected_doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.bind_int64(bst, 3, expected_checkpoint_id);
                if (commit_id > 0) {
                    sq.bind_int64(bst, 4, commit_id);
                    sq.bind_int64(bst, 5, now - 15);
                } else {
                    sq.bind_int64(bst, 4, now - 15);
                }
                if (sq.step(bst) == WinSqlite3Api::kDone && sq.changes) {
                    total_updated += sq.changes(db_);
                }
                sq.finalize(bst);
            }
        }
        if (ok) {
            ok = (sq.exec(db_, "COMMIT;", nullptr, nullptr, nullptr) == WinSqlite3Api::kOk);
            if (ok && out_bytes_written && total_updated > 0) {
                *out_bytes_written += preview.png_bytes.size();
            }
        } else {
            sq.exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
        return ok && (total_updated > 0 || expected_doc_id.empty());
    }

    // Reconstruct any commit (or pure checkpoint) into a 100% verified standalone .clip file!
    // Automatically embeds the snapshot's up-to-date CanvasPreview PNG into CHNKSQLi when available
    // and allowed (`allow_commit_preview_embed = true`).
    bool reconstruct_snapshot_to_clip(
        const std::string&      doc_id,
        int64_t                 target_commit_id,     // 0 = export pure checkpoint_id
        int64_t                 target_checkpoint_id, // if 0, inferred from target_commit_id
        const std::wstring&     out_clip_path,
        std::string&            err,
        const PreviewBlobInput* override_preview            = nullptr,
        PreviewBlobInput*       out_used_preview            = nullptr,
        bool                    allow_commit_preview_embed  = true,
        bool                    best_effort                 = false,
        size_t*                 out_skipped_corrupt_tiles   = nullptr,
        ClipSpliceStats*        out_splice_stats            = nullptr,
        bool*                   out_degraded                = nullptr
    ) {
        if (out_skipped_corrupt_tiles) *out_skipped_corrupt_tiles = 0u;
        if (out_degraded) *out_degraded = false;
        bool degraded = false;
        std::wstring base_cp_path;
        struct LiveWorldAccum {
            bool     has_any_origin = false;
            bool     inited         = false;
            int32_t  base_ox        = 0;
            int32_t  base_oy        = 0;
            uint32_t tw_ref         = 256u;
            uint32_t th_ref         = 256u;
            int64_t  min_tx_w       = 0;
            int64_t  min_ty_w       = 0;
            int64_t  max_rx_w       = 0;
            int64_t  max_ry_w       = 0;
            std::unordered_map<uint64_t, ClipTileOverride> tiles;
        };
        std::unordered_map<std::string, std::unordered_map<uint32_t, ClipTileOverride>> latest_tiles;
        std::unordered_map<std::string, LiveWorldAccum> latest_live_xy;
        ClipLayerTreeSnapshot tree_snap{};
        bool have_tree_snap = false;
        PreviewBlobInput chosen_preview{};
        bool have_preview = false;
        if (override_preview && override_preview->png_bytes.size() >= 16u) {
            chosen_preview = *override_preview;
            have_preview   = true;
        }

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!db_) { err = "history.db not open"; return false; }
            const auto& sq = WinSqlite3Api::get();

            int64_t cp_id = target_checkpoint_id;
            if (cp_id <= 0 && target_commit_id > 0) {
                void* st = nullptr;
                if (sq.prepare_v2(db_, "SELECT checkpoint_id FROM commits WHERE commit_id = ?1 AND doc_id = ?2;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    sq.bind_int64(st, 1, target_commit_id);
                    sq.bind_text(st, 2, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                    if (sq.step(st) == WinSqlite3Api::kRow) cp_id = sq.column_int64(st, 0);
                    sq.finalize(st);
                }
            }
            if (cp_id <= 0) { err = "No base checkpoint found for snapshot"; return false; }

            {
                void* st = nullptr;
                if (sq.prepare_v2(db_, "SELECT file_path FROM checkpoints WHERE checkpoint_id = ?1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    sq.bind_int64(st, 1, cp_id);
                    if (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* p = sq.column_text(st, 0);
                        if (p) base_cp_path = utf8_to_wide(reinterpret_cast<const char*>(p));
                    }
                    sq.finalize(st);
                }
            }
            if (base_cp_path.empty() || GetFileAttributesW(base_cp_path.c_str()) == INVALID_FILE_ATTRIBUTES) {
                err = "Base checkpoint .clip file missing on disk";
                return false;
            }

            if (target_commit_id > 0) {
                if (!have_preview && allow_commit_preview_embed) {
                    // Prefer the target commit's own preview, or the newest preview <= target_commit_id on this checkpoint
                    const char* pq =
                        "SELECT p.width, p.height, p.canvas_w, p.canvas_h, p.data "
                        "FROM commits c "
                        "JOIN preview_blobs p ON p.hash = c.preview_hash "
                        "WHERE c.doc_id = ?1 AND c.checkpoint_id = ?2 AND c.commit_id <= ?3 AND c.preview_hash IS NOT NULL "
                        "ORDER BY c.commit_id DESC LIMIT 1;";
                    void* pst = nullptr;
                    if (sq.prepare_v2(db_, pq, -1, &pst, nullptr) == WinSqlite3Api::kOk && pst) {
                        sq.bind_text(pst, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                        sq.bind_int64(pst, 2, cp_id);
                        sq.bind_int64(pst, 3, target_commit_id);
                        if (sq.step(pst) == WinSqlite3Api::kRow) {
                            const auto* b = reinterpret_cast<const uint8_t*>(sq.column_blob(pst, 4));
                            const int   n = sq.column_bytes(pst, 4);
                            if (b && n >= 16) {
                                chosen_preview.width    = sq.column_int(pst, 0);
                                chosen_preview.height   = sq.column_int(pst, 1);
                                chosen_preview.canvas_w = sq.column_int(pst, 2);
                                chosen_preview.canvas_h = sq.column_int(pst, 3);
                                chosen_preview.png_bytes.assign(b, b + static_cast<size_t>(n));
                                have_preview = true;
                            }
                        }
                        sq.finalize(pst);
                    }
                }

                    // Load newest layer-tree snapshot <= target_commit_id for this checkpoint
                    if (table_has_column_locked("commits", "tree_hash")) {
                        const char* tq =
                            "SELECT lt.codec, lt.raw_len, lt.data "
                            "FROM commits c "
                            "JOIN layer_tree_blobs lt ON lt.hash = c.tree_hash "
                            "WHERE c.doc_id = ?1 AND c.checkpoint_id = ?2 AND c.commit_id <= ?3 AND c.tree_hash IS NOT NULL "
                            "ORDER BY c.commit_id DESC LIMIT 1;";
                        void* tst = nullptr;
                        if (sq.prepare_v2(db_, tq, -1, &tst, nullptr) == WinSqlite3Api::kOk && tst) {
                            sq.bind_text(tst, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                            sq.bind_int64(tst, 2, cp_id);
                            sq.bind_int64(tst, 3, target_commit_id);
                            if (sq.step(tst) == WinSqlite3Api::kRow) {
                                const int tcodec = sq.column_int(tst, 0);
                                const uint32_t traw = static_cast<uint32_t>(std::max(0, sq.column_int(tst, 1)));
                                const auto* tb = reinterpret_cast<const uint8_t*>(sq.column_blob(tst, 2));
                                const int tn = sq.column_bytes(tst, 2);
                                if (tb && tn > 0 && traw >= 22u && traw <= (32u << 20)) {
                                    std::vector<uint8_t> raw_tree;
                                    bool dec_ok = false;
                                    if (tcodec == 1) {
                                        raw_tree.resize(traw);
                                        dec_ok = lz4_decompress_block(tb, static_cast<uint32_t>(tn), raw_tree.data(), traw);
                                    } else {
                                        raw_tree.assign(tb, tb + static_cast<size_t>(tn));
                                        dec_ok = true;
                                    }
                                    if (dec_ok) {
                                        have_tree_snap = deserialize_layer_tree_snapshot(raw_tree.data(), raw_tree.size(), tree_snap);
                                    }
                                }
                            }
                            sq.finalize(tst);
                        }
                    }

                    // Replay all commit_tiles belonging to cp_id up to target_commit_id in ascending commit_id order!
                const char* q =
                    "SELECT ct.external_id, ct.tile_idx, ct.tile_w, ct.tile_h, ct.raw_len, ct.is_empty, "
                    "       tb.codec, tb.data "
                    "FROM commit_tiles ct "
                    "JOIN commits c ON c.commit_id = ct.commit_id "
                    "LEFT JOIN tile_blobs tb ON tb.hash = ct.tile_hash "
                    "WHERE c.doc_id = ?1 AND c.checkpoint_id = ?2 AND c.commit_id <= ?3 "
                    "ORDER BY c.commit_id ASC;";
                void* st = nullptr;
                if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                    sq.bind_int64(st, 2, cp_id);
                    sq.bind_int64(st, 3, target_commit_id);
                    int step_rc = WinSqlite3Api::kRow;
                    while ((step_rc = sq.step(st)) == WinSqlite3Api::kRow) {
                        const auto* eidp = sq.column_text(st, 0);
                        if (!eidp) continue;
                        std::string eid(reinterpret_cast<const char*>(eidp));
                        ClipTileOverride ov{};
                        ov.tile_index = static_cast<uint32_t>(sq.column_int(st, 1));
                        ov.width      = static_cast<uint32_t>(sq.column_int(st, 2));
                        ov.height     = static_cast<uint32_t>(sq.column_int(st, 3));
                        ov.raw_len    = static_cast<uint32_t>(sq.column_int(st, 4));
                        ov.is_empty   = (sq.column_int(st, 5) != 0);
                        if (!ov.is_empty) {
                            const int codec = sq.column_int(st, 6);
                            const auto* b   = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 7));
                            const int bn    = sq.column_bytes(st, 7);
                            if (!b || bn <= 0 || ov.raw_len == 0u || ov.raw_len > (16u * 1024u * 1024u)) {
                                if (best_effort) {
                                    degraded = true;
                                    if (out_skipped_corrupt_tiles) ++(*out_skipped_corrupt_tiles);
                                    continue;
                                }
                                sq.finalize(st);
                                err = "Referenced tile blob missing or invalid raw_len in history.db";
                                return false;
                            }
                            if (codec == 1) {
                                ov.raw_pixels.resize(ov.raw_len);
                                if (!lz4_decompress_block(b, static_cast<uint32_t>(bn), ov.raw_pixels.data(), ov.raw_len)) {
                                    if (best_effort) {
                                        degraded = true;
                                        if (out_skipped_corrupt_tiles) ++(*out_skipped_corrupt_tiles);
                                        continue;
                                    }
                                    sq.finalize(st);
                                    err = "LZ4 tile decompression failed";
                                    return false;
                                }
                            } else {
                                if (static_cast<uint32_t>(bn) != ov.raw_len) {
                                    if (best_effort) {
                                        degraded = true;
                                        if (out_skipped_corrupt_tiles) ++(*out_skipped_corrupt_tiles);
                                        continue;
                                    }
                                    sq.finalize(st);
                                    err = "Uncompressed tile blob length mismatch in history.db";
                                    return false;
                                }
                                ov.raw_pixels.assign(b, b + bn);
                            }
                        }
                        LiveLayerExternalKey lk{};
                        if (parse_live_layer_external_key(eid, lk)) {
                            std::string norm = "live:" + lk.uuid_hex + (lk.is_mask ? ":m" : ":r");
                            if (lk.tiles_x > 0u) {
                                auto& acc = latest_live_xy[norm];
                                const uint32_t tw = (ov.width > 0u) ? ov.width : acc.tw_ref;
                                const uint32_t th = (ov.height > 0u) ? ov.height : acc.th_ref;
                                acc.tw_ref = tw; acc.th_ref = th;
                                int64_t ox_t = 0, oy_t = 0;
                                if (lk.has_origin) {
                                    if (!acc.has_any_origin) {
                                        acc.has_any_origin = true;
                                        acc.base_ox = lk.off_ox;
                                        acc.base_oy = lk.off_oy;
                                    }
                                    const int64_t dx_px = static_cast<int64_t>(lk.off_ox) - static_cast<int64_t>(acc.base_ox);
                                    const int64_t dy_px = static_cast<int64_t>(lk.off_oy) - static_cast<int64_t>(acc.base_oy);
                                    if (tw > 0u && (dx_px % static_cast<int64_t>(tw)) == 0) ox_t = dx_px / static_cast<int64_t>(tw);
                                    if (th > 0u && (dy_px % static_cast<int64_t>(th)) == 0) oy_t = dy_px / static_cast<int64_t>(th);
                                }
                                const int64_t lx = static_cast<int64_t>(ov.tile_index % lk.tiles_x);
                                const int64_t ly = static_cast<int64_t>(ov.tile_index / lk.tiles_x);
                                const int64_t wx = ox_t + lx;
                                const int64_t wy = oy_t + ly;
                                const int64_t rx = ox_t + static_cast<int64_t>(lk.tiles_x);
                                const int64_t ry = oy_t + static_cast<int64_t>(std::max<uint32_t>(lk.tiles_y, static_cast<uint32_t>(ly + 1)));
                                if (!acc.inited) {
                                    acc.min_tx_w = ox_t; acc.min_ty_w = oy_t;
                                    acc.max_rx_w = rx;   acc.max_ry_w = ry;
                                    acc.inited   = true;
                                } else {
                                    if (ox_t < acc.min_tx_w) acc.min_tx_w = ox_t;
                                    if (oy_t < acc.min_ty_w) acc.min_ty_w = oy_t;
                                    if (rx > acc.max_rx_w) acc.max_rx_w = rx;
                                    if (ry > acc.max_ry_w) acc.max_ry_w = ry;
                                }
                                if (wx < acc.min_tx_w) acc.min_tx_w = wx;
                                if (wy < acc.min_ty_w) acc.min_ty_w = wy;
                                if (wx + 1 > acc.max_rx_w) acc.max_rx_w = wx + 1;
                                if (wy + 1 > acc.max_ry_w) acc.max_ry_w = wy + 1;
                                const uint64_t wkey = (static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(wy))) << 32)
                                                    | static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int32_t>(wx)));
                                acc.tiles[wkey] = std::move(ov);
                            } else {
                                latest_tiles[norm][ov.tile_index] = std::move(ov);
                            }
                        } else {
                            latest_tiles[eid][ov.tile_index] = std::move(ov);
                        }
                    }
                    sq.finalize(st);
                    if (step_rc != WinSqlite3Api::kDone) {
                        if (best_effort) {
                            degraded = true;
                        } else {
                            err = "SQLite step failed during history tile replay";
                            return false;
                        }
                    }
                } else {
                    if (best_effort) {
                        degraded = true;
                    } else {
                        err = "SQLite prepare failed during history tile replay";
                        return false;
                    }
                }
            }
        }

        // Flatten map -> splice_clip_tiles (restoring 2D world-space (wx, wy) coords onto bounding grid & origin!)
        std::unordered_map<std::string, std::vector<ClipTileOverride>> by_ext;
        for (auto& kv : latest_live_xy) {
            auto& acc = kv.second;
            const uint32_t fx = static_cast<uint32_t>(std::max<int64_t>(1, acc.max_rx_w - acc.min_tx_w));
            const uint32_t fy = static_cast<uint32_t>(std::max<int64_t>(1, acc.max_ry_w - acc.min_ty_w));
            const int32_t min_ox = acc.base_ox + static_cast<int32_t>(acc.min_tx_w * static_cast<int64_t>(acc.tw_ref));
            const int32_t min_oy = acc.base_oy + static_cast<int32_t>(acc.min_ty_w * static_cast<int64_t>(acc.th_ref));
            std::string out_key = kv.first + ":" + std::to_string(fx) + "x" + std::to_string(fy);
            if (acc.has_any_origin || min_ox != 0 || min_oy != 0) {
                out_key += "@" + std::to_string(min_ox) + "," + std::to_string(min_oy);
            }
            auto& vec = by_ext[out_key];
            vec.reserve(acc.tiles.size());
            for (auto& xyv : acc.tiles) {
                const int64_t wx = static_cast<int64_t>(static_cast<int32_t>(xyv.first & 0xFFFFFFFFULL));
                const int64_t wy = static_cast<int64_t>(static_cast<int32_t>(xyv.first >> 32));
                xyv.second.tile_index = static_cast<uint32_t>((wy - acc.min_ty_w) * static_cast<int64_t>(fx) + (wx - acc.min_tx_w));
                vec.push_back(std::move(xyv.second));
            }
        }
        for (auto& kv : latest_tiles) {
            auto& vec = by_ext[kv.first];
            vec.reserve(vec.size() + kv.second.size());
            for (auto& tkv : kv.second) {
                vec.push_back(std::move(tkv.second));
            }
        }
        bool ok = splice_clip_tiles(
            base_cp_path, out_clip_path, by_ext, err,
            have_preview ? &chosen_preview.png_bytes : nullptr,
            have_preview ? chosen_preview.width  : 0,
            have_preview ? chosen_preview.height : 0,
            out_splice_stats,
            have_tree_snap ? &tree_snap : nullptr
        );
        if (!ok && best_effort) {
            std::string fb_err;
            // First try pure base-checkpoint self-repair (handles dup MainId / zero FK / behind ElemScheme)
            if (splice_clip_tiles(base_cp_path, out_clip_path, {}, fb_err, nullptr, 0, 0, out_splice_stats, nullptr)) {
                degraded = true;
                ok = true;
            } else {
                const std::wstring tmp_fb = out_clip_path + L".tmp";
                if (CopyFileW(base_cp_path.c_str(), tmp_fb.c_str(), FALSE) != 0 &&
                    verify_clip_file(tmp_fb, fb_err, true, false) &&
                    MoveFileExW(tmp_fb.c_str(), out_clip_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
                    degraded = true;
                    ok = true;
                } else {
                    DeleteFileW(tmp_fb.c_str());
                }
            }
        }
        if (out_degraded) *out_degraded = degraded;
        if (ok && have_preview && out_used_preview) {
            *out_used_preview = std::move(chosen_preview);
        }
        return ok;
    }

    // Load accumulated latest delta tiles for a commit (used by legacy fallback preview synthesis).
    bool load_accumulated_commit_tiles(
        const std::string& doc_id,
        int64_t            target_commit_id,
        int64_t            target_checkpoint_id,
        std::unordered_map<std::string, std::unordered_map<uint32_t, ClipTileOverride>>& out_latest_tiles
    ) const {
        out_latest_tiles.clear();
        if (target_commit_id <= 0 || target_checkpoint_id <= 0) return false;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return false;
        const auto& sq = WinSqlite3Api::get();

        const char* q =
            "SELECT ct.external_id, ct.tile_idx, ct.tile_w, ct.tile_h, ct.raw_len, ct.is_empty, "
            "       tb.codec, tb.data "
            "FROM commit_tiles ct "
            "JOIN commits c ON c.commit_id = ct.commit_id "
            "LEFT JOIN tile_blobs tb ON tb.hash = ct.tile_hash "
            "WHERE c.doc_id = ?1 AND c.checkpoint_id = ?2 AND c.commit_id <= ?3 "
            "ORDER BY c.commit_id ASC;";
        void* st = nullptr;
        if (sq.prepare_v2(db_, q, -1, &st, nullptr) != WinSqlite3Api::kOk || !st) return false;
        sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
        sq.bind_int64(st, 2, target_checkpoint_id);
        sq.bind_int64(st, 3, target_commit_id);
        std::unordered_map<std::string, std::unordered_map<uint32_t, ClipTileOverride>> norm_tiles;
        std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> live_layer_dims;
        while (sq.step(st) == WinSqlite3Api::kRow) {
            const auto* eidp = sq.column_text(st, 0);
            if (!eidp) continue;
            std::string eid(reinterpret_cast<const char*>(eidp));
            ClipTileOverride ov{};
            ov.tile_index = static_cast<uint32_t>(sq.column_int(st, 1));
            ov.width      = static_cast<uint32_t>(sq.column_int(st, 2));
            ov.height     = static_cast<uint32_t>(sq.column_int(st, 3));
            ov.raw_len    = static_cast<uint32_t>(sq.column_int(st, 4));
            ov.is_empty   = (sq.column_int(st, 5) != 0);
            if (!ov.is_empty) {
                const int codec = sq.column_int(st, 6);
                const auto* b   = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 7));
                const int bn    = sq.column_bytes(st, 7);
                if (!b || bn <= 0) continue;
                if (codec == 1) {
                    if (ov.raw_len == 0 || ov.raw_len > (4u << 20)) continue;
                    ov.raw_pixels.resize(ov.raw_len);
                    if (!lz4_decompress_block(b, static_cast<uint32_t>(bn), ov.raw_pixels.data(), ov.raw_len)) {
                        continue;
                    }
                } else {
                    ov.raw_pixels.assign(b, b + static_cast<size_t>(bn));
                }
            }
            LiveLayerExternalKey lk{};
            if (parse_live_layer_external_key(eid, lk)) {
                std::string norm = "live:" + lk.uuid_hex + (lk.is_mask ? ":m" : ":r");
                auto& dims = live_layer_dims[norm];
                if (lk.tiles_x > dims.first)  dims.first  = lk.tiles_x;
                if (lk.tiles_y > dims.second) dims.second = lk.tiles_y;
                norm_tiles[norm][ov.tile_index] = std::move(ov);
            } else {
                norm_tiles[eid][ov.tile_index] = std::move(ov);
            }
        }
        sq.finalize(st);
        for (auto& kv : norm_tiles) {
            std::string out_key = kv.first;
            auto dit = live_layer_dims.find(kv.first);
            if (dit != live_layer_dims.end() && dit->second.first > 0u && dit->second.second > 0u) {
                out_key = kv.first + ":" + std::to_string(dit->second.first) + "x" + std::to_string(dit->second.second);
            }
            out_latest_tiles[std::move(out_key)] = std::move(kv.second);
        }
        return !out_latest_tiles.empty();
    }

    // Detect documents from dead unclean sessions that have unsaved work or atomic pre-save backups
    // Strictly READ-ONLY: call acknowledge_crash_sessions() / acknowledge_all_dead_crash_sessions() after user acts.
    std::vector<PendingRecoveryItem> find_unclean_crash_recoveries() {
        std::vector<PendingRecoveryItem> out;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return out;
        const auto& sq = WinSqlite3Api::get();

        // 1. Find dead unclean sessions (ignore currently running CSP PIDs)
        std::unordered_set<std::string> dead_sessions;
        {
            void* st = nullptr;
            if (sq.prepare_v2(db_, "SELECT session_id, pid FROM sessions WHERE clean_exit = 0 AND session_id != ?1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                sq.bind_text(st, 1, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    const auto* s = sq.column_text(st, 0);
                    const uint32_t pid = static_cast<uint32_t>(sq.column_int64(st, 1));
                    if (s && !history_util::is_pid_alive(pid)) {
                        dead_sessions.emplace(reinterpret_cast<const char*>(s));
                    }
                }
                sq.finalize(st);
            }
        }

        // 2. For each document touched by a dead unclean session whose newest commit/ctem is newer than last_save_epoch
        std::unordered_set<std::string> seen_docs;
        if (!dead_sessions.empty()) {
            // The save date in a row is only as good as its path: with another drawing's path the date may be that
            // drawing's too, and would hide this recovery. Then the history's own newest "save" checkpoint counts.
            const char* q =
                "SELECT d.doc_id, d.file_path, d.display_name, d.last_save_epoch, "
                "       c.commit_id, c.checkpoint_id, c.created_utc, c.created_epoch, c.session_id, c.op_kind, COALESCE(p.saved, 0) "
                "FROM commits c "
                "JOIN documents d ON d.doc_id = c.doc_id "
                "JOIN sessions s ON s.session_id = c.session_id "
                "LEFT JOIN (SELECT doc_id, MAX(created_epoch) AS saved FROM checkpoints WHERE reason = 'save' GROUP BY doc_id) p "
                "  ON p.doc_id = d.doc_id "
                "WHERE s.clean_exit = 0 AND s.session_id != ?1 "
                "  AND (c.created_epoch > MIN(d.last_save_epoch, COALESCE(p.saved, 0)) OR c.op_kind = 13) "
                "ORDER BY c.created_epoch DESC, c.commit_id DESC;";
            struct AggDoc {
                PendingRecoveryItem item;
                int64_t             max_epoch = 0;
                int32_t             max_op    = 0;
            };
            std::unordered_map<std::string, AggDoc> agg;
            std::unordered_map<std::string, int64_t> saved_at;
            std::vector<std::string> order;

            void* st = nullptr;
            if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                sq.bind_text(st, 1, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    const auto* sid_p = sq.column_text(st, 8);
                    if (!sid_p || dead_sessions.find(reinterpret_cast<const char*>(sid_p)) == dead_sessions.end()) {
                        continue;
                    }
                    const auto* did_p = sq.column_text(st, 0);
                    if (!did_p) continue;
                    std::string did(reinterpret_cast<const char*>(did_p));
                    const int64_t cid  = sq.column_int64(st, 4);
                    const int64_t cpid = sq.column_int64(st, 5);
                    const int64_t ep   = sq.column_int64(st, 7);
                    const int32_t op   = sq.column_int(st, 9);

                    auto sit = saved_at.find(did);
                    if (sit == saved_at.end()) {
                        const auto* p = sq.column_text(st, 1);
                        const bool own = p && history_util::path_matches_doc_id(did, utf8_to_wide(reinterpret_cast<const char*>(p)));
                        sit = saved_at.emplace(did, sq.column_int64(st, own ? 3 : 10)).first;
                    }
                    if (op != 13 && ep <= sit->second) continue;

                    auto it = agg.find(did);
                    if (it == agg.end()) {
                        AggDoc ad{};
                        ad.item.doc_id = did;
                        if (const auto* p = sq.column_text(st, 1)) ad.item.original_path = utf8_to_wide(reinterpret_cast<const char*>(p));
                        if (const auto* p = sq.column_text(st, 2)) ad.item.display_name = utf8_to_wide(reinterpret_cast<const char*>(p));
                        // Another drawing's file must not decide whether this one needs a recovery.
                        history_util::drop_foreign_label(did, ad.item.original_path, ad.item.display_name);
                        ad.item.latest_commit_id     = cid;
                        ad.item.latest_checkpoint_id = cpid;
                        ad.item.commits_after_save   = 1;
                        if (const auto* p = sq.column_text(st, 6)) ad.item.latest_utc = reinterpret_cast<const char*>(p);
                        ad.max_epoch = ep;
                        ad.max_op    = op;
                        agg[did] = std::move(ad);
                        order.push_back(did);
                    } else {
                        it->second.item.commits_after_save += 1;
                        if (op == 13) it->second.max_op = 13;
                    }
                }
                sq.finalize(st);
            }

            for (const auto& did : order) {
                auto& ad = agg[did];
                PendingRecoveryItem& item = ad.item;
                // Without a known file there is nothing to compare with, so the recovery is offered.
                const int64_t disk_mtime = item.original_path.empty() ? 0 : history_util::file_mtime_epoch_sec(item.original_path);
                const bool newer_than_disk = (ad.max_epoch > disk_mtime) || (ad.max_op == 13 && ad.max_epoch >= disk_mtime);
                if (!newer_than_disk) continue;

                // Validate base checkpoint exists on disk; fall back to newest existing checkpoint on disk
                int64_t valid_cp = 0;
                {
                    void* cst = nullptr;
                    const char* cq = "SELECT checkpoint_id, file_path FROM checkpoints WHERE doc_id = ?1 AND (?2 <= 0 OR checkpoint_id <= ?2) ORDER BY checkpoint_id DESC;";
                    if (sq.prepare_v2(db_, cq, -1, &cst, nullptr) == WinSqlite3Api::kOk && cst) {
                        sq.bind_text(cst, 1, did.c_str(), -1, WinSqlite3Api::transient_dtor());
                        sq.bind_int64(cst, 2, item.latest_checkpoint_id);
                        while (sq.step(cst) == WinSqlite3Api::kRow) {
                            const auto* cp_p = sq.column_text(cst, 1);
                            if (cp_p) {
                                const std::wstring wp = utf8_to_wide(reinterpret_cast<const char*>(cp_p));
                                if (GetFileAttributesW(wp.c_str()) != INVALID_FILE_ATTRIBUTES) {
                                    valid_cp = sq.column_int64(cst, 0);
                                    break;
                                }
                            }
                        }
                        sq.finalize(cst);
                    }
                }
                if (valid_cp <= 0) continue;
                item.latest_checkpoint_id = valid_cp;
                seen_docs.insert(did);
                out.push_back(std::move(item));
            }
        }

        // 3. Also check atomic_guard folder for any intact interrupted Ctrl+S pre-save backups!
        WIN32_FIND_DATAW fd{};
        const std::wstring pat = atomic_guard_dir_ + L"\\*.pre_save.clip";
        HANDLE hf = FindFirstFileW(pat.c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                const std::wstring full = atomic_guard_dir_ + L"\\" + fd.cFileName;
                std::string ag_err;
                if (!verify_clip_file(full, ag_err, false)) continue;
                const std::wstring fname = fd.cFileName;
                const size_t dot = fname.find(L'.');
                const std::string did = (dot != std::wstring::npos) ? wide_to_utf8(fname.substr(0, dot)) : "";
                if (!did.empty() && seen_docs.find(did) == seen_docs.end()) {
                    PendingRecoveryItem item{};
                    item.doc_id = did;
                    void* dst = nullptr;
                    if (sq.prepare_v2(db_, "SELECT file_path, display_name FROM documents WHERE doc_id = ?1;", -1, &dst, nullptr) == WinSqlite3Api::kOk && dst) {
                        sq.bind_text(dst, 1, did.c_str(), -1, WinSqlite3Api::transient_dtor());
                        if (sq.step(dst) == WinSqlite3Api::kRow) {
                            if (const auto* p = sq.column_text(dst, 0)) item.original_path = utf8_to_wide(reinterpret_cast<const char*>(p));
                            if (const auto* p = sq.column_text(dst, 1)) item.display_name  = utf8_to_wide(reinterpret_cast<const char*>(p));
                        }
                        sq.finalize(dst);
                    }
                    history_util::drop_foreign_label(did, item.original_path, item.display_name);
                    item.atomic_backup_path = full;
                    item.latest_utc = history_util::format_utc_iso(history_util::file_mtime_epoch_sec(full));
                    out.push_back(std::move(item));
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }

        return out;
    }

    void acknowledge_crash_sessions(const std::vector<std::string>& session_ids) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_ || session_ids.empty()) return;
        const auto& sq = WinSqlite3Api::get();
        for (const auto& ds : session_ids) {
            if (ds.empty() || ds == session_id_) continue;
            void* ust = nullptr;
            if (sq.prepare_v2(db_, "UPDATE sessions SET clean_exit = 2 WHERE session_id = ?1 AND clean_exit = 0;", -1, &ust, nullptr) == WinSqlite3Api::kOk && ust) {
                sq.bind_text(ust, 1, ds.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.step(ust);
                sq.finalize(ust);
            }
        }
    }

    void acknowledge_all_dead_crash_sessions() {
        std::vector<std::string> dead_sids;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        if (sq.prepare_v2(db_, "SELECT session_id, pid FROM sessions WHERE clean_exit = 0 AND session_id != ?1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, session_id_.c_str(), -1, WinSqlite3Api::transient_dtor());
            while (sq.step(st) == WinSqlite3Api::kRow) {
                const auto* s = sq.column_text(st, 0);
                const uint32_t pid = static_cast<uint32_t>(sq.column_int64(st, 1));
                if (s && !history_util::is_pid_alive(pid)) {
                    dead_sids.emplace_back(reinterpret_cast<const char*>(s));
                }
            }
            sq.finalize(st);
        }
        for (const auto& ds : dead_sids) {
            void* ust = nullptr;
            if (sq.prepare_v2(db_, "UPDATE sessions SET clean_exit = 2 WHERE session_id = ?1 AND clean_exit = 0;", -1, &ust, nullptr) == WinSqlite3Api::kOk && ust) {
                sq.bind_text(ust, 1, ds.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.step(ust);
                sq.finalize(ust);
            }
        }
    }

    // List all tracked documents for the Time-Travel History Browser
    std::vector<HistoryDocSummary> list_documents() {
        std::vector<HistoryDocSummary> res;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return res;
        const auto& sq = WinSqlite3Api::get();

        const char* q =
            "SELECT d.doc_id, d.file_path, d.display_name, d.last_open_utc, d.last_save_utc, "
            "       (SELECT COUNT(*) FROM commits c WHERE c.doc_id = d.doc_id) AS cc, "
            "       (SELECT COUNT(*) FROM checkpoints p WHERE p.doc_id = d.doc_id) AS pc, "
            "       COALESCE((SELECT MAX(commit_id) FROM commits c WHERE c.doc_id = d.doc_id), 0), "
            "       COALESCE((SELECT MAX(checkpoint_id) FROM checkpoints p WHERE p.doc_id = d.doc_id), 0), "
            "       MAX(COALESCE((SELECT MAX(created_epoch) FROM commits c WHERE c.doc_id = d.doc_id), 0), "
            "           COALESCE((SELECT MAX(created_epoch) FROM checkpoints p WHERE p.doc_id = d.doc_id), 0)) AS latest_ep "
            "FROM documents d "
            "ORDER BY latest_ep DESC;";
        void* st = nullptr;
        if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            while (sq.step(st) == WinSqlite3Api::kRow) {
                HistoryDocSummary d{};
                if (const auto* p = sq.column_text(st, 0)) d.doc_id       = reinterpret_cast<const char*>(p);
                if (const auto* p = sq.column_text(st, 1)) d.file_path    = utf8_to_wide(reinterpret_cast<const char*>(p));
                if (const auto* p = sq.column_text(st, 2)) d.display_name = utf8_to_wide(reinterpret_cast<const char*>(p));
                history_util::drop_foreign_label(d.doc_id, d.file_path, d.display_name);
                if (const auto* p = sq.column_text(st, 3)) d.last_open_utc = reinterpret_cast<const char*>(p);
                if (const auto* p = sq.column_text(st, 4)) d.last_save_utc = reinterpret_cast<const char*>(p);
                d.commit_count     = sq.column_int64(st, 5);
                d.checkpoint_count = sq.column_int64(st, 6);
                d.latest_commit_id = sq.column_int64(st, 7);
                d.latest_cp_id     = sq.column_int64(st, 8);
                d.latest_epoch     = sq.column_int64(st, 9);
                if (d.commit_count > 0 || d.checkpoint_count > 0) {
                    res.push_back(std::move(d));
                }
            }
            sq.finalize(st);
        }
        return res;
    }

    // List all checkpoints & commits (newest first) for a single document
    std::vector<HistorySnapshotItem> list_timeline_for_document(const std::string& doc_id, int limit = 200) {
        std::vector<HistorySnapshotItem> res;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return res;
        const auto& sq = WinSqlite3Api::get();

        // Commits
        {
            const char* q =
                "SELECT commit_id, checkpoint_id, created_utc, created_epoch, op_kind, dirty_tiles, is_structural, COALESCE(session_id, '') "
                "FROM commits WHERE doc_id = ?1 ORDER BY commit_id DESC LIMIT ?2;";
            void* st = nullptr;
            if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.bind_int(st, 2, limit);
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    HistorySnapshotItem it{};
                    it.is_checkpoint = false;
                    it.commit_id     = sq.column_int64(st, 0);
                    it.checkpoint_id = sq.column_int64(st, 1);
                    if (const auto* p = sq.column_text(st, 2)) it.created_utc = reinterpret_cast<const char*>(p);
                    it.created_epoch = sq.column_int64(st, 3);
                    it.op_kind       = sq.column_int(st, 4);
                    it.dirty_tiles   = sq.column_int(st, 5);
                    it.is_structural = (sq.column_int(st, 6) != 0);
                    if (const auto* p = sq.column_text(st, 7)) it.session_id = reinterpret_cast<const char*>(p);
                    const char* kind = (it.op_kind == 3) ? "Redo"
                                     : (it.op_kind == 4) ? "Undo"
                                     : (it.op_kind == 5) ? "Group Edit"
                                     : "Stroke";
                    it.label = std::string(kind) + " (" + std::to_string(it.dirty_tiles) + " tiles)";
                    res.push_back(std::move(it));
                }
                sq.finalize(st);
            }
        }
        // Checkpoints
        {
            const char* q =
                "SELECT checkpoint_id, created_utc, created_epoch, reason, file_size "
                "FROM checkpoints WHERE doc_id = ?1 ORDER BY checkpoint_id DESC LIMIT ?2;";
            void* st = nullptr;
            if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
                sq.bind_int(st, 2, limit);
                while (sq.step(st) == WinSqlite3Api::kRow) {
                    HistorySnapshotItem it{};
                    it.is_checkpoint = true;
                    it.commit_id     = 0;
                    it.checkpoint_id = sq.column_int64(st, 0);
                    if (const auto* p = sq.column_text(st, 1)) it.created_utc = reinterpret_cast<const char*>(p);
                    it.created_epoch = sq.column_int64(st, 2);
                    std::string reason = "checkpoint";
                    if (const auto* p = sq.column_text(st, 3)) reason = reinterpret_cast<const char*>(p);
                    const int64_t fsz = sq.column_int64(st, 4);
                    it.file_size = fsz;
                    char mb[32]{};
                    std::snprintf(mb, sizeof(mb), "%.1f MB", static_cast<double>(fsz) / (1024.0 * 1024.0));
                    it.op_kind = (reason == "save") ? 11 : (reason == "open" ? 10 : 12);
                    if (reason == "save") {
                        it.label = std::string("Saved .clip  \xC2\xB7  ") + mb;
                    } else if (reason == "open") {
                        it.label = std::string("Opened .clip  \xC2\xB7  ") + mb;
                    } else {
                        it.label = std::string("Auto checkpoint  \xC2\xB7  ") + mb;
                    }
                    res.push_back(std::move(it));
                }
                sq.finalize(st);
            }
        }

        std::sort(res.begin(), res.end(), [](const HistorySnapshotItem& a, const HistorySnapshotItem& b) {
            if (a.created_epoch != b.created_epoch) return a.created_epoch > b.created_epoch;
            return a.commit_id > b.commit_id;
        });
        if (static_cast<int>(res.size()) > limit) res.resize(static_cast<size_t>(limit));
        return res;
    }

    // Resolve the .clip file path for a stored checkpoint
    std::wstring get_checkpoint_file_path(int64_t checkpoint_id) const {
        if (checkpoint_id <= 0) return {};
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return {};
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        std::wstring out;
        if (sq.prepare_v2(db_, "SELECT file_path FROM checkpoints WHERE checkpoint_id = ?1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_int64(st, 1, checkpoint_id);
            if (sq.step(st) == WinSqlite3Api::kRow) {
                if (const auto* p = sq.column_text(st, 0)) {
                    out = utf8_to_wide(reinterpret_cast<const char*>(p));
                }
            }
            sq.finalize(st);
        }
        return out;
    }

    // Extract the embedded CanvasPreview PNG for a checkpoint (I/O runs outside mtx_!)
    bool extract_checkpoint_preview_png(int64_t checkpoint_id, std::vector<uint8_t>& out_png) const {
        out_png.clear();
        const std::wstring cp_path = get_checkpoint_file_path(checkpoint_id);
        if (cp_path.empty()) return false;
        return extract_canvas_preview_png_from_clip(cp_path, out_png);
    }

    // Resolve the exact preview PNG for any snapshot (per-commit live snapshot, compacted checkpoint blob,
    // or base .clip CanvasPreview). Returns false for legacy commits whose preview_hash is NULL so caller
    // can synthesize a delta-tile preview from the base checkpoint.
    bool get_snapshot_preview_png(
        int64_t               commit_id,
        int64_t               checkpoint_id,
        std::vector<uint8_t>& out_png,
        int32_t*              out_canvas_w = nullptr,
        int32_t*              out_canvas_h = nullptr,
        HistoryPreviewSource* out_source   = nullptr
    ) const {
        out_png.clear();
        if (out_canvas_w) *out_canvas_w = 0;
        if (out_canvas_h) *out_canvas_h = 0;
        if (out_source)   *out_source   = HistoryPreviewSource::None;

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!db_) return false;
            const auto& sq = WinSqlite3Api::get();

            if (commit_id > 0) {
                const char* q =
                    "SELECT p.canvas_w, p.canvas_h, p.data "
                    "FROM commits c "
                    "JOIN preview_blobs p ON p.hash = c.preview_hash "
                    "WHERE c.commit_id = ?1 AND c.preview_hash IS NOT NULL LIMIT 1;";
                void* st = nullptr;
                if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    sq.bind_int64(st, 1, commit_id);
                    if (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* b = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 2));
                        const int   n = sq.column_bytes(st, 2);
                        if (b && n >= 16) {
                            if (out_canvas_w) *out_canvas_w = sq.column_int(st, 0);
                            if (out_canvas_h) *out_canvas_h = sq.column_int(st, 1);
                            out_png.assign(b, b + static_cast<size_t>(n));
                            if (out_source) *out_source = HistoryPreviewSource::LiveSnapshot;
                            sq.finalize(st);
                            return true;
                        }
                    }
                    sq.finalize(st);
                }
                return false;
            }

            if (checkpoint_id > 0) {
                const char* q =
                    "SELECT p.canvas_w, p.canvas_h, p.data "
                    "FROM checkpoints cp "
                    "JOIN preview_blobs p ON p.hash = cp.preview_hash "
                    "WHERE cp.checkpoint_id = ?1 AND cp.preview_hash IS NOT NULL LIMIT 1;";
                void* st = nullptr;
                if (sq.prepare_v2(db_, q, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
                    sq.bind_int64(st, 1, checkpoint_id);
                    if (sq.step(st) == WinSqlite3Api::kRow) {
                        const auto* b = reinterpret_cast<const uint8_t*>(sq.column_blob(st, 2));
                        const int   n = sq.column_bytes(st, 2);
                        if (b && n >= 16) {
                            if (out_canvas_w) *out_canvas_w = sq.column_int(st, 0);
                            if (out_canvas_h) *out_canvas_h = sq.column_int(st, 1);
                            out_png.assign(b, b + static_cast<size_t>(n));
                            if (out_source) *out_source = HistoryPreviewSource::LiveSnapshot;
                            sq.finalize(st);
                            return true;
                        }
                    }
                    sq.finalize(st);
                }
            }
        }

        if (checkpoint_id > 0 && extract_checkpoint_preview_png(checkpoint_id, out_png)) {
            if (out_source) *out_source = HistoryPreviewSource::CheckpointEmbedded;
            return true;
        }
        return false;
    }

    // Measure total disk usage of history.db (+WAL/SHM) + all checkpoint .clip files
    uint64_t measure_total_bytes() const {
        uint64_t total = history_util::file_size_bytes(db_path_)
                       + history_util::file_size_bytes(db_path_ + L"-wal")
                       + history_util::file_size_bytes(db_path_ + L"-shm");
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return total;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        if (sq.prepare_v2(db_, "SELECT COALESCE(SUM(file_size), 0) FROM checkpoints;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            if (sq.step(st) == WinSqlite3Api::kRow) {
                total += static_cast<uint64_t>(std::max<int64_t>(0, sq.column_int64(st, 0)));
            }
            sq.finalize(st);
        }
        return total;
    }

    // Enforce retention window (e.g. 14 days) AND disk cap (e.g. 2 GB) FIFO!
    HistoryPruneStats prune_to_budget(uint64_t budget_bytes, uint32_t retention_days) {
        HistoryPruneStats st_out{};
        st_out.total_bytes_before = measure_total_bytes();
        std::vector<std::wstring> files_to_delete;
        {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return st_out;
        const auto& sq = WinSqlite3Api::get();

        const int64_t now = history_util::utc_now_epoch_sec();

        auto delete_checkpoint_and_commits = [&](int64_t cp_id, const std::wstring& cp_file) {
            void* s = nullptr;
            if (sq.prepare_v2(db_, "DELETE FROM commit_tiles WHERE commit_id IN (SELECT commit_id FROM commits WHERE checkpoint_id = ?1);", -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                sq.bind_int64(s, 1, cp_id);
                sq.step(s);
                sq.finalize(s);
            }
            if (sq.prepare_v2(db_, "DELETE FROM commits WHERE checkpoint_id = ?1;", -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                sq.bind_int64(s, 1, cp_id);
                sq.step(s);
                if (sq.changes) st_out.commits_pruned += static_cast<uint64_t>(sq.changes(db_));
                sq.finalize(s);
            }
            if (sq.prepare_v2(db_, "DELETE FROM checkpoints WHERE checkpoint_id = ?1;", -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                sq.bind_int64(s, 1, cp_id);
                sq.step(s);
                if (sq.changes) st_out.checkpoints_pruned += static_cast<uint64_t>(sq.changes(db_));
                sq.finalize(s);
            }
            if (!cp_file.empty()) files_to_delete.push_back(cp_file);
        };

        // 1. Retention pruning (expired checkpoints older than retention_days)
        if (retention_days > 0) {
            const int64_t cutoff = now - static_cast<int64_t>(retention_days) * 86400LL;
            std::vector<std::pair<int64_t, std::wstring>> expired;
            void* s = nullptr;
            if (sq.prepare_v2(db_, "SELECT checkpoint_id, file_path FROM checkpoints WHERE created_epoch < ?1 ORDER BY created_epoch ASC;", -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                sq.bind_int64(s, 1, cutoff);
                while (sq.step(s) == WinSqlite3Api::kRow) {
                    const int64_t cid = sq.column_int64(s, 0);
                    const auto* fp = sq.column_text(s, 1);
                    expired.emplace_back(cid, fp ? utf8_to_wide(reinterpret_cast<const char*>(fp)) : L"");
                }
                sq.finalize(s);
            }
            if (!expired.empty()) {
                sq.exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
                for (const auto& e : expired) delete_checkpoint_and_commits(e.first, e.second);
                sq.exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
            }
        }

        // 2. FIFO disk-budget pruning (oldest checkpoints first until <= 90% of cap)
        if (budget_bytes > 0) {
            auto cur_bytes = [&]() -> uint64_t {
                uint64_t tot = history_util::file_size_bytes(db_path_)
                             + history_util::file_size_bytes(db_path_ + L"-wal");
                void* s = nullptr;
                if (sq.prepare_v2(db_, "SELECT COALESCE(SUM(file_size), 0) FROM checkpoints;", -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                    if (sq.step(s) == WinSqlite3Api::kRow) tot += static_cast<uint64_t>(std::max<int64_t>(0, sq.column_int64(s, 0)));
                    sq.finalize(s);
                }
                return tot;
            };

            uint64_t total = cur_bytes();
            const uint64_t target = (budget_bytes * 9ULL) / 10ULL;
            if (total > budget_bytes) {
                // Keep the single newest checkpoint per document if possible; prune older ones first
                std::vector<std::tuple<int64_t, std::wstring, uint64_t>> candidates;
                void* s = nullptr;
                const char* q =
                    "SELECT checkpoint_id, file_path, file_size FROM checkpoints "
                    "ORDER BY created_epoch ASC, checkpoint_id ASC;";
                if (sq.prepare_v2(db_, q, -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                    while (sq.step(s) == WinSqlite3Api::kRow) {
                        const int64_t cid = sq.column_int64(s, 0);
                        const auto* fp = sq.column_text(s, 1);
                        const uint64_t fsz = static_cast<uint64_t>(std::max<int64_t>(0, sq.column_int64(s, 2)));
                        candidates.emplace_back(cid, fp ? utf8_to_wide(reinterpret_cast<const char*>(fp)) : L"", fsz);
                    }
                    sq.finalize(s);
                }
                if (candidates.size() > 1) {
                    sq.exec(db_, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr);
                    for (size_t i = 0; i + 1 < candidates.size() && total > target; ++i) {
                        delete_checkpoint_and_commits(std::get<0>(candidates[i]), std::get<1>(candidates[i]));
                        const uint64_t sz = std::get<2>(candidates[i]);
                        total = (total > sz) ? (total - sz) : 0;
                    }
                    sq.exec(db_, "COMMIT;", nullptr, nullptr, nullptr);
                }
            }
        }

        // 3. Garbage-collect unreferenced tile_blobs & preview_blobs + bounded incremental vacuum + passive WAL checkpoint
        if (st_out.commits_pruned > 0 || st_out.checkpoints_pruned > 0) {
            sq.exec(db_, "DELETE FROM tile_blobs WHERE hash NOT IN (SELECT DISTINCT tile_hash FROM commit_tiles WHERE tile_hash IS NOT NULL);", nullptr, nullptr, nullptr);
            if (sq.changes) st_out.blobs_pruned = static_cast<uint64_t>(sq.changes(db_));
            sq.exec(db_,
                "DELETE FROM preview_blobs "
                "WHERE hash NOT IN (SELECT DISTINCT preview_hash FROM commits WHERE preview_hash IS NOT NULL) "
                "  AND hash NOT IN (SELECT DISTINCT preview_hash FROM checkpoints WHERE preview_hash IS NOT NULL);",
                nullptr, nullptr, nullptr);
            if (sq.changes) st_out.blobs_pruned += static_cast<uint64_t>(sq.changes(db_));
            if (table_has_column_locked("commits", "tree_hash")) {
                sq.exec(db_,
                    "DELETE FROM layer_tree_blobs "
                    "WHERE hash NOT IN (SELECT DISTINCT tree_hash FROM commits WHERE tree_hash IS NOT NULL);",
                    nullptr, nullptr, nullptr);
                if (sq.changes) st_out.blobs_pruned += static_cast<uint64_t>(sq.changes(db_));
            }
            sq.exec(db_, "PRAGMA incremental_vacuum(64);", nullptr, nullptr, nullptr);
            sq.exec(db_, "PRAGMA wal_checkpoint(PASSIVE);", nullptr, nullptr, nullptr);
        }

        // Compute final size without re-locking mtx_
        uint64_t after = history_util::file_size_bytes(db_path_)
                       + history_util::file_size_bytes(db_path_ + L"-wal");
        {
            void* s = nullptr;
            if (sq.prepare_v2(db_, "SELECT COALESCE(SUM(file_size), 0) FROM checkpoints;", -1, &s, nullptr) == WinSqlite3Api::kOk && s) {
                if (sq.step(s) == WinSqlite3Api::kRow) after += static_cast<uint64_t>(std::max<int64_t>(0, sq.column_int64(s, 0)));
                sq.finalize(s);
            }
        }
        st_out.total_bytes_after = after;
        }
        // Delete unlinked checkpoint files outside mtx_ so disk I/O never stalls other callers.
        for (const auto& f : files_to_delete) {
            if (!f.empty()) DeleteFileW(f.c_str());
        }
        return st_out;
    }

private:
    bool read_document_path_locked(const std::string& doc_id, std::wstring& out_path) const {
        out_path.clear();
        if (!db_ || doc_id.empty()) return false;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        bool found = false;
        if (sq.prepare_v2(db_, "SELECT file_path FROM documents WHERE doc_id = ?1;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
            if (sq.step(st) == WinSqlite3Api::kRow) {
                found = true;
                if (const auto* p = sq.column_text(st, 0)) out_path = utf8_to_wide(reinterpret_cast<const char*>(p));
            }
            sq.finalize(st);
        }
        return found;
    }

    std::wstring own_document_path_locked(const std::string& doc_id) const {
        std::wstring p;
        if (!read_document_path_locked(doc_id, p) || !history_util::path_matches_doc_id(doc_id, p)) p.clear();
        return p;
    }

    // The only place that writes a document's name and path. They change only when the path belongs to the id, so a
    // caller that mixed up two drawings can never rename a history. The save date is left alone in that case too: it
    // would come from the other drawing and could hide a recovery.
    void write_document_row_locked(const std::string& doc_id, const std::wstring& file_path, bool is_save, int64_t now) {
        if (!db_ || doc_id.empty()) return;
        bool own = history_util::path_matches_doc_id(doc_id, file_path);
        if (own && history_util::is_unsaved_canvas_path(file_path)) {
            // An unsaved canvas's label fits any id, so it must not replace the path of a saved file.
            std::wstring stored;
            if (read_document_path_locked(doc_id, stored) && !history_util::is_unsaved_canvas_path(stored) &&
                history_util::path_matches_doc_id(doc_id, stored)) {
                own = false;
            }
        }
        const auto& sq = WinSqlite3Api::get();
        const std::string now_iso = history_util::format_utc_iso(now);
        const std::string path_u8 = own ? wide_to_utf8(file_path) : std::string();
        const std::string name_u8 = wide_to_utf8(own ? history_util::extract_filename(file_path)
                                                     : std::wstring(history_util::kUnknownDrawingName));
        const char* sql = !own
            ? "INSERT INTO documents(doc_id,file_path,display_name,last_open_utc,last_save_utc,last_save_epoch) "
              "VALUES(?1,?2,?3,?4,'',0) "
              "ON CONFLICT(doc_id) DO UPDATE SET last_open_utc=excluded.last_open_utc;"
            : is_save
            ? "INSERT INTO documents(doc_id,file_path,display_name,last_open_utc,last_save_utc,last_save_epoch) "
              "VALUES(?1,?2,?3,?4,?4,?5) "
              "ON CONFLICT(doc_id) DO UPDATE SET file_path=excluded.file_path, display_name=excluded.display_name, "
              "last_save_utc=excluded.last_save_utc, last_save_epoch=excluded.last_save_epoch;"
            : "INSERT INTO documents(doc_id,file_path,display_name,last_open_utc,last_save_utc,last_save_epoch) "
              "VALUES(?1,?2,?3,?4,'',0) "
              "ON CONFLICT(doc_id) DO UPDATE SET file_path=excluded.file_path, display_name=excluded.display_name, "
              "last_open_utc=excluded.last_open_utc;";
        void* st = nullptr;
        if (sq.prepare_v2(db_, sql, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 2, path_u8.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 3, name_u8.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 4, now_iso.c_str(), -1, WinSqlite3Api::transient_dtor());
            if (own && is_save) sq.bind_int64(st, 5, now);
            sq.step(st);
            sq.finalize(st);
        }
    }

    // Used by the repair only. Does nothing when the row changed since it was read, for example because its file was
    // opened in the meantime. A wrong path can have brought the other drawing's save date with it, so the date is taken
    // from the history's own checkpoints then.
    bool relabel_document(const std::string& doc_id, const std::wstring& old_path, const std::wstring& new_path) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return false;
        const auto& sq = WinSqlite3Api::get();
        const std::string old_u8  = wide_to_utf8(old_path);
        const std::string path_u8 = wide_to_utf8(new_path);
        const std::string name_u8 = wide_to_utf8(new_path.empty() ? std::wstring(history_util::kUnknownDrawingName)
                                                                  : history_util::extract_filename(new_path));
        void* st = nullptr;
        bool ok = false;
        const char* sql = old_path.empty()
            ? "UPDATE documents SET file_path = ?2, display_name = ?3 WHERE doc_id = ?1 AND file_path = ?4;"
            : "UPDATE documents SET file_path = ?2, display_name = ?3, "
              "last_save_epoch = COALESCE((SELECT MAX(created_epoch) FROM checkpoints WHERE doc_id = ?1 AND reason = 'save'), 0), "
              "last_save_utc = COALESCE((SELECT created_utc FROM checkpoints WHERE doc_id = ?1 AND reason = 'save' "
              "ORDER BY created_epoch DESC LIMIT 1), '') "
              "WHERE doc_id = ?1 AND file_path = ?4;";
        if (sq.prepare_v2(db_, sql, -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 2, path_u8.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 3, name_u8.c_str(), -1, WinSqlite3Api::transient_dtor());
            sq.bind_text(st, 4, old_u8.c_str(), -1, WinSqlite3Api::transient_dtor());
            ok = (sq.step(st) == WinSqlite3Api::kDone) && (!sq.changes || sq.changes(db_) > 0);
            sq.finalize(st);
        }
        return ok;
    }

    // Clip Studio's own backups first: only those say which drawing they were made for.
    std::vector<std::wstring> backup_files_for_identity(const std::string& doc_id) const {
        std::vector<std::wstring> out;
        std::lock_guard<std::mutex> lk(mtx_);
        if (!db_) return out;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        if (sq.prepare_v2(db_, "SELECT file_path FROM checkpoints WHERE doc_id = ?1 "
                               "ORDER BY (reason = 'idle_structural') DESC, checkpoint_id DESC LIMIT 16;", -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            sq.bind_text(st, 1, doc_id.c_str(), -1, WinSqlite3Api::transient_dtor());
            while (sq.step(st) == WinSqlite3Api::kRow) {
                if (const auto* p = sq.column_text(st, 0)) out.push_back(utf8_to_wide(reinterpret_cast<const char*>(p)));
            }
            sq.finalize(st);
        }
        return out;
    }

    bool table_has_column_locked(const char* table, const char* col) const noexcept {
        if (!db_ || !table || !col) return false;
        const auto& sq = WinSqlite3Api::get();
        std::string q = std::string("PRAGMA table_info(") + table + ");";
        void* st = nullptr;
        bool found = false;
        if (sq.prepare_v2(db_, q.c_str(), -1, &st, nullptr) == WinSqlite3Api::kOk && st) {
            while (sq.step(st) == WinSqlite3Api::kRow) {
                const auto* nm = sq.column_text(st, 1);
                if (nm && std::strcmp(reinterpret_cast<const char*>(nm), col) == 0) {
                    found = true;
                    break;
                }
            }
            sq.finalize(st);
        }
        return found;
    }

    bool ensure_preview_schema_locked() {
        if (!db_) return false;
        const auto& sq = WinSqlite3Api::get();
        const char* tbl_sql =
            "CREATE TABLE IF NOT EXISTS preview_blobs ("
            "  hash BLOB PRIMARY KEY,"
            "  width INTEGER NOT NULL,"
            "  height INTEGER NOT NULL,"
            "  canvas_w INTEGER DEFAULT 0,"
            "  canvas_h INTEGER DEFAULT 0,"
            "  data BLOB NOT NULL,"
            "  last_used_epoch INTEGER NOT NULL"
            ");";
        if (sq.exec(db_, tbl_sql, nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
            return false;
        }
        if (!table_has_column_locked("commits", "preview_hash")) {
            sq.exec(db_, "ALTER TABLE commits ADD COLUMN preview_hash BLOB;", nullptr, nullptr, nullptr);
        }
        if (!table_has_column_locked("checkpoints", "preview_hash")) {
            sq.exec(db_, "ALTER TABLE checkpoints ADD COLUMN preview_hash BLOB;", nullptr, nullptr, nullptr);
        }
        sq.exec(db_, "CREATE INDEX IF NOT EXISTS idx_cm_prev ON commits(preview_hash);", nullptr, nullptr, nullptr);
        sq.exec(db_, "CREATE INDEX IF NOT EXISTS idx_cp_prev ON checkpoints(preview_hash);", nullptr, nullptr, nullptr);
        return true;
    }

    bool ensure_layer_tree_schema_locked() {
        if (!db_) return false;
        const auto& sq = WinSqlite3Api::get();
        const char* tbl_sql =
            "CREATE TABLE IF NOT EXISTS layer_tree_blobs ("
            "  hash BLOB PRIMARY KEY,"
            "  codec INTEGER NOT NULL,"
            "  raw_len INTEGER NOT NULL,"
            "  comp_len INTEGER NOT NULL,"
            "  data BLOB NOT NULL,"
            "  last_used_epoch INTEGER NOT NULL"
            ");";
        if (sq.exec(db_, tbl_sql, nullptr, nullptr, nullptr) != WinSqlite3Api::kOk) {
            return false;
        }
        if (!table_has_column_locked("commits", "tree_hash")) {
            sq.exec(db_, "ALTER TABLE commits ADD COLUMN tree_hash BLOB;", nullptr, nullptr, nullptr);
        }
        sq.exec(db_, "CREATE INDEX IF NOT EXISTS idx_cm_tree ON commits(tree_hash);", nullptr, nullptr, nullptr);
        return true;
    }

    bool store_layer_tree_blob_locked(
        const std::array<uint8_t, 16>& hash,
        int32_t                        codec,
        uint32_t                       raw_len,
        const std::vector<uint8_t>&    payload,
        int64_t                        now_epoch
    ) {
        if (!db_ || payload.empty()) return false;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        const char* sql =
            "INSERT OR IGNORE INTO layer_tree_blobs(hash,codec,raw_len,comp_len,data,last_used_epoch) "
            "VALUES(?1,?2,?3,?4,?5,?6);";
        if (sq.prepare_v2(db_, sql, -1, &st, nullptr) != WinSqlite3Api::kOk || !st) {
            return false;
        }
        sq.bind_blob(st, 1, hash.data(), 16, WinSqlite3Api::transient_dtor());
        sq.bind_int(st, 2, codec);
        sq.bind_int(st, 3, static_cast<int>(raw_len));
        sq.bind_int(st, 4, static_cast<int>(payload.size()));
        sq.bind_blob(st, 5, payload.data(), static_cast<int>(payload.size()), WinSqlite3Api::transient_dtor());
        sq.bind_int64(st, 6, now_epoch);
        const bool ok = (sq.step(st) == WinSqlite3Api::kDone);
        sq.finalize(st);
        return ok;
    }

    bool store_preview_blob_locked(
        const std::array<uint8_t, 16>& hash,
        const PreviewBlobInput&        preview,
        int64_t                        now_epoch
    ) {
        if (!db_ || preview.png_bytes.size() < 16u) return false;
        const auto& sq = WinSqlite3Api::get();
        void* st = nullptr;
        const char* sql =
            "INSERT OR IGNORE INTO preview_blobs(hash,width,height,canvas_w,canvas_h,data,last_used_epoch) "
            "VALUES(?1,?2,?3,?4,?5,?6,?7);";
        if (sq.prepare_v2(db_, sql, -1, &st, nullptr) != WinSqlite3Api::kOk || !st) {
            return false;
        }
        sq.bind_blob(st, 1, hash.data(), 16, WinSqlite3Api::transient_dtor());
        sq.bind_int(st, 2, preview.width);
        sq.bind_int(st, 3, preview.height);
        sq.bind_int(st, 4, preview.canvas_w);
        sq.bind_int(st, 5, preview.canvas_h);
        sq.bind_blob(st, 6, preview.png_bytes.data(), static_cast<int>(preview.png_bytes.size()), WinSqlite3Api::transient_dtor());
        sq.bind_int64(st, 7, now_epoch);
        const bool ok = (sq.step(st) == WinSqlite3Api::kDone);
        sq.finalize(st);
        return ok;
    }

    mutable std::mutex mtx_;
    void*              db_ = nullptr;
    std::wstring       root_dir_;
    std::wstring       checkpoints_dir_;
    std::wstring       recovered_dir_;
    std::wstring       atomic_guard_dir_;
    std::wstring       db_path_;
    std::string        session_id_;
};

} // namespace csp_turbo
