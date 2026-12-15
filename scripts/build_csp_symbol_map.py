"""CSP-Turbo Hybrid Self-Healing Symbol & Struct-Offset Mapper (v3.7.0).

Generates a verified, SHA-256-pinned `profiles/csp_<sha8>.map` consumed at runtime by
`CspSymbolTable` (`cpp/csp_turbo/src/csp_symbol_table.hpp`), eliminating hardcoded
addresses and struct offsets across CSP updates with ZERO C++ rebuilds required.

Resolution strategies (pure Python, zero external tool dependencies):
  1. PE Header + SHA-256 + FileVersion + .pdata function bounds table.
  2. Runtime-equivalent MSVC x64 RTTI vtable & virtual-slot resolver.
  3. Direct x64 machine-code struct-offset & callee extractors:
       - PWLayer (parent_px, parent_ctrl, children_beg/end, folder_flags, uuid)
       - URApp (dock_mgr, menu_mgr_ptr/ctrl, RegisterPalette, PWString::CtorAscii)
       - PWTimeLinePlayer (timeline, use_range, range_start, range_end, GetEndFrame, g_loop_play)
       - PWTimeControllBarView (reader, frame_width, scroll_x)
       - ShowWindowTail, TileEntry::Notify/MarkPartialDirty, PWStream/PWByteBuf
  4. Reference anchor snapshot (`profiles/csp_5.2.1.0_symref.json`) with RIP-masked
     x64 instruction fingerprints for automatic relocation on future CSP builds (5.3.0+).
  5. Strict self-verification gate (live prologue check + PE section/alignment check).

Usage:
    py -3 scripts/build_csp_symbol_map.py
    py -3 scripts/build_csp_symbol_map.py --snapshot-ref
    py -3 scripts/build_csp_symbol_map.py --auto --exe "C:\\...\\CLIPStudioPaint.exe"
"""

import argparse
import ctypes
import hashlib
import json
import os
import re
import struct
import sys
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_EXE = r"C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe"
PROFILES_DIR = os.path.join(REPO_ROOT, "profiles")
TMP_DIR = os.path.join(REPO_ROOT, "tmp")
REF_PATH = os.path.join(PROFILES_DIR, "csp_5.2.1.0_symref.json")
SRC_DIR = os.path.join(REPO_ROOT, "cpp", "csp_turbo", "src")

# Known 5.2.1.0 baseline seed (used ONLY to build/refresh csp_5.2.1.0_symref.json;
# future CSP builds relocate purely via RTTI + extractors + RIP-masked fingerprints!)
SEED_521_SHA256 = "7bc7853a7d059cf523db43dafbf533db8b2c8904f79eec1a4096093a3552dab7"

# Canonical Hook Registry: canonical_name -> (5.2.1.0 RVA, prologue_len, dllmain_rva_const)
SEED_HOOKS = {
    "URApp::ApplyWorkspace":           (0x033D440, 19),
    "URApp::SaveDockPlacementBlob":    (0x03DFC30, 20),
    "PWDoCommandStack::~PWDoCommandStack": (0x0596F80, 15),
    "URAutoRecoverySaver::OnTimer":    (0x0620F40, 15),
    "PropBag::GetInt32":               (0x0623700, 15),
    "PasteClipboardDocument":          (0x089B410, 14),
    "UIWidget::IsTreeVisible":         (0x19F3EE0, 14),
    "SymId::Eq":                       (0x1A09720, 17),
    "SymId::Neq":                      (0x1A09760, 17),
    "SymId::Get":                      (0x1A097A0, 14),
    "PWTimer::Stop":                   (0x1A44F40, 14),
    "PWTimer::StartImpl":              (0x1A45620, 19),
    "PreTranslateMessage":             (0x1B3FA20, 15),
    "TooltipAdd":                      (0x1B63280, 14),
    "ScreenBlitOffscreenToHDC":        (0x1B64F70, 21),
    "WindowFromPoint":                 (0x1B65CB0, 15),
    "InvalidateRectInner":             (0x1B6F5A5, 14),
    "ShowWindowInner":                 (0x1B71045, 15),
    "GetMonitorInfoAndDpi":            (0x1B817B0, 15),
    "PWFont::DrawTextCore":            (0x1B85A50, 15),
    "GDITextRenderInner":              (0x1B89071, 18),
    "GDITextMeasure":                  (0x1B896A0, 20),
    "AddFontResourceExW_Loop":         (0x1B8AAA0, 18),
    "PWUndoModel::NotifySingle":       (0x1BEDA50, 15),
    "PWUndoModel::NotifyBatch":        (0x1BEDC40, 14),
    "PWDoCommandStack::EraseRange":    (0x1BEEEF0, 15),
    "CommandUIUpdateBroadcaster":      (0x1C68E40, 14),
    "PWTimeLine::GetFrame":            (0x2062AF0, 16),
    "PWTimeLine::SetFrame":            (0x2062BB0, 16),
    "SpinLock::Lock":                  (0x218FD80, 16),
    "QuerySystemAndProcessMemory":     (0x2193D20, 16),
    "VirtAllocWrap":                   (0x2193E20, 17),
    "VirtFreeWrap":                    (0x2193E40, 15),
    "PWFile::CreateFileW_Wrapper":     (0x21947D0, 15),
    "IsDescendantLayer":               (0x233AB90, 15),
    "PWLayer::HasAncestorFlag16C":     (0x233BD60, 17),
    "CountLayersRecursive":            (0x2346F30, 15),
    "CollectSelectedLayersRec":        (0x2347A50, 15),
    "PWLayerManager::SetCurrentLayer": (0x2349C30, 15),
    "CompositeLayerStackIntoOffscreen":(0x25AC550, 15),
    "PWCanvasModel::~PWCanvasModel":   (0x2A604E0, 15),
    "RebuildAllLayerPanelViews":       (0x2A73610, 15),
    "NotifyChildrenChanged":           (0x2A969B0, 15),
    "SyncTimelineTracksAndNotify":     (0x2AA8270, 15),
    "PWToolManager::SelectSubTool":    (0x2B210C0, 15),
    "PWTimeLineController::StartPlayback": (0x2BB4190, 15),
    "PWTimeLineController::SetTrackOpenImpl": (0x2BBDDA0, 15),
    "PasteLayerSubtreeRecursive":      (0x2DF67C0, 15),
    "PWTimeLineLayoutView::Draw":      (0x2E05500, 21),
    "URLayerListView::Draw":           (0x0AD6200, 16),
    "PWToolManager::UpdateCursor":     (0x2B1C510, 15),
    "PWBrushTool::UpdateStraightLinePreview": (0x2FF8820, 16),
    "PWTimeControllBarView::Draw":     (0x302B820, 16),
    "PWTrackListView::ScrollImpl":     (0x323FC30, 15),   # Engine 83 PR 2 (Gate G-TL Q6: 14 B would split mov rbp,rsp)
    "PWTimeLineView::UpdateDirtyFlags": (0x2E02BE0, 14),  # Engine 83 PR 2
    "PWTimeLineController::OnModelChanged": (0x2DF3870, 15),  # Timeline View Memory (vtable slot 5)
    "PWTimeLinePlayer::dtor":          (0x30EEA90, 15),
    "PWTimeLinePlayer::Start":         (0x30EF3B0, 15),
    "PWTimeLinePlayer::EmitFrame":     (0x30EF7B0, 15),
    "PWTimeLinePlayer::OnTimerTick":   (0x30EFE20, 14),
    "ParallelFor":                     (0x3375620, 15),
    "PWOffscreen::MarkRectDirty":      (0x344F5C0, 19),
    "PWOffscreen::ClearRect":          (0x345EF40, 14),
    "DrawLineAlphaZero":               (0x345F420, 16),
    "PWOffscreen::CompositeRect":      (0x345FAE0, 15),
    "PWOffscreen::CopyRectSimple":     (0x34614C0, 15),
    "PWOffscreen::FillRect":           (0x3466C10, 19),
    "PWOffscreen::UniformTileCheck":   (0x3468820, 15),
    "PWOffscreen::BilinearResample":   (0x3473E50, 14),
    "PWOffscreen::AreaBoxResample":    (0x3475F80, 15),
    "TileIterator::Init":              (0x347E410, 16),
    "PWBlockRender::Render":           (0x3498C90, 15),
    "PWZLib::Adler32":                 (0x34A7A20, 15),
    "PWZLib::DeflateCore":             (0x34A7B90, 19),
    "PWZLib::InflateCore":             (0x34A7ED0, 15),
    "SQLite::SchemaPairFind":          (0x34A9F80, 15),
    "EnsureTableColumnsCached":        (0x34AA8F0, 15),
    "FillTileSubRect":                 (0x34AD070, 15),
    "FillTileFull":                    (0x34AD9B0, 17),
    "ViewportBilinear1Px":             (0x34B60F0, 14),
    "ViewportBilinear4Px":             (0x34B63F0, 14),
    "ViewportAreaBox4Px":              (0x34B6F20, 14),
    "ViewportNearestResample":         (0x34CCFB0, 15),
    "Bilinear4_Helper":                (0x34D0150, 15),
    "TileEntry::UnlockWrite":          (0x34D1780, 18),
    "PWZLibSwapCompressor::Compress":  (0x34F02C0, 14),
    "PWZLibSwapCompressor::Decompress":(0x34F0350, 15),
    "SQLite::winAccess":               (0x35040D0, 19),
    "sqlite3_open_v2":                 (0x352B440, 14),
    "sqlite3Close":                    (0x3542E20, 14),
    "PWDBSQLiteChunk::Close":          (0x4263940, 14),
    "PWDBSQLiteChunk::Open":           (0x4263D90, 15),
    "PWDBSQLiteChunk::ReadChunkSlot":  (0x42672F0, 19),
    "PWDBSQLiteChunk::ExecChunkSqlRw": (0x426A110, 18),
}

