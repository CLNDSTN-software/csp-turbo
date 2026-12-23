#pragma once

#include "csp_symbol_table.hpp"

// ============================================================================
// FEATURE 11 (v3.6.0 — Experimental): Expanded Auto-Actions Studio
// Unified CSP-Style Recorder, Natural-Language Nested C-Block Builder,
// Rich Layer Name Search & Custom CSP-Turbo Function Blocks
// (Replaces standalone Auto-Tool Switch on CSP 5.2.1.0+)
//
// Design Overview:
//   1. CSP-Style Live Recording -> Auto-Constructs Natural-Language Blocks:
//      - Captures tool picks, layer switches, layer property edits, CSP menu
//        commands, and CSP-Turbo custom operations in exact order
//      - Smart cleanup: coalesces repeated slider drags (e.g. Opacity 80->45%),
//        ignores camera pan/zoom, pops undone block on Ctrl+Z, offers 1-click
//        smart "On Layer Selected" trigger suggestion, pause/resume/insert-mid
//   2. Natural-Language Nested C-Blocks (Zero Code Syntax + Optional Script View):
//      - Colored left bracket rails + slim closing feet ("end if", "next layer")
//      - "Wrap in If" inserts an If block ABOVE the step and nests it inside
//      - 1-click "+ Otherwise" / "+ Otherwise If" branches & Collapse/Expand
//      - Pinned Plain-English Help Bar on every block (What it does + Example)
//   3. Rich Layer Name Search:
//      - Contains / Starts / Ends / Exact (+ negated), Matches Any Of List
//        ("Line, Ink, Pen"), Simple Wildcards (* and ?), Parent Folder Name,
//        Ignore Case by default (+ "Aa" exact-case toggle), Regex (Advanced)
//      - Closest Layer pick strategy + per-block fallback (Skip / Stop / Create)
//   4. 5 Custom CSP-Turbo Function Blocks:
//      - Redo Recovery (bookmark / restore lost redo branch / open picker)
//      - Running File History Checkpoint (named crash-proof snapshot)
//      - Fast AVX2 Empty & Pixel Bounds Check
//      - Temporary Timeline Loop Points (N frames / cel range / clear)
//      - Fast Paste Folder / Smart Fill Helpers
//   5. Safety & Auto-Import:
//      - Single Ctrl+Z undo grouping by default, Dry-Run Preview, Stop & Highlight
//        failing block (or Skip & Continue), Subtle Corner Toast, Auto-Import of
//        existing Auto-Tool Switch INI rules, keep_until_next_layer override!
//
// Strictly Gen-0 ABI safe: zero non-static fields added to TurboFeaturesPanel!
// ============================================================================

#include "auto_tool_switch.hpp"
#include "csp_tool_dynamics.hpp"
#include "csp_tool_prop_names.hpp"
#include "config_and_stats.hpp"
#include "csp_native_palette_host.hpp"
#include "csp_theme.hpp"
#include "panel_space_pan.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <immintrin.h>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <richedit.h>

namespace csp_turbo {

enum class ActionTriggerKind : uint8_t {
    ManualHotkey    = 0,
    OnLayerSelected = 1, // Replaces standalone Auto-Tool Switch!
    OnCelChange     = 2,
    OnDocumentOpen  = 3,
    BeforeSave      = 4,
    OnKeyDown       = 5,
    OnKeyHold       = 6,
    OnKeyUp         = 7,
    OnKeyDoubleTap  = 8,
    OnKeyEvent      = 9,
};
static constexpr int kActionTriggerKindCount = 10;

inline bool is_key_trigger_kind(ActionTriggerKind t) noexcept {
    return t == ActionTriggerKind::OnKeyDown      ||
           t == ActionTriggerKind::OnKeyHold      ||
           t == ActionTriggerKind::OnKeyUp        ||
           t == ActionTriggerKind::OnKeyDoubleTap ||
           t == ActionTriggerKind::OnKeyEvent;
}

enum class ActionBlockKind : uint8_t {
    // Structure & Control Flow (Nested C-Blocks)
    If                     = 0,
    ElseIf                 = 1,
    Else                   = 2,
    ForEachLayer           = 3,
    ForEachCel             = 4,
    RepeatN                = 5,
    While                  = 6,
    UndoGroup              = 7,
    // Variables & Prompts
    SetVar                 = 8,
    PromptInput            = 9,
    CallSubAction          = 10,
    // CSP Actions & Layer Search
    SwitchSubTool          = 11,
    LayerOp                = 12,
    CspMenuCommand         = 13,
    RunCspAction           = 14,
    TimelineOp             = 15,
    LogNote                = 16,
    FindLayer              = 17, // Rich Layer Name Search (closest/top/bottom + fallback)
    // Custom CSP-Turbo Function Blocks (5 confirmed by owner)
    TurboRedoRecovery      = 18,
    TurboHistoryCheckpoint = 19,
    TurboAvx2EmptyCheck    = 20,
    TurboTempTimelineLoop  = 21,
    TurboFastPasteOrFill   = 22,
    // Boolean Condition Combiners (chained directly onto If / ElseIf / While!)
    CondAnd                = 23,
    CondOr                 = 24,
    CondXor                = 25,
    CondAndNot             = 26,
    CondNand               = 27,
    CondNor                = 28,
    // Universal Live CSP State Get / Set (Layer, Tool Settings, Color, Timeline, View/Snaps, tool.prop.<id>)
    GetState               = 29,
    SetState               = 30,
    // Tool History Restore (returns to previously active sub-tool — works for manual & action switches!)
    RestorePreviousTool    = 31,
    // Animation Cel Name Shifter (collision-free atomic +/-N batch rename preserving in-between guides like 1a, 1b, 3a)
    ShiftCelNames          = 32,
};
static constexpr int kActionBlockKindCount = 33;

struct BlockMetaInfo {
    ActionBlockKind kind;
    const wchar_t*  category;     // L"Conditions & Loops", L"Layer Search & CSP", L"CSP-Turbo Custom", L"Prompts & Data"
    const wchar_t*  label;        // Short natural-language badge label
    const wchar_t*  plain_desc;   // Beginner-friendly plain English explanation on hover
    const wchar_t*  example;      // 1-line beginner example shown on hover
    COLORREF        accent_rgb;   // Color-coded C-block bracket & accent stripe
    bool            is_container; // True if following indented blocks nest inside this C-block
    const wchar_t*  end_label;    // Slim closing foot text for containers (e.g. L"end if")
};

inline const BlockMetaInfo& get_block_meta(ActionBlockKind k) noexcept {
    static constexpr BlockMetaInfo kTable[] = {
        { ActionBlockKind::If, L"Conditions & Loops", L"If ... (Nested)",
          L"Checks a plain-English rule first. Everything nested inside the bracket rail below runs only when the rule matches.",
          L"Example: If selected layer's name matches any of \"Line, Ink\" -> Switch sub-tool to LO Pen",
          RGB(0x3E, 0xA8, 0x72), true, L"end if" },
        { ActionBlockKind::ElseIf, L"Conditions & Loops", L"Otherwise, if ...",
          L"Checks a backup rule right after an If bracket when the previous rule did not match.",
          L"Example: Otherwise, if selected layer's name matches wildcard \"*Shadow*\" -> Soft Airbrush",
          RGB(0x3E, 0xA8, 0x72), true, L"end if" },
        { ActionBlockKind::Else, L"Conditions & Loops", L"Otherwise (Else)",
          L"Runs the nested steps inside whenever none of the If rules above matched.",
          L"Example: Otherwise -> Switch sub-tool to G-pen",
          RGB(0x33, 0x90, 0x62), true, L"end if" },
        { ActionBlockKind::ForEachLayer, L"Conditions & Loops", L"For every layer in ...",
          L"Repeats all nested steps once for every matching layer inside your chosen folder, subtree, or document.",
          L"Example: For every Raster layer inside Selected Folder -> If layer has no drawn pixels -> Delete",
          RGB(0x4C, 0x8D, 0xD6), true, L"next layer" },
        { ActionBlockKind::ForEachCel, L"Conditions & Loops", L"For every cel / frame",
          L"Steps through each animation cel or timeline frame from Start to End and runs the nested steps on each one.",
          L"Example: For every cel 1 to 24 -> Find layer \"Fill\" -> Play CSP Auto-Action",
          RGB(0x4C, 0x8D, 0xD6), true, L"next cel" },
        { ActionBlockKind::RepeatN, L"Conditions & Loops", L"Repeat N times",
          L"Repeats all nested steps a fixed number of times. Automatically guarded by the step cap and instant ESC cancel.",
          L"Example: Repeat 5 times -> Duplicate Layer",
          RGB(0x4C, 0x8D, 0xD6), true, L"end repeat" },
        { ActionBlockKind::While, L"Conditions & Loops", L"While condition is true",
          L"Keeps repeating nested steps while a rule stays true (protected by loop guard and instant ESC stop).",
          L"Example: While count is less than 10 -> Run step and add 1",
          RGB(0x4C, 0x8D, 0xD6), true, L"end while" },
        { ActionBlockKind::UndoGroup, L"Conditions & Loops", L"Group as one Undo step",
          L"Bundles every nested change into one single Ctrl+Z undo entry so you can revert a whole batch cleanly.",
          L"Example: Group as one Undo step \"Clean Empty Layers\"",
          RGB(0x8E, 0x67, 0xC8), true, L"end undo group" },
        { ActionBlockKind::SetVar, L"Prompts & Data", L"Assign variable",
          L"Assigns a word, number, or expression (like replacing \"Color\" with \"Shadow\") to a variable for later steps.",
          L"Example: Assign new_name = replace($layer.name, \"Color\", \"Shadow\")",
          RGB(0x36, 0xA3, 0x9D), false, L"" },
        { ActionBlockKind::PromptInput, L"Prompts & Data", L"Ask user for input",
          L"Pops up a small box mid-action asking you for a layer name, suffix, or number, then reuses your answer.",
          L"Example: Ask \"Shadow layer name?\" (default \"Shadow 1\")",
          RGB(0x36, 0xA3, 0x9D), false, L"" },
        { ActionBlockKind::CallSubAction, L"Prompts & Data", L"Run another action",
          L"Calls another Expanded Auto-Action by name so you can reuse workflows without duplicating blocks.",
          L"Example: Run another action \"Clean Empty Unlocked Layers\"",
          RGB(0x36, 0xA3, 0x9D), false, L"" },
        { ActionBlockKind::SwitchSubTool, L"Layer Search & CSP", L"Switch sub-tool",
          L"Switches Clip Studio Paint directly to any brush, pen, eraser, or fill tool (captured automatically while Recording).",
          L"Example: Switch sub-tool to \"LO Pen Fill\"",
          RGB(0xD8, 0x9B, 0x3C), false, L"" },
        { ActionBlockKind::LayerOp, L"Layer Search & CSP", L"Change layer setting",
          L"Changes Blend Mode, Opacity, Clip to Below, Lock Alpha, Lock Layer, or Color Tag directly.",
          L"Example: Change Blend Mode to Multiply, or Change Opacity to 45%",
          RGB(0xD8, 0x9B, 0x3C), false, L"" },
        { ActionBlockKind::CspMenuCommand, L"Layer Search & CSP", L"Run CSP command",
          L"Runs a standard Clip Studio Paint command like New Raster Layer, Duplicate, Delete, Merge Down, or Rasterize.",
          L"Example: Run CSP command \"New Raster Layer\"",
          RGB(0xD8, 0x9B, 0x3C), false, L"" },
        { ActionBlockKind::RunCspAction, L"Layer Search & CSP", L"Play CSP Auto-Action",
          L"Plays any existing Clip Studio Paint Auto-Action from your sets inside a condition or loop.",
          L"Example: Play CSP Auto-Action \"Finish > Soft Rim Light\"",
          RGB(0xD8, 0x9B, 0x3C), false, L"" },
        { ActionBlockKind::TimelineOp, L"Layer Search & CSP", L"Timeline step",
          L"Jumps to a frame, steps to the next/previous cel, or toggles timeline playback.",
          L"Example: Timeline: Jump to frame 12",
          RGB(0xD8, 0x9B, 0x3C), false, L"" },
        { ActionBlockKind::LogNote, L"Prompts & Data", L"Write note to log",
          L"Writes a plain-English note (with live layer/variable values) to tmp/csp_turbo_actions.log.",
          L"Example: Note \"Checked layer: $layer.name\"",
          RGB(0x7A, 0x84, 0x94), false, L"" },
        { ActionBlockKind::FindLayer, L"Layer Search & CSP", L"Find & select layer",
          L"Finds a layer by name (contains, any-of list, wildcard, parent folder, or regex) picking the closest match with Skip/Stop/Create fallback.",
          L"Example: Find closest layer whose name matches any of \"Line, Ink\" in Current Folder (Skip if missing)",
          RGB(0x45, 0x9B, 0xC8), false, L"" },
        { ActionBlockKind::TurboRedoRecovery, L"CSP-Turbo Custom", L"Redo Recovery",
          L"Uses CSP-Turbo's bidirectional undo tree to bookmark the current branch, restore the latest lost redo branch, or open the branch picker.",
          L"Example: CSP-Turbo Redo Recovery -> Restore most recent lost redo branch",
          RGB(0xC8, 0x5A, 0x8A), false, L"" },
        { ActionBlockKind::TurboHistoryCheckpoint, L"CSP-Turbo Custom", L"Save History Snapshot",
          L"Saves a named crash-proof .clip checkpoint via CSP-Turbo Running File History right before risky batch edits.",
          L"Example: CSP-Turbo Save History Snapshot \"Before Shadow Setup\"",
          RGB(0xC8, 0x5A, 0x8A), false, L"" },
        { ActionBlockKind::TurboAvx2EmptyCheck, L"CSP-Turbo Custom", L"AVX2 Empty / Bounds Check",
          L"Runs CSP-Turbo's instant AVX2 offscreen scanner to populate $layer.is_empty and $layer.has_pixels for the active layer.",
          L"Example: CSP-Turbo AVX2 Check -> store empty status in $is_empty",
          RGB(0xC8, 0x5A, 0x8A), false, L"" },
        { ActionBlockKind::TurboTempTimelineLoop, L"CSP-Turbo Custom", L"Temp Timeline Loop",
          L"Sets or clears CSP-Turbo's non-destructive temporary playback loop range without modifying your .clip file.",
          L"Example: CSP-Turbo Temp Timeline Loop -> 4 frames around playhead",
          RGB(0xC8, 0x5A, 0x8A), false, L"" },
        { ActionBlockKind::TurboFastPasteOrFill, L"CSP-Turbo Custom", L"Fast Paste / Fill",
          L"Invokes CSP-Turbo's accelerated Fast Paste Folder or Edit -> Fill helper as a single step.",
          L"Example: CSP-Turbo Fast Paste Folder -> Current Folder",
          RGB(0xC8, 0x5A, 0x8A), false, L"" },
        { ActionBlockKind::CondAnd, L"Conditions & Loops", L"AND (also check ...)",
          L"Chains onto an If / ElseIf / While rule: BOTH the previous check AND this check must be true.",
          L"Example: If tool.name contains \"Pen\" -> AND layer.name contains \"Line\"",
          RGB(0x2E, 0x9C, 0x82), false, L"" },
        { ActionBlockKind::CondOr, L"Conditions & Loops", L"OR (either check ...)",
          L"Chains onto an If / ElseIf / While rule: true if EITHER the previous check OR this check is true.",
          L"Example: If tool.name contains \"Pen\" -> OR tool.name contains \"Pencil\"",
          RGB(0x2E, 0x9C, 0x82), false, L"" },
        { ActionBlockKind::CondXor, L"Conditions & Loops", L"XOR (exclusive or ...)",
          L"Chains onto an If / ElseIf / While rule: true ONLY when exactly ONE side is true (not both, not neither).",
          L"Example: If layer.lock_alpha is ON -> XOR layer.clipped is ON",
          RGB(0x2E, 0x9C, 0x82), false, L"" },
        { ActionBlockKind::CondAndNot, L"Conditions & Loops", L"AND NOT (must be false)",
          L"Chains onto an If / ElseIf / While rule: previous check must be true AND this check must be FALSE.",
          L"Example: If layer.name contains \"Line\" -> AND NOT layer.locked is ON",
          RGB(0x2E, 0x9C, 0x82), false, L"" },
        { ActionBlockKind::CondNand, L"Conditions & Loops", L"NAND (not both true)",
          L"Chains onto an If / ElseIf / While rule: true unless BOTH the previous check AND this check are true.",
          L"Example: If layer.locked is ON -> NAND layer.visible is ON",
          RGB(0x2E, 0x9C, 0x82), false, L"" },
        { ActionBlockKind::CondNor, L"Conditions & Loops", L"NOR (neither is true)",
          L"Chains onto an If / ElseIf / While rule: true ONLY when NEITHER the previous check NOR this check is true.",
          L"Example: If layer.locked is ON -> NOR layer.is_empty is ON",
          RGB(0x2E, 0x9C, 0x82), false, L"" },
        { ActionBlockKind::GetState, L"Get & Set State", L"Get CSP state",
          L"Reads any live CSP state (layer, tool setting, color, timeline, view/snap, or tool.prop.<id>) into a variable. Prefix with global. to persist across runs.",
          L"Example: Get brush size -> $global.saved_size  (or Get onion skin -> $was_onion)",
          RGB(0x2A, 0xA6, 0xB8), false, L"" },
        { ActionBlockKind::SetState, L"Get & Set State", L"Set CSP state",
          L"Sets any live CSP state (layer property/mask/rename, tool setting, color, timeline, view/snap, or tool.prop.<id>). Supports $vars, math, and \"toggle\" for booleans.",
          L"Example: Set brush size = $global.saved_size  or  Set onion skin = toggle",
          RGB(0x2A, 0xA6, 0xB8), false, L"" },
        { ActionBlockKind::RestorePreviousTool, L"Layer Search & CSP", L"Restore previous tool",
          L"Switches back to the previously selected sub-tool (ignores temporary Alt/Ctrl/Shift/Space modifier tools like Eyedropper by default; set Match to include_modifiers to capture them).",
          L"Example: Hold Alt+S -> Switch sub-tool \"Light table\"; Release -> Restore previous tool (ignore modifiers)",
          RGB(0x5A, 0x8F, 0xE6), false, L"" },
        { ActionBlockKind::ShiftCelNames, L"Layer Search & CSP", L"Shift cel names (+/-)",
          L"Increments or decrements selected cel/layer names by a delta in one Undo step, preserving in-between guide frame suffixes (1a->2a, 1b->2b, 3a->4a, 01a->02a) and syncing Timeline cel links cleanly.",
          L"Example: Shift selected cel names by +1 (1, 1a, 1b, 2 -> 2, 2a, 2b, 3) with zero collisions",
          RGB(0x52, 0xA8, 0x92), false, L"" },
    };
    const size_t idx = static_cast<size_t>(k);
    return kTable[idx < (sizeof(kTable) / sizeof(kTable[0])) ? idx : 0];
}

inline const wchar_t* trigger_kind_label(ActionTriggerKind t) noexcept {
    switch (t) {
        case ActionTriggerKind::ManualHotkey:    return L"When I press Play or shortcut";
        case ActionTriggerKind::OnLayerSelected: return L"When I select a layer";
        case ActionTriggerKind::OnCelChange:     return L"When animation cel changes";
        case ActionTriggerKind::OnDocumentOpen:  return L"When a document opens";
        case ActionTriggerKind::BeforeSave:      return L"Before saving / exporting";
        case ActionTriggerKind::OnKeyDown:       return L"When a key is pressed (Key Down)";
        case ActionTriggerKind::OnKeyHold:       return L"When a key is held (Key Hold)";
        case ActionTriggerKind::OnKeyUp:         return L"When a key is released (Key Up)";
        case ActionTriggerKind::OnKeyDoubleTap:  return L"When a key is double-tapped";
        case ActionTriggerKind::OnKeyEvent:      return L"On any key state (Down / Hold / Up / Double-Tap)";
        default:                                 return L"When I press Play or shortcut";
    }
}

struct ActionBlock {
    ActionBlockKind kind   = ActionBlockKind::SwitchSubTool;
    int             indent = 0; // 0..6 visual nesting depth inside If/Loop/UndoGroup C-blocks
    // Flexible plain-English slot fields:
    //   If/ElseIf/While:        lhs (subject e.g. "layer.name", "layer.parent_name", "layer.name_or_parent", "layer.is_empty"),
    //                           op  ("contains"|"not_contains"|"equals"|"not_equals"|"starts_with"|"ends_with"|"any_of"|"wildcard"|"regex"|"is_true"|"is_false"|">"|"<"),
    //                           rhs (search pattern / value / comma list)
    //   FindLayer:              lhs (search query e.g. "Line, Ink"),
    //                           op  ("contains"|"equals"|"starts_with"|"ends_with"|"any_of"|"wildcard"|"regex"),
    //                           rhs ("scope|pick|missing", e.g. "folder|closest|skip")
    //   ForEachLayer:           lhs ("layer"), op ("folder"|"subtree"|"selected"|"document"), rhs (kind filter)
    //   ForEachCel:             lhs ("frame"), op (start expr), rhs (end expr)
    //   RepeatN:                lhs ("i"), op (count expr)
    //   SetVar:                 lhs (var name), op ("="), rhs (expression)
    //   PromptInput:            lhs (var name), op (default val), rhs (prompt question)
    //   SwitchSubTool:          lhs (tool_uuid_hex), rhs (tool_name)
    //   LayerOp:                lhs ("blend"|"opacity"|"lock_layer"|"lock_alpha"|"clip"|"color_tag"), rhs (value)
    //   CspMenuCommand:         lhs (command name)
    //   RunCspAction:           lhs (set name), rhs (action name)
    //   TimelineOp:             lhs ("jump"|"next"|"prev"|"play_toggle"), rhs (frame expr)
    //   TurboRedoRecovery:      lhs ("bookmark"|"restore_latest"|"open_picker"), rhs (label)
    //   TurboHistoryCheckpoint: lhs (checkpoint label)
    //   TurboAvx2EmptyCheck:    lhs (output var name e.g. "is_empty")
    //   TurboTempTimelineLoop:  lhs ("around_playhead"|"cel_range"|"clear"), rhs (radius frames e.g. "4")
    //   TurboFastPasteOrFill:   lhs ("paste_folder"|"smart_fill"), rhs (mode)
    //   ShiftCelNames:          lhs (delta e.g. "+1", "-1", "$step"), op (scope: "selected"|"anim_folder"|"folder"), rhs (min floor: "0"|"1"|"none")
    std::wstring lhs;
    std::wstring op;
    std::wstring rhs;
    bool         exact_case = false; // Default false (ignore case & extra spaces); true = "Aa" exact case
    bool         recorded   = false; // True when auto-constructed by CSP-Style Recording
    bool         collapsed  = false; // UI-only collapse state for nested C-blocks
};

struct ExpandedAutoAction {
    std::wstring              name;
    std::wstring              description;
    bool                      enabled             = true;
    bool                      single_undo_default = true; // Single Ctrl+Z undo by default
    bool                      skip_on_error       = false;// Stop and highlight failing block by default
    ActionTriggerKind         trigger             = ActionTriggerKind::ManualHotkey;
    std::wstring              hotkey;
    std::vector<ActionBlock>  blocks;
};

// Optional live callbacks into CSP-Turbo custom engines (registered by dllmain.cpp)
struct TurboCustomActionCallbacks {
    bool (*redo_recovery_fn)(int mode, const wchar_t* label)            = nullptr; // 0=restore_latest, 1=open_picker, 2=bookmark
    bool (*history_checkpoint_fn)(const wchar_t* label)                 = nullptr;
    bool (*temp_loop_fn)(int mode, int radius_frames)                   = nullptr; // 0=around_playhead, 1=cel_range, 2=clear
    bool (*fast_paste_or_fill_fn)(int mode)                             = nullptr; // 0=paste_folder, 1=smart_fill
    bool (*select_layer_sp_fn)(void* layer_ptr, void* layer_ctrl)       = nullptr;
    bool (*get_active_layer_sp_fn)(void** out_ptr, void** out_ctrl)     = nullptr;
    bool (*get_active_doc_root_sp_fn)(void** out_ptr, void** out_ctrl)  = nullptr;
    bool (*is_temp_loop_active_fn)()                                    = nullptr;
    void (*invalidate_render_caches_fn)()                               = nullptr;
};

// ============================================================================
// Pure Unit-Testable Expression, Layer Search, C-Block & DSL Engine
// ============================================================================
namespace actions_dsl {

inline std::wstring trim_w(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::iswspace(s[a])) ++a;
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

inline std::wstring lower_w(const std::wstring& s) {
    std::wstring r = s;
    for (wchar_t& c : r) c = static_cast<wchar_t>(std::towlower(c));
    return r;
}

inline std::wstring upper_w(const std::wstring& s) {
    std::wstring r = s;
    for (wchar_t& c : r) c = static_cast<wchar_t>(std::towupper(c));
    return r;
}

// Collapse repeated spaces & trim for beginner-friendly layer name matching
inline std::wstring normalize_spaces_w(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    bool prev_sp = true;
    for (wchar_t c : s) {
        if (std::iswspace(c)) {
            if (!prev_sp) { out.push_back(L' '); prev_sp = true; }
        } else {
            out.push_back(c);
            prev_sp = false;
        }
    }
    if (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

inline std::wstring format_num(double v) {
    if (std::fabs(v - std::round(v)) < 1e-9) {
        return std::to_wstring(static_cast<long long>(std::llround(v)));
    }
    wchar_t buf[64]{};
    std::swprintf(buf, 64, L"%.4g", v);
    return buf;
}

inline bool parse_num(const std::wstring& s, double& out) noexcept {
    if (s.empty()) return false;
    wchar_t* end = nullptr;
    out = std::wcstod(s.c_str(), &end);
    return end != s.c_str() && (*end == L'\0');
}

// ============================================================================
// Key States Helpers (VK <-> Friendly Key Name, KeyEventSnapshot, Context Seed)
// ============================================================================
struct KeyEventSnapshot {
    UINT         vk        = 0;
    std::wstring key_name;    // e.g. "E", "Space", "F5", "Mouse4"
    std::wstring combo;       // e.g. "Ctrl+Shift+E" or "E"
    std::wstring state;       // "down" | "hold" | "up" | "double_tap" | "repeat" | "none"
    uint64_t     hold_ms   = 0;
    uint32_t     tap_count = 0;
    bool         is_held   = false; // held >= 250ms
    bool         was_tap   = false; // KeyUp released < 250ms
    bool         is_repeat = false; // OS auto-repeat WM_KEYDOWN
    bool         ctrl      = false;
    bool         shift     = false;
    bool         alt       = false;
    std::wstring held_keys;   // comma-separated active keys, e.g. "Ctrl, E"
};

inline UINT normalize_key_vk(UINT vk) noexcept {
    if (vk == VK_LCONTROL || vk == VK_RCONTROL) return VK_CONTROL;
    if (vk == VK_LSHIFT   || vk == VK_RSHIFT)   return VK_SHIFT;
    if (vk == VK_LMENU    || vk == VK_RMENU)    return VK_MENU;
    return vk;
}

inline std::wstring vk_to_key_name(UINT raw_vk) {
    const UINT vk = normalize_key_vk(raw_vk);
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    switch (vk) {
        case VK_SPACE:      return L"Space";
        case VK_TAB:        return L"Tab";
        case VK_RETURN:     return L"Enter";
        case VK_ESCAPE:     return L"Esc";
        case VK_BACK:       return L"Backspace";
        case VK_DELETE:     return L"Delete";
        case VK_INSERT:     return L"Insert";
        case VK_HOME:       return L"Home";
        case VK_END:        return L"End";
        case VK_PRIOR:      return L"PageUp";
        case VK_NEXT:       return L"PageDown";
        case VK_LEFT:       return L"Left";
        case VK_RIGHT:      return L"Right";
        case VK_UP:         return L"Up";
        case VK_DOWN:       return L"Down";
        case VK_CONTROL:    return L"Ctrl";
        case VK_SHIFT:      return L"Shift";
        case VK_MENU:       return L"Alt";
        case VK_CAPITAL:    return L"CapsLock";
        case VK_OEM_4:      return L"[";
        case VK_OEM_6:      return L"]";
        case VK_OEM_MINUS:  return L"-";
        case VK_OEM_PLUS:   return L"=";
        case VK_OEM_COMMA:  return L",";
        case VK_OEM_PERIOD: return L".";
        case VK_OEM_2:      return L"/";
        case VK_OEM_1:      return L";";
        case VK_OEM_7:      return L"'";
        case VK_OEM_5:      return L"\\";
        case VK_OEM_3:      return L"`";
        case VK_ADD:        return L"Num+";
        case VK_SUBTRACT:   return L"Num-";
        case VK_MULTIPLY:   return L"Num*";
        case VK_DIVIDE:     return L"Num/";
        case VK_LBUTTON:    return L"MouseLeft";
        case VK_RBUTTON:    return L"MouseRight";
        case VK_MBUTTON:    return L"MouseMiddle";
        case VK_XBUTTON1:   return L"Mouse4";
        case VK_XBUTTON2:   return L"Mouse5";
        default: break;
    }
    if (vk == 0) return L"";
    wchar_t buf[24]{};
    std::swprintf(buf, 24, L"VK_%02X", static_cast<unsigned>(vk & 0xFFu));
    return buf;
}

inline UINT key_name_to_vk(const std::wstring& raw) noexcept {
    const std::wstring s = lower_w(trim_w(raw));
    if (s.empty()) return 0;
    if (s.size() == 1) {
        const wchar_t c = s[0];
        if (c >= L'a' && c <= L'z') return static_cast<UINT>(L'A' + (c - L'a'));
        if (c >= L'0' && c <= L'9') return static_cast<UINT>(c);
        if (c == L'[') return VK_OEM_4;
        if (c == L']') return VK_OEM_6;
        if (c == L'-') return VK_OEM_MINUS;
        if (c == L'=') return VK_OEM_PLUS;
        if (c == L',') return VK_OEM_COMMA;
        if (c == L'.') return VK_OEM_PERIOD;
        if (c == L'/') return VK_OEM_2;
        if (c == L';') return VK_OEM_1;
        if (c == L'\'') return VK_OEM_7;
        if (c == L'\\') return VK_OEM_5;
        if (c == L'`' || c == L'~') return VK_OEM_3;
    }
    if (s.size() >= 2 && s[0] == L'f' && std::iswdigit(s[1])) {
        const long fn = std::wcstol(s.c_str() + 1, nullptr, 10);
        if (fn >= 1 && fn <= 24) return static_cast<UINT>(VK_F1 + fn - 1);
    }
    if (s.rfind(L"num", 0) == 0 && s.size() == 4 && std::iswdigit(s[3])) {
        return static_cast<UINT>(VK_NUMPAD0 + (s[3] - L'0'));
    }
    if (s == L"space" || s == L"spacebar")           return VK_SPACE;
    if (s == L"tab")                                 return VK_TAB;
    if (s == L"enter" || s == L"return")             return VK_RETURN;
    if (s == L"esc"   || s == L"escape")             return VK_ESCAPE;
    if (s == L"backspace" || s == L"bs" || s == L"back") return VK_BACK;
    if (s == L"delete" || s == L"del")               return VK_DELETE;
    if (s == L"insert" || s == L"ins")               return VK_INSERT;
    if (s == L"home")                                return VK_HOME;
    if (s == L"end")                                 return VK_END;
    if (s == L"pageup" || s == L"pgup")              return VK_PRIOR;
    if (s == L"pagedown" || s == L"pgdn")            return VK_NEXT;
    if (s == L"left" || s == L"arrowleft")           return VK_LEFT;
    if (s == L"right" || s == L"arrowright")         return VK_RIGHT;
    if (s == L"up" || s == L"arrowup")               return VK_UP;
    if (s == L"down" || s == L"arrowdown")           return VK_DOWN;
    if (s == L"ctrl" || s == L"control")             return VK_CONTROL;
    if (s == L"shift")                               return VK_SHIFT;
    if (s == L"alt" || s == L"menu")                 return VK_MENU;
    if (s == L"capslock" || s == L"caps")            return VK_CAPITAL;
    if (s == L"num+")                                return VK_ADD;
    if (s == L"num-")                                return VK_SUBTRACT;
    if (s == L"num*")                                return VK_MULTIPLY;
    if (s == L"num/")                                return VK_DIVIDE;
    if (s == L"mouseleft" || s == L"lmb")            return VK_LBUTTON;
    if (s == L"mouseright" || s == L"rmb")           return VK_RBUTTON;
    if (s == L"mousemiddle" || s == L"mmb")          return VK_MBUTTON;
    if (s == L"mouse4" || s == L"xbutton1")          return VK_XBUTTON1;
    if (s == L"mouse5" || s == L"xbutton2")          return VK_XBUTTON2;
    if (s.rfind(L"vk_", 0) == 0 && s.size() > 3) {
        const unsigned long v = std::wcstoul(s.c_str() + 3, nullptr, 16);
        if (v > 0 && v < 256) return static_cast<UINT>(v);
    }
    return 0;
}

inline std::wstring format_key_combo(const std::wstring& kname, bool ctrl, bool shift, bool alt) {
    const std::wstring kl = lower_w(kname);
    std::wstring out;
    if (ctrl  && kl != L"ctrl")  out += L"Ctrl+";
    if (shift && kl != L"shift") out += L"Shift+";
    if (alt   && kl != L"alt")   out += L"Alt+";
    out += kname;
    return out;
}

// Glob wildcard matcher supporting '*' (any chars) and '?' (single char)
inline bool match_wildcard_w(const std::wstring& text, const std::wstring& pat) noexcept {
    size_t ti = 0, pi = 0;
    size_t star_p = std::wstring::npos, star_t = 0;
    while (ti < text.size()) {
        if (pi < pat.size() && (pat[pi] == L'?' || pat[pi] == text[ti])) {
            ++ti; ++pi;
        } else if (pi < pat.size() && pat[pi] == L'*') {
            star_p = pi++;
            star_t = ti;
        } else if (star_p != std::wstring::npos) {
            pi = star_p + 1;
            ti = ++star_t;
        } else {
            return false;
        }
    }
    while (pi < pat.size() && pat[pi] == L'*') ++pi;
    return pi == pat.size();
}

// Rich Layer Name Matcher supporting all 6 owner-selected modes:
//   contains / not_contains / equals / not_equals / starts_with / ends_with /
//   any_of (comma list e.g. "Line, Ink, Pen") / wildcard (* and ?) / regex (advanced)
inline bool match_layer_name(
    const std::wstring& candidate_raw,
    const std::wstring& op_raw,
    const std::wstring& pattern_raw,
    bool                exact_case = false
) {
    const std::wstring op   = lower_w(trim_w(op_raw));
    const std::wstring cand = exact_case ? candidate_raw : lower_w(normalize_spaces_w(candidate_raw));
    const std::wstring pat  = exact_case ? pattern_raw   : lower_w(normalize_spaces_w(pattern_raw));

    if (op == L"contains" || op == L"~")             return !pat.empty() && cand.find(pat) != std::wstring::npos;
    if (op == L"not_contains" || op == L"!~")        return pat.empty()  || cand.find(pat) == std::wstring::npos;
    if (op == L"equals" || op == L"==" || op == L"=") return cand == pat;
    if (op == L"not_equals" || op == L"!=")          return cand != pat;
    if (op == L"starts_with")                        return cand.size() >= pat.size() && cand.compare(0, pat.size(), pat) == 0;
    if (op == L"ends_with")                          return cand.size() >= pat.size() && cand.compare(cand.size() - pat.size(), pat.size(), pat) == 0;
    if (op == L"any_of" || op == L"matches_any_of") {
        // Comma-separated list: e.g. "Line, Ink, Pen" -> matches if candidate contains any token!
        size_t pos = 0;
        while (pos <= pattern_raw.size()) {
            size_t comma = pattern_raw.find(L',', pos);
            std::wstring tok = (comma == std::wstring::npos) ? pattern_raw.substr(pos) : pattern_raw.substr(pos, comma - pos);
            tok = exact_case ? trim_w(tok) : lower_w(normalize_spaces_w(tok));
            if (!tok.empty() && cand.find(tok) != std::wstring::npos) return true;
            if (comma == std::wstring::npos) break;
            pos = comma + 1;
        }
        return false;
    }
    if (op == L"wildcard" || op == L"matches_wildcard") {
        return !pat.empty() && match_wildcard_w(cand, pat);
    }
    if (op == L"regex" || op == L"~=") {
        try {
            auto flags = std::regex_constants::ECMAScript;
            if (!exact_case) flags |= std::regex_constants::icase;
            std::wregex rx(pattern_raw, flags);
            return std::regex_search(candidate_raw, rx);
        } catch (...) {
            return false;
        }
    }
    return false;
}

// Pick best matching index from a list of layer names given current index, optional per-layer
// folder-hierarchy tier (0 = inside own folder, 1 = own-folder subfolder, 2+ = parent/ancestors;
// lower tier ALWAYS wins before searching outer folders!), and tie-break strategy.
inline int pick_layer_match_index_tiered(
    const std::vector<std::wstring>& names,
    const std::vector<int>&          tiers,
    int                              current_idx,
    const std::wstring&              op,
    const std::wstring&              query,
    const std::wstring&              pick_strategy,
    bool                             exact_case = false
) {
    const std::wstring strat = lower_w(trim_w(pick_strategy));
    const bool use_tiers = (tiers.size() == names.size());
    int best_tier = 0x7FFFFFFF;
    int best_idx  = -1;
    int best_dist = 0x7FFFFFFF;

    for (int i = 0; i < static_cast<int>(names.size()); ++i) {
        if (!match_layer_name(names[i], op, query, exact_case)) continue;
        const int t = use_tiers ? tiers[static_cast<size_t>(i)] : 0;
        if (t > best_tier) continue;
        if (t < best_tier) {
            best_tier = t;
            best_idx  = i;
            best_dist = (current_idx >= 0) ? std::abs(i - current_idx) : i;
            continue;
        }
        // Same folder-hierarchy tier -> apply pick strategy!
        if (strat == L"topmost" || strat == L"first") continue; // keep earliest index in this tier
        if (strat == L"bottommost" || strat == L"last") { best_idx = i; continue; }
        const int d = (current_idx >= 0) ? std::abs(i - current_idx) : i;
        if (d < best_dist) { best_dist = d; best_idx = i; }
    }
    return best_idx;
}

// Pick best matching index from a list of layer names given current index & strategy ("closest"|"topmost"|"bottommost")
inline int pick_layer_match_index(
    const std::vector<std::wstring>& names,
    int                              current_idx,
    const std::wstring&              op,
    const std::wstring&              query,
    const std::wstring&              pick_strategy,
    bool                             exact_case = false
) {
    static const std::vector<int> kNoTiers;
    return pick_layer_match_index_tiered(names, kNoTiers, current_idx, op, query, pick_strategy, exact_case);
}

struct EvalContext {
    std::unordered_map<std::wstring, std::wstring> vars;

    std::wstring lookup(const std::wstring& raw_key) const {
        std::wstring k = trim_w(raw_key);
        while (!k.empty() && k[0] == L'$') k.erase(0, 1);
        auto it = vars.find(k);
        if (it != vars.end()) return it->second;
        auto it2 = vars.find(lower_w(k));
        if (it2 != vars.end()) return it2->second;
        return L"";
    }
};

inline std::wstring strip_var_sigil(const std::wstring& s) {
    std::wstring t = trim_w(s);
    while (!t.empty() && t.front() == L'$') t.erase(0, 1);
    return trim_w(t);
}

inline void seed_key_snapshot_into_context(EvalContext& ctx, const KeyEventSnapshot& ks) {
    ctx.vars[L"key.state"]     = ks.state.empty() ? L"none" : ks.state;
    ctx.vars[L"key.name"]      = ks.key_name;
    ctx.vars[L"key.combo"]     = ks.combo;
    ctx.vars[L"key.hold_ms"]   = std::to_wstring(ks.hold_ms);
    ctx.vars[L"key.tap_count"] = std::to_wstring(ks.tap_count);
    ctx.vars[L"key.is_held"]   = ks.is_held   ? L"true" : L"false";
    ctx.vars[L"key.was_tap"]   = ks.was_tap   ? L"true" : L"false";
    ctx.vars[L"key.is_repeat"] = ks.is_repeat ? L"true" : L"false";
    ctx.vars[L"key.ctrl"]      = ks.ctrl      ? L"true" : L"false";
    ctx.vars[L"key.shift"]     = ks.shift     ? L"true" : L"false";
    ctx.vars[L"key.alt"]       = ks.alt       ? L"true" : L"false";
    ctx.vars[L"key.held_keys"] = ks.held_keys;
}

inline std::wstring interpolate_vars(const std::wstring& tmpl, const EvalContext& ctx) {
    std::wstring out;
    out.reserve(tmpl.size() + 16);
    for (size_t i = 0; i < tmpl.size(); ) {
        if (tmpl[i] == L'$' && i + 1 < tmpl.size()) {
            if (tmpl[i + 1] == L'{') {
                const size_t close = tmpl.find(L'}', i + 2);
                if (close != std::wstring::npos) {
                    out += ctx.lookup(tmpl.substr(i + 2, close - (i + 2)));
                    i = close + 1;
                    continue;
                }
            }
            size_t j = i + 1;
            while (j < tmpl.size() && (std::iswalnum(tmpl[j]) || tmpl[j] == L'_' || tmpl[j] == L'.')) ++j;
            if (j > i + 1) {
                out += ctx.lookup(tmpl.substr(i + 1, j - (i + 1)));
                i = j;
                continue;
            }
        }
        out.push_back(tmpl[i++]);
    }
    return out;
}

inline std::vector<std::wstring> split_args(const std::wstring& s) {
    std::vector<std::wstring> args;
    std::wstring cur;
    bool in_q = false;
    int depth = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'"' && (i == 0 || s[i - 1] != L'\\')) {
            in_q = !in_q;
            cur.push_back(c);
        } else if (!in_q && c == L'(') {
            ++depth;
            cur.push_back(c);
        } else if (!in_q && c == L')') {
            if (depth > 0) --depth;
            cur.push_back(c);
        } else if (!in_q && depth == 0 && c == L',') {
            args.push_back(trim_w(cur));
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!trim_w(cur).empty()) args.push_back(trim_w(cur));
    return args;
}

inline std::wstring unquote_w(const std::wstring& s) {
    std::wstring t = trim_w(s);
    if (t.size() >= 2 && t.front() == L'"' && t.back() == L'"') {
        return t.substr(1, t.size() - 2);
    }
    return t;
}

// ============================================================================
// Animation Cel Name Shifting (In-Between Guide Frame Aware)
// Handles standard & Japanese/Western animation cel naming conventions:
//   "1" -> "2", "1a" -> "2a", "1b" -> "2b", "3a" -> "4a", "12A" -> "13A",
//   "1a1" -> "2a1", "1aa" -> "2aa", "1a'" -> "2a'", "1.5" -> "2.5",
//   "01a" -> "02a", "009a" -> "010a", "010a" -1 -> "009a", "10a" -1 -> "9a",
//   "A1a" -> "A2a", "A_1a" -> "A_2a", "Cut02_3a" -> "Cut02_4a",
//   "Cut02_1" -> "Cut02_2", "3a_rough" -> "4a_rough", "1-a" -> "2-a",
//   "1a-1" -> "2a-1", "1a_2" -> "2a_2", "1a.1" -> "2a.1", "A.1a" -> "A.2a",
//   "BG" / "Rough" -> unchanged.
// ============================================================================
struct CelNameShiftResult {
    bool         shifted = false;
    long long    old_num = 0;
    long long    new_num = 0;
    bool         clamped = false;
    std::wstring result;
};

inline long long parse_cel_shift_min_floor(const std::wstring& raw) noexcept {
    const std::wstring t = lower_w(trim_w(raw));
    if (t.empty()) return 0;
    if (t == L"none" || t == L"any" || t == L"off" || t == L"unbounded") return INT64_MIN;
    double v = 0.0;
    if (parse_num(t, v)) return static_cast<long long>(std::llround(v));
    return 0;
}

inline CelNameShiftResult shift_cel_name_ex(
    const std::wstring& name,
    long long           delta,
    long long           min_num = 0
) {
    CelNameShiftResult res{};
    res.result = name;
    if (name.empty()) return res;

    auto is_ascii_digit = [](wchar_t c) noexcept -> bool {
        return c >= L'0' && c <= L'9';
    };
    auto is_sep = [&](size_t i) noexcept -> bool {
        const wchar_t c = name[i];
        if (c == L'_' || c == L'-' || c == L'/' || std::iswspace(c)) return true;
        if (c == L'.') {
            // Keep decimal in-between guides like "1.5" or "12.5a" as a single token!
            const bool prev_d = (i > 0 && is_ascii_digit(name[i - 1]));
            const bool next_d = (i + 1 < name.size() && is_ascii_digit(name[i + 1]));
            return !(prev_d && next_d);
        }
        return false;
    };

    struct TokSpan {
        size_t start = 0;
        size_t end   = 0;
        size_t d0    = std::wstring::npos;
        size_t d1    = std::wstring::npos;
        bool   all_digits              = false;
        bool   starts_digits_then_text = false;
    };
    std::vector<TokSpan> toks;
    size_t i = 0;
    while (i < name.size()) {
        while (i < name.size() && is_sep(i)) ++i;
        if (i >= name.size()) break;
        TokSpan t{};
        t.start = i;
        while (i < name.size() && !is_sep(i)) ++i;
        t.end = i;
        for (size_t k = t.start; k < t.end; ++k) {
            if (is_ascii_digit(name[k])) {
                t.d0 = k;
                size_t e = k;
                while (e < t.end && is_ascii_digit(name[e])) ++e;
                t.d1 = e;
                break;
            }
        }
        if (t.d0 != std::wstring::npos) {
            t.all_digits = (t.d0 == t.start && t.d1 == t.end);
            t.starts_digits_then_text = (t.d0 == t.start && t.d1 < t.end &&
                                         (std::iswalpha(name[t.d1]) != 0 || name[t.d1] == L'\''));
        }
        toks.push_back(t);
    }

    int pick = -1;
    for (int idx = static_cast<int>(toks.size()) - 1; idx >= 0; --idx) {
        if (toks[static_cast<size_t>(idx)].d0 != std::wstring::npos) {
            pick = idx;
            break;
        }
    }
    if (pick < 0) return res;

    // Sub-inbetween separator forms like "1a-1", "1a_2", "1a.1":
    // if the trailing numeric token is pure digits and immediately follows a "<digits><guide>" token,
    // shift the cel number in the "<digits><guide>" token ("1a-1" + 1 -> "2a-1")!
    if (toks[static_cast<size_t>(pick)].all_digits && pick > 0 &&
        toks[static_cast<size_t>(pick - 1)].starts_digits_then_text) {
        pick -= 1;
    }

    const TokSpan& chosen = toks[static_cast<size_t>(pick)];
    const size_t dlen = chosen.d1 - chosen.d0;
    if (dlen == 0 || dlen > 15) return res; // guard against overflow on giant IDs

    long long val = 0;
    for (size_t k = chosen.d0; k < chosen.d1; ++k) {
        val = val * 10 + static_cast<long long>(name[k] - L'0');
    }
    res.old_num = val;
    long long next_val = val + delta;
    if (min_num != INT64_MIN && next_val < min_num) {
        next_val = min_num;
        res.clamped = true;
    }
    res.new_num = next_val;
    res.shifted = true;

    const bool neg = (next_val < 0);
    const unsigned long long abs_v = neg
        ? static_cast<unsigned long long>(-(next_val + 1)) + 1ULL
        : static_cast<unsigned long long>(next_val);
    std::wstring num_s = std::to_wstring(abs_v);
    const bool had_leading_zero = (dlen >= 2 && name[chosen.d0] == L'0');
    if (had_leading_zero) {
        while (num_s.size() < dlen) num_s.insert(num_s.begin(), L'0');
    }
    if (neg) num_s.insert(num_s.begin(), L'-');

    res.result = name.substr(0, chosen.d0) + num_s + name.substr(chosen.d1);
    return res;
}

inline std::wstring shift_cel_name(const std::wstring& name, long long delta, long long min_num = 0) {
    return shift_cel_name_ex(name, delta, min_num).result;
}

struct BatchCelShiftEntry {
    std::wstring old_name;
    std::wstring new_name;
    bool         shifted   = false;
    bool         underflow = false;
};

struct BatchCelShiftPlan {
    bool                                               ok = true;
    std::wstring                                       error;
    std::vector<BatchCelShiftEntry>                    entries;
    std::vector<std::pair<std::wstring, std::wstring>> timeline_map;
};

inline BatchCelShiftPlan plan_batch_cel_shift(
    const std::vector<std::wstring>& target_old_names,
    const std::vector<std::wstring>& unselected_sibling_names,
    long long                        delta,
    long long                        min_num = 0
) {
    BatchCelShiftPlan plan{};
    plan.entries.reserve(target_old_names.size());

    std::unordered_map<std::wstring, int> old_counts;
    std::unordered_map<std::wstring, int> new_counts;
    std::unordered_map<std::wstring, int> unsel_counts;
    for (const auto& s : unselected_sibling_names) ++unsel_counts[s];

    for (const auto& old_n : target_old_names) {
        const CelNameShiftResult sr = shift_cel_name_ex(old_n, delta, min_num);
        BatchCelShiftEntry e{};
        e.old_name  = old_n;
        e.new_name  = sr.result;
        e.shifted   = sr.shifted && (sr.result != old_n);
        e.underflow = sr.shifted && sr.clamped;
        if (e.underflow) {
            plan.ok = false;
            if (plan.error.empty()) {
                plan.error = L"Cannot shift by " + std::wstring(delta > 0 ? L"+" : L"") + std::to_wstring(delta) +
                             L": cel \"" + old_n + L"\" would drop below " + std::to_wstring(min_num);
            }
        }
        ++old_counts[old_n];
        if (e.shifted) ++new_counts[e.new_name];
        plan.entries.push_back(std::move(e));
    }
    if (!plan.ok) return plan;

    // Build simultaneous Timeline cel-spec rename map (old_name -> new_name) for Animation Folders:
    // Include every shifted cel whose old_name is unique (not shared by another cel or unselected sibling)
    // and whose new_name is unique in the batch and not already held by an unselected sibling!
    for (const auto& e : plan.entries) {
        if (!e.shifted) continue;
        if (old_counts[e.old_name] != 1) continue;
        if (new_counts[e.new_name] != 1) continue;
        if (unsel_counts.find(e.old_name) != unsel_counts.end()) continue;
        if (unsel_counts.find(e.new_name) != unsel_counts.end()) continue;
        plan.timeline_map.emplace_back(e.old_name, e.new_name);
    }
    return plan;
}

// Pure, unit-testable Timeline frame-to-cel resolver (v3.7.31):
// Maps sorted/unsorted selected 0-based Timeline frame numbers against a track's
// ImageCelName keyframes (frame -> cel_name, where empty cel_name "" is an empty-cel cut).
// Uses floor-keyframe lookup (latest keyframe with kf.frame <= sel_frame) so BOTH exact
// keyframe clicks AND mid-hold frame-range drags resolve cleanly to the displayed cels,
// deduplicated in chronological first-seen order!
struct CelKeyframeSample {
    int32_t      frame = 0;
    std::wstring cel_name;
};

inline std::vector<std::wstring> resolve_cels_for_selected_frames(
    const std::vector<CelKeyframeSample>& keyframes,
    const std::vector<int32_t>&           selected_frames
) {
    std::vector<std::wstring> out;
    if (keyframes.empty() || selected_frames.empty()) return out;

    std::vector<CelKeyframeSample> sorted = keyframes;
    std::stable_sort(sorted.begin(), sorted.end(), [](const CelKeyframeSample& a, const CelKeyframeSample& b) {
        return a.frame < b.frame;
    });

    std::vector<int32_t> sorted_f = selected_frames;
    std::sort(sorted_f.begin(), sorted_f.end());

    std::unordered_map<std::wstring, bool> seen;
    for (int32_t f : sorted_f) {
        auto it = std::upper_bound(
            sorted.begin(), sorted.end(), f,
            [](int32_t val, const CelKeyframeSample& kf) { return val < kf.frame; }
        );
        if (it == sorted.begin()) continue; // frame is before first cel specification
        --it;
        if (it->cel_name.empty()) continue; // empty cel cut ("") -> no layer
        if (seen.emplace(it->cel_name, true).second) {
            out.push_back(it->cel_name);
        }
    }
    return out;
}

enum class CelSelectionSource : uint8_t {
    LayerPalette      = 0,
    TimelineRange     = 1,
    TimelineKeyframes = 2,
};

// Pure precedence policy between Timeline cel multi-selection and Layer Palette selection:
// - 2+ distinct Timeline cels ALWAYS win (covers Timeline drag/Shift/Ctrl cel multi-select when
//   CSP's stock Layer Palette still only highlights 1 active layer!).
// - 2+ Layer Palette layers win when Timeline has 0 or 1 cel selected.
// - A multi-frame Timeline range (tl_raw_sel_count >= 2) spanning 1 held cel uses that Timeline cel.
inline CelSelectionSource choose_cel_selection_source(
    size_t tl_cel_count,
    size_t tl_raw_sel_count,
    size_t lp_layer_count,
    bool   tl_is_range
) noexcept {
    const CelSelectionSource tl_src = tl_is_range
        ? CelSelectionSource::TimelineRange
        : CelSelectionSource::TimelineKeyframes;
    if (tl_cel_count >= 2) return tl_src;
    if (lp_layer_count >= 2) return CelSelectionSource::LayerPalette;
    if (tl_cel_count == 1 && (tl_raw_sel_count >= 2 || lp_layer_count == 0)) return tl_src;
    return CelSelectionSource::LayerPalette;
}

// Pure, unit-testable Timeline <-> Layer Selection Parity state machine (v3.7.32):
// - Syncs Layer Palette whenever Timeline multi-selection changes (SyncMulti) and opens a short
//   post-change reconcile window (default 350ms) so any deferred CSP SetCurrentLayer(clear_others=1)
//   fired at drag-end cannot wipe our mirrored multi-selection back to 1 layer (ReconcileMulti).
// - Any new pointer-down clears reconcile_until_ms = 0 so manual Layer Palette clicks are NEVER fought!
struct TimelineParityState {
    uint64_t last_fp            = 0;
    uint64_t reconcile_until_ms = 0;
    bool     prev_had_multi     = false;
    bool     has_baseline       = false;
};

enum class TimelineParityAction : uint8_t {
    Noop             = 0,
    SyncMulti        = 1,
    ReconcileMulti   = 2,
    CollapseToSingle = 3,
    ResetPrevMulti   = 4,
};

inline void timeline_parity_on_pointer_down(TimelineParityState& st) noexcept {
    st.reconcile_until_ms = 0;
}

inline TimelineParityAction evaluate_timeline_parity_step(
    TimelineParityState& st,
    uint64_t             tl_fp,
    size_t               tl_count,
    uint64_t             now_ms,
    uint64_t             reconcile_window_ms = 350ULL
) noexcept {
    const bool fp_changed = (!st.has_baseline || tl_fp != st.last_fp);
    if (!fp_changed) {
        if (tl_count >= 2 && st.reconcile_until_ms != 0 && now_ms <= st.reconcile_until_ms) {
            return TimelineParityAction::ReconcileMulti;
        }
        return TimelineParityAction::Noop;
    }
    st.has_baseline = true;
    st.last_fp      = tl_fp;
    if (tl_count >= 2) {
        st.prev_had_multi     = true;
        st.reconcile_until_ms = now_ms + reconcile_window_ms;
        return TimelineParityAction::SyncMulti;
    }
    st.reconcile_until_ms = 0;
    if (tl_count == 1 && st.prev_had_multi) {
        st.prev_had_multi = false;
        return TimelineParityAction::CollapseToSingle;
    }
    if (st.prev_had_multi) {
        st.prev_had_multi = false;
        return TimelineParityAction::ResetPrevMulti;
    }
    return TimelineParityAction::Noop;
}

inline std::wstring eval_expr(const std::wstring& raw, const EvalContext& ctx) {
    std::wstring s = trim_w(raw);
    if (s.empty()) return L"";

    if (s.size() >= 2 && s.front() == L'"' && s.back() == L'"') {
        bool only_outer = true;
        for (size_t i = 1; i + 1 < s.size(); ++i) {
            if (s[i] == L'"' && s[i - 1] != L'\\') { only_outer = false; break; }
        }
        if (only_outer) return interpolate_vars(s.substr(1, s.size() - 2), ctx);
    }

    const size_t lp = s.find(L'(');
    if (lp != std::wstring::npos && s.back() == L')') {
        bool is_ident = (lp > 0);
        for (size_t i = 0; i < lp; ++i) {
            if (!std::iswalnum(s[i]) && s[i] != L'_') { is_ident = false; break; }
        }
        if (is_ident) {
            const std::wstring fn = lower_w(s.substr(0, lp));
            auto raw_args = split_args(s.substr(lp + 1, s.size() - lp - 2));
            std::vector<std::wstring> vals;
            vals.reserve(raw_args.size());
            for (const auto& a : raw_args) vals.push_back(eval_expr(a, ctx));

            if (fn == L"lower" && vals.size() >= 1) return lower_w(vals[0]);
            if (fn == L"upper" && vals.size() >= 1) return upper_w(vals[0]);
            if (fn == L"trim"  && vals.size() >= 1) return trim_w(vals[0]);
            if (fn == L"len"   && vals.size() >= 1) return std::to_wstring(vals[0].size());
            if (fn == L"replace" && vals.size() >= 3) {
                std::wstring res = vals[0];
                if (!vals[1].empty()) {
                    size_t p = 0;
                    while ((p = res.find(vals[1], p)) != std::wstring::npos) {
                        res.replace(p, vals[1].size(), vals[2]);
                        p += vals[2].size();
                    }
                }
                return res;
            }
            if (fn == L"pad" && vals.size() >= 2) {
                double w = 0;
                parse_num(vals[1], w);
                const size_t width = (w > 0 && w <= 16) ? static_cast<size_t>(w) : 2;
                std::wstring res = vals[0];
                while (res.size() < width) res.insert(res.begin(), L'0');
                return res;
            }
            if (fn == L"regex_replace" && vals.size() >= 3) {
                try {
                    std::wregex rx(vals[1], std::regex_constants::icase);
                    return std::regex_replace(vals[0], rx, vals[2]);
                } catch (...) {
                    return vals[0];
                }
            }
            if ((fn == L"shift_cel_name" || fn == L"cel_shift") && vals.size() >= 2) {
                double d = 0.0;
                if (!parse_num(vals[1], d)) return vals[0];
                const long long min_n = (vals.size() >= 3) ? parse_cel_shift_min_floor(vals[2]) : 0;
                return shift_cel_name(vals[0], static_cast<long long>(std::llround(d)), min_n);
            }
        }
    }

    auto find_top_op = [&](const wchar_t* ops) -> size_t {
        bool in_q = false;
        int depth = 0;
        for (size_t i = s.size(); i > 0; ) {
            --i;
            wchar_t c = s[i];
            if (c == L'"' && (i == 0 || s[i - 1] != L'\\')) in_q = !in_q;
            else if (!in_q && c == L')') ++depth;
            else if (!in_q && c == L'(') { if (depth > 0) --depth; }
            else if (!in_q && depth == 0 && i > 0 && std::wcschr(ops, c) != nullptr) {
                if (c == L'-') {
                    if (!std::iswspace(s[i - 1])) continue;
                    size_t p = i;
                    while (p > 0 && std::iswspace(s[p - 1])) --p;
                    if (p == 0 || std::wcschr(L"+-*/%(", s[p - 1]) != nullptr) continue; // unary minus
                }
                return i;
            }
        }
        return std::wstring::npos;
    };

    size_t op_pos = find_top_op(L"+-");
    if (op_pos == std::wstring::npos) op_pos = find_top_op(L"*/%");
    if (op_pos != std::wstring::npos) {
        const wchar_t op = s[op_pos];
        const std::wstring L = eval_expr(s.substr(0, op_pos), ctx);
        const std::wstring R = eval_expr(s.substr(op_pos + 1), ctx);
        double a = 0, b = 0;
        if (parse_num(L, a) && parse_num(R, b)) {
            if (op == L'+') return format_num(a + b);
            if (op == L'-') return format_num(a - b);
            if (op == L'*') return format_num(a * b);
            if (op == L'/' && std::fabs(b) > 1e-12) return format_num(a / b);
            if (op == L'%') {
                if (!(std::fabs(a) < 9e18 && std::fabs(b) < 9e18)) return L"0";
                const long long ai = static_cast<long long>(a);
                const long long bi = static_cast<long long>(b);
                if (bi == 0 || bi == -1) return L"0";
                return std::to_wstring(ai % bi);
            }
        }
        if (op == L'+') return L + R;
    }

    if (s[0] == L'$') return ctx.lookup(s);
    if (ctx.vars.find(s) != ctx.vars.end() || ctx.vars.find(lower_w(s)) != ctx.vars.end()) {
        return ctx.lookup(s);
    }
    return interpolate_vars(s, ctx);
}

inline bool eval_condition(
    const std::wstring& lhs_expr,
    const std::wstring& op_raw,
    const std::wstring& rhs_expr,
    const EvalContext&  ctx,
    bool                exact_case = false
) {
    const std::wstring op = lower_w(trim_w(op_raw));
    const std::wstring lhs_k = lower_w(trim_w(lhs_expr));

    // Special owner-requested subject: match EITHER the layer name OR its parent folder name!
    if (lhs_k == L"layer.name_or_parent" || lhs_k == L"$layer.name_or_parent") {
        const std::wstring R = eval_expr(rhs_expr, ctx);
        const std::wstring ln = ctx.lookup(L"layer.name");
        const std::wstring pn = ctx.lookup(L"layer.parent_name");
        if (op == L"not_contains" || op == L"not_equals" || op == L"!=") {
            return match_layer_name(ln, op, R, exact_case) && match_layer_name(pn, op, R, exact_case);
        }
        return match_layer_name(ln, op, R, exact_case) || (!pn.empty() && match_layer_name(pn, op, R, exact_case));
    }

    // Key State ergonomic aliases ("tap", "hold_release", "long_hold") in addition to exact state names!
    if (lhs_k == L"key.state" || lhs_k == L"$key.state") {
        const std::wstring st_l = lower_w(ctx.lookup(L"key.state"));
        const std::wstring Rl   = lower_w(trim_w(eval_expr(rhs_expr, ctx)));
        auto matches_state_token = [&](const std::wstring& tok) -> bool {
            const std::wstring t = lower_w(trim_w(tok));
            if (t.empty()) return false;
            if (t == st_l) return true;
            if (t == L"tap" || t == L"short_press") {
                return st_l == L"up" && lower_w(ctx.lookup(L"key.was_tap")) == L"true";
            }
            if (t == L"hold_release" || t == L"held_up") {
                return st_l == L"up" && lower_w(ctx.lookup(L"key.is_held")) == L"true";
            }
            if (t == L"long_hold") {
                double ms = 0.0;
                return (st_l == L"hold" || st_l == L"up") && parse_num(ctx.lookup(L"key.hold_ms"), ms) && ms >= 650.0;
            }
            return false;
        };
        if (op == L"equals" || op == L"==" || op == L"=") return matches_state_token(Rl);
        if (op == L"not_equals" || op == L"!=")           return !matches_state_token(Rl);
        if (op == L"any_of" || op == L"matches_any_of") {
            size_t p = 0;
            while (p <= Rl.size()) {
                size_t cm = Rl.find(L',', p);
                const std::wstring tok = (cm == std::wstring::npos) ? Rl.substr(p) : Rl.substr(p, cm - p);
                if (matches_state_token(tok)) return true;
                if (cm == std::wstring::npos) break;
                p = cm + 1;
            }
            return false;
        }
    }

    // Offline/context-driven key.is_down check (live runtime overrides with GetAsyncKeyState in eval_condition_live!)
    if (lhs_k == L"key.is_down" || lhs_k == L"$key.is_down") {
        const std::wstring held = lower_w(ctx.lookup(L"key.held_keys"));
        // Use interpolate_vars(unquote_w(...)) instead of eval_expr so "Ctrl+E" / "Num+" isn't split by '+' concat!
        const std::wstring Rraw = interpolate_vars(unquote_w(rhs_expr), ctx);
        auto token_in_held = [&](const std::wstring& tok) -> bool {
            const std::wstring t = lower_w(trim_w(tok));
            if (t.empty()) return false;
            // Support combo syntax like "Ctrl+E": every part must be held
            size_t pp = 0;
            bool any_part = false;
            while (pp <= t.size()) {
                size_t pl = t.find(L'+', pp);
                const std::wstring part = trim_w(pl == std::wstring::npos ? t.substr(pp) : t.substr(pp, pl - pp));
                if (!part.empty()) {
                    any_part = true;
                    const std::wstring canonical = lower_w(vk_to_key_name(key_name_to_vk(part)));
                    const std::wstring needle = canonical.empty() ? part : canonical;
                    bool found = false;
                    size_t hp = 0;
                    while (hp <= held.size()) {
                        size_t hc = held.find(L',', hp);
                        const std::wstring htok = trim_w(hc == std::wstring::npos ? held.substr(hp) : held.substr(hp, hc - hp));
                        if (htok == needle || htok == part) { found = true; break; }
                        if (hc == std::wstring::npos) break;
                        hp = hc + 1;
                    }
                    if (!found) return false;
                }
                if (pl == std::wstring::npos) break;
                pp = pl + 1;
            }
            return any_part;
        };
        if (op == L"any_of" || op == L"matches_any_of") {
            size_t p = 0;
            while (p <= Rraw.size()) {
                size_t cm = Rraw.find(L',', p);
                const std::wstring tok = (cm == std::wstring::npos) ? Rraw.substr(p) : Rraw.substr(p, cm - p);
                if (token_in_held(tok)) return true;
                if (cm == std::wstring::npos) break;
                p = cm + 1;
            }
            return false;
        }
        const bool down = token_in_held(Rraw);
        if (op == L"not_equals" || op == L"!=" || op == L"not_contains" || op == L"!~" || op == L"is_false") {
            return !down;
        }
        return down;
    }

    const std::wstring L  = eval_expr(lhs_expr, ctx);
    // Preserve literal '+'/'-'/'*'/'/' inside key combos and key names (e.g. "Ctrl+E", "Num+", "-")!
    const bool is_key_literal_lhs =
        (lhs_k == L"key.combo" || lhs_k == L"$key.combo" ||
         lhs_k == L"key.name"  || lhs_k == L"$key.name"  ||
         lhs_k == L"key.held_keys" || lhs_k == L"$key.held_keys");
    const std::wstring R  = is_key_literal_lhs ? interpolate_vars(unquote_w(rhs_expr), ctx) : eval_expr(rhs_expr, ctx);
    const std::wstring Ll = lower_w(L);

    if (op.empty() || op == L"is_true")   return (!Ll.empty() && Ll != L"0" && Ll != L"false");
    if (op == L"is_false")                return (Ll.empty() || Ll == L"0" || Ll == L"false");

    if (op == L"contains" || op == L"~" || op == L"not_contains" || op == L"!~" ||
        op == L"starts_with" || op == L"ends_with" || op == L"equals" || op == L"==" || op == L"=" ||
        op == L"not_equals" || op == L"!=" || op == L"any_of" || op == L"matches_any_of" ||
        op == L"wildcard" || op == L"matches_wildcard" || op == L"regex" || op == L"~=") {
        return match_layer_name(L, op, R, exact_case);
    }

    double a = 0, b = 0;
    if (parse_num(L, a) && parse_num(R, b)) {
        if (op == L">")  return a > b;
        if (op == L">=") return a >= b;
        if (op == L"<")  return a < b;
        if (op == L"<=") return a <= b;
    }
    return false;
}

// ============================================================================
// C-Block Nesting Helpers ("Wrap in If" ABOVE step + "+ Otherwise")
// ============================================================================
inline bool is_else_branch_kind(ActionBlockKind k) noexcept {
    return k == ActionBlockKind::Else || k == ActionBlockKind::ElseIf;
}

inline bool is_if_head_kind(ActionBlockKind k) noexcept {
    return k == ActionBlockKind::If || k == ActionBlockKind::ElseIf;
}

inline bool is_cond_header_kind(ActionBlockKind k) noexcept {
    return k == ActionBlockKind::If || k == ActionBlockKind::ElseIf || k == ActionBlockKind::While;
}

inline bool is_cond_combiner_kind(ActionBlockKind k) noexcept {
    return k == ActionBlockKind::CondAnd    || k == ActionBlockKind::CondOr     ||
           k == ActionBlockKind::CondXor    || k == ActionBlockKind::CondAndNot ||
           k == ActionBlockKind::CondNand   || k == ActionBlockKind::CondNor;
}

inline bool is_any_cond_kind(ActionBlockKind k) noexcept {
    return is_cond_header_kind(k) || is_cond_combiner_kind(k);
}

inline bool combine_bool_op(ActionBlockKind k, bool acc, bool cur) noexcept {
    switch (k) {
        case ActionBlockKind::CondAnd:    return acc && cur;
        case ActionBlockKind::CondOr:     return acc || cur;
        case ActionBlockKind::CondXor:    return acc != cur;
        case ActionBlockKind::CondAndNot: return acc && !cur;
        case ActionBlockKind::CondNand:   return !(acc && cur);
        case ActionBlockKind::CondNor:    return !(acc || cur);
        default:                          return acc && cur;
    }
}

inline size_t find_cond_chain_end(const std::vector<ActionBlock>& blocks, size_t start_idx, size_t limit) noexcept {
    if (start_idx >= limit) return start_idx;
    if (!is_cond_header_kind(blocks[start_idx].kind)) return start_idx + 1;
    const int base = blocks[start_idx].indent;
    size_t j = start_idx + 1;
    while (j < limit && blocks[j].indent == base && is_cond_combiner_kind(blocks[j].kind)) ++j;
    return j;
}

inline bool is_loop_or_group_kind(ActionBlockKind k) noexcept {
    return k == ActionBlockKind::ForEachLayer || k == ActionBlockKind::ForEachCel ||
           k == ActionBlockKind::RepeatN      || k == ActionBlockKind::While ||
           k == ActionBlockKind::UndoGroup;
}

inline size_t find_subtree_end(const std::vector<ActionBlock>& blocks, size_t idx) noexcept {
    if (idx >= blocks.size()) return idx;
    if (!get_block_meta(blocks[idx].kind).is_container) return idx + 1;
    const int base = blocks[idx].indent;
    size_t j = is_cond_header_kind(blocks[idx].kind) ? find_cond_chain_end(blocks, idx, blocks.size()) : (idx + 1);
    while (j < blocks.size() && blocks[j].indent > base) ++j;
    return j;
}

// Compute structurally valid [out_min, out_max] and auto-detected out_default indent when
// placing a block of `kind` (with optional subtree depth `max_extra_depth`) at `insert_slot`.
inline void compute_allowed_indent_range(
    const std::vector<ActionBlock>& blocks,
    size_t                          insert_slot,
    ActionBlockKind                 kind,
    int&                            out_min,
    int&                            out_max,
    int&                            out_default,
    int                             max_extra_depth = 0
) {
    const int cap = std::max(0, 6 - std::clamp(max_extra_depth, 0, 6));
    if (insert_slot > blocks.size()) insert_slot = blocks.size();

    struct Frame { int indent; ActionBlockKind kind; };
    std::vector<Frame> stack;
    for (size_t i = 0; i < insert_slot; ++i) {
        const int ind = std::clamp(blocks[i].indent, 0, 6);
        while (!stack.empty() && stack.back().indent >= ind) {
            if (is_cond_combiner_kind(blocks[i].kind) && stack.back().indent == ind && is_cond_header_kind(stack.back().kind)) {
                break;
            }
            stack.pop_back();
        }
        if (get_block_meta(blocks[i].kind).is_container) {
            stack.push_back(Frame{ ind, blocks[i].kind });
        }
    }

    // Condition combiners (AND/OR/XOR/AND NOT/NAND/NOR) snap directly onto their owning If / ElseIf / While header!
    if (is_cond_combiner_kind(kind)) {
        if (insert_slot > 0 && is_any_cond_kind(blocks[insert_slot - 1].kind)) {
            const int ci = std::clamp(blocks[insert_slot - 1].indent, 0, cap);
            out_min = out_max = out_default = ci;
            return;
        }
        int first_c = -1, last_c = -1;
        for (const auto& f : stack) {
            if (is_cond_header_kind(f.kind) && f.indent <= cap) {
                if (first_c < 0) first_c = f.indent;
                last_c = f.indent;
            }
        }
        if (first_c >= 0) {
            out_min     = first_c;
            out_max     = last_c;
            out_default = last_c;
            return;
        }
    }

    // Else / ElseIf auto-aligns to a matching open If / ElseIf on the container stack!
    if (is_else_branch_kind(kind)) {
        int first_if = -1, last_if = -1;
        for (const auto& f : stack) {
            if (is_if_head_kind(f.kind) && f.indent <= cap) {
                if (first_if < 0) first_if = f.indent;
                last_if = f.indent;
            }
        }
        if (first_if >= 0) {
            out_min     = first_if;
            out_max     = last_if;
            out_default = last_if;
            return;
        }
    }

    const int max_indent = stack.empty() ? 0 : std::min(cap, stack.back().indent + 1);
    int min_indent = 0;
    if (insert_slot < blocks.size() && blocks[insert_slot].indent > 0) {
        const int next_ind = std::clamp(blocks[insert_slot].indent, 0, 6);
        if (get_block_meta(kind).is_container) {
            min_indent = std::max(0, next_ind - 1);
        } else {
            min_indent = next_ind;
        }
    }
    min_indent = std::clamp(min_indent, 0, max_indent);

    int def_indent = 0;
    if (insert_slot > 0) {
        const auto& prev = blocks[insert_slot - 1];
        if (get_block_meta(prev.kind).is_container || is_cond_combiner_kind(prev.kind)) {
            def_indent = std::min(max_indent, prev.indent + 1);
        } else {
            def_indent = std::clamp(prev.indent, min_indent, max_indent);
        }
    }
    out_min     = min_indent;
    out_max     = max_indent;
    out_default = std::clamp(def_indent, min_indent, max_indent);
}

// Find the enclosing container index whose body owns `target_indent` at `insert_slot` (-1 if top-level).
inline int find_enclosing_container_at(
    const std::vector<ActionBlock>& blocks,
    size_t                          insert_slot,
    int                             target_indent
) {
    if (target_indent <= 0) return -1;
    if (insert_slot > blocks.size()) insert_slot = blocks.size();
    struct Frame { int indent; int idx; };
    std::vector<Frame> stack;
    for (size_t i = 0; i < insert_slot; ++i) {
        const int ind = std::clamp(blocks[i].indent, 0, 6);
        while (!stack.empty() && stack.back().indent >= ind) {
            if (is_cond_combiner_kind(blocks[i].kind) && stack.back().indent == ind &&
                is_cond_header_kind(blocks[static_cast<size_t>(stack.back().idx)].kind)) {
                break;
            }
            stack.pop_back();
        }
        if (get_block_meta(blocks[i].kind).is_container) {
            stack.push_back(Frame{ ind, static_cast<int>(i) });
        }
    }
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        if (it->indent == target_indent - 1) return it->idx;
    }
    return -1;
}

// Structural sanitizer: clamps out-of-range & impossible orphan indents after edits/deletes.
inline void sanitize_block_nesting(std::vector<ActionBlock>& blocks) {
    struct Frame { int indent; ActionBlockKind kind; };
    std::vector<Frame> stack;
    for (size_t i = 0; i < blocks.size(); ++i) {
        const int max_valid = stack.empty() ? 0 : std::min(6, stack.back().indent + 1);
        blocks[i].indent = std::clamp(blocks[i].indent, 0, max_valid);
        while (!stack.empty() && stack.back().indent >= blocks[i].indent) {
            if (is_cond_combiner_kind(blocks[i].kind) &&
                stack.back().indent == blocks[i].indent &&
                is_cond_header_kind(stack.back().kind)) {
                break;
            }
            stack.pop_back();
        }
        if (get_block_meta(blocks[i].kind).is_container) {
            stack.push_back(Frame{ blocks[i].indent, blocks[i].kind });
        }
    }
}

// Auto-detects nesting for flat/unindented blocks & mis-indented Else/ElseIf while preserving
// any already-explicitly-nested containers untouched!
inline void auto_detect_block_nesting(std::vector<ActionBlock>& blocks) {
    if (blocks.empty()) return;
    sanitize_block_nesting(blocks);

    // Pass 1: Snap any mis-indented Else / ElseIf / Condition Combiner back to its enclosing header!
    for (size_t i = 0; i < blocks.size(); ++i) {
        const bool is_eb = is_else_branch_kind(blocks[i].kind);
        const bool is_cc = is_cond_combiner_kind(blocks[i].kind);
        if (!is_eb && !is_cc) continue;
        struct Frame { int indent; ActionBlockKind kind; };
        std::vector<Frame> stack;
        for (size_t k = 0; k < i; ++k) {
            while (!stack.empty() && stack.back().indent >= blocks[k].indent) {
                if (is_cond_combiner_kind(blocks[k].kind) &&
                    stack.back().indent == blocks[k].indent &&
                    is_cond_header_kind(stack.back().kind)) {
                    break;
                }
                stack.pop_back();
            }
            if (get_block_meta(blocks[k].kind).is_container) {
                stack.push_back(Frame{ blocks[k].indent, blocks[k].kind });
            }
        }
        bool exact_match = false;
        int  best_if     = -1;
        for (const auto& f : stack) {
            const bool match_head = is_cc ? is_cond_header_kind(f.kind) : is_if_head_kind(f.kind);
            if (match_head) {
                if (f.indent == blocks[i].indent) exact_match = true;
                if (f.indent < blocks[i].indent)  best_if = f.indent;
            }
        }
        if (!exact_match && best_if >= 0) {
            const int delta = best_if - blocks[i].indent;
            const size_t sub_end = find_subtree_end(blocks, i);
            for (size_t k = i; k < sub_end; ++k) {
                blocks[k].indent = std::clamp(blocks[k].indent + delta, 0, 6);
            }
        }
    }

    // Pass 2: Auto-nest unindented body steps immediately following an EMPTY container!
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (!get_block_meta(blocks[i].kind).is_container) continue;
        const int d = blocks[i].indent;
        const size_t first_body = is_cond_header_kind(blocks[i].kind) ? find_cond_chain_end(blocks, i, blocks.size()) : (i + 1);
        if (d >= 6 || first_body >= blocks.size()) continue;
        // Container ALREADY has explicitly nested children -> preserve user's layout untouched!
        if (blocks[first_body].indent > d) continue;
        if (blocks[first_body].indent < d) continue;
        if (is_else_branch_kind(blocks[first_body].kind)) continue;

        if (is_loop_or_group_kind(blocks[i].kind)) {
            // Empty Loop / UndoGroup adopts following flat statements & If-chains up to the
            // next sibling Loop/UndoGroup at the same indent (or an outer indent < d).
            size_t j = first_body;
            while (j < blocks.size()) {
                if (blocks[j].indent < d) break;
                if (blocks[j].indent == d && is_loop_or_group_kind(blocks[j].kind)) break;
                ++j;
            }
            if (j > first_body) {
                for (size_t k = first_body; k < j; ++k) {
                    blocks[k].indent = std::min(6, blocks[k].indent + 1);
                }
            }
        } else {
            // Empty If / ElseIf / Else adopts consecutive flat non-container action steps right
            // below it, stopping at the next If/ElseIf/Else/Loop/UndoGroup/combiner or outer indent.
            size_t j = first_body;
            while (j < blocks.size() && blocks[j].indent == d &&
                   !get_block_meta(blocks[j].kind).is_container && !is_cond_combiner_kind(blocks[j].kind)) {
                ++j;
            }
            if (j > first_body) {
                for (size_t k = first_body; k < j; ++k) {
                    blocks[k].indent = std::min(6, blocks[k].indent + 1);
                }
            }
        }
    }

    sanitize_block_nesting(blocks);
}

// Insert a brand-new block (e.g. dragged from Palette) with auto-detected / drag-chosen nesting.
inline size_t insert_block_with_nesting(
    std::vector<ActionBlock>& blocks,
    size_t                    raw_drop_slot,
    ActionBlock               nb,
    int                       desired_indent,
    bool                      drop_into_container,
    size_t                    container_idx
) {
    size_t ins = std::min(raw_drop_slot, blocks.size());
    int    ind = desired_indent;
    if (drop_into_container && container_idx < blocks.size()) {
        if (is_cond_combiner_kind(nb.kind) && is_cond_header_kind(blocks[container_idx].kind)) {
            ins = find_cond_chain_end(blocks, container_idx, blocks.size());
            ind = blocks[container_idx].indent;
        } else if (is_cond_combiner_kind(nb.kind) && is_cond_combiner_kind(blocks[container_idx].kind)) {
            ins = container_idx + 1;
            ind = blocks[container_idx].indent;
        } else if (get_block_meta(blocks[container_idx].kind).is_container) {
            if (is_else_branch_kind(nb.kind) && is_if_head_kind(blocks[container_idx].kind)) {
                ins = find_subtree_end(blocks, container_idx);
                ind = blocks[container_idx].indent;
            } else {
                ins = is_cond_header_kind(blocks[container_idx].kind)
                    ? find_cond_chain_end(blocks, container_idx, blocks.size())
                    : (container_idx + 1);
                ind = std::min(6, blocks[container_idx].indent + 1);
            }
        }
    } else {
        int min_i = 0, max_i = 0, def_i = 0;
        compute_allowed_indent_range(blocks, ins, nb.kind, min_i, max_i, def_i, 0);
        ind = (desired_indent < 0) ? def_i : std::clamp(desired_indent, min_i, max_i);
    }
    nb.indent = std::clamp(ind, 0, 6);
    blocks.insert(blocks.begin() + static_cast<ptrdiff_t>(ins), std::move(nb));
    sanitize_block_nesting(blocks);
    return ins;
}

// Move an existing block (and its entire nested subtree if it is a container!) to a new slot
// and/or nesting depth, or directly into a target container. Returns the new index of the moved root.
inline size_t move_block_or_subtree(
    std::vector<ActionBlock>& blocks,
    size_t                    src_idx,
    size_t                    raw_drop_slot,
    int                       desired_indent,
    bool                      drop_into_container,
    size_t                    container_idx,
    bool*                     out_changed = nullptr
) {
    if (out_changed) *out_changed = false;
    if (src_idx >= blocks.size()) return src_idx;
    const size_t sub_end = find_subtree_end(blocks, src_idx);
    const size_t count   = sub_end - src_idx;
    if (count == 0) return src_idx;

    // Never allow dropping a container inside itself!
    if (drop_into_container && container_idx >= src_idx && container_idx < sub_end) {
        return src_idx;
    }

    const int orig_indent = blocks[src_idx].indent;
    int max_rel_depth = 0;
    for (size_t k = src_idx; k < sub_end; ++k) {
        max_rel_depth = std::max(max_rel_depth, blocks[k].indent - orig_indent);
    }

    std::vector<ActionBlock> moved(
        std::make_move_iterator(blocks.begin() + static_cast<ptrdiff_t>(src_idx)),
        std::make_move_iterator(blocks.begin() + static_cast<ptrdiff_t>(sub_end))
    );
    blocks.erase(blocks.begin() + static_cast<ptrdiff_t>(src_idx),
                 blocks.begin() + static_cast<ptrdiff_t>(sub_end));

    size_t adj_slot = src_idx;
    int    final_ind = orig_indent;

    if (drop_into_container) {
        const size_t adj_c = (container_idx > src_idx) ? (container_idx - count) : container_idx;
        if (adj_c < blocks.size() && is_cond_combiner_kind(moved[0].kind) && is_cond_header_kind(blocks[adj_c].kind)) {
            adj_slot  = find_cond_chain_end(blocks, adj_c, blocks.size());
            final_ind = std::clamp(blocks[adj_c].indent, 0, std::max(0, 6 - max_rel_depth));
        } else if (adj_c < blocks.size() && is_cond_combiner_kind(moved[0].kind) && is_cond_combiner_kind(blocks[adj_c].kind)) {
            adj_slot  = adj_c + 1;
            final_ind = std::clamp(blocks[adj_c].indent, 0, std::max(0, 6 - max_rel_depth));
        } else if (adj_c < blocks.size() && get_block_meta(blocks[adj_c].kind).is_container) {
            if (is_else_branch_kind(moved[0].kind) && is_if_head_kind(blocks[adj_c].kind)) {
                adj_slot  = find_subtree_end(blocks, adj_c);
                final_ind = std::clamp(blocks[adj_c].indent, 0, std::max(0, 6 - max_rel_depth));
            } else {
                adj_slot  = is_cond_header_kind(blocks[adj_c].kind)
                          ? find_cond_chain_end(blocks, adj_c, blocks.size())
                          : (adj_c + 1);
                final_ind = std::clamp(blocks[adj_c].indent + 1, 0, std::max(0, 6 - max_rel_depth));
            }
        } else {
            adj_slot = std::min(src_idx, blocks.size());
        }
    } else {
        if (raw_drop_slot >= src_idx && raw_drop_slot <= sub_end) {
            adj_slot = src_idx;
        } else if (raw_drop_slot > sub_end) {
            adj_slot = raw_drop_slot - count;
        } else {
            adj_slot = raw_drop_slot;
        }
        adj_slot = std::min(adj_slot, blocks.size());
        int min_i = 0, max_i = 0, def_i = 0;
        compute_allowed_indent_range(blocks, adj_slot, moved[0].kind, min_i, max_i, def_i, max_rel_depth);
        final_ind = (desired_indent < 0) ? def_i : std::clamp(desired_indent, min_i, max_i);
    }

    const int delta = final_ind - orig_indent;
    const bool changed = (adj_slot != src_idx) || (delta != 0);
    for (auto& b : moved) {
        b.indent = std::clamp(b.indent + delta, 0, 6);
    }
    blocks.insert(blocks.begin() + static_cast<ptrdiff_t>(adj_slot),
                  std::make_move_iterator(moved.begin()),
                  std::make_move_iterator(moved.end()));
    sanitize_block_nesting(blocks);
    if (out_changed) *out_changed = changed;
    return adj_slot;
}

// Adjusts a single block or container subtree indent by delta (-1 or +1) within valid bounds.
inline bool adjust_subtree_indent(std::vector<ActionBlock>& blocks, size_t idx, int delta) {
    if (idx >= blocks.size() || delta == 0) return false;
    const int cur = blocks[idx].indent;
    bool changed = false;
    move_block_or_subtree(blocks, idx, idx, cur + delta, false, 0, &changed);
    return changed;
}

// Owner-requested UX: inserts an `If` block ABOVE `idx` and nests the step (or entire container) inside it!
inline size_t wrap_step_in_if(
    std::vector<ActionBlock>& blocks,
    size_t                    idx,
    const std::wstring&       lhs = L"layer.name",
    const std::wstring&       op  = L"contains",
    const std::wstring&       rhs = L"Shadow"
) {
    if (idx >= blocks.size()) return idx;
    const int base_indent = blocks[idx].indent;
    const size_t sub_end  = find_subtree_end(blocks, idx);
    for (size_t k = idx; k < sub_end; ++k) {
        blocks[k].indent = std::min(6, blocks[k].indent + 1);
    }
    ActionBlock ifb{};
    ifb.kind   = ActionBlockKind::If;
    ifb.indent = base_indent;
    ifb.lhs    = lhs;
    ifb.op     = op;
    ifb.rhs    = rhs;
    blocks.insert(blocks.begin() + static_cast<ptrdiff_t>(idx), std::move(ifb));
    return idx;
}

// 1-click "+ Otherwise" branch attached cleanly after an If / ElseIf C-block (also works if clicked on an AND/OR/XOR clause!)
inline size_t add_otherwise_branch(std::vector<ActionBlock>& blocks, size_t if_idx) {
    if (if_idx >= blocks.size()) return if_idx;
    if (is_cond_combiner_kind(blocks[if_idx].kind)) {
        const int ci = blocks[if_idx].indent;
        while (if_idx > 0 && blocks[if_idx - 1].indent == ci && is_any_cond_kind(blocks[if_idx - 1].kind)) {
            --if_idx;
            if (is_if_head_kind(blocks[if_idx].kind)) break;
        }
    }
    if (blocks[if_idx].kind != ActionBlockKind::If && blocks[if_idx].kind != ActionBlockKind::ElseIf) return if_idx;
    const int base_indent = blocks[if_idx].indent;
    const size_t insert_at = find_subtree_end(blocks, if_idx);
    ActionBlock eb{};
    eb.kind   = ActionBlockKind::Else;
    eb.indent = base_indent;
    blocks.insert(blocks.begin() + static_cast<ptrdiff_t>(insert_at), std::move(eb));
    return insert_at;
}

// Generic Condition Criteria Catalog (Selected Tool, Tool Settings/Toggles, Layer States/Toggles, Layer Props, Canvas/Timeline)
struct ConditionCriterionDef {
    const wchar_t* category;
    const wchar_t* label;
    const wchar_t* subject;
    const wchar_t* default_op;
    const wchar_t* default_rhs;
    const wchar_t* hint;
    COLORREF       accent;
};

inline const ConditionCriterionDef* get_condition_criteria(int& out_count) noexcept {
    static constexpr ConditionCriterionDef kCriteria[] = {
        // Selected Tool
        { L"SELECTED TOOL", L"Selected Sub-Tool",     L"tool.name",               L"contains", L"Pen",      L"Checks the currently selected CSP sub-tool name (e.g. G-pen, LO Pen, Soft Eraser).", RGB(0xD8, 0x9B, 0x3C) },
        { L"SELECTED TOOL", L"Previous Sub-Tool",     L"tool.prev_name",          L"contains", L"Pen",      L"Checks the previously active CSP sub-tool name (tracked across manual & action switches).", RGB(0xD8, 0x9B, 0x3C) },
        { L"SELECTED TOOL", L"Selected Sub-Tool UUID",L"tool.uuid",               L"equals",   L"",         L"Checks the exact 32-hex UUID of the active CSP sub-tool (use Get UUID).",            RGB(0xD8, 0x9B, 0x3C) },
        { L"SELECTED TOOL", L"Tool Group",            L"tool.group",              L"equals",   L"Pen",      L"Checks the sub-tool group name containing the active sub-tool.",                     RGB(0xD8, 0x9B, 0x3C) },
        { L"SELECTED TOOL", L"Tool Category",         L"tool.category",           L"equals",   L"Pen",      L"Checks the top-level tool category (e.g. Pen, Eraser, Fill, Brush, Selection area).", RGB(0xD8, 0x9B, 0x3C) },
        // Tool Settings & Toggles
        { L"TOOL SETTINGS", L"Brush Size",            L"tool.brush_size",         L">",        L"10",       L"Checks the active sub-tool's Brush Size (numeric comparison: >, >=, <, <=, ==).",    RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Tool Opacity",          L"tool.opacity",            L"<",        L"100",      L"Checks the active sub-tool's Opacity slider (0-100).",                               RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Anti-Aliasing",         L"tool.anti_alias",         L"not_equals", L"None",   L"Checks active sub-tool Anti-Aliasing level (None, Weak, Medium, Strong).",           RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Stabilization",         L"tool.stabilization",      L">",        L"0",        L"Checks active sub-tool Stabilization (FlickerReduction) value.",                     RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Brush Density",         L"tool.density",            L"<",        L"100",      L"Checks active brush's Brush Density (Flow) setting.",                                RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Color Mixing",          L"tool.color_mixing",       L"is_true",  L"",         L"Checks whether Color Mixing (watercolor/blend) is toggled ON on the active brush.",  RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Post Correction",       L"tool.post_correction",    L"is_true",  L"",         L"Checks whether Post Correction is toggled ON on the active pen/brush.",              RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Vector Eraser",         L"tool.vector_eraser",      L"is_true",  L"",         L"Checks whether Vector Eraser is toggled ON on the active eraser.",                   RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Erase on All Layers",   L"tool.erase_all_layers",   L"is_true",  L"",         L"Checks whether 'Erase on all layers' is toggled ON on the active eraser.",           RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Able to Snap",          L"tool.enable_snap",        L"is_true",  L"",         L"Checks whether 'Able to snap' (rulers/grids) is toggled ON on the active tool.",     RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Don't Exceed Ref Line", L"tool.do_not_exceed_ref",  L"is_true",  L"",         L"Checks whether 'Do not exceed line of reference layer' is toggled ON.",              RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Dual Brush",            L"tool.dual_brush",         L"is_true",  L"",         L"Checks whether Dual Brush is toggled ON on the active brush.",                       RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Refer Multiple (Fill)", L"tool.refer_multiple",     L"is_true",  L"",         L"Checks whether 'Refer multiple' layers is toggled ON on Fill / Auto Select.",        RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Close Gap (Fill)",      L"tool.close_gap",          L"is_true",  L"",         L"Checks whether Close Gap is toggled ON on the active Fill tool.",                    RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Area Scaling (Fill)",   L"tool.area_scaling",       L"is_true",  L"",         L"Checks whether Area Scaling is toggled ON on the active Fill tool.",                 RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Fill Tolerance",        L"tool.tolerance",          L">",        L"0",        L"Checks the active Fill/Auto-Select Color Margin (Tolerance) value.",                 RGB(0xE0, 0x86, 0x4B) },
        { L"TOOL SETTINGS", L"Drawing Color Slot",    L"color.slot",              L"equals",   L"Transparent", L"Checks whether active drawing color is Main, Sub, or Transparent.",               RGB(0xC8, 0x6C, 0xC8) },
        { L"TOOL SETTINGS", L"Transparent Color",     L"color.is_transparent",    L"is_true",  L"",         L"Checks whether Transparent drawing color (C shortcut) is currently active.",         RGB(0xC8, 0x6C, 0xC8) },
        { L"TOOL SETTINGS", L"Main Color (#Hex)",     L"color.main_hex",          L"equals",   L"#000000",  L"Checks active Main drawing color as #RRGGBB hex.",                                   RGB(0xC8, 0x6C, 0xC8) },
        { L"TOOL SETTINGS", L"Sub Color (#Hex)",      L"color.sub_hex",           L"equals",   L"#FFFFFF",  L"Checks active Sub drawing color as #RRGGBB hex.",                                    RGB(0xC8, 0x6C, 0xC8) },
        // Layer States & Toggles
        { L"LAYER STATES",  L"Layer Visible",         L"layer.visible",           L"is_true",  L"",         L"Checks whether the active layer's eye visibility toggle is ON.",                     RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Layer Locked",          L"layer.locked",            L"is_true",  L"",         L"Checks whether Lock Layer is toggled ON.",                                           RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Lock Transparent",      L"layer.lock_alpha",        L"is_true",  L"",         L"Checks whether Lock Transparent Pixels is toggled ON.",                              RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Clip to Layer Below",   L"layer.clipped",           L"is_true",  L"",         L"Checks whether Clip to Layer Below is toggled ON.",                                  RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Reference Layer",       L"layer.reference",         L"is_true",  L"",         L"Checks whether Set as Reference Layer (lighthouse) is toggled ON.",                  RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Draft Layer",           L"layer.draft",             L"is_true",  L"",         L"Checks whether Set as Draft Layer (blue pencil) is toggled ON.",                     RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Layer Color Effect",    L"layer.layer_color",       L"is_true",  L"",         L"Checks whether Layer Color Effect is toggled ON.",                                   RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Has Layer Mask",        L"layer.has_mask",          L"is_true",  L"",         L"Checks whether the active layer has a Layer Mask attached.",                         RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Mask Enabled",          L"layer.mask_enabled",      L"is_true",  L"",         L"Checks whether the active layer's mask is enabled.",                                 RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Mask Linked",           L"layer.mask_linked",       L"is_true",  L"",         L"Checks whether the active layer's mask is linked to the layer.",                     RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Show Mask Area",        L"layer.show_mask_area",    L"is_true",  L"",         L"Checks whether Show Mask Area overlay is toggled ON.",                               RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Editing Layer Mask",    L"layer.editing_mask",      L"is_true",  L"",         L"Checks whether the mask thumbnail (instead of layer pixels) is currently selected.", RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Layer Is Empty (AVX2)", L"layer.is_empty",          L"is_true",  L"",         L"Checks with AVX2 whether the active layer has zero drawn pixels.",                   RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Layer Is Folder",       L"layer.is_folder",         L"is_true",  L"",         L"Checks whether the active layer is a folder or animation folder.",                   RGB(0x3E, 0xA8, 0x72) },
        { L"LAYER STATES",  L"Inside Anim Folder",    L"layer.in_anim_folder",    L"is_true",  L"",         L"Checks whether the active layer lives inside an Animation Folder.",                  RGB(0x3E, 0xA8, 0x72) },
        // Layer Properties
        { L"LAYER PROPS",   L"Layer Name",            L"layer.name",              L"contains", L"Shadow",   L"Checks the selected layer's name (contains, equals, any_of, wildcard, regex).",      RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Parent Folder Name",    L"layer.parent_name",       L"contains", L"Char",     L"Checks the immediate parent folder's name.",                                         RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Layer or Parent Name",  L"layer.name_or_parent",    L"any_of",   L"Line, Ink",L"Matches if EITHER the layer name OR its parent folder name matches.",                RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Layer Type",            L"layer.kind",              L"equals",   L"Raster",   L"Checks layer type: Raster, Vector, Folder, Anim Folder, 3D, Text, Correction, etc.", RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Blend Mode",            L"layer.blend",             L"equals",   L"Multiply", L"Checks layer blending mode (Normal, Multiply, Screen, Overlay, Add (Glow), etc.).",  RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Layer Opacity",         L"layer.opacity",           L"<",        L"100",      L"Checks the selected layer's opacity percentage (0-100).",                            RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Layer Color Tag",       L"layer.color_tag",         L"equals",   L"Red",      L"Checks palette color tag (No Tag, Red, Orange, Yellow, Green, Blue, Purple).",       RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Expression Color",      L"layer.expr_color",        L"equals",   L"Color",    L"Checks layer expression color (Color, Gray, Monochrome).",                           RGB(0x4C, 0x8D, 0xD6) },
        { L"LAYER PROPS",   L"Layer UUID",            L"layer.uuid",              L"equals",   L"",         L"Checks the exact 32-hex UUID of the selected layer (use Get UUID).",                 RGB(0x4C, 0x8D, 0xD6) },
        // Timeline & Animation
        { L"TIMELINE",      L"Current Frame",         L"timeline.frame",          L">=",       L"1",        L"Checks the current 1-based animation timeline playhead frame number.",               RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Start Frame",           L"timeline.start_frame",    L">=",       L"1",        L"Checks the 1-based animation timeline playback start frame.",                        RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"End Frame",             L"timeline.end_frame",      L">=",       L"24",       L"Checks the 1-based animation timeline playback end frame.",                          RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Frame Rate (FPS)",      L"timeline.fps",            L"equals",   L"24",       L"Checks the active animation timeline frame rate (FPS).",                             RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Timeline Is Playing",   L"timeline.is_playing",     L"is_true",  L"",         L"Checks whether animation timeline playback is currently running.",                   RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Loop Play Enabled",     L"timeline.loop_play",      L"is_true",  L"",         L"Checks whether CSP's Timeline Loop Play toggle is ON.",                              RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Onion Skin Enabled",    L"timeline.onion_skin",     L"is_true",  L"",         L"Checks whether Animation Onion Skin is currently enabled.",                          RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Timeline Enabled",      L"timeline.enabled",        L"is_true",  L"",         L"Checks whether Animation Timeline is enabled on the active canvas.",                 RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Timeline Palette Open", L"timeline.visible",        L"is_true",  L"",         L"Checks whether CSP's Timeline palette window is currently visible.",                 RGB(0x8E, 0x67, 0xC8) },
        { L"TIMELINE",      L"Temp Loop Active",      L"timeline.temp_loop_active", L"is_true",L"",         L"Checks whether CSP-Turbo's Temporary Timeline Loop Points are currently active.",    RGB(0x8E, 0x67, 0xC8) },
        // Canvas & View
        { L"CANVAS & VIEW", L"Has Active Selection",  L"canvas.has_selection",    L"is_true",  L"",         L"Checks whether a selection marquee is currently active on the canvas.",              RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"View Zoom (%)",         L"view.zoom",               L">=",       L"100",      L"Checks canvas viewport magnification percentage (100 = 100%).",                      RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"View Rotation (deg)",   L"view.rotation",           L"equals",   L"0",        L"Checks canvas viewport rotation angle in degrees.",                                  RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Flip View Horizontal",  L"view.flip_h",             L"is_true",  L"",         L"Checks whether View -> Rotate/Flip -> Flip Horizontal is ON.",                       RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Flip View Vertical",    L"view.flip_v",             L"is_true",  L"",         L"Checks whether View -> Rotate/Flip -> Flip Vertical is ON.",                         RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Grid Visible",          L"view.grid",               L"is_true",  L"",         L"Checks whether View -> Grid is visible on the active canvas.",                       RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Ruler Bar Visible",     L"view.ruler_bar",          L"is_true",  L"",         L"Checks whether View -> Ruler Bar is visible.",                                       RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Snap to Ruler",         L"view.snap_ruler",         L"is_true",  L"",         L"Checks whether View -> Snap to Ruler is enabled.",                                   RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Snap to Special Ruler", L"view.snap_special_ruler", L"is_true",  L"",         L"Checks whether View -> Snap to Special Ruler is enabled.",                           RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Snap to Grid",          L"view.snap_grid",          L"is_true",  L"",         L"Checks whether View -> Snap to Grid is enabled.",                                    RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Snap to Object",        L"view.snap_object",        L"is_true",  L"",         L"Checks whether View -> Snap to Object is enabled.",                                  RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Snap to Control Point", L"view.snap_control_point", L"is_true",  L"",         L"Checks whether View -> Snap to Control Point is enabled.",                           RGB(0x2A, 0xA6, 0xB8) },
        { L"CANVAS & VIEW", L"Snap to Canvas",        L"view.snap_canvas",        L"is_true",  L"",         L"Checks whether View -> Snap to Canvas is enabled.",                                  RGB(0x2A, 0xA6, 0xB8) },
        // Key States (Key Down / Hold / Up / Double-Tap / Live Held Keys)
        { L"KEY STATES",    L"Key Event State",       L"key.state",               L"equals",   L"down",     L"Checks the key state event: down, hold, up, tap, hold_release, long_hold, double_tap, repeat.", RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Trigger Key Name",      L"key.name",                L"equals",   L"Space",    L"Checks which key triggered the event (e.g. E, Space, F5, Tab, [, Mouse4, Ctrl).",               RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Combo (Mods+Key)",  L"key.combo",               L"equals",   L"Ctrl+E",   L"Checks the full modifier+key chord (e.g. Ctrl+E, Shift+Space, Alt+B).",                         RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Is Currently Down", L"key.is_down",             L"equals",   L"Space",    L"Live-checks if a key (or Ctrl+E combo / any_of list) is currently held down right now.",        RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Was Held (Hold)",   L"key.is_held",             L"is_true",  L"",         L"True once a key has been held >= 250ms (great on Key Up to tell hold-release from quick tap).", RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Was Quick Tap",     L"key.was_tap",             L"is_true",  L"",         L"True on Key Up when released in under 250ms (spring-loaded short-tap vs hold).",                RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Hold Duration (ms)",L"key.hold_ms",             L">=",       L"300",      L"Checks how long (in milliseconds) the trigger key was held down.",                              RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Tap Count",         L"key.tap_count",           L">=",       L"2",        L"Checks rapid consecutive tap count within 350ms (1 = single, 2 = double-tap, 3 = triple-tap).", RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Key Auto-Repeat",       L"key.is_repeat",           L"is_true",  L"",         L"True when the key event is an OS auto-repeat while holding a key.",                             RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Ctrl Key Held",         L"key.ctrl",                L"is_true",  L"",         L"Checks whether Ctrl is currently held down.",                                                   RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Shift Key Held",        L"key.shift",               L"is_true",  L"",         L"Checks whether Shift is currently held down.",                                                  RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Alt Key Held",          L"key.alt",                 L"is_true",  L"",         L"Checks whether Alt is currently held down.",                                                    RGB(0xE0, 0x6C, 0x75) },
        { L"KEY STATES",    L"Currently Held Keys",   L"key.held_keys",           L"contains", L"Space",    L"Comma-separated list of all keys currently held down (e.g. \"Ctrl, Shift, E\").",               RGB(0xE0, 0x6C, 0x75) },
    };
    out_count = static_cast<int>(sizeof(kCriteria) / sizeof(kCriteria[0]));
    return kCriteria;
}

// Pure Natural-Language sentence renderer for Visual Blocks (ZERO code syntax!)
// "Particle size: smaller [toolbrushspraysizeminus]" is what a recorded command stores; the part in brackets is for playback.
inline std::wstring menu_cmd_display(const std::wstring& cmd) {
    const std::wstring t = trim_w(cmd);
    if (t.size() < 4 || t.back() != L']') return t;
    const size_t lb = t.rfind(L'[');
    if (lb == std::wstring::npos || lb == 0) return t;
    const std::wstring title = trim_w(t.substr(0, lb));
    return title.empty() ? t : title;
}

inline std::wstring friendly_subject(const std::wstring& s) {
    const std::wstring l = lower_w(trim_w(s));
    if (l == L"layer.name")               return L"selected layer's name";
    if (l == L"layer.uuid")               return L"layer UUID";
    if (l == L"layer.parent_name")        return L"parent folder's name";
    if (l == L"layer.name_or_parent")     return L"layer or parent folder name";
    if (l == L"layer.kind")               return L"layer type";
    if (l == L"layer.is_empty")           return L"the layer";
    if (l == L"layer.has_pixels")         return L"the layer has pixels";
    if (l == L"layer.color_tag")          return L"layer color tag";
    if (l == L"layer.blend")              return L"layer blend mode";
    if (l == L"layer.expr_color")         return L"layer expression color";
    if (l == L"layer.opacity")            return L"layer opacity";
    if (l == L"layer.visible")            return L"layer visibility";
    if (l == L"layer.locked")             return L"lock layer";
    if (l == L"layer.lock_alpha")         return L"lock transparent pixels";
    if (l == L"layer.clipped")            return L"clip to below";
    if (l == L"layer.reference")          return L"reference layer";
    if (l == L"layer.draft")              return L"draft layer";
    if (l == L"layer.layer_color")        return L"layer color effect";
    if (l == L"layer.has_mask")           return L"layer mask";
    if (l == L"layer.mask_enabled")       return L"layer mask enabled";
    if (l == L"layer.mask_linked")        return L"mask linked to layer";
    if (l == L"layer.show_mask_area")     return L"show mask area";
    if (l == L"layer.editing_mask")       return L"editing layer mask";
    if (l == L"layer.is_folder")          return L"layer is a folder";
    if (l == L"layer.in_anim_folder")     return L"inside animation folder";
    if (l == L"tool.name")                return L"selected sub-tool";
    if (l == L"tool.prev_name")           return L"previous sub-tool";
    if (l == L"tool.prev_uuid")           return L"previous sub-tool UUID";
    if (l == L"tool.group")               return L"tool group";
    if (l == L"tool.category")            return L"tool category";
    if (l == L"tool.uuid")                return L"sub-tool UUID";
    if (l == L"tool.brush_size")          return L"brush size";
    if (l == L"tool.opacity")             return L"tool opacity";
    if (l == L"tool.anti_alias")          return L"anti-aliasing";
    if (l == L"tool.blend")               return L"tool blend mode";
    if (l == L"tool.stabilization")       return L"stabilization";
    if (l == L"tool.density")             return L"brush density";
    if (l == L"tool.hardness")            return L"brush hardness";
    if (l == L"tool.color_mixing")        return L"color mixing";
    if (l == L"tool.post_correction")     return L"post correction";
    if (l == L"tool.vector_eraser")       return L"vector eraser";
    if (l == L"tool.erase_all_layers")    return L"erase on all layers";
    if (l == L"tool.enable_snap")         return L"able to snap";
    if (l == L"tool.do_not_exceed_ref")   return L"don't exceed ref line";
    if (l == L"tool.dual_brush")          return L"dual brush";
    if (l == L"tool.refer_multiple")      return L"refer multiple (fill)";
    if (l == L"tool.fill_vector_center")  return L"fill up to vector path";
    if (l == L"tool.close_gap")           return L"close gap (fill)";
    if (l == L"tool.area_scaling")        return L"area scaling (fill)";
    if (l == L"tool.tolerance")           return L"fill tolerance";
    if (l == L"tool.fill_anti_alias")     return L"fill anti-aliasing";
    if (l == L"color.slot")               return L"drawing color slot";
    if (l == L"color.is_transparent")     return L"transparent color";
    if (l == L"color.main_hex")           return L"main color hex";
    if (l == L"color.sub_hex")            return L"sub color hex";
    if (l == L"canvas.has_selection")     return L"active selection";
    if (l == L"timeline.is_playing")      return L"timeline playback";
    if (l == L"timeline.frame")           return L"current frame";
    if (l == L"timeline.start_frame")     return L"timeline start frame";
    if (l == L"timeline.end_frame")       return L"timeline end frame";
    if (l == L"timeline.fps")             return L"timeline FPS";
    if (l == L"timeline.loop_play")       return L"timeline loop play";
    if (l == L"timeline.onion_skin")      return L"onion skin";
    if (l == L"timeline.enabled")         return L"timeline enabled";
    if (l == L"timeline.visible")         return L"timeline palette";
    if (l == L"timeline.temp_loop_active")return L"temp timeline loop";
    if (l == L"view.zoom")                return L"view zoom (%)";
    if (l == L"view.rotation")            return L"view rotation (deg)";
    if (l == L"view.flip_h")              return L"flip view horizontal";
    if (l == L"view.flip_v")              return L"flip view vertical";
    if (l == L"view.grid")                return L"grid visible";
    if (l == L"view.ruler_bar")           return L"ruler bar visible";
    if (l == L"view.snap_ruler")          return L"snap to ruler";
    if (l == L"view.snap_special_ruler")  return L"snap to special ruler";
    if (l == L"view.snap_grid")           return L"snap to grid";
    if (l == L"view.snap_object")         return L"snap to object";
    if (l == L"view.snap_control_point")  return L"snap to control point";
    if (l == L"view.snap_canvas")         return L"snap to canvas";
    if (l.rfind(L"tool.prop.", 0) == 0) {
        const std::wstring nm = tool_prop_display_name(static_cast<uint32_t>(std::wcstoul(l.c_str() + 10, nullptr, 0)));
        return nm.empty() ? (L"tool property " + l.substr(10)) : nm;
    }
    if (l == L"key.state")                return L"key state";
    if (l == L"key.name")                 return L"trigger key";
    if (l == L"key.combo")                return L"key combo";
    if (l == L"key.is_down")              return L"key is down";
    if (l == L"key.is_held")              return L"key hold active";
    if (l == L"key.was_tap")              return L"key was quick tap";
    if (l == L"key.hold_ms")              return L"key hold time (ms)";
    if (l == L"key.tap_count")            return L"key tap count";
    if (l == L"key.is_repeat")            return L"key auto-repeat";
    if (l == L"key.ctrl")                 return L"Ctrl key";
    if (l == L"key.shift")                return L"Shift key";
    if (l == L"key.alt")                  return L"Alt key";
    if (l == L"key.held_keys")            return L"currently held keys";
    return s;
}

inline std::wstring friendly_op(const std::wstring& op, const std::wstring& subj) {
    const std::wstring o = lower_w(trim_w(op));
    const std::wstring sl = lower_w(trim_w(subj));
    if (sl == L"layer.is_empty" && o == L"is_true")  return L"has no drawn pixels (AVX2)";
    if (sl == L"layer.is_empty" && o == L"is_false") return L"has drawn pixels (AVX2)";
    if (o == L"contains")      return L"contains";
    if (o == L"not_contains")  return L"does not contain";
    if (o == L"equals" || o == L"==" || o == L"=") return L"equals";
    if (o == L"not_equals" || o == L"!=")          return L"is not";
    if (o == L"starts_with")   return L"starts with";
    if (o == L"ends_with")     return L"ends with";
    if (o == L"any_of" || o == L"matches_any_of")  return L"matches any of";
    if (o == L"wildcard" || o == L"matches_wildcard") return L"matches wildcard";
    if (o == L"regex")         return L"matches regex";
    if (o == L"is_true")       return L"is on";
    if (o == L"is_false")      return L"is off";
    return op;
}

inline bool restore_prev_tool_ignores_modifiers(const std::wstring& op_raw) noexcept {
    const std::wstring o = lower_w(trim_w(op_raw));
    if (o == L"include_modifiers" || o == L"include" || o == L"false" || o == L"off" || o == L"0" || o == L"no") {
        return false;
    }
    return true; // Default: ignore temporary Alt/Ctrl/Shift/Space modifier-key tool switches (e.g. Eyedropper on Alt+S)!
}

inline std::wstring format_block_plain_english(const ActionBlock& b) {
    const std::wstring rec_pfx = b.recorded ? L"[REC] " : L"";
    const std::wstring case_sfx = b.exact_case ? L" [Aa exact]" : L"";
    switch (b.kind) {
        case ActionBlockKind::If: {
            if (b.lhs.empty() && b.op.empty() && b.rhs.empty()) return L"If (pick condition...)";
            const std::wstring s = b.lhs.empty() ? L"..." : friendly_subject(b.lhs);
            const std::wstring o = friendly_op(b.op, b.lhs);
            const std::wstring ol = lower_w(trim_w(b.op));
            if (b.rhs.empty() && (ol == L"is_true" || ol == L"is_false")) {
                return L"If " + s + L" " + o;
            }
            if (o.empty() && b.rhs.empty()) return L"If " + s + L" ...";
            if (b.rhs.empty()) return L"If " + s + L" " + o + L" ...";
            return L"If " + s + L" " + o + L" \"" + shown_state_value(b.rhs) + L"\"" + case_sfx;
        }
        case ActionBlockKind::ElseIf: {
            if (b.lhs.empty() && b.op.empty() && b.rhs.empty()) return L"Otherwise, if (pick condition...)";
            const std::wstring s = b.lhs.empty() ? L"..." : friendly_subject(b.lhs);
            const std::wstring o = friendly_op(b.op, b.lhs);
            const std::wstring ol = lower_w(trim_w(b.op));
            if (b.rhs.empty() && (ol == L"is_true" || ol == L"is_false")) {
                return L"Otherwise, if " + s + L" " + o;
            }
            if (o.empty() && b.rhs.empty()) return L"Otherwise, if " + s + L" ...";
            if (b.rhs.empty()) return L"Otherwise, if " + s + L" " + o + L" ...";
            return L"Otherwise, if " + s + L" " + o + L" \"" + shown_state_value(b.rhs) + L"\"" + case_sfx;
        }
        case ActionBlockKind::Else:
            return L"Otherwise (if the rule above didn't match)";
        case ActionBlockKind::ForEachLayer:
            return L"For every " + (b.rhs.empty() ? L"layer" : (b.rhs + L" layer"))
                 + L" inside " + (b.op.empty() ? L"Selected Folder" : b.op);
        case ActionBlockKind::ForEachCel:
            if (b.op.empty() && b.rhs.empty()) return L"For every cel (set frame range)";
            return L"For every cel from frame " + (b.op.empty() ? L"1" : b.op) + L" to " + (b.rhs.empty() ? L"24" : b.rhs);
        case ActionBlockKind::RepeatN:
            if (b.op.empty()) return L"Repeat N times";
            return L"Repeat " + b.op + L" times";
        case ActionBlockKind::While: {
            if (b.lhs.empty() && b.op.empty() && b.rhs.empty()) return L"While (pick condition...)";
            const std::wstring s = b.lhs.empty() ? L"..." : friendly_subject(b.lhs);
            const std::wstring o = friendly_op(b.op, b.lhs);
            const std::wstring ol = lower_w(trim_w(b.op));
            if (b.rhs.empty() && (ol == L"is_true" || ol == L"is_false")) {
                return L"While " + s + L" " + o;
            }
            if (o.empty() && b.rhs.empty()) return L"While " + s + L" ...";
            if (b.rhs.empty()) return L"While " + s + L" " + o + L" ...";
            return L"While " + s + L" " + o + L" \"" + shown_state_value(b.rhs) + L"\"";
        }
        case ActionBlockKind::UndoGroup:
            if (b.lhs.empty()) return L"Group into one Undo step";
            return L"Group into one Undo step named \"" + b.lhs + L"\"";
        case ActionBlockKind::SetVar: {
            const std::wstring vn = strip_var_sigil(b.lhs);
            if (vn.empty() && b.rhs.empty()) return L"Assign variable";
            if (b.rhs.empty()) return L"Assign " + vn + L" = ...";
            if (vn.empty()) return L"Assign variable = " + b.rhs;
            return L"Assign " + vn + L" = " + b.rhs;
        }
        case ActionBlockKind::PromptInput:
            if (b.lhs.empty() && b.op.empty() && b.rhs.empty()) return L"Ask user for input";
            return L"Ask user \"" + b.rhs + L"\"" + (b.op.empty() ? L"" : (L" (default \"" + b.op + L"\")"));
        case ActionBlockKind::CallSubAction:
            if (b.lhs.empty()) return L"Run another action";
            return L"Run another action \"" + b.lhs + L"\"";
        case ActionBlockKind::SwitchSubTool:
            if (b.lhs.empty() && b.rhs.empty()) return rec_pfx + L"Switch sub-tool";
            // op holds the tool group for a recorded step: many sub-tools share a name.
            return rec_pfx + L"Switch sub-tool to \"" + (b.rhs.empty() ? b.lhs : b.rhs) + L"\"" + (b.op.empty() ? L"" : (L" (" + b.op + L")"));
        case ActionBlockKind::LayerOp:
            if (b.lhs.empty() && b.rhs.empty()) return rec_pfx + L"Change layer property";
            if (b.rhs.empty()) return rec_pfx + L"Change " + b.lhs + L" to ...";
            return rec_pfx + L"Change " + b.lhs + L" to " + b.rhs;
        case ActionBlockKind::CspMenuCommand:
            if (b.lhs.empty()) return rec_pfx + L"Run CSP menu command";
            return rec_pfx + L"Run " + menu_cmd_display(b.lhs);
        case ActionBlockKind::RunCspAction:
            if (b.lhs.empty() && b.rhs.empty()) return rec_pfx + L"Play CSP Auto-Action";
            return rec_pfx + L"Play CSP Auto-Action: " + b.lhs + L" > " + b.rhs;
        case ActionBlockKind::TimelineOp:
            if (b.lhs.empty()) return rec_pfx + L"Timeline action";
            return rec_pfx + L"Timeline: " + b.lhs + (b.rhs.empty() ? L"" : (L" " + b.rhs));
        case ActionBlockKind::LogNote:
            if (b.rhs.empty()) return L"Note: (enter message)";
            return L"Note: \"" + b.rhs + L"\"";
        case ActionBlockKind::FindLayer:
            if (b.lhs.empty() && b.op.empty() && b.rhs.empty()) return rec_pfx + L"Find & select layer";
            return rec_pfx + L"Find & select layer whose name " + friendly_op(b.op.empty() ? L"contains" : b.op, L"layer.name")
                 + L" \"" + b.lhs + L"\" (" + (b.rhs.empty() ? L"folder|closest|skip" : b.rhs) + L")" + case_sfx;
        case ActionBlockKind::TurboRedoRecovery:
            return rec_pfx + L"[CSP-Turbo] Redo Recovery: " + (b.lhs.empty() ? L"restore_latest" : b.lhs)
                 + (b.rhs.empty() ? L"" : (L" \"" + b.rhs + L"\""));
        case ActionBlockKind::TurboHistoryCheckpoint:
            return rec_pfx + L"[CSP-Turbo] Save History Snapshot \"" + (b.lhs.empty() ? L"Checkpoint" : b.lhs) + L"\"";
        case ActionBlockKind::TurboAvx2EmptyCheck:
            return L"[CSP-Turbo] AVX2 Fast Empty Check -> $" + (b.lhs.empty() ? L"layer.is_empty" : b.lhs);
        case ActionBlockKind::TurboTempTimelineLoop:
            return rec_pfx + L"[CSP-Turbo] Temp Timeline Loop: " + (b.lhs.empty() ? L"around_playhead" : b.lhs)
                 + (b.rhs.empty() ? L"" : (L" (" + b.rhs + L" frames)"));
        case ActionBlockKind::TurboFastPasteOrFill:
            return rec_pfx + L"[CSP-Turbo] " + (b.lhs == L"smart_fill" ? L"Fast Fill" : L"Fast Paste Folder")
                 + (b.rhs.empty() ? L"" : (L" (" + b.rhs + L")"));
        case ActionBlockKind::CondAnd:
        case ActionBlockKind::CondOr:
        case ActionBlockKind::CondXor:
        case ActionBlockKind::CondAndNot:
        case ActionBlockKind::CondNand:
        case ActionBlockKind::CondNor: {
            const wchar_t* kw =
                (b.kind == ActionBlockKind::CondAnd)    ? L"AND " :
                (b.kind == ActionBlockKind::CondOr)     ? L"OR " :
                (b.kind == ActionBlockKind::CondXor)    ? L"XOR " :
                (b.kind == ActionBlockKind::CondAndNot) ? L"AND NOT " :
                (b.kind == ActionBlockKind::CondNand)   ? L"NAND " : L"NOR ";
            if (b.lhs.empty() && b.op.empty() && b.rhs.empty()) return std::wstring(kw) + L"(pick condition...)";
            const std::wstring s  = b.lhs.empty() ? L"..." : friendly_subject(b.lhs);
            const std::wstring o  = friendly_op(b.op, b.lhs);
            const std::wstring ol = lower_w(trim_w(b.op));
            if (b.rhs.empty() && (ol == L"is_true" || ol == L"is_false")) {
                return std::wstring(kw) + s + L" " + o;
            }
            if (o.empty() && b.rhs.empty()) return std::wstring(kw) + s + L" ...";
            if (b.rhs.empty()) return std::wstring(kw) + s + L" " + o + L" ...";
            return std::wstring(kw) + s + L" " + o + L" \"" + shown_state_value(b.rhs) + L"\"" + case_sfx;
        }
        case ActionBlockKind::GetState: {
            const std::wstring vn = strip_var_sigil(b.rhs);
            if (b.lhs.empty() && vn.empty()) return L"Get CSP state";
            if (vn.empty()) return L"Get " + friendly_subject(b.lhs) + L" -> ...";
            if (b.lhs.empty()) return L"Get state -> $" + vn;
            return L"Get " + friendly_subject(b.lhs) + L" -> $" + vn;
        }
        case ActionBlockKind::SetState:
            if (b.lhs.empty() && b.rhs.empty()) return rec_pfx + L"Set CSP state";
            if (b.rhs.empty()) return rec_pfx + L"Set " + friendly_subject(b.lhs) + L" = ...";
            if (b.lhs.empty()) return rec_pfx + L"Set state = " + b.rhs;
            if (is_tool_fx_value(b.rhs)) {
                return rec_pfx + L"Set " + tool_fx_subject(friendly_subject(b.lhs)) + L": " + shown_state_value(b.rhs);
            }
            return rec_pfx + L"Set " + friendly_subject(b.lhs) + L" = " + b.rhs;
        case ActionBlockKind::RestorePreviousTool: {
            const std::wstring sb = trim_w(b.lhs);
            const bool ign_mod    = restore_prev_tool_ignores_modifiers(b.op);
            const std::wstring m  = ign_mod ? L"ignore modifiers" : L"include modifiers";
            if (sb.empty() || sb == L"1") return L"Restore previous tool (" + m + L")";
            return L"Restore previous tool (" + sb + L" steps back, " + m + L")";
        }
        case ActionBlockKind::ShiftCelNames: {
            std::wstring d = trim_w(b.lhs);
            if (d.empty()) d = L"+1";
            else if (d[0] != L'+' && d[0] != L'-' && d[0] != L'$') d = L"+" + d;
            const std::wstring sc = lower_w(trim_w(b.op));
            const std::wstring sc_lbl = (sc == L"anim_folder") ? L"animation folder cel names"
                                      : ((sc == L"folder") ? L"current folder layer names" : L"selected cel names");
            const std::wstring fl = trim_w(b.rhs);
            const std::wstring fl_sfx = (!fl.empty() && fl != L"0") ? (L" (min " + fl + L")") : L"";
            return rec_pfx + L"Shift " + sc_lbl + L" by " + d + fl_sfx;
        }
        default:
            return L"Step";
    }
}

// Two-way readable Script View serializer (Block Tree -> Script Text)
inline std::wstring serialize_to_script(const ExpandedAutoAction& act) {
    std::wstring out;
    out += L"# " + act.name + L"\r\n";
    out += L"# Trigger: " + std::wstring(trigger_kind_label(act.trigger)) + L"\r\n";
    for (const auto& b : act.blocks) {
        for (int i = 0; i < b.indent; ++i) out += L"  ";
        const std::wstring ec = b.exact_case ? L" exact_case=1" : L"";
        switch (b.kind) {
            case ActionBlockKind::If:
                out += L"if " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::ElseIf:
                out += L"elif " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::Else:
                out += L"else\r\n"; break;
            case ActionBlockKind::ForEachLayer:
                out += L"for_each_layer " + (b.op.empty() ? L"folder" : b.op) + (b.rhs.empty() ? L"" : (L" " + b.rhs)) + L"\r\n"; break;
            case ActionBlockKind::ForEachCel:
                out += L"for_each_frame " + (b.op.empty() ? L"1" : b.op) + L" " + (b.rhs.empty() ? L"24" : b.rhs) + L"\r\n"; break;
            case ActionBlockKind::RepeatN:
                out += L"repeat " + (b.op.empty() ? L"3" : b.op) + L"\r\n"; break;
            case ActionBlockKind::While:
                out += L"while " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::UndoGroup:
                out += L"undo_group \"" + b.lhs + L"\"\r\n"; break;
            case ActionBlockKind::SetVar:
                out += L"set " + strip_var_sigil(b.lhs) + L" = " + b.rhs + L"\r\n"; break;
            case ActionBlockKind::PromptInput:
                out += L"prompt " + b.lhs + L" \"" + b.rhs + L"\" \"" + b.op + L"\"\r\n"; break;
            case ActionBlockKind::CallSubAction:
                out += L"call_action \"" + b.lhs + L"\"\r\n"; break;
            case ActionBlockKind::SwitchSubTool:
                out += L"select_subtool \"" + b.rhs + L"\"" + (b.lhs.empty() ? L"" : (L" uuid=" + b.lhs));
                if (!b.op.empty() && b.op.find(L'"') == std::wstring::npos) out += L" group=\"" + b.op + L"\"";
                out += L"\r\n"; break;
            case ActionBlockKind::LayerOp:
                out += L"layer_op " + b.lhs + L" = \"" + b.rhs + L"\"\r\n"; break;
            case ActionBlockKind::CspMenuCommand:
                out += L"csp_cmd \"" + b.lhs + L"\"\r\n"; break;
            case ActionBlockKind::RunCspAction:
                out += L"csp_action \"" + b.lhs + L"\" \"" + b.rhs + L"\"\r\n"; break;
            case ActionBlockKind::TimelineOp:
                out += L"timeline " + b.lhs + (b.rhs.empty() ? L"" : (L" " + b.rhs)) + L"\r\n"; break;
            case ActionBlockKind::LogNote:
                out += L"log \"" + b.rhs + L"\"\r\n"; break;
            case ActionBlockKind::FindLayer:
                out += L"find_layer " + (b.op.empty() ? L"contains" : b.op) + L" \"" + b.lhs + L"\" \""
                     + (b.rhs.empty() ? L"folder|closest|skip" : b.rhs) + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::TurboRedoRecovery:
                out += L"turbo_redo " + (b.lhs.empty() ? L"restore_latest" : b.lhs) + L" \"" + b.rhs + L"\"\r\n"; break;
            case ActionBlockKind::TurboHistoryCheckpoint:
                out += L"turbo_checkpoint \"" + b.lhs + L"\"\r\n"; break;
            case ActionBlockKind::TurboAvx2EmptyCheck:
                out += L"turbo_avx2_empty " + (b.lhs.empty() ? L"layer.is_empty" : b.lhs) + L"\r\n"; break;
            case ActionBlockKind::TurboTempTimelineLoop:
                out += L"turbo_temp_loop " + (b.lhs.empty() ? L"around_playhead" : b.lhs) + L" \"" + b.rhs + L"\"\r\n"; break;
            case ActionBlockKind::TurboFastPasteOrFill:
                out += L"turbo_fast_op " + (b.lhs.empty() ? L"paste_folder" : b.lhs) + L" \"" + b.rhs + L"\"\r\n"; break;
            case ActionBlockKind::CondAnd:
                out += L"and " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::CondOr:
                out += L"or " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::CondXor:
                out += L"xor " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::CondAndNot:
                out += L"and_not " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::CondNand:
                out += L"nand " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::CondNor:
                out += L"nor " + b.lhs + L" " + b.op + L" \"" + b.rhs + L"\"" + ec + L"\r\n"; break;
            case ActionBlockKind::GetState:
                out += L"get_state " + strip_var_sigil(b.lhs) + L" -> " + strip_var_sigil(b.rhs) + L"\r\n"; break;
            case ActionBlockKind::SetState:
                out += L"set_state " + strip_var_sigil(b.lhs) + L" = " + b.rhs + L"\r\n"; break;
            case ActionBlockKind::RestorePreviousTool: {
                const std::wstring sb = trim_w(b.lhs);
                const bool ign_mod    = restore_prev_tool_ignores_modifiers(b.op);
                const std::wstring ol = lower_w(trim_w(b.op));
                std::wstring line_s = L"restore_prev_tool";
                if (!sb.empty() && sb != L"1") line_s += L" " + sb;
                if (!ign_mod) line_s += L" include_modifiers";
                else if (ol == L"ignore_modifiers" || ol == L"ignore" || ol == L"no_modifiers") line_s += L" ignore_modifiers";
                out += line_s + L"\r\n";
                break;
            }
            case ActionBlockKind::ShiftCelNames: {
                std::wstring d = trim_w(b.lhs);
                if (d.empty()) d = L"+1";
                else if (d[0] != L'+' && d[0] != L'-' && d[0] != L'$') d = L"+" + d;
                const std::wstring sc = trim_w(b.op).empty() ? L"selected" : lower_w(trim_w(b.op));
                const std::wstring fl = trim_w(b.rhs);
                std::wstring line_s = L"shift_cel_names " + d + L" " + sc;
                if (!fl.empty() && fl != L"0") line_s += L" min=" + fl;
                out += line_s + L"\r\n";
                break;
            }
        }
    }
    return out;
}

// Two-way Script View parser (Script Text -> Block Tree)
inline std::vector<ActionBlock> parse_from_script(const std::wstring& script) {
    std::vector<ActionBlock> out;
    std::wistringstream iss(script);
    std::wstring line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        int spaces = 0;
        while (spaces < static_cast<int>(line.size()) && (line[spaces] == L' ' || line[spaces] == L'\t')) {
            spaces += (line[spaces] == L'\t') ? 2 : 1;
        }
        std::wstring body = trim_w(line);
        if (body.empty() || body[0] == L'#') continue;

        ActionBlock b{};
        b.indent = std::clamp(spaces / 2, 0, 6);

        // Extract optional trailing exact_case=1 flag
        const size_t ec_pos = body.find(L" exact_case=1");
        if (ec_pos != std::wstring::npos) {
            b.exact_case = true;
            body = trim_w(body.substr(0, ec_pos));
        }

        size_t sp = body.find(L' ');
        std::wstring kw = lower_w(sp == std::wstring::npos ? body : body.substr(0, sp));
        std::wstring rest = (sp == std::wstring::npos) ? L"" : trim_w(body.substr(sp + 1));

        auto parse_cond = [&](const std::wstring& s) {
            size_t s1 = s.find(L' ');
            if (s1 == std::wstring::npos) { b.lhs = s; b.op = L"is_true"; return; }
            b.lhs = trim_w(s.substr(0, s1));
            std::wstring rem = trim_w(s.substr(s1 + 1));
            size_t s2 = rem.find(L' ');
            if (s2 == std::wstring::npos) { b.op = rem; return; }
            b.op = trim_w(rem.substr(0, s2));
            b.rhs = unquote_w(rem.substr(s2 + 1));
        };

        auto parse_two_quoted = [&](const std::wstring& s, std::wstring& out1, std::wstring& out2) {
            size_t q1 = s.find(L'"');
            size_t q2 = (q1 != std::wstring::npos) ? s.find(L'"', q1 + 1) : std::wstring::npos;
            size_t q3 = (q2 != std::wstring::npos) ? s.find(L'"', q2 + 1) : std::wstring::npos;
            size_t q4 = (q3 != std::wstring::npos) ? s.find(L'"', q3 + 1) : std::wstring::npos;
            if (q1 != std::wstring::npos && q2 != std::wstring::npos) out1 = s.substr(q1 + 1, q2 - q1 - 1);
            if (q3 != std::wstring::npos && q4 != std::wstring::npos) out2 = s.substr(q3 + 1, q4 - q3 - 1);
        };

        if (kw == L"if") {
            b.kind = ActionBlockKind::If; parse_cond(rest);
        } else if (kw == L"and") {
            b.kind = ActionBlockKind::CondAnd; parse_cond(rest);
        } else if (kw == L"or") {
            b.kind = ActionBlockKind::CondOr; parse_cond(rest);
        } else if (kw == L"xor") {
            b.kind = ActionBlockKind::CondXor; parse_cond(rest);
        } else if (kw == L"and_not" || kw == L"not") {
            b.kind = ActionBlockKind::CondAndNot; parse_cond(rest);
        } else if (kw == L"nand") {
            b.kind = ActionBlockKind::CondNand; parse_cond(rest);
        } else if (kw == L"nor") {
            b.kind = ActionBlockKind::CondNor; parse_cond(rest);
        } else if (kw == L"elif" || kw == L"elseif") {
            b.kind = ActionBlockKind::ElseIf; parse_cond(rest);
        } else if (kw == L"else") {
            b.kind = ActionBlockKind::Else;
        } else if (kw == L"for_each_layer") {
            b.kind = ActionBlockKind::ForEachLayer; b.lhs = L"layer";
            size_t s1 = rest.find(L' ');
            b.op  = (s1 == std::wstring::npos) ? (rest.empty() ? L"folder" : rest) : trim_w(rest.substr(0, s1));
            b.rhs = (s1 == std::wstring::npos) ? L"" : trim_w(rest.substr(s1 + 1));
        } else if (kw == L"for_each_frame") {
            b.kind = ActionBlockKind::ForEachCel; b.lhs = L"frame";
            size_t s1 = rest.find(L' ');
            b.op  = (s1 == std::wstring::npos) ? L"1"  : trim_w(rest.substr(0, s1));
            b.rhs = (s1 == std::wstring::npos) ? L"24" : trim_w(rest.substr(s1 + 1));
        } else if (kw == L"repeat") {
            b.kind = ActionBlockKind::RepeatN; b.lhs = L"i"; b.op = rest.empty() ? L"3" : rest;
        } else if (kw == L"while") {
            b.kind = ActionBlockKind::While; parse_cond(rest);
        } else if (kw == L"undo_group") {
            b.kind = ActionBlockKind::UndoGroup; b.lhs = unquote_w(rest);
        } else if (kw == L"get_state" || kw == L"get") {
            b.kind = ActionBlockKind::GetState; b.op = L"->";
            size_t arr = rest.find(L"->");
            if (arr != std::wstring::npos) {
                b.lhs = trim_w(rest.substr(0, arr));
                b.rhs = trim_w(rest.substr(arr + 2));
                if (!b.rhs.empty() && b.rhs[0] == L'$') b.rhs.erase(0, 1);
            } else {
                size_t s1 = rest.find(L' ');
                if (s1 != std::wstring::npos) {
                    b.lhs = trim_w(rest.substr(0, s1));
                    b.rhs = trim_w(rest.substr(s1 + 1));
                    if (!b.rhs.empty() && b.rhs[0] == L'$') b.rhs.erase(0, 1);
                } else {
                    b.lhs = rest;
                }
            }
        } else if (kw == L"set_state") {
            b.kind = ActionBlockKind::SetState; b.op = L"=";
            size_t eq = rest.find(L'=');
            if (eq != std::wstring::npos) {
                b.lhs = trim_w(rest.substr(0, eq));
                b.rhs = unquote_w(rest.substr(eq + 1));
            } else {
                b.lhs = rest;
            }
        } else if (kw == L"set" || kw == L"let") {
            b.kind = ActionBlockKind::SetVar; b.op = L"=";
            size_t eq = rest.find(L'=');
            if (eq != std::wstring::npos) {
                b.lhs = trim_w(rest.substr(0, eq));
                if (!b.lhs.empty() && b.lhs[0] == L'$') b.lhs.erase(0, 1);
                b.rhs = trim_w(rest.substr(eq + 1));
            }
        } else if (kw == L"prompt") {
            b.kind = ActionBlockKind::PromptInput;
            size_t s1 = rest.find(L' ');
            if (s1 != std::wstring::npos) {
                b.lhs = trim_w(rest.substr(0, s1));
                parse_two_quoted(trim_w(rest.substr(s1 + 1)), b.rhs, b.op);
            }
        } else if (kw == L"call_action") {
            b.kind = ActionBlockKind::CallSubAction; b.lhs = unquote_w(rest);
        } else if (kw == L"select_subtool") {
            b.kind = ActionBlockKind::SwitchSubTool;
            if (const size_t g = rest.rfind(L" group=\""); g != std::wstring::npos && rest.back() == L'"' && g + 8 < rest.size()) {
                b.op = rest.substr(g + 8, rest.size() - g - 9); // shown only: which of several tools with this name
                rest = trim_w(rest.substr(0, g));
            }
            size_t u = rest.find(L"uuid=");
            if (u != std::wstring::npos) {
                b.rhs = unquote_w(rest.substr(0, u));
                b.lhs = trim_w(rest.substr(u + 5));
            } else {
                b.rhs = unquote_w(rest);
            }
        } else if (kw == L"restore_prev_tool" || kw == L"restore_previous_tool" || kw == L"prev_tool") {
            b.kind = ActionBlockKind::RestorePreviousTool;
            std::wistringstream tok_ss(rest);
            std::wstring tok;
            while (tok_ss >> tok) {
                const std::wstring tl = lower_w(tok);
                if (tl == L"ignore_modifiers" || tl == L"ignore" || tl == L"no_modifiers") {
                    b.op = L"ignore_modifiers";
                } else if (tl == L"include_modifiers" || tl == L"include") {
                    b.op = L"include_modifiers";
                } else if (b.lhs.empty()) {
                    b.lhs = (tok == L"1") ? L"" : tok;
                }
            }
        } else if (kw == L"shift_cel_names" || kw == L"shift_cel_name") {
            b.kind = ActionBlockKind::ShiftCelNames;
            b.lhs  = L"+1";
            b.op   = L"selected";
            b.rhs  = L"0";
            std::wistringstream tok_ss(rest);
            std::wstring tok;
            bool got_delta = false;
            while (tok_ss >> tok) {
                const std::wstring tl = lower_w(tok);
                if (tl.rfind(L"min=", 0) == 0) {
                    b.rhs = trim_w(tok.substr(4));
                } else if (tl == L"selected" || tl == L"anim_folder" || tl == L"folder") {
                    b.op = tl;
                } else if (!got_delta) {
                    b.lhs = tok;
                    got_delta = true;
                }
            }
        } else if (kw == L"layer_op") {
            b.kind = ActionBlockKind::LayerOp;
            size_t eq = rest.find(L'=');
            if (eq != std::wstring::npos) {
                b.lhs = trim_w(rest.substr(0, eq));
                b.rhs = unquote_w(rest.substr(eq + 1));
            }
        } else if (kw == L"csp_cmd") {
            b.kind = ActionBlockKind::CspMenuCommand; b.lhs = unquote_w(rest);
        } else if (kw == L"csp_action") {
            b.kind = ActionBlockKind::RunCspAction;
            parse_two_quoted(rest, b.lhs, b.rhs);
        } else if (kw == L"timeline") {
            b.kind = ActionBlockKind::TimelineOp;
            size_t s1 = rest.find(L' ');
            b.lhs = (s1 == std::wstring::npos) ? rest : trim_w(rest.substr(0, s1));
            b.rhs = (s1 == std::wstring::npos) ? L""  : trim_w(rest.substr(s1 + 1));
        } else if (kw == L"log") {
            b.kind = ActionBlockKind::LogNote; b.rhs = unquote_w(rest);
        } else if (kw == L"find_layer") {
            b.kind = ActionBlockKind::FindLayer;
            size_t s1 = rest.find(L' ');
            if (s1 != std::wstring::npos) {
                b.op = trim_w(rest.substr(0, s1));
                parse_two_quoted(trim_w(rest.substr(s1 + 1)), b.lhs, b.rhs);
            }
        } else if (kw == L"turbo_redo") {
            b.kind = ActionBlockKind::TurboRedoRecovery;
            size_t s1 = rest.find(L' ');
            b.lhs = (s1 == std::wstring::npos) ? rest : trim_w(rest.substr(0, s1));
            b.rhs = (s1 == std::wstring::npos) ? L""  : unquote_w(rest.substr(s1 + 1));
        } else if (kw == L"turbo_checkpoint") {
            b.kind = ActionBlockKind::TurboHistoryCheckpoint; b.lhs = unquote_w(rest);
        } else if (kw == L"turbo_avx2_empty") {
            b.kind = ActionBlockKind::TurboAvx2EmptyCheck; b.lhs = rest.empty() ? L"layer.is_empty" : rest;
        } else if (kw == L"turbo_temp_loop") {
            b.kind = ActionBlockKind::TurboTempTimelineLoop;
            size_t s1 = rest.find(L' ');
            b.lhs = (s1 == std::wstring::npos) ? rest : trim_w(rest.substr(0, s1));
            b.rhs = (s1 == std::wstring::npos) ? L""  : unquote_w(rest.substr(s1 + 1));
        } else if (kw == L"turbo_fast_op") {
            b.kind = ActionBlockKind::TurboFastPasteOrFill;
            size_t s1 = rest.find(L' ');
            b.lhs = (s1 == std::wstring::npos) ? rest : trim_w(rest.substr(0, s1));
            b.rhs = (s1 == std::wstring::npos) ? L""  : unquote_w(rest.substr(s1 + 1));
        } else {
            continue;
        }
        out.push_back(std::move(b));
    }
    auto_detect_block_nesting(out);
    return out;
}

// ============================================================================
// Live Script Syntax Validator & Diagnostics (for Script Mode Error Highlighting)
// Computes exact 0-based line numbers AND RichEdit single-\r character spans.
// ============================================================================
struct ScriptDiagnostic {
    int          line_index = 0;    // 0-based line index
    int          char_start = 0;    // 0-based char offset in RichEdit (\r line breaks)
    int          char_len   = 0;    // length of highlighted line span
    bool         is_error   = true; // true = error (red), false = warning (amber)
    std::wstring message;
};

inline bool is_valid_cond_op(const std::wstring& op_in) {
    const std::wstring op = lower_w(op_in);
    static constexpr const wchar_t* kOps[] = {
        L"contains", L"not_contains", L"equals", L"not_equals",
        L"starts_with", L"ends_with", L"any_of", L"wildcard", L"regex",
        L"is_true", L"is_false", L"==", L"!=", L">", L"<", L">=", L"<="
    };
    for (const wchar_t* k : kOps) {
        if (op == k) return true;
    }
    return false;
}

inline bool is_valid_find_op(const std::wstring& op_in) {
    const std::wstring op = lower_w(op_in);
    static constexpr const wchar_t* kOps[] = {
        L"contains", L"equals", L"starts_with", L"ends_with", L"any_of", L"wildcard", L"regex"
    };
    for (const wchar_t* k : kOps) {
        if (op == k) return true;
    }
    return false;
}

inline bool is_known_script_keyword(const std::wstring& kw) {
    static constexpr const wchar_t* kKws[] = {
        L"if", L"elif", L"elseif", L"else",
        L"and", L"or", L"xor", L"and_not", L"not", L"nand", L"nor",
        L"for_each_layer", L"for_each_frame", L"repeat", L"while", L"undo_group",
        L"set", L"let", L"get_state", L"get", L"set_state", L"prompt", L"call_action",
        L"select_subtool", L"restore_prev_tool", L"restore_previous_tool", L"prev_tool",
        L"shift_cel_names", L"shift_cel_name",
        L"layer_op", L"csp_cmd", L"csp_action",
        L"timeline", L"log", L"find_layer",
        L"turbo_redo", L"turbo_checkpoint", L"turbo_avx2_empty", L"turbo_temp_loop", L"turbo_fast_op"
    };
    for (const wchar_t* k : kKws) {
        if (kw == k) return true;
    }
    return false;
}

inline std::vector<ScriptDiagnostic> validate_script(const std::wstring& script) {
    std::vector<ScriptDiagnostic> diags;
    int line_idx = 0;
    int re_pos   = 0;

    // Track active container/if indentation stack for orphan else/elif & indent checks
    struct OpenFrame { int indent; bool is_if; bool is_container; };
    std::vector<OpenFrame> stack;

    size_t pos = 0;
    while (pos <= script.size()) {
        size_t nl = script.find(L'\n', pos);
        const bool has_nl = (nl != std::wstring::npos);
        std::wstring raw = has_nl ? script.substr(pos, nl - pos) : script.substr(pos);
        const bool had_cr = (!raw.empty() && raw.back() == L'\r');
        if (had_cr) raw.pop_back();

        const int line_len = static_cast<int>(raw.size());
        const int line_re_start = re_pos;

        auto push_diag = [&](bool is_err, const std::wstring& msg) {
            diags.push_back(ScriptDiagnostic{ line_idx, line_re_start, std::max(1, line_len), is_err, msg });
        };

        // Compute leading indent & trimmed body
        int spaces = 0;
        while (spaces < line_len && (raw[spaces] == L' ' || raw[spaces] == L'\t')) {
            spaces += (raw[spaces] == L'\t') ? 2 : 1;
        }
        const int indent = std::clamp(spaces / 2, 0, 6);
        std::wstring body = trim_w(raw);

        if (!body.empty() && body[0] != L'#') {
            // 1) Unclosed string quote check
            int quote_count = 0;
            for (wchar_t ch : body) {
                if (ch == L'"') ++quote_count;
            }
            const bool unclosed_quote = ((quote_count & 1) != 0);

            // Strip optional trailing exact_case=1
            std::wstring clean = body;
            const size_t ec_pos = clean.find(L" exact_case=1");
            if (ec_pos != std::wstring::npos) clean = trim_w(clean.substr(0, ec_pos));

            const size_t sp = clean.find(L' ');
            const std::wstring kw   = lower_w(sp == std::wstring::npos ? clean : clean.substr(0, sp));
            const std::wstring rest = (sp == std::wstring::npos) ? L"" : trim_w(clean.substr(sp + 1));

            // Check indentation relative to open containers
            const bool is_comb_kw = (kw == L"and" || kw == L"or" || kw == L"xor" ||
                                     kw == L"and_not" || kw == L"not" || kw == L"nand" || kw == L"nor");
            while (!stack.empty() && stack.back().indent >= indent) {
                if ((kw == L"elif" || kw == L"elseif" || kw == L"else" || is_comb_kw) && stack.back().indent == indent) {
                    break;
                }
                stack.pop_back();
            }

            if (unclosed_quote) {
                push_diag(true, L"Unclosed string quote — add a matching closing '\"'.");
            } else if (!is_known_script_keyword(kw)) {
                std::wstring hint;
                if (kw == L"switch_tool" || kw == L"tool" || kw == L"subtool") hint = L" Did you mean 'select_subtool'?";
                else if (kw == L"for" || kw == L"foreach") hint = L" Did you mean 'for_each_layer' or 'for_each_frame'?";
                else if (kw == L"layer") hint = L" Did you mean 'layer_op'?";
                else if (kw == L"find") hint = L" Did you mean 'find_layer'?";
                else if (kw == L"cmd" || kw == L"menu") hint = L" Did you mean 'csp_cmd'?";
                else if (kw == L"action" || kw == L"run") hint = L" Did you mean 'csp_action' or 'call_action'?";
                else if (kw == L"checkpoint") hint = L" Did you mean 'turbo_checkpoint'?";
                else if (kw == L"redo") hint = L" Did you mean 'turbo_redo'?";
                push_diag(true, L"Unknown command '" + kw + L"'." + hint);
            } else {
                // Indentation sanity check
                if (indent > 0) {
                    const bool has_parent_container = !stack.empty() && stack.back().is_container && stack.back().indent == indent - 1;
                    const bool is_matching_else = (kw == L"elif" || kw == L"elseif" || kw == L"else" || is_comb_kw) &&
                                                  !stack.empty() && stack.back().indent == indent &&
                                                  (is_comb_kw ? stack.back().is_container : stack.back().is_if);
                    if (!has_parent_container && !is_matching_else) {
                        push_diag(false, L"Unexpected indentation (no enclosing container block at indent " + std::to_wstring(indent - 1) + L").");
                    }
                }

                // Keyword-specific syntax checks
                if (kw == L"if" || kw == L"elif" || kw == L"elseif" || kw == L"while" || is_comb_kw) {
                    if (is_comb_kw) {
                        if (stack.empty() || !stack.back().is_container || stack.back().indent != indent) {
                            push_diag(true, L"'" + kw + L"' must sit directly below an 'if', 'elif', or 'while' at the same indent level.");
                        }
                    } else if (kw == L"elif" || kw == L"elseif") {
                        if (stack.empty() || !stack.back().is_if || stack.back().indent != indent) {
                            push_diag(true, L"'" + kw + L"' has no matching 'if' at the same indent level.");
                        } else {
                            stack.pop_back();
                        }
                    }
                    if (rest.empty()) {
                        push_diag(true, L"'" + kw + L"' requires a condition, e.g.: " + kw + L" layer.name contains \"Shadow\"");
                    } else {
                        const size_t s1 = rest.find(L' ');
                        if (s1 != std::wstring::npos) {
                            std::wstring rem = trim_w(rest.substr(s1 + 1));
                            const size_t s2 = rem.find(L' ');
                            std::wstring op = (s2 == std::wstring::npos) ? rem : trim_w(rem.substr(0, s2));
                            std::wstring rhs = (s2 == std::wstring::npos) ? L"" : unquote_w(rem.substr(s2 + 1));
                            if (!is_valid_cond_op(op)) {
                                push_diag(true, L"Unknown condition operator '" + op + L"' (valid: contains, equals, starts_with, ends_with, any_of, wildcard, regex, is_true, is_false, >, <).");
                            } else if (lower_w(op) != L"is_true" && lower_w(op) != L"is_false" && s2 == std::wstring::npos) {
                                push_diag(true, L"Operator '" + op + L"' requires a value, e.g. \"Shadow\".");
                            } else if (lower_w(op) == L"regex" && !rhs.empty()) {
                                try {
                                    std::wregex test_rx(rhs);
                                    (void)test_rx;
                                } catch (const std::regex_error&) {
                                    push_diag(true, L"Invalid regular expression: \"" + rhs + L"\".");
                                }
                            }
                        }
                    }
                    if (!is_comb_kw) {
                        stack.push_back(OpenFrame{ indent, kw != L"while", true });
                    }
                } else if (kw == L"else") {
                    if (!rest.empty()) {
                        push_diag(false, L"'else' takes no arguments (use 'elif <condition>' for another test).");
                    }
                    if (stack.empty() || !stack.back().is_if || stack.back().indent != indent) {
                        push_diag(true, L"'else' has no matching 'if' at the same indent level.");
                    } else {
                        stack.pop_back();
                    }
                    stack.push_back(OpenFrame{ indent, false, true });
                } else if (kw == L"for_each_layer") {
                    const size_t s1 = rest.find(L' ');
                    const std::wstring scope = lower_w(s1 == std::wstring::npos ? rest : trim_w(rest.substr(0, s1)));
                    if (!scope.empty() && scope != L"folder" && scope != L"subtree" && scope != L"selected" && scope != L"document") {
                        push_diag(false, L"Unknown layer scope '" + scope + L"' (valid: folder, subtree, selected, document).");
                    }
                    stack.push_back(OpenFrame{ indent, false, true });
                } else if (kw == L"for_each_frame") {
                    const size_t s1 = rest.find(L' ');
                    if (rest.empty() || s1 == std::wstring::npos) {
                        push_diag(false, L"'for_each_frame' expects start and end frames, e.g.: for_each_frame 1 24");
                    }
                    stack.push_back(OpenFrame{ indent, false, true });
                } else if (kw == L"repeat") {
                    if (rest.empty()) {
                        push_diag(true, L"'repeat' expects a count, e.g.: repeat 3");
                    } else if (rest[0] != L'$') {
                        const int n = _wtoi(rest.c_str());
                        if (n <= 0) push_diag(true, L"'repeat' count must be a positive integer or $variable.");
                    }
                    stack.push_back(OpenFrame{ indent, false, true });
                } else if (kw == L"undo_group") {
                    if (unquote_w(rest).empty()) {
                        push_diag(false, L"'undo_group' should have a name, e.g.: undo_group \"Shadow Setup\"");
                    }
                    stack.push_back(OpenFrame{ indent, false, true });
                } else if (kw == L"get_state" || kw == L"get") {
                    const size_t arr = rest.find(L"->");
                    const size_t s1  = rest.find(L' ');
                    const bool ok_arr = (arr != std::wstring::npos && !trim_w(rest.substr(0, arr)).empty() && !trim_w(rest.substr(arr + 2)).empty());
                    const bool ok_sp  = (arr == std::wstring::npos && s1 != std::wstring::npos && !trim_w(rest.substr(0, s1)).empty() && !trim_w(rest.substr(s1 + 1)).empty());
                    if (!ok_arr && !ok_sp) {
                        push_diag(true, L"Expected 'get_state <state> -> <var_name>', e.g.: get_state tool.brush_size -> saved_size");
                    }
                } else if (kw == L"set_state") {
                    const size_t eq = rest.find(L'=');
                    if (eq == std::wstring::npos || trim_w(rest.substr(0, eq)).empty() || trim_w(rest.substr(eq + 1)).empty()) {
                        push_diag(true, L"Expected 'set_state <state> = <value>', e.g.: set_state tool.brush_size = 15");
                    } else if (is_tool_fx_value(rest.substr(eq + 1))) {
                        ToolFx f{};
                        if (const wchar_t* why = decode_tool_fx(rest.substr(eq + 1), f)) {
                            push_diag(true, std::wstring(L"Pen dynamics cannot be used: ") + why + L".");
                        }
                    }
                } else if (kw == L"set" || kw == L"let") {
                    const size_t eq = rest.find(L'=');
                    if (eq == std::wstring::npos || trim_w(rest.substr(0, eq)).empty() || trim_w(rest.substr(eq + 1)).empty()) {
                        push_diag(true, L"Expected 'set var_name = value'.");
                    }
                } else if (kw == L"prompt") {
                    if (rest.find(L' ') == std::wstring::npos || quote_count < 2) {
                        push_diag(true, L"Expected: prompt var_name \"Question?\" \"Default\"");
                    }
                } else if (kw == L"select_subtool") {
                    if (unquote_w(rest).empty()) {
                        push_diag(true, L"Expected: select_subtool \"Tool Name\"");
                    }
                } else if (kw == L"restore_prev_tool" || kw == L"restore_previous_tool" || kw == L"prev_tool") {
                    if (!rest.empty()) {
                        std::wistringstream tok_ss(rest);
                        std::wstring tok;
                        while (tok_ss >> tok) {
                            const std::wstring tl = lower_w(tok);
                            if (tl == L"ignore_modifiers" || tl == L"ignore" || tl == L"no_modifiers" ||
                                tl == L"include_modifiers" || tl == L"include") {
                                continue;
                            }
                            if (tok[0] != L'$') {
                                const int n = _wtoi(tok.c_str());
                                if (n <= 0) {
                                    push_diag(true, L"'restore_prev_tool' expects optional steps (1, 2...) and/or ignore_modifiers / include_modifiers.");
                                    break;
                                }
                            }
                        }
                    }
                } else if (kw == L"shift_cel_names" || kw == L"shift_cel_name") {
                    if (rest.empty()) {
                        push_diag(true, L"Expected: shift_cel_names +1 [selected|anim_folder|folder] [min=0|1|none]");
                    } else {
                        std::wistringstream tok_ss(rest);
                        std::wstring tok;
                        bool got_delta = false;
                        while (tok_ss >> tok) {
                            const std::wstring tl = lower_w(tok);
                            if (tl.rfind(L"min=", 0) == 0) {
                                const std::wstring mv = trim_w(tl.substr(4));
                                double dummy = 0.0;
                                if (mv.empty() || (mv != L"none" && mv != L"any" && mv != L"off" && mv[0] != L'$' && !parse_num(mv, dummy))) {
                                    push_diag(true, L"Invalid min= floor '" + mv + L"' (expected integer like 0, 1, or none).");
                                    break;
                                }
                                continue;
                            }
                            if (tl == L"selected" || tl == L"anim_folder" || tl == L"folder") continue;
                            if (!got_delta) {
                                got_delta = true;
                                if (tok[0] != L'$') {
                                    double dv = 0.0;
                                    if (!parse_num(tok, dv) || std::llround(dv) == 0) {
                                        push_diag(true, L"'shift_cel_names' delta must be a non-zero integer (e.g. +1, -1) or $variable.");
                                        break;
                                    }
                                }
                            } else {
                                push_diag(false, L"Unknown 'shift_cel_names' option '" + tok + L"' (valid scopes: selected, anim_folder, folder; optional min=0|1|none).");
                                break;
                            }
                        }
                        if (!got_delta) {
                            push_diag(true, L"'shift_cel_names' requires a delta such as +1 or -1.");
                        }
                    }
                } else if (kw == L"layer_op") {
                    const size_t eq = rest.find(L'=');
                    if (eq == std::wstring::npos || trim_w(rest.substr(0, eq)).empty()) {
                        push_diag(true, L"Expected: layer_op blend = \"Multiply\" (or opacity/lock_layer/lock_alpha/clip/color_tag)");
                    } else {
                        const std::wstring prop = lower_w(trim_w(rest.substr(0, eq)));
                        if (prop != L"blend" && prop != L"opacity" && prop != L"lock_layer" &&
                            prop != L"lock_alpha" && prop != L"clip" && prop != L"color_tag" &&
                            prop != L"visible" && prop != L"reference" && prop != L"draft" &&
                            prop != L"layer_color" && prop != L"rename") {
                            push_diag(false, L"Unknown layer_op property '" + prop + L"' (valid: blend, opacity, visible, lock_layer, lock_alpha, clip, reference, draft, color_tag, layer_color).");
                        }
                    }
                } else if (kw == L"csp_cmd" || kw == L"call_action" || kw == L"turbo_checkpoint" || kw == L"log") {
                    if (unquote_w(rest).empty()) {
                        push_diag(true, L"'" + kw + L"' requires a quoted argument, e.g.: " + kw + L" \"Name\"");
                    }
                } else if (kw == L"csp_action") {
                    if (quote_count < 4) {
                        push_diag(true, L"Expected two quoted names: csp_action \"Action Set\" \"Action Name\"");
                    }
                } else if (kw == L"find_layer") {
                    const size_t s1 = rest.find(L' ');
                    if (s1 == std::wstring::npos || quote_count < 2) {
                        push_diag(true, L"Expected: find_layer contains \"Line, Ink\" \"folder|closest|skip\"");
                    } else {
                        const std::wstring op = trim_w(rest.substr(0, s1));
                        if (!is_valid_find_op(op)) {
                            push_diag(true, L"Invalid find_layer matcher '" + op + L"' (valid: contains, equals, starts_with, ends_with, any_of, wildcard, regex).");
                        }
                    }
                } else if (kw == L"timeline") {
                    if (rest.empty()) {
                        push_diag(true, L"Expected: timeline jump 1 (or next / prev / play)");
                    }
                }
            }
        }

        re_pos += line_len + 1;
        ++line_idx;
        if (!has_nl) break;
        pos = nl + 1;
    }
    return diags;
}

// What CSP's undo model reports. PWUndoModel::NotifySingle (0x1BEDA50) sends 0..2, NotifyBatch (0x1BEDC40) 3..5; read as
// anything else, every edit looks like an undo and takes the step recorded before it away.
enum class UndoNotice { None, Added, Merged, Cleared, Undone, Redone };
constexpr UndoNotice classify_undo_notice(int32_t op_type, bool pushed_new_entry) noexcept {
    switch (op_type) {
        case 0: return UndoNotice::Cleared;
        case 1:                                                     // a new edit
        case 2: return pushed_new_entry ? UndoNotice::Added : UndoNotice::Merged; // the same after CSP's undo delay
        case 3: return UndoNotice::Undone;
        case 4: return UndoNotice::Redone;
        default: return UndoNotice::None;                           // 5: old entries dropped because the history is full
    }
}

// ============================================================================
// CSP-Style Action Recorder (coalescing, steps tied to CSP's undo history, layer-trigger hint)
// ============================================================================
struct ActionRecorder {
    bool                     active            = false;
    bool                     paused            = false;
    size_t                   target_action_idx = 0;
    size_t                   insert_cursor     = 0; // Supports inserting mid-list!
    bool                     started_with_layer_click = false;
    std::wstring             first_layer_name;
    std::wstring             first_layer_kind;
    bool                     suggest_layer_trigger    = false;
    std::vector<ActionBlock> captured;

    // Which entries of CSP's undo history a step made. Ctrl+Z hands back the same entries, so exactly that step goes, and
    // undoing something that is no step (a brush stroke) takes nothing away. The pointers are only compared, never used.
    static constexpr size_t kNoStep = static_cast<size_t>(-1);
    struct StepEdit { const void* entry = nullptr; std::wstring value; };              // value: the step's rhs after this edit
    struct StepMeta { std::vector<StepEdit> edits; uint64_t touched_ms = 0ULL; };
    struct Undone   { StepEdit edit; bool whole_step = false; size_t index = 0; ActionBlock block; };
    std::vector<StepMeta> meta;     // same length as captured
    std::vector<Undone>   undone;   // for Ctrl+Y
    const void*           top_entry = nullptr; // the newest undo entry, null when unknown (after Ctrl+Z)

    void start(size_t action_idx, size_t at_cursor) {
        active                   = true;
        paused                   = false;
        target_action_idx        = action_idx;
        insert_cursor            = at_cursor;
        started_with_layer_click = false;
        first_layer_name.clear();
        first_layer_kind.clear();
        suggest_layer_trigger    = false;
        captured.clear();
        meta.clear();
        undone.clear();
        top_entry = nullptr;
    }

    void pause()  noexcept { if (active) paused = true; }
    void resume() noexcept { if (active) paused = false; }
    void stop()   noexcept { active = false; paused = false; }

    // Smart cleanup: coalesce repeated edits to the same property (e.g. Opacity slider drag)
    // or consecutive Sub-Tool switches while hunting for a brush!
    // Returns the index of the step that now holds it (kNoStep: not recording).
    size_t push_block(ActionBlock b, uint64_t now_ms = 0ULL) {
        if (!active || paused) return kNoStep;
        b.recorded = true;
        meta.resize(captured.size());
        if (!captured.empty()) {
            auto& back = captured.back();
            bool merged = false;
            if ((b.kind == ActionBlockKind::LayerOp || b.kind == ActionBlockKind::SetState) && back.kind == b.kind &&
                lower_w(b.lhs) == lower_w(back.lhs)) {
                back.rhs = b.rhs;
                merged = true;
            } else if (b.kind == ActionBlockKind::SwitchSubTool && back.kind == ActionBlockKind::SwitchSubTool) {
                back.lhs = b.lhs;
                back.op  = b.op;
                back.rhs = b.rhs;
                merged = true;
            } else if (b.kind == ActionBlockKind::FindLayer && back.kind == ActionBlockKind::FindLayer && back.lhs == b.lhs) {
                merged = true;
            }
            if (merged) {
                meta.back().touched_ms = now_ms;
                return captured.size() - 1;
            }
        }
        captured.push_back(std::move(b));
        meta.emplace_back();
        meta.back().touched_ms = now_ms;
        return captured.size() - 1;
    }

    // `entry` is what CSP just put on its undo history because of these steps.
    void link_edit(const std::vector<size_t>& steps, const void* entry) {
        if (!entry) return;
        meta.resize(captured.size());
        forget_edit(entry);
        for (const size_t idx : steps) {
            if (idx < captured.size()) meta[idx].edits.push_back({ entry, captured[idx].rhs });
        }
    }

    // CSP merged a further change into the entry on top (dragging a slider, two quick commands): these steps belong to that
    // entry as well, with the value they have now.
    void share_top_edit(const std::vector<size_t>& steps) {
        if (!top_entry) return;
        meta.resize(captured.size());
        for (const size_t idx : steps) {
            if (idx >= captured.size()) continue;
            auto& ed = meta[idx].edits;
            if (!ed.empty() && ed.back().entry == top_entry) ed.back().value = captured[idx].rhs;
            else ed.push_back({ top_entry, captured[idx].rhs });
        }
    }

    // CSP's undo history holds layer and timeline changes. Colours, tools and the view are never undone, so a brush stroke
    // that is reported together with one of them does not own it.
    bool can_be_undone(size_t idx) const {
        if (idx >= captured.size()) return false;
        const auto& b = captured[idx];
        return b.kind != ActionBlockKind::SetState || b.lhs.rfind(L"layer.", 0) == 0 || b.lhs.rfind(L"timeline.", 0) == 0;
    }

    // A new entry can reuse the address of one that is gone; and any new edit ends CSP's redo history.
    void on_new_edit(const void* entry) {
        forget_edit(entry);
        undone.clear();
        if (entry) top_entry = entry;
    }

    void forget_edit(const void* entry) {
        for (auto& m : meta) std::erase_if(m.edits, [&](const StepEdit& x) { return x.entry == entry; });
    }

    void forget_all_edits() {
        for (auto& m : meta) m.edits.clear();
        undone.clear();
        top_entry = nullptr;
    }

    // The value of the step is newer than the last undo entry it is tied to (a slider CSP commits a moment later).
    bool awaits_edit(size_t idx) const {
        if (idx >= captured.size() || idx >= meta.size()) return false;
        return meta[idx].edits.empty() || meta[idx].edits.back().value != captured[idx].rhs;
    }

    // Ctrl+Z took `entry` back. True when a step was removed or got its earlier value back.
    bool undo_edit(const void* entry) {
        if (!active || !entry) return false;
        top_entry = nullptr;
        meta.resize(captured.size());
        bool changed = false;
        for (size_t i = captured.size(); i-- > 0;) {
            auto& ed = meta[i].edits;
            const auto it = std::find_if(ed.begin(), ed.end(), [&](const StepEdit& x) { return x.entry == entry; });
            if (it == ed.end()) continue;
            Undone u{};
            u.edit  = *it;
            u.index = i;
            u.block = captured[i];
            ed.erase(it);
            if (ed.empty()) {
                u.whole_step = true;
                captured.erase(captured.begin() + static_cast<ptrdiff_t>(i));
                meta.erase(meta.begin() + static_cast<ptrdiff_t>(i));
            } else {
                captured[i].rhs = ed.back().value;
            }
            undone.push_back(std::move(u));
            changed = true;
        }
        return changed;
    }

    // Ctrl+Y brought `entry` back.
    bool redo_edit(const void* entry) {
        if (!active || !entry) return false;
        top_entry = entry;
        meta.resize(captured.size());
        bool changed = false;
        for (size_t n = undone.size(); n-- > 0;) {
            if (undone[n].edit.entry != entry) continue;
            Undone u = std::move(undone[n]);
            undone.erase(undone.begin() + static_cast<ptrdiff_t>(n));
            if (u.whole_step) {
                const auto at = static_cast<ptrdiff_t>(std::min(u.index, captured.size()));
                u.block.rhs = u.edit.value;
                captured.insert(captured.begin() + at, std::move(u.block));
                meta.insert(meta.begin() + at, StepMeta{});
                meta[static_cast<size_t>(at)].edits.push_back(std::move(u.edit));
                changed = true;
            } else if (u.index < captured.size() && captured[u.index].kind == u.block.kind && captured[u.index].lhs == u.block.lhs) {
                captured[u.index].rhs = u.edit.value;
                meta[u.index].edits.push_back(std::move(u.edit));
                changed = true;
            }
        }
        return changed;
    }

    size_t record_layer_select(const std::wstring& layer_name, const std::wstring& layer_kind) {
        if (!active || paused || layer_name.empty()) return kNoStep;
        if (captured.empty() && !started_with_layer_click) {
            started_with_layer_click = true;
            first_layer_name         = layer_name;
            first_layer_kind         = layer_kind;
        }
        ActionBlock b{};
        b.kind = ActionBlockKind::FindLayer;
        b.op   = L"equals";
        b.lhs  = layer_name;
        b.rhs  = L"document|closest|skip";
        return push_block(std::move(b));
    }

    size_t record_tool_switch(const std::wstring& uuid_hex, const std::wstring& tool_name, const std::wstring& tool_group = L"") {
        if (!active || paused) return kNoStep;
        if (started_with_layer_click && captured.size() == 1 && captured[0].kind == ActionBlockKind::FindLayer) {
            suggest_layer_trigger = true;
        }
        ActionBlock b{};
        b.kind = ActionBlockKind::SwitchSubTool;
        b.lhs  = uuid_hex;
        b.op   = tool_group;
        b.rhs  = tool_name;
        return push_block(std::move(b));
    }

    size_t record_layer_prop(const std::wstring& prop, const std::wstring& val) {
        if (!active || paused) return kNoStep;
        ActionBlock b{};
        b.kind = ActionBlockKind::LayerOp;
        b.lhs  = prop;
        b.rhs  = val;
        return push_block(std::move(b));
    }

    size_t record_state_set(const std::wstring& state_key, const std::wstring& val, uint64_t now_ms = 0ULL) {
        if (!active || paused || state_key.empty()) return kNoStep;
        ActionBlock b{};
        b.kind = ActionBlockKind::SetState;
        b.lhs  = state_key;
        b.op   = L"=";
        b.rhs  = val;
        return push_block(std::move(b), now_ms);
    }

    size_t record_menu_cmd(const std::wstring& cmd_name) {
        if (!active || paused) return kNoStep;
        ActionBlock b{};
        b.kind = ActionBlockKind::CspMenuCommand;
        b.lhs  = cmd_name;
        return push_block(std::move(b));
    }

    // Commit recorded steps into target action at insert_cursor (with optional smart If wrapper!)
    size_t commit_into(ExpandedAutoAction& target, bool convert_to_layer_trigger = false) {
        if (captured.empty()) {
            active = false;
            paused = false;
            return 0;
        }
        size_t committed = captured.size();
        if (convert_to_layer_trigger && suggest_layer_trigger && !first_layer_name.empty() &&
            captured.size() >= 2 && captured[0].kind == ActionBlockKind::FindLayer) {
            target.trigger = ActionTriggerKind::OnLayerSelected;
            ActionBlock ifb{};
            ifb.kind   = ActionBlockKind::If;
            ifb.indent = 0;
            ifb.lhs    = L"layer.name";
            ifb.op     = L"contains";
            ifb.rhs    = first_layer_name;
            target.blocks.push_back(std::move(ifb));
            for (size_t i = 1; i < captured.size(); ++i) {
                captured[i].indent = 1;
                target.blocks.push_back(std::move(captured[i]));
            }
            committed = captured.size() - 1;
        } else {
            const size_t pos = std::min(insert_cursor, target.blocks.size());
            int min_i = 0, max_i = 0, def_i = 0;
            const ActionBlockKind first_k = captured.empty() ? ActionBlockKind::SwitchSubTool : captured[0].kind;
            actions_dsl::compute_allowed_indent_range(target.blocks, pos, first_k, min_i, max_i, def_i, 0);
            for (auto& b : captured) b.indent = def_i;
            target.blocks.insert(
                target.blocks.begin() + static_cast<ptrdiff_t>(pos),
                std::make_move_iterator(captured.begin()),
                std::make_move_iterator(captured.end())
            );
            actions_dsl::sanitize_block_nesting(target.blocks);
        }
        captured.clear();
        meta.clear();
        undone.clear();
        active = false;
        paused = false;
        return committed;
    }
};

// Auto-Import existing Auto-Tool Switch rules into a starter OnLayerSelected block action!
inline ExpandedAutoAction import_auto_tool_rules_to_action(const std::vector<ToolAssignmentRule>& rules) {
    ExpandedAutoAction act;
    act.name        = L"Imported Auto-Tool Switch Rules";
    act.description = L"Auto-imported from your csp_turbo.ini Auto-Tool Switch rules. Respects manual tool overrides until next layer click.";
    act.enabled     = true;
    act.trigger     = ActionTriggerKind::OnLayerSelected;
    bool first = true;
    for (const auto& r : rules) {
        if (!r.enabled) continue;
        if (r.tool_uuid_hex.empty() && r.tool_name.empty()) continue;
        ActionBlock cond{};
        cond.kind   = first ? ActionBlockKind::If : ActionBlockKind::ElseIf;
        cond.indent = 0;
        if (r.name_mode != NameMatchMode::Any && !r.name_pattern.empty()) {
            cond.lhs = L"layer.name";
            if (r.name_mode == NameMatchMode::Exact)           cond.op = L"equals";
            else if (r.name_mode == NameMatchMode::StartsWith) cond.op = L"starts_with";
            else if (r.name_mode == NameMatchMode::EndsWith)   cond.op = L"ends_with";
            else                                               cond.op = L"contains";
            cond.rhs = r.name_pattern;
        } else if (r.layer_kind >= 0) {
            cond.lhs = L"layer.kind";
            cond.op  = L"equals";
            cond.rhs = layer_kind_label(r.layer_kind);
        } else if (r.color_tag != LayerColorTag::Any) {
            cond.lhs = L"layer.color_tag";
            cond.op  = L"equals";
            cond.rhs = color_tag_label(r.color_tag);
        } else {
            cond.lhs = L"layer.name";
            cond.op  = L"is_true";
            cond.rhs = L"";
        }
        ActionBlock sw{};
        sw.kind   = ActionBlockKind::SwitchSubTool;
        sw.indent = 1;
        sw.lhs    = r.tool_uuid_hex;
        sw.rhs    = r.tool_name;
        act.blocks.push_back(std::move(cond));
        act.blocks.push_back(std::move(sw));
        first = false;
    }
    return act;
}

} // namespace actions_dsl

// ============================================================================
// ExpandedAutoActionsEngine — Unified Runtime + Recorder + Beginner Studio
// ============================================================================
class ExpandedAutoActionsEngine {
public:
    static const wchar_t* actions_ini_path() noexcept { return paths::actions_ini_path(); }
    static const wchar_t* actions_log_path() noexcept { return paths::actions_log_path(); }
    static constexpr uint32_t kMaxStepsPerRun   = 10000u;
    static constexpr uint32_t kMaxCallDepth     = 16u;
    static constexpr UINT     kMsgFireTrigger        = WM_APP + 0x71;
    static constexpr UINT     kMsgShowToast          = WM_APP + 0x72;
    static constexpr UINT     kMsgFireKeyTrigger     = WM_APP + 0x77;
    static constexpr UINT     kMsgSyncTimelineParity = WM_APP + 0x78;
    static constexpr UINT_PTR kTimerLayerTrigger     = 1;
    static constexpr UINT_PTR kTimerKeyHold          = 2;
    static constexpr UINT_PTR kTimerRecorderPoll     = 3;
    static constexpr UINT_PTR kTimerTimelineParity   = 4;
    static constexpr uint64_t kKeyHoldMs         = 250ULL;
    static constexpr uint64_t kKeyLongHoldMs     = 650ULL;
    static constexpr uint64_t kKeyDoubleTapMs    = 350ULL;

    struct TrackedKeySlot {
        uint64_t down_tick      = 0;
        uint64_t last_down_tick = 0;
        uint32_t tap_count      = 0;
        bool     hold_fired     = false;
    };
    struct ActiveShortcutKey {
        size_t   action_idx      = 0;
        UINT     vk              = 0;
        uint64_t down_tick       = 0;
        uint32_t tap_count       = 1;
        bool     hold_fired      = false;
        bool     long_hold_fired = false;
        bool     ctrl            = false;
        bool     shift           = false;
        bool     alt             = false;
        bool     wants_repeat    = false;
        bool     wants_long_hold = false;
    };

    using CmdDispatchFn       = int32_t(__fastcall*)(uint32_t evt_id);
    using EvtIdLookupFn       = uint32_t(__fastcall*)(const char* guid, const char* name, int32_t kind, int32_t persist);
    using EvtIdReverseFn      = int32_t(__fastcall*)(void* out_guid_pwstr, void* out_name_pwstr, uint32_t evt_id);
    using MenuMgrGetMenuFn    = BoostSharedPtr*(__fastcall*)(void* menu_mgr, BoostSharedPtr* out_sp, int32_t menu_id);
    using MenuMgrGetRootFn    = BoostSharedPtr*(__fastcall*)(void* menu_mgr, BoostSharedPtr* out_root_sp);
    using MenuFindByEvtFn     = BoostSharedPtr*(__fastcall*)(void* menu, BoostSharedPtr* out_item_sp, uint32_t evt_id);
    using SetCmdToggleFn      = void(__fastcall*)(uint32_t evt_id, int32_t want_on);
    using PWStrDefCtorFn      = void*(__fastcall*)(void*);
    using PWStrUtf16Fn        = void*(__fastcall*)(void*, const wchar_t*, int32_t);
    using PWStrDtorFn         = void(__fastcall*)(void*);
    using MenuItemGetEvtFn    = uint32_t(__fastcall*)(void* item);
    using MenuItemGetSubFn    = BoostSharedPtr*(__fastcall*)(void* item, BoostSharedPtr* out_sp);
    using GetActiveCmFn       = BoostSharedPtr*(__fastcall*)(void* ur_app, BoostSharedPtr* out_cm_sp);
    using GetTlCtrlFn         = BoostSharedPtr*(__fastcall*)(void* cm, BoostSharedPtr* out_tl_ctrl_sp);
    using TlSetFrameFn        = void(__fastcall*)(void* tl_ctrl, double frame_0based);
    using TlGetFrameFn        = double(__fastcall*)(void* tl_ctrl);
    using ActionSetCountFn    = int32_t(__fastcall*)(void* set_obj);
    using ActionSetGetAtFn    = const BoostSharedPtr*(__fastcall*)(void* set_obj, int32_t idx);
    using RunAutoActionFn     = void(__fastcall*)(int32_t set_idx, uint64_t packed_action_and_step, int32_t arg3);
    using TileAccCtorFn       = void(__fastcall*)(void* acc, void* off);
    using TileAccDtorFn       = void(__fastcall*)(void* acc);
    using TileAccLockAllFn    = int32_t(__fastcall*)(void* acc, int32_t mode);
    using TileAccSeekFn       = int32_t(__fastcall*)(void* acc, int32_t x, int32_t y);
    using TileIterCtorAllFn   = void(__fastcall*)(void* it, void* acc, int32_t mode);
    using TileIterNextFn      = int32_t(__fastcall*)(void* it, int32_t* out_rect);
    using TrackGetLayerFn     = BoostSharedPtr*(__fastcall*)(void* track, BoostSharedPtr* out_sp);
    using PwStrEqFn           = int32_t(__fastcall*)(const void* a, const void* b, int32_t ignore_case);
    using ClipGetSpeedFn      = double(__fastcall*)(const void* clip);
    using GetMainToolMgrFn    = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_tm_sp);
    using GetVariantMgrFn     = BoostSharedPtr*(__fastcall*)(void* tm, BoostSharedPtr* out_vm_sp);
    using FindNodeByUuidFn    = BoostSharedPtr*(__fastcall*)(void* vm, BoostSharedPtr* out_node_sp, const uint8_t* uuid16, int32_t check_disabled);
    using NodeGetVDataFn      = BoostSharedPtr*(__fastcall*)(void* node, BoostSharedPtr* out_vdata_sp);

    void init(uint8_t* exe_base, SelectSubToolFn* orig_select_ptr, const TurboCustomActionCallbacks* custom_cbs = nullptr) noexcept {
        exe_base_        = exe_base;
        orig_select_ptr_ = orig_select_ptr;
        if (custom_cbs) custom_cbs_ = *custom_cbs;
        if (exe_base) {
            fn_get_main_tm_      = g_sym_table.helper_fn<GetMainToolMgrFn>("PWToolManager::GetMainToolMgr");
            fn_get_vm_           = g_sym_table.helper_fn<GetVariantMgrFn>("PWToolManager::GetVariantMgr");
            fn_find_uuid_        = g_sym_table.helper_fn<FindNodeByUuidFn>("PWToolManager::FindNodeByUuid");
            fn_node_vdata_       = g_sym_table.helper_fn<NodeGetVDataFn>("SubToolNode::GetVData");
            fn_cmd_dispatch_     = g_sym_table.helper_fn<CmdDispatchFn>("Cmd::Dispatch");
            fn_menu_get_         = g_sym_table.helper_fn<MenuMgrGetMenuFn>("PWMenuMgr::GetMenu");
            fn_menu_get_root_    = g_sym_table.helper_fn<MenuMgrGetRootFn>("PWMenuMgr::GetRootMenu");
            fn_menu_find_evt_    = g_sym_table.helper_fn<MenuFindByEvtFn>("PWMenu::FindItemByEventId");
            fn_set_cmd_toggle_   = g_sym_table.helper_fn<SetCmdToggleFn>("DockWindowManager::SetPalVis");
            fn_evtid_rev_        = g_sym_table.helper_fn<EvtIdReverseFn>("EvtId::ReverseLookup");
            fn_str_def_          = g_sym_table.helper_fn<PWStrDefCtorFn>("PWString::CtorDefault");
            fn_str_utf16_        = g_sym_table.helper_fn<PWStrUtf16Fn>("PWString::AssignUtf16");
            fn_str_dtor_         = g_sym_table.helper_fn<PWStrDtorFn>("PWString::Dtor");
            fn_menu_sub_         = g_sym_table.helper_fn<MenuItemGetSubFn>("PWMenuItem::GetSubMenu");
            fn_get_active_cm_    = g_sym_table.helper_fn<GetActiveCmFn>("URApp::GetActiveCanvasModel");
            fn_acc_ctor_         = g_sym_table.helper_fn<TileAccCtorFn>("TileAcc::Ctor");
            fn_acc_dtor_         = g_sym_table.helper_fn<TileAccDtorFn>("TileAcc::Dtor");
            fn_acc_lock_all_     = g_sym_table.helper_fn<TileAccLockAllFn>("TileAcc::LockAll");
            fn_acc_seek_         = g_sym_table.helper_fn<TileAccSeekFn>("TileAcc::Seek");
            fn_iter_ctor_all_    = g_sym_table.helper_fn<TileIterCtorAllFn>("TileIter::CtorAll");
            fn_iter_next_        = g_sym_table.helper_fn<TileIterNextFn>("TileIter::Next");
            fn_track_get_layer_  = g_sym_table.helper_fn<TrackGetLayerFn>("PWTrack::GetLayer");
            fn_pwstr_eq_         = g_sym_table.helper_fn<PwStrEqFn>("PWString::Equals");
            fn_clip_speed_       = g_sym_table.helper_fn<ClipGetSpeedFn>("PWClip::GetSpeed");
            cel_param_name_      = g_sym_table.global_ptr<const void>("g_cel_param_name");
            // Verified CSP 5.2.1.0 helpers (guarded by version/map check):
            if (g_sym_table.map_loaded()) {
                fn_evtid_lookup_  = reinterpret_cast<EvtIdLookupFn>(exe_base + 0x1B601C0ULL);
                if (!fn_evtid_rev_)       fn_evtid_rev_       = reinterpret_cast<EvtIdReverseFn>(exe_base + 0x1A097E0ULL);
                if (!fn_menu_get_root_)   fn_menu_get_root_   = reinterpret_cast<MenuMgrGetRootFn>(exe_base + 0x1E8A00ULL);
                if (!fn_menu_find_evt_)   fn_menu_find_evt_   = reinterpret_cast<MenuFindByEvtFn>(exe_base + 0x1A6FE40ULL);
                if (!fn_set_cmd_toggle_)  fn_set_cmd_toggle_  = reinterpret_cast<SetCmdToggleFn>(exe_base + 0x1CC0A80ULL);
                if (!fn_track_get_layer_) fn_track_get_layer_ = reinterpret_cast<TrackGetLayerFn>(exe_base + 0x3796D10ULL);
                if (!fn_pwstr_eq_)        fn_pwstr_eq_        = reinterpret_cast<PwStrEqFn>(exe_base + 0x2187EB0ULL);
                if (!fn_clip_speed_)      fn_clip_speed_      = reinterpret_cast<ClipGetSpeedFn>(exe_base + 0x215E010ULL);
                if (!cel_param_name_)     cel_param_name_     = reinterpret_cast<const void*>(exe_base + 0x60432D8ULL);
                fn_menu_item_evt_ = reinterpret_cast<MenuItemGetEvtFn>(exe_base + 0x1A99870ULL);
                fn_get_tl_ctrl_   = reinterpret_cast<GetTlCtrlFn>(exe_base + 0x14E3160ULL);
                fn_tl_set_frame_  = reinterpret_cast<TlSetFrameFn>(exe_base + 0x2BBD1F0ULL);
                fn_tl_get_frame_  = reinterpret_cast<TlGetFrameFn>(exe_base + 0x2BAB710ULL);
                fn_act_set_cnt_   = reinterpret_cast<ActionSetCountFn>(exe_base + 0x26076F0ULL);
                fn_act_set_at_    = reinterpret_cast<ActionSetGetAtFn>(exe_base + 0x3115870ULL);
                fn_run_auto_act_  = reinterpret_cast<RunAutoActionFn>(exe_base + 0x2BE7300ULL);
            }
        }
        paths::ensure_actions_dir();
        load_or_seed_defaults();
        configure_palette_host(exe_base);
    }

    bool register_native_palette_before_workspace(void* ur_app) noexcept {
        configure_palette_host(exe_base_);
        const bool ok_studio = palette_host_.register_native_palette_before_workspace(ur_app);
        const bool ok_my     = my_actions_host_.register_native_palette_before_workspace(ur_app);
        return ok_studio || ok_my;
    }

    void on_after_first_workspace_applied() noexcept {
        palette_host_.on_after_first_workspace_applied();
        my_actions_host_.on_after_first_workspace_applied();
    }

    void sync_if_native_ready() noexcept {
        palette_host_.sync_if_native_ready();
        my_actions_host_.sync_if_native_ready();
    }

    bool get_docked_clip_rect(HWND target_hwnd, RECT& out_rc) const noexcept {
        return palette_host_.get_docked_clip_rect(target_hwnd, out_rc);
    }

    bool get_my_actions_clip_rect(HWND target_hwnd, RECT& out_rc) const noexcept {
        return my_actions_host_.get_docked_clip_rect(target_hwnd, out_rc);
    }

    void flush_pending_resize_paint(HWND blit_hwnd) noexcept {
        palette_host_.flush_pending_resize_paint(blit_hwnd);
        my_actions_host_.flush_pending_resize_paint(blit_hwnd);
    }

    bool is_child_edit_hwnd(HWND h) const noexcept {
        return palette_host_.is_child_edit_hwnd(h) || my_actions_host_.is_child_edit_hwnd(h);
    }

    bool is_studio_hwnd(HWND h) const noexcept {
        if (!h) return false;
        HWND sh = studio_hwnd_.load(std::memory_order_acquire);
        return sh != nullptr && (h == sh || IsChild(sh, h));
    }

    // Feature 13 (v3.7.31/v3.7.32, Experimental): Timeline <-> Layer Cel Selection Parity!
    // Must be scheduled POST-DISPATCH (via PostMessageW to msg_hwnd_) from PreTranslateMessage so CSP's
    // DispatchMessageW(WM_LBUTTONUP) -> PWTimeLineView::OnLButtonUp (0x1432BD2A0) -> 0x142BBAA10 / 0x142BB9A50
    // has ALREADY committed marquee/range/clip selection BEFORE we read Timeline state!
    void on_timeline_parity_pointer_down() noexcept {
        actions_dsl::timeline_parity_on_pointer_down(parity_state_);
    }

    bool is_timeline_parity_reconciling() const noexcept {
        if (!parity_enabled_.load(std::memory_order_relaxed)) return false;
        const uint64_t until = parity_state_.reconcile_until_ms;
        return until != 0 && GetTickCount64() <= until;
    }

    void schedule_timeline_parity_sync(
        bool     feature_enabled,
        bool     arm_followup_timer = false,
        uint32_t followup_ms        = 55u
    ) noexcept {
        if (!feature_enabled) {
            if (parity_enabled_.exchange(false, std::memory_order_acq_rel)) {
                pending_parity_sync_.store(false, std::memory_order_release);
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh && IsWindow(mh)) KillTimer(mh, kTimerTimelineParity);
                sync_timeline_to_layer_selection_on_ui_thread(false);
            }
            return;
        }
        parity_enabled_.store(true, std::memory_order_release);
        ensure_msg_window();
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (!mh || !IsWindow(mh)) return;
        if (!pending_parity_sync_.exchange(true, std::memory_order_acq_rel)) {
            PostMessageW(mh, kMsgSyncTimelineParity, 0, 0);
        }
        if (arm_followup_timer) {
            SetTimer(mh, kTimerTimelineParity, followup_ms, nullptr);
        }
    }

    // Native CSP Play/Stop command dispatcher ("animationplaystop") so PlaybackScrubEngine resumes
    // through CSP's official PlayMgr::Start (keeping [PlayMgr + 0x78] and the Play/Stop button synced).
    bool trigger_native_play_stop_command() const noexcept {
        return dispatch_evtid_by_ascii("742DEA58-ED6B-4402-BC11-20DFC6D08040", "animationplaystop");
    }

    void sync_timeline_to_layer_selection_on_ui_thread(bool feature_enabled) noexcept {
        if (!feature_enabled) {
            parity_state_ = actions_dsl::TimelineParityState{};
            last_parity_synced_ptrs_.clear();
            return;
        }
        if (!exe_base_ || !g_sym_table.map_loaded() || !fn_get_tl_ctrl_) return;
        if (internal_setting_state_.load(std::memory_order_acquire)) return;
        if (in_action_exec_.load(std::memory_order_acquire) > 0) return;

        BoostSharedPtr cm{ nullptr, nullptr };
        if (!acquire_active_cm_seh(cm) || !cm.ptr) return;

        TimelineCelSelectionSnapshot tl_snap{};
        collect_timeline_selected_cels_521_sp(cm.ptr, tl_snap, true /*include_non_cel_tracks*/);

        const uint64_t now_ms = GetTickCount64();
        const auto action = actions_dsl::evaluate_timeline_parity_step(
            parity_state_, tl_snap.fingerprint, tl_snap.cels.size(), now_ms, 350ULL
        );
        if (action == actions_dsl::TimelineParityAction::Noop) {
            release_sp_seh(cm);
            return;
        }

        if (action == actions_dsl::TimelineParityAction::SyncMulti ||
            action == actions_dsl::TimelineParityAction::ReconcileMulti) {
            const std::vector<BoostSharedPtr> lp_sel = collect_selected_layers_521_sp(L"", false /*include_timeline*/);
            std::unordered_map<void*, bool> want_set;
            want_set.reserve(tl_snap.cels.size());
            for (const auto& c : tl_snap.cels) {
                if (c.ptr) want_set[c.ptr] = true;
            }
            bool exact_match = true;
            size_t lp_selected_count = 0;
            for (const auto& l : lp_sel) {
                if (!is_live_sp_521_seh(l) || !is_layer_selected_521_seh(l.ptr)) continue;
                ++lp_selected_count;
                if (want_set.find(l.ptr) == want_set.end()) { exact_match = false; break; }
            }
            if (exact_match && lp_selected_count != want_set.size()) {
                exact_match = false;
            }
            if (!exact_match) {
                std::vector<BoostSharedPtr> to_select;
                std::vector<BoostSharedPtr> to_deselect;
                for (const auto& c : tl_snap.cels) {
                    if (is_live_sp_521_seh(c) && !is_layer_selected_521_seh(c.ptr)) {
                        to_select.push_back(c);
                    }
                }
                for (const auto& l : lp_sel) {
                    if (is_live_sp_521_seh(l) &&
                        is_layer_selected_521_seh(l.ptr) &&
                        want_set.find(l.ptr) == want_set.end()) {
                        to_deselect.push_back(l);
                    }
                }
                if (!to_select.empty() || !to_deselect.empty()) {
                    internal_setting_state_.store(true, std::memory_order_release);
                    apply_layer_multi_select_521_seh(
                        exe_base_, cm.ptr,
                        to_select.empty() ? nullptr : to_select.data(), to_select.size(),
                        to_deselect.empty() ? nullptr : to_deselect.data(), to_deselect.size()
                    );
                    internal_setting_state_.store(false, std::memory_order_release);
                    const wchar_t* src_lbl = L"keyframes";
                    const int src_bits =
                        (tl_snap.from_range ? 1 : 0) +
                        (tl_snap.kf_frames_count > 0 || tl_snap.non_af_kf_count > 0 ? 1 : 0) +
                        (tl_snap.from_clips ? 1 : 0);
                    if (src_bits > 1) src_lbl = L"mixed";
                    else if (tl_snap.from_clips) src_lbl = L"clips";
                    else if (tl_snap.from_range) src_lbl = L"range";
                    wchar_t lbuf[224]{};
                    std::swprintf(
                        lbuf, 224, L"%ls %zu Timeline layers -> Layer Palette (src=%ls, +sel=%zu, -desel=%zu)",
                        (action == actions_dsl::TimelineParityAction::ReconcileMulti) ? L"Reconciled" : L"Synced",
                        tl_snap.cels.size(),
                        src_lbl,
                        to_select.size(), to_deselect.size()
                    );
                    log_action_event(L"TL_LAYER_PARITY", lbuf);
                }
            }
            last_parity_synced_ptrs_.clear();
            for (const auto& c : tl_snap.cels) {
                if (c.ptr) last_parity_synced_ptrs_.push_back(c.ptr);
            }
        } else if (action == actions_dsl::TimelineParityAction::CollapseToSingle) {
            // Transitioned from Timeline multi-selection back to a single Timeline item:
            // If Layer Palette still holds ONLY our previously parity-synced multi-set, collapse cleanly to that single item!
            const std::vector<BoostSharedPtr> lp_sel = collect_selected_layers_521_sp(L"", false /*include_timeline*/);
            if (lp_sel.size() >= 2 && !last_parity_synced_ptrs_.empty()) {
                bool all_prev_synced = true;
                for (const auto& l : lp_sel) {
                    if (!is_live_sp_521_seh(l) || !is_layer_selected_521_seh(l.ptr)) continue;
                    if (std::find(last_parity_synced_ptrs_.begin(), last_parity_synced_ptrs_.end(), l.ptr) == last_parity_synced_ptrs_.end()) {
                        all_prev_synced = false;
                        break;
                    }
                }
                if (all_prev_synced) {
                    std::vector<BoostSharedPtr> to_select;
                    std::vector<BoostSharedPtr> to_deselect;
                    if (!tl_snap.cels.empty() && is_live_sp_521_seh(tl_snap.cels[0]) && !is_layer_selected_521_seh(tl_snap.cels[0].ptr)) {
                        to_select.push_back(tl_snap.cels[0]);
                    }
                    for (const auto& l : lp_sel) {
                        if (is_live_sp_521_seh(l) &&
                            is_layer_selected_521_seh(l.ptr) &&
                            (tl_snap.cels.empty() || l.ptr != tl_snap.cels[0].ptr)) {
                            to_deselect.push_back(l);
                        }
                    }
                    if (!to_select.empty() || !to_deselect.empty()) {
                        internal_setting_state_.store(true, std::memory_order_release);
                        apply_layer_multi_select_521_seh(
                            exe_base_, cm.ptr,
                            to_select.empty() ? nullptr : to_select.data(), to_select.size(),
                            to_deselect.empty() ? nullptr : to_deselect.data(), to_deselect.size()
                        );
                        internal_setting_state_.store(false, std::memory_order_release);
                    }
                }
            }
            last_parity_synced_ptrs_.clear();
        } else if (action == actions_dsl::TimelineParityAction::ResetPrevMulti) {
            last_parity_synced_ptrs_.clear();
        }

        release_sp_seh(cm);
    }

    void rebind_palette_symbols(uint8_t* exe_base) noexcept {
        exe_base_ = exe_base;
        configure_palette_host(exe_base);
        palette_host_.hot_upgrade_from_env();
        my_actions_host_.hot_upgrade_from_env();
    }

    void set_custom_callbacks(const TurboCustomActionCallbacks& cbs) noexcept {
        std::lock_guard<std::mutex> lk(mtx_);
        custom_cbs_ = cbs;
    }

    // Auto-import existing Auto-Tool Switch INI rules once (never re-imports after user renames or deletes!)
    void auto_import_existing_tool_rules(const std::vector<ToolAssignmentRule>& rules) {
        if (rules.empty() || library_read_only_.load(std::memory_order_acquire)) return;
        if (GetPrivateProfileIntW(L"meta", L"auto_imported", 0, actions_ini_path()) != 0) return;
        std::vector<ExpandedAutoAction> copy;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto& a : actions_) {
                if (a.name == L"Imported Auto-Tool Switch Rules" ||
                    a.description.find(L"Auto-imported from your csp_turbo.ini") != std::wstring::npos) {
                    WritePrivateProfileStringW(L"meta", L"auto_imported", L"1", actions_ini_path());
                    return;
                }
            }
            ExpandedAutoAction imp = actions_dsl::import_auto_tool_rules_to_action(rules);
            if (imp.blocks.empty()) return;
            actions_.insert(actions_.begin(), std::move(imp));
            copy = actions_;
        }
        save_actions_to_ini(copy, actions_ini_path(), true);
    }

    static std::vector<ExpandedAutoAction> make_beginner_starter_templates() {
        std::vector<ExpandedAutoAction> out;
        // Template 1: Natural-Language Auto-Switch Tool + Layer Search (replaces Auto-Tool Switch!)
        {
            ExpandedAutoAction a;
            a.name        = L"Auto-Switch Tool by Layer";
            a.description = L"Switches sub-tool automatically by layer name list, wildcard, or parent folder (respects manual overrides).";
            a.enabled     = true;
            a.trigger     = ActionTriggerKind::OnLayerSelected;
            a.blocks = {
                { ActionBlockKind::If,            0, L"layer.name_or_parent", L"any_of",   L"Line, Ink, Pen" },
                { ActionBlockKind::SwitchSubTool, 1, L"",                     L"",         L"LO Pen" },
                { ActionBlockKind::ElseIf,        0, L"layer.name",           L"wildcard", L"*Shadow*" },
                { ActionBlockKind::SwitchSubTool, 1, L"",                     L"",         L"Soft Airbrush" },
                { ActionBlockKind::ElseIf,        0, L"layer.kind",           L"equals",   L"Vector" },
                { ActionBlockKind::SwitchSubTool, 1, L"",                     L"",         L"G-pen" },
            };
            out.push_back(std::move(a));
        }
        // Template 2: Safe Batch Clean Empty Layers + Redo Recovery + History Snapshot
        {
            ExpandedAutoAction a;
            a.name        = L"Safe Clean Empty Layers";
            a.description = L"Bookmarks Redo Recovery, saves a Running History snapshot, then scans for empty layers with AVX2.";
            a.enabled     = true;
            a.trigger     = ActionTriggerKind::ManualHotkey;
            a.hotkey      = L"Ctrl+Alt+1";
            a.blocks = {
                { ActionBlockKind::UndoGroup,              0, L"Clean Empty Layers", L"", L"" },
                { ActionBlockKind::TurboRedoRecovery,      1, L"bookmark",           L"", L"Before Clean Empty" },
                { ActionBlockKind::TurboHistoryCheckpoint, 1, L"Before Clean Empty", L"", L"" },
                { ActionBlockKind::SetVar,                 1, L"removed",            L"=", L"0" },
                { ActionBlockKind::ForEachLayer,           1, L"layer",              L"folder", L"Raster" },
                { ActionBlockKind::If,                     2, L"layer.is_empty",     L"is_true", L"" },
                { ActionBlockKind::SetVar,                 3, L"removed",            L"=", L"$removed + 1" },
                { ActionBlockKind::LogNote,                3, L"",                   L"", L"Empty layer: $layer.name" },
                { ActionBlockKind::LogNote,                1, L"",                   L"", L"Finished scan: $removed empty layers" },
            };
            out.push_back(std::move(a));
        }
        // Template 3: Recorded Shadow Setup (Nested If + Snapshot)
        {
            ExpandedAutoAction a;
            a.name        = L"Clipped Shadow Setup";
            a.description = L"Saves checkpoint, creates layer, and applies Multiply/45%/Clip unless layer name contains Flat.";
            a.enabled     = true;
            a.trigger     = ActionTriggerKind::ManualHotkey;
            a.hotkey      = L"Ctrl+Alt+2";
            a.blocks = {
                { ActionBlockKind::TurboHistoryCheckpoint, 0, L"Before Shadow Setup", L"", L"" },
                { ActionBlockKind::CspMenuCommand,         0, L"New Raster Layer",    L"", L"", false, true },
                { ActionBlockKind::If,                     0, L"layer.name",          L"not_contains", L"Flat" },
                { ActionBlockKind::LayerOp,                1, L"blend",               L"", L"Multiply", false, true },
                { ActionBlockKind::LayerOp,                1, L"clip",                L"", L"On",       false, true },
                { ActionBlockKind::SwitchSubTool,          0, L"",                    L"", L"Soft Airbrush", false, true },
            };
            out.push_back(std::move(a));
        }
        // Template 4: Animation Cel Fill Prep + Temporary Timeline Loop
        {
            ExpandedAutoAction a;
            a.name        = L"Animation Cel Prep + Temp Loop";
            a.description = L"Finds Fill layer per cel, logs progress, and sets a 4-frame temporary playback loop.";
            a.enabled     = true;
            a.trigger     = ActionTriggerKind::ManualHotkey;
            a.blocks = {
                { ActionBlockKind::ForEachCel,            0, L"frame", L"1", L"12" },
                { ActionBlockKind::TimelineOp,            1, L"jump",  L"",  L"$frame" },
                { ActionBlockKind::FindLayer,             1, L"Fill",  L"contains", L"folder|closest|skip" },
                { ActionBlockKind::LogNote,               1, L"",      L"",  L"Prepared frame $frame" },
                { ActionBlockKind::TurboTempTimelineLoop, 0, L"around_playhead", L"", L"4" },
            };
            out.push_back(std::move(a));
        }
        return out;
    }

    void load_or_seed_defaults() {
        bool file_missing = false;
        const wchar_t* ini_path = actions_ini_path();
        std::vector<ExpandedAutoAction> loaded = load_actions_from_ini(ini_path, &file_missing);
        if (loaded.empty()) {
            if (file_missing) {
                library_read_only_.store(false, std::memory_order_release);
                loaded = make_beginner_starter_templates();
                save_actions_to_ini(loaded, ini_path);
            } else {
                // File exists on disk but failed to read/parse (locked, corrupt, or oversized):
                // lock auto-writes for this session, preserve original untouched, and copy to .unreadable.bak.
                library_read_only_.store(true, std::memory_order_release);
                if (ini_path && ini_path[0]) {
                    const std::wstring bak = std::wstring(ini_path) + L".unreadable.bak";
                    CopyFileW(ini_path, bak.c_str(), TRUE);
                }
            }
        } else {
            library_read_only_.store(false, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            actions_ = std::move(loaded);
            refresh_key_trigger_flags_locked();
        }
    }

    std::vector<ExpandedAutoAction> get_actions() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return actions_;
    }

    void set_actions_in_memory(const std::vector<ExpandedAutoAction>& acts) {
        std::lock_guard<std::mutex> lk(mtx_);
        actions_ = acts;
        refresh_key_trigger_flags_locked();
    }

    void notify_ui_lists_changed(HWND skip_hwnd = nullptr) noexcept {
        HWND sh = studio_hwnd_.load(std::memory_order_acquire);
        if (sh && sh != skip_hwnd && IsWindow(sh)) PostMessageW(sh, WM_APP + 0x73, 0, 0);
        HWND mh = my_actions_hwnd_.load(std::memory_order_acquire);
        if (mh && mh != skip_hwnd && IsWindow(mh)) PostMessageW(mh, WM_APP + 0x73, 0, 0);
    }

    void set_actions_and_save(const std::vector<ExpandedAutoAction>& acts, HWND origin_hwnd = nullptr) {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            actions_ = acts;
            refresh_key_trigger_flags_locked();
        }
        paths::ensure_actions_dir();
        // Any explicit user save/delete marks auto_imported=1 permanently so deleted imported
        // actions can never reappear on reload or restart!
        save_actions_to_ini(acts, actions_ini_path(), true);
        notify_ui_lists_changed(origin_hwnd);
    }

    void query_status_text(wchar_t* out_buf, size_t cap) const noexcept {
        if (!out_buf || cap == 0) return;
        try {
            std::lock_guard<std::mutex> lk(mtx_);
            const size_t total = actions_.size();
            size_t enabled_cnt = 0;
            for (const auto& a : actions_) if (a.enabled) ++enabled_cnt;
            if (recorder_.active) {
                std::swprintf(out_buf, cap, L"RECORDING (%u steps captured) | %u/%u actions active",
                              static_cast<unsigned>(recorder_.captured.size()),
                              static_cast<unsigned>(enabled_cnt), static_cast<unsigned>(total));
            } else {
                std::swprintf(out_buf, cap, L"%u/%u actions active | Last run: %u steps",
                              static_cast<unsigned>(enabled_cnt), static_cast<unsigned>(total),
                              static_cast<unsigned>(last_run_steps_.load(std::memory_order_relaxed)));
            }
        } catch (...) {
            out_buf[0] = L'\0';
        }
    }

    // CSP-Style Recorder live controls (callable from docked panel OR Studio!)
    bool toggle_recording(size_t target_action_idx = 0) {
        std::wstring toast;
        bool now_recording = false;
        bool should_save = false;
        std::vector<ExpandedAutoAction> save_copy;
        if (is_recording_fast()) { // a change made just before Stop still counts
            rec_flush_pending();
            rec_log_flush(true);
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (recorder_.active) {
                const size_t tidx = std::min(recorder_.target_action_idx, actions_.empty() ? 0u : actions_.size() - 1);
                size_t committed = 0;
                if (tidx < actions_.size()) {
                    // Never turns the recording into an "on layer select" rule by itself: the steps stay as they were done.
                    committed = recorder_.commit_into(actions_[tidx], false);
                }
                recorder_.stop();
                recording_active_.store(false, std::memory_order_release);
                rec_baseline_.valid = false;
                if (committed > 0) {
                    save_copy = actions_;
                    should_save = true;
                    toast = L"Recorded " + std::to_wstring(committed) + L" steps into \"" + actions_[tidx].name + L"\"";
                } else {
                    toast = L"Recording stopped (0 steps captured)";
                }
                now_recording = false;
            } else {
                const size_t tidx = std::min(target_action_idx, actions_.empty() ? 0u : actions_.size() - 1);
                const size_t cur  = (tidx < actions_.size()) ? actions_[tidx].blocks.size() : 0;
                recorder_.start(tidx, cur);
                recording_active_.store(true, std::memory_order_release);
                toast = L"Recording CSP steps... perform actions in CSP, then click Stop";
                now_recording = true;
            }
        }
        log_action_event(now_recording ? L"REC_START" : L"REC_STOP", toast);
        if (now_recording) {
            ensure_msg_window();
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            rec_tid_   = (mh && IsWindow(mh)) ? GetWindowThreadProcessId(mh, nullptr) : GetCurrentThreadId();
            rec_scope_ = RecScope{};
            capture_recorder_baseline();
            rec_sync_tool();
            if (mh && IsWindow(mh)) SetTimer(mh, kTimerRecorderPoll, 120, nullptr);
        } else {
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh && IsWindow(mh)) KillTimer(mh, kTimerRecorderPoll);
        }
        if (should_save) {
            paths::ensure_actions_dir();
            save_actions_to_ini(save_copy, actions_ini_path(), true);
        }
        if (toast_enabled_.load(std::memory_order_relaxed)) show_subtle_toast(toast);
        notify_ui_lists_changed();
        return now_recording;
    }

    bool is_recording_fast() const noexcept {
        return recording_active_.load(std::memory_order_acquire);
    }

    bool is_recording() const noexcept {
        return recording_active_.load(std::memory_order_acquire);
    }

    static bool read_layer_sp_pod_seh(const BoostSharedPtr* sp, BoostSharedPtr& out_sp) noexcept {
        out_sp = BoostSharedPtr{ nullptr, nullptr };
        if (!sp) return false;
        __try {
            out_sp = *sp;
            return out_sp.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = BoostSharedPtr{ nullptr, nullptr };
            return false;
        }
    }

    // Hook callback from PWLayerManager::SetCurrentLayer (CSP 5.2.1.0 @ 0x2349C30)
    void on_layer_selected_event(const BoostSharedPtr* layer_byval, DWORD ui_tid, bool enabled) noexcept {
        BoostSharedPtr safe_sp{ nullptr, nullptr };
        if (!read_layer_sp_pod_seh(layer_byval, safe_sp)) return;
        if (ui_tid != 0 && GetCurrentThreadId() != ui_tid) return;
        if (CrashShieldRegistry::get().is_tripped(ShieldEngine::ExpandedActions)) return;
        (void)crash_shield_call(ShieldEngine::ExpandedActions, "eaa_layer_sel", [&]() {
            on_layer_selected_event_impl(&safe_sp, enabled);
        });
    }

    void on_layer_selected_event_impl(const BoostSharedPtr* layer_byval, bool enabled) {
        if (!layer_byval || !layer_byval->ptr) return;
        // Never overwrite last_layer_* or fire regular layer triggers for Light Table proxy layers
        // (children of doc_root matching 0x1424E2B70) or doc_root itself.
        if (is_light_table_layer_521_seh(layer_byval->ptr)) return;
        if (custom_cbs_.get_active_doc_root_sp_fn) {
            void* doc_root = nullptr;
            void* doc_root_ctrl = nullptr;
            if (custom_cbs_.get_active_doc_root_sp_fn(&doc_root, &doc_root_ctrl) &&
                doc_root && layer_byval->ptr == doc_root) {
                return;
            }
        }

        LayerSnapshot snap{};
        std::wstring parent_name;
        if (!read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(layer_byval->ptr), snap, &parent_name)) return;
        if (!snap.uuid.valid()) return;

        bool   was_recording = false;
        size_t rec_idx       = actions_dsl::ActionRecorder::kNoStep;
        const bool is_internal = internal_selecting_layer_.load(std::memory_order_acquire);
        // A selection a command or an action makes is part of that step, not one of its own.
        const bool rec_layer = !is_internal && rec_ready() && rec_scope_.depth == 0 && in_action_exec_.load(std::memory_order_relaxed) == 0;
        if (rec_layer) {
            rec_flush_pending();
            rec_log_flush(true);
        }
        {
            std::lock_guard<std::mutex> lk(mtx_);
            const bool rec_active = (rec_layer && recorder_.active && !recorder_.paused);
            if (snap.uuid == last_layer_uuid_ && !rec_active && !is_internal) return;
            last_layer_uuid_        = snap.uuid;
            last_layer_snap_        = snap;
            last_layer_parent_name_ = parent_name;
            last_layer_ptr_         = layer_byval->ptr;
            last_layer_ctrl_        = layer_byval->ctrl;
            if (!is_internal) {
                // New layer selected by user -> clear manual tool override lock (keep_until_next_layer!)
                manual_override_active_ = false;
            }
            if (rec_active) {
                const size_t before = recorder_.captured.size();
                rec_idx = recorder_.record_layer_select(snap.name, layer_kind_label(static_cast<int32_t>(snap.kind)));
                was_recording = (recorder_.captured.size() > before);
            }
        }
        if (is_internal) return;
        if (was_recording) {
            capture_recorder_baseline();
            rec_note_step(rec_idx);
            return;
        }
        if (is_recording()) {
            if (rec_layer) capture_recorder_baseline();
            return;
        }
        if (!enabled) return;

        ensure_msg_window();
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && IsWindow(mh) && !pending_layer_trigger_.exchange(true, std::memory_order_acq_rel)) {
            PostMessageW(mh, kMsgFireTrigger, static_cast<WPARAM>(ActionTriggerKind::OnLayerSelected), 0);
        }
    }

    struct ToolHistoryEntry {
        std::wstring uuid_hex;
        std::wstring name;
        bool         from_modifier = false; // true if switched while Alt/Ctrl/Shift/Space or CSP modifier-shift was active!
    };

    static bool same_tool_entry(const ToolHistoryEntry& a, const ToolHistoryEntry& b) noexcept {
        if (!a.uuid_hex.empty() && !b.uuid_hex.empty()) {
            return actions_dsl::lower_w(a.uuid_hex) == actions_dsl::lower_w(b.uuid_hex);
        }
        if (!a.name.empty() && !b.name.empty()) {
            return actions_dsl::lower_w(a.name) == actions_dsl::lower_w(b.name);
        }
        return false;
    }

    static void push_tool_entry_into(
        std::vector<ToolHistoryEntry>& hist,
        const std::wstring&            uuid_hex,
        const std::wstring&            name,
        bool                           from_modifier = false
    ) {
        if (uuid_hex.empty() && name.empty()) return;
        ToolHistoryEntry e{ uuid_hex, name, from_modifier };
        if (!hist.empty() && same_tool_entry(hist.back(), e)) {
            if (hist.back().uuid_hex.empty() && !e.uuid_hex.empty()) hist.back().uuid_hex = e.uuid_hex;
            if (hist.back().name.empty()     && !e.name.empty())     hist.back().name     = e.name;
            // Never downgrade an intentional non-modifier entry to modifier-only; upgrade if now intentional!
            if (!from_modifier) hist.back().from_modifier = false;
            return;
        }
        hist.push_back(std::move(e));
        if (hist.size() > 32) hist.erase(hist.begin());
    }

    // Walks tool history backward, skipping the currently active tool, duplicates, and (by default) temporary modifier tools!
    static bool pick_previous_tool_from_history(
        const std::vector<ToolHistoryEntry>& hist,
        int                                  steps_back,
        const ToolHistoryEntry&              cur,
        ToolHistoryEntry&                    out,
        bool                                 ignore_modifiers = true
    ) {
        out = {};
        if (hist.empty()) return false;
        const int want = std::clamp(steps_back, 1, 32);
        std::vector<ToolHistoryEntry> seen;
        seen.reserve(8);
        int found = 0;
        for (size_t ri = hist.size(); ri > 0; --ri) {
            const auto& cand = hist[ri - 1];
            if (cand.uuid_hex.empty() && cand.name.empty()) continue;
            if (ignore_modifiers && cand.from_modifier) continue;
            if ((!cur.uuid_hex.empty() || !cur.name.empty()) && same_tool_entry(cand, cur)) continue;
            bool dup = false;
            for (const auto& s : seen) {
                if (same_tool_entry(s, cand)) { dup = true; break; }
            }
            if (dup) continue;
            seen.push_back(cand);
            ++found;
            if (found == want) {
                out = cand;
                return true;
            }
        }
        return false;
    }

    // Checks CSP 5.2.1.0 PWToolManager's internal modifier-shift flags (verified in 0x2B11780 & 0x2B210C0)
    static bool is_tm_modifier_shifted_seh(void* tm_ptr) noexcept {
        if (!tm_ptr) return false;
        __try {
            const auto* p = reinterpret_cast<const uint8_t*>(tm_ptr);
            const int32_t m120 = *reinterpret_cast<const int32_t*>(p + 0x120);
            const int32_t m148 = *reinterpret_cast<const int32_t*>(p + 0x148);
            const int32_t m14C = *reinterpret_cast<const int32_t*>(p + 0x14C);
            const uint8_t m1A0 = *(p + 0x1A0);
            if ((m1A0 & 1u) != 0u) return true;
            if (m148 != 0 || m14C != 0) return true;
            if (m120 != 0 && m120 != 5) return true;
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool is_any_modifier_key_down_now() noexcept {
        return ((GetAsyncKeyState(VK_MENU)    & 0x8000) != 0) ||
               ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) ||
               ((GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0) ||
               ((GetAsyncKeyState(VK_SPACE)   & 0x8000) != 0);
    }

    bool is_modifier_tool_state_active_now() const noexcept {
        if (is_any_modifier_key_down_now()) return true;
        if (!fn_get_main_tm_) return false;
        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return false;
        const bool shifted = is_tm_modifier_shifted_seh(tm.ptr);
        release_sp_seh(tm);
        return shifted;
    }

    // Captures CSP's active non-modifier tool RIGHT BEFORE a modifier key (Alt/Ctrl/Shift/Space) shifts it (e.g. to Eyedropper)!
    void capture_base_tool_before_modifier() noexcept {
        if (!fn_get_main_tm_) return;
        try {
            BoostSharedPtr tm{ nullptr, nullptr };
            if (!call_get_main_tm_seh(tm) || !tm.ptr) return;
            const bool already_shifted = is_tm_modifier_shifted_seh(tm.ptr);
            std::wstring u, n;
            if (!already_shifted) {
                if (const uint8_t* node = read_cur_tool_node_seh(tm.ptr)) {
                    u = uuid16_to_hex(node + 0x80);
                    read_pwstring_safe(node + 0x90, n);
                }
            }
            release_sp_seh(tm);
            if (!already_shifted && (!u.empty() || !n.empty())) {
                std::lock_guard<std::mutex> lk(mtx_);
                push_tool_entry_into(tool_history_, u, n, false);
                tool_history_seeded_.store(true, std::memory_order_release);
            }
        } catch (...) {}
    }

    // Fast 1-atomic-load seed called before CSP's very first SelectSubTool so the initial active tool is captured too!
    void seed_tool_history_if_empty() noexcept {
        if (tool_history_seeded_.load(std::memory_order_acquire)) return;
        try {
            const bool mod_now = is_modifier_tool_state_active_now();
            std::wstring u;
            std::wstring n = get_current_tool_label_and_uuid(u);
            if (!u.empty() || !n.empty()) {
                std::lock_guard<std::mutex> lk(mtx_);
                push_tool_entry_into(tool_history_, u, n, mod_now);
                tool_history_seeded_.store(true, std::memory_order_release);
            }
        } catch (...) {}
    }

    // Hook callback from PWToolManager::SelectSubTool. `ok`: CSP accepted it. `picked`: during a click or a key press
    // (CSP also re-selects the current tool by itself).
    void on_manual_subtool_event(const std::wstring& uuid_hex, const std::wstring& tool_name, bool ok = true, bool picked = true) {
        if (!ok || internal_switching_.load(std::memory_order_acquire)) return;
        const bool mod_now = is_modifier_tool_state_active_now();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!uuid_hex.empty() || !tool_name.empty()) {
                push_tool_entry_into(tool_history_, uuid_hex, tool_name, mod_now);
                tool_history_seeded_.store(true, std::memory_order_release);
            }
            if (!mod_now) {
                manual_override_active_ = true; // Respect intentional manual tool pick until next layer click!
            }
        }
        if (is_recording_fast()) rec_check_tool(picked);
    }

    // CSP is inside SelectSubTool: the settings it announces belong to the new tool, nobody changed them.
    void set_in_tool_select(bool on) noexcept { rec_in_tool_select_ = on; }

    // ------------------------------------------------------------------------------------------------------------
    // Recording. CSP reports one user action several times: a command runs, inside it the layer selection changes, an
    // undo entry appears, a setting is announced. A RecScope covers everything that happens inside one command (or one of
    // the user's own actions, or one of CSP's auto actions), so it becomes one step. UI thread only.
    // ------------------------------------------------------------------------------------------------------------
    struct ResolvedEvtInfo {
        std::string  guid;
        std::string  ascii_lower;
        std::wstring menu_title;
        std::wstring replay_spec;
    };

    struct RecScope {
        int                      depth     = 0;
        bool                     tool_cmd  = false;  // changes the tool or a tool setting: those steps replace the command
        bool                     tool_step = false;  // ... and one was recorded
        bool                     has_block = false;  // record `block` instead of the command
        ActionBlock              block;
        std::vector<const void*> edits;              // undo entries CSP made meanwhile
        bool                     merged = false;     // ... or it merged the change into the entry before
    };

    bool rec_ready() const noexcept { return is_recording_fast() && GetCurrentThreadId() == rec_tid_; }

    // Before cmd: anything still waiting for the next poll becomes its own step first.
    void rec_flush_pending() {
        rec_check_tool(false);
        rec_poll_changes();
        rec_log_flush(false);
    }

    bool on_csp_command_enter(uint32_t evt_id) noexcept {
        if (evt_id == 0u || !rec_ready() || in_action_exec_.load(std::memory_order_relaxed) > 0 ||
            internal_dispatching_cmd_.load(std::memory_order_acquire)) {
            return false;
        }
        try {
            if (rec_scope_.depth > 0) { ++rec_scope_.depth; return true; }
            rec_flush_pending();
            RecScope s{};
            s.depth = 1;
            ResolvedEvtInfo info{};
            s.tool_cmd = resolve_evt_id_cached(evt_id, info) && rec_is_tool_command(info);
            rec_scope_ = std::move(s);
            return true;
        } catch (...) {
            return false;
        }
    }

    // One of the user's own Actions+ actions starts (idx: its place in the list; by_hand: Play or its shortcut, not a trigger).
    bool on_own_action_enter(const ExpandedAutoAction& act, size_t idx, bool by_hand) {
        if (!rec_ready() || in_action_exec_.load(std::memory_order_relaxed) > 0) return false;
        size_t target = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            target = recorder_.target_action_idx;
        }
        ActionBlock b{};
        b.kind = ActionBlockKind::CallSubAction;
        b.lhs  = act.name;
        // An action tied to holding or releasing a key makes no sense as a step; what it leaves behind is recorded instead.
        const bool as_step = by_hand && idx != target && !act.name.empty();
        if (!as_step) log_action_event(L"REC_SKIP", L"own action \"" + act.name + (idx == target ? L"\" is the one being recorded" : L"\" runs by itself"));
        rec_open_scope(as_step ? &b : nullptr);
        return true;
    }

    // CSP plays one of its own auto actions (palette, shortcut, command bar).
    bool on_csp_auto_action_enter(int32_t set_idx, int32_t act_idx) noexcept {
        if (!rec_ready() || in_action_exec_.load(std::memory_order_relaxed) > 0) return false;
        try {
            ActionBlock b{};
            b.kind = ActionBlockKind::RunCspAction;
            const bool named = read_auto_action_names(set_idx, act_idx, b.lhs, b.rhs);
            if (!named) log_action_event(L"REC_SKIP", L"auto action without a readable name");
            rec_open_scope(named ? &b : nullptr);
            return true;
        } catch (...) {
            return false;
        }
    }

    // Closes what the three functions above opened. evt_id: the command, 0 for the other two.
    void on_rec_scope_leave(uint32_t evt_id, bool ran) noexcept {
        if (rec_scope_.depth <= 0) return;
        try {
            // The command may have picked a tool without going through SelectSubTool.
            if (rec_scope_.depth == 1 && ran && rec_scope_.tool_cmd && !rec_scope_.tool_step) rec_check_tool(false);
        } catch (...) {}
        if (--rec_scope_.depth > 0) return;
        try {
            const RecScope s = std::move(rec_scope_);
            rec_scope_ = RecScope{};
            if (!rec_ready()) return;
            size_t idx = actions_dsl::ActionRecorder::kNoStep;
            if (ran && s.has_block) {
                std::lock_guard<std::mutex> lk(mtx_);
                idx = recorder_.push_block(s.block);
            } else if (ran && evt_id != 0u) {
                idx = rec_push_command(evt_id, s);
            }
            if (idx != actions_dsl::ActionRecorder::kNoStep) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (s.merged && s.edits.empty()) recorder_.share_top_edit({ idx });
                    for (const void* entry : s.edits) recorder_.link_edit({ idx }, entry);
                }
                rec_note_step(idx);
            }
            // What the command changed besides is part of it.
            capture_recorder_baseline();
            if (evt_id != 0u || s.has_block) rec_sync_tool();
        } catch (...) {}
    }

    // CSP put an entry on its undo history (is_new), or merged the change into the entry on top.
    void on_undo_entry_added(const void* entry, bool is_new) noexcept {
        if (!rec_ready()) return;
        try {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                recorder_.on_new_edit(is_new ? entry : nullptr);
            }
            if (rec_scope_.depth > 0) {
                if (!is_new) rec_scope_.merged = true;
                else if (rec_scope_.edits.size() < 256u) rec_scope_.edits.push_back(entry);
                return;
            }
            std::vector<size_t> steps = rec_poll_changes();
            std::lock_guard<std::mutex> lk(mtx_);
            std::erase_if(steps, [&](size_t idx) { return !recorder_.can_be_undone(idx); });
            if (steps.empty() && !recorder_.captured.empty()) {
                // The poll may have seen the new value before CSP committed it (dragging a slider).
                const size_t last = recorder_.captured.size() - 1;
                const auto&  b    = recorder_.captured[last];
                if (b.kind == ActionBlockKind::SetState && b.lhs.rfind(L"layer.", 0) == 0 && recorder_.awaits_edit(last) &&
                    last < recorder_.meta.size() && GetTickCount64() - recorder_.meta[last].touched_ms <= 3000ULL) {
                    steps.push_back(last);
                }
            }
            if (!is_new)             recorder_.share_top_edit(steps);
            else if (!steps.empty()) recorder_.link_edit(steps, entry); // else a brush stroke or the like: no step owns it
        } catch (...) {}
    }

    // Ctrl+Z / Ctrl+Y (or a jump in the History palette): `entries` went back or came back.
    void on_undo_entries_moved(const void* const* entries, size_t n, bool redo) noexcept {
        if (!rec_ready() || !entries) return;
        try {
            bool   changed = false;
            size_t left    = 0;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                for (size_t i = 0; i < n; ++i) {
                    changed |= redo ? recorder_.redo_edit(entries[i]) : recorder_.undo_edit(entries[i]);
                }
                left = recorder_.captured.size();
            }
            if (rec_scope_.depth == 0) capture_recorder_baseline();
            if (!changed) return;
            const std::wstring msg = (redo ? L"Redone step is back (" : L"Undone step removed (") + std::to_wstring(left) + L" steps)";
            log_action_event(redo ? L"REC_REDO" : L"REC_UNDO", msg);
            if (toast_enabled_.load(std::memory_order_relaxed)) show_subtle_toast(L"Rec: " + msg);
            rec_refresh_ui();
        } catch (...) {}
    }

    // CSP dropped its undo history: the steps stay, nothing can take them back any more.
    void on_undo_history_cleared() noexcept {
        if (!is_recording_fast()) return;
        std::lock_guard<std::mutex> lk(mtx_);
        recorder_.forget_all_edits();
    }

    void rec_open_scope(const ActionBlock* block) {
        ActionBlock copy = block ? *block : ActionBlock{}; // before the depth goes up: a copy can throw
        if (rec_scope_.depth > 0) {
            ++rec_scope_.depth;
        } else {
            rec_flush_pending();
            rec_scope_       = RecScope{};
            rec_scope_.depth = 1;
        }
        if (block && !rec_scope_.has_block) {
            rec_scope_.has_block = true;
            rec_scope_.block     = std::move(copy);
        }
    }

    void rec_refresh_ui() noexcept {
        HWND sh = studio_hwnd_.load(std::memory_order_acquire);
        if (sh && IsWindow(sh)) PostMessageW(sh, WM_APP + 0x73, 0, 0);
    }

    // Dragging a slider or a curve point changes one step many times a second: the log gets the first value, then at most
    // one line a second, and always the last value.
    void rec_log_step(size_t idx, const std::wstring& key, std::wstring line) {
        const uint64_t now = GetTickCount64();
        if (idx == rec_log_idx_ && key == rec_log_key_ && now - rec_log_ms_ < 1000ULL) {
            rec_log_wait_ = std::move(line);
            return;
        }
        rec_log_flush(true);
        log_action_event(L"REC", line);
        rec_log_idx_ = idx;
        rec_log_key_ = key;
        rec_log_ms_  = now;
    }
    void rec_log_flush(bool now_please) {
        if (rec_log_wait_.empty()) return;
        const uint64_t now = GetTickCount64();
        if (!now_please && now - rec_log_ms_ < 1000ULL) return;
        log_action_event(L"REC", rec_log_wait_);
        rec_log_wait_.clear();
        rec_log_ms_ = now;
    }

    // Shows and logs the step that was just added or changed.
    void rec_note_step(size_t idx) {
        std::wstring text, key;
        size_t total = 0;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (idx >= recorder_.captured.size()) return;
            ActionBlock b = recorder_.captured[idx];
            b.recorded = false;
            text  = actions_dsl::format_block_plain_english(b);
            key   = b.lhs;
            total = recorder_.captured.size();
        }
        rec_log_step(idx, key, std::to_wstring(idx + 1) + L": " + text);
        if (toast_enabled_.load(std::memory_order_relaxed)) show_subtle_toast(L"Rec (" + std::to_wstring(total) + L"): " + text);
        rec_refresh_ui();
    }

    // The tool in use, or false while a held key may be swapping it for a moment (Alt: eyedropper, Space: hand).
    bool rec_read_tool(std::wstring& u, std::wstring& n, std::wstring& g, bool allow_held_keys) const {
        u.clear(); n.clear(); g.clear();
        if (rec_test_) {
            if (rec_test_->key_held && !allow_held_keys) return false;
            u = rec_test_->tool_uuid; n = rec_test_->tool_name; g = rec_test_->tool_group;
            return !u.empty();
        }
        if (!fn_get_main_tm_ || (!allow_held_keys && is_any_modifier_key_down_now())) return false;
        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return false;
        auto pod = std::make_unique<LiveToolSnapshotPod>();
        const bool shifted = is_tm_modifier_shifted_seh(tm.ptr);
        if (!shifted) (void)read_live_tool_pod_seh(tm.ptr, *pod);
        release_sp_seh(tm);
        if (shifted) return false;
        bool has_uuid = false;
        for (const uint8_t c : pod->uuid16) has_uuid = has_uuid || c != 0u;
        if (!has_uuid && !pod->name[0]) return false;
        u = uuid16_to_hex(pod->uuid16);
        n = pod->name;
        g = pod->group[0] ? pod->group : pod->category;
        return true;
    }

    // Records the tool when it is another one than the recording knows. Also run by the timer: tools picked while a key is
    // held, and shortcuts that do not go through SelectSubTool.
    void rec_check_tool(bool picked) {
        if (!rec_ready() || in_action_exec_.load(std::memory_order_relaxed) > 0 ||
            internal_switching_.load(std::memory_order_acquire) || rec_in_tool_select_) return;
        if (rec_scope_.depth > 0 && !rec_scope_.tool_cmd) return;
        std::wstring u, n, g;
        if (!rec_read_tool(u, n, g, false)) return;
        size_t idx = actions_dsl::ActionRecorder::kNoStep;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!recorder_.active || recorder_.paused) return;
            if (u == rec_tool_uuid_) {
                // Picking the tool that is already active is worth a step only as the first tool of the recording.
                if (!picked) return;
                for (const auto& b : recorder_.captured) {
                    if (b.kind == ActionBlockKind::SwitchSubTool) return;
                }
            }
            rec_tool_uuid_ = u;
            idx = recorder_.record_tool_switch(u, n, g);
        }
        if (rec_scope_.depth > 0) rec_scope_.tool_step = true;
        rec_note_step(idx);
    }

    void rec_sync_tool() {
        std::wstring u, n, g;
        if (rec_read_tool(u, n, g, true)) rec_tool_uuid_ = u;
    }

    static bool rec_is_tool_command(const ResolvedEvtInfo& info) noexcept {
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        static constexpr const char* kGuidPw  = "E79C2AC5-BC3F-4838-9E87-F49B629F84B5";
        // "toolopacityplus", "toolbrushsize..."; and the per-tool commands CSP registers under other ids.
        return info.ascii_lower.find("tool") != std::string::npos || // also "togglelighttabletool"
               (_stricmp(info.guid.c_str(), kGuidCsp) != 0 && _stricmp(info.guid.c_str(), kGuidPw) != 0);
    }

    // CSP blend modes and colour tags without a name of their own are stored so that playback can read them.
    static std::wstring rec_blend_value(int32_t bm) {
        const std::wstring l = blend_mode_label(bm);
        return parse_blend_mode_name(l) == bm ? l : std::to_wstring(bm);
    }
    static std::wstring rec_quoted(const std::wstring& s) { return L"\"" + s + L"\""; } // text, not a formula ("A + B")

    // Unit tests drive the recorder with made-up CSP state.
    struct RecTestState {
        std::wstring tool_uuid, tool_name, tool_group;
        bool         key_held = false;
        uint64_t     layer = 1ULL;
        std::wstring layer_name;
        int32_t      layer_blend = 0, layer_opacity = 100;
        bool         layer_visible = true;
        uint8_t      main_r = 0, main_g = 0, main_b = 0;
    };
    void test_rec_begin(const RecTestState* st, size_t target) {
        rec_test_  = st;
        rec_tid_   = GetCurrentThreadId();
        rec_scope_ = RecScope{};
        {
            std::lock_guard<std::mutex> lk(mtx_);
            recorder_.start(target, 0);
            rec_baseline_.valid = false;
        }
        recording_active_.store(true, std::memory_order_release);
        capture_recorder_baseline();
        rec_sync_tool();
    }
    std::vector<ActionBlock> test_rec_end() {
        rec_flush_pending();
        std::lock_guard<std::mutex> lk(mtx_);
        std::vector<ActionBlock> out = recorder_.captured;
        recorder_.stop();
        recording_active_.store(false, std::memory_order_release);
        rec_test_ = nullptr;
        return out;
    }
    void test_rec_add_command(uint32_t evt_id, const char* guid, const char* ascii, const wchar_t* title) {
        ResolvedEvtInfo info{};
        info.guid = guid;
        info.ascii_lower = ascii;
        info.menu_title  = title;
        info.replay_spec = make_replay_spec(info, ascii);
        std::lock_guard<std::mutex> lk(mtx_);
        evt_rev_cache_[evt_id] = info;
    }
    void test_rec_tick() { rec_flush_pending(); }
    void test_rec_tool_setting(const std::wstring& key, const std::wstring& val) { rec_push_tool_setting(key, val, GetTickCount64()); }
    static void test_log(const std::wstring& msg) { log_action_event(L"TEST", msg); }
    static size_t test_log_lines() { std::lock_guard<std::mutex> lk(action_log_mtx()); return action_log_pending().size(); }
    static std::string test_last_log_line() {
        std::lock_guard<std::mutex> lk(action_log_mtx());
        return action_log_pending().empty() ? std::string() : action_log_pending().back();
    }
    static bool test_read_tool_fx(const uint8_t* exe_base, const uint8_t* holder, ToolFx& out) { return read_tool_fx_seh(exe_base, holder, out); }
    size_t test_rec_steps() const { std::lock_guard<std::mutex> lk(mtx_); return recorder_.captured.size(); }
    static uint32_t test_tool_prop_id(const std::wstring& key) {
        uint32_t id = 0u;
        ToolHolderKind k{};
        return resolve_tool_prop_key(key, id, k) ? id : 0u;
    }

    // Hook callback from PWToolManager::NotifyVariantPropChanged (0x2B20240) -> captures ALL Tool Property edits!
    void on_tool_prop_changed_event(void* tm, int32_t prop_id, const BoostSharedPtr* vd_byval) noexcept {
        if (!rec_ready() || rec_in_tool_select_) return;
        if (in_action_exec_.load(std::memory_order_relaxed) > 0) return;
        if (internal_switching_.load(std::memory_order_acquire)) return;
        if (internal_setting_tool_prop_.load(std::memory_order_acquire)) return;
        if (rec_scope_.depth > 0 && !rec_scope_.tool_cmd) return;
        if (prop_id <= 0 || !exe_base_) return;
        try {
            rec_check_tool(false); // the tool first, then its setting
            const uint64_t now = GetTickCount64();
            // Skip auto-linked Particle Size (0x46B) / Dual Brush Size (0xC738) cascade fired inside SetParam<SLength>(0x03E8)
            if ((prop_id == 0x46B || prop_id == 0xC738) && now >= last_rec_brush_size_tick_ && (now - last_rec_brush_size_tick_) <= 40ULL) {
                return;
            }
            const uint8_t* holder = nullptr;
            if (vd_byval && vd_byval->ptr) {
                holder = pw_variant_find_prop_holder_seh(reinterpret_cast<const uint8_t*>(vd_byval->ptr), static_cast<uint32_t>(prop_id));
            }
            if (!holder && tm) {
                holder = find_tool_prop_holder_on_tm_seh(tm, static_cast<uint32_t>(prop_id));
            }
            if (!holder) return;

            std::wstring key;
            std::wstring val_str;
            if (!format_tool_prop_for_recording_seh(static_cast<uint32_t>(prop_id), holder, key, val_str) || key.empty() || val_str.empty()) {
                const std::wstring nm = tool_prop_display_name(static_cast<uint32_t>(prop_id));
                if (prop_id != last_rec_skip_prop_ || now - last_rec_skip_log_ >= 1000ULL) {
                    last_rec_skip_prop_ = prop_id;
                    last_rec_skip_log_  = now;
                    log_action_event(L"REC_SKIP", L"tool setting " + std::to_wstring(prop_id) + (nm.empty() ? L"" : (L" (" + nm + L")")) +
                                                  L" has a kind of value that cannot be stored");
                }
                if (toast_enabled_.load(std::memory_order_relaxed) && now - last_rec_skip_toast_ > 2000ULL) {
                    last_rec_skip_toast_ = now;
                    show_subtle_toast(L"Rec: " + (nm.empty() ? std::wstring(L"this tool setting") : nm) + L" cannot be recorded");
                }
                return;
            }
            if (prop_id == 0x03E8) last_rec_brush_size_tick_ = now;

            rec_push_tool_setting(key, val_str, now);
        } catch (...) {}
    }

    void rec_push_tool_setting(const std::wstring& key, const std::wstring& val, uint64_t now) {
        size_t idx = actions_dsl::ActionRecorder::kNoStep;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            idx = recorder_.record_state_set(key, val, now);
        }
        if (idx == actions_dsl::ActionRecorder::kNoStep) return;
        if (rec_scope_.depth > 0) rec_scope_.tool_step = true;
        rec_note_step(idx);
    }

    // Hook callback from PWTimeLine::SetFrame (0x2062BB0) when not playing -> captures timeline scrubbing/frame jumps!
    void on_timeline_frame_changed_event(double frame_0b) noexcept {
        if (!rec_ready() || rec_scope_.depth > 0) return; // a command's own frame change is part of the command
        if (in_action_exec_.load(std::memory_order_relaxed) > 0) return;
        if (internal_setting_state_.load(std::memory_order_acquire)) return;
        if (!std::isfinite(frame_0b) || frame_0b < 0.0 || frame_0b > 100000.0) return;
        try {
            const uint64_t now = GetTickCount64();
            if (now >= last_rec_tl_cmd_tick_ && (now - last_rec_tl_cmd_tick_) <= 120ULL) return;
            const int32_t f1 = static_cast<int32_t>(std::llround(frame_0b)) + 1;
            size_t idx = actions_dsl::ActionRecorder::kNoStep;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!recorder_.active || recorder_.paused) return;
                if (rec_baseline_.valid && rec_baseline_.tl_frame_1b == f1) return;
                rec_baseline_.tl_frame_1b = f1;
                idx = recorder_.record_state_set(L"timeline.frame", std::to_wstring(f1), now);
            }
            rec_note_step(idx);
        } catch (...) {}
    }

    // Turns a finished CSP command (menu, command bar, quick access, timeline, shortcut) into a step.
    size_t rec_push_command(uint32_t evt_id, const RecScope& scope) noexcept {
        constexpr size_t kNone = actions_dsl::ActionRecorder::kNoStep;
        try {
            ResolvedEvtInfo info{};
            if (!resolve_evt_id_cached(evt_id, info) || info.ascii_lower.empty()) {
                log_action_event(L"REC_SKIP", L"command without a name CSP can look up (event " + std::to_wstring(evt_id) + L")");
                return kNone;
            }
            const std::string& asc = info.ascii_lower;
            const auto skip = [&](const wchar_t* why) {
                log_action_event(L"REC_SKIP", info.replay_spec + L": " + why);
                return kNone;
            };
            if (scope.tool_cmd && scope.tool_step) return skip(L"recorded as the tool or setting it changed");

            // Skip internal CSP-Turbo actions/palettes, undo / redo (on_undo_entries_moved), and pure viewport pan/zoom drags
            if (asc == "undo" || asc == "redo" || asc == "cspturbo_toggle" ||
                asc.rfind("cspturbo_", 0) == 0 ||
                asc.rfind("windowshowcspturbo", 0) == 0 ||
                asc.rfind("windowbubblecspturbo", 0) == 0 ||
                asc.rfind("viewzoom", 0) == 0 ||
                asc.rfind("viewrotate", 0) == 0 ||
                asc == "viewfitting" || asc == "viewwholesize" || asc == "viewpixelsize" || asc == "viewreset") {
                return skip(L"not a step");
            }
            // Skip generic palette toggle commands EXCEPT Timeline palette visibility
            if ((asc.rfind("windowshow", 0) == 0 || asc.rfind("windowbubble", 0) == 0) &&
                asc != "windowshowtimelinepalette") {
                return skip(L"shows or hides a palette");
            }

            const uint64_t now = GetTickCount64();
            ActionBlock rec_blk{};
            bool have_blk = false;

            // 1) Semantic Timeline navigation commands
            if (asc == "animationplaystop") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"play";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            } else if (asc == "animationmovetonextframe") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"next";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            } else if (asc == "animationmovetopreviousframe") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"prev";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            } else if (asc == "animationselectnextanimationcel") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"next_cel";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            } else if (asc == "animationselectpreviousanimationcel") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"prev_cel";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            } else if (asc == "animationmovetostartframe") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"start";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            } else if (asc == "animationmovetoendframe") {
                rec_blk.kind = ActionBlockKind::TimelineOp; rec_blk.lhs = L"end";
                have_blk = true;
                last_rec_tl_cmd_tick_ = now;
            }

            // 2) Semantic checkable toggle commands -> deterministic SetState <key> = true/false!
            if (!have_blk) {
                struct ToggleMap { const char* asc; const wchar_t* state_key; };
                static constexpr ToggleMap kToggles[] = {
                    { "animationenableonionskin",  L"timeline.onion_skin" },
                    { "animationplaytypeloop",     L"timeline.loop_play" },
                    { "animationenabletimeline",   L"timeline.enabled" },
                    { "windowshowtimelinepalette", L"timeline.visible" },
                    { "viewreversehorz",           L"view.flip_h" },
                    { "viewreversevert",           L"view.flip_v" },
                    { "viewgrid",                  L"view.grid" },
                    { "viewrulerbar",              L"view.ruler_bar" },
                    { "viewsnapruler",             L"view.snap_ruler" },
                    { "viewsnapspecialruler",      L"view.snap_special_ruler" },
                    { "viewsnapgrid",              L"view.snap_grid" },
                    { "viewsnapobject",            L"view.snap_object" },
                    { "viewsnapcontrolpoint",      L"view.snap_control_point" },
                    { "viewsnapcanvas",            L"view.snap_canvas" },
                };
                for (const auto& tm : kToggles) {
                    if (asc == tm.asc) {
                        const std::wstring cur_v = query_live_state_value_raw(tm.state_key);
                        rec_blk.kind = ActionBlockKind::SetState;
                        rec_blk.lhs  = tm.state_key;
                        rec_blk.op   = L"=";
                        rec_blk.rhs  = cur_v.empty() ? L"toggle" : cur_v;
                        have_blk     = true;
                        break;
                    }
                }
            }

            // 3) Every other CSP menu / toolbar / timeline / layer / filter / edit command!
            if (!have_blk) {
                std::wstring cmd_spec = info.replay_spec;
                if (cmd_spec.empty()) return kNone;
                rec_blk.kind = ActionBlockKind::CspMenuCommand;
                rec_blk.lhs  = cmd_spec;
                have_blk     = true;
            }

            if (!have_blk) return kNone;
            std::lock_guard<std::mutex> lk(mtx_);
            return recorder_.push_block(std::move(rec_blk), now);
        } catch (...) {
            return kNone;
        }
    }

    void fire_trigger_async(ActionTriggerKind kind) noexcept {
        ensure_msg_window();
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh) PostMessageW(mh, kMsgFireTrigger, static_cast<WPARAM>(kind), 0);
    }

    bool query_live_active_layer_sp(BoostSharedPtr& out_sp, LayerSnapshot& out_snap, std::wstring& out_pname, bool* out_was_live_regular = nullptr) const {
        out_sp = { nullptr, nullptr };
        out_snap = {};
        out_pname.clear();
        if (out_was_live_regular) *out_was_live_regular = false;

        void* doc_root = nullptr;
        void* doc_root_ctrl = nullptr;
        if (custom_cbs_.get_active_doc_root_sp_fn) {
            custom_cbs_.get_active_doc_root_sp_fn(&doc_root, &doc_root_ctrl);
        }

        // First try CSP's live selected regular layer (excludes root & Light Table proxy layers!)
        if (custom_cbs_.get_active_layer_sp_fn) {
            void* lp = nullptr;
            void* lc = nullptr;
            if (custom_cbs_.get_active_layer_sp_fn(&lp, &lc) && lp && lc && lp != doc_root &&
                !is_light_table_layer_521_seh(lp)) {
                out_sp.ptr  = lp;
                out_sp.ctrl = reinterpret_cast<uint8_t*>(lc);
                read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(lp), out_snap, &out_pname);
                if (out_was_live_regular) *out_was_live_regular = true;
                return true;
            }
        }

        // Fallback (e.g. Light Table layer currently selected -> CSP has no regular current layer):
        // preserve the LAST selected regular document layer so FindLayer("closest") starts from it!
        {
            std::lock_guard<std::mutex> lk(mtx_);
            BoostSharedPtr last_cand{ last_layer_ptr_, reinterpret_cast<uint8_t*>(last_layer_ctrl_) };
            if (last_cand.ptr && last_cand.ptr != doc_root &&
                (!last_cand.ctrl || is_live_sp_521_seh(last_cand)) &&
                !is_light_table_layer_521_seh(last_cand.ptr)) {
                void* last_root = walk_layer_parent_seh(last_cand.ptr, 32);
                if (!doc_root || last_root == doc_root) {
                    out_sp.ptr  = last_cand.ptr;
                    out_sp.ctrl = last_cand.ctrl;
                    out_snap    = last_layer_snap_;
                    out_pname   = last_layer_parent_name_;
                    return true;
                }
            }
        }

        // Cold-start / hot-reload fallback when a Light Table proxy is selected and last_layer_ptr_
        // is empty or stale: query CSP's live Light Table editing target cel at PWCanvasModel+0x430.
        BoostSharedPtr lt_tgt{ nullptr, nullptr };
        if (query_light_table_target_sp_seh(doc_root, lt_tgt) && lt_tgt.ptr) {
            out_sp = lt_tgt;
            read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(lt_tgt.ptr), out_snap, &out_pname);
            return true;
        }
        return false;
    }

    // Dry-Run Preview of an action (no CSP mutations, returns readable trace lines!)
    std::vector<std::wstring> preview_action_dry_run(size_t idx) const {
        ExpandedAutoAction copy;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (idx >= actions_.size()) return {};
            copy = actions_[idx];
        }
        actions_dsl::EvalContext ctx;
        seed_full_live_context(ctx, nullptr);
        std::vector<std::wstring> trace;
        uint32_t steps = 0;
        exec_range_dry(copy.blocks, 0, copy.blocks.size(), 0, ctx, steps, trace);
        return trace;
    }

    // Live criterion picker for hover "Pick" button on If / ElseIf / While blocks!
    std::wstring query_live_criterion_value(const std::wstring& subject_raw) const {
        std::wstring key = actions_dsl::lower_w(actions_dsl::trim_w(subject_raw));
        if (!key.empty() && key[0] == L'$') key.erase(0, 1);
        if (key.empty()) return L"";
        actions_dsl::EvalContext ctx;
        seed_full_live_context(ctx, nullptr);
        if (key == L"layer.name_or_parent") {
            std::wstring v = ctx.lookup(L"layer.name");
            return v.empty() ? get_last_layer_name() : v;
        }
        if (key.rfind(L"tool.prop.", 0) == 0) {
            return read_dynamic_tool_prop_str(key.substr(10));
        }
        std::wstring v = ctx.lookup(key);
        if (!v.empty()) return v;
        if (key == L"layer.name") return get_last_layer_name();
        return L"";
    }

    void clear_last_keydown_hint() noexcept {
        std::lock_guard<std::mutex> lk(key_mtx_);
        last_keydown_vk_   = 0;
        last_keydown_tick_ = 0;
    }

    static bool action_uses_key_state_lifecycle(
        const ExpandedAutoAction& act,
        bool* out_wants_repeat    = nullptr,
        bool* out_wants_long_hold = nullptr
    ) noexcept {
        bool uses_life = false;
        bool wants_rep = false;
        bool wants_lh  = false;
        for (const auto& b : act.blocks) {
            if (!actions_dsl::is_any_cond_kind(b.kind)) continue;
            std::wstring k = actions_dsl::lower_w(actions_dsl::trim_w(b.lhs));
            if (!k.empty() && k[0] == L'$') k.erase(0, 1);
            if (k == L"key.state" || k == L"key.is_held" || k == L"key.was_tap" ||
                k == L"key.hold_ms" || k == L"key.tap_count" || k == L"key.is_repeat") {
                uses_life = true;
            }
            if (k == L"key.is_repeat") wants_rep = true;
            if (k == L"key.state") {
                const std::wstring rl = actions_dsl::lower_w(b.rhs);
                if (rl.find(L"repeat") != std::wstring::npos)    wants_rep = true;
                if (rl.find(L"long_hold") != std::wstring::npos) wants_lh  = true;
            }
        }
        if (out_wants_repeat)    *out_wants_repeat    = wants_rep;
        if (out_wants_long_hold) *out_wants_long_hold = wants_lh;
        return uses_life;
    }

    // Live Key State Observer called from detour_pretranslate_msg (UI thread, non-blocking, ~10ns fast path!)
    void on_pretranslate_key_msg(const MSG* msg, bool allow_triggers) noexcept {
        if (!msg || CrashShieldRegistry::get().is_tripped(ShieldEngine::ExpandedActions)) return;
        try {
            on_pretranslate_key_msg_impl(msg, allow_triggers);
        } catch (...) {}
    }

    void on_pretranslate_key_msg_impl(const MSG* msg, bool allow_triggers) {
        if (!msg) return;
        const UINT m = msg->message;
        if (m == WM_ACTIVATEAPP && msg->wParam == 0) {
            clear_tracked_keys();
            return;
        }
        UINT raw_vk = 0;
        bool is_down = false;
        bool is_up   = false;
        bool is_rep  = false;
        if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN) {
            raw_vk  = static_cast<UINT>(msg->wParam & 0xFFu);
            is_down = true;
            is_rep  = ((msg->lParam & (1LL << 30)) != 0);
        } else if (m == WM_KEYUP || m == WM_SYSKEYUP) {
            raw_vk = static_cast<UINT>(msg->wParam & 0xFFu);
            is_up  = true;
        } else if (m == WM_XBUTTONDOWN) {
            const WORD xb = HIWORD(msg->wParam);
            raw_vk  = (xb == XBUTTON1) ? VK_XBUTTON1 : ((xb == XBUTTON2) ? VK_XBUTTON2 : 0u);
            is_down = (raw_vk != 0);
        } else if (m == WM_XBUTTONUP) {
            const WORD xb = HIWORD(msg->wParam);
            raw_vk = (xb == XBUTTON1) ? VK_XBUTTON1 : ((xb == XBUTTON2) ? VK_XBUTTON2 : 0u);
            is_up  = (raw_vk != 0);
        } else {
            return;
        }
        const UINT vk = actions_dsl::normalize_key_vk(raw_vk);
        if (vk == 0 || vk >= 256) return;

        const uint64_t now = GetTickCount64();
        const bool fire_ok = allow_triggers &&
                             has_key_trigger_actions_.load(std::memory_order_relaxed) &&
                             (in_action_exec_.load(std::memory_order_relaxed) == 0) &&
                             !is_win32_text_edit_class(msg->hwnd);

        try {
            bool need_hold_timer       = false;
            bool snapshot_pre_mod_tool = false;
            std::vector<std::pair<ActionTriggerKind, actions_dsl::KeyEventSnapshot>> to_post;
            std::vector<std::pair<size_t, actions_dsl::KeyEventSnapshot>>            shortcut_to_post;

            {
                std::lock_guard<std::mutex> lk(key_mtx_);
                const bool was_any_mod_down =
                    (key_slots_[VK_MENU].down_tick    != 0) ||
                    (key_slots_[VK_CONTROL].down_tick != 0) ||
                    (key_slots_[VK_SHIFT].down_tick   != 0) ||
                    (key_slots_[VK_SPACE].down_tick   != 0);
                const bool is_mod_vk = (vk == VK_MENU || vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_SPACE);
                auto& ks = key_slots_[vk];
                if (is_down) {
                    const bool was_down = (ks.down_tick != 0);
                    if (!was_down && !is_rep) {
                        if (is_mod_vk && !was_any_mod_down) {
                            snapshot_pre_mod_tool = true;
                        }
                        ks.down_tick  = now;
                        ks.hold_fired = false;
                        if (ks.last_down_tick != 0 && (now - ks.last_down_tick) <= kKeyDoubleTapMs) {
                            ks.tap_count = std::min<uint32_t>(ks.tap_count + 1u, 10u);
                        } else {
                            ks.tap_count = 1u;
                        }
                        ks.last_down_tick = now;
                        if (fire_ok) {
                            auto snap = build_key_snapshot_locked(vk, L"down", 0ULL, ks.tap_count, false, false, false);
                            to_post.push_back({ ActionTriggerKind::OnKeyDown, snap });
                            if (ks.tap_count >= 2u) {
                                auto dsnap = snap;
                                dsnap.state = L"double_tap";
                                to_post.push_back({ ActionTriggerKind::OnKeyDoubleTap, std::move(dsnap) });
                            }
                            if (has_key_hold_actions_.load(std::memory_order_relaxed)) {
                                need_hold_timer = true;
                            }
                        }
                    } else if (is_rep && fire_ok && has_key_event_actions_.load(std::memory_order_relaxed)) {
                        const uint64_t held_ms = ks.down_tick ? (now - ks.down_tick) : 0ULL;
                        auto snap = build_key_snapshot_locked(vk, L"repeat", held_ms, ks.tap_count,
                                                              ks.hold_fired || held_ms >= kKeyHoldMs, false, true);
                        to_post.push_back({ ActionTriggerKind::OnKeyEvent, std::move(snap) });
                    }
                    // Always record the latest keydown so CSP-bound Shortcut Settings actions
                    // dispatched microseconds later via Cmd::Inner know which key triggered them!
                    last_keydown_vk_        = vk;
                    last_keydown_tick_      = now;
                    last_keydown_is_repeat_ = is_rep;
                    last_keydown_tap_count_ = (ks.tap_count > 0u) ? ks.tap_count : 1u;
                    last_keydown_ctrl_      = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                    last_keydown_shift_     = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0;
                    last_keydown_alt_       = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
                } else if (is_up) {
                    const uint64_t held_ms = ks.down_tick ? (now - ks.down_tick) : 0ULL;
                    const bool was_held    = ks.hold_fired || (ks.down_tick != 0 && held_ms >= kKeyHoldMs);
                    const bool was_tap     = (ks.down_tick != 0) && !was_held;
                    const uint32_t taps    = ks.tap_count;
                    ks.down_tick  = 0;
                    ks.hold_fired = false;
                    if (fire_ok) {
                        auto snap = build_key_snapshot_locked(vk, L"up", held_ms, taps, was_held, was_tap, false);
                        to_post.push_back({ ActionTriggerKind::OnKeyUp, std::move(snap) });
                    }
                    // Release any CSP-shortcut-bound actions latched to this key (fires key.state = up / tap / hold_release!)
                    for (auto it = active_shortcut_keys_.begin(); it != active_shortcut_keys_.end(); ) {
                        if (it->vk == vk) {
                            const uint64_t el = (now >= it->down_tick) ? (now - it->down_tick) : 0ULL;
                            const bool sh_held = it->hold_fired || (el >= kKeyHoldMs);
                            const bool sh_tap  = !sh_held;
                            auto snap = build_shortcut_snapshot_locked(*it, L"up", el, sh_held, sh_tap, false);
                            shortcut_to_post.push_back({ it->action_idx, std::move(snap) });
                            it = active_shortcut_keys_.erase(it);
                        } else {
                            ++it;
                        }
                    }
                }
            }

            if (snapshot_pre_mod_tool) {
                capture_base_tool_before_modifier();
            }

            if (need_hold_timer || !to_post.empty() || !shortcut_to_post.empty()) {
                ensure_msg_window();
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh && IsWindow(mh)) {
                    if (need_hold_timer) SetTimer(mh, kTimerKeyHold, 40, nullptr);
                    if (!to_post.empty() || !shortcut_to_post.empty()) {
                        {
                            std::lock_guard<std::mutex> qlk(key_mtx_);
                            for (auto& item : to_post) {
                                if (pending_key_events_.size() < 32) {
                                    pending_key_events_.push_back(std::move(item));
                                }
                            }
                            for (auto& item : shortcut_to_post) {
                                if (pending_shortcut_key_events_.size() < 32) {
                                    pending_shortcut_key_events_.push_back(std::move(item));
                                }
                            }
                        }
                        PostMessageW(mh, kMsgFireKeyTrigger, 0, 0);
                    }
                }
            }
        } catch (...) {}
    }

    // Dispatched from detour_cmd_inner when a CSP-native Shortcut Settings binding invokes
    // an Actions+ action! Automatically drives key.state lifecycle (down / hold / long_hold /
    // up / tap / hold_release / double_tap + repeat suppression) for actions that inspect key states.
    uint32_t on_csp_shortcut_action(size_t idx) {
        ExpandedAutoAction copy;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (idx >= actions_.size()) return 0;
            copy = actions_[idx];
            if (!copy.enabled) {
                log_action_event(L"RUN_SKIP_DISABLED", copy.name);
                return 0;
            }
        }

        bool wants_rep = false;
        bool wants_lh  = false;
        const bool uses_life = action_uses_key_state_lifecycle(copy, &wants_rep, &wants_lh);

        const uint64_t now = GetTickCount64();
        UINT     kd_vk   = 0;
        bool     kd_rep  = false;
        uint32_t kd_taps = 1u;
        bool     kd_ctrl = false, kd_shift = false, kd_alt = false;
        actions_dsl::KeyEventSnapshot snap{};
        bool have_snap      = false;
        bool fire_double    = false;
        bool need_timer     = false;
        bool skip_as_repeat = false;

        {
            std::lock_guard<std::mutex> lk(key_mtx_);
            if (last_keydown_vk_ != 0 && now >= last_keydown_tick_ && (now - last_keydown_tick_) <= 150ULL) {
                kd_vk    = last_keydown_vk_;
                kd_rep   = last_keydown_is_repeat_;
                kd_taps  = last_keydown_tap_count_;
                kd_ctrl  = last_keydown_ctrl_;
                kd_shift = last_keydown_shift_;
                kd_alt   = last_keydown_alt_;
            }

            if (uses_life && kd_vk != 0) {
                // Check if this shortcut action is ALREADY latched and still physically held (OS key repeat)
                for (auto it = active_shortcut_keys_.begin(); it != active_shortcut_keys_.end(); ) {
                    if (it->action_idx == idx) {
                        if ((GetAsyncKeyState(static_cast<int>(it->vk)) & 0x8000) != 0) {
                            if (it->wants_repeat) {
                                const uint64_t el = (now >= it->down_tick) ? (now - it->down_tick) : 0ULL;
                                snap = build_shortcut_snapshot_locked(*it, L"repeat", el,
                                                                      it->hold_fired || el >= kKeyHoldMs, false, true);
                                have_snap = true;
                            } else {
                                skip_as_repeat = true;
                            }
                            break;
                        }
                        // Stale latch (key already physically released) -> clean up before re-latching
                        it = active_shortcut_keys_.erase(it);
                    } else {
                        ++it;
                    }
                }

                if (!skip_as_repeat && !have_snap) {
                    ActiveShortcutKey ak{};
                    ak.action_idx      = idx;
                    ak.vk              = kd_vk;
                    ak.down_tick       = now;
                    ak.tap_count       = (kd_taps > 0u) ? kd_taps : 1u;
                    ak.hold_fired      = false;
                    ak.long_hold_fired = false;
                    ak.ctrl            = kd_ctrl;
                    ak.shift           = kd_shift;
                    ak.alt             = kd_alt;
                    ak.wants_repeat    = wants_rep;
                    ak.wants_long_hold = wants_lh;
                    snap = build_shortcut_snapshot_locked(ak, L"down", 0ULL, false, false, false);
                    active_shortcut_keys_.push_back(ak);
                    have_snap   = true;
                    fire_double = (ak.tap_count >= 2u);
                    need_timer  = true;
                }
            } else if (kd_vk != 0) {
                // Normal (non-key-state-lifecycle) shortcut action: still seed key.* metadata for this press
                ActiveShortcutKey tmp{};
                tmp.vk        = kd_vk;
                tmp.tap_count = (kd_taps > 0u) ? kd_taps : 1u;
                tmp.ctrl      = kd_ctrl;
                tmp.shift     = kd_shift;
                tmp.alt       = kd_alt;
                snap = build_shortcut_snapshot_locked(tmp, kd_rep ? L"repeat" : L"down", 0ULL, false, false, kd_rep);
                have_snap = true;
            }
        }

        if (skip_as_repeat) {
            return 0;
        }
        if (need_timer) {
            ensure_msg_window();
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh && IsWindow(mh)) {
                SetTimer(mh, kTimerKeyHold, 40, nullptr);
            }
        }

        uint32_t total = run_action_by_index(idx, true, true, have_snap ? &snap : nullptr);
        if (fire_double && have_snap) {
            auto dsnap = snap;
            dsnap.state = L"double_tap";
            total += run_action_by_index(idx, true, true, &dsnap);
        }
        return total;
    }

    uint32_t run_action_by_index(
        size_t                               idx,
        bool                                 allow_prompts   = true,
        bool                                 respect_enabled = false,
        const actions_dsl::KeyEventSnapshot* key_snap        = nullptr
    ) {
        ExpandedAutoAction copy;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (idx >= actions_.size()) return 0;
            copy = actions_[idx];
            if (respect_enabled && !copy.enabled) {
                log_action_event(L"RUN_SKIP_DISABLED", copy.name);
                return 0;
            }
            last_error_block_idx_ = -1;
            last_error_msg_.clear();
        }
        // Triggers that fire by themselves (layer, document, key hold) pass no prompts; key triggers pass the key.
        const bool by_hand = allow_prompts && (!key_snap || copy.trigger == ActionTriggerKind::ManualHotkey ||
                                               copy.trigger == ActionTriggerKind::OnKeyDown || copy.trigger == ActionTriggerKind::OnKeyDoubleTap);
        struct ScopedRecRun {
            ExpandedAutoActionsEngine* eng;
            bool                       on;
            ~ScopedRecRun() { if (on) eng->on_rec_scope_leave(0u, true); }
        } rec_run{ this, is_recording_fast() && on_own_action_enter(copy, idx, by_hand) };
        struct ScopedExecGuard {
            std::atomic<int>& depth;
            explicit ScopedExecGuard(std::atomic<int>& d) noexcept : depth(d) { depth.fetch_add(1, std::memory_order_acq_rel); }
            ~ScopedExecGuard() noexcept { depth.fetch_sub(1, std::memory_order_acq_rel); }
        } exec_guard(in_action_exec_);

        BoostSharedPtr live_sp{};
        LayerSnapshot snap{};
        std::wstring pname;
        bool was_live_regular = false;
        if (query_live_active_layer_sp(live_sp, snap, pname, &was_live_regular) && live_sp.ptr && was_live_regular) {
            std::lock_guard<std::mutex> lk(mtx_);
            last_layer_ptr_         = live_sp.ptr;
            last_layer_ctrl_        = live_sp.ctrl;
            last_layer_snap_        = snap;
            last_layer_parent_name_ = pname;
        }
        actions_dsl::EvalContext ctx;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto& kv : persistent_vars_) {
                ctx.vars[kv.first] = kv.second;
            }
        }
        cur_exec_layer_ptr_ = live_sp.ptr;
        seed_full_live_context(ctx, live_sp.ptr, key_snap);
        uint32_t steps = 0;
        if (key_snap) {
            log_action_event(L"RUN_START", copy.name + L" (key=" +
                (key_snap->combo.empty() ? key_snap->key_name : key_snap->combo) +
                L" state=" + key_snap->state +
                L" held=" + (key_snap->is_held ? L"1" : L"0") +
                L" " + std::to_wstring(key_snap->hold_ms) + L"ms)");
        } else {
            log_action_event(L"RUN_START", copy.name);
        }
        execute_block_range(copy.blocks, 0, copy.blocks.size(), 0, ctx, steps, 0, allow_prompts, copy.skip_on_error);
        last_run_steps_.store(steps, std::memory_order_relaxed);
        log_action_event(L"RUN_DONE", copy.name + L" (steps=" + std::to_wstring(steps) + L")");
        return steps;
    }

    // Standalone unit-testable runner (no CSP pointers needed!)
    static uint32_t run_action_dry_for_tests(
        const ExpandedAutoAction& act,
        actions_dsl::EvalContext& ctx,
        std::vector<std::wstring>& out_log
    ) {
        uint32_t steps = 0;
        exec_range_dry(act.blocks, 0, act.blocks.size(), 0, ctx, steps, out_log);
        return steps;
    }

    void set_toast_enabled(bool en) noexcept { toast_enabled_.store(en, std::memory_order_relaxed); }

    void open_visual_studio(HWND owner_hwnd = nullptr);
    void open_my_actions_window(HWND owner_hwnd = nullptr);

    uint32_t hide_windows_for_stock_mode() noexcept {
        uint32_t mask = 0u;
        if (palette_host_.is_visible())    mask |= 1u;
        if (my_actions_host_.is_visible()) mask |= 2u;
        if (is_recording_fast()) toggle_recording(); // keeps the steps so far
        pending_parity_sync_.store(false, std::memory_order_release);
        if (HWND mh = msg_hwnd_.load(std::memory_order_acquire); mh && IsWindow(mh)) {
            KillTimer(mh, kTimerLayerTrigger);
            KillTimer(mh, kTimerKeyHold);
            KillTimer(mh, kTimerRecorderPoll);
            KillTimer(mh, kTimerTimelineParity);
        }
        MSG deact{};
        deact.message = WM_ACTIVATEAPP;
        deact.wParam  = 0;
        on_pretranslate_key_msg(&deact, false);
        if (HWND th = toast_hwnd_.load(std::memory_order_acquire); th && IsWindow(th)) {
            ShowWindow(th, SW_HIDE);
        }
        palette_host_.hide();
        my_actions_host_.hide();
        return mask;
    }

    void restore_windows_from_stock_mode(uint32_t mask, HWND owner_hwnd) noexcept {
        if ((mask & 1u) != 0u) open_visual_studio(owner_hwnd);
        if ((mask & 2u) != 0u) open_my_actions_window(owner_hwnd);
    }

    // Called when a hot-reload deactivates this generation: tear down ONLY per-generation
    // hidden message/toast HWNDs (keep palette_host_ & my_actions_host_ alive for the new generation to adopt!).
    void deactivate_runtime_only() noexcept {
        if (is_recording_fast()) {
            try { toggle_recording(); } catch (...) { recording_active_.store(false, std::memory_order_release); }
        }
        HWND th = toast_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        if (th && IsWindow(th)) DestroyWindow(th);
        HWND mh = msg_hwnd_.exchange(nullptr, std::memory_order_acq_rel);
        pending_parity_sync_.store(false, std::memory_order_release);
        if (mh && IsWindow(mh)) {
            KillTimer(mh, kTimerLayerTrigger);
            KillTimer(mh, kTimerKeyHold);
            KillTimer(mh, kTimerRecorderPoll);
            KillTimer(mh, kTimerTimelineParity);
            DestroyWindow(mh);
        }
    }

    void shutdown() noexcept {
        deactivate_runtime_only();
        palette_host_.shutdown();
        my_actions_host_.shutdown();
        studio_hwnd_.store(nullptr, std::memory_order_release);
        my_actions_hwnd_.store(nullptr, std::memory_order_release);
    }

    std::wstring get_last_layer_name() const {
        BoostSharedPtr sp{};
        LayerSnapshot snap{};
        std::wstring pname;
        if (query_live_active_layer_sp(sp, snap, pname) && !snap.name.empty()) {
            return snap.name;
        }
        std::lock_guard<std::mutex> lk(mtx_);
        return last_layer_snap_.name;
    }

    std::wstring get_last_error_msg() const {
        std::lock_guard<std::mutex> lk(mtx_);
        return last_error_msg_;
    }

    static const uint8_t* read_cur_tool_node_seh(void* tm_ptr) noexcept {
        if (!tm_ptr) return nullptr;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm_ptr) + 0x40);
            if (!vm) return nullptr;
            const auto* cur_vd = *reinterpret_cast<const uint8_t* const*>(vm + 0xC0);
            if (!cur_vd) return nullptr;
            const auto* pn   = *reinterpret_cast<const uint8_t* const*>(cur_vd + 0x38);
            const auto* node = *reinterpret_cast<const uint8_t* const*>(cur_vd + 0x30);
            if (pn && node && *reinterpret_cast<const int32_t*>(pn + 0x08) > 0) return node;
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return nullptr;
    }

    static std::wstring layer_uuid_to_hex(const LayerUuidKey& u) {
        if (!u.valid()) return L"";
        uint8_t b[16]{};
        std::memcpy(b,     &u.lo, 8);
        std::memcpy(b + 8, &u.hi, 8);
        return uuid16_to_hex(b);
    }

    static bool read_node_uuid16_seh(const uint8_t* ch, uint8_t out[16]) noexcept {
        if (!ch) return false;
        __try {
            std::memcpy(out, ch + 0x80, 16);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    struct LiveSubToolPickItem {
        std::wstring name;
        std::wstring group;
        std::wstring uuid_hex;
    };

    std::vector<LiveSubToolPickItem> enumerate_live_subtools() const {
        std::vector<LiveSubToolPickItem> out;
        if (!fn_get_main_tm_) return out;
        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return out;
        const uint8_t* root = read_tm_root_seh(tm.ptr);
        if (root) {
            struct StkFrame { const uint8_t* node; std::wstring group; int depth; };
            std::vector<StkFrame> stk;
            stk.reserve(128);
            stk.push_back({ root, L"", 0 });
            uint32_t visited = 0;
            while (!stk.empty() && visited < 16384u && out.size() < 1024u) {
                StkFrame cur = std::move(stk.back());
                stk.pop_back();
                ++visited;
                const BoostSharedPtr* beg = nullptr;
                const BoostSharedPtr* end = nullptr;
                if (!read_node_children_seh(cur.node, beg, end)) continue;
                for (const BoostSharedPtr* it = end; it > beg; ) {
                    --it;
                    const auto* ch = reinterpret_cast<const uint8_t*>(it->ptr);
                    if (!ch) continue;
                    BoostSharedPtr vd{ nullptr, nullptr };
                    bool has_kids = false;
                    if (!read_child_vdata_seh(ch, vd, has_kids)) continue;
                    std::wstring cname;
                    read_pwstring_safe(ch + 0x90, cname);
                    if (vd.ptr && vd.ctrl && !cname.empty()) {
                        uint8_t u16[16]{};
                        std::wstring uhex = read_node_uuid16_seh(ch, u16) ? uuid16_to_hex(u16) : L"";
                        out.push_back({ cname, cur.group, uhex });
                    }
                    if (has_kids && cur.depth < 8) {
                        std::wstring next_grp = (!cname.empty()) ? cname : cur.group;
                        stk.push_back({ ch, std::move(next_grp), cur.depth + 1 });
                    }
                }
            }
        }
        release_sp_seh(tm);
        return out;
    }

    std::vector<std::wstring> enumerate_live_auto_action_sets() const {
        std::vector<std::wstring> out;
        uint8_t* beg = nullptr;
        uint8_t* end = nullptr;
        if (!read_auto_action_sets_seh(beg, end)) return out;
        const int32_t set_cnt = static_cast<int32_t>((end - beg) / 0x128);
        if (set_cnt <= 0 || set_cnt > 512) return out;
        for (int32_t si = 0; si < set_cnt; ++si) {
            uint8_t* set_obj = beg + static_cast<ptrdiff_t>(si) * 0x128 + 0x38;
            std::wstring sname;
            read_pwstring_safe(set_obj + 0x30, sname);
            if (!sname.empty()) out.push_back(sname);
        }
        return out;
    }

    std::vector<std::pair<std::wstring, std::wstring>> enumerate_live_auto_actions_in_set(const std::wstring& set_filter_raw) const {
        std::vector<std::pair<std::wstring, std::wstring>> out; // { action_name, set_name }
        if (!fn_act_set_cnt_ || !fn_act_set_at_) return out;
        uint8_t* beg = nullptr;
        uint8_t* end = nullptr;
        if (!read_auto_action_sets_seh(beg, end)) return out;
        const int32_t set_cnt = static_cast<int32_t>((end - beg) / 0x128);
        if (set_cnt <= 0 || set_cnt > 512) return out;
        const std::wstring want_set = actions_dsl::lower_w(actions_dsl::trim_w(set_filter_raw));
        for (int32_t si = 0; si < set_cnt && out.size() < 1024u; ++si) {
            uint8_t* set_obj = beg + static_cast<ptrdiff_t>(si) * 0x128 + 0x38;
            std::wstring sname;
            read_pwstring_safe(set_obj + 0x30, sname);
            const std::wstring sl = actions_dsl::lower_w(actions_dsl::trim_w(sname));
            if (!want_set.empty() && sl != want_set && sl.find(want_set) == std::wstring::npos) continue;
            const int32_t acnt = get_auto_action_count_seh(set_obj);
            for (int32_t ai = 0; ai < acnt && ai < 2048 && out.size() < 1024u; ++ai) {
                const uint8_t* act_ptr = get_auto_action_at_seh(set_obj, ai);
                if (!act_ptr) continue;
                std::wstring aname;
                read_pwstring_safe(act_ptr + 0x30, aname);
                if (!aname.empty()) out.push_back({ aname, sname });
            }
        }
        return out;
    }

    std::wstring get_current_layer_uuid_and_name(std::wstring& out_uuid) const {
        out_uuid.clear();
        BoostSharedPtr sp{};
        LayerSnapshot snap{};
        std::wstring pname;
        if (query_live_active_layer_sp(sp, snap, pname) && snap.uuid.valid()) {
            out_uuid = layer_uuid_to_hex(snap.uuid);
            return snap.name;
        }
        std::lock_guard<std::mutex> lk(mtx_);
        if (last_layer_snap_.uuid.valid()) {
            out_uuid = layer_uuid_to_hex(last_layer_snap_.uuid);
            return last_layer_snap_.name;
        }
        return L"";
    }

    std::wstring get_current_tool_label_and_uuid(std::wstring& out_uuid) const {
        out_uuid.clear();
        if (!fn_get_main_tm_) return L"";
        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return L"";
        std::wstring result;
        if (const uint8_t* node = read_cur_tool_node_seh(tm.ptr)) {
            out_uuid = uuid16_to_hex(node + 0x80);
            read_pwstring_safe(node + 0x90, result);
        }
        release_sp_seh(tm);
        return result;
    }

    bool run_csp_menu_command(const std::wstring& cmd_raw) const {
        return execute_csp_menu_command(cmd_raw);
    }

    static bool test_is_buf_all_zero_avx2(const uint8_t* p, int32_t len) noexcept { return is_buf_all_zero_avx2(p, len); }
    static int32_t test_parse_blend_mode_name(const std::wstring& s) { return parse_blend_mode_name(s); }
    static bool test_parse_color_tag_rgb(const std::wstring& s, bool& clr, uint8_t& r, uint8_t& g, uint8_t& b) { return parse_color_tag_rgb(s, clr, r, g, b); }
    static std::wstring test_normalize_menu_label(const std::wstring& s) { return normalize_menu_label(s); }

    static void flush_pending_action_logs() noexcept {
        std::vector<std::string> batch;
        {
            std::lock_guard<std::mutex> lk(action_log_mtx());
            if (action_log_pending().empty()) return;
            batch.swap(action_log_pending());
        }
        paths::ensure_log_dir();
        paths::rotate_log_if_oversized(actions_log_path());
        FILE* f = nullptr;
        if (_wfopen_s(&f, actions_log_path(), L"a") != 0 || !f) return;
        for (const auto& line : batch) {
            std::fwrite(line.data(), 1, line.size(), f);
        }
        std::fclose(f);
    }

private:
    static std::mutex& action_log_mtx() noexcept {
        static std::mutex m;
        return m;
    }
    static std::vector<std::string>& action_log_pending() noexcept {
        static std::vector<std::string> v;
        return v;
    }

    static void log_action_event(const wchar_t* tag, const std::wstring& msg) noexcept {
        try {
            SYSTEMTIME st{};
            GetSystemTime(&st);
            char u8[1024]{}; // 340 characters always fit; a longer text would leave the buffer without its end
            const std::wstring shown = msg.size() > 340u ? msg.substr(0, 337) + L"..." : msg;
            WideCharToMultiByte(CP_UTF8, 0, shown.c_str(), -1, u8, sizeof(u8), nullptr, nullptr);
            char t8[64]{};
            WideCharToMultiByte(CP_UTF8, 0, tag, -1, t8, sizeof(t8), nullptr, nullptr);
            char line[1152]{};
            const int n = std::snprintf(line, sizeof(line), "[%04u-%02u-%02uT%02u:%02u:%02uZ] [%s] %s\n",
                                        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, t8, u8);
            if (n > 0) {
                std::lock_guard<std::mutex> lk(action_log_mtx());
                auto& q = action_log_pending();
                if (q.size() < 2048u) {
                    q.emplace_back(line, static_cast<size_t>(std::min<int>(n, static_cast<int>(sizeof(line) - 1))));
                }
            }
        } catch (...) {}
    }

    void show_subtle_toast(const std::wstring& msg) noexcept {
        if (msg.empty()) return;
        try {
            {
                std::lock_guard<std::mutex> lk(mtx_);
                toast_text_ = msg;
            }
            ensure_msg_window();
            HWND mh = msg_hwnd_.load(std::memory_order_acquire);
            if (mh && IsWindow(mh)) PostMessageW(mh, kMsgShowToast, 0, 0);
        } catch (...) {}
    }

    void show_toast_on_ui() noexcept {
        try {
            std::wstring text;
            {
                std::lock_guard<std::mutex> lk(mtx_);
                text = toast_text_;
            }
            if (text.empty()) return;
            show_toast_on_ui_impl(text);
        } catch (...) {}
    }

    void show_toast_on_ui_impl(const std::wstring& text) {
        const CspThemePalette theme = query_csp_theme(exe_base_);
        static bool reg = false;
        static wchar_t kCls[64]{};
        static LRESULT(CALLBACK* s_toast_proc)(HWND, UINT, WPARAM, LPARAM) = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
            if (m == WM_TIMER && wp == 77) {
                KillTimer(h, 77);
                ShowWindow(h, SW_HIDE);
                return 0;
            }
            if (m == WM_PAINT) {
                const auto* eb = reinterpret_cast<const uint8_t*>(GetWindowLongPtrW(h, GWLP_USERDATA));
                const CspThemePalette th = query_csp_theme(eb);
                PAINTSTRUCT ps{};
                HDC hdc = BeginPaint(h, &ps);
                RECT r{};
                GetClientRect(h, &r);
                HBRUSH bg = CreateSolidBrush(th.header_bg);
                HBRUSH bd = CreateSolidBrush(th.accent_bdr);
                FillRect(hdc, &r, bg);
                FrameRect(hdc, &r, bd);
                DeleteObject(bg);
                DeleteObject(bd);
                wchar_t buf[256]{};
                GetWindowTextW(h, buf, 256);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, th.text);
                HFONT f = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
                HGDIOBJ of = SelectObject(hdc, f);
                RECT tr{ r.left + 10, r.top, r.right - 10, r.bottom };
                DrawTextW(hdc, buf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                SelectObject(hdc, of);
                DeleteObject(f);
                EndPaint(h, &ps);
                return 0;
            }
            return DefWindowProcW(h, m, wp, lp);
        };
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboActionToast_%p", reinterpret_cast<const void*>(s_toast_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = s_toast_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        HWND th = toast_hwnd_.load(std::memory_order_acquire);
        if (!th || !IsWindow(th)) {
            th = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
                kCls, text.c_str(), WS_POPUP,
                40, 60, 340, 30, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr
            );
            if (th) {
                SetWindowLongPtrW(th, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(exe_base_));
                apply_csp_window_chrome(th, theme);
            }
            toast_hwnd_.store(th, std::memory_order_release);
        }
        if (th) {
            SetWindowTextW(th, text.c_str());
            RECT wa{};
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
            const int tw = 340, thh = 30;
            SetWindowPos(th, HWND_TOPMOST, wa.right - tw - 20, wa.bottom - thh - 24, tw, thh,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(th, nullptr, TRUE);
            SetTimer(th, 77, 1400, nullptr);
        }
    }

    static void release_sp_seh(BoostSharedPtr& sp) noexcept {
        uint8_t* pn = sp.ctrl;
        sp.ptr = nullptr;
        sp.ctrl = nullptr;
        if (!pn || reinterpret_cast<uintptr_t>(pn) < 0x10000ULL) return;
        __try {
            if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x08)) == 0) {
                using VFn = void(__fastcall*)(void*);
                void** vt = *reinterpret_cast<void***>(pn);
                reinterpret_cast<VFn>(vt[1])(pn);
                if (_InterlockedDecrement(reinterpret_cast<volatile long*>(pn + 0x0C)) == 0) {
                    reinterpret_cast<VFn>(vt[2])(pn);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    bool call_get_main_tm_seh(BoostSharedPtr& out) const noexcept {
        out = { nullptr, nullptr };
        if (!fn_get_main_tm_) return false;
        __try {
            fn_get_main_tm_(&out);
            return out.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out = { nullptr, nullptr };
            return false;
        }
    }

    bool find_vdata_by_uuid_seh(void* tm_ptr, const uint8_t u16[16], BoostSharedPtr& out_vd) const noexcept {
        out_vd = { nullptr, nullptr };
        if (!tm_ptr || !fn_get_vm_ || !fn_find_uuid_ || !fn_node_vdata_) return false;
        BoostSharedPtr vm{ nullptr, nullptr };
        BoostSharedPtr node{ nullptr, nullptr };
        bool found = false;
        __try {
            fn_get_vm_(tm_ptr, &vm);
            if (vm.ptr) {
                fn_find_uuid_(vm.ptr, &node, u16, 0);
                if (node.ptr) {
                    fn_node_vdata_(node.ptr, &out_vd);
                    found = (out_vd.ptr != nullptr && out_vd.ctrl != nullptr);
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { found = false; }
        release_sp_seh(node);
        release_sp_seh(vm);
        return found;
    }

    bool call_select_subtool_seh(void* tm_ptr, BoostSharedPtr& vdata_sp) noexcept {
        if (!orig_select_ptr_ || !*orig_select_ptr_ || !tm_ptr || !vdata_sp.ptr || !vdata_sp.ctrl) return false;
        bool ok = false;
        internal_switching_.store(true, std::memory_order_release);
        __try {
            const int32_t rc = (*orig_select_ptr_)(tm_ptr, &vdata_sp);
            vdata_sp = { nullptr, nullptr };
            ok = (rc > 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        internal_switching_.store(false, std::memory_order_release);
        return ok;
    }

    bool execute_switch_subtool(const std::wstring& uuid_hex, const std::wstring& name) noexcept {
        if (!fn_get_main_tm_ || !orig_select_ptr_ || !*orig_select_ptr_) return false;

        // Capture live active tool BEFORE switching (tagged with modifier state so Alt-held Eyedropper can be ignored!)
        try {
            const bool pre_mod = is_modifier_tool_state_active_now();
            std::wstring prev_u;
            std::wstring prev_n = get_current_tool_label_and_uuid(prev_u);
            if (!prev_u.empty() || !prev_n.empty()) {
                std::lock_guard<std::mutex> lk(mtx_);
                push_tool_entry_into(tool_history_, prev_u, prev_n, pre_mod);
                tool_history_seeded_.store(true, std::memory_order_release);
            }
        } catch (...) {}

        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return false;

        BoostSharedPtr vdata_sp{ nullptr, nullptr };
        bool found = false;

        uint8_t u16[16]{};
        if (uuid_hex.size() == 32 && hex32_to_bytes(uuid_hex, u16)) {
            found = find_vdata_by_uuid_seh(tm.ptr, u16, vdata_sp);
        }

        if (!found && !name.empty()) {
            const std::wstring want_l = actions_dsl::lower_w(name);
            found = find_vdata_by_name_in_tm(tm.ptr, want_l, vdata_sp);
        }

        bool ok = found ? call_select_subtool_seh(tm.ptr, vdata_sp) : false;
        release_sp_seh(vdata_sp);
        release_sp_seh(tm);

        if (ok) {
            try {
                std::wstring new_u;
                std::wstring new_n = get_current_tool_label_and_uuid(new_u);
                if (new_u.empty()) new_u = uuid_hex;
                if (new_n.empty()) new_n = name;
                std::lock_guard<std::mutex> lk(mtx_);
                push_tool_entry_into(tool_history_, new_u, new_n, false); // Intentional action switch!
                tool_history_seeded_.store(true, std::memory_order_release);
            } catch (...) {}
        }

        log_action_event(ok ? L"TOOL_OK" : L"TOOL_MISS", name.empty() ? uuid_hex : name);
        if (ok && toast_enabled_.load(std::memory_order_relaxed)) {
            show_subtle_toast(L"Switched -> " + (name.empty() ? uuid_hex : name));
        }
        return ok;
    }

    bool execute_restore_previous_tool(int steps_back = 1, bool ignore_modifiers = true) {
        std::wstring cur_u;
        std::wstring cur_n = get_current_tool_label_and_uuid(cur_u);
        ToolHistoryEntry cur{ cur_u, cur_n, false };
        ToolHistoryEntry prev{};
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!pick_previous_tool_from_history(tool_history_, steps_back, cur, prev, ignore_modifiers)) {
                return false;
            }
        }
        return execute_switch_subtool(prev.uuid_hex, prev.name);
    }

    static bool hex32_to_bytes(const std::wstring& h, uint8_t out[16]) noexcept {
        if (h.size() != 32) return false;
        auto nib = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
            if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
            return -1;
        };
        for (int i = 0; i < 16; ++i) {
            int a = nib(h[i * 2]), b = nib(h[i * 2 + 1]);
            if (a < 0 || b < 0) return false;
            out[i] = static_cast<uint8_t>((a << 4) | b);
        }
        return true;
    }

    static const uint8_t* read_tm_root_seh(void* tm) noexcept {
        if (!tm) return nullptr;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm) + 0x40);
            return vm ? *reinterpret_cast<const uint8_t* const*>(vm + 0xA0) : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    static bool read_node_children_seh(const uint8_t* cur, const BoostSharedPtr*& beg, const BoostSharedPtr*& end) noexcept {
        beg = end = nullptr;
        if (!cur) return false;
        __try {
            beg = *reinterpret_cast<const BoostSharedPtr* const*>(cur + 0x08);
            end = *reinterpret_cast<const BoostSharedPtr* const*>(cur + 0x10);
            return (beg && end > beg && (end - beg) <= 4096);
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    static bool read_child_vdata_seh(const uint8_t* ch, BoostSharedPtr& vd, bool& has_kids) noexcept {
        vd = { nullptr, nullptr };
        has_kids = false;
        if (!ch) return false;
        __try {
            vd = *reinterpret_cast<const BoostSharedPtr*>(ch + 0x20);
            const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(ch + 0x08);
            const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(ch + 0x10);
            has_kids = (cb && ce > cb);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    static bool find_vdata_by_name_in_tm(void* tm, const std::wstring& want_l, BoostSharedPtr& out_sp) noexcept {
        out_sp = { nullptr, nullptr };
        const uint8_t* root = read_tm_root_seh(tm);
        if (!root) return false;

        std::vector<const uint8_t*> stk;
        stk.reserve(128);
        stk.push_back(root);
        BoostSharedPtr partial_sp{ nullptr, nullptr };

        uint32_t visited = 0;
        while (!stk.empty() && visited < 16384u) {
            const uint8_t* cur = stk.back();
            stk.pop_back();
            ++visited;
            const BoostSharedPtr* beg = nullptr;
            const BoostSharedPtr* end = nullptr;
            if (!read_node_children_seh(cur, beg, end)) continue;
            for (const BoostSharedPtr* it = beg; it < end; ++it) {
                const auto* ch = reinterpret_cast<const uint8_t*>(it->ptr);
                if (!ch) continue;
                BoostSharedPtr vd{ nullptr, nullptr };
                bool has_kids = false;
                if (!read_child_vdata_seh(ch, vd, has_kids)) continue;
                std::wstring cname;
                read_pwstring_safe(ch + 0x90, cname);
                if (vd.ptr && vd.ctrl && !cname.empty()) {
                    const std::wstring cl = actions_dsl::lower_w(cname);
                    if (cl == want_l) {
                        _InterlockedIncrement(reinterpret_cast<volatile long*>(vd.ctrl + 0x08));
                        out_sp = vd;
                        return true;
                    }
                    if (!partial_sp.ptr && cl.find(want_l) != std::wstring::npos) {
                        partial_sp = vd;
                    }
                }
                if (has_kids) stk.push_back(ch);
            }
        }
        if (partial_sp.ptr && partial_sp.ctrl) {
            _InterlockedIncrement(reinterpret_cast<volatile long*>(partial_sp.ctrl + 0x08));
            out_sp = partial_sp;
            return true;
        }
        return false;
    }

    // Read PWLayer metadata safely using CSP 5.2.1.0 verified offsets:
    //   +0x170 vis(bit0)/mask_en(bit1), +0x16C mask_sel(bit1)/mask_link(bit8), +0x174 lock,
    //   +0x178 clip, +0x17C show_mask(bit1), +0x1A0 opacity(0..256), +0x1A4 blend,
    //   +0x1B0 palette_color_enabled (+0x1B7/+0x1BB/+0x1BF RGB!), +0x1C4 folder, +0x1C8/+0x1D0 parent, +0x200/+0x208 uuid.
    struct LayerExtraStatesPod {
        int32_t opacity_pct    = 100;
        bool    visible        = true;
        bool    mask_enabled   = false;
        bool    mask_linked    = false;
        bool    show_mask_area = false;
        bool    editing_mask   = false;
        bool    is_folder      = false;
    };

    static bool read_layer_snapshot_521_safe(
        const uint8_t*       layer,
        LayerSnapshot&       out,
        std::wstring*        out_parent_name = nullptr,
        LayerExtraStatesPod* out_extra       = nullptr
    ) {
        if (out_extra) *out_extra = LayerExtraStatesPod{};
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        const uint8_t* parent_px = nullptr;
        __try {
            out.uuid.lo    = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_lo);
            out.uuid.hi    = *reinterpret_cast<const uint64_t*>(layer + g_csp_structs.pwlayer_uuid_hi);
            out.kind       = classify_pw_layer_kind(layer);
            out.blend_mode = *reinterpret_cast<const int32_t*>(layer + 0x1A4);
            // Palette color shifted +8 on 5.2.1.0 (folder_flags - 0x14 -> 0x1B0; RGB high bytes 0x1B7/0x1BB/0x1BF)!
            const uint32_t pal_off = g_csp_structs.pwlayer_folder_flags - 0x14u;
            const uint32_t pal_en  = *reinterpret_cast<const uint32_t*>(layer + pal_off);
            out.color_tag = classify_palette_color_rgb(pal_en, layer[pal_off + 0x07u], layer[pal_off + 0x0Bu], layer[pal_off + 0x0Fu]);
            out.color_tag_rgb = (static_cast<uint32_t>(layer[pal_off + 0x07u]) << 16) | (static_cast<uint32_t>(layer[pal_off + 0x0Bu]) << 8) |
                                layer[pal_off + 0x0Fu];

            uint32_t t = 0;
            int32_t iv = 0;
            if (pw_layer_get_ext_int32(layer, 0x28u, iv) && iv != 0) t |= kToggleReference;
            if (pw_layer_get_ext_int32(layer, 0x2Eu, iv) && iv == 1) t |= kToggleDraft;
            if (pw_layer_get_ext_int32(layer, 0x0Cu, iv) && iv != 0) t |= kToggleLayerColorEffect;

            const uint32_t lock_bits = *reinterpret_cast<const uint32_t*>(layer + 0x174);
            if (lock_bits & 0x01u) t |= kToggleLockLayer;
            if (lock_bits & 0x10u) t |= kToggleLockTransparent;
            if (*reinterpret_cast<const uint32_t*>(layer + 0x178) & 0x01u) t |= kToggleClipped;
            const bool has_mask = (*reinterpret_cast<const void* const*>(layer + 0x98) != nullptr);
            if (has_mask) t |= kToggleHasMask;

            if (pw_layer_get_ext_int32(layer, 0x5DDu, iv) && iv >= 0 && iv <= 2) {
                out.expr_color = static_cast<LayerExprColor>(iv);
            } else {
                out.expr_color = LayerExprColor::Color;
            }

            // Walk ancestors for parent folder & AnimationFolder check
            const auto* ppn = *reinterpret_cast<const uint8_t* const*>(layer + g_csp_structs.pwlayer_parent_ctrl);
            const auto* ppx = *reinterpret_cast<const uint8_t* const*>(layer + g_csp_structs.pwlayer_parent_px);
            if (ppn && ppx && *reinterpret_cast<const int32_t*>(ppn + 0x08) > 0) {
                parent_px = ppx;
            }
            const uint8_t* anc = parent_px;
            for (int d = 0; d < 8 && anc; ++d) {
                if (classify_pw_layer_kind(anc) == CspLayerKind::AnimationFolder) {
                    t |= kToggleInsideAnimFolder;
                    break;
                }
                const auto* apn = *reinterpret_cast<const uint8_t* const*>(anc + g_csp_structs.pwlayer_parent_ctrl);
                const auto* apx = *reinterpret_cast<const uint8_t* const*>(anc + g_csp_structs.pwlayer_parent_px);
                if (!apn || !apx || *reinterpret_cast<const int32_t*>(apn + 0x08) <= 0) break;
                anc = apx;
            }
            out.toggle_flags = t;

            if (out_extra) {
                const uint32_t vis_bits  = *reinterpret_cast<const uint32_t*>(layer + 0x170);
                const uint32_t sel_bits  = *reinterpret_cast<const uint32_t*>(layer + 0x16C);
                const uint32_t mask_bits = *reinterpret_cast<const uint32_t*>(layer + 0x17C);
                const int32_t  raw_op    = std::clamp(*reinterpret_cast<const int32_t*>(layer + 0x1A0), 0, 256);
                out_extra->opacity_pct    = (raw_op * 100 + 128) / 256;
                out_extra->visible        = (vis_bits & 0x01u) != 0u;
                out_extra->mask_enabled   = has_mask && ((vis_bits & 0x02u) != 0u);
                out_extra->mask_linked    = has_mask && ((sel_bits & 0x100u) != 0u);
                out_extra->show_mask_area = has_mask && ((mask_bits & 0x02u) != 0u);
                out_extra->editing_mask   = has_mask && ((sel_bits & 0x02u) != 0u);
                out_extra->is_folder      = ((*reinterpret_cast<const uint32_t*>(layer + g_csp_structs.pwlayer_folder_flags) & 1u) != 0u);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
        read_pwstring_safe(layer + 0x130, out.name);
        if (out_parent_name) {
            out_parent_name->clear();
            if (parent_px) read_pwstring_safe(parent_px + 0x130, *out_parent_name);
        }
        return true;
    }

    static bool is_buf_all_zero_avx2(const uint8_t* p, int32_t len) noexcept {
        int32_t i = 0;
        if (len >= 32) {
            const __m256i vz = _mm256_setzero_si256();
            for (; i + 32 <= len; i += 32) {
                const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
                if (!_mm256_testz_si256(v, v)) return false;
            }
            (void)vz;
        }
        for (; i < len; ++i) {
            if (p[i] != 0u) return false;
        }
        return true;
    }

    // Real AVX2 pixel-alpha empty scanner (handles BOTH unallocated tiles AND erased-to-zero tiles!)
    bool is_layer_empty_avx2_seh(const void* layer_ptr) const noexcept {
        if (!layer_ptr) return true;
        __try {
            const auto* layer = reinterpret_cast<const uint8_t*>(layer_ptr);
            const auto* mip = *reinterpret_cast<const uint8_t* const*>(layer + 0xB8);
            if (!mip) return true;
            const auto* beg = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x68);
            const auto* end = *reinterpret_cast<const BoostSharedPtr* const*>(mip + 0x70);
            if (!beg || end <= beg || !beg[0].ptr) return true;
            auto* off = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(beg[0].ptr) + 0x68);
            if (!off) return true;
            const auto* tb = *reinterpret_cast<const uint8_t* const*>(off + 0x28);
            const auto* te = *reinterpret_cast<const uint8_t* const*>(off + 0x30);
            if (!tb || te <= tb) return true;

            // Fast pass over TileEntry[] (stride 0x48): if every tile is unallocated or marked empty (0x10000000), instant true!
            const size_t nbytes = static_cast<size_t>(te - tb);
            if ((nbytes % 0x48u) == 0u) {
                bool any_alloc = false;
                for (size_t o = 0; o < nbytes; o += 0x48u) {
                    const uint32_t fl = *reinterpret_cast<const uint32_t*>(tb + o + 0x14);
                    const void*    hd = *reinterpret_cast<const void* const*>(tb + o + 0x38);
                    if (hd != nullptr && (fl & 0x10000000u) == 0u) { any_alloc = true; break; }
                }
                if (!any_alloc) return true;
            }

            // Full AVX2 alpha scan over allocated tiles via TileAcc so erased-pixel tiles report empty!
            if (fn_acc_ctor_ && fn_acc_dtor_ && fn_acc_lock_all_ && fn_acc_seek_ && fn_iter_ctor_all_ && fn_iter_next_) {
                alignas(16) uint8_t acc[0x180]{};
                alignas(16) uint8_t iter[0x80]{};
                fn_acc_ctor_(acc, off);
                bool empty = true;
                if (fn_acc_lock_all_(acc, 0) != 0) {
                    fn_iter_ctor_all_(iter, acc, 0);
                    int32_t rc[4]{};
                    while (fn_iter_next_(iter, rc) != 0) {
                        const int32_t w = rc[2] - rc[0];
                        const int32_t h = rc[3] - rc[1];
                        if (w <= 0 || h <= 0) continue;
                        if (fn_acc_seek_(acc, rc[0], rc[1]) == 0) continue;
                        const auto*   aptr = *reinterpret_cast<const uint8_t* const*>(acc + 0x58);
                        const int32_t abpp = *reinterpret_cast<const int32_t*>(acc + 0x9C);
                        const int32_t astr = *reinterpret_cast<const int32_t*>(acc + 0xA0);
                        if (abpp == 0) { empty = false; break; } // opaque-only format
                        if (!aptr) continue;
                        const int32_t row_bytes = w * abpp;
                        if (astr == row_bytes) {
                            if (!is_buf_all_zero_avx2(aptr, row_bytes * h)) { empty = false; break; }
                        } else {
                            for (int32_t r = 0; r < h; ++r) {
                                if (!is_buf_all_zero_avx2(aptr + static_cast<size_t>(r) * astr, row_bytes)) {
                                    empty = false;
                                    break;
                                }
                            }
                            if (!empty) break;
                        }
                    }
                }
                fn_acc_dtor_(acc);
                return empty;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static const uint8_t* pw_variant_find_prop_holder_seh(const uint8_t* vd, uint32_t prop_id) noexcept {
        if (!vd || reinterpret_cast<uintptr_t>(vd) < 0x10000ULL) return nullptr;
        __try {
            const auto* head = *reinterpret_cast<const uint8_t* const*>(vd + 0x08);
            if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return nullptr;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
            int guard = 0;
            while (cur && reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL && cur[0x19] == 0 && guard < 128) {
                const uint32_t key = *reinterpret_cast<const uint32_t*>(cur + 0x20);
                if (prop_id < key)      cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x00);
                else if (prop_id > key) cur = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
                else                    return *reinterpret_cast<const uint8_t* const*>(cur + 0x28);
                ++guard;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return nullptr;
    }

    struct LiveToolSnapshotPod {
        bool     valid               = false;
        wchar_t  name[128]{};
        wchar_t  group[128]{};
        wchar_t  category[128]{};
        uint8_t  uuid16[16]{};
        bool     has_brush_size      = false; double  brush_size = 0.0;
        bool     has_opacity         = false; int32_t opacity = 100;
        bool     has_anti_alias      = false; int32_t anti_alias = 0;
        bool     has_blend           = false; int32_t blend = 0;
        bool     has_stabilization   = false; int32_t stabilization = 0;
        bool     has_density         = false; int32_t density = 100;
        bool     has_hardness        = false; int32_t hardness = 100;
        bool     color_mixing        = false;
        bool     post_correction     = false;
        bool     vector_eraser       = false;
        bool     erase_all_layers    = false;
        bool     enable_snap         = false;
        bool     do_not_exceed_ref   = false;
        bool     dual_brush          = false;
        bool     refer_multiple      = false;
        bool     fill_vector_center  = false;
        bool     close_gap           = false;
        bool     area_scaling        = false;
        bool     has_tolerance       = false; double  tolerance = 0.0;
        bool     fill_anti_alias     = false;
    };

    static bool read_live_tool_pod_seh(void* tm_ptr, LiveToolSnapshotPod& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!tm_ptr) return false;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm_ptr) + 0x40);
            if (!vm || reinterpret_cast<uintptr_t>(vm) < 0x10000ULL) return false;
            const auto* cur_vd = *reinterpret_cast<const uint8_t* const*>(vm + 0xC0);
            const auto* com_vd = *reinterpret_cast<const uint8_t* const*>(vm + 0xB0);
            const auto* root   = *reinterpret_cast<const uint8_t* const*>(vm + 0xA0);
            if (!cur_vd || reinterpret_cast<uintptr_t>(cur_vd) < 0x10000ULL) return false;

            // Read node + walk parent weak_ptr (+0x50/+0x58) for tool.group & tool.category!
            const auto* pn   = *reinterpret_cast<const uint8_t* const*>(cur_vd + 0x38);
            const auto* node = *reinterpret_cast<const uint8_t* const*>(cur_vd + 0x30);
            if (pn && node && *reinterpret_cast<const int32_t*>(pn + 0x08) > 0) {
                std::memcpy(out.uuid16, node + 0x80, 16);
                size_t nl = 0;
                if (!read_pwstring_pod_seh(node + 0x90, out.name, 128, nl) || nl == 0) {
                    if (*reinterpret_cast<const int32_t*>(node + 0x110) != 0) {
                        read_pwstring_pod_seh(node + 0x118, out.name, 128, nl);
                    }
                }
                const uint8_t* cur = node;
                const uint8_t* top_non_root = nullptr;
                for (int d = 0; d < 8 && cur; ++d) {
                    const auto* ppn = *reinterpret_cast<const uint8_t* const*>(cur + 0x58);
                    const auto* ppx = *reinterpret_cast<const uint8_t* const*>(cur + 0x50);
                    if (!ppn || !ppx || *reinterpret_cast<const int32_t*>(ppn + 0x08) <= 0) break;
                    if (ppx == root) break;
                    if (d == 0) {
                        size_t gl = 0;
                        if (!read_pwstring_pod_seh(ppx + 0x90, out.group, 128, gl) || gl == 0) {
                            if (*reinterpret_cast<const int32_t*>(ppx + 0x110) != 0) read_pwstring_pod_seh(ppx + 0x118, out.group, 128, gl);
                        }
                    }
                    top_non_root = ppx;
                    cur = ppx;
                }
                if (top_non_root) {
                    size_t cl = 0;
                    if (!read_pwstring_pod_seh(top_non_root + 0x90, out.category, 128, cl) || cl == 0) {
                        if (*reinterpret_cast<const int32_t*>(top_non_root + 0x110) != 0) read_pwstring_pod_seh(top_non_root + 0x118, out.category, 128, cl);
                    }
                }
            }

            auto find_holder = [&](uint32_t pid) -> const uint8_t* {
                const uint8_t* h = pw_variant_find_prop_holder_seh(cur_vd, pid);
                if (!h && com_vd) h = pw_variant_find_prop_holder_seh(com_vd, pid);
                return h;
            };
            auto read_i32 = [&](uint32_t pid, int32_t& dst) -> bool {
                const uint8_t* h = find_holder(pid);
                if (!h) return false;
                dst = *reinterpret_cast<const int32_t*>(h + 0x08);
                return true;
            };
            auto read_bool = [&](uint32_t pid) -> bool {
                const uint8_t* h = find_holder(pid);
                return h && (*reinterpret_cast<const uint32_t*>(h + 0x08) != 0u);
            };
            auto read_dbl = [&](uint32_t pid, double& dst) -> bool {
                const uint8_t* h = find_holder(pid);
                if (!h) return false;
                dst = *reinterpret_cast<const double*>(h + 0x08);
                return std::isfinite(dst);
            };

            out.has_brush_size     = read_dbl(0x03E8u, out.brush_size);
            out.has_opacity        = read_i32(0x000Au, out.opacity);
            out.has_anti_alias     = read_i32(0x0014u, out.anti_alias);
            out.has_blend          = read_i32(0x001Eu, out.blend);
            out.has_stabilization  = read_i32(0x0028u, out.stabilization);
            out.has_density        = read_i32(0x03FCu, out.density);
            out.has_hardness       = read_i32(0x0406u, out.hardness);
            out.color_mixing       = read_bool(0x043Eu);
            out.post_correction    = read_bool(0x047Eu);
            out.vector_eraser      = read_bool(0x04BCu);
            out.erase_all_layers   = read_bool(0x04C4u);
            out.enable_snap        = read_bool(0x04CEu);
            out.do_not_exceed_ref  = read_bool(0x04E2u);
            out.dual_brush         = read_bool(0x0776u);
            out.refer_multiple     = read_bool(0x1388u);
            out.fill_vector_center = read_bool(0x139Cu);
            out.close_gap          = read_bool(0x13ECu);
            out.area_scaling       = read_bool(0x13F6u);
            out.has_tolerance      = read_dbl(0x1400u, out.tolerance);
            out.fill_anti_alias    = read_bool(0x140Au);
            out.valid = true;
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static void sp_addref_seh(const BoostSharedPtr& sp) noexcept {
        if (!sp.ctrl || reinterpret_cast<uintptr_t>(sp.ctrl) < 0x10000ULL) return;
        __try {
            _InterlockedIncrement(reinterpret_cast<volatile long*>(sp.ctrl + 0x08));
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }

    static const uint8_t* find_tool_prop_holder_on_tm_seh(void* tm_ptr, uint32_t pid) noexcept {
        if (!tm_ptr || pid == 0) return nullptr;
        __try {
            const auto* vm = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(tm_ptr) + 0x40);
            if (!vm || reinterpret_cast<uintptr_t>(vm) < 0x10000ULL) return nullptr;
            const auto* cur_vd = *reinterpret_cast<const uint8_t* const*>(vm + 0xC0);
            const auto* com_vd = *reinterpret_cast<const uint8_t* const*>(vm + 0xB0);
            const uint8_t* h = pw_variant_find_prop_holder_seh(cur_vd, pid);
            if (!h && com_vd) h = pw_variant_find_prop_holder_seh(com_vd, pid);
            return h;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return nullptr;
        }
    }

    enum class ToolHolderKind : uint8_t {
        Unknown = 0, Int32, Uint32, Double, SLength, Float, Int64, Uint64, RgbColor, PwStringSp
    };

    struct ToolHolderValPod {
        ToolHolderKind kind = ToolHolderKind::Unknown;
        int32_t        i32  = 0;
        uint32_t       u32  = 0;
        double         dbl  = 0.0;
        int32_t        unit = 0;
        int64_t        i64  = 0;
        uint64_t       u64  = 0;
        uint8_t        r = 0, g = 0, b = 0;
        wchar_t        str[128]{};
    };

    static bool read_tool_holder_pod_seh(const uint8_t* exe_base, const uint8_t* holder, ToolHolderValPod& out) noexcept {
        std::memset(&out, 0, sizeof(out));
        if (!exe_base || !holder || reinterpret_cast<uintptr_t>(holder) < 0x10000ULL) return false;
        __try {
            const uintptr_t vt = *reinterpret_cast<const uintptr_t*>(holder);
            const uintptr_t base = reinterpret_cast<uintptr_t>(exe_base);
            if (vt < base) return false;
            const uint64_t vt_rva = static_cast<uint64_t>(vt - base);
            if (vt_rva == 0x4B548F0ULL) {
                out.kind = ToolHolderKind::Int32;
                out.i32  = *reinterpret_cast<const int32_t*>(holder + 0x08);
                return true;
            }
            if (vt_rva == 0x4B57450ULL) {
                out.kind = ToolHolderKind::Uint32;
                out.u32  = *reinterpret_cast<const uint32_t*>(holder + 0x08);
                return true;
            }
            if (vt_rva == 0x4B560E0ULL) {
                out.kind = ToolHolderKind::Double;
                out.dbl  = *reinterpret_cast<const double*>(holder + 0x08);
                return std::isfinite(out.dbl);
            }
            if (vt_rva == 0x4B68450ULL) {
                out.kind = ToolHolderKind::SLength;
                out.dbl  = *reinterpret_cast<const double*>(holder + 0x08);
                out.unit = *reinterpret_cast<const int32_t*>(holder + 0x10);
                return std::isfinite(out.dbl);
            }
            if (vt_rva == 0x4D85128ULL) {
                out.kind = ToolHolderKind::Float;
                out.dbl  = static_cast<double>(*reinterpret_cast<const float*>(holder + 0x08));
                return std::isfinite(out.dbl);
            }
            if (vt_rva == 0x4B53210ULL) {
                out.kind = ToolHolderKind::Int64;
                out.i64  = *reinterpret_cast<const int64_t*>(holder + 0x08);
                return true;
            }
            if (vt_rva == 0x4BDD838ULL) {
                out.kind = ToolHolderKind::Uint64;
                out.u64  = *reinterpret_cast<const uint64_t*>(holder + 0x08);
                return true;
            }
            if (vt_rva == 0x4B560C0ULL) {
                out.kind = ToolHolderKind::RgbColor;
                out.r = static_cast<uint8_t>((*reinterpret_cast<const uint32_t*>(holder + 0x08)) >> 24);
                out.g = static_cast<uint8_t>((*reinterpret_cast<const uint32_t*>(holder + 0x0C)) >> 24);
                out.b = static_cast<uint8_t>((*reinterpret_cast<const uint32_t*>(holder + 0x10)) >> 24);
                return true;
            }
            if (vt_rva == 0x4B626B8ULL) {
                out.kind = ToolHolderKind::PwStringSp;
                const auto* sp_p = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
                size_t sl = 0;
                if (sp_p && reinterpret_cast<uintptr_t>(sp_p) >= 0x10000ULL) {
                    read_pwstring_pod_seh(sp_p, out.str, 128, sl);
                }
                return true;
            }
            return false;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Pen dynamics: boost::any holder of shared_ptr<PWBrushEffectorSettings> (0x4B666E0). The fields are the ones
    // PWBrushEffectorSettings::ToBlob 0x2E57FD0 saves; each curve is a PWBrushEffectorGraphData with its points at
    // +0x60 and their count at +0x160. Read directly, so nothing in CSP runs for it.
    static bool read_tool_fx_seh(const uint8_t* exe_base, const uint8_t* holder, ToolFx& out) noexcept {
        out = {};
        if (!exe_base || !holder || reinterpret_cast<uintptr_t>(holder) < 0x10000ULL) return false;
        __try {
            const uintptr_t base = reinterpret_cast<uintptr_t>(exe_base);
            if (*reinterpret_cast<const uintptr_t*>(holder) != base + 0x4B666E0ULL) return false;
            const auto* fx = *reinterpret_cast<const uint8_t* const*>(holder + 0x08);
            if (!fx || reinterpret_cast<uintptr_t>(fx) < 0x10000ULL ||
                *reinterpret_cast<const uintptr_t*>(fx) != base + 0x4D5B090ULL) {
                return false;
            }
            out.on           = *reinterpret_cast<const uint32_t*>(fx + 0x08);
            out.offered      = *reinterpret_cast<const uint32_t*>(fx + 0x0C);
            out.pressure_min = *reinterpret_cast<const int32_t*>(fx + 0x14);
            out.tilt_min     = *reinterpret_cast<const int32_t*>(fx + 0x18);
            out.tilt_max     = *reinterpret_cast<const int32_t*>(fx + 0x1C);
            out.velocity_min = *reinterpret_cast<const int32_t*>(fx + 0x20);
            out.random_min   = *reinterpret_cast<const int32_t*>(fx + 0x24);
            for (int i = 0; i < 3; ++i) {
                const auto* g = *reinterpret_cast<const uint8_t* const*>(fx + 0x28 + 0x10 * i);
                if (!g) continue;
                if (reinterpret_cast<uintptr_t>(g) < 0x10000ULL || *reinterpret_cast<const uintptr_t*>(g) != base + 0x4D26C38ULL) return false;
                const int32_t n = *reinterpret_cast<const int32_t*>(g + 0x160);
                if (n < 0 || n > kFxMaxCurvePoints) return false;
                out.curve[i].count = n;
                std::memcpy(out.curve[i].xy, g + 0x60, static_cast<size_t>(n) * 16u);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static std::wstring format_tool_holder_val_str(const ToolHolderValPod& pod) {
        switch (pod.kind) {
            case ToolHolderKind::Int32:   return std::to_wstring(pod.i32);
            case ToolHolderKind::Uint32:  return std::to_wstring(pod.u32);
            case ToolHolderKind::Double:
            case ToolHolderKind::SLength:
            case ToolHolderKind::Float:   return actions_dsl::format_num(pod.dbl);
            case ToolHolderKind::Int64:   return std::to_wstring(pod.i64);
            case ToolHolderKind::Uint64:  return std::to_wstring(pod.u64);
            case ToolHolderKind::RgbColor: {
                wchar_t hx[16]{};
                std::swprintf(hx, 16, L"#%02X%02X%02X", pod.r, pod.g, pod.b);
                return hx;
            }
            case ToolHolderKind::PwStringSp: return pod.str;
            default: return L"";
        }
    }

    bool format_tool_prop_for_recording_seh(uint32_t pid, const uint8_t* holder, std::wstring& out_key, std::wstring& out_val) const {
        out_key.clear();
        out_val.clear();
        ToolHolderValPod pod{};
        if (!read_tool_holder_pod_seh(exe_base_, holder, pod)) {
            ToolFx fx{};
            if (!read_tool_fx_seh(exe_base_, holder, fx)) return false;
            wchar_t kbuf[32]{};
            std::swprintf(kbuf, 32, L"tool.prop.0x%X", pid);
            out_key = kbuf;
            out_val = encode_tool_fx(fx);
            return !out_val.empty();
        }

        switch (pid) {
            case 0x03E8u: out_key = L"tool.brush_size";       out_val = actions_dsl::format_num(pod.dbl); return true;
            case 0x000Au: out_key = L"tool.opacity";          out_val = std::to_wstring(pod.kind == ToolHolderKind::Uint32 ? static_cast<int32_t>(pod.u32) : pod.i32); return true;
            case 0x0014u: out_key = L"tool.anti_alias";       out_val = anti_alias_label(pod.i32); return true;
            case 0x001Eu: out_key = L"tool.blend";            out_val = rec_blend_value(pod.i32); return true;
            case 0x0028u: out_key = L"tool.stabilization";    out_val = std::to_wstring(pod.kind == ToolHolderKind::Uint32 ? static_cast<int32_t>(pod.u32) : pod.i32); return true;
            case 0x03FCu: out_key = L"tool.density";          out_val = std::to_wstring(pod.i32); return true;
            case 0x0406u: out_key = L"tool.hardness";         out_val = std::to_wstring(pod.i32); return true;
            case 0x043Eu: out_key = L"tool.color_mixing";     out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x047Eu: out_key = L"tool.post_correction";  out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x04BCu: out_key = L"tool.vector_eraser";    out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x04C4u: out_key = L"tool.erase_all_layers"; out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x04CEu: out_key = L"tool.enable_snap";      out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x04E2u: out_key = L"tool.do_not_exceed_ref";out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x0776u: out_key = L"tool.dual_brush";       out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x1388u: out_key = L"tool.refer_multiple";   out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x139Cu: out_key = L"tool.fill_vector_center"; out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x13ECu: out_key = L"tool.close_gap";        out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x13F6u: out_key = L"tool.area_scaling";     out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            case 0x1400u: out_key = L"tool.tolerance";        out_val = actions_dsl::format_num(pod.dbl); return true;
            case 0x140Au: out_key = L"tool.fill_anti_alias";  out_val = (pod.u32 || pod.i32) ? L"true" : L"false"; return true;
            default: break;
        }
        // Generic writable tool property (supports ALL CSP brush/pen/fill/ruler/selection/text settings!)
        if (pod.kind == ToolHolderKind::Int32 || pod.kind == ToolHolderKind::Uint32 ||
            pod.kind == ToolHolderKind::Double || pod.kind == ToolHolderKind::SLength ||
            pod.kind == ToolHolderKind::RgbColor) {
            wchar_t kbuf[32]{};
            std::swprintf(kbuf, 32, L"tool.prop.0x%X", pid);
            out_key = kbuf;
            out_val = format_tool_holder_val_str(pod);
            return !out_val.empty();
        }
        return false;
    }

    std::wstring read_dynamic_tool_prop_str(const std::wstring& id_str) const {
        if (!fn_get_main_tm_ || id_str.empty()) return L"";
        uint32_t pid = static_cast<uint32_t>(std::wcstoul(id_str.c_str(), nullptr, 0));
        if (pid == 0) return L"";
        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return L"";
        const uint8_t* h = find_tool_prop_holder_on_tm_seh(tm.ptr, pid);
        ToolHolderValPod pod{};
        ToolFx fx{};
        std::wstring res;
        if (h && read_tool_holder_pod_seh(exe_base_, h, pod)) {
            res = format_tool_holder_val_str(pod);
        } else if (h && read_tool_fx_seh(exe_base_, h, fx)) {
            res = encode_tool_fx(fx);
        } else if (h) {
            uint32_t raw_u = 0;
            if (read_dynamic_tool_prop_u32_seh(tm.ptr, pid, raw_u)) res = std::to_wstring(raw_u);
        }
        release_sp_seh(tm);
        return res;
    }

    static bool read_dynamic_tool_prop_u32_seh(void* tm_ptr, uint32_t pid, uint32_t& out_val) noexcept {
        out_val = 0;
        if (!tm_ptr || pid == 0) return false;
        __try {
            const uint8_t* h = find_tool_prop_holder_on_tm_seh(tm_ptr, pid);
            if (!h) return false;
            out_val = *reinterpret_cast<const uint32_t*>(h + 0x08);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    struct LiveEnvPod {
        int32_t color_slot        = 0; // 0=Main, 1=Sub, -1=Transparent
        uint8_t main_r            = 0, main_g = 0, main_b = 0;
        uint8_t sub_r             = 0, sub_g  = 0, sub_b  = 0;
        bool    has_color         = false;
        bool    has_selection     = false;
        bool    tl_playing        = false;
        bool    tl_has_frame      = false;
        int32_t tl_frame_1b       = 1;
        int32_t tl_start_1b       = 1;
        int32_t tl_end_1b         = 24;
        double  tl_fps            = 24.0;
        bool    tl_loop_play      = false;
        bool    tl_onion_skin     = false;
        bool    tl_enabled        = false;
        bool    tl_visible        = false;
        bool    has_view          = false;
        double  view_zoom         = 100.0;
        double  view_rotation     = 0.0;
        bool    view_flip_h       = false;
        bool    view_flip_v       = false;
        bool    view_grid         = false;
        bool    view_ruler_bar    = false;
        bool    view_snap_ruler   = false;
        bool    view_snap_special = false;
        bool    view_snap_grid    = false;
        bool    view_snap_object  = false;
        bool    view_snap_ctrlpt  = false;
        bool    view_snap_canvas  = false;
    };

    bool acquire_active_cm_seh(BoostSharedPtr& out_cm) const noexcept {
        out_cm = { nullptr, nullptr };
        if (!exe_base_ || !fn_get_active_cm_) return false;
        __try {
            const auto* ctx_p = g_sym_table.global_ptr<void* const>("PWAppContextPtr");
            if (!ctx_p || !*ctx_p) return false;
            void* ur_app = *reinterpret_cast<void* const*>(*ctx_p);
            if (!ur_app) return false;
            fn_get_active_cm_(ur_app, &out_cm);
            return out_cm.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_cm = { nullptr, nullptr };
            return false;
        }
    }

    // Verified CSP 5.2.1.0 chain: URApp -> FindMainCanvasControllerByModel (0x3FF9D0 / 0x3FF860)
    //   -> PWController::GetWindow (0x1A5BB90) -> CanvasView::FromWindow (0x2ADBD90)
    bool acquire_active_canvas_view_seh(BoostSharedPtr& out_view) const noexcept {
        out_view = { nullptr, nullptr };
        if (!exe_base_ || !g_sym_table.map_loaded() || !fn_get_active_cm_) return false;
        BoostSharedPtr cm{ nullptr, nullptr };
        BoostSharedPtr ctrl{ nullptr, nullptr };
        BoostSharedPtr win{ nullptr, nullptr };
        bool ok = false;
        __try {
            const auto* ctx_p = g_sym_table.global_ptr<void* const>("PWAppContextPtr");
            if (!ctx_p || !*ctx_p) return false;
            void* ur_app = *reinterpret_cast<void* const*>(*ctx_p);
            if (!ur_app) return false;
            fn_get_active_cm_(ur_app, &cm);
            if (cm.ptr && cm.ctrl) {
                using FindCtrlFn = BoostSharedPtr*(__fastcall*)(void* urapp, BoostSharedPtr* out_sp, BoostSharedPtr* cm_owned);
                BoostSharedPtr cm_copy = cm;
                sp_addref_seh(cm_copy);
                reinterpret_cast<FindCtrlFn>(exe_base_ + 0x3FF9D0ULL)(ur_app, &ctrl, &cm_copy);
                if (!ctrl.ptr) {
                    BoostSharedPtr cm_copy2 = cm;
                    sp_addref_seh(cm_copy2);
                    reinterpret_cast<FindCtrlFn>(exe_base_ + 0x3FF860ULL)(ur_app, &ctrl, &cm_copy2);
                }
                if (ctrl.ptr) {
                    using GetWinFn = BoostSharedPtr*(__fastcall*)(void* ctrl_p, BoostSharedPtr* out_w);
                    reinterpret_cast<GetWinFn>(exe_base_ + 0x1A5BB90ULL)(ctrl.ptr, &win);
                    if (win.ptr && win.ctrl) {
                        using FromWinFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_v, BoostSharedPtr* win_owned);
                        BoostSharedPtr win_copy = win;
                        sp_addref_seh(win_copy);
                        reinterpret_cast<FromWinFn>(exe_base_ + 0x2ADBD90ULL)(&out_view, &win_copy);
                        ok = (out_view.ptr != nullptr && out_view.ctrl != nullptr);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
            out_view = { nullptr, nullptr };
        }
        release_sp_seh(win);
        release_sp_seh(ctrl);
        release_sp_seh(cm);
        return ok;
    }

    // Synchronous universal CSP command state query (same sequence as 0x1CC0A80!)
    bool query_cmd_toggle_state_seh(uint32_t evt_id, bool& out_enabled, bool& out_checked) const noexcept {
        out_enabled = false;
        out_checked = false;
        if (!exe_base_ || !g_sym_table.map_loaded() || evt_id == 0u) return false;
        __try {
            using SymGetFn   = uint32_t(__fastcall*)(const void*);
            using EvCtorFn   = void*(__fastcall*)(void*, uint32_t);
            using EvDtorFn   = void(__fastcall*)(void*);
            using ParamCtor  = void*(__fastcall*)(void*);
            using ParamDtor  = void(__fastcall*)(void*);
            using EvPackFn   = void(__fastcall*)(void*, void*);
            using QueryFn    = void(__fastcall*)(void*);
            auto fn_sym_get = g_sym_table.helper_fn<SymGetFn>("EvtId::Get");
            if (!fn_sym_get) return false;
            const uint32_t upd_sym = fn_sym_get(exe_base_ + 0x5F81000ULL);
            if (upd_sym == 0u) return false;
            alignas(16) uint8_t cmd_ev[0x80]{};
            alignas(16) uint8_t ev_param[0x80]{};
            reinterpret_cast<EvCtorFn>(exe_base_ + 0x1A606F0ULL)(cmd_ev, upd_sym);
            *reinterpret_cast<uint32_t*>(cmd_ev + 0x08) = evt_id;
            reinterpret_cast<ParamCtor>(exe_base_ + 0x1A09F10ULL)(ev_param);
            reinterpret_cast<EvPackFn>(exe_base_ + 0x1A60910ULL)(cmd_ev, ev_param);
            reinterpret_cast<QueryFn>(exe_base_ + 0x1A602A0ULL)(ev_param);
            reinterpret_cast<EvPackFn>(exe_base_ + 0x1A60A60ULL)(cmd_ev, ev_param);
            out_enabled = (*reinterpret_cast<const int32_t*>(cmd_ev + 0x14) != 0);
            out_checked = (*reinterpret_cast<const int32_t*>(cmd_ev + 0x18) != 0);
            reinterpret_cast<ParamDtor>(exe_base_ + 0x1A09F40ULL)(ev_param);
            reinterpret_cast<EvDtorFn>(exe_base_ + 0x1A607D0ULL)(cmd_ev);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool set_cmd_toggle_by_ascii_seh(const char* guid, const char* ascii_name, bool want_on) const noexcept {
        if (!fn_evtid_lookup_ || !fn_set_cmd_toggle_ || !guid || !ascii_name || !ascii_name[0]) return false;
        internal_dispatching_cmd_.store(true, std::memory_order_release);
        bool ok = false;
        __try {
            const uint32_t eid = fn_evtid_lookup_(guid, ascii_name, 1, 1);
            if (eid != 0u) {
                fn_set_cmd_toggle_(eid, want_on ? 1 : 0);
                ok = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        internal_dispatching_cmd_.store(false, std::memory_order_release);
        return ok;
    }

    void read_live_env_pod_seh(LiveEnvPod& out) const noexcept {
        std::memset(&out, 0, sizeof(out));
        out.tl_frame_1b   = 1;
        out.tl_start_1b   = 1;
        out.tl_end_1b     = 24;
        out.tl_fps        = 24.0;
        out.view_zoom     = 100.0;
        out.view_rotation = 0.0;
        if (!exe_base_ || !g_sym_table.map_loaded()) return;
        __try {
            // 1) Active Drawing Color / Sub Color / Transparent Mode (PWCurrentColorManager @ 0x5F8E458)
            auto* ccm = *reinterpret_cast<uint8_t* const*>(exe_base_ + 0x5F8E458ULL);
            if (ccm && reinterpret_cast<uintptr_t>(ccm) >= 0x10000ULL) {
                using GetRgbFn = void(__fastcall*)(void* pwcol, uint32_t out_rgb[3]);
                auto fn_get_rgb = reinterpret_cast<GetRgbFn>(exe_base_ + 0x1C48B30ULL);
                out.color_slot = *reinterpret_cast<const int32_t*>(ccm + 0x08);
                uint32_t mrgb[3]{};
                if ((*reinterpret_cast<const uint32_t*>(ccm + 0x1C) & 1u) != 0u) {
                    mrgb[0] = *reinterpret_cast<const uint32_t*>(ccm + 0x20);
                    mrgb[1] = *reinterpret_cast<const uint32_t*>(ccm + 0x24);
                    mrgb[2] = *reinterpret_cast<const uint32_t*>(ccm + 0x28);
                } else {
                    fn_get_rgb(ccm + 0x10, mrgb);
                }
                out.main_r = static_cast<uint8_t>(mrgb[0] >> 24);
                out.main_g = static_cast<uint8_t>(mrgb[1] >> 24);
                out.main_b = static_cast<uint8_t>(mrgb[2] >> 24);

                uint32_t srgb[3]{};
                if ((*reinterpret_cast<const uint32_t*>(ccm + 0x7C) & 1u) != 0u) {
                    srgb[0] = *reinterpret_cast<const uint32_t*>(ccm + 0x80);
                    srgb[1] = *reinterpret_cast<const uint32_t*>(ccm + 0x84);
                    srgb[2] = *reinterpret_cast<const uint32_t*>(ccm + 0x88);
                } else {
                    fn_get_rgb(ccm + 0x70, srgb);
                }
                out.sub_r = static_cast<uint8_t>(srgb[0] >> 24);
                out.sub_g = static_cast<uint8_t>(srgb[1] >> 24);
                out.sub_b = static_cast<uint8_t>(srgb[2] >> 24);
                out.has_color = true;
            }
            // 2) Global Loop Play toggle (g_loop_play @ 0x5B829FC)
            if (const int32_t* glp = g_sym_table.global_ptr<const int32_t>("g_loop_play")) {
                out.tl_loop_play = (*glp != 0);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}

        // 2b) Timeline Palette visibility via universal command query
        if (fn_evtid_lookup_) {
            __try {
                const uint32_t tv_eid = fn_evtid_lookup_("742DEA58-ED6B-4402-BC11-20DFC6D08040", "windowshowtimelinepalette", 1, 0);
                if (tv_eid != 0u) {
                    bool en = false, chk = false;
                    if (query_cmd_toggle_state_seh(tv_eid, en, chk)) out.tl_visible = chk;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }

        // 3) Active CanvasModel -> Selection Active + Timeline State + Grid
        BoostSharedPtr cm{ nullptr, nullptr };
        if (acquire_active_cm_seh(cm) && cm.ptr) {
            __try {
                const auto* m = reinterpret_cast<const uint8_t*>(cm.ptr);
                // PWCanvasModel + 0x100 (doc) -> +0xA0 (page) -> +0x98 (PWSelectArea) -> +0x28 (IsSelected)
                const auto* doc  = *reinterpret_cast<const uint8_t* const*>(m + 0x100);
                const auto* page = (doc  && reinterpret_cast<uintptr_t>(doc)  >= 0x10000ULL) ? *reinterpret_cast<const uint8_t* const*>(doc  + 0xA0) : nullptr;
                const auto* sa   = (page && reinterpret_cast<uintptr_t>(page) >= 0x10000ULL) ? *reinterpret_cast<const uint8_t* const*>(page + 0x98) : nullptr;
                if (sa && reinterpret_cast<uintptr_t>(sa) >= 0x10000ULL) {
                    out.has_selection = (*reinterpret_cast<const int32_t*>(sa + 0x28) != 0);
                }
                // Onion skin (0x2A9BDB0) & Timeline enabled (0x2A98BB0)
                using CmBoolFn = int32_t(__fastcall*)(void*);
                out.tl_onion_skin = (reinterpret_cast<CmBoolFn>(exe_base_ + 0x2A9BDB0ULL)(cm.ptr) != 0);
                out.tl_enabled    = (reinterpret_cast<CmBoolFn>(exe_base_ + 0x2A98BB0ULL)(cm.ptr) != 0);

                // Grid visibility (CM::GetGridLayer 0x2A82100 -> Grid::IsVisible 0x23DCDE0)
                if (cm.ctrl) {
                    using GetGridFn = BoostSharedPtr*(__fastcall*)(BoostSharedPtr* out_g, BoostSharedPtr* cm_owned);
                    using GridVisFn = int32_t(__fastcall*)(BoostSharedPtr* g_owned);
                    BoostSharedPtr cm_copy = cm;
                    sp_addref_seh(cm_copy);
                    BoostSharedPtr grid_sp{ nullptr, nullptr };
                    reinterpret_cast<GetGridFn>(exe_base_ + 0x2A82100ULL)(&grid_sp, &cm_copy);
                    if (grid_sp.ptr && grid_sp.ctrl) {
                        out.view_grid = (reinterpret_cast<GridVisFn>(exe_base_ + 0x23DCDE0ULL)(&grid_sp) != 0);
                        grid_sp = { nullptr, nullptr };
                    } else {
                        release_sp_seh(grid_sp);
                    }
                }

                // PWCanvasModel + 0x1B8 (PWTimeLineController)
                auto* tl_ctrl = *reinterpret_cast<uint8_t* const*>(m + 0x1B8);
                if (tl_ctrl && reinterpret_cast<uintptr_t>(tl_ctrl) >= 0x10000ULL) {
                    using TlDblFn  = double(__fastcall*)(void*);
                    using TlBoolFn = int32_t(__fastcall*)(void*);
                    out.tl_playing   = (reinterpret_cast<TlBoolFn>(exe_base_ + 0x2BB11F0ULL)(tl_ctrl) != 0);
                    out.tl_loop_play = (reinterpret_cast<TlBoolFn>(exe_base_ + 0x2BB11D0ULL)(tl_ctrl) != 0);
                    const double f0  = reinterpret_cast<TlDblFn>(exe_base_ + 0x2BAB710ULL)(tl_ctrl);
                    const double s0  = reinterpret_cast<TlDblFn>(exe_base_ + 0x2BAFBE0ULL)(tl_ctrl);
                    const double e0  = reinterpret_cast<TlDblFn>(exe_base_ + 0x2BAAD20ULL)(tl_ctrl);
                    const double fps = reinterpret_cast<TlDblFn>(exe_base_ + 0x2BABD50ULL)(tl_ctrl);
                    if (std::isfinite(f0) && f0 >= 0.0 && f0 < 100000.0) {
                        out.tl_has_frame = true;
                        out.tl_frame_1b  = static_cast<int32_t>(std::llround(f0)) + 1;
                    }
                    if (std::isfinite(s0) && s0 >= 0.0 && s0 < 100000.0) out.tl_start_1b = static_cast<int32_t>(std::llround(s0)) + 1;
                    if (std::isfinite(e0) && e0 >= 0.0 && e0 < 100000.0) out.tl_end_1b   = static_cast<int32_t>(std::llround(e0)) + 1;
                    if (std::isfinite(fps) && fps > 0.0 && fps <= 240.0) out.tl_fps      = fps;
                }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            release_sp_seh(cm);
        }

        // 4) Active CanvasView -> Zoom, Rotation, Flip H/V, Ruler Bar, 6 Snaps
        BoostSharedPtr view{ nullptr, nullptr };
        if (acquire_active_canvas_view_seh(view) && view.ptr && view.ctrl) {
            __try {
                using ViewDblFn  = double(__fastcall*)(BoostSharedPtr*);
                using ViewBoolFn = int32_t(__fastcall*)(BoostSharedPtr*);
                auto call_vd = [&](uint64_t rva) -> double {
                    BoostSharedPtr cp = view;
                    sp_addref_seh(cp);
                    return reinterpret_cast<ViewDblFn>(exe_base_ + rva)(&cp);
                };
                auto call_vb = [&](uint64_t rva) -> bool {
                    BoostSharedPtr cp = view;
                    sp_addref_seh(cp);
                    return reinterpret_cast<ViewBoolFn>(exe_base_ + rva)(&cp) != 0;
                };
                const double zm = call_vd(0x2ADE4E0ULL);
                const double rt = call_vd(0x2ADD7D0ULL);
                if (std::isfinite(zm) && zm > 0.0) out.view_zoom = zm;
                if (std::isfinite(rt))             out.view_rotation = rt;
                out.view_flip_h       = call_vb(0x2ADE2E0ULL);
                out.view_flip_v       = call_vb(0x2ADE3E0ULL);
                out.view_ruler_bar    = call_vb(0x2AE1910ULL);
                out.view_snap_ruler   = call_vb(0x2AE10F0ULL);
                out.view_snap_special = call_vb(0x2AE23E0ULL);
                out.view_snap_grid    = call_vb(0x2AE0ED0ULL);
                out.view_snap_object  = call_vb(0x2AE0FE0ULL);
                out.view_snap_ctrlpt  = call_vb(0x2AE0840ULL);
                out.view_snap_canvas  = call_vb(0x2AE0510ULL);
                out.has_view          = true;
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
            release_sp_seh(view);
        }
    }

    static const wchar_t* anti_alias_label(int32_t v) noexcept {
        switch (v) {
            case 0:  return L"None";
            case 1:  return L"Weak";
            case 2:  return L"Medium";
            case 3:  return L"Strong";
            default: return L"Medium";
        }
    }

    static const wchar_t* expr_color_label(LayerExprColor ec) noexcept {
        switch (ec) {
            case LayerExprColor::Color:      return L"Color";
            case LayerExprColor::Gray:       return L"Gray";
            case LayerExprColor::Monochrome: return L"Monochrome";
            default:                         return L"Color";
        }
    }

    void seed_context_from_layer(
        actions_dsl::EvalContext& ctx,
        const LayerSnapshot&      s,
        const std::wstring&       parent_name,
        void*                     lptr,
        const LayerExtraStatesPod* ex = nullptr
    ) const {
        LayerExtraStatesPod local_ex{};
        if (!ex && lptr) {
            LayerSnapshot tmp{};
            read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(lptr), tmp, nullptr, &local_ex);
            ex = &local_ex;
        }
        ctx.vars[L"layer.name"]           = s.name;
        ctx.vars[L"layer.uuid"]           = layer_uuid_to_hex(s.uuid);
        ctx.vars[L"layer.parent_name"]    = parent_name;
        ctx.vars[L"layer.kind"]           = layer_kind_label(static_cast<int32_t>(s.kind));
        ctx.vars[L"layer.color_tag"]      = color_tag_label(s.color_tag);
        ctx.vars[L"layer.blend"]          = blend_mode_label(s.blend_mode);
        ctx.vars[L"layer.expr_color"]     = expr_color_label(s.expr_color);
        ctx.vars[L"layer.locked"]         = (s.toggle_flags & kToggleLockLayer)        ? L"true" : L"false";
        ctx.vars[L"layer.lock_alpha"]     = (s.toggle_flags & kToggleLockTransparent)  ? L"true" : L"false";
        ctx.vars[L"layer.clipped"]        = (s.toggle_flags & kToggleClipped)          ? L"true" : L"false";
        ctx.vars[L"layer.reference"]      = (s.toggle_flags & kToggleReference)        ? L"true" : L"false";
        ctx.vars[L"layer.draft"]          = (s.toggle_flags & kToggleDraft)            ? L"true" : L"false";
        ctx.vars[L"layer.layer_color"]    = (s.toggle_flags & kToggleLayerColorEffect) ? L"true" : L"false";
        ctx.vars[L"layer.has_mask"]       = (s.toggle_flags & kToggleHasMask)          ? L"true" : L"false";
        ctx.vars[L"layer.in_anim_folder"] = (s.toggle_flags & kToggleInsideAnimFolder) ? L"true" : L"false";
        if (ex) {
            ctx.vars[L"layer.visible"]        = ex->visible        ? L"true" : L"false";
            ctx.vars[L"layer.opacity"]        = std::to_wstring(ex->opacity_pct);
            ctx.vars[L"layer.mask_enabled"]   = ex->mask_enabled   ? L"true" : L"false";
            ctx.vars[L"layer.mask_linked"]    = ex->mask_linked    ? L"true" : L"false";
            ctx.vars[L"layer.show_mask_area"] = ex->show_mask_area ? L"true" : L"false";
            ctx.vars[L"layer.editing_mask"]   = ex->editing_mask   ? L"true" : L"false";
            ctx.vars[L"layer.is_folder"]      = ex->is_folder      ? L"true" : L"false";
        }
        const bool emp = is_layer_empty_avx2_seh(lptr);
        ctx.vars[L"layer.is_empty"]   = emp ? L"true" : L"false";
        ctx.vars[L"layer.has_pixels"] = emp ? L"false" : L"true";
    }

    void seed_live_tool_and_env_context(actions_dsl::EvalContext& ctx) const {
        if (fn_get_main_tm_) {
            BoostSharedPtr tm{ nullptr, nullptr };
            if (call_get_main_tm_seh(tm) && tm.ptr) {
                LiveToolSnapshotPod ts{};
                if (read_live_tool_pod_seh(tm.ptr, ts) && ts.valid) {
                    ctx.vars[L"tool.name"]               = ts.name;
                    ctx.vars[L"tool.group"]              = ts.group[0] ? ts.group : ts.category;
                    ctx.vars[L"tool.category"]           = ts.category[0] ? ts.category : ts.group;
                    const std::wstring cur_tuuid         = uuid16_to_hex(ts.uuid16);
                    ctx.vars[L"tool.uuid"]               = cur_tuuid;
                    {
                        std::lock_guard<std::mutex> lk(mtx_);
                        ToolHistoryEntry prev{};
                        if (pick_previous_tool_from_history(tool_history_, 1, ToolHistoryEntry{ cur_tuuid, ts.name, false }, prev, true)) {
                            ctx.vars[L"tool.prev_name"] = prev.name;
                            ctx.vars[L"tool.prev_uuid"] = prev.uuid_hex;
                        }
                    }
                    if (ts.has_brush_size)    ctx.vars[L"tool.brush_size"]    = actions_dsl::format_num(ts.brush_size);
                    if (ts.has_opacity)       ctx.vars[L"tool.opacity"]       = std::to_wstring(ts.opacity);
                    if (ts.has_anti_alias)    ctx.vars[L"tool.anti_alias"]    = anti_alias_label(ts.anti_alias);
                    if (ts.has_blend)         ctx.vars[L"tool.blend"]         = blend_mode_label(ts.blend);
                    if (ts.has_stabilization) ctx.vars[L"tool.stabilization"] = std::to_wstring(ts.stabilization);
                    if (ts.has_density)       ctx.vars[L"tool.density"]       = std::to_wstring(ts.density);
                    if (ts.has_hardness)      ctx.vars[L"tool.hardness"]      = std::to_wstring(ts.hardness);
                    ctx.vars[L"tool.color_mixing"]       = ts.color_mixing       ? L"true" : L"false";
                    ctx.vars[L"tool.post_correction"]    = ts.post_correction    ? L"true" : L"false";
                    ctx.vars[L"tool.vector_eraser"]      = ts.vector_eraser      ? L"true" : L"false";
                    ctx.vars[L"tool.erase_all_layers"]   = ts.erase_all_layers   ? L"true" : L"false";
                    ctx.vars[L"tool.enable_snap"]        = ts.enable_snap        ? L"true" : L"false";
                    ctx.vars[L"tool.do_not_exceed_ref"]  = ts.do_not_exceed_ref  ? L"true" : L"false";
                    ctx.vars[L"tool.dual_brush"]         = ts.dual_brush         ? L"true" : L"false";
                    ctx.vars[L"tool.refer_multiple"]     = ts.refer_multiple     ? L"true" : L"false";
                    ctx.vars[L"tool.fill_vector_center"] = ts.fill_vector_center ? L"true" : L"false";
                    ctx.vars[L"tool.close_gap"]          = ts.close_gap          ? L"true" : L"false";
                    ctx.vars[L"tool.area_scaling"]       = ts.area_scaling       ? L"true" : L"false";
                    if (ts.has_tolerance) ctx.vars[L"tool.tolerance"] = actions_dsl::format_num(ts.tolerance);
                    ctx.vars[L"tool.fill_anti_alias"]    = ts.fill_anti_alias    ? L"true" : L"false";
                }
                release_sp_seh(tm);
            }
        }
        LiveEnvPod env{};
        read_live_env_pod_seh(env);
        if (env.has_color) {
            ctx.vars[L"color.slot"]           = (env.color_slot == -1) ? L"Transparent" : ((env.color_slot == 1) ? L"Sub" : L"Main");
            ctx.vars[L"color.is_transparent"] = (env.color_slot == -1) ? L"true" : L"false";
            wchar_t hex[16]{};
            std::swprintf(hex, 16, L"#%02X%02X%02X", env.main_r, env.main_g, env.main_b);
            ctx.vars[L"color.main_hex"]       = hex;
            std::swprintf(hex, 16, L"#%02X%02X%02X", env.sub_r, env.sub_g, env.sub_b);
            ctx.vars[L"color.sub_hex"]        = hex;
        }
        ctx.vars[L"canvas.has_selection"]     = env.has_selection ? L"true" : L"false";
        ctx.vars[L"timeline.is_playing"]      = env.tl_playing    ? L"true" : L"false";
        ctx.vars[L"timeline.frame"]           = std::to_wstring(env.tl_frame_1b);
        ctx.vars[L"timeline.start_frame"]     = std::to_wstring(env.tl_start_1b);
        ctx.vars[L"timeline.end_frame"]       = std::to_wstring(env.tl_end_1b);
        ctx.vars[L"timeline.fps"]             = actions_dsl::format_num(env.tl_fps);
        ctx.vars[L"timeline.loop_play"]       = env.tl_loop_play  ? L"true" : L"false";
        ctx.vars[L"timeline.onion_skin"]      = env.tl_onion_skin ? L"true" : L"false";
        ctx.vars[L"timeline.enabled"]         = env.tl_enabled    ? L"true" : L"false";
        ctx.vars[L"timeline.visible"]         = env.tl_visible    ? L"true" : L"false";
        const bool tl_active = (custom_cbs_.is_temp_loop_active_fn && custom_cbs_.is_temp_loop_active_fn());
        ctx.vars[L"timeline.temp_loop_active"]= tl_active ? L"true" : L"false";
        if (env.has_view) {
            ctx.vars[L"view.zoom"]               = actions_dsl::format_num(env.view_zoom);
            ctx.vars[L"view.rotation"]           = actions_dsl::format_num(env.view_rotation);
            ctx.vars[L"view.flip_h"]             = env.view_flip_h       ? L"true" : L"false";
            ctx.vars[L"view.flip_v"]             = env.view_flip_v       ? L"true" : L"false";
            ctx.vars[L"view.grid"]               = env.view_grid         ? L"true" : L"false";
            ctx.vars[L"view.ruler_bar"]          = env.view_ruler_bar    ? L"true" : L"false";
            ctx.vars[L"view.snap_ruler"]         = env.view_snap_ruler   ? L"true" : L"false";
            ctx.vars[L"view.snap_special_ruler"] = env.view_snap_special ? L"true" : L"false";
            ctx.vars[L"view.snap_grid"]          = env.view_snap_grid    ? L"true" : L"false";
            ctx.vars[L"view.snap_object"]        = env.view_snap_object  ? L"true" : L"false";
            ctx.vars[L"view.snap_control_point"] = env.view_snap_ctrlpt  ? L"true" : L"false";
            ctx.vars[L"view.snap_canvas"]        = env.view_snap_canvas  ? L"true" : L"false";
        }
    }

    void seed_live_key_context(actions_dsl::EvalContext& ctx, const actions_dsl::KeyEventSnapshot* key_snap) const {
        if (key_snap) {
            actions_dsl::seed_key_snapshot_into_context(ctx, *key_snap);
            return;
        }
        actions_dsl::KeyEventSnapshot live{};
        live.state = L"none";
        live.ctrl  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        live.shift = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0;
        live.alt   = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
        {
            std::lock_guard<std::mutex> lk(key_mtx_);
            live.held_keys = collect_held_keys_string_locked();
        }
        actions_dsl::seed_key_snapshot_into_context(ctx, live);
    }

    void seed_full_live_context(
        actions_dsl::EvalContext&            ctx,
        void*                                override_layer_ptr,
        const actions_dsl::KeyEventSnapshot* key_snap = nullptr
    ) const {
        if (override_layer_ptr) {
            LayerSnapshot snap{};
            LayerExtraStatesPod ex{};
            std::wstring pname;
            if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(override_layer_ptr), snap, &pname, &ex)) {
                seed_context_from_layer(ctx, snap, pname, override_layer_ptr, &ex);
            }
        } else {
            BoostSharedPtr sp{};
            LayerSnapshot snap{};
            std::wstring pname;
            if (query_live_active_layer_sp(sp, snap, pname) && sp.ptr) {
                LayerExtraStatesPod ex{};
                read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(sp.ptr), snap, &pname, &ex);
                seed_context_from_layer(ctx, snap, pname, sp.ptr, &ex);
            }
        }
        seed_live_tool_and_env_context(ctx);
        seed_live_key_context(ctx, key_snap);
    }

    static bool is_key_expr_currently_down_live(const std::wstring& tok) noexcept {
        const std::wstring t = actions_dsl::trim_w(tok);
        if (t.empty()) return false;
        size_t pos = 0;
        bool any = false;
        while (pos <= t.size()) {
            size_t pl = t.find(L'+', pos);
            const std::wstring part = actions_dsl::trim_w(pl == std::wstring::npos ? t.substr(pos) : t.substr(pos, pl - pos));
            if (!part.empty()) {
                any = true;
                const UINT vk = actions_dsl::key_name_to_vk(part);
                if (vk == 0 || (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) == 0) return false;
            }
            if (pl == std::wstring::npos) break;
            pos = pl + 1;
        }
        return any;
    }

    bool eval_condition_live(
        const std::wstring&       lhs_expr,
        const std::wstring&       op_raw,
        const std::wstring&       rhs_expr,
        actions_dsl::EvalContext& ctx,
        bool                      exact_case
    ) const {
        const std::wstring lk = actions_dsl::lower_w(actions_dsl::trim_w(lhs_expr));
        if (lk.rfind(L"tool.prop.", 0) == 0) {
            ctx.vars[lk] = read_dynamic_tool_prop_str(lk.substr(10));
        } else if (lk.rfind(L"$tool.prop.", 0) == 0) {
            ctx.vars[lk.substr(1)] = read_dynamic_tool_prop_str(lk.substr(11));
        } else if (lk == L"key.ctrl" || lk == L"$key.ctrl") {
            ctx.vars[L"key.ctrl"] = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) ? L"true" : L"false";
        } else if (lk == L"key.shift" || lk == L"$key.shift") {
            ctx.vars[L"key.shift"] = ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) ? L"true" : L"false";
        } else if (lk == L"key.alt" || lk == L"$key.alt") {
            ctx.vars[L"key.alt"] = ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) ? L"true" : L"false";
        } else if (lk == L"key.is_down" || lk == L"$key.is_down") {
            const std::wstring op = actions_dsl::lower_w(actions_dsl::trim_w(op_raw));
            const std::wstring R  = actions_dsl::interpolate_vars(actions_dsl::unquote_w(rhs_expr), ctx);
            if (op == L"any_of" || op == L"matches_any_of") {
                size_t p = 0;
                while (p <= R.size()) {
                    size_t cm = R.find(L',', p);
                    const std::wstring tok = (cm == std::wstring::npos) ? R.substr(p) : R.substr(p, cm - p);
                    if (is_key_expr_currently_down_live(tok)) return true;
                    if (cm == std::wstring::npos) break;
                    p = cm + 1;
                }
                return false;
            }
            const bool down = is_key_expr_currently_down_live(R);
            if (op == L"not_equals" || op == L"!=" || op == L"not_contains" || op == L"!~" || op == L"is_false") {
                return !down;
            }
            return down;
        } else if (lk.rfind(L"key.is_down.", 0) == 0) {
            ctx.vars[lk] = is_key_expr_currently_down_live(lk.substr(12)) ? L"true" : L"false";
        } else if (lk.rfind(L"$key.is_down.", 0) == 0) {
            ctx.vars[lk.substr(1)] = is_key_expr_currently_down_live(lk.substr(13)) ? L"true" : L"false";
        }
        return actions_dsl::eval_condition(lhs_expr, op_raw, rhs_expr, ctx, exact_case);
    }

    static int32_t parse_blend_mode_name(const std::wstring& val_in) {
        const std::wstring v = actions_dsl::lower_w(actions_dsl::trim_w(val_in));
        if (v == L"normal")                        return 0;
        if (v == L"darken")                        return 1;
        if (v == L"multiply")                      return 2;
        if (v == L"color burn")                    return 3;
        if (v == L"linear burn")                   return 4;
        if (v == L"subtract")                      return 5;
        if (v == L"lighten")                       return 7;
        if (v == L"screen")                        return 8;
        if (v == L"color dodge")                   return 9;
        if (v == L"glow dodge")                    return 10;
        if (v == L"add")                           return 11;
        if (v == L"add (glow)")                    return 12;
        if (v == L"overlay")                       return 14;
        if (v == L"soft light")                    return 15;
        if (v == L"hard light")                    return 16;
        if (v == L"difference")                    return 21;
        if (v == L"hue")                           return 23;
        if (v == L"saturation")                    return 24;
        if (v == L"color")                         return 25;
        if (v == L"brightness" || v == L"luminosity") return 26;
        if (v == L"through")                       return 30;
        if (v == L"divide")                        return 36;
        if (v == L"darker color")                  return 6;
        if (v == L"lighter color")                 return 13;
        if (v == L"vivid light")                   return 17;
        if (v == L"linear light")                  return 18;
        if (v == L"pin light")                     return 19;
        if (v == L"hard mix")                      return 20;
        if (v == L"exclusion")                     return 22;
        if (v == L"erase")                         return 27;
        if (v == L"background")                    return 29;
        if (v == L"replace alpha")                 return 31;
        if (v == L"black burn")                    return 32;
        if (v == L"white dodge")                   return 33;
        if (v == L"compare density")               return 34;
        if (v == L"erase (compare)")               return 35;
        if (!v.empty() && v.size() <= 2 && v.find_first_not_of(L"0123456789") == std::wstring::npos) return std::stoi(v);
        return -1;
    }

    static bool parse_color_tag_rgb(const std::wstring& val_in, bool& out_clear, uint8_t& r, uint8_t& g, uint8_t& b) {
        const std::wstring v = actions_dsl::lower_w(actions_dsl::trim_w(val_in));
        out_clear = false;
        if (v.empty() || v == L"none" || v == L"no tag" || v == L"off" || v == L"clear") { out_clear = true; return true; }
        if (v == L"red")    { r = 255; g =  90; b =  90; return true; }
        if (v == L"orange") { r = 255; g = 170; b = 130; return true; }
        if (v == L"yellow") { r = 255; g = 255; b = 130; return true; }
        if (v == L"green")  { r = 150; g = 255; b = 150; return true; }
        if (v == L"blue")   { r = 120; g = 120; b = 255; return true; }
        if (v == L"purple") { r = 200; g = 120; b = 255; return true; }
        if (v == L"pink")   { r = 255; g = 150; b = 210; return true; }
        if (v.size() == 7 && v[0] == L'#') {
            unsigned long rgb = std::wcstoul(v.c_str() + 1, nullptr, 16);
            r = static_cast<uint8_t>((rgb >> 16) & 0xFFu);
            g = static_cast<uint8_t>((rgb >> 8) & 0xFFu);
            b = static_cast<uint8_t>(rgb & 0xFFu);
            return true;
        }
        return false;
    }

    enum class LayerOpKind : int32_t {
        None = 0, Opacity, Visible, Blend, LockLayer, LockAlpha, Clip, Reference, Draft,
        LayerColor, ColorTagClear, ColorTagSet,
        Rename, MaskEnabled, MaskLinked, ShowMaskArea, EditingMask, ExprColor
    };

    static bool invoke_layer_op_521_seh(
        uint8_t*               exe_base,
        BoostSharedPtr&        cm,
        LayerOpKind            kind,
        int32_t                arg_i,
        uint8_t                r,
        uint8_t                g,
        uint8_t                b,
        const BoostSharedPtr*  opt_layer_sp = nullptr,
        const wchar_t*         text_arg     = nullptr,
        PWStrDefCtorFn         fn_str_def   = nullptr,
        PWStrUtf16Fn           fn_str_utf16 = nullptr,
        PWStrDtorFn            fn_str_dtor  = nullptr
    ) noexcept {
        if (!exe_base || !cm.ptr) return false;
        __try {
            switch (kind) {
                case LayerOpKind::Opacity: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5B3700ULL)(&cm, arg_i, 0);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::Visible: {
                    BoostSharedPtr empty_name{ nullptr, nullptr };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t, BoostSharedPtr*);
                    reinterpret_cast<Fn>(exe_base + 0x5B5830ULL)(&cm, 1, arg_i, &empty_name);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::Blend: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5B3580ULL)(&cm, arg_i);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::LockLayer: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5B14A0ULL)(&cm, 1, arg_i);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::LockAlpha: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5AD8D0ULL)(&cm, 1, arg_i);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::Clip: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5ADA70ULL)(&cm, 1, arg_i);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::Reference: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5B3BA0ULL)(&cm, 1, arg_i);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::Draft: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x5AFD90ULL)(&cm, 1, arg_i);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::LayerColor: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x608480ULL)(&cm, arg_i, 0, 0);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::ColorTagClear: {
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t);
                    reinterpret_cast<Fn>(exe_base + 0x609680ULL)(&cm, 0);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::ColorTagSet: {
                    struct PWColorRgb { uint32_t cr, cg, cb; };
                    PWColorRgb col{ static_cast<uint32_t>(r) * 0x01010101u,
                                    static_cast<uint32_t>(g) * 0x01010101u,
                                    static_cast<uint32_t>(b) * 0x01010101u };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, const PWColorRgb*);
                    reinterpret_cast<Fn>(exe_base + 0x611060ULL)(&cm, &col);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::MaskEnabled: {
                    BoostSharedPtr empty_sp{ nullptr, nullptr };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t, BoostSharedPtr*);
                    reinterpret_cast<Fn>(exe_base + 0x5B3000ULL)(&cm, 1, arg_i, &empty_sp);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::MaskLinked: {
                    BoostSharedPtr empty_sp{ nullptr, nullptr };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t, BoostSharedPtr*);
                    reinterpret_cast<Fn>(exe_base + 0x5B2AC0ULL)(&cm, 1, arg_i, &empty_sp);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::ShowMaskArea: {
                    BoostSharedPtr empty_sp{ nullptr, nullptr };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, int32_t, int32_t, BoostSharedPtr*);
                    reinterpret_cast<Fn>(exe_base + 0x5B4DE0ULL)(&cm, 1, arg_i, &empty_sp);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::ExprColor: {
                    struct SExprColorSpec { int32_t color_type; int32_t black; int32_t white; };
                    SExprColorSpec spec{ arg_i, 1, 1 };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, const SExprColorSpec*);
                    reinterpret_cast<Fn>(exe_base + 0x60AD90ULL)(&cm, &spec);
                    cm = { nullptr, nullptr };
                    return true;
                }
                case LayerOpKind::EditingMask: {
                    BoostSharedPtr target_sp{ nullptr, nullptr };
                    if (opt_layer_sp && opt_layer_sp->ptr && opt_layer_sp->ctrl) {
                        target_sp = *opt_layer_sp;
                        sp_addref_seh(target_sp);
                    } else {
                        using GetCurLayerFn = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
                        reinterpret_cast<GetCurLayerFn>(exe_base + 0x2A82BC0ULL)(cm.ptr, &target_sp);
                    }
                    if (!target_sp.ptr) return false;
                    struct SMaskSelectParam { BoostSharedPtr layer; int32_t edit_target; int32_t rec_act; };
                    SMaskSelectParam param{ target_sp, arg_i, 0 };
                    using Fn = void(__fastcall*)(BoostSharedPtr*, const SMaskSelectParam*);
                    reinterpret_cast<Fn>(exe_base + 0x610170ULL)(&cm, &param);
                    cm = { nullptr, nullptr };
                    release_sp_seh(param.layer);
                    return true;
                }
                case LayerOpKind::Rename: {
                    if (!text_arg || !fn_str_def || !fn_str_utf16 || !fn_str_dtor) return false;
                    BoostSharedPtr target_sp{ nullptr, nullptr };
                    if (opt_layer_sp && opt_layer_sp->ptr && opt_layer_sp->ctrl) {
                        target_sp = *opt_layer_sp;
                        sp_addref_seh(target_sp);
                    } else {
                        using GetCurLayerFn = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
                        reinterpret_cast<GetCurLayerFn>(exe_base + 0x2A82BC0ULL)(cm.ptr, &target_sp);
                    }
                    if (!target_sp.ptr) return false;
                    struct SLayerRenameParam { BoostSharedPtr layer; alignas(8) uint8_t pwstr[0x30]; };
                    SLayerRenameParam param{};
                    param.layer = target_sp;
                    fn_str_def(param.pwstr);
                    fn_str_utf16(param.pwstr, text_arg, static_cast<int32_t>(std::wcslen(text_arg)));
                    using Fn = void(__fastcall*)(BoostSharedPtr*, const SLayerRenameParam*);
                    reinterpret_cast<Fn>(exe_base + 0x60E160ULL)(&cm, &param);
                    cm = { nullptr, nullptr };
                    fn_str_dtor(param.pwstr);
                    release_sp_seh(param.layer);
                    return true;
                }
                default:
                    return false;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Official CSP 5.2.1.0 PWCanvasModel layer property setters (real Undo + Canvas redraw + Layer Palette sync!)
    bool execute_layer_op_official(const std::wstring& prop_raw, const std::wstring& val_raw) noexcept {
        if (!exe_base_ || !g_sym_table.map_loaded()) return false;
        const std::wstring prop    = actions_dsl::lower_w(actions_dsl::trim_w(prop_raw));
        const std::wstring trimmed = actions_dsl::trim_w(val_raw);
        const std::wstring val     = actions_dsl::lower_w(trimmed);
        const bool on = (val == L"on" || val == L"true" || val == L"1" || val == L"yes");

        LayerOpKind kind = LayerOpKind::None;
        int32_t arg_i = on ? 1 : 0;
        uint8_t r = 0, g = 0, b = 0;

        if (prop == L"opacity") {
            double pct = 100.0;
            if (!actions_dsl::parse_num(val, pct)) return false;
            const int32_t ipct = std::clamp(static_cast<int32_t>(std::llround(pct)), 0, 100);
            arg_i = std::clamp(static_cast<int32_t>(((ipct << 8) * 0.01) + 0.5), 0, 256);
            kind  = LayerOpKind::Opacity;
        } else if (prop == L"visible" || prop == L"visibility") {
            kind = LayerOpKind::Visible;
        } else if (prop == L"blend" || prop == L"blend_mode") {
            int32_t bm = parse_blend_mode_name(val);
            if (bm < 0) return false;
            if (bm == 30 && cur_exec_layer_ptr_ && !is_folder_layer_521_seh(cur_exec_layer_ptr_)) bm = 0;
            arg_i = bm;
            kind  = LayerOpKind::Blend;
        } else if (prop == L"lock_layer" || prop == L"locked" || prop == L"lock") {
            kind = LayerOpKind::LockLayer;
        } else if (prop == L"lock_alpha" || prop == L"lock_transparent") {
            kind = LayerOpKind::LockAlpha;
        } else if (prop == L"clip" || prop == L"clipped") {
            kind = LayerOpKind::Clip;
        } else if (prop == L"reference" || prop == L"refer") {
            kind = LayerOpKind::Reference;
        } else if (prop == L"draft") {
            kind = LayerOpKind::Draft;
        } else if (prop == L"layer_color" || prop == L"layer_color_effect") {
            kind = LayerOpKind::LayerColor;
        } else if (prop == L"color_tag" || prop == L"palette_color") {
            bool is_clear = false;
            if (!parse_color_tag_rgb(val, is_clear, r, g, b)) return false;
            kind = is_clear ? LayerOpKind::ColorTagClear : LayerOpKind::ColorTagSet;
        } else if (prop == L"name" || prop == L"rename") {
            if (trimmed.empty()) return false;
            kind = LayerOpKind::Rename;
        } else if (prop == L"mask_enabled") {
            kind = LayerOpKind::MaskEnabled;
        } else if (prop == L"mask_linked") {
            kind = LayerOpKind::MaskLinked;
        } else if (prop == L"show_mask_area") {
            kind = LayerOpKind::ShowMaskArea;
        } else if (prop == L"editing_mask") {
            kind = LayerOpKind::EditingMask;
            arg_i = on ? 1 : 0;
        } else if (prop == L"expr_color" || prop == L"expression_color") {
            if (val == L"color" || val == L"0") arg_i = 0;
            else if (val == L"gray" || val == L"grey" || val == L"1") arg_i = 1;
            else if (val == L"monochrome" || val == L"mono" || val == L"2") arg_i = 2;
            else return false;
            kind = LayerOpKind::ExprColor;
        } else {
            return false;
        }

        BoostSharedPtr cm{ nullptr, nullptr };
        if (!acquire_active_cm_seh(cm) || !cm.ptr) return false;
        BoostSharedPtr target_sp{ nullptr, nullptr };
        const BoostSharedPtr* opt_sp = nullptr;
        if (kind == LayerOpKind::Rename || kind == LayerOpKind::EditingMask) {
            LayerSnapshot dummy_snap{};
            std::wstring dummy_p;
            if (query_live_active_layer_sp(target_sp, dummy_snap, dummy_p) && target_sp.ptr && target_sp.ctrl) {
                opt_sp = &target_sp;
            }
        }
        internal_setting_state_.store(true, std::memory_order_release);
        const bool called = invoke_layer_op_521_seh(
            exe_base_, cm, kind, arg_i, r, g, b, opt_sp,
            (kind == LayerOpKind::Rename) ? trimmed.c_str() : nullptr,
            fn_str_def_, fn_str_utf16_, fn_str_dtor_
        );
        internal_setting_state_.store(false, std::memory_order_release);
        if (cm.ptr || cm.ctrl) release_sp_seh(cm);
        if (called && custom_cbs_.invalidate_render_caches_fn) {
            custom_cbs_.invalidate_render_caches_fn();
        }
        return called;
    }

    static bool is_layer_selected_521_seh(void* layer) noexcept {
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        __try {
            return ((*reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(layer) + 0x16Cu)) & 1u) != 0u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool is_live_sp_521_seh(const BoostSharedPtr& sp) noexcept {
        if (!sp.ptr || !sp.ctrl) return false;
        if (reinterpret_cast<uintptr_t>(sp.ptr) < 0x10000ULL || reinterpret_cast<uintptr_t>(sp.ctrl) < 0x10000ULL) return false;
        __try {
            return (*reinterpret_cast<const int32_t*>(sp.ctrl + 0x08)) > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static CspLayerKind classify_layer_kind_521_seh(void* layer) noexcept {
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return CspLayerKind::Unknown;
        __try {
            return classify_pw_layer_kind(reinterpret_cast<const uint8_t*>(layer));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return CspLayerKind::Unknown;
        }
    }

    static bool is_light_table_layer_521_seh(const void* layer) noexcept {
        if (!layer || reinterpret_cast<uintptr_t>(layer) < 0x10000ULL) return false;
        __try {
            return is_pw_layer_light_table(reinterpret_cast<const uint8_t*>(layer));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Verified CSP 5.2.1.0 PWCanvasModel::GetLightTableTargetLayer (0x142A84A50):
    // reads the active Light Table target cel/layer weak_ptr<PWLayer> at PWCanvasModel + 0x430/+0x438.
    bool query_light_table_target_sp_seh(void* doc_root, BoostSharedPtr& out_sp) const noexcept {
        out_sp = { nullptr, nullptr };
        BoostSharedPtr cm{ nullptr, nullptr };
        if (!acquire_active_cm_seh(cm) || !cm.ptr) return false;
        bool ok = false;
        __try {
            void*    px   = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(cm.ptr) + 0x430);
            uint8_t* ctrl = *reinterpret_cast<uint8_t* const*>(reinterpret_cast<const uint8_t*>(cm.ptr) + 0x438);
            BoostSharedPtr cand{ px, ctrl };
            if (is_live_sp_521_seh(cand) && px != doc_root &&
                !is_pw_layer_light_table(reinterpret_cast<const uint8_t*>(px))) {
                void* cand_root = walk_layer_parent_seh(px, 32);
                if (!doc_root || cand_root == doc_root) {
                    out_sp = cand;
                    ok = true;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sp = { nullptr, nullptr };
            ok = false;
        }
        release_sp_seh(cm);
        return ok;
    }

    // Zero-call SEH multi-selection walker (CSP 5.2.1.0 PWLayer+0x16C bit 0 == IsSelected).
    // Never invokes CSP's std::vector-allocating GetSelectedLayers (avoids cross-CRT heap mismatch!).
    // Walks children in bottom-to-top stack order (0..N-1 = chronological cel order in Animation Folders).
    std::vector<BoostSharedPtr> collect_selected_layers_521_sp(
        const std::wstring& kind_filter = L"",
        bool                include_timeline = false
    ) const {
        std::vector<BoostSharedPtr> out;
        const std::wstring kf = actions_dsl::lower_w(kind_filter);

        BoostSharedPtr doc_root_sp{ nullptr, nullptr };
        if (custom_cbs_.get_active_doc_root_sp_fn) {
            void* rp = nullptr;
            void* rc = nullptr;
            if (custom_cbs_.get_active_doc_root_sp_fn(&rp, &rc) && rp && rc) {
                doc_root_sp.ptr  = rp;
                doc_root_sp.ctrl = reinterpret_cast<uint8_t*>(rc);
            }
        }
        if (doc_root_sp.ptr) {
            std::vector<BoostSharedPtr> stk;
            const BoostSharedPtr* rcb = nullptr;
            const BoostSharedPtr* rce = nullptr;
            if (read_layer_children_521_seh(doc_root_sp.ptr, rcb, rce)) {
                for (const BoostSharedPtr* it = rce; it > rcb; ) {
                    --it;
                    if (is_live_sp_521_seh(*it)) stk.push_back(*it);
                }
            }
            uint32_t visited = 0;
            while (!stk.empty() && visited < 4096u) {
                BoostSharedPtr cur = stk.back();
                stk.pop_back();
                ++visited;
                if (!cur.ptr || cur.ptr == doc_root_sp.ptr || is_light_table_layer_521_seh(cur.ptr)) continue;
                if (is_layer_selected_521_seh(cur.ptr)) {
                    if (kf.empty()) {
                        out.push_back(cur);
                    } else {
                        LayerSnapshot ls{};
                        if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(cur.ptr), ls) &&
                            actions_dsl::lower_w(layer_kind_label(static_cast<int32_t>(ls.kind))) == kf) {
                            out.push_back(cur);
                        }
                    }
                }
                const BoostSharedPtr* cb = nullptr;
                const BoostSharedPtr* ce = nullptr;
                if (read_layer_children_521_seh(cur.ptr, cb, ce)) {
                    for (const BoostSharedPtr* it = ce; it > cb; ) {
                        --it;
                        if (is_live_sp_521_seh(*it)) stk.push_back(*it);
                    }
                }
            }
        }
        if (out.empty()) {
            BoostSharedPtr active_sp{ nullptr, nullptr };
            LayerSnapshot active_snap{};
            std::wstring active_pn;
            if (query_live_active_layer_sp(active_sp, active_snap, active_pn) && is_live_sp_521_seh(active_sp)) {
                if (kf.empty() || actions_dsl::lower_w(layer_kind_label(static_cast<int32_t>(active_snap.kind))) == kf) {
                    out.push_back(active_sp);
                }
            }
        }
        if (include_timeline && exe_base_ && g_sym_table.map_loaded() && fn_get_tl_ctrl_) {
            BoostSharedPtr cm{ nullptr, nullptr };
            if (acquire_active_cm_seh(cm) && cm.ptr) {
                TimelineCelSelectionSnapshot tl_snap{};
                collect_timeline_selected_cels_521_sp(cm.ptr, tl_snap, true /*include_non_cel_tracks*/);
                release_sp_seh(cm);
                const auto src = actions_dsl::choose_cel_selection_source(
                    tl_snap.cels.size(),
                    tl_snap.range_items_count + tl_snap.kf_frames_count + tl_snap.clip_tracks_count + tl_snap.non_af_kf_count,
                    out.size(),
                    tl_snap.from_range
                );
                if (src != actions_dsl::CelSelectionSource::LayerPalette && !tl_snap.cels.empty()) {
                    std::vector<BoostSharedPtr> filtered;
                    filtered.reserve(tl_snap.cels.size());
                    for (const auto& sp : tl_snap.cels) {
                        if (!is_live_sp_521_seh(sp)) continue;
                        if (kf.empty()) {
                            filtered.push_back(sp);
                        } else {
                            LayerSnapshot ls{};
                            if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(sp.ptr), ls) &&
                                actions_dsl::lower_w(layer_kind_label(static_cast<int32_t>(ls.kind))) == kf) {
                                filtered.push_back(sp);
                            }
                        }
                    }
                    if (!filtered.empty()) return filtered;
                }
            }
        }
        return out;
    }

    struct TimelineCelSelectionSnapshot {
        std::vector<BoostSharedPtr> cels;
        std::vector<BoostSharedPtr> anim_folders;
        size_t                      range_items_count = 0;
        size_t                      kf_frames_count   = 0;
        size_t                      clip_tracks_count = 0;
        size_t                      non_af_kf_count   = 0;
        bool                        from_range        = false;
        bool                        from_clips        = false;
        uint64_t                    fingerprint       = 0;
    };

    struct RawClipCelKfPod {
        int32_t     frame;
        const void* pwstr_ptr; // points directly to CelKeyframeEntry + 0x28 inside live CSP memory
    };

    // Zero-allocation SEH reader for all ImageCelName keyframes of a single PWClip* (CSP 5.2.1.0).
    // Verified byte-for-byte against playback_scrub_turbo.hpp:691-772 and Clip_GetCelKeyframes (0x216A480).
    static size_t read_clip_cel_keyframes_pod_seh(
        const void*      clip_ptr,
        double           fps,
        ClipGetSpeedFn   fn_clip_speed,
        PwStrEqFn        fn_pwstr_eq,
        const void*      cel_param_name,
        RawClipCelKfPod* out_buf,
        size_t           out_cap
    ) noexcept {
        if (!clip_ptr || !out_buf || out_cap == 0 || !fn_pwstr_eq || !cel_param_name) return 0;
        size_t cnt = 0;
        __try {
            const auto* clip = reinterpret_cast<const uint8_t*>(clip_ptr);
            const double kTimeBase = 60.0;
            const double safe_fps  = (std::isfinite(fps) && fps >= 0.1 && fps <= 240.0) ? fps : 24.0;
            const double out_start = *reinterpret_cast<const double*>(clip + 0x48);
            const double in_start  = *reinterpret_cast<const double*>(clip + 0x58);
            double speed = 1.0;
            if (fn_clip_speed) {
                const double s = fn_clip_speed(clip_ptr);
                if (std::isfinite(s) && s > 1e-6 && s < 1e6) speed = s;
            }
            const double scale  = safe_fps / (kTimeBase * speed);
            const double offset = (out_start * safe_fps / kTimeBase) - (in_start * scale);

            const auto* clip_body = *reinterpret_cast<const uint8_t* const*>(clip + 0x38);
            if (!clip_body) return 0;
            const auto* container_2d = *reinterpret_cast<const uint8_t* const*>(clip_body + 0x08);
            if (!container_2d) return 0;
            const auto* ch_beg = *reinterpret_cast<const BoostSharedPtr* const*>(container_2d + 0x30);
            const auto* ch_end = *reinterpret_cast<const BoostSharedPtr* const*>(container_2d + 0x38);
            if (!ch_beg || ch_end <= ch_beg) return 0;
            const ptrdiff_t nch = ch_end - ch_beg;
            if (nch <= 0 || nch > 2048) return 0;

            using GetTrackDataFn = void*(__fastcall*)(void*);
            for (ptrdiff_t ci = 0; ci < nch; ++ci) {
                auto* ch = reinterpret_cast<uint8_t*>(ch_beg[ci].ptr);
                if (!ch) continue;
                if (fn_pwstr_eq(ch + 0x08, cel_param_name, 0) == 0) continue;
                const auto* vt = *reinterpret_cast<const uintptr_t* const*>(ch);
                if (!vt || !vt[5]) continue;
                const auto* td = reinterpret_cast<const uint8_t*>(reinterpret_cast<GetTrackDataFn>(vt[5])(ch));
                if (!td) continue;
                const auto* kv = *reinterpret_cast<const uint8_t* const*>(td + 0x40);
                if (!kv) continue;
                const auto* kb = *reinterpret_cast<const uint8_t* const*>(kv + 0x00);
                const auto* ke = *reinterpret_cast<const uint8_t* const*>(kv + 0x08);
                if (!kb || ke <= kb) continue;
                const size_t nbytes = static_cast<size_t>(ke - kb);
                if ((nbytes % 0x58u) != 0) continue;
                const size_t nkeys = (nbytes / 0x58u > 4096u) ? 4096u : (nbytes / 0x58u);
                for (size_t ki = 0; ki < nkeys && cnt < out_cap; ++ki) {
                    const uint8_t* elem = kb + ki * 0x58u;
                    const double kt = *reinterpret_cast<const double*>(elem + 0x08);
                    if (!std::isfinite(kt)) continue;
                    const double fv = kt * scale + offset;
                    if (!std::isfinite(fv)) continue;
                    out_buf[cnt].frame     = static_cast<int32_t>(std::llround(fv));
                    out_buf[cnt].pwstr_ptr = elem + 0x28;
                    ++cnt;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return cnt;
        }
        return cnt;
    }

    // Zero-alloc SEH in-order walker for ClipNode+0x88 std::set<double> (node size 0x28, val at +0x20, is_nil at +0x19).
    static size_t read_clipnode_sel_frames_seh(
        const void* node_ptr,
        int32_t*    out_frames,
        size_t      out_cap
    ) noexcept {
        if (!node_ptr || !out_frames || out_cap == 0) return 0;
        size_t cnt = 0;
        __try {
            const auto* n = reinterpret_cast<const uint8_t*>(node_ptr);
            const auto* head = *reinterpret_cast<const uint8_t* const*>(n + 0x88);
            const size_t sz  = *reinterpret_cast<const size_t*>(n + 0x90);
            if (!head || sz == 0 || sz > 16384u) return 0;
            // Leftmost node is stored at head + 0x00 in MSVC std::_Tree!
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x00);
            uint32_t guard = 0;
            while (cur && cur != head && *(cur + 0x19) == 0 && cnt < out_cap && guard < 16384u) {
                ++guard;
                const double fv = *reinterpret_cast<const double*>(cur + 0x20);
                if (std::isfinite(fv) && fv >= -1e7 && fv <= 1e7) {
                    out_frames[cnt++] = static_cast<int32_t>(std::llround(fv));
                }
                // Standard MSVC RB-tree ++it:
                const uint8_t* right = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
                if (right && *(right + 0x19) == 0) {
                    cur = right;
                    uint32_t dguard = 0;
                    while (cur && dguard < 256u) {
                        ++dguard;
                        const uint8_t* l = *reinterpret_cast<const uint8_t* const*>(cur + 0x00);
                        if (!l || *(l + 0x19) != 0) break;
                        cur = l;
                    }
                } else {
                    const uint8_t* p = *reinterpret_cast<const uint8_t* const*>(cur + 0x08);
                    uint32_t uguard = 0;
                    while (p && *(p + 0x19) == 0 && cur == *reinterpret_cast<const uint8_t* const*>(p + 0x10) && uguard < 256u) {
                        ++uguard;
                        cur = p;
                        p = *reinterpret_cast<const uint8_t* const*>(p + 0x08);
                    }
                    cur = p;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return cnt;
        }
        return cnt;
    }

    static bool clipnode_has_cel_param_521_seh(
        uint8_t*    exe_base,
        void*       node_ptr,
        PwStrEqFn   fn_pwstr_eq,
        const void* cel_param_name
    ) noexcept {
        if (!exe_base || !node_ptr || !fn_pwstr_eq || !cel_param_name) return false;
        using ClipNodeGetParamsFn = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
        const auto fn_get_params = reinterpret_cast<ClipNodeGetParamsFn>(exe_base + 0x37A2A50ULL);
        BoostSharedPtr params_sp{ nullptr, nullptr };
        bool found = false;
        __try {
            fn_get_params(node_ptr, &params_sp);
            if (params_sp.ptr) {
                const auto* vec = reinterpret_cast<const uint8_t*>(params_sp.ptr);
                const auto* pb = *reinterpret_cast<const BoostSharedPtr* const*>(vec + 0x00);
                const auto* pe = *reinterpret_cast<const BoostSharedPtr* const*>(vec + 0x08);
                if (pb && pe > pb && (pe - pb) <= 2048) {
                    for (const BoostSharedPtr* it = pb; it < pe; ++it) {
                        if (it->ptr && fn_pwstr_eq(it->ptr, cel_param_name, 0) != 0) {
                            found = true;
                            break;
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            found = false;
        }
        if (params_sp.ctrl) release_sp_seh(params_sp);
        return found;
    }

    // Collects all selected cel-spec frame numbers from a PWTrack's ClipMgr tree ([tr+0x128] -> root+0x08 -> DFS).
    static size_t collect_track_selected_cel_frames_521_seh(
        uint8_t*    exe_base,
        const void* track_ptr,
        PwStrEqFn   fn_pwstr_eq,
        const void* cel_param_name,
        int32_t*    out_frames,
        size_t      out_cap
    ) noexcept {
        if (!exe_base || !track_ptr || !out_frames || out_cap == 0) return 0;
        size_t cnt = 0;
        void* stk[512]{};
        size_t sp_top = 0;
        __try {
            const auto* tr = reinterpret_cast<const uint8_t*>(track_ptr);
            const auto* clip_mgr = *reinterpret_cast<const uint8_t* const*>(tr + 0x128);
            if (!clip_mgr) return 0;
            void* root = *reinterpret_cast<void* const*>(clip_mgr + 0x08);
            if (!root) return 0;
            stk[sp_top++] = root;
            uint32_t visited = 0;
            while (sp_top > 0 && visited < 512u && cnt < out_cap) {
                void* node = stk[--sp_top];
                ++visited;
                if (!node) continue;
                const auto* nb = reinterpret_cast<const uint8_t*>(node);
                const size_t sel_sz = *reinterpret_cast<const size_t*>(nb + 0x90);
                if (sel_sz > 0 && sel_sz <= 16384u) {
                    if (clipnode_has_cel_param_521_seh(exe_base, node, fn_pwstr_eq, cel_param_name)) {
                        const size_t got = read_clipnode_sel_frames_seh(node, out_frames + cnt, out_cap - cnt);
                        cnt += got;
                    }
                }
                const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(nb + 0x68);
                const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(nb + 0x70);
                if (cb && ce > cb && (ce - cb) <= 256) {
                    for (const BoostSharedPtr* it = ce; it > cb; ) {
                        --it;
                        if (it->ptr && sp_top < 512u) {
                            stk[sp_top++] = it->ptr;
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return cnt;
        }
        return cnt;
    }

    // Fast SEH check: returns total selected keyframe count across ALL ClipNodes of a PWTrack (including non-cel tracks).
    static size_t count_track_any_selected_kfs_521_seh(const void* track_ptr) noexcept {
        if (!track_ptr) return 0;
        size_t total = 0;
        void* stk[512]{};
        size_t sp_top = 0;
        __try {
            const auto* tr = reinterpret_cast<const uint8_t*>(track_ptr);
            const auto* clip_mgr = *reinterpret_cast<const uint8_t* const*>(tr + 0x128);
            if (!clip_mgr) return 0;
            void* root = *reinterpret_cast<void* const*>(clip_mgr + 0x08);
            if (!root) return 0;
            stk[sp_top++] = root;
            uint32_t visited = 0;
            while (sp_top > 0 && visited < 512u) {
                void* node = stk[--sp_top];
                ++visited;
                if (!node) continue;
                const auto* nb = reinterpret_cast<const uint8_t*>(node);
                const size_t sel_sz = *reinterpret_cast<const size_t*>(nb + 0x90);
                if (sel_sz > 0 && sel_sz <= 16384u) {
                    total += sel_sz;
                }
                const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(nb + 0x68);
                const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(nb + 0x70);
                if (cb && ce > cb && (ce - cb) <= 256) {
                    for (const BoostSharedPtr* it = ce; it > cb; ) {
                        --it;
                        if (it->ptr && sp_top < 512u) {
                            stk[sp_top++] = it->ptr;
                        }
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return total;
        }
        return total;
    }

    // Reads PWTimeLineModel's Selected Clips Map ([tl_ctrl + 0xE8], size at +0xF0),
    // verified via 0x142BAADB0 / 0x142BAF930 / 0x142BB9A50:
    //   std::map<BoostSharedPtr<PWTrack>, BoostSharedPtr<std::vector<BoostSharedPtr<PWClip>>>> (node size 0x40).
    // Returns every PWTrack* that has >= 1 selected PWClip in the map (covers clip bar Shift-click & marquee drag!).
    static size_t read_tl_selected_clip_tracks_521_seh(
        void*  tl_ctrl_ptr,
        void** out_tracks,
        size_t out_cap
    ) noexcept {
        if (!tl_ctrl_ptr || !out_tracks || out_cap == 0) return 0;
        size_t cnt = 0;
        __try {
            const auto* tc = reinterpret_cast<const uint8_t*>(tl_ctrl_ptr);
            const uint8_t* head = *reinterpret_cast<const uint8_t* const*>(tc + 0xE8);
            const size_t   sz   = *reinterpret_cast<const size_t*>(tc + 0xF0);
            if (!head || sz == 0 || sz > 2048u) return 0;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x00); // _Leftmost
            uint32_t steps = 0;
            while (cur && cur != head && steps < 2048u && cnt < out_cap) {
                ++steps;
                if (*reinterpret_cast<const uint8_t*>(cur + 0x19) != 0) break; // _Isnil
                void* tr_ptr = *reinterpret_cast<void* const*>(cur + 0x20);
                const auto* vec_ptr = *reinterpret_cast<const uint8_t* const*>(cur + 0x30);
                if (tr_ptr && vec_ptr) {
                    const auto* vb = *reinterpret_cast<const BoostSharedPtr* const*>(vec_ptr + 0x00);
                    const auto* ve = *reinterpret_cast<const BoostSharedPtr* const*>(vec_ptr + 0x08);
                    if (vb && ve > vb && (ve - vb) <= 4096) {
                        out_tracks[cnt++] = tr_ptr;
                    }
                }
                const uint8_t* r = *reinterpret_cast<const uint8_t* const*>(cur + 0x10);
                if (r && *reinterpret_cast<const uint8_t*>(r + 0x19) == 0) {
                    cur = r;
                    uint32_t d = 0;
                    while (d < 256u) {
                        const uint8_t* l = *reinterpret_cast<const uint8_t* const*>(cur + 0x00);
                        if (!l || *reinterpret_cast<const uint8_t*>(l + 0x19) != 0) break;
                        cur = l;
                        ++d;
                    }
                } else {
                    const uint8_t* p = *reinterpret_cast<const uint8_t* const*>(cur + 0x08);
                    uint32_t u = 0;
                    while (p && *reinterpret_cast<const uint8_t*>(p + 0x19) == 0 &&
                           cur == *reinterpret_cast<const uint8_t* const*>(p + 0x10) && u < 256u) {
                        cur = p;
                        p = *reinterpret_cast<const uint8_t* const*>(p + 0x08);
                        ++u;
                    }
                    cur = p;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return cnt;
        }
        return cnt;
    }

    // Reads active CSP 5.2.1.0 Timeline selection across ALL THREE native Timeline selection stores:
    //   1. Timeline Range-Selection ([tl_ctrl+0x108] range_track + [tl_ctrl+0x138..+0x140] RangeItem stride 0x18)
    //   2. Timeline Cel / Keyframe Selection ([tl+0x50..+0x58] tracks -> ClipMgr -> ClipNode+0x88 set<double>)
    //   3. Timeline Selected Clips Map ([tl_ctrl+0xE8/+0xF0] map<PWTrack, vector<PWClip>>, when include_non_cel_tracks=true)
    // When include_non_cel_tracks=false (ShiftCelNames), resolves ONLY Animation Folder cels.
    // When include_non_cel_tracks=true (Selection Parity & for_each_layer selected), also resolves non-AF layer/folder tracks!
    bool collect_timeline_selected_cels_521_sp(
        void*                         cm_raw,
        TimelineCelSelectionSnapshot& out,
        bool                          include_non_cel_tracks = false
    ) const {
        out = TimelineCelSelectionSnapshot{};
        if (!exe_base_ || !cm_raw || !g_sym_table.map_loaded() || !fn_get_tl_ctrl_ ||
            !fn_track_get_layer_ || !fn_pwstr_eq_ || !cel_param_name_) {
            return false;
        }

        BoostSharedPtr tl_ctrl{ nullptr, nullptr };
        void* tl_raw = nullptr;
        double fps = 24.0;
        bool has_ctrl = false;
        {
            using TlGetFpsFn = double(__fastcall*)(void*);
            const auto fn_tl_fps = reinterpret_cast<TlGetFpsFn>(exe_base_ + 0x37AFD40ULL);
            has_ctrl = acquire_tl_ctrl_and_fps_521_seh(fn_get_tl_ctrl_, cm_raw, fn_tl_fps, tl_ctrl, tl_raw, fps);
        }
        if (!has_ctrl || !tl_ctrl.ptr) return false;

        std::unordered_map<void*, bool> seen_cels;
        auto push_cel_by_name_in_af = [&](const BoostSharedPtr& af_sp, const std::wstring& cel_name) {
            if (!af_sp.ptr || cel_name.empty()) return;
            const BoostSharedPtr* cb = nullptr;
            const BoostSharedPtr* ce = nullptr;
            if (!read_layer_children_521_seh(af_sp.ptr, cb, ce)) return;
            for (const BoostSharedPtr* it = cb; it < ce; ++it) {
                if (!is_live_sp_521_seh(*it)) continue;
                if (seen_cels.find(it->ptr) != seen_cels.end()) continue;
                LayerSnapshot ls{};
                if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(it->ptr), ls) &&
                    ls.name == cel_name) {
                    seen_cels[it->ptr] = true;
                    out.cels.push_back(*it);
                    out.anim_folders.push_back(af_sp);
                    return;
                }
            }
        };

        auto push_layer_direct = [&](const BoostSharedPtr& layer_sp) {
            if (!layer_sp.ptr || !is_live_sp_521_seh(layer_sp)) return;
            if (seen_cels.find(layer_sp.ptr) != seen_cels.end()) return;
            seen_cels[layer_sp.ptr] = true;
            out.cels.push_back(layer_sp);
            out.anim_folders.push_back(BoostSharedPtr{ nullptr, nullptr });
        };

        // Helper: find non-owning live child BoostSharedPtr matching target_ptr inside the active document
        // so out.cels / out.anim_folders carry stable non-owning BoostSharedPtr snapshots.
        auto find_layer_nonowning_sp = [&](void* target_ptr, BoostSharedPtr& out_sp) -> bool {
            out_sp = { nullptr, nullptr };
            if (!target_ptr) return false;
            BoostSharedPtr doc_root_sp{ nullptr, nullptr };
            if (custom_cbs_.get_active_doc_root_sp_fn) {
                void* rp = nullptr; void* rc = nullptr;
                if (custom_cbs_.get_active_doc_root_sp_fn(&rp, &rc) && rp && rc) {
                    doc_root_sp.ptr  = rp;
                    doc_root_sp.ctrl = reinterpret_cast<uint8_t*>(rc);
                }
            }
            if (!doc_root_sp.ptr) return false;
            std::vector<BoostSharedPtr> stk;
            const BoostSharedPtr* rcb = nullptr; const BoostSharedPtr* rce = nullptr;
            if (read_layer_children_521_seh(doc_root_sp.ptr, rcb, rce)) {
                for (const BoostSharedPtr* it = rce; it > rcb; ) {
                    --it;
                    if (is_live_sp_521_seh(*it)) stk.push_back(*it);
                }
            }
            uint32_t vis = 0;
            while (!stk.empty() && vis < 4096u) {
                BoostSharedPtr cur = stk.back();
                stk.pop_back();
                ++vis;
                if (cur.ptr == target_ptr) { out_sp = cur; return true; }
                const BoostSharedPtr* cb = nullptr; const BoostSharedPtr* ce = nullptr;
                if (read_layer_children_521_seh(cur.ptr, cb, ce)) {
                    for (const BoostSharedPtr* it = ce; it > cb; ) {
                        --it;
                        if (is_live_sp_521_seh(*it)) stk.push_back(*it);
                    }
                }
            }
            return false;
        };

        // ---- PATH 1: Timeline Range Selection ([tl_ctrl+0x108] + [tl_ctrl+0x138..+0x140]) ----
        {
            void* range_track = nullptr;
            int32_t range_kf_indices[512]{};
            size_t range_kf_cnt = 0;
            BoostSharedPtr range_clip_sp{ nullptr, nullptr };
            if (read_tl_range_sel_521_seh(
                    exe_base_, tl_ctrl.ptr, fn_pwstr_eq_, cel_param_name_,
                    range_track, range_clip_sp, range_kf_indices, 512u, range_kf_cnt) &&
                range_track && range_kf_cnt > 0) {
                out.range_items_count = range_kf_cnt;
                BoostSharedPtr af_owned{ nullptr, nullptr };
                if (track_get_layer_521_seh(fn_track_get_layer_, range_track, af_owned) &&
                    af_owned.ptr && classify_layer_kind_521_seh(af_owned.ptr) == CspLayerKind::AnimationFolder) {
                    BoostSharedPtr af_snap{ nullptr, nullptr };
                    if (find_layer_nonowning_sp(af_owned.ptr, af_snap) && range_clip_sp.ptr) {
                        std::vector<RawClipCelKfPod> raw_kfs(2048);
                        const size_t nkfs = read_clip_cel_keyframes_pod_seh(
                            range_clip_sp.ptr, fps, fn_clip_speed_, fn_pwstr_eq_, cel_param_name_,
                            raw_kfs.data(), raw_kfs.size()
                        );
                        for (size_t i = 0; i < range_kf_cnt; ++i) {
                            const int32_t ki = range_kf_indices[i];
                            if (ki >= 0 && static_cast<size_t>(ki) < nkfs) {
                                std::wstring cname;
                                if (read_pwstring_safe(reinterpret_cast<const uint8_t*>(raw_kfs[static_cast<size_t>(ki)].pwstr_ptr), cname) && !cname.empty()) {
                                    push_cel_by_name_in_af(af_snap, cname);
                                }
                            }
                        }
                        if (!out.cels.empty()) out.from_range = true;
                    }
                }
                if (af_owned.ctrl) release_sp_seh(af_owned);
            }
            if (range_clip_sp.ctrl) release_sp_seh(range_clip_sp);
        }

        // ---- PATH 2: Timeline Selected Cel Keyframes / Frame Cells (PWTimeLine tracks -> ClipNode+0x88) ----
        if (tl_raw) {
            void* tracks[512]{};
            const size_t ntracks = read_timeline_cel_tracks_521_seh(tl_raw, tracks, 512u, include_non_cel_tracks);
            std::vector<int32_t> sel_frames_buf(2048);
            std::vector<RawClipCelKfPod> clip_kf_buf(2048);
            void* clips_buf[256]{};

            for (size_t ti = 0; ti < ntracks; ++ti) {
                void* tr = tracks[ti];
                if (!tr) continue;

                BoostSharedPtr tr_layer_owned{ nullptr, nullptr };
                if (!track_get_layer_521_seh(fn_track_get_layer_, tr, tr_layer_owned) || !tr_layer_owned.ptr) {
                    if (tr_layer_owned.ctrl) release_sp_seh(tr_layer_owned);
                    continue;
                }
                const bool is_af = (classify_layer_kind_521_seh(tr_layer_owned.ptr) == CspLayerKind::AnimationFolder);
                if (is_af) {
                    const size_t nsel = collect_track_selected_cel_frames_521_seh(
                        exe_base_, tr, fn_pwstr_eq_, cel_param_name_,
                        sel_frames_buf.data(), sel_frames_buf.size()
                    );
                    if (nsel > 0) {
                        out.kf_frames_count += nsel;
                        BoostSharedPtr af_snap{ nullptr, nullptr };
                        if (find_layer_nonowning_sp(tr_layer_owned.ptr, af_snap)) {
                            const size_t nclips = read_track_clips_521_seh(tr, clips_buf, 256u);
                            std::vector<actions_dsl::CelKeyframeSample> track_kfs;
                            for (size_t ci = 0; ci < nclips; ++ci) {
                                const size_t nk = read_clip_cel_keyframes_pod_seh(
                                    clips_buf[ci], fps, fn_clip_speed_, fn_pwstr_eq_, cel_param_name_,
                                    clip_kf_buf.data(), clip_kf_buf.size()
                                );
                                for (size_t ki = 0; ki < nk; ++ki) {
                                    std::wstring cname;
                                    read_pwstring_safe(reinterpret_cast<const uint8_t*>(clip_kf_buf[ki].pwstr_ptr), cname);
                                    track_kfs.push_back(actions_dsl::CelKeyframeSample{ clip_kf_buf[ki].frame, std::move(cname) });
                                }
                            }
                            std::vector<int32_t> sframes(sel_frames_buf.begin(), sel_frames_buf.begin() + static_cast<ptrdiff_t>(nsel));
                            const std::vector<std::wstring> resolved_names =
                                actions_dsl::resolve_cels_for_selected_frames(track_kfs, sframes);
                            for (const auto& cname : resolved_names) {
                                push_cel_by_name_in_af(af_snap, cname);
                            }
                        }
                    } else if (include_non_cel_tracks) {
                        const size_t any_kf = count_track_any_selected_kfs_521_seh(tr);
                        if (any_kf > 0) {
                            out.non_af_kf_count += any_kf;
                            BoostSharedPtr af_snap{ nullptr, nullptr };
                            if (find_layer_nonowning_sp(tr_layer_owned.ptr, af_snap)) {
                                push_layer_direct(af_snap);
                            }
                        }
                    }
                } else if (include_non_cel_tracks) {
                    const size_t any_kf = count_track_any_selected_kfs_521_seh(tr);
                    if (any_kf > 0) {
                        out.non_af_kf_count += any_kf;
                        BoostSharedPtr lay_snap{ nullptr, nullptr };
                        if (find_layer_nonowning_sp(tr_layer_owned.ptr, lay_snap)) {
                            push_layer_direct(lay_snap);
                        }
                    }
                }
                if (tr_layer_owned.ctrl) release_sp_seh(tr_layer_owned);
            }
        }

        // ---- PATH 3: Timeline Selected Clips Map ([tl_ctrl+0xE8/+0xF0] map<PWTrack, vector<PWClip>>) ----
        // Covers Shift-clicking & marquee/range drag-selecting track clip bars (regular layers, folders, AF clips)!
        if (include_non_cel_tracks) {
            void* clip_tracks[512]{};
            const size_t nct = read_tl_selected_clip_tracks_521_seh(tl_ctrl.ptr, clip_tracks, 512u);
            if (nct > 0) {
                out.clip_tracks_count = nct;
                const size_t before = out.cels.size();
                for (size_t i = 0; i < nct; ++i) {
                    BoostSharedPtr tr_layer_owned{ nullptr, nullptr };
                    if (track_get_layer_521_seh(fn_track_get_layer_, clip_tracks[i], tr_layer_owned) &&
                        tr_layer_owned.ptr) {
                        BoostSharedPtr lay_snap{ nullptr, nullptr };
                        if (find_layer_nonowning_sp(tr_layer_owned.ptr, lay_snap)) {
                            push_layer_direct(lay_snap);
                        }
                    }
                    if (tr_layer_owned.ctrl) release_sp_seh(tr_layer_owned);
                }
                if (out.cels.size() > before) out.from_clips = true;
            }
        }

        // Compute deterministic 64-bit FNV-1a fingerprint so parity sync runs ONLY when Timeline selection changes!
        uint64_t fp = 14695981039346656037ULL;
        auto mix64 = [&](uint64_t v) {
            fp ^= v;
            fp *= 1099511628211ULL;
        };
        mix64(reinterpret_cast<uintptr_t>(tl_ctrl.ptr));
        mix64(out.from_range ? 1ULL : 0ULL);
        mix64(out.from_clips ? 2ULL : 0ULL);
        mix64(static_cast<uint64_t>(out.range_items_count));
        mix64(static_cast<uint64_t>(out.kf_frames_count));
        mix64(static_cast<uint64_t>(out.clip_tracks_count));
        mix64(static_cast<uint64_t>(out.non_af_kf_count));
        mix64(static_cast<uint64_t>(out.cels.size()));
        for (const auto& c : out.cels) {
            mix64(reinterpret_cast<uintptr_t>(c.ptr));
        }
        out.fingerprint = fp;

        release_sp_seh(tl_ctrl);
        return !out.cels.empty();
    }

    static bool acquire_tl_ctrl_and_fps_521_seh(
        GetTlCtrlFn     fn_get_tl_ctrl,
        void*           cm_raw,
        double(__fastcall* fn_tl_fps)(void*),
        BoostSharedPtr& out_tl_ctrl,
        void*&          out_tl_raw,
        double&         out_fps
    ) noexcept {
        out_tl_ctrl = { nullptr, nullptr };
        out_tl_raw  = nullptr;
        out_fps     = 24.0;
        if (!fn_get_tl_ctrl || !cm_raw) return false;
        __try {
            fn_get_tl_ctrl(cm_raw, &out_tl_ctrl);
            if (!out_tl_ctrl.ptr) return false;
            out_tl_raw = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(out_tl_ctrl.ptr) + 0x58);
            if (out_tl_raw && fn_tl_fps) {
                const double f = fn_tl_fps(out_tl_raw);
                if (std::isfinite(f) && f >= 0.1 && f <= 240.0) out_fps = f;
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool track_get_layer_521_seh(TrackGetLayerFn fn, void* track_ptr, BoostSharedPtr& out_sp) noexcept {
        out_sp = { nullptr, nullptr };
        if (!fn || !track_ptr) return false;
        __try {
            fn(track_ptr, &out_sp);
            return out_sp.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static bool read_tl_range_sel_521_seh(
        uint8_t*        exe_base,
        void*           tl_ctrl_ptr,
        PwStrEqFn       fn_pwstr_eq,
        const void*     cel_param_name,
        void*&          out_range_track,
        BoostSharedPtr& out_range_clip_sp,
        int32_t*        out_kf_indices,
        size_t          out_cap,
        size_t&         out_cnt
    ) noexcept {
        out_range_track   = nullptr;
        out_range_clip_sp = { nullptr, nullptr };
        out_cnt           = 0;
        if (!exe_base || !tl_ctrl_ptr || !out_kf_indices || out_cap == 0 || !fn_pwstr_eq || !cel_param_name) return false;
        using GetRangeClipFn = BoostSharedPtr*(__fastcall*)(void*, BoostSharedPtr*);
        const auto fn_get_range_clip = reinterpret_cast<GetRangeClipFn>(exe_base + 0x2BABD70ULL);
        __try {
            const auto* tc = reinterpret_cast<const uint8_t*>(tl_ctrl_ptr);
            void* rt = *reinterpret_cast<void* const*>(tc + 0x108);
            if (!rt) return false;
            const auto* rbeg = *reinterpret_cast<const uint8_t* const*>(tc + 0x138);
            const auto* rend = *reinterpret_cast<const uint8_t* const*>(tc + 0x140);
            if (!rbeg || rend <= rbeg) return false;
            const size_t nbytes = static_cast<size_t>(rend - rbeg);
            if ((nbytes % 0x18u) != 0) return false;
            const size_t nitems = (nbytes / 0x18u > out_cap) ? out_cap : (nbytes / 0x18u);
            if (nitems == 0) return false;
            for (size_t i = 0; i < nitems; ++i) {
                const uint8_t* item = rbeg + i * 0x18u;
                const auto* param_obj = *reinterpret_cast<const uint8_t* const*>(item + 0x00);
                if (!param_obj) continue;
                // Verified at 0x140891220: param name PWString is at param_obj + 0x08!
                if (fn_pwstr_eq(param_obj + 0x08, cel_param_name, 0) == 0) continue;
                const int32_t kf_idx = *reinterpret_cast<const int32_t*>(item + 0x10);
                if (kf_idx >= 0) {
                    out_kf_indices[out_cnt++] = kf_idx;
                }
            }
            if (out_cnt == 0) return false;
            out_range_track = rt;
            fn_get_range_clip(tl_ctrl_ptr, &out_range_clip_sp);
            return out_range_clip_sp.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static size_t read_timeline_cel_tracks_521_seh(
        void*  tl_raw,
        void** out_tracks,
        size_t out_cap,
        bool   all_tracks = false
    ) noexcept {
        if (!tl_raw || !out_tracks || out_cap == 0) return 0;
        size_t cnt = 0;
        __try {
            const auto* m = reinterpret_cast<const uint8_t*>(tl_raw);
            const auto* tbeg = *reinterpret_cast<const BoostSharedPtr* const*>(m + 0x50);
            const auto* tend = *reinterpret_cast<const BoostSharedPtr* const*>(m + 0x58);
            if (!tbeg || tend <= tbeg) return 0;
            const ptrdiff_t ntr = tend - tbeg;
            if (ntr <= 0 || ntr > 2048) return 0;
            for (ptrdiff_t i = 0; i < ntr && cnt < out_cap; ++i) {
                const auto* tr = reinterpret_cast<const uint8_t*>(tbeg[i].ptr);
                if (!tr) continue;
                if (!all_tracks) {
                    const uint32_t ttype = *reinterpret_cast<const uint32_t*>(tr + 0x60);
                    if (ttype != 0x07D0u && ttype != 0x07D2u) continue;
                }
                out_tracks[cnt++] = tbeg[i].ptr;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return cnt;
        }
        return cnt;
    }

    static size_t read_track_clips_521_seh(const void* track_ptr, void** out_clips, size_t out_cap) noexcept {
        if (!track_ptr || !out_clips || out_cap == 0) return 0;
        size_t cnt = 0;
        __try {
            const auto* tr = reinterpret_cast<const uint8_t*>(track_ptr);
            const auto* clip_list = *reinterpret_cast<const uint8_t* const*>(tr + 0x90);
            if (!clip_list) return 0;
            const auto* cbeg = *reinterpret_cast<const BoostSharedPtr* const*>(clip_list + 0x08);
            const auto* cend = *reinterpret_cast<const BoostSharedPtr* const*>(clip_list + 0x10);
            if (!cbeg || cend <= cbeg) return 0;
            const ptrdiff_t nc = cend - cbeg;
            if (nc <= 0 || nc > 4096) return 0;
            for (ptrdiff_t i = 0; i < nc && cnt < out_cap; ++i) {
                if (cbeg[i].ptr) out_clips[cnt++] = cbeg[i].ptr;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return cnt;
        }
        return cnt;
    }

    // Official CSP 5.2.1.0 multi-layer selection updater via PWCanvasModel::SetLayerSelected (0x2ABA850).
    // Selects new layers FIRST before deselecting extras so selection is never momentarily empty,
    // broadcasts PWEvent 0x145FE6CF8 (LayerSelectionChanged) for instant Layer Palette highlight,
    // and NEVER disturbs Timeline selection or playhead!
    static bool apply_layer_multi_select_521_seh(
        uint8_t*              exe_base,
        void*                 cm_raw,
        const BoostSharedPtr* to_select,
        size_t                select_count,
        const BoostSharedPtr* to_deselect,
        size_t                deselect_count
    ) noexcept {
        if (!exe_base || !cm_raw) return false;
        using SetLayerSelectedFn = void(__fastcall*)(void* cm, BoostSharedPtr* layer_byval, int32_t selected);
        const auto fn_set_sel = reinterpret_cast<SetLayerSelectedFn>(exe_base + 0x2ABA850ULL);
        __try {
            for (size_t i = 0; i < select_count; ++i) {
                const BoostSharedPtr& sp = to_select[i];
                if (!sp.ptr || !sp.ctrl) continue;
                volatile LONG* uc = reinterpret_cast<volatile LONG*>(sp.ctrl + 0x08);
                if (*uc <= 0) continue;
                InterlockedIncrement(uc);
                BoostSharedPtr copy{ sp.ptr, sp.ctrl };
                fn_set_sel(cm_raw, &copy, 1);
            }
            for (size_t i = 0; i < deselect_count; ++i) {
                const BoostSharedPtr& sp = to_deselect[i];
                if (!sp.ptr || !sp.ctrl) continue;
                volatile LONG* uc = reinterpret_cast<volatile LONG*>(sp.ctrl + 0x08);
                if (*uc <= 0) continue;
                InterlockedIncrement(uc);
                BoostSharedPtr copy{ sp.ptr, sp.ctrl };
                fn_set_sel(cm_raw, &copy, 0);
            }
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    struct BatchRenameItemPod {
        BoostSharedPtr layer;
        const wchar_t* new_name;
        int32_t        new_name_len;
    };
    struct BatchTimelineMapPairPod {
        const wchar_t* old_name;
        int32_t        old_name_len;
        const wchar_t* new_name;
        int32_t        new_name_len;
    };
    struct BatchAnimFolderGroupPod {
        BoostSharedPtr                 anim_folder;
        const BatchTimelineMapPairPod* pairs;
        size_t                         pair_count;
    };

    // Official CSP 5.2.1.0 atomic batch rename (verbatim sequence from "Rename in layer order" @ 0x638390):
    //   1. Bundles ALL PWLayerPropertyDoCommand + PWTrackOperationDoCommand steps into ONE PWDoMultiCommand
    //      so Ctrl+Z reverts the entire batch in a single Undo step!
    //   2. Mutates all PWLayer::SetName calls FIRST, then calls PWCanvasModel::RenameTimelineCelSpecs
    //      (0x2AAD650) with a simultaneous CSP-allocator CspPwStrMap (old_name -> new_name) per Animation Folder,
    //      updating ALL timelines in one pass with ZERO collisions and ZERO duplicate-name warning popups!
    //   3. Preserves exact multi-layer selection in the Layer Palette.
    static bool batch_rename_layers_atomic_521_seh(
        uint8_t*                       exe_base,
        void*                          cm_raw,
        const wchar_t*                 undo_title,
        const BatchRenameItemPod*      items,
        size_t                         item_count,
        const BatchAnimFolderGroupPod* af_groups,
        size_t                         af_group_count,
        PWStrDefCtorFn                 fn_str_def,
        PWStrUtf16Fn                   fn_str_utf16,
        PWStrDtorFn                    fn_str_dtor
    ) noexcept {
        if (!exe_base || !cm_raw || !items || item_count == 0 || !fn_str_def || !fn_str_utf16 || !fn_str_dtor) {
            return false;
        }
        __try {
            using NeedCommitFn     = int32_t(__fastcall*)(void*);
            using CommitFn         = void(__fastcall*)(void*);
            using MultiCreateFn    = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, int32_t);
            using CmdSetTitleFn    = void(__fastcall*)(void*, const void*);
            using MultiAddFn       = void(__fastcall*)(void*, BoostSharedPtr*);
            using MultiCountFn     = int64_t(__fastcall*)(const void*);
            using CreateNameCmdFn  = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, BoostSharedPtr*);
            using LayerSetNameFn   = void*(__fastcall*)(void*, const void*);
            using LayerHasFlagFn   = uint32_t(__fastcall*)(const void*, uint32_t);
            using LayerSetFlagFn   = void(__fastcall*)(void*, uint32_t, int32_t);
            using CreateFlag400Fn  = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, BoostSharedPtr*, int32_t, int32_t);
            using HasPropC8Fn      = int32_t(__fastcall*)(BoostSharedPtr*);
            using IsPropC8ManFn    = int32_t(__fastcall*)(BoostSharedPtr*);
            using CreatePropC8Fn   = BoostSharedPtr*(__fastcall*)(BoostSharedPtr*, BoostSharedPtr*, int32_t);
            using SetPropC8Fn      = void(__fastcall*)(BoostSharedPtr*, int32_t);
            using RenameTlCelsFn   = int32_t(__fastcall*)(void*, BoostSharedPtr*, const void*, BoostSharedPtr*);
            using UndoPushFn       = void(__fastcall*)(void*, BoostSharedPtr*);
            using RefreshCmFn      = void(__fastcall*)(void*);
            using CspOpNewFn       = void*(__fastcall*)(size_t);
            using CspOpDelSizedFn  = void(__fastcall*)(void*, size_t);
            using MapSubscriptFn   = void*(__fastcall*)(void*, const void*);
            using MapEraseTreeFn   = void(__fastcall*)(void*, void*, void*);
            using StrAssignFn      = void*(__fastcall*)(void*, const void*);

            auto fn_need_commit      = reinterpret_cast<NeedCommitFn>(exe_base + 0x2A99680ULL);
            auto fn_commit           = reinterpret_cast<CommitFn>(exe_base + 0x2AC16F0ULL);
            auto fn_multi_create     = reinterpret_cast<MultiCreateFn>(exe_base + 0x1C06F50ULL);
            auto fn_cmd_set_title    = reinterpret_cast<CmdSetTitleFn>(exe_base + 0x1A9A000ULL);
            auto fn_multi_add        = reinterpret_cast<MultiAddFn>(exe_base + 0x1C06EC0ULL);
            auto fn_multi_count      = reinterpret_cast<MultiCountFn>(exe_base + 0x1C07480ULL);
            auto fn_create_name_cmd  = reinterpret_cast<CreateNameCmdFn>(exe_base + 0x2F3CA60ULL);
            auto fn_layer_set_name   = reinterpret_cast<LayerSetNameFn>(exe_base + 0x2341E10ULL);
            auto fn_layer_has_flag   = reinterpret_cast<LayerHasFlagFn>(exe_base + 0x233C060ULL);
            auto fn_layer_set_flag   = reinterpret_cast<LayerSetFlagFn>(exe_base + 0x2343210ULL);
            auto fn_create_flag400   = reinterpret_cast<CreateFlag400Fn>(exe_base + 0x2F83F50ULL);
            auto fn_has_propc8       = reinterpret_cast<HasPropC8Fn>(exe_base + 0x247C370ULL);
            auto fn_is_propc8_man    = reinterpret_cast<IsPropC8ManFn>(exe_base + 0x247C430ULL);
            auto fn_create_propc8    = reinterpret_cast<CreatePropC8Fn>(exe_base + 0x2F1EAA0ULL);
            auto fn_set_propc8       = reinterpret_cast<SetPropC8Fn>(exe_base + 0x2481760ULL);
            auto fn_rename_tl_cels   = reinterpret_cast<RenameTlCelsFn>(exe_base + 0x2AAD650ULL);
            auto fn_undo_push        = reinterpret_cast<UndoPushFn>(exe_base + 0x1BECD20ULL);
            auto fn_refresh_cm       = reinterpret_cast<RefreshCmFn>(exe_base + 0x2AB4950ULL);
            auto fn_csp_new          = reinterpret_cast<CspOpNewFn>(exe_base + 0x3A54BE0ULL);
            auto fn_csp_del          = reinterpret_cast<CspOpDelSizedFn>(exe_base + 0x3A54C1CULL);
            auto fn_map_sub          = reinterpret_cast<MapSubscriptFn>(exe_base + 0x25EC90ULL);
            auto fn_map_erase        = reinterpret_cast<MapEraseTreeFn>(exe_base + 0x21A530ULL);
            auto fn_str_assign       = reinterpret_cast<StrAssignFn>(exe_base + 0x2181EF0ULL);

            if (fn_need_commit(cm_raw) != 0) {
                fn_commit(cm_raw);
            }

            BoostSharedPtr multi_sp{ nullptr, nullptr };
            fn_multi_create(&multi_sp, 0);
            if (!multi_sp.ptr) return false;

            if (undo_title && undo_title[0]) {
                alignas(8) uint8_t title_pw[0x30]{};
                fn_str_def(title_pw);
                fn_str_utf16(title_pw, undo_title, static_cast<int32_t>(std::wcslen(undo_title)));
                fn_cmd_set_title(multi_sp.ptr, title_pw);
                fn_str_dtor(title_pw);
            }

            // Phase 1: Snapshot Undo & rename EVERY target PWLayer BEFORE updating Timeline cel specs!
            for (size_t idx = 0; idx < item_count; ++idx) {
                const BatchRenameItemPod& it = items[idx];
                if (!it.layer.ptr || !it.layer.ctrl || !it.new_name || it.new_name_len <= 0) continue;
                if (*reinterpret_cast<const int32_t*>(it.layer.ctrl + 0x08) <= 0) continue;

                BoostSharedPtr name_arg = it.layer;
                sp_addref_seh(name_arg);
                BoostSharedPtr name_cmd{ nullptr, nullptr };
                fn_create_name_cmd(&name_cmd, &name_arg); // callee releases name_arg
                if (name_cmd.ptr) {
                    BoostSharedPtr add_arg = name_cmd;
                    sp_addref_seh(add_arg);
                    fn_multi_add(multi_sp.ptr, &add_arg); // callee releases add_arg
                    release_sp_seh(name_cmd);
                }

                alignas(8) uint8_t new_pw[0x30]{};
                fn_str_def(new_pw);
                fn_str_utf16(new_pw, it.new_name, it.new_name_len);
                fn_layer_set_name(it.layer.ptr, new_pw);
                fn_str_dtor(new_pw);

                if (fn_layer_has_flag(it.layer.ptr, 0x200u) != 0u) {
                    fn_layer_set_flag(it.layer.ptr, 0x400u, 0);
                    BoostSharedPtr f_layer = it.layer;
                    sp_addref_seh(f_layer);
                    BoostSharedPtr f_cmd{ nullptr, nullptr };
                    fn_create_flag400(&f_cmd, &f_layer, 0, 1); // callee releases f_layer
                    if (f_cmd.ptr) {
                        BoostSharedPtr add_arg = f_cmd;
                        sp_addref_seh(add_arg);
                        fn_multi_add(multi_sp.ptr, &add_arg); // callee releases add_arg
                        release_sp_seh(f_cmd);
                    }
                }

                BoostSharedPtr c8_chk1 = it.layer;
                sp_addref_seh(c8_chk1);
                if (fn_has_propc8(&c8_chk1) != 0) {
                    BoostSharedPtr c8_chk2 = it.layer;
                    sp_addref_seh(c8_chk2);
                    if (fn_is_propc8_man(&c8_chk2) == 0) {
                        BoostSharedPtr c8_arg3 = it.layer;
                        sp_addref_seh(c8_arg3);
                        BoostSharedPtr c8_cmd{ nullptr, nullptr };
                        fn_create_propc8(&c8_cmd, &c8_arg3, 0); // callee releases c8_arg3
                        BoostSharedPtr c8_arg4 = it.layer;
                        sp_addref_seh(c8_arg4);
                        fn_set_propc8(&c8_arg4, 0); // callee releases c8_arg4
                        if (c8_cmd.ptr) {
                            BoostSharedPtr add_arg = c8_cmd;
                            sp_addref_seh(add_arg);
                            fn_multi_add(multi_sp.ptr, &add_arg); // callee releases add_arg
                            release_sp_seh(c8_cmd);
                        }
                    }
                }
            }

            // Phase 2: Simultaneously update ALL Timelines per Animation Folder using CSP's own CspPwStrMap!
            struct CspPwStrMap {
                void*    head;
                uint64_t size;
            };
            for (size_t g = 0; g < af_group_count; ++g) {
                const BatchAnimFolderGroupPod& grp = af_groups[g];
                if (!grp.anim_folder.ptr || !grp.anim_folder.ctrl || !grp.pairs || grp.pair_count == 0) continue;
                if (*reinterpret_cast<const int32_t*>(grp.anim_folder.ctrl + 0x08) <= 0) continue;

                void* head = fn_csp_new(0x80);
                if (!head) continue;
                auto* hp = reinterpret_cast<uint64_t*>(head);
                hp[0] = reinterpret_cast<uint64_t>(head);
                hp[1] = reinterpret_cast<uint64_t>(head);
                hp[2] = reinterpret_cast<uint64_t>(head);
                *reinterpret_cast<uint16_t*>(reinterpret_cast<uint8_t*>(head) + 0x18) = 0x0101u;
                CspPwStrMap rmap{ head, 0 };

                for (size_t p = 0; p < grp.pair_count; ++p) {
                    const BatchTimelineMapPairPod& pr = grp.pairs[p];
                    if (!pr.old_name || pr.old_name_len <= 0 || !pr.new_name || pr.new_name_len <= 0) continue;
                    alignas(8) uint8_t k_pw[0x30]{};
                    alignas(8) uint8_t v_pw[0x30]{};
                    fn_str_def(k_pw);
                    fn_str_def(v_pw);
                    fn_str_utf16(k_pw, pr.old_name, pr.old_name_len);
                    fn_str_utf16(v_pw, pr.new_name, pr.new_name_len);
                    void* val_slot = fn_map_sub(&rmap, k_pw);
                    if (val_slot) fn_str_assign(val_slot, v_pw);
                    fn_str_dtor(v_pw);
                    fn_str_dtor(k_pw);
                }

                if (rmap.size > 0) {
                    BoostSharedPtr af_arg = grp.anim_folder;
                    sp_addref_seh(af_arg);
                    BoostSharedPtr multi_arg = multi_sp;
                    sp_addref_seh(multi_arg);
                    fn_rename_tl_cels(cm_raw, &af_arg, &rmap, &multi_arg); // callee releases af_arg & multi_arg
                }

                void* root = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(rmap.head) + 0x08);
                if (root && *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(root) + 0x19) == 0u) {
                    fn_map_erase(&rmap, &rmap, root);
                }
                fn_csp_del(rmap.head, 0x80);
            }

            // Phase 3: Commit ONE unified Undo entry & refresh Layer Palette + Canvas + Timeline!
            bool committed = false;
            if (fn_multi_count(multi_sp.ptr) > 0) {
                BoostSharedPtr multi_arg = multi_sp;
                sp_addref_seh(multi_arg);
                fn_undo_push(cm_raw, &multi_arg); // callee releases multi_arg
                fn_refresh_cm(cm_raw);
                committed = true;
            }
            release_sp_seh(multi_sp);
            return committed;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    // Executes ShiftCelNames block atomically on CSP's UI thread!
    bool execute_shift_cel_names(
        long long           delta,
        const std::wstring& scope_raw,
        long long           min_num,
        std::wstring&       out_summary,
        std::wstring&       out_error
    ) {
        out_summary.clear();
        out_error.clear();
        if (!exe_base_ || !g_sym_table.map_loaded()) {
            out_error = L"CSP 5.2.1.0 symbol map not loaded";
            return false;
        }
        if (delta == 0) {
            out_summary = L"Delta is 0 (no change)";
            return true;
        }

        const std::wstring scope = actions_dsl::lower_w(actions_dsl::trim_w(scope_raw));

        BoostSharedPtr doc_root_sp{ nullptr, nullptr };
        if (custom_cbs_.get_active_doc_root_sp_fn) {
            void* rp = nullptr;
            void* rc = nullptr;
            if (custom_cbs_.get_active_doc_root_sp_fn(&rp, &rc) && rp && rc) {
                doc_root_sp.ptr  = rp;
                doc_root_sp.ctrl = reinterpret_cast<uint8_t*>(rc);
            }
        }

        struct ResolvedTarget {
            BoostSharedPtr target_sp;
            BoostSharedPtr parent_sp;
            bool           in_anim_folder = false;
            std::wstring   old_name;
        };
        std::vector<ResolvedTarget> targets;
        std::unordered_map<void*, size_t> seen_targets;

        auto push_target = [&](const BoostSharedPtr& tsp, const BoostSharedPtr& psp, bool in_af) {
            if (!is_live_sp_521_seh(tsp) || tsp.ptr == doc_root_sp.ptr) return;
            if (seen_targets.find(tsp.ptr) != seen_targets.end()) return;
            LayerSnapshot ls{};
            if (!read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(tsp.ptr), ls)) return;
            if (ls.name.empty()) return;
            seen_targets[tsp.ptr] = targets.size();
            targets.push_back(ResolvedTarget{ tsp, psp, in_af, ls.name });
        };

        auto find_enclosing_anim_folder_and_cel = [&](
            const BoostSharedPtr& start_sp,
            BoostSharedPtr& out_cel,
            BoostSharedPtr& out_af
        ) -> bool {
            BoostSharedPtr cur = start_sp;
            for (int depth = 0; depth < 24 && cur.ptr && cur.ptr != doc_root_sp.ptr; ++depth) {
                BoostSharedPtr par = walk_layer_parent_sp_seh(cur, 1);
                if (!par.ptr || par.ptr == cur.ptr) break;
                if (classify_layer_kind_521_seh(par.ptr) == CspLayerKind::AnimationFolder) {
                    out_cel = cur;
                    out_af  = par;
                    return true;
                }
                if (par.ptr == doc_root_sp.ptr) break;
                cur = par;
            }
            return false;
        };

        const wchar_t* sel_src_label = L"layer_palette";
        size_t diag_tl_cels = 0, diag_tl_frames = 0, diag_lp_layers = 0;
        if (scope == L"anim_folder") {
            sel_src_label = L"anim_folder";
            BoostSharedPtr active_sp{ nullptr, nullptr };
            LayerSnapshot active_snap{};
            std::wstring active_pn;
            if (!query_live_active_layer_sp(active_sp, active_snap, active_pn) || !active_sp.ptr) {
                out_error = L"No active layer or Animation Folder";
                return false;
            }
            BoostSharedPtr af_sp{ nullptr, nullptr };
            if (classify_layer_kind_521_seh(active_sp.ptr) == CspLayerKind::AnimationFolder) {
                af_sp = active_sp;
            } else {
                BoostSharedPtr dummy_cel{};
                find_enclosing_anim_folder_and_cel(active_sp, dummy_cel, af_sp);
            }
            if (!af_sp.ptr) {
                out_error = L"Active layer is not inside an Animation Folder";
                return false;
            }
            const BoostSharedPtr* cb = nullptr;
            const BoostSharedPtr* ce = nullptr;
            if (read_layer_children_521_seh(af_sp.ptr, cb, ce)) {
                for (const BoostSharedPtr* it = cb; it < ce; ++it) {
                    push_target(*it, af_sp, true);
                }
            }
        } else if (scope == L"folder") {
            sel_src_label = L"folder";
            BoostSharedPtr active_sp{ nullptr, nullptr };
            LayerSnapshot active_snap{};
            std::wstring active_pn;
            if (!query_live_active_layer_sp(active_sp, active_snap, active_pn) || !active_sp.ptr) {
                out_error = L"No active layer or folder";
                return false;
            }
            const bool is_fld = is_folder_layer_521_seh(active_sp.ptr);
            BoostSharedPtr fld_sp = is_fld ? active_sp : walk_layer_parent_sp_seh(active_sp, 1);
            if (!fld_sp.ptr) {
                out_error = L"No parent folder found";
                return false;
            }
            const bool fld_is_af = (classify_layer_kind_521_seh(fld_sp.ptr) == CspLayerKind::AnimationFolder);
            const BoostSharedPtr* cb = nullptr;
            const BoostSharedPtr* ce = nullptr;
            if (read_layer_children_521_seh(fld_sp.ptr, cb, ce)) {
                for (const BoostSharedPtr* it = cb; it < ce; ++it) {
                    push_target(*it, fld_sp, fld_is_af);
                }
            }
        } else {
            // Default: scope == "selected" — accounts for BOTH Timeline cel multi-selection
            // (frame/cell range selection AND cel keyframe/multi-track selection) AND Layer Palette multi-selection!
            const std::vector<BoostSharedPtr> lp_sel = collect_selected_layers_521_sp(L"", false /*include_timeline*/);
            diag_lp_layers = lp_sel.size();

            TimelineCelSelectionSnapshot tl_snap{};
            {
                BoostSharedPtr cm_probe{ nullptr, nullptr };
                if (acquire_active_cm_seh(cm_probe) && cm_probe.ptr) {
                    collect_timeline_selected_cels_521_sp(cm_probe.ptr, tl_snap);
                    release_sp_seh(cm_probe);
                }
            }
            diag_tl_cels   = tl_snap.cels.size();
            diag_tl_frames = tl_snap.range_items_count + tl_snap.kf_frames_count;

            const auto chosen_src = actions_dsl::choose_cel_selection_source(
                diag_tl_cels, diag_tl_frames, diag_lp_layers, tl_snap.from_range
            );

            if (chosen_src != actions_dsl::CelSelectionSource::LayerPalette && !tl_snap.cels.empty()) {
                sel_src_label = (chosen_src == actions_dsl::CelSelectionSource::TimelineRange)
                    ? L"timeline_range"
                    : L"timeline_kf";
                for (size_t i = 0; i < tl_snap.cels.size(); ++i) {
                    push_target(tl_snap.cels[i], tl_snap.anim_folders[i], true);
                }
            } else {
                sel_src_label = L"layer_palette";
                if (lp_sel.empty()) {
                    out_error = L"No layers or cels currently selected";
                    return false;
                }
                bool saw_only_anim_folder_header = false;
                for (const auto& sp : lp_sel) {
                    if (!is_live_sp_521_seh(sp) || sp.ptr == doc_root_sp.ptr) continue;
                    BoostSharedPtr cel_sp{ nullptr, nullptr };
                    BoostSharedPtr af_sp{ nullptr, nullptr };
                    if (find_enclosing_anim_folder_and_cel(sp, cel_sp, af_sp)) {
                        // Inside an Animation Folder -> ALWAYS resolve to the cel (direct child of Animation Folder)
                        // so Shift-selecting expanded cel folders or working on sublayers like "Black"/"Shadow Fill"
                        // shifts the cel name itself and NEVER touches inner sublayers!
                        push_target(cel_sp, af_sp, true);
                    } else if (classify_layer_kind_521_seh(sp.ptr) == CspLayerKind::AnimationFolder) {
                        saw_only_anim_folder_header = true;
                    } else {
                        BoostSharedPtr par_sp = walk_layer_parent_sp_seh(sp, 1);
                        if (par_sp.ptr == sp.ptr) par_sp = { nullptr, nullptr };
                        push_target(sp, par_sp, false);
                    }
                }
                if (targets.empty() && saw_only_anim_folder_header) {
                    out_error = L"Select one or more cels inside the Animation Folder (or set scope to anim_folder)";
                    return false;
                }
            }
        }

        if (targets.empty()) {
            out_error = L"No cels or layers found to shift";
            return false;
        }

        // Group targets by parent folder so we can compute per-folder unselected sibling sets
        // and build collision-free simultaneous Timeline cel rename maps!
        struct ParentGroup {
            BoostSharedPtr              parent_sp;
            bool                        in_anim_folder = false;
            std::vector<size_t>         target_indices;
            actions_dsl::BatchCelShiftPlan plan;
        };
        std::vector<ParentGroup> groups;
        std::unordered_map<void*, size_t> group_by_parent;

        for (size_t i = 0; i < targets.size(); ++i) {
            void* pk = targets[i].parent_sp.ptr;
            auto it = group_by_parent.find(pk);
            if (it == group_by_parent.end()) {
                group_by_parent[pk] = groups.size();
                ParentGroup pg{};
                pg.parent_sp      = targets[i].parent_sp;
                pg.in_anim_folder = targets[i].in_anim_folder;
                pg.target_indices.push_back(i);
                groups.push_back(std::move(pg));
            } else {
                groups[it->second].target_indices.push_back(i);
            }
        }

        // Pre-flight plan ALL groups BEFORE mutating ANY layer!
        size_t total_shifted = 0;
        std::wstring first_sample;
        for (auto& grp : groups) {
            std::vector<std::wstring> old_names;
            old_names.reserve(grp.target_indices.size());
            std::unordered_map<void*, bool> sel_in_group;
            for (size_t ti : grp.target_indices) {
                old_names.push_back(targets[ti].old_name);
                sel_in_group[targets[ti].target_sp.ptr] = true;
            }
            std::vector<std::wstring> unsel_siblings;
            if (grp.parent_sp.ptr) {
                const BoostSharedPtr* cb = nullptr;
                const BoostSharedPtr* ce = nullptr;
                if (read_layer_children_521_seh(grp.parent_sp.ptr, cb, ce)) {
                    for (const BoostSharedPtr* it = cb; it < ce; ++it) {
                        if (!is_live_sp_521_seh(*it)) continue;
                        if (sel_in_group.find(it->ptr) != sel_in_group.end()) continue;
                        LayerSnapshot sls{};
                        if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(it->ptr), sls) && !sls.name.empty()) {
                            unsel_siblings.push_back(sls.name);
                        }
                    }
                }
            }
            grp.plan = actions_dsl::plan_batch_cel_shift(old_names, unsel_siblings, delta, min_num);
            if (!grp.plan.ok) {
                out_error = grp.plan.error;
                return false;
            }
            for (const auto& e : grp.plan.entries) {
                if (e.shifted) {
                    ++total_shifted;
                    if (first_sample.empty()) {
                        first_sample = e.old_name + L" -> " + e.new_name;
                    }
                }
            }
        }

        if (total_shifted == 0) {
            out_summary = L"No numbered cels in selection (unchanged)";
            return true;
        }

        // Flatten POD arrays for zero-destructor SEH execution
        std::vector<BatchRenameItemPod> rename_pods;
        rename_pods.reserve(total_shifted);
        std::vector<std::vector<BatchTimelineMapPairPod>> tl_pair_storage;
        tl_pair_storage.reserve(groups.size());
        std::vector<BatchAnimFolderGroupPod> af_pods;
        af_pods.reserve(groups.size());

        for (const auto& grp : groups) {
            for (size_t k = 0; k < grp.target_indices.size(); ++k) {
                const auto& e = grp.plan.entries[k];
                if (!e.shifted) continue;
                const BoostSharedPtr& tsp = targets[grp.target_indices[k]].target_sp;
                rename_pods.push_back(BatchRenameItemPod{
                    tsp,
                    e.new_name.c_str(),
                    static_cast<int32_t>(e.new_name.size())
                });
            }
            if (grp.in_anim_folder && grp.parent_sp.ptr && !grp.plan.timeline_map.empty()) {
                std::vector<BatchTimelineMapPairPod> pairs;
                pairs.reserve(grp.plan.timeline_map.size());
                for (const auto& kv : grp.plan.timeline_map) {
                    pairs.push_back(BatchTimelineMapPairPod{
                        kv.first.c_str(),  static_cast<int32_t>(kv.first.size()),
                        kv.second.c_str(), static_cast<int32_t>(kv.second.size())
                    });
                }
                tl_pair_storage.push_back(std::move(pairs));
                af_pods.push_back(BatchAnimFolderGroupPod{
                    grp.parent_sp,
                    tl_pair_storage.back().data(),
                    tl_pair_storage.back().size()
                });
            }
        }

        BoostSharedPtr cm{ nullptr, nullptr };
        if (!acquire_active_cm_seh(cm) || !cm.ptr) {
            out_error = L"No active CSP canvas document";
            return false;
        }

        const std::wstring undo_title = L"Shift Cel Names (" +
            std::wstring(delta > 0 ? L"+" : L"") + std::to_wstring(delta) + L")";

        internal_setting_state_.store(true, std::memory_order_release);
        const bool ok = batch_rename_layers_atomic_521_seh(
            exe_base_, cm.ptr, undo_title.c_str(),
            rename_pods.data(), rename_pods.size(),
            af_pods.empty() ? nullptr : af_pods.data(), af_pods.size(),
            fn_str_def_, fn_str_utf16_, fn_str_dtor_
        );
        internal_setting_state_.store(false, std::memory_order_release);
        release_sp_seh(cm);

        if (!ok) {
            out_error = L"Atomic cel batch rename failed";
            return false;
        }
        if (custom_cbs_.invalidate_render_caches_fn) {
            custom_cbs_.invalidate_render_caches_fn();
        }
        const std::wstring d_str = std::wstring(delta > 0 ? L"+" : L"") + std::to_wstring(delta);
        if (total_shifted == 1) {
            out_summary = L"Shifted cel (" + d_str + L"): " + first_sample;
        } else {
            out_summary = L"Shifted " + std::to_wstring(total_shifted) + L" cels by " + d_str +
                          L" (" + first_sample + L" ...)";
        }
        {
            wchar_t diag[256]{};
            std::swprintf(diag, 256, L"src=%ls shifted=%zu tl_cels=%zu tl_frames=%zu lp_layers=%zu",
                          sel_src_label, total_shifted, diag_tl_cels, diag_tl_frames, diag_lp_layers);
            log_action_event(L"SHIFT_CEL_SRC", diag);
        }
        return true;
    }

    static bool parse_hex_rgb(const std::wstring& s_raw, uint8_t& out_r, uint8_t& out_g, uint8_t& out_b) noexcept {
        std::wstring s = actions_dsl::lower_w(actions_dsl::trim_w(s_raw));
        if (s.empty()) return false;
        struct NamedColor { const wchar_t* name; uint8_t r, g, b; };
        static constexpr NamedColor kNamed[] = {
            { L"black",   0,   0,   0 },   { L"white",   255, 255, 255 },
            { L"red",     235, 58,  58 },  { L"green",   56,  188, 92 },
            { L"blue",    62,  136, 240 }, { L"yellow",  245, 210, 48 },
            { L"cyan",    48,  208, 224 }, { L"magenta", 224, 68,  196 },
            { L"orange",  245, 144, 48 },  { L"purple",  152, 88,  232 },
            { L"pink",    244, 128, 178 }, { L"gray",    128, 128, 128 },
            { L"grey",    128, 128, 128 },
        };
        for (const auto& nc : kNamed) {
            if (s == nc.name) { out_r = nc.r; out_g = nc.g; out_b = nc.b; return true; }
        }
        if (s.find(L',') != std::wstring::npos) {
            const size_t c1 = s.find(L',');
            const size_t c2 = s.find(L',', c1 + 1);
            if (c2 != std::wstring::npos) {
                double dr = 0, dg = 0, db = 0;
                if (actions_dsl::parse_num(s.substr(0, c1), dr) &&
                    actions_dsl::parse_num(s.substr(c1 + 1, c2 - c1 - 1), dg) &&
                    actions_dsl::parse_num(s.substr(c2 + 1), db)) {
                    out_r = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(dr)), 0, 255));
                    out_g = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(dg)), 0, 255));
                    out_b = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(db)), 0, 255));
                    return true;
                }
            }
            return false;
        }
        if (!s.empty() && s[0] == L'#') s.erase(0, 1);
        if (s.size() >= 2 && s[0] == L'0' && s[1] == L'x') s.erase(0, 2);
        auto hex_n = [](wchar_t c) -> int {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
            return -1;
        };
        if (s.size() == 3) {
            int r0 = hex_n(s[0]), g0 = hex_n(s[1]), b0 = hex_n(s[2]);
            if (r0 < 0 || g0 < 0 || b0 < 0) return false;
            out_r = static_cast<uint8_t>((r0 << 4) | r0);
            out_g = static_cast<uint8_t>((g0 << 4) | g0);
            out_b = static_cast<uint8_t>((b0 << 4) | b0);
            return true;
        }
        if (s.size() == 6) {
            int r1 = hex_n(s[0]), r2 = hex_n(s[1]);
            int g1 = hex_n(s[2]), g2 = hex_n(s[3]);
            int b1 = hex_n(s[4]), b2 = hex_n(s[5]);
            if (r1 < 0 || r2 < 0 || g1 < 0 || g2 < 0 || b1 < 0 || b2 < 0) return false;
            out_r = static_cast<uint8_t>((r1 << 4) | r2);
            out_g = static_cast<uint8_t>((g1 << 4) | g2);
            out_b = static_cast<uint8_t>((b1 << 4) | b2);
            return true;
        }
        return false;
    }

    static int32_t parse_anti_alias_name(const std::wstring& s_raw) noexcept {
        const std::wstring s = actions_dsl::lower_w(actions_dsl::trim_w(s_raw));
        if (s == L"none" || s == L"off" || s == L"0") return 0;
        if (s == L"weak" || s == L"low" || s == L"1") return 1;
        if (s == L"medium" || s == L"middle" || s == L"mid" || s == L"2") return 2;
        if (s == L"strong" || s == L"high" || s == L"3") return 3;
        return -1;
    }

    static bool resolve_tool_prop_key(const std::wstring& key_lower, uint32_t& out_pid, ToolHolderKind& out_default_kind) noexcept {
        out_pid = 0;
        out_default_kind = ToolHolderKind::Unknown;
        struct ToolPropSpec { const wchar_t* key; uint32_t pid; ToolHolderKind kind; };
        // The same ids as read_live_tool_pod_seh() and format_tool_prop_for_recording_seh(); see csp_tool_prop_names.hpp.
        static constexpr ToolPropSpec kSpecs[] = {
            { L"tool.brush_size",         0x03E8u, ToolHolderKind::SLength },
            { L"tool.opacity",            0x000Au, ToolHolderKind::Int32 },
            { L"tool.anti_alias",         0x0014u, ToolHolderKind::Int32 },
            { L"tool.blend",              0x001Eu, ToolHolderKind::Int32 },
            { L"tool.stabilization",      0x0028u, ToolHolderKind::Int32 },
            { L"tool.density",            0x03FCu, ToolHolderKind::Int32 },
            { L"tool.hardness",           0x0406u, ToolHolderKind::Int32 },
            { L"tool.color_mixing",       0x043Eu, ToolHolderKind::Uint32 },
            { L"tool.post_correction",    0x047Eu, ToolHolderKind::Uint32 },
            { L"tool.vector_eraser",      0x04BCu, ToolHolderKind::Uint32 },
            { L"tool.erase_all_layers",   0x04C4u, ToolHolderKind::Uint32 },
            { L"tool.enable_snap",        0x04CEu, ToolHolderKind::Uint32 },
            { L"tool.do_not_exceed_ref",  0x04E2u, ToolHolderKind::Uint32 },
            { L"tool.dual_brush",         0x0776u, ToolHolderKind::Uint32 },
            { L"tool.refer_multiple",     0x1388u, ToolHolderKind::Uint32 },
            { L"tool.fill_vector_center", 0x139Cu, ToolHolderKind::Uint32 },
            { L"tool.close_gap",          0x13ECu, ToolHolderKind::Uint32 },
            { L"tool.area_scaling",       0x13F6u, ToolHolderKind::Uint32 },
            { L"tool.tolerance",          0x1400u, ToolHolderKind::Double },
            { L"tool.fill_anti_alias",    0x140Au, ToolHolderKind::Uint32 },
        };
        for (const auto& sp : kSpecs) {
            if (key_lower == sp.key) { out_pid = sp.pid; out_default_kind = sp.kind; return true; }
        }
        if (key_lower.rfind(L"tool.prop.", 0) == 0 && key_lower.size() > 10) {
            const uint32_t pid = static_cast<uint32_t>(std::wcstoul(key_lower.c_str() + 10, nullptr, 0));
            if (pid != 0u) { out_pid = pid; return true; }
        }
        return false;
    }

    static bool invoke_set_tool_prop_seh(
        uint8_t*       exe_base,
        void*          tm_ptr,
        uint32_t       pid,
        ToolHolderKind kind,
        int32_t        iv,
        uint32_t       uv,
        double         dv,
        int32_t        slen_unit,
        uint8_t        cr,
        uint8_t        cg,
        uint8_t        cb
    ) noexcept {
        if (!exe_base || !tm_ptr) return false;
        bool ok = false;
        __try {
            using SetParamFn = void(__fastcall*)(void* tm_ptr, int32_t prop_id, int32_t shift_flag, const void* val_ptr);
            using GetSLenFn  = int32_t(__fastcall*)(void* tm_ptr, int32_t prop_id, int32_t shift_flag, void* out_slen);
            using IsPrevFn   = int32_t(__fastcall*)(int32_t prop_id);
            using RefPrevFn  = void(__fastcall*)(void* tm_ptr);

            if (kind == ToolHolderKind::Int32) {
                reinterpret_cast<SetParamFn>(exe_base + 0x081BA40ULL)(tm_ptr, static_cast<int32_t>(pid), 0, &iv);
                ok = true;
            } else if (kind == ToolHolderKind::Uint32) {
                reinterpret_cast<SetParamFn>(exe_base + 0x0D37600ULL)(tm_ptr, static_cast<int32_t>(pid), 0, &uv);
                ok = true;
            } else if (kind == ToolHolderKind::Double) {
                reinterpret_cast<SetParamFn>(exe_base + 0x118E470ULL)(tm_ptr, static_cast<int32_t>(pid), 0, &dv);
                ok = true;
            } else if (kind == ToolHolderKind::SLength) {
                struct SLengthPod { double val; int32_t unit; int32_t pad; };
                SLengthPod sl{ dv, slen_unit, 0 };
                SLengthPod cur_sl{ 0.0, 0, 0 };
                if (reinterpret_cast<GetSLenFn>(exe_base + 0x04A7DF0ULL)(tm_ptr, static_cast<int32_t>(pid), 0, &cur_sl) != 0) {
                    sl.unit = cur_sl.unit;
                }
                sl.val = dv;
                reinterpret_cast<SetParamFn>(exe_base + 0x04A8190ULL)(tm_ptr, static_cast<int32_t>(pid), 0, &sl);
                ok = true;
            } else if (kind == ToolHolderKind::RgbColor) {
                uint32_t rgb3[3] = {
                    static_cast<uint32_t>(cr) * 0x01010101u,
                    static_cast<uint32_t>(cg) * 0x01010101u,
                    static_cast<uint32_t>(cb) * 0x01010101u
                };
                reinterpret_cast<SetParamFn>(exe_base + 0x118F040ULL)(tm_ptr, static_cast<int32_t>(pid), 0, rgb3);
                ok = true;
            }
            if (ok && reinterpret_cast<IsPrevFn>(exe_base + 0x2D344A0ULL)(static_cast<int32_t>(pid)) != 0) {
                reinterpret_cast<RefPrevFn>(exe_base + 0x2B24D40ULL)(tm_ptr);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        return ok;
    }

    // Sets pen dynamics the way CSP's own dialog does (URBrushEffectorController 0x48BB70, 0x48BF20, 0x48C0E0, then
    // 0x116C60B): the settings object the tool already owns is changed in place through CSP's setters, which keep each
    // value in range, and the tool manager is told that this property changed. No object changes hands, except that
    // GetEffector takes over the reference in `vdata`. Returns null on success, otherwise why nothing was set.
    static const wchar_t* apply_tool_fx_seh(uint8_t* exe_base, void* tm_ptr, uint32_t pid, const ToolFx& f) noexcept {
        if (!exe_base || !tm_ptr) return L"no tool is active";
        struct Fn { uint64_t rva; uint8_t head[8]; };
        static constexpr Fn kFns[] = {
            { 0x2B11780ULL, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74 } }, // PWToolManager::GetActiveVData
            { 0x118E200ULL, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C } }, // PWToolManager::GetEffector
            { 0x2B21B40ULL, { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C } }, // PWToolManager::NotifyPropEdited
            { 0x2E58610ULL, { 0x40, 0x53, 0x57, 0x48, 0x83, 0xEC, 0x48, 0x8B } }, // PWBrushEffectorSettings::SetOn
            { 0x2E585B0ULL, { 0x45, 0x33, 0xC9, 0x81, 0xFA, 0x80, 0x00, 0x00 } }, // PWBrushEffectorSettings::SetMinimum
            { 0x2E58570ULL, { 0xB8, 0x01, 0x00, 0x00, 0x00, 0x41, 0x83, 0xF8 } }, // PWBrushEffectorSettings::SetMaximum
            { 0x252CFF0ULL, { 0x89, 0x91, 0x60, 0x01, 0x00, 0x00, 0x48, 0x63 } }, // PWBrushEffectorGraphData::SetPoints
        };
        using GetVDataFn  = void*(__fastcall*)(void* tm, BoostSharedPtr* out, int32_t shifted);
        using GetFxFn     = int32_t(__fastcall*)(void* tm, int32_t pid, BoostSharedPtr* vdata, BoostSharedPtr* out);
        using EditedFn    = void(__fastcall*)(void* tm, int32_t pid, int32_t shifted);
        using SetOnFn     = void(__fastcall*)(void* fx, uint32_t source, int32_t on);
        using SetLimitFn  = int32_t(__fastcall*)(void* fx, uint32_t source, int32_t percent);
        using SetPointsFn = void(__fastcall*)(void* curve, int32_t count, const double* xy);
        using IsPrevFn    = int32_t(__fastcall*)(int32_t pid);
        using RefPrevFn   = void(__fastcall*)(void* tm);

        BoostSharedPtr settings{ nullptr, nullptr };
        const wchar_t* why = nullptr;
        __try {
            for (const Fn& fn : kFns) {
                if (std::memcmp(exe_base + fn.rva, fn.head, sizeof(fn.head)) != 0) return L"this Clip Studio Paint version is not supported";
            }
            BoostSharedPtr vdata{ nullptr, nullptr };
            reinterpret_cast<GetVDataFn>(exe_base + 0x2B11780ULL)(tm_ptr, &vdata, 0);
            if (!vdata.ptr) return L"no tool is active";
            if (reinterpret_cast<GetFxFn>(exe_base + 0x118E200ULL)(tm_ptr, static_cast<int32_t>(pid), &vdata, &settings) == 0 || !settings.ptr) {
                why = L"the current tool has no such setting";
            } else {
                auto* fx = reinterpret_cast<uint8_t*>(settings.ptr);
                const uintptr_t base = reinterpret_cast<uintptr_t>(exe_base);
                const uint32_t offered = (*reinterpret_cast<const uintptr_t*>(fx) == base + 0x4D5B090ULL)
                                             ? *reinterpret_cast<const uint32_t*>(fx + 0x0C) : 0u;
                const uint32_t want = f.on & f.offered & kFxAllSources;
                if ((want & ~offered) != 0u || offered == 0u) {
                    why = L"the current tool does not offer these pen dynamics";
                } else {
                    const auto set_on    = reinterpret_cast<SetOnFn>(exe_base + 0x2E58610ULL);
                    const auto set_min   = reinterpret_cast<SetLimitFn>(exe_base + 0x2E585B0ULL);
                    const auto set_max   = reinterpret_cast<SetLimitFn>(exe_base + 0x2E58570ULL);
                    const auto set_curve = reinterpret_cast<SetPointsFn>(exe_base + 0x252CFF0ULL);
                    const int32_t minimum[4] = { f.pressure_min, f.tilt_min, f.velocity_min, f.random_min };
                    for (int i = 0; i < 4; ++i) {
                        const uint32_t source = kFxPressure << i;
                        if ((offered & source) == 0u) continue;
                        set_on(fx, source, (want & source) ? 1 : 0); // makes the curve when there is none yet
                        (void)set_min(fx, source, minimum[i]);
                        if (source == kFxTilt) (void)set_max(fx, source, f.tilt_max);
                        if (i == 3 || f.curve[i].count == 0) continue;
                        void* curve = *reinterpret_cast<void* const*>(fx + 0x28 + 0x10 * i);
                        if (curve && *reinterpret_cast<const uintptr_t*>(curve) == base + 0x4D26C38ULL) {
                            set_curve(curve, f.curve[i].count, &f.curve[i].xy[0][0]);
                        } else if (want & source) {
                            why = L"Clip Studio Paint did not make the curve";
                        }
                    }
                    reinterpret_cast<EditedFn>(exe_base + 0x2B21B40ULL)(tm_ptr, static_cast<int32_t>(pid), 0);
                    if (reinterpret_cast<IsPrevFn>(exe_base + 0x2D344A0ULL)(static_cast<int32_t>(pid)) != 0) {
                        reinterpret_cast<RefPrevFn>(exe_base + 0x2B24D40ULL)(tm_ptr);
                    }
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            why = L"Clip Studio Paint refused it";
        }
        release_sp_seh(settings);
        return why;
    }

    bool set_tool_fx(uint32_t pid, const std::wstring& val, std::wstring& refusal) const noexcept {
        ToolFx f{};
        const wchar_t* why = decode_tool_fx(val, f);
        if (!why) {
            BoostSharedPtr tm{ nullptr, nullptr };
            if (!exe_base_ || !g_sym_table.map_loaded() || !fn_get_main_tm_ || !call_get_main_tm_seh(tm) || !tm.ptr) {
                why = L"no tool is active";
            } else {
                internal_setting_tool_prop_.store(true, std::memory_order_release);
                why = apply_tool_fx_seh(exe_base_, tm.ptr, pid, f);
                internal_setting_tool_prop_.store(false, std::memory_order_release);
                release_sp_seh(tm);
            }
        }
        if (why) refusal = why;
        return why == nullptr;
    }

    // Native CSP 5.2.1.0 PWToolManager::SetParameter<T> dispatcher (supports ALL tool properties + brush preview refresh!)
    bool set_tool_prop_by_id_521_seh(uint32_t pid, ToolHolderKind default_kind, const std::wstring& val_raw) const noexcept {
        if (!exe_base_ || !g_sym_table.map_loaded() || !fn_get_main_tm_ || pid == 0u) return false;
        BoostSharedPtr tm{ nullptr, nullptr };
        if (!call_get_main_tm_seh(tm) || !tm.ptr) return false;

        ToolHolderValPod live_pod{};
        const uint8_t* holder = find_tool_prop_holder_on_tm_seh(tm.ptr, pid);
        if (holder) read_tool_holder_pod_seh(exe_base_, holder, live_pod);
        const ToolHolderKind kind = (live_pod.kind != ToolHolderKind::Unknown) ? live_pod.kind : default_kind;
        if (kind == ToolHolderKind::Unknown) {
            release_sp_seh(tm);
            return false;
        }

        const std::wstring lo = actions_dsl::lower_w(actions_dsl::trim_w(val_raw));
        const bool bval = (lo == L"true" || lo == L"on" || lo == L"1" || lo == L"yes");
        double num = 0.0;
        const bool is_num = actions_dsl::parse_num(lo, num);

        int32_t iv = 0;
        uint32_t uv = 0;
        double dv = num;
        uint8_t cr = 0, cg = 0, cb = 0;
        bool parsed = false;

        if (kind == ToolHolderKind::Int32) {
            if (pid == 0x001Eu) {
                iv = parse_blend_mode_name(lo);
                parsed = (iv >= 0);
            } else if (pid == 0x0014u) {
                iv = parse_anti_alias_name(lo);
                parsed = (iv >= 0);
            } else if (is_num) {
                iv = static_cast<int32_t>(std::llround(num));
                if (pid == 0x000Au || pid == 0x0028u || pid == 0x03FCu || pid == 0x0406u) {
                    iv = std::clamp(iv, 0, 100);
                }
                parsed = true;
            } else if (lo == L"true" || lo == L"false" || lo == L"on" || lo == L"off" || lo == L"yes" || lo == L"no") {
                iv = bval ? 1 : 0;
                parsed = true;
            }
        } else if (kind == ToolHolderKind::Uint32) {
            if (lo == L"true" || lo == L"false" || lo == L"on" || lo == L"off" || lo == L"yes" || lo == L"no") {
                uv = bval ? 1u : 0u;
                parsed = true;
            } else if (is_num && num >= 0.0) {
                uv = static_cast<uint32_t>(std::llround(num));
                parsed = true;
            }
        } else if (kind == ToolHolderKind::Double) {
            parsed = is_num;
        } else if (kind == ToolHolderKind::SLength) {
            if (is_num) {
                dv = std::clamp(num, 0.01, 5000.0);
                parsed = true;
            }
        } else if (kind == ToolHolderKind::RgbColor) {
            parsed = parse_hex_rgb(val_raw, cr, cg, cb);
        }

        if (!parsed) {
            release_sp_seh(tm);
            return false;
        }

        internal_setting_tool_prop_.store(true, std::memory_order_release);
        const bool ok = invoke_set_tool_prop_seh(
            exe_base_, tm.ptr, pid, kind, iv, uv, dv,
            (live_pod.kind != ToolHolderKind::Unknown) ? live_pod.unit : 0,
            cr, cg, cb
        );
        internal_setting_tool_prop_.store(false, std::memory_order_release);
        release_sp_seh(tm);
        return ok;
    }

    static bool invoke_set_color_state_seh(
        uint8_t* exe_base,
        int      mode,
        int32_t  target_slot,
        bool     want_trans,
        uint8_t  cr,
        uint8_t  cg,
        uint8_t  cb
    ) noexcept {
        if (!exe_base) return false;
        bool ok = false;
        __try {
            using GetSlotFn     = int32_t(__fastcall*)();
            using GetColorFn    = void*(__fastcall*)(void* out_col, int32_t slot);
            using SetColorFn    = void(__fastcall*)(int32_t slot, const void* col);
            using SetTransFn    = void(__fastcall*)();
            using SetSlotRgbFn  = void(__fastcall*)(const uint32_t rgb[3], int32_t slot);
            using ColSetRgbFn   = void(__fastcall*)(void* col, const uint32_t rgb[3]);
            using ColDtorFn     = void(__fastcall*)(void* col);

            auto fn_get_slot  = reinterpret_cast<GetSlotFn>(exe_base + 0x1D1D7B0ULL);
            auto fn_prev_slot = reinterpret_cast<GetSlotFn>(exe_base + 0x1D1DA80ULL);
            auto fn_get_col   = reinterpret_cast<GetColorFn>(exe_base + 0x1D1D5E0ULL);
            auto fn_set_col   = reinterpret_cast<SetColorFn>(exe_base + 0x1D1FD80ULL);
            auto fn_set_trans = reinterpret_cast<SetTransFn>(exe_base + 0x1D20170ULL);
            auto fn_slot_rgb  = reinterpret_cast<SetSlotRgbFn>(exe_base + 0x1D20AD0ULL);
            auto fn_col_rgb   = reinterpret_cast<ColSetRgbFn>(exe_base + 0x1C49440ULL);
            auto fn_col_dtor  = reinterpret_cast<ColDtorFn>(exe_base + 0x1C48710ULL);

            if (mode == 1) {
                if (target_slot == -1) {
                    fn_set_trans();
                } else {
                    alignas(16) uint8_t col[0x60]{};
                    fn_get_col(col, target_slot);
                    fn_set_col(target_slot, col);
                    fn_col_dtor(col);
                }
                ok = true;
            } else if (mode == 2) {
                if (want_trans) {
                    fn_set_trans();
                } else if (fn_get_slot() == -1) {
                    int32_t prev = fn_prev_slot();
                    if (prev != 0 && prev != 1) prev = 0;
                    alignas(16) uint8_t col[0x60]{};
                    fn_get_col(col, prev);
                    fn_set_col(prev, col);
                    fn_col_dtor(col);
                }
                ok = true;
            } else if (mode == 3 || mode == 4) {
                uint32_t rgb[3] = {
                    static_cast<uint32_t>(cr) * 0x01010101u,
                    static_cast<uint32_t>(cg) * 0x01010101u,
                    static_cast<uint32_t>(cb) * 0x01010101u
                };
                if (fn_get_slot() == target_slot) {
                    alignas(16) uint8_t col[0x60]{};
                    fn_get_col(col, target_slot);
                    fn_col_rgb(col, rgb);
                    fn_set_col(target_slot, col);
                    fn_col_dtor(col);
                } else {
                    fn_slot_rgb(rgb, target_slot);
                }
                ok = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        return ok;
    }

    // Native CSP 5.2.1.0 PWCurrentColorManager setters (updates Color Wheel, Sliders, Toolbar & Brush Engine immediately!)
    bool set_color_state_521_seh(const std::wstring& key_lower, const std::wstring& val_raw) const noexcept {
        if (!exe_base_ || !g_sym_table.map_loaded()) return false;
        const std::wstring lo = actions_dsl::lower_w(actions_dsl::trim_w(val_raw));
        uint8_t cr = 0, cg = 0, cb = 0;
        int mode = 0; // 1=slot, 2=transparent_bool, 3=main_rgb, 4=sub_rgb
        int32_t target_slot = 0;
        bool want_trans = false;

        if (key_lower == L"color.slot") {
            if (lo == L"main" || lo == L"primary" || lo == L"0") { mode = 1; target_slot = 0; }
            else if (lo == L"sub" || lo == L"secondary" || lo == L"1") { mode = 1; target_slot = 1; }
            else if (lo == L"transparent" || lo == L"clear" || lo == L"-1") { mode = 1; target_slot = -1; }
            else return false;
        } else if (key_lower == L"color.is_transparent") {
            mode = 2;
            want_trans = (lo == L"true" || lo == L"on" || lo == L"1" || lo == L"yes");
        } else if (key_lower == L"color.main_hex" || key_lower == L"color.sub_hex") {
            if (!parse_hex_rgb(val_raw, cr, cg, cb)) return false;
            mode = (key_lower == L"color.sub_hex") ? 4 : 3;
            target_slot = (mode == 4) ? 1 : 0;
        } else {
            return false;
        }

        internal_setting_state_.store(true, std::memory_order_release);
        const bool ok = invoke_set_color_state_seh(exe_base_, mode, target_slot, want_trans, cr, cg, cb);
        internal_setting_state_.store(false, std::memory_order_release);
        return ok;
    }

    bool invoke_set_timeline_state_pod_seh(int tl_op, double num, bool on) const noexcept {
        if (!exe_base_) return false;
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        BoostSharedPtr cm{ nullptr, nullptr };
        if (!acquire_active_cm_seh(cm) || !cm.ptr) return false;
        BoostSharedPtr tl_ctrl{ nullptr, nullptr };
        internal_setting_state_.store(true, std::memory_order_release);
        bool ok = false;
        __try {
            if (fn_get_tl_ctrl_) fn_get_tl_ctrl_(cm.ptr, &tl_ctrl);
            if (tl_op == 1 && tl_ctrl.ptr) { // start_frame
                using Fn = void(__fastcall*)(void*, double);
                reinterpret_cast<Fn>(exe_base_ + 0x2BBDBD0ULL)(tl_ctrl.ptr, (num > 0.0) ? (num - 1.0) : 0.0);
                ok = true;
            } else if (tl_op == 2 && tl_ctrl.ptr) { // end_frame
                using Fn = void(__fastcall*)(void*, double);
                reinterpret_cast<Fn>(exe_base_ + 0x2BBD3F0ULL)(tl_ctrl.ptr, (num > 0.0) ? (num - 1.0) : 0.0);
                ok = true;
            } else if (tl_op == 3 && tl_ctrl.ptr) { // fps
                using Fn = void(__fastcall*)(void*, double, int32_t);
                const double clamped = (num < 1.0) ? 1.0 : ((num > 240.0) ? 240.0 : num);
                reinterpret_cast<Fn>(exe_base_ + 0x2BA5960ULL)(tl_ctrl.ptr, clamped, 0);
                ok = true;
            } else if (tl_op == 4 && tl_ctrl.ptr) { // loop_play
                using Fn = void(__fastcall*)(void*, int32_t);
                reinterpret_cast<Fn>(exe_base_ + 0x2BBD910ULL)(tl_ctrl.ptr, on ? 1 : 0);
                ok = true;
            } else if (tl_op == 5) { // onion_skin
                using Fn = void(__fastcall*)(void*, int32_t);
                reinterpret_cast<Fn>(exe_base_ + 0x2AC05B0ULL)(cm.ptr, on ? 1 : 0);
                ok = true;
            } else if (tl_op == 6) { // enabled
                using Fn = void(__fastcall*)(void*, int32_t);
                reinterpret_cast<Fn>(exe_base_ + 0x2AA3A00ULL)(cm.ptr, on ? 1 : 0);
                ok = true;
            } else if (tl_op == 7 && tl_ctrl.ptr) { // is_playing
                using IsPlayFn = int32_t(__fastcall*)(void*);
                const bool cur = (reinterpret_cast<IsPlayFn>(exe_base_ + 0x2BB11F0ULL)(tl_ctrl.ptr) != 0);
                ok = (cur == on) ? true : dispatch_evtid_by_ascii(kGuidCsp, "animationplaystop");
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        internal_setting_state_.store(false, std::memory_order_release);
        release_sp_seh(tl_ctrl);
        release_sp_seh(cm);
        return ok;
    }

    // Native CSP 5.2.1.0 Timeline state setters (frame, start/end range, FPS, loop, onion skin, enabled, visible, playback)
    bool set_timeline_state_521_seh(const std::wstring& key_lower, const std::wstring& val_raw) const noexcept {
        if (!exe_base_ || !g_sym_table.map_loaded()) return false;
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        const std::wstring lo = actions_dsl::lower_w(actions_dsl::trim_w(val_raw));
        const bool on = (lo == L"true" || lo == L"on" || lo == L"1" || lo == L"yes");

        if (key_lower == L"timeline.frame") {
            double f1 = 1.0;
            if (!actions_dsl::parse_num(lo, f1)) return false;
            internal_setting_state_.store(true, std::memory_order_release);
            const bool ok = timeline_jump_1based_seh(f1);
            internal_setting_state_.store(false, std::memory_order_release);
            return ok;
        }
        if (key_lower == L"timeline.onion_skin") {
            if (set_cmd_toggle_by_ascii_seh(kGuidCsp, "animationenableonionskin", on)) return true;
        }
        if (key_lower == L"timeline.loop_play") {
            if (set_cmd_toggle_by_ascii_seh(kGuidCsp, "animationplaytypeloop", on)) return true;
        }
        if (key_lower == L"timeline.enabled") {
            if (set_cmd_toggle_by_ascii_seh(kGuidCsp, "animationenabletimeline", on)) return true;
        }
        if (key_lower == L"timeline.visible") {
            return set_cmd_toggle_by_ascii_seh(kGuidCsp, "windowshowtimelinepalette", on);
        }
        if (key_lower == L"timeline.temp_loop_active") {
            if (!custom_cbs_.temp_loop_fn) return false;
            const bool cur = custom_cbs_.is_temp_loop_active_fn ? custom_cbs_.is_temp_loop_active_fn() : false;
            if (cur == on) return true;
            return custom_cbs_.temp_loop_fn(on ? 0 : 2, 4);
        }

        double num = 0.0;
        const bool has_num = actions_dsl::parse_num(lo, num);
        int tl_op = 0;
        if (key_lower == L"timeline.start_frame" && has_num)      tl_op = 1;
        else if (key_lower == L"timeline.end_frame" && has_num)   tl_op = 2;
        else if (key_lower == L"timeline.fps" && has_num)         tl_op = 3;
        else if (key_lower == L"timeline.loop_play")              tl_op = 4;
        else if (key_lower == L"timeline.onion_skin")             tl_op = 5;
        else if (key_lower == L"timeline.enabled")                tl_op = 6;
        else if (key_lower == L"timeline.is_playing")             tl_op = 7;
        if (tl_op == 0) return false;
        return invoke_set_timeline_state_pod_seh(tl_op, num, on);
    }

    bool invoke_set_view_zoom_rot_pod_seh(bool is_zoom, double num) const noexcept {
        if (!exe_base_) return false;
        BoostSharedPtr view{ nullptr, nullptr };
        if (!acquire_active_canvas_view_seh(view) || !view.ptr || !view.ctrl) return false;
        internal_setting_state_.store(true, std::memory_order_release);
        bool ok = false;
        __try {
            BoostSharedPtr cp = view;
            sp_addref_seh(cp);
            if (is_zoom) {
                using SetZoomFn = void(__fastcall*)(BoostSharedPtr*, double, int32_t, const int32_t*);
                const double zc = (num < 1.0) ? 1.0 : ((num > 12800.0) ? 12800.0 : num);
                reinterpret_cast<SetZoomFn>(exe_base_ + 0x2AEC5A0ULL)(&cp, zc, 0, nullptr);
                ok = true;
            } else {
                using SetRotFn = void(__fastcall*)(BoostSharedPtr*, double, int32_t);
                reinterpret_cast<SetRotFn>(exe_base_ + 0x2AEA6A0ULL)(&cp, num, 0);
                ok = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        internal_setting_state_.store(false, std::memory_order_release);
        release_sp_seh(view);
        return ok;
    }

    // Native CSP 5.2.1.0 Canvas / View state setters (zoom, rotation, flip H/V, grid, ruler bar, 6 snap modes)
    bool set_view_state_521_seh(const std::wstring& key_lower, const std::wstring& val_raw) const noexcept {
        if (!exe_base_ || !g_sym_table.map_loaded()) return false;
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        const std::wstring lo = actions_dsl::lower_w(actions_dsl::trim_w(val_raw));
        const bool on = (lo == L"true" || lo == L"on" || lo == L"1" || lo == L"yes");

        if (key_lower == L"view.zoom" || key_lower == L"view.rotation") {
            double num = 0.0;
            if (!actions_dsl::parse_num(lo, num)) return false;
            return invoke_set_view_zoom_rot_pod_seh(key_lower == L"view.zoom", num);
        }

        struct ViewToggleMap { const wchar_t* key; const char* ascii; };
        static constexpr ViewToggleMap kViewToggles[] = {
            { L"view.flip_h",             "viewreversehorz" },
            { L"view.flip_v",             "viewreversevert" },
            { L"view.grid",               "viewgrid" },
            { L"view.ruler_bar",          "viewrulerbar" },
            { L"view.snap_ruler",         "viewsnapruler" },
            { L"view.snap_special_ruler", "viewsnapspecialruler" },
            { L"view.snap_grid",          "viewsnapgrid" },
            { L"view.snap_object",        "viewsnapobject" },
            { L"view.snap_control_point", "viewsnapcontrolpoint" },
            { L"view.snap_canvas",        "viewsnapcanvas" },
        };
        for (const auto& vt : kViewToggles) {
            if (key_lower == vt.key) {
                return set_cmd_toggle_by_ascii_seh(kGuidCsp, vt.ascii, on);
            }
        }
        return false;
    }

    // Unified live state reader (supports every layer.*, tool.*, tool.prop.<id>, color.*, canvas.*, timeline.*, view.*)
    std::wstring query_live_state_value_raw(const std::wstring& key_raw) const {
        const std::wstring k = actions_dsl::lower_w(actions_dsl::strip_var_sigil(key_raw));
        if (k.empty()) return L"";
        if (k.rfind(L"tool.prop.", 0) == 0 && k.size() > 10) {
            return read_dynamic_tool_prop_str(k.substr(10));
        }
        actions_dsl::EvalContext tmp_ctx{};
        seed_full_live_context(tmp_ctx, cur_exec_layer_ptr_);
        return tmp_ctx.lookup(k);
    }

    // Unified live state writer (supports "toggle" for every boolean state + color.slot!)
    bool write_live_state_by_key(
        const std::wstring&       key_raw,
        const std::wstring&       val_raw,
        actions_dsl::EvalContext* opt_ctx = nullptr
    ) {
        state_refusal_.clear();
        const std::wstring k  = actions_dsl::lower_w(actions_dsl::strip_var_sigil(key_raw));
        std::wstring val      = actions_dsl::trim_w(val_raw);
        const std::wstring vl = actions_dsl::lower_w(val);
        if (k.empty()) return false;

        // Resolve "toggle" / "invert" / "flip" dynamically against live CSP state!
        if (vl == L"toggle" || vl == L"invert" || vl == L"flip") {
            const std::wstring cur = actions_dsl::lower_w(query_live_state_value_raw(k));
            if (k == L"color.slot") {
                val = (cur == L"main") ? L"Sub" : L"Main";
            } else {
                const bool cur_on = (cur == L"true" || cur == L"1" || cur == L"on" || cur == L"yes");
                val = cur_on ? L"false" : L"true";
            }
        }

        bool ok = false;
        if (k.rfind(L"layer.", 0) == 0) {
            ok = execute_layer_op_official(k.substr(6), val);
            if (ok && opt_ctx) seed_full_live_context(*opt_ctx, nullptr);
        } else if (k == L"tool.name") {
            ok = execute_switch_subtool(L"", val);
            if (ok && opt_ctx) seed_live_tool_and_env_context(*opt_ctx);
        } else if (k == L"tool.uuid") {
            ok = execute_switch_subtool(val, L"");
            if (ok && opt_ctx) seed_live_tool_and_env_context(*opt_ctx);
        } else if (k.rfind(L"tool.", 0) == 0) {
            uint32_t pid = 0;
            ToolHolderKind def_kind = ToolHolderKind::Unknown;
            if (resolve_tool_prop_key(k, pid, def_kind)) {
                ok = is_tool_fx_value(val) ? set_tool_fx(pid, val, state_refusal_) : set_tool_prop_by_id_521_seh(pid, def_kind, val);
                if (ok && opt_ctx) seed_live_tool_and_env_context(*opt_ctx);
            }
        } else if (k.rfind(L"color.", 0) == 0) {
            ok = set_color_state_521_seh(k, val);
            if (ok && opt_ctx) seed_live_tool_and_env_context(*opt_ctx);
        } else if (k.rfind(L"timeline.", 0) == 0) {
            ok = set_timeline_state_521_seh(k, val);
            if (ok && opt_ctx) seed_live_tool_and_env_context(*opt_ctx);
        } else if (k.rfind(L"view.", 0) == 0) {
            ok = set_view_state_521_seh(k, val);
            if (ok && opt_ctx) seed_live_tool_and_env_context(*opt_ctx);
        }
        return ok;
    }

    static std::wstring normalize_menu_label(const std::wstring& s_raw) {
        // Strip Win32/CSP tab-delimited shortcut suffix (e.g. "\tCtrl+Shift+N")
        const size_t tab_pos = s_raw.find(L'\t');
        const std::wstring s = (tab_pos != std::wstring::npos) ? s_raw.substr(0, tab_pos) : s_raw;
        std::wstring out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == L'(' && i + 3 < s.size() && s[i + 1] == L'&' && s[i + 3] == L')') {
                i += 3;
                continue;
            }
            if (s[i] == L'&') continue;
            out.push_back(s[i]);
        }
        out = actions_dsl::trim_w(out);
        while (out.size() >= 3 && out.substr(out.size() - 3) == L"...") {
            out.resize(out.size() - 3);
            out = actions_dsl::trim_w(out);
        }
        if (!out.empty() && out.back() == L'\x2026') {
            out.pop_back();
            out = actions_dsl::trim_w(out);
        }
        // Strip trailing single-letter access key like "(D)" or "(N)"
        if (out.size() >= 3 && out[out.size() - 3] == L'(' && std::iswalnum(out[out.size() - 2]) && out.back() == L')') {
            out.resize(out.size() - 3);
            out = actions_dsl::trim_w(out);
        }
        return actions_dsl::lower_w(actions_dsl::normalize_spaces_w(out));
    }

    static bool read_menu_items_seh(void* menu, const BoostSharedPtr*& beg, const BoostSharedPtr*& end) noexcept {
        beg = end = nullptr;
        if (!menu) return false;
        __try {
            beg = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(menu) + 0x08);
            end = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(menu) + 0x10);
            return (beg && end > beg && (end - beg) <= 1024);
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    uint32_t call_menu_item_evt_seh(void* item) const noexcept {
        if (!item || !fn_menu_item_evt_) return 0;
        __try { return fn_menu_item_evt_(item); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    bool call_menu_item_sub_seh(void* item, BoostSharedPtr& out_sub) const noexcept {
        out_sub = { nullptr, nullptr };
        if (!item || !fn_menu_sub_) return false;
        __try {
            fn_menu_sub_(item, &out_sub);
            return out_sub.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_sub = { nullptr, nullptr };
            return false;
        }
    }

    uint32_t walk_menu_find_cmd_id(void* menu, const std::wstring& want_norm, int depth, uint32_t& partial_evt) const {
        if (!menu || depth > 8) return 0;
        const BoostSharedPtr* beg = nullptr;
        const BoostSharedPtr* end = nullptr;
        if (!read_menu_items_seh(menu, beg, end)) return 0;
        for (const BoostSharedPtr* it = beg; it < end; ++it) {
            if (!it->ptr) continue;
            std::wstring title;
            read_pwstring_safe(reinterpret_cast<const uint8_t*>(it->ptr) + 0x10, title);
            const std::wstring norm = normalize_menu_label(title);
            const uint32_t eid = call_menu_item_evt_seh(it->ptr);
            if (!norm.empty() && eid != 0) {
                if (norm == want_norm) return eid;
                if (partial_evt == 0 && norm.find(want_norm) != std::wstring::npos) partial_evt = eid;
            }
            BoostSharedPtr sub{ nullptr, nullptr };
            if (call_menu_item_sub_seh(it->ptr, sub)) {
                const uint32_t found = walk_menu_find_cmd_id(sub.ptr, want_norm, depth + 1, partial_evt);
                release_sp_seh(sub);
                if (found != 0) return found;
            }
        }
        return 0;
    }

    bool dispatch_evtid_by_ascii(const char* guid, const char* ascii_name) const noexcept {
        if (!fn_evtid_lookup_ || !fn_cmd_dispatch_ || !guid || !ascii_name || !ascii_name[0]) return false;
        internal_dispatching_cmd_.store(true, std::memory_order_release);
        bool ok = false;
        __try {
            const uint32_t eid = fn_evtid_lookup_(guid, ascii_name, 1, 1);
            if (eid != 0) ok = (fn_cmd_dispatch_(eid) != 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        internal_dispatching_cmd_.store(false, std::memory_order_release);
        return ok;
    }

    bool acquire_main_menu_seh(BoostSharedPtr& out_menu) const noexcept {
        out_menu = { nullptr, nullptr };
        if (!fn_menu_get_root_ && !fn_menu_get_) return false;
        __try {
            const auto* ctx_p = g_sym_table.global_ptr<void* const>("PWAppContextPtr");
            if (ctx_p && *ctx_p) {
                const auto* ur_app = *reinterpret_cast<const uint8_t* const*>(*ctx_p);
                if (ur_app) {
                    void* menu_mgr = *reinterpret_cast<void* const*>(ur_app + g_csp_structs.urapp_menu_mgr_ptr);
                    if (menu_mgr) {
                        if (fn_menu_get_root_) fn_menu_get_root_(menu_mgr, &out_menu);
                        if (!out_menu.ptr && fn_menu_get_) fn_menu_get_(menu_mgr, &out_menu, 3);
                    }
                }
            }
            return out_menu.ptr != nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_menu = { nullptr, nullptr };
            return false;
        }
    }

    bool dispatch_evtid_raw_seh(uint32_t eid) const noexcept {
        if (!fn_cmd_dispatch_ || eid == 0) return false;
        internal_dispatching_cmd_.store(true, std::memory_order_release);
        bool ok = false;
        __try {
            ok = (fn_cmd_dispatch_(eid) != 0);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        internal_dispatching_cmd_.store(false, std::memory_order_release);
        return ok;
    }

    bool evt_id_reverse_lookup_pod_seh(uint32_t evt_id, wchar_t* guid_out, size_t guid_cap, wchar_t* name_out, size_t name_cap) const noexcept {
        if (guid_out && guid_cap) guid_out[0] = L'\0';
        if (name_out && name_cap) name_out[0] = L'\0';
        if (!exe_base_ || !g_sym_table.map_loaded() || !fn_evtid_rev_ || !fn_str_def_ || !fn_str_dtor_ || evt_id == 0u) return false;
        __try {
            void* reg = *reinterpret_cast<void* const*>(exe_base_ + 0x5F86CC0ULL);
            if (!reg || reinterpret_cast<uintptr_t>(reg) < 0x10000ULL) return false;
            alignas(16) uint8_t g_str[0x30]{};
            alignas(16) uint8_t n_str[0x30]{};
            fn_str_def_(g_str);
            fn_str_def_(n_str);
            const int32_t rc = fn_evtid_rev_(g_str, n_str, evt_id);
            bool ok = false;
            if (rc != 0) {
                size_t g_len = 0, n_len = 0;
                const bool g_ok = read_pwstring_pod_seh(g_str, guid_out, guid_cap, g_len);
                const bool n_ok = read_pwstring_pod_seh(n_str, name_out, name_cap, n_len);
                ok = (g_ok && n_ok && n_len > 0);
            }
            fn_str_dtor_(n_str);
            fn_str_dtor_(g_str);
            return ok;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    bool find_menu_title_by_evt_seh(uint32_t evt_id, wchar_t* title_out, size_t cap) const noexcept {
        if (title_out && cap) title_out[0] = L'\0';
        if (!fn_menu_find_evt_ || evt_id == 0u) return false;
        BoostSharedPtr root{ nullptr, nullptr };
        if (!acquire_main_menu_seh(root) || !root.ptr) return false;
        BoostSharedPtr item{ nullptr, nullptr };
        bool ok = false;
        __try {
            fn_menu_find_evt_(root.ptr, &item, evt_id);
            if (item.ptr) {
                size_t t_len = 0;
                ok = read_pwstring_pod_seh(reinterpret_cast<const uint8_t*>(item.ptr) + 0x10, title_out, cap, t_len) && t_len > 0;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        release_sp_seh(item);
        release_sp_seh(root);
        return ok;
    }

    // CSP's own list of about 900 commands with their titles, also those outside the menu bar (it fills Shortcut Settings
    // and the command bar): std::map<event id, info> at *(exe + 0x5E53788), built at start-up by 0x1119940.
    // Node: +0x00 left, +0x08 parent, +0x10 right, +0x19 nil, +0x20 event id, +0x38 PWString* title (0x1118980).
    bool find_command_title_seh(uint32_t evt_id, wchar_t* title_out, size_t cap) const noexcept {
        if (title_out && cap) title_out[0] = L'\0';
        if (!exe_base_ || !g_sym_table.map_loaded() || evt_id == 0u) return false;
        __try {
            const auto* obj = *reinterpret_cast<const uint8_t* const*>(exe_base_ + 0x5E53788ULL);
            if (!obj || reinterpret_cast<uintptr_t>(obj) < 0x10000ULL) return false;
            const auto* head = *reinterpret_cast<const uint8_t* const*>(obj);
            if (!head || reinterpret_cast<uintptr_t>(head) < 0x10000ULL) return false;
            const uint8_t* cur = *reinterpret_cast<const uint8_t* const*>(head + 0x08);
            for (int guard = 0; guard < 64 && cur && reinterpret_cast<uintptr_t>(cur) >= 0x10000ULL && cur[0x19] == 0; ++guard) {
                const uint32_t key = *reinterpret_cast<const uint32_t*>(cur + 0x20);
                if (key == evt_id) {
                    const auto* str = *reinterpret_cast<const uint8_t* const*>(cur + 0x38);
                    size_t len = 0;
                    return str && read_pwstring_pod_seh(str, title_out, cap, len) && len > 0;
                }
                cur = *reinterpret_cast<const uint8_t* const*>(cur + (evt_id < key ? 0x00 : 0x10));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return false;
    }

    // The title Shortcut Settings shows: void*(PWString* out, event id) at 0xF93680. It constructs `out` in every case and
    // leaves it empty until CSP has built that list (*(exe + 0x5E48E80)).
    bool find_shortcut_title_seh(uint32_t evt_id, wchar_t* title_out, size_t cap) const noexcept {
        if (title_out && cap) title_out[0] = L'\0';
        if (!exe_base_ || !g_sym_table.map_loaded() || !fn_str_dtor_ || evt_id == 0u) return false;
        __try {
            if (!*reinterpret_cast<void* const*>(exe_base_ + 0x5E48E80ULL)) return false;
            alignas(16) uint8_t str[0x30]{};
            reinterpret_cast<void*(__fastcall*)(void*, uint32_t)>(exe_base_ + 0xF93680ULL)(str, evt_id);
            size_t len = 0;
            const bool ok = read_pwstring_pod_seh(str, title_out, cap, len) && len > 0;
            fn_str_dtor_(str);
            return ok;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    }

    static std::wstring clean_menu_display_title(const std::wstring& raw) {
        const size_t tab_pos = raw.find(L'\t');
        const std::wstring s = (tab_pos != std::wstring::npos) ? raw.substr(0, tab_pos) : raw;
        std::wstring out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == L'(' && i + 3 < s.size() && s[i + 1] == L'&' && s[i + 3] == L')') { i += 3; continue; }
            if (s[i] == L'&') continue;
            out.push_back(s[i]);
        }
        out = actions_dsl::trim_w(out);
        if (out.size() >= 3 && out[out.size() - 3] == L'(' && std::iswalnum(out[out.size() - 2]) && out.back() == L')') {
            out.resize(out.size() - 3);
            out = actions_dsl::trim_w(out);
        }
        return actions_dsl::normalize_spaces_w(out);
    }

    // "Title [exact command]". Titles alone are not enough to play a step back: "Flip Horizontal" is a layer, a canvas and a
    // view command.
    static std::wstring make_replay_spec(const ResolvedEvtInfo& info, const std::string& ascii) {
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        static constexpr const char* kGuidPw  = "E79C2AC5-BC3F-4838-9E87-F49B629F84B5";
        std::wstring tag;
        if (_stricmp(info.guid.c_str(), kGuidCsp) == 0)      tag = L"csp:";
        else if (_stricmp(info.guid.c_str(), kGuidPw) == 0)  tag = L"pw:";
        else                                                 tag = std::wstring(info.guid.begin(), info.guid.end()) + L":";
        tag.append(ascii.begin(), ascii.end());
        return info.menu_title.empty() ? tag : (info.menu_title + L" [" + tag + L"]");
    }

    bool resolve_evt_id_cached(uint32_t evt_id, ResolvedEvtInfo& out) const {
        if (evt_id == 0u) return false;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            auto it = evt_rev_cache_.find(evt_id);
            if (it != evt_rev_cache_.end()) {
                out = it->second;
                return !out.ascii_lower.empty();
            }
        }
        wchar_t gbuf[96]{};
        wchar_t nbuf[160]{};
        if (!evt_id_reverse_lookup_pod_seh(evt_id, gbuf, 96, nbuf, 160)) return false;

        ResolvedEvtInfo info{};
        std::string ascii; // as CSP spells it: 441 of its names have capitals
        for (size_t i = 0; gbuf[i]; ++i) info.guid.push_back(static_cast<char>(gbuf[i] & 0x7F));
        for (size_t i = 0; nbuf[i]; ++i) {
            char c = static_cast<char>(nbuf[i] & 0x7F);
            ascii.push_back(c);
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            info.ascii_lower.push_back(c);
        }

        wchar_t tbuf[192]{};
        if (find_menu_title_by_evt_seh(evt_id, tbuf, 192) || find_command_title_seh(evt_id, tbuf, 192) ||
            find_shortcut_title_seh(evt_id, tbuf, 192)) {
            info.menu_title = clean_menu_display_title(tbuf);
        }
        info.replay_spec = make_replay_spec(info, ascii);

        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (evt_rev_cache_.size() > 1024) evt_rev_cache_.clear();
            evt_rev_cache_[evt_id] = info;
        }
        out = std::move(info);
        return true;
    }

    struct RecorderLiveStateSnap {
        bool           valid            = false;
        LayerUuidKey   layer_uuid{};
        std::wstring   layer_name;
        uint32_t       layer_toggles    = 0;
        int32_t        layer_blend      = 0;
        int32_t        layer_opacity    = 100;
        LayerColorTag  layer_color_tag  = LayerColorTag::None;
        uint32_t       layer_tag_rgb    = 0u;      // 0xRRGGBB
        LayerExprColor layer_expr_color = LayerExprColor::Color;
        bool           layer_visible    = true;
        bool           layer_mask_en    = false;
        bool           layer_mask_lnk   = false;
        bool           layer_show_mask  = false;
        bool           layer_edit_mask  = false;
        bool           has_color        = false;
        int32_t        color_slot       = 0;
        uint8_t        main_r           = 0, main_g = 0, main_b = 0;
        uint8_t        sub_r            = 0, sub_g  = 0, sub_b  = 0;
        int32_t        tl_frame_1b      = 1;
        int32_t        tl_start_1b      = 1;
        int32_t        tl_end_1b        = 24;
        double         tl_fps           = 24.0;
        bool           tl_loop_play     = false;
        bool           tl_onion_skin    = false;
        bool           tl_enabled       = false;
        bool           tl_visible       = false;
        bool           has_view         = false;
        bool           view_flip_h      = false;
        bool           view_flip_v      = false;
        bool           view_grid        = false;
        bool           view_ruler_bar   = false;
        bool           view_snap_ruler  = false;
        bool           view_snap_spec   = false;
        bool           view_snap_grid   = false;
        bool           view_snap_obj    = false;
        bool           view_snap_ctrl   = false;
        bool           view_snap_canvas = false;
    };

    void read_recorder_state_snap(RecorderLiveStateSnap& out) const {
        out = {};
        if (rec_test_) {
            out.layer_uuid.lo = rec_test_->layer;
            out.layer_uuid.hi = 1ULL;
            out.layer_name    = rec_test_->layer_name;
            out.layer_blend   = rec_test_->layer_blend;
            out.layer_opacity = rec_test_->layer_opacity;
            out.layer_visible = rec_test_->layer_visible;
            out.has_color     = true;
            out.main_r = rec_test_->main_r; out.main_g = rec_test_->main_g; out.main_b = rec_test_->main_b;
            out.valid = true;
            return;
        }
        BoostSharedPtr lsp{};
        LayerSnapshot lsnap{};
        std::wstring lpname;
        if (query_live_active_layer_sp(lsp, lsnap, lpname) && lsp.ptr) {
            LayerExtraStatesPod ex{};
            if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(lsp.ptr), lsnap, &lpname, &ex) && lsnap.uuid.valid()) {
                out.layer_uuid       = lsnap.uuid;
                out.layer_name       = lsnap.name;
                out.layer_toggles    = lsnap.toggle_flags;
                out.layer_blend      = lsnap.blend_mode;
                out.layer_opacity    = ex.opacity_pct;
                out.layer_color_tag  = lsnap.color_tag;
                out.layer_tag_rgb    = lsnap.color_tag_rgb;
                out.layer_expr_color = lsnap.expr_color;
                out.layer_visible    = ex.visible;
                out.layer_mask_en    = ex.mask_enabled;
                out.layer_mask_lnk   = ex.mask_linked;
                out.layer_show_mask  = ex.show_mask_area;
                out.layer_edit_mask  = ex.editing_mask;
            }
        }
        LiveEnvPod env{};
        read_live_env_pod_seh(env);
        out.has_color        = env.has_color;
        out.color_slot       = env.color_slot;
        out.main_r           = env.main_r; out.main_g = env.main_g; out.main_b = env.main_b;
        out.sub_r            = env.sub_r;  out.sub_g  = env.sub_g;  out.sub_b  = env.sub_b;
        out.tl_frame_1b      = env.tl_frame_1b;
        out.tl_start_1b      = env.tl_start_1b;
        out.tl_end_1b        = env.tl_end_1b;
        out.tl_fps           = env.tl_fps;
        out.tl_loop_play     = env.tl_loop_play;
        out.tl_onion_skin    = env.tl_onion_skin;
        out.tl_enabled       = env.tl_enabled;
        out.tl_visible       = env.tl_visible;
        out.has_view         = env.has_view;
        out.view_flip_h      = env.view_flip_h;
        out.view_flip_v      = env.view_flip_v;
        out.view_grid        = env.view_grid;
        out.view_ruler_bar   = env.view_ruler_bar;
        out.view_snap_ruler  = env.view_snap_ruler;
        out.view_snap_spec   = env.view_snap_special;
        out.view_snap_grid   = env.view_snap_grid;
        out.view_snap_obj    = env.view_snap_object;
        out.view_snap_ctrl   = env.view_snap_ctrlpt;
        out.view_snap_canvas = env.view_snap_canvas;
        out.valid            = true;
    }

    void capture_recorder_baseline() {
        if (!rec_ready()) return;
        RecorderLiveStateSnap snap{};
        read_recorder_state_snap(snap);
        std::lock_guard<std::mutex> lk(mtx_);
        rec_baseline_ = std::move(snap);
    }

    // Layer, colour, timeline and view changes made in palettes reach no hook with their value: compare with the last look.
    // Returns the steps that were added or changed.
    std::vector<size_t> rec_poll_changes() {
        std::vector<size_t> touched;
        if (!rec_ready() || rec_scope_.depth > 0) return touched;
        if (in_action_exec_.load(std::memory_order_relaxed) > 0) return touched;
        if (internal_setting_state_.load(std::memory_order_acquire)) return touched;
        if (internal_selecting_layer_.load(std::memory_order_acquire)) return touched;
        if (internal_dispatching_cmd_.load(std::memory_order_acquire)) return touched;

        RecorderLiveStateSnap cur{};
        read_recorder_state_snap(cur);
        if (!cur.valid) return touched;

        const uint64_t now = GetTickCount64();
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (!recorder_.active || recorder_.paused) return touched;
            if (!rec_baseline_.valid) {
                rec_baseline_ = std::move(cur);
                return touched;
            }
            const auto& prev = rec_baseline_;
            auto emit = [&](const wchar_t* key, const std::wstring& val) {
                const size_t idx = recorder_.record_state_set(key, val, now);
                if (std::find(touched.begin(), touched.end(), idx) == touched.end()) touched.push_back(idx);
            };
            auto bstr = [](bool b) -> std::wstring { return b ? L"true" : L"false"; };

            // 1) Layer property / mask / rename edits (only when staying on the SAME layer UUID!)
            if (cur.layer_uuid.valid() && prev.layer_uuid.valid() && cur.layer_uuid == prev.layer_uuid) {
                if (cur.layer_name != prev.layer_name && !cur.layer_name.empty()) emit(L"layer.name", rec_quoted(cur.layer_name));
                if (cur.layer_visible != prev.layer_visible)     emit(L"layer.visible", bstr(cur.layer_visible));
                if (cur.layer_opacity != prev.layer_opacity)     emit(L"layer.opacity", std::to_wstring(cur.layer_opacity));
                if (cur.layer_blend != prev.layer_blend)         emit(L"layer.blend", rec_blend_value(cur.layer_blend));
                if (cur.layer_color_tag != prev.layer_color_tag ||
                    (cur.layer_color_tag == LayerColorTag::Custom && cur.layer_tag_rgb != prev.layer_tag_rgb)) {
                    wchar_t hex[16]{};
                    std::swprintf(hex, 16, L"#%06X", cur.layer_tag_rgb & 0xFFFFFFu);
                    emit(L"layer.color_tag", cur.layer_color_tag == LayerColorTag::Custom ? hex : color_tag_label(cur.layer_color_tag));
                }
                if (cur.layer_expr_color != prev.layer_expr_color) emit(L"layer.expr_color", expr_color_label(cur.layer_expr_color));
                const uint32_t tdiff = cur.layer_toggles ^ prev.layer_toggles;
                if (tdiff & kToggleLockLayer)        emit(L"layer.locked",      bstr((cur.layer_toggles & kToggleLockLayer) != 0));
                if (tdiff & kToggleLockTransparent)  emit(L"layer.lock_alpha",  bstr((cur.layer_toggles & kToggleLockTransparent) != 0));
                if (tdiff & kToggleClipped)          emit(L"layer.clipped",     bstr((cur.layer_toggles & kToggleClipped) != 0));
                if (tdiff & kToggleReference)        emit(L"layer.reference",   bstr((cur.layer_toggles & kToggleReference) != 0));
                if (tdiff & kToggleDraft)            emit(L"layer.draft",       bstr((cur.layer_toggles & kToggleDraft) != 0));
                if (tdiff & kToggleLayerColorEffect) emit(L"layer.layer_color", bstr((cur.layer_toggles & kToggleLayerColorEffect) != 0));
                if (cur.layer_mask_en   != prev.layer_mask_en)   emit(L"layer.mask_enabled",   bstr(cur.layer_mask_en));
                if (cur.layer_mask_lnk  != prev.layer_mask_lnk)  emit(L"layer.mask_linked",    bstr(cur.layer_mask_lnk));
                if (cur.layer_show_mask != prev.layer_show_mask) emit(L"layer.show_mask_area", bstr(cur.layer_show_mask));
                if (cur.layer_edit_mask != prev.layer_edit_mask) emit(L"layer.editing_mask",   bstr(cur.layer_edit_mask));
            }

            // 2) Active Color Slot / Main RGB / Sub RGB edits
            if (cur.has_color && prev.has_color) {
                if (cur.color_slot != prev.color_slot) {
                    emit(L"color.slot", (cur.color_slot == -1) ? L"Transparent" : ((cur.color_slot == 1) ? L"Sub" : L"Main"));
                }
                if (cur.main_r != prev.main_r || cur.main_g != prev.main_g || cur.main_b != prev.main_b) {
                    wchar_t hex[16]{};
                    std::swprintf(hex, 16, L"#%02X%02X%02X", cur.main_r, cur.main_g, cur.main_b);
                    emit(L"color.main_hex", hex);
                }
                if (cur.sub_r != prev.sub_r || cur.sub_g != prev.sub_g || cur.sub_b != prev.sub_b) {
                    wchar_t hex[16]{};
                    std::swprintf(hex, 16, L"#%02X%02X%02X", cur.sub_r, cur.sub_g, cur.sub_b);
                    emit(L"color.sub_hex", hex);
                }
            }

            // 3) Timeline range / FPS / toggles (direct UI edits that bypass Cmd::Inner!)
            if (cur.tl_start_1b != prev.tl_start_1b) emit(L"timeline.start_frame", std::to_wstring(cur.tl_start_1b));
            if (cur.tl_end_1b   != prev.tl_end_1b)   emit(L"timeline.end_frame",   std::to_wstring(cur.tl_end_1b));
            if (std::fabs(cur.tl_fps - prev.tl_fps) > 0.001) emit(L"timeline.fps", actions_dsl::format_num(cur.tl_fps));
            if (cur.tl_loop_play  != prev.tl_loop_play)  emit(L"timeline.loop_play",  bstr(cur.tl_loop_play));
            if (cur.tl_onion_skin != prev.tl_onion_skin) emit(L"timeline.onion_skin", bstr(cur.tl_onion_skin));
            if (cur.tl_enabled    != prev.tl_enabled)    emit(L"timeline.enabled",    bstr(cur.tl_enabled));
            if (cur.tl_visible    != prev.tl_visible)    emit(L"timeline.visible",    bstr(cur.tl_visible));

            // 4) Canvas / View toggles (flips, grid, ruler bar, snaps — camera zoom/rotation pan noise excluded!)
            if (cur.has_view && prev.has_view) {
                if (cur.view_flip_h      != prev.view_flip_h)      emit(L"view.flip_h",             bstr(cur.view_flip_h));
                if (cur.view_flip_v      != prev.view_flip_v)      emit(L"view.flip_v",             bstr(cur.view_flip_v));
                if (cur.view_grid        != prev.view_grid)        emit(L"view.grid",               bstr(cur.view_grid));
                if (cur.view_ruler_bar   != prev.view_ruler_bar)   emit(L"view.ruler_bar",          bstr(cur.view_ruler_bar));
                if (cur.view_snap_ruler  != prev.view_snap_ruler)  emit(L"view.snap_ruler",         bstr(cur.view_snap_ruler));
                if (cur.view_snap_spec   != prev.view_snap_spec)   emit(L"view.snap_special_ruler", bstr(cur.view_snap_spec));
                if (cur.view_snap_grid   != prev.view_snap_grid)   emit(L"view.snap_grid",          bstr(cur.view_snap_grid));
                if (cur.view_snap_obj    != prev.view_snap_obj)    emit(L"view.snap_object",        bstr(cur.view_snap_obj));
                if (cur.view_snap_ctrl   != prev.view_snap_ctrl)   emit(L"view.snap_control_point", bstr(cur.view_snap_ctrl));
                if (cur.view_snap_canvas != prev.view_snap_canvas) emit(L"view.snap_canvas",        bstr(cur.view_snap_canvas));
            }
            rec_baseline_ = std::move(cur);
        }
        for (const size_t idx : touched) rec_note_step(idx);
        return touched;
    }

    // Real native CSP menu command execution (exact [evt_spec] + built-in verified event IDs + full Root Menu walker + raw event ID!)
    bool execute_csp_menu_command(const std::wstring& cmd_raw) const {
        if (!fn_cmd_dispatch_) return false;
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        static constexpr const char* kGuidPw  = "E79C2AC5-BC3F-4838-9E87-F49B629F84B5";

        // 0) Exact recorded event-spec suffix "Display Title [evt_spec]" or direct "pw:cmd" / "GUID:cmd"!
        auto try_dispatch_spec = [&](const std::wstring& spec_w) -> bool {
            const std::wstring sp = actions_dsl::trim_w(spec_w);
            if (sp.empty() || sp.size() > 160) return false;
            std::string asc;
            asc.reserve(sp.size());
            for (wchar_t wc : sp) {
                if (wc < 32 || wc > 126) return false;
                asc.push_back(static_cast<char>(wc));
            }
            const size_t colon = asc.find(':');
            if (colon != std::string::npos) {
                std::string g = asc.substr(0, colon);
                std::string n = asc.substr(colon + 1);
                if (n.empty()) return false;
                const char* guid_ptr = g.c_str();
                if (_stricmp(g.c_str(), "pw") == 0) guid_ptr = kGuidPw;
                else if (_stricmp(g.c_str(), "csp") == 0) guid_ptr = kGuidCsp;
                return dispatch_evtid_by_ascii(guid_ptr, n.c_str());
            }
            if (dispatch_evtid_by_ascii(kGuidCsp, asc.c_str())) return true;
            if (dispatch_evtid_by_ascii(kGuidPw,  asc.c_str())) return true;
            return false;
        };
        const std::wstring trimmed_cmd = actions_dsl::trim_w(cmd_raw);
        if (trimmed_cmd.size() >= 4 && trimmed_cmd.back() == L']') {
            const size_t lb = trimmed_cmd.rfind(L'[');
            if (lb != std::wstring::npos && lb + 1 < trimmed_cmd.size() - 1) {
                if (try_dispatch_spec(trimmed_cmd.substr(lb + 1, trimmed_cmd.size() - lb - 2))) return true;
            }
        }
        if (trimmed_cmd.find(L':') != std::wstring::npos && trimmed_cmd.find(L' ') == std::wstring::npos) {
            if (try_dispatch_spec(trimmed_cmd)) return true;
        }

        const std::wstring norm = normalize_menu_label(cmd_raw);
        if (norm.empty()) return false;

        // 1) Fast verified lookup table for common CSP commands (picks dialog-free variants automatically!)
        struct CmdMap { const wchar_t* label; const char* guid; const char* evt; };
        static constexpr CmdMap kMap[] = {
            { L"new raster layer",         kGuidCsp, "layernew" },
            { L"new layer",                kGuidCsp, "layernew" },
            { L"new vector layer",         kGuidCsp, "layervectornewnodialog" },
            { L"new layer folder",         kGuidCsp, "layerfoldernew" },
            { L"new folder",               kGuidCsp, "layerfoldernew" },
            { L"create folder and insert layer", kGuidCsp, "layerfoldernewandinsert" },
            { L"duplicate layer",          kGuidCsp, "layercopy" },
            { L"delete layer",             kGuidCsp, "layerdelete" },
            { L"merge with layer below",   kGuidCsp, "layermergelowerlayer" },
            { L"merge down",               kGuidCsp, "layermergelowerlayer" },
            { L"merge selected layers",    kGuidCsp, "layermergeselectedlayer" },
            { L"merge visible",            kGuidCsp, "layermergevisiblelayer" },
            { L"flatten image",            kGuidCsp, "layermergealllayer" },
            { L"rasterize",                kGuidCsp, "layerrasterize" },
            { L"clear",                    kGuidPw,  "clear" },
            { L"delete",                   kGuidPw,  "clear" },
            { L"clear outside selection",  kGuidCsp, "editclearoutofselectarea" },
            { L"fill",                     kGuidCsp, "editpaint" },
            { L"deselect",                 kGuidCsp, "selectdeselect" },
            { L"invert selected area",     kGuidCsp, "selectinvert" },
            { L"invert selection",         kGuidCsp, "selectinvert" },
            { L"select all",               kGuidPw,  "selectall" },
            { L"undo",                     kGuidPw,  "undo" },
            { L"redo",                     kGuidPw,  "redo" },
            { L"cut",                      kGuidPw,  "cut" },
            { L"copy",                     kGuidPw,  "copy" },
            { L"paste",                    kGuidPw,  "paste" },
            { L"flip horizontal",          kGuidCsp, "pagereversecanvashorizontal" },
            { L"flip vertical",            kGuidCsp, "pagereversecanvasvertical" },
            { L"flip canvas horizontal",   kGuidCsp, "pagereversecanvashorizontal" },
            { L"flip canvas vertical",     kGuidCsp, "pagereversecanvasvertical" },
            { L"flip layer horizontal",    kGuidCsp, "transformreversehorz" },
            { L"flip layer vertical",      kGuidCsp, "transformreversevert" },
            { L"flip view horizontal",     kGuidCsp, "viewreversehorz" },
            { L"flip view vertical",       kGuidCsp, "viewreversevert" },
            { L"play/stop",                kGuidCsp, "animationplaystop" },
            { L"play",                     kGuidCsp, "animationplaystop" },
            { L"next frame",               kGuidCsp, "animationmovetonextframe" },
            { L"previous frame",           kGuidCsp, "animationmovetopreviousframe" },
            { L"next cel",                 kGuidCsp, "animationselectnextanimationcel" },
            { L"previous cel",             kGuidCsp, "animationselectpreviousanimationcel" },
            { L"go to start frame",        kGuidCsp, "animationmovetostartframe" },
            { L"go to end frame",          kGuidCsp, "animationmovetoendframe" },
        };
        for (const auto& e : kMap) {
            if (norm == e.label) {
                return dispatch_evtid_by_ascii(e.guid, e.evt);
            }
        }

        // 2) Live Main Menu Bar walk (URApp + 0xC08 -> PWMenuMgr::GetMenu(..., 3)) -> finds ANY menu item by title!
        if (fn_menu_get_ && fn_menu_item_evt_) {
            BoostSharedPtr main_menu{ nullptr, nullptr };
            if (acquire_main_menu_seh(main_menu) && main_menu.ptr) {
                uint32_t partial_eid = 0;
                uint32_t exact_eid   = walk_menu_find_cmd_id(main_menu.ptr, norm, 0, partial_eid);
                release_sp_seh(main_menu);
                const uint32_t chosen = exact_eid ? exact_eid : partial_eid;
                if (chosen != 0) {
                    return dispatch_evtid_raw_seh(chosen);
                }
            }
        }

        // 3) Raw ASCII event-ID string fallback (e.g. "layernew", "selectdeselect", "undo")
        bool is_ascii_id = !norm.empty() && norm.size() < 96;
        char ascii[100]{};
        for (size_t i = 0; i < norm.size() && is_ascii_id; ++i) {
            const wchar_t c = norm[i];
            if ((c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'_' || c == L'-') {
                ascii[i] = static_cast<char>(c);
            } else {
                is_ascii_id = false;
            }
        }
        if (is_ascii_id) {
            if (dispatch_evtid_by_ascii(kGuidCsp, ascii)) return true;
            if (dispatch_evtid_by_ascii(kGuidPw,  ascii)) return true;
        }
        return false;
    }

    bool timeline_jump_1based_seh(double f1) const noexcept {
        if (!fn_get_tl_ctrl_ || !fn_tl_set_frame_) return false;
        BoostSharedPtr cm{ nullptr, nullptr };
        if (!acquire_active_cm_seh(cm) || !cm.ptr) return false;
        BoostSharedPtr tl_ctrl{ nullptr, nullptr };
        bool ok = false;
        __try {
            fn_get_tl_ctrl_(cm.ptr, &tl_ctrl);
            if (tl_ctrl.ptr) {
                const double f0 = (f1 > 0.0) ? (f1 - 1.0) : 0.0;
                fn_tl_set_frame_(tl_ctrl.ptr, f0);
                ok = true;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        release_sp_seh(tl_ctrl);
        release_sp_seh(cm);
        return ok;
    }

    // Real Timeline navigation with FULL Canvas + Timeline UI redraw (PWTimeLineController::SetCurrentFrame @ 0x2BBD1F0)
    bool execute_timeline_op(const std::wstring& op_raw, const std::wstring& arg_raw) const {
        const std::wstring op = actions_dsl::lower_w(actions_dsl::trim_w(op_raw));
        static constexpr const char* kGuidCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
        if (op == L"next" || op == L"next_frame")     return dispatch_evtid_by_ascii(kGuidCsp, "animationmovetonextframe");
        if (op == L"prev" || op == L"prev_frame")     return dispatch_evtid_by_ascii(kGuidCsp, "animationmovetopreviousframe");
        if (op == L"play" || op == L"play_toggle" || op == L"stop") return dispatch_evtid_by_ascii(kGuidCsp, "animationplaystop");
        if (op == L"next_cel")                        return dispatch_evtid_by_ascii(kGuidCsp, "animationselectnextanimationcel");
        if (op == L"prev_cel")                        return dispatch_evtid_by_ascii(kGuidCsp, "animationselectpreviousanimationcel");
        if (op == L"start" || op == L"first")         return dispatch_evtid_by_ascii(kGuidCsp, "animationmovetostartframe");
        if (op == L"end"   || op == L"last")          return dispatch_evtid_by_ascii(kGuidCsp, "animationmovetoendframe");
        if (op == L"jump"  || op == L"goto" || op == L"set") {
            double f1 = 1.0;
            if (!actions_dsl::parse_num(arg_raw, f1)) return false;
            return timeline_jump_1based_seh(f1);
        }
        return false;
    }

    bool read_auto_action_sets_seh(uint8_t*& out_beg, uint8_t*& out_end) const noexcept {
        out_beg = out_end = nullptr;
        if (!exe_base_) return false;
        __try {
            uint8_t* mgr = *reinterpret_cast<uint8_t* const*>(exe_base_ + 0x5FF1A88ULL);
            if (!mgr || reinterpret_cast<uintptr_t>(mgr) < 0x10000ULL) return false;
            if ((*reinterpret_cast<const int32_t*>(mgr + 0x88) & 2) != 0) return false; // already playing!
            out_beg = *reinterpret_cast<uint8_t* const*>(mgr + 0x158);
            out_end = *reinterpret_cast<uint8_t* const*>(mgr + 0x160);
            return out_beg && out_end > out_beg;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            out_beg = out_end = nullptr;
            return false;
        }
    }

    int32_t get_auto_action_count_seh(void* set_obj) const noexcept {
        if (!fn_act_set_cnt_ || !set_obj) return 0;
        __try { return fn_act_set_cnt_(set_obj); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    const uint8_t* get_auto_action_at_seh(void* set_obj, int32_t idx) const noexcept {
        if (!fn_act_set_at_ || !set_obj) return nullptr;
        __try {
            const BoostSharedPtr* sp = fn_act_set_at_(set_obj, idx);
            return (sp && sp->ptr) ? reinterpret_cast<const uint8_t*>(sp->ptr) : nullptr;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    bool read_auto_action_names(int32_t set_idx, int32_t act_idx, std::wstring& set_name, std::wstring& act_name) const {
        uint8_t* beg = nullptr;
        uint8_t* end = nullptr;
        if (!read_auto_action_sets_seh(beg, end)) return false;
        const int32_t set_cnt = static_cast<int32_t>((end - beg) / 0x128);
        if (set_idx < 0 || set_idx >= set_cnt || set_cnt > 512 || act_idx < 0) return false;
        uint8_t* set_obj = beg + static_cast<ptrdiff_t>(set_idx) * 0x128 + 0x38;
        if (act_idx >= get_auto_action_count_seh(set_obj)) return false;
        const uint8_t* act = get_auto_action_at_seh(set_obj, act_idx);
        if (!act) return false;
        read_pwstring_safe(set_obj + 0x30, set_name);
        read_pwstring_safe(act + 0x30, act_name);
        return !act_name.empty();
    }

    bool run_auto_action_idx_seh(int32_t run_s, int32_t run_a) const noexcept {
        if (!fn_run_auto_act_ || run_s < 0 || run_a < 0) return false;
        __try {
            const uint64_t packed = (0xFFFFFFFFULL << 32) | static_cast<uint32_t>(run_a);
            fn_run_auto_act_(run_s, packed, 0);
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // Real stock CSP Auto Action playback via g_auto_action_mgr (0x5FF1A88) & AutoActionMgr::RunAutoAction (0x2BE7300)
    bool execute_csp_auto_action(const std::wstring& set_raw, const std::wstring& act_raw) const {
        if (!exe_base_ || !fn_act_set_cnt_ || !fn_act_set_at_ || !fn_run_auto_act_) return false;
        const std::wstring want_set = actions_dsl::lower_w(actions_dsl::trim_w(set_raw));
        const std::wstring want_act = actions_dsl::lower_w(actions_dsl::trim_w(act_raw));
        if (want_act.empty()) return false;

        int32_t match_set = -1, match_act = -1;
        int32_t part_set  = -1, part_act  = -1;

        uint8_t* beg = nullptr;
        uint8_t* end = nullptr;
        if (!read_auto_action_sets_seh(beg, end)) return false;

        const int32_t set_cnt = static_cast<int32_t>((end - beg) / 0x128);
        if (set_cnt <= 0 || set_cnt > 512) return false;

        for (int32_t si = 0; si < set_cnt && match_set < 0; ++si) {
            uint8_t* set_obj = beg + static_cast<ptrdiff_t>(si) * 0x128 + 0x38;
            std::wstring sname;
            read_pwstring_safe(set_obj + 0x30, sname);
            const std::wstring sl = actions_dsl::lower_w(actions_dsl::trim_w(sname));
            const bool set_ok = want_set.empty() || sl == want_set || sl.find(want_set) != std::wstring::npos;
            if (!set_ok) continue;

            const int32_t acnt = get_auto_action_count_seh(set_obj);
            for (int32_t ai = 0; ai < acnt && ai < 2048; ++ai) {
                const uint8_t* act_ptr = get_auto_action_at_seh(set_obj, ai);
                if (!act_ptr) continue;
                std::wstring aname;
                read_pwstring_safe(act_ptr + 0x30, aname);
                const std::wstring al = actions_dsl::lower_w(actions_dsl::trim_w(aname));
                if (al == want_act && (want_set.empty() || sl == want_set)) {
                    match_set = si;
                    match_act = ai;
                    break;
                }
                if (part_set < 0 && (al == want_act || al.find(want_act) != std::wstring::npos)) {
                    part_set = si;
                    part_act = ai;
                }
            }
        }
        const int32_t run_s = (match_set >= 0) ? match_set : part_set;
        const int32_t run_a = (match_act >= 0) ? match_act : part_act;
        return run_auto_action_idx_seh(run_s, run_a);
    }

    static size_t find_block_body_end(const std::vector<ActionBlock>& blocks, size_t start_idx, size_t limit) noexcept {
        const int base_indent = blocks[start_idx].indent;
        size_t j = actions_dsl::is_cond_header_kind(blocks[start_idx].kind)
            ? actions_dsl::find_cond_chain_end(blocks, start_idx, limit)
            : (start_idx + 1);
        while (j < limit && blocks[j].indent > base_indent) ++j;
        return j;
    }

    static bool eval_compound_cond_dry(
        const std::vector<ActionBlock>& blocks,
        size_t                          start_idx,
        size_t                          cond_end,
        const actions_dsl::EvalContext& ctx
    ) {
        const auto& b0 = blocks[start_idx];
        bool acc = actions_dsl::eval_condition(b0.lhs, b0.op, b0.rhs, ctx, b0.exact_case);
        for (size_t cj = start_idx + 1; cj < cond_end; ++cj) {
            const auto& cb = blocks[cj];
            const bool cv = actions_dsl::eval_condition(cb.lhs, cb.op, cb.rhs, ctx, cb.exact_case);
            acc = actions_dsl::combine_bool_op(cb.kind, acc, cv);
        }
        return acc;
    }

    bool eval_compound_cond_live(
        const std::vector<ActionBlock>& blocks,
        size_t                          start_idx,
        size_t                          cond_end,
        actions_dsl::EvalContext&       ctx
    ) const {
        const auto& b0 = blocks[start_idx];
        bool acc = eval_condition_live(b0.lhs, b0.op, b0.rhs, ctx, b0.exact_case);
        for (size_t cj = start_idx + 1; cj < cond_end; ++cj) {
            const auto& cb = blocks[cj];
            const bool cv = eval_condition_live(cb.lhs, cb.op, cb.rhs, ctx, cb.exact_case);
            acc = actions_dsl::combine_bool_op(cb.kind, acc, cv);
        }
        return acc;
    }

    static void parse_find_layer_opts(const std::wstring& rhs, std::wstring& scope, std::wstring& pick, std::wstring& missing) {
        scope   = L"folder";
        pick    = L"closest";
        missing = L"skip";
        const size_t p1 = rhs.find(L'|');
        if (p1 == std::wstring::npos) { if (!rhs.empty()) scope = rhs; return; }
        scope = rhs.substr(0, p1);
        const size_t p2 = rhs.find(L'|', p1 + 1);
        if (p2 == std::wstring::npos) { pick = rhs.substr(p1 + 1); return; }
        pick    = rhs.substr(p1 + 1, p2 - p1 - 1);
        missing = rhs.substr(p2 + 1);
    }

    // Dry-run executor (used by both unit tests AND Studio "Dry-Run" preview!)
    static void exec_range_dry(
        const std::vector<ActionBlock>& blocks,
        size_t                          beg,
        size_t                          end,
        int                             /*depth*/,
        actions_dsl::EvalContext&       ctx,
        uint32_t&                       steps,
        std::vector<std::wstring>&      log
    ) {
        bool last_if_matched = false;
        for (size_t i = beg; i < end && steps < kMaxStepsPerRun; ) {
            const auto& b = blocks[i];
            const size_t body_end = get_block_meta(b.kind).is_container ? find_block_body_end(blocks, i, end) : (i + 1);
            ++steps;

            if (b.kind == ActionBlockKind::If) {
                const size_t cond_end = actions_dsl::find_cond_chain_end(blocks, i, end);
                last_if_matched = eval_compound_cond_dry(blocks, i, cond_end, ctx);
                if (last_if_matched) exec_range_dry(blocks, cond_end, body_end, 0, ctx, steps, log);
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::ElseIf) {
                const size_t cond_end = actions_dsl::find_cond_chain_end(blocks, i, end);
                if (!last_if_matched && eval_compound_cond_dry(blocks, i, cond_end, ctx)) {
                    last_if_matched = true;
                    exec_range_dry(blocks, cond_end, body_end, 0, ctx, steps, log);
                }
                i = body_end;
                continue;
            }
            if (actions_dsl::is_cond_combiner_kind(b.kind)) {
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::Else) {
                if (!last_if_matched) exec_range_dry(blocks, i + 1, body_end, 0, ctx, steps, log);
                last_if_matched = false;
                i = body_end;
                continue;
            }
            last_if_matched = false;

            if (b.kind == ActionBlockKind::UndoGroup) {
                log.push_back(L"UNDO_BEGIN:" + b.lhs);
                exec_range_dry(blocks, i + 1, body_end, 0, ctx, steps, log);
                log.push_back(L"UNDO_END:" + b.lhs);
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::RepeatN) {
                double n = 0;
                actions_dsl::parse_num(actions_dsl::eval_expr(b.op, ctx), n);
                const int cnt = std::clamp(static_cast<int>(n), 0, 1000);
                for (int k = 0; k < cnt && steps < kMaxStepsPerRun; ++k) {
                    ctx.vars[b.lhs.empty() ? L"i" : b.lhs] = std::to_wstring(k + 1);
                    exec_range_dry(blocks, i + 1, body_end, 0, ctx, steps, log);
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::While) {
                const size_t cond_end = actions_dsl::find_cond_chain_end(blocks, i, end);
                uint32_t guard = 0;
                while (guard++ < 500u && steps < kMaxStepsPerRun && eval_compound_cond_dry(blocks, i, cond_end, ctx)) {
                    exec_range_dry(blocks, cond_end, body_end, 0, ctx, steps, log);
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::ForEachCel) {
                double a = 1, z = 1;
                actions_dsl::parse_num(actions_dsl::eval_expr(b.op, ctx), a);
                actions_dsl::parse_num(actions_dsl::eval_expr(b.rhs, ctx), z);
                const int i0 = static_cast<int>(a), i1 = std::min(static_cast<int>(z), i0 + 500);
                for (int fr = i0; fr <= i1 && steps < kMaxStepsPerRun; ++fr) {
                    ctx.vars[b.lhs.empty() ? L"frame" : b.lhs] = std::to_wstring(fr);
                    exec_range_dry(blocks, i + 1, body_end, 0, ctx, steps, log);
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::SetVar) {
                const std::wstring vn = actions_dsl::strip_var_sigil(b.lhs);
                if (!vn.empty()) ctx.vars[vn] = actions_dsl::eval_expr(b.rhs, ctx);
            } else if (b.kind == ActionBlockKind::GetState) {
                const std::wstring key = actions_dsl::strip_var_sigil(actions_dsl::interpolate_vars(b.lhs, ctx));
                const std::wstring var = actions_dsl::strip_var_sigil(b.rhs);
                const std::wstring val = ctx.lookup(key);
                if (!var.empty()) ctx.vars[var] = val;
                log.push_back(L"GET_STATE:" + key + L"->" + var + L"=" + shown_state_value(val));
            } else if (b.kind == ActionBlockKind::SetState) {
                const std::wstring key = actions_dsl::strip_var_sigil(actions_dsl::interpolate_vars(b.lhs, ctx));
                std::wstring val = actions_dsl::eval_expr(b.rhs, ctx);
                const std::wstring vl = actions_dsl::lower_w(actions_dsl::trim_w(val));
                if (vl == L"toggle" || vl == L"invert" || vl == L"flip") {
                    const std::wstring cur = actions_dsl::lower_w(ctx.lookup(key));
                    val = (actions_dsl::lower_w(key) == L"color.slot")
                        ? ((cur == L"main") ? L"Sub" : L"Main")
                        : ((cur == L"true" || cur == L"1" || cur == L"on") ? L"false" : L"true");
                }
                ctx.vars[key] = val;
                log.push_back(L"SET_STATE:" + key + L"=" + shown_state_value(val));
            } else if (b.kind == ActionBlockKind::SwitchSubTool) {
                const std::wstring next_tool = actions_dsl::interpolate_vars(b.rhs, ctx);
                const std::wstring cur_tool  = ctx.lookup(L"tool.name");
                if (!cur_tool.empty() && actions_dsl::lower_w(cur_tool) != actions_dsl::lower_w(next_tool)) {
                    ctx.vars[L"tool.prev_name"] = cur_tool;
                }
                if (!next_tool.empty()) ctx.vars[L"tool.name"] = next_tool;
                log.push_back(L"TOOL:" + next_tool);
            } else if (b.kind == ActionBlockKind::RestorePreviousTool) {
                double sb = 1.0;
                if (!b.lhs.empty()) actions_dsl::parse_num(actions_dsl::eval_expr(b.lhs, ctx), sb);
                const int steps_back = std::clamp(static_cast<int>(std::llround(sb)), 1, 32);
                const std::wstring prev_tool = ctx.lookup(L"tool.prev_name");
                const std::wstring cur_tool  = ctx.lookup(L"tool.name");
                if (!prev_tool.empty()) {
                    ctx.vars[L"tool.name"]      = prev_tool;
                    ctx.vars[L"tool.prev_name"] = cur_tool;
                }
                log.push_back(L"RESTORE_PREV_TOOL:" + std::to_wstring(steps_back) +
                              (prev_tool.empty() ? L"" : (L":" + prev_tool)));
            } else if (b.kind == ActionBlockKind::LayerOp) {
                log.push_back(L"LAYER_OP:" + b.lhs + L"=" + actions_dsl::eval_expr(b.rhs, ctx));
            } else if (b.kind == ActionBlockKind::ShiftCelNames) {
                double dv = 1.0;
                if (!b.lhs.empty()) actions_dsl::parse_num(actions_dsl::eval_expr(b.lhs, ctx), dv);
                const long long delta = static_cast<long long>(std::llround(dv));
                const long long min_n = actions_dsl::parse_cel_shift_min_floor(actions_dsl::eval_expr(b.rhs, ctx));
                const std::wstring sc = b.op.empty() ? L"selected" : actions_dsl::lower_w(b.op);
                const std::wstring old_n = ctx.lookup(L"layer.name");
                const std::wstring new_n = actions_dsl::shift_cel_name(old_n, delta, min_n);
                if (!new_n.empty()) ctx.vars[L"layer.name"] = new_n;
                log.push_back(L"SHIFT_CEL_NAMES:" + std::wstring(delta > 0 ? L"+" : L"") + std::to_wstring(delta) +
                              L":" + sc + (old_n.empty() ? L"" : (L":" + old_n + L"->" + new_n)));
            } else if (b.kind == ActionBlockKind::FindLayer) {
                log.push_back(L"FIND_LAYER:" + b.op + L":" + actions_dsl::interpolate_vars(b.lhs, ctx));
            } else if (b.kind == ActionBlockKind::TurboRedoRecovery) {
                log.push_back(L"TURBO_REDO:" + b.lhs);
            } else if (b.kind == ActionBlockKind::TurboHistoryCheckpoint) {
                log.push_back(L"TURBO_CHECKPOINT:" + actions_dsl::interpolate_vars(b.lhs, ctx));
            } else if (b.kind == ActionBlockKind::TurboAvx2EmptyCheck) {
                log.push_back(L"TURBO_AVX2_EMPTY:" + ctx.lookup(L"layer.is_empty"));
            } else if (b.kind == ActionBlockKind::TurboTempTimelineLoop) {
                log.push_back(L"TURBO_TEMP_LOOP:" + b.lhs + L":" + b.rhs);
            } else if (b.kind == ActionBlockKind::TurboFastPasteOrFill) {
                log.push_back(L"TURBO_FAST_OP:" + b.lhs);
            } else if (b.kind == ActionBlockKind::LogNote) {
                log.push_back(L"LOG:" + actions_dsl::interpolate_vars(b.rhs, ctx));
            }
            i = body_end;
        }
    }

    // Live CSP executor (runs on UI thread with ESC abort, step cap & Stop-on-Error highlighting!)
    bool execute_block_range(
        const std::vector<ActionBlock>& blocks,
        size_t                          beg,
        size_t                          end,
        int                             /*depth*/,
        actions_dsl::EvalContext&       ctx,
        uint32_t&                       steps,
        uint32_t                        call_depth,
        bool                            allow_prompts,
        bool                            skip_on_error
    ) {
        if (call_depth > kMaxCallDepth) return true;
        bool last_if_matched = false;

        for (size_t i = beg; i < end && steps < kMaxStepsPerRun; ) {
            if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0) {
                log_action_event(L"ABORT", L"Stopped by ESC key");
                return false;
            }
            const auto& b = blocks[i];
            const size_t body_end = get_block_meta(b.kind).is_container ? find_block_body_end(blocks, i, end) : (i + 1);
            ++steps;

            if (b.kind == ActionBlockKind::If) {
                const size_t cond_end = actions_dsl::find_cond_chain_end(blocks, i, end);
                last_if_matched = eval_compound_cond_live(blocks, i, cond_end, ctx);
                if (last_if_matched) {
                    if (!execute_block_range(blocks, cond_end, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::ElseIf) {
                const size_t cond_end = actions_dsl::find_cond_chain_end(blocks, i, end);
                if (!last_if_matched && eval_compound_cond_live(blocks, i, cond_end, ctx)) {
                    last_if_matched = true;
                    if (!execute_block_range(blocks, cond_end, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                i = body_end;
                continue;
            }
            if (actions_dsl::is_cond_combiner_kind(b.kind)) {
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::Else) {
                if (!last_if_matched) {
                    if (!execute_block_range(blocks, i + 1, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                last_if_matched = false;
                i = body_end;
                continue;
            }
            last_if_matched = false;

            if (b.kind == ActionBlockKind::UndoGroup) {
                log_action_event(L"UNDO_GROUP", b.lhs);
                if (!execute_block_range(blocks, i + 1, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::RepeatN) {
                double n = 0;
                actions_dsl::parse_num(actions_dsl::eval_expr(b.op, ctx), n);
                const int cnt = std::clamp(static_cast<int>(n), 0, 2000);
                for (int k = 0; k < cnt && steps < kMaxStepsPerRun; ++k) {
                    ctx.vars[b.lhs.empty() ? L"i" : b.lhs] = std::to_wstring(k + 1);
                    if (!execute_block_range(blocks, i + 1, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::While) {
                const size_t cond_end = actions_dsl::find_cond_chain_end(blocks, i, end);
                uint32_t guard = 0;
                while (guard++ < 1000u && steps < kMaxStepsPerRun && eval_compound_cond_live(blocks, i, cond_end, ctx)) {
                    if (!execute_block_range(blocks, cond_end, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::ForEachLayer) {
                BoostSharedPtr orig_sp{};
                LayerSnapshot  orig_snap{};
                std::wstring   orig_pname;
                query_live_active_layer_sp(orig_sp, orig_snap, orig_pname);
                std::vector<BoostSharedPtr> layer_sps = collect_layers_for_scope_sp(b.op, b.rhs);
                for (const auto& lsp : layer_sps) {
                    if (steps >= kMaxStepsPerRun) break;
                    if (!lsp.ptr) continue;
                    if (custom_cbs_.select_layer_sp_fn && lsp.ctrl) {
                        internal_selecting_layer_.store(true, std::memory_order_release);
                        custom_cbs_.select_layer_sp_fn(lsp.ptr, lsp.ctrl);
                        internal_selecting_layer_.store(false, std::memory_order_release);
                    }
                    cur_exec_layer_ptr_ = lsp.ptr;
                    seed_full_live_context(ctx, lsp.ptr);
                    if (!execute_block_range(blocks, i + 1, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                if (orig_sp.ptr && orig_sp.ctrl && custom_cbs_.select_layer_sp_fn) {
                    internal_selecting_layer_.store(true, std::memory_order_release);
                    custom_cbs_.select_layer_sp_fn(orig_sp.ptr, orig_sp.ctrl);
                    internal_selecting_layer_.store(false, std::memory_order_release);
                    cur_exec_layer_ptr_ = orig_sp.ptr;
                    seed_full_live_context(ctx, orig_sp.ptr);
                }
                i = body_end;
                continue;
            }
            if (b.kind == ActionBlockKind::ForEachCel) {
                double a = 1, z = 1;
                actions_dsl::parse_num(actions_dsl::eval_expr(b.op, ctx), a);
                actions_dsl::parse_num(actions_dsl::eval_expr(b.rhs, ctx), z);
                const int i0 = static_cast<int>(a), i1 = std::min(static_cast<int>(z), i0 + 1000);
                for (int fr = i0; fr <= i1 && steps < kMaxStepsPerRun; ++fr) {
                    ctx.vars[b.lhs.empty() ? L"frame" : b.lhs] = std::to_wstring(fr);
                    if (!execute_block_range(blocks, i + 1, body_end, 0, ctx, steps, call_depth, allow_prompts, skip_on_error)) return false;
                }
                i = body_end;
                continue;
            }

            bool step_ok = true;
            std::wstring fail_reason;

            auto persist_if_global = [&](const std::wstring& vname, const std::wstring& vval) {
                const std::wstring vn = actions_dsl::strip_var_sigil(vname);
                if (actions_dsl::lower_w(vn).rfind(L"global.", 0) == 0) {
                    std::lock_guard<std::mutex> lk(mtx_);
                    persistent_vars_[vn] = vval;
                }
            };

            if (b.kind == ActionBlockKind::SetVar) {
                const std::wstring vn = actions_dsl::strip_var_sigil(b.lhs);
                const std::wstring ev = actions_dsl::eval_expr(b.rhs, ctx);
                if (!vn.empty()) {
                    ctx.vars[vn] = ev;
                    persist_if_global(vn, ev);
                }
            } else if (b.kind == ActionBlockKind::GetState) {
                const std::wstring key = actions_dsl::strip_var_sigil(actions_dsl::interpolate_vars(b.lhs, ctx));
                const std::wstring var = actions_dsl::strip_var_sigil(b.rhs);
                std::wstring val = query_live_state_value_raw(key);
                if (val.empty()) val = ctx.lookup(key);
                if (!key.empty()) ctx.vars[key] = val;
                if (!var.empty()) {
                    ctx.vars[var] = val;
                    persist_if_global(var, val);
                }
                log_action_event(L"GET_STATE", key + L" -> $" + var + L" = " + shown_state_value(val));
            } else if (b.kind == ActionBlockKind::SetState) {
                const std::wstring key      = actions_dsl::strip_var_sigil(actions_dsl::interpolate_vars(b.lhs, ctx));
                const bool literal = b.recorded && actions_dsl::lower_w(key) == L"layer.name"; // "$1", "A + B" are names here
                const std::wstring val_eval = literal ? actions_dsl::unquote_w(b.rhs) : actions_dsl::eval_expr(b.rhs, ctx);
                step_ok = literal ? execute_layer_op_official(L"name", val_eval) : write_live_state_by_key(key, val_eval, &ctx);
                const std::wstring shown = shown_state_value(val_eval);
                log_action_event(step_ok ? L"SET_STATE_OK" : L"SET_STATE_FAIL", key + L" = " + shown);
                if (!step_ok && is_tool_fx_value(val_eval)) {
                    fail_reason = L"Could not set " + tool_fx_subject(actions_dsl::friendly_subject(key)) + L": " + state_refusal_;
                } else if (!step_ok) {
                    fail_reason = L"Could not set CSP state: " + key + L" = " + shown;
                }
            } else if (b.kind == ActionBlockKind::PromptInput) {
                const std::wstring vn = actions_dsl::strip_var_sigil(b.lhs);
                const std::wstring ans = allow_prompts ? show_input_prompt_modal(b.rhs, b.op, query_csp_theme(exe_base_)) : b.op;
                if (!vn.empty()) {
                    ctx.vars[vn] = ans;
                    persist_if_global(vn, ans);
                }
            } else if (b.kind == ActionBlockKind::CallSubAction) {
                ExpandedAutoAction sub;
                bool has_sub = false;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    for (const auto& a : actions_) {
                        if (actions_dsl::lower_w(a.name) == actions_dsl::lower_w(b.lhs)) {
                            sub = a; has_sub = true; break;
                        }
                    }
                }
                if (has_sub) {
                    if (!sub.enabled) {
                        log_action_event(L"SUB_SKIP_DISABLED", sub.name);
                    } else if (!execute_block_range(sub.blocks, 0, sub.blocks.size(), 0, ctx, steps, call_depth + 1, allow_prompts, skip_on_error)) return false;
                } else {
                    step_ok = false; fail_reason = L"Sub-action not found: " + b.lhs;
                }
            } else if (b.kind == ActionBlockKind::SwitchSubTool) {
                const std::wstring tn = actions_dsl::interpolate_vars(b.rhs, ctx);
                step_ok = execute_switch_subtool(b.lhs, tn);
                if (step_ok) seed_live_tool_and_env_context(ctx);
                else fail_reason = L"Sub-tool not found: " + tn;
            } else if (b.kind == ActionBlockKind::RestorePreviousTool) {
                double sb = 1.0;
                if (!b.lhs.empty()) actions_dsl::parse_num(actions_dsl::eval_expr(b.lhs, ctx), sb);
                const int steps_back  = std::clamp(static_cast<int>(std::llround(sb)), 1, 32);
                const bool ignore_mod = actions_dsl::restore_prev_tool_ignores_modifiers(b.op);
                step_ok = execute_restore_previous_tool(steps_back, ignore_mod);
                if (step_ok) {
                    seed_live_tool_and_env_context(ctx);
                    log_action_event(L"PREV_TOOL_OK", L"steps=" + std::to_wstring(steps_back) +
                                     (ignore_mod ? L" (ignore_mod) -> " : L" (include_mod) -> ") + ctx.lookup(L"tool.name"));
                } else {
                    fail_reason = L"No previous sub-tool recorded yet";
                    log_action_event(L"PREV_TOOL_NONE", L"steps=" + std::to_wstring(steps_back));
                }
            } else if (b.kind == ActionBlockKind::LayerOp) {
                const std::wstring val_eval = actions_dsl::eval_expr(b.rhs, ctx);
                step_ok = execute_layer_op_official(b.lhs, val_eval);
                if (step_ok) {
                    seed_full_live_context(ctx, nullptr);
                    log_action_event(L"LAYER_OP_OK", b.lhs + L"=" + val_eval);
                } else {
                    fail_reason = L"Could not update layer property: " + b.lhs + L"=" + val_eval;
                }
            } else if (b.kind == ActionBlockKind::ShiftCelNames) {
                double dv = 1.0;
                const std::wstring d_eval = b.lhs.empty() ? L"+1" : actions_dsl::eval_expr(b.lhs, ctx);
                if (!actions_dsl::parse_num(d_eval, dv)) {
                    step_ok = false;
                    fail_reason = L"Invalid cel shift delta: " + d_eval;
                } else {
                    const long long delta = static_cast<long long>(std::llround(dv));
                    const std::wstring min_eval = b.rhs.empty() ? L"0" : actions_dsl::eval_expr(b.rhs, ctx);
                    const long long min_n = actions_dsl::parse_cel_shift_min_floor(min_eval);
                    const std::wstring sc = b.op.empty() ? L"selected" : b.op;
                    std::wstring summary, err;
                    step_ok = execute_shift_cel_names(delta, sc, min_n, summary, err);
                    if (step_ok) {
                        seed_full_live_context(ctx, nullptr);
                        log_action_event(L"SHIFT_CEL_OK", summary);
                        if (toast_enabled_.load(std::memory_order_relaxed) && !summary.empty()) {
                            show_subtle_toast(summary);
                        }
                    } else {
                        fail_reason = err.empty() ? L"Could not shift cel names" : err;
                        log_action_event(L"SHIFT_CEL_FAIL", fail_reason);
                    }
                }
            } else if (b.kind == ActionBlockKind::FindLayer) {
                std::wstring scope, pick, missing;
                parse_find_layer_opts(b.rhs, scope, pick, missing);
                const std::wstring query = actions_dsl::interpolate_vars(b.lhs, ctx);
                std::vector<BoostSharedPtr> sps = collect_layers_for_scope_sp(scope, L"", true /* include_parent_fallback */);
                std::vector<std::wstring> names;
                std::vector<int>          tiers;
                names.reserve(sps.size());
                tiers.reserve(sps.size());
                void* doc_root_ptr = nullptr;
                void* doc_root_ctrl = nullptr;
                if (custom_cbs_.get_active_doc_root_sp_fn) {
                    custom_cbs_.get_active_doc_root_sp_fn(&doc_root_ptr, &doc_root_ctrl);
                }
                void* anchor_primary = (cur_exec_layer_ptr_ && cur_exec_layer_ptr_ != doc_root_ptr &&
                                        !is_light_table_layer_521_seh(cur_exec_layer_ptr_)) ? cur_exec_layer_ptr_ : nullptr;
                void* anchor_fallback = nullptr;
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    BoostSharedPtr last_cand{ last_layer_ptr_, reinterpret_cast<uint8_t*>(last_layer_ctrl_) };
                    if (last_cand.ptr && last_cand.ptr != doc_root_ptr &&
                        (!last_cand.ctrl || is_live_sp_521_seh(last_cand)) &&
                        !is_light_table_layer_521_seh(last_cand.ptr)) {
                        anchor_fallback = last_cand.ptr;
                    }
                }
                void* effective_anchor = anchor_primary ? anchor_primary : anchor_fallback;

                // Build folder ancestor chain from the selected layer outward:
                //   ancestors[0] = own folder (selected folder itself if folder, else immediate parent folder)
                //   ancestors[1] = parent folder above own folder
                //   ancestors[2..] = grandparent -> ... -> doc_root
                std::vector<void*> ancestors;
                if (effective_anchor) {
                    const bool anchor_is_folder = is_folder_layer_521_seh(effective_anchor);
                    void* start_folder = anchor_is_folder
                        ? effective_anchor
                        : walk_layer_parent_seh(effective_anchor, 1);
                    void* cur_a = start_folder;
                    for (int depth = 0; depth < 32 && cur_a; ++depth) {
                        ancestors.push_back(cur_a);
                        void* next_a = walk_layer_parent_seh(cur_a, 1);
                        if (!next_a || next_a == cur_a) break;
                        cur_a = next_a;
                    }
                }

                auto compute_folder_tier = [&](void* cand_ptr) -> int {
                    if (!cand_ptr || cand_ptr == doc_root_ptr) return 10000;
                    if (ancestors.empty()) return 0;
                    void* direct_parent = walk_layer_parent_seh(cand_ptr, 1);
                    if (direct_parent == cand_ptr) direct_parent = nullptr;
                    // Tier 0: direct child inside own folder!
                    if (direct_parent && direct_parent == ancestors[0]) return 0;
                    // Walk candidate's parent chain to find the closest shared ancestor folder
                    void* walk = direct_parent;
                    for (int up = 0; up < 32 && walk; ++up) {
                        for (size_t a = 0; a < ancestors.size(); ++a) {
                            if (walk == ancestors[a]) {
                                // Inside own folder's subfolder = tier 1;
                                // Direct child of parent folder (a=1, up=0) = tier 2;
                                // Subfolder of parent folder (a=1, up>0) = tier 3; etc.
                                return (a == 0) ? 1 : (static_cast<int>(a) * 2 + (up > 0 ? 1 : 0));
                            }
                        }
                        void* nw = walk_layer_parent_seh(walk, 1);
                        if (!nw || nw == walk) break;
                        walk = nw;
                    }
                    // Candidate IS one of the ancestor folder headers itself (rank after layers inside own folder)
                    for (size_t a = 0; a < ancestors.size(); ++a) {
                        if (cand_ptr == ancestors[a]) return static_cast<int>(a) * 2 + 1;
                    }
                    return 1000;
                };

                int cur_idx = -1;
                int fb_idx  = -1;
                for (size_t k = 0; k < sps.size(); ++k) {
                    LayerSnapshot ls{};
                    read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(sps[k].ptr), ls);
                    names.push_back(ls.name);
                    tiers.push_back(compute_folder_tier(sps[k].ptr));
                    if (anchor_primary && sps[k].ptr == anchor_primary)   cur_idx = static_cast<int>(k);
                    if (anchor_fallback && sps[k].ptr == anchor_fallback) fb_idx  = static_cast<int>(k);
                }
                if (cur_idx < 0) cur_idx = (fb_idx >= 0) ? fb_idx : 0;
                const int m_idx = actions_dsl::pick_layer_match_index_tiered(
                    names, tiers, cur_idx, b.op.empty() ? L"contains" : b.op, query, pick, b.exact_case
                );
                if (m_idx >= 0 && m_idx < static_cast<int>(sps.size())) {
                    const BoostSharedPtr target_sp = sps[static_cast<size_t>(m_idx)];
                    cur_exec_layer_ptr_ = target_sp.ptr;
                    LayerSnapshot ms{};
                    std::wstring mpn;
                    read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(cur_exec_layer_ptr_), ms, &mpn);
                    seed_context_from_layer(ctx, ms, mpn, cur_exec_layer_ptr_);
                    bool sel_ok = false;
                    if (custom_cbs_.select_layer_sp_fn && target_sp.ptr && target_sp.ctrl) {
                        internal_selecting_layer_.store(true, std::memory_order_release);
                        sel_ok = custom_cbs_.select_layer_sp_fn(target_sp.ptr, target_sp.ctrl);
                        internal_selecting_layer_.store(false, std::memory_order_release);
                    }
                    if (sel_ok && target_sp.ptr != doc_root_ptr) {
                        std::lock_guard<std::mutex> lk(mtx_);
                        last_layer_ptr_         = target_sp.ptr;
                        last_layer_ctrl_        = target_sp.ctrl;
                        last_layer_snap_        = ms;
                        last_layer_parent_name_ = mpn;
                    }
                    log_action_event(sel_ok ? L"FIND_OK" : L"FIND_NOSELECT",
                                     ms.name + L" (cur_idx=" + std::to_wstring(cur_idx) +
                                     L", m_idx=" + std::to_wstring(m_idx) +
                                     L", scanned=" + std::to_wstring(sps.size()) + L")");
                    if (!sel_ok && custom_cbs_.select_layer_sp_fn) {
                        step_ok = false;
                        fail_reason = L"Found layer \"" + ms.name + L"\" but could not select it in CSP";
                    }
                } else {
                    log_action_event(L"FIND_MISS", query + L" (" + missing + L", scope=" + scope + L", scanned=" + std::to_wstring(sps.size()) + L")");
                    if (actions_dsl::lower_w(missing) == L"stop") {
                        step_ok = false; fail_reason = L"Layer not found: " + query;
                    }
                }
            } else if (b.kind == ActionBlockKind::TurboRedoRecovery) {
                const std::wstring op = actions_dsl::lower_w(b.lhs);
                const int mode = (op == L"open_picker") ? 1 : ((op == L"bookmark") ? 2 : 0);
                step_ok = (custom_cbs_.redo_recovery_fn != nullptr) && custom_cbs_.redo_recovery_fn(mode, b.rhs.c_str());
                log_action_event(step_ok ? L"TURBO_REDO_OK" : L"TURBO_REDO_FAIL", b.lhs + L" " + b.rhs);
                if (!step_ok) fail_reason = L"Redo Recovery unavailable or no archived branch";
            } else if (b.kind == ActionBlockKind::TurboHistoryCheckpoint) {
                const std::wstring lbl = actions_dsl::interpolate_vars(b.lhs, ctx);
                step_ok = (custom_cbs_.history_checkpoint_fn != nullptr) && custom_cbs_.history_checkpoint_fn(lbl.c_str());
                log_action_event(step_ok ? L"TURBO_CP_OK" : L"TURBO_CP_FAIL", lbl);
                if (!step_ok) fail_reason = L"Could not save History checkpoint (save .clip once first)";
            } else if (b.kind == ActionBlockKind::TurboAvx2EmptyCheck) {
                void* lp = cur_exec_layer_ptr_ ? cur_exec_layer_ptr_ : last_layer_ptr_;
                const bool emp = is_layer_empty_avx2_seh(lp);
                ctx.vars[L"layer.is_empty"]   = emp ? L"true" : L"false";
                ctx.vars[L"layer.has_pixels"] = emp ? L"false" : L"true";
                const std::wstring vn = actions_dsl::strip_var_sigil(b.lhs);
                if (!vn.empty()) ctx.vars[vn] = emp ? L"true" : L"false";
                log_action_event(L"TURBO_AVX2_EMPTY", emp ? L"true" : L"false");
            } else if (b.kind == ActionBlockKind::TurboTempTimelineLoop) {
                const std::wstring op = actions_dsl::lower_w(b.lhs);
                const int mode = (op == L"clear") ? 2 : ((op == L"cel_range") ? 1 : 0);
                double rad = 4;
                actions_dsl::parse_num(actions_dsl::eval_expr(b.rhs, ctx), rad);
                step_ok = (custom_cbs_.temp_loop_fn != nullptr) &&
                          custom_cbs_.temp_loop_fn(mode, std::clamp(static_cast<int>(rad), 1, 240));
                seed_live_tool_and_env_context(ctx);
                log_action_event(step_ok ? L"TURBO_LOOP_OK" : L"TURBO_LOOP_FAIL", b.lhs + L" " + b.rhs);
                if (!step_ok) fail_reason = L"Temporary Timeline Loop disabled or unavailable";
            } else if (b.kind == ActionBlockKind::TurboFastPasteOrFill) {
                const std::wstring op = actions_dsl::lower_w(b.lhs);
                if (op == L"smart_fill") {
                    step_ok = (custom_cbs_.fast_paste_or_fill_fn != nullptr)
                            ? custom_cbs_.fast_paste_or_fill_fn(1)
                            : execute_csp_menu_command(L"Fill");
                } else {
                    step_ok = (custom_cbs_.fast_paste_or_fill_fn != nullptr)
                            ? custom_cbs_.fast_paste_or_fill_fn(0)
                            : execute_csp_menu_command(L"Paste");
                }
                if (step_ok) seed_full_live_context(ctx, nullptr);
                log_action_event(step_ok ? L"TURBO_FAST_OK" : L"TURBO_FAST_FAIL", b.lhs);
                if (!step_ok) fail_reason = L"Fast Paste/Fill failed: " + b.lhs;
            } else if (b.kind == ActionBlockKind::CspMenuCommand) {
                const std::wstring cmd = actions_dsl::interpolate_vars(b.lhs, ctx);
                step_ok = execute_csp_menu_command(cmd);
                if (step_ok) seed_full_live_context(ctx, nullptr);
                log_action_event(step_ok ? L"CSP_CMD_OK" : L"CSP_CMD_FAIL", cmd);
                if (!step_ok) fail_reason = L"CSP menu command failed or unavailable: " + cmd;
            } else if (b.kind == ActionBlockKind::RunCspAction) {
                const std::wstring sn = actions_dsl::interpolate_vars(b.lhs, ctx);
                const std::wstring an = actions_dsl::interpolate_vars(b.rhs, ctx);
                step_ok = execute_csp_auto_action(sn, an);
                if (step_ok) seed_full_live_context(ctx, nullptr);
                log_action_event(step_ok ? L"CSP_ACT_OK" : L"CSP_ACT_FAIL", sn + L" > " + an);
                if (!step_ok) fail_reason = L"CSP Auto-Action not found or busy: " + sn + L" > " + an;
            } else if (b.kind == ActionBlockKind::TimelineOp) {
                const std::wstring arg_v = actions_dsl::eval_expr(b.rhs, ctx);
                step_ok = execute_timeline_op(b.lhs, arg_v);
                if (step_ok) seed_full_live_context(ctx, nullptr);
                log_action_event(step_ok ? L"TIMELINE_OK" : L"TIMELINE_FAIL", b.lhs + L" " + arg_v);
                if (!step_ok) fail_reason = L"Timeline step failed: " + b.lhs + L" " + arg_v;
            } else if (b.kind == ActionBlockKind::LogNote) {
                log_action_event(L"NOTE", actions_dsl::interpolate_vars(b.rhs, ctx));
            }

            if (!step_ok && !skip_on_error) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    last_error_block_idx_ = static_cast<int>(i);
                    last_error_msg_       = fail_reason;
                }
                log_action_event(L"STEP_ERR", fail_reason);
                if (toast_enabled_.load(std::memory_order_relaxed)) show_subtle_toast(L"Stopped: " + fail_reason);
                return false;
            }
            i = body_end;
        }
        return true;
    }

public:
    static void* walk_layer_parent_seh(void* start_ptr, int max_up) noexcept {
        void* root = start_ptr;
        if (!start_ptr || max_up <= 0) return root;
        __try {
            const uint8_t* cur = reinterpret_cast<const uint8_t*>(start_ptr);
            for (int d = 0; d < max_up && cur; ++d) {
                const auto* pn = *reinterpret_cast<const uint8_t* const*>(cur + g_csp_structs.pwlayer_parent_ctrl);
                const auto* px = *reinterpret_cast<const uint8_t* const*>(cur + g_csp_structs.pwlayer_parent_px);
                if (!pn || !px || *reinterpret_cast<const int32_t*>(pn + 0x08) <= 0) break;
                cur = px;
                root = const_cast<uint8_t*>(cur);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return root;
    }

private:
    static BoostSharedPtr walk_layer_parent_sp_seh(BoostSharedPtr start_sp, int max_up) noexcept {
        BoostSharedPtr root = start_sp;
        if (!start_sp.ptr || max_up <= 0) return root;
        __try {
            const uint8_t* cur = reinterpret_cast<const uint8_t*>(start_sp.ptr);
            for (int d = 0; d < max_up && cur; ++d) {
                const auto* pn = *reinterpret_cast<const uint8_t* const*>(cur + g_csp_structs.pwlayer_parent_ctrl);
                const auto* px = *reinterpret_cast<const uint8_t* const*>(cur + g_csp_structs.pwlayer_parent_px);
                if (!pn || !px || *reinterpret_cast<const int32_t*>(pn + 0x08) <= 0) break;
                cur = px;
                root.ptr  = const_cast<uint8_t*>(cur);
                root.ctrl = const_cast<uint8_t*>(pn);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return root;
    }

    static bool is_folder_layer_521_seh(void* cur) noexcept {
        if (!cur) return false;
        __try {
            const auto* cb = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(cur) + g_csp_structs.pwlayer_children_beg);
            const auto* ce = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(cur) + g_csp_structs.pwlayer_children_end);
            if (cb && ce > cb && (ce - cb) < 4096) return true;
            const uint32_t ff = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(cur) + g_csp_structs.pwlayer_folder_flags);
            return (ff != 0u);
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    static bool read_layer_children_521_seh(void* cur, const BoostSharedPtr*& cb, const BoostSharedPtr*& ce) noexcept {
        cb = ce = nullptr;
        if (!cur) return false;
        __try {
            cb = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(cur) + g_csp_structs.pwlayer_children_beg);
            ce = *reinterpret_cast<const BoostSharedPtr* const*>(reinterpret_cast<const uint8_t*>(cur) + g_csp_structs.pwlayer_children_end);
            return (cb && ce > cb && (ce - cb) < 4096);
        } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    std::vector<BoostSharedPtr> collect_layers_for_scope_sp(
        const std::wstring& scope_raw,
        const std::wstring& kind_filter,
        bool                include_parent_fallback = false
    ) const {
        std::vector<BoostSharedPtr> out;
        const std::wstring scope = actions_dsl::lower_w(scope_raw);
        const std::wstring kf    = actions_dsl::lower_w(kind_filter);

        // Multi-selection scope ("selected"): honors Timeline cel multi-selection AND Layer Palette PWLayer+0x16C bit 0!
        if (scope == L"selected") {
            return collect_selected_layers_521_sp(kind_filter, true /*include_timeline*/);
        }

        BoostSharedPtr doc_root_sp{ nullptr, nullptr };
        if (custom_cbs_.get_active_doc_root_sp_fn) {
            void* rp = nullptr;
            void* rc = nullptr;
            if (custom_cbs_.get_active_doc_root_sp_fn(&rp, &rc) && rp && rc) {
                doc_root_sp.ptr  = rp;
                doc_root_sp.ctrl = reinterpret_cast<uint8_t*>(rc);
            }
        }

        BoostSharedPtr start_sp{ nullptr, nullptr };
        if (custom_cbs_.get_active_layer_sp_fn) {
            void* lp = nullptr;
            void* lc = nullptr;
            if (custom_cbs_.get_active_layer_sp_fn(&lp, &lc) && lp && lc && lp != doc_root_sp.ptr &&
                !is_light_table_layer_521_seh(lp)) {
                start_sp.ptr  = lp;
                start_sp.ctrl = reinterpret_cast<uint8_t*>(lc);
            }
        }
        if (!start_sp.ptr) {
            std::lock_guard<std::mutex> lk(mtx_);
            BoostSharedPtr last_cand{ last_layer_ptr_, reinterpret_cast<uint8_t*>(last_layer_ctrl_) };
            if (last_cand.ptr && last_cand.ptr != doc_root_sp.ptr &&
                (!last_cand.ctrl || is_live_sp_521_seh(last_cand)) &&
                !is_light_table_layer_521_seh(last_cand.ptr)) {
                void* last_root = walk_layer_parent_seh(last_cand.ptr, 32);
                if (!doc_root_sp.ptr || last_root == doc_root_sp.ptr) {
                    start_sp.ptr  = last_cand.ptr;
                    start_sp.ctrl = last_cand.ctrl;
                }
            }
        }
        if (!start_sp.ptr) {
            query_light_table_target_sp_seh(doc_root_sp.ptr, start_sp);
        }
        if (!start_sp.ptr) start_sp = doc_root_sp;
        if (!start_sp.ptr) return out;

        BoostSharedPtr root = start_sp;
        bool recursive = (scope == L"subtree" || scope == L"document" || scope == L"whole document");
        if (scope == L"document" || scope == L"whole document") {
            root = doc_root_sp.ptr ? doc_root_sp : walk_layer_parent_sp_seh(start_sp, 32);
        } else if (scope == L"parent" || scope == L"folder" || scope == L"current folder") {
            const bool start_is_folder = is_folder_layer_521_seh(start_sp.ptr);
            BoostSharedPtr own_folder = start_is_folder ? start_sp : walk_layer_parent_sp_seh(start_sp, 1);
            if (include_parent_fallback) {
                // For FindLayer: collect parent folder subtree so own folder (tier 0..1) is matched
                // FIRST and parent folder (tier 2..3) is searched cleanly if own folder has no match!
                BoostSharedPtr parent_folder = walk_layer_parent_sp_seh(own_folder, 1);
                root      = parent_folder.ptr ? parent_folder : own_folder;
                recursive = true;
            } else {
                root = own_folder;
            }
        }

        std::vector<BoostSharedPtr> stk;
        stk.push_back(root);
        uint32_t visited = 0;
        while (!stk.empty() && visited < 4096u) {
            BoostSharedPtr cur = stk.back();
            stk.pop_back();
            ++visited;
            if (!cur.ptr) continue;
            // Skip Light Table proxy nodes appended under doc_root (0x1424E2B70) completely.
            if (is_light_table_layer_521_seh(cur.ptr)) continue;
            if (cur.ptr != doc_root_sp.ptr) {
                LayerSnapshot ls{};
                if (read_layer_snapshot_521_safe(reinterpret_cast<const uint8_t*>(cur.ptr), ls)) {
                    if (kf.empty() || actions_dsl::lower_w(layer_kind_label(static_cast<int32_t>(ls.kind))) == kf) {
                        out.push_back(cur);
                    }
                }
            }
            if (recursive || cur.ptr == root.ptr) {
                const BoostSharedPtr* cb = nullptr;
                const BoostSharedPtr* ce = nullptr;
                if (read_layer_children_521_seh(cur.ptr, cb, ce)) {
                    for (const BoostSharedPtr* it = ce; it > cb; ) {
                        --it;
                        if (it->ptr) stk.push_back(*it);
                    }
                }
            }
        }
        return out;
    }

    std::vector<void*> collect_layers_for_scope(const std::wstring& scope_raw, const std::wstring& kind_filter) const {
        const auto sps = collect_layers_for_scope_sp(scope_raw, kind_filter);
        std::vector<void*> out;
        out.reserve(sps.size());
        for (const auto& sp : sps) out.push_back(sp.ptr);
        return out;
    }

    static std::wstring show_input_prompt_modal(
        const std::wstring& question,
        const std::wstring& def_val,
        const CspThemePalette& theme,
        const wchar_t* title = L"Expanded Auto-Action Input",
        bool* out_accepted = nullptr
    ) {
        struct PromptState {
            std::wstring    title;
            std::wstring    prompt;
            std::wstring    value;
            bool            done     = false;
            bool            accepted = false;
            HWND            edit     = nullptr;
            CspThemePalette theme{};
            HBRUSH          br_bg    = nullptr;
            HBRUSH          br_list  = nullptr;
            HFONT           font     = nullptr;
        } ps{ title ? title : L"Expanded Auto-Action Input", question.empty() ? L"Enter value:" : question, def_val, false, false, nullptr, theme, nullptr, nullptr, nullptr };
        ps.br_bg   = CreateSolidBrush(theme.bg);
        ps.br_list = CreateSolidBrush(theme.list_bg);
        ps.font    = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

        static bool reg = false;
        static wchar_t kCls[64]{};
        static LRESULT(CALLBACK* s_prompt_proc)(HWND, UINT, WPARAM, LPARAM) = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
            auto* s = reinterpret_cast<PromptState*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            if (m == WM_NCCREATE) {
                auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
                SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
                return TRUE;
            }
            if (m == WM_SETCURSOR && s) {
                HCURSOR want = csp_arrow_cursor();
                if (reinterpret_cast<HWND>(wp) == h && LOWORD(lp) == HTCLIENT) {
                    POINT pt{};
                    RECT cr{};
                    if (GetCursorPos(&pt) && ScreenToClient(h, &pt) && GetClientRect(h, &cr)) {
                        if (pt.y >= 1 && pt.y < 25 && pt.x >= cr.right - 26 && pt.x < cr.right - 1) {
                            want = csp_hand_cursor();
                        }
                    }
                }
                LRESULT cres = 0;
                if (handle_csp_hosted_setcursor(h, wp, lp, cres, want)) return cres;
            }
            if (m == WM_NCHITTEST && s) {
                POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
                RECT wr{};
                GetWindowRect(h, &wr);
                if (pt.y < wr.top + 25 && pt.x < wr.right - 26) return HTCAPTION;
                return HTCLIENT;
            }
            if (m == WM_LBUTTONUP && s) {
                const int mx = GET_X_LPARAM(lp);
                const int my = GET_Y_LPARAM(lp);
                RECT cr{};
                GetClientRect(h, &cr);
                if (my >= 1 && my < 25 && mx >= cr.right - 26 && mx < cr.right - 1) {
                    s->done = true;
                    DestroyWindow(h);
                    return 0;
                }
            }
            if (m == WM_ERASEBKGND && s) {
                RECT rc{};
                GetClientRect(h, &rc);
                HDC hdc = reinterpret_cast<HDC>(wp);
                FillRect(hdc, &rc, s->br_bg);
                HBRUSH hdr_br = CreateSolidBrush(s->theme.header_bg);
                HBRUSH bdr_br = CreateSolidBrush(s->theme.group_border);
                RECT hdr{ 1, 1, rc.right - 1, 25 };
                FillRect(hdc, &hdr, hdr_br);
                RECT div{ 1, 24, rc.right - 1, 25 };
                FillRect(hdc, &div, bdr_br);
                if (s->edit && IsWindow(s->edit)) {
                    RECT ef{ 13, 59, 367, 85 };
                    HBRUSH cbd = CreateSolidBrush(s->theme.ctrl_border);
                    FillRect(hdc, &ef, s->br_list);
                    FrameRect(hdc, &ef, cbd);
                    DeleteObject(cbd);
                }
                FrameRect(hdc, &rc, bdr_br);
                SetBkMode(hdc, TRANSPARENT);
                SetTextColor(hdc, s->theme.group_title);
                HGDIOBJ of = s->font ? SelectObject(hdc, s->font) : nullptr;
                RECT tr{ 10, 1, rc.right - 30, 24 };
                DrawTextW(hdc, s->title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                RECT xr{ rc.right - 26, 1, rc.right - 1, 24 };
                DrawTextW(hdc, L"\x00D7", -1, &xr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                if (of) SelectObject(hdc, of);
                DeleteObject(hdr_br);
                DeleteObject(bdr_br);
                return 1;
            }
            if (m == WM_CTLCOLORSTATIC && s) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, s->theme.text);
                SetBkColor(hdc, s->theme.bg);
                return reinterpret_cast<LRESULT>(s->br_bg);
            }
            if (m == WM_CTLCOLOREDIT && s) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, s->theme.text);
                SetBkColor(hdc, s->theme.list_bg);
                return reinterpret_cast<LRESULT>(s->br_list);
            }
            if (m == WM_DRAWITEM && s) {
                const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lp);
                if (dis && dis->CtlType == ODT_BUTTON) {
                    draw_csp_ownerdraw_button(dis, s->theme, dis->CtlID == IDOK);
                    return TRUE;
                }
            }
            if (m == WM_COMMAND && s) {
                const int id = LOWORD(wp);
                if (id == IDOK) {
                    wchar_t buf[256]{};
                    GetWindowTextW(s->edit, buf, 256);
                    s->value = buf;
                    s->accepted = true;
                    s->done = true;
                    DestroyWindow(h);
                    return 0;
                }
                if (id == IDCANCEL) { s->done = true; DestroyWindow(h); return 0; }
            }
            if (m == WM_CLOSE && s) { s->done = true; DestroyWindow(h); return 0; }
            return DefWindowProcW(h, m, wp, lp);
        };
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboActionPromptDlg_%p", reinterpret_cast<const void*>(s_prompt_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kCls;
            wc.lpfnWndProc   = s_prompt_proc;
            RegisterClassExW(&wc);
            reg = true;
        }
        RECT ref_rc{};
        HWND act_w = GetActiveWindow();
        if (!act_w || !GetWindowRect(act_w, &ref_rc)) {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &ref_rc, 0);
        }
        POINT ctr{ (ref_rc.left + ref_rc.right) / 2, (ref_rc.top + ref_rc.bottom) / 2 };
        HMONITOR hm = MonitorFromPoint(ctr, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work = ref_rc;
        if (hm && GetMonitorInfoW(hm, &mi)) work = mi.rcWork;
        const int px = std::clamp<int>(ctr.x - 190, work.left + 12, std::max<int>(work.left + 12, work.right - 392));
        const int py = std::clamp<int>(ctr.y - 73,  work.top + 12,  std::max<int>(work.top + 12,  work.bottom - 158));

        HWND h = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kCls, ps.title.c_str(),
                                 WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE,
                                 px, py, 380, 146, act_w, nullptr, GetModuleHandleW(nullptr), &ps);
        if (!h) {
            if (ps.br_bg) DeleteObject(ps.br_bg);
            if (ps.br_list) DeleteObject(ps.br_list);
            if (ps.font) DeleteObject(ps.font);
            if (out_accepted) *out_accepted = false;
            return def_val;
        }
        apply_csp_window_chrome(h, theme);
        HWND lbl = CreateWindowExW(0, L"STATIC", ps.prompt.c_str(), WS_CHILD | WS_VISIBLE, 14, 34, 352, 22, h, nullptr, nullptr, nullptr);
        ps.edit  = CreateWindowExW(0, L"EDIT", ps.value.c_str(), WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                   16, 62, 348, 20, h, nullptr, nullptr, nullptr);
        HWND okb = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 204, 102, 76, 26, h, reinterpret_cast<HMENU>(IDOK), nullptr, nullptr);
        HWND cnb = CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 290, 102, 76, 26, h, reinterpret_cast<HMENU>(IDCANCEL), nullptr, nullptr);
        if (ps.font) {
            SendMessageW(lbl,     WM_SETFONT, reinterpret_cast<WPARAM>(ps.font), TRUE);
            SendMessageW(ps.edit, WM_SETFONT, reinterpret_cast<WPARAM>(ps.font), TRUE);
            SendMessageW(okb,     WM_SETFONT, reinterpret_cast<WPARAM>(ps.font), TRUE);
            SendMessageW(cnb,     WM_SETFONT, reinterpret_cast<WPARAM>(ps.font), TRUE);
        }
        SetFocus(ps.edit);
        SendMessageW(ps.edit, EM_SETSEL, 0, -1);
        MSG msg{};
        while (!ps.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) { PostMessageW(h, WM_COMMAND, IDOK, 0); continue; }
            if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) { PostMessageW(h, WM_COMMAND, IDCANCEL, 0); continue; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (ps.br_bg) DeleteObject(ps.br_bg);
        if (ps.br_list) DeleteObject(ps.br_list);
        if (ps.font) DeleteObject(ps.font);
        if (out_accepted) *out_accepted = ps.accepted;
        return ps.value;
    }

public:
    static constexpr int kMaxSavedActions = 512;

    static bool read_ini_text_file(const wchar_t* path, std::wstring& out, bool* out_file_missing = nullptr) {
        out.clear();
        if (out_file_missing) *out_file_missing = false;
        if (!path || !path[0]) {
            if (out_file_missing) *out_file_missing = true;
            return false;
        }
        HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (out_file_missing && (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)) {
                *out_file_missing = true;
            }
            return false;
        }
        LARGE_INTEGER fsz{};
        if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart <= 0 || fsz.QuadPart > 32LL * 1024 * 1024) {
            CloseHandle(hf);
            return false;
        }
        const DWORD sz = static_cast<DWORD>(fsz.QuadPart);
        std::string raw(sz, '\0');
        DWORD got = 0;
        const BOOL ok = ReadFile(hf, raw.data(), sz, &got, nullptr);
        CloseHandle(hf);
        if (!ok || got == 0) return false;
        const auto* u8 = reinterpret_cast<const uint8_t*>(raw.data());
        if (got >= 2 && u8[0] == 0xFFu && u8[1] == 0xFEu) {
            const size_t wlen = (got - 2) / 2;
            out.resize(wlen);
            if (wlen > 0) std::memcpy(out.data(), u8 + 2, wlen * sizeof(wchar_t));
            return true;
        }
        size_t off = (got >= 3 && u8[0] == 0xEFu && u8[1] == 0xBBu && u8[2] == 0xBFu) ? 3u : 0u;
        const int src_len = static_cast<int>(got - off);
        if (src_len <= 0) return true;
        int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data() + off, src_len, nullptr, 0);
        UINT cp = CP_UTF8;
        DWORD fl = MB_ERR_INVALID_CHARS;
        if (n <= 0) {
            cp = CP_ACP;
            fl = 0;
            n = MultiByteToWideChar(cp, fl, raw.data() + off, src_len, nullptr, 0);
        }
        if (n <= 0) return false;
        out.resize(static_cast<size_t>(n));
        MultiByteToWideChar(cp, fl, raw.data() + off, src_len, out.data(), n);
        return true;
    }

    using FastIniMap = std::unordered_map<std::wstring, std::unordered_map<std::wstring, std::wstring>>;

    static FastIniMap parse_ini_text(const std::wstring& text) {
        FastIniMap sections;
        std::wstring cur_sec;
        auto trim_w = [](const std::wstring& s) -> std::wstring {
            size_t a = 0, b = s.size();
            while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
            while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
            return s.substr(a, b - a);
        };
        size_t pos = 0;
        const size_t len = text.size();
        while (pos < len) {
            size_t nl = text.find(L'\n', pos);
            if (nl == std::wstring::npos) nl = len;
            std::wstring line = trim_w(text.substr(pos, nl - pos));
            pos = (nl < len) ? (nl + 1) : len;
            if (line.empty() || line[0] == L';' || line[0] == L'#') continue;
            if (line.front() == L'[' && line.back() == L']' && line.size() >= 2) {
                cur_sec = actions_dsl::lower_w(trim_w(line.substr(1, line.size() - 2)));
                continue;
            }
            const size_t eq = line.find(L'=');
            if (eq == std::wstring::npos || cur_sec.empty()) continue;
            std::wstring key = actions_dsl::lower_w(trim_w(line.substr(0, eq)));
            std::wstring val = trim_w(line.substr(eq + 1));
            if (val.size() >= 2 && ((val.front() == L'"' && val.back() == L'"') ||
                                    (val.front() == L'\'' && val.back() == L'\''))) {
                val = val.substr(1, val.size() - 2);
            }
            if (!key.empty()) sections[cur_sec][std::move(key)] = std::move(val);
        }
        return sections;
    }

    static bool read_ini_auto_imported_flag(const wchar_t* path) {
        std::wstring txt;
        if (!read_ini_text_file(path, txt)) return false;
        const auto ini = parse_ini_text(txt);
        auto sit = ini.find(L"meta");
        if (sit == ini.end()) return false;
        auto kit = sit->second.find(L"auto_imported");
        return (kit != sit->second.end() && std::wcstol(kit->second.c_str(), nullptr, 10) != 0);
    }

    static std::vector<ExpandedAutoAction> load_actions_from_ini(const wchar_t* path, bool* out_file_missing = nullptr) {
        std::vector<ExpandedAutoAction> out;
        std::wstring txt;
        if (!read_ini_text_file(path, txt, out_file_missing)) return out;
        const auto ini = parse_ini_text(txt);
        auto get_str = [&](const std::wstring& sec, const std::wstring& key) -> std::wstring {
            auto sit = ini.find(sec);
            if (sit == ini.end()) return {};
            auto kit = sit->second.find(key);
            return (kit != sit->second.end()) ? kit->second : std::wstring{};
        };
        auto get_int = [&](const std::wstring& sec, const std::wstring& key, int def_val) -> int {
            auto sit = ini.find(sec);
            if (sit == ini.end()) return def_val;
            auto kit = sit->second.find(key);
            if (kit == sit->second.end() || kit->second.empty()) return def_val;
            return static_cast<int>(std::wcstol(kit->second.c_str(), nullptr, 10));
        };

        const int n = get_int(L"meta", L"count", 0);
        if (n <= 0 || n > kMaxSavedActions) return out;
        out.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            const std::wstring sec = L"action_" + std::to_wstring(i);
            ExpandedAutoAction a;
            a.name = get_str(sec, L"name");
            if (a.name.empty()) continue;
            a.description         = get_str(sec, L"desc");
            a.enabled             = get_int(sec, L"enabled", 1) != 0;
            a.single_undo_default = get_int(sec, L"single_undo", 1) != 0;
            a.skip_on_error       = get_int(sec, L"skip_err", 0) != 0;
            a.trigger             = static_cast<ActionTriggerKind>(get_int(sec, L"trigger", 0));
            a.hotkey              = get_str(sec, L"hotkey");
            const int bcnt = std::clamp(get_int(sec, L"blocks", 0), 0, 256);
            a.blocks.reserve(static_cast<size_t>(bcnt));
            for (int j = 0; j < bcnt; ++j) {
                const std::wstring pfx = L"b" + std::to_wstring(j) + L"_";
                ActionBlock b{};
                b.kind       = static_cast<ActionBlockKind>(get_int(sec, pfx + L"kind", 0));
                b.indent     = get_int(sec, pfx + L"indent", 0);
                b.exact_case = get_int(sec, pfx + L"exact", 0) != 0;
                b.recorded   = get_int(sec, pfx + L"rec", 0) != 0;
                b.lhs        = get_str(sec, pfx + L"lhs");
                b.op         = get_str(sec, pfx + L"op");
                b.rhs        = get_str(sec, pfx + L"rhs");
                a.blocks.push_back(std::move(b));
            }
            out.push_back(std::move(a));
        }
        return out;
    }

    // Fast single-write atomic UTF-16LE INI writer (< 1 ms vs ~800 ms for 120+ WritePrivateProfileStringW calls!).
    static bool save_actions_to_ini(const std::vector<ExpandedAutoAction>& acts, const wchar_t* path,
                                    bool mark_auto_imported = false) {
        if (!path || !path[0]) return false;
        if (acts.size() > static_cast<size_t>(kMaxSavedActions)) return false; // Never silently truncate actions!
        for (const auto& a : acts) {
            if (a.blocks.size() > 256u) return false; // Never silently truncate blocks!
        }
        const bool keep_auto_imported = mark_auto_imported || read_ini_auto_imported_flag(path);
        const size_t save_cnt = acts.size();

        std::wstring buf;
        buf.reserve(4096 + save_cnt * 512);
        buf.push_back(static_cast<wchar_t>(0xFEFFu)); // UTF-16LE BOM

        auto append_kv = [&](const wchar_t* k, const std::wstring& raw_val) {
            buf.append(k);
            buf.push_back(L'=');
            std::wstring clean;
            clean.reserve(raw_val.size());
            for (wchar_t ch : raw_val) {
                clean.push_back((ch == L'\r' || ch == L'\n') ? L' ' : ch);
            }
            const bool need_q = !clean.empty() &&
                                (clean.front() == L' ' || clean.front() == L'\t' ||
                                 clean.front() == L'"' || clean.front() == L'\'' ||
                                 clean.back()  == L' ' || clean.back()  == L'\t' ||
                                 clean.back()  == L'"' || clean.back()  == L'\'');
            if (need_q) buf.push_back(L'"');
            buf.append(clean);
            if (need_q) buf.push_back(L'"');
            buf.append(L"\r\n");
        };
        auto append_kv_int = [&](const wchar_t* k, int64_t v) {
            wchar_t num[32]{};
            std::swprintf(num, 32, L"%lld", static_cast<long long>(v));
            buf.append(k);
            buf.push_back(L'=');
            buf.append(num);
            buf.append(L"\r\n");
        };

        buf.append(L"[meta]\r\n");
        append_kv_int(L"count", static_cast<int64_t>(save_cnt));
        if (keep_auto_imported) {
            append_kv_int(L"auto_imported", 1);
        }
        for (size_t i = 0; i < save_cnt; ++i) {
            const auto& a = acts[i];
            buf.append(L"\r\n[action_");
            buf.append(std::to_wstring(i));
            buf.append(L"]\r\n");
            append_kv(L"name", a.name);
            append_kv(L"desc", a.description);
            append_kv_int(L"enabled",     a.enabled ? 1 : 0);
            append_kv_int(L"single_undo", a.single_undo_default ? 1 : 0);
            append_kv_int(L"skip_err",    a.skip_on_error ? 1 : 0);
            append_kv_int(L"trigger",     static_cast<int64_t>(a.trigger));
            append_kv(L"hotkey", a.hotkey);
            const size_t b_cnt = std::min<size_t>(a.blocks.size(), 256u);
            append_kv_int(L"blocks",      static_cast<int64_t>(b_cnt));
            for (size_t j = 0; j < b_cnt; ++j) {
                const auto& b = a.blocks[j];
                wchar_t k[32]{};
                std::swprintf(k, 32, L"b%u_kind",   static_cast<unsigned>(j)); append_kv_int(k, static_cast<int64_t>(b.kind));
                std::swprintf(k, 32, L"b%u_indent", static_cast<unsigned>(j)); append_kv_int(k, b.indent);
                if (b.exact_case) {
                    std::swprintf(k, 32, L"b%u_exact", static_cast<unsigned>(j)); append_kv_int(k, 1);
                }
                if (b.recorded) {
                    std::swprintf(k, 32, L"b%u_rec", static_cast<unsigned>(j)); append_kv_int(k, 1);
                }
                std::swprintf(k, 32, L"b%u_lhs", static_cast<unsigned>(j)); append_kv(k, b.lhs);
                std::swprintf(k, 32, L"b%u_op",  static_cast<unsigned>(j)); append_kv(k, b.op);
                std::swprintf(k, 32, L"b%u_rhs", static_cast<unsigned>(j)); append_kv(k, b.rhs);
            }
        }

        const size_t total_bytes = buf.size() * sizeof(wchar_t);
        if (total_bytes > 32ULL * 1024 * 1024) return false;
        const DWORD byte_len = static_cast<DWORD>(total_bytes);
        const std::wstring tmp_path = std::wstring(path) + L".tmp";
        const std::wstring bak_path = std::wstring(path) + L".bak";
        auto write_all = [&](const wchar_t* target) -> bool {
            HANDLE hf = CreateFileW(target, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf == INVALID_HANDLE_VALUE) return false;
            DWORD written = 0;
            BOOL ok = WriteFile(hf, buf.data(), byte_len, &written, nullptr);
            if (ok && written == byte_len) ok = FlushFileBuffers(hf);
            CloseHandle(hf);
            return ok && written == byte_len;
        };
        if (!write_all(tmp_path.c_str())) {
            DeleteFileW(tmp_path.c_str());
            return false; // Never truncate live library with CREATE_ALWAYS on failed temp write!
        }
        const DWORD dst_attr = GetFileAttributesW(path);
        if (dst_attr != INVALID_FILE_ATTRIBUTES) {
            if (!ReplaceFileW(path, tmp_path.c_str(), bak_path.c_str(),
                              REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) {
                const DWORD rerr = GetLastError();
                if (rerr == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2 &&
                    GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES &&
                    GetFileAttributesW(bak_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    // Recover original file from backup if ReplaceFileW moved it aside before failing.
                    MoveFileExW(bak_path.c_str(), path, MOVEFILE_REPLACE_EXISTING);
                }
                DeleteFileW(tmp_path.c_str());
                return false;
            }
        } else if (GetLastError() == ERROR_FILE_NOT_FOUND) {
            if (!MoveFileExW(tmp_path.c_str(), path, 0)) {
                DeleteFileW(tmp_path.c_str());
                return false;
            }
        } else {
            DeleteFileW(tmp_path.c_str());
            return false;
        }
        // Flush Win32 private-profile cache so any external GetPrivateProfile* caller reads fresh data!
        WritePrivateProfileStringW(nullptr, nullptr, nullptr, path);
        return true;
    }

private:
    void ensure_msg_window() noexcept {
        HWND cur = msg_hwnd_.load(std::memory_order_acquire);
        if (cur && IsWindow(cur)) return;
        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboExpandedActionsMsg_%p",
                          reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::msg_wnd_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &ExpandedAutoActionsEngine::msg_wnd_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        HWND h = CreateWindowExW(0, kCls, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), this);
        if (h) msg_hwnd_.store(h, std::memory_order_release);
    }

    void handle_trigger_on_ui(ActionTriggerKind kind) {
        if (kind == ActionTriggerKind::OnLayerSelected) {
            pending_layer_trigger_.store(false, std::memory_order_release);
            if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) {
                HWND mh = msg_hwnd_.load(std::memory_order_acquire);
                if (mh) SetTimer(mh, 1, 25, nullptr);
                return;
            }
        }
        std::vector<size_t> to_run;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            if (kind == ActionTriggerKind::OnLayerSelected && manual_override_active_) return;
            for (size_t i = 0; i < actions_.size(); ++i) {
                if (actions_[i].enabled && actions_[i].trigger == kind) to_run.push_back(i);
            }
        }
        for (size_t idx : to_run) {
            run_action_by_index(idx, kind == ActionTriggerKind::ManualHotkey, true);
        }
    }

    void refresh_key_trigger_flags_locked() noexcept {
        bool any_k = false, any_hold = false, any_ev = false;
        for (const auto& a : actions_) {
            if (!a.enabled) continue;
            if (is_key_trigger_kind(a.trigger)) any_k = true;
            if (a.trigger == ActionTriggerKind::OnKeyHold || a.trigger == ActionTriggerKind::OnKeyEvent) any_hold = true;
            if (a.trigger == ActionTriggerKind::OnKeyEvent) any_ev = true;
        }
        has_key_trigger_actions_.store(any_k, std::memory_order_release);
        has_key_hold_actions_.store(any_hold, std::memory_order_release);
        has_key_event_actions_.store(any_ev, std::memory_order_release);
    }

    void clear_tracked_keys() noexcept {
        {
            std::lock_guard<std::mutex> lk(key_mtx_);
            for (auto& ks : key_slots_) {
                ks.down_tick  = 0;
                ks.hold_fired = false;
            }
            pending_key_events_.clear();
            active_shortcut_keys_.clear();
            pending_shortcut_key_events_.clear();
            last_keydown_vk_   = 0;
            last_keydown_tick_ = 0;
        }
        HWND mh = msg_hwnd_.load(std::memory_order_acquire);
        if (mh && IsWindow(mh)) KillTimer(mh, kTimerKeyHold);
    }

    std::wstring collect_held_keys_string_locked() const {
        std::wstring out;
        auto append_name = [&](const std::wstring& n) {
            if (n.empty()) return;
            if (!out.empty()) out += L", ";
            out += n;
        };
        if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) append_name(L"Ctrl");
        if ((GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0) append_name(L"Shift");
        if ((GetAsyncKeyState(VK_MENU)    & 0x8000) != 0) append_name(L"Alt");
        for (UINT vk = 1; vk < 256; ++vk) {
            if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU ||
                vk == VK_LCONTROL || vk == VK_RCONTROL ||
                vk == VK_LSHIFT || vk == VK_RSHIFT ||
                vk == VK_LMENU || vk == VK_RMENU) continue;
            if (key_slots_[vk].down_tick != 0) {
                append_name(actions_dsl::vk_to_key_name(vk));
            }
        }
        return out;
    }

    actions_dsl::KeyEventSnapshot build_key_snapshot_locked(
        UINT           vk,
        const wchar_t* state_str,
        uint64_t       hold_ms,
        uint32_t       taps,
        bool           is_held,
        bool           was_tap,
        bool           is_repeat
    ) const {
        actions_dsl::KeyEventSnapshot snap{};
        snap.vk        = vk;
        snap.key_name  = actions_dsl::vk_to_key_name(vk);
        snap.state     = state_str ? state_str : L"none";
        snap.hold_ms   = hold_ms;
        snap.tap_count = taps;
        snap.is_held   = is_held;
        snap.was_tap   = was_tap;
        snap.is_repeat = is_repeat;
        snap.ctrl      = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        snap.shift     = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0;
        snap.alt       = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
        snap.combo     = actions_dsl::format_key_combo(snap.key_name, snap.ctrl, snap.shift, snap.alt);
        snap.held_keys = collect_held_keys_string_locked();
        return snap;
    }

    actions_dsl::KeyEventSnapshot build_shortcut_snapshot_locked(
        const ActiveShortcutKey& ak,
        const wchar_t*           state_str,
        uint64_t                 hold_ms,
        bool                     is_held,
        bool                     was_tap,
        bool                     is_repeat
    ) const {
        actions_dsl::KeyEventSnapshot snap{};
        snap.vk        = ak.vk;
        snap.key_name  = actions_dsl::vk_to_key_name(ak.vk);
        snap.state     = state_str ? state_str : L"none";
        snap.hold_ms   = hold_ms;
        snap.tap_count = (ak.tap_count > 0u) ? ak.tap_count : 1u;
        snap.is_held   = is_held;
        snap.was_tap   = was_tap;
        snap.is_repeat = is_repeat;
        snap.ctrl      = ak.ctrl;
        snap.shift     = ak.shift;
        snap.alt       = ak.alt;
        snap.combo     = actions_dsl::format_key_combo(snap.key_name, snap.ctrl, snap.shift, snap.alt);
        snap.held_keys = collect_held_keys_string_locked();
        return snap;
    }

    void dispatch_key_event_snapshot(ActionTriggerKind kind, const actions_dsl::KeyEventSnapshot& snap) {
        std::vector<size_t> to_run;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (size_t i = 0; i < actions_.size(); ++i) {
                if (!actions_[i].enabled) continue;
                const auto tr = actions_[i].trigger;
                if (tr == kind || tr == ActionTriggerKind::OnKeyEvent) {
                    to_run.push_back(i);
                }
            }
        }
        for (size_t idx : to_run) {
            run_action_by_index(idx, false, true, &snap);
        }
    }

    void handle_key_triggers_on_ui() {
        std::vector<std::pair<ActionTriggerKind, actions_dsl::KeyEventSnapshot>> batch;
        std::vector<std::pair<size_t, actions_dsl::KeyEventSnapshot>>            sh_batch;
        {
            std::lock_guard<std::mutex> lk(key_mtx_);
            batch.swap(pending_key_events_);
            sh_batch.swap(pending_shortcut_key_events_);
        }
        for (const auto& item : batch) {
            dispatch_key_event_snapshot(item.first, item.second);
        }
        for (const auto& item : sh_batch) {
            run_action_by_index(item.first, true, true, &item.second);
        }
    }

    void on_key_hold_timer_tick(HWND hwnd) {
        const uint64_t now = GetTickCount64();
        std::vector<actions_dsl::KeyEventSnapshot>                    hold_snaps;
        std::vector<std::pair<size_t, actions_dsl::KeyEventSnapshot>> shortcut_runs;
        bool any_still_down = false;
        {
            std::lock_guard<std::mutex> lk(key_mtx_);
            if (has_key_hold_actions_.load(std::memory_order_relaxed)) {
                for (UINT vk = 1; vk < 256; ++vk) {
                    auto& ks = key_slots_[vk];
                    if (ks.down_tick == 0) continue;
                    // Reconcile against live async key state so keys released outside CSP never stick!
                    if ((GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) == 0) {
                        ks.down_tick  = 0;
                        ks.hold_fired = false;
                        continue;
                    }
                    any_still_down = true;
                    const uint64_t elapsed = (now >= ks.down_tick) ? (now - ks.down_tick) : 0ULL;
                    if (!ks.hold_fired && elapsed >= kKeyHoldMs) {
                        ks.hold_fired = true;
                        hold_snaps.push_back(build_key_snapshot_locked(vk, L"hold", elapsed, ks.tap_count, true, false, false));
                    }
                }
            }
            // Drive hold / long_hold / physical-release safety net for CSP-shortcut-bound key-state actions!
            for (auto it = active_shortcut_keys_.begin(); it != active_shortcut_keys_.end(); ) {
                const uint64_t elapsed = (now >= it->down_tick) ? (now - it->down_tick) : 0ULL;
                if ((GetAsyncKeyState(static_cast<int>(it->vk)) & 0x8000) == 0) {
                    const bool sh_held = it->hold_fired || (elapsed >= kKeyHoldMs);
                    const bool sh_tap  = !sh_held;
                    shortcut_runs.push_back({ it->action_idx,
                        build_shortcut_snapshot_locked(*it, L"up", elapsed, sh_held, sh_tap, false) });
                    it = active_shortcut_keys_.erase(it);
                    continue;
                }
                any_still_down = true;
                if (!it->hold_fired && elapsed >= kKeyHoldMs) {
                    it->hold_fired = true;
                    shortcut_runs.push_back({ it->action_idx,
                        build_shortcut_snapshot_locked(*it, L"hold", elapsed, true, false, false) });
                } else if (it->wants_long_hold && !it->long_hold_fired && elapsed >= kKeyLongHoldMs) {
                    it->long_hold_fired = true;
                    shortcut_runs.push_back({ it->action_idx,
                        build_shortcut_snapshot_locked(*it, L"long_hold", elapsed, true, false, false) });
                }
                ++it;
            }
        }
        if (!any_still_down) {
            KillTimer(hwnd, kTimerKeyHold);
        }
        for (const auto& snap : hold_snaps) {
            dispatch_key_event_snapshot(ActionTriggerKind::OnKeyHold, snap);
        }
        for (const auto& item : shortcut_runs) {
            run_action_by_index(item.first, true, true, &item.second);
        }
    }

    static LRESULT CALLBACK msg_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return msg_wnd_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT msg_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<ExpandedAutoActionsEngine*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && msg == kMsgFireTrigger) {
            self->handle_trigger_on_ui(static_cast<ActionTriggerKind>(wp));
            return 0;
        }
        if (self && msg == kMsgFireKeyTrigger) {
            self->handle_key_triggers_on_ui();
            return 0;
        }
        if (self && msg == kMsgSyncTimelineParity) {
            self->pending_parity_sync_.store(false, std::memory_order_release);
            self->sync_timeline_to_layer_selection_on_ui_thread(
                self->parity_enabled_.load(std::memory_order_acquire)
            );
            return 0;
        }
        if (self && msg == kMsgShowToast) {
            self->show_toast_on_ui();
            return 0;
        }
        if (self && msg == WM_TIMER && wp == kTimerLayerTrigger) {
            KillTimer(hwnd, kTimerLayerTrigger);
            self->handle_trigger_on_ui(ActionTriggerKind::OnLayerSelected);
            return 0;
        }
        if (self && msg == WM_TIMER && wp == kTimerTimelineParity) {
            KillTimer(hwnd, kTimerTimelineParity);
            self->sync_timeline_to_layer_selection_on_ui_thread(
                self->parity_enabled_.load(std::memory_order_acquire)
            );
            return 0;
        }
        if (self && msg == WM_TIMER && wp == kTimerKeyHold) {
            self->on_key_hold_timer_tick(hwnd);
            return 0;
        }
        if (self && msg == WM_TIMER && wp == kTimerRecorderPoll) {
            self->rec_flush_pending();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    struct ScriptDocEntry {
        const wchar_t* category;
        const wchar_t* title;
        const wchar_t* syntax;
        const wchar_t* desc;
        const wchar_t* full_doc;
        const wchar_t* snippet;
        COLORREF       accent;
    };

    static const ScriptDocEntry* get_script_docs(int& out_count) noexcept {
        static constexpr ScriptDocEntry kDocs[] = {
            { L"GUIDE", L"Quick Start & Syntax Rules",
              L"Indentation (2 spaces) defines nested blocks; # starts a comment",
              L"Core formatting, quoting, execution limits, ESC abort, and Shortcut Settings binding.",
              L"QUICK START & SYNTAX RULES\r\n"
              L"========================================\r\n"
              L"Actions+ scripts are line-based and 100% interchangeable with Visual Blocks:\r\n"
              L"switching between Blocks and Script preserves every step.\r\n\r\n"
              L"CORE RULES:\r\n"
              L"  1. One command per line. Blank lines and # comments are ignored.\r\n"
              L"  2. Indentation (2 spaces per level) nests steps inside containers:\r\n"
              L"     if, elif, else, for_each_layer, for_each_frame, repeat, while, undo_group.\r\n"
              L"  3. Wrap text arguments containing spaces in double quotes \"...\".\r\n"
              L"  4. Reference any variable anywhere inside text or expressions with $name\r\n"
              L"     (e.g. $layer.name, $frame, $my_var).\r\n"
              L"  5. Matching is case-insensitive by default. Append exact_case=1 to any\r\n"
              L"     if / elif / while / find_layer line for strict case matching.\r\n\r\n"
              L"SAFETY & SHORTCUTS:\r\n"
              L"  - Press ESC anytime during execution to abort immediately.\r\n"
              L"  - Step cap: 10,000 steps per run (prevents infinite loops).\r\n"
              L"  - Bind any action to a CSP keyboard shortcut via:\r\n"
              L"    File -> Shortcut Settings -> Auto actions -> Turbo+ Actions.\r\n\r\n"
              L"EXAMPLE:\r\n"
              L"  # Find Shadow Fill anywhere in document and switch to fill pen\r\n"
              L"  find_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\n"
              L"  select_subtool \"LO Pen Fill\"\r\n"
              L"  log \"Ready to paint on $layer.name\"",
              L"# Quick starter script\r\nfind_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\nselect_subtool \"LO Pen Fill\"",
              RGB(0x52, 0xB7, 0x88) },

            { L"GUIDE", L"Built-in Variables & $Interpolation",
              L"$layer.name  $layer.parent_name  $layer.kind  $layer.is_empty  $frame",
              L"All built-in live CSP context variables and how $var substitution works.",
              L"BUILT-IN VARIABLES & $INTERPOLATION\r\n"
              L"========================================\r\n"
              L"At the start of every run (and after every find_layer or for_each_layer step),\r\n"
              L"Actions+ automatically refreshes these variables from CSP's active document:\r\n\r\n"
              L"LAYER VARIABLES:\r\n"
              L"  layer.name         Current layer's exact name (e.g. \"Shadow Fill\")\r\n"
              L"  layer.parent_name  Immediate parent folder name (\"\" if top-level)\r\n"
              L"  layer.kind         Layer type: Raster, Vector, Folder, 3D, Text, Paper, etc.\r\n"
              L"  layer.color_tag    Palette color tag: No Tag, Red, Orange, Yellow, Green,\r\n"
              L"                     Blue, Purple\r\n"
              L"  layer.opacity      Opacity percentage as a number (0..100)\r\n"
              L"  layer.blend        Blend mode name (Normal, Multiply, Screen, Overlay, ...)\r\n"
              L"  layer.visible / locked / lock_alpha / clipped / reference / draft\r\n"
              L"  layer.layer_color / has_mask / mask_enabled / mask_linked / editing_mask\r\n"
              L"  layer.is_empty / has_pixels / is_folder / in_anim_folder\r\n\r\n"
              L"SELECTED TOOL & TOOL SETTINGS VARIABLES:\r\n"
              L"  tool.name          Active sub-tool name (e.g. \"LO Pen\", \"G-pen\")\r\n"
              L"  tool.group         Sub-tool group name\r\n"
              L"  tool.category      Top-level tool category (Pen, Eraser, Fill, Brush, ...)\r\n"
              L"  tool.brush_size / opacity / anti_alias / stabilization / density\r\n"
              L"  tool.color_mixing / post_correction / vector_eraser / erase_all_layers\r\n"
              L"  tool.enable_snap / do_not_exceed_ref / dual_brush\r\n"
              L"  tool.refer_multiple / close_gap / area_scaling / tolerance\r\n"
              L"  color.slot (Main/Sub/Transparent)  color.is_transparent\r\n\r\n"
              L"CANVAS & TIMELINE VARIABLES:\r\n"
              L"  canvas.has_selection   timeline.is_playing   timeline.frame\r\n"
              L"  timeline.loop_play     timeline.temp_loop_active\r\n\r\n"
              L"LOOP & USER VARIABLES:\r\n"
              L"  frame              Current frame number inside for_each_frame\r\n"
              L"  $any_var           Any custom variable created with 'set' or 'prompt'\r\n\r\n"
              L"HOW TO USE THEM:\r\n"
              L"  - As the <subject> of if/elif/while: write WITHOUT $, e.g.:\r\n"
              L"      if layer.name contains \"Shadow\"\r\n"
              L"  - Inside strings, RHS values, or expressions: prefix WITH $, e.g.:\r\n"
              L"      log \"Layer $layer.name inside $layer.parent_name ($layer.kind)\"\r\n"
              L"      find_layer contains \"$target_name\" \"document|closest|skip\"",
              L"if layer.parent_name contains \"Char\"\r\n  log \"Working on $layer.name ($layer.kind) in $layer.parent_name\"",
              RGB(0xD8, 0xB4, 0x58) },

            { L"GUIDE", L"Operators & Math Expressions",
              L"contains | equals | any_of | wildcard | regex | > | < | + - * /",
              L"Complete reference of all 13 match operators and numeric expression math.",
              L"MATCH OPERATORS (for if, elif, while, find_layer)\r\n"
              L"========================================\r\n"
              L"TEXT OPERATORS (case-insensitive unless exact_case=1 is added):\r\n"
              L"  contains       True if subject contains value anywhere.\r\n"
              L"                 Ex: if layer.name contains \"Shadow\"\r\n"
              L"  not_contains   True if subject does NOT contain value.\r\n"
              L"                 Ex: if layer.name not_contains \"Draft\"\r\n"
              L"  equals         Exact full-string match.\r\n"
              L"                 Ex: if layer.kind equals \"Vector\"\r\n"
              L"  not_equals     True when strings differ.\r\n"
              L"  starts_with    True if subject begins with value.\r\n"
              L"                 Ex: if layer.name starts_with \"FX_\"\r\n"
              L"  ends_with      True if subject ends with value.\r\n"
              L"                 Ex: if layer.name ends_with \"_mask\"\r\n"
              L"  any_of         Comma-separated list; matches if ANY entry is found.\r\n"
              L"                 Ex: if layer.name any_of \"Line, Ink, Pen\"\r\n"
              L"  wildcard       Simple glob patterns: * (any chars) and ? (1 char).\r\n"
              L"                 Ex: if layer.name wildcard \"Shot*_BG?\"\r\n"
              L"  regex          Full ECMAScript regular expression match.\r\n"
              L"                 Ex: if layer.name regex \"^Cel_[0-9]+$\"\r\n\r\n"
              L"BOOLEAN & NUMERIC OPERATORS:\r\n"
              L"  is_true        True for \"true\", \"1\", \"yes\", or non-zero number.\r\n"
              L"  is_false       True for \"false\", \"0\", \"no\", or empty string.\r\n"
              L"  >  <  >=  <=   Numeric comparison (e.g. if layer.opacity < \"50\").\r\n\r\n"
              L"ARITHMETIC & STRING FUNCTIONS IN 'set' / EXPRESSIONS:\r\n"
              L"  Supports +, -, *, / with numbers and $variables:\r\n"
              L"    set next_op = $layer.opacity - 15\r\n"
              L"    set i = $i + 1\r\n"
              L"  Built-in functions: lower(s), upper(s), trim(s), len(s), pad(s, w),\r\n"
              L"    replace(s, from, to), regex_replace(s, rx, to),\r\n"
              L"    shift_cel_name(name, delta[, min])  (alias: cel_shift)\r\n"
              L"    Ex: set next_cel = shift_cel_name($layer.name, 1)  # 1a -> 2a, 3b -> 4b",
              L"if layer.name wildcard \"*Shadow*\"\r\n  if layer.opacity > \"50\"\r\n    layer_op opacity = \"50\"",
              RGB(0xD8, 0xB4, 0x58) },

            { L"CONTROL FLOW", L"if — Conditional Branch",
              L"if <subject> <op> \"<value>\" [exact_case=1]",
              L"Runs indented steps below only when the condition evaluates to true.",
              L"if <subject> <op> \"<value>\" [exact_case=1]\r\n"
              L"========================================\r\n"
              L"Evaluates a condition against a built-in variable (layer.name, layer.kind,\r\n"
              L"layer.parent_name, layer.opacity, layer.is_empty, etc.) or custom variable.\r\n"
              L"All following lines indented deeper than the 'if' run when true.\r\n\r\n"
              L"PARAMETERS:\r\n"
              L"  <subject>     Variable name (without $) or literal value.\r\n"
              L"  <op>          contains, not_contains, equals, not_equals, starts_with,\r\n"
              L"                ends_with, any_of, wildcard, regex, is_true, is_false,\r\n"
              L"                >, <, >=, <=.\r\n"
              L"  \"<value>\"     Comparison target (may contain $variables).\r\n"
              L"  exact_case=1  Optional flag at end of line for case-sensitive matching.\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Example 1: Auto-switch tool on lineart layers\r\n"
              L"  if layer.name any_of \"Line, Ink, Outline\"\r\n"
              L"    select_subtool \"G-Pen\"\r\n\r\n"
              L"  # Example 2: Case-sensitive prefix check + nested condition\r\n"
              L"  if layer.name starts_with \"SH_\" exact_case=1\r\n"
              L"    if layer.kind equals \"Raster\"\r\n"
              L"      layer_op blend = \"Multiply\"\r\n"
              L"      layer_op opacity = \"65\"\r\n\r\n"
              L"  # Example 3: Compound logic (AND / OR / XOR / AND NOT / NAND / NOR)\r\n"
              L"  if tool.name contains \"Pen\"\r\n"
              L"  and layer.visible is_true \"\"\r\n"
              L"  and_not layer.locked is_true \"\"\r\n"
              L"    layer_op lock_alpha = \"true\"\r\n\r\n"
              L"  # Example 4: Exclusive OR (exactly one toggle is ON)\r\n"
              L"  if layer.lock_alpha is_true \"\"\r\n"
              L"  xor layer.clipped is_true \"\"\r\n"
              L"    log \"Exactly one of Lock Alpha / Clip is ON\"\r\n\r\n"
              L"BOOLEAN COMBINERS (same indent right below if / elif / while):\r\n"
              L"  and <cond>      Both previous result AND this check are true\r\n"
              L"  or <cond>       Either previous result OR this check is true\r\n"
              L"  xor <cond>      Exclusive OR: exactly ONE side is true\r\n"
              L"  and_not <cond>  Previous is true AND this check is false\r\n"
              L"  nand <cond>     NOT both true\r\n"
              L"  nor <cond>      Neither side is true",
              L"if tool.name contains \"Pen\"\r\nand layer.name contains \"Line\"\r\n  layer_op lock_alpha = \"true\"",
              RGB(0xB4, 0x7A, 0xE6) },

            { L"CONTROL FLOW", L"elif / else — Fallback Branches",
              L"elif <subject> <op> \"<value>\"  /  else",
              L"Chained alternative branches placed at the exact same indent as their 'if'.",
              L"elif <subject> <op> \"<value>\" [exact_case=1]\r\n"
              L"else\r\n"
              L"========================================\r\n"
              L"Follows an 'if' (or previous 'elif') at the EXACT SAME INDENT LEVEL.\r\n"
              L"Only the first matching branch in the chain executes; all later elif/else\r\n"
              L"branches are skipped.\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Layer-triggered sub-tool rule chain (set Trigger: When I select a layer)\r\n"
              L"  if layer.name any_of \"Line, Ink, Clean\"\r\n"
              L"    select_subtool \"LO Pen\"\r\n"
              L"  elif layer.name contains \"Shadow\"\r\n"
              L"    select_subtool \"LO Pen Fill\"\r\n"
              L"  elif layer.name wildcard \"*Sketch*\"\r\n"
              L"    select_subtool \"Pencil\"\r\n"
              L"  elif layer.kind equals \"Vector\"\r\n"
              L"    select_subtool \"Vector Eraser\"\r\n"
              L"  else\r\n"
              L"    select_subtool \"G-Pen\"\r\n\r\n"
              L"GOTCHA:\r\n"
              L"  Make sure 'elif' and 'else' have the EXACT same leading spaces as 'if'.\r\n"
              L"  An indented 'else' becomes part of the inner block instead!",
              L"if layer.name any_of \"Line, Ink\"\r\n  select_subtool \"LO Pen\"\r\nelif layer.name contains \"Shadow\"\r\n  select_subtool \"LO Pen Fill\"\r\nelse\r\n  select_subtool \"Pencil\"",
              RGB(0xB4, 0x7A, 0xE6) },

            { L"CONTROL FLOW", L"for_each_layer — Layer Loop",
              L"for_each_layer <scope> [kind]",
              L"Iterates over every layer in folder/subtree/document with optional kind filter.",
              L"for_each_layer <scope> [kind]\r\n"
              L"========================================\r\n"
              L"Walks CSP's live layer tree and executes the indented body once for each\r\n"
              L"matching layer. On every iteration, all layer.* variables (layer.name,\r\n"
              L"layer.kind, layer.parent_name, layer.opacity, etc.) and layer_op targets\r\n"
              L"automatically point to the current loop layer!\r\n\r\n"
              L"PARAMETERS:\r\n"
              L"  <scope>   folder   = siblings inside current parent folder\r\n"
              L"            subtree  = current folder and all nested subfolders\r\n"
              L"            document = every layer in the entire active document\r\n"
              L"            selected = all currently selected layers / cels (multi-select!)\r\n"
              L"  [kind]    Optional filter: Raster, Vector, Folder, 3D, Text, Paper\r\n"
              L"            (omit to visit all layer types).\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Example 1: Set every Shadow raster layer in the document to Multiply 60%\r\n"
              L"  undo_group \"Normalize Shadows\"\r\n"
              L"    for_each_layer document Raster\r\n"
              L"      if layer.name contains \"Shadow\"\r\n"
              L"        layer_op blend = \"Multiply\"\r\n"
              L"        layer_op opacity = \"60\"\r\n\r\n"
              L"  # Example 2: Lock all lineart layers inside current folder\r\n"
              L"  for_each_layer folder\r\n"
              L"    if layer.name any_of \"Line, Ink\"\r\n"
              L"      layer_op lock_layer = \"true\"",
              L"for_each_layer folder Raster\r\n  if layer.name contains \"Shadow\"\r\n    layer_op blend = \"Multiply\"\r\n    layer_op opacity = \"60\"",
              RGB(0x4E, 0xA8, 0xDE) },

            { L"CONTROL FLOW", L"for_each_frame — Timeline Loop",
              L"for_each_frame <start> <end>",
              L"Steps through timeline frames from start to end, setting $frame each pass.",
              L"for_each_frame <start> <end>\r\n"
              L"========================================\r\n"
              L"Repeats the indented body for each integer frame from <start> to <end>\r\n"
              L"(inclusive, capped at 500 frames per loop for safety).\r\n"
              L"Inside the loop, $frame holds the current frame number.\r\n\r\n"
              L"PARAMETERS:\r\n"
              L"  <start>   First frame number (literal or $variable).\r\n"
              L"  <end>     Last frame number (literal or $variable).\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Example 1: Walk frames 1..24 and log each frame\r\n"
              L"  for_each_frame 1 24\r\n"
              L"    timeline jump $frame\r\n"
              L"    log \"Processed frame $frame\"\r\n\r\n"
              L"  # Example 2: Ask the user for start & end frames\r\n"
              L"  prompt f_start \"Start frame?\" \"1\"\r\n"
              L"  prompt f_end \"End frame?\" \"12\"\r\n"
              L"  for_each_frame $f_start $f_end\r\n"
              L"    timeline jump $frame",
              L"for_each_frame 1 24\r\n  timeline jump $frame\r\n  log \"Frame $frame\"",
              RGB(0x4E, 0xA8, 0xDE) },

            { L"CONTROL FLOW", L"repeat & while — Loops",
              L"repeat <N>   /   while <subject> <op> \"<value>\"",
              L"Fixed-count loop or condition-controlled loop (capped at 500 iterations).",
              L"repeat <N>\r\n"
              L"while <subject> <op> \"<value>\" [exact_case=1]\r\n"
              L"========================================\r\n"
              L"'repeat' runs its indented body N times (supports $variables).\r\n"
              L"'while' keeps repeating its indented body while the condition stays true\r\n"
              L"(guarded at max 500 iterations + ESC abort).\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Example 1: Repeat with a counter variable\r\n"
              L"  set i = 1\r\n"
              L"  repeat 5\r\n"
              L"    log \"Pass #$i\"\r\n"
              L"    set i = $i + 1\r\n\r\n"
              L"  # Example 2: While loop stepping forward 10 times\r\n"
              L"  set step = 0\r\n"
              L"  while step < \"10\"\r\n"
              L"    timeline next\r\n"
              L"    set step = $step + 1",
              L"set i = 1\r\nrepeat 5\r\n  log \"Pass $i\"\r\n  set i = $i + 1",
              RGB(0x4E, 0xA8, 0xDE) },

            { L"CONTROL FLOW", L"undo_group — Single Ctrl+Z Block",
              L"undo_group \"<Label>\"",
              L"Groups all indented steps into one logical undoable batch label.",
              L"undo_group \"<Label>\"\r\n"
              L"========================================\r\n"
              L"Wraps all indented steps inside a named batch block so multi-step edits\r\n"
              L"stay clean and organized in logs and undo workflows.\r\n\r\n"
              L"EXAMPLE:\r\n"
              L"  undo_group \"Prep Shadow Layer\"\r\n"
              L"    find_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\n"
              L"    layer_op blend = \"Multiply\"\r\n"
              L"    layer_op opacity = \"65\"\r\n"
              L"    layer_op clip = \"true\"",
              L"undo_group \"Prep Shadow Layer\"\r\n  layer_op blend = \"Multiply\"\r\n  layer_op opacity = \"65\"",
              RGB(0x52, 0xB7, 0x88) },

            { L"LAYER SEARCH", L"find_layer — Find & Select Layer",
              L"find_layer <op> \"<query>\" \"<scope|pick|missing>\"",
              L"Searches CSP's live active document, selects the best matching layer in UI, and updates $layer.*.",
              L"find_layer <op> \"<query>\" \"<scope|pick|missing>\" [exact_case=1]\r\n"
              L"========================================\r\n"
              L"Searches CSP's active document's live layer tree, selects the matching layer\r\n"
              L"via CSP's native PWCanvasModel::SetCurrentLayer (updating Layer Palette,\r\n"
              L"Canvas, and Timeline), and refreshes all $layer.* variables to that layer!\r\n\r\n"
              L"PARAMETERS:\r\n"
              L"  <op>      contains, not_contains, equals, starts_with, ends_with,\r\n"
              L"            any_of (comma list), wildcard (* and ?), regex.\r\n"
              L"  <query>   Layer name pattern to find (supports $variables).\r\n"
              L"  <scope>   document = search entire active document (recommended!)\r\n"
              L"            folder   = search current parent folder only\r\n"
              L"            subtree  = search current folder + nested children\r\n"
              L"  <pick>    closest  = nearest match to currently selected layer\r\n"
              L"            first    = topmost match in layer stack\r\n"
              L"            last     = bottommost match in layer stack\r\n"
              L"  <missing> skip     = continue remaining steps if not found\r\n"
              L"            stop     = abort action and show error toast if not found\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Example 1: Jump to \"Shadow Fill\" anywhere & switch to fill brush\r\n"
              L"  find_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\n"
              L"  select_subtool \"LO Pen Fill\"\r\n\r\n"
              L"  # Example 2: Find nearest lineart layer in same folder, stop if missing\r\n"
              L"  find_layer any_of \"Line, Ink, Clean\" \"folder|closest|stop\"\r\n"
              L"  select_subtool \"LO Pen\"\r\n\r\n"
              L"  # Example 3: Wildcard search for cel highlight layer\r\n"
              L"  find_layer wildcard \"*Highlight*\" \"document|first|skip\"",
              L"find_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\nselect_subtool \"LO Pen Fill\"",
              RGB(0xE0, 0xA8, 0x48) },

            { L"CSP ACTIONS", L"select_subtool — Switch Sub-Tool",
              L"select_subtool \"<Tool Name>\" [uuid=<32-hex>]",
              L"Switches CSP's active sub-tool by name or exact recorded UUID.",
              L"select_subtool \"<Tool Name>\" [uuid=<32-hex>]\r\n"
              L"========================================\r\n"
              L"Switches Clip Studio Paint directly to the named sub-tool.\r\n"
              L"If uuid=<hex> is present, CSP resolves the exact sub-tool instantly even\r\n"
              L"if multiple sub-tools share similar names; otherwise it searches CSP's\r\n"
              L"live tool tree by name (case-insensitive).\r\n\r\n"
              L"TIP:\r\n"
              L"  Click 'Record', pick your brush in CSP, then click 'Stop' (or use the\r\n"
              L"  'Pick' button in Blocks Mode) to capture the exact name + UUID!\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  select_subtool \"LO Pen Fill\"\r\n"
              L"  select_subtool \"G-Pen\"\r\n"
              L"  select_subtool \"Soft Eraser\"\r\n"
              L"  select_subtool \"$saved_tool\"",
              L"select_subtool \"LO Pen\"",
              RGB(0x64, 0x95, 0xED) },

            { L"CSP ACTIONS", L"restore_prev_tool — Restore Previous Tool",
              L"restore_prev_tool [steps_back] [ignore_modifiers | include_modifiers]",
              L"Switches back to the previously active sub-tool, ignoring temporary Alt/Ctrl/Shift/Space modifier tools by default.",
              L"restore_prev_tool [steps_back] [ignore_modifiers | include_modifiers]\r\n"
              L"========================================\r\n"
              L"Restores the sub-tool that was active before your last tool switch.\r\n"
              L"By default (ignore_modifiers), temporary modifier-key tools like\r\n"
              L"Eyedropper (Alt), Hand (Space), or Object (Ctrl) are skipped so an\r\n"
              L"Alt+Key hold/release hotkey restores your real drawing tool instead of\r\n"
              L"Eyedropper! Pass 'include_modifiers' if you want modifier tools included.\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Spring-loaded Alt+S hold/release Light Table hotkey\r\n"
              L"  if key.state equals \"hold\"\r\n"
              L"    select_subtool \"Light table\"\r\n"
              L"  elif key.state equals \"hold_release\"\r\n"
              L"    restore_prev_tool ignore_modifiers\r\n\r\n"
              L"  # Jump 2 tools back\r\n"
              L"  restore_prev_tool 2",
              L"restore_prev_tool ignore_modifiers",
              RGB(0x5A, 0x8F, 0xE6) },

            { L"CSP ACTIONS", L"layer_op — Modify Layer Properties",
              L"layer_op <property> = \"<value>\"",
              L"Changes blend mode, opacity, visibility, lock, alpha lock, clip, or color tag.",
              L"layer_op <property> = \"<value>\"\r\n"
              L"========================================\r\n"
              L"Edits a property directly on the active layer (or the current layer inside\r\n"
              L"a for_each_layer loop / right after find_layer).\r\n\r\n"
              L"SUPPORTED PROPERTIES & VALUES:\r\n"
              L"  blend       Normal, Multiply, Screen, Overlay, Darken, Lighten,\r\n"
              L"              Color Dodge, Glow Dodge, Add, Add (Glow), Color Burn,\r\n"
              L"              Linear Burn, Soft Light, Hard Light, Difference, Hue,\r\n"
              L"              Saturation, Color, Luminosity, Through\r\n"
              L"  opacity     0 to 100 (supports math/vars like \"$layer.opacity - 10\")\r\n"
              L"  visible     \"true\" / \"false\" (or \"1\" / \"0\")\r\n"
              L"  lock_layer  \"true\" / \"false\" (locks/unlocks layer editing)\r\n"
              L"  lock_alpha  \"true\" / \"false\" (Lock Transparent Pixels)\r\n"
              L"  clip        \"true\" / \"false\" (Clip to Layer Below)\r\n"
              L"  color_tag   None, Red, Orange, Yellow, Green, Blue, Purple, Pink\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  layer_op blend = \"Multiply\"\r\n"
              L"  layer_op opacity = \"65\"\r\n"
              L"  layer_op clip = \"true\"\r\n"
              L"  layer_op lock_alpha = \"true\"\r\n"
              L"  layer_op color_tag = \"Blue\"",
              L"layer_op blend = \"Multiply\"\r\nlayer_op opacity = \"65\"\r\nlayer_op clip = \"true\"",
              RGB(0x64, 0x95, 0xED) },

            { L"CSP ACTIONS", L"shift_cel_names — Increment/Decrement Cel Names",
              L"shift_cel_names <+N|-N> [selected|anim_folder|folder] [min=0|1|none]",
              L"Atomically shifts selected cel names (+/-N) preserving in-between guides (1a, 1b, 3a) & Timeline links.",
              L"shift_cel_names <+N|-N> [selected|anim_folder|folder] [min=0|1|none]\r\n"
              L"========================================\r\n"
              L"Increments or decrements selected animation cel names (or all cels in\r\n"
              L"the active Animation Folder) in ONE single Ctrl+Z Undo step, updating\r\n"
              L"both the Layer Palette and all Timeline cel links simultaneously with\r\n"
              L"zero name collisions and zero duplicate-cel popups.\r\n\r\n"
              L"IN-BETWEEN GUIDE FRAME CONVENTIONS PRESERVED:\r\n"
              L"  1 -> 2        1a -> 2a       1b -> 2b       3a -> 4a\r\n"
              L"  1a1 -> 2a1    1.5 -> 2.5     01a -> 02a     010a (-1) -> 009a\r\n"
              L"  A1a -> A2a    Cut02_3a -> Cut02_4a          1a-1 -> 2a-1\r\n"
              L"  Non-numeric layers (e.g. \"BG\", \"Rough\") are left untouched.\r\n\r\n"
              L"TIP: Works even when you are drawing on a sublayer (e.g. \"Black\" or\r\n"
              L"\"Shadow Fill\") inside a cel folder, or when Shift-selecting across\r\n"
              L"expanded cel folders — it targets the cel folders automatically!\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  shift_cel_names +1 selected\r\n"
              L"  shift_cel_names -1 selected\r\n"
              L"  shift_cel_names -1 selected min=1\r\n"
              L"  shift_cel_names +1 anim_folder",
              L"shift_cel_names +1 selected",
              RGB(0x52, 0xA8, 0x92) },

            { L"CSP ACTIONS", L"csp_cmd & csp_action",
              L"csp_cmd \"<Menu>\"   /   csp_action \"<Set>\" \"<Action>\"",
              L"Invokes a native CSP menu command or stock CSP Auto Action entry.",
              L"csp_cmd \"<Menu Command>\"\r\n"
              L"csp_action \"<Action Set>\" \"<Action Name>\"\r\n"
              L"========================================\r\n"
              L"Records or logs native Clip Studio Paint menu commands and stock Auto\r\n"
              L"Actions inside your workflow.\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  csp_cmd \"New Raster Layer\"\r\n"
              L"  csp_action \"Default\" \"Flatten and Export\"",
              L"csp_cmd \"New Raster Layer\"",
              RGB(0x64, 0x95, 0xED) },

            { L"CSP ACTIONS", L"timeline — Playhead Navigation",
              L"timeline <jump N | next | prev | play>",
              L"Jumps to a frame or steps forward/backward on the animation timeline.",
              L"timeline <command> [arg]\r\n"
              L"========================================\r\n"
              L"Controls animation timeline navigation inside scripts and frame loops.\r\n\r\n"
              L"COMMANDS:\r\n"
              L"  timeline jump <N>   Jump playhead to frame N (supports $frame / $var)\r\n"
              L"  timeline next       Advance to next frame\r\n"
              L"  timeline prev       Step back to previous frame\r\n"
              L"  timeline play       Toggle timeline playback\r\n\r\n"
              L"EXAMPLE:\r\n"
              L"  for_each_frame 1 12\r\n"
              L"    timeline jump $frame",
              L"timeline jump 1",
              RGB(0x64, 0x95, 0xED) },

            { L"CSP-TURBO", L"turbo_checkpoint — Time-Travel Snapshot",
              L"turbo_checkpoint \"<Label>\"",
              L"Creates a named crash-proof Time-Travel History checkpoint immediately.",
              L"turbo_checkpoint \"<Label>\"\r\n"
              L"========================================\r\n"
              L"Saves a named snapshot into CSP-Turbo's Running File History journal before\r\n"
              L"or after risky batch edits so you can always time-travel back to that exact\r\n"
              L"moment from the Time-Travel History panel.\r\n\r\n"
              L"EXAMPLE:\r\n"
              L"  turbo_checkpoint \"Before Batch Recolor ($layer.name)\"\r\n"
              L"  for_each_layer folder Raster\r\n"
              L"    layer_op opacity = \"100\"",
              L"turbo_checkpoint \"Before Batch Edit\"",
              RGB(0xE0, 0x70, 0xA8) },

            { L"CSP-TURBO", L"turbo_redo — Redo Recovery",
              L"turbo_redo <restore_latest | open_picker | bookmark> \"<arg>\"",
              L"Restores an overwritten redo branch or opens the Redo Recovery picker.",
              L"turbo_redo <mode> \"<label>\"\r\n"
              L"========================================\r\n"
              L"Integrates directly with CSP-Turbo's Bidirectional Redo Recovery engine.\r\n\r\n"
              L"MODES:\r\n"
              L"  restore_latest  Immediately restores the most recent archived redo branch\r\n"
              L"  open_picker     Opens the interactive Redo Recovery branch picker dialog\r\n"
              L"  bookmark        Marks current undo state with <label>\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  turbo_redo restore_latest \"\"\r\n"
              L"  turbo_redo open_picker \"\"",
              L"turbo_redo open_picker \"\"",
              RGB(0xE0, 0x70, 0xA8) },

            { L"CSP-TURBO", L"turbo_avx2_empty — Fast Empty Check",
              L"turbo_avx2_empty [target_var]",
              L"Scans the active layer's tiles with AVX2 SIMD to check if it has any pixels.",
              L"turbo_avx2_empty [target_var]\r\n"
              L"========================================\r\n"
              L"Runs CSP-Turbo's ultra-fast AVX2 tile alpha scanner on the current layer.\r\n"
              L"Always updates BOTH built-in variables:\r\n"
              L"  layer.is_empty    = \"true\" or \"false\"\r\n"
              L"  layer.has_pixels  = \"true\" or \"false\"\r\n"
              L"If [target_var] is provided, also stores \"true\"/\"false\" into that variable.\r\n\r\n"
              L"EXAMPLE:\r\n"
              L"  for_each_layer folder Raster\r\n"
              L"    turbo_avx2_empty is_blank\r\n"
              L"    if is_blank is_true \"\"\r\n"
              L"      log \"Empty layer found: $layer.name\"\r\n"
              L"      layer_op color_tag = \"Red\"",
              L"turbo_avx2_empty is_blank\r\nif is_blank is_true \"\"\r\n  log \"Blank layer: $layer.name\"",
              RGB(0xE0, 0x70, 0xA8) },

            { L"CSP-TURBO", L"turbo_temp_loop & turbo_fast_op",
              L"turbo_temp_loop <mode> \"<N>\"  /  turbo_fast_op <op> \"\"",
              L"Controls Temporary Timeline Loop Points and Fast Paste / Fill.",
              L"turbo_temp_loop <around_playhead | cel_range | clear> \"<radius>\"\r\n"
              L"turbo_fast_op <paste_folder | smart_fill> \"\"\r\n"
              L"========================================\r\n"
              L"TEMP TIMELINE LOOP:\r\n"
              L"  around_playhead \"N\"  Toggles a non-destructive loop +/- N frames around\r\n"
              L"                       the playhead without modifying .clip timeline range.\r\n"
              L"  cel_range \"N\"        Loops around current cel range.\r\n"
              L"  clear \"\"             Clears temporary loop.\r\n\r\n"
              L"FAST OPERATIONS:\r\n"
              L"  paste_folder \"\"      Runs CSP-Turbo accelerated Paste Folder.\r\n"
              L"  smart_fill \"\"        Runs accelerated Edit -> Fill.\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  turbo_temp_loop around_playhead \"6\"\r\n"
              L"  turbo_fast_op smart_fill \"\"",
              L"turbo_temp_loop around_playhead \"6\"",
              RGB(0xE0, 0x70, 0xA8) },

            { L"VARIABLES", L"set & prompt — Variables & Dialogs",
              L"set <var> = <expr>   /   prompt <var> \"<Question>\" \"<Default>\"",
              L"Creates/computes variables or asks the user for input with a dark modal dialog.",
              L"set <var> = <expression>\r\n"
              L"prompt <var> \"<Question>\" \"<Default>\"\r\n"
              L"========================================\r\n"
              L"'set' stores a string or calculated number into <var> (reference as $<var>).\r\n"
              L"'prompt' pops up a CSP-themed input box and saves the user's answer.\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Example 1: Ask user for target opacity and apply to all Shadow layers\r\n"
              L"  prompt target_op \"Shadow opacity (0-100)?\" \"60\"\r\n"
              L"  for_each_layer document Raster\r\n"
              L"    if layer.name contains \"Shadow\"\r\n"
              L"      layer_op opacity = \"$target_op\"\r\n\r\n"
              L"  # Example 2: Math calculation with $variables\r\n"
              L"  set half_op = $layer.opacity / 2\r\n"
              L"  layer_op opacity = \"$half_op\"",
              L"prompt target_op \"Target opacity (0-100)?\" \"65\"\r\nlayer_op opacity = \"$target_op\"",
              RGB(0xD8, 0xB4, 0x58) },

            { L"STATE", L"get_state & set_state — Live CSP State",
              L"get_state <key> -> <var>   /   set_state <key> = <expr>",
              L"Reads or writes live Layer, Tool Settings, Color, Timeline & View states (plus toggle & global.* vars).",
              L"get_state <state_key> -> <var_name>\r\n"
              L"set_state <state_key> = <value_or_expr>\r\n"
              L"========================================\r\n"
              L"Reads or mutates live CSP state directly (with real CSP UI sync & undo).\r\n"
              L"Use 'toggle' on any boolean state (or color.slot) to flip ON <-> OFF.\r\n"
              L"Prefix variable names with 'global.' to persist values across separate action runs!\r\n\r\n"
              L"SUPPORTED STATE GROUPS:\r\n"
              L"  Layer:    layer.name, layer.opacity, layer.visible, layer.blend, layer.locked,\r\n"
              L"            layer.lock_alpha, layer.clipped, layer.reference, layer.draft,\r\n"
              L"            layer.color_tag, layer.layer_color, layer.expr_color,\r\n"
              L"            layer.mask_enabled, layer.mask_linked, layer.show_mask_area, layer.editing_mask\r\n"
              L"  Tool:     tool.name, tool.uuid, tool.brush_size, tool.opacity, tool.anti_alias,\r\n"
              L"            tool.blend, tool.stabilization, tool.density, tool.hardness,\r\n"
              L"            tool.color_mixing, tool.post_correction, tool.vector_eraser,\r\n"
              L"            tool.enable_snap, tool.dual_brush, tool.tolerance, tool.prop.0x<ID>\r\n"
              L"            Pen dynamics are recorded as tool.prop.0x<ID> = fx:1:... (keep that text whole)\r\n"
              L"  Color:    color.slot (Main/Sub/Transparent), color.is_transparent,\r\n"
              L"            color.main_hex (#RRGGBB), color.sub_hex (#RRGGBB)\r\n"
              L"  Timeline: timeline.frame, timeline.start_frame, timeline.end_frame, timeline.fps,\r\n"
              L"            timeline.is_playing, timeline.loop_play, timeline.onion_skin,\r\n"
              L"            timeline.enabled, timeline.visible, timeline.temp_loop_active\r\n"
              L"  View:     view.zoom, view.rotation, view.flip_h, view.flip_v, view.grid,\r\n"
              L"            view.ruler_bar, view.snap_ruler, view.snap_special_ruler, view.snap_grid,\r\n"
              L"            view.snap_object, view.snap_control_point, view.snap_canvas\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  # Double current brush size\r\n"
              L"  get_state tool.brush_size -> cur_size\r\n"
              L"  set_state tool.brush_size = $cur_size * 2\r\n\r\n"
              L"  # Toggle Onion Skin and jump to frame 1\r\n"
              L"  set_state timeline.onion_skin = \"toggle\"\r\n"
              L"  set_state timeline.frame = 1",
              L"get_state tool.brush_size -> cur_size\r\nset_state tool.brush_size = $cur_size * 2",
              RGB(0x3B, 0xB2, 0xB8) },

            { L"VARIABLES", L"call_action & log — Sub-Actions & Debug",
              L"call_action \"<Name>\"   /   log \"<Message>\"",
              L"Calls another Turbo+ Action by name or appends a timestamped line to the log.",
              L"call_action \"<Action Name>\"\r\n"
              L"log \"<Message>\"\r\n"
              L"========================================\r\n"
              L"'call_action' executes another Turbo+ Action by name (case-insensitive,\r\n"
              L"shares all current variables, max call depth 16).\r\n"
              L"'log' writes a timestamped entry to the CSP-Turbo actions log (csp_turbo_actions.log)\r\n"
              L"with full $variable expansion — great for debugging scripts!\r\n\r\n"
              L"EXAMPLES:\r\n"
              L"  call_action \"Normalize Shadows\"\r\n"
              L"  log \"Finished on $layer.name (opacity=$layer.opacity)\"",
              L"log \"Active layer: $layer.name ($layer.kind)\"",
              RGB(0x88, 0x96, 0xA8) },

            { L"RECIPES", L"Full Real-World Example Scripts",
              L"Copy-ready multi-step workflows for painting & animation",
              L"4 complete copy-ready recipes you can insert and customize right away.",
              L"FULL REAL-WORLD RECIPES\r\n"
              L"========================================\r\n"
              L"RECIPE 1 — Instant Jump to Shadow Fill + Switch Brush (Bind to Hotkey!)\r\n"
              L"  find_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\n"
              L"  select_subtool \"LO Pen Fill\"\r\n\r\n"
              L"RECIPE 2 — Switch Sub-Tool by Layer (Trigger: When I select a layer)\r\n"
              L"  if layer.name any_of \"Line, Ink, LO\"\r\n"
              L"    select_subtool \"LO Pen\"\r\n"
              L"  elif layer.name contains \"Shadow\"\r\n"
              L"    select_subtool \"LO Pen Fill\"\r\n"
              L"  elif layer.name wildcard \"*Sketch*, *Rough*\"\r\n"
              L"    select_subtool \"Pencil\"\r\n"
              L"  else\r\n"
              L"    select_subtool \"G-Pen\"\r\n\r\n"
              L"RECIPE 3 — Flag Empty Raster Layers in Current Folder\r\n"
              L"  turbo_checkpoint \"Before Empty Check\"\r\n"
              L"  for_each_layer folder Raster\r\n"
              L"    turbo_avx2_empty is_empty\r\n"
              L"    if is_empty is_true \"\"\r\n"
              L"      layer_op color_tag = \"Red\"\r\n"
              L"      log \"Empty: $layer.name\"\r\n\r\n"
              L"RECIPE 4 — Interactive Shadow Pass Setup\r\n"
              L"  prompt sh_op \"Shadow opacity?\" \"60\"\r\n"
              L"  undo_group \"Shadow Pass Setup\"\r\n"
              L"    for_each_layer document Raster\r\n"
              L"      if layer.name contains \"Shadow\"\r\n"
              L"        layer_op blend = \"Multiply\"\r\n"
              L"        layer_op opacity = \"$sh_op\"\r\n"
              L"        layer_op clip = \"true\"",
              L"# Recipe: Jump to Shadow Fill & select fill brush\r\nfind_layer equals \"Shadow Fill\" \"document|closest|skip\"\r\nselect_subtool \"LO Pen Fill\"",
              RGB(0x52, 0xB7, 0x88) },
            { L"KEY STATES", L"Key Down / Hold / Up / Double-Tap",
              L"if key.name equals \"E\"  +  and key.state equals \"hold\"",
              L"Trigger actions on key press, hold (>=250ms), release, quick tap, or double-tap, or check live held keys.",
              L"KEY STATES TRIGGERS & CONDITIONS\r\n"
              L"========================================\r\n"
              L"1) Choose a Key State Trigger in the Trigger dropdown:\r\n"
              L"   - When a key is pressed (Key Down)\r\n"
              L"   - When a key is held (Key Hold, >= 250ms)\r\n"
              L"   - When a key is released (Key Up)\r\n"
              L"   - When a key is double-tapped (<= 350ms)\r\n"
              L"   - On any key state (Down / Hold / Up / Double-Tap)\r\n\r\n"
              L"2) Key State Condition Subjects:\r\n"
              L"   key.state     -> down, hold, up, tap, hold_release, long_hold, double_tap, repeat\r\n"
              L"   key.name      -> E, Space, F5, Tab, [, Mouse4, Ctrl, Shift, Alt...\r\n"
              L"   key.combo     -> Ctrl+E, Shift+Space, Alt+B...\r\n"
              L"   key.is_down   -> Live check if key or combo is currently pressed\r\n"
              L"   key.is_held   -> true once held >= 250ms\r\n"
              L"   key.was_tap   -> true on Key Up if released in < 250ms\r\n"
              L"   key.hold_ms   -> Hold duration in milliseconds (numeric)\r\n"
              L"   key.tap_count -> Rapid consecutive taps (1, 2, 3...)\r\n"
              L"   key.ctrl / key.shift / key.alt / key.held_keys\r\n\r\n"
              L"EXAMPLE (Spring-Loaded Tap vs Hold Eraser):\r\n"
              L"  Trigger: On any key state (Down / Hold / Up / Double-Tap)\r\n"
              L"  if key.name equals \"E\"\r\n"
              L"    if key.state equals \"hold\"\r\n"
              L"      select_subtool \"Hard\"\r\n"
              L"    elif key.state equals \"hold_release\"\r\n"
              L"      select_subtool \"G-pen\"",
              L"if key.name equals \"E\"\r\n  and key.state equals \"hold\"\r\n  select_subtool \"Hard\"",
              RGB(0xE0, 0x6C, 0x75) },
        };
        out_count = static_cast<int>(sizeof(kDocs) / sizeof(kDocs[0]));
        return kDocs;
    }

    struct StudioSnapshot {
        std::vector<ExpandedAutoAction> acts;
        int                             sel_action = 0;
        int                             sel_block  = -1;
        std::wstring                    label;
    };

    struct StudioUiState {
        ExpandedAutoActionsEngine*      engine = nullptr;
        CspThemePalette                 theme{};
        std::vector<ExpandedAutoAction> acts;
        std::vector<StudioSnapshot>     undo_stack;
        std::vector<StudioSnapshot>     redo_stack;
        std::vector<actions_dsl::ScriptDiagnostic> script_diags;
        int   sel_action    = 0;
        int   sel_block     = -1;
        int   sel_doc       = 0;
        int   hover_action  = -1;
        int   hover_act_chk = -1; // row index whose left-side enable/disable checkbox is hovered
        int   hover_act_del = -1; // row index whose right-side 'x' delete button is hovered
        int   hover_palette    = -1;
        int   hover_canvas     = -1;
        int   hover_canvas_btn = -1; // 0=Wrap If, 1=+Else, 2=Pick, 3=x (on hovered canvas step)
        int   hover_doc        = -1;
        int   hover_btn        = -1; // 0..8 toolbar, 10..12 action hdr +/Dup/Ren, 13..14 docs Insert/Copy, 15..16 hdr Undo/Redo, 21..22 pal tabs, 23..28 inspector pickers/UUID
        int   hover_sb      = -1; // 0=actions, 1=palette, 2=canvas, 3=docs
        int   scroll_acts   = 0;
        int   scroll_pal    = 0;
        int   scroll_crit   = 0;
        int   scroll_canvas = 0;
        int   scroll_docs   = 0;
        int   drag_sb_pane  = -1;
        int   drag_sb_off   = 0;
        bool  pal_criteria_tab    = false;
        bool  pal_tab_auto_opened = false;
        bool  script_mode   = false;
        bool  show_docs     = true;
        bool  show_docs_blk = false;
        bool  is_richedit   = false;
        bool  in_highlight  = false;
        bool  dirty         = false;
        bool  dragging      = false;
        bool  drag_moved    = false;
        bool  drag_from_pal = false;
        bool  drag_from_crit = false;
        int   drag_src_idx  = -1;
        int   drag_start_x  = 0;
        int   drag_start_y  = 0;
        int   drag_cur_x    = 0;
        int   drag_cur_y    = 0;
        int   drop_slot     = -1;
        int   drop_indent   = 0;
        int   drop_into_container = -1;
        int   drop_onto_cond      = -1;
        bool  drag_act       = false;
        bool  drag_act_moved = false;
        int   drag_act_src   = -1;
        int   drag_act_drop  = -1;
        int   caret_line     = 0;
        std::wstring status_banner;
        HWND  script_edit      = nullptr;
        HWND  docs_detail_edit = nullptr;
        HWND  trigger_popup    = nullptr;
        HWND  crit_popup       = nullptr;
        HWND  op_popup         = nullptr;
        HWND  field_popup      = nullptr;
        HWND  ed_lhs        = nullptr;
        HWND  ed_op         = nullptr;
        HWND  ed_rhs        = nullptr;
        WNDPROC      orig_ed_proc[3]{};
        std::wstring ed_hint[3];
        std::wstring pending_field_val;
        std::wstring pending_field_aux;
        bool         in_sync_edits = false;
        int          edit_undo_action = -1;
        int          edit_undo_block  = -1;
        int          edit_undo_field  = -1;
        HFONT  font_ui       = nullptr;
        HFONT  font_bold     = nullptr;
        HFONT  font_small    = nullptr;
        HFONT  font_badge    = nullptr;
        HFONT  font_mono     = nullptr;
        HBRUSH br_bg         = nullptr;
        HBRUSH br_list       = nullptr;
        HBRUSH br_disabled   = nullptr;
        // Persistent backbuffer (zero flicker on resize/move/drag!)
        HDC     bb_dc        = nullptr;
        HBITMAP bb_bmp       = nullptr;
        HGDIOBJ bb_old       = nullptr;
        int     bb_w         = 0;
        int     bb_h         = 0;
        int     last_wm_w    = -1;
        int     last_wm_h    = -1;
        int     last_edit_cw = -1;
        int     last_edit_ch = -1;
        bool    last_edit_sm = false;
        bool    last_edit_dc = false;
        int     last_edit_extra_r[3]{ -1, -1, -1 };
        struct ChildRectCache {
            bool init = false, vis = false;
            int  x = 0, y = 0, w = 0, h = 0;
        };
        ChildRectCache child_cache[5]{};
    };

    struct CritDisplayRow {
        bool           is_header  = false;
        int            crit_idx   = -1;
        const wchar_t* header_txt = nullptr;
        COLORREF       accent     = RGB(0x4C, 0x8D, 0xD6);
    };

    static const std::vector<CritDisplayRow>& get_criteria_display_rows() {
        static const std::vector<CritDisplayRow> s_rows = []() {
            std::vector<CritDisplayRow> r;
            int cnt = 0;
            const auto* defs = actions_dsl::get_condition_criteria(cnt);
            const wchar_t* last_cat = nullptr;
            for (int i = 0; i < cnt; ++i) {
                if (!last_cat || std::wcscmp(last_cat, defs[i].category) != 0) {
                    last_cat = defs[i].category;
                    r.push_back(CritDisplayRow{ true, -1, last_cat, defs[i].accent });
                }
                r.push_back(CritDisplayRow{ false, i, nullptr, defs[i].accent });
            }
            return r;
        }();
        return s_rows;
    }

public:
    struct BlockPaletteRow {
        bool            is_header  = false;
        ActionBlockKind kind       = ActionBlockKind::If;
        const wchar_t*  header_txt = nullptr;
        COLORREF        accent     = RGB(0x4C, 0x8D, 0xD6);
    };

    static const std::vector<BlockPaletteRow>& get_block_palette_rows() {
        static const std::vector<BlockPaletteRow> s_rows = []() {
            std::vector<BlockPaletteRow> r;
            auto add_hdr = [&](const wchar_t* title, COLORREF col) {
                r.push_back(BlockPaletteRow{ true, ActionBlockKind::If, title, col });
            };
            auto add_blk = [&](ActionBlockKind k) {
                r.push_back(BlockPaletteRow{ false, k, nullptr, get_block_meta(k).accent_rgb });
            };

            add_hdr(L"CONDITIONS & LOGIC", RGB(0xD6, 0x8F, 0x3B));
            add_blk(ActionBlockKind::If);
            add_blk(ActionBlockKind::CondAnd);
            add_blk(ActionBlockKind::CondOr);
            add_blk(ActionBlockKind::CondXor);
            add_blk(ActionBlockKind::CondAndNot);
            add_blk(ActionBlockKind::CondNand);
            add_blk(ActionBlockKind::CondNor);
            add_blk(ActionBlockKind::ElseIf);
            add_blk(ActionBlockKind::Else);

            add_hdr(L"LOOPS & GROUPS", RGB(0x52, 0xA8, 0x7A));
            add_blk(ActionBlockKind::ForEachLayer);
            add_blk(ActionBlockKind::ForEachCel);
            add_blk(ActionBlockKind::RepeatN);
            add_blk(ActionBlockKind::While);
            add_blk(ActionBlockKind::UndoGroup);

            add_hdr(L"GET & SET STATE", RGB(0x3B, 0xB2, 0xB8));
            add_blk(ActionBlockKind::GetState);
            add_blk(ActionBlockKind::SetState);

            add_hdr(L"LAYERS & TOOLS", RGB(0x4C, 0x8D, 0xD6));
            add_blk(ActionBlockKind::FindLayer);
            add_blk(ActionBlockKind::SwitchSubTool);
            add_blk(ActionBlockKind::RestorePreviousTool);
            add_blk(ActionBlockKind::LayerOp);
            add_blk(ActionBlockKind::ShiftCelNames);
            add_blk(ActionBlockKind::CspMenuCommand);
            add_blk(ActionBlockKind::RunCspAction);
            add_blk(ActionBlockKind::TimelineOp);

            add_hdr(L"CSP-TURBO CUSTOM", RGB(0xE0, 0x70, 0xA8));
            add_blk(ActionBlockKind::TurboRedoRecovery);
            add_blk(ActionBlockKind::TurboHistoryCheckpoint);
            add_blk(ActionBlockKind::TurboAvx2EmptyCheck);
            add_blk(ActionBlockKind::TurboTempTimelineLoop);
            add_blk(ActionBlockKind::TurboFastPasteOrFill);

            add_hdr(L"VARIABLES & FLOW", RGB(0xD8, 0xB4, 0x58));
            add_blk(ActionBlockKind::PromptInput);
            add_blk(ActionBlockKind::SetVar);
            add_blk(ActionBlockKind::CallSubAction);
            add_blk(ActionBlockKind::LogNote);
            return r;
        }();
        return s_rows;
    }

private:

    struct TriggerPopupState {
        HWND            studio_hwnd = nullptr;
        StudioUiState*  studio_st   = nullptr;
        int             hover_idx   = -1;
        int             cur_idx     = 0;
    };

    static void close_all_studio_popups(StudioUiState* st) noexcept {
        if (!st) return;
        if (st->trigger_popup && IsWindow(st->trigger_popup)) {
            DestroyWindow(st->trigger_popup);
            st->trigger_popup = nullptr;
        }
        if (st->crit_popup && IsWindow(st->crit_popup)) {
            DestroyWindow(st->crit_popup);
            st->crit_popup = nullptr;
        }
        if (st->op_popup && IsWindow(st->op_popup)) {
            DestroyWindow(st->op_popup);
            st->op_popup = nullptr;
        }
        if (st->field_popup && IsWindow(st->field_popup)) {
            DestroyWindow(st->field_popup);
            st->field_popup = nullptr;
        }
    }

    static void close_trigger_dropdown(StudioUiState* st) noexcept {
        close_all_studio_popups(st);
    }

    struct CriteriaPopupState {
        HWND           studio_hwnd      = nullptr;
        StudioUiState* studio_st        = nullptr;
        int            mode             = 0; // 0 = wrap step in If, 1 = set condition on block
        int            target_block_idx = -1;
        int            hover_row        = -1;
        int            scroll_y         = 0;
    };

    static constexpr UINT kMsgApplyCritPick  = WM_APP + 0x74; // wp = (mode << 16) | crit_idx, lp = target_block_idx
    static constexpr UINT kMsgApplyOpPick    = WM_APP + 0x75; // wp = op_idx, lp = target_block_idx
    static constexpr UINT kMsgApplyFieldPick = WM_APP + 0x76; // wp = field_idx (0=lhs, 1=op, 2=rhs), lp = target_block_idx

public:
    struct FieldPickItem {
        std::wstring val;
        std::wstring label;
        std::wstring aux_val; // Optional companion value (e.g. Sub-Tool UUID when picking a Sub-Tool Name)
    };

    enum class UuidGrabKind : uint8_t {
        None    = 0,
        SubTool = 1, // Grabs active CSP sub-tool 32-hex UUID (and on SwitchSubTool also syncs name)
        Layer   = 2, // Grabs active CSP layer 32-hex UUID
    };

    struct InspectorFieldSpec {
        bool                       use_cond_pickers        = false;
        bool                       enabled[3]              = { true, true, true };
        std::vector<FieldPickItem> lhs_items;
        std::vector<FieldPickItem> op_items;
        std::vector<FieldPickItem> rhs_items;
        bool                       dynamic_rhs_subtools    = false;
        bool                       dynamic_rhs_subtool_ids = false;
        bool                       dynamic_rhs_tool_groups = false;
        bool                       dynamic_lhs_action_sets = false;
        bool                       dynamic_rhs_actions     = false;
        UuidGrabKind               uuid_btn[3]             = { UuidGrabKind::None, UuidGrabKind::None, UuidGrabKind::None };
        std::wstring               lhs_hint;
        std::wstring               op_hint;
        std::wstring               rhs_hint;

        bool has_pick(int i) const noexcept {
            if (i < 0 || i > 2 || !enabled[i]) return false;
            if (i == 0) return use_cond_pickers || !lhs_items.empty() || dynamic_lhs_action_sets;
            if (i == 1) return use_cond_pickers || !op_items.empty();
            return !rhs_items.empty() || dynamic_rhs_subtools || dynamic_rhs_subtool_ids ||
                   dynamic_rhs_tool_groups || dynamic_rhs_actions;
        }
    };

    static std::vector<FieldPickItem> make_blend_mode_pick_items() {
        return {
            { L"Normal",      L"Normal" },
            { L"Multiply",    L"Multiply" },
            { L"Screen",      L"Screen" },
            { L"Overlay",     L"Overlay" },
            { L"Add (Glow)",  L"Add (Glow)" },
            { L"Glow Dodge",  L"Glow Dodge" },
            { L"Soft Light",  L"Soft Light" },
            { L"Hard Light",  L"Hard Light" },
            { L"Darken",      L"Darken" },
            { L"Lighten",     L"Lighten" },
            { L"Color Burn",  L"Color Burn" },
            { L"Linear Burn", L"Linear Burn" },
            { L"Subtract",    L"Subtract" },
            { L"Color Dodge", L"Color Dodge" },
            { L"Add",         L"Add" },
            { L"Difference",  L"Difference" },
            { L"Hue",         L"Hue" },
            { L"Saturation",  L"Saturation" },
            { L"Color",       L"Color" },
            { L"Brightness",  L"Brightness" },
            { L"Through",     L"Through (Folders)" },
            { L"Divide",      L"Divide" },
        };
    }

    static std::vector<FieldPickItem> make_layer_kind_pick_items(bool include_all) {
        std::vector<FieldPickItem> v;
        if (include_all) v.push_back({ L"", L"All Layer Types" });
        v.push_back({ L"Raster",       L"Raster Layer" });
        v.push_back({ L"Vector",       L"Vector Layer" });
        v.push_back({ L"Folder",       L"Layer Folder" });
        v.push_back({ L"Anim Folder",  L"Animation Folder" });
        v.push_back({ L"3D",           L"3D Layer" });
        v.push_back({ L"Text",         L"Text Layer" });
        v.push_back({ L"Frame Border", L"Frame Border Folder" });
        v.push_back({ L"2D Camera",    L"2D Camera Folder" });
        v.push_back({ L"Correction",   L"Tonal Correction Layer" });
        v.push_back({ L"Gradient",     L"Gradient Layer" });
        v.push_back({ L"Paper",        L"Paper Layer" });
        v.push_back({ L"Solid Fill",   L"Fill / Solid Color Layer" });
        return v;
    }

    static std::vector<FieldPickItem> make_opacity_pick_items() {
        return {
            { L"100", L"100%" }, { L"90", L"90%" }, { L"80", L"80%" },
            { L"75",  L"75%"  }, { L"60", L"60%" }, { L"50", L"50%" },
            { L"45",  L"45%"  }, { L"35", L"35%" }, { L"30", L"30%" },
            { L"25",  L"25%"  }, { L"15", L"15%" }, { L"10", L"10%" },
            { L"0",   L"0%"   },
        };
    }

    static std::vector<FieldPickItem> make_color_tag_pick_items(bool for_condition) {
        return {
            { for_condition ? L"No Tag" : L"None", for_condition ? L"No Color Tag" : L"Clear Color Tag" },
            { L"Red",    L"Red" },
            { L"Orange", L"Orange" },
            { L"Yellow", L"Yellow" },
            { L"Green",  L"Green" },
            { L"Blue",   L"Blue" },
            { L"Purple", L"Purple" },
            { L"Pink",   L"Pink" },
        };
    }

    static ActionBlock make_new_block_for_palette(ActionBlockKind k) {
        ActionBlock nb{};
        nb.kind = k;
        // Start editable inspector fields empty so per-field placeholder hints are immediately visible!
        if (k == ActionBlockKind::SetVar || k == ActionBlockKind::SetState) {
            nb.op = L"=";
        } else if (k == ActionBlockKind::GetState) {
            nb.op = L"->";
        }
        return nb;
    }

    static bool block_supports_pick(const ActionBlock& b) noexcept {
        if (b.kind == ActionBlockKind::SwitchSubTool || b.kind == ActionBlockKind::FindLayer) {
            return true;
        }
        if (b.kind == ActionBlockKind::SetState) {
            return !actions_dsl::trim_w(b.lhs).empty();
        }
        if (actions_dsl::is_any_cond_kind(b.kind)) {
            std::wstring k = actions_dsl::lower_w(actions_dsl::trim_w(b.lhs));
            if (!k.empty() && k[0] == L'$') k.erase(0, 1);
            return k.rfind(L"layer.", 0) == 0 ||
                   k.rfind(L"tool.", 0) == 0 ||
                   k.rfind(L"color.", 0) == 0 ||
                   k.rfind(L"canvas.", 0) == 0 ||
                   k.rfind(L"timeline.", 0) == 0 ||
                   k.rfind(L"view.", 0) == 0;
        }
        return false;
    }

    static bool is_bool_condition_subject(const std::wstring& lo_lhs) noexcept {
        return lo_lhs == L"layer.visible" || lo_lhs == L"layer.locked" ||
               lo_lhs == L"layer.lock_alpha" || lo_lhs == L"layer.clipped" ||
               lo_lhs == L"layer.reference" || lo_lhs == L"layer.draft" ||
               lo_lhs == L"layer.layer_color" || lo_lhs == L"layer.has_mask" ||
               lo_lhs == L"layer.mask_enabled" || lo_lhs == L"layer.mask_linked" ||
               lo_lhs == L"layer.show_mask_area" || lo_lhs == L"layer.editing_mask" ||
               lo_lhs == L"layer.is_empty" || lo_lhs == L"layer.has_pixels" ||
               lo_lhs == L"layer.is_folder" || lo_lhs == L"layer.in_anim_folder" ||
               lo_lhs == L"tool.color_mixing" || lo_lhs == L"tool.post_correction" ||
               lo_lhs == L"tool.vector_eraser" || lo_lhs == L"tool.erase_all_layers" ||
               lo_lhs == L"tool.enable_snap" || lo_lhs == L"tool.do_not_exceed_ref" ||
               lo_lhs == L"tool.dual_brush" || lo_lhs == L"tool.refer_multiple" ||
               lo_lhs == L"tool.fill_vector_center" || lo_lhs == L"tool.close_gap" ||
               lo_lhs == L"tool.area_scaling" || lo_lhs == L"tool.fill_anti_alias" ||
               lo_lhs == L"color.is_transparent" || lo_lhs == L"canvas.has_selection" ||
               lo_lhs == L"timeline.is_playing" || lo_lhs == L"timeline.loop_play" ||
               lo_lhs == L"timeline.onion_skin" || lo_lhs == L"timeline.enabled" ||
               lo_lhs == L"timeline.visible" || lo_lhs == L"timeline.temp_loop_active" ||
               lo_lhs == L"view.flip_h" || lo_lhs == L"view.flip_v" ||
               lo_lhs == L"view.grid" || lo_lhs == L"view.ruler_bar" ||
               lo_lhs == L"view.snap_ruler" || lo_lhs == L"view.snap_special_ruler" ||
               lo_lhs == L"view.snap_grid" || lo_lhs == L"view.snap_object" ||
               lo_lhs == L"view.snap_control_point" || lo_lhs == L"view.snap_canvas" ||
               lo_lhs == L"key.is_held" || lo_lhs == L"key.was_tap" ||
               lo_lhs == L"key.is_repeat" || lo_lhs == L"key.ctrl" ||
               lo_lhs == L"key.shift" || lo_lhs == L"key.alt";
    }

    static std::vector<FieldPickItem> make_csp_state_key_pick_items(bool writable_only) {
        std::vector<FieldPickItem> v;
        auto add = [&](const wchar_t* k, const wchar_t* lbl) { v.push_back({ k, lbl }); };
        // Layer states
        add(L"layer.name",           L"[Layer] Layer Name");
        add(L"layer.opacity",        L"[Layer] Opacity (0-100%)");
        add(L"layer.visible",        L"[Layer] Visible (Eye)");
        add(L"layer.blend",          L"[Layer] Blend Mode");
        add(L"layer.locked",         L"[Layer] Lock Layer");
        add(L"layer.lock_alpha",     L"[Layer] Lock Transparent Pixels");
        add(L"layer.clipped",        L"[Layer] Clip to Layer Below");
        add(L"layer.reference",      L"[Layer] Reference Layer");
        add(L"layer.draft",          L"[Layer] Draft Layer");
        add(L"layer.color_tag",      L"[Layer] Palette Color Tag");
        add(L"layer.layer_color",    L"[Layer] Layer Color Effect");
        add(L"layer.expr_color",     L"[Layer] Expression Color (Color/Gray/Mono)");
        add(L"layer.mask_enabled",   L"[Layer] Mask Enabled");
        add(L"layer.mask_linked",    L"[Layer] Mask Linked to Layer");
        add(L"layer.show_mask_area", L"[Layer] Show Mask Area");
        add(L"layer.editing_mask",   L"[Layer] Editing Mask Target");
        if (!writable_only) {
            add(L"layer.kind",           L"[Layer] Layer Type (Read-Only)");
            add(L"layer.parent_name",    L"[Layer] Parent Folder Name (Read-Only)");
            add(L"layer.uuid",           L"[Layer] Layer UUID (Read-Only)");
            add(L"layer.has_mask",       L"[Layer] Has Layer Mask (Read-Only)");
            add(L"layer.is_empty",       L"[Layer] Is Empty (AVX2, Read-Only)");
            add(L"layer.has_pixels",     L"[Layer] Has Pixels (Read-Only)");
            add(L"layer.is_folder",      L"[Layer] Is Folder (Read-Only)");
            add(L"layer.in_anim_folder", L"[Layer] Inside Anim Folder (Read-Only)");
        }
        // Tool & Tool Settings
        add(L"tool.name",              L"[Tool] Active Sub-Tool Name");
        add(L"tool.uuid",              L"[Tool] Active Sub-Tool UUID");
        if (!writable_only) {
            add(L"tool.prev_name",     L"[Tool] Previous Sub-Tool Name (Read-Only)");
            add(L"tool.prev_uuid",     L"[Tool] Previous Sub-Tool UUID (Read-Only)");
            add(L"tool.group",         L"[Tool] Sub-Tool Group (Read-Only)");
            add(L"tool.category",      L"[Tool] Tool Category (Read-Only)");
        }
        add(L"tool.brush_size",        L"[Tool] Brush Size (px)");
        add(L"tool.opacity",           L"[Tool] Opacity (0-100%)");
        add(L"tool.anti_alias",        L"[Tool] Anti-Aliasing (None/Weak/Med/Strong)");
        add(L"tool.blend",             L"[Tool] Tool Blending Mode");
        add(L"tool.stabilization",     L"[Tool] Stabilization (0-100)");
        add(L"tool.density",           L"[Tool] Brush Density (0-100%)");
        add(L"tool.hardness",          L"[Tool] Hardness (0-100%)");
        add(L"tool.color_mixing",      L"[Tool] Color Mixing (On/Off)");
        add(L"tool.post_correction",   L"[Tool] Post Correction (On/Off)");
        add(L"tool.vector_eraser",     L"[Tool] Vector Eraser (On/Off)");
        add(L"tool.erase_all_layers",  L"[Tool] Erase All Layers (On/Off)");
        add(L"tool.enable_snap",       L"[Tool] Able to Snap (On/Off)");
        add(L"tool.do_not_exceed_ref", L"[Tool] Do Not Cross Ref Lines (On/Off)");
        add(L"tool.dual_brush",        L"[Tool] Dual Brush (On/Off)");
        add(L"tool.refer_multiple",    L"[Tool] Fill: Refer Multiple (On/Off)");
        add(L"tool.fill_vector_center",L"[Tool] Fill: Up to Vector Path (On/Off)");
        add(L"tool.close_gap",         L"[Tool] Fill: Close Gap (On/Off)");
        add(L"tool.area_scaling",      L"[Tool] Fill: Area Scaling (On/Off)");
        add(L"tool.tolerance",         L"[Tool] Fill: Color Margin / Tolerance");
        add(L"tool.fill_anti_alias",   L"[Tool] Fill: Anti-Aliasing (On/Off)");
        add(L"tool.prop.0x03E8",       L"[Tool] Custom Tool Property ID (tool.prop.0x...)");
        // Color states
        add(L"color.slot",             L"[Color] Active Slot (Main/Sub/Transparent)");
        add(L"color.is_transparent",   L"[Color] Transparent Mode (On/Off)");
        add(L"color.main_hex",         L"[Color] Main Drawing Color (#RRGGBB)");
        add(L"color.sub_hex",          L"[Color] Sub Drawing Color (#RRGGBB)");
        if (!writable_only) {
            add(L"canvas.has_selection", L"[Canvas] Selection Active (Read-Only)");
        }
        // Timeline states
        add(L"timeline.frame",            L"[Timeline] Current Frame #");
        add(L"timeline.start_frame",      L"[Timeline] Start Frame #");
        add(L"timeline.end_frame",        L"[Timeline] End Frame #");
        add(L"timeline.fps",              L"[Timeline] Frame Rate (FPS)");
        add(L"timeline.is_playing",       L"[Timeline] Playing (On/Off)");
        add(L"timeline.loop_play",        L"[Timeline] Loop Play (On/Off)");
        add(L"timeline.onion_skin",       L"[Timeline] Enable Onion Skin (On/Off)");
        add(L"timeline.enabled",          L"[Timeline] Enable Timeline (On/Off)");
        add(L"timeline.visible",          L"[Timeline] Show Timeline Palette (On/Off)");
        add(L"timeline.temp_loop_active", L"[Timeline] Turbo Temp Loop (On/Off)");
        // Canvas / View states
        add(L"view.zoom",               L"[View] Canvas Zoom (%)");
        add(L"view.rotation",           L"[View] Canvas Rotation (deg)");
        add(L"view.flip_h",             L"[View] Flip View Horizontal (On/Off)");
        add(L"view.flip_v",             L"[View] Flip View Vertical (On/Off)");
        add(L"view.grid",               L"[View] Show Grid (On/Off)");
        add(L"view.ruler_bar",          L"[View] Show Ruler Bar (On/Off)");
        add(L"view.snap_ruler",         L"[View] Snap to Ruler (On/Off)");
        add(L"view.snap_special_ruler", L"[View] Snap to Special Ruler (On/Off)");
        add(L"view.snap_grid",          L"[View] Snap to Grid (On/Off)");
        add(L"view.snap_object",        L"[View] Snap to Object (On/Off)");
        add(L"view.snap_control_point", L"[View] Snap to Control Point (On/Off)");
        add(L"view.snap_canvas",        L"[View] Snap to Canvas (On/Off)");
        return v;
    }

    static void populate_state_value_picker(InspectorFieldSpec& sp, const std::wstring& lo_lhs, bool allow_toggle) {
        if (lo_lhs == L"tool.uuid") {
            sp.uuid_btn[2]             = UuidGrabKind::SubTool;
            sp.dynamic_rhs_subtool_ids = true;
            sp.rhs_hint                = L"32-hex sub-tool UUID (or click Get UUID)";
        } else if (lo_lhs == L"layer.uuid") {
            sp.uuid_btn[2] = UuidGrabKind::Layer;
            sp.rhs_hint    = L"32-hex layer UUID (or click Get UUID)";
        } else if (lo_lhs == L"tool.name") {
            sp.dynamic_rhs_subtools = true;
            sp.rhs_hint             = L"Sub-tool name (e.g. LO Pen, G-pen)";
        } else if (lo_lhs == L"tool.group") {
            sp.dynamic_rhs_tool_groups = true;
            sp.rhs_hint                = L"Sub-tool group name (e.g. Pen, Eraser)";
        } else if (lo_lhs == L"tool.category") {
            sp.rhs_items = {
                { L"Pen", L"Pen" }, { L"Pencil", L"Pencil" }, { L"Brush", L"Brush" },
                { L"Airbrush", L"Airbrush" }, { L"Decoration", L"Decoration" },
                { L"Eraser", L"Eraser" }, { L"Blend", L"Blend" }, { L"Fill", L"Fill" },
                { L"Gradient", L"Gradient" }, { L"Figure", L"Figure" },
                { L"Selection area", L"Selection area" }, { L"Operation", L"Operation" },
                { L"Move layer", L"Move layer" }, { L"Eyedropper", L"Eyedropper" },
                { L"Text", L"Text" }, { L"Zoom", L"Zoom" }, { L"Move", L"Move (Hand)" },
            };
            sp.rhs_hint = L"Pen, Eraser, Fill, Brush, Selection area...";
        } else if (lo_lhs == L"tool.anti_alias") {
            sp.rhs_items = {
                { L"None", L"None" }, { L"Weak", L"Weak" },
                { L"Medium", L"Medium" }, { L"Strong", L"Strong" },
            };
            sp.rhs_hint = L"None, Weak, Medium, or Strong";
        } else if (lo_lhs == L"tool.brush_size") {
            sp.rhs_items = {
                { L"1", L"1 px" }, { L"3", L"3 px" }, { L"5", L"5 px" },
                { L"10", L"10 px" }, { L"15", L"15 px" }, { L"20", L"20 px" },
                { L"30", L"30 px" }, { L"50", L"50 px" }, { L"100", L"100 px" },
                { L"200", L"200 px" },
            };
            sp.rhs_hint = allow_toggle ? L"Brush size in px or expression (e.g. 10, $size * 2)" : L"Brush size in px (e.g. 10)";
        } else if (lo_lhs == L"tool.stabilization" || lo_lhs == L"tool.tolerance") {
            sp.rhs_items = {
                { L"0", L"0" }, { L"5", L"5" }, { L"10", L"10" }, { L"15", L"15" },
                { L"20", L"20" }, { L"30", L"30" }, { L"50", L"50" }, { L"100", L"100" },
            };
            sp.rhs_hint = (lo_lhs == L"tool.tolerance") ? L"Color margin (0-100)" : L"Stabilization (0-100)";
        } else if (lo_lhs == L"color.slot") {
            sp.rhs_items = {
                { L"Main",        L"Main Drawing Color" },
                { L"Sub",         L"Sub Drawing Color" },
                { L"Transparent", L"Transparent Color (C)" },
            };
            if (allow_toggle) sp.rhs_items.push_back({ L"toggle", L"toggle  (Swap Main <-> Sub)" });
            sp.rhs_hint = allow_toggle ? L"Main, Sub, Transparent, or toggle" : L"Main, Sub, or Transparent";
        } else if (lo_lhs == L"color.main_hex" || lo_lhs == L"color.sub_hex") {
            sp.rhs_items = {
                { L"#000000", L"#000000  (Black)" },
                { L"#FFFFFF", L"#FFFFFF  (White)" },
                { L"#EB3A3A", L"#EB3A3A  (Red)" },
                { L"#3E88F0", L"#3E88F0  (Blue)" },
                { L"#38BC5C", L"#38BC5C  (Green)" },
                { L"#F5D230", L"#F5D230  (Yellow)" },
                { L"#808080", L"#808080  (Mid Gray)" },
            };
            sp.rhs_hint = L"#RRGGBB hex or color name (e.g. #FF4040, Black)";
        } else if (lo_lhs == L"layer.kind") {
            sp.rhs_items = make_layer_kind_pick_items(false);
            sp.rhs_hint  = L"Raster, Vector, Folder, 3D, Text...";
        } else if (lo_lhs == L"layer.blend" || lo_lhs == L"tool.blend") {
            sp.rhs_items = make_blend_mode_pick_items();
            sp.rhs_hint  = L"Normal, Multiply, Screen, Add (Glow)...";
        } else if (lo_lhs == L"layer.color_tag") {
            sp.rhs_items = make_color_tag_pick_items(!allow_toggle);
            sp.rhs_hint  = L"None, Red, Orange, Yellow, Green, Blue, Purple";
        } else if (lo_lhs == L"layer.expr_color") {
            sp.rhs_items = {
                { L"Color",      L"Color" },
                { L"Gray",       L"Gray" },
                { L"Monochrome", L"Monochrome" },
            };
            sp.rhs_hint = L"Color, Gray, or Monochrome";
        } else if (lo_lhs == L"layer.opacity" || lo_lhs == L"tool.opacity" ||
                   lo_lhs == L"tool.density" || lo_lhs == L"tool.hardness") {
            sp.rhs_items = make_opacity_pick_items();
            sp.rhs_hint  = L"0 to 100  (e.g. 50)";
        } else if (lo_lhs.find(L"layer.name") == 0 || lo_lhs == L"layer.parent_name") {
            sp.rhs_items = {
                { L"Line, Ink",     L"Line / Ink" },
                { L"Shadow",        L"Shadow" },
                { L"Shadow Fill",   L"Shadow Fill" },
                { L"Fill",          L"Fill" },
                { L"Color",         L"Color" },
                { L"Highlight",     L"Highlight" },
                { L"Rough, Sketch", L"Rough / Sketch" },
                { L"Paper, BG",     L"Paper / BG" },
            };
            sp.rhs_hint = allow_toggle ? L"New layer name (e.g. Shadow, $name)" : L"e.g. Line, Ink  or  *Shadow*";
        } else if (lo_lhs == L"timeline.frame" || lo_lhs == L"timeline.start_frame" || lo_lhs == L"timeline.end_frame") {
            sp.rhs_items = {
                { L"1", L"Frame 1" }, { L"2", L"Frame 2" }, { L"6", L"Frame 6" },
                { L"12", L"Frame 12" }, { L"24", L"Frame 24" }, { L"48", L"Frame 48" },
            };
            sp.rhs_hint = L"1-based frame #  (e.g. 1, 12, 24)";
        } else if (lo_lhs == L"timeline.fps") {
            sp.rhs_items = {
                { L"8", L"8 fps" }, { L"12", L"12 fps" }, { L"15", L"15 fps" },
                { L"24", L"24 fps" }, { L"30", L"30 fps" }, { L"60", L"60 fps" },
            };
            sp.rhs_hint = L"Frame rate (e.g. 12, 24, 30)";
        } else if (lo_lhs == L"view.zoom") {
            sp.rhs_items = {
                { L"25", L"25%" }, { L"50", L"50%" }, { L"100", L"100%" },
                { L"150", L"150%" }, { L"200", L"200%" }, { L"400", L"400%" },
            };
            sp.rhs_hint = L"Canvas zoom % (e.g. 100)";
        } else if (lo_lhs == L"view.rotation") {
            sp.rhs_items = {
                { L"0", L"0\x00B0 (Reset)" }, { L"-90", L"-90\x00B0" }, { L"-45", L"-45\x00B0" },
                { L"45", L"45\x00B0" }, { L"90", L"90\x00B0" }, { L"180", L"180\x00B0" },
            };
            sp.rhs_hint = L"Rotation angle in degrees (e.g. 0, 90)";
        } else if (is_bool_condition_subject(lo_lhs) ||
                   lo_lhs.find(L".is_") != std::wstring::npos ||
                   lo_lhs.find(L".has_") != std::wstring::npos) {
            sp.rhs_items = {
                { L"true",  L"true (ON)" },
                { L"false", L"false (OFF)" },
            };
            if (allow_toggle) sp.rhs_items.push_back({ L"toggle", L"toggle  (Flip ON <-> OFF)" });
            sp.rhs_hint = allow_toggle ? L"true, false, or toggle" : L"true  or  false";
        } else if (allow_toggle && lo_lhs.empty()) {
            sp.rhs_hint = L"New value or expression (pick state key first)";
        } else if (allow_toggle) {
            sp.rhs_hint = L"Value, expression ($var + 5), or toggle";
        } else {
            sp.rhs_hint = L"Value to compare against";
        }
    }

    static std::vector<FieldPickItem> make_key_name_pick_items() {
        return {
            { L"Space", L"Space" }, { L"Tab", L"Tab" }, { L"Enter", L"Enter" },
            { L"Esc", L"Esc" }, { L"Backspace", L"Backspace" }, { L"Delete", L"Delete" },
            { L"Ctrl", L"Ctrl" }, { L"Shift", L"Shift" }, { L"Alt", L"Alt" },
            { L"Mouse4", L"Mouse4 (Side Back)" }, { L"Mouse5", L"Mouse5 (Side Forward)" },
            { L"E", L"E" }, { L"B", L"B" }, { L"P", L"P" }, { L"G", L"G" },
            { L"C", L"C" }, { L"X", L"X" }, { L"Z", L"Z" }, { L"Q", L"Q" },
            { L"W", L"W" }, { L"A", L"A" }, { L"S", L"S" }, { L"D", L"D" },
            { L"F", L"F" }, { L"R", L"R" }, { L"T", L"T" }, { L"V", L"V" },
            { L"[", L"[ (Bracket Left)" }, { L"]", L"] (Bracket Right)" },
            { L"F1", L"F1" }, { L"F2", L"F2" }, { L"F3", L"F3" }, { L"F4", L"F4" },
            { L"F5", L"F5" }, { L"F6", L"F6" }, { L"F7", L"F7" }, { L"F8", L"F8" },
            { L"Left", L"Left Arrow" }, { L"Right", L"Right Arrow" },
            { L"Up", L"Up Arrow" }, { L"Down", L"Down Arrow" },
        };
    }

    static InspectorFieldSpec get_inspector_field_spec(
        ActionBlockKind                         kind,
        const std::wstring&                     cur_lhs,
        const std::wstring&                     cur_op,
        const std::vector<ExpandedAutoAction>&  all_acts,
        int                                     sel_act_idx
    ) {
        InspectorFieldSpec sp{};
        const std::wstring lo_lhs = actions_dsl::lower_w(actions_dsl::trim_w(cur_lhs));
        const std::wstring lo_op  = actions_dsl::lower_w(actions_dsl::trim_w(cur_op));

        if (actions_dsl::is_any_cond_kind(kind)) {
            sp.use_cond_pickers = true;
            sp.lhs_hint = L"Pick a condition subject...";
            sp.op_hint  = L"Pick match operator...";
            if (lo_op == L"is_true" || lo_op == L"is_false") {
                sp.enabled[2] = false;
                sp.rhs_hint   = L"(ignored for is_true / is_false)";
                return sp;
            }
            if (lo_lhs == L"key.state") {
                sp.rhs_items = {
                    { L"down",         L"down  (Key Down / initial press)" },
                    { L"hold",         L"hold  (Key Hold >= 250ms)" },
                    { L"long_hold",    L"long_hold  (Long Hold >= 650ms)" },
                    { L"up",           L"up  (Key Up / any release)" },
                    { L"tap",          L"tap  (Quick Tap released < 250ms)" },
                    { L"hold_release", L"hold_release  (Released after Hold)" },
                    { L"double_tap",   L"double_tap  (Double-Tap <= 350ms)" },
                    { L"repeat",       L"repeat  (OS Auto-Repeat)" },
                };
                sp.rhs_hint = L"down, hold, up, tap, hold_release, double_tap...";
            } else if (lo_lhs == L"key.name" || lo_lhs == L"key.is_down" || lo_lhs == L"key.held_keys") {
                sp.rhs_items = make_key_name_pick_items();
                sp.rhs_hint  = (lo_lhs == L"key.is_down")
                                   ? L"Key or combo (e.g. Space, E, Ctrl+E)"
                                   : L"Key name (e.g. E, Space, F5, Mouse4)";
            } else if (lo_lhs == L"key.combo") {
                sp.rhs_items = {
                    { L"Ctrl+E", L"Ctrl+E" }, { L"Shift+E", L"Shift+E" }, { L"Alt+E", L"Alt+E" },
                    { L"Ctrl+Shift+E", L"Ctrl+Shift+E" }, { L"Shift+Space", L"Shift+Space" },
                    { L"Alt+Space", L"Alt+Space" }, { L"Ctrl+Space", L"Ctrl+Space" },
                };
                sp.rhs_hint = L"e.g. Ctrl+E, Shift+Space, Alt+B";
            } else if (lo_lhs == L"key.hold_ms") {
                sp.rhs_items = {
                    { L"150", L"150 ms (short)" }, { L"250", L"250 ms (standard hold)" },
                    { L"400", L"400 ms" }, { L"500", L"500 ms (half second)" },
                    { L"650", L"650 ms (long hold)" }, { L"1000", L"1000 ms (1 second)" },
                };
                sp.rhs_hint = L"Duration in ms (e.g. 300)";
            } else if (lo_lhs == L"key.tap_count") {
                sp.rhs_items = {
                    { L"1", L"1 (Single tap)" }, { L"2", L"2 (Double-tap)" }, { L"3", L"3 (Triple-tap)" },
                };
                sp.rhs_hint = L"Tap count (1, 2, 3...)";
            } else {
                populate_state_value_picker(sp, lo_lhs, false);
            }
            return sp;
        }

        switch (kind) {
            case ActionBlockKind::FindLayer:
                sp.lhs_items = {
                    { L"Line, Ink",    L"Line / Ink layers" },
                    { L"Shadow",       L"Shadow layer" },
                    { L"Shadow Fill",  L"Shadow Fill layer" },
                    { L"Fill",         L"Fill / Flat color layer" },
                    { L"Color",        L"Color layer" },
                    { L"Highlight",    L"Highlight layer" },
                    { L"Rough, Sketch",L"Rough / Sketch layers" },
                    { L"Paper, BG",    L"Paper / Background" },
                };
                sp.op_items = {
                    { L"equals",       L"Exact layer name" },
                    { L"contains",     L"Name contains text" },
                    { L"any_of",       L"Matches any in comma list" },
                    { L"starts_with",  L"Starts with text" },
                    { L"ends_with",    L"Ends with text" },
                    { L"wildcard",     L"Wildcard (*Shadow*)" },
                    { L"regex",        L"Regular expression" },
                };
                sp.rhs_items = {
                    { L"folder|closest|skip",   L"Current Folder | Closest | Skip if missing" },
                    { L"folder|closest|stop",   L"Current Folder | Closest | Stop if missing" },
                    { L"folder|top|skip",       L"Current Folder | Topmost | Skip if missing" },
                    { L"folder|bottom|skip",    L"Current Folder | Bottommost | Skip if missing" },
                    { L"subtree|closest|skip",  L"Folder Subtree | Closest | Skip if missing" },
                    { L"subtree|closest|stop",  L"Folder Subtree | Closest | Stop if missing" },
                    { L"document|closest|skip", L"Whole Document | Closest | Skip if missing" },
                    { L"document|closest|stop", L"Whole Document | Closest | Stop if missing" },
                    { L"document|top|skip",     L"Whole Document | Topmost | Skip if missing" },
                    { L"document|bottom|skip",  L"Whole Document | Bottommost | Skip if missing" },
                };
                sp.lhs_hint = L"Layer name(s), e.g. Line, Ink";
                sp.op_hint  = L"equals / contains / any_of";
                sp.rhs_hint = L"folder|closest|skip  (scope|pick|missing)";
                break;

            case ActionBlockKind::LayerOp:
                sp.enabled[1] = false; // Executor only reads Subject (property) and Value!
                sp.lhs_items = {
                    { L"blend",          L"Blend Mode" },
                    { L"opacity",        L"Layer Opacity (0-100%)" },
                    { L"visible",        L"Visibility (On / Off)" },
                    { L"clip",           L"Clip to Layer Below (On / Off)" },
                    { L"lock_layer",     L"Lock Layer (On / Off)" },
                    { L"lock_alpha",     L"Lock Transparent Pixels (On / Off)" },
                    { L"reference",      L"Set as Reference Layer (On / Off)" },
                    { L"draft",          L"Set as Draft Layer (On / Off)" },
                    { L"color_tag",      L"Palette Color Tag (Red, Blue, None...)" },
                    { L"layer_color",    L"Layer Color Effect (On / Off)" },
                    { L"name",           L"Rename Layer" },
                    { L"expr_color",     L"Expression Color (Color / Gray / Monochrome)" },
                    { L"mask_enabled",   L"Enable / Disable Layer Mask" },
                    { L"mask_linked",    L"Link / Unlink Layer Mask" },
                    { L"show_mask_area", L"Show Mask Area Overlay" },
                    { L"editing_mask",   L"Edit Layer Mask (On) vs Layer (Off)" },
                };
                sp.lhs_hint = L"Layer property (blend, opacity, clip, name...)";
                sp.op_hint  = L"(ignored)";
                if (lo_lhs == L"blend" || lo_lhs == L"blend_mode") {
                    sp.rhs_items = make_blend_mode_pick_items();
                    sp.rhs_hint  = L"Normal, Multiply, Screen, Overlay, Add (Glow)";
                } else if (lo_lhs == L"opacity") {
                    sp.rhs_items = make_opacity_pick_items();
                    sp.rhs_hint  = L"0 to 100  (e.g. 45)";
                } else if (lo_lhs == L"color_tag" || lo_lhs == L"palette_color") {
                    sp.rhs_items = make_color_tag_pick_items(false);
                    sp.rhs_hint  = L"None, Red, Orange, Yellow, Green, Blue, Purple, #Hex";
                } else if (lo_lhs == L"expr_color" || lo_lhs == L"expression_color") {
                    sp.rhs_items = {
                        { L"Color",      L"Color" },
                        { L"Gray",       L"Gray" },
                        { L"Monochrome", L"Monochrome" },
                    };
                    sp.rhs_hint = L"Color, Gray, or Monochrome";
                } else if (lo_lhs == L"name" || lo_lhs == L"rename") {
                    sp.rhs_hint = L"New layer name (e.g. Shadow, $name)";
                } else if (lo_lhs.empty()) {
                    sp.rhs_hint = L"Value (pick property first, e.g. Multiply, 50, On)";
                } else {
                    sp.rhs_items = {
                        { L"On",  L"On (Enable)" },
                        { L"Off", L"Off (Disable)" },
                    };
                    sp.rhs_hint = L"On  or  Off";
                }
                break;

            case ActionBlockKind::GetState:
                sp.enabled[1] = false; // Always '->'
                sp.lhs_items  = make_csp_state_key_pick_items(false);
                sp.rhs_items  = {
                    { L"saved_val",           L"$saved_val (current run)" },
                    { L"saved_size",          L"$saved_size (current run)" },
                    { L"saved_opacity",       L"$saved_opacity (current run)" },
                    { L"saved_frame",         L"$saved_frame (current run)" },
                    { L"saved_color",         L"$saved_color (current run)" },
                    { L"global.saved_val",    L"$global.saved_val (persists across runs)" },
                    { L"global.prev_tool",    L"$global.prev_tool (persists across runs)" },
                    { L"global.prev_size",    L"$global.prev_size (persists across runs)" },
                };
                sp.lhs_hint = L"CSP state key (e.g. tool.brush_size, layer.opacity, timeline.frame)";
                sp.op_hint  = L"-> (stores into variable)";
                sp.rhs_hint = L"Variable name (use global.* to keep between runs)";
                break;

            case ActionBlockKind::SetState:
                sp.enabled[1] = false; // Always '='
                sp.lhs_items  = make_csp_state_key_pick_items(true);
                sp.lhs_hint   = L"CSP state key (e.g. tool.brush_size, timeline.onion_skin, view.grid)";
                sp.op_hint    = L"= (sets CSP state)";
                populate_state_value_picker(sp, lo_lhs, true);
                break;

            case ActionBlockKind::SwitchSubTool:
                sp.enabled[1]           = false; // Executor only reads lhs (optional UUID) and rhs (tool name)
                sp.uuid_btn[0]          = UuidGrabKind::SubTool;
                sp.dynamic_rhs_subtools = true;
                sp.lhs_hint = L"Optional Sub-Tool UUID";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"Sub-tool name (e.g. LO Pen, G-pen)";
                break;

            case ActionBlockKind::RestorePreviousTool:
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"1", L"1  (Previous tool \x2014 default)" },
                    { L"2", L"2  (2 tools back)" },
                    { L"3", L"3  (3 tools back)" },
                    { L"4", L"4  (4 tools back)" },
                    { L"5", L"5  (5 tools back)" },
                };
                sp.op_items = {
                    { L"ignore_modifiers",  L"Ignore modifier tools (Alt/Ctrl/Shift/Space) \x2014 default" },
                    { L"include_modifiers", L"Include modifier tools (Eyedropper/Hand on Alt/Space)" },
                };
                sp.lhs_hint = L"Steps back (empty = 1, previous tool)";
                sp.op_hint  = L"ignore_modifiers (default) / include_modifiers";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::ShiftCelNames:
                sp.lhs_items = {
                    { L"+1",    L"+1  (Increment by 1: 1a -> 2a, 3b -> 4b)" },
                    { L"-1",    L"-1  (Decrement by 1: 2a -> 1a, 3b -> 2b)" },
                    { L"+2",    L"+2  (Increment by 2)" },
                    { L"-2",    L"-2  (Decrement by 2)" },
                    { L"+5",    L"+5  (Increment by 5)" },
                    { L"-5",    L"-5  (Decrement by 5)" },
                    { L"$step", L"$step  (From variable or Prompt)" },
                };
                sp.op_items = {
                    { L"selected",    L"Selected cels / layers (default \x2014 multi-select safe)" },
                    { L"anim_folder", L"All cels in active Animation Folder" },
                    { L"folder",      L"All layers in current folder" },
                };
                sp.rhs_items = {
                    { L"0",    L"Floor at 0  (stop below 0 \x2014 default)" },
                    { L"1",    L"Floor at 1  (stop below 1)" },
                    { L"none", L"No floor  (allow negative numbers)" },
                };
                sp.lhs_hint = L"Delta (+1, -1, +2, or $var)";
                sp.op_hint  = L"Scope (selected / anim_folder / folder)";
                sp.rhs_hint = L"Minimum floor (0 = default, 1, or none)";
                break;

            case ActionBlockKind::CspMenuCommand:
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"New Raster Layer",       L"Layer -> New Raster Layer" },
                    { L"New Vector Layer",       L"Layer -> New Vector Layer" },
                    { L"New Layer Folder",       L"Layer -> New Layer Folder" },
                    { L"Duplicate Layer",        L"Layer -> Duplicate Layer" },
                    { L"Delete Layer",           L"Layer -> Delete Layer" },
                    { L"Merge with layer below", L"Layer -> Merge with Layer Below" },
                    { L"Merge Selected Layers",  L"Layer -> Merge Selected Layers" },
                    { L"Merge Visible",          L"Layer -> Merge Visible" },
                    { L"Flatten Image",          L"Layer -> Flatten Image" },
                    { L"Rasterize",              L"Layer -> Rasterize" },
                    { L"Clear",                  L"Edit -> Clear" },
                    { L"Clear Outside Selection",L"Edit -> Clear Outside Selection" },
                    { L"Fill",                   L"Edit -> Fill" },
                    { L"Select All",             L"Select -> Select All" },
                    { L"Deselect",               L"Select -> Deselect" },
                    { L"Invert Selected Area",   L"Select -> Invert Selected Area" },
                    { L"Flip Canvas Horizontal", L"Edit -> Flip Canvas Horizontal" },
                    { L"Flip Canvas Vertical",   L"Edit -> Flip Canvas Vertical" },
                    { L"Flip Layer Horizontal",  L"Edit -> Flip Layer Horizontal" },
                    { L"Flip View Horizontal",   L"View -> Flip Horizontal" },
                    { L"Undo",                   L"Edit -> Undo" },
                    { L"Redo",                   L"Edit -> Redo" },
                    { L"Cut",                    L"Edit -> Cut" },
                    { L"Copy",                   L"Edit -> Copy" },
                    { L"Paste",                  L"Edit -> Paste" },
                };
                sp.lhs_hint = L"CSP menu command name";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::TimelineOp: {
                sp.enabled[1] = false;
                sp.lhs_items = {
                    { L"jump",         L"Jump to frame # (Value)" },
                    { L"next",         L"Next Frame" },
                    { L"prev",         L"Previous Frame" },
                    { L"next_cel",     L"Next Animation Cel" },
                    { L"prev_cel",     L"Previous Animation Cel" },
                    { L"play",         L"Play / Stop Toggle" },
                    { L"start",        L"Go to Start Frame" },
                    { L"end",          L"Go to End Frame" },
                };
                sp.lhs_hint = L"Timeline command (jump, next, next_cel...)";
                sp.op_hint  = L"(ignored)";
                const bool needs_frame = (lo_lhs == L"jump" || lo_lhs == L"goto" || lo_lhs == L"set");
                sp.enabled[2] = needs_frame;
                if (needs_frame) {
                    sp.rhs_items = {
                        { L"1",               L"Frame 1" },
                        { L"2",               L"Frame 2" },
                        { L"6",               L"Frame 6" },
                        { L"12",              L"Frame 12" },
                        { L"24",              L"Frame 24" },
                        { L"$frame",          L"Current loop $frame" },
                        { L"$timeline.frame", L"Current playhead frame" },
                    };
                    sp.rhs_hint = L"1-based frame # (e.g. 1, 12, or $frame)";
                } else {
                    sp.rhs_hint = L"(ignored — only used for jump)";
                }
                break;
            }

            case ActionBlockKind::ForEachLayer:
                sp.enabled[0] = false; // Executor always seeds $layer.* from each iterated layer
                sp.op_items = {
                    { L"selected",     L"All currently selected layers / cels" },
                    { L"folder",       L"Layers in selected folder" },
                    { L"subtree",      L"Folder + all subfolders" },
                    { L"document",     L"All layers in document" },
                };
                sp.rhs_items = make_layer_kind_pick_items(true);
                sp.lhs_hint = L"(ignored — uses $layer.*)";
                sp.op_hint  = L"Scope (selected / folder / subtree / document)";
                sp.rhs_hint = L"Type filter: Raster, Vector, Folder, or empty=All";
                break;

            case ActionBlockKind::ForEachCel:
                sp.lhs_items = {
                    { L"frame",        L"Loop variable $frame" },
                    { L"cel",          L"Loop variable $cel" },
                    { L"i",            L"Loop variable $i" },
                };
                sp.op_items = {
                    { L"1",               L"Start at frame 1" },
                    { L"0",               L"Start at frame 0" },
                    { L"$timeline.frame", L"Start at current frame" },
                };
                sp.rhs_items = {
                    { L"6",               L"End at frame 6" },
                    { L"12",              L"End at frame 12" },
                    { L"24",              L"End at frame 24" },
                    { L"48",              L"End at frame 48" },
                    { L"72",              L"End at frame 72" },
                    { L"120",             L"End at frame 120" },
                    { L"$timeline.frame", L"End at current frame" },
                };
                sp.lhs_hint = L"Loop variable (frame)";
                sp.op_hint  = L"Start frame (e.g. 1)";
                sp.rhs_hint = L"End frame # (e.g. 12, 24)";
                break;

            case ActionBlockKind::RepeatN:
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"i",            L"Counter variable $i" },
                    { L"n",            L"Counter variable $n" },
                    { L"step",         L"Counter variable $step" },
                };
                sp.op_items = {
                    { L"2",  L"Repeat 2 times" },
                    { L"3",  L"Repeat 3 times" },
                    { L"4",  L"Repeat 4 times" },
                    { L"5",  L"Repeat 5 times" },
                    { L"8",  L"Repeat 8 times" },
                    { L"10", L"Repeat 10 times" },
                    { L"12", L"Repeat 12 times" },
                    { L"24", L"Repeat 24 times" },
                };
                sp.lhs_hint = L"Counter variable (i)";
                sp.op_hint  = L"Repeat count (e.g. 5)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::SetVar:
                sp.enabled[1] = false; // Always assigns '='
                sp.lhs_items = {
                    { L"count",       L"$count" },
                    { L"removed",     L"$removed" },
                    { L"suffix",      L"$suffix" },
                    { L"target",      L"$target" },
                    { L"saved_layer", L"$saved_layer" },
                    { L"saved_tool",  L"$saved_tool" },
                };
                sp.rhs_items = {
                    { L"0",                  L"Number: 0" },
                    { L"1",                  L"Number: 1" },
                    { L"true",               L"Boolean: true" },
                    { L"false",              L"Boolean: false" },
                    { L"$count + 1",         L"Increment $count + 1" },
                    { L"$layer.name",        L"Active layer name" },
                    { L"$layer.parent_name", L"Active parent folder name" },
                    { L"$layer.uuid",        L"Active layer UUID" },
                    { L"$tool.name",         L"Active sub-tool name" },
                    { L"$tool.uuid",         L"Active sub-tool UUID" },
                    { L"$timeline.frame",    L"Current timeline frame" },
                };
                sp.lhs_hint = L"Variable name (e.g. count)";
                sp.op_hint  = L"= (always assigns)";
                sp.rhs_hint = L"Value or expression (e.g. 0, $count + 1, $layer.name)";
                break;

            case ActionBlockKind::PromptInput:
                sp.lhs_items = {
                    { L"input",       L"Store answer in $input" },
                    { L"suffix",      L"Store answer in $suffix" },
                    { L"prefix",      L"Store answer in $prefix" },
                    { L"layer_name",  L"Store answer in $layer_name" },
                    { L"count",       L"Store answer in $count" },
                };
                sp.op_items = {
                    { L"Shadow",      L"Default text: Shadow" },
                    { L"Line",        L"Default text: Line" },
                    { L"Fill",        L"Default text: Fill" },
                    { L"1",           L"Default text: 1" },
                    { L"",            L"Empty default" },
                };
                sp.rhs_items = {
                    { L"Enter layer suffix:", L"Prompt: Enter layer suffix:" },
                    { L"Enter layer name:",   L"Prompt: Enter layer name:" },
                    { L"Enter repeat count:", L"Prompt: Enter repeat count:" },
                    { L"Enter value:",        L"Prompt: Enter value:" },
                };
                sp.lhs_hint = L"Variable name (e.g. suffix)";
                sp.op_hint  = L"Default value";
                sp.rhs_hint = L"Prompt message (e.g. Enter layer suffix:)";
                break;

            case ActionBlockKind::CallSubAction:
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                for (int ai = 0; ai < static_cast<int>(all_acts.size()); ++ai) {
                    if (ai == sel_act_idx) continue;
                    sp.lhs_items.push_back({ all_acts[ai].name, all_acts[ai].name });
                }
                if (sp.lhs_items.empty()) {
                    sp.lhs_items.push_back({ L"", L"(create another action first)" });
                }
                sp.lhs_hint = L"Turbo+ Action name to call";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::RunCspAction:
                sp.enabled[1]           = false;
                sp.dynamic_lhs_action_sets = true;
                sp.dynamic_rhs_actions     = true;
                sp.lhs_hint = L"CSP Auto-Action Set name";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"CSP Auto-Action name inside that Set";
                break;

            case ActionBlockKind::TurboRedoRecovery: {
                sp.enabled[1] = false;
                sp.lhs_items = {
                    { L"restore_latest", L"Restore Latest Archived Branch" },
                    { L"open_picker",    L"Open Branch Picker Popup" },
                    { L"bookmark",       L"Save Named Redo Bookmark" },
                };
                sp.lhs_hint = L"restore_latest / open_picker / bookmark";
                sp.op_hint  = L"(ignored)";
                const bool is_bm = (lo_lhs == L"bookmark");
                sp.enabled[2] = is_bm;
                if (is_bm) {
                    sp.rhs_items = {
                        { L"Pre-Batch",     L"Label: Pre-Batch" },
                        { L"Lineart Done",  L"Label: Lineart Done" },
                        { L"Before Merge",  L"Label: Before Merge" },
                        { L"Before Color",  L"Label: Before Color" },
                    };
                    sp.rhs_hint = L"Bookmark label (e.g. Pre-Batch)";
                } else {
                    sp.rhs_hint = L"(ignored — only used for bookmark)";
                }
                break;
            }

            case ActionBlockKind::TurboHistoryCheckpoint:
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"Before Batch Edit",   L"Label: Before Batch Edit" },
                    { L"Before Clean Empty",  L"Label: Before Clean Empty" },
                    { L"Before Merge",        L"Label: Before Merge" },
                    { L"Before Shadow Setup", L"Label: Before Shadow Setup" },
                };
                sp.lhs_hint = L"Checkpoint label";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::TurboAvx2EmptyCheck:
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"layer.is_empty", L"Update $layer.is_empty" },
                    { L"is_blank",       L"Store result in $is_blank" },
                };
                sp.lhs_hint = L"Result variable (layer.is_empty)";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::TurboTempTimelineLoop: {
                sp.enabled[1] = false;
                sp.lhs_items = {
                    { L"around_playhead", L"Loop +/- N frames around playhead" },
                    { L"cel_range",       L"Loop current cel range" },
                    { L"clear",           L"Clear temporary timeline loop" },
                };
                sp.lhs_hint = L"around_playhead / cel_range / clear";
                sp.op_hint  = L"(ignored)";
                const bool is_clear = (lo_lhs == L"clear");
                sp.enabled[2] = !is_clear;
                if (!is_clear) {
                    sp.rhs_items = {
                        { L"2",  L"+/- 2 frames" },
                        { L"4",  L"+/- 4 frames" },
                        { L"6",  L"+/- 6 frames" },
                        { L"8",  L"+/- 8 frames" },
                        { L"12", L"+/- 12 frames" },
                        { L"16", L"+/- 16 frames" },
                        { L"24", L"+/- 24 frames" },
                    };
                    sp.rhs_hint = L"Half-width in frames (e.g. 4, 8, 12)";
                } else {
                    sp.rhs_hint = L"(ignored for clear)";
                }
                break;
            }

            case ActionBlockKind::TurboFastPasteOrFill:
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"smart_fill",     L"Fast Fill (Edit -> Fill)" },
                    { L"paste_folder",   L"Fast Paste / Folder" },
                };
                sp.lhs_hint = L"smart_fill / paste_folder";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::UndoGroup:
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                sp.lhs_items = {
                    { L"My Batch Action",    L"My Batch Action" },
                    { L"Clean Empty Layers", L"Clean Empty Layers" },
                    { L"Shadow Setup",       L"Shadow Setup" },
                    { L"Cel Prep",           L"Cel Prep" },
                };
                sp.lhs_hint = L"Undo group label";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"(ignored)";
                break;

            case ActionBlockKind::LogNote:
                sp.enabled[0] = false;
                sp.enabled[1] = false;
                sp.rhs_items = {
                    { L"Checked layer: $layer.name",                       L"Log active layer name" },
                    { L"Active tool: $tool.name",                          L"Log active sub-tool" },
                    { L"Frame: $timeline.frame | Layer: $layer.name",      L"Log frame + layer" },
                    { L"Done: $count items",                               L"Log counter $count" },
                };
                sp.lhs_hint = L"(ignored)";
                sp.op_hint  = L"(ignored)";
                sp.rhs_hint = L"Message (e.g. Checked $layer.name with $tool.name)";
                break;

            case ActionBlockKind::Else:
            default:
                sp.enabled[0] = false;
                sp.enabled[1] = false;
                sp.enabled[2] = false;
                sp.lhs_hint = L"(ignored for Else)";
                sp.op_hint  = L"(ignored for Else)";
                sp.rhs_hint = L"(ignored for Else)";
                break;
        }
        return sp;
    }

private:
    static COLORREF disabled_field_bg(const CspThemePalette& th) noexcept {
        return th.is_dark ? detail::shift_rgb(th.header_bg, +10) : detail::shift_rgb(th.header_bg, -6);
    }
    static COLORREF disabled_field_border(const CspThemePalette& th) noexcept {
        return detail::mix_rgb(th.subtab_border, th.header_bg, 165);
    }
    static COLORREF disabled_field_text(const CspThemePalette& th) noexcept {
        return detail::mix_rgb(th.muted, disabled_field_bg(th), 140);
    }

    struct FieldPopupState {
        HWND                       studio_hwnd      = nullptr;
        StudioUiState*             studio_st        = nullptr;
        int                        field_idx        = 0; // 0 = lhs (Subject), 1 = op (Match), 2 = rhs (Value)
        int                        target_block_idx = -1;
        int                        cur_idx          = -1;
        int                        hover_idx        = -1;
        int                        scroll_y         = 0;
        std::vector<FieldPickItem> items;
    };

    static LRESULT CALLBACK hint_edit_subclass_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return hint_edit_subclass_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT hint_edit_subclass_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        auto* st  = reinterpret_cast<StudioUiState*>(GetPropW(hwnd, L"CSPTurboHintSt"));
        const int idx = static_cast<int>(reinterpret_cast<intptr_t>(GetPropW(hwnd, L"CSPTurboHintIdx")));
        WNDPROC orig = (st && idx >= 0 && idx < 3) ? st->orig_ed_proc[idx] : nullptr;
        if (!orig) return DefWindowProcW(hwnd, msg, wp, lp);

        if (msg == WM_NCDESTROY) {
            RemovePropW(hwnd, L"CSPTurboHintSt");
            RemovePropW(hwnd, L"CSPTurboHintIdx");
            return CallWindowProcW(orig, hwnd, msg, wp, lp);
        }

        if (msg == WM_ERASEBKGND) return 1;

        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            if (hdc && w > 0 && h > 0) {
                const bool en = (IsWindowEnabled(hwnd) != FALSE);
                if (!en) {
                    const wchar_t* show = !st->ed_hint[idx].empty() ? st->ed_hint[idx].c_str() : L"(ignored)";
                    HGDIOBJ of = SelectObject(hdc, st->font_ui);
                    TEXTMETRICW tm{};
                    GetTextMetricsW(hdc, &tm);
                    const int ty = rc.top + std::max(0, static_cast<int>((rc.bottom - rc.top) - tm.tmHeight) / 2);
                    SetBkMode(hdc, OPAQUE);
                    SetBkColor(hdc, disabled_field_bg(st->theme));
                    SetTextColor(hdc, disabled_field_text(st->theme));
                    ExtTextOutW(hdc, rc.left + 2, ty, ETO_OPAQUE | ETO_CLIPPED, &rc,
                                show, static_cast<UINT>(std::wcslen(show)), nullptr);
                    SelectObject(hdc, of);
                } else {
                    // Atomic offscreen double-buffer for enabled EDIT + placeholder hint -> ZERO dropdown/resize flicker!
                    HDC mdc = CreateCompatibleDC(hdc);
                    HBITMAP mbmp = mdc ? CreateCompatibleBitmap(hdc, w, h) : nullptr;
                    if (mdc && mbmp) {
                        HGDIOBJ ob = SelectObject(mdc, mbmp);
                        HBRUSH dcb = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                        SetDCBrushColor(mdc, st->theme.list_bg);
                        FillRect(mdc, &rc, dcb);
                        CallWindowProcW(orig, hwnd, WM_PRINTCLIENT, reinterpret_cast<WPARAM>(mdc), PRF_CLIENT);
                        if (GetWindowTextLengthW(hwnd) == 0 && !st->ed_hint[idx].empty()) {
                            RECT tr{ rc.left + 2, rc.top, std::max(rc.left + 2, rc.right - 2), rc.bottom };
                            HGDIOBJ of = SelectObject(mdc, st->font_ui);
                            SetBkMode(mdc, TRANSPARENT);
                            SetTextColor(mdc, st->theme.muted);
                            DrawTextW(mdc, st->ed_hint[idx].c_str(), -1, &tr,
                                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                            SelectObject(mdc, of);
                        }
                        BitBlt(hdc, 0, 0, w, h, mdc, 0, 0, SRCCOPY);
                        SelectObject(mdc, ob);
                        DeleteObject(mbmp);
                        DeleteDC(mdc);
                    } else {
                        if (mbmp) DeleteObject(mbmp);
                        if (mdc) DeleteDC(mdc);
                        EndPaint(hwnd, &ps);
                        return CallWindowProcW(orig, hwnd, msg, wp, lp);
                    }
                }
            }
            EndPaint(hwnd, &ps);
            return 0;
        }

        const LRESULT r = CallWindowProcW(orig, hwnd, msg, wp, lp);
        if (msg == WM_CHAR || msg == WM_SETTEXT || msg == WM_PASTE ||
            msg == WM_CUT || msg == WM_CLEAR || msg == WM_SETFOCUS ||
            msg == WM_KILLFOCUS || msg == WM_ENABLE) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return r;
    }

    static LRESULT CALLBACK field_popup_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return field_popup_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT field_popup_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        static constexpr int kItemH = 22;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* ps = reinterpret_cast<FieldPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!ps || !ps->studio_st) return DefWindowProcW(hwnd, msg, wp, lp);
        auto* st = ps->studio_st;
        const int cnt = static_cast<int>(ps->items.size());

        // Hold Space to Scroll: the press and its release are consumed, so pick-on-release never fires.
        if (PanelSpacePan::wants(hwnd, msg)) {
            RECT cr{}; GetClientRect(hwnd, &cr);
            const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
            PanRegion reg{};
            reg.viewport = { 0, 2, cw, ch - 2 };
            reg.pos_y    = &ps->scroll_y;
            reg.max_y    = std::max(0, cnt * kItemH - std::max(1, ch - 4));
            PanHost host{};
            host.regions = &reg;
            host.count   = 1;
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }

        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE) PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
                break;
            case WM_MOUSEWHEEL: {
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int vh = std::max(1, static_cast<int>(cr.bottom - cr.top) - 4);
                const int max_s = std::max(0, cnt * kItemH - vh);
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                ps->scroll_y = std::clamp(ps->scroll_y - (delta / WHEEL_DELTA) * (kItemH * 2), 0, max_s);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_MOUSEMOVE: {
                const int my = GET_Y_LPARAM(lp);
                const int idx = (my - 2 + ps->scroll_y) / kItemH;
                const int nh = (idx >= 0 && idx < cnt) ? idx : -1;
                if (nh != ps->hover_idx) {
                    ps->hover_idx = nh;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                const int my = GET_Y_LPARAM(lp);
                const int idx = (my - 2 + ps->scroll_y) / kItemH;
                if (idx >= 0 && idx < cnt && ps->studio_hwnd && IsWindow(ps->studio_hwnd)) {
                    const auto& chosen = ps->items[static_cast<size_t>(idx)];
                    st->pending_field_val = chosen.val;
                    st->pending_field_aux = chosen.aux_val;
                    PostMessageW(ps->studio_hwnd, kMsgApplyFieldPick,
                                 static_cast<WPARAM>(ps->field_idx),
                                 static_cast<LPARAM>(ps->target_block_idx));
                }
                DestroyWindow(hwnd);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT pt{};
                HDC hdc = BeginPaint(hwnd, &pt);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ ob = SelectObject(mem, bmp);

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_c = [&](const RECT& r, COLORREF c) {
                    SetDCBrushColor(mem, c);
                    FillRect(mem, &r, dc_br);
                };
                fill_c(cr, st->theme.header_bg);
                SetDCBrushColor(mem, st->theme.accent_bdr);
                FrameRect(mem, &cr, dc_br);

                const int sv = SaveDC(mem);
                IntersectClipRect(mem, 2, 2, cw - 2, ch - 2);
                SetBkMode(mem, TRANSPARENT);
                for (int i = 0; i < cnt; ++i) {
                    const int iy = 2 + i * kItemH - ps->scroll_y;
                    if (iy + kItemH < 2 || iy > ch - 2) continue;
                    RECT ir{ 2, iy, cw - 2, iy + kItemH };
                    const bool sel = (i == ps->cur_idx);
                    const bool hov = (i == ps->hover_idx);
                    if (hov)      fill_c(ir, st->theme.popup_sel_bg);
                    else if (sel) fill_c(ir, st->theme.ctrl_fill);
                    if (sel)      fill_c(RECT{ ir.left, ir.top + 2, ir.left + 3, ir.bottom - 2 }, st->theme.accent_bdr);
                    const auto& it = ps->items[static_cast<size_t>(i)];
                    const bool show_val = (!it.val.empty() && it.val != it.label);
                    SelectObject(mem, sel ? st->font_bold : st->font_ui);
                    SetTextColor(mem, (hov || sel) ? st->theme.accent_text : st->theme.text);
                    RECT tr{ ir.left + 10, ir.top, show_val ? (ir.right - 92) : (ir.right - 8), ir.bottom };
                    DrawTextW(mem, it.label.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    if (show_val) {
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, (hov || sel) ? st->theme.accent_text : st->theme.muted);
                        RECT vr{ ir.right - 90, ir.top, ir.right - 6, ir.bottom };
                        DrawTextW(mem, it.val.c_str(), -1, &vr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }
                }
                RestoreDC(mem, sv);

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, ob);
                DeleteObject(bmp);
                DeleteDC(mem);
                EndPaint(hwnd, &pt);
                return 0;
            }
            case WM_NCDESTROY:
                if (st->field_popup == hwnd) st->field_popup = nullptr;
                delete ps;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static void open_field_popup(
        HWND                             studio_hwnd,
        StudioUiState*                   st,
        const RECT&                      anchor_rc,
        int                              field_idx,
        int                              target_block_idx,
        const std::wstring&              cur_val,
        const std::vector<FieldPickItem>& items
    ) noexcept {
        if (!st || items.empty()) return;
        close_all_studio_popups(st);
        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboFieldPopup_%p",
                          reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::field_popup_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &ExpandedAutoActionsEngine::field_popup_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        const std::wstring lo_cur = actions_dsl::lower_w(actions_dsl::trim_w(cur_val));
        int cur_i = -1;
        for (int i = 0; i < static_cast<int>(items.size()); ++i) {
            if (actions_dsl::lower_w(items[static_cast<size_t>(i)].val) == lo_cur) { cur_i = i; break; }
        }
        const int vis_rows = std::min<int>(static_cast<int>(items.size()), 12);
        const int pw = std::max<int>(300, static_cast<int>(anchor_rc.right - anchor_rc.left));
        const int ph = vis_rows * 22 + 4;
        POINT pt{ anchor_rc.left, anchor_rc.bottom + 2 };
        ClientToScreen(studio_hwnd, &pt);
        HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work{ 0, 0, 1920, 1080 };
        if (hm && GetMonitorInfoW(hm, &mi)) work = mi.rcWork;
        int px = pt.x;
        int py = pt.y;
        if (py + ph > work.bottom - 8) {
            POINT pt_top{ anchor_rc.left, anchor_rc.top - 2 };
            ClientToScreen(studio_hwnd, &pt_top);
            py = pt_top.y - ph;
        }
        px = std::clamp<int>(px, work.left + 8, std::max<int>(work.left + 8, work.right - pw - 8));
        py = std::clamp<int>(py, work.top + 8,  std::max<int>(work.top + 8,  work.bottom - ph - 8));

        auto* ps = new FieldPopupState();
        ps->studio_hwnd      = studio_hwnd;
        ps->studio_st        = st;
        ps->field_idx        = field_idx;
        ps->target_block_idx = target_block_idx;
        ps->cur_idx          = cur_i;
        ps->hover_idx        = cur_i;
        if (cur_i >= vis_rows) {
            const int max_s = std::max(0, static_cast<int>(items.size()) * 22 - vis_rows * 22);
            ps->scroll_y = std::clamp((cur_i - vis_rows / 2) * 22, 0, max_s);
        }
        ps->items            = items;

        HWND pop = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kCls, L"",
            WS_POPUP | WS_VISIBLE,
            px, py, pw, ph,
            studio_hwnd, nullptr, GetModuleHandleW(nullptr), ps
        );
        if (pop) {
            st->field_popup = pop;
            apply_csp_window_chrome(pop, st->theme);
            SetForegroundWindow(pop);
        } else {
            delete ps;
        }
    }

    struct CondOpOption {
        const wchar_t* op_val;
        const wchar_t* label;
    };

    static const CondOpOption* get_cond_op_options(int& out_count) noexcept {
        static constexpr CondOpOption kOpts[] = {
            { L"contains",     L"contains" },
            { L"not_contains", L"does not contain" },
            { L"equals",       L"equals (exact)" },
            { L"not_equals",   L"is not" },
            { L"starts_with",  L"starts with" },
            { L"ends_with",    L"ends with" },
            { L"any_of",       L"matches any of (a, b, c)" },
            { L"wildcard",     L"matches wildcard (* and ?)" },
            { L"regex",        L"matches regex" },
            { L"is_true",      L"is ON / true" },
            { L"is_false",     L"is OFF / false" },
            { L">",            L"greater than (>)" },
            { L">=",           L"at least (>=)" },
            { L"<",            L"less than (<)" },
            { L"<=",           L"at most (<=)" },
        };
        out_count = static_cast<int>(sizeof(kOpts) / sizeof(kOpts[0]));
        return kOpts;
    }

    static LRESULT CALLBACK criteria_popup_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return criteria_popup_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT criteria_popup_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        static constexpr int kHdrH  = 24;
        static constexpr int kRowH  = 24;
        static constexpr int kFootH = 30;
        static constexpr int kSbW   = 8;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* ps = reinterpret_cast<CriteriaPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!ps || !ps->studio_st) return DefWindowProcW(hwnd, msg, wp, lp);
        auto* st = ps->studio_st;
        const auto& rows = get_criteria_display_rows();
        const int n_rows = static_cast<int>(rows.size());
        int crit_cnt = 0;
        const auto* cdefs = actions_dsl::get_condition_criteria(crit_cnt);

        auto clamp_scroll = [&]() {
            RECT cr{};
            GetClientRect(hwnd, &cr);
            const int vh = std::max(1, static_cast<int>(cr.bottom - cr.top) - kHdrH - kFootH - 2);
            ps->scroll_y = std::clamp(ps->scroll_y, 0, std::max(0, n_rows * kRowH - vh));
        };

        // Hold Space to Scroll: the press and its release are consumed, so pick-on-release never fires.
        if (PanelSpacePan::wants(hwnd, msg)) {
            RECT cr{}; GetClientRect(hwnd, &cr);
            const int cw = cr.right - cr.left, ch = cr.bottom - cr.top;
            PanRegion reg{};
            reg.viewport = { 0, kHdrH, cw - kSbW, ch - kFootH };
            reg.pos_y    = &ps->scroll_y;
            reg.max_y    = std::max(0, n_rows * kRowH - std::max(1, ch - kHdrH - kFootH - 2));
            PanHost host{};
            host.regions = &reg;
            host.count   = 1;
            LRESULT psp_res = 0;
            if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
        }

        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
                break;
            case WM_MOUSEWHEEL: {
                const int d = GET_WHEEL_DELTA_WPARAM(wp);
                ps->scroll_y += (d > 0 ? -kRowH * 3 : kRowH * 3);
                clamp_scroll();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            case WM_MOUSEMOVE: {
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int my = GET_Y_LPARAM(lp);
                int nh = -1;
                if (my >= kHdrH && my < cr.bottom - kFootH) {
                    const int r = (my - kHdrH + ps->scroll_y) / kRowH;
                    if (r >= 0 && r < n_rows && !rows[r].is_header) nh = r;
                }
                if (nh != ps->hover_row) {
                    ps->hover_row = nh;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int my = GET_Y_LPARAM(lp);
                if (my >= kHdrH && my < cr.bottom - kFootH) {
                    const int r = (my - kHdrH + ps->scroll_y) / kRowH;
                    if (r >= 0 && r < n_rows && !rows[r].is_header && rows[r].crit_idx >= 0) {
                        const WPARAM packed = (static_cast<WPARAM>(ps->mode & 0xFFFF) << 16) |
                                              static_cast<WPARAM>(rows[r].crit_idx & 0xFFFF);
                        if (ps->studio_hwnd && IsWindow(ps->studio_hwnd)) {
                            PostMessageW(ps->studio_hwnd, kMsgApplyCritPick, packed,
                                         static_cast<LPARAM>(ps->target_block_idx));
                        }
                        DestroyWindow(hwnd);
                        return 0;
                    }
                }
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                clamp_scroll();
                PAINTSTRUCT pt{};
                HDC hdc = BeginPaint(hwnd, &pt);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ ob = SelectObject(mem, bmp);

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_c = [&](const RECT& r, COLORREF c) {
                    if (r.right <= r.left || r.bottom <= r.top) return;
                    SetDCBrushColor(mem, c);
                    FillRect(mem, &r, dc_br);
                };
                fill_c(cr, st->theme.list_bg);
                fill_c(RECT{ 1, 1, cw - 1, kHdrH }, st->theme.subtab_bg);
                fill_c(RECT{ 1, kHdrH - 1, cw - 1, kHdrH }, st->theme.group_border);
                SetBkMode(mem, TRANSPARENT);
                SelectObject(mem, st->font_badge);
                SetTextColor(mem, st->theme.muted);
                RECT htr{ 8, 1, cw - 8, kHdrH - 1 };
                DrawTextW(mem, ps->mode == 0 ? L"WRAP IN IF  \x2014  CHOOSE CRITERION" : L"SET CONDITION CRITERION",
                          -1, &htr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                const int list_b = ch - kFootH;
                const int list_r = cw - kSbW - 1;
                const int sv = SaveDC(mem);
                IntersectClipRect(mem, 1, kHdrH, list_r, list_b);
                for (int i = 0; i < n_rows; ++i) {
                    const int y = kHdrH + i * kRowH - ps->scroll_y;
                    if (y + kRowH < kHdrH || y > list_b) continue;
                    const auto& row = rows[i];
                    if (row.is_header) {
                        RECT hr{ 1, y, list_r, y + kRowH };
                        fill_c(hr, st->theme.header_bg);
                        fill_c(RECT{ 1, y + kRowH - 1, list_r, y + kRowH }, st->theme.subtab_bg);
                        SelectObject(mem, st->font_badge);
                        SetTextColor(mem, row.accent);
                        RECT tr{ 9, y, list_r - 6, y + kRowH };
                        DrawTextW(mem, row.header_txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                    } else if (row.crit_idx >= 0 && row.crit_idx < crit_cnt) {
                        const auto& d = cdefs[row.crit_idx];
                        const bool hov = (i == ps->hover_row);
                        RECT ir{ 2, y, list_r - 1, y + kRowH };
                        if (hov) fill_c(ir, st->theme.popup_sel_bg);
                        fill_c(RECT{ ir.left + 2, ir.top + 3, ir.left + 5, ir.bottom - 3 }, d.accent);
                        SelectObject(mem, hov ? st->font_bold : st->font_ui);
                        SetTextColor(mem, hov ? st->theme.accent_text : st->theme.text);
                        RECT tr{ ir.left + 11, ir.top, ir.right - 108, ir.bottom };
                        DrawTextW(mem, d.label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, hov ? st->theme.accent_text : st->theme.muted);
                        RECT sr{ ir.right - 106, ir.top, ir.right - 6, ir.bottom };
                        DrawTextW(mem, d.subject, -1, &sr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }
                }
                RestoreDC(mem, sv);

                // Slim scrollbar track + thumb
                RECT sb{ list_r, kHdrH, cw - 1, list_b };
                fill_c(sb, st->theme.sb_track);
                const int vh = std::max(1, list_b - kHdrH);
                const int th = n_rows * kRowH;
                if (th > vh) {
                    const int thumb_h = std::max(24, (vh * vh) / th);
                    const int max_sc  = std::max(1, th - vh);
                    const int ty      = kHdrH + ((vh - thumb_h) * std::clamp(ps->scroll_y, 0, max_sc)) / max_sc;
                    fill_c(RECT{ sb.left + 2, ty + 1, sb.right - 2, ty + thumb_h - 1 }, st->theme.sb_thumb);
                }

                // Bottom hint strip
                fill_c(RECT{ 1, list_b, cw - 1, ch - 1 }, st->theme.subtab_bg);
                fill_c(RECT{ 1, list_b, cw - 1, list_b + 1 }, st->theme.group_border);
                SelectObject(mem, st->font_small);
                SetTextColor(mem, st->theme.muted);
                const wchar_t* hint_txt = L"Scroll or click any tool, setting, layer, or timeline criterion";
                if (ps->hover_row >= 0 && ps->hover_row < n_rows && !rows[ps->hover_row].is_header &&
                    rows[ps->hover_row].crit_idx >= 0 && rows[ps->hover_row].crit_idx < crit_cnt) {
                    hint_txt = cdefs[rows[ps->hover_row].crit_idx].hint;
                    SetTextColor(mem, st->theme.text);
                }
                RECT fr{ 8, list_b + 2, cw - 8, ch - 2 };
                DrawTextW(mem, hint_txt, -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                SetDCBrushColor(mem, st->theme.accent_bdr);
                FrameRect(mem, &cr, dc_br);

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, ob);
                DeleteObject(bmp);
                DeleteDC(mem);
                EndPaint(hwnd, &pt);
                return 0;
            }
            case WM_NCDESTROY:
                if (st->crit_popup == hwnd) st->crit_popup = nullptr;
                delete ps;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static void open_criteria_popup(HWND studio_hwnd, StudioUiState* st, const RECT& anchor_rc, int mode, int target_block_idx) noexcept {
        if (!st) return;
        close_all_studio_popups(st);
        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboCritPopup_%p",
                          reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::criteria_popup_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &ExpandedAutoActionsEngine::criteria_popup_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        const int pw = 342;
        const int ph = 414;
        POINT pt{ anchor_rc.left, anchor_rc.bottom + 2 };
        ClientToScreen(studio_hwnd, &pt);
        HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work{ 0, 0, 1920, 1080 };
        if (hm && GetMonitorInfoW(hm, &mi)) work = mi.rcWork;
        int px = pt.x;
        int py = pt.y;
        if (py + ph > work.bottom - 8) {
            POINT pt_top{ anchor_rc.left, anchor_rc.top - 2 };
            ClientToScreen(studio_hwnd, &pt_top);
            py = pt_top.y - ph;
        }
        px = std::clamp<int>(px, work.left + 8, std::max<int>(work.left + 8, work.right - pw - 8));
        py = std::clamp<int>(py, work.top + 8,  std::max<int>(work.top + 8,  work.bottom - ph - 8));

        auto* ps = new CriteriaPopupState();
        ps->studio_hwnd      = studio_hwnd;
        ps->studio_st        = st;
        ps->mode             = mode;
        ps->target_block_idx = target_block_idx;

        HWND pop = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kCls, L"",
            WS_POPUP | WS_VISIBLE,
            px, py, pw, ph,
            studio_hwnd, nullptr, GetModuleHandleW(nullptr), ps
        );
        if (pop) {
            st->crit_popup = pop;
            apply_csp_window_chrome(pop, st->theme);
            SetForegroundWindow(pop);
        } else {
            delete ps;
        }
    }

    struct OpPopupState {
        HWND           studio_hwnd      = nullptr;
        StudioUiState* studio_st        = nullptr;
        int            target_block_idx = -1;
        int            cur_idx          = -1;
        int            hover_idx        = -1;
    };

    static LRESULT CALLBACK op_popup_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return op_popup_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT op_popup_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        static constexpr int kItemH = 22;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* ps = reinterpret_cast<OpPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!ps || !ps->studio_st) return DefWindowProcW(hwnd, msg, wp, lp);
        auto* st = ps->studio_st;
        int cnt = 0;
        const auto* opts = get_cond_op_options(cnt);

        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE) PostMessageW(hwnd, WM_CLOSE, 0, 0);
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
                break;
            case WM_MOUSEMOVE: {
                const int my  = GET_Y_LPARAM(lp);
                const int idx = std::clamp((my - 2) / kItemH, 0, cnt - 1);
                if (idx != ps->hover_idx) {
                    ps->hover_idx = idx;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                const int my  = GET_Y_LPARAM(lp);
                const int idx = (my - 2) / kItemH;
                if (idx >= 0 && idx < cnt && ps->studio_hwnd && IsWindow(ps->studio_hwnd)) {
                    PostMessageW(ps->studio_hwnd, kMsgApplyOpPick, static_cast<WPARAM>(idx),
                                 static_cast<LPARAM>(ps->target_block_idx));
                }
                DestroyWindow(hwnd);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT pt{};
                HDC hdc = BeginPaint(hwnd, &pt);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ ob = SelectObject(mem, bmp);

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_c = [&](const RECT& r, COLORREF c) {
                    SetDCBrushColor(mem, c);
                    FillRect(mem, &r, dc_br);
                };
                fill_c(cr, st->theme.header_bg);
                SetDCBrushColor(mem, st->theme.accent_bdr);
                FrameRect(mem, &cr, dc_br);

                SetBkMode(mem, TRANSPARENT);
                for (int i = 0; i < cnt; ++i) {
                    RECT ir{ 2, 2 + i * kItemH, cw - 2, 2 + (i + 1) * kItemH };
                    const bool sel = (i == ps->cur_idx);
                    const bool hov = (i == ps->hover_idx);
                    if (hov)      fill_c(ir, st->theme.popup_sel_bg);
                    else if (sel) fill_c(ir, st->theme.ctrl_fill);
                    if (sel)      fill_c(RECT{ ir.left, ir.top + 2, ir.left + 3, ir.bottom - 2 }, st->theme.accent_bdr);
                    SelectObject(mem, sel ? st->font_bold : st->font_ui);
                    SetTextColor(mem, (hov || sel) ? st->theme.accent_text : st->theme.text);
                    RECT tr{ ir.left + 10, ir.top, ir.right - 78, ir.bottom };
                    DrawTextW(mem, opts[i].label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, (hov || sel) ? st->theme.accent_text : st->theme.muted);
                    RECT orr{ ir.right - 76, ir.top, ir.right - 6, ir.bottom };
                    DrawTextW(mem, opts[i].op_val, -1, &orr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                }

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, ob);
                DeleteObject(bmp);
                DeleteDC(mem);
                EndPaint(hwnd, &pt);
                return 0;
            }
            case WM_NCDESTROY:
                if (st->op_popup == hwnd) st->op_popup = nullptr;
                delete ps;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static void open_op_popup(HWND studio_hwnd, StudioUiState* st, const RECT& anchor_rc, int target_block_idx, const std::wstring& cur_op) noexcept {
        if (!st) return;
        close_all_studio_popups(st);
        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboOpPopup_%p",
                          reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::op_popup_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &ExpandedAutoActionsEngine::op_popup_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        int cnt = 0;
        const auto* opts = get_cond_op_options(cnt);
        const std::wstring lo = actions_dsl::lower_w(actions_dsl::trim_w(cur_op));
        int cur_i = -1;
        for (int i = 0; i < cnt; ++i) {
            if (lo == opts[i].op_val) { cur_i = i; break; }
        }
        const int pw = 256;
        const int ph = cnt * 22 + 4;
        POINT pt{ anchor_rc.left, anchor_rc.bottom + 2 };
        ClientToScreen(studio_hwnd, &pt);
        HMONITOR hm = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        RECT work{ 0, 0, 1920, 1080 };
        if (hm && GetMonitorInfoW(hm, &mi)) work = mi.rcWork;
        int px = pt.x;
        int py = pt.y;
        if (py + ph > work.bottom - 8) {
            POINT pt_top{ anchor_rc.left, anchor_rc.top - 2 };
            ClientToScreen(studio_hwnd, &pt_top);
            py = pt_top.y - ph;
        }
        px = std::clamp<int>(px, work.left + 8, std::max<int>(work.left + 8, work.right - pw - 8));
        py = std::clamp<int>(py, work.top + 8,  std::max<int>(work.top + 8,  work.bottom - ph - 8));

        auto* ps = new OpPopupState();
        ps->studio_hwnd      = studio_hwnd;
        ps->studio_st        = st;
        ps->target_block_idx = target_block_idx;
        ps->cur_idx          = cur_i;
        ps->hover_idx        = cur_i;

        HWND pop = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kCls, L"",
            WS_POPUP | WS_VISIBLE,
            px, py, pw, ph,
            studio_hwnd, nullptr, GetModuleHandleW(nullptr), ps
        );
        if (pop) {
            st->op_popup = pop;
            apply_csp_window_chrome(pop, st->theme);
            SetForegroundWindow(pop);
        } else {
            delete ps;
        }
    }

    static LRESULT CALLBACK trigger_popup_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
        try {
            return trigger_popup_proc_impl(hwnd, msg, wp, lp);
        } catch (...) {
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
    }

    static LRESULT trigger_popup_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        static constexpr int kItemH = 26;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
            return cs != nullptr;
        }
        auto* ps = reinterpret_cast<TriggerPopupState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!ps || !ps->studio_st) return DefWindowProcW(hwnd, msg, wp, lp);
        auto* st = ps->studio_st;

        switch (msg) {
            case WM_ACTIVATE:
                if (LOWORD(wp) == WA_INACTIVE) {
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                return 0;
            case WM_KEYDOWN:
                if (wp == VK_ESCAPE) { DestroyWindow(hwnd); return 0; }
                break;
            case WM_MOUSEMOVE: {
                const int my = GET_Y_LPARAM(lp);
                const int idx = std::clamp((my - 2) / kItemH, 0, kActionTriggerKindCount - 1);
                if (idx != ps->hover_idx) {
                    ps->hover_idx = idx;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONUP: {
                const int my = GET_Y_LPARAM(lp);
                const int idx = (my - 2) / kItemH;
                if (idx >= 0 && idx < kActionTriggerKindCount && st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    auto& a = st->acts[st->sel_action];
                    const auto nk = static_cast<ActionTriggerKind>(idx);
                    if (a.trigger != nk) {
                        a.trigger = nk;
                        st->dirty = true;
                    }
                    if (ps->studio_hwnd && IsWindow(ps->studio_hwnd)) {
                        InvalidateRect(ps->studio_hwnd, nullptr, FALSE);
                    }
                }
                DestroyWindow(hwnd);
                return 0;
            }
            case WM_ERASEBKGND:
                return 1;
            case WM_PAINT: {
                PAINTSTRUCT pt{};
                HDC hdc = BeginPaint(hwnd, &pt);
                RECT cr{};
                GetClientRect(hwnd, &cr);
                const int cw = cr.right - cr.left;
                const int ch = cr.bottom - cr.top;
                HDC mem = CreateCompatibleDC(hdc);
                HBITMAP bmp = CreateCompatibleBitmap(hdc, cw, ch);
                HGDIOBJ ob = SelectObject(mem, bmp);

                HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
                auto fill_c = [&](const RECT& r, COLORREF c) {
                    SetDCBrushColor(mem, c);
                    FillRect(mem, &r, dc_br);
                };
                fill_c(cr, st->theme.header_bg);
                SetDCBrushColor(mem, st->theme.accent_bdr);
                FrameRect(mem, &cr, dc_br);

                SetBkMode(mem, TRANSPARENT);
                for (int i = 0; i < kActionTriggerKindCount; ++i) {
                    RECT ir{ 2, 2 + i * kItemH, cw - 2, 2 + (i + 1) * kItemH };
                    const bool sel = (i == ps->cur_idx);
                    const bool hov = (i == ps->hover_idx);
                    if (hov)      fill_c(ir, st->theme.popup_sel_bg);
                    else if (sel) fill_c(ir, st->theme.ctrl_fill);
                    if (sel)      fill_c(RECT{ ir.left, ir.top + 2, ir.left + 3, ir.bottom - 2 }, st->theme.accent_bdr);

                    SelectObject(mem, sel ? st->font_bold : st->font_ui);
                    SetTextColor(mem, (hov || sel) ? st->theme.accent_text : st->theme.text);
                    if (sel) {
                        RECT ck{ ir.left + 6, ir.top, ir.left + 20, ir.bottom };
                        DrawTextW(mem, L"\x2713", -1, &ck, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                    RECT tr{ ir.left + 22, ir.top, ir.right - 8, ir.bottom };
                    DrawTextW(mem, trigger_kind_label(static_cast<ActionTriggerKind>(i)), -1, &tr,
                              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }

                BitBlt(hdc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
                SelectObject(mem, ob);
                DeleteObject(bmp);
                DeleteDC(mem);
                EndPaint(hwnd, &pt);
                return 0;
            }
            case WM_NCDESTROY:
                if (st->trigger_popup == hwnd) st->trigger_popup = nullptr;
                delete ps;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                return DefWindowProcW(hwnd, msg, wp, lp);
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    static void open_trigger_dropdown(HWND studio_hwnd, StudioUiState* st, const RECT& btn_rc) noexcept {
        if (!st || st->sel_action < 0 || st->sel_action >= static_cast<int>(st->acts.size())) return;
        if (st->trigger_popup && IsWindow(st->trigger_popup)) {
            close_trigger_dropdown(st);
            return;
        }
        static bool reg = false;
        static wchar_t kCls[64]{};
        if (!reg) {
            std::swprintf(kCls, 64, L"CSPTurboTriggerPopup_%p",
                          reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::trigger_popup_proc));
            WNDCLASSEXW wc{};
            wc.cbSize        = sizeof(wc);
            wc.lpfnWndProc   = &ExpandedAutoActionsEngine::trigger_popup_proc;
            wc.hInstance     = GetModuleHandleW(nullptr);
            wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
            wc.lpszClassName = kCls;
            RegisterClassExW(&wc);
            reg = true;
        }
        POINT pt{ btn_rc.left, btn_rc.bottom + 1 };
        ClientToScreen(studio_hwnd, &pt);
        const int pw = std::max<int>(316, static_cast<int>(btn_rc.right - btn_rc.left));
        const int ph = kActionTriggerKindCount * 26 + 4;
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{ sizeof(mi) };
        if (GetMonitorInfoW(mon, &mi)) {
            if (pt.y + ph > mi.rcWork.bottom) pt.y = std::max<int>(mi.rcWork.top + 4, mi.rcWork.bottom - ph - 4);
            if (pt.x + pw > mi.rcWork.right)  pt.x = std::max<int>(mi.rcWork.left + 4, mi.rcWork.right - pw - 4);
        }
        auto* ps = new TriggerPopupState();
        ps->studio_hwnd = studio_hwnd;
        ps->studio_st   = st;
        ps->cur_idx     = static_cast<int>(st->acts[st->sel_action].trigger);
        ps->hover_idx   = ps->cur_idx;

        HWND pop = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            kCls, L"",
            WS_POPUP | WS_VISIBLE,
            pt.x, pt.y, pw, ph,
            studio_hwnd, nullptr, GetModuleHandleW(nullptr), ps
        );
        if (pop) {
            st->trigger_popup = pop;
            apply_csp_window_chrome(pop, st->theme);
            SetForegroundWindow(pop);
        } else {
            delete ps;
        }
    }

    static std::wstring read_script_text(HWND ed) {
        if (!ed || !IsWindow(ed)) return {};
        const int len = GetWindowTextLengthW(ed);
        if (len <= 0) return {};
        std::wstring txt(static_cast<size_t>(len) + 1, L'\0');
        GetWindowTextW(ed, txt.data(), len + 1);
        txt.resize(static_cast<size_t>(len));
        return txt;
    }

    // Applies live RichEdit syntax highlighting + error/warning line highlights with ZERO flicker!
    static void apply_script_highlighting_and_diagnostics(HWND studio_hwnd, StudioUiState* st) {
        if (!st || !st->script_edit || !IsWindow(st->script_edit) || st->in_highlight) return;
        st->in_highlight = true;

        const std::wstring txt = read_script_text(st->script_edit);
        st->script_diags = actions_dsl::validate_script(txt);

        if (st->is_richedit) {
            CHARRANGE orig_sel{ 0, 0 };
            POINT     orig_sc{ 0, 0 };
            SendMessageW(st->script_edit, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&orig_sel));
            SendMessageW(st->script_edit, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&orig_sc));
            const LRESULT prev_mask = SendMessageW(st->script_edit, EM_SETEVENTMASK, 0, 0);
            SendMessageW(st->script_edit, WM_SETREDRAW, FALSE, 0);

            const bool dark = st->theme.is_dark;
            const COLORREF c_base   = st->theme.text;
            const COLORREF c_bg     = st->theme.list_bg;
            const COLORREF c_comm   = dark ? RGB(0x7E, 0x8C, 0x99) : RGB(0x6E, 0x7A, 0x86);
            const COLORREF c_flow   = dark ? RGB(0xC7, 0x92, 0xEA) : RGB(0x74, 0x24, 0xA8);
            const COLORREF c_act    = dark ? RGB(0x7E, 0xB0, 0xFF) : RGB(0x16, 0x5A, 0xB8);
            const COLORREF c_turbo  = dark ? RGB(0xEC, 0x7D, 0xB8) : RGB(0xAD, 0x16, 0x62);
            const COLORREF c_op     = dark ? RGB(0x76, 0xD7, 0xEE) : RGB(0x00, 0x72, 0x86);
            const COLORREF c_prop   = dark ? RGB(0xF5, 0xC8, 0x69) : RGB(0x9A, 0x5E, 0x00);
            const COLORREF c_str    = dark ? RGB(0xB6, 0xE3, 0x88) : RGB(0x22, 0x74, 0x34);
            const COLORREF c_num    = dark ? RGB(0xF6, 0x98, 0x66) : RGB(0xB8, 0x4A, 0x00);
            const COLORREF c_err_bg = dark ? RGB(0x5A, 0x22, 0x28) : RGB(0xFA, 0xD6, 0xD6);
            const COLORREF c_err_fg = dark ? RGB(0xFF, 0x85, 0x8F) : RGB(0xB8, 0x14, 0x28);
            const COLORREF c_wrn_bg = dark ? RGB(0x4E, 0x3E, 0x1E) : RGB(0xFF, 0xEF, 0xBE);

            auto set_fmt = [&](int s, int e, COLORREF fg, COLORREF bg, DWORD eff = 0, DWORD mask_extra = 0) {
                if (e <= s) return;
                CHARRANGE cr{ s, e };
                SendMessageW(st->script_edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
                CHARFORMAT2W cf{};
                cf.cbSize      = sizeof(cf);
                cf.dwMask      = CFM_COLOR | CFM_BACKCOLOR | CFM_BOLD | CFM_ITALIC | CFM_UNDERLINE | mask_extra;
                cf.crTextColor = fg;
                cf.crBackColor = bg;
                cf.dwEffects   = eff;
                SendMessageW(st->script_edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));
            };

            // 1) Reset whole document + default typing format to crisp Consolas base formatting
            CHARFORMAT2W base_cf{};
            base_cf.cbSize      = sizeof(base_cf);
            base_cf.dwMask      = CFM_FACE | CFM_SIZE | CFM_COLOR | CFM_BACKCOLOR | CFM_BOLD | CFM_ITALIC | CFM_UNDERLINE;
            base_cf.yHeight     = 190; // 9.5pt Consolas
            wcscpy_s(base_cf.szFaceName, L"Consolas");
            base_cf.crTextColor = c_base;
            base_cf.crBackColor = c_bg;
            base_cf.dwEffects   = 0;
            SendMessageW(st->script_edit, EM_SETCHARFORMAT, SCF_DEFAULT, reinterpret_cast<LPARAM>(&base_cf));
            SendMessageW(st->script_edit, EM_SETCHARFORMAT, SCF_ALL,     reinterpret_cast<LPARAM>(&base_cf));

            auto is_flow_kw = [](const std::wstring& w) {
                return w == L"if" || w == L"elif" || w == L"elseif" || w == L"else" ||
                       w == L"and" || w == L"or" || w == L"xor" || w == L"and_not" ||
                       w == L"not" || w == L"nand" || w == L"nor" ||
                       w == L"for_each_layer" || w == L"for_each_frame" ||
                       w == L"repeat" || w == L"while" || w == L"undo_group";
            };
            auto is_turbo_kw = [](const std::wstring& w) {
                return w.rfind(L"turbo_", 0) == 0;
            };
            auto is_act_kw = [](const std::wstring& w) {
                return w == L"select_subtool" || w == L"restore_prev_tool" ||
                       w == L"restore_previous_tool" || w == L"prev_tool" ||
                       w == L"shift_cel_names" || w == L"shift_cel_name" ||
                       w == L"layer_op" || w == L"csp_cmd" ||
                       w == L"csp_action" || w == L"timeline" || w == L"find_layer" ||
                       w == L"get_state" || w == L"get" || w == L"set_state" ||
                       w == L"call_action" || w == L"set" || w == L"let" || w == L"prompt" || w == L"log";
            };

            // 2) Line-by-line lexer & syntax coloring
            int re_pos = 0;
            size_t pos = 0;
            while (pos <= txt.size()) {
                size_t nl = txt.find(L'\n', pos);
                const bool has_nl = (nl != std::wstring::npos);
                std::wstring line = has_nl ? txt.substr(pos, nl - pos) : txt.substr(pos);
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                const int n = static_cast<int>(line.size());

                int i = 0;
                while (i < n && (line[i] == L' ' || line[i] == L'\t')) ++i;
                if (i < n && line[i] == L'#') {
                    set_fmt(re_pos + i, re_pos + n, c_comm, c_bg, CFE_ITALIC);
                } else {
                    bool first_tok = true;
                    while (i < n) {
                        if (line[i] == L' ' || line[i] == L'\t') { ++i; continue; }
                        if (line[i] == L'#') {
                            set_fmt(re_pos + i, re_pos + n, c_comm, c_bg, CFE_ITALIC);
                            break;
                        }
                        if (line[i] == L'"') {
                            const int s = i++;
                            while (i < n && line[i] != L'"') ++i;
                            if (i < n) ++i;
                            set_fmt(re_pos + s, re_pos + i, c_str, c_bg);
                            first_tok = false;
                            continue;
                        }
                        const int s = i;
                        while (i < n && line[i] != L' ' && line[i] != L'\t' && line[i] != L'"') ++i;
                        const std::wstring tok = line.substr(s, i - s);
                        const std::wstring lo  = actions_dsl::lower_w(tok);
                        if (first_tok) {
                            if (is_flow_kw(lo))       set_fmt(re_pos + s, re_pos + i, c_flow,  c_bg, CFE_BOLD);
                            else if (is_turbo_kw(lo)) set_fmt(re_pos + s, re_pos + i, c_turbo, c_bg, CFE_BOLD);
                            else if (is_act_kw(lo))   set_fmt(re_pos + s, re_pos + i, c_act,   c_bg, CFE_BOLD);
                            first_tok = false;
                        } else {
                            if (tok == L"=" || tok == L"->" || actions_dsl::is_valid_cond_op(lo)) {
                                set_fmt(re_pos + s, re_pos + i, c_op, c_bg);
                            } else if (!tok.empty() && (tok[0] == L'$' || lo.rfind(L"layer.", 0) == 0 ||
                                       lo.rfind(L"tool.", 0) == 0 || lo.rfind(L"color.", 0) == 0 ||
                                       lo.rfind(L"canvas.", 0) == 0 || lo.rfind(L"timeline.", 0) == 0 ||
                                       lo.rfind(L"view.", 0) == 0 || lo.rfind(L"global.", 0) == 0 ||
                                       lo.rfind(L"key.", 0) == 0 ||
                                       lo == L"frame" || lo.rfind(L"exact_case=", 0) == 0 || lo.rfind(L"uuid=", 0) == 0)) {
                                set_fmt(re_pos + s, re_pos + i, c_prop, c_bg);
                            } else if (!tok.empty() && (std::iswdigit(tok[0]) || (tok[0] == L'-' && tok.size() > 1 && std::iswdigit(tok[1])))) {
                                set_fmt(re_pos + s, re_pos + i, c_num, c_bg);
                            }
                        }
                    }
                }
                re_pos += n + 1;
                if (!has_nl) break;
                pos = nl + 1;
            }

            // 3) Overlay error (red bg + underline) and warning (amber bg) highlights!
            for (const auto& d : st->script_diags) {
                CHARRANGE cr{ d.char_start, d.char_start + d.char_len };
                SendMessageW(st->script_edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
                CHARFORMAT2W cf{};
                cf.cbSize      = sizeof(cf);
                cf.dwMask      = CFM_BACKCOLOR | (d.is_error ? (CFM_UNDERLINE | CFM_COLOR) : 0u);
                cf.crBackColor = d.is_error ? c_err_bg : c_wrn_bg;
                if (d.is_error) {
                    cf.crTextColor = c_err_fg;
                    cf.dwEffects   = CFE_UNDERLINE;
                }
                SendMessageW(st->script_edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));
            }

            // Update caret line index
            st->caret_line = static_cast<int>(SendMessageW(st->script_edit, EM_EXLINEFROMCHAR, 0, static_cast<LPARAM>(orig_sel.cpMin)));

            // Restore selection, scroll, event mask, and redraw atomically
            SendMessageW(st->script_edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&orig_sel));
            SendMessageW(st->script_edit, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&orig_sc));
            SendMessageW(st->script_edit, EM_SETEVENTMASK, 0, prev_mask);
            SendMessageW(st->script_edit, WM_SETREDRAW, TRUE, 0);
            RedrawWindow(st->script_edit, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
        }

        st->in_highlight = false;
        if (studio_hwnd && IsWindow(studio_hwnd)) {
            InvalidateRect(studio_hwnd, nullptr, FALSE);
        }
    }

    static void insert_snippet_into_script(HWND studio_hwnd, StudioUiState* st, const wchar_t* snippet) {
        if (!st || !st->script_edit || !snippet || !snippet[0]) return;
        std::wstring ins = std::wstring(L"\r\n") + snippet + L"\r\n";
        SendMessageW(st->script_edit, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(ins.c_str()));
        st->dirty = true;
        apply_script_highlighting_and_diagnostics(studio_hwnd, st);
        SetFocus(st->script_edit);
    }

    static void ensure_studio_bb(HDC hdc, StudioUiState* st, int w, int h) noexcept {
        if (!st || w <= 0 || h <= 0) return;
        // Grow-only in +256px chunks: eliminates bitmap destroy/recreate on every 1px drag-resize step!
        if (st->bb_dc && st->bb_bmp && st->bb_w >= w && st->bb_h >= h) return;
        const int alloc_w = std::max(st->bb_w, std::max(256, (w + 255) & ~255));
        const int alloc_h = std::max(st->bb_h, std::max(256, (h + 255) & ~255));
        if (st->bb_dc && st->bb_old) SelectObject(st->bb_dc, st->bb_old);
        if (st->bb_bmp) DeleteObject(st->bb_bmp);
        if (!st->bb_dc) st->bb_dc = CreateCompatibleDC(hdc);
        st->bb_w   = alloc_w;
        st->bb_h   = alloc_h;
        st->bb_bmp = CreateCompatibleBitmap(hdc, st->bb_w, st->bb_h);
        st->bb_old = SelectObject(st->bb_dc, st->bb_bmp);
    }

    static void destroy_studio_bb(StudioUiState* st) noexcept {
        if (!st) return;
        if (st->bb_dc && st->bb_old) SelectObject(st->bb_dc, st->bb_old);
        if (st->bb_bmp) { DeleteObject(st->bb_bmp); st->bb_bmp = nullptr; }
        if (st->bb_dc)  { DeleteDC(st->bb_dc);      st->bb_dc  = nullptr; }
        st->bb_old = nullptr;
        st->bb_w = st->bb_h = 0;
    }

    void configure_palette_host(uint8_t* exe_base) noexcept {
        {
            CspNativePaletteHost::Descriptor d{};
            d.palette_key   = "palettekindcspturbostudio";
            d.palette_title = "Visual Block Studio";
            d.wide_title    = L"Visual Block Studio";
            d.evt_show_name = "windowshowcspturbostudiopalette";
            d.evt_bub_name  = "windowbubblecspturbostudiopalette";
            d.init_w        = 1060;
            d.init_h        = 680;
            d.min_w         = 740;
            d.min_h         = 460;
            d.icon_glyph    = CspNativePaletteHost::IconGlyph::Blocks;
            d.create_child  = &ExpandedAutoActionsEngine::create_studio_child;
            d.on_show_sync  = &ExpandedAutoActionsEngine::on_studio_show_sync;
            d.ctx           = this;
            palette_host_.configure(exe_base, d);
        }
        {
            CspNativePaletteHost::Descriptor m{};
            m.palette_key   = "palettekindcspturbomyactions";
            m.palette_title = "My Actions";
            m.wide_title    = L"My Actions";
            m.evt_show_name = "windowshowcspturbomyactionspalette";
            m.evt_bub_name  = "windowbubblecspturbomyactionspalette";
            m.init_w        = 260;
            m.init_h        = 440;
            m.min_w         = 180;
            m.min_h         = 200;
            m.icon_glyph    = CspNativePaletteHost::IconGlyph::ActionList;
            m.create_child  = &ExpandedAutoActionsEngine::create_my_actions_child;
            m.on_show_sync  = &ExpandedAutoActionsEngine::on_my_actions_show_sync;
            m.ctx           = this;
            my_actions_host_.configure(exe_base, m);
        }
    }

    struct MyActionsUiState {
        ExpandedAutoActionsEngine*      engine        = nullptr;
        CspThemePalette                 theme{};
        std::vector<ExpandedAutoAction> acts;
        int     sel_idx       = -1;
        int     hover_idx     = -1;
        int     hover_btn     = -1; // 0 = Open Editor
        int     hover_sb      = 0;
        int     scroll_y      = 0;
        bool    drag_sb       = false;
        int     drag_sb_off   = 0;
        bool    drag_act      = false;
        bool    drag_moved    = false;
        int     drag_src      = -1;
        int     drag_drop     = -1;
        int     drag_start_x  = 0;
        int     drag_start_y  = 0;
        int     drag_cur_x    = 0;
        int     drag_cur_y    = 0;
        int     flash_idx     = -1;
        HFONT   font_ui       = nullptr;
        HFONT   font_bold     = nullptr;
        HFONT   font_badge    = nullptr;
        HDC     bb_dc         = nullptr;
        HBITMAP bb_bmp        = nullptr;
        HGDIOBJ bb_old        = nullptr;
        int     bb_w          = 0;
        int     bb_h          = 0;
        int     last_wm_w     = -1;
        int     last_wm_h     = -1;
    };

    static void ensure_my_actions_bb(HDC hdc, MyActionsUiState* st, int w, int h) noexcept {
        if (!st || w <= 0 || h <= 0) return;
        if (st->bb_dc && st->bb_bmp && st->bb_w >= w && st->bb_h >= h) return;
        const int alloc_w = std::max(st->bb_w, std::max(256, (w + 255) & ~255));
        const int alloc_h = std::max(st->bb_h, std::max(256, (h + 255) & ~255));
        if (st->bb_dc && st->bb_old) SelectObject(st->bb_dc, st->bb_old);
        if (st->bb_bmp) DeleteObject(st->bb_bmp);
        if (!st->bb_dc) st->bb_dc = CreateCompatibleDC(hdc);
        st->bb_w   = alloc_w;
        st->bb_h   = alloc_h;
        st->bb_bmp = CreateCompatibleBitmap(hdc, st->bb_w, st->bb_h);
        st->bb_old = SelectObject(st->bb_dc, st->bb_bmp);
    }

    static void destroy_my_actions_bb(MyActionsUiState* st) noexcept {
        if (!st) return;
        if (st->bb_dc && st->bb_old) SelectObject(st->bb_dc, st->bb_old);
        if (st->bb_bmp) { DeleteObject(st->bb_bmp); st->bb_bmp = nullptr; }
        if (st->bb_dc)  { DeleteDC(st->bb_dc);      st->bb_dc  = nullptr; }
        st->bb_old = nullptr;
        st->bb_w = st->bb_h = 0;
    }

    static HWND create_studio_child(HWND parent_hwnd, void* ctx);
    static void on_studio_show_sync(HWND child_hwnd, void* ctx);
    static LRESULT CALLBACK studio_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT          studio_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    static HWND create_my_actions_child(HWND parent_hwnd, void* ctx);
    static void on_my_actions_show_sync(HWND child_hwnd, void* ctx);
    static LRESULT CALLBACK my_actions_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept;
    static LRESULT          my_actions_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

    CspNativePaletteHost palette_host_;
    CspNativePaletteHost my_actions_host_;

    uint8_t*          exe_base_         = nullptr;
    SelectSubToolFn*  orig_select_ptr_  = nullptr;
    GetMainToolMgrFn  fn_get_main_tm_   = nullptr;
    GetVariantMgrFn   fn_get_vm_        = nullptr;
    FindNodeByUuidFn  fn_find_uuid_     = nullptr;
    NodeGetVDataFn    fn_node_vdata_    = nullptr;
    EvtIdLookupFn     fn_evtid_lookup_   = nullptr;
    EvtIdReverseFn    fn_evtid_rev_      = nullptr;
    CmdDispatchFn     fn_cmd_dispatch_   = nullptr;
    MenuMgrGetMenuFn  fn_menu_get_       = nullptr;
    MenuMgrGetRootFn  fn_menu_get_root_  = nullptr;
    MenuFindByEvtFn   fn_menu_find_evt_  = nullptr;
    SetCmdToggleFn    fn_set_cmd_toggle_ = nullptr;
    PWStrDefCtorFn    fn_str_def_        = nullptr;
    PWStrUtf16Fn      fn_str_utf16_      = nullptr;
    PWStrDtorFn       fn_str_dtor_       = nullptr;
    MenuItemGetEvtFn  fn_menu_item_evt_  = nullptr;
    MenuItemGetSubFn  fn_menu_sub_      = nullptr;
    GetActiveCmFn     fn_get_active_cm_ = nullptr;
    GetTlCtrlFn       fn_get_tl_ctrl_   = nullptr;
    TlSetFrameFn      fn_tl_set_frame_  = nullptr;
    TlGetFrameFn      fn_tl_get_frame_  = nullptr;
    ActionSetCountFn  fn_act_set_cnt_   = nullptr;
    ActionSetGetAtFn  fn_act_set_at_    = nullptr;
    RunAutoActionFn   fn_run_auto_act_  = nullptr;
    TileAccCtorFn     fn_acc_ctor_      = nullptr;
    TileAccDtorFn     fn_acc_dtor_      = nullptr;
    TileAccLockAllFn  fn_acc_lock_all_  = nullptr;
    TileAccSeekFn     fn_acc_seek_      = nullptr;
    TileIterCtorAllFn fn_iter_ctor_all_  = nullptr;
    TileIterNextFn    fn_iter_next_      = nullptr;
    TrackGetLayerFn   fn_track_get_layer_ = nullptr;
    PwStrEqFn         fn_pwstr_eq_       = nullptr;
    ClipGetSpeedFn    fn_clip_speed_     = nullptr;
    const void*       cel_param_name_    = nullptr;
    TurboCustomActionCallbacks custom_cbs_{};

    // Feature 13 (v3.7.31/v3.7.32, Experimental): Timeline <-> Layer Cel Selection Parity state (UI-thread only)
    actions_dsl::TimelineParityState parity_state_{};
    std::vector<void*>               last_parity_synced_ptrs_;
    std::atomic<bool>                parity_enabled_{ false };
    std::atomic<bool>                pending_parity_sync_{ false };

    std::atomic<HWND>     msg_hwnd_{ nullptr };
    std::atomic<HWND>     studio_hwnd_{ nullptr };
    std::atomic<HWND>     my_actions_hwnd_{ nullptr };
    std::atomic<HWND>     toast_hwnd_{ nullptr };
    std::atomic<bool>     pending_layer_trigger_{ false };
    std::atomic<bool>     internal_switching_{ false };
    std::atomic<bool>     internal_selecting_layer_{ false };
    std::atomic<bool>     recording_active_{ false };
    std::atomic<bool>     library_read_only_{ false };
    std::atomic<bool>     tool_history_seeded_{ false };
    mutable std::atomic<bool> internal_setting_tool_prop_{ false };
    mutable std::atomic<bool> internal_setting_state_{ false };
    mutable std::atomic<bool> internal_dispatching_cmd_{ false };
    std::atomic<bool>     toast_enabled_{ true };
    std::atomic<uint32_t> last_run_steps_{ 0 };
    std::atomic<bool>     has_key_trigger_actions_{ false };
    std::atomic<bool>     has_key_hold_actions_{ false };
    std::atomic<bool>     has_key_event_actions_{ false };
    std::atomic<int>      in_action_exec_{ 0 };

    mutable std::mutex key_mtx_;
    TrackedKeySlot     key_slots_[256]{};
    UINT               last_keydown_vk_        = 0;
    uint64_t           last_keydown_tick_      = 0;
    bool               last_keydown_is_repeat_ = false;
    uint32_t           last_keydown_tap_count_ = 1;
    bool               last_keydown_ctrl_      = false;
    bool               last_keydown_shift_     = false;
    bool               last_keydown_alt_       = false;
    std::vector<ActiveShortcutKey> active_shortcut_keys_;
    std::vector<std::pair<ActionTriggerKind, actions_dsl::KeyEventSnapshot>> pending_key_events_;
    std::vector<std::pair<size_t, actions_dsl::KeyEventSnapshot>>            pending_shortcut_key_events_;

    mutable std::mutex mtx_;
    std::vector<ExpandedAutoAction> actions_;
    actions_dsl::ActionRecorder     recorder_;
    LayerUuidKey  last_layer_uuid_{};
    LayerSnapshot last_layer_snap_{};
    std::wstring  last_layer_parent_name_;
    void*         last_layer_ptr_       = nullptr;
    void*         last_layer_ctrl_      = nullptr;
    void*         cur_exec_layer_ptr_   = nullptr;
    bool          manual_override_active_ = false;
    int           last_error_block_idx_ = -1;
    std::wstring  last_error_msg_;
    std::wstring  toast_text_;
    uint64_t      last_rec_brush_size_tick_ = 0;
    uint64_t      last_rec_tl_cmd_tick_     = 0;
    RecorderLiveStateSnap                          rec_baseline_{};
    RecScope              rec_scope_{};                  // UI thread, like the three below
    std::wstring          rec_tool_uuid_;                // the tool the recording knows about
    bool                  rec_in_tool_select_ = false;
    DWORD                 rec_tid_ = 0u;
    uint64_t              last_rec_skip_toast_ = 0ULL;
    uint64_t              last_rec_skip_log_   = 0ULL;
    int32_t               last_rec_skip_prop_  = 0;
    size_t                rec_log_idx_ = static_cast<size_t>(-1); // the step the log named last ...
    std::wstring          rec_log_key_;
    uint64_t              rec_log_ms_ = 0ULL;
    std::wstring          rec_log_wait_;                 // ... and its newest value, not logged yet
    std::wstring          state_refusal_;                // why the last write_live_state_by_key() was refused, when known
    const RecTestState*   rec_test_ = nullptr;
    std::vector<ToolHistoryEntry>                  tool_history_;
    std::unordered_map<std::wstring, std::wstring> persistent_vars_;
    mutable std::unordered_map<uint32_t, ResolvedEvtInfo> evt_rev_cache_;
};

// ============================================================================
// Native CSP Dockable Visual Block Studio (Colored Bracket Rails + Record + Wrap in If!)
// ============================================================================
inline HWND ExpandedAutoActionsEngine::create_studio_child(HWND parent_hwnd, void* ctx) {
    auto* self = reinterpret_cast<ExpandedAutoActionsEngine*>(ctx);
    if (!self || !parent_hwnd) return nullptr;

    static bool reg = false;
    static wchar_t kCls[64]{};
    if (!reg) {
        std::swprintf(kCls, 64, L"CSPTurboActionsStudioChild_%p",
                      reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::studio_wnd_proc));
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_DBLCLKS;
        wc.lpfnWndProc   = &ExpandedAutoActionsEngine::studio_wnd_proc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        reg = true;
    }

    auto* st = new StudioUiState();
    st->engine = self;
    st->theme  = query_csp_theme(self->exe_base_);
    st->acts   = self->get_actions();
    st->sel_action = 0;

    HWND h = CreateWindowExW(
        0,
        kCls,
        L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, 1060, 680,
        parent_hwnd, nullptr, GetModuleHandleW(nullptr), st
    );
    if (h) {
        self->studio_hwnd_.store(h, std::memory_order_release);
    } else {
        delete st;
    }
    return h;
}

inline void ExpandedAutoActionsEngine::on_studio_show_sync(HWND child_hwnd, void* /*ctx*/) {
    if (!child_hwnd || !IsWindow(child_hwnd)) return;
    PostMessageW(child_hwnd, WM_APP + 0x73, 0, 0);
}

inline void ExpandedAutoActionsEngine::open_visual_studio(HWND owner_hwnd) {
    // Close any legacy standalone Studio window from an older hot-reload generation
    static constexpr wchar_t kLegacyTitle[] = L"CSP-Turbo Expanded Auto-Actions Studio (Record & Natural-Language Blocks)";
    if (HWND stale = FindWindowW(nullptr, kLegacyTitle); stale && IsWindow(stale)) {
        DestroyWindow(stale);
    }
    configure_palette_host(exe_base_);
    palette_host_.show_or_focus(owner_hwnd);
}

inline LRESULT CALLBACK ExpandedAutoActionsEngine::studio_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        return studio_wnd_proc_impl(hwnd, msg, wp, lp);
    } catch (...) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

inline LRESULT ExpandedAutoActionsEngine::studio_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static constexpr int kLeftW     = 232;
    static constexpr int kTopH      = 38;
    static constexpr int kSubHdrH   = 24;
    static constexpr int kActRowH   = 26;
    static constexpr int kPalRowH   = 25;
    static constexpr int kRowH      = 32;
    static constexpr int kEditH     = 92;
    static constexpr int kTipH      = 54;
    static constexpr int kSbW       = 9;
    static constexpr int kGutterW   = 34;
    static constexpr int kDocCardH  = 38;
    static constexpr UINT_PTR kTimerScriptHl = 901;

    const auto& pal_rows  = get_block_palette_rows();
    const int kPalRowCount = static_cast<int>(pal_rows.size());
    const auto& crit_rows = get_criteria_display_rows();
    const int kCritRowCount = static_cast<int>(crit_rows.size());
    int kCritDefCount = 0;
    const auto* kCritDefs = actions_dsl::get_condition_criteria(kCritDefCount);

    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
        return cs != nullptr;
    }
    auto* st = reinterpret_cast<StudioUiState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    struct StudioLayout {
        int  cw = 0, ch = 0;
        // Top toolbar buttons: 0=Rec, 1=Blocks, 2=Script, 3=Trigger, 4=DryRun, 5=Run, 6=Save, 7=Discard, 8=? Docs
        RECT tb[9]{};
        // Left pane (full-height MY ACTIONS)
        RECT rc_act_hdr{}, rc_act_ren{}, rc_act_dup{}, rc_act_new{};
        RECT rc_act_list{}, rc_act_sb{};
        // Right pane (full-height BLOCKS / IF CRITERIA palette in Blocks Mode)
        bool pal_visible = false;
        RECT rc_pal_hdr{}, rc_pal_tab_blk{}, rc_pal_tab_crit{};
        RECT rc_pal_list{}, rc_pal_sb{};
        // Center workspace
        RECT rc_c_hdr{}, rc_hdr_undo{}, rc_hdr_redo{};
        RECT rc_canvas{}, rc_canvas_sb{};
        RECT rc_gutter{};
        RECT rc_script_box{};
        bool docs_visible = false;
        RECT rc_docs_hdr{}, rc_docs_list{}, rc_docs_sb{};
        RECT rc_docs_detail_hdr{}, rc_docs_insert{}, rc_docs_copy{}, rc_docs_detail_box{};
        RECT rc_edit{};
        RECT ed_box[3]{}; // lhs, op, rhs outer 1px frames
        bool sel_is_cond  = false;
        bool ed_enabled[3]{ false, false, false };
        bool has_pick[3]{ false, false, false };
        UuidGrabKind ed_uuid_kind[3]{ UuidGrabKind::None, UuidGrabKind::None, UuidGrabKind::None };
        RECT rc_ed_pick[3]{};
        RECT rc_ed_uuid[3]{};
        int  ed_extra_r[3]{ 0, 0, 0 };
        RECT rc_tip{};
    };

    auto calc_layout = [&]() -> StudioLayout {
        StudioLayout L{};
        RECT cr{};
        GetClientRect(hwnd, &cr);
        L.cw = std::max(520, static_cast<int>(cr.right - cr.left));
        L.ch = std::max(340, static_cast<int>(cr.bottom - cr.top));

        // Responsive top toolbar (left-to-right + right-to-left, ZERO overlap!)
        const int tby = (kTopH - 24) / 2;
        int rx = L.cw - 10;
        L.tb[6] = { rx - 62, tby, rx, tby + 24 }; rx = L.tb[6].left - 5;  // Save
        L.tb[7] = { rx - 62, tby, rx, tby + 24 }; rx = L.tb[7].left - 8;  // Discard (right next to Save!)
        L.tb[5] = { rx - 64, tby, rx, tby + 24 }; rx = L.tb[5].left - 5;  // Run
        L.tb[4] = { rx - 62, tby, rx, tby + 24 }; rx = L.tb[4].left - 8;  // Dry-Run
        L.tb[8] = { rx - 58, tby, rx, tby + 24 }; rx = L.tb[8].left - 8;  // ? Docs toggle (Blocks + Script!)

        int lx = 10;
        L.tb[0] = { lx, tby, lx + 78, tby + 24 }; lx = L.tb[0].right + 8;  // Record
        L.tb[1] = { lx, tby, lx + 60, tby + 24 }; lx = L.tb[1].right;      // Blocks (segmented)
        L.tb[2] = { lx, tby, lx + 58, tby + 24 };                          // Script (segmented)
        L.tb[3] = { 0, 0, 0, 0 }; // Placed inside the Steps column Inspector below!

        // Left sidebar: FULL WINDOW HEIGHT dedicated to MY ACTIONS!
        L.rc_act_hdr  = { 0, kTopH, kLeftW, kTopH + kSubHdrH };
        L.rc_act_new  = { kLeftW - 24, kTopH + 3, kLeftW - 5, kTopH + kSubHdrH - 4 };
        L.rc_act_dup  = { L.rc_act_new.left - 34, kTopH + 3, L.rc_act_new.left - 3, kTopH + kSubHdrH - 4 };
        L.rc_act_ren  = { L.rc_act_dup.left - 34, kTopH + 3, L.rc_act_dup.left - 3, kTopH + kSubHdrH - 4 };
        L.rc_act_list = { 0, L.rc_act_hdr.bottom, kLeftW, L.ch };
        L.rc_act_sb   = { kLeftW - kSbW, L.rc_act_list.top, kLeftW, L.rc_act_list.bottom };

        // Center workspace + Right-side BLOCKS palette (full height in Blocks Mode!) + optional Docs drawer
        const int cx  = kLeftW + 1;
        const bool want_docs = st->script_mode ? st->show_docs : st->show_docs_blk;
        L.docs_visible = want_docs && (L.cw - cx >= 460);
        int right_edge = L.cw;

        if (L.docs_visible) {
            const int docs_w = std::clamp(static_cast<int>((L.cw - cx) * (st->script_mode ? 0.44f : 0.36f)), 270, 420);
            const int dl = right_edge - docs_w;
            const int dr = right_edge;
            const int dh_total = std::max(140, static_cast<int>(L.ch - (kTopH + kSubHdrH)));
            const int list_h   = std::clamp(static_cast<int>(dh_total * 0.40f), 96, 260);
            L.rc_docs_hdr        = { dl, kTopH, dr, kTopH + kSubHdrH };
            L.rc_docs_list       = { dl, L.rc_docs_hdr.bottom, dr, L.rc_docs_hdr.bottom + list_h };
            L.rc_docs_sb         = { dr - kSbW, L.rc_docs_list.top, dr, L.rc_docs_list.bottom };
            L.rc_docs_detail_hdr = { dl, L.rc_docs_list.bottom, dr, L.rc_docs_list.bottom + kSubHdrH };
            L.rc_docs_copy       = { dr - 48, L.rc_docs_detail_hdr.top + 3, dr - 5, L.rc_docs_detail_hdr.bottom - 3 };
            L.rc_docs_insert     = { L.rc_docs_copy.left - 62, L.rc_docs_detail_hdr.top + 3, L.rc_docs_copy.left - 4, L.rc_docs_detail_hdr.bottom - 3 };
            L.rc_docs_detail_box = { dl, L.rc_docs_detail_hdr.bottom, dr, L.ch };
            right_edge = dl - 1;
        }

        // Right-side full-height BLOCKS / IF CRITERIA palette in Blocks Mode (auto-hides only if narrow window + Docs open)
        if (!st->script_mode && (right_edge - cx >= 440)) {
            const int pal_w = std::clamp(static_cast<int>((right_edge - cx) * 0.28f), 204, 238);
            const int pl = right_edge - pal_w;
            const int pr = right_edge;
            const int mid = pl + (pal_w * 46) / 100;
            L.pal_visible     = true;
            L.rc_pal_hdr      = { pl, kTopH, pr, kTopH + kSubHdrH };
            L.rc_pal_tab_blk  = { pl, kTopH, mid, kTopH + kSubHdrH - 1 };
            L.rc_pal_tab_crit = { mid, kTopH, pr, kTopH + kSubHdrH - 1 };
            L.rc_pal_list     = { pl, L.rc_pal_hdr.bottom, pr, L.ch };
            L.rc_pal_sb       = { pr - kSbW, L.rc_pal_list.top, pr, L.rc_pal_list.bottom };
            right_edge = pl - 1;
        } else {
            L.pal_visible     = false;
            L.rc_pal_hdr      = { 0, 0, 0, 0 };
            L.rc_pal_tab_blk  = { 0, 0, 0, 0 };
            L.rc_pal_tab_crit = { 0, 0, 0, 0 };
            L.rc_pal_list     = { 0, 0, 0, 0 };
            L.rc_pal_sb       = { 0, 0, 0, 0 };
        }

        const int work_r = right_edge;
        const int cw2    = work_r - cx;

        L.rc_c_hdr     = { cx, kTopH, work_r, kTopH + kSubHdrH };
        {
            int hx = work_r - 6;
            if (!st->redo_stack.empty()) {
                L.rc_hdr_redo = { hx - 44, kTopH + 3, hx, kTopH + kSubHdrH - 4 };
                hx = L.rc_hdr_redo.left - 4;
            }
            if (!st->undo_stack.empty()) {
                L.rc_hdr_undo = { hx - 52, kTopH + 3, hx, kTopH + kSubHdrH - 4 };
            }
        }
        L.rc_tip       = { cx, L.ch - kTipH, work_r, L.ch };
        // Inspector sits at the TOP of the Steps column (Trigger row in both modes + Step Inspector fields in Blocks mode!)
        const int edit_h = st->script_mode ? 30 : kEditH;
        L.rc_edit      = { cx, L.rc_c_hdr.bottom, work_r, L.rc_c_hdr.bottom + edit_h };
        L.rc_canvas    = { cx, L.rc_edit.bottom, work_r, L.rc_tip.top };
        L.rc_canvas_sb = { work_r - kSbW, L.rc_canvas.top, work_r, L.rc_canvas.bottom };
        L.rc_gutter    = { L.rc_canvas.left, L.rc_canvas.top, L.rc_canvas.left + kGutterW, L.rc_canvas.bottom };
        L.rc_script_box= { L.rc_gutter.right, L.rc_canvas.top, work_r, L.rc_canvas.bottom };

        // Inspector row 0: Action Trigger dropdown inside the Steps column!
        if (cw2 >= 140) {
            L.tb[3] = { cx + 8, L.rc_edit.top + 4, work_r - 8, L.rc_edit.top + 26 };
        }
        // Inspector row 2: 3 dark bordered EDIT frames (changes update immediately — no Apply button!)
        const int ey = L.rc_edit.top + 60;
        const int pad_x = 8;
        const int gap = 8;
        const int usable = std::max(120, cw2 - pad_x * 2 - gap * 2);
        const int w0 = usable * 34 / 100;
        const int w1 = usable * 26 / 100;
        const int w2 = usable - w0 - w1;
        L.ed_box[0] = { cx + pad_x, ey, cx + pad_x + w0, ey + 24 };
        L.ed_box[1] = { L.ed_box[0].right + gap, ey, L.ed_box[0].right + gap + w1, ey + 24 };
        L.ed_box[2] = { L.ed_box[1].right + gap, ey, L.ed_box[1].right + gap + w2, ey + 24 };
        if (!st->script_mode && st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
            const auto& blks = st->acts[st->sel_action].blocks;
            if (st->sel_block >= 0 && st->sel_block < static_cast<int>(blks.size())) {
                const auto& sb = blks[st->sel_block];
                std::wstring live_lhs = sb.lhs;
                std::wstring live_op  = sb.op;
                if (st->ed_lhs && IsWindow(st->ed_lhs) && !st->in_sync_edits && IsWindowEnabled(st->ed_lhs)) {
                    wchar_t b1[256]{};
                    GetWindowTextW(st->ed_lhs, b1, 256);
                    live_lhs = b1;
                }
                if (st->ed_op && IsWindow(st->ed_op) && !st->in_sync_edits && IsWindowEnabled(st->ed_op)) {
                    wchar_t b2[256]{};
                    GetWindowTextW(st->ed_op, b2, 256);
                    live_op = b2;
                }
                const auto fspec = get_inspector_field_spec(sb.kind, live_lhs, live_op, st->acts, st->sel_action);
                L.sel_is_cond = fspec.use_cond_pickers;
                for (int i = 0; i < 3; ++i) {
                    L.ed_enabled[i]   = fspec.enabled[i] && !(i == 2 && is_tool_fx_value(sb.rhs));
                    L.has_pick[i]     = fspec.has_pick(i);
                    L.ed_uuid_kind[i] = fspec.enabled[i] ? fspec.uuid_btn[i] : UuidGrabKind::None;
                    int right_cur = L.ed_box[i].right - 1;
                    if (L.ed_enabled[i] && L.has_pick[i]) {
                        L.rc_ed_pick[i] = { right_cur - 20, L.ed_box[i].top + 1, right_cur, L.ed_box[i].bottom - 1 };
                        right_cur = L.rc_ed_pick[i].left;
                    }
                    if (L.ed_enabled[i] && L.ed_uuid_kind[i] != UuidGrabKind::None) {
                        const int uw = 58;
                        if (right_cur - uw > L.ed_box[i].left + 40) {
                            L.rc_ed_uuid[i] = { right_cur - uw, L.ed_box[i].top + 1, right_cur, L.ed_box[i].bottom - 1 };
                            right_cur = L.rc_ed_uuid[i].left;
                        } else {
                            L.ed_uuid_kind[i] = UuidGrabKind::None;
                        }
                    }
                    L.ed_extra_r[i] = (L.ed_box[i].right - 1) - right_cur;
                }
            }
        }
        return L;
    };

    auto clamp_sc = [](int& sc, int count, int row_h, const RECT& r) {
        const int vh = std::max(1, static_cast<int>(r.bottom - r.top));
        sc = std::clamp(sc, 0, std::max(0, count * row_h - vh));
    };

    auto sb_thumb = [](const RECT& sb, int count, int row_h, int sc, const RECT& lr) -> RECT {
        const int vh = std::max(1, static_cast<int>(lr.bottom - lr.top));
        const int th = count * row_h;
        if (th <= vh) return RECT{ 0, 0, 0, 0 };
        const int trk = std::max(1, static_cast<int>(sb.bottom - sb.top));
        const int h   = std::max(26, (trk * vh) / th);
        const int max_sc = std::max(1, th - vh);
        const int ty = static_cast<int>(sb.top) + ((trk - h) * std::clamp(sc, 0, max_sc)) / max_sc;
        return RECT{ sb.left + 2, ty + 2, sb.right - 2, ty + h - 2 };
    };

    auto make_default_block = [](ActionBlockKind k) -> ActionBlock {
        return make_new_block_for_palette(k);
    };

    auto layout_children = [&](bool force = false) -> bool {
        const StudioLayout L = calc_layout();
        if (!force && L.cw == st->last_edit_cw && L.ch == st->last_edit_ch &&
            st->script_mode == st->last_edit_sm && L.docs_visible == st->last_edit_dc &&
            L.ed_extra_r[0] == st->last_edit_extra_r[0] &&
            L.ed_extra_r[1] == st->last_edit_extra_r[1] &&
            L.ed_extra_r[2] == st->last_edit_extra_r[2]) {
            return false;
        }
        st->last_edit_cw         = L.cw;
        st->last_edit_ch         = L.ch;
        st->last_edit_sm         = st->script_mode;
        st->last_edit_dc         = L.docs_visible;
        st->last_edit_extra_r[0] = L.ed_extra_r[0];
        st->last_edit_extra_r[1] = L.ed_extra_r[1];
        st->last_edit_extra_r[2] = L.ed_extra_r[2];

        struct Spec { HWND h; bool vis; int x, y, w, hgt; };
        Spec specs[5] = {
            { st->script_edit, st->script_mode,
              L.rc_script_box.left + 2, L.rc_script_box.top + 2,
              std::max(80, static_cast<int>(L.rc_script_box.right - L.rc_script_box.left) - 4),
              std::max(60, static_cast<int>(L.rc_script_box.bottom - L.rc_script_box.top) - 4) },
            { st->docs_detail_edit, L.docs_visible,
              L.rc_docs_detail_box.left + 4, L.rc_docs_detail_box.top + 4,
              std::max(80, static_cast<int>(L.rc_docs_detail_box.right - L.rc_docs_detail_box.left) - 8),
              std::max(40, static_cast<int>(L.rc_docs_detail_box.bottom - L.rc_docs_detail_box.top) - 8) },
            { st->ed_lhs, !st->script_mode,
              L.ed_box[0].left + 4, L.ed_box[0].top + 4,
              std::max(24, static_cast<int>(L.ed_box[0].right - L.ed_box[0].left) - 8 - L.ed_extra_r[0]),
              std::max(14, static_cast<int>(L.ed_box[0].bottom - L.ed_box[0].top) - 6) },
            { st->ed_op, !st->script_mode,
              L.ed_box[1].left + 4, L.ed_box[1].top + 4,
              std::max(24, static_cast<int>(L.ed_box[1].right - L.ed_box[1].left) - 8 - L.ed_extra_r[1]),
              std::max(14, static_cast<int>(L.ed_box[1].bottom - L.ed_box[1].top) - 6) },
            { st->ed_rhs, !st->script_mode,
              L.ed_box[2].left + 4, L.ed_box[2].top + 4,
              std::max(24, static_cast<int>(L.ed_box[2].right - L.ed_box[2].left) - 8 - L.ed_extra_r[2]),
              std::max(14, static_cast<int>(L.ed_box[2].bottom - L.ed_box[2].top) - 6) },
        };

        bool any_changed = false;
        HDWP hdwp = nullptr;
        for (int i = 0; i < 5; ++i) {
            const auto& sp = specs[i];
            if (!sp.h) continue;
            auto& c = st->child_cache[i];
            if (!force && c.init && c.vis == sp.vis &&
                (!sp.vis || (c.x == sp.x && c.y == sp.y && c.w == sp.w && c.h == sp.hgt))) {
                continue;
            }
            const bool vis_changed = (!c.init || c.vis != sp.vis);
            c = { true, sp.vis, sp.x, sp.y, sp.w, sp.hgt };
            any_changed = true;
            // SWP_NOREDRAW | SWP_NOCOPYBITS stops child EDIT boxes from painting on top of the
            // stale parent frame before our atomic double-buffered BitBlt completes!
            UINT fl = SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW;
            if (vis_changed || force) fl |= (sp.vis ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
            if (!sp.vis) fl |= SWP_NOMOVE | SWP_NOSIZE;
            if (!hdwp) hdwp = BeginDeferWindowPos(5);
            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, sp.h, nullptr, sp.x, sp.y, sp.w, sp.hgt, fl);
            } else {
                SetWindowPos(sp.h, nullptr, sp.x, sp.y, sp.w, sp.hgt, fl);
            }
        }
        if (hdwp) EndDeferWindowPos(hdwp);
        return any_changed;
    };

    auto sync_block_editor_from_sel = [&](bool sync_pal_tab = true, bool force_pal_sync = false) {
        if (!st->ed_lhs) return;
        if (st->sel_action < 0 || st->sel_action >= static_cast<int>(st->acts.size())) return;
        const auto& blks = st->acts[st->sel_action].blocks;
        st->in_sync_edits = true;
        HWND eds[3] = { st->ed_lhs, st->ed_op, st->ed_rhs };
        const bool has_sel = (st->sel_block >= 0 && st->sel_block < static_cast<int>(blks.size()));
        if (has_sel) {
            const auto& b = blks[st->sel_block];
            const auto fspec = get_inspector_field_spec(b.kind, b.lhs, b.op, st->acts, st->sel_action);
            st->ed_hint[0] = fspec.lhs_hint;
            st->ed_hint[1] = fspec.op_hint;
            st->ed_hint[2] = fspec.rhs_hint;
            SetWindowTextW(st->ed_lhs, b.lhs.c_str());
            SetWindowTextW(st->ed_op,  b.op.c_str());
            // Saved pen dynamics are shown in words and are not for typing; the step keeps the stored value.
            const bool fx_value = is_tool_fx_value(b.rhs);
            SetWindowTextW(st->ed_rhs, shown_state_value(b.rhs).c_str());
            for (int i = 0; i < 3; ++i) {
                if (eds[i]) {
                    EnableWindow(eds[i], (fspec.enabled[i] && !(i == 2 && fx_value)) ? TRUE : FALSE);
                    InvalidateRect(eds[i], nullptr, FALSE);
                }
            }
        } else {
            st->ed_hint[0] = L"(no step selected)";
            st->ed_hint[1] = L"(no step selected)";
            st->ed_hint[2] = L"(no step selected)";
            SetWindowTextW(st->ed_lhs, L"");
            SetWindowTextW(st->ed_op,  L"");
            SetWindowTextW(st->ed_rhs, L"");
            for (int i = 0; i < 3; ++i) {
                if (eds[i]) {
                    EnableWindow(eds[i], FALSE);
                    InvalidateRect(eds[i], nullptr, FALSE);
                }
            }
        }
        if (sync_pal_tab) {
            const bool is_cond = has_sel && actions_dsl::is_any_cond_kind(blks[st->sel_block].kind);
            if (is_cond) {
                if (!st->pal_criteria_tab) {
                    st->pal_criteria_tab    = true;
                    st->pal_tab_auto_opened = true;
                    st->hover_palette       = -1;
                } else if (force_pal_sync) {
                    st->pal_tab_auto_opened = true;
                }
            } else if (force_pal_sync || st->pal_tab_auto_opened) {
                if (st->pal_criteria_tab) {
                    st->pal_criteria_tab = false;
                    st->hover_palette    = -1;
                }
                st->pal_tab_auto_opened = false;
            }
        }
        st->in_sync_edits    = false;
        st->edit_undo_field  = -1;
        InvalidateRect(st->ed_lhs, nullptr, FALSE);
        InvalidateRect(st->ed_op,  nullptr, FALSE);
        InvalidateRect(st->ed_rhs, nullptr, FALSE);
        if (layout_children(false)) {
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        }
    };

    // The whole text: a value cut at 255 characters would be saved that way.
    auto edit_text = [](HWND ed) {
        std::wstring t(static_cast<size_t>(std::max(0, GetWindowTextLengthW(ed))) + 1u, L'\0');
        t.resize(static_cast<size_t>(std::max(0, GetWindowTextW(ed, t.data(), static_cast<int>(t.size())))));
        return t;
    };

    auto apply_block_editor_to_sel = [&]() {
        if (!st->ed_lhs) return;
        if (st->sel_action < 0 || st->sel_action >= static_cast<int>(st->acts.size())) return;
        auto& blks = st->acts[st->sel_action].blocks;
        if (st->sel_block < 0 || st->sel_block >= static_cast<int>(blks.size())) return;
        auto& sb = blks[st->sel_block];
        std::wstring nl = sb.lhs;
        std::wstring no = sb.op;
        std::wstring nr = sb.rhs;
        if (IsWindowEnabled(st->ed_lhs)) nl = edit_text(st->ed_lhs);
        if (IsWindowEnabled(st->ed_op))  no = edit_text(st->ed_op);
        if (IsWindowEnabled(st->ed_rhs)) nr = edit_text(st->ed_rhs);
        if (sb.lhs != nl || sb.op != no || sb.rhs != nr) {
            sb.lhs = nl;
            sb.op  = no;
            sb.rhs = nr;
            st->dirty = true;
        }
    };

    auto sync_doc_detail_text = [&]() {
        if (!st->docs_detail_edit || !IsWindow(st->docs_detail_edit)) return;
        int doc_cnt = 0;
        const auto* docs = get_script_docs(doc_cnt);
        if (doc_cnt <= 0) return;
        st->sel_doc = std::clamp(st->sel_doc, 0, doc_cnt - 1);
        SetWindowTextW(st->docs_detail_edit, docs[st->sel_doc].full_doc);
        SendMessageW(st->docs_detail_edit, EM_SETSEL, 0, 0);
        SendMessageW(st->docs_detail_edit, EM_SCROLLCARET, 0, 0);
    };

    auto copy_text_to_clipboard = [&](const wchar_t* text) -> bool {
        if (!text || !text[0]) return false;
        if (!OpenClipboard(hwnd)) return false;
        EmptyClipboard();
        const size_t len = std::wcslen(text);
        HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, (len + 1) * sizeof(wchar_t));
        bool ok = false;
        if (hg) {
            void* dst = GlobalLock(hg);
            if (dst) {
                std::memcpy(dst, text, (len + 1) * sizeof(wchar_t));
                GlobalUnlock(hg);
                if (SetClipboardData(CF_UNICODETEXT, hg)) {
                    ok = true;
                } else {
                    GlobalFree(hg);
                }
            } else {
                GlobalFree(hg);
            }
        }
        CloseClipboard();
        return ok;
    };

    auto act_row_chk_rc = [&](int row_y) -> RECT {
        return RECT{ 7, row_y + 5, 22, row_y + kActRowH - 6 };
    };

    auto act_row_del_rc = [&](const StudioLayout& L, int row_y) -> RECT {
        return RECT{ L.rc_act_sb.left - 21, row_y + 4, L.rc_act_sb.left - 4, row_y + kActRowH - 5 };
    };

    auto canvas_step_card_and_btns = [&](const StudioLayout& L, int row_idx, const ActionBlock& blk, RECT& out_card, RECT out_btns[4]) {
        const int base_x = static_cast<int>(L.rc_canvas.left) + 34;
        const int max_r  = static_cast<int>(L.rc_canvas_sb.left) - 10;
        const int y      = static_cast<int>(L.rc_canvas.top) + 6 + row_idx * kRowH - st->scroll_canvas;
        const int bx     = base_x + blk.indent * 22;
        const int bw     = std::max(120, max_r - bx);
        out_card = RECT{ bx, y, bx + bw, y + kRowH - 4 };
        static constexpr int kSbw[4] = { 50, 40, 34, 20 }; // Wrap If, +Else, Pick, x
        const bool show_pick = block_supports_pick(blk);
        int rx = out_card.right - 5;
        for (int k = 3; k >= 0; --k) {
            if (k == 2 && !show_pick) {
                out_btns[k] = RECT{ 0, 0, 0, 0 };
                continue;
            }
            out_btns[k] = RECT{ rx - kSbw[k], out_card.top + 4, rx, out_card.bottom - 4 };
            rx = out_btns[k].left - 3;
        }
    };

    auto push_undo = [&](const std::wstring& label) {
        st->edit_undo_field = -1;
        StudioSnapshot snap{};
        snap.acts       = st->acts;
        snap.sel_action = st->sel_action;
        snap.sel_block  = st->sel_block;
        snap.label      = label;
        st->undo_stack.push_back(std::move(snap));
        if (st->undo_stack.size() > 40) {
            st->undo_stack.erase(st->undo_stack.begin());
        }
        st->redo_stack.clear();
    };

    auto perform_undo = [&]() {
        if (st->undo_stack.empty()) return;
        StudioSnapshot cur{};
        cur.acts       = st->acts;
        cur.sel_action = st->sel_action;
        cur.sel_block  = st->sel_block;
        cur.label      = st->undo_stack.back().label;
        st->redo_stack.push_back(std::move(cur));

        StudioSnapshot prev = std::move(st->undo_stack.back());
        st->undo_stack.pop_back();
        const std::wstring restored_lbl = prev.label;
        st->acts       = std::move(prev.acts);
        if (st->acts.empty()) st->acts = make_beginner_starter_templates();
        st->sel_action = std::clamp(prev.sel_action, 0, static_cast<int>(st->acts.size()) - 1);
        const int nb   = static_cast<int>(st->acts[st->sel_action].blocks.size());
        st->sel_block  = (nb == 0) ? -1 : std::clamp(prev.sel_block, 0, nb - 1);
        if (st->engine && (restored_lbl.rfind(L"Delete action ", 0) == 0 || restored_lbl.rfind(L"Rename ", 0) == 0 ||
                           restored_lbl.rfind(L"Enable ", 0) == 0 || restored_lbl.rfind(L"Disable ", 0) == 0)) {
            st->engine->set_actions_and_save(st->acts, hwnd);
            st->dirty = false;
        } else {
            st->dirty = true;
        }
        sync_block_editor_from_sel();
        if (st->script_mode && st->script_edit) {
            st->in_highlight = true;
            SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
            st->in_highlight = false;
            apply_script_highlighting_and_diagnostics(hwnd, st);
        }
        st->status_banner = L"Undid: " + restored_lbl;
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    auto perform_redo = [&]() {
        if (st->redo_stack.empty()) return;
        StudioSnapshot cur{};
        cur.acts       = st->acts;
        cur.sel_action = st->sel_action;
        cur.sel_block  = st->sel_block;
        cur.label      = st->redo_stack.back().label;
        st->undo_stack.push_back(std::move(cur));

        StudioSnapshot next = std::move(st->redo_stack.back());
        st->redo_stack.pop_back();
        const std::wstring redone_lbl = next.label;
        st->acts       = std::move(next.acts);
        if (st->acts.empty()) st->acts = make_beginner_starter_templates();
        st->sel_action = std::clamp(next.sel_action, 0, static_cast<int>(st->acts.size()) - 1);
        const int nb   = static_cast<int>(st->acts[st->sel_action].blocks.size());
        st->sel_block  = (nb == 0) ? -1 : std::clamp(next.sel_block, 0, nb - 1);
        if (st->engine && (redone_lbl.rfind(L"Delete action ", 0) == 0 || redone_lbl.rfind(L"Rename ", 0) == 0 ||
                           redone_lbl.rfind(L"Enable ", 0) == 0 || redone_lbl.rfind(L"Disable ", 0) == 0)) {
            st->engine->set_actions_and_save(st->acts, hwnd);
            st->dirty = false;
        } else {
            st->dirty = true;
        }
        sync_block_editor_from_sel();
        if (st->script_mode && st->script_edit) {
            st->in_highlight = true;
            SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
            st->in_highlight = false;
            apply_script_highlighting_and_diagnostics(hwnd, st);
        }
        st->status_banner = L"Redid: " + redone_lbl;
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    auto duplicate_selected_action = [&]() {
        if (st->sel_action < 0 || st->sel_action >= static_cast<int>(st->acts.size())) return;
        if (st->script_mode) {
            st->acts[st->sel_action].blocks = actions_dsl::parse_from_script(read_script_text(st->script_edit));
        } else {
            apply_block_editor_to_sel();
        }
        const ExpandedAutoAction src = st->acts[st->sel_action];
        push_undo(L"Duplicate \"" + src.name + L"\"");

        ExpandedAutoAction copy = src;
        auto name_taken = [&](const std::wstring& cand) -> bool {
            for (const auto& a : st->acts) {
                if (actions_dsl::lower_w(a.name) == actions_dsl::lower_w(cand)) return true;
            }
            return false;
        };
        std::wstring base = src.name + L" Copy";
        std::wstring next_name = base;
        for (int n = 2; name_taken(next_name) && n < 100; ++n) {
            next_name = base + L" " + std::to_wstring(n);
        }
        copy.name = next_name;
        const int ins_idx = st->sel_action + 1;
        st->acts.insert(st->acts.begin() + ins_idx, std::move(copy));
        st->sel_action = ins_idx;
        st->sel_block  = st->acts[ins_idx].blocks.empty() ? -1 : 0;
        st->scroll_canvas = 0;
        st->dirty = true;
        sync_block_editor_from_sel(true, true);
        if (st->script_mode && st->script_edit) {
            st->in_highlight = true;
            SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[ins_idx]).c_str());
            st->in_highlight = false;
            apply_script_highlighting_and_diagnostics(hwnd, st);
        }
        st->status_banner = L"Duplicated as \"" + next_name + L"\"";
        SetFocus(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    auto delete_action_at = [&](int idx) {
        if (st->acts.size() <= 1 || idx < 0 || idx >= static_cast<int>(st->acts.size())) return;
        if (!st->script_mode) apply_block_editor_to_sel();
        const std::wstring del_name = st->acts[idx].name;
        push_undo(L"Delete action \"" + del_name + L"\"");
        st->acts.erase(st->acts.begin() + idx);
        if (st->sel_action >= idx) {
            st->sel_action = std::clamp(st->sel_action - 1, 0, static_cast<int>(st->acts.size()) - 1);
        }
        st->sel_block = st->acts[st->sel_action].blocks.empty() ? -1 : 0;
        // Persist deletion immediately (matching rename_selected_action) so closing Studio
        // without clicking Save never brings a deleted action back, while Ctrl+Z still undoes!
        if (st->engine) st->engine->set_actions_and_save(st->acts, hwnd);
        st->dirty = false;
        sync_block_editor_from_sel(true, true);
        if (st->script_mode && st->script_edit) {
            st->in_highlight = true;
            SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
            st->in_highlight = false;
            apply_script_highlighting_and_diagnostics(hwnd, st);
        }
        st->status_banner = L"Deleted & saved \"" + del_name + L"\"  \x2014  click Undo or press Ctrl+Z to restore";
        SetFocus(hwnd);
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    auto rename_selected_action = [&]() {
        if (st->sel_action < 0 || st->sel_action >= static_cast<int>(st->acts.size())) return;
        apply_block_editor_to_sel();
        const std::wstring cur = st->acts[st->sel_action].name;
        bool accepted = false;
        std::wstring next = show_input_prompt_modal(
            L"Enter new name for this Turbo+ Action:",
            cur,
            st->theme,
            L"Rename Turbo+ Action",
            &accepted
        );
        if (!accepted) return;
        next = actions_dsl::trim_w(next);
        if (next.empty() || next == cur) return;
        push_undo(L"Rename \"" + cur + L"\"");
        st->acts[st->sel_action].name = next;
        if (st->engine) st->engine->set_actions_and_save(st->acts, hwnd);
        st->dirty = false;
        st->status_banner = L"Renamed action to \"" + next + L"\" (updated in Shortcut Settings)";
        InvalidateRect(hwnd, nullptr, FALSE);
    };

    // Hold Space to Scroll: each of the four panes pans on its own (child EDITs are never panned).
    if (PanelSpacePan::wants(hwnd, msg)) {
        const StudioLayout L = calc_layout();
        int doc_cnt = 0;
        get_script_docs(doc_cnt);
        const int n_blk = (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()))
                            ? static_cast<int>(st->acts[st->sel_action].blocks.size()) : 0;
        auto max_of = [](int count, int row_h, const RECT& r) {
            return std::max(0, count * row_h - std::max(1, static_cast<int>(r.bottom - r.top)));
        };
        auto minus_sb = [](RECT r, const RECT& sb) { r.right = std::min(r.right, sb.left); return r; };
        PanRegion regs[4]{};
        int n = 0;
        regs[n].viewport = minus_sb(L.rc_act_list, L.rc_act_sb);
        regs[n].pos_y    = &st->scroll_acts;
        regs[n].max_y    = max_of(static_cast<int>(st->acts.size()), kActRowH, L.rc_act_list);
        ++n;
        if (L.pal_visible) {
            regs[n].viewport = minus_sb(L.rc_pal_list, L.rc_pal_sb);
            regs[n].pos_y    = st->pal_criteria_tab ? &st->scroll_crit : &st->scroll_pal;
            regs[n].max_y    = max_of(st->pal_criteria_tab ? kCritRowCount : kPalRowCount, kPalRowH, L.rc_pal_list);
            ++n;
        }
        if (!st->script_mode) {
            regs[n].viewport = minus_sb(L.rc_canvas, L.rc_canvas_sb);
            regs[n].pos_y    = &st->scroll_canvas;
            regs[n].max_y    = max_of(n_blk, kRowH, L.rc_canvas);
            ++n;
        }
        if (L.docs_visible) {
            regs[n].viewport = minus_sb(L.rc_docs_list, L.rc_docs_sb);
            regs[n].pos_y    = &st->scroll_docs;
            regs[n].max_y    = max_of(doc_cnt, kDocCardH, L.rc_docs_list);
            ++n;
        }
        PanHost host{};
        host.regions    = regs;
        host.count      = n;
        host.ctx        = st;
        host.suppressed = st->dragging || st->drag_act || st->drag_sb_pane != -1;
        host.on_begin   = [](void* c, HWND, int) noexcept { close_all_studio_popups(static_cast<StudioUiState*>(c)); };
        LRESULT psp_res = 0;
        if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
    }

    switch (msg) {
        case WM_CREATE: {
            st->br_bg       = CreateSolidBrush(st->theme.bg);
            st->br_list     = CreateSolidBrush(st->theme.list_bg);
            st->br_disabled = CreateSolidBrush(disabled_field_bg(st->theme));
            st->font_ui    = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_bold  = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_small = CreateFontW(-11, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_badge = CreateFontW(-10, 0, 0, 0, FW_BOLD,     FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_mono  = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Consolas");

            // Load RichEdit 5.0 (Msftedit.dll) for live syntax + error highlighting!
            static HMODULE s_msftedit = LoadLibraryW(L"Msftedit.dll");
            const wchar_t* ed_cls = s_msftedit ? MSFTEDIT_CLASS : L"EDIT";
            st->script_edit = CreateWindowExW(0, ed_cls, L"",
                                              WS_CHILD | WS_CLIPSIBLINGS | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_AUTOHSCROLL | ES_WANTRETURN | ES_NOHIDESEL,
                                              0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(501), nullptr, nullptr);
            st->is_richedit = (s_msftedit != nullptr && st->script_edit != nullptr);
            if (!st->script_edit) {
                st->script_edit = CreateWindowExW(0, L"EDIT", L"",
                                                  WS_CHILD | WS_CLIPSIBLINGS | WS_VSCROLL | WS_HSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                                                  0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(501), nullptr, nullptr);
                st->is_richedit = false;
            }
            SendMessageW(st->script_edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_mono), TRUE);
            if (st->is_richedit) {
                configure_csp_richedit(st->script_edit, st->theme, L"Consolas", 190);
                SendMessageW(st->script_edit, EM_SETEVENTMASK, 0, ENM_CHANGE | ENM_SELCHANGE | ENM_SCROLL);
            } else {
                enable_csp_dark_scrollbars(st->script_edit, st->theme.is_dark);
            }

            // Borderless EDIT boxes framed by crisp 1px CSP borders in WM_PAINT (zero harsh OS borders!)
            st->ed_lhs = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | ES_AUTOHSCROLL, 0, 0, 80, 18, hwnd, reinterpret_cast<HMENU>(502), nullptr, nullptr);
            st->ed_op  = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | ES_AUTOHSCROLL, 0, 0, 80, 18, hwnd, reinterpret_cast<HMENU>(503), nullptr, nullptr);
            st->ed_rhs = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | ES_AUTOHSCROLL, 0, 0, 80, 18, hwnd, reinterpret_cast<HMENU>(504), nullptr, nullptr);
            SendMessageW(st->ed_lhs, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            SendMessageW(st->ed_op,  WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            SendMessageW(st->ed_rhs, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_ui), TRUE);
            enable_csp_dark_scrollbars(st->ed_lhs, st->theme.is_dark);
            enable_csp_dark_scrollbars(st->ed_op,  st->theme.is_dark);
            enable_csp_dark_scrollbars(st->ed_rhs, st->theme.is_dark);
            // Subclass the 3 Step Inspector EDIT boxes to render crisp dark/light gray placeholder hints!
            {
                HWND eds[3] = { st->ed_lhs, st->ed_op, st->ed_rhs };
                for (int i = 0; i < 3; ++i) {
                    if (!eds[i]) continue;
                    SetPropW(eds[i], L"CSPTurboHintSt",  st);
                    SetPropW(eds[i], L"CSPTurboHintIdx", reinterpret_cast<HANDLE>(static_cast<intptr_t>(i)));
                    st->orig_ed_proc[i] = reinterpret_cast<WNDPROC>(
                        SetWindowLongPtrW(eds[i], GWLP_WNDPROC,
                                          reinterpret_cast<LONG_PTR>(&ExpandedAutoActionsEngine::hint_edit_subclass_proc)));
                }
            }

            // Scrollable read-only in-depth Script Syntax & Code Docs detail viewer (selectable + copyable!)
            st->docs_detail_edit = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | WS_CLIPSIBLINGS | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_NOHIDESEL,
                0, 0, 100, 100, hwnd, reinterpret_cast<HMENU>(505), nullptr, nullptr
            );
            if (st->docs_detail_edit) {
                SendMessageW(st->docs_detail_edit, WM_SETFONT, reinterpret_cast<WPARAM>(st->font_mono), TRUE);
                enable_csp_dark_scrollbars(st->docs_detail_edit, st->theme.is_dark);
                sync_doc_detail_text();
            }

            if (!st->acts.empty() && !st->acts[0].blocks.empty()) {
                st->sel_block = 0;
                sync_block_editor_from_sel();
            }
            layout_children(true);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SHOWWINDOW:
            if (wp == FALSE && st) close_all_studio_popups(st);
            break;
        case WM_NCPAINT:
            return 0;
        case WM_NCCALCSIZE:
            // Return 0 (NOT WVR_REDRAW!) so Win32 preserves existing surface bits during resize
            // until our atomic double-buffered BitBlt paints the new frame (zero frame flicker!).
            return 0;
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_SETCURSOR: {
            const bool over_interactive =
                (st->hover_action != -1 || st->hover_act_chk != -1 || st->hover_act_del != -1 ||
                 st->hover_palette != -1 || st->hover_canvas != -1 || st->hover_canvas_btn != -1 ||
                 st->hover_doc != -1 || st->hover_btn != -1 || st->hover_sb != -1 ||
                 st->dragging || st->drag_act || st->drag_sb_pane != -1);
            LRESULT cur_res = 0;
            if (handle_csp_hosted_setcursor(hwnd, wp, lp, cur_res, over_interactive ? csp_hand_cursor() : csp_arrow_cursor())) {
                return cur_res;
            }
            break;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HWND ctl = reinterpret_cast<HWND>(lp);
            const bool is_disabled_ed = (ctl == st->ed_lhs || ctl == st->ed_op || ctl == st->ed_rhs) && !IsWindowEnabled(ctl);
            if (is_disabled_ed && st->br_disabled) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, disabled_field_text(st->theme));
                SetBkColor(hdc, disabled_field_bg(st->theme));
                return reinterpret_cast<LRESULT>(st->br_disabled);
            }
            if (st->br_list) {
                HDC hdc = reinterpret_cast<HDC>(wp);
                SetTextColor(hdc, st->theme.text);
                SetBkColor(hdc, st->theme.list_bg);
                return reinterpret_cast<LRESULT>(st->br_list);
            }
            break;
        }
        case WM_APP + 0x73: {
            if (st->engine) {
                if (st->engine->is_recording()) {
                    wchar_t sbuf[160]{};
                    st->engine->query_status_text(sbuf, 160);
                    st->status_banner = sbuf;
                } else {
                    st->acts = st->engine->get_actions();
                    if (st->acts.empty()) st->acts = make_beginner_starter_templates();
                    st->sel_action = std::clamp(st->sel_action, 0, static_cast<int>(st->acts.size()) - 1);
                    sync_block_editor_from_sel();
                    layout_children(false);
                    if (st->script_mode) {
                        st->in_highlight = true;
                        SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
                        st->in_highlight = false;
                        apply_script_highlighting_and_diagnostics(hwnd, st);
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case kMsgApplyCritPick: {
            const int mode     = static_cast<int>((wp >> 16) & 0xFFFF);
            const int crit_idx = static_cast<int>(wp & 0xFFFF);
            const int target_i = static_cast<int>(lp);
            if (crit_idx >= 0 && crit_idx < kCritDefCount &&
                st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                const auto& cd = kCritDefs[crit_idx];
                auto& blks = st->acts[st->sel_action].blocks;
                if (target_i >= 0 && target_i < static_cast<int>(blks.size())) {
                    if (mode == 0) {
                        apply_block_editor_to_sel();
                        push_undo(std::wstring(L"Wrap in If (") + cd.label + L")");
                        actions_dsl::wrap_step_in_if(blks, static_cast<size_t>(target_i), cd.subject, cd.default_op, L"");
                        st->sel_block = target_i;
                        st->dirty = true;
                        st->status_banner = std::wstring(L"Wrapped in If: ") + cd.label;
                        sync_block_editor_from_sel();
                        layout_children(false);
                    } else if (mode == 1 && actions_dsl::is_any_cond_kind(blks[target_i].kind)) {
                        push_undo(std::wstring(L"Set condition: ") + cd.label);
                        blks[target_i].lhs = cd.subject;
                        blks[target_i].op  = cd.default_op;
                        blks[target_i].rhs.clear();
                        st->sel_block = target_i;
                        st->dirty = true;
                        st->status_banner = std::wstring(L"Condition set to: ") + cd.label;
                        sync_block_editor_from_sel();
                        layout_children(false);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }
        case kMsgApplyOpPick: {
            int opt_cnt = 0;
            const auto* opts = get_cond_op_options(opt_cnt);
            const int op_idx   = static_cast<int>(wp);
            const int target_i = static_cast<int>(lp);
            if (op_idx >= 0 && op_idx < opt_cnt &&
                st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                auto& blks = st->acts[st->sel_action].blocks;
                if (target_i >= 0 && target_i < static_cast<int>(blks.size()) &&
                    actions_dsl::is_any_cond_kind(blks[target_i].kind)) {
                    push_undo(std::wstring(L"Set match op: ") + opts[op_idx].op_val);
                    blks[target_i].op = opts[op_idx].op_val;
                    if (std::wcscmp(opts[op_idx].op_val, L"is_true") == 0 ||
                        std::wcscmp(opts[op_idx].op_val, L"is_false") == 0) {
                        blks[target_i].rhs.clear();
                    }
                    st->dirty = true;
                    sync_block_editor_from_sel(false);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }
        case kMsgApplyFieldPick: {
            const int field_i  = static_cast<int>(wp);
            const int target_i = static_cast<int>(lp);
            if ((field_i >= 0 && field_i <= 2) &&
                st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                auto& blks = st->acts[st->sel_action].blocks;
                if (target_i >= 0 && target_i < static_cast<int>(blks.size())) {
                    const wchar_t* flbl = (field_i == 0) ? L"Set subject: "
                                        : (field_i == 1) ? L"Set match: " : L"Set value: ";
                    push_undo(std::wstring(flbl) + st->pending_field_val);
                    if (field_i == 0) {
                        blks[target_i].lhs = st->pending_field_val;
                    } else if (field_i == 1) {
                        blks[target_i].op  = st->pending_field_val;
                    } else {
                        blks[target_i].rhs = st->pending_field_val;
                        if (blks[target_i].kind == ActionBlockKind::SwitchSubTool && !st->pending_field_aux.empty()) {
                            blks[target_i].lhs = st->pending_field_aux;
                        }
                    }
                    st->pending_field_aux.clear();
                    st->dirty = true;
                    sync_block_editor_from_sel(false);
                    layout_children(false);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }
        case WM_COMMAND: {
            const int cid  = LOWORD(wp);
            const int code = HIWORD(wp);
            if (cid == 501 && !st->in_highlight) {
                if (code == EN_CHANGE) {
                    st->dirty = true;
                    SetTimer(hwnd, kTimerScriptHl, 120, nullptr);
                } else if (code == EN_VSCROLL || code == EN_UPDATE) {
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            } else if ((cid == 502 || cid == 503 || cid == 504) && code == EN_KILLFOCUS) {
                st->edit_undo_field = -1;
            } else if ((cid == 502 || cid == 503 || cid == 504) && code == EN_CHANGE && !st->in_sync_edits) {
                // Live-apply Step Inspector edits immediately (no Apply button!), with coalesced per-field Undo!
                if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()) &&
                    st->sel_block >= 0 && st->sel_block < static_cast<int>(st->acts[st->sel_action].blocks.size())) {
                    const int fi = cid - 502; // 0 = lhs, 1 = op, 2 = rhs
                    HWND ed_cur = (fi == 0) ? st->ed_lhs : ((fi == 1) ? st->ed_op : st->ed_rhs);
                    auto& sb = st->acts[st->sel_action].blocks[st->sel_block];
                    bool block_changed = false;
                    const bool was_dirty = st->dirty;
                    if (ed_cur && IsWindowEnabled(ed_cur)) {
                        const std::wstring buf = edit_text(ed_cur);
                        std::wstring& dst = (fi == 0) ? sb.lhs : ((fi == 1) ? sb.op : sb.rhs);
                        if (dst != buf) {
                            if (st->edit_undo_action != st->sel_action ||
                                st->edit_undo_block  != st->sel_block  ||
                                st->edit_undo_field  != fi) {
                                push_undo(L"Edit step");
                                st->edit_undo_action = st->sel_action;
                                st->edit_undo_block  = st->sel_block;
                                st->edit_undo_field  = fi;
                            }
                            dst = buf;
                            st->dirty = true;
                            block_changed = true;
                        }
                    }

                    bool edit_area_dirty = false;
                    bool edits_resized = false;
                    if (fi == 0 || fi == 1) {
                        const auto fspec = get_inspector_field_spec(
                            sb.kind, sb.lhs, sb.op, st->acts, st->sel_action);
                        if (st->ed_hint[2] != fspec.rhs_hint) {
                            st->ed_hint[2] = fspec.rhs_hint;
                            if (st->ed_rhs) InvalidateRect(st->ed_rhs, nullptr, FALSE);
                            edit_area_dirty = true;
                        }
                        if (st->ed_rhs) {
                            const bool was_en = (IsWindowEnabled(st->ed_rhs) != FALSE);
                            const bool want_en = fspec.enabled[2] && !is_tool_fx_value(sb.rhs);
                            if (was_en != want_en) {
                                EnableWindow(st->ed_rhs, want_en ? TRUE : FALSE);
                                edit_area_dirty = true;
                            }
                        }
                        if (layout_children(false)) {
                            edit_area_dirty = true;
                            edits_resized = true;
                        }
                    }
                    if (block_changed || edit_area_dirty) {
                        const StudioLayout L = calc_layout();
                        if (block_changed) {
                            InvalidateRect(hwnd, &L.rc_canvas, FALSE);
                            InvalidateRect(hwnd, &L.rc_c_hdr, FALSE);
                            if (!was_dirty) {
                                RECT r_top{ 0, 0, L.cw, kTopH };
                                InvalidateRect(hwnd, &r_top, FALSE);
                            }
                        }
                        if (edit_area_dirty) {
                            if (edits_resized) {
                                RedrawWindow(hwnd, &L.rc_edit, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
                            } else {
                                if (st->ed_rhs) InvalidateRect(st->ed_rhs, nullptr, FALSE);
                                InvalidateRect(hwnd, &L.rc_edit, FALSE);
                            }
                        }
                    }
                }
            }
            return 0;
        }
        case WM_NOTIFY: {
            const auto* nm = reinterpret_cast<const NMHDR*>(lp);
            if (nm && nm->hwndFrom == st->script_edit && nm->code == EN_SELCHANGE && !st->in_highlight) {
                const auto* sc = reinterpret_cast<const SELCHANGE*>(lp);
                st->caret_line = static_cast<int>(SendMessageW(st->script_edit, EM_EXLINEFROMCHAR, 0, static_cast<LPARAM>(sc->chrg.cpMin)));
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_TIMER: {
            if (wp == kTimerScriptHl) {
                KillTimer(hwnd, kTimerScriptHl);
                if (st->script_mode) {
                    apply_script_highlighting_and_diagnostics(hwnd, st);
                }
                return 0;
            }
            break;
        }
        case WM_CAPTURECHANGED:
            if (reinterpret_cast<HWND>(lp) != hwnd) {
                const bool was_active = (st->drag_sb_pane != -1 || st->drag_act || st->dragging);
                st->drag_sb_pane        = -1;
                st->drag_act            = false;
                st->drag_act_moved      = false;
                st->drag_act_src        = -1;
                st->drag_act_drop       = -1;
                st->dragging            = false;
                st->drag_moved          = false;
                st->drag_from_pal       = false;
                st->drag_from_crit      = false;
                st->drop_slot           = -1;
                st->drop_into_container = -1;
                st->drop_onto_cond      = -1;
                if (was_active) InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_SIZE: {
            const int w = LOWORD(lp), h = HIWORD(lp);
            close_trigger_dropdown(st);
            if (w > 0 && h > 0) {
                const bool dims_changed = (w != st->last_wm_w || h != st->last_wm_h);
                st->last_wm_w = w;
                st->last_wm_h = h;
                const bool moved = layout_children(false);
                if (dims_changed || moved) {
                    // Synchronous atomic double-buffered repaint + double-buffered child EDIT sync!
                    RedrawWindow(hwnd, nullptr, nullptr,
                                 RDW_INVALIDATE | RDW_UPDATENOW | (moved ? RDW_ALLCHILDREN : 0));
                }
            }
            return 0;
        }
        case WM_DESTROY: {
            KillTimer(hwnd, kTimerScriptHl);
            close_trigger_dropdown(st);
            if (st->engine) st->engine->studio_hwnd_.store(nullptr, std::memory_order_release);
            // Restore the 3 subclassed EDIT controls BEFORE deleting `st` so child WM_DESTROY never dereferences freed state!
            {
                HWND eds[3] = { st->ed_lhs, st->ed_op, st->ed_rhs };
                for (int i = 0; i < 3; ++i) {
                    if (eds[i] && IsWindow(eds[i])) {
                        if (st->orig_ed_proc[i]) {
                            SetWindowLongPtrW(eds[i], GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(st->orig_ed_proc[i]));
                        }
                        RemovePropW(eds[i], L"CSPTurboHintSt");
                        RemovePropW(eds[i], L"CSPTurboHintIdx");
                    }
                    st->orig_ed_proc[i] = nullptr;
                }
            }
            destroy_studio_bb(st);
            if (st->font_ui)    DeleteObject(st->font_ui);
            if (st->font_bold)  DeleteObject(st->font_bold);
            if (st->font_small) DeleteObject(st->font_small);
            if (st->font_badge) DeleteObject(st->font_badge);
            if (st->font_mono)  DeleteObject(st->font_mono);
            if (st->br_bg)       DeleteObject(st->br_bg);
            if (st->br_list)     DeleteObject(st->br_list);
            if (st->br_disabled) DeleteObject(st->br_disabled);
            delete st;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const StudioLayout L = calc_layout();
            const int mx = GET_X_LPARAM(lp);
            const int my = GET_Y_LPARAM(lp);
            POINT pt{ mx, my };

            if (st->drag_sb_pane >= 0 && st->drag_sb_pane <= 3) {
                int doc_cnt = 0; get_script_docs(doc_cnt);
                const RECT& sb = (st->drag_sb_pane == 0) ? L.rc_act_sb
                               : (st->drag_sb_pane == 1) ? L.rc_pal_sb
                               : (st->drag_sb_pane == 2) ? L.rc_canvas_sb : L.rc_docs_sb;
                const RECT& lr = (st->drag_sb_pane == 0) ? L.rc_act_list
                               : (st->drag_sb_pane == 1) ? L.rc_pal_list
                               : (st->drag_sb_pane == 2) ? L.rc_canvas : L.rc_docs_list;
                const int rh   = (st->drag_sb_pane == 0) ? kActRowH
                               : (st->drag_sb_pane == 1) ? kPalRowH
                               : (st->drag_sb_pane == 2) ? kRowH : kDocCardH;
                const int cnt  = (st->drag_sb_pane == 0) ? static_cast<int>(st->acts.size())
                               : (st->drag_sb_pane == 1) ? (st->pal_criteria_tab ? kCritRowCount : kPalRowCount)
                               : (st->drag_sb_pane == 3) ? doc_cnt
                               : ((st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()))
                                      ? static_cast<int>(st->acts[st->sel_action].blocks.size()) : 0);
                const int vh   = std::max(1, static_cast<int>(lr.bottom - lr.top));
                const int th   = cnt * rh;
                const int trk  = std::max(1, static_cast<int>(sb.bottom - sb.top));
                const int h    = std::max(26, (trk * vh) / std::max(1, th));
                const int den  = std::max(1, trk - h);
                const int ny   = std::clamp<int>(my - static_cast<int>(sb.top) - st->drag_sb_off, 0, den);
                int& sc        = (st->drag_sb_pane == 0) ? st->scroll_acts
                               : (st->drag_sb_pane == 1) ? (st->pal_criteria_tab ? st->scroll_crit : st->scroll_pal)
                               : (st->drag_sb_pane == 2) ? st->scroll_canvas : st->scroll_docs;
                sc             = (ny * std::max(0, th - vh)) / den;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            if (st->drag_act) {
                st->drag_cur_x = mx;
                st->drag_cur_y = my;
                if (!st->drag_act_moved &&
                    (std::abs(my - st->drag_start_y) >= 4 || std::abs(mx - st->drag_start_x) >= 4)) {
                    st->drag_act_moved = true;
                }
                if (st->drag_act_moved) {
                    const int n = static_cast<int>(st->acts.size());
                    if (my < L.rc_act_list.top + 14) {
                        st->scroll_acts = std::max(0, st->scroll_acts - kActRowH / 2);
                    } else if (my > L.rc_act_list.bottom - 14) {
                        st->scroll_acts += kActRowH / 2;
                        clamp_sc(st->scroll_acts, n, kActRowH, L.rc_act_list);
                    }
                    st->drag_act_drop = std::clamp(
                        (my - static_cast<int>(L.rc_act_list.top) + st->scroll_acts + kActRowH / 2) / kActRowH,
                        0, n
                    );
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            if (st->dragging) {
                st->drag_cur_x = mx;
                st->drag_cur_y = my;
                if (!st->drag_moved &&
                    (std::abs(mx - st->drag_start_x) >= 5 || std::abs(my - st->drag_start_y) >= 5)) {
                    st->drag_moved = true;
                }
                if (st->drag_moved && !st->script_mode && PtInRect(&L.rc_canvas, pt) &&
                    st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    const auto& blks = st->acts[st->sel_action].blocks;
                    const int n      = static_cast<int>(blks.size());
                    const int base_x = static_cast<int>(L.rc_canvas.left) + 34;
                    const int rel_y  = my - (static_cast<int>(L.rc_canvas.top) + 6) + st->scroll_canvas;
                    const int row_i  = (rel_y >= 0) ? (rel_y / kRowH) : -1;
                    const int row_dy = rel_y - row_i * kRowH;

                    ActionBlockKind drag_kind = ActionBlockKind::SwitchSubTool;
                    size_t src_u = 0, sub_end = 0;
                    int orig_indent = 0, max_rel = 0;
                    if (st->drag_from_crit) {
                        drag_kind = ActionBlockKind::If;
                    } else if (st->drag_from_pal && st->drag_src_idx >= 0 && st->drag_src_idx < kActionBlockKindCount) {
                        drag_kind = static_cast<ActionBlockKind>(st->drag_src_idx);
                    } else if (!st->drag_from_pal && st->drag_src_idx >= 0 && st->drag_src_idx < n) {
                        src_u       = static_cast<size_t>(st->drag_src_idx);
                        sub_end     = actions_dsl::find_subtree_end(blks, src_u);
                        drag_kind   = blks[src_u].kind;
                        orig_indent = blks[src_u].indent;
                        for (size_t k = src_u; k < sub_end; ++k) {
                            max_rel = std::max(max_rel, blks[k].indent - orig_indent);
                        }
                    }

                    st->drop_onto_cond = -1;
                    // 0) Dragging a criterion from IF CRITERIA directly onto an existing condition card -> Set its condition!
                    if (st->drag_from_crit && row_i >= 0 && row_i < n && row_dy >= 3 && row_dy <= kRowH - 5 &&
                        actions_dsl::is_any_cond_kind(blks[row_i].kind)) {
                        st->drop_onto_cond      = row_i;
                        st->drop_into_container = -1;
                        st->drop_slot           = -1;
                    } else {
                        // 1) Check direct drop-onto-container (or condition combiner onto If/ElseIf/While/combiner)!
                        bool into_cont = false;
                        const bool row_accepts_comb = (row_i >= 0 && row_i < n &&
                                                       actions_dsl::is_cond_combiner_kind(drag_kind) &&
                                                       actions_dsl::is_any_cond_kind(blks[row_i].kind));
                        const bool row_accepts_drop = (row_i >= 0 && row_i < n &&
                                                       (get_block_meta(blks[row_i].kind).is_container || row_accepts_comb));
                        if (!st->drag_from_crit && row_accepts_drop && row_dy >= 7 && row_dy <= kRowH - 9) {
                            const bool self_sub = (!st->drag_from_pal &&
                                                   static_cast<size_t>(row_i) >= src_u &&
                                                   static_cast<size_t>(row_i) < sub_end);
                            if (!self_sub) {
                                into_cont = true;
                                st->drop_into_container = row_i;
                                if (actions_dsl::is_cond_combiner_kind(drag_kind) && actions_dsl::is_cond_header_kind(blks[row_i].kind)) {
                                    st->drop_slot   = static_cast<int>(actions_dsl::find_cond_chain_end(blks, static_cast<size_t>(row_i), blks.size()));
                                    st->drop_indent = std::clamp(blks[row_i].indent, 0, std::max(0, 6 - max_rel));
                                } else if (actions_dsl::is_cond_combiner_kind(drag_kind) && actions_dsl::is_cond_combiner_kind(blks[row_i].kind)) {
                                    st->drop_slot   = row_i + 1;
                                    st->drop_indent = std::clamp(blks[row_i].indent, 0, std::max(0, 6 - max_rel));
                                } else if (actions_dsl::is_else_branch_kind(drag_kind) &&
                                           actions_dsl::is_if_head_kind(blks[row_i].kind)) {
                                    st->drop_slot   = static_cast<int>(actions_dsl::find_subtree_end(blks, static_cast<size_t>(row_i)));
                                    st->drop_indent = std::clamp(blks[row_i].indent, 0, std::max(0, 6 - max_rel));
                                } else {
                                    st->drop_slot   = actions_dsl::is_cond_header_kind(blks[row_i].kind)
                                                    ? static_cast<int>(actions_dsl::find_cond_chain_end(blks, static_cast<size_t>(row_i), blks.size()))
                                                    : (row_i + 1);
                                    st->drop_indent = std::clamp(blks[row_i].indent + 1, 0, std::max(0, 6 - max_rel));
                                }
                            }
                        }

                        // 2) Otherwise: between-row insertion gap with auto-detected + horizontal X depth control!
                        if (!into_cont) {
                            st->drop_into_container = -1;
                            int raw_slot = std::clamp((rel_y + kRowH / 2) / kRowH, 0, n);
                            if (!st->drag_from_pal && !st->drag_from_crit && raw_slot > static_cast<int>(src_u) && raw_slot < static_cast<int>(sub_end)) {
                                raw_slot = static_cast<int>(src_u);
                            }
                            st->drop_slot = raw_slot;

                            std::vector<ActionBlock> rem;
                            size_t adj_slot = static_cast<size_t>(raw_slot);
                            if (!st->drag_from_pal && !st->drag_from_crit && sub_end > src_u) {
                                rem.reserve(blks.size() - (sub_end - src_u));
                                for (size_t k = 0; k < blks.size(); ++k) {
                                    if (k < src_u || k >= sub_end) rem.push_back(blks[k]);
                                }
                                if (adj_slot >= sub_end) adj_slot -= (sub_end - src_u);
                                else if (adj_slot > src_u) adj_slot = src_u;
                                adj_slot = std::min(adj_slot, rem.size());
                            } else {
                                rem = blks;
                            }

                            int min_i = 0, max_i = 0, def_i = 0;
                            actions_dsl::compute_allowed_indent_range(rem, adj_slot, drag_kind, min_i, max_i, def_i, max_rel);

                            int chosen = def_i;
                            if (!st->drag_from_pal && !st->drag_from_crit) {
                                const int dx = mx - st->drag_start_x;
                                const bool same_slot = (raw_slot >= static_cast<int>(src_u) && raw_slot <= static_cast<int>(sub_end));
                                if (same_slot) {
                                    int step = 0;
                                    if (dx >= 14)       step = (dx + 8) / 22;
                                    else if (dx <= -14) step = -((-dx + 8) / 22);
                                    chosen = std::clamp(orig_indent + step, min_i, max_i);
                                } else {
                                    int step = 0;
                                    if (dx >= 18)       step = (dx + 4) / 22;
                                    else if (dx <= -18) step = -((-dx + 4) / 22);
                                    chosen = std::clamp(def_i + step, min_i, max_i);
                                    if (mx < base_x + 16) chosen = min_i;
                                }
                            } else {
                                if (mx < base_x + 16) {
                                    chosen = min_i;
                                } else if (mx < base_x + def_i * 22) {
                                    chosen = std::clamp((mx - base_x) / 22, min_i, max_i);
                                } else {
                                    chosen = def_i;
                                }
                            }
                            st->drop_indent = std::clamp(chosen, min_i, max_i);
                        }
                    }
                } else {
                    st->drop_slot           = -1;
                    st->drop_into_container = -1;
                    st->drop_onto_cond      = -1;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            int nha = -1, nhac = -1, nhad = -1, nhp = -1, nhc = -1, nhcb = -1, nhd = -1, nhb = -1, nhsb = -1;
            for (int i = 0; i < 9; ++i) { if (PtInRect(&L.tb[i], pt)) { nhb = i; break; } }
            if (nhb == -1 && PtInRect(&L.rc_act_new, pt)) nhb = 10;
            if (nhb == -1 && PtInRect(&L.rc_act_dup, pt)) nhb = 11;
            if (nhb == -1 && PtInRect(&L.rc_act_ren, pt)) nhb = 12;
            if (nhb == -1 && L.docs_visible && PtInRect(&L.rc_docs_insert, pt)) nhb = 13;
            if (nhb == -1 && L.docs_visible && PtInRect(&L.rc_docs_copy, pt))   nhb = 14;
            if (nhb == -1 && !st->undo_stack.empty() && PtInRect(&L.rc_hdr_undo, pt)) nhb = 15;
            if (nhb == -1 && !st->redo_stack.empty() && PtInRect(&L.rc_hdr_redo, pt)) nhb = 16;
            if (nhb == -1 && L.pal_visible && PtInRect(&L.rc_pal_tab_blk, pt))  nhb = 21;
            if (nhb == -1 && L.pal_visible && PtInRect(&L.rc_pal_tab_crit, pt)) nhb = 22;
            if (nhb == -1 && L.ed_enabled[0] && L.has_pick[0] && PtInRect(&L.rc_ed_pick[0], pt)) nhb = 23;
            if (nhb == -1 && L.ed_enabled[1] && L.has_pick[1] && PtInRect(&L.rc_ed_pick[1], pt)) nhb = 24;
            if (nhb == -1 && L.ed_enabled[2] && L.has_pick[2] && PtInRect(&L.rc_ed_pick[2], pt)) nhb = 25;
            if (nhb == -1 && L.ed_enabled[0] && L.ed_uuid_kind[0] != UuidGrabKind::None && PtInRect(&L.rc_ed_uuid[0], pt)) nhb = 26;
            if (nhb == -1 && L.ed_enabled[1] && L.ed_uuid_kind[1] != UuidGrabKind::None && PtInRect(&L.rc_ed_uuid[1], pt)) nhb = 27;
            if (nhb == -1 && L.ed_enabled[2] && L.ed_uuid_kind[2] != UuidGrabKind::None && PtInRect(&L.rc_ed_uuid[2], pt)) nhb = 28;
            if (PtInRect(&L.rc_act_sb, pt))         nhsb = 0;
            else if (L.pal_visible && PtInRect(&L.rc_pal_sb, pt))        nhsb = 1;
            else if (!st->script_mode && PtInRect(&L.rc_canvas_sb, pt))  nhsb = 2;
            else if (L.docs_visible && PtInRect(&L.rc_docs_sb, pt))      nhsb = 3;
            else if (PtInRect(&L.rc_act_list, pt)) {
                const int idx = (my - static_cast<int>(L.rc_act_list.top) + st->scroll_acts) / kActRowH;
                if (idx >= 0 && idx < static_cast<int>(st->acts.size())) {
                    nha = idx;
                    const int ry = static_cast<int>(L.rc_act_list.top) + idx * kActRowH - st->scroll_acts;
                    const RECT crc = act_row_chk_rc(ry);
                    const RECT drc = act_row_del_rc(L, ry);
                    if (PtInRect(&crc, pt)) {
                        nhac = idx;
                    } else if (st->acts.size() > 1 && PtInRect(&drc, pt)) {
                        nhad = idx;
                    }
                }
            } else if (L.pal_visible && PtInRect(&L.rc_pal_list, pt)) {
                if (st->pal_criteria_tab) {
                    const int r = (my - static_cast<int>(L.rc_pal_list.top) + st->scroll_crit) / kPalRowH;
                    if (r >= 0 && r < kCritRowCount && !crit_rows[r].is_header) nhp = r;
                } else {
                    const int r = (my - static_cast<int>(L.rc_pal_list.top) + st->scroll_pal) / kPalRowH;
                    if (r >= 0 && r < kPalRowCount && !pal_rows[r].is_header) nhp = r;
                }
            } else if (L.docs_visible && PtInRect(&L.rc_docs_list, pt)) {
                int doc_cnt = 0; get_script_docs(doc_cnt);
                const int idx = (my - static_cast<int>(L.rc_docs_list.top) + st->scroll_docs) / kDocCardH;
                if (idx >= 0 && idx < doc_cnt) nhd = idx;
            } else if (!st->script_mode && PtInRect(&L.rc_canvas, pt) &&
                       st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                const auto& blks = st->acts[st->sel_action].blocks;
                const int idx = (my - (static_cast<int>(L.rc_canvas.top) + 6) + st->scroll_canvas) / kRowH;
                const int n   = static_cast<int>(blks.size());
                if (idx >= 0 && idx < n) {
                    nhc = idx;
                    RECT card{}, sbtns[4]{};
                    canvas_step_card_and_btns(L, idx, blks[idx], card, sbtns);
                    if (PtInRect(&card, pt)) {
                        for (int k = 0; k < 4; ++k) {
                            if (sbtns[k].right > sbtns[k].left && PtInRect(&sbtns[k], pt)) { nhcb = k; break; }
                        }
                    }
                }
            }
            if (nha != st->hover_action || nhac != st->hover_act_chk || nhad != st->hover_act_del || nhp != st->hover_palette ||
                nhc != st->hover_canvas || nhcb != st->hover_canvas_btn ||
                nhd != st->hover_doc || nhb != st->hover_btn || nhsb != st->hover_sb) {
                st->hover_action     = nha;
                st->hover_act_chk    = nhac;
                st->hover_act_del    = nhad;
                st->hover_palette    = nhp;
                st->hover_canvas     = nhc;
                st->hover_canvas_btn = nhcb;
                st->hover_doc        = nhd;
                st->hover_btn        = nhb;
                st->hover_sb         = nhsb;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
                const bool over_interactive =
                    (nha != -1 || nhac != -1 || nhad != -1 || nhp != -1 ||
                     nhc != -1 || nhcb != -1 || nhd != -1 || nhb != -1 || nhsb != -1);
                sync_hosted_hover_cursor(hwnd, over_interactive);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            notify_csp_cursor_changed();
            if (st->hover_action != -1 || st->hover_act_chk != -1 || st->hover_act_del != -1 || st->hover_palette != -1 ||
                st->hover_canvas != -1 || st->hover_canvas_btn != -1 ||
                st->hover_doc != -1 || st->hover_btn != -1 || st->hover_sb != -1) {
                st->hover_action = st->hover_act_chk = st->hover_act_del = st->hover_palette = st->hover_canvas = st->hover_canvas_btn = st->hover_doc = st->hover_btn = st->hover_sb = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_MOUSEWHEEL: {
            const StudioLayout L = calc_layout();
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ScreenToClient(hwnd, &pt);
            const int d = GET_WHEEL_DELTA_WPARAM(wp);
            if (PtInRect(&L.rc_act_list, pt)) {
                st->scroll_acts += (d > 0 ? -kActRowH * 2 : kActRowH * 2);
                clamp_sc(st->scroll_acts, static_cast<int>(st->acts.size()), kActRowH, L.rc_act_list);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (L.pal_visible && PtInRect(&L.rc_pal_list, pt)) {
                if (st->pal_criteria_tab) {
                    st->scroll_crit += (d > 0 ? -kPalRowH * 3 : kPalRowH * 3);
                    clamp_sc(st->scroll_crit, kCritRowCount, kPalRowH, L.rc_pal_list);
                } else {
                    st->scroll_pal += (d > 0 ? -kPalRowH * 3 : kPalRowH * 3);
                    clamp_sc(st->scroll_pal, kPalRowCount, kPalRowH, L.rc_pal_list);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (L.docs_visible && PtInRect(&L.rc_docs_list, pt)) {
                int doc_cnt = 0; get_script_docs(doc_cnt);
                st->scroll_docs += (d > 0 ? -kDocCardH * 2 : kDocCardH * 2);
                clamp_sc(st->scroll_docs, doc_cnt, kDocCardH, L.rc_docs_list);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (!st->script_mode && PtInRect(&L.rc_canvas, pt)) {
                const int n = (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()))
                                ? static_cast<int>(st->acts[st->sel_action].blocks.size()) : 0;
                st->scroll_canvas += (d > 0 ? -kRowH * 3 : kRowH * 3);
                clamp_sc(st->scroll_canvas, n, kRowH, L.rc_canvas);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_KEYDOWN: {
            const bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT)   & 0x8000) != 0;
            if (wp == VK_F2) {
                rename_selected_action();
                return 0;
            }
            if (ctrl && (wp == 'Z' || wp == 'z')) {
                if (shift) perform_redo();
                else       perform_undo();
                return 0;
            }
            if (ctrl && (wp == 'Y' || wp == 'y')) {
                perform_redo();
                return 0;
            }
            if (ctrl && (wp == 'D' || wp == 'd')) {
                duplicate_selected_action();
                return 0;
            }
            break;
        }
        case WM_LBUTTONDBLCLK: {
            const StudioLayout L = calc_layout();
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            // Double-click any action in MY ACTIONS to rename it immediately (ignore row 'x' zone)!
            if (PtInRect(&L.rc_act_list, pt) && pt.x < L.rc_act_sb.left) {
                const int idx = (pt.y - static_cast<int>(L.rc_act_list.top) + st->scroll_acts) / kActRowH;
                if (idx >= 0 && idx < static_cast<int>(st->acts.size())) {
                    const int ry = static_cast<int>(L.rc_act_list.top) + idx * kActRowH - st->scroll_acts;
                    const RECT crc = act_row_chk_rc(ry);
                    const RECT drc = act_row_del_rc(L, ry);
                    if (PtInRect(&crc, pt)) return 0;
                    if (st->acts.size() > 1 && PtInRect(&drc, pt)) return 0;
                    st->sel_action = idx;
                    rename_selected_action();
                }
                return 0;
            }
            // Double-click any docs topic to insert snippet into Script Editor (or copy in Blocks Mode)!
            if (L.docs_visible && PtInRect(&L.rc_docs_list, pt) && pt.x < L.rc_docs_sb.left) {
                int doc_cnt = 0;
                const auto* docs = get_script_docs(doc_cnt);
                const int idx = (pt.y - static_cast<int>(L.rc_docs_list.top) + st->scroll_docs) / kDocCardH;
                if (idx >= 0 && idx < doc_cnt) {
                    st->sel_doc = idx;
                    sync_doc_detail_text();
                    if (st->script_mode) {
                        insert_snippet_into_script(hwnd, st, docs[idx].snippet);
                        st->status_banner = std::wstring(L"Inserted snippet: ") + docs[idx].title;
                    } else {
                        copy_text_to_clipboard(docs[idx].snippet);
                        st->status_banner = std::wstring(L"Copied example: ") + docs[idx].title;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            // Double-click any palette block or IF criterion (right pane)!
            if (L.pal_visible && PtInRect(&L.rc_pal_list, pt) && pt.x < L.rc_pal_sb.left &&
                st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                if (st->pal_criteria_tab) {
                    const int r = (pt.y - static_cast<int>(L.rc_pal_list.top) + st->scroll_crit) / kPalRowH;
                    if (r >= 0 && r < kCritRowCount && !crit_rows[r].is_header) {
                        const int ci = crit_rows[r].crit_idx;
                        if (ci >= 0 && ci < kCritDefCount) {
                            const auto& cd = kCritDefs[ci];
                            auto& blks = st->acts[st->sel_action].blocks;
                            apply_block_editor_to_sel();
                            if (st->sel_block >= 0 && st->sel_block < static_cast<int>(blks.size()) &&
                                actions_dsl::is_any_cond_kind(blks[st->sel_block].kind)) {
                                push_undo(std::wstring(L"Set condition: ") + cd.label);
                                blks[st->sel_block].lhs = cd.subject;
                                blks[st->sel_block].op  = cd.default_op;
                                blks[st->sel_block].rhs.clear();
                                st->status_banner = std::wstring(L"Set condition to: ") + cd.label;
                            } else {
                                push_undo(std::wstring(L"Add If (") + cd.label + L")");
                                ActionBlock nb{};
                                nb.kind = ActionBlockKind::If;
                                nb.lhs  = cd.subject;
                                nb.op   = cd.default_op;
                                const size_t ins = actions_dsl::insert_block_with_nesting(blks, blks.size(), std::move(nb), -1, false, 0);
                                st->sel_block = static_cast<int>(ins);
                                st->status_banner = std::wstring(L"Added If: ") + cd.label;
                            }
                            st->dirty = true;
                            sync_block_editor_from_sel();
                            layout_children(false);
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                } else {
                    const int r = (pt.y - static_cast<int>(L.rc_pal_list.top) + st->scroll_pal) / kPalRowH;
                    if (r >= 0 && r < kPalRowCount && !pal_rows[r].is_header) {
                        const ActionBlockKind k = pal_rows[r].kind;
                        push_undo(std::wstring(L"Add ") + get_block_meta(k).label);
                        auto& blks = st->acts[st->sel_action].blocks;
                        ActionBlock nb = make_default_block(k);
                        const size_t ins = actions_dsl::insert_block_with_nesting(blks, blks.size(), std::move(nb), -1, false, 0);
                        st->sel_block = static_cast<int>(ins);
                        st->dirty = true;
                        sync_block_editor_from_sel();
                        layout_children(false);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const StudioLayout L = calc_layout();
            const int mx = GET_X_LPARAM(lp);
            const int my = GET_Y_LPARAM(lp);
            POINT pt{ mx, my };

            // Scrollbar thumb drag (0=actions, 1=palette, 2=canvas, 3=docs)
            for (int p = 0; p < 4; ++p) {
                if (p == 1 && !L.pal_visible) continue;
                if (p == 2 && st->script_mode) continue;
                if (p == 3 && !L.docs_visible) continue;
                int doc_cnt = 0; get_script_docs(doc_cnt);
                const RECT& sb = (p == 0) ? L.rc_act_sb : (p == 1 ? L.rc_pal_sb : (p == 2 ? L.rc_canvas_sb : L.rc_docs_sb));
                const RECT& lr = (p == 0) ? L.rc_act_list : (p == 1 ? L.rc_pal_list : (p == 2 ? L.rc_canvas : L.rc_docs_list));
                const int rh   = (p == 0) ? kActRowH : (p == 1 ? kPalRowH : (p == 2 ? kRowH : kDocCardH));
                const int cnt  = (p == 0) ? static_cast<int>(st->acts.size())
                               : (p == 1) ? (st->pal_criteria_tab ? kCritRowCount : kPalRowCount)
                               : (p == 3) ? doc_cnt
                               : ((st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()))
                                      ? static_cast<int>(st->acts[st->sel_action].blocks.size()) : 0);
                const int sc   = (p == 0) ? st->scroll_acts
                               : (p == 1) ? (st->pal_criteria_tab ? st->scroll_crit : st->scroll_pal)
                               : (p == 2) ? st->scroll_canvas : st->scroll_docs;
                if (PtInRect(&sb, pt)) {
                    RECT th = sb_thumb(sb, cnt, rh, sc, lr);
                    if (th.bottom > th.top) {
                        st->drag_sb_pane = p;
                        st->drag_sb_off  = PtInRect(&th, pt) ? (my - static_cast<int>(th.top))
                                                             : (static_cast<int>(th.bottom - th.top) / 2);
                        SetCapture(hwnd);
                        return 0;
                    }
                }
            }

            // Toolbar buttons
            if (PtInRect(&L.tb[0], pt) && st->engine) {
                apply_block_editor_to_sel();
                if (st->dirty) {
                    st->engine->set_actions_and_save(st->acts, hwnd);
                    st->dirty = false;
                } else {
                    st->engine->set_actions_in_memory(st->acts);
                }
                const bool rec_now = st->engine->toggle_recording(static_cast<size_t>(std::max(0, st->sel_action)));
                st->acts = st->engine->get_actions();
                if (st->acts.empty()) st->acts = make_beginner_starter_templates();
                st->sel_action = std::clamp(st->sel_action, 0, static_cast<int>(st->acts.size()) - 1);
                if (!rec_now) {
                    sync_block_editor_from_sel();
                    if (st->script_mode) {
                        st->in_highlight = true;
                        SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
                        st->in_highlight = false;
                        apply_script_highlighting_and_diagnostics(hwnd, st);
                    }
                }
                st->status_banner = rec_now
                    ? L"Recording CSP steps... perform actions in CSP, then click Stop"
                    : L"Recording stopped";
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                return 0;
            }
            if (PtInRect(&L.tb[1], pt)) {
                if (st->script_mode && st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    st->acts[st->sel_action].blocks = actions_dsl::parse_from_script(read_script_text(st->script_edit));
                    sync_block_editor_from_sel();
                }
                st->script_mode = false;
                layout_children(true);
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                return 0;
            }
            if (PtInRect(&L.tb[2], pt)) {
                apply_block_editor_to_sel();
                st->script_mode      = true;
                st->hover_palette    = -1;
                st->hover_canvas     = -1;
                st->hover_canvas_btn = -1;
                if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    st->in_highlight = true;
                    SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
                    st->in_highlight = false;
                    apply_script_highlighting_and_diagnostics(hwnd, st);
                }
                layout_children(true);
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                return 0;
            }
            if (PtInRect(&L.tb[3], pt)) {
                // Real CSP-styled Trigger Dropdown Menu!
                open_trigger_dropdown(hwnd, st, L.tb[3]);
                return 0;
            }
            if (PtInRect(&L.tb[8], pt)) {
                if (st->script_mode) st->show_docs = !st->show_docs;
                else                 st->show_docs_blk = !st->show_docs_blk;
                layout_children(true);
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                return 0;
            }
            if (PtInRect(&L.tb[4], pt) && st->engine && st->sel_action >= 0) {
                if (st->script_mode) {
                    st->acts[st->sel_action].blocks = actions_dsl::parse_from_script(read_script_text(st->script_edit));
                } else {
                    apply_block_editor_to_sel();
                }
                st->engine->set_actions_and_save(st->acts, hwnd);
                auto trace = st->engine->preview_action_dry_run(static_cast<size_t>(st->sel_action));
                st->status_banner = L"Dry-Run: " + std::to_wstring(trace.size()) + L" simulated steps (0 pixels changed)";
                if (!trace.empty()) st->status_banner += L" \x2014 " + trace.front();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&L.tb[5], pt) && st->engine && st->sel_action >= 0) {
                if (st->script_mode) {
                    st->acts[st->sel_action].blocks = actions_dsl::parse_from_script(read_script_text(st->script_edit));
                } else {
                    apply_block_editor_to_sel();
                }
                st->engine->set_actions_and_save(st->acts, hwnd);
                const uint32_t s = st->engine->run_action_by_index(static_cast<size_t>(st->sel_action), true);
                st->status_banner = L"Executed " + std::to_wstring(s) + L" steps";
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&L.tb[7], pt) && st->dirty && st->engine) {
                // Discard unsaved edits and restore last saved state!
                st->acts = st->engine->get_actions();
                if (st->acts.empty()) st->acts = make_beginner_starter_templates();
                st->sel_action = std::clamp(st->sel_action, 0, static_cast<int>(st->acts.size()) - 1);
                st->sel_block  = st->acts[st->sel_action].blocks.empty() ? -1 : 0;
                st->dirty = false;
                sync_block_editor_from_sel();
                if (st->script_mode) {
                    st->in_highlight = true;
                    SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
                    st->in_highlight = false;
                    apply_script_highlighting_and_diagnostics(hwnd, st);
                }
                st->status_banner = L"Discarded unsaved changes";
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (PtInRect(&L.tb[6], pt)) {
                if (st->script_mode && st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    st->acts[st->sel_action].blocks = actions_dsl::parse_from_script(read_script_text(st->script_edit));
                } else {
                    apply_block_editor_to_sel();
                }
                if (st->engine) st->engine->set_actions_and_save(st->acts, hwnd);
                st->dirty = false;
                st->status_banner = L"Saved to actions/expanded_actions.ini";
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            // Click inside Script Syntax & Code Docs topic list -> open full in-depth write-up below!
            if (L.docs_visible && PtInRect(&L.rc_docs_list, pt) && mx < L.rc_docs_sb.left) {
                int doc_cnt = 0;
                get_script_docs(doc_cnt);
                const int idx = (my - static_cast<int>(L.rc_docs_list.top) + st->scroll_docs) / kDocCardH;
                if (idx >= 0 && idx < doc_cnt) {
                    st->sel_doc = idx;
                    sync_doc_detail_text();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            // Docs Detail header buttons: [+ Insert] and [Copy]
            if (L.docs_visible && PtInRect(&L.rc_docs_insert, pt)) {
                int doc_cnt = 0;
                const auto* docs = get_script_docs(doc_cnt);
                if (doc_cnt > 0) {
                    const int idx = std::clamp(st->sel_doc, 0, doc_cnt - 1);
                    if (!st->script_mode) {
                        apply_block_editor_to_sel();
                        st->script_mode = true;
                        st->show_docs   = true;
                        if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                            st->in_highlight = true;
                            SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
                            st->in_highlight = false;
                            apply_script_highlighting_and_diagnostics(hwnd, st);
                        }
                        layout_children(true);
                    }
                    insert_snippet_into_script(hwnd, st, docs[idx].snippet);
                    st->status_banner = std::wstring(L"Inserted example: ") + docs[idx].title;
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
                }
                return 0;
            }
            if (L.docs_visible && PtInRect(&L.rc_docs_copy, pt)) {
                int doc_cnt = 0;
                const auto* docs = get_script_docs(doc_cnt);
                if (doc_cnt > 0) {
                    const int idx = std::clamp(st->sel_doc, 0, doc_cnt - 1);
                    if (copy_text_to_clipboard(docs[idx].snippet)) {
                        st->status_banner = std::wstring(L"Copied snippet to clipboard: ") + docs[idx].title;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            // Click bottom Diagnostics bar in Script Mode -> jump cursor to first error/warning line!
            if (st->script_mode && PtInRect(&L.rc_tip, pt) && !st->script_diags.empty() && st->is_richedit) {
                const auto& d = st->script_diags.front();
                CHARRANGE cr{ d.char_start, d.char_start + d.char_len };
                SendMessageW(st->script_edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&cr));
                SendMessageW(st->script_edit, EM_SCROLLCARET, 0, 0);
                st->caret_line = d.line_index;
                SetFocus(st->script_edit);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            // Center header [Undo] / [Redo] buttons
            if (!st->undo_stack.empty() && PtInRect(&L.rc_hdr_undo, pt)) {
                perform_undo();
                return 0;
            }
            if (!st->redo_stack.empty() && PtInRect(&L.rc_hdr_redo, pt)) {
                perform_redo();
                return 0;
            }

            // My Actions header [Ren] / [Dup] / [+] buttons (delete 'x' lives on each action row!)
            if (PtInRect(&L.rc_act_ren, pt)) {
                rename_selected_action();
                return 0;
            }
            if (PtInRect(&L.rc_act_dup, pt)) {
                duplicate_selected_action();
                return 0;
            }
            if (PtInRect(&L.rc_act_new, pt)) {
                apply_block_editor_to_sel();
                push_undo(L"New action");
                ExpandedAutoAction na{};
                na.name = L"New Action " + std::to_wstring(st->acts.size() + 1);
                na.description = L"Custom visual block workflow";
                na.trigger = ActionTriggerKind::ManualHotkey;
                st->acts.push_back(std::move(na));
                st->sel_action = static_cast<int>(st->acts.size()) - 1;
                st->sel_block = -1;
                st->dirty = true;
                sync_block_editor_from_sel(true, true);
                if (st->script_mode && st->script_edit) {
                    st->in_highlight = true;
                    SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[st->sel_action]).c_str());
                    st->in_highlight = false;
                    apply_script_highlighting_and_diagnostics(hwnd, st);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            // Right-side Palette Segmented Tabs: [BLOCKS] | [IF CRITERIA]
            if (L.pal_visible && PtInRect(&L.rc_pal_tab_blk, pt)) {
                st->pal_tab_auto_opened = false;
                if (st->pal_criteria_tab) {
                    st->pal_criteria_tab = false;
                    st->hover_palette = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (L.pal_visible && PtInRect(&L.rc_pal_tab_crit, pt)) {
                st->pal_tab_auto_opened = false;
                if (!st->pal_criteria_tab) {
                    st->pal_criteria_tab = true;
                    st->hover_palette = -1;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            // Step Inspector Get UUID Buttons (current sub-tool / layer UUID inside applicable fields!)
            for (int fi = 0; fi < 3; ++fi) {
                if (L.ed_enabled[fi] && L.ed_uuid_kind[fi] != UuidGrabKind::None &&
                    PtInRect(&L.rc_ed_uuid[fi], pt) &&
                    st->engine &&
                    st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()) &&
                    st->sel_block >= 0 && st->sel_block < static_cast<int>(st->acts[st->sel_action].blocks.size())) {
                    apply_block_editor_to_sel();
                    auto& sb = st->acts[st->sel_action].blocks[st->sel_block];
                    if (L.ed_uuid_kind[fi] == UuidGrabKind::SubTool) {
                        std::wstring u, tn = st->engine->get_current_tool_label_and_uuid(u);
                        if (!u.empty()) {
                            push_undo(L"Get current sub-tool UUID");
                            if (fi == 0) {
                                sb.lhs = u;
                                if (sb.kind == ActionBlockKind::SwitchSubTool && !tn.empty()) sb.rhs = tn;
                            } else if (fi == 1) {
                                sb.op = u;
                            } else {
                                sb.rhs = u;
                            }
                            st->dirty = true;
                            st->status_banner = L"Captured current sub-tool UUID" + (tn.empty() ? L"" : (L" (" + tn + L")")) + L": " + u;
                            sync_block_editor_from_sel();
                            InvalidateRect(hwnd, nullptr, FALSE);
                        } else {
                            st->status_banner = L"Could not read active CSP sub-tool UUID (select a tool in CSP first)";
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    } else if (L.ed_uuid_kind[fi] == UuidGrabKind::Layer) {
                        std::wstring u, ln = st->engine->get_current_layer_uuid_and_name(u);
                        if (!u.empty()) {
                            push_undo(L"Get current layer UUID");
                            if (fi == 0)      sb.lhs = u;
                            else if (fi == 1) sb.op  = u;
                            else              sb.rhs = u;
                            st->dirty = true;
                            st->status_banner = L"Captured current layer UUID" + (ln.empty() ? L"" : (L" (" + ln + L")")) + L": " + u;
                            sync_block_editor_from_sel();
                            InvalidateRect(hwnd, nullptr, FALSE);
                        } else {
                            st->status_banner = L"Could not read active CSP layer UUID (select a layer in CSP first)";
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                }
            }

            // Step Inspector Subject / Match / Value Pre-Filled Dropdown Pickers (ALL applicable block kinds!)
            for (int fi = 0; fi < 3; ++fi) {
                if (L.ed_enabled[fi] && L.has_pick[fi] && PtInRect(&L.rc_ed_pick[fi], pt) &&
                    st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()) &&
                    st->sel_block >= 0 && st->sel_block < static_cast<int>(st->acts[st->sel_action].blocks.size())) {
                    apply_block_editor_to_sel();
                    const auto& sb = st->acts[st->sel_action].blocks[st->sel_block];
                    if (L.sel_is_cond && fi == 0) {
                        open_criteria_popup(hwnd, st, L.ed_box[0], 1, st->sel_block);
                    } else if (L.sel_is_cond && fi == 1) {
                        open_op_popup(hwnd, st, L.ed_box[1], st->sel_block, sb.op);
                    } else {
                        const auto fspec = get_inspector_field_spec(sb.kind, sb.lhs, sb.op, st->acts, st->sel_action);
                        std::vector<FieldPickItem> items;
                        const std::wstring cur_v = (fi == 0) ? sb.lhs : ((fi == 1) ? sb.op : sb.rhs);
                        if (fi == 0) {
                            items = fspec.lhs_items;
                            if (fspec.dynamic_lhs_action_sets && st->engine) {
                                const auto sets = st->engine->enumerate_live_auto_action_sets();
                                for (const auto& sname : sets) items.push_back({ sname, sname });
                            }
                            if (fspec.dynamic_lhs_action_sets && items.empty()) {
                                items.push_back({ L"Default", L"Default Auto-Action Set" });
                            }
                        } else if (fi == 1) {
                            items = fspec.op_items;
                        } else {
                            items = fspec.rhs_items;
                            if (fspec.dynamic_rhs_subtools && st->engine) {
                                const auto tools = st->engine->enumerate_live_subtools();
                                for (const auto& t : tools) {
                                    std::wstring lbl = t.group.empty() ? t.name : (t.name + L"  [" + t.group + L"]");
                                    items.push_back({ t.name, lbl, t.uuid_hex });
                                }
                                if (items.empty()) {
                                    items.push_back({ L"G-pen", L"G-pen" });
                                    items.push_back({ L"Mapping pen", L"Mapping pen" });
                                    items.push_back({ L"Soft", L"Soft (Airbrush)" });
                                    items.push_back({ L"Refer other layers", L"Refer other layers (Fill)" });
                                }
                            } else if (fspec.dynamic_rhs_subtool_ids && st->engine) {
                                const auto tools = st->engine->enumerate_live_subtools();
                                for (const auto& t : tools) {
                                    if (t.uuid_hex.empty()) continue;
                                    std::wstring lbl = t.group.empty() ? t.name : (t.name + L"  [" + t.group + L"]");
                                    items.push_back({ t.uuid_hex, lbl });
                                }
                            } else if (fspec.dynamic_rhs_tool_groups && st->engine) {
                                const auto tools = st->engine->enumerate_live_subtools();
                                for (const auto& t : tools) {
                                    if (t.group.empty()) continue;
                                    bool dup = false;
                                    for (const auto& ex : items) {
                                        if (actions_dsl::lower_w(ex.val) == actions_dsl::lower_w(t.group)) { dup = true; break; }
                                    }
                                    if (!dup) items.push_back({ t.group, t.group });
                                }
                                if (items.empty()) {
                                    items.push_back({ L"Pen", L"Pen" });
                                    items.push_back({ L"Pencil", L"Pencil" });
                                    items.push_back({ L"Brush", L"Brush" });
                                    items.push_back({ L"Eraser", L"Eraser" });
                                    items.push_back({ L"Fill", L"Fill" });
                                }
                            } else if (fspec.dynamic_rhs_actions && st->engine) {
                                const auto acts_csp = st->engine->enumerate_live_auto_actions_in_set(sb.lhs);
                                for (const auto& p : acts_csp) {
                                    std::wstring lbl = sb.lhs.empty() ? (p.second + L" > " + p.first) : p.first;
                                    items.push_back({ p.first, lbl });
                                }
                                if (items.empty()) {
                                    items.push_back({ L"", L"(no CSP Auto-Actions found in this set)" });
                                }
                            }
                        }
                        if (!items.empty()) {
                            open_field_popup(hwnd, st, L.ed_box[fi], fi, st->sel_block, cur_v, items);
                        }
                    }
                    return 0;
                }
            }

            // Left Action List click (including per-row enable/disable checkbox & right-side 'x' delete!)
            if (PtInRect(&L.rc_act_list, pt) && mx < L.rc_act_sb.left) {
                const int idx = (my - static_cast<int>(L.rc_act_list.top) + st->scroll_acts) / kActRowH;
                if (idx >= 0 && idx < static_cast<int>(st->acts.size())) {
                    const int ry = static_cast<int>(L.rc_act_list.top) + idx * kActRowH - st->scroll_acts;
                    const RECT crc = act_row_chk_rc(ry);
                    const RECT drc = act_row_del_rc(L, ry);
                    if (PtInRect(&crc, pt)) {
                        apply_block_editor_to_sel();
                        const bool next_en = !st->acts[idx].enabled;
                        push_undo((next_en ? L"Enable \"" : L"Disable \"") + st->acts[idx].name + L"\"");
                        st->acts[idx].enabled = next_en;
                        if (st->engine) st->engine->set_actions_and_save(st->acts, hwnd);
                        st->dirty = false;
                        st->status_banner = (next_en ? L"Enabled \"" : L"Disabled \"") + st->acts[idx].name +
                                            (next_en ? L"\"" : L"\" (shortcut & triggers paused)");
                        RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                        return 0;
                    }
                    if (st->acts.size() > 1 && PtInRect(&drc, pt)) {
                        delete_action_at(idx);
                        return 0;
                    }
                    apply_block_editor_to_sel();
                    SetFocus(hwnd);
                    st->sel_action = idx;
                    st->sel_block  = st->acts[idx].blocks.empty() ? -1 : 0;
                    st->scroll_canvas = 0;
                    st->status_banner.clear();
                    sync_block_editor_from_sel(true, true);
                    if (st->script_mode) {
                        st->in_highlight = true;
                        SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[idx]).c_str());
                        st->in_highlight = false;
                        apply_script_highlighting_and_diagnostics(hwnd, st);
                    }
                    // Allow drag-and-drop reordering in MY ACTIONS!
                    if (st->acts.size() > 1) {
                        st->drag_act       = true;
                        st->drag_act_moved = false;
                        st->drag_act_src   = idx;
                        st->drag_act_drop  = idx;
                        st->drag_start_x   = mx;
                        st->drag_start_y   = my;
                        st->drag_cur_x     = mx;
                        st->drag_cur_y     = my;
                        SetCapture(hwnd);
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            // Start Drag from Right-Side Palette (BLOCKS or IF CRITERIA, active in Blocks Mode)
            if (L.pal_visible && PtInRect(&L.rc_pal_list, pt) && mx < L.rc_pal_sb.left) {
                if (st->pal_criteria_tab) {
                    const int r = (my - static_cast<int>(L.rc_pal_list.top) + st->scroll_crit) / kPalRowH;
                    if (r >= 0 && r < kCritRowCount && !crit_rows[r].is_header && crit_rows[r].crit_idx >= 0) {
                        st->dragging            = true;
                        st->drag_moved          = false;
                        st->drag_from_pal       = false;
                        st->drag_from_crit      = true;
                        st->drag_src_idx        = crit_rows[r].crit_idx;
                        st->drag_start_x        = mx;
                        st->drag_start_y        = my;
                        st->drag_cur_x          = mx;
                        st->drag_cur_y          = my;
                        st->drop_slot           = -1;
                        st->drop_indent         = 0;
                        st->drop_into_container = -1;
                        st->drop_onto_cond      = -1;
                        SetCapture(hwnd);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                } else {
                    const int r = (my - static_cast<int>(L.rc_pal_list.top) + st->scroll_pal) / kPalRowH;
                    if (r >= 0 && r < kPalRowCount && !pal_rows[r].is_header) {
                        st->dragging            = true;
                        st->drag_moved          = false;
                        st->drag_from_pal       = true;
                        st->drag_from_crit      = false;
                        st->drag_src_idx        = static_cast<int>(pal_rows[r].kind);
                        st->drag_start_x        = mx;
                        st->drag_start_y        = my;
                        st->drag_cur_x          = mx;
                        st->drag_cur_y          = my;
                        st->drop_slot           = -1;
                        st->drop_indent         = 0;
                        st->drop_into_container = -1;
                        st->drop_onto_cond      = -1;
                        SetCapture(hwnd);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }

            // Click / Hover Action Buttons / Reorder & Nest Drag inside Visual Block Canvas
            if (!st->script_mode && PtInRect(&L.rc_canvas, pt) && mx < L.rc_canvas_sb.left) {
                if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    auto& blks = st->acts[st->sel_action].blocks;
                    const int idx = (my - (static_cast<int>(L.rc_canvas.top) + 6) + st->scroll_canvas) / kRowH;
                    const int n   = static_cast<int>(blks.size());
                    if (idx >= 0 && idx < n) {
                        // Check inline per-step hover buttons on right side of block card: Wrap If, +Else, Pick, x
                        RECT card{}, sbtns[4]{};
                        canvas_step_card_and_btns(L, idx, blks[idx], card, sbtns);
                        int hit_sb = -1;
                        if (PtInRect(&card, pt)) {
                            for (int k = 0; k < 4; ++k) {
                                if (sbtns[k].right > sbtns[k].left && PtInRect(&sbtns[k], pt)) { hit_sb = k; break; }
                            }
                        }
                        if (hit_sb >= 0) {
                            SetFocus(hwnd);
                            if (hit_sb == 0) { // Wrap If -> open categorized Criteria Picker popup!
                                apply_block_editor_to_sel();
                                open_criteria_popup(hwnd, st, sbtns[0], 0, idx);
                                return 0;
                            } else if (hit_sb == 1) { // +Else
                                apply_block_editor_to_sel();
                                push_undo(L"Add Otherwise");
                                actions_dsl::add_otherwise_branch(blks, static_cast<size_t>(idx));
                                st->sel_block = idx;
                                st->dirty = true;
                                sync_block_editor_from_sel();
                                layout_children(false);
                            } else if (hit_sb == 2 && st->engine && block_supports_pick(blks[idx])) { // Smart Pick (Tool / Layer / Live CSP Condition!)
                                apply_block_editor_to_sel();
                                st->sel_block = idx;
                                if (blks[idx].kind == ActionBlockKind::SwitchSubTool) {
                                    std::wstring u, tn = st->engine->get_current_tool_label_and_uuid(u);
                                    if (!tn.empty()) {
                                        push_undo(L"Pick sub-tool");
                                        blks[idx].lhs = u;
                                        blks[idx].rhs = tn;
                                        st->dirty = true;
                                        st->status_banner = L"Picked sub-tool: " + tn;
                                    }
                                } else if (blks[idx].kind == ActionBlockKind::FindLayer) {
                                    std::wstring ln = st->engine->get_last_layer_name();
                                    if (!ln.empty()) {
                                        push_undo(L"Pick layer");
                                        blks[idx].lhs = ln;
                                        st->dirty = true;
                                        st->status_banner = L"Picked layer: " + ln;
                                    }
                                } else if (blks[idx].kind == ActionBlockKind::SetState) {
                                    const std::wstring subj = blks[idx].lhs;
                                    const std::wstring live = st->engine->query_live_criterion_value(subj);
                                    if (!live.empty()) {
                                        push_undo(L"Pick live state value");
                                        blks[idx].rhs = live;
                                        st->dirty = true;
                                        st->status_banner = L"Picked live " + actions_dsl::friendly_subject(subj) + L": " + shown_state_value(live);
                                    } else {
                                        st->status_banner = L"No live CSP value available for " + subj;
                                    }
                                } else if (actions_dsl::is_any_cond_kind(blks[idx].kind)) {
                                    const std::wstring subj = blks[idx].lhs;
                                    const std::wstring live = st->engine->query_live_criterion_value(subj);
                                    if (!live.empty()) {
                                        push_undo(L"Pick live value");
                                        const std::wstring ol = actions_dsl::lower_w(actions_dsl::trim_w(blks[idx].op));
                                        const bool is_bool_op = (ol == L"is_true" || ol == L"is_false");
                                        if (is_bool_op || live == L"true" || live == L"false") {
                                            blks[idx].op = (live == L"true") ? L"is_true" : L"is_false";
                                            blks[idx].rhs.clear();
                                            st->status_banner = L"Picked live state: " + actions_dsl::friendly_subject(subj) +
                                                                (live == L"true" ? L" is ON" : L" is OFF");
                                        } else {
                                            blks[idx].rhs = live;
                                            st->status_banner = L"Picked live " + actions_dsl::friendly_subject(subj) + L": " + shown_state_value(live);
                                        }
                                        st->dirty = true;
                                    } else {
                                        st->status_banner = L"No live CSP value available for " + subj;
                                    }
                                }
                                sync_block_editor_from_sel();
                                layout_children(false);
                            } else if (hit_sb == 3) { // Delete 'x'
                                if (idx != st->sel_block) apply_block_editor_to_sel();
                                const std::wstring step_lbl = get_block_meta(blks[idx].kind).label;
                                push_undo(L"Delete step \"" + step_lbl + L"\"");
                                blks.erase(blks.begin() + idx);
                                actions_dsl::sanitize_block_nesting(blks);
                                if (blks.empty()) {
                                    st->sel_block = -1;
                                } else if (st->sel_block == idx) {
                                    st->sel_block = std::min(idx, static_cast<int>(blks.size()) - 1);
                                } else if (st->sel_block > idx) {
                                    --st->sel_block;
                                }
                                st->hover_canvas_btn = -1;
                                st->dirty = true;
                                st->status_banner = L"Deleted step  \x2014  click Undo or press Ctrl+Z to restore";
                                sync_block_editor_from_sel();
                                layout_children(false);
                            }
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }

                        apply_block_editor_to_sel();
                        SetFocus(hwnd);
                        st->sel_block           = idx;
                        st->dragging            = true;
                        st->drag_moved          = false;
                        st->drag_from_pal       = false;
                        st->drag_from_crit      = false;
                        st->drag_src_idx        = idx;
                        st->drag_start_x        = mx;
                        st->drag_start_y        = my;
                        st->drag_cur_x          = mx;
                        st->drag_cur_y          = my;
                        st->drop_slot           = idx;
                        st->drop_indent         = blks[idx].indent;
                        st->drop_into_container = -1;
                        st->drop_onto_cond      = -1;
                        sync_block_editor_from_sel();
                        layout_children(false);
                        SetCapture(hwnd);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                }
                return 0;
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (st->drag_sb_pane != -1) {
                st->drag_sb_pane = -1;
                ReleaseCapture();
                return 0;
            }
            if (st->drag_act) {
                const bool moved_act = st->drag_act_moved;
                const int  src_act   = st->drag_act_src;
                const int  drop_act  = st->drag_act_drop;
                st->drag_act       = false;
                st->drag_act_moved = false;
                st->drag_act_src   = -1;
                st->drag_act_drop  = -1;
                ReleaseCapture();
                const int n = static_cast<int>(st->acts.size());
                if (moved_act && src_act >= 0 && src_act < n && drop_act >= 0 && drop_act <= n) {
                    int dst = drop_act;
                    if (dst != src_act && dst != src_act + 1) {
                        const std::wstring moved_name = st->acts[src_act].name;
                        push_undo(L"Reorder \"" + moved_name + L"\"");
                        ExpandedAutoAction moved = std::move(st->acts[src_act]);
                        st->acts.erase(st->acts.begin() + src_act);
                        if (dst > src_act) --dst;
                        st->acts.insert(st->acts.begin() + dst, std::move(moved));
                        st->sel_action = dst;
                        st->dirty = true;
                        sync_block_editor_from_sel();
                        if (st->script_mode && st->script_edit) {
                            st->in_highlight = true;
                            SetWindowTextW(st->script_edit, actions_dsl::serialize_to_script(st->acts[dst]).c_str());
                            st->in_highlight = false;
                            apply_script_highlighting_and_diagnostics(hwnd, st);
                        }
                        st->status_banner = L"Moved \"" + moved_name + L"\" to #" + std::to_wstring(dst + 1);
                    }
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (!st->dragging) return 0;
            const bool drag_moved_l = st->drag_moved;
            const bool from_pal_l   = st->drag_from_pal;
            const bool from_crit_l  = st->drag_from_crit;
            const int  src_idx_l    = st->drag_src_idx;
            const int  drop_slot_l  = st->drop_slot;
            const int  drop_ind_l   = st->drop_indent;
            const int  drop_cont_l  = st->drop_into_container;
            const int  drop_cond_l  = st->drop_onto_cond;
            st->dragging            = false;
            st->drag_moved          = false;
            st->drag_from_pal       = false;
            st->drag_from_crit      = false;
            st->drop_slot           = -1;
            st->drop_into_container = -1;
            st->drop_onto_cond      = -1;
            ReleaseCapture();
            const StudioLayout L = calc_layout();
            const int mx = GET_X_LPARAM(lp);
            if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                auto& blks = st->acts[st->sel_action].blocks;
                if (from_crit_l && drag_moved_l && src_idx_l >= 0 && src_idx_l < kCritDefCount &&
                    mx > kLeftW && mx < L.rc_canvas.right) {
                    const auto& cd = kCritDefs[src_idx_l];
                    if (drop_cond_l >= 0 && drop_cond_l < static_cast<int>(blks.size()) &&
                        actions_dsl::is_any_cond_kind(blks[drop_cond_l].kind)) {
                        push_undo(std::wstring(L"Set condition: ") + cd.label);
                        blks[drop_cond_l].lhs = cd.subject;
                        blks[drop_cond_l].op  = cd.default_op;
                        blks[drop_cond_l].rhs.clear();
                        st->sel_block = drop_cond_l;
                        st->dirty = true;
                        st->status_banner = std::wstring(L"Set condition to: ") + cd.label;
                        sync_block_editor_from_sel();
                        layout_children(false);
                    } else {
                        push_undo(std::wstring(L"Add If (") + cd.label + L")");
                        ActionBlock nb{};
                        nb.kind = ActionBlockKind::If;
                        nb.lhs  = cd.subject;
                        nb.op   = cd.default_op;
                        const size_t slot = (drop_slot_l >= 0 && drop_slot_l <= static_cast<int>(blks.size()))
                                              ? static_cast<size_t>(drop_slot_l) : blks.size();
                        const size_t ins  = actions_dsl::insert_block_with_nesting(
                            blks, slot, std::move(nb),
                            (drop_slot_l >= 0) ? drop_ind_l : -1,
                            false, 0
                        );
                        st->sel_block = static_cast<int>(ins);
                        st->dirty = true;
                        st->status_banner = std::wstring(L"Added If: ") + cd.label;
                        sync_block_editor_from_sel();
                        layout_children(false);
                    }
                } else if (from_pal_l && drag_moved_l && src_idx_l >= 0 && src_idx_l < kActionBlockKindCount &&
                           mx > kLeftW && mx < L.rc_canvas.right) {
                    const ActionBlockKind dk = static_cast<ActionBlockKind>(src_idx_l);
                    push_undo(std::wstring(L"Add ") + get_block_meta(dk).label);
                    ActionBlock nb = make_default_block(dk);
                    const size_t slot = (drop_slot_l >= 0 && drop_slot_l <= static_cast<int>(blks.size()))
                                          ? static_cast<size_t>(drop_slot_l) : blks.size();
                    const bool into_c = (drop_cont_l >= 0 && drop_cont_l < static_cast<int>(blks.size()));
                    const size_t ins  = actions_dsl::insert_block_with_nesting(
                        blks, slot, std::move(nb),
                        (drop_slot_l >= 0 || into_c) ? drop_ind_l : -1,
                        into_c, into_c ? static_cast<size_t>(drop_cont_l) : 0
                    );
                    st->sel_block = static_cast<int>(ins);
                    st->dirty = true;
                    sync_block_editor_from_sel();
                    layout_children(false);
                } else if (!from_pal_l && !from_crit_l && drag_moved_l &&
                           (drop_slot_l >= 0 || drop_cont_l >= 0) &&
                           src_idx_l >= 0 && src_idx_l < static_cast<int>(blks.size())) {
                    StudioSnapshot pre{};
                    pre.acts       = st->acts;
                    pre.sel_action = st->sel_action;
                    pre.sel_block  = st->sel_block;
                    pre.label      = std::wstring(L"Move ") + get_block_meta(blks[src_idx_l].kind).label;
                    const bool into_c = (drop_cont_l >= 0 && drop_cont_l < static_cast<int>(blks.size()));
                    const size_t slot = (drop_slot_l >= 0) ? static_cast<size_t>(drop_slot_l) : static_cast<size_t>(src_idx_l);
                    bool changed = false;
                    const size_t dst = actions_dsl::move_block_or_subtree(
                        blks, static_cast<size_t>(src_idx_l), slot, drop_ind_l,
                        into_c, into_c ? static_cast<size_t>(drop_cont_l) : 0,
                        &changed
                    );
                    if (changed) {
                        st->undo_stack.push_back(std::move(pre));
                        if (st->undo_stack.size() > 40) st->undo_stack.erase(st->undo_stack.begin());
                        st->redo_stack.clear();
                        st->sel_block = static_cast<int>(dst);
                        st->dirty = true;
                        sync_block_editor_from_sel();
                        layout_children(false);
                    }
                }
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_PAINT: {
            if (st->engine) {
                st->engine->palette_host_.clear_pending_resize_paint();
                const CspThemePalette nt = query_csp_theme(st->engine->exe_base_);
                if (nt.signature != st->theme.signature) {
                    st->theme = nt;
                    if (st->br_bg) DeleteObject(st->br_bg);
                    if (st->br_list) DeleteObject(st->br_list);
                    if (st->br_disabled) DeleteObject(st->br_disabled);
                    st->br_bg       = CreateSolidBrush(st->theme.bg);
                    st->br_list     = CreateSolidBrush(st->theme.list_bg);
                    st->br_disabled = CreateSolidBrush(disabled_field_bg(st->theme));
                    enable_csp_dark_scrollbars(st->script_edit, st->theme.is_dark);
                    if (st->is_richedit) {
                        SendMessageW(st->script_edit, EM_SETBKGNDCOLOR, 0, static_cast<LPARAM>(st->theme.list_bg));
                        if (st->script_mode) apply_script_highlighting_and_diagnostics(hwnd, st);
                    }
                    enable_csp_dark_scrollbars(st->ed_lhs, st->theme.is_dark);
                    enable_csp_dark_scrollbars(st->ed_op,  st->theme.is_dark);
                    enable_csp_dark_scrollbars(st->ed_rhs, st->theme.is_dark);
                    if (st->docs_detail_edit) enable_csp_dark_scrollbars(st->docs_detail_edit, st->theme.is_dark);
                }
            }
            const StudioLayout L = calc_layout();
            int doc_cnt = 0;
            const auto* docs = get_script_docs(doc_cnt);
            const int cur_blks = (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()))
                                   ? static_cast<int>(st->acts[st->sel_action].blocks.size()) : 0;
            clamp_sc(st->scroll_acts,   static_cast<int>(st->acts.size()), kActRowH, L.rc_act_list);
            clamp_sc(st->scroll_pal,    kPalRowCount,                      kPalRowH, L.rc_pal_list);
            clamp_sc(st->scroll_crit,   kCritRowCount,                     kPalRowH, L.rc_pal_list);
            clamp_sc(st->scroll_canvas, cur_blks,                          kRowH,    L.rc_canvas);
            if (L.docs_visible) clamp_sc(st->scroll_docs, doc_cnt, kDocCardH, L.rc_docs_list);

            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            ensure_studio_bb(hdc, st, L.cw, L.ch);
            HDC mem = st->bb_dc ? st->bb_dc : hdc;

            HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
            auto fill_r = [&](const RECT& r, COLORREF col) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                SetDCBrushColor(mem, col);
                FillRect(mem, &r, dc_br);
            };
            auto frame_r = [&](const RECT& r, COLORREF col) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                SetDCBrushColor(mem, col);
                FrameRect(mem, &r, dc_br);
            };
            auto draw_btn = [&](const RECT& r, const wchar_t* label, bool primary, bool hov, COLORREF custom_bg = 0, bool small_f = false) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                const COLORREF bg = custom_bg ? custom_bg
                                  : primary   ? (hov ? st->theme.accent_hover : st->theme.accent)
                                              : (hov ? st->theme.ctrl_hover   : st->theme.ctrl_fill);
                const COLORREF bd = custom_bg ? custom_bg
                                  : primary   ? st->theme.accent_bdr : st->theme.ctrl_border;
                fill_r(r, bg);
                frame_r(r, bd);
                SelectObject(mem, small_f ? st->font_small : (primary ? st->font_bold : st->font_ui));
                SetTextColor(mem, (primary || custom_bg) ? st->theme.accent_text : st->theme.text);
                DrawTextW(mem, label, -1, const_cast<RECT*>(&r), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            };

            SetBkMode(mem, TRANSPARENT);
            fill_r(RECT{ 0, 0, L.cw, L.ch }, st->theme.bg);

            // ---- Top Responsive Toolbar ----
            fill_r(RECT{ 0, 0, L.cw, kTopH }, st->theme.header_bg);
            fill_r(RECT{ 0, kTopH - 1, L.cw, kTopH }, st->theme.group_border);

            const bool rec_on = st->engine && st->engine->is_recording();
            draw_btn(L.tb[0], rec_on ? L"\x25A0 Stop" : L"\x25CF Record", rec_on, st->hover_btn == 0,
                     rec_on ? RGB(0xC6, 0x3A, 0x3A) : 0);

            // Segmented CSP sub-tab pill: [Blocks | Script]
            auto draw_seg = [&](const RECT& r, const wchar_t* lbl, bool active, bool hov) {
                fill_r(r, active ? st->theme.subtab_active : (hov ? st->theme.subtab_hover : st->theme.subtab_bg));
                frame_r(r, active ? st->theme.accent_bdr : st->theme.subtab_border);
                if (active) {
                    fill_r(RECT{ r.left + 1, r.bottom - 2, r.right - 1, r.bottom - 1 }, st->theme.accent_bdr);
                }
                SelectObject(mem, active ? st->font_bold : st->font_ui);
                SetTextColor(mem, active ? st->theme.text : st->theme.subtab_text);
                DrawTextW(mem, lbl, -1, const_cast<RECT*>(&r), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            };
            draw_seg(L.tb[1], L"Blocks", !st->script_mode, st->hover_btn == 1);
            draw_seg(L.tb[2], L"Script",  st->script_mode, st->hover_btn == 2);

            {
                const bool docs_on = st->script_mode ? st->show_docs : st->show_docs_blk;
                draw_btn(L.tb[8], L"? Docs", docs_on, st->hover_btn == 8, 0, true);
            }
            draw_btn(L.tb[4], L"Dry-Run", false, st->hover_btn == 4);
            draw_btn(L.tb[5], L"\x25B6 Run", true, st->hover_btn == 5);
            // Discard button right next to Save (muted when clean, active when dirty!)
            {
                const bool can_disc = st->dirty;
                const bool hov_d    = can_disc && (st->hover_btn == 7);
                fill_r(L.tb[7], can_disc ? (hov_d ? st->theme.ctrl_hover : st->theme.ctrl_fill) : st->theme.header_bg);
                frame_r(L.tb[7], can_disc ? st->theme.ctrl_border : st->theme.subtab_border);
                SelectObject(mem, st->font_ui);
                SetTextColor(mem, can_disc ? st->theme.text : st->theme.muted);
                DrawTextW(mem, L"Discard", -1, const_cast<RECT*>(&L.tb[7]), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }
            draw_btn(L.tb[6], st->dirty ? L"Save *" : L"Save", false, st->hover_btn == 6);

            // ---- Left Sidebar: Full-Height Scrollable MY ACTIONS ----
            fill_r(RECT{ 0, kTopH, kLeftW, L.ch }, st->theme.list_bg);
            fill_r(RECT{ kLeftW, kTopH, kLeftW + 1, L.ch }, st->theme.group_border);

            // Actions header ([Ren], [Dup], [+] — per-row 'x' lives on each action item!)
            fill_r(L.rc_act_hdr, st->theme.subtab_bg);
            fill_r(RECT{ 0, L.rc_act_hdr.bottom - 1, kLeftW, L.rc_act_hdr.bottom }, st->theme.group_border);
            SelectObject(mem, st->font_badge);
            SetTextColor(mem, st->theme.muted);
            RECT ah{ 10, L.rc_act_hdr.top, L.rc_act_ren.left - 4, L.rc_act_hdr.bottom - 1 };
            DrawTextW(mem, L"MY ACTIONS", -1, &ah, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            draw_btn(L.rc_act_ren, L"Ren", false, st->hover_btn == 12, 0, true);
            draw_btn(L.rc_act_dup, L"Dup", false, st->hover_btn == 11, 0, true);
            draw_btn(L.rc_act_new, L"+",   false, st->hover_btn == 10, 0, true);

            // Actions rows (full window height, drag-to-reorder + right-aligned 'x' delete button!)
            {
                const int sv = SaveDC(mem);
                IntersectClipRect(mem, L.rc_act_list.left, L.rc_act_list.top, L.rc_act_sb.left, L.rc_act_list.bottom);
                const bool can_del = (st->acts.size() > 1);
                for (size_t i = 0; i < st->acts.size(); ++i) {
                    const int y = static_cast<int>(L.rc_act_list.top) + static_cast<int>(i) * kActRowH - st->scroll_acts;
                    if (y + kActRowH < L.rc_act_list.top || y > L.rc_act_list.bottom) continue;
                    RECT rr{ 0, y, L.rc_act_sb.left, y + kActRowH };
                    const bool sel = (static_cast<int>(i) == st->sel_action);
                    const bool hov = (static_cast<int>(i) == st->hover_action);
                    const bool is_src_drag = (st->drag_act && st->drag_act_moved && static_cast<int>(i) == st->drag_act_src);
                    const bool chk_hov = !st->drag_act_moved && (static_cast<int>(i) == st->hover_act_chk);
                    const bool del_hov = can_del && !st->drag_act_moved && (static_cast<int>(i) == st->hover_act_del);
                    const bool act_en  = st->acts[i].enabled;
                    fill_r(rr, is_src_drag ? st->theme.bg
                             : (sel ? st->theme.list_sel : (hov ? st->theme.ctrl_hover : ((i & 1) ? st->theme.list_alt : st->theme.list_bg))));
                    fill_r(RECT{ rr.left, rr.bottom - 1, rr.right, rr.bottom }, st->theme.subtab_bg);
                    if (sel && !is_src_drag) fill_r(RECT{ 0, y, 3, y + kActRowH - 1 }, st->theme.accent_bdr);
                    const RECT crc = act_row_chk_rc(y);
                    const RECT drc = act_row_del_rc(L, y);
                    // Left-side Enable / Disable checkbox with crisp checkmark!
                    if (!is_src_drag) {
                        fill_r(crc, act_en ? (chk_hov ? st->theme.accent_hover : st->theme.accent)
                                           : (chk_hov ? st->theme.ctrl_hover : st->theme.bg));
                        frame_r(crc, (act_en || chk_hov) ? st->theme.accent_bdr : st->theme.ctrl_border);
                        if (act_en) {
                            HPEN cp = CreatePen(PS_SOLID, 2, st->theme.check_mark);
                            HGDIOBJ op = SelectObject(mem, cp);
                            MoveToEx(mem, crc.left + 3, crc.top + 7, nullptr);
                            LineTo(mem, crc.left + 6, crc.top + 10);
                            LineTo(mem, crc.left + 12, crc.top + 4);
                            SelectObject(mem, op);
                            DeleteObject(cp);
                        }
                    }
                    SelectObject(mem, sel ? st->font_bold : st->font_ui);
                    SetTextColor(mem, (is_src_drag || !act_en) ? st->theme.muted : (sel ? st->theme.accent_text : st->theme.text));
                    RECT ir{ crc.right + 6, y, can_del ? (drc.left - 4) : (rr.right - 8), y + kActRowH };
                    DrawTextW(mem, st->acts[i].name.c_str(), -1, &ir, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    if (can_del && !is_src_drag) {
                        if (del_hov) {
                            fill_r(drc, RGB(0xC2, 0x3A, 0x45));
                            frame_r(drc, RGB(0xE0, 0x5A, 0x64));
                        } else if (hov || sel) {
                            frame_r(drc, st->theme.subtab_border);
                        }
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, del_hov ? RGB(255, 255, 255) : (sel ? st->theme.accent_text : st->theme.muted));
                        DrawTextW(mem, L"\x00D7", -1, const_cast<RECT*>(&drc), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                }
                if (st->drag_act && st->drag_act_moved && st->drag_act_drop >= 0) {
                    const int dy = static_cast<int>(L.rc_act_list.top) + st->drag_act_drop * kActRowH - st->scroll_acts - 1;
                    fill_r(RECT{ 4, dy, L.rc_act_sb.left - 4, dy + 3 }, st->theme.accent_bdr);
                    fill_r(RECT{ 2, dy - 2, 7, dy + 5 }, st->theme.accent_bdr);
                    fill_r(RECT{ L.rc_act_sb.left - 7, dy - 2, L.rc_act_sb.left - 2, dy + 5 }, st->theme.accent_bdr);
                }
                RestoreDC(mem, sv);
                fill_r(L.rc_act_sb, st->theme.sb_track);
                RECT th = sb_thumb(L.rc_act_sb, static_cast<int>(st->acts.size()), kActRowH, st->scroll_acts, L.rc_act_list);
                if (th.bottom > th.top) fill_r(th, (st->hover_sb == 0 || st->drag_sb_pane == 0) ? st->theme.sb_hover : st->theme.sb_thumb);
            }

            // ---- Right Sidebar: Full-Height Scrollable [BLOCKS | IF CRITERIA] Palette (Blocks Mode) ----
            if (L.pal_visible) {
                fill_r(RECT{ L.rc_pal_hdr.left - 1, kTopH, L.rc_pal_hdr.left, L.ch }, st->theme.group_border);
                fill_r(L.rc_pal_hdr, st->theme.subtab_bg);
                fill_r(RECT{ L.rc_pal_hdr.left, L.rc_pal_hdr.bottom - 1, L.rc_pal_hdr.right, L.rc_pal_hdr.bottom }, st->theme.group_border);

                // Segmented sub-tabs: BLOCKS | IF CRITERIA
                auto draw_pal_tab = [&](const RECT& r, const wchar_t* lbl, bool active, bool hov) {
                    fill_r(r, active ? st->theme.subtab_active : (hov ? st->theme.subtab_hover : st->theme.subtab_bg));
                    if (active) {
                        fill_r(RECT{ r.left, r.bottom - 2, r.right, r.bottom }, st->theme.accent_bdr);
                    }
                    SelectObject(mem, st->font_badge);
                    SetTextColor(mem, active ? st->theme.text : st->theme.muted);
                    DrawTextW(mem, lbl, -1, const_cast<RECT*>(&r), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                };
                draw_pal_tab(L.rc_pal_tab_blk,  L"BLOCKS",      !st->pal_criteria_tab, st->hover_btn == 21);
                draw_pal_tab(L.rc_pal_tab_crit, L"IF CRITERIA",  st->pal_criteria_tab, st->hover_btn == 22);
                fill_r(RECT{ L.rc_pal_tab_blk.right, L.rc_pal_hdr.top + 3, L.rc_pal_tab_blk.right + 1, L.rc_pal_hdr.bottom - 3 }, st->theme.group_border);

                fill_r(L.rc_pal_list, st->theme.list_bg);
                const int sv = SaveDC(mem);
                IntersectClipRect(mem, L.rc_pal_list.left, L.rc_pal_list.top, L.rc_pal_sb.left, L.rc_pal_list.bottom);
                if (st->pal_criteria_tab) {
                    for (int i = 0; i < kCritRowCount; ++i) {
                        const int y = static_cast<int>(L.rc_pal_list.top) + i * kPalRowH - st->scroll_crit;
                        if (y + kPalRowH < L.rc_pal_list.top || y > L.rc_pal_list.bottom) continue;
                        const auto& row = crit_rows[i];
                        if (row.is_header) {
                            RECT hr{ L.rc_pal_list.left, y, L.rc_pal_sb.left, y + kPalRowH };
                            fill_r(hr, st->theme.header_bg);
                            fill_r(RECT{ hr.left, hr.bottom - 1, hr.right, hr.bottom }, st->theme.subtab_bg);
                            SelectObject(mem, st->font_badge);
                            SetTextColor(mem, row.accent);
                            RECT tr{ hr.left + 8, hr.top + 2, hr.right - 6, hr.bottom };
                            DrawTextW(mem, row.header_txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                        } else if (row.crit_idx >= 0 && row.crit_idx < kCritDefCount) {
                            const auto& cd = kCritDefs[row.crit_idx];
                            const bool hov = (i == st->hover_palette);
                            RECT crd{ L.rc_pal_list.left + 6, y + 2, L.rc_pal_sb.left - 5, y + kPalRowH - 1 };
                            fill_r(crd, hov ? st->theme.ctrl_hover : st->theme.ctrl_fill);
                            frame_r(crd, hov ? st->theme.accent_bdr : st->theme.subtab_border);
                            fill_r(RECT{ crd.left, crd.top, crd.left + 4, crd.bottom }, cd.accent);
                            SelectObject(mem, st->font_ui);
                            SetTextColor(mem, st->theme.text);
                            RECT pr{ crd.left + 9, crd.top, crd.right - 6, crd.bottom };
                            DrawTextW(mem, cd.label, -1, &pr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        }
                    }
                } else {
                    for (int i = 0; i < kPalRowCount; ++i) {
                        const int y = static_cast<int>(L.rc_pal_list.top) + i * kPalRowH - st->scroll_pal;
                        if (y + kPalRowH < L.rc_pal_list.top || y > L.rc_pal_list.bottom) continue;
                        const auto& row = pal_rows[i];
                        if (row.is_header) {
                            RECT hr{ L.rc_pal_list.left, y, L.rc_pal_sb.left, y + kPalRowH };
                            fill_r(hr, st->theme.header_bg);
                            fill_r(RECT{ hr.left, hr.bottom - 1, hr.right, hr.bottom }, st->theme.subtab_bg);
                            SelectObject(mem, st->font_badge);
                            SetTextColor(mem, row.accent);
                            RECT tr{ hr.left + 8, hr.top + 2, hr.right - 6, hr.bottom };
                            DrawTextW(mem, row.header_txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                        } else {
                            const auto& meta = get_block_meta(row.kind);
                            const bool hov = (i == st->hover_palette);
                            RECT crd{ L.rc_pal_list.left + 6, y + 2, L.rc_pal_sb.left - 5, y + kPalRowH - 1 };
                            fill_r(crd, hov ? st->theme.ctrl_hover : st->theme.ctrl_fill);
                            frame_r(crd, hov ? st->theme.accent_bdr : st->theme.subtab_border);
                            fill_r(RECT{ crd.left, crd.top, crd.left + 4, crd.bottom }, meta.accent_rgb);
                            SelectObject(mem, st->font_ui);
                            SetTextColor(mem, st->theme.text);
                            RECT pr{ crd.left + 9, crd.top, crd.right - 6, crd.bottom };
                            DrawTextW(mem, meta.label, -1, &pr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                        }
                    }
                }
                RestoreDC(mem, sv);
                fill_r(L.rc_pal_sb, st->theme.sb_track);
                RECT th = sb_thumb(L.rc_pal_sb, st->pal_criteria_tab ? kCritRowCount : kPalRowCount, kPalRowH,
                                   st->pal_criteria_tab ? st->scroll_crit : st->scroll_pal, L.rc_pal_list);
                if (th.bottom > th.top) {
                    fill_r(th, (st->hover_sb == 1 || st->drag_sb_pane == 1) ? st->theme.sb_hover : st->theme.sb_thumb);
                }
            }

            // ---- Center Header (with 1-click Undo / Redo buttons!) ----
            fill_r(L.rc_c_hdr, st->theme.subtab_bg);
            fill_r(RECT{ L.rc_c_hdr.left, L.rc_c_hdr.bottom - 1, L.rc_c_hdr.right, L.rc_c_hdr.bottom }, st->theme.group_border);
            {
                const int hdr_right = !st->undo_stack.empty() ? (L.rc_hdr_undo.left - 8)
                                    : (!st->redo_stack.empty() ? (L.rc_hdr_redo.left - 8) : (L.rc_c_hdr.right - 10));
                if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    const auto& act = st->acts[st->sel_action];
                    SelectObject(mem, st->font_bold);
                    SetTextColor(mem, !st->status_banner.empty() ? st->theme.caveat : st->theme.text);
                    RECT ch_r{ L.rc_c_hdr.left + 10, L.rc_c_hdr.top, std::max<int>(L.rc_c_hdr.left + 40, hdr_right), L.rc_c_hdr.bottom - 1 };
                    std::wstring hdr = !st->status_banner.empty()
                        ? st->status_banner
                        : (act.name + L"  \x2014  " + act.description);
                    DrawTextW(mem, hdr.c_str(), -1, &ch_r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
                if (!st->undo_stack.empty()) {
                    const bool recent_del = (st->status_banner.find(L"Deleted") != std::wstring::npos);
                    draw_btn(L.rc_hdr_undo, L"\x21B6 Undo", recent_del, st->hover_btn == 15, 0, true);
                }
                if (!st->redo_stack.empty()) {
                    draw_btn(L.rc_hdr_redo, L"Redo", false, st->hover_btn == 16, 0, true);
                }
            }

            // ---- Center Visual Block Canvas (or Syntax-Highlighted Script Editor + Docs Drawer) ----
            fill_r(L.rc_canvas, st->theme.list_bg);
            if (st->script_mode) {
                // Crisp line-number gutter with live red/amber diagnostic markers!
                fill_r(L.rc_gutter, st->theme.subtab_bg);
                fill_r(RECT{ L.rc_gutter.right - 1, L.rc_gutter.top, L.rc_gutter.right, L.rc_gutter.bottom }, st->theme.group_border);
                if (st->script_edit && IsWindow(st->script_edit)) {
                    const int first_vis = static_cast<int>(SendMessageW(st->script_edit, EM_GETFIRSTVISIBLELINE, 0, 0));
                    const int total_lns = std::max(1, static_cast<int>(SendMessageW(st->script_edit, EM_GETLINECOUNT, 0, 0)));
                    TEXTMETRICW tm{};
                    HGDIOBJ of_m = SelectObject(mem, st->font_mono);
                    GetTextMetricsW(mem, &tm);
                    const int lh = std::max(14, static_cast<int>(tm.tmHeight));
                    SelectObject(mem, of_m);

                    const int sv_g = SaveDC(mem);
                    IntersectClipRect(mem, L.rc_gutter.left, L.rc_gutter.top, L.rc_gutter.right - 1, L.rc_gutter.bottom);
                    const int max_vis = (static_cast<int>(L.rc_gutter.bottom - L.rc_gutter.top) / lh) + 2;
                    for (int ln = first_vis; ln < total_lns && ln <= first_vis + max_vis; ++ln) {
                        const int ly = static_cast<int>(L.rc_gutter.top) + 3 + (ln - first_vis) * lh;
                        int diag_sev = 0; // 0=none, 1=warn, 2=err
                        for (const auto& d : st->script_diags) {
                            if (d.line_index == ln) diag_sev = std::max(diag_sev, d.is_error ? 2 : 1);
                        }
                        if (diag_sev == 2) {
                            fill_r(RECT{ L.rc_gutter.left + 3, ly + 4, L.rc_gutter.left + 9, ly + 10 }, RGB(0xE8, 0x4D, 0x58));
                        } else if (diag_sev == 1) {
                            fill_r(RECT{ L.rc_gutter.left + 3, ly + 4, L.rc_gutter.left + 9, ly + 10 }, st->theme.caveat);
                        }
                        wchar_t lnum[12]{};
                        std::swprintf(lnum, 12, L"%d", ln + 1);
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, diag_sev == 2 ? RGB(0xFF, 0x7A, 0x85)
                                        : (ln == st->caret_line ? st->theme.text : st->theme.muted));
                        RECT lr_g{ L.rc_gutter.left + 9, ly, L.rc_gutter.right - 5, ly + lh };
                        DrawTextW(mem, lnum, -1, &lr_g, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                    }
                    RestoreDC(mem, sv_g);
                }
            } else if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                const auto& act = st->acts[st->sel_action];
                const int sv = SaveDC(mem);
                IntersectClipRect(mem, L.rc_canvas.left, L.rc_canvas.top, L.rc_canvas_sb.left, L.rc_canvas.bottom);

                if (act.blocks.empty()) {
                    SelectObject(mem, st->font_ui);
                    SetTextColor(mem, st->theme.muted);
                    RECT em{ L.rc_canvas.left + 20, L.rc_canvas.top + 24, L.rc_canvas_sb.left - 20, L.rc_canvas.bottom - 10 };
                    DrawTextW(mem, L"No steps yet.\nDrag or double-click any block on the right, or click Record above to capture Clip Studio Paint steps automatically.", -1, &em, DT_LEFT | DT_TOP | DT_WORDBREAK);
                } else {
                    const int base_x = static_cast<int>(L.rc_canvas.left) + 34;
                    const int max_r  = static_cast<int>(L.rc_canvas_sb.left) - 10;
                    size_t drag_sub_beg = act.blocks.size(), drag_sub_end = act.blocks.size();
                    if (st->dragging && st->drag_moved && !st->drag_from_pal && !st->drag_from_crit &&
                        st->drag_src_idx >= 0 && st->drag_src_idx < static_cast<int>(act.blocks.size())) {
                        drag_sub_beg = static_cast<size_t>(st->drag_src_idx);
                        drag_sub_end = actions_dsl::find_subtree_end(act.blocks, drag_sub_beg);
                    }
                    for (size_t i = 0; i < act.blocks.size(); ++i) {
                        const auto& b    = act.blocks[i];
                        const auto& meta = get_block_meta(b.kind);
                        const int y      = static_cast<int>(L.rc_canvas.top) + 6 + static_cast<int>(i) * kRowH - st->scroll_canvas;
                        const size_t bend = meta.is_container ? actions_dsl::find_subtree_end(act.blocks, i) : (i + 1);

                        if (meta.is_container && bend > i + 1) {
                            const int rx  = base_x + b.indent * 22;
                            const int ry1 = y + kRowH - 4;
                            const int ry2 = static_cast<int>(L.rc_canvas.top) + 6 + static_cast<int>(bend) * kRowH - st->scroll_canvas - 2;
                            if (ry2 > ry1 && ry2 >= L.rc_canvas.top && ry1 <= L.rc_canvas.bottom) {
                                fill_r(RECT{ rx, ry1, rx + 3, ry2 }, meta.accent_rgb);
                                fill_r(RECT{ rx, ry2 - 2, rx + 26, ry2 }, meta.accent_rgb);
                            }
                        }
                        if (y + kRowH < L.rc_canvas.top || y > L.rc_canvas.bottom) continue;

                        // Subtle step index on left margin
                        wchar_t num[12]{};
                        std::swprintf(num, 12, L"%02zu", i + 1);
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, st->theme.muted);
                        RECT nr{ L.rc_canvas.left + 6, y, base_x - 6, y + kRowH - 4 };
                        DrawTextW(mem, num, -1, &nr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

                        RECT brd{}, sbtns[4]{};
                        canvas_step_card_and_btns(L, static_cast<int>(i), b, brd, sbtns);
                        const bool sel = (static_cast<int>(i) == st->sel_block);
                        const bool hov = (static_cast<int>(i) == st->hover_canvas);
                        const bool is_drag_src  = (i >= drag_sub_beg && i < drag_sub_end);
                        const bool is_drop_cont = (st->dragging && st->drag_moved && st->drop_into_container == static_cast<int>(i));
                        const bool is_drop_cond = (st->dragging && st->drag_moved && st->drop_onto_cond == static_cast<int>(i));
                        const bool show_step_btns = (hov && !st->dragging && !st->drag_act);
                        const COLORREF hl_col = (is_drop_cond && st->drag_src_idx >= 0 && st->drag_src_idx < kCritDefCount)
                            ? kCritDefs[st->drag_src_idx].accent : meta.accent_rgb;
                        fill_r(brd, is_drag_src ? st->theme.bg
                                  : (is_drop_cont || is_drop_cond) ? st->theme.ctrl_hover
                                  : (sel ? st->theme.list_sel : (hov ? st->theme.ctrl_hover : st->theme.ctrl_fill)));
                        frame_r(brd, (is_drop_cont || is_drop_cond) ? hl_col : (sel ? st->theme.accent_bdr : st->theme.subtab_border));
                        if (is_drop_cont || is_drop_cond) {
                            RECT inner{ brd.left + 1, brd.top + 1, brd.right - 1, brd.bottom - 1 };
                            frame_r(inner, hl_col);
                        }
                        fill_r(RECT{ brd.left, brd.top, brd.left + 4, brd.bottom }, meta.accent_rgb);

                        int text_r = brd.right - 8;
                        if (is_drop_cond) {
                            RECT badge{ std::max<int>(brd.left + 80, brd.right - 102), brd.top + 4, brd.right - 5, brd.bottom - 4 };
                            fill_r(badge, hl_col);
                            SelectObject(mem, st->font_badge);
                            SetTextColor(mem, RGB(255, 255, 255));
                            DrawTextW(mem, L"\x21B3 Set condition", -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                            text_r = badge.left - 6;
                        } else if (is_drop_cont) {
                            const bool is_comb_drag =
                                (st->drag_from_pal && st->drag_src_idx >= 0 && st->drag_src_idx < kActionBlockKindCount &&
                                 actions_dsl::is_cond_combiner_kind(static_cast<ActionBlockKind>(st->drag_src_idx))) ||
                                (!st->drag_from_pal && !st->drag_from_crit && st->drag_src_idx >= 0 &&
                                 st->drag_src_idx < static_cast<int>(act.blocks.size()) &&
                                 actions_dsl::is_cond_combiner_kind(act.blocks[st->drag_src_idx].kind));
                            RECT badge{ std::max<int>(brd.left + 80, brd.right - 96), brd.top + 4, brd.right - 5, brd.bottom - 4 };
                            fill_r(badge, meta.accent_rgb);
                            SelectObject(mem, st->font_badge);
                            SetTextColor(mem, RGB(255, 255, 255));
                            DrawTextW(mem, is_comb_drag ? L"\x21B3 Chain logic" : L"\x21B3 Drop inside", -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                            text_r = badge.left - 6;
                        } else if (show_step_btns) {
                            static constexpr const wchar_t* kStepBtnLbl[3] = { L"Wrap If", L"+Else", L"Pick" };
                            for (int k = 0; k < 3; ++k) {
                                if (sbtns[k].right <= sbtns[k].left) continue;
                                const bool bh = (st->hover_canvas_btn == k);
                                fill_r(sbtns[k], bh ? st->theme.accent : st->theme.header_bg);
                                frame_r(sbtns[k], bh ? st->theme.accent_bdr : st->theme.ctrl_border);
                                SelectObject(mem, st->font_small);
                                SetTextColor(mem, bh ? st->theme.accent_text : st->theme.text);
                                DrawTextW(mem, kStepBtnLbl[k], -1, const_cast<RECT*>(&sbtns[k]),
                                          DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                            }
                            const bool x_hov = (st->hover_canvas_btn == 3);
                            fill_r(sbtns[3], x_hov ? RGB(0xC2, 0x3A, 0x45) : st->theme.header_bg);
                            frame_r(sbtns[3], x_hov ? RGB(0xE0, 0x5A, 0x64) : st->theme.ctrl_border);
                            SelectObject(mem, st->font_small);
                            SetTextColor(mem, x_hov ? RGB(255, 255, 255) : st->theme.text);
                            DrawTextW(mem, L"\x00D7", -1, const_cast<RECT*>(&sbtns[3]), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                            text_r = sbtns[0].left - 6;
                        } else if (meta.is_container && bend == i + 1 && (brd.right - brd.left) >= 240) {
                            RECT hint{ brd.right - 108, brd.top, brd.right - 8, brd.bottom };
                            SelectObject(mem, st->font_small);
                            SetTextColor(mem, st->theme.muted);
                            DrawTextW(mem, L"(drop steps here)", -1, &hint, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                            text_r = hint.left - 6;
                        }

                        SelectObject(mem, meta.is_container ? st->font_bold : st->font_ui);
                        SetTextColor(mem, is_drag_src ? st->theme.muted : (sel ? st->theme.accent_text : st->theme.text));
                        RECT tr{ brd.left + 10, brd.top, std::max<int>(brd.left + 20, text_r), brd.bottom };
                        std::wstring summary = actions_dsl::format_block_plain_english(b);
                        DrawTextW(mem, summary.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }

                    // Live indent-aware drop line + nest depth pill when dragging between rows!
                    if (st->dragging && st->drag_moved && st->drop_into_container < 0 && st->drop_onto_cond < 0 && st->drop_slot >= 0) {
                        const int dy = static_cast<int>(L.rc_canvas.top) + 4 + st->drop_slot * kRowH - st->scroll_canvas;
                        const int lx = base_x + std::clamp(st->drop_indent, 0, 6) * 22;
                        COLORREF line_col = st->theme.accent_bdr;
                        const int enc = actions_dsl::find_enclosing_container_at(act.blocks, static_cast<size_t>(st->drop_slot), st->drop_indent);
                        if (enc >= 0 && enc < static_cast<int>(act.blocks.size())) {
                            line_col = get_block_meta(act.blocks[enc].kind).accent_rgb;
                            // Draw crisp elbow tick linking to parent container rail!
                            const int px = base_x + act.blocks[enc].indent * 22;
                            fill_r(RECT{ px, dy - 7, px + 3, dy + 3 }, line_col);
                            fill_r(RECT{ px, dy, lx, dy + 3 }, line_col);
                        }
                        fill_r(RECT{ lx, dy, max_r, dy + 3 }, line_col);
                        fill_r(RECT{ lx - 2, dy - 2, lx + 4, dy + 5 }, line_col);

                        wchar_t nest_tag[48]{};
                        if (st->drop_indent > 0) {
                            std::swprintf(nest_tag, 48, L"\x21B3 Nest L%d", st->drop_indent);
                        } else {
                            std::swprintf(nest_tag, 48, L"Top level");
                        }
                        RECT ntag{ max_r - 70, dy - 8, max_r, dy + 8 };
                        fill_r(ntag, line_col);
                        SelectObject(mem, st->font_badge);
                        SetTextColor(mem, RGB(255, 255, 255));
                        DrawTextW(mem, nest_tag, -1, &ntag, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    }
                }
                RestoreDC(mem, sv);

                fill_r(L.rc_canvas_sb, st->theme.sb_track);
                RECT th = sb_thumb(L.rc_canvas_sb, cur_blks, kRowH, st->scroll_canvas, L.rc_canvas);
                if (th.bottom > th.top) fill_r(th, (st->hover_sb == 2 || st->drag_sb_pane == 2) ? st->theme.sb_hover : st->theme.sb_thumb);
            }

            // ---- Top Inspector Strip in Steps Column (Action Trigger + Step Inspector fields!) ----
            if (L.rc_edit.bottom > L.rc_edit.top) {
                fill_r(L.rc_edit, st->theme.header_bg);
                fill_r(RECT{ L.rc_edit.left, L.rc_edit.bottom - 1, L.rc_edit.right, L.rc_edit.bottom }, st->theme.group_border);
                if (L.tb[3].right > L.tb[3].left && st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                    const bool pop_open = (st->trigger_popup != nullptr && IsWindow(st->trigger_popup));
                    std::wstring trig = std::wstring(L"Trigger: ") + trigger_kind_label(st->acts[st->sel_action].trigger);
                    fill_r(L.tb[3], (pop_open || st->hover_btn == 3) ? st->theme.ctrl_hover : st->theme.ctrl_fill);
                    frame_r(L.tb[3], pop_open ? st->theme.accent_bdr : st->theme.ctrl_border);
                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, st->theme.text);
                    RECT tr{ L.tb[3].left + 8, L.tb[3].top, L.tb[3].right - 20, L.tb[3].bottom };
                    DrawTextW(mem, trig.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    RECT ar{ L.tb[3].right - 18, L.tb[3].top, L.tb[3].right - 3, L.tb[3].bottom };
                    DrawTextW(mem, L"\x25BE", -1, &ar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
                if (!st->script_mode) {
                    fill_r(RECT{ L.rc_edit.left, L.rc_edit.top + 30, L.rc_edit.right, L.rc_edit.top + 31 }, st->theme.subtab_border);
                    SelectObject(mem, st->font_badge);
                    SetTextColor(mem, st->theme.muted);
                    RECT il{ L.rc_edit.left + 8, L.rc_edit.top + 35, L.rc_edit.right - 8, L.rc_edit.top + 55 };
                    std::wstring insp_hdr = L"STEP INSPECTOR  (SUBJECT / MATCH / VALUE)";
                    if (st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size())) {
                        const auto& blks_h = st->acts[st->sel_action].blocks;
                        if (st->sel_block >= 0 && st->sel_block < static_cast<int>(blks_h.size())) {
                            insp_hdr = std::wstring(L"STEP INSPECTOR  \x2014  ") +
                                       get_block_meta(blks_h[st->sel_block].kind).label +
                                       L"   (SUBJECT / MATCH / VALUE)";
                        }
                    }
                    DrawTextW(mem, insp_hdr.c_str(), -1, &il, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    // Crisp 1px CSP borders around the 3 borderless EDIT controls (grayed out when ignored, + dropdown & Get UUID buttons!)
                    for (int i = 0; i < 3; ++i) {
                        if (L.ed_enabled[i]) {
                            fill_r(L.ed_box[i], st->theme.list_bg);
                            frame_r(L.ed_box[i], st->theme.ctrl_border);
                        } else {
                            fill_r(L.ed_box[i], disabled_field_bg(st->theme));
                            frame_r(L.ed_box[i], disabled_field_border(st->theme));
                        }
                    }
                    auto draw_pick_arrow = [&](const RECT& r, bool hov) {
                        fill_r(r, hov ? st->theme.accent : st->theme.ctrl_fill);
                        fill_r(RECT{ r.left, r.top, r.left + 1, r.bottom }, st->theme.ctrl_border);
                        SelectObject(mem, st->font_small);
                        SetTextColor(mem, hov ? st->theme.accent_text : st->theme.text);
                        DrawTextW(mem, L"\x25BE", -1, const_cast<RECT*>(&r), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                    };
                    auto draw_uuid_btn = [&](const RECT& r, bool hov) {
                        fill_r(r, hov ? st->theme.accent : st->theme.ctrl_fill);
                        fill_r(RECT{ r.left, r.top, r.left + 1, r.bottom }, st->theme.ctrl_border);
                        SelectObject(mem, st->font_badge);
                        SetTextColor(mem, hov ? st->theme.accent_text : st->theme.text);
                        DrawTextW(mem, L"Get UUID", -1, const_cast<RECT*>(&r), DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    };
                    for (int i = 0; i < 3; ++i) {
                        if (L.ed_enabled[i] && L.has_pick[i]) {
                            draw_pick_arrow(L.rc_ed_pick[i], st->hover_btn == (23 + i));
                        }
                        if (L.ed_enabled[i] && L.ed_uuid_kind[i] != UuidGrabKind::None) {
                            draw_uuid_btn(L.rc_ed_uuid[i], st->hover_btn == (26 + i));
                        }
                    }
                }
            }

            // ---- Right-hand In-Depth Script Syntax & Code Docs Drawer (Blocks + Script modes!) ----
            if (L.docs_visible && doc_cnt > 0) {
                const int sel_d = std::clamp(st->sel_doc, 0, doc_cnt - 1);
                fill_r(RECT{ L.rc_docs_hdr.left - 1, kTopH, L.rc_docs_hdr.left, L.ch }, st->theme.group_border);
                fill_r(L.rc_docs_hdr, st->theme.subtab_bg);
                fill_r(RECT{ L.rc_docs_hdr.left, L.rc_docs_hdr.bottom - 1, L.rc_docs_hdr.right, L.rc_docs_hdr.bottom }, st->theme.group_border);
                SelectObject(mem, st->font_badge);
                SetTextColor(mem, st->theme.muted);
                RECT dh{ L.rc_docs_hdr.left + 8, L.rc_docs_hdr.top, L.rc_docs_hdr.right - 8, L.rc_docs_hdr.bottom - 1 };
                DrawTextW(mem, L"ACTIONS+ SYNTAX REFERENCE  (CLICK TO READ, DBL-CLICK TO INSERT)", -1, &dh, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                // Topic index list
                fill_r(L.rc_docs_list, st->theme.bg);
                const int sv_d = SaveDC(mem);
                IntersectClipRect(mem, L.rc_docs_list.left, L.rc_docs_list.top, L.rc_docs_sb.left, L.rc_docs_list.bottom);
                for (int i = 0; i < doc_cnt; ++i) {
                    const int y = static_cast<int>(L.rc_docs_list.top) + i * kDocCardH - st->scroll_docs;
                    if (y + kDocCardH < L.rc_docs_list.top || y > L.rc_docs_list.bottom) continue;
                    const auto& d = docs[i];
                    const bool sel = (i == sel_d);
                    const bool hov = (i == st->hover_doc);
                    RECT card{ L.rc_docs_list.left + 5, y + 2, L.rc_docs_sb.left - 5, y + kDocCardH - 2 };
                    fill_r(card, sel ? st->theme.list_sel : (hov ? st->theme.ctrl_hover : st->theme.list_bg));
                    frame_r(card, sel ? st->theme.accent_bdr : (hov ? st->theme.ctrl_border : st->theme.subtab_border));
                    fill_r(RECT{ card.left, card.top, card.left + 3, card.bottom }, d.accent);

                    // Line 1: Category tag + Topic title
                    SelectObject(mem, st->font_badge);
                    SetTextColor(mem, d.accent);
                    RECT cr_cat{ card.left + 7, card.top + 2, card.left + 84, card.top + 16 };
                    DrawTextW(mem, d.category, -1, &cr_cat, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

                    SelectObject(mem, sel ? st->font_bold : st->font_ui);
                    SetTextColor(mem, sel ? st->theme.accent_text : st->theme.text);
                    RECT cr_ttl{ card.left + 86, card.top + 1, card.right - 6, card.top + 17 };
                    DrawTextW(mem, d.title, -1, &cr_ttl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                    // Line 2: Syntax signature
                    SelectObject(mem, st->font_mono);
                    SetTextColor(mem, sel ? st->theme.text : st->theme.muted);
                    RECT cr_syn{ card.left + 7, card.top + 17, card.right - 6, card.bottom - 2 };
                    DrawTextW(mem, d.syntax, -1, &cr_syn, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
                RestoreDC(mem, sv_d);
                fill_r(L.rc_docs_sb, st->theme.sb_track);
                RECT dth = sb_thumb(L.rc_docs_sb, doc_cnt, kDocCardH, st->scroll_docs, L.rc_docs_list);
                if (dth.bottom > dth.top) fill_r(dth, (st->hover_sb == 3 || st->drag_sb_pane == 3) ? st->theme.sb_hover : st->theme.sb_thumb);

                // In-depth Detail Header + Insert / Copy buttons
                fill_r(L.rc_docs_detail_hdr, st->theme.subtab_bg);
                fill_r(RECT{ L.rc_docs_detail_hdr.left, L.rc_docs_detail_hdr.top, L.rc_docs_detail_hdr.right, L.rc_docs_detail_hdr.top + 1 }, st->theme.group_border);
                fill_r(RECT{ L.rc_docs_detail_hdr.left, L.rc_docs_detail_hdr.bottom - 1, L.rc_docs_detail_hdr.right, L.rc_docs_detail_hdr.bottom }, st->theme.group_border);
                fill_r(RECT{ L.rc_docs_detail_hdr.left, L.rc_docs_detail_hdr.top + 1, L.rc_docs_detail_hdr.left + 3, L.rc_docs_detail_hdr.bottom - 1 }, docs[sel_d].accent);
                SelectObject(mem, st->font_bold);
                SetTextColor(mem, st->theme.text);
                RECT ddh{ L.rc_docs_detail_hdr.left + 9, L.rc_docs_detail_hdr.top, L.rc_docs_insert.left - 6, L.rc_docs_detail_hdr.bottom };
                DrawTextW(mem, docs[sel_d].title, -1, &ddh, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                draw_btn(L.rc_docs_insert, L"+ Insert", true, st->hover_btn == 13, 0, true);
                draw_btn(L.rc_docs_copy,   L"Copy",     false, st->hover_btn == 14, 0, true);

                // Detail box backdrop behind the scrollable read-only EDIT viewer
                fill_r(L.rc_docs_detail_box, st->theme.list_bg);
            }

            // ---- Compact Plain-English Help Footer (or Live Script Syntax Diagnostics Strip!) ----
            fill_r(L.rc_tip, st->theme.subtab_bg);
            fill_r(RECT{ L.rc_tip.left, L.rc_tip.top, L.rc_tip.right, L.rc_tip.top + 1 }, st->theme.group_border);
            if (st->script_mode) {
                int err_cnt = 0, warn_cnt = 0;
                const actions_dsl::ScriptDiagnostic* active_diag = nullptr;
                for (const auto& d : st->script_diags) {
                    if (d.is_error) ++err_cnt; else ++warn_cnt;
                    if (d.line_index == st->caret_line && !active_diag) active_diag = &d;
                }
                if (!active_diag && !st->script_diags.empty()) active_diag = &st->script_diags.front();

                const COLORREF bar_col = (err_cnt > 0) ? RGB(0xE8, 0x4D, 0x58)
                                       : (warn_cnt > 0) ? st->theme.caveat : RGB(0x4E, 0xB8, 0x7A);
                fill_r(RECT{ L.rc_tip.left, L.rc_tip.top + 1, L.rc_tip.left + 4, L.rc_tip.bottom }, bar_col);

                SelectObject(mem, st->font_bold);
                SetTextColor(mem, bar_col);
                wchar_t hdr_d[128]{};
                if (err_cnt == 0 && warn_cnt == 0) {
                    std::swprintf(hdr_d, 128, L"\x2713 Script Syntax Valid  \x2014  0 errors, 0 warnings");
                } else {
                    std::swprintf(hdr_d, 128, L"Syntax Check: %d %s, %d %s  (click here to jump to issue)",
                                  err_cnt, err_cnt == 1 ? L"error" : L"errors",
                                  warn_cnt, warn_cnt == 1 ? L"warning" : L"warnings");
                }
                RECT t1{ L.rc_tip.left + 12, L.rc_tip.top + 7, L.rc_tip.right - 10, L.rc_tip.top + 25 };
                DrawTextW(mem, hdr_d, -1, &t1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                SelectObject(mem, st->font_small);
                SetTextColor(mem, active_diag ? st->theme.text : st->theme.muted);
                std::wstring line2 = active_diag
                    ? (L"Line " + std::to_wstring(active_diag->line_index + 1) +
                       (active_diag->is_error ? L" [Error]: " : L" [Warning]: ") + active_diag->message)
                    : L"Ready to Run or Save. Use 2-space indentation inside if / elif / else / for_each_layer / for_each_frame / undo_group. Click any Docs card on the right to insert syntax.";
                RECT t2{ L.rc_tip.left + 12, L.rc_tip.top + 27, L.rc_tip.right - 10, L.rc_tip.bottom - 5 };
                DrawTextW(mem, line2.c_str(), -1, &t2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            } else {
                const actions_dsl::ConditionCriterionDef* tip_crit = nullptr;
                const BlockMetaInfo* tip_meta = nullptr;
                if (st->pal_criteria_tab && st->hover_palette >= 0 && st->hover_palette < kCritRowCount &&
                    !crit_rows[st->hover_palette].is_header && crit_rows[st->hover_palette].crit_idx >= 0 &&
                    crit_rows[st->hover_palette].crit_idx < kCritDefCount) {
                    tip_crit = &kCritDefs[crit_rows[st->hover_palette].crit_idx];
                } else if (!st->pal_criteria_tab && st->hover_palette >= 0 && st->hover_palette < kPalRowCount &&
                           !pal_rows[st->hover_palette].is_header) {
                    tip_meta = &get_block_meta(pal_rows[st->hover_palette].kind);
                } else if (st->hover_canvas >= 0 && st->sel_action >= 0 &&
                           st->hover_canvas < static_cast<int>(st->acts[st->sel_action].blocks.size())) {
                    tip_meta = &get_block_meta(st->acts[st->sel_action].blocks[st->hover_canvas].kind);
                } else if (st->sel_block >= 0 && st->sel_action >= 0 &&
                           st->sel_block < static_cast<int>(st->acts[st->sel_action].blocks.size())) {
                    tip_meta = &get_block_meta(st->acts[st->sel_action].blocks[st->sel_block].kind);
                }
                if (tip_crit) {
                    fill_r(RECT{ L.rc_tip.left, L.rc_tip.top + 1, L.rc_tip.left + 4, L.rc_tip.bottom }, tip_crit->accent);
                    SelectObject(mem, st->font_bold);
                    SetTextColor(mem, st->theme.text);
                    std::wstring line1 = std::wstring(tip_crit->label) + L" (" + tip_crit->category + L") \x2014 " + tip_crit->hint;
                    RECT t1{ L.rc_tip.left + 12, L.rc_tip.top + 8, L.rc_tip.right - 10, L.rc_tip.top + 26 };
                    DrawTextW(mem, line1.c_str(), -1, &t1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, st->theme.caveat);
                    std::wstring line2 = std::wstring(L"Drag onto any If/AND/OR/XOR card to set its condition, or drag between rows to insert a new If  \x2022  Subject: ") + tip_crit->subject;
                    RECT t2{ L.rc_tip.left + 12, L.rc_tip.top + 28, L.rc_tip.right - 10, L.rc_tip.bottom - 6 };
                    DrawTextW(mem, line2.c_str(), -1, &t2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                } else if (tip_meta) {
                    fill_r(RECT{ L.rc_tip.left, L.rc_tip.top + 1, L.rc_tip.left + 4, L.rc_tip.bottom }, tip_meta->accent_rgb);
                    SelectObject(mem, st->font_bold);
                    SetTextColor(mem, st->theme.text);
                    std::wstring line1 = std::wstring(tip_meta->label) + L" (" + tip_meta->category + L") \x2014 " + tip_meta->plain_desc;
                    RECT t1{ L.rc_tip.left + 12, L.rc_tip.top + 8, L.rc_tip.right - 10, L.rc_tip.top + 26 };
                    DrawTextW(mem, line1.c_str(), -1, &t1, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, st->theme.caveat);
                    RECT t2{ L.rc_tip.left + 12, L.rc_tip.top + 28, L.rc_tip.right - 10, L.rc_tip.bottom - 6 };
                    DrawTextW(mem, tip_meta->example, -1, &t2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                } else {
                    SelectObject(mem, st->font_small);
                    SetTextColor(mem, st->theme.muted);
                    RECT t0{ L.rc_tip.left + 12, L.rc_tip.top + 10, L.rc_tip.right - 10, L.rc_tip.bottom - 8 };
                    DrawTextW(mem, L"Tip: Drag any block onto an If/Loop card (or drag right/left) to nest or un-nest. Double-click palette blocks or press Ctrl+Z to undo.", -1, &t0, DT_LEFT | DT_VCENTER | DT_WORDBREAK);
                }
            }

            // Floating drag ghost pill while reordering an action in MY ACTIONS
            if (st->drag_act && st->drag_act_moved &&
                st->drag_act_src >= 0 && st->drag_act_src < static_cast<int>(st->acts.size())) {
                std::wstring glbl = L"\x2195 " + st->acts[st->drag_act_src].name;
                RECT gr{ st->drag_cur_x + 10, st->drag_cur_y - 12, st->drag_cur_x + 210, st->drag_cur_y + 12 };
                fill_r(gr, st->theme.header_bg);
                frame_r(gr, st->theme.accent_bdr);
                fill_r(RECT{ gr.left, gr.top, gr.left + 4, gr.bottom }, st->theme.accent_bdr);
                SelectObject(mem, st->font_bold);
                SetTextColor(mem, st->theme.text);
                RECT gtr{ gr.left + 9, gr.top, gr.right - 6, gr.bottom };
                DrawTextW(mem, glbl.c_str(), -1, &gtr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            // Floating drag ghost pill while dragging a block or IF criterion
            if (st->dragging && st->drag_moved) {
                std::wstring glbl = L"Move Step";
                COLORREF gcol = st->theme.accent;
                if (st->drag_from_crit && st->drag_src_idx >= 0 && st->drag_src_idx < kCritDefCount) {
                    const auto& cd = kCritDefs[st->drag_src_idx];
                    glbl = (st->drop_onto_cond >= 0) ? (std::wstring(L"\x21B3 Set: ") + cd.label) : (std::wstring(L"If: ") + cd.label);
                    gcol = cd.accent;
                } else if (st->drag_from_pal && st->drag_src_idx >= 0 && st->drag_src_idx < kActionBlockKindCount) {
                    const auto& gm = get_block_meta(static_cast<ActionBlockKind>(st->drag_src_idx));
                    glbl = gm.label;
                    gcol = gm.accent_rgb;
                } else if (!st->drag_from_pal && !st->drag_from_crit && st->sel_action >= 0 && st->sel_action < static_cast<int>(st->acts.size()) &&
                           st->drag_src_idx >= 0 && st->drag_src_idx < static_cast<int>(st->acts[st->sel_action].blocks.size())) {
                    const auto& blks = st->acts[st->sel_action].blocks;
                    const auto& gm   = get_block_meta(blks[st->drag_src_idx].kind);
                    glbl = gm.label;
                    gcol = gm.accent_rgb;
                    const size_t sub_end = actions_dsl::find_subtree_end(blks, static_cast<size_t>(st->drag_src_idx));
                    if (sub_end > static_cast<size_t>(st->drag_src_idx) + 1) {
                        glbl += L" (+" + std::to_wstring(sub_end - static_cast<size_t>(st->drag_src_idx) - 1) + L" nested)";
                    }
                }
                if (st->drop_into_container >= 0) {
                    glbl = L"\x21B3 " + glbl;
                }
                const int gx = std::clamp(st->drag_cur_x + 10, 4, std::max(4, L.cw - 204));
                const int gy = std::clamp(st->drag_cur_y - 12, 4, std::max(4, L.ch - 28));
                RECT gr{ gx, gy, gx + 200, gy + 24 };
                fill_r(gr, st->theme.header_bg);
                frame_r(gr, gcol);
                fill_r(RECT{ gr.left, gr.top, gr.left + 4, gr.bottom }, gcol);
                SelectObject(mem, st->font_bold);
                SetTextColor(mem, st->theme.text);
                RECT gtr{ gr.left + 9, gr.top, gr.right - 6, gr.bottom };
                DrawTextW(mem, glbl.c_str(), -1, &gtr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            if (mem != hdc) {
                BitBlt(hdc, 0, 0, L.cw, L.ch, mem, 0, 0, SRCCOPY);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================================
// Dedicated Native CSP Dockable "My Actions" Launcher Palette (v3.7.16)
//   - Clean action list ONLY (no toggle checkboxes, no delete buttons)
//   - Drag & drop to reorder (saves immediately + live-syncs Visual Block Studio)
//   - Double-click any action to run it immediately
//   - Dedicated "Open Editor" button at top opens Visual Block Studio
// ============================================================================
inline HWND ExpandedAutoActionsEngine::create_my_actions_child(HWND parent_hwnd, void* ctx) {
    auto* self = reinterpret_cast<ExpandedAutoActionsEngine*>(ctx);
    if (!self || !parent_hwnd) return nullptr;

    static bool reg = false;
    static wchar_t kCls[64]{};
    if (!reg) {
        std::swprintf(kCls, 64, L"CSPTurboMyActionsChild_%p",
                      reinterpret_cast<const void*>(&ExpandedAutoActionsEngine::my_actions_wnd_proc));
        WNDCLASSEXW wc{};
        wc.cbSize        = sizeof(wc);
        wc.style         = CS_DBLCLKS;
        wc.lpfnWndProc   = &ExpandedAutoActionsEngine::my_actions_wnd_proc;
        wc.hInstance     = GetModuleHandleW(nullptr);
        wc.hCursor       = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.lpszClassName = kCls;
        RegisterClassExW(&wc);
        reg = true;
    }

    auto* st = new MyActionsUiState();
    st->engine = self;
    st->theme  = query_csp_theme(self->exe_base_);
    st->acts   = self->get_actions();

    HWND h = CreateWindowExW(
        0, kCls, L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, 260, 440,
        parent_hwnd, nullptr, GetModuleHandleW(nullptr), st
    );
    if (h) {
        self->my_actions_hwnd_.store(h, std::memory_order_release);
    } else {
        delete st;
    }
    return h;
}

inline void ExpandedAutoActionsEngine::on_my_actions_show_sync(HWND child_hwnd, void* /*ctx*/) {
    if (!child_hwnd || !IsWindow(child_hwnd)) return;
    PostMessageW(child_hwnd, WM_APP + 0x73, 0, 0);
}

inline void ExpandedAutoActionsEngine::open_my_actions_window(HWND owner_hwnd) {
    configure_palette_host(exe_base_);
    my_actions_host_.show_or_focus(owner_hwnd);
}

inline LRESULT CALLBACK ExpandedAutoActionsEngine::my_actions_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) noexcept {
    try {
        return my_actions_wnd_proc_impl(hwnd, msg, wp, lp);
    } catch (...) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

inline LRESULT ExpandedAutoActionsEngine::my_actions_wnd_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    static constexpr int      kTopH        = 34;
    static constexpr int      kSubHdrH     = 24;
    static constexpr int      kRowH        = 26;
    static constexpr int      kSbW         = 10;
    static constexpr UINT_PTR kTimerFlash  = 10;

    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs ? cs->lpCreateParams : nullptr));
        return cs != nullptr;
    }
    auto* st = reinterpret_cast<MyActionsUiState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!st) return DefWindowProcW(hwnd, msg, wp, lp);

    struct MyLayout {
        int  cw = 260, ch = 440;
        RECT rc_top{};
        RECT rc_open_ed{};
        RECT rc_subhdr{};
        RECT rc_list{};
        RECT rc_sb{};
    };

    auto calc_layout = [&]() -> MyLayout {
        MyLayout L{};
        RECT cr{};
        GetClientRect(hwnd, &cr);
        L.cw = std::max(140, static_cast<int>(cr.right - cr.left));
        L.ch = std::max(120, static_cast<int>(cr.bottom - cr.top));
        L.rc_top     = { 0, 0, L.cw, kTopH };
        const int tby = (kTopH - 24) / 2;
        L.rc_open_ed = { 8, tby, L.cw - 8, tby + 24 };
        L.rc_subhdr  = { 0, kTopH, L.cw, kTopH + kSubHdrH };
        L.rc_list    = { 0, kTopH + kSubHdrH, L.cw, L.ch };
        L.rc_sb      = { L.cw - kSbW, kTopH + kSubHdrH, L.cw, L.ch };
        return L;
    };

    auto clamp_sc = [&](const MyLayout& L) {
        const int vh = std::max(1, static_cast<int>(L.rc_list.bottom - L.rc_list.top));
        const int th = static_cast<int>(st->acts.size()) * kRowH;
        st->scroll_y = std::clamp(st->scroll_y, 0, std::max(0, th - vh));
    };

    auto sb_thumb = [&](const MyLayout& L) -> RECT {
        const int vh = std::max(1, static_cast<int>(L.rc_list.bottom - L.rc_list.top));
        const int th = static_cast<int>(st->acts.size()) * kRowH;
        if (th <= vh) return RECT{ 0, 0, 0, 0 };
        const int trk = std::max(1, static_cast<int>(L.rc_sb.bottom - L.rc_sb.top));
        const int h   = std::max(26, (trk * vh) / th);
        const int max_sc = std::max(1, th - vh);
        const int ty  = static_cast<int>(L.rc_sb.top) + ((trk - h) * std::clamp(st->scroll_y, 0, max_sc)) / max_sc;
        return RECT{ L.rc_sb.left + 2, ty + 2, L.rc_sb.right - 2, ty + h - 2 };
    };

    // Hold Space to Scroll: Space + drag pans the list; the press never selects, reorders or runs an action.
    if (PanelSpacePan::wants(hwnd, msg)) {
        const MyLayout L = calc_layout();
        PanRegion reg{};
        reg.viewport = { L.rc_list.left, L.rc_list.top, L.rc_sb.left, L.rc_list.bottom };
        reg.pos_y    = &st->scroll_y;
        reg.max_y    = std::max(0, static_cast<int>(st->acts.size()) * kRowH
                                   - std::max(1, static_cast<int>(L.rc_list.bottom - L.rc_list.top)));
        PanHost host{};
        host.regions    = &reg;
        host.count      = 1;
        host.suppressed = st->drag_act || st->drag_sb;
        LRESULT psp_res = 0;
        if (PanelSpacePan::pre_wndproc(hwnd, msg, wp, lp, host, psp_res)) return psp_res;
    }

    switch (msg) {
        case WM_CREATE:
            st->font_ui    = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_bold  = CreateFontW(-12, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            st->font_badge = CreateFontW(-10, 0, 0, 0, FW_BOLD,     FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_NCPAINT:
            return 0;
        case WM_NCCALCSIZE:
            return 0;
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_SETCURSOR: {
            const bool over_interactive =
                (st->hover_btn != -1 || st->hover_idx != -1 || st->hover_sb != 0 ||
                 st->drag_sb || st->drag_act);
            LRESULT cur_res = 0;
            if (handle_csp_hosted_setcursor(hwnd, wp, lp, cur_res, over_interactive ? csp_hand_cursor() : csp_arrow_cursor())) {
                return cur_res;
            }
            break;
        }
        case WM_APP + 0x73: {
            if (st->engine) {
                const CspThemePalette nt = query_csp_theme(st->engine->exe_base_);
                if (nt.signature != st->theme.signature) st->theme = nt;
                st->acts = st->engine->get_actions();
                if (st->sel_idx >= static_cast<int>(st->acts.size())) {
                    st->sel_idx = static_cast<int>(st->acts.size()) - 1;
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_TIMER: {
            if (wp == kTimerFlash) {
                KillTimer(hwnd, kTimerFlash);
                st->flash_idx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            break;
        }
        case WM_SIZE: {
            const int w = LOWORD(lp), h = HIWORD(lp);
            if (w > 0 && h > 0 && (w != st->last_wm_w || h != st->last_wm_h)) {
                st->last_wm_w = w;
                st->last_wm_h = h;
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            }
            return 0;
        }
        case WM_CAPTURECHANGED: {
            if (reinterpret_cast<HWND>(lp) != hwnd) {
                const bool was_active = (st->drag_sb || st->drag_act);
                st->drag_sb    = false;
                st->drag_act   = false;
                st->drag_moved = false;
                st->drag_src   = -1;
                st->drag_drop  = -1;
                if (was_active) InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_DESTROY: {
            KillTimer(hwnd, kTimerFlash);
            if (st->engine) st->engine->my_actions_hwnd_.store(nullptr, std::memory_order_release);
            destroy_my_actions_bb(st);
            if (st->font_ui)    DeleteObject(st->font_ui);
            if (st->font_bold)  DeleteObject(st->font_bold);
            if (st->font_badge) DeleteObject(st->font_badge);
            delete st;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const MyLayout L = calc_layout();
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            st->scroll_y -= (delta / 120) * (kRowH * 2);
            clamp_sc(L);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSEMOVE: {
            const MyLayout L = calc_layout();
            const int mx = GET_X_LPARAM(lp);
            const int my = GET_Y_LPARAM(lp);
            POINT pt{ mx, my };

            if (st->drag_sb) {
                const int vh = std::max(1, static_cast<int>(L.rc_list.bottom - L.rc_list.top));
                const int th = static_cast<int>(st->acts.size()) * kRowH;
                const int trk = std::max(1, static_cast<int>(L.rc_sb.bottom - L.rc_sb.top));
                const int th_h = std::max(26, (trk * vh) / std::max(1, th));
                const int denom = std::max(1, trk - th_h);
                const int ny = std::clamp<int>(my - static_cast<int>(L.rc_sb.top) - st->drag_sb_off, 0, denom);
                const int max_sc = std::max(0, th - vh);
                st->scroll_y = (ny * max_sc) / denom;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            if (st->drag_act) {
                st->drag_cur_x = mx;
                st->drag_cur_y = my;
                if (!st->drag_moved && (std::abs(mx - st->drag_start_x) > 4 || std::abs(my - st->drag_start_y) > 4)) {
                    st->drag_moved = true;
                }
                if (st->drag_moved) {
                    const int rel = my - static_cast<int>(L.rc_list.top) + st->scroll_y + (kRowH / 2);
                    st->drag_drop = std::clamp(rel / kRowH, 0, static_cast<int>(st->acts.size()));
                    if (my < L.rc_list.top + 14)    st->scroll_y = std::max(0, st->scroll_y - 12);
                    if (my > L.rc_list.bottom - 14) st->scroll_y += 12;
                    clamp_sc(L);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            int nhb = PtInRect(&L.rc_open_ed, pt) ? 0 : -1;
            int nhsb = (nhb == -1 && PtInRect(&L.rc_sb, pt)) ? 1 : 0;
            int nhi = -1;
            if (nhb == -1 && !nhsb && PtInRect(&L.rc_list, pt)) {
                const int idx = (my - static_cast<int>(L.rc_list.top) + st->scroll_y) / kRowH;
                if (idx >= 0 && idx < static_cast<int>(st->acts.size())) nhi = idx;
            }
            if (nhb != st->hover_btn || nhsb != st->hover_sb || nhi != st->hover_idx) {
                st->hover_btn = nhb;
                st->hover_sb  = nhsb;
                st->hover_idx = nhi;
                TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
                sync_hosted_hover_cursor(hwnd, nhb != -1 || nhsb != 0 || nhi != -1);
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            notify_csp_cursor_changed();
            if (st->hover_btn != -1 || st->hover_sb != 0 || st->hover_idx != -1) {
                st->hover_btn = -1;
                st->hover_sb  = 0;
                st->hover_idx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const MyLayout L = calc_layout();
            const int mx = GET_X_LPARAM(lp);
            const int my = GET_Y_LPARAM(lp);
            POINT pt{ mx, my };
            if (PtInRect(&L.rc_list, pt) && mx < L.rc_sb.left && st->engine) {
                const int idx = (my - static_cast<int>(L.rc_list.top) + st->scroll_y) / kRowH;
                if (idx >= 0 && idx < static_cast<int>(st->acts.size())) {
                    st->sel_idx   = idx;
                    st->flash_idx = idx;
                    SetTimer(hwnd, kTimerFlash, 220, nullptr);
                    RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                    st->engine->run_action_by_index(static_cast<size_t>(idx), true, false);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const MyLayout L = calc_layout();
            const int mx = GET_X_LPARAM(lp);
            const int my = GET_Y_LPARAM(lp);
            POINT pt{ mx, my };

            if (PtInRect(&L.rc_open_ed, pt) && st->engine) {
                st->engine->open_visual_studio(GetAncestor(hwnd, GA_ROOT));
                return 0;
            }
            if (PtInRect(&L.rc_sb, pt)) {
                const RECT th = sb_thumb(L);
                if (th.bottom > th.top) {
                    st->drag_sb     = true;
                    st->drag_sb_off = PtInRect(&th, pt) ? (my - static_cast<int>(th.top))
                                                        : (static_cast<int>(th.bottom - th.top) / 2);
                    SetCapture(hwnd);
                    return 0;
                }
            }
            if (PtInRect(&L.rc_list, pt) && mx < L.rc_sb.left) {
                const int idx = (my - static_cast<int>(L.rc_list.top) + st->scroll_y) / kRowH;
                if (idx >= 0 && idx < static_cast<int>(st->acts.size())) {
                    st->sel_idx      = idx;
                    st->drag_act     = (st->acts.size() > 1);
                    st->drag_moved   = false;
                    st->drag_src     = idx;
                    st->drag_drop    = idx;
                    st->drag_start_x = mx;
                    st->drag_start_y = my;
                    st->drag_cur_x   = mx;
                    st->drag_cur_y   = my;
                    if (st->drag_act) SetCapture(hwnd);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (st->drag_sb) {
                st->drag_sb = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            if (st->drag_act) {
                const bool moved = st->drag_moved;
                const int  src   = st->drag_src;
                const int  drop  = st->drag_drop;
                st->drag_act   = false;
                st->drag_moved = false;
                st->drag_src   = -1;
                st->drag_drop  = -1;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (moved && src >= 0 && src < static_cast<int>(st->acts.size()) &&
                    drop >= 0 && drop <= static_cast<int>(st->acts.size()) &&
                    drop != src && drop != src + 1) {
                    ExpandedAutoAction item = std::move(st->acts[static_cast<size_t>(src)]);
                    st->acts.erase(st->acts.begin() + src);
                    const int ins = (drop > src) ? (drop - 1) : drop;
                    st->acts.insert(st->acts.begin() + ins, std::move(item));
                    st->sel_idx = ins;
                    if (st->engine) st->engine->set_actions_and_save(st->acts, hwnd);
                }
                RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
                return 0;
            }
            return 0;
        }
        case WM_PAINT: {
            if (st->engine) {
                st->engine->my_actions_host_.clear_pending_resize_paint();
                const CspThemePalette nt = query_csp_theme(st->engine->exe_base_);
                if (nt.signature != st->theme.signature) st->theme = nt;
            }
            const MyLayout L = calc_layout();
            clamp_sc(L);

            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            ensure_my_actions_bb(hdc, st, L.cw, L.ch);
            HDC mem = st->bb_dc ? st->bb_dc : hdc;

            HBRUSH dc_br = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
            auto fill_r = [&](const RECT& r, COLORREF col) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                SetDCBrushColor(mem, col);
                FillRect(mem, &r, dc_br);
            };
            auto frame_r = [&](const RECT& r, COLORREF col) {
                if (r.right <= r.left || r.bottom <= r.top) return;
                SetDCBrushColor(mem, col);
                FrameRect(mem, &r, dc_br);
            };

            SetBkMode(mem, TRANSPARENT);
            fill_r(RECT{ 0, 0, L.cw, L.ch }, st->theme.bg);

            // Top Toolbar matching Visual Block Studio & Time-Travel History design (34px header_bg + neutral CSP button)
            fill_r(L.rc_top, st->theme.header_bg);
            fill_r(RECT{ 0, kTopH - 1, L.cw, kTopH }, st->theme.group_border);
            fill_r(L.rc_open_ed, (st->hover_btn == 0) ? st->theme.ctrl_hover : st->theme.ctrl_fill);
            frame_r(L.rc_open_ed, (st->hover_btn == 0) ? st->theme.accent_bdr : st->theme.ctrl_border);
            SelectObject(mem, st->font_ui);
            SetTextColor(mem, st->theme.text);
            DrawTextW(mem, L"Open Editor", -1, const_cast<RECT*>(&L.rc_open_ed),
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            // Section Sub-Header matching Visual Block Studio MY ACTIONS sidebar (24px subtab_bg)
            fill_r(L.rc_subhdr, st->theme.subtab_bg);
            fill_r(RECT{ 0, L.rc_subhdr.bottom - 1, L.cw, L.rc_subhdr.bottom }, st->theme.group_border);
            SelectObject(mem, st->font_badge);
            SetTextColor(mem, st->theme.muted);
            RECT sh_tr{ 10, L.rc_subhdr.top, L.cw - 8, L.rc_subhdr.bottom - 1 };
            DrawTextW(mem, L"MY ACTIONS", -1, &sh_tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            // Clean action list ONLY (drag to reorder, double-click to run; zero toggles or delete buttons!)
            fill_r(L.rc_list, st->theme.list_bg);
            const int sv = SaveDC(mem);
            IntersectClipRect(mem, L.rc_list.left, L.rc_list.top, L.rc_sb.left, L.rc_list.bottom);
            if (st->acts.empty()) {
                SelectObject(mem, st->font_ui);
                SetTextColor(mem, st->theme.muted);
                RECT er{ 12, L.rc_list.top + 16, L.rc_sb.left - 12, L.rc_list.top + 60 };
                DrawTextW(mem, L"No actions yet.\nClick Open Editor to create one.", -1, &er,
                          DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
            }
            for (int i = 0; i < static_cast<int>(st->acts.size()); ++i) {
                const int y = static_cast<int>(L.rc_list.top) + i * kRowH - st->scroll_y;
                if (y + kRowH < L.rc_list.top || y > L.rc_list.bottom) continue;
                RECT rr{ 0, y, L.rc_sb.left, y + kRowH };
                const bool fl  = (i == st->flash_idx);
                const bool sel = (i == st->sel_idx);
                const bool hov = (i == st->hover_idx && !st->drag_moved);
                const bool src = (st->drag_act && st->drag_moved && i == st->drag_src);
                fill_r(rr, fl  ? st->theme.accent
                         : src ? st->theme.bg
                         : sel ? st->theme.list_sel
                         : hov ? st->theme.ctrl_hover
                         : ((i & 1) ? st->theme.list_alt : st->theme.list_bg));
                fill_r(RECT{ 0, y + kRowH - 1, L.rc_sb.left, y + kRowH }, st->theme.subtab_bg);
                if ((sel || fl) && !src) {
                    fill_r(RECT{ 0, y, 3, y + kRowH - 1 }, st->theme.accent_bdr);
                }
                SelectObject(mem, (sel || fl) ? st->font_bold : st->font_ui);
                SetTextColor(mem, src ? st->theme.muted
                                : (sel || fl) ? st->theme.accent_text : st->theme.text);
                RECT tr{ 10, y, L.rc_sb.left - 8, y + kRowH };
                DrawTextW(mem, st->acts[static_cast<size_t>(i)].name.c_str(), -1, &tr,
                          DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
            if (st->drag_act && st->drag_moved &&
                st->drag_drop >= 0 && st->drag_drop <= static_cast<int>(st->acts.size())) {
                const int iy = static_cast<int>(L.rc_list.top) + st->drag_drop * kRowH - st->scroll_y;
                if (iy >= L.rc_list.top - 2 && iy <= L.rc_list.bottom + 2) {
                    fill_r(RECT{ 4, iy - 1, L.rc_sb.left - 4, iy + 2 }, st->theme.accent_bdr);
                    fill_r(RECT{ 2, iy - 3, 7, iy + 4 }, st->theme.accent_bdr);
                }
            }
            RestoreDC(mem, sv);

            // Scrollbar
            fill_r(L.rc_sb, st->theme.sb_track);
            const RECT th = sb_thumb(L);
            if (th.bottom > th.top) {
                fill_r(th, (st->hover_sb || st->drag_sb) ? st->theme.sb_hover : st->theme.sb_thumb);
            }

            // Floating drag ghost pill while reordering
            if (st->drag_act && st->drag_moved &&
                st->drag_src >= 0 && st->drag_src < static_cast<int>(st->acts.size())) {
                const int gw = std::clamp(L.cw - 24, 120, 210);
                const int gx = std::clamp(st->drag_cur_x + 8, 4, std::max(4, L.cw - gw - 4));
                const int gy = std::clamp(st->drag_cur_y - 12, kTopH + kSubHdrH + 2, std::max(kTopH + kSubHdrH + 2, L.ch - 28));
                RECT gr{ gx, gy, gx + gw, gy + 24 };
                fill_r(gr, st->theme.header_bg);
                frame_r(gr, st->theme.accent_bdr);
                fill_r(RECT{ gr.left, gr.top, gr.left + 4, gr.bottom }, st->theme.accent_bdr);
                SelectObject(mem, st->font_bold);
                SetTextColor(mem, st->theme.text);
                std::wstring glbl = L"\x2195 " + st->acts[static_cast<size_t>(st->drag_src)].name;
                RECT gtr{ gr.left + 9, gr.top, gr.right - 6, gr.bottom };
                DrawTextW(mem, glbl.c_str(), -1, &gtr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }

            if (mem != hdc) {
                BitBlt(hdc, 0, 0, L.cw, L.ch, mem, 0, 0, SRCCOPY);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace csp_turbo
