"""Audit every `exe_base + 0x...` helper RVA across active CSP-Turbo headers
against the installed CLIPStudioPaint.exe PE sections & function alignment.

Run after any CSP version migration (before launching CSP):
    py -3 scripts/audit_active_rvas.py
"""
import os
import re
import struct
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE_PATH = r"C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe"
SRC_DIR = os.path.join(REPO_ROOT, "cpp", "csp_turbo", "src")

ACTIVE_HEADERS = [
    "freeze_killers_v27.hpp",
    "file_load_turbo.hpp",
    "canvas_mt_turbo.hpp",
    "anim_preview_turbo.hpp",
    "auto_tool_switch.hpp",
    "expanded_auto_actions.hpp",
    "running_file_history.hpp",
    "turbo_features_panel.hpp",
    "timeline_temp_loop.hpp",
    "csp_theme.hpp",
    "clip_save_turbo.hpp",
    "startup_and_io_turbo.hpp",
    "bilinear_avx2.hpp",
    "swap_lz4.hpp",
    "sqlite_turbo.hpp",
    "parallel_for_turbo.hpp",
    "paste_folder_turbo.hpp",
]


def load_pe_sections(exe_path: str):
    with open(exe_path, "rb") as f:
        pe = f.read()
    pe_off = struct.unpack_from("<I", pe, 0x3C)[0]
    nsec = struct.unpack_from("<H", pe, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", pe, pe_off + 20)[0]
    sec_off = pe_off + 24 + opt_sz
    secs = []
    for i in range(nsec):
        o = sec_off + i * 40
        name = pe[o : o + 8].split(b"\0")[0].decode("ascii", "ignore")
        vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", pe, o + 8)
        secs.append((name, vaddr, vsize, rptr, rsize))
    return pe, secs


def rva_info(pe: bytes, secs, rva: int):
    for name, va, vs, rp, rs in secs:
        if va <= rva < va + max(vs, rs):
            off = rp + (rva - va)
            b = pe[off : off + 8]
            prev = pe[off - 1 : off] if off > 0 else b""
            return name, prev.hex(), b.hex(" ")
    return "OOB", "", ""


def main() -> int:
    pe, secs = load_pe_sections(EXE_PATH)
    pat = re.compile(r"(?:exe_base|g_exe_base|module_base)\s*\+\s*(0x[0-9a-fA-F]+)ULL?")
    checked = 0
    suspects = 0

    for fn in ACTIVE_HEADERS:
        path = os.path.join(SRC_DIR, fn)
        if not os.path.exists(path):
            continue
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            for lineno, line in enumerate(f, 1):
                s = line.strip()
                if s.startswith("//"):
                    continue
                for m in pat.finditer(line):
                    val = int(m.group(1), 16)
                    if val < 0x1000 or val >= 0x06750000:
                        continue
                    checked += 1
                    sec, prev, hx = rva_info(pe, secs, val)
                    is_aligned_fn = prev in ("cc", "90", "c3") or hx.startswith("48 89 5c")
                    if sec == "OOB" or (sec == ".text" and not is_aligned_fn):
                        print(f"[SUSPECT] {fn}:{lineno}: {m.group(1)} ({sec}, prev={prev}) [{hx}] | {s[:80]}")
                        suspects += 1

    print(f"Checked {checked} helper RVAs across {len(ACTIVE_HEADERS)} active headers: {suspects} suspect(s).")
    return 1 if suspects else 0


if __name__ == "__main__":
    sys.exit(main())