# Canonical Internal Helper Registry
SEED_HELPERS = {
    "TileAcc::GetOffscreen":           0x0002670,
    "SharedPtr::Dtor":                 0x018DB70,
    "VecSharedLayer::EmplaceRealloc":  0x0198490,
    "SteadyClock::NowNs":              0x0444900,
    "PropBag::GetInt32":               0x0623700,
    "PropBag::GetColor":               0x0623810,
    "SubToolNode::GetVData":           0x0B81450,
    "PWOffscreen::GetTileW":           0x0E957E0,
    "PWOffscreen::GetTileH":           0x10CBAB0,
    "PWDoCommandStack::ListInsertBefore": 0x19EA6B0,
    "PWView::GetLocalRect":            0x19EBAC0,
    "PWView::Invalidate":              0x19F5F40,
    "PWView::GetRootView":             0x19F1330,
    "PWView::IsTreeVisible":           0x19F3EE0,
    "PWView::ConvertToWindow":         0x19F5010,
    "PWView::Create":                  0x19F5760,
    "PWIcon::Create":                  0x1A08D50,
    "EvtId::Register":                 0x1A096F0,
    "EvtId::Get":                      0x1A097A0,
    "PWIconEntry::Ctor":               0x1A45A30,
    "Cmd::Dispatch":                   0x1A60080,
    "PWMenu::AddItem":                 0x1A6FDB0,
    "PWMenu::FindItemByEventId":       0x1A6FE40,
    "PWMenu::FindItem":                0x1A6FFD0,
    "PWMenu::FindIdx":                 0x1A70160,
    "PWMenuItem::GetSubMenu":          0x1A998E0,
    "PWMenuItem::Create":              0x1A99E00,
    "PWApplication::SetMenuMgr":       0x1AABBC0,
    "PWMenuMgr::GetMenu":              0x1ACF0E0,
    "ShowWindowInner::Tail":           0x1B6F1B0,
    "GDIText::ConvertFlags":           0x1B87DC0,
    "PWUndoModel::GetStack":           0x1BEBA10,
    "PWUndoModel::RedoCount":          0x1BED480,
    "PWUndoModel::UndoCount":          0x1BEE1D0,
    "DockWindowManager::RegisterPalette": 0x1C4C930,
    "DockWindowManager::SetPalVis":    0x1CC0A80,
    "DockWindowManager::RegBubble":    0x1CC0C10,
    "PWToolManager::GetVariantMgr":    0x2050910,
    "PWClip::GetSpeed":                0x215E010,
    "PWString::CtorAscii":             0x2181C80,
    "PWString::Dtor":                  0x2181E90,
    "PWString::Equals":                0x2187EB0,
    "PWData::CtorDefault":             0x218C7A0,
    "PWData::Dtor":                    0x218C7D0,
    "PWData::Clear":                   0x218CB40,
    "PWData::Append":                  0x218C920,
    "PWByteBuf::Resize":               0x218D7F0,
    "PWStream::Read":                  0x218ECE0,
    "PWStream::ReadBE64":              0x218F2A0,
    "PWStream::Seek":                  0x218F2C0,
    "ScopedLock::Unlock":              0x21909A0,
    "TileEntry::Notify":               0x21909B0,
    "PWLayer::IsPassthrough":          0x233ADE0,
    "PWLayer::HasProp":                0x233B140,
    "PWLayer::HasFlag":                0x233C060,
    "PWLayer::GetPropSp":              0x23BF7B0,
    "PWLayer::GetPropCb20":            0x23D1FC0,
    "PWLayer::GetPropPtr":             0x23D21E0,
    "Paper::Cb20":                     0x24C25D0,
    "Correction::Cb20":                0x24B6580,
    "Correction::RenderTarget":        0x24B6370,
    "PWLayer::GetPropCorrection":      0x24B2AC0,
    "PWLayer::GetPropInt":             0x23BF300,
    "PWColorTranslation::IsReady":     0x1BAEE00,
    "PWColorTranslation::Convert":     0x1BAEE30,
    "PWString::GetData":               0x21823D0,
    "LayerEffect::Cb50":               0x24C91C0,
    "LayerEffect::Cb46":               0x24C8390,  # Gate G5B: effect composite (PWLayerEffectInfo::Render)
    "LayerEffect::Cb52":               0x24C8D10,  # Gate G5B: affected rect / halo (RectI* out, layer sp consumed, in, mip)
    "LayerEffect::CompositeLayerFx":   0x25B0780,  # PR 3B: unmasked leaf effect tail (cb50 + cb46), consumes layer + chain sps
    "PWLayerEffectInfo::GetAffectedRect": 0x26228D0,
    "MipLevel::GetScale":              0x252D170,
    "PWToolManager::FindNodeByUuid":   0x2AFB950,
    "PWToolManager::GetMainToolMgr":   0x2B11380,
    "PWOffscreen::Resize":             0x344FA70,
    "PWOffscreen::InitRgba":           0x3450930,
    "PWOffscreen::Create":             0x3450DE0,
    "PWOffscreen::ReleaseTile":        0x34518D0,  # Gate G5 C5: drops one tile's storage (ClearRect never frees)
    "PWOffscreen::ReleaseAllTiles":    0x3451A80,  # Gate G5 C5: no-op while any TileAcc rect lock is live
    "PWOffscreen::GetTileIdx":         0x34522A0,
    "PWOffscreen::GetDefaultAlpha":    0x3453750,
    "PWOffscreen::IsTileAllocated":    0x3454000,
    "TileAcc::Ctor":                   0x3458CF0,
    "TileAcc::Dtor":                   0x3458D40,
    "TileAcc::GetInfo":                0x3458EC0,
    "TileAcc::GetRgbPtr":              0x3458ED0,
    "TileAcc::Seek":                   0x3458F00,
    "TileAcc::LockRect":               0x3458F30,
    "TileAcc::LockAll":                0x3459120,
    "PWOffscreen::MarkAllDirty":       0x3468410,
    "PWOffscreen::ReleaseUniformTiles": 0x3468410,  # Gate G5 C5: true name of the MarkAllDirty alias above
    "Resample::ReadRightCol":          0x346E240,
    "Resample::ReadBotRow":            0x346E410,
    "TileIter::CtorRect":              0x347E230,
    "TileIter::CtorAll":               0x347E280,
    "TileIter::Next":                  0x347E5E0,
    "TileHandle::Lock":                0x34A1D90,
    "TileHandle::Unlock":              0x34A1DF0,
    "TileEntry::MarkPartialDirty":     0x34D12C0,
    "sqlite3_prepare16_v2":            0x34F4DF0,
    "sqlite3_step":                    0x34F58B0,
    "sqlite3_column_int64":            0x34F6140,
    "sqlite3_column_text":             0x34F6230,
    "sqlite3_column_bytes":            0x34F6510,
    "sqlite3_finalize":                0x34F67E0,
    "PWTrack::GetLayer":               0x3796D10,
    "PWTimeLine::GetEndFrame":         0x37BEF00,
    "PWTimeLineModelReader::GetCurrentFrame":       0x2E35ED0,   # Engine 83 PR 2 (Gate G-TL Q2)
    "PWTimeLineModelReader::GetEndFrame":           0x2E35F80,
    "PWTimeLineModelReader::GetFrameIndicatorMode": 0x2E36BC0,
    "PWTimeLineModelReader::GetStartFrame":         0x2E36B00,
    "PWTrackListView::SetFrameWidth":               0x323F730,
}

