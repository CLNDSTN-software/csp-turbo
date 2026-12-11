# Expanded Auto-Actions (Unified with Auto-Tool Triggers) — Finalized Design Spec

Finalized across owner Finish submissions on `2026-12-07T21:35:24Z`, `2026-12-08T06:17:13Z`, and `2026-12-08T06:36:12Z`.
Target: CSP-Turbo `v3.6.0` on Clip Studio Paint `5.2.1.0`. Starts in **Window -> CSP Turbo -> Experimental**.

---

## 1. Core UX Philosophy (Beginner-First, Zero Code Required)
- **CSP-Style Record -> Auto-Build Blocks:**
  - Click **Record**, perform normal actions in Clip Studio Paint (new layer, blend mode, opacity, tool switch, menu commands, CSP auto-actions, or CSP-Turbo custom tools), and CSP-Turbo captures each step in order and constructs editable natural-language blocks automatically.
  - **Smart Cleanup while Recording:**
    - Merges repeated slider drags/tweaks (e.g. Opacity `100% -> 70% -> 45%` becomes one `Change Opacity to 45%` block).
    - Ignores camera pan/zoom/rotate, and automatically pops the last recorded block if the user presses `Ctrl+Z` while recording.
    - **Smart Trigger Suggestion:** if a recording starts by clicking a layer then picking a tool, offers 1-click conversion into an `When I select a layer` trigger rule.
    - **Pause / Resume & Insert At Cursor:** pause recording mid-flow or insert newly recorded steps between existing blocks.
- **Natural-Language Nested C-Blocks (Zero Code Syntax in Visual Mode + Optional Script View):**
  - Visually reads top-to-bottom like structured code using plain English sentences with zero braces/operators in Visual Mode.
  - **Colored Left Bracket Rail + Slim Closing Foot:** header sits **above** its nested steps, a continuous colored left rail spans all child steps, and a thin closing lip (`end if`, `next layer`, `next cel`, `end undo group`) marks the end.
  - **Wrap in If (Above & Nested):** clicking `Wrap in If` on any recorded step (or multi-selected steps) inserts an `If ...` C-block **above** it and nests the step(s) inside it.
  - **1-Click `+ Otherwise` / `+ Otherwise If`** branches on any `If` bracket, plus **Collapse / Expand** on nested groups.
  - **Multi-Rule Conditions:** plain-English `Match ALL / ANY` rule rows + optional `fx` toggle per rule for math, naming formulas, or regex.
  - **Pinned Plain-English Help Bar:** hovering any block in the palette or canvas explains *what it does* and shows a *1-line example* in plain words.
  - **Two-Way Script View:** toggleable text DSL view synced with the exact same AST.

---

## 2. Layer Name Search & Matching
- **Match Modes:**
  - `contains`, `does not contain`, `equals`, `is not`, `starts with`, `ends with`
  - `matches any of` (comma-separated list, e.g. `"Line, Ink, Pen"`)
  - `matches wildcard` (`*` and `?`, e.g. `"Cel_*_Shadow"`)
  - `matches regex` (under Advanced)
  - Optional **Parent Folder Name** matching (`Layer`, `Parent Folder`, or `Layer or Parent Folder`)
  - **Ignore Case & Extra Spaces** by default, with a 1-click `Aa` exact-case toggle.
- **Pick Strategy for `Find & Select Layer`:**
  - **Closest to Current Layer** (with topmost/bottommost options) + per-block **If Missing** fallback (`Skip`, `Stop`, or `Create it`).

---

## 3. Custom CSP-Turbo Function Blocks (5 Confirmed)
1. **Redo Recovery:** Bookmark current undo branch, restore most recent lost redo branch, or open Redo Branch picker (`redo_recovery_turbo.hpp`).
2. **Running File History Checkpoint:** Save a named crash-proof `.clip` recovery snapshot before risky batch edits (`running_file_history.hpp`).
3. **Fast AVX2 Empty & Pixel Bounds Check:** Instant `layer has no drawn pixels` / `has drawn pixels` / pixel bounds check (`csp_smart_fill.hpp` / AVX2 scanner).
4. **Temporary Timeline Loop Points:** Set non-destructive temporary playback loop (e.g. N frames around playhead or current cel range) or clear it (`timeline_temp_loop.hpp`).
5. **Fast Paste Folder / Smart Fill Helpers:** Invoke CSP-Turbo's accelerated folder paste or smart fill routines inside an action (`paste_folder_turbo.hpp` / `csp_smart_fill.hpp`).
*(Explicitly excluded per owner preference: toggling CSP-Turbo performance settings mid-action.)*

---

## 4. Triggers, Placement, Safety & Compatibility
- **Studio Placement:** Slim docked panel (`Window -> CSP Turbo -> Experimental`) with 1-click Play buttons, Record button, per-action ON/OFF toggles, and **Edit in Studio...** button launching a spacious, resizable floating Visual Block Studio window.
- **Replacing Auto-Tool Switch (`When I select a layer`):**
  - Respects manual tool overrides until the next layer click (`keep_until_next_layer`).
  - **Auto-Imports** existing `csp_turbo.ini` Auto-Tool Switch rules into a starter `On Layer Selected` action automatically.
- **Safety & Feedback:**
  - **Single `Ctrl+Z` Undo by Default** (auto-wraps action runs unless disabled).
  - **Dry-Run / Preview Mode** listing every layer/cel/property that would be modified without altering the canvas.
  - **Stop & Highlight Failing Block** with plain-English reason (plus per-action *Skip & Continue* option).
  - **Subtle Corner Toast** for Recording step count and Auto-Trigger switches (non-focus-stealing, toggleable).
  - **Live Existing CSP Auto-Action Picker** to call native CSP Auto-Actions inside loops and conditions.
  - **Loop Safety Guard** (configurable step cap, default `10,000`) + instant `ESC` cancel + execution trace log at `csp_turbo_actions.log`.
  - **Storage:** Portable INI/action files in `<data_dir>\actions\` + hot reload.
