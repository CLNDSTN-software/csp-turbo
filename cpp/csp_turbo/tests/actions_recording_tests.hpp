#pragma once

// ============================================================================
// Actions+ recording. The engine gets the same calls CSP's hooks make, in CSP's order, over a made-up CSP state:
// a command runs, inside it an undo entry appears, a palette change is only visible in the state, a key is held.
// ============================================================================

#include "../src/expanded_auto_actions.hpp"

#include <cmath>
#include <cstdio>
#include <cstring>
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
    // 12. Pen dynamics (the button beside brush size, density, opacity, ...).
    {
        // Two blobs from the tool file CSP ships with: brush size by pen pressure, minimum 50 %; hue by random, -100 %.
        const std::wstring size_blob =
            L"fx:1:0000002c000001f00000001000000032000000000000000000000000000000000000002c0000000000000064"
            L"0000000c0000000200000010000000000000000000000000000000003ff00000000000003ff0000000000000";
        const std::wstring hue_blob = L"fx:1:0000002c000000f000000080000000000000006400000000ffffff9c000000000000000000000000000001f4";
        ToolFx f{}, g{};
        chk(!decode_tool_fx(size_blob, f) && f.on == kFxPressure && f.pressure_min == 50 && f.tilt_max == 100 && f.curve[0].count == 2 &&
            f.curve[0].xy[1][0] == 1.0 && f.curve[0].xy[1][1] == 1.0 && f.curve[1].count == 0, "a blob CSP saved is read");
        chk(shown_state_value(size_blob) == L"pen pressure = on, minimum 50%, curve with 2 points", "pen pressure in words");
        chk(!decode_tool_fx(hue_blob, f) && f.random_min == -100 && shown_state_value(hue_blob) == L"random = on, minimum -100%", "random in words");

        // The most CSP can hold: three curves of 16 points.
        ToolFx big{};
        big.on = kFxAllSources;
        big.pressure_min = 20; big.tilt_min = 30; big.tilt_max = 400; big.velocity_min = 5; big.random_min = 10;
        for (auto& c : big.curve) {
            c.count = kFxMaxCurvePoints;
            for (int i = 0; i < c.count; ++i) { c.xy[i][0] = i / 15.0; c.xy[i][1] = 1.0 - i / 45.0; }
        }
        const std::wstring big_v = encode_tool_fx(big);
        chk(big_v.size() == 5u + 2u * 852u && !decode_tool_fx(big_v, g) && encode_tool_fx(g) == big_v, "the largest dynamics survive");
        chk(tool_fx_to_bytes(g) == tool_fx_to_bytes(big), "to the last bit");
        chk(shown_state_value(big_v) == L"pen pressure = on, minimum 20%, curve with 16 points; tilt = on, minimum 30%, maximum 400%, curve with 16 points; "
                                        L"velocity = on, minimum 5%, curve with 16 points; random = on, minimum 10%", "all four in words");
        ToolFx off = big;
        off.on = 0;
        chk(shown_state_value(encode_tool_fx(off)) == L"pen dynamics = off", "switched off");
        off.on = kFxPressure; off.offered = kFxRandom;
        chk(shown_state_value(encode_tool_fx(off)) == L"pen dynamics = off", "a source the setting does not offer counts as off");
        chk(shown_state_value(L"15") == L"15" && shown_state_value(L"fx: glow 1:2") == L"fx: glow 1:2" && !is_tool_fx_value(L"fx::"), "other values stay as they are");

        // Nothing damaged gets as far as CSP.
        const auto refused = [&](const std::wstring& v) { ToolFx t{}; return decode_tool_fx(v, t) != nullptr && t.on == 0u && t.curve[0].count == 0; };
        for (size_t n = 0; n < size_blob.size(); ++n) chk(refused(size_blob.substr(0, n)), "a cut value is refused");
        chk(refused(size_blob + L"00") && refused(big_v + std::wstring(4000, L'0')), "extra data is refused");
        chk(refused(L"fx:2:" + size_blob.substr(5)), "another version is refused");
        std::wstring bad = size_blob;
        bad[20] = L'z';
        chk(refused(bad), "a letter that is not hex is refused");
        const auto spoil = [&](auto&& change) { ToolFx t = big; change(t); std::wstring v = kFxTag;
            for (const uint8_t b : tool_fx_to_bytes(t)) { wchar_t h[3]{}; std::swprintf(h, 3, L"%02x", b); v += h; }
            return refused(v) && encode_tool_fx(t).empty(); };
        chk(spoil([](ToolFx& t) { t.curve[1].xy[3][1] = std::nan(""); }), "NaN is refused");
        chk(spoil([](ToolFx& t) { t.curve[1].xy[3][1] = 1e300; }), "a huge number is refused");
        chk(spoil([](ToolFx& t) { t.curve[2].xy[3][0] = 0.9; }), "points out of order are refused");
        chk(spoil([](ToolFx& t) { t.curve[0].count = 1; }), "a curve of one point is refused");
        chk(spoil([](ToolFx& t) { t.curve[0].count = 0; }), "pen pressure without its curve is refused");
        chk(spoil([](ToolFx& t) { t.pressure_min = 101; }) && spoil([](ToolFx& t) { t.tilt_max = 99; }) &&
            spoil([](ToolFx& t) { t.random_min = -101; }), "percentages out of range are refused");

        // The step, its script line and its place in the ini file.
        ExpandedAutoAction a{};
        a.name = L"Dynamics";
        ActionBlock b{};
        b.kind = Kind::SetState; b.lhs = L"tool.prop.0x3FD"; b.op = L"="; b.rhs = size_blob;
        a.blocks.push_back(b);
        chk(actions_dsl::format_block_plain_english(b) == L"Set brush density: pen pressure = on, minimum 50%, curve with 2 points", "the step in words");
        b.rhs = L"fx:9:00";
        chk(actions_dsl::format_block_plain_english(b) == L"Set brush density: pen pressure = saved curve", "never the stored text");
        b.lhs = L"tool.prop.0xC74D"; b.rhs = big_v;
        a.blocks.push_back(b);
        chk(actions_dsl::format_block_plain_english(b).rfind(L"Set dual brush: brush density: pen pressure = on", 0) == 0, "the dual brush too");
        b.lhs = L"layer.name"; b.rhs = std::wstring(2048, L'x');
        a.blocks.push_back(b);
        b.kind = Kind::If; b.lhs = L"tool.prop.0x3FD"; b.op = L"equals"; b.rhs = size_blob;
        chk(actions_dsl::format_block_plain_english(b).find(L"fx:") == std::wstring::npos, "conditions do not show it either");
        const auto same = [&](const std::vector<ActionBlock>& v) {
            bool ok = v.size() == a.blocks.size();
            for (size_t i = 0; ok && i < v.size(); ++i) ok = v[i].kind == a.blocks[i].kind && v[i].lhs == a.blocks[i].lhs && v[i].rhs == a.blocks[i].rhs;
            return ok;
        };
        const std::wstring script = actions_dsl::serialize_to_script(a);
        chk(same(actions_dsl::parse_from_script(script)) && actions_dsl::validate_script(script).empty(), "long values survive Script mode");
        chk(actions_dsl::validate_script(L"set_state tool.prop.0x3FD = " + size_blob.substr(0, 60)).size() == 1u, "the script checker sees a cut value");
        wchar_t dir[MAX_PATH]{}, ini[MAX_PATH]{};
        GetTempPathW(MAX_PATH, dir);
        GetTempFileNameW(dir, L"fx", 0, ini);
        chk(ExpandedAutoActionsEngine::save_actions_to_ini({ a }, ini), "saved");
        const auto loaded = ExpandedAutoActionsEngine::load_actions_from_ini(ini);
        DeleteFileW(ini);
        chk(loaded.size() == 1u && same(loaded[0].blocks), "long values survive the ini file");
        actions_dsl::EvalContext ctx{};
        chk(actions_dsl::eval_expr(size_blob, ctx) == size_blob && actions_dsl::eval_expr(big_v, ctx) == big_v, "playback gets the stored text, not a sum");

        // Dragging a curve point: one step with the last value, one log line now and one when the drag pauses.
        start();
        const size_t before = ExpandedAutoActionsEngine::test_log_lines();
        for (int i = 0; i < 200; ++i) {
            big.pressure_min = i % 100;
            eng.test_rec_tool_setting(L"tool.prop.0x3FD", encode_tool_fx(big));
        }
        const size_t during = ExpandedAutoActionsEngine::test_log_lines() - before;
        const auto v = eng.test_rec_end();
        chk(v.size() == 1u && v[0].rhs == encode_tool_fx(big), "a drag is one step");
        chk(during >= 1u && during <= 2u, "a drag does not flood the log");
        ExpandedAutoActionsEngine::test_log(std::wstring(3000, L'\x3042'));
        chk(ExpandedAutoActionsEngine::test_last_log_line().size() < 1152u && ExpandedAutoActionsEngine::test_last_log_line().back() == '\n', "a long log text is cut, with its line end");
    }
    // 13. The same dynamics as CSP keeps them in memory.
    {
        alignas(16) uint8_t holder[0x18]{}, fx[0x58]{}, curve[0x170]{};
        const auto* base = reinterpret_cast<const uint8_t*>(0x140000000ULL);
        const auto put = [](uint8_t* at, auto v) { std::memcpy(at, &v, sizeof(v)); };
        put(holder, reinterpret_cast<uintptr_t>(base) + 0x4B666E0ULL);
        put(holder + 8, &fx[0]);
        put(fx, reinterpret_cast<uintptr_t>(base) + 0x4D5B090ULL);
        put(fx + 0x08, 0x50u); put(fx + 0x0C, 0xF0u);
        put(fx + 0x14, 20); put(fx + 0x18, 100); put(fx + 0x1C, 500); put(fx + 0x20, 7); put(fx + 0x24, 0);
        put(fx + 0x28, &curve[0]); put(fx + 0x48, &curve[0]);
        put(curve, reinterpret_cast<uintptr_t>(base) + 0x4D26C38ULL);
        put(curve + 0x160, 3);
        const double pts[6] = { 0.0, 0.0, 0.5, 0.25, 1.0, 1.0 };
        std::memcpy(curve + 0x60, pts, sizeof(pts));
        ToolFx f{};
        chk(ExpandedAutoActionsEngine::test_read_tool_fx(base, holder, f) &&
            describe_tool_fx(f) == L"pen pressure = on, minimum 20%, curve with 3 points; velocity = on, minimum 7%, curve with 3 points" &&
            f.curve[0].xy[1][1] == 0.25, "read from CSP's own objects");
        put(curve + 0x160, 17);
        chk(!ExpandedAutoActionsEngine::test_read_tool_fx(base, holder, f), "a curve with an impossible count is not read");
        put(holder, reinterpret_cast<uintptr_t>(base) + 0x4B548F0ULL);
        chk(!ExpandedAutoActionsEngine::test_read_tool_fx(base, holder, f), "a plain number is not dynamics");
        for (const uint32_t id : { 0x3E9u, 0x3F3u, 0x3FDu, 0x411u, 0x41Bu, 0x70u, 0x43Au, 0x43Cu, 0x445u, 0x44Cu, 0x450u, 0x452u, 0x454u, 0x46Cu, 0x46Eu,
                                   0x2B03u, 0xC739u, 0xC74Du, 0xC761u, 0xC76Bu, 0xC3C0u, 0xC7BCu, 0xC7BEu }) {
            const std::wstring nm = tool_prop_display_name(id);
            chk(!nm.empty() && tool_fx_subject(nm) != nm, "every setting with dynamics has a name");
        }
    }
    // 14. The light table in the Animation cels palette: how the selected image is shown, and its colours.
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
    // 14b. Values as they are written, stored and checked.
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
    // 14. Pen dynamics on CSP's objects: everything is checked first, and a value CSP does not take leaves the old ones.
    {
        using E = ExpandedAutoActionsEngine;
        struct Fake {
            alignas(16) uint8_t tm[0x60]{}, mgr[0x1E0]{}, vdata[2][0x20]{}, head[2][0x30]{}, node[2][2][0x30]{}, holder[2][2][0x18]{},
                                fx[3][0x58]{}, curve[4][0x170]{};
            int  edits = 0, sets = 0, spare = 1;     // spare: the curve SetOn hands out next
            bool object = false, common = false, stubborn = false;
        };
        static Fake* s = nullptr;
        static constexpr uintptr_t kHolder = 0x1111u, kSettings = 0x2222u, kCurve = 0x3333u;
        const auto put = [](uint8_t* at, auto v) { std::memcpy(at, &v, sizeof(v)); };
        // Tool 0 is the current one with density (0x3FD) and size (0x3E9); tool 1 is the one before.
        const auto build = [&](Fake& k) {
            s = &k;
            put(k.tm + 0x40, &k.mgr[0]);
            put(k.mgr + 0xC0, &k.vdata[0][0]);
            put(k.mgr + 0xD0, &k.vdata[1][0]);
            for (int t = 0; t < 2; ++t) {
                put(k.vdata[t] + 0x08, &k.head[t][0]);
                k.head[t][0x19] = 1;
                put(k.head[t] + 0x08, &k.node[t][0][0]);
                for (int n = 0; n < 2; ++n) {
                    put(k.node[t][n] + 0x00, n == 0 ? &k.node[t][1][0] : &k.head[t][0]);
                    put(k.node[t][n] + 0x10, &k.head[t][0]);
                    put(k.node[t][n] + 0x20, n == 0 ? 0x3FDu : 0x3E9u);
                    put(k.node[t][n] + 0x28, &k.holder[t][n][0]);
                    put(k.holder[t][n], kHolder);
                    put(k.holder[t][n] + 0x08, &k.fx[t == 0 ? n : 2][0]);
                }
            }
            for (auto& f : k.fx) {
                put(f, kSettings);
                put(f + 0x0C, 0xF0u); put(f + 0x18, 100); put(f + 0x1C, 500);
            }
            for (auto& c : k.curve) put(c, kCurve);
        };
        E::ToolFxApi api{};
        api.holder_vt = kHolder; api.settings_vt = kSettings; api.curve_vt = kCurve;
        api.active_vdata  = [](void*, BoostSharedPtr* out, int32_t) -> void* { out->ptr = s->vdata[0]; return out; };
        api.object_target = [](void*, BoostSharedPtr* out) -> void* { out->ptr = s->object ? static_cast<void*>(s->vdata[1]) : nullptr; return out; };
        api.effector      = [](void*, int32_t pid, BoostSharedPtr*, BoostSharedPtr* out) -> int32_t {
            if (pid != 0x3FD) return 0;
            out->ptr = s->fx[s->common ? 2 : 0];
            return 1;
        };
        api.edited = [](void*, int32_t, int32_t) { ++s->edits; };
        api.set_on = [](void* f, uint32_t source, int32_t on) {
            ++s->sets;
            auto* p = static_cast<uint8_t*>(f);
            uint32_t v = 0;
            std::memcpy(&v, p + 8, 4);
            v = on ? (v | source) : (v & ~source);
            std::memcpy(p + 8, &v, 4);
            const int i = source == kFxPressure ? 0 : source == kFxTilt ? 1 : source == kFxVelocity ? 2 : -1;
            void* have = nullptr;
            if (i < 0 || !on) return;
            std::memcpy(&have, p + 0x28 + 0x10 * i, 8);
            if (!have) { have = s->curve[s->spare++]; std::memcpy(p + 0x28 + 0x10 * i, &have, 8); }
        };
        api.set_minimum = [](void* f, uint32_t source, int32_t v) -> int32_t {
            const int32_t took = std::clamp(v, 0, s->stubborn && source == kFxVelocity ? 3 : 100);
            const size_t at = source == kFxPressure ? 0x14 : source == kFxTilt ? 0x18 : source == kFxVelocity ? 0x20 : 0x24;
            std::memcpy(static_cast<uint8_t*>(f) + at, &took, 4);
            return took == v;
        };
        api.set_maximum = [](void* f, uint32_t, int32_t v) -> int32_t { std::memcpy(static_cast<uint8_t*>(f) + 0x1C, &v, 4); return 1; };
        api.set_points  = [](void* c, int32_t n, const double* xy) {
            std::memcpy(static_cast<uint8_t*>(c) + 0x160, &n, 4);
            std::memcpy(static_cast<uint8_t*>(c) + 0x60, xy, static_cast<size_t>(n) * 16u);
        };
        api.has_preview     = [](int32_t) -> int32_t { return 0; };
        api.refresh_preview = [](void*) {};

        ToolFx want{};
        want.on = kFxPressure | kFxVelocity;
        want.pressure_min = 20; want.velocity_min = 7;
        for (const int i : { 0, 2 }) {
            want.curve[i].count = 3;
            want.curve[i].xy[1][0] = 0.5; want.curve[i].xy[1][1] = 0.25; want.curve[i].xy[2][0] = 1.0; want.curve[i].xy[2][1] = 1.0;
        }
        const auto apply = [&](Fake& k, uint32_t pid = 0x3FDu) { const wchar_t* w = E::apply_tool_fx_seh(api, k.tm, pid, want); return std::wstring(w ? w : L""); };
        const auto untouched = [&](const Fake& k) { return k.sets == 0 && k.edits == 0; };
        {
            Fake k{}; build(k);
            ToolFx now{};
            chk(apply(k).empty() && k.edits == 1, "the tool gets the dynamics and is told once");
            chk(E::read_tool_fx_settings_seh(kSettings, kCurve, k.fx[0], now) && !tool_fx_difference(want, now), "and holds them");
            chk(apply(k).empty() && k.edits == 1, "the same values again change nothing");
        }
        { Fake k{}; build(k); k.object = true; chk(apply(k).find(L"object is selected") != std::wstring::npos && untouched(k), "not while an object is edited"); }
        { Fake k{}; build(k); chk(apply(k, 0x43Au).find(L"no such setting") != std::wstring::npos && untouched(k), "not on a tool without the setting"); }
        { Fake k{}; build(k); k.common = true; chk(apply(k).find(L"shared by all tools") != std::wstring::npos && untouched(k), "not on the setting all tools share"); }
        { Fake k{}; build(k); put(k.holder[1][0] + 0x08, &k.fx[0][0]);
          chk(apply(k).find(L"another tool") != std::wstring::npos && untouched(k), "not on settings another tool holds"); }
        { Fake k{}; build(k); put(k.holder[0][1] + 0x08, &k.fx[0][0]);
          chk(apply(k).find(L"another tool or setting") != std::wstring::npos && untouched(k), "not on settings another setting of the tool holds"); }
        { Fake k{}; build(k); put(k.fx[0] + 0x28, &k.curve[0][0]); put(k.fx[1] + 0x38, &k.curve[0][0]);
          chk(apply(k).find(L"another tool or setting") != std::wstring::npos && untouched(k), "not on a shared curve"); }
        { Fake k{}; build(k); put(k.fx[0] + 0x28, &k.curve[0][0]); put(k.curve[0], uintptr_t{ 5 });
          chk(apply(k).find(L"unknown kind") != std::wstring::npos && untouched(k), "not on a curve of another type"); }
        { Fake k{}; build(k); put(k.fx[0] + 0x0C, 0x80u); chk(apply(k).find(L"does not offer") != std::wstring::npos && untouched(k), "not when the tool lacks the source"); }
        {
            Fake k{}; build(k);
            want.random_min = -30;
            chk(apply(k).find(L"no negative minimum") != std::wstring::npos && untouched(k), "a negative random minimum only where CSP keeps it");
            want.random_min = 0;
        }
        {
            Fake k{}; build(k); k.stubborn = true;
            put(k.fx[0] + 0x14, 55);
            ToolFx was{}, now{};
            (void)E::read_tool_fx_settings_seh(kSettings, kCurve, k.fx[0], was);
            const std::wstring why = apply(k);
            chk(why.find(L"did not take a value; the old ones are back") != std::wstring::npos && k.edits == 1, "a value CSP changes is a failure");
            chk(E::read_tool_fx_settings_seh(kSettings, kCurve, k.fx[0], now) && !tool_fx_difference(was, now) && now.on == 0u, "and nothing of it stays");
        }
        ToolFx other = want;
        chk(!tool_fx_difference(want, other), "equal");
        other.curve[2].xy[1][1] = 0.26;
        chk(std::wstring(tool_fx_difference(want, other)) == L"velocity", "one curve point differs");
        other = want; other.offered = kFxPressure;
        chk(tool_fx_difference(want, other) != nullptr, "a source that is wanted but not offered differs");
        want.on = kFxPressure;
        chk(!tool_fx_difference(want, other), "one that is neither wanted nor offered does not");
    }
    // 15. An action that sets dynamics or the light table waits for the end of a stroke.
    {
        using E = ExpandedAutoActionsEngine;
        static bool down = false, tail = false;
        auto waiting = std::make_unique<E>();
        waiting->set_toast_enabled(false);
        TurboCustomActionCallbacks cbs{};
        cbs.is_drawing_fn = [](bool just_ended_too) { return down || (just_ended_too && tail); };
        waiting->set_custom_callbacks(cbs);
        const auto step = [](Kind k, const wchar_t* lhs, const wchar_t* rhs) { ActionBlock b{}; b.kind = k; b.lhs = lhs; b.op = L"="; b.rhs = rhs; return b; };
        std::vector<ExpandedAutoAction> list(4);
        list[0].name = L"Light table"; list[0].skip_on_error = true;
        list[0].blocks = { step(Kind::SetVar, L"a", L"1"), step(Kind::SetState, L"lighttable.opacity", L"40") };
        list[1].name = L"Plain";    list[1].blocks = { step(Kind::SetVar, L"b", L"2") };
        list[2].name = L"Caller";   list[2].blocks = { step(Kind::CallSubAction, L"light TABLE", L"") };
        list[3].name = L"Variable"; list[3].blocks = { step(Kind::SetState, L"tool.prop.0x3FD", L"$saved") };
        chk(E::action_needs_idle_pen(list[0], list) && !E::action_needs_idle_pen(list[1], list) && E::action_needs_idle_pen(list[2], list) &&
            E::action_needs_idle_pen(list[3], list), "which actions wait");
        chk(!E::step_needs_idle_pen(step(Kind::SetState, L"tool.prop.0x3FC", L"50")) && !E::step_needs_idle_pen(step(Kind::SetState, L"tool.brush_size", L"$x")) &&
            E::step_needs_idle_pen(step(Kind::SetState, L"tool.prop.0x3FD", L"fx:1:00")), "ordinary settings run as before");
        waiting->test_set_actions(list);

        const auto ran = [](size_t from) {
            std::string out;
            for (const auto& l : E::test_log_from(from)) {
                const size_t at = l.find("[RUN_START] ");
                if (at != std::string::npos) out += l.substr(at + 12, l.find('\n') - at - 12) + "|";
            }
            return out;
        };
        size_t from = E::test_log_lines();
        down = true;
        chk(waiting->run_action_by_index(2) == 0u && waiting->run_action_by_index(0) == 0u && waiting->run_action_by_index(2) == 0u &&
            waiting->runs_wait_for_stroke() && waiting->test_waiting_runs() == 2u, "asked for twice in a stroke it waits once");
        (void)waiting->run_action_by_index(1);
        chk(ran(from) == "Plain|", "an action without such steps runs at once");
        waiting->test_stroke_timer();
        chk(ran(from) == "Plain|", "nothing starts while the pen is down");
        down = false; tail = true;
        waiting->test_stroke_timer();
        chk(ran(from) == "Plain|", "nor in the moment after");
        tail = false;
        waiting->test_stroke_timer();
        waiting->test_stroke_timer();
        chk(ran(from) == "Plain|Caller|Light table|" && !waiting->runs_wait_for_stroke(), "then each starts once, in the order asked for");
        from = E::test_log_lines();
        (void)waiting->run_action_by_index(0);
        chk(ran(from) == "Light table|", "without a stroke it starts at once");
        from = E::test_log_lines();
        down = true;
        (void)waiting->run_action_by_index(0);
        list[0].name = L"Another";
        waiting->test_set_actions(list);
        down = false;
        waiting->test_stroke_timer();
        chk(ran(from).empty() && !waiting->runs_wait_for_stroke(), "an action that was replaced meanwhile does not start");
        down = true;
        (void)waiting->run_action_by_index(0);
        waiting->drop_waiting_runs();
        down = false;
        waiting->test_stroke_timer();
        chk(ran(from).empty(), "Stock Mode forgets what waits");
        std::vector<E::WaitingRun> q;
        E::WaitingRun key_down{}, key_up{};
        key_down.has_key = key_up.has_key = true; key_down.key.state = L"down"; key_up.key.state = L"up";
        E::add_waiting_run(q, key_down); E::add_waiting_run(q, key_up); E::add_waiting_run(q, key_down);
        chk(q.size() == 2u && q[0].key.state == L"down" && q[1].key.state == L"up", "a key's down and up are two starts");
        down = true;
        std::wstring why;
        chk(!waiting->test_write_state(L"lighttable.opacity", L"40", why) && why.find(L"stroke") != std::wstring::npos, "a write itself refuses during a stroke");
        down = false;
    }
    // 16. The light table step says it worked only when the same layer shows it.
    {
        using E = ExpandedAutoActionsEngine;
        E::LightTableReq r{};
        E::LightTablePod before{}, after{};
        std::wstring said;
        (void)E::parse_light_table_request(L"lighttable.opacity", L"100", r); // what a pod that was never filled shows
        before.canvas = &before; before.layer = &before; before.uuid = { 1u, 2u };
        chk(E::light_table_outcome(before, {}, r, 1u, 1u, said).find(L"read back") != std::wstring::npos && said.empty(), "defaults are no answer");
        after = before;
        chk(E::light_table_outcome(before, after, r, 1u, 1u, said).empty() && said == L"checked on the current layer", "one layer");
        chk(E::light_table_outcome(before, after, r, 3u, 3u, said).empty() && said == L"checked on 3 selected layers", "several layers");
        chk(E::light_table_outcome(before, after, r, 3u, 2u, said).find(L"Only 2 of 3") == 0 && said.empty(), "a locked one among them");
        after.uuid.hi = 3u;
        chk(E::light_table_outcome(before, after, r, 1u, 1u, said).find(L"another layer") != std::wstring::npos, "another layer is no answer");
        after = before; after.opacity_pct = 40;
        chk(!E::light_table_outcome(before, after, r, 1u, 0u, said).empty(), "the old value is a failure");
        (void)E::parse_light_table_request(L"lighttable.overall_opacity", L"50", r);
        after = {};
        chk(!E::light_table_outcome(before, after, r, 0u, 0u, said).empty(), "the canvas must be read as well");
        after.canvas = &before;
        chk(E::light_table_outcome(before, after, r, 0u, 0u, said).empty() && said == L"checked on the canvas", "overall opacity needs no layer");
    }
    if (fails == 0) std::printf("  [PASS] Actions+ recording\n");
    return fails;
}

} // namespace actions_recording_tests
