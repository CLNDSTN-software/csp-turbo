# CSP-Turbo Actions+ Script Syntax & Reference Guide

Actions+ scripts and Visual Blocks are **100% interchangeable** inside the Actions+ Studio (`Window -> CSP Turbo -> Actions+ Studio`). Every visual block serializes cleanly to script lines, and every script parses back into visual blocks.

---

## 1. Quick Start & Syntax Rules

- **One command per line.** Blank lines and lines beginning with `#` are ignored.
- **2-space indentation** defines nested bodies for container commands (`if`, `elif`, `else`, `for_each_layer`, `for_each_frame`, `repeat`, `while`, `undo_group`).
- **Double quotes `"..."`** wrap any text argument containing spaces.
- **`$variable` interpolation** expands variables anywhere inside strings or expressions (e.g. `"$layer.name"`, `$frame`, `$my_var`).
- **Case-insensitive by default.** Append `exact_case=1` to any `if`, `elif`, `while`, or `find_layer` line for strict case-sensitive matching.
- **Safety:** Press **ESC** anytime to abort a running action. Execution is capped at 10,000 steps per run and 500 iterations per `while` / `for_each_frame` loop.
- **Native Shortcuts:** Bind any Turbo+ Action to a CSP keyboard shortcut via **File → Shortcut Settings → Auto actions → Turbo+ Actions**.
- **Renaming Actions:** Click **Ren** in `MY ACTIONS`, double-click an action name, or press **F2** — the updated name syncs immediately to Shortcut Settings.

---

## 2. Built-in Context Variables

Refreshed live from CSP's active document at the start of every action, after `find_layer`, and on every iteration of `for_each_layer`:

| Variable | Description | Example Values |
|---|---|---|
| `layer.name` | Current layer's exact name | `"Shadow Fill"`, `"Lineart"` |
| `layer.parent_name` | Immediate parent folder name (`""` if top-level) | `"Character_A"`, `""` |
| `layer.kind` | Layer type | `Raster`, `Vector`, `Folder`, `3D`, `Text`, `Paper` |
| `layer.color_tag` | Layer palette color tag | `None`, `Red`, `Orange`, `Yellow`, `Green`, `Blue`, `Purple`, `Pink` |
| `layer.opacity` | Opacity percentage (`0`..`100`) | `100`, `65` |
| `layer.blend` | Blend mode name | `Normal`, `Multiply`, `Screen`, `Overlay`, ... |
| `layer.is_visible` | Visibility state | `"true"`, `"false"` |
| `layer.is_locked` | Layer lock state | `"true"`, `"false"` |
| `layer.is_clipped` | Clip to Layer Below state | `"true"`, `"false"` |
| `layer.is_empty` | Updated by `turbo_avx2_empty` | `"true"`, `"false"` |
| `layer.has_pixels` | Inverse of `layer.is_empty` | `"true"`, `"false"` |
| `frame` | Current frame inside `for_each_frame` | `1`, `24` |

> Write variable names **without `$`** as the `<subject>` of `if` / `elif` / `while` (`if layer.name contains "Shadow"`), and **with `$`** inside strings or expressions (`log "On $layer.name"`).

---

## 3. Match Operators & Arithmetic Expressions

### Text Operators
- `contains` — substring match (`if layer.name contains "Shadow"`)
- `not_contains` — negated substring match
- `equals` / `not_equals` — full-string match
- `starts_with` / `ends_with` — prefix / suffix match
- `any_of` — comma-separated list (`if layer.name any_of "Line, Ink, Pen"`)
- `wildcard` — glob pattern with `*` (any characters) and `?` (single character) (`if layer.name wildcard "Shot*_BG?"`)
- `regex` — full ECMAScript regular expression (`if layer.name regex "^Cel_[0-9]+$"`)

### Boolean & Numeric Operators
- `is_true` / `is_false` — checks `"true"`/`"1"`/`"yes"` vs `"false"`/`"0"`/`"no"`/`""`
- `>`, `<`, `>=`, `<=` — numeric comparisons (`if layer.opacity > "50"`)