SEED_GLOBALS = {
    "PWApplicationColor": 0x5F81568,
    "g_loop_play":        0x5B829FC,
    "g_cel_param_name":   0x60432D8,
}

RTTI_CLASSES = {
    "PWView":                b".?AVPWView@Planeswalker@@",
    "PWSash":                b".?AVPWSash@Planeswalker@@",
    "PWCanvasModel":         b".?AVPWCanvasModel@Planeswalker@@",
    "PWZLibSwapCompressor":  b".?AVPWZLibSwapCompressor@Planeswalker@@",
    "PWTimeControllBarView": b".?AVPWTimeControllBarView@Planeswalker@@",
    "PWTimeLineLayoutView":  b".?AVPWTimeLineLayoutView@Planeswalker@@",
    "URLayerListView":       b".?AVURLayerListView@Urza@Planeswalker@@",
    "PWTimeLineCommandBarView": b".?AVPWTimeLineCommandBarView@Planeswalker@@",
    "PWActionController":    b".?AVPWActionController@Planeswalker@@",
    "URActionController":    b".?AVURActionController@UnityRoom@@",
    "PWTimeLine":            b".?AVPWTimeLine@Planeswalker@@",
    "PWTimeLineFrame":       b".?AVPWTimeLineFrame@Planeswalker@@",
    "PWBrushTool":           b".?AVPWBrushTool@Planeswalker@@",
    "PWLayerEffectInfo":     b".?AVPWLayerEffectInfo@Planeswalker@@",  # PR 3B: PropID 0x12C payload type check
    "PWTimeLineController":  b".?AVPWTimeLineController@Planeswalker@@",
    "PWTimeLineView":        b".?AVPWTimeLineView@Planeswalker@@",
    "PWTrackListView":       b".?AVPWTrackListView@Planeswalker@@",
}

RTTI_HOOK_SLOTS = {
    "PWZLibSwapCompressor::Compress":   ("PWZLibSwapCompressor", 1, 14),
    "PWZLibSwapCompressor::Decompress": ("PWZLibSwapCompressor", 2, 15),
    "PWTimeControllBarView::Draw":      ("PWTimeControllBarView", 45, 16),
    "PWTimeLineLayoutView::Draw":       ("PWTimeLineLayoutView", 45, 21),
    "URLayerListView::Draw":            ("URLayerListView", 45, 16),
    "PWTimeLineController::OnModelChanged": ("PWTimeLineController", 5, 15),
}


