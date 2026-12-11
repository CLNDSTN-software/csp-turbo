# CSP-Turbo Migration Report: `5.1.5.0` -> `5.2.1.0`

- **Target EXE:** `C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe`
- **Target SHA-256:** `7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7`
- **PE TimeDateStamp:** `0x6B0FC145`
- **Total Unique RVAs:** 283

## Summary
- **EXACT:** 128
- **PROLOGUE_CHANGED:** 25
- **NEEDS_REVIEW:** 17
- **PROLOGUE_UNSAFE:** 2
- **MISSING:** 111

## Hooked Functions Needing Action (PROLOGUE_CHANGED / PROLOGUE_UNSAFE / MISSING / NEEDS_REVIEW) (52)

| Status | Hook / Ref | Old RVA | New RVA | Method | Notes |
|---|---|---|---|---|---|
| `PROLOGUE_CHANGED` | `URApp::ApplyWorkspace` | `0x317920` | `0x2773C0` | `sig_local` | install len=14 |
| `PROLOGUE_CHANGED` | `URAutoRecoverySaver::OnTimer` | `0x5E0D70` | `0x52E7C0` | `sig_fuzzy_ties=1` | install len=15 |
| `PROLOGUE_CHANGED` | `PasteLayersFromVector` | `0x8103D0` | `0x84C340` | `sig_local` | install len=15 |
| `MISSING` | `URLayerOrderView::SetCachedCur` | `0xAF63D0` | `-` | `none` |  |
| `NEEDS_REVIEW` | `URPreferenceDialog::DoModal` | `0xDC74C0` | `0xDDE4B0` | `sig_fuzzy_ties=1` | unchanged len=16 |
| `PROLOGUE_CHANGED` | `URPreferenceDialog::LayoutAndInit` | `0xDC81D0` | `0xD9CAF0` | `sig_local` | install len=14 |
| `NEEDS_REVIEW` | `RTDynamicCastNotifyLoop` | `0x11444E0` | `0x10DFD20` | `sig_fuzzy_ties=1` | unchanged len=15 |
| `PROLOGUE_CHANGED` | `UIWidget::IsTreeVisible` | `0x19CFD90` | `0x19F3EE0` | `sig_local` | install len=14 |
| `PROLOGUE_CHANGED` | `DrawOverlayIntLine` | `0x1AE4080` | `0x1B5A600` | `sig_local` | install len=18 |
| `PROLOGUE_UNSAFE` | `DrawOverlayLine` | `0x1AE4730` | `0x1B6FAF0` | `sig_local` | branch_or_unsupported_rip_in_prologue |
| `PROLOGUE_CHANGED` | `DrawOverlayPixel` | `0x1AE6B10` | `0x1AC6950` | `sig_fuzzy_ties=1` | install len=15 |
| `PROLOGUE_CHANGED` | `InvalidateRectInner` | `0x1B4EBB5` | `0x1B6F5A5` | `sig_local` | install_reloc_rip_mov_rax len=14 |
| `PROLOGUE_CHANGED` | `GDITextRenderInner` | `0x1B69C59` | `0x1B89071` | `sig_local` | install len=18 |
| `PROLOGUE_CHANGED` | `GDITextMeasure` | `0x1B6A1F0` | `0x1B896A0` | `sig_local` | install_reloc_rip_mov_rax len=20 |
| `MISSING` | `PWUndoModel::NotifySingle` | `0x1BD0C90` | `-` | `none` |  |
| `NEEDS_REVIEW` | `PWUndoModel::NotifyBatch` | `0x1BD0E80` | `0x1BEDC40` | `sig_fuzzy_ties=1` | unchanged len=14 |
| `PROLOGUE_CHANGED` | `ScopedLock::Ctor` | `0x20F9E20` | `0x21908B0` | `sig_local` | install_reloc_rip_mov_rax len=17 |
| `PROLOGUE_CHANGED` | `VirtualAllocWrap` | `0x20FD360` | `0x2193E20` | `caller_graph` | install len=17 |
| `MISSING` | `VirtualFreeWrap` | `0x20FD380` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `PWFile::CreateFileW_Wrapper` | `0x20FDD20` | `0x21B32A0` | `sig_fuzzy_ties=1` | install len=15 |
| `PROLOGUE_CHANGED` | `CompositeLayerStackIntoOffscreen` | `0x250FF30` | `0x25B1540` | `sig_fuzzy_ties=1` | install len=21 |
| `PROLOGUE_CHANGED` | `Render3DLayerPreview` | `0x25D5690` | `0x260A950` | `sig_local` | install len=21 |
| `PROLOGUE_CHANGED` | `PWFloodFill::Execute` | `0x26D0ED0` | `0x2629DB0` | `sig_fuzzy_ties=1` | install len=18 |
| `MISSING` | `Rebuild3DSpecialLayerIndex` | `0x2A70A80` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `PWToolManager::SelectSubTool` | `0x2A93DF0` | `0x2AB7E30` | `sig_local` | install len=15 |
| `MISSING` | `CanvasView::GetScale` | `0x2AA2360` | `-` | `none` |  |
| `NEEDS_REVIEW` | `CanvasView::SetRotationCore` | `0x2AAD610` | `0x2AECAC0` | `sig_fuzzy_ties=1` | unchanged len=15 |
| `PROLOGUE_CHANGED` | `CanvasView::SetZoomCore` | `0x2AAF840` | `0x2BB1E90` | `sig_fuzzy_ties=1` | install len=14 |
| `NEEDS_REVIEW` | `PWTimeLineLayoutView::Draw` | `0x2D553D0` | `0x2E05500` | `sig_fuzzy_ties=3` | unchanged len=21 |
| `NEEDS_REVIEW` | `PWTimeLinePlayer::dtor` | `0x30637F0` | `0x1BAC610` | `sig_fuzzy_ties=1` | unchanged len=15 |
| `MISSING` | `PWTimeLinePlayer::Start` | `0x3063F20` | `-` | `none` |  |
| `MISSING` | `PWTimeLinePlayer::OnTimerTick` | `0x3064500` | `-` | `none` |  |
| `MISSING` | `RotateTool::MouseDrag` | `0x30C2DB0` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `PWOffscreen::MarkRectDirty` | `0x33BF290` | `0x34560D0` | `sig_local` | install len=14 |
| `MISSING` | `PWOffscreen::BoundsScan` | `0x33C29D0` | `-` | `none` |  |
| `MISSING` | `DrawLineAlphaZero` | `0x33CE760` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `PWOffscreen::CompositeRect` | `0x33CEEF0` | `0x346EA50` | `sig_local` | install len=14 |
| `PROLOGUE_CHANGED` | `PWOffscreen::UniformTileCheck` | `0x33D6CD0` | `0x3468820` | `sig_local` | install len=15 |
| `PROLOGUE_CHANGED` | `TileIterator::Init` | `0x33EBF00` | `0x347E410` | `sig_local` | install len=16 |
| `MISSING` | `FillTileSubRect` | `0x341B6E0` | `-` | `none` |  |
| `NEEDS_REVIEW` | `ViewportBilinear4Px` | `0x3424790` | `0x34B63F0` | `sig_fuzzy_ties=1` | unchanged len=16 |
| `PROLOGUE_UNSAFE` | `TileEntry::UnlockWrite` | `0x343DEB0` | `0x34D1780` | `sig_local` | branch_or_unsupported_rip_in_prologue |
| `NEEDS_REVIEW` | `TileSlabBlock::LockSlot` | `0x3458940` | `0x34EBCD0` | `sig_fuzzy_ties=1` | unchanged len=15 |
| `MISSING` | `PWZLibSwapCompressor::Compress` | `0x345CF00` | `-` | `none` |  |
| `MISSING` | `PWZLibSwapCompressor::Decompress` | `0x345CF90` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `SQLite_winAccess` | `0x3469970` | `0x35040D0` | `sig_local` | install_reloc_rip_mov_rax len=19 |
| `MISSING` | `sqlite3_open_v2` | `0x34983C0` | `-` | `none` |  |
| `MISSING` | `PWDBSQLiteChunk::Close` | `0x3B476C0` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `PWDBSQLiteChunk::ReadChunkSlot` | `0x3B4B060` | `0x3BC3F90` | `sig_local` | install len=14 |
| `MISSING` | `RendererSimple::ResizeFBO` | `0x3EF3830` | `-` | `none` |  |
| `MISSING` | `RendererMain::ResizeFBO` | `0x3EF54A0` | `-` | `none` |  |
| `PROLOGUE_CHANGED` | `PWLegacyUXWindowSurfaceImpl::Draw` | `0x40BA560` | `0x40A20D0` | `sig_local` | install len=14 |

