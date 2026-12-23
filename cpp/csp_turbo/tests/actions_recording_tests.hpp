#pragma once

// ============================================================================
// Actions+ recording. The engine gets the same calls CSP's hooks make, in CSP's order, over a made-up CSP state:
// a command runs, inside it an undo entry appears, a palette change is only visible in the state, a key is held.
// ============================================================================

#include "../src/expanded_auto_actions.hpp"

#include <cstdio>
#include <memory>
#include <string>
#include <vector>

namespace actions_recording_tests {

inline int run_actions_recording_tests() {
    using namespace csp_turbo;
    using Kind = ActionBlockKind;
    int fails = 0;
    auto chk = [&](bool ok, const char* what) {
        if (!ok) { std::printf("  [FAIL] Actions+ recording: %s\n", what); ++fails; }
    };
    static constexpr const char* kCsp = "742DEA58-ED6B-4402-BC11-20DFC6D08040";
    static constexpr const char* kPw  = "E79C2AC5-BC3F-4838-9E87-F49B629F84B5";
    enum : uint32_t { kNewLayer = 101u, kCopy, kFlipLayer, kUndo, kRedo, kToolSize, kShowPalette, kUntitled, kNextFrame, kLightTable, kLtMono, kLtColor };

    auto engine = std::make_unique<ExpandedAutoActionsEngine>();
    auto& eng = *engine;
    eng.set_toast_enabled(false);
    eng.test_rec_add_command(kNewLayer,    kCsp, "layernew", L"Raster Layer");
    eng.test_rec_add_command(kCopy,        kPw,  "copy", L"Copy");
    eng.test_rec_add_command(kFlipLayer,   kCsp, "transformreversehorz", L"Flip Horizontal");
    eng.test_rec_add_command(kUndo,        kPw,  "undo", L"Undo");
    eng.test_rec_add_command(kRedo,        kPw,  "redo", L"Redo");
    eng.test_rec_add_command(kToolSize,    kCsp, "toolbrushsizeplus", L"Increase brush size");
    eng.test_rec_add_command(kShowPalette, kCsp, "windowshowlayerpalette", L"Layer");
    eng.test_rec_add_command(kUntitled,    kCsp, "somethinghidden", L"");
    eng.test_rec_add_command(kNextFrame,   kCsp, "animationmovetonextframe", L"Go to next frame");

    eng.test_rec_add_command(kLightTable,  kCsp, "togglelighttabletool", L"");
    eng.test_rec_add_command(kLtMono,      kCsp, "layerlighttablemonochrome", L"Monochrome");
    eng.test_rec_add_command(kLtColor,     kCsp, "layerlighttablemaincolor", L"Change layer color");

    ExpandedAutoActionsEngine::RecTestState st{};
    const int dummy[16]{};                        // addresses that stand for CSP's undo entries
    const auto entry = [&](int i) -> const void* { return &dummy[i]; };
    const auto start = [&] {
        st = {};
        st.tool_uuid = L"AA"; st.tool_name = L"Pen"; st.tool_group = L"Pen group"; st.layer_name = L"Line";
        eng.test_rec_begin(&st, 99u);
    };
    // One CSP command; `inside` is what happens before it returns.
    const auto command = [&](uint32_t id, auto&& inside) {
        const bool on = eng.on_csp_command_enter(id);
        inside();
        if (on) eng.on_rec_scope_leave(id, true);
    };
    const auto nothing = [] {};
    // Ctrl+Z / Ctrl+Y: the command puts the old value back, then CSP reports the entry.
    const auto undo = [&](int i, int32_t opacity) {
        const void* e[1] = { entry(i) };
        command(kUndo, [&] { st.layer_opacity = opacity; eng.on_undo_entries_moved(e, 1u, false); });
    };
    const auto redo = [&](int i, int32_t opacity) {
        const void* e[1] = { entry(i) };
        command(kRedo, [&] { st.layer_opacity = opacity; eng.on_undo_entries_moved(e, 1u, true); });
    };
    const auto text = [](const std::vector<ActionBlock>& v) {
        std::wstring s;
        for (ActionBlock b : v) { b.recorded = false; s += actions_dsl::format_block_plain_english(b) + L"|"; }
        return s;
    };
    const auto is = [&](const std::vector<ActionBlock>& v, const wchar_t* want, const char* what) {
        const std::wstring got = text(v);
        if (got != want) std::printf("    got:  %ls\n    want: %ls\n", got.c_str(), want);
        chk(got == want, what);
    };

    // 1. The bug: every edit took the step before it away.
    {
        using actions_dsl::UndoNotice;
        using actions_dsl::classify_undo_notice;
        chk(classify_undo_notice(1, true) == UndoNotice::Added && classify_undo_notice(2, true) == UndoNotice::Added &&
            classify_undo_notice(1, false) == UndoNotice::Merged && classify_undo_notice(2, false) == UndoNotice::Merged,
            "a new edit is an edit, not an undo");
        chk(classify_undo_notice(3, false) == UndoNotice::Undone && classify_undo_notice(4, false) == UndoNotice::Redone &&
            classify_undo_notice(0, false) == UndoNotice::Cleared && classify_undo_notice(5, false) == UndoNotice::None,
            "undo, redo, cleared and trimmed history are told apart");
        start();
        command(kNewLayer, [&] { eng.on_undo_entry_added(entry(0), true); });
        st.layer_opacity = 50;
        eng.on_undo_entry_added(entry(1), true);              // changed in the Layer palette
        eng.on_undo_entry_added(entry(2), true);              // a brush stroke
        eng.on_undo_entry_added(entry(3), true);              // another one
        command(kCopy, nothing);
        is(eng.test_rec_end(), L"Run Raster Layer|Set layer opacity = 50|Run Copy|", "edits keep the steps before them");
    }
    // 2. Ctrl+Z takes back the step that made the edit, nothing else; Ctrl+Y brings it back.
    {
        start();
        command(kNewLayer, [&] { eng.on_undo_entry_added(entry(0), true); });
        st.layer_opacity = 50;
        eng.on_undo_entry_added(entry(1), true);
        command(kCopy, nothing);
        eng.on_undo_entry_added(entry(2), true);              // brush stroke
        undo(2, 50);
        chk(eng.test_rec_steps() == 3u, "undoing a brush stroke removes no step");
        undo(1, 100);
        eng.test_rec_tick();
        chk(eng.test_rec_steps() == 2u, "undoing the opacity change removes that step, and the change back is no step");
        redo(1, 50);
        eng.test_rec_tick();
        st.layer_opacity = 100;                               // a jump in the History palette is no command
        const void* jump[2] = { entry(1), entry(0) };
        eng.on_undo_entries_moved(jump, 2u, false);
        st.layer_opacity = 50;
        const void* back[2] = { entry(0), entry(1) };
        eng.on_undo_entries_moved(back, 2u, true);
        eng.test_rec_tick();
        is(eng.test_rec_end(), L"Run Raster Layer|Set layer opacity = 50|Run Copy|", "redo puts the steps back in their places");
    }
    // 3. A slider: the poll sees the values first, CSP commits later and merges further changes.
    {
        start();
        st.layer_opacity = 80; eng.test_rec_tick();
        st.layer_opacity = 60; eng.test_rec_tick();
        eng.on_undo_entry_added(entry(0), true);
        st.layer_opacity = 40;
        eng.on_undo_entry_added(entry(9), false);             // merged into entry 0
        undo(0, 100);
        chk(eng.test_rec_steps() == 0u, "a dragged slider is one step and one undo");
        st.layer_opacity = 60; eng.on_undo_entry_added(entry(1), true);
        st.layer_opacity = 30; eng.on_undo_entry_added(entry(2), true);
        undo(2, 60);
        is(eng.test_rec_end(), L"Set layer opacity = 60|", "undoing the second of two changes gives the step its first value back");
    }
    // 3b. A colour is never undone, so a stroke reported with it does not own it; quick commands can share an entry.
    {
        start();
        st.main_r = 0xFF;
        eng.on_undo_entry_added(entry(0), true);              // a stroke before the next poll
        undo(0, 100);
        chk(eng.test_rec_steps() == 1u, "undoing a stroke keeps the colour picked just before it");
        command(kNewLayer, [&] { eng.on_undo_entry_added(entry(1), true); });
        command(kFlipLayer, [&] { eng.on_undo_entry_added(entry(9), false); }); // merged into entry 1
        undo(1, 100);
        is(eng.test_rec_end(), L"Set main color hex = #FF0000|", "one undo of two merged commands removes both steps");
    }
    // 4. What a command changes along the way is part of the command.
    {
        start();
        command(kNewLayer, [&] {
            st.layer = 2ULL; st.layer_name = L"Layer 2";
            st.layer_blend = 2;
            st.tool_uuid = L"BB"; st.tool_name = L"Object";
            eng.on_manual_subtool_event(L"BB", L"Object", true, true);
            eng.on_timeline_frame_changed_event(7.0);
            eng.test_rec_tick();                              // the timer can fire inside a dialog the command opened
            eng.on_undo_entry_added(entry(0), true);
        });
        eng.test_rec_tick();
        is(eng.test_rec_end(), L"Run Raster Layer|", "side effects of a command are not steps of their own");
        start();
        command(kNextFrame, [&] { eng.on_timeline_frame_changed_event(7.0); });
        const auto v = eng.test_rec_end();
        chk(v.size() == 1u && v[0].kind == Kind::TimelineOp && v[0].lhs == L"next", "next frame moves one frame, not two");
    }
    // 5. Tools.
    {
        start();
        st.key_held = true;                                   // Shift + key is this tool's shortcut
        st.tool_uuid = L"CC"; st.tool_name = L"Marker"; st.tool_group = L"Markers";
        eng.on_manual_subtool_event(L"CC", L"Marker", true, true);
        chk(eng.test_rec_steps() == 0u, "while a key is held the tool may only be borrowed");
        st.key_held = false;
        eng.test_rec_tick();
        is(eng.test_rec_end(), L"Switch sub-tool to \"Marker\" (Markers)|", "a tool picked with a modifier shortcut is recorded, with its group");

        start();
        st.key_held = true; st.tool_uuid = L"EE"; st.tool_name = L"Eyedropper";
        eng.test_rec_tick();
        st.tool_uuid = L"AA"; st.tool_name = L"Pen"; st.key_held = false;
        eng.test_rec_tick();
        chk(eng.test_rec_end().empty(), "a tool borrowed with a held key is not recorded");

        start();
        eng.on_manual_subtool_event(L"AA", L"Pen", false, true);
        eng.on_manual_subtool_event(L"AA", L"Pen", true, false);
        chk(eng.test_rec_steps() == 0u, "a refused switch and CSP re-selecting the same tool are not picks");
        eng.on_manual_subtool_event(L"AA", L"Pen", true, true);
        eng.on_manual_subtool_event(L"AA", L"Pen", true, true);
        st.tool_uuid = L"DD"; st.tool_name = L"Airbrush"; st.tool_group = L"";
        eng.test_rec_tick();                                  // a shortcut that does not go through SelectSubTool
        const auto v = eng.test_rec_end();
        chk(v.size() == 1u && v[0].lhs == L"DD" && v[0].rhs == L"Airbrush" && v[0].op.empty(), "the last tool of a search is kept");

        start();
        command(kToolSize, [&] {
            st.tool_uuid = L"BB"; st.tool_name = L"Brush"; st.tool_group = L"Brushes";
            eng.on_manual_subtool_event(L"BB", L"Brush", true, true);
        });
        is(eng.test_rec_end(), L"Switch sub-tool to \"Brush\" (Brushes)|", "a tool command is recorded as what it did, not twice");
        start();
        command(kLightTable, [&] { st.tool_uuid = L"LT"; st.tool_name = L"Light table"; st.tool_group = L"Operation"; });
        eng.test_rec_tick();
        is(eng.test_rec_end(), L"Switch sub-tool to \"Light table\" (Operation)|", "a palette button that picks a tool is recorded as that tool");
    }
    // 6. A change the timer has not seen yet comes before the command that follows it.
    {
        start();
        st.main_r = 0xFF;
        command(kCopy, nothing);
        st.layer_visible = false;
        const auto v = eng.test_rec_end();
        is(v, L"Set main color hex = #FF0000|Run Copy|Set layer visibility = false|", "changes just before a command and just before Stop count");
    }
    // 7. The user's own actions, and CSP's.
    {
        start();
        ExpandedAutoAction own{};
        own.name = L"Shade";
        const auto run = [&](size_t idx, bool by_hand) {
            const bool on = eng.on_own_action_enter(own, idx, by_hand);
            st.layer_opacity -= 10;
            eng.on_undo_entry_added(entry(static_cast<int>(idx)), true);
            if (on) eng.on_rec_scope_leave(0u, true);
        };
        own.trigger = ActionTriggerKind::OnLayerSelected;     // played by hand all the same
        run(3u, true);
        run(4u, false);
        run(99u, true);                                       // the action being recorded: a step would call itself
        is(eng.test_rec_end(), L"Run another action \"Shade\"|", "running one of your own actions is one step");
    }
    // 8. Names, and commands that are not steps.
    {
        start();
        command(kFlipLayer, nothing);
        command(kShowPalette, nothing);
        command(kUntitled, nothing);
        command(kNewLayer, nothing);
        const auto v = eng.test_rec_end();
        is(v, L"Run Flip Horizontal|Run csp:somethinghidden|Run Raster Layer|", "titles are shown without their id");
        chk(v.size() == 3u && v[0].lhs == L"Flip Horizontal [csp:transformreversehorz]", "the exact command is stored for playback");
        chk(actions_dsl::menu_cmd_display(L"[x]") == L"[x]" && actions_dsl::menu_cmd_display(L"Fill") == L"Fill", "odd command texts stay as they are");

        for (size_t i = 1; i < std::size(kToolPropNames); ++i) {
            if (kToolPropNames[i - 1].id >= kToolPropNames[i].id) { chk(false, "tool setting names are sorted by id"); break; }
        }
        chk(actions_dsl::friendly_subject(L"tool.prop.0x46B") == L"particle size", "tool settings have names");
        chk(actions_dsl::friendly_subject(L"tool.prop.0xC738") == L"dual brush: brush size", "so has the second brush");
        chk(actions_dsl::friendly_subject(L"tool.prop.0x7FFF") == L"tool property 0x7fff", "an unknown setting says so");
    }
    // 9. Played back, a setting must reach the property it was read from (eight did not).
    {
        struct { const wchar_t* key; uint32_t id; const wchar_t* name; } kIds[] = {
            { L"tool.brush_size", 0x3E8u, L"brush size" },       { L"tool.opacity", 0x0Au, L"tool opacity" },
            { L"tool.anti_alias", 0x14u, L"anti-aliasing" },     { L"tool.blend", 0x1Eu, L"tool blend mode" },
            { L"tool.stabilization", 0x28u, L"stabilization" },  { L"tool.density", 0x3FCu, L"brush density" },
            { L"tool.hardness", 0x406u, L"brush hardness" },     { L"tool.color_mixing", 0x43Eu, L"color mixing" },
            { L"tool.post_correction", 0x47Eu, L"post correction" }, { L"tool.vector_eraser", 0x4BCu, L"vector eraser" },
            { L"tool.erase_all_layers", 0x4C4u, L"erase on all layers" }, { L"tool.enable_snap", 0x4CEu, L"able to snap" },
            { L"tool.do_not_exceed_ref", 0x4E2u, L"don't exceed ref line" }, { L"tool.dual_brush", 0x776u, L"dual brush" },
            { L"tool.refer_multiple", 0x1388u, L"refer multiple (fill)" }, { L"tool.fill_vector_center", 0x139Cu, L"fill up to vector path" },
            { L"tool.close_gap", 0x13ECu, L"close gap (fill)" }, { L"tool.area_scaling", 0x13F6u, L"area scaling (fill)" },
            { L"tool.tolerance", 0x1400u, L"fill tolerance" },   { L"tool.fill_anti_alias", 0x140Au, L"fill anti-aliasing" },
        };
        for (const auto& k : kIds) {
            const wchar_t* n = tool_prop_base_name(k.id);
            const bool ok = ExpandedAutoActionsEngine::test_tool_prop_id(k.key) == k.id && n && std::wstring(n) == k.name;
            if (!ok) std::printf("    %ls\n", k.key);
            chk(ok, "a tool setting is played back on the property it was recorded from");
        }
        for (int32_t bm = 0; bm <= 36; ++bm) {
            chk(ExpandedAutoActionsEngine::test_parse_blend_mode_name(ExpandedAutoActionsEngine::rec_blend_value(bm)) == bm, "every blend mode can be read back");
        }
        chk(ExpandedAutoActionsEngine::rec_blend_value(18) == L"Linear Light" && ExpandedAutoActionsEngine::rec_blend_value(32) == L"Black burn",
            "blend modes have their names, tool-only ones too");
        chk(actions_dsl::friendly_subject(L"tool.prop.0x438") == L"color mixing method", "settings found in the live check have names");
    }
    // 10. A layer name is text, not a formula.
    {
        start();
        st.layer_name = L"A + B";
        const auto v = eng.test_rec_end();
        actions_dsl::EvalContext ctx{};
        chk(v.size() == 1u && actions_dsl::eval_expr(v[0].rhs, ctx) == L"A + B", "a layer called \"A + B\" stays \"A + B\"");
    }
    // 10b. The tool group survives Script mode, and scripts without one still load.
    {
        ExpandedAutoAction a{};
        ActionBlock b{};
        b.kind = Kind::SwitchSubTool; b.lhs = L"2E044F1CBF694F34A5C5B1B31F72125D"; b.op = L"Markers (new)"; b.rhs = L"Marker";
        a.blocks.push_back(b);
        const std::wstring script = actions_dsl::serialize_to_script(a);
        auto back = actions_dsl::parse_from_script(script);
        chk(back.size() == 1u && back[0].op == b.op && back[0].lhs == b.lhs && back[0].rhs == b.rhs, "the group is part of the script");
        chk(actions_dsl::validate_script(script).empty(), "the script checker knows the group");
        b.op.clear();
        a.blocks[0] = b;
        back = actions_dsl::parse_from_script(actions_dsl::serialize_to_script(a));
        chk(back.size() == 1u && back[0].op.empty() && back[0].lhs == b.lhs && back[0].rhs == b.rhs, "a script without a group loads as before");
    }
    // 11. A recording that starts with a layer and a tool stays a list of steps.
    {
        actions_dsl::ActionRecorder rec{};
        rec.start(0u, 0u);
        rec.record_layer_select(L"Line", L"Raster");
        rec.record_tool_switch(L"AA", L"Pen", L"Pen group");
        ExpandedAutoAction target{};
        chk(rec.commit_into(target, false) == 2u && target.trigger == ActionTriggerKind::ManualHotkey && target.blocks.size() == 2u &&
            target.blocks[0].kind == Kind::FindLayer, "layer, then tool: two steps, no rule");
    }
    // 12. The light table in the Animation cels palette: how the selected image is shown, and its colours.
    {
        start();
        st.lt_layer = 7u;                                     // the user selects an image on the light table: no step
        const size_t before = eng.test_rec_steps();
        eng.test_rec_tick();
        chk(eng.test_rec_steps() == before, "selecting an image on the light table is no change");
        st.lt_mode = 1;                                       // the palette's menu: no command reaches the recorder
        eng.on_undo_entry_added(entry(0), true);
        st.lt_color = 0xFF8000u;
        eng.on_undo_entry_added(entry(1), true);
        st.lt_sub = 0x00FF00u;
        eng.on_undo_entry_added(entry(2), true);
        st.lt_opacity = 40;
        eng.on_undo_entry_added(entry(3), true);
        st.lt_overall = 75;
        eng.on_undo_entry_added(entry(4), true);
        is(eng.test_rec_end(), L"Set light table color mode = Half color|Set light table layer color = #FF8000|"
                               L"Set light table sub color = #00FF00|Set light table layer opacity = 40|"
                               L"Set overall light table opacity = 75|",
           "each light table change is one step with its result");
    }
    {
        start();
        st.lt_layer = 7u;
        eng.test_rec_tick();
        const size_t before = eng.test_rec_steps();
        // Picking a colour while the image is shown in its own colours also turns the colour on: one entry, two steps.
        st.lt_mode = 2; st.lt_color = 0x112233u;
        eng.on_undo_entry_added(entry(0), true);
        chk(eng.test_rec_steps() == before + 2u, "mode and colour from one edit");
        const void* e[1] = { entry(0) };
        command(kUndo, [&] { st.lt_mode = 0; st.lt_color = 0x3E8CECu; eng.on_undo_entries_moved(e, 1u, false); });
        eng.test_rec_tick();
        chk(eng.test_rec_steps() == before, "Ctrl+Z takes both back");
        command(kRedo, [&] { st.lt_mode = 2; st.lt_color = 0x112233u; eng.on_undo_entries_moved(e, 1u, true); });
        eng.test_rec_tick();
        chk(eng.test_rec_steps() == before + 2u, "Ctrl+Y brings both back");
        st.lt_layer = 8u; st.lt_mode = 0; st.lt_color = 0xABCDEFu; st.lt_opacity = 10;
        eng.test_rec_tick();
        st.lt_layer = 0u; st.lt_mode = 0;
        eng.test_rec_tick();
        st.lt_canvas = 2u; st.lt_overall = 90;                // another document
        eng.test_rec_tick();
        chk(eng.test_rec_steps() == before + 2u, "another image, none, or another document is no change");
        eng.test_rec_end();
    }
    {
        // The same menu items as commands (shortcut): the step is the result. "Change layer color" would open a dialog.
        start();
        st.lt_layer = 7u;
        eng.test_rec_tick();
        const size_t before = eng.test_rec_steps();
        command(kLtMono, [&] { st.lt_mode = 2; eng.on_undo_entry_added(entry(0), true); });
        command(kLtColor, [&] { st.lt_color = 0x445566u; eng.on_undo_entry_added(entry(1), true); });
        command(kLtColor, nothing);                           // dialog cancelled
        chk(eng.test_rec_steps() == before + 2u, "light table commands are recorded by their result");
        const void* e[1] = { entry(1) };
        command(kUndo, [&] { st.lt_color = 0x3E8CECu; eng.on_undo_entries_moved(e, 1u, false); });
        is(eng.test_rec_end(), L"Set light table color mode = Monochrome|", "and Ctrl+Z takes back the right one");
    }
    // 12b. Values as they are written, stored and checked.
    {
        using E = ExpandedAutoActionsEngine;
        chk(E::light_table_mode(false, 37) == 0 && E::light_table_mode(true, 37) == 1 && E::light_table_mode(true, 0) == 2 &&
            E::light_table_mode(true, 5) == 2, "the mode is told apart the way CSP's menu does it");
        for (int32_t m = 0; m <= 2; ++m) {
            E::LightTableReq r{};
            chk(E::parse_light_table_request(L"lighttable.color_mode", E::light_table_mode_label(m), r).empty() && r.value == m,
                "every mode can be read back");
        }
        E::LightTableReq r{};
        chk(E::parse_light_table_request(L"lighttable.color", L"#FF8001", r).empty() && r.op == E::LightTableOp::MainColor &&
            r.rgb == 0xFF8001u, "colour");
        chk(E::parse_light_table_request(L"lighttable.sub_color", L"white", r).empty() && r.op == E::LightTableOp::SubColor &&
            r.rgb == 0xFFFFFFu, "sub colour");
        chk(E::parse_light_table_request(L"lighttable.opacity", L"50", r).empty() && r.op == E::LightTableOp::Opacity && r.value == 50,
            "opacity");
        chk(E::parse_light_table_request(L"lighttable.overall_opacity", L"250", r).empty() &&
            r.op == E::LightTableOp::OverallOpacity && r.value == 100, "opacity is limited to 100");
        chk(!E::parse_light_table_request(L"lighttable.color_mode", L"Sepia", r).empty() &&
            !E::parse_light_table_request(L"lighttable.color", L"nonsense", r).empty() &&
            !E::parse_light_table_request(L"lighttable.opacity", L"half", r).empty() &&
            !E::parse_light_table_request(L"lighttable.size", L"1", r).empty(), "a value CSP has no use for is refused with a reason");

        E::LightTablePod pod{};
        chk(E::light_table_refusal(pod, E::LightTableOp::Mode).find(L"No canvas") == 0, "no canvas: says so");
        pod.canvas = entry(0);
        chk(E::light_table_refusal(pod, E::LightTableOp::Mode).find(L"No light table layer is selected") == 0,
            "nothing selected on the light table: says so");
        chk(E::light_table_refusal(pod, E::LightTableOp::OverallOpacity).empty(), "the overall opacity needs no selected image");
        pod.layer = entry(1);
        chk(E::light_table_refusal(pod, E::LightTableOp::Mode).empty(), "a selected image is fine");

        std::wstring why;
        auto idle = std::make_unique<ExpandedAutoActionsEngine>();
        chk(!idle->test_write_state(L"lighttable.color_mode", L"Monochrome", why) && !why.empty(),
            "outside CSP the step fails with a reason");

        ExpandedAutoAction a{};
        const wchar_t* kSteps[3][2] = { { L"lighttable.color_mode", L"Half color" }, { L"lighttable.color", L"#FF8000" },
                                        { L"lighttable.opacity", L"40" } };
        for (const auto& s : kSteps) {
            ActionBlock b{};
            b.kind = Kind::SetState; b.lhs = s[0]; b.op = L"="; b.rhs = s[1];
            a.blocks.push_back(b);
        }
        const std::wstring script = actions_dsl::serialize_to_script(a);
        const auto back = actions_dsl::parse_from_script(script);
        actions_dsl::EvalContext ctx{};
        chk(actions_dsl::validate_script(script).empty(), "the script checker knows the light table keys");
        chk(back.size() == 3u, "three script lines");
        for (size_t i = 0; i < back.size() && i < 3u; ++i) {
            chk(back[i].kind == Kind::SetState && back[i].lhs == a.blocks[i].lhs && back[i].rhs == a.blocks[i].rhs &&
                actions_dsl::eval_expr(back[i].rhs, ctx) == a.blocks[i].rhs, "a light table step survives Script mode");
        }
        bool listed = false;
        for (const auto& it : E::make_csp_state_key_pick_items(true)) listed = listed || it.val == L"lighttable.color_mode";
        chk(listed, "the Studio offers the light table keys");
    }
    if (fails == 0) std::printf("  [PASS] Actions+ recording\n");
    return fails;
}

} // namespace actions_recording_tests