### Arithmetic & String Functions in `set` & Expressions
Supports `+`, `-`, `*`, `/`, `%` with numbers and `$variables`, plus built-in functions `lower(s)`, `upper(s)`, `trim(s)`, `len(s)`, `pad(s, width)`, `replace(s, from, to)`, `regex_replace(s, rx, to)`, and **`shift_cel_name(name, delta[, min])`** (alias `cel_shift`):
```text
set next_op = $layer.opacity - 15
set i = $i + 1
set next_cel = shift_cel_name($layer.name, 1)    # "1a" -> "2a", "3b" -> "4b", "01a" -> "02a"
set prev_cel = shift_cel_name($layer.name, -1, 1) # clamps at min=1
```

---

## 4. Control Flow

### `if`, `elif`, `else`
```text
if layer.name any_of "Line, Ink, Clean"
  select_subtool "LO Pen"
elif layer.name contains "Shadow"
  select_subtool "LO Pen Fill"
elif layer.name starts_with "SH_" exact_case=1
  layer_op blend = "Multiply"
else
  select_subtool "G-Pen"
```
*Gotcha:* `elif` and `else` must be at the **exact same indentation level** as their matching `if`.

### `for_each_layer <scope> [kind]`
- **`<scope>`:** `selected` (all currently selected layers / cels, including multi-select), `folder` (siblings in parent folder), `subtree` (folder + nested children), `document` (whole active document).
- **`[kind]`:** optional filter (`Raster`, `Vector`, `Folder`, `3D`, `Text`, `Paper`).

```text
undo_group "Normalize Shadows"
  for_each_layer document Raster
    if layer.name contains "Shadow"
      layer_op blend = "Multiply"
      layer_op opacity = "60"
```

### `for_each_frame <start> <end>`
```text
for_each_frame 1 24
  timeline jump $frame
  log "Processed frame $frame"
```

### `repeat <N>` & `while <subject> <op> "<value>"`
```text
set i = 1
repeat 5
  log "Pass #$i"
  set i = $i + 1
```

```text
set step = 0
while step < "10"
  timeline next
  set step = $step + 1
```

### `undo_group "<Label>"`
```text
undo_group "Prep Shadow Layer"
  find_layer equals "Shadow Fill" "document|closest|skip"
  layer_op blend = "Multiply"
  layer_op opacity = "65"
  layer_op clip = "true"
```

---

## 5. Layer Search & CSP Actions

### `find_layer <op> "<query>" "<scope|pick|missing>" [exact_case=1]`
Searches CSP's live active document, selects the matched layer via native `PWCanvasModel::SetCurrentLayer` (syncing Layer Palette highlight, Canvas, and Timeline), and updates all `$layer.*` variables.

- **`<scope>`:** `document` (recommended), `folder`, `subtree`
- **`<pick>`:** `closest` (nearest to current layer), `first` (topmost), `last` (bottommost)
- **`<missing>`:** `skip` (continue remaining steps), `stop` (abort and notify)

```text
find_layer equals "Shadow Fill" "document|closest|skip"
select_subtool "LO Pen Fill"
```

### `select_subtool "<Tool Name>" [uuid=<32-hex>]`
Switches CSP's active sub-tool by name or exact recorded UUID.
```text
select_subtool "LO Pen Fill"
```

### `layer_op <property> = "<value>"`
Supported properties:
- `blend`: `Normal`, `Multiply`, `Screen`, `Overlay`, `Darken`, `Lighten`, `Color Dodge`, `Glow Dodge`, `Add`, `Add (Glow)`, `Color Burn`, `Linear Burn`, `Soft Light`, `Hard Light`, `Difference`, `Hue`, `Saturation`, `Color`, `Luminosity`, `Through`
- `opacity`: `0`..`100` (supports math/vars)
- `visible`: `"true"` / `"false"`
- `lock_layer`: `"true"` / `"false"`
- `lock_alpha`: `"true"` / `"false"`
- `clip`: `"true"` / `"false"`
- `color_tag`: `None`, `Red`, `Orange`, `Yellow`, `Green`, `Blue`, `Purple`, `Pink`
- `rename`: new layer name (supports expressions, e.g. `layer_op rename = "shift_cel_name($layer.name, 1)"`)