class PEImage:
    def __init__(self, path: str):
        self.path = path
        with open(path, "rb") as f:
            self.data = f.read()
        self.sha256 = hashlib.sha256(self.data).hexdigest().lower()
        pe_off = struct.unpack_from("<I", self.data, 0x3C)[0]
        self.timestamp = struct.unpack_from("<I", self.data, pe_off + 8)[0]
        self.nsec = struct.unpack_from("<H", self.data, pe_off + 6)[0]
        opt_sz = struct.unpack_from("<H", self.data, pe_off + 20)[0]
        self.image_base = struct.unpack_from("<Q", self.data, pe_off + 24 + 24)[0]
        self.size_of_image = struct.unpack_from("<I", self.data, pe_off + 24 + 56)[0]
        sec_off = pe_off + 24 + opt_sz
        self.secs = []
        self.sec_by_name = {}
        for i in range(self.nsec):
            o = sec_off + i * 40
            name = self.data[o : o + 8].split(b"\0")[0].decode("ascii", "ignore")
            vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", self.data, o + 8)
            entry = (name, vaddr, vsize, rptr, rsize)
            self.secs.append(entry)
            self.sec_by_name[name] = entry
        self.file_version = self._read_file_version()
        self.pdata_sizes = self._load_pdata()

    def _read_file_version(self) -> str:
        try:
            ver_dll = ctypes.windll.version
            sz = ver_dll.GetFileVersionInfoSizeW(self.path, None)
            if not sz:
                return "0.0.0.0"
            buf = ctypes.create_string_buffer(sz)
            if not ver_dll.GetFileVersionInfoW(self.path, 0, sz, buf):
                return "0.0.0.0"
            ptr = ctypes.c_void_p()
            ln = ctypes.c_uint()
            if not ver_dll.VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(ln)):
                return "0.0.0.0"
            raw = ctypes.string_at(ptr.value, 52)
            ms, ls = struct.unpack_from("<II", raw, 8)
            return f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"
        except Exception:
            return "0.0.0.0"

    def _load_pdata(self) -> dict:
        if ".pdata" not in self.sec_by_name:
            return {}
        _, va, vs, rp, rs = self.sec_by_name[".pdata"]
        sz = min(vs, rs)
        out = {}
        for o in range(rp, rp + sz - 11, 12):
            beg, end, _ = struct.unpack_from("<III", self.data, o)
            if beg == 0:
                break
            out[beg] = end - beg
        return out

    def rva_to_off(self, rva: int):
        for _, va, vs, rp, rs in self.secs:
            if va <= rva < va + max(vs, rs):
                off = rp + (rva - va)
                return off if off < len(self.data) else None
        return None

    def read_rva(self, rva: int, n: int) -> bytes:
        off = self.rva_to_off(rva)
        if off is None:
            return b""
        return self.data[off : off + n]

    def section_of(self, rva: int) -> str:
        for name, va, vs, rp, rs in self.secs:
            if va <= rva < va + max(vs, rs):
                return name
        return "OOB"

    def resolve_rtti_vtables(self) -> dict:
        if ".data" not in self.sec_by_name or ".rdata" not in self.sec_by_name:
            return {}
        _, d_va, d_vs, d_rp, d_rs = self.sec_by_name[".data"]
        _, r_va, r_vs, r_rp, r_rs = self.sec_by_name[".rdata"]
        d_blob = self.data[d_rp : d_rp + d_rs]
        r_blob = self.data[r_rp : r_rp + r_rs]

        td_rva_to_name = {}
        for short_name, decor in RTTI_CLASSES.items():
            pos = d_blob.find(decor + b"\0")
            if pos >= 0x10:
                td_rva_to_name[d_va + pos - 0x10] = short_name

        vtables = {}
        for td_rva, short_name in td_rva_to_name.items():
            td_bytes = struct.pack("<I", td_rva)
            p = 0
            while True:
                hit = r_blob.find(td_bytes, p)
                if hit < 0:
                    break
                if hit >= 12 and hit + 12 <= len(r_blob):
                    sig, obj_off, _, _, _, self_rva = struct.unpack_from("<IIIIII", r_blob, hit - 12)
                    col_rva = r_va + hit - 12
                    if sig == 1 and obj_off == 0 and self_rva == col_rva:
                        col_va_b = struct.pack("<Q", self.image_base + col_rva)
                        vpos = r_blob.find(col_va_b)
                        if vpos >= 0:
                            vtables[short_name] = r_va + vpos + 8
                            break
                p = hit + 4
        return vtables

    def vtable_slot_rva(self, vtable_rva: int, slot: int) -> int:
        raw = self.read_rva(vtable_rva + slot * 8, 8)
        if len(raw) != 8:
            return 0
        va = struct.unpack("<Q", raw)[0]
        if va <= self.image_base or (va - self.image_base) >= self.size_of_image:
            return 0
        return va - self.image_base


def mask_x64_fingerprint(pe: PEImage, rva: int, length: int = 48) -> tuple:
    """Create a RIP-relative-masked byte signature (bytes_hex, mask_hex) for relocation."""
    raw = bytearray(pe.read_rva(rva, length))
    mask = bytearray([0xFF] * len(raw))
    # Mask 4-byte displacements in E8/E9 (call/jmp rel32) and 48/4C 8B/8D/89 [rip+disp32]
    i = 0
    while i < len(raw):
        b = raw[i]
        if b in (0xE8, 0xE9) and i + 5 <= len(raw):
            for k in range(1, 5):
                raw[i + k] = 0
                mask[i + k] = 0
            i += 5
            continue
        if b == 0x0F and i + 6 <= len(raw) and 0x80 <= raw[i + 1] <= 0x8F:
            for k in range(2, 6):
                raw[i + k] = 0
                mask[i + k] = 0
            i += 6
            continue
        if b in (0x48, 0x4C, 0x44) and i + 7 <= len(raw) and raw[i + 1] in (0x8B, 0x8D, 0x89, 0x3B, 0x39):
            modrm = raw[i + 2]
            if (modrm & 0xC7) == 0x05:  # [rip + disp32]
                for k in range(3, 7):
                    raw[i + k] = 0
                    mask[i + k] = 0
                i += 7
                continue
        if b == 0xFF and i + 6 <= len(raw) and raw[i + 1] in (0x15, 0x25):
            for k in range(2, 6):
                raw[i + k] = 0
                mask[i + k] = 0
            i += 6
            continue
        i += 1
    return raw.hex(), mask.hex()