## Non-Hooked Helper/Global RVAs Needing Review or Missing (103)

| Status | Hook / Ref | Old RVA | New RVA | Method | Notes |
|---|---|---|---|---|---|
| `MISSING` | `paste_folder_turbo.hpp:137` | `0x18F010` | `-` | `none` |  |
| `MISSING` | `ux_d2d_cache.hpp:51` | `0x6D3090` | `-` | `none` |  |
| `MISSING` | `ux_d2d_cache.hpp:52` | `0x738EF0` | `-` | `none` |  |
| `MISSING` | `turbo_renderer.hpp:699` | `0x7FC260` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:328` | `0x877CB0` | `-` | `none` |  |
| `MISSING` | `freeze_killers_v27.hpp:107` | `0x8A14C0` | `-` | `none` |  |
| `MISSING` | `ux_d2d_cache.hpp:53` | `0x8A14F0` | `-` | `none` |  |
| `MISSING` | `auto_tool_switch.hpp:645` | `0xB613B0` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:934` | `0xDB3420` | `-` | `none` |  |
| `MISSING` | `turbo_preferences_ui.hpp:49` | `0xDF4140` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:935` | `0xFAB410` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:330` | `0xFAB430` | `-` | `none` |  |
| `MISSING` | `turbo_preferences_ui.hpp:51` | `0x19C9AC0` | `-` | `none` |  |
| `MISSING` | `timeline_temp_loop.hpp:70` | `0x19CD130` | `-` | `none` |  |
| `MISSING` | `timeline_temp_loop.hpp:72` | `0x19D0EB0` | `-` | `none` |  |
| `NEEDS_REVIEW` | `turbo_features_panel.hpp:333` | `0x19D1600` | `0x1A72010` | `sig_fuzzy_ties=1` |  |
| `MISSING` | `turbo_features_panel.hpp:319` | `0x19E5840` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:938` | `0x1A24760` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:332` | `0x1A248E0` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:319` | `0x1A24900` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:326` | `0x1A39F00` | `-` | `none` |  |
| `NEEDS_REVIEW` | `turbo_features_panel.hpp:331` | `0x1A3B440` | `0x1A6FDB0` | `sig_fuzzy_ties=1` |  |
| `NEEDS_REVIEW` | `turbo_features_panel.hpp:327` | `0x1A3B4E0` | `0x1A0CE30` | `sig_fuzzy_ties=1` |  |
| `NEEDS_REVIEW` | `turbo_features_panel.hpp:326` | `0x1A3B670` | `0x1A0CE30` | `sig_fuzzy_ties=1` |  |
| `MISSING` | `turbo_features_panel.hpp:324` | `0x1A41DD0` | `-` | `none` |  |
| `MISSING` | `turbo_features_panel.hpp:329` | `0x1A75160` | `-` | `none` |  |
| `MISSING` | `turbo_features_panel.hpp:332` | `0x1A88AC0` | `-` | `none` |  |
| `MISSING` | `turbo_features_panel.hpp:325` | `0x1AADD40` | `-` | `none` |  |
| `MISSING` | `ux_d2d_cache.hpp:54` | `0x1B0EF00` | `-` | `none` |  |
| `MISSING` | `dllmain.cpp:5393` | `0x1B4E7F0` | `-` | `none` |  |
| `MISSING` | `ui_turbo_engines.hpp:641` | `0x1B689A0` | `-` | `none` |  |
| `MISSING` | `ui_turbo_engines.hpp:218` | `0x1E27B60` | `-` | `none` |  |
| `MISSING` | `ui_turbo_engines.hpp:219` | `0x1E288B0` | `-` | `none` |  |
| `MISSING` | `auto_tool_switch.hpp:643` | `0x2026BE0` | `-` | `none` |  |
| `MISSING` | `playback_scrub_turbo.hpp:124` | `0x20C7320` | `-` | `none` |  |
| `MISSING` | `freeze_killers_v27.hpp:108` | `0x20EB3F0` | `-` | `none` |  |
| `MISSING` | `file_load_turbo.hpp:93` | `0x20F74C0` | `-` | `none` |  |
| `MISSING` | `file_load_turbo.hpp:92` | `0x20F87B0` | `-` | `none` |  |
| `MISSING` | `file_load_turbo.hpp:90` | `0x20F87E0` | `-` | `none` |  |
| `MISSING` | `dllmain.cpp:5367` | `0x20F9F10` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:604` | `0x210CB40` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:603` | `0x210CB50` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:602` | `0x210CB60` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:592` | `0x22A1260` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:600` | `0x22A15E0` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:593` | `0x22A2550` | `-` | `none` |  |
| `NEEDS_REVIEW` | `composite_tile_cache.hpp:598` | `0x22C5C70` | `0x23BF410` | `sig_fuzzy_ties=18` |  |
| `NEEDS_REVIEW` | `composite_tile_cache.hpp:597` | `0x22D9790` | `0x23BF410` | `sig_fuzzy_ties=24` |  |
| `NEEDS_REVIEW` | `composite_tile_cache.hpp:596` | `0x22D99B0` | `0x23BF410` | `sig_fuzzy_ties=24` |  |
| `MISSING` | `composite_tile_cache.hpp:599` | `0x24D7E30` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:1472` | `0x26B7290` | `-` | `none` |  |
| `MISSING` | `auto_tool_switch.hpp:642` | `0x2A83530` | `-` | `none` |  |
| `MISSING` | `auto_tool_switch.hpp:607` | `0x2A86C80` | `-` | `none` |  |
| `MISSING` | `smooth_viewport.hpp:194` | `0x2AA1610` | `-` | `none` |  |
| `NEEDS_REVIEW` | `smooth_viewport.hpp:195` | `0x2AAD880` | `0x2B5B780` | `sig_fuzzy_ties=1` |  |
| `MISSING` | `auto_tool_switch.hpp:644` | `0x2AFFDE0` | `-` | `none` |  |
| `MISSING` | `playback_scrub_turbo.hpp:119` | `0x3063D50` | `-` | `none` |  |
| `MISSING` | `csp_smart_fill.hpp:104` | `0x33BF710` | `-` | `none` |  |
| `MISSING` | `turbo_features_panel.hpp:343` | `0x33C05F0` | `-` | `none` |  |
| `MISSING` | `csp_smart_fill.hpp:103` | `0x33C0AA0` | `-` | `none` |  |
| `MISSING` | `csp_smart_fill.hpp:101` | `0x33C1EE0` | `-` | `none` |  |
| `MISSING` | `csp_smart_fill.hpp:102` | `0x33C2050` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:320` | `0x33C3390` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:1470` | `0x33C3AB0` | `-` | `none` |  |
| `MISSING` | `canvas_mt_turbo.hpp:321` | `0x33C3BD0` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:943` | `0x33C8750` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:941` | `0x33C87B0` | `-` | `none` |  |
| `NEEDS_REVIEW` | `ui_turbo_engines.hpp:649` | `0x33C89B0` | `0x3400780` | `sig_fuzzy_ties=1` |  |
| `MISSING` | `composite_tile_cache.hpp:590` | `0x33EC0E0` | `-` | `none` |  |
| `MISSING` | `dllmain.cpp:5061` | `0x343DB90` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:1792` | `0x343DC50` | `-` | `none` |  |
| `MISSING` | `file_load_turbo.hpp:85` | `0x3469BB0` | `-` | `none` |  |
| `MISSING` | `dllmain.cpp:226` | `0x43EC3A0` | `-` | `none` |  |
| `MISSING` | `dllmain.cpp:439` | `0x43EC7C8` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:271` | `0x43ED1D0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:272` | `0x43ED238` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:273` | `0x43ED290` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:274` | `0x43ED3B0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:275` | `0x43ED410` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:276` | `0x43ED418` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:277` | `0x43ED460` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:278` | `0x43ED488` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:279` | `0x43ED4C8` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:280` | `0x43ED4F8` | `-` | `none` |  |
| `MISSING` | `turbo_features_panel.hpp:338` | `0x4595408` | `-` | `none` |  |
| `MISSING` | `running_file_history.hpp:62` | `0x460BC40` | `-` | `none` |  |
| `MISSING` | `composite_tile_cache.hpp:83` | `0x4657EF0` | `-` | `none` |  |
| `MISSING` | `timeline_temp_loop.hpp:77` | `0x51C456C` | `-` | `none` |  |
| `MISSING` | `ui_turbo_engines.hpp:220` | `0x51D6850` | `-` | `none` |  |
| `MISSING` | `ui_turbo_engines.hpp:221` | `0x5238688` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:1469` | `0x55B17F0` | `-` | `none` |  |
| `MISSING` | `timeline_temp_loop.hpp:76` | `0x55D8F94` | `-` | `none` |  |
| `MISSING` | `playback_scrub_turbo.hpp:125` | `0x56279D0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:288` | `0x5640C20` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:289` | `0x5640CD0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:290` | `0x5640DA0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:291` | `0x5641968` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:292` | `0x5641988` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:293` | `0x56419E8` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:294` | `0x5643878` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:295` | `0x5643890` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:296` | `0x56438E8` | `-` | `none` |  |
| `MISSING` | `dllmain.cpp:5173` | `0x5800000` | `-` | `none` |  |
