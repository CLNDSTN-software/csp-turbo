r"""Snapshot a complete reference fingerprint database of the currently installed
CLIPStudioPaint.exe for EVERY RVA referenced across cpp/csp_turbo/src/.

Run BEFORE upgrading Clip Studio Paint so scripts/migrate_csp_version.py can
automatically relocate all ~300+ unique RVAs and audit all 118+ hook prologues
in the new version.
"""
from __future__ import annotations

import hashlib
import json
import re
import struct
import sys
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXE = Path(r"C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe")
SRC_DIR = REPO_ROOT / "cpp" / "csp_turbo" / "src"
VERIFY_PY = REPO_ROOT / "scripts" / "verify_csp_turbo_dll.py"
PROFILES_DIR = REPO_ROOT / "profiles"


class PEImage:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.data = path.read_bytes()
        self.sha256 = hashlib.sha256(self.data).hexdigest()

        pe_off = struct.unpack_from("<I", self.data, 0x3C)[0]
        sig, machine, nsec, ts, _, _, opt_sz, _ = struct.unpack_from("<4sHHIIIHH", self.data, pe_off)
        assert sig == b"PE\x00\x00", "Invalid PE signature"
        self.timestamp = ts
        opt_off = pe_off + 24
        self.image_base = struct.unpack_from("<Q", self.data, opt_off + 24)[0]
        self.size_of_image = struct.unpack_from("<I", self.data, opt_off + 56)[0]

        # Data directories (PE32+ starts at opt_off + 112)
        self.pdata_rva, self.pdata_size = struct.unpack_from("<II", self.data, opt_off + 112 + 3 * 8)

        self.sections: List[Tuple[str, int, int, int, int]] = []
        sec_off = opt_off + opt_sz
        for i in range(nsec):
            name_b, vsize, va, rsize, rptr = struct.unpack_from("<8sIIII", self.data, sec_off + i * 40)
            name = name_b.rstrip(b"\x00").decode("latin1", errors="replace")
            self.sections.append((name, va, vsize, rptr, rsize))

        self.pdata: List[Tuple[int, int]] = self._load_pdata()
        self.pdata_starts = [b for b, _ in self.pdata]

    def _load_pdata(self) -> List[Tuple[int, int]]:
        if not self.pdata_rva or not self.pdata_size:
            return []
        off = self.rva_to_off(self.pdata_rva)
        if off is None:
            return []
        out: List[Tuple[int, int]] = []
        end = off + self.pdata_size
        pos = off
        while pos + 12 <= end:
            b, e, _ = struct.unpack_from("<III", self.data, pos)
            if b == 0 and e == 0:
                break
            if e > b:
                out.append((b, e))
            pos += 12
        out.sort()
        return out

    def rva_to_off(self, rva: int) -> Optional[int]:
        for _, va, vsize, rptr, rsize in self.sections:
            if va <= rva < va + max(vsize, rsize):
                rel = rva - va
                if rel < rsize:
                    return rptr + rel
                return None
        return None

    def rva_section(self, rva: int) -> str:
        for name, va, vsize, _, rsize in self.sections:
            if va <= rva < va + max(vsize, rsize):
                return name
        return "UNKNOWN"

    def read_rva(self, rva: int, n: int) -> bytes:
        off = self.rva_to_off(rva)
        if off is None:
            return b""
        return self.data[off : off + n]

    def find_pdata_func(self, rva: int) -> Optional[Tuple[int, int]]:
        import bisect
        idx = bisect.bisect_right(self.pdata_starts, rva) - 1
        if 0 <= idx < len(self.pdata):
            b, e = self.pdata[idx]
            if b <= rva < e:
                return (b, e)
        return None

    def read_cstring_or_wstring(self, rva: int) -> Optional[str]:
        raw = self.read_rva(rva, 96)
        if len(raw) < 4:
            return None
        # Check ASCII / RTTI string
        if 0x20 <= raw[0] <= 0x7E and 0x20 <= raw[1] <= 0x7E:
            nul = raw.find(b"\x00")
            if 4 <= nul <= 90:
                s = raw[:nul]
                if all(0x20 <= b <= 0x7E for b in s):
                    return "A:" + s.decode("ascii")
        # Check UTF-16LE string
        if 0x20 <= raw[0] <= 0x7E and raw[1] == 0 and 0x20 <= raw[2] <= 0x7E and raw[3] == 0:
            chars = []
            for i in range(0, min(len(raw) - 1, 90), 2):
                ch = raw[i] | (raw[i + 1] << 8)
                if ch == 0:
                    break
                if 0x20 <= ch <= 0x7E:
                    chars.append(chr(ch))
                else:
                    return None
            if len(chars) >= 4:
                return "W:" + "".join(chars)
        return None