def find_unique_by_fingerprint(pe: PEImage, pat_hex: str, mask_hex: str, expected_pdata_sz: int) -> int:
    """Relocate a function on a new CSP build using RIP-masked signature + .pdata size filter."""
    pat = bytes.fromhex(pat_hex)
    mask = bytes.fromhex(mask_hex)
    if len(pat) < 12 or ".text" not in pe.sec_by_name:
        return 0
    _, t_va, t_vs, t_rp, t_rs = pe.sec_by_name[".text"]
    text = pe.data[t_rp : t_rp + t_rs]

    # Pick longest contiguous unmasked anchor >= 4 bytes for fast .find()
    best_s, best_l = 0, 0
    cur_s, cur_l = 0, 0
    for i, m in enumerate(mask):
        if m == 0xFF:
            if cur_l == 0:
                cur_s = i
            cur_l += 1
            if cur_l > best_l:
                best_s, best_l = cur_s, cur_l
        else:
            cur_l = 0
    if best_l < 4:
        return 0
    needle = pat[best_s : best_s + best_l]

    matches = []
    idx = 0
    while True:
        hit = text.find(needle, idx)
        if hit < 0:
            break
        start = hit - best_s
        if start >= 0 and start + len(pat) <= len(text):
            ok = True
            for j in range(len(pat)):
                if mask[j] and text[start + j] != pat[j]:
                    ok = False
                    break
            if ok:
                rva = t_va + start
                matches.append(rva)
                if len(matches) > 64:
                    break
        idx = hit + 1

    if len(matches) == 1:
        return matches[0]
    if len(matches) > 1 and expected_pdata_sz > 0:
        # Filter by closest .pdata function size (within 25%)
        lo = int(expected_pdata_sz * 0.75)
        hi = int(expected_pdata_sz * 1.25) + 32
        filt = [r for r in matches if lo <= pe.pdata_sizes.get(r, 0) <= hi]
        if len(filt) == 1:
            return filt[0]
    return 0


