"""Resolve MSVC x64 RTTI vtables, .pdata function bounds, and IAT call profiles for target CSP classes."""
from __future__ import annotations

import bisect
import json
import re
import struct
import sys
from pathlib import Path


class PE64Analyzer:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.data = path.read_bytes()
        d = self.data
        e_lfanew = struct.unpack_from("<I", d, 0x3C)[0]
        _, _, num_sec, _, _, _, opt_sz, _ = struct.unpack_from("<4sHHIIIHH", d, e_lfanew)
        opt_off = e_lfanew + 24
        self.image_base = struct.unpack_from("<Q", d, opt_off + 24)[0]
        num_rva_sizes = struct.unpack_from("<I", d, opt_off + 108)[0]
        dd_off = opt_off + 112
        self.data_dirs = [struct.unpack_from("<II", d, dd_off + i * 8) for i in range(num_rva_sizes)]

        sec_off = opt_off + opt_sz
        self.sections = []
        self.sec_by_name = {}
        for i in range(num_sec):
            off = sec_off + i * 40
            name = d[off : off + 8].rstrip(b"\x00").decode("ascii", errors="replace")
            vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", d, off + 8)
            flags = struct.unpack_from("<I", d, off + 36)[0]
            s = {"name": name, "vaddr": vaddr, "vsize": vsize, "rptr": rptr, "rsize": rsize, "flags": flags}
            self.sections.append(s)
            self.sec_by_name[name] = s

        # Load .pdata RUNTIME_FUNCTION table (sorted by begin_rva)
        pdata = self.sec_by_name[".pdata"]
        self.fn_starts: list[int] = []
        self.fn_ends: list[int] = []
        p_off = pdata["rptr"]
        p_end = p_off + (pdata["vsize"] // 12) * 12
        for off in range(p_off, p_end, 12):
            begin_rva, end_rva, _ = struct.unpack_from("<III", d, off)
            if begin_rva == 0 and end_rva == 0:
                break
            self.fn_starts.append(begin_rva)
            self.fn_ends.append(end_rva)

        # Build IAT map: iat_slot_rva -> "DLL!Func"
        self.iat_map: dict[int, str] = {}
        imp_rva, imp_size = self.data_dirs[1]
        if imp_rva and imp_size:
            off = self.rva_to_off(imp_rva)
            while off is not None:
                orig_first, _, _, name_rva, first_thunk = struct.unpack_from("<IIIII", d, off)
                if orig_first == 0 and name_rva == 0 and first_thunk == 0:
                    break
                dll_name = self.read_cstr_rva(name_rva)
                thunk_rva = orig_first if orig_first else first_thunk
                toff = self.rva_to_off(thunk_rva)
                idx = 0
                while toff is not None:
                    val = struct.unpack_from("<Q", d, toff)[0]
                    if val == 0:
                        break
                    if val & (1 << 63):
                        fn = f"ordinal#{val & 0xFFFF}"
                    else:
                        hint_off = self.rva_to_off(val & 0x7FFFFFFF)
                        if hint_off is not None:
                            end = d.find(b"\x00", hint_off + 2, min(len(d), hint_off + 512))
                            fn = d[hint_off + 2 : end].decode("ascii", errors="replace")
                        else:
                            fn = "?"
                    self.iat_map[first_thunk + idx * 8] = f"{dll_name}!{fn}"
                    toff += 8
                    idx += 1
                off += 20

    def rva_to_off(self, rva: int) -> int | None:
        for s in self.sections:
            if s["vaddr"] <= rva < s["vaddr"] + s["rsize"]:
                return s["rptr"] + (rva - s["vaddr"])
        return None

    def off_to_rva(self, off: int) -> int | None:
        for s in self.sections:
            if s["rptr"] <= off < s["rptr"] + s["rsize"]:
                return s["vaddr"] + (off - s["rptr"])
        return None

    def read_cstr_rva(self, rva: int) -> str:
        off = self.rva_to_off(rva)
        if off is None:
            return ""
        end = self.data.find(b"\x00", off, min(len(self.data), off + 512))
        return self.data[off:end].decode("ascii", errors="replace")

    def func_bounds(self, rva: int) -> tuple[int, int] | None:
        idx = bisect.bisect_right(self.fn_starts, rva) - 1
        if idx >= 0 and self.fn_starts[idx] <= rva < self.fn_ends[idx]:
            return (self.fn_starts[idx], self.fn_ends[idx])
        return None

    def is_text_va(self, va: int) -> bool:
        t = self.sec_by_name[".text"]
        rva = va - self.image_base
        return t["vaddr"] <= rva < t["vaddr"] + t["vsize"]

    def find_vtables_for_rtti(self, patterns: list[str]) -> dict[str, list[dict]]:
        """Find MSVC x64 RTTI vtables:
        TypeDescriptor (in .data): [vftable_ptr(8), spare(8), name(cstr)]
        CompleteObjectLocator (in .rdata): [sig=1(4), offset(4), cdOffset(4), pTypeDesc_rva(4), pClassDesc_rva(4), pSelf_rva(4)]
        VTable (in .rdata): [ptr_to_COL(8), method0_va(8), method1_va(8), ...]
        """
        d = self.data
        rdata = self.sec_by_name[".rdata"]
        rdata_start = rdata["rptr"]
        rdata_end = rdata_start + rdata["rsize"]
        rdata_bytes = d[rdata_start:rdata_end]

        rx = re.compile("|".join(patterns))
        results: dict[str, list[dict]] = {}

        # Scan .data for TypeDescriptor strings matching patterns
        data_sec = self.sec_by_name[".data"]
        ds = data_sec["rptr"]
        de = ds + data_sec["rsize"]
        data_slice = d[ds:de]

        td_by_rva: dict[int, str] = {}
        for m in re.finditer(rb"\.\?A[VU][^\x00]{1,220}@@", data_slice):
            name = m.group(0).decode("ascii", errors="replace")
            if not rx.search(name):
                continue
            name_off = ds + m.start()
            td_off = name_off - 16
            td_rva = self.off_to_rva(td_off)
            if td_rva is not None:
                td_by_rva[td_rva] = name

        # Search .rdata for COLs referencing those TypeDescriptor RVAs
        for td_rva, name in td_by_rva.items():
            needle = struct.pack("<I", td_rva)
            pos = 0
            while True:
                idx = rdata_bytes.find(needle, pos)
                if idx == -1:
                    break
                pos = idx + 4
                # pTypeDesc_rva is at offset +12 inside COL
                col_rel = idx - 12
                if col_rel < 0 or col_rel + 24 > len(rdata_bytes):
                    continue
                sig, obj_off, cd_off, p_td, p_chd, p_self = struct.unpack_from("<IIIIII", rdata_bytes, col_rel)
                col_rva = rdata["vaddr"] + col_rel
                if sig != 1 or p_td != td_rva or p_self != col_rva:
                    continue
                col_va = self.image_base + col_rva
                # Find pointers to col_va in .rdata (at vtable - 8)
                va_needle = struct.pack("<Q", col_va)
                vpos = 0
                while True:
                    vidx = rdata_bytes.find(va_needle, vpos)
                    if vidx == -1:
                        break
                    vpos = vidx + 8
                    vt_rva = rdata["vaddr"] + vidx + 8
                    # Collect consecutive .text pointers as virtual methods
                    methods = []
                    m_rel = vidx + 8
                    while m_rel + 8 <= len(rdata_bytes) and len(methods) < 128:
                        m_va = struct.unpack_from("<Q", rdata_bytes, m_rel)[0]
                        if not self.is_text_va(m_va):
                            break
                        m_rva = m_va - self.image_base
                        bounds = self.func_bounds(m_rva)
                        size = (bounds[1] - bounds[0]) if bounds else 0
                        methods.append({"rva": hex(m_rva), "va": hex(m_va), "size": size})
                        m_rel += 8
                    if methods:
                        results.setdefault(name, []).append(
                            {
                                "vtable_rva": hex(vt_rva),
                                "vtable_va": hex(self.image_base + vt_rva),
                                "obj_offset": obj_off,
                                "method_count": len(methods),
                                "methods": methods,
                            }
                        )
        return results

    def scan_iat_calls_in_range(self, start_rva: int, end_rva: int) -> list[str]:
        """Find direct RIP-relative IAT calls (FF 15 disp32 / FF 25 disp32) and direct calls (E8 disp32) in a function."""
        off0 = self.rva_to_off(start_rva)
        if off0 is None:
            return []
        chunk = self.data[off0 : off0 + (end_rva - start_rva)]
        hits = []
        i = 0
        n = len(chunk)
        while i < n - 6:
            b0 = chunk[i]
            if b0 == 0xFF and chunk[i + 1] in (0x15, 0x25):
                disp = struct.unpack_from("<i", chunk, i + 2)[0]
                target_rva = start_rva + i + 6 + disp
                sym = self.iat_map.get(target_rva)
                if sym:
                    hits.append(sym)
                i += 6
                continue
            i += 1
        return hits

    def scan_all_callers_of_dlls(self, dll_prefixes: tuple[str, ...]) -> dict[str, int]:
        """Count RIP-relative IAT call/jmp references across all of .text to selected DLLs."""
        text = self.sec_by_name[".text"]
        t_off = text["rptr"]
        t_vaddr = text["vaddr"]
        chunk = self.data[t_off : t_off + text["rsize"]]
        counts: dict[str, int] = {}

        # Pre-filter IAT slots of interest
        wanted = {rva: sym for rva, sym in self.iat_map.items() if sym.lower().startswith(dll_prefixes)}
        if not wanted:
            return counts

        # Search for 0xFF 0x15 and 0xFF 0x25 occurrences via bytes.find (fast C loop!)
        for opcode in (b"\xff\x15", b"\xff\x25"):
            pos = 0
            while True:
                idx = chunk.find(opcode, pos)
                if idx == -1 or idx + 6 > len(chunk):
                    break
                pos = idx + 2
                disp = struct.unpack_from("<i", chunk, idx + 2)[0]
                target_rva = t_vaddr + idx + 6 + disp
                sym = wanted.get(target_rva)
                if sym:
                    counts[sym] = counts.get(sym, 0) + 1
        return dict(sorted(counts.items(), key=lambda kv: -kv[1]))


def main() -> None:
    target = Path(sys.argv[1])
    out_dir = Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)

    pe = PE64Analyzer(target)

    print("=== 1. CALL-SITE COUNTS ACROSS .text FOR KEY PERFORMANCE DLLs ===")
    dll_counts = pe.scan_all_callers_of_dlls(
        ("zlib.dll!", "skia.dll!", "d3d11.dll!", "d2d1.dll!", "dcomp.dll!", "dxgi.dll!", "concrt140.dll!", "winmm.dll!", "gdi32.dll!", "gdiplus.dll!", "opengl32.dll!")
    )
    (out_dir / "csp_iat_callsites.json").write_text(json.dumps(dll_counts, indent=2), encoding="utf-8")
    for k, v in list(dll_counts.items())[:50]:
        print(f"  {v:5d}  {k}")

    print("\n=== 2. TARGET CLASS VTABLES ===")
    patterns = [
        r"PWTimeLinePlayer@",
        r"PWTimeLinePlayerMode@",
        r"PWRender@",
        r"PWBlockRender@",
        r"PWLayerRender@",
        r"PWCanvasView@",
        r"PWCanvasOpenGLView@",
        r"PWVOffscreen@",
        r"PWVOffscreenBlock@",
        r"PWSwapAllocator@",
        r"PWSwapCompressedMemoryAllocator@",
        r"PWZLibSwapCompressor@",
        r"PWLegacyDirectComposition",
        r"PWLegacyUXWindowSurfaceImpl@",
        r"UXGraphicsContextSkia@",
        r"UXBitmapSurfaceSkia@",
        r"PWTimer@",
        r"PWTaskQueueAsync@",
        r"PWAudioPlayer@",
    ]
    vts = pe.find_vtables_for_rtti(patterns)
    (out_dir / "csp_target_vtables.json").write_text(json.dumps(vts, indent=2), encoding="utf-8")
    for cls, entries in sorted(vts.items()):
        total_m = sum(e["method_count"] for e in entries)
        print(f"  {cls} -> {len(entries)} vtable(s), {total_m} methods, primary={entries[0]['vtable_va']}")


if __name__ == "__main__":
    main()