# Compact, zero-dependency x64 instruction length + relocation-mask decoder.
# Decodes common MSVC x64 prologues & bodies accurately enough to wildcard:
#   - E8/E9 rel32, 0F 8x rel32
#   - RIP-relative ModRM (mod=00, rm=101) disp32
# Returns list of (inst_len, reloc_offset_in_inst, reloc_kind)
def decode_x64_inst(buf: bytes, pos: int) -> Tuple[int, Optional[int], Optional[str]]:
    n = len(buf)
    start = pos
    if pos >= n:
        return (1, None, None)

    has_66 = False
    has_rex = False
    rex_w = False

    # Legacy prefixes
    while pos < n and buf[pos] in (0x66, 0x67, 0xF0, 0xF2, 0xF3, 0x2E, 0x3E, 0x26, 0x64, 0x65, 0x36):
        if buf[pos] == 0x66:
            has_66 = True
        pos += 1
    if pos < n and 0x40 <= buf[pos] <= 0x4F:
        has_rex = True
        rex_w = (buf[pos] & 0x08) != 0
        pos += 1
    if pos >= n:
        return (n - start, None, None)

    op = buf[pos]
    pos += 1

    # Single-byte no-ModRM opcodes
    if 0x50 <= op <= 0x5F or op in (0x90, 0xC3, 0xC9, 0xCC, 0x99, 0x98, 0x9C, 0x9D):
        return (pos - start, None, None)
    if op in (0xEB, 0xCD) or (0x70 <= op <= 0x7F):
        return (min(n, pos + 1) - start, None, None)
    if op in (0xE8, 0xE9):
        return (min(n, pos + 4) - start, pos - start, "rel32")
    if op in (0x68, 0x05, 0x0D, 0x15, 0x1D, 0x25, 0x2D, 0x35, 0x3D, 0xA9):
        imm = 2 if has_66 else 4
        return (min(n, pos + imm) - start, None, None)
    if op in (0x6A, 0x04, 0x0C, 0x14, 0x1C, 0x24, 0x2C, 0x34, 0x3C, 0xA8):
        return (min(n, pos + 1) - start, None, None)
    if 0xB0 <= op <= 0xB7:
        return (min(n, pos + 1) - start, None, None)
    if 0xB8 <= op <= 0xBF:
        imm = 8 if rex_w else (2 if has_66 else 4)
        return (min(n, pos + imm) - start, None, None)
    if op in (0xC2,):
        return (min(n, pos + 2) - start, None, None)

    # 2-byte / 3-byte 0F opcodes
    is_0f = False
    op2 = 0
    if op == 0x0F:
        is_0f = True
        if pos >= n:
            return (n - start, None, None)
        op2 = buf[pos]
        pos += 1
        if 0x80 <= op2 <= 0x8F:
            return (min(n, pos + 4) - start, pos - start, "rel32")
        if op2 in (0x05, 0x0B, 0x31, 0xA2, 0xC8, 0xC9, 0xCA, 0xCB, 0xCC, 0xCD, 0xCE, 0xCF):
            return (pos - start, None, None)
        if op2 in (0x38, 0x3A):
            if pos >= n:
                return (n - start, None, None)
            pos += 1  # op3

    # ModRM decoding
    if pos >= n:
        return (n - start, None, None)
    modrm = buf[pos]
    pos += 1
    mod = (modrm >> 6) & 3
    reg = (modrm >> 3) & 7
    rm = modrm & 7

    reloc_off = None
    reloc_kind = None

    if mod != 3 and rm == 4:
        # SIB byte
        if pos >= n:
            return (n - start, None, None)
        sib = buf[pos]
        pos += 1
        base = sib & 7
        if mod == 0 and base == 5:
            pos += 4
    elif mod == 0 and rm == 5:
        # RIP-relative disp32!
        reloc_off = pos - start
        reloc_kind = "rip32"
        pos += 4

    if mod == 1:
        pos += 1
    elif mod == 2:
        pos += 4

    # Immediate bytes for ModRM opcodes
    if not is_0f:
        if op in (0x80, 0x83, 0xC0, 0xC1, 0xC6, 0x6B):
            pos += 1
        elif op in (0x81, 0xC7, 0x69):
            pos += 2 if has_66 else 4
        elif op == 0xF6 and reg in (0, 1):
            pos += 1
        elif op == 0xF7 and reg in (0, 1):
            pos += 2 if has_66 else 4
    else:
        if op2 in (0xBA, 0x70, 0x71, 0x72, 0x73, 0xA4, 0xAC, 0xC2, 0xC4, 0xC5, 0xC6) or op2 == 0x3A:
            pos += 1

    return (min(n, pos) - start, reloc_off, reloc_kind)