def extract_structs_and_callees(pe: PEImage, hooks: dict, helpers: dict, globals_map: dict, report: list) -> dict:
    """Pure machine-code struct-offset & callee extractors (no external disassembler needed!)."""
    structs = {}

    # 1. PWLayer parent_px / parent_ctrl from PWLayer::HasAncestorFlag16C
    r_anc = hooks.get("PWLayer::HasAncestorFlag16C", (0, b""))[0]
    if r_anc:
        code = pe.read_rva(r_anc, 0xE0)
        # mov rdi, [rcx + disp32] -> 48 8B B9 <disp32>
        m_ctrl = re.search(rb"\x48\x8b\xb9(.{4})", code, re.S)
        # mov rsi, [rsi + disp32] -> 48 8B B6 <disp32>
        m_px = re.search(rb"\x48\x8b\xb6(.{4})", code, re.S)
        if m_ctrl and m_px:
            off_ctrl = struct.unpack("<I", m_ctrl.group(1))[0]
            off_px = struct.unpack("<I", m_px.group(1))[0]
            if 0x100 <= off_px <= 0x300 and off_ctrl == off_px + 8:
                structs["PWLayer.parent_px"] = off_px
                structs["PWLayer.parent_ctrl"] = off_ctrl
                structs["PWLayer.folder_flags"] = off_px - 4
                structs["PWLayer.children_beg"] = off_px + 0x20
                structs["PWLayer.children_end"] = off_px + 0x28
                structs["PWLayer.uuid_lo"] = off_px + 0x38
                structs["PWLayer.uuid_hi"] = off_px + 0x40
                report.append(
                    f"[EXTRACT] PWLayer from HasAncestorFlag16C @ 0x{r_anc:X}: "
                    f"folder_flags=+0x{off_px-4:X} parent=+0x{off_px:X}/+0x{off_ctrl:X} "
                    f"children=+0x{off_px+0x20:X}/+0x{off_px+0x28:X} uuid=+0x{off_px+0x38:X}"
                )

    # Cross-check PWLayer.children_beg/end directly against CountLayersRecursive!
    r_cnt = hooks.get("CountLayersRecursive", (0, b""))[0]
    if r_cnt and "PWLayer.children_beg" in structs:
        code = pe.read_rva(r_cnt, 0x90)
        cb_b = struct.pack("<I", structs["PWLayer.children_beg"])
        ce_b = struct.pack("<I", structs["PWLayer.children_end"])
        if cb_b in code and ce_b in code:
            report.append(f"[VERIFY] PWLayer.children (+0x{structs['PWLayer.children_beg']:X}/+0x{structs['PWLayer.children_end']:X}) confirmed inside CountLayersRecursive @ 0x{r_cnt:X}")

    # 2. URApp dock_mgr (+0x528) & menu_mgr (+0xC08/+0xC10)
    r_app = hooks.get("URApp::ApplyWorkspace", (0, b""))[0]
    if r_app:
        code = pe.read_rva(r_app, 0x80)
        # cmp qword ptr [rcx + disp32], r14 -> 4C 39 B1 <disp32> (dock_mgr + 8 == 0x530)
        m_dm = re.search(rb"\x4c\x39\xb1(.{4})", code, re.S)
        if m_dm:
            off_530 = struct.unpack("<I", m_dm.group(1))[0]
            if 0x400 <= off_530 <= 0x800:
                structs["URApp.dock_mgr"] = off_530 - 8
                report.append(f"[EXTRACT] URApp.dock_mgr=+0x{off_530-8:X} from ApplyWorkspace @ 0x{r_app:X}")

    # Extract URApp.menu_mgr_ptr/ctrl from callers of PWApplication::SetMenuMgr!
    r_smm = helpers.get("PWApplication::SetMenuMgr", 0)
    if r_smm and ".text" in pe.sec_by_name:
        _, t_va, _, t_rp, t_rs = pe.sec_by_name[".text"]
        text = pe.data[t_rp : t_rp + t_rs]
        # Scan URApp region (0x280000..0x480000) for E8 call to r_smm preceded by mov rax, [rbx+disp32]
        s0 = max(0, 0x280000 - t_va)
        s1 = min(len(text), 0x480000 - t_va)
        idx = s0
        while True:
            p = text.find(b"\xe8", idx, s1)
            if p < 0 or p + 5 > len(text):
                break
            disp = struct.unpack_from("<i", text, p + 1)[0]
            if t_va + p + 5 + disp == r_smm:
                win = text[max(0, p - 48) : p]
                # mov rax, [rbx+disp32] ... mov rax, [rbx+disp32+8]
                ms = list(re.finditer(rb"\x48\x8b\x83(.{4})", win, re.S))
                if len(ms) >= 2:
                    o0 = struct.unpack("<I", ms[0].group(1))[0]
                    o1 = struct.unpack("<I", ms[1].group(1))[0]
                    if 0x800 <= o0 <= 0x1800 and o1 == o0 + 8:
                        structs["URApp.menu_mgr_ptr"] = o0
                        structs["URApp.menu_mgr_ctrl"] = o1
                        report.append(f"[EXTRACT] URApp.menu_mgr=+0x{o0:X}/+0x{o1:X} from SetMenuMgr caller @ 0x{t_va+p:X}")
                        break
            idx = p + 1

    # 3. PWTimeLinePlayer offsets + GetEndFrame + g_loop_play from OnTimerTick
    r_tick = hooks.get("PWTimeLinePlayer::OnTimerTick", (0, b""))[0]
    if r_tick:
        code = pe.read_rva(r_tick, 0x260)
        # cmp byte ptr [rsi + disp32], 0 -> 80 BE <disp32> 00
        m_use = re.search(rb"\x80\xbe(.{4})\x00", code, re.S)
        # movsd xmm7, [rsi + disp32] -> F2 0F 10 BE <disp32>
        m_st = re.search(rb"\xf2\x0f\x10\xbe(.{4})", code, re.S)
        # movsd xmm1, [rsi + disp32] -> F2 0F 10 8E <disp32>
        m_en = re.search(rb"\xf2\x0f\x10\x8e(.{4})", code, re.S)
        # mov rcx, [rsi + disp32] -> 48 8B 8E <disp32>
        m_tl = re.search(rb"\x48\x8b\x8e(.{4})", code, re.S)
        if m_use and m_st and m_en and m_tl:
            o_use = struct.unpack("<I", m_use.group(1))[0]
            o_st = struct.unpack("<I", m_st.group(1))[0]
            o_en = struct.unpack("<I", m_en.group(1))[0]
            o_tl = struct.unpack("<I", m_tl.group(1))[0]
            if o_st == o_use + 8 and o_en == o_use + 16:
                structs["PWTimeLinePlayer.timeline"] = o_tl
                structs["PWTimeLinePlayer.use_range"] = o_use
                structs["PWTimeLinePlayer.range_start"] = o_st
                structs["PWTimeLinePlayer.range_end"] = o_en
                report.append(
                    f"[EXTRACT] PWTimeLinePlayer from OnTimerTick @ 0x{r_tick:X}: "
                    f"tl=+0x{o_tl:X} use=+0x{o_use:X} start=+0x{o_st:X} end=+0x{o_en:X}"
                )
        # Extract PWTimeLine::GetEndFrame (E8 rel32 between m_st and m_en)
        if m_st and m_en:
            between = code[m_st.end() : m_en.start()]
            cpos = between.find(b"\xe8")
            if cpos >= 0 and cpos + 5 <= len(between):
                call_off = m_st.end() + cpos
                rel = struct.unpack_from("<i", code, call_off + 1)[0]
                end_fn = r_tick + call_off + 5 + rel
                if pe.section_of(end_fn) == ".text":
                    helpers["PWTimeLine::GetEndFrame"] = end_fn
                    report.append(f"[EXTRACT] PWTimeLine::GetEndFrame=0x{end_fn:X} from OnTimerTick")
        # Extract g_loop_play from GetLoopPlay() callee inside OnTimerTick (after m_en)
        if m_en:
            tail = code[m_en.end() :]
            for m_call in re.finditer(rb"\xe8(.{4})", tail, re.S):
                call_off = m_en.end() + m_call.start()
                rel = struct.unpack("<i", m_call.group(1))[0]
                callee = r_tick + call_off + 5 + rel
                if pe.section_of(callee) == ".text":
                    cbytes = pe.read_rva(callee, 0x1A)
                    # cmp dword ptr [rip+d], 0 ; mov ecx, 1 ; mov eax, dword ptr [rip+d] ; cmovne eax, ecx ; ret
                    m_gl = re.search(rb"\xb9\x01\x00\x00\x00\x8b\x05(.{4})\x0f\x45\xc1\xc3", cbytes, re.S)
                    if m_gl:
                        gl_rva = callee + m_gl.start() + 11 + struct.unpack("<i", m_gl.group(1))[0]
                        globals_map["g_loop_play"] = gl_rva
                        report.append(f"[EXTRACT] g_loop_play=0x{gl_rva:X} via GetLoopPlay @ 0x{callee:X}")
                        break

    # 4. PWTimeControllBarView ruler offsets from Draw
    r_rul = hooks.get("PWTimeControllBarView::Draw", (0, b""))[0]
    if r_rul:
        code = pe.read_rva(r_rul, 0x900)
        # movsd xmm1, [rsi + disp32] -> F2 0F 10 8E <disp32> (frame_width)
        m_fw = re.search(rb"\xf2\x0f\x10\x8e(.{4})", code, re.S)
        if m_fw:
            o_fw = struct.unpack("<I", m_fw.group(1))[0]
            if 0x200 <= o_fw <= 0x380:
                structs["PWTimeControllBarView.reader"] = o_fw - 0x18
                structs["PWTimeControllBarView.frame_width"] = o_fw
                structs["PWTimeControllBarView.scroll_x"] = o_fw + 8
                report.append(
                    f"[EXTRACT] PWTimeControllBarView from Draw @ 0x{r_rul:X}: "
                    f"reader=+0x{o_fw-0x18:X} fw=+0x{o_fw:X} sx=+0x{o_fw+8:X}"
                )

    # 5. ShowWindowInner::Tail from jmp rel32 inside ShowWindowInner
    r_sw = hooks.get("ShowWindowInner", (0, b""))[0]
    if r_sw:
        code = pe.read_rva(r_sw, 0x70)
        # Look for E9 rel32 tail jump
        for m_j in re.finditer(rb"\xe9(.{4})", code, re.S):
            tgt = r_sw + m_j.start() + 5 + struct.unpack("<i", m_j.group(1))[0]
            if abs(tgt - r_sw) < 0x10000 and pe.section_of(tgt) == ".text":
                helpers["ShowWindowInner::Tail"] = tgt
                report.append(f"[EXTRACT] ShowWindowInner::Tail=0x{tgt:X} from ShowWindowInner @ 0x{r_sw:X}")
                break

    # 6. TileEntry::MarkPartialDirty & TileEntry::Notify from PWOffscreen::MarkRectDirty
    r_mrd = hooks.get("PWOffscreen::MarkRectDirty", (0, b""))[0]
    if r_mrd:
        code = pe.read_rva(r_mrd, 0x300)
        # MarkRectDirty calls MarkPartialDirty (nearby +0x80K) after lock check
        for m_c in re.finditer(rb"\xe8(.{4})", code, re.S):
            tgt = r_mrd + m_c.start() + 5 + struct.unpack("<i", m_c.group(1))[0]
            if pe.section_of(tgt) == ".text" and tgt > r_mrd + 0x40000 and tgt < r_mrd + 0x200000:
                tc = pe.read_rva(tgt, 0x50)
                # test dword ptr [rcx+14h], 10000000h -> F7 41 14 00 00 00 10 ... add rcx, 30h ; call Notify
                m_nt = re.search(rb"\x48\x83\xc1\x30\xe8(.{4})", tc, re.S)
                if m_nt:
                    nt_rva = tgt + m_nt.start() + 9 + struct.unpack("<i", m_nt.group(1))[0]
                    helpers["TileEntry::MarkPartialDirty"] = tgt
                    helpers["TileEntry::Notify"] = nt_rva
                    report.append(f"[EXTRACT] TileEntry::MarkPartialDirty=0x{tgt:X}, Notify=0x{nt_rva:X}")
                    break

    # 7. PWSash.win_px / win_ctrl from PWSash RTTI vtable slot 88 (mov rbx, [r13+disp32] weak_ptr<PWWindow>)
    vtables_local = pe.resolve_rtti_vtables()
    r_sash_vt = vtables_local.get("PWSash", 0)
    if r_sash_vt:
        s88 = pe.vtable_slot_rva(r_sash_vt, 88)
        if s88:
            sc = pe.read_rva(s88, 0x120)
            m_wp = re.search(rb"\x49\x8b\x9d(.{4})", sc, re.S)
            if m_wp:
                o_ctrl = struct.unpack("<I", m_wp.group(1))[0]
                if 0x200 <= o_ctrl <= 0x380:
                    structs["PWSash.win_px"] = o_ctrl - 8
                    structs["PWSash.win_ctrl"] = o_ctrl
                    report.append(f"[EXTRACT] PWSash.win=+0x{o_ctrl-8:X}/+0x{o_ctrl:X} from PWSash[88] @ 0x{s88:X}")

    # 8. Verify / disambiguate PWView::ConvertToWindow (Rect int32[4]) vs ConvertPointDoubleToWindow (double[2])!
    #    Both have identical 739B prologues; ConvertRectToWindow's inner callee (at ~+0xA6) uses
    #    movups (0F 10) for 16B rect + PWRect::Offset, NEVER cvtdq2pd (F3 0F E6)!
    def is_convert_rect_to_window(cand_rva: int) -> bool:
        c = pe.read_rva(cand_rva, 0xD0)
        if len(c) < 0xB0:
            return False
        for mc in re.finditer(rb"\xe8(.{4})", c[0x90:0xC8], re.S):
            off_in = 0x90 + mc.start()
            dst = cand_rva + off_in + 5 + struct.unpack("<i", mc.group(1))[0]
            if pe.section_of(dst) == ".text" and abs(dst - cand_rva) < 0x4000:
                inner = pe.read_rva(dst, 0x130)
                if b"\xf3\x0f\xe6" in inner:  # cvtdq2pd -> double PointD!
                    return False
                if b"\x0f\x10\x08\x41\x0f\x10\x07" in inner or b"\x0f\x11\x44\x24" in inner:
                    return True
        return False

    cur_ctw = helpers.get("PWView::ConvertToWindow", 0)
    if cur_ctw and not is_convert_rect_to_window(cur_ctw):
        report.append(f"[REJECT twin] PWView::ConvertToWindow @ 0x{cur_ctw:X} was PointD, searching Rect twin...")
        del helpers["PWView::ConvertToWindow"]
        cur_ctw = 0
    if not cur_ctw and os.path.exists(REF_PATH):
        with open(REF_PATH, "r", encoding="utf-8") as rf:
            rref = json.load(rf)
        info = rref.get("helpers", {}).get("PWView::ConvertToWindow")
        if info:
            # Scan all twin matches near PWView::IsTreeVisible / .text and pick the Rect one!
            _, t_va, _, t_rp, t_rs = pe.sec_by_name[".text"]
            tbytes = pe.data[t_rp : t_rp + t_rs]
            pat = bytes.fromhex(info["pat_hex"])
            msk = bytes.fromhex(info["mask_hex"])
            lit_s, lit_l = 0, 0
            cs, cl = 0, 0
            for i, mb in enumerate(msk):
                if mb == 0xFF:
                    if cl == 0: cs = i
                    cl += 1
                    if cl > lit_l: lit_s, lit_l = cs, cl
                else:
                    cl = 0
            lit = pat[lit_s : lit_s + lit_l]
            pos = 0
            while True:
                p = tbytes.find(lit, pos)
                if p < 0: break
                pos = p + 1
                base = p - lit_s
                if base < 0 or base + len(pat) > len(tbytes): continue
                if all((not msk[k]) or tbytes[base + k] == pat[k] for k in range(len(pat))):
                    cand = t_va + base
                    if is_convert_rect_to_window(cand):
                        helpers["PWView::ConvertToWindow"] = cand
                        report.append(f"[DISAMBIG] PWView::ConvertToWindow=0x{cand:X} (verified 16B Rect callee)")
                        break

    return structs


