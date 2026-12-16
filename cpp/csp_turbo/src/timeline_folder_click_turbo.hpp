#pragma once

#include "config_and_stats.hpp"
#include "csp_symbol_table.hpp"
#include "crash_shield.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace csp_turbo {

// ============================================================================
// FEATURE 12 (v3.7.0, Experimental): Timeline Folder Ctrl/Alt Click
//
// Brings Clip Studio Paint's native Layer Palette folder-disclosure click
// modifiers (verified in URLayerListView @ 0x0ADEE17 -> 0x0AFC424 ->
// 0x060DA30 / 0x060DCB0 / 0x060DF00 / 0x0600E50) to the Timeline panel's
// left track-title folder arrows (PWTimeLineController::SetTrackOpenImpl @
// 0x2BBDDA0):
//
//   - Plain click        : Toggle only the clicked folder (stock CSP).
//   - Alt + Click        : Open/close the clicked folder AND all subfolders
//                          inside it recursively (matches Layer Palette Mode 1).
//   - Ctrl + Click       : Open/close all sibling folders at the SAME
//                          hierarchy level (direct siblings only, Mode 2).
//   - Ctrl + Alt + Click : Open/close all sibling folders at the SAME
//                          hierarchy level AND all of their subfolders
//                          recursively (matches Layer Palette Mode 3).
//
// Verified CSP 5.2.1.0 ABI (CLIPStudioPaint.exe SHA-256 7bc7853a...):
//   - PWTimeLineController::SetTrackOpenImpl @ RVA 0x2BBDDA0 (15B clean prologue)
//       void __fastcall(void* ctrl, BoostSharedPtr* sp_layer,
//                       BoostSharedPtr* sp_sub, int32_t new_open)
//   - [ctrl + 0x78]               = PWTrackLayoutWrapper*
//   - [wrapper + 0x18]            = PWTrackLayoutCore* (0x30A1DE0)
//   - [layout_core + 0x08..+0x10] = std::vector<BoostSharedPtr<TrackRowItem>> all_items
//   - [item + 0x08]               = PWTrack* (weak_ptr raw ptr)
//   - [item + 0x10]               = weak_ptr control block ([cb + 8] > 0 => live)
//   - [item + 0x18]               = int32_t depth (0 = top-level, 1 = child, ...)
//   - [track + 0x64]              = int32_t is_open (0 = closed, 1 = open)
//   - [track + 0x108]             = PWLayer* (weak_ptr raw ptr, 0x3796D10)
//   - [track + 0x118]             = sub-object* (weak_ptr raw ptr, 0x3796D60)
//
// Setting [target_track + 0x64] = new_open on all other target folders BEFORE
// calling orig SetTrackOpenImpl lets CSP perform ONE single RebuildVisibleRows,
// ONE UpdateLayout, and ONE Timeline repaint with zero O(N^2) churn!
// ============================================================================

using TimelineSetTrackOpenImplFn = void(__fastcall*)(
    void*           ctrl,
    BoostSharedPtr* sp_layer,
    BoostSharedPtr* sp_sub,
    int32_t         new_open
);