def normalize_signature(pe: PEImage, rva: int, max_bytes: int = 80) -> Dict:
    raw = pe.read_rva(rva, max_bytes)
    if not raw:
        return {"sig": "", "raw_hex": "", "callees": [], "strings": [], "inst_lens": []}
    sig_parts: List[str] = []
    callees: List[int] = []
    strings: List[str] = []
    inst_lens: List[int] = []
    pos = 0
    while pos < len(raw):
        ilen, roff, rkind = decode_x64_inst(raw, pos)
        if ilen <= 0:
            break
        if pos + ilen > len(raw):
            break
        inst_lens.append(ilen)
        inst_bytes = raw[pos : pos + ilen]
        # Stop at INT3 padding after RET
        if pos > 0 and inst_bytes == b"\xCC":
            break
        for i, b in enumerate(inst_bytes):
            if roff is not None and roff <= i < roff + 4:
                sig_parts.append("??")
            else:
                sig_parts.append(f"{b:02X}")
        if roff is not None and roff + 4 <= ilen:
            disp = struct.unpack_from("<i", inst_bytes, roff)[0]
            target_rva = rva + pos + ilen + disp
            if rkind == "rel32" and inst_bytes[0] == 0xE8:
                callees.append(target_rva)
            elif rkind == "rip32":
                s = pe.read_cstring_or_wstring(target_rva)
                if s and s not in strings:
                    strings.append(s)
        pos += ilen
        if inst_bytes == b"\xC3" and pos >= 16:
            break
    return {
        "sig": " ".join(sig_parts),
        "raw_hex": raw[:32].hex().upper(),
        "callees": callees[:12],
        "strings": strings[:8],
        "inst_lens": inst_lens[:16],
    }


def scan_function_strings_and_calls(pe: PEImage, func_start: int, func_end: int) -> Tuple[List[str], List[int]]:
    size = min(func_end - func_start, 4096)
    raw = pe.read_rva(func_start, size)
    strings: List[str] = []
    callees: List[int] = []
    pos = 0
    while pos < len(raw):
        ilen, roff, rkind = decode_x64_inst(raw, pos)
        if ilen <= 0 or pos + ilen > len(raw):
            break
        if roff is not None and roff + 4 <= ilen:
            disp = struct.unpack_from("<i", raw, pos + roff)[0]
            target_rva = func_start + pos + ilen + disp
            if rkind == "rel32" and raw[pos] == 0xE8:
                if target_rva not in callees and len(callees) < 24:
                    callees.append(target_rva)
            elif rkind == "rip32":
                s = pe.read_cstring_or_wstring(target_rva)
                if s and s not in strings and len(strings) < 12:
                    strings.append(s)
        pos += ilen
    return strings, callees


def get_exe_file_version(exe: Path) -> str:
    import ctypes
    GetFileVersionInfoSizeW = ctypes.windll.version.GetFileVersionInfoSizeW
    GetFileVersionInfoW = ctypes.windll.version.GetFileVersionInfoW
    VerQueryValueW = ctypes.windll.version.VerQueryValueW
    dummy = ctypes.c_uint32(0)
    sz = GetFileVersionInfoSizeW(str(exe), ctypes.byref(dummy))
    if not sz:
        return "unknown"
    buf = ctypes.create_string_buffer(sz)
    if not GetFileVersionInfoW(str(exe), 0, sz, buf):
        return "unknown"
    ptr = ctypes.c_void_p()
    flen = ctypes.c_uint(0)
    if not VerQueryValueW(buf, "\\", ctypes.byref(ptr), ctypes.byref(flen)):
        return "unknown"
    # VS_FIXEDFILEINFO: dwFileVersionMS @ +8, dwFileVersionLS @ +12
    raw = ctypes.string_at(ptr.value, 52)
    ms, ls = struct.unpack_from("<II", raw, 8)
    return f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"