### `shift_cel_names <+N|-N> [selected|anim_folder|folder] [min=0|1|none]`
Atomically increments or decrements selected animation cel names (or all cels in the active Animation Folder) in **one single Ctrl+Z Undo step**, updating both the Layer Palette and all Timeline cel links simultaneously with zero collisions and zero duplicate-cel popups. Preserves in-between guide frame conventions (`1a -> 2a`, `1b -> 2b`, `3a -> 4a`, `1a1 -> 2a1`, `1.5 -> 2.5`, `01a -> 02a`, `A_3a -> A_4a`, `1a-1 -> 2a-1`) and automatically targets the enclosing cel folder even if a sublayer inside it (like `Black` or `Shadow Fill`) is selected.
```text
shift_cel_names +1 selected
shift_cel_names -1 selected
shift_cel_names -1 selected min=1
shift_cel_names +1 anim_folder
```

### `csp_cmd "<Menu>"` & `csp_action "<Set>" "<Action>"`
```text
csp_cmd "New Raster Layer"
csp_action "Default" "Flatten and Export"
```

### `timeline <jump N | next | prev | play>`
```text
timeline jump 1
```

---

## 6. CSP-Turbo Integrations

- **`turbo_checkpoint "<Label>"`** — Immediately saves a named crash-proof Time-Travel History snapshot.
- **`turbo_redo <restore_latest | open_picker | bookmark> "<arg>"`** — Restores an archived redo branch or opens the Redo Recovery picker.
- **`turbo_avx2_empty [var]`** — Fast AVX2 pixel scan; updates `layer.is_empty`, `layer.has_pixels`, and optional `[var]`.
- **`turbo_temp_loop <around_playhead | cel_range | clear> "<radius>"`** — Controls Temporary Timeline Loop Points.
- **`turbo_fast_op <paste_folder | smart_fill> ""`** — Runs accelerated Paste Folder or Smart Fill.

---

## 7. Variables, Sub-Actions & Debugging

- **`set <var> = <expr>`** — Assigns a string or calculated number.
- **`prompt <var> "<Question>" "<Default>"`** — Shows a dark CSP-themed input modal.
- **`call_action "<Name>"`** — Calls another Turbo+ Action by name (max depth 16).
- **`log "<Message>"`** — Appends a timestamped line with `$var` expansion to `csp_turbo_actions.log`.

---

## 8. Complete Real-World Recipes

### Recipe 1: Instant Hotkey Jump to Shadow Fill + Fill Pen
```text
find_layer equals "Shadow Fill" "document|closest|skip"
select_subtool "LO Pen Fill"
```

### Recipe 2: Smart Auto-Tool Switcher (`Trigger: On Layer Selected`)
```text
if layer.name any_of "Line, Ink, LO"
  select_subtool "LO Pen"
elif layer.name contains "Shadow"
  select_subtool "LO Pen Fill"
elif layer.name wildcard "*Sketch*, *Rough*"
  select_subtool "Pencil"
else
  select_subtool "G-Pen"
```

### Recipe 3: Flag Empty Raster Layers in Current Folder
```text
turbo_checkpoint "Before Empty Check"
for_each_layer folder Raster
  turbo_avx2_empty is_empty
  if is_empty is_true ""
    layer_op color_tag = "Red"
    log "Empty layer: $layer.name"
```

### Recipe 4: Interactive Shadow Pass Setup
```text
prompt sh_op "Shadow opacity (0-100)?" "60"
undo_group "Shadow Pass Setup"
  for_each_layer document Raster
    if layer.name contains "Shadow"
      layer_op blend = "Multiply"
      layer_op opacity = "$sh_op"
      layer_op clip = "true"
```