// Pure, 100% unit-testable tree target selector over Timeline's flat pre-order depth array.
// Returns all OTHER folder indices (excluding clicked_idx itself, which stock SetTrackOpenImpl
// toggles directly) whose open/closed state should be set to new_open.
inline void select_timeline_folder_targets(
    const int32_t*       depths,
    size_t               count,
    size_t               clicked_idx,
    bool                 ctrl_held,
    bool                 alt_held,
    std::vector<size_t>& out_indices
) noexcept {
    out_indices.clear();
    if (!depths || count == 0 || clicked_idx >= count) return;
    if (!ctrl_held && !alt_held) return;

    auto has_children = [&](size_t idx) noexcept -> bool {
        return (idx + 1u < count) && (depths[idx + 1u] > depths[idx]);
    };

    const int32_t d = depths[clicked_idx];

    if (alt_held && !ctrl_held) {
        // Alt + Click: all descendant folders inside clicked_idx recursively
        for (size_t j = clicked_idx + 1u; j < count; ++j) {
            if (depths[j] <= d) break;
            if (has_children(j)) {
                out_indices.push_back(j);
            }
        }
        return;
    }

    // Ctrl + Click (same-level siblings) or Ctrl + Alt + Click (siblings + all descendants)
    size_t scope_beg = clicked_idx;
    while (scope_beg > 0u && depths[scope_beg - 1u] >= d) {
        --scope_beg;
    }
    size_t scope_end = clicked_idx + 1u;
    while (scope_end < count && depths[scope_end] >= d) {
        ++scope_end;
    }

    for (size_t k = scope_beg; k < scope_end; ++k) {
        if (k == clicked_idx) continue;
        if (!has_children(k)) continue;
        if (alt_held) {
            // Ctrl + Alt + Click: all sibling folders and all of their subfolders
            if (depths[k] >= d) {
                out_indices.push_back(k);
            }
        } else {
            // Ctrl + Click: direct sibling folders at the exact same level only
            if (depths[k] == d) {
                out_indices.push_back(k);
            }
        }
    }
}