def write_snapshot_ref(pe: PEImage) -> None:
    """Capture 5.2.1.0 RIP-masked fingerprints & metadata into profiles/csp_5.2.1.0_symref.json."""
    ref = {
        "version": pe.file_version,
        "sha256": pe.sha256,
        "pe_timestamp": pe.timestamp,
        "size_of_image": pe.size_of_image,
        "hooks": {},
        "helpers": {},
        "globals": SEED_GLOBALS,
    }
    for name, (rva, plen) in SEED_HOOKS.items():
        psz = pe.pdata_sizes.get(rva, 0)
        sig_len = min(160, psz) if psz >= 24 else 48
        pat, mask = mask_x64_fingerprint(pe, rva, sig_len)
        ref["hooks"][name] = {
            "rva_521": rva,
            "prologue_len": plen,
            "pdata_size": psz,
            "pat_hex": pat,
            "mask_hex": mask,
        }
    for name, rva in SEED_HELPERS.items():
        psz = pe.pdata_sizes.get(rva, 0)
        sig_len = min(144, psz) if psz >= 20 else 40
        pat, mask = mask_x64_fingerprint(pe, rva, sig_len)
        ref["helpers"][name] = {
            "rva_521": rva,
            "pdata_size": psz,
            "pat_hex": pat,
            "mask_hex": mask,
        }
    os.makedirs(PROFILES_DIR, exist_ok=True)
    with open(REF_PATH, "w", encoding="utf-8") as f:
        json.dump(ref, f, indent=2)
    print(f"[REF] Wrote {REF_PATH} ({len(ref['hooks'])} hooks, {len(ref['helpers'])} helpers)")