def collect_source_rvas() -> Dict[int, Dict]:
    entries: Dict[int, Dict] = {}

    def ensure(rva: int) -> Dict:
        if rva not in entries:
            entries[rva] = {
                "rva": rva,
                "rva_hex": f"0x{rva:X}",
                "hook_name": None,
                "prologue_sym": None,
                "prologue_hex": None,
                "refs": [],
            }
        return entries[rva]

    # 1. Load canonical hook names from verify_csp_turbo_dll.py
    verify_txt = VERIFY_PY.read_text(encoding="utf-8")
    dll_txt = (SRC_DIR / "dllmain.cpp").read_text(encoding="utf-8")
    for m in re.finditer(r'\("([^"]+)",\s*(0x[0-9A-Fa-f]+),\s*"([^"]+)"\)', verify_txt):
        hname, rva_s, psym = m.group(1), m.group(2), m.group(3)
        rva = int(rva_s, 16)
        e = ensure(rva)
        e["hook_name"] = hname
        e["prologue_sym"] = psym
        pm = re.search(rf"{psym}\[\d+\]\s*=\s*\{{([^}}]+)\}}", dll_txt)
        if pm:
            body = re.sub(r"//[^\n]*", "", pm.group(1))
            b = bytes(int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]{2}", body))
            e["prologue_hex"] = b.hex().upper()

    # 2. Scan every .hpp and .cpp in src/ for kRva* and base + 0x...
    for p in sorted(SRC_DIR.glob("*")):
        if p.suffix not in (".hpp", ".cpp", ".h"):
            continue
        lines = p.read_text(encoding="utf-8", errors="ignore").splitlines()
        for ln_no, line in enumerate(lines, 1):
            for m in re.finditer(r"(kRva\w+)\s*=\s*(0x[0-9A-Fa-f]+)", line):
                rva = int(m.group(2), 16)
                if 0x1000 <= rva < 0x8000000:
                    e = ensure(rva)
                    e["refs"].append({"file": p.name, "line": ln_no, "sym": m.group(1)})
            for m in re.finditer(r"(?:base|exe_base)\s*\+\s*(0x[0-9A-Fa-f]{5,8})", line):
                rva = int(m.group(1), 16)
                if 0x1000 <= rva < 0x8000000:
                    e = ensure(rva)
                    e["refs"].append({"file": p.name, "line": ln_no, "sym": line.strip()[:80]})
    return entries


def find_data_xrefs_in_text(pe: PEImage, data_rvas: set[int]) -> Dict[int, List[Dict]]:
    """Find code sites in .text that reference each .rdata/.data/.bss RVA via RIP-relative disp32."""
    out: Dict[int, List[Dict]] = {r: [] for r in data_rvas}
    if not data_rvas:
        return out
    min_rva = min(data_rvas)
    max_rva = max(data_rvas)
    text_sec = next((s for s in pe.sections if s[0] == ".text"), None)
    if not text_sec:
        return out
    _, t_va, _, t_rptr, t_rsize = text_sec
    code = pe.data[t_rptr : t_rptr + t_rsize]
    n = len(code)
    for pos in range(n - 7):
        b0 = code[pos]
        inst_len = 0
        disp_off = 0
        if b0 in (0x48, 0x4C, 0x44) and code[pos + 1] in (0x8D, 0x8B, 0x89, 0x39, 0x3B) and (code[pos + 2] & 0xC7) == 0x05:
            inst_len = 7
            disp_off = 3
        elif b0 == 0xFF and code[pos + 1] in (0x15, 0x25):
            # call qword ptr [rip+disp32] / jmp qword ptr [rip+disp32] (GL proc slots!)
            inst_len = 6
            disp_off = 2
        elif b0 in (0x8B, 0x89, 0x83, 0x39, 0x3B) and (code[pos + 1] & 0xC7) == 0x05:
            inst_len = 6
            disp_off = 2
        else:
            continue
        disp = struct.unpack_from("<i", code, pos + disp_off)[0]
        tgt = t_va + pos + inst_len + disp
        if min_rva <= tgt <= max_rva and tgt in out and len(out[tgt]) < 4:
            site_rva = t_va + pos
            pf = pe.find_pdata_func(site_rva)
            if pf:
                fstart, _ = pf
                out[tgt].append({
                    "func_rva": fstart,
                    "func_offset": site_rva - fstart,
                    "disp_off": disp_off,
                    "inst_len": inst_len,
                    "func_sig": normalize_signature(pe, fstart, 64)["sig"],
                })
    return out