class TimelineFolderClickEngine {
public:
    // Called right before stock PWTimeLineController::SetTrackOpenImpl runs.
    // Returns the number of additional sibling/descendant folders updated.
    static const void* read_sp_ptr_pod_seh(const BoostSharedPtr* sp) noexcept {
        if (!sp) return nullptr;
        __try {
            return sp->ptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    uint32_t on_before_set_track_open(
        void*                 ctrl,
        const BoostSharedPtr* sp_layer,
        const BoostSharedPtr* sp_sub,
        int32_t               new_open
    ) noexcept {
        if (!ctrl || CrashShieldRegistry::get().is_tripped(ShieldEngine::TimelineUi)) return 0u;
        const bool ctrl_held = ((GetKeyState(VK_CONTROL) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
        const bool alt_held  = ((GetKeyState(VK_MENU)    & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_MENU)    & 0x8000) != 0);
        if (!ctrl_held && !alt_held) return 0u;

        uint32_t updated_out = 0u;
        (void)crash_shield_call(ShieldEngine::TimelineUi, "tl_folder_click", [&]() {
            if (alt_held) {
                suppress_alt_menu_.store(true, std::memory_order_release);
            }

            const void* match_sub   = read_sp_ptr_pod_seh(sp_sub);
            const void* match_layer = read_sp_ptr_pod_seh(sp_layer);
            if (!match_sub && !match_layer) return;

            std::vector<int32_t>  depths;
            std::vector<uint8_t*> tracks;
            size_t clicked_idx = static_cast<size_t>(-1);
            if (!collect_layout_items_seh(ctrl, match_layer, match_sub, depths, tracks, clicked_idx)) {
                return;
            }
            if (clicked_idx >= depths.size()) return;

            std::vector<size_t> targets;
            select_timeline_folder_targets(depths.data(), depths.size(), clicked_idx, ctrl_held, alt_held, targets);
            if (targets.empty()) return;

            const uint32_t updated = apply_open_state_seh(tracks, targets, new_open ? 1 : 0);
            if (updated > 0u) {
                ops_count_.fetch_add(1u, std::memory_order_relaxed);
                folders_toggled_.fetch_add(updated, std::memory_order_relaxed);
            }
            updated_out = updated;
        });
        return updated_out;
    }

    // Consume the one stray WM_SYSCOMMAND(SC_KEYMENU) Windows emits when releasing Alt
    // after Alt+Clicking a timeline folder, so CSP's File menu bar never steals focus.
    bool consume_post_alt_menu_msg(const MSG* msg) noexcept {
        if (!msg || !suppress_alt_menu_.load(std::memory_order_acquire)) return false;
        const UINT m = msg->message;
        if (m == WM_SYSCOMMAND && (msg->wParam & 0xFFF0u) == SC_KEYMENU) {
            suppress_alt_menu_.store(false, std::memory_order_release);
            return true;
        }
        if (m == WM_KEYDOWN || m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN) {
            suppress_alt_menu_.store(false, std::memory_order_release);
        }
        return false;
    }

    uint64_t ops_count() const noexcept { return ops_count_.load(std::memory_order_relaxed); }
    uint64_t folders_toggled() const noexcept { return folders_toggled_.load(std::memory_order_relaxed); }

private:
    static bool collect_layout_items_seh(
        void*                  ctrl,
        const void*            match_layer,
        const void*            match_sub,
        std::vector<int32_t>&  out_depths,
        std::vector<uint8_t*>& out_tracks,
        size_t&                out_clicked_idx
    ) noexcept {
        out_depths.clear();
        out_tracks.clear();
        out_clicked_idx = static_cast<size_t>(-1);
        __try {
            const auto* c = reinterpret_cast<const uint8_t*>(ctrl);
            const auto* layout_wrap = *reinterpret_cast<const uint8_t* const*>(c + 0x78);
            if (!layout_wrap) return false;
            const auto* layout_core = *reinterpret_cast<const uint8_t* const*>(layout_wrap + 0x18);
            if (!layout_core) return false;

            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(layout_core + 0x08);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(layout_core + 0x10);
            if (!beg || end <= beg) return false;
            const ptrdiff_t n = end - beg;
            if (n <= 0 || n > 16384) return false;

            out_depths.reserve(static_cast<size_t>(n));
            out_tracks.reserve(static_cast<size_t>(n));

            for (ptrdiff_t i = 0; i < n; ++i) {
                const auto* item = reinterpret_cast<const uint8_t*>(beg[i].ptr);
                if (!item) continue;
                const int32_t depth = *reinterpret_cast<const int32_t*>(item + 0x18);
                uint8_t* track = nullptr;
                const auto* cb = *reinterpret_cast<const uint8_t* const*>(item + 0x10);
                if (cb && *reinterpret_cast<const int32_t*>(cb + 0x08) > 0) {
                    track = *reinterpret_cast<uint8_t* const*>(item + 0x08);
                }

                const size_t idx = out_depths.size();
                out_depths.push_back(depth);
                out_tracks.push_back(track);

                if (track && out_clicked_idx == static_cast<size_t>(-1)) {
                    if (match_sub) {
                        const auto* sub_cb = *reinterpret_cast<const uint8_t* const*>(track + 0x120);
                        const void* sub_px = (sub_cb && *reinterpret_cast<const int32_t*>(sub_cb + 0x08) > 0)
                            ? *reinterpret_cast<void* const*>(track + 0x118) : nullptr;
                        if (sub_px == match_sub) {
                            out_clicked_idx = idx;
                        }
                    } else if (match_layer) {
                        const auto* lay_cb = *reinterpret_cast<const uint8_t* const*>(track + 0x110);
                        const void* lay_px = (lay_cb && *reinterpret_cast<const int32_t*>(lay_cb + 0x08) > 0)
                            ? *reinterpret_cast<void* const*>(track + 0x108) : nullptr;
                        if (lay_px == match_layer) {
                            out_clicked_idx = idx;
                        }
                    }
                }
            }
            return !out_depths.empty();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_depths.clear();
            out_tracks.clear();
            out_clicked_idx = static_cast<size_t>(-1);
            return false;
        }
    }

    static uint32_t apply_open_state_seh(
        const std::vector<uint8_t*>& tracks,
        const std::vector<size_t>&   targets,
        int32_t                      new_open
    ) noexcept {
        uint32_t updated = 0u;
        __try {
            for (size_t idx : targets) {
                if (idx >= tracks.size()) continue;
                uint8_t* tr = tracks[idx];
                if (!tr) continue;
                auto* open_slot = reinterpret_cast<int32_t*>(tr + 0x64);
                if (*open_slot != new_open) {
                    *open_slot = new_open;
                    ++updated;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        return updated;
    }

    std::atomic<bool>     suppress_alt_menu_{false};
    std::atomic<uint64_t> ops_count_{0};
    std::atomic<uint64_t> folders_toggled_{0};
};

} // namespace csp_turbo
