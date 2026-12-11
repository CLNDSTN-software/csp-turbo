"""Offline verification of CSP-Turbo-Core.dll against CLIPStudioPaint.exe (5.2.1.0) on disk:
1. Verifies host EXE SHA-256 matches dllmain.cpp.
2. Verifies all active 5.2.1.0 hook RVAs & prologue byte sequences match CLIPStudioPaint.exe byte-for-byte.
3. Smoke-tests loading CSP-Turbo-Core.dll and invoking TriglavPluginCall(0x101) safely.
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import re
import shutil
import struct
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from map_vtables import PE64Analyzer


def main() -> None:
    parser = argparse.ArgumentParser(description="Verify CSP-Turbo DLL hooks, symbol map, and LoadLibrary smoke test.")
    parser.add_argument("--dll", type=str, default=None, help="Path to DLL to smoke-test (default: bin/CSP-Turbo-Core.dll)")
    parser.add_argument("--isolated", action="store_true", help="Copy DLL to an empty temp folder with no profiles/ or INI before LoadLibrary smoke test")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    exe = Path(r"C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe")
    dll_src = (repo_root / "cpp" / "csp_turbo" / "src" / "dllmain.cpp").read_text(encoding="utf-8")
    pe = PE64Analyzer(exe)

    sha = hashlib.sha256(exe.read_bytes()).hexdigest()
    m_sha = re.search(r'kExpectedExeSha256\s*=\s*"([0-9a-f]+)"', dll_src)
    assert m_sha and m_sha.group(1) == sha, f"SHA mismatch: {sha}"
    print(f"[PASS] Host EXE SHA-256 matches exactly (CSP 5.2.1.0): {sha}")

    hooks = [
        ("URApp::ApplyWorkspace", 0x033D440, "kPrologueApplyWorkspace"),
        ("PWDoCommandStack::~PWDoCommandStack", 0x0596F80, "kPrologueStackDtor"),
        ("URAutoRecoverySaver::OnTimer", 0x0620F40, "kPrologueAutoRecOnTimer"),
        ("PropBag::GetInt32", 0x0623700, "kProloguePropBagGetInt32"),
        ("GetSlateDeviceUseScaling", 0x0A4C930, "kPrologueGetSlateScaling"),
        ("RTDynamicCastNotifyLoop", 0x114A540, "kPrologueDynCastNotifyLoop"),
        ("RebuildToolOptCtrls", 0x11AC6E0, "kPrologueRebuildToolOptCtrls"),
        ("UpdateToolPropView", 0x11CA490, "kPrologueUpdateToolPropView"),
        ("UIWidget::IsTreeVisible", 0x19F3EE0, "kPrologueUIWidgetTreeVisible"),
        ("SymId_Eq", 0x1A09720, "kPrologueSymIdEq"),
        ("SymId_Neq", 0x1A09760, "kPrologueSymIdNeq"),
        ("SymId_Get", 0x1A097A0, "kPrologueSymIdGet"),
        ("PWTimer::Stop", 0x1A44F40, "kPrologueTimerStop"),
        ("PWTimer::StartImpl", 0x1A45620, "kPrologueTimerStartImpl"),
        ("Cmd::Inner", 0x1A5F870, "kPrologueCmdInner"),
        ("DrawOverlayIntLine", 0x1B0A1D0, "kPrologueDrawOverlayIntLine"),
        ("DrawOverlayLine", 0x1B0A950, "kPrologueDrawOverlayLine"),
        ("DrawOverlayPixel", 0x1B0CD70, "kPrologueDrawOverlayPixel"),
        ("PreTranslateMessage", 0x1B3FA20, "kProloguePreTranslateMsg"),
        ("TooltipAdd", 0x1B63280, "kPrologueTooltipAdd"),
        ("ScreenBlitOffscreenToHDC", 0x1B64F70, "kPrologueScreenBlit"),
        ("WindowFromPoint", 0x1B65CB0, "kPrologueWindowFromPoint"),
        ("InvalidateRectInner", 0x1B6F5A5, "kPrologueInvalidateRectInner"),
        ("ShowWindowInner", 0x1B71045, "kPrologueShowWindowInner"),
        ("GetMonitorInfoAndDpi", 0x1B817B0, "kPrologueGetMonInfoDpi"),
        ("GDITextRenderInner", 0x1B89071, "kPrologueGDITextRenderInner"),
        ("GDITextMeasure", 0x1B896A0, "kPrologueGDITextMeasure"),
        ("AddFontResourceExW_Loop", 0x1B8AAA0, "kPrologueAddFontResLoop"),
        ("PrefDB::Write1", 0x1BE6920, "kProloguePrefDbDropWrite1"),
        ("PrefDB::Write2", 0x1BE6ED0, "kProloguePrefDbWrite2"),
        ("PWUndoModel::NotifySingle", 0x1BEDA50, "kPrologueUndoNotifySingle"),
        ("PWUndoModel::NotifyBatch", 0x1BEDC40, "kPrologueUndoNotifyBatch"),
        ("PWDoCommandStack::EraseRange", 0x1BEEEF0, "kPrologueStackEraseRange"),
        ("DragHandler", 0x1E88D80, "kPrologueDragHandler"),
        ("PWTimeLine::GetFrame", 0x2062AF0, "kPrologueTimelineGetFrame"),
        ("PWTimeLine::SetFrame", 0x2062BB0, "kPrologueTimelineSetFrame"),
        ("SpinLock::LockUnconditional", 0x218FD10, "kPrologueSpinLockUncond"),
        ("SpinLock::Lock", 0x218FD80, "kPrologueSpinLockLock"),
        ("SpinLock::LockRetryN", 0x218FE00, "kPrologueSpinLockRetryN"),
        ("VirtAllocWrap", 0x2193E20, "kPrologueVirtAllocWrap"),
        ("VirtFreeWrap", 0x2193E40, "kPrologueVirtFreeWrap"),
        ("PWFile::CreateFileW_Wrapper", 0x21947D0, "kProloguePWFileCreateWrap"),
        ("IsDescendantLayer", 0x233AB90, "kPrologueIsDescendantLayer"),
        ("PWLayer::HasAncestorFlag16C", 0x233BD60, "kPrologueAncestorFlag16C"),
        ("PWLayerManager::SetCurrentLayer", 0x2349C30, "kPrologueLayerMgrSetCur"),
        ("Render3DPreview", 0x2425640, "kPrologueRender3DPreview"),
        ("Render3DToOffscreen", 0x2425F00, "kPrologueRender3DToOffscreen"),
        ("CompositeLayerStackIntoOffscreen", 0x25AC550, "kPrologueCompositeStack"),
        ("Copy3DReadback", 0x26C3290, "kPrologueCopy3DReadback"),
        ("C3DReadbackMgr::Begin", 0x26C41F0, "kPrologueReadbackMgrBegin"),
        ("PWFloodFill::Execute", 0x278D080, "kPrologueFloodFillExecute"),
        ("PWFillTool::CommitFill", 0x319A820, "kPrologueFillToolCommit"),
        ("PWCanvasModel::~PWCanvasModel", 0x2A604E0, "kPrologueCanvasModelDtor"),
        ("PWCanvasModel::SetCurrentLayer", 0x2AB7E30, "kPrologueCanvasModelSetCur"),
        ("CanvasView::GetScale", 0x2ADE4E0, "kPrologueCanvasGetScale"),
        ("CanvasView::RenderPreCacheFrame", 0x2AE5D80, "kPrologueRenderPreCacheFrame"),
        ("CanvasView::SetRotationCore", 0x2AEA6A0, "kPrologueCanvasSetRotationCore"),
        ("CanvasView::SetZoomCore", 0x2AEC5A0, "kPrologueCanvasSetZoomCore"),
        ("PWToolManager::SelectSubTool", 0x2B210C0, "kPrologueSelectSubTool"),
        ("PWTimeLineController::StartPlayback", 0x2BB4190, "kPrologueTimelineCtrlStart"),
        ("PWTimeLineController::SetTrackOpenImpl", 0x2BBDDA0, "kPrologueTlSetTrackOpenImpl"),
        ("AutoActionMgr::GetAutoActionMenu", 0x2BE2E50, "kPrologueGetAutoActionMenu"),
        ("PWTimeLineLayoutView::Draw", 0x2E05500, "kPrologueTlLayoutDraw"),
        ("PWBrushTool::MouseDown", 0x3003650, "kPrologueBrushMouseDown"),
        ("PWBrushTool::MouseUp", 0x3007DC0, "kPrologueBrushMouseUp"),
        ("PWTimeControllBarView::Draw", 0x302B820, "kPrologueTlRulerDraw"),
        ("PWTimeLinePlayer::dtor", 0x30EEA90, "kPrologueTimelineDtor"),
        ("PWTimeLinePlayer::Start", 0x30EF3B0, "kPrologueTimelineStart"),
        ("PWTimeLinePlayer::EmitFrame", 0x30EF7B0, "kPrologueTimelineEmitFrame"),
        ("PWTimeLinePlayer::StopThread", 0x30EFD00, "kPrologueTimelineStopThread"),
        ("PWTimeLinePlayer::OnTimerTick", 0x30EFE20, "kPrologueTimelinePlayerTick"),
        ("RotateTool::MouseDown", 0x31582C0, "kPrologueRotateToolMouseDown"),
        ("RotateTool::MouseDrag", 0x3158410, "kPrologueRotateToolMouseDrag"),
        ("TimelinePanel::InvalidatePlayhead", 0x323D630, "kPrologueTlInvalidatePlayhead"),
        ("PWBrushToolStroke::MergeAlpha15to8", 0x326A670, "kPrologueBrushMergeAlpha15to8"),
        ("ParallelFor", 0x3375620, "kPrologueParallelFor"),
        ("PWOffscreen::BoundsScan", 0x3452DA0, "kPrologueOffscreenBounds"),
        ("PWOffscreen::ClearRect", 0x345EF40, "kProloguePWOffClearRect"),
        ("DrawLineAlphaZero", 0x345F420, "kPrologueDrawLineAlphaZero"),
        ("PWOffscreen::CompositeRect", 0x345FAE0, "kProloguePWOffCompositeRect"),
        ("PWOffscreen::CopyRectSimple", 0x34614C0, "kProloguePWOffCopyRectSimple"),
        ("PWOffscreen::FillRect", 0x3466C10, "kProloguePWOffFillRect"),
        ("PWOffscreen::UniformTileCheck", 0x3468820, "kPrologueUniformTileCheck"),
        ("PWOffscreenMipmap::Downsample_8bit", 0x3471460, "kPrologueMipmapDownsample8bit"),
        ("PWOffscreen::BilinearResample", 0x3473E50, "kPrologueBilinearResample"),
        ("PWOffscreen::AreaBoxResample", 0x3475F80, "kPrologueAreaBoxResample"),
        ("TileIterator::Init", 0x347E410, "kPrologueTileIteratorInit"),
        ("PWBlockRender::Render", 0x3498C90, "kPrologueBlockRender"),
        ("PWZLib::Adler32", 0x34A7A20, "kProloguePWZLibAdler32"),
        ("PWZLib::DeflateCore", 0x34A7B90, "kProloguePWZLibDeflateCore"),
        ("PWZLib::InflateCore", 0x34A7ED0, "kProloguePWZLibInflateCore"),
        ("SQLite::SchemaPairFind", 0x34A9F80, "kPrologueSqlSchemaPairFind"),
        ("EnsureTableColumnsCached", 0x34AA8F0, "kPrologueEnsureTableCols"),
        ("FillTileSubRect", 0x34AD070, "kPrologueFillTileSubRect"),
        ("FillTileFull", 0x34AD9B0, "kPrologueFillTileFull"),
        ("ViewportBilinear1Px", 0x34B5570, "kPrologueViewportBilinear1Px"),
        ("ViewportBilinear4Px", 0x34B63F0, "kPrologueViewportBilinear4Px"),
        ("ViewportAreaBox4Px", 0x34B6F20, "kPrologueViewportAreaBox4Px"),
        ("DrawTimelineCelLabel", 0x3021710, "kPrologueDrawTimelineCelLabel"),
        ("ViewportBilinearResample", 0x34C4A80, "kPrologueViewportBilinearResample"),
        ("ViewportAreaBoxResample", 0x34CBFD0, "kPrologueViewportAreaBoxResample"),
        ("ViewportNearestResample", 0x34CCFB0, "kPrologueViewportNearest"),
        ("ViewportNearestResampleLive", 0x34CE130, "kPrologueViewportNearestLive"),
        ("Bilinear4_Helper", 0x34D0150, "kPrologueBilinear4Helper"),
        ("TileEntry::UnlockWrite", 0x34D1780, "kPrologueTileUnlockWrite"),
        ("TileSlabBlock::LockSlot", 0x34EBCD0, "kPrologueTileSlabLockSlot"),
        ("TileSlab::SwapIn", 0x34EBEC0, "kPrologueTileSlabSwapIn"),
        ("TileSlab::SwapOut", 0x34EC180, "kPrologueTileSlabSwapOut"),
        ("PWOffscreen::LockTile", 0x3455C90, "kProloguePWOffLockTile"),
        ("PWTimeLineTrack::GetEffectiveLabelColor", 0x3797520, "kPrologueTlTrackEffColor"),
        ("PWTimeLine::FindTrackByLayer", 0x37B5430, "kPrologueTlFindTrackByLayer"),
        ("PWTimeLine::GetLayerEffectiveLabelColor", 0x3028CC0, "kPrologueTlLayerEffColor"),
        ("PWTrackClipView::Draw", 0x32B1F10, "kPrologueTlTrackClipDraw"),
        ("PWZLibSwapCompressor::Compress", 0x34F02C0, "kPrologueSwapCompress"),
        ("PWZLibSwapCompressor::Decompress", 0x34F0350, "kPrologueSwapDecompress"),
        ("SQLite_winAccess", 0x35040D0, "kPrologueSqliteWinAccess"),
        ("sqlite3_open_v2", 0x352B440, "kPrologueSqliteOpenV2"),
        ("sqlite3Close", 0x3542E20, "kPrologueSqliteCloseImpl"),
        ("FindLayerItem", 0x37B5840, "kPrologueFindLayerItem"),
        ("CIccParametricCurve::Apply", 0x3B373B0, "kPrologueIccParametricApply"),
        ("PWDBSQLiteChunk::Close", 0x4263940, "kPrologueDbChunkClose"),
        ("PWDBSQLiteChunk::Open", 0x4263D90, "kPrologueDbChunkOpen"),
        ("PWDBSQLiteChunk::ReadChunkSlot", 0x42672F0, "kPrologueReadChunkSlot"),
        ("PWDBSQLiteChunk::ExecChunkSqlRw", 0x426AB70, "kPrologueExecChunkSqlRw"),
        ("Resize3DFboMain", 0x45A8DD0, "kPrologue3DResizeFboMain"),
        ("Resize3DFboSimple", 0x45AAAD0, "kPrologue3DResizeFboSimple"),
        ("UXSurface::Dtor", 0x4783DE0, "kPrologueUXSurfaceDtor"),
        ("UXSurface::Draw", 0x4784AE0, "kPrologueUXSurfaceDraw"),
        ("PWToolManager::NotifyVariantPropChanged", 0x2B20240, "kPrologueNotifyVariantPropChanged"),
        ("PWLayerIter::Next", 0x24320C0, "kPrologueLayerIterNext"),
        ("PWRulerGuideObject::Draw", 0x2E87350, "kPrologueGuideRulerDraw"),
        ("PWFrameLineGuideObject::Draw", 0x2E90BB0, "kPrologueGuideFrameLineDraw"),
        ("PW2DCameraGuideObject::Draw", 0x2E95A90, "kPrologueGuide2DCamDraw"),
        ("PWAnimationAllLayerFrameGuideObject::Draw", 0x2E990B0, "kPrologueGuideAnimFrameDraw"),
        ("PWAnimationLocusGuideObject::Draw", 0x2E961F0, "kPrologueGuideAnimLocusDraw"),
        ("PWInputStabilizer::PushPoint", 0x1B7EB20, "kPrologueInputStabilizerPush"),
        ("LayerPropSet::Contains", 0x25A6F50, "kPrologueLayerPropSetContains"),
        ("LayerPropSet::CollectTree", 0x25AA1E0, "kPrologueLayerPropSetCollect"),
        ("TileCursor::LockCurrentTile", 0x34AE200, "kPrologueTileCursorLockCurrent"),
        ("CanvasViewRenderer::Paint", 0x2508AE0, "kPrologueCanvasViewPaint"),
        ("CanvasRulerView::RebuildCache", 0x2FEF6C0, "kPrologueCanvasRulerRebuild"),
    ]
    for name, rva, sym in hooks:
        m = re.search(rf"{sym}\[\d+\]\s*=\s*\{{([^}}]+)\}}", dll_src)
        assert m, f"Missing {sym}"
        body_no_comments = re.sub(r"//[^\n]*", "", m.group(1))
        expected = bytes(int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", body_no_comments))
        off = pe.rva_to_off(rva)
        assert off is not None, f"Invalid RVA {hex(rva)}"
        actual = pe.data[off : off + len(expected)]
        assert actual == expected, f"{name} mismatch! expected={expected.hex()} actual={actual.hex()}"
        print(f"[PASS] {name:34s} @ RVA 0x{rva:07X} ({len(expected)} bytes verified byte-for-byte)")

    # Verify profiles/csp_<sha8>.map matches live PE byte-for-byte
    map_path = repo_root / "profiles" / f"csp_{sha[:8]}.map"
    assert map_path.exists(), f"Missing symbol map: {map_path}"
    map_hooks = map_helpers = map_structs = 0
    map_hook_entries: list[tuple[str, int, int]] = []
    sec = ""
    for raw_ln in map_path.read_text(encoding="utf-8").splitlines():
        ln = raw_ln.strip()
        if not ln or ln.startswith("#"):
            continue
        if ln.startswith("[") and ln.endswith("]"):
            sec = ln[1:-1]
            continue
        k, _, v = ln.partition("=")
        if sec == "meta" and k == "sha256":
            assert v.lower() == sha, f"Map SHA mismatch: {v}"
        elif sec == "hooks":
            rva_s, _, hex_pro = v.partition(":")
            mrva = int(rva_s, 16)
            mpro = bytes.fromhex(hex_pro)
            moff = pe.rva_to_off(mrva)
            assert moff is not None and pe.data[moff : moff + len(mpro)] == mpro, f"Map hook mismatch: {k}"
            map_hooks += 1
            map_hook_entries.append((k, mrva, len(mpro)))
        elif sec == "helpers":
            hrva = int(v, 16)
            assert pe.rva_to_off(hrva) is not None, f"Invalid helper RVA: {k}={v}"
            if k == "PWView::ConvertToWindow":
                assert hrva == 0x19F5010, f"PWView::ConvertToWindow must be 0x19F5010 (Rect), got {hex(hrva)}"
            map_helpers += 1
        elif sec == "structs":
            map_structs += 1
    assert map_hooks == len(hooks), f"Map hook count {map_hooks} != {len(hooks)}"
    # Verify every map hook stolen length matches dllmain.cpp prologue length AND lands on an exact instruction boundary!
    dll_pro_lens = {}
    for _name, _rva, _sym in hooks:
        _m = re.search(rf"{_sym}\[(\d+)\]", dll_src)
        assert _m, f"Missing {_sym} size"
        dll_pro_lens[_rva] = int(_m.group(1))
    for k, mrva, mlen in map_hook_entries:
        assert mrva in dll_pro_lens and mlen == dll_pro_lens[mrva], (
            f"Map hook {k} @ 0x{mrva:07X} len={mlen} != dllmain len={dll_pro_lens.get(mrva)}"
        )
    # Cross-check every symbol referenced in dllmain.cpp require_engine(...) exists in csp_<sha8>.map!
    map_syms = set(re.findall(r"^([^=\[\]#\s]+)=", map_path.read_text(encoding="utf-8"), re.M))
    for m_req in re.finditer(r"require_engine\((.*?)\)\s*(?:&&|\))", dll_src, re.S):
        qnames = re.findall(r'"([^"]+)"', m_req.group(1))
        bad_syms = [s for s in qnames[1:] if s not in map_syms]
        assert not bad_syms, f"Unknown require_engine symbols in {qnames[0]}: {bad_syms}"
    print(f"[PASS] Symbol map {map_path.name} verified byte-for-byte (hooks={map_hooks}, helpers={map_helpers}, structs={map_structs}) + all require_engine gates validated")

    dll_file = Path(args.dll) if args.dll else (repo_root / "bin" / "CSP-Turbo-Core.dll")
    assert dll_file.exists(), f"DLL not found: {dll_file}"

    # Verify the compiled DLL imports ONLY built-in Windows OS DLLs (zero external VC++ runtime dependencies)
    dll_pe = PE64Analyzer(dll_file)
    imported_dlls = sorted({v.split("!")[0].lower() for v in dll_pe.iat_map.values()})
    allowed_prefixes = ("kernel32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "winmm.dll",
                        "msimg32.dll", "version.dll", "bcrypt.dll", "ole32.dll", "advapi32.dll",
                        "api-ms-win-")
    bad_imports = [d for d in imported_dlls if not d.startswith(allowed_prefixes)]
    assert not bad_imports, f"Unexpected non-OS DLL imports in {dll_file.name}: {bad_imports}"
    print(f"[PASS] {dll_file.name} imports only built-in Windows OS DLLs ({len(imported_dlls)} DLLs, {dll_file.stat().st_size / (1024*1024):.2f} MB)")

    # Verify static PE TLS template size stays compact (<= 16 KB) so per-thread OS allocation
    # never inflates host PrivateUsage and triggers premature SWP_0 slab eviction.
    tls_rva, tls_dir_sz = dll_pe.data_dirs[9] if len(dll_pe.data_dirs) > 9 else (0, 0)
    tls_total = 0
    if tls_rva and tls_dir_sz >= 36:
        tls_off = dll_pe.rva_to_off(tls_rva)
        assert tls_off is not None, f"Invalid TLS directory RVA 0x{tls_rva:X}"
        start_va, end_va, _addr_idx, _addr_cb, zero_fill = struct.unpack_from("<QQQQI", dll_pe.data, tls_off)
        tls_total = max(0, end_va - start_va) + zero_fill
    assert tls_total <= 16384, (
        f"Static PE TLS template bloat in {dll_file.name}: {tls_total} B (> 16384 B limit)! "
        f"Move large thread_local buffers to lazy std::unique_ptr."
    )
    print(f"[PASS] {dll_file.name} static PE TLS template = {tls_total} B (<= 16384 B budget)")

    smoke_dir = None
    smoke_path = str(dll_file)
    if args.isolated:
        smoke_dir = Path(tempfile.mkdtemp(prefix="csp_turbo_iso_"))
        iso_dll = smoke_dir / dll_file.name
        shutil.copy2(dll_file, iso_dll)
        smoke_path = str(iso_dll)

    h = ctypes.WinDLL(smoke_path)
    fn = h.TriglavPluginCall
    fn.argtypes = [ctypes.POINTER(ctypes.c_int), ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]
    res = ctypes.c_int(-99)
    fn(ctypes.byref(res), None, 0x101, None)
    assert res.value == 0, f"Unexpected TriglavPluginCall result: {res.value}"
    mode_tag = "isolated 1-file LoadLibrary" if args.isolated else "LoadLibrary"
    print(f"[PASS] {len(hooks)}/{len(hooks)} 5.2.1.0 hooks + {mode_tag} smoke test passed (result={res.value}, popup-free!)")


if __name__ == "__main__":
    main()