def build_map(pe: PEImage, auto_mode: bool = False) -> str:
    t0 = time.perf_counter()
    report = [
        f"CSP-Turbo Symbol Map Build Report",
        f"EXE: {pe.path}",
        f"FileVersion={pe.file_version} TimeDateStamp=0x{pe.timestamp:08X} SizeOfImage=0x{pe.size_of_image:08X}",
        f"SHA-256={pe.sha256}",
    ]

    # Step 1: Resolve RTTI vtables directly from binary (100% version-independent!)
    vtables = pe.resolve_rtti_vtables()
    report.append(f"[RTTI] Resolved {len(vtables)}/{len(RTTI_CLASSES)} vtables: " +
                  ", ".join(f"{k}=0x{v:X}" for k, v in sorted(vtables.items())))

    hooks = {}    # name -> (rva, prologue_bytes)
    helpers = {}  # name -> rva
    globals_map = {}

    # Populate RTTI virtual-slot hooks first
    for hname, (vname, slot, plen) in RTTI_HOOK_SLOTS.items():
        if vname in vtables:
            fn_rva = pe.vtable_slot_rva(vtables[vname], slot)
            if fn_rva:
                hooks[hname] = (fn_rva, pe.read_rva(fn_rva, plen))

    # Step 2: Fast path if exact known 5.2.1.0 binary, else relocate from csp_5.2.1.0_symref.json
    if pe.sha256 == SEED_521_SHA256:
        for hname, (rva, plen) in SEED_HOOKS.items():
            hooks[hname] = (rva, pe.read_rva(rva, plen))
        for fname, rva in SEED_HELPERS.items():
            helpers[fname] = rva
        for gname, rva in SEED_GLOBALS.items():
            globals_map[gname] = rva
        report.append("[MODE] Exact baseline 5.2.1.0 matched + verified against live PE.")
    else:
        if not os.path.exists(REF_PATH):
            raise RuntimeError(f"Missing reference snapshot {REF_PATH}; run --snapshot-ref on baseline first.")
        with open(REF_PATH, "r", encoding="utf-8") as f:
            ref = json.load(f)
        report.append(f"[MODE] Relocating new CSP {pe.file_version} against reference {ref['version']}...")
        for hname, info in ref["hooks"].items():
            if hname in hooks:
                continue  # already resolved via RTTI!
            rva = find_unique_by_fingerprint(pe, info["pat_hex"], info["mask_hex"], info["pdata_size"])
            if rva:
                hooks[hname] = (rva, pe.read_rva(rva, info["prologue_len"]))
            else:
                report.append(f"[MISS hook] {hname}")
        for fname, info in ref["helpers"].items():
            rva = find_unique_by_fingerprint(pe, info["pat_hex"], info["mask_hex"], info["pdata_size"])
            if rva:
                helpers[fname] = rva
            else:
                report.append(f"[MISS helper] {fname}")

    # Step 3: Run machine-code struct-offset & callee extractors (verifies AND discovers offsets on ANY CSP version!)
    structs = extract_structs_and_callees(pe, hooks, helpers, globals_map, report)

    # Step 4: Self-verify every helper lands in .text at an aligned function entry
    bad_helpers = []
    for fname, rva in list(helpers.items()):
        sec = pe.section_of(rva)
        off = pe.rva_to_off(rva)
        prev = pe.data[off - 1 : off].hex() if (off and off > 0) else ""
        head = pe.data[off : off + 4].hex() if off else ""
        if sec != ".text" or (prev not in ("cc", "90", "c3") and not head.startswith("48895c")):
            bad_helpers.append((fname, rva, sec, prev, head))
            del helpers[fname]
    if bad_helpers:
        for b in bad_helpers:
            report.append(f"[REJECT helper] {b[0]} @ 0x{b[1]:X} ({b[2]} prev={b[3]} head={b[4]})")

    # Step 5: Write profiles/csp_<sha8>.map atomically
    os.makedirs(PROFILES_DIR, exist_ok=True)
    os.makedirs(TMP_DIR, exist_ok=True)
    sha8 = pe.sha256[:8]
    map_path = os.path.join(PROFILES_DIR, f"csp_{sha8}.map")
    tmp_path = map_path + ".tmp"

    lines = [
        "# Auto-generated by scripts/build_csp_symbol_map.py — do not hand-edit blindly",
        "[meta]",
        f"version={pe.file_version}",
        f"sha256={pe.sha256}",
        f"pe_timestamp=0x{pe.timestamp:08X}",
        f"size_of_image=0x{pe.size_of_image:08X}",
        "map_format=1",
        "",
        "[vtables]",
    ]
    for k, v in sorted(vtables.items()):
        lines.append(f"{k}=0x{v:X}")

    lines += ["", "[hooks]"]
    for k, (rva, pro) in sorted(hooks.items()):
        lines.append(f"{k}=0x{rva:X}:{pro.hex().upper()}")

    lines += ["", "[helpers]"]
    for k, rva in sorted(helpers.items()):
        lines.append(f"{k}=0x{rva:X}")

    lines += ["", "[globals]"]
    for k, rva in sorted(globals_map.items()):
        lines.append(f"{k}=0x{rva:X}")

    lines += ["", "[structs]"]
    for k, off in sorted(structs.items()):
        lines.append(f"{k}=0x{off:X}")

    with open(tmp_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(tmp_path, map_path)

    dt = time.perf_counter() - t0
    summary = (
        f"[OK] Wrote {map_path} in {dt:.2f}s "
        f"(hooks={len(hooks)}, helpers={len(helpers)}, globals={len(globals_map)}, "
        f"vtables={len(vtables)}, structs={len(structs)}, rejected={len(bad_helpers)})"
    )
    report.append(summary)
    rep_path = os.path.join(TMP_DIR, f"csp_symbol_map_report_{sha8}.txt")
    with open(rep_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(report) + "\n")
    if not auto_mode:
        for l in report:
            print(l)
    return map_path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", default=DEFAULT_EXE)
    ap.add_argument("--snapshot-ref", action="store_true")
    ap.add_argument("--auto", action="store_true")
    args = ap.parse_args()

    pe = PEImage(args.exe)
    if args.snapshot_ref:
        write_snapshot_ref(pe)
    build_map(pe, auto_mode=args.auto)
    return 0


if __name__ == "__main__":
    sys.exit(main())
