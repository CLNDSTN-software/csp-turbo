# Actions+ script reference

Actions+ is the visual block editor and scripting engine built into CSP-Turbo. Open the editor from **Window -> Actions+ Studio** and the compact run panel from **Window -> My Actions+**.

Every action stores a flat list of indented blocks (`ActionBlock`). **Visual Blocks** mode and **Script View** mode edit the same block list with lossless two-way conversion. Saving an action writes it to `%LOCALAPPDATA%\CSP-Turbo\actions\expanded_actions.ini` (or `<data_dir>\actions\expanded_actions.ini` in portable layouts).

Every command, state key, operator, trigger, and limit on this page matches `cpp/csp_turbo/src/expanded_auto_actions.hpp`.

---

## Syntax and layout

### Lines, indentation, and comments

- One command sits on one line. Blank lines and lines whose first non-space character is `#` are comments and are ignored by the parser.
- Two spaces equal one indentation level. One tab character also counts as two spaces (one indentation level).
- Indentation depth is clamped to `0` through `6`.
- Container blocks (`if`, `elif`, `else`, `for_each_layer`, `for_each_frame`, `repeat`, `while`, `undo_group`) own all following lines whose indentation is strictly greater than the container's own indentation.
- When **Script View** parses a script, `auto_detect_block_nesting` snaps mis-indented `else`, `elif`, or boolean combiners back to their enclosing header, and auto-indents flat statements directly below an empty container. Explicit indentation is preserved as written.

### Strings and case sensitivity

- Wrap arguments that contain spaces in straight double quotes (`"`). Unclosed quotes produce a validator error.
- String matchers (`contains`, `not_contains`, `equals`, `not_equals`, `starts_with`, `ends_with`, `any_of`, `wildcard`, `regex`) ignore letter case and collapse repeated whitespace by default.
- Append `exact_case=1` to the end of an `if`, `elif`, `while`, boolean combiner, or `find_layer` line to require exact case and whitespace matching.

```text
if layer.name equals "Lineart" exact_case=1
  select_subtool "G-pen"
```

### Variables and persistent globals

- Define local variables with `set`, `get_state`, or `prompt`. Read them with `$name` or `${name}` inside strings, or by bare name in expressions and condition subjects.
- Built-in CSP state keys (such as `layer.name`, `tool.brush_size`, or `timeline.frame`) can be read with or without a leading `$`.
- Variable lookups are case-insensitive when an exact-case key is not found.
- Any variable whose name starts with `global.` (for example `global.saved_size` or `global.toggle_mode`) persists in memory across action runs for the lifetime of the Clip Studio Paint session. Local variables reset on every run.

### Action recording and native shortcuts

- **Record** captures live Clip Studio Paint menu commands, sub-tool switches, tool settings, layer selections, layer property changes, how a light table layer is shown (color mode, colors, opacity), color changes, timeline edits, and view toggle changes directly into blocks. Auto actions you play from Clip Studio Paint's palette and your own Actions+ actions are recorded as one step each.
- One command is one step: a layer it selects, a frame it moves to, or a setting it changes is not recorded a second time.
- Consecutive edits to the same property (such as dragging an opacity slider) and consecutive sub-tool switches while picking a brush are coalesced into a single step. Pressing `Ctrl+Z` while recording removes the step that made the undone change, and `Ctrl+Y` puts it back. Undoing something that is not a step, such as a brush stroke, removes nothing.
- Not recorded: brush strokes, zooming and rotating the view, showing or hiding palettes, the values you choose in a dialog (except the light table colors), which light table layer you select, and changes to a layer that is not the selected one (such as its eye icon).
- `csp_turbo_actions.log` lists every recorded step (`[REC]`) and why something was left out (`[REC_SKIP]`).
- Actions+ registers each action into Clip Studio Paint's native **File -> Shortcut Settings...** dialog under its menu category, so you can bind any action to a native Clip Studio Paint shortcut key or stylus button.

---

## Triggers and key-state lifecycle

Each action selects one trigger (`ActionTriggerKind`) in Actions+ Studio.

| Trigger label in Actions+ Studio | Enum name | When it fires |
| --- | --- | --- |
| When I press Play or shortcut | `ManualHotkey` | When you click Play, run from **My Actions+**, or press the assigned Clip Studio Paint shortcut. |
| When I select a layer | `OnLayerSelected` | Whenever the active layer changes in the Layer palette or Timeline. |
| When animation cel changes | `OnCelChange` | Whenever the active animation cel changes. |
| When a document opens | `OnDocumentOpen` | When a canvas document finishes opening. |
| Before saving / exporting | `BeforeSave` | Before Clip Studio Paint writes a document to disk. |
| When a key is pressed (Key Down) | `OnKeyDown` | On initial physical key press (`WM_KEYDOWN`, `WM_SYSKEYDOWN`, `WM_XBUTTONDOWN`). OS key-repeat is excluded. |
| When a key is held (Key Hold) | `OnKeyHold` | Once a key has been held continuously for at least `250 ms`. |
| When a key is released (Key Up) | `OnKeyUp` | When a key is released (`WM_KEYUP`, `WM_SYSKEYUP`, `WM_XBUTTONUP`). |
| When a key is double-tapped | `OnKeyDoubleTap` | When the same key is pressed again within `350 ms` of the previous press (`key.tap_count >= 2`). |
| On any key state (Down / Hold / Up / Double-Tap) | `OnKeyEvent` | On every state transition (`down`, `hold`, `up`, `double_tap`, and OS `repeat`). |

Key triggers do not fire while keyboard focus sits inside a Win32 text input box, and they do not re-enter while another action is already running.

### Timing thresholds

| Constant | Value | Meaning |
| --- | --- | --- |
| `kKeyHoldMs` | `250 ms` | Minimum hold time before `key.state` enters `hold` and `key.is_held` becomes `true`. Releasing before `250 ms` sets `key.was_tap = true`. |
| `kKeyLongHoldMs` | `650 ms` | Threshold for the `long_hold` alias in `key.state` conditions. |
| `kKeyDoubleTapMs` | `350 ms` | Maximum gap between consecutive presses to increment `key.tap_count` (capped at `10`) and emit `double_tap`. |

### Native Clip Studio Paint shortcut lifecycle

If an action uses the `ManualHotkey` trigger, is bound in Clip Studio Paint's **File -> Shortcut Settings...**, and contains a condition that reads `key.state`, `key.is_held`, `key.was_tap`, `key.hold_ms`, `key.tap_count`, or `key.is_repeat`, Actions+ automatically attaches the full key-state lifecycle to that shortcut key:

1. Pressing the shortcut runs the action with `key.state = "down"` (and also emits `double_tap` when `key.tap_count >= 2`).
2. Holding the shortcut past `250 ms` runs the action with `key.state = "hold"` (and again at `650 ms` if the script checks `long_hold` or `key.hold_ms`).
3. OS key-repeat events while holding the key are suppressed automatically unless the action explicitly tests for `repeat` or `key.is_repeat`.
4. Releasing the shortcut runs the action with `key.state = "up"`, setting `key.was_tap = "true"` if released in under `250 ms` or `key.is_held = "true"` if held `250 ms` or longer.

```text
# Bind in File -> Shortcut Settings... with trigger "When I press Play or shortcut"
if key.state equals "down"
  select_subtool "Soft Eraser"
elif key.state equals "long_hold"
  set_state tool.brush_size = 80
elif key.state equals "hold_release"
  restore_prev_tool 1 ignore_modifiers
```

### Supported key names

`key.name`, `key.combo`, `key.is_down`, and `key.held_keys` recognize these key names (case-insensitive on input; left and right modifier keys normalize to `Ctrl`, `Shift`, and `Alt`):

| Category | Canonical names | Accepted input aliases |
| --- | --- | --- |
| Letters and digits | `A` through `Z`, `0` through `9` | Same |
| Function keys | `F1` through `F24` | Same |
| Numpad | `Num0` through `Num9`, `Num+`, `Num-`, `Num*`, `Num/` | Same |
| Navigation and edit | `Space`, `Tab`, `Enter`, `Esc`, `Backspace`, `Delete`, `Insert`, `Home`, `End`, `PageUp`, `PageDown`, `Left`, `Right`, `Up`, `Down` | `spacebar`, `return`, `escape`, `bs`, `back`, `del`, `ins`, `pgup`, `pgdn`, `arrowleft`, `arrowright`, `arrowup`, `arrowdown` |
| Modifiers and locks | `Ctrl`, `Shift`, `Alt`, `CapsLock` | `control`, `menu`, `caps` |
| Punctuation | `[`, `]`, `-`, `=`, `,`, `.`, `/`, `;`, `'`, `\`, `` ` `` | `~` (maps to `` ` ``) |
| Mouse buttons | `MouseLeft`, `MouseRight`, `MouseMiddle`, `Mouse4`, `Mouse5` | `lmb`, `rmb`, `mmb`, `xbutton1`, `xbutton2` |
| Raw virtual-key code | `VK_XX` (two-digit hex, `0x01` through `0xFE`) | Same |

Combos join modifiers in fixed order: `Ctrl+Shift+Alt+<Key>` (for example `Ctrl+E`, `Shift+Space`).

---

## Live state keys and variables

Every key below is populated automatically before execution, refreshed after commands that mutate Clip Studio Paint state, and readable on demand with `get_state`. Keys marked **Read/Write** can be changed with `set_state`.

For any boolean Read/Write key, `set_state` accepts `true`, `on`, `1`, `yes` to enable, `false`, `off`, `0`, `no` to disable, or `toggle`, `invert`, `flip` to invert the live value. `color.slot` also supports `toggle` (swaps between `Main` and `Sub`).

### Layer properties

| Key | Access | Values and notes |
| --- | --- | --- |
| `layer.name` | Read/Write | Active layer name. Writing renames the active layer through Clip Studio Paint's native undoable rename call. |
| `layer.parent_name` | Read-only | Immediate parent folder name (empty at document root). |
| `layer.name_or_parent` | Read-only (condition subject) | Special condition subject. Positive operators match if either `layer.name` or `layer.parent_name` matches. Negative operators (`not_contains`, `not_equals`, `!=`) require both to not match. |
| `layer.kind` | Read-only | `Raster`, `Vector`, `3D`, `Text`, `Folder`, `Anim Folder`, `Frame Border`, `2D Camera`, `Correction`, `Gradient`, `Paper`, `Solid Fill`, or `Other`. |
| `layer.blend` | Read/Write | `Normal`, `Darken`, `Multiply`, `Color Burn`, `Linear Burn`, `Subtract`, `Lighten`, `Screen`, `Color Dodge`, `Glow Dodge`, `Add`, `Add (Glow)`, `Overlay`, `Soft Light`, `Hard Light`, `Difference`, `Hue`, `Saturation`, `Color`, `Brightness` (alias `Luminosity`), `Through` (folders only; falls back to `Normal` on non-folders), `Divide`. |
| `layer.opacity` | Read/Write | Integer percentage `0` through `100`. |
| `layer.color_tag` | Read/Write | Read values: `No Tag`, `Red`, `Orange`, `Yellow`, `Green`, `Blue`, `Purple`, `Custom Color`. Write values: `none` (`no tag`, `off`, `clear`), `red`, `orange`, `yellow`, `green`, `blue`, `purple`, `pink`, or any `#RRGGBB` hex color. |
| `layer.expr_color` | Read/Write | `Color` (`0`), `Gray` (`grey`, `1`), or `Monochrome` (`mono`, `2`). |
| `layer.uuid` | Read-only | 32-character hexadecimal UUID of the active layer. |

### Layer states and toggles

| Key | Access | Values and notes |
| --- | --- | --- |
| `layer.visible` | Read/Write | `true` or `false` (eye visibility toggle). |
| `layer.locked` | Read/Write | `true` or `false` (Lock Layer). |
| `layer.lock_alpha` | Read/Write | `true` or `false` (Lock Transparent Pixels). |
| `layer.clipped` | Read/Write | `true` or `false` (Clip to Layer Below). |
| `layer.reference` | Read/Write | `true` or `false` (Set as Reference Layer). |
| `layer.draft` | Read/Write | `true` or `false` (Set as Draft Layer). |
| `layer.layer_color` | Read/Write | `true` or `false` (Layer Color Effect). |
| `layer.has_mask` | Read-only | `true` if a layer mask is attached. |
| `layer.mask_enabled` | Read/Write | `true` or `false` (Enable Mask). |
| `layer.mask_linked` | Read/Write | `true` or `false` (Link Mask to Layer). |
| `layer.show_mask_area` | Read/Write | `true` or `false` (Show Mask Area overlay). |
| `layer.editing_mask` | Read/Write | `true` when the mask thumbnail is selected for editing, `false` for layer pixels. |
| `layer.is_empty` | Read-only | `true` if AVX2 tile scan finds zero drawn pixels on the active layer. |
| `layer.has_pixels` | Read-only | Opposite of `layer.is_empty`. |
| `layer.is_folder` | Read-only | `true` if the active layer is a folder or animation folder. |
| `layer.in_anim_folder` | Read-only | `true` if the active layer is inside an animation folder. |

### Light table (Animation cels palette)

These keys belong to the layer that is selected on the light table. They are empty, and `set_state` fails with a reason, when no light table layer is selected. Only `lighttable.overall_opacity` works without one.

| Key | Access | Values and notes |
| --- | --- | --- |
| `lighttable.color_mode` | Read/Write | `Color` (`0`), `Half color` (`half`, `1`), or `Monochrome` (`mono`, `2`), as in the palette's color menu. |
| `lighttable.color` | Read/Write | Layer color as `#RRGGBB` (**Change layer color** in the palette's menu). As in Clip Studio Paint, setting it on a layer shown in `Color` also turns the layer color on. |
| `lighttable.sub_color` | Read/Write | Sub color as `#RRGGBB` (**Change sub color** in the palette's menu). |
| `lighttable.opacity` | Read/Write | Opacity of the selected light table layer, `0` through `100`. |
| `lighttable.overall_opacity` | Read/Write | Opacity of the whole light table, `0` through `100`. |

When several light table layers are selected, `set_state` changes all of them. Each change is one Clip Studio Paint undo step.

### Selected tool

| Key | Access | Values and notes |
| --- | --- | --- |
| `tool.name` | Read/Write | Active sub-tool name. Writing switches to that sub-tool by name. |
| `tool.uuid` | Read/Write | 32-character hex UUID of the active sub-tool. Writing switches to that sub-tool by UUID. |
| `tool.prev_name` | Read-only | Name of the previous non-modifier sub-tool recorded in tool history. |
| `tool.prev_uuid` | Read-only | 32-character hex UUID of the previous non-modifier sub-tool. |
| `tool.group` | Read-only | Sub-tool group name containing the active sub-tool. |
| `tool.category` | Read-only | Top-level tool category (such as `Pen`, `Eraser`, `Fill`, `Brush`). |

### Tool settings and arbitrary properties

Writing any tool setting calls Clip Studio Paint's native `PWToolManager::SetParameter` and refreshes the brush preview automatically.

| Key | Access | Property ID | Values and notes |
| --- | --- | --- | --- |
| `tool.brush_size` | Read/Write | `0x03E8` | Number clamped to `0.01` through `5000.0` (preserves active length unit). |
| `tool.opacity` | Read/Write | `0x000A` | Integer `0` through `100`. |
| `tool.anti_alias` | Read/Write | `0x0014` | `None` (`0`, `off`), `Weak` (`1`, `low`), `Medium` (`2`, `middle`, `mid`), `Strong` (`3`, `high`). |
| `tool.blend` | Read/Write | `0x001E` | Same blend mode names as `layer.blend`. |
| `tool.stabilization` | Read/Write | `0x0028` | Integer `0` through `100`. |
| `tool.density` | Read/Write | `0x03FC` | Integer `0` through `100` (Brush Density). |
| `tool.hardness` | Read/Write | `0x0406` | Integer `0` through `100`. |
| `tool.color_mixing` | Read/Write | `0x043E` | Boolean (`true` / `false`). |
| `tool.post_correction` | Read/Write | `0x047E` | Boolean. |
| `tool.vector_eraser` | Read/Write | `0x04BC` | Boolean. |
| `tool.erase_all_layers` | Read/Write | `0x04C4` | Boolean. |
| `tool.enable_snap` | Read/Write | `0x04CE` | Boolean (Able to snap). |
| `tool.do_not_exceed_ref` | Read/Write | `0x04E2` | Boolean (Do not exceed line of reference layer). |
| `tool.dual_brush` | Read/Write | `0x0776` | Boolean. |
| `tool.refer_multiple` | Read/Write | `0x1388` | Boolean (Refer multiple layers on Fill or Auto Select). |
| `tool.fill_vector_center` | Read/Write | `0x139C` | Boolean (Fill up to vector path). |
| `tool.close_gap` | Read/Write | `0x13EC` | Boolean. |
| `tool.area_scaling` | Read/Write | `0x13F6` | Boolean. |
| `tool.tolerance` | Read/Write | `0x1400` | Number (Color margin / Tolerance). |
| `tool.fill_anti_alias` | Read/Write | `0x140A` | Boolean (Fill anti-aliasing). |
| `tool.prop.<id>` | Read/Write | `<id>` | Reads or writes any numeric Clip Studio Paint tool property ID (decimal or `0x` hex, such as `tool.prop.0x046B` for particle size). The ID is used exactly as written: up to v1.0.6 this table listed wrong IDs for eight settings (opacity was `0x0406`, which is hardness), so check scripts that use them. Automatically detects the holder type (`Int32`, `Uint32`, `Double`, `SLength`, or `RgbColor` as `#RRGGBB`). The pen dynamics of a setting (the button beside brush size, density, opacity and so on) have an ID of their own, one higher in most cases, such as `tool.prop.0x03FD` for brush density. |

### Drawing color

| Key | Access | Values and notes |
| --- | --- | --- |
| `color.slot` | Read/Write | `Main` (`primary`, `0`), `Sub` (`secondary`, `1`), or `Transparent` (`clear`, `-1`). Supports `toggle` between `Main` and `Sub`. |
| `color.is_transparent` | Read/Write | `true` switches to transparent drawing color; `false` restores the previous Main or Sub slot. |
| `color.main_hex` | Read/Write | Active Main color in `#RRGGBB` format (for example `#1A2B3C`). |
| `color.sub_hex` | Read/Write | Active Sub color in `#RRGGBB` format. |

### Canvas and view

| Key | Access | Values and notes |
| --- | --- | --- |
| `canvas.has_selection` | Read-only | `true` if a selection marquee is active. |
| `view.zoom` | Read/Write | Viewport magnification percentage clamped to `1.0` through `12800.0` (`100` = 100%). |
| `view.rotation` | Read/Write | Viewport rotation angle in degrees. |
| `view.flip_h` | Read/Write | Boolean (View Flip Horizontal). |
| `view.flip_v` | Read/Write | Boolean (View Flip Vertical). |
| `view.grid` | Read/Write | Boolean (View Grid). |
| `view.ruler_bar` | Read/Write | Boolean (View Ruler Bar). |
| `view.snap_ruler` | Read/Write | Boolean (Snap to Ruler). |
| `view.snap_special_ruler` | Read/Write | Boolean (Snap to Special Ruler). |
| `view.snap_grid` | Read/Write | Boolean (Snap to Grid). |
| `view.snap_object` | Read/Write | Boolean (Snap to Object). |
| `view.snap_control_point` | Read/Write | Boolean (Snap to Control Point). |
| `view.snap_canvas` | Read/Write | Boolean (Snap to Canvas). |

### Timeline and animation

| Key | Access | Values and notes |
| --- | --- | --- |
| `timeline.frame` | Read/Write | Current 1-based playhead frame number. |
| `timeline.start_frame` | Read/Write | 1-based playback start frame. |
| `timeline.end_frame` | Read/Write | 1-based playback end frame. |
| `timeline.fps` | Read/Write | Timeline frame rate clamped to `1.0` through `240.0`. |
| `timeline.is_playing` | Read/Write | Boolean. Setting `true` or `false` dispatches Play/Stop only if the current state differs. |
| `timeline.loop_play` | Read/Write | Boolean (Timeline Loop Play). |
| `timeline.onion_skin` | Read/Write | Boolean (Enable Onion Skin). |
| `timeline.enabled` | Read/Write | Boolean (Enable Timeline on active canvas). |
| `timeline.visible` | Read/Write | Boolean (Timeline palette window open). |
| `timeline.temp_loop_active` | Read/Write | Boolean (CSP-Turbo Temporary Timeline Loop active; writing `true` sets an around-playhead loop of radius `4`, writing `false` clears it). |

### Key states

All `key.*` variables are read-only.

| Key | Values and notes |
| --- | --- |
| `key.state` | Event state: `down`, `hold`, `up`, `double_tap`, `repeat`, or `none`. In conditions, also matches aliases `tap` (`short_press`), `hold_release` (`held_up`), and `long_hold` (`hold_ms >= 650`). |
| `key.name` | Canonical name of the trigger key (for example `E`, `Space`, `F5`, `Mouse4`). |
| `key.combo` | Modifier plus key chord (for example `Ctrl+E`, `Shift+Space`). |
| `key.is_down` | Live physical key check in conditions (via `GetAsyncKeyState`). Supports single keys (`Space`), chords (`Ctrl+E`), and comma lists with `any_of` (`"Space, Alt, Ctrl+E"`). You can also test `key.is_down.<Key>` (for example `if key.is_down.Space is_true`). |
| `key.is_held` | `true` once the key has been held for at least `250 ms`. |
| `key.was_tap` | `true` on `up` when released in under `250 ms`. |
| `key.hold_ms` | Elapsed hold duration in milliseconds. |
| `key.tap_count` | Consecutive rapid tap count within `350 ms` (`1` through `10`). |
| `key.is_repeat` | `true` for OS auto-repeat events. |
| `key.ctrl` | Live check whether `Ctrl` is currently held (`true` or `false`). |
| `key.shift` | Live check whether `Shift` is currently held (`true` or `false`). |
| `key.alt` | Live check whether `Alt` is currently held (`true` or `false`). |
| `key.held_keys` | Comma-separated list of all keys currently held (for example `"Ctrl, E"`). |

---

## Conditions, operators, and boolean combiners

### Condition syntax

```text
if <subject> <operator> "<value>" [exact_case=1]
```

If you omit `<operator>` and `<value>`, the parser defaults to `is_true`. For `is_true` and `is_false`, the `<value>` argument is optional.

### Condition operators

| Operator | Aliases | Behavior |
| --- | --- | --- |
| `contains` | `~` | Substring match (false if pattern is empty). |
| `not_contains` | `!~` | Negated substring match (true if pattern is empty). |
| `equals` | `==`, `=` | Full string equality (case and repeated spaces normalized unless `exact_case=1`). |
| `not_equals` | `!=` | Negated equality. |
| `starts_with` | none | Prefix match. |
| `ends_with` | none | Suffix match. |
| `any_of` | `matches_any_of` | Comma-separated list (for example `"Line, Ink, Pen"`). True if the subject contains any non-empty token. For `key.state` and `key.is_down`, matches any listed state alias or key chord. |
| `wildcard` | `matches_wildcard` | Glob match supporting `*` (zero or more characters) and `?` (one character). |
| `regex` | `~=` | ECMAScript regular expression search (`std::regex_search`, case-insensitive unless `exact_case=1`). |
| `is_true` | empty operator | True when value is non-empty, not `"0"`, and not `"false"`. |
| `is_false` | none | True when value is empty, `"0"`, or `"false"`. |
| `>`, `>=`, `<`, `<=` | none | Numeric comparisons (both sides must parse as numbers). |

When the subject is `key.combo`, `key.name`, `key.held_keys`, or `key.is_down`, `+`, `-`, `*`, and `/` on the right-hand side are kept as literal key characters instead of being evaluated as arithmetic.

```text
# String, list, wildcard, regex, numeric, and live key checks
if layer.name any_of "Line, Ink, Pen"
  select_subtool "G-pen"
elif layer.name wildcard "Cut*_BG*"
  layer_op lock_layer = "true"
elif layer.name regex "^[0-9]+[a-z]?$"
and layer.opacity > "50"
  log "Matched cel $layer.name at $layer.opacity%"
elif key.is_down equals "Ctrl+Shift"
  set_state view.flip_h = toggle
```

### Special `key.state` aliases

When testing `key.state` with `equals`, `not_equals`, or `any_of`, these ergonomic aliases are evaluated in addition to exact state names:

| Alias | Equivalent condition |
| --- | --- |
| `tap`, `short_press` | `key.state == "up"` and `key.was_tap == "true"` (released under `250 ms`). |
| `hold_release`, `held_up` | `key.state == "up"` and `key.is_held == "true"` (held `250 ms` or longer, then released). |
| `long_hold` | `key.state` is `"hold"` or `"up"` and `key.hold_ms >= 650`. |

### Compound boolean combiners

Place one or more combiner lines immediately below an `if`, `elif`, or `while` line at the **same indentation level**. Combiners fold left to right (`acc = op(acc, cur)`) with no short-circuiting.

| Keyword | Alias | Truth rule (`acc` combined with `cur`) |
| --- | --- | --- |
| `and` | none | `acc && cur` |
| `or` | none | `acc || cur` |
| `xor` | none | `acc != cur` (exactly one true) |
| `and_not` | `not` | `acc && !cur` |
| `nand` | none | `!(acc && cur)` |
| `nor` | none | `!(acc || cur)` |

```text
if layer.kind equals "Raster"
and layer.locked is_false
and_not layer.name any_of "BG, Paper"
  layer_op opacity = "60"
```

---

## Expressions and built-in functions

Expressions are evaluated in `set`, `set_state`, `layer_op`, `repeat`, `for_each_frame`, `while`, `if`, `timeline`, `shift_cel_names`, `restore_prev_tool`, and `turbo_temp_loop`.

### Evaluation rules

- Quoted strings interpolate `$var` and `${var}` without splitting on math operators.
- Arithmetic operators `+`, `-`, `*`, `/`, and `%` follow standard precedence (`*`, `/`, `%` bind tighter than `+`, `-`, evaluated left to right).
- To distinguish binary subtraction from a hyphenated word or negative number, `-` is treated as subtraction only when preceded by whitespace (write `$a - 1`, not `$a-1`).
- If both sides of `+` parse as numbers, `+` adds them numerically. Otherwise `+` concatenates them as strings.
- Whole-number results format as integers (`12`); non-integers format with `%.4g`.

### Built-in functions

Function names are case-insensitive, and arguments can be nested expressions.

| Function | Arguments | Return value |
| --- | --- | --- |
| `lower(text)` | 1 | Lowercase copy of `text`. |
| `upper(text)` | 1 | Uppercase copy of `text`. |
| `trim(text)` | 1 | `text` with leading and trailing whitespace removed. |
| `len(text)` | 1 | Character count of `text`. |
| `replace(text, find, with)` | 3 | Replaces every literal occurrence of `find` in `text` with `with`. |
| `pad(text, width)` | 2 | Left-pads `text` with `'0'` up to `width` (`1` through `16`, default `2`). |
| `regex_replace(text, pattern, repl)` | 3 | Case-insensitive ECMAScript regex replacement. Returns `text` unchanged if `pattern` is invalid. |
| `shift_cel_name(name, delta [, min])` | 2 or 3 | Alias `cel_shift`. Shifts the primary cel number in `name` by integer `delta` while preserving in-between guide suffixes, zero padding, and prefixes. Optional `min` clamps the lowest allowed number (default `0`; pass `"none"` to allow negative numbers). |

#### `lower(text)`

Converts text to lowercase.

```text
set tag = lower($layer.name)
if tag equals "lineart"
  select_subtool "G-pen"
```

#### `upper(text)`

Converts text to uppercase.

```text
set upper_name = upper($layer.name)
layer_op rename = "$upper_name"
```

#### `trim(text)`

Removes leading and trailing spaces or tabs.

```text
prompt raw_name "New layer name?" "  Shadow  "
set clean_name = trim($raw_name)
layer_op rename = "$clean_name"
```

#### `len(text)`

Returns the character count of a string.

```text
set name_len = len($layer.name)
if name_len > "20"
  log "Long layer name ($name_len chars): $layer.name"
```

#### `replace(text, find, with)`

Replaces every literal occurrence of `find` with `with`.

```text
set cleaned = replace($layer.name, " copy", "")
layer_op rename = "$cleaned"
```

#### `pad(text, width)`

Left-pads `text` with `'0'` up to `width` (`1` through `16`, default `2`).

```text
for_each_frame 1 12
  set num = pad($frame, 3)
  log "Frame label: Cel_$num"
```

#### `regex_replace(text, pattern, repl)`

Performs a case-insensitive ECMAScript regex replacement (returns `text` unchanged if `pattern` is invalid).

```text
set renamed = regex_replace($layer.name, "^rough[_ ]*", "Clean_")
layer_op rename = "$renamed"
```

#### `shift_cel_name(name, delta [, min])`

Alias: `cel_shift(name, delta [, min])`. Shifts the primary cel number while preserving in-between guides (`1a` -> `2a`, `009a` -> `010a`, `Cut02_3a-1` -> `Cut02_4a-1`, `1.5` -> `3.5`; non-numbered names like `BG` stay unchanged).

```text
set next_cel = shift_cel_name($layer.name, 1, 1)
layer_op rename = "$next_cel"
```

---

## Command reference

Every one of the 33 Actions+ blocks is listed below with its exact Script View syntax, aliases, behavior, and a runnable Actions+ example.

### Control flow

#### `if`, `elif`, `else`

Syntax:

```text
if <subject> <op> "<value>" [exact_case=1]
  <steps>
elif <subject> <op> "<value>" [exact_case=1]
  <steps>
else
  <steps>
```

- `elseif` is accepted as an alias for `elif`.
- `elif` and `else` must sit at the same indentation level as their matching `if`.

Example:

```text
if layer.kind equals "Vector"
  select_subtool "G-pen"
elif layer.name contains "Shadow"
  select_subtool "Fill"
else
  select_subtool "Pencil"
```

#### `and`, `or`, `xor`, `and_not`, `nand`, `nor`

Syntax (placed directly below `if`, `elif`, or `while` at the same indentation level):

```text
if <subject> <op> "<value>"
and <subject> <op> "<value>"
and_not <subject> <op> "<value>"
  <steps>
```

- `not` is accepted as an alias for `and_not`.

Example:

```text
if layer.kind equals "Raster"
and layer.visible is_true
and_not layer.locked is_true
  layer_op opacity = "75"
```

#### `for_each_layer`

Syntax:

```text
for_each_layer [scope] [kind_filter]
  <steps>
```

Iterates over matching layers, selecting each layer in Clip Studio Paint and refreshing `layer.*` context variables before running the body. After the loop completes, Actions+ restores the originally selected layer.

- `scope` (default `folder`): `folder` (or `parent`, `current folder`) scans immediate children of the current folder; `subtree` scans recursively under the current layer or folder; `selected` scans multi-selected layers (honoring both Timeline cel multi-selection and Layer Palette multi-selection); `document` (or `whole document`) scans the entire layer tree (capped at `4096` nodes).
- `kind_filter` (optional): matches `layer.kind` case-insensitively (for example `Raster`, `Vector`, `Folder`).

Example:

```text
for_each_layer folder Raster
  if layer.name contains "Sketch"
    layer_op visible = "false"
```

#### `for_each_frame`

Syntax:

```text
for_each_frame <start_expr> <end_expr>
  <steps>
```

Loops integer variable `$frame` from `<start_expr>` through `<end_expr>` inclusive (defaults `1` to `24`). The span per loop is capped at `1000` frames (`end <= start + 1000`). Use `timeline jump $frame` inside the body to move the playhead.

Example:

```text
for_each_frame 1 6
  timeline jump $frame
  log "Visited frame $frame on layer $layer.name"
```

#### `repeat`

Syntax:

```text
repeat <count_expr>
  <steps>
```

Runs the body `<count_expr>` times (clamped to `0` through `2000`, default `3`), setting 1-based loop counter `$i` on each iteration.

Example:

```text
repeat 3
  csp_cmd "New Raster Layer"
  layer_op rename = "Pass_$i"
```

#### `while`

Syntax:

```text
while <subject> <op> "<value>" [exact_case=1]
  <steps>
```

Repeats the body while the condition (plus any attached boolean combiners) evaluates to true. Capped at `1000` iterations in live runs (`500` iterations in Dry-Run).

Example:

```text
set step = 1
while step <= "4"
  timeline next
  set step = $step + 1
```

#### `undo_group`

Syntax:

```text
undo_group "<label>"
  <steps>
```

Groups child steps logically and logs an `UNDO_GROUP` marker.

Example:

```text
undo_group "Prepare Lineart Layer"
  csp_cmd "New Vector Layer"
  layer_op rename = "Lineart"
  layer_op color_tag = "Blue"
```

### Variables, state, and sub-actions

#### `set`

Syntax:

```text
set <var_name> = <expr>
```

- Alias: `let`.
- Leading `$` on `<var_name>` is stripped automatically.
- Names starting with `global.` persist across runs for the current session.

Example:

```text
set next_opacity = $layer.opacity - 10
set global.last_layer = $layer.name
layer_op opacity = "$next_opacity"
```

#### `get_state`

Syntax:

```text
get_state <state_key> -> <var_name>
get_state <state_key> <var_name>
```

- Alias: `get`.
- Queries live Clip Studio Paint state for `<state_key>` (including any `tool.prop.<id>`), updates `<state_key>` in context, and stores the value in `<var_name>` (persisting if `<var_name>` starts with `global.`).

Example:

```text
get_state tool.brush_size -> global.saved_size
get_state color.main_hex -> global.saved_color
log "Saved brush $global.saved_size px ($global.saved_color)"
```

#### `set_state`

Syntax:

```text
set_state <state_key> = <expr>
```

Writes any Read/Write `layer.*`, `tool.*`, `tool.prop.<id>`, `color.*`, `timeline.*`, or `view.*` state key directly into Clip Studio Paint and refreshes context. Supports `toggle`, `invert`, and `flip` on all boolean keys and `color.slot`.

Pen dynamics are stored as `fx:1:` followed by a long hex text: which of pen pressure, tilt, velocity and random are on, their minimum values, and the curves. Record them or read them with `get_state` instead of writing them by hand, and keep the text whole. A text that is cut or changed is refused, and so are dynamics the current tool does not offer. While an object is selected with the Object tool they are refused too, because its own settings would change.

An action that sets pen dynamics or the light table never starts in the middle of a stroke: it starts, once, when the pen or mouse button is up.

Example:

```text
set_state tool.brush_size = 12
set_state color.main_hex = #1E2430
set_state view.flip_h = toggle
set_state timeline.onion_skin = true
```

#### `prompt`

Syntax:

```text
prompt <var_name> "<question>" "<default_value>"
```

Displays a theme-matched modal input dialog and stores the user's text in `<var_name>` (persisting if `global.`). When prompts are suppressed (such as automated background triggers), uses `<default_value>` directly.

Example:

```text
prompt cel_tag "Prefix for this layer?" "Shot01_"
layer_op rename = "${cel_tag}$layer.name"
```

#### `call_action`

Syntax:

```text
call_action "<action_name>"
```

Calls another Actions+ action by name (case-insensitive) sharing the current variable context. Skips disabled sub-actions without failing. Fails if the target name does not exist. Maximum recursion depth is `16` (`kMaxCallDepth`).

Example:

```text
set target_opacity = 40
call_action "Setup Shadow Layer"
```

#### `log`

Syntax:

```text
log "<message>"
```

Interpolates `$var` / `${var}` in `<message>` and writes a `NOTE` entry to the Actions+ Studio execution log.

Example:

```text
log "Active layer: $layer.name ($layer.kind, $layer.opacity%), tool: $tool.name"
```

### Layer search, tools, and Clip Studio Paint commands

#### `find_layer`

Syntax:

```text
find_layer <matcher> "<query>" "<scope>|<pick>|<missing>" [exact_case=1]
```

Searches layers by name and selects the best match in Clip Studio Paint, refreshing `layer.*` variables.

- `matcher`: `contains`, `equals`, `starts_with`, `ends_with`, `any_of`, `wildcard`, or `regex`.
- `scope` (default `folder`): `folder`, `subtree`, `selected`, or `document`. In `folder` mode, Actions+ searches with folder-hierarchy priority tiers: direct children of your current folder (tier 0) always win over subfolders of your folder (tier 1), which always win over your parent folder's direct children (tier 2) and outer ancestors.
- `pick` (default `closest`): tie-breaker within the winning folder tier. Accepts `closest`, `topmost` (`first`), or `bottommost` (`last`).
- `missing` (default `skip`): `skip` continues quietly if no layer matches; `stop` fails the step with an error.

Example:

```text
find_layer any_of "Line, Ink, Pen" "folder|closest|stop"
layer_op reference = "true"
```

#### `select_subtool`

Syntax:

```text
select_subtool "<subtool_name>" [uuid=<32_hex_uuid>]
```

Switches Clip Studio Paint's active sub-tool. If `uuid=` is provided, Actions+ tries the exact UUID first and falls back to name lookup. Interpolates `$var` in `<subtool_name>`.

Example:

```text
select_subtool "G-pen"
set_state tool.brush_size = 8
```

#### `restore_prev_tool`

Syntax:

```text
restore_prev_tool [steps_back] [ignore_modifiers | include_modifiers]
```

- Aliases: `restore_previous_tool`, `prev_tool`.
- `steps_back` (optional integer or `$var`, clamped to `1` through `32`, default `1`): how many entries back in tool history to restore.
- `ignore_modifiers` (default; aliases `ignore`, `no_modifiers`): skips temporary modifier-held tools such as Hand (`Space`) or Eyedropper (`Alt`).
- `include_modifiers` (alias `include`): includes temporary modifier tools in history.

Example:

```text
if key.state equals "down"
  select_subtool "Hard Eraser"
elif key.state equals "hold_release"
  restore_prev_tool 1 ignore_modifiers
```

#### `layer_op`

Syntax:

```text
layer_op <property> = "<expr>"
```

Updates a property on the active layer using Clip Studio Paint's official `PWCanvasModel` layer setters (creating proper undo steps, Layer palette sync, and canvas redraw).

| Property | Aliases | Accepted values |
| --- | --- | --- |
| `opacity` | none | `0` through `100` |
| `visible` | `visibility` | Boolean (`true`/`false`, `on`/`off`, `1`/`0`, `yes`/`no`) |
| `blend` | `blend_mode` | Any blend mode listed under `layer.blend` |
| `lock_layer` | `locked`, `lock` | Boolean |
| `lock_alpha` | `lock_transparent` | Boolean |
| `clip` | `clipped` | Boolean |
| `reference` | `refer` | Boolean |
| `draft` | none | Boolean |
| `layer_color` | `layer_color_effect` | Boolean |
| `color_tag` | `palette_color` | `none`/`clear`/`off`, `red`, `orange`, `yellow`, `green`, `blue`, `purple`, `pink`, or `#RRGGBB` |
| `rename` | `name` | Non-empty new layer name |
| `mask_enabled` | none | Boolean |
| `mask_linked` | none | Boolean |
| `show_mask_area` | none | Boolean |
| `editing_mask` | none | Boolean |
| `expr_color` | `expression_color` | `Color` (`0`), `Gray` (`grey`, `1`), `Monochrome` (`mono`, `2`) |

Example:

```text
layer_op blend = "Multiply"
layer_op opacity = "45"
layer_op clip = "true"
layer_op color_tag = "Purple"
```

#### `csp_cmd`

Syntax:

```text
csp_cmd "<menu_command_or_event_spec>"
```

Executes any Clip Studio Paint menu command on the UI thread using four resolution stages in order:

1. **Recorded bracket tag or namespace spec:** `"Display Title [evt_spec]"`, `"csp:<ascii_id>"`, `"pw:<ascii_id>"`, or `"<GUID>:<ascii_id>"`. Recorded steps always end in `[evt_spec]`, because several commands share a title. The block shows the title only.
2. **Built-in fast command table** (case-insensitive, picks dialog-free variants automatically):
   - Layer: `New Raster Layer` (`New Layer`), `New Vector Layer`, `New Layer Folder` (`New Folder`), `Create folder and insert layer`, `Duplicate Layer`, `Delete Layer`, `Merge with layer below` (`Merge Down`), `Merge selected layers`, `Merge visible`, `Flatten Image`, `Rasterize`
   - Edit and Selection: `Clear` (`Delete`), `Clear outside selection`, `Fill`, `Deselect`, `Invert selected area` (`Invert Selection`), `Select All`, `Undo`, `Redo`, `Cut`, `Copy`, `Paste`
   - Flip: `Flip Horizontal` (`Flip Canvas Horizontal`), `Flip Vertical` (`Flip Canvas Vertical`), `Flip Layer Horizontal`, `Flip Layer Vertical`, `Flip View Horizontal`, `Flip View Vertical`
   - Animation: `Play/Stop` (`Play`), `Next Frame`, `Previous Frame`, `Next Cel`, `Previous Cel`, `Go to start frame`, `Go to end frame`
3. **Live Main Menu walk:** walks Clip Studio Paint's live root menu bar and matches any menu item title (exact match first, then substring match), stripping `&` mnemonics, shortcut suffixes, and trailing ellipses.
4. **Raw ASCII event ID fallback:** dispatches a bare internal ASCII event name (for example `"layernew"` or `"selectdeselect"`) against the CSP and PW event namespaces.

Example:

```text
csp_cmd "Duplicate Layer"
csp_cmd "Flip Layer Horizontal"
csp_cmd "Deselect"
```

#### `csp_action`

Syntax:

```text
csp_action "<Action Set Name>" "<Action Name>"
```

Plays a stock Clip Studio Paint Auto Action directly via `AutoActionMgr::RunAutoAction`. Matches set and action names case-insensitively (exact match first, then substring fallback). Fails if another stock Auto Action is already playing or if the action is not found.

Example:

```text
csp_action "Default" "Create shadow"
```

#### `timeline`

Syntax:

```text
timeline <operation> [arg]
```

| Operation | Aliases | Effect |
| --- | --- | --- |
| `next` | `next_frame` | Move to next frame. |
| `prev` | `prev_frame` | Move to previous frame. |
| `play` | `play_toggle`, `stop` | Toggle timeline playback. |
| `next_cel` | none | Select next animation cel. |
| `prev_cel` | none | Select previous animation cel. |
| `start` | `first` | Jump to start frame. |
| `end` | `last` | Jump to end frame. |
| `jump <frame>` | `goto`, `set` | Jump playhead directly to 1-based `<frame>` with full canvas and timeline redraw. |

Example:

```text
timeline jump 1
timeline next_cel
timeline play
```

#### `shift_cel_names`

Syntax:

```text
shift_cel_names <delta> [selected | anim_folder | folder] [min=<int|none>]
```

- Alias: `shift_cel_name`.
- Shifts animation cel or layer numbers by integer `<delta>` (for example `+1`, `-1`, or `$step`) while preserving in-between guide suffixes (`1a` -> `2a`, `3a-1` -> `4a-1`, `01a` -> `02a`).
- Performs collision-free simultaneous renames in both the Layer palette and the Animation Timeline track assignments.
- Scopes: `selected` (default; uses Timeline cel/range multi-selection when active, otherwise Layer Palette multi-selection, resolving sub-layers inside an Animation Folder up to their enclosing cel), `anim_folder` (all cels in the active Animation Folder), `folder` (direct children of the active folder).
- `min=` (optional, default `0`): lowest allowed shifted number (`min=1` clamps at `1`, `min=none` removes the floor).

Example:

```text
shift_cel_names +1 selected min=1
```

### CSP-Turbo engine blocks

#### `turbo_redo`

Syntax:

```text
turbo_redo <mode> ["<label>"]
```

Controls CSP-Turbo's Undo Tree / Redo Recovery engine.

| Mode | Effect |
| --- | --- |
| `restore_latest` | Restores the most recently archived redo branch (default). |
| `open_picker` | Opens the Redo Recovery picker window. |
| `bookmark` | Saves a named bookmark with `"<label>"`. |

Example:

```text
turbo_redo bookmark "Before lighting pass"
```

#### `turbo_checkpoint`

Syntax:

```text
turbo_checkpoint "<label>"
```

Writes an immediate named Time-Travel History snapshot for the active `.clip` document. Requires the document to have been saved at least once.

Example:

```text
turbo_checkpoint "Before merge visible"
csp_cmd "Merge visible"
```

#### `turbo_avx2_empty`

Syntax:

```text
turbo_avx2_empty [var_name]
```

Runs CSP-Turbo's AVX2 empty-layer tile scan on the active layer and writes `"true"` or `"false"` into `layer.is_empty` (and the opposite into `layer.has_pixels`). If `var_name` is specified, also stores the result in `var_name`.

Example:

```text
turbo_avx2_empty is_blank
if is_blank is_true
and_not layer.locked is_true
  csp_cmd "Delete Layer"
```

#### `turbo_temp_loop`

Syntax:

```text
turbo_temp_loop <mode> ["<radius>"]
```

Controls CSP-Turbo's Temporary Timeline Loop Points.

| Mode | Effect |
| --- | --- |
| `around_playhead` | Sets In/Out loop handles around the current playhead using `<radius>` frames (clamped `1` through `240`, default `4`). |
| `cel_range` | Sets loop handles to the current animation cel range. |
| `clear` | Clears the temporary loop and restores normal playback range. |

Example:

```text
if timeline.temp_loop_active is_true
  turbo_temp_loop clear
else
  turbo_temp_loop around_playhead "6"
```

#### `turbo_fast_op`

Syntax:

```text
turbo_fast_op <mode> ["<arg>"]
```

| Mode | Effect |
| --- | --- |
| `paste_folder` | Runs CSP-Turbo's fast folder paste path (falls back to native `Paste`). |
| `smart_fill` | Runs CSP-Turbo's Smart Fill path (falls back to native `Fill`). |

Example:

```text
csp_cmd "Copy"
turbo_fast_op paste_folder
```

---

## Execution limits, error handling, and syntax validator

### Runtime safety limits

| Limit | Value | Behavior when reached |
| --- | --- | --- |
| `kMaxStepsPerRun` | `10000` | Stops the run cleanly to prevent infinite loops. |
| `kMaxCallDepth` | `16` | Nested `call_action` calls deeper than `16` return immediately. |
| `while` loop cap | `1000` live (`500` dry-run) | Exits the `while` loop once the iteration cap is reached. |
| `repeat` count cap | `2000` | Counts above `2000` clamp to `2000`; negative counts clamp to `0`. |
| `for_each_frame` span cap | `1000` frames | Clamps `end` to `start + 1000`. |
| Instant cancel | `Esc` key | Checked before every block. Holding `Esc` aborts execution and logs `ABORT`. |

### Error and undo options

- **`single_undo_default` (`single_undo=1` in INI):** Wraps the run so a single `Ctrl+Z` undoes it where supported by Clip Studio Paint.
- **`skip_on_error` (`skip_err=0` in INI):** When `0` (default), the first failing step stops the action, highlights the failing block index in Actions+ Studio, and shows a toast notification. When `1`, failed steps are logged and execution continues.
- **Dry-Run:** Simulates control flow, expressions, and variable updates without mutating Clip Studio Paint layers, tools, or documents, writing every simulated step to the log.

### Live syntax validator diagnostics

Script View runs `validate_script` live and highlights errors in red and warnings in amber:

| Diagnostic | Severity | Trigger condition |
| --- | --- | --- |
| Unclosed string quote | Error | Odd number of `"` characters on a non-comment line. |
| Unknown command | Error | First token is not in `is_known_script_keyword` (provides typo hints for `switch_tool`, `for`, `layer`, `find`, `cmd`, `action`, `checkpoint`, `redo`). |
| Unexpected indentation | Warning | Line is indented with no enclosing container block at `indent - 1`. |
| Orphan `elif` / `else` / combiner | Error | `elif` or `else` has no matching `if` at the same indent, or a combiner does not follow `if`, `elif`, or `while` at the same indent. |
| Unknown condition or `find_layer` operator | Error | Operator is not in `is_valid_cond_op` or `is_valid_find_op`. |
| Missing condition value | Error | Non-unary operator without a right-hand value. |
| Invalid regular expression | Error | `regex` pattern fails `std::wregex` compilation. |
| Malformed arguments | Error | Missing `=` in `set`/`set_state`/`layer_op`, missing target in `get_state`, fewer than 2 quotes in `prompt`/`find_layer`, fewer than 4 quotes in `csp_action`, non-positive `repeat`/`restore_prev_tool` count, or zero/invalid `shift_cel_names` delta or `min=` value. |
| Unknown scope or `layer_op` property | Warning | `for_each_layer` scope outside `folder`/`subtree`/`selected`/`document`, unknown `shift_cel_names` option, or `layer_op` property outside the core validator list. |

---

## Recipes

### Spring-loaded eraser on hold, switch brush on quick tap

Bind this action to a key in **File -> Shortcut Settings...** with trigger **When I press Play or shortcut**.

```text
if key.state equals "down"
  select_subtool "Soft Eraser"
elif key.state equals "hold_release"
  restore_prev_tool 1 ignore_modifiers
```

### Auto-switch sub-tool by layer or parent folder name

Set trigger to **When I select a layer**.

```text
if layer.name_or_parent any_of "Line, Ink, Pen"
  select_subtool "G-pen"
elif layer.name_or_parent any_of "Shadow, Shade"
and layer.kind equals "Raster"
  select_subtool "Fill"
elif layer.name contains "Sketch"
  select_subtool "Pencil"
```

### Persistent toggle that remembers and restores live brush size

Uses `global.` variables so state survives across runs.

```text
if global.detail_mode equals "on"
  set_state tool.brush_size = $global.prev_brush_size
  set_state tool.stabilization = $global.prev_stab
  set global.detail_mode = "off"
else
  get_state tool.brush_size -> global.prev_brush_size
  get_state tool.stabilization -> global.prev_stab
  set_state tool.brush_size = 3
  set_state tool.stabilization = 20
  set global.detail_mode = "on"
```

### Interactive shadow layer setup

```text
prompt opacity "Shadow layer opacity (0-100)?" "35"
undo_group "Create Shadow Layer"
  csp_cmd "New Raster Layer"
  layer_op rename = "Shadow"
  layer_op blend = "Multiply"
  layer_op opacity = $opacity
  layer_op clip = "true"
  layer_op color_tag = "Blue"
```

### Batch shift animation cels and checkpoint before cleaning empty layers

```text
turbo_checkpoint "Before cel renumber and cleanup"
shift_cel_names +1 anim_folder min=1
for_each_layer folder Raster
  turbo_avx2_empty is_blank
  if is_blank is_true
  and_not layer.locked is_true
    csp_cmd "Delete Layer"
```