def find_callers_in_text(pe: PEImage, tiny_code_rvas: set[int]) -> Dict[int, List[Dict]]:
    """Find E8 direct callers for tiny (<20B) code functions so they can be relocated via caller graph!"""
    out: Dict[int, List[Dict]] = {r: [] for r in tiny_code_rvas}
    if not tiny_code_rvas:
        return out
    min_rva = min(tiny_code_rvas)
    max_rva = max(tiny_code_rvas)
    text_sec = next((s for s in pe.sections if s[0] == ".text"), None)
    if not text_sec:
        return out
    _, t_va, _, t_rptr, t_rsize = text_sec
    code = pe.data[t_rptr : t_rptr + t_rsize]
    idx = 0
    end = len(code) - 5
    while True:
        idx = code.find(b"\xE8", idx)
        if idx == -1 or idx > end:
            break
        disp = struct.unpack_from("<i", code, idx + 1)[0]
        tgt = t_va + idx + 5 + disp
        if min_rva <= tgt <= max_rva and tgt in out and len(out[tgt]) < 4:
            site_rva = t_va + idx
            pf = pe.find_pdata_func(site_rva)
            if pf and (pf[1] - pf[0]) >= 32:
                fstart = pf[0]
                out[tgt].append({
                    "func_rva": fstart,
                    "func_offset": site_rva - fstart,
                    "func_sig": normalize_signature(pe, fstart, 64)["sig"],
                })
        idx += 1
    return out


def main() -> None:
    exe = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_EXE
    pe = PEImage(exe)
    ver = get_exe_file_version(exe)
    print(f"[Snapshot] Reading {exe} (FileVersion={ver}, SHA256={pe.sha256[:16]}..., pdata={len(pe.pdata)} funcs)")

    entries = collect_source_rvas()
    print(f"[Snapshot] Collected {len(entries)} unique RVAs across {SRC_DIR}")

    data_rvas = set()
    tiny_code_rvas = set()
    for rva, e in entries.items():
        sec = pe.rva_section(rva)
        e["section"] = sec
        if sec == ".text":
            pf = pe.find_pdata_func(rva)
            e["func_start"] = pf[0] if pf else rva
            e["func_end"] = pf[1] if pf else rva + 64
            e["offset_in_func"] = rva - e["func_start"]
            sig_info = normalize_signature(pe, rva, 96)
            e["sig"] = sig_info["sig"]
            e["raw_hex"] = sig_info["raw_hex"]
            e["inst_lens"] = sig_info["inst_lens"]
            strs, calls = scan_function_strings_and_calls(pe, e["func_start"], e["func_end"])
            e["strings"] = strs
            e["callees"] = calls
            if len(sig_info["sig"].split()) < 24:
                tiny_code_rvas.add(rva)
        else:
            e["raw_hex"] = pe.read_rva(rva, 64).hex().upper()
            data_rvas.add(rva)

    print(f"[Snapshot] Scanning .text for RIP-relative xrefs to {len(data_rvas)} data/vtable RVAs and callers for {len(tiny_code_rvas)} tiny functions...")
    xrefs = find_data_xrefs_in_text(pe, data_rvas)
    for rva, xr in xrefs.items():
        entries[rva]["code_xrefs"] = xr
    callers = find_callers_in_text(pe, tiny_code_rvas)
    for rva, cr in callers.items():
        entries[rva]["code_callers"] = cr

    PROFILES_DIR.mkdir(parents=True, exist_ok=True)
    out_path = PROFILES_DIR / f"csp_{ver}_ref.json"
    doc = {
        "captured_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "exe_path": str(exe),
        "file_version": ver,
        "sha256": pe.sha256,
        "pe_timestamp": f"0x{pe.timestamp:08X}",
        "size_of_image": f"0x{pe.size_of_image:08X}",
        "pdata_func_count": len(pe.pdata),
        "rva_count": len(entries),
        "entries": [entries[k] for k in sorted(entries.keys())],
    }
    out_path.write_text(json.dumps(doc, indent=2), encoding="utf-8")
    hooked = sum(1 for e in entries.values() if e["hook_name"])
    print(f"[PASS] Wrote {out_path} ({len(entries)} unique RVAs, {hooked} hooked functions, {len(data_rvas)} data/vtable RVAs)")


if __name__ == "__main__":
    main()
