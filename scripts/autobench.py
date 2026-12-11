import os
import re
import sys
import time
import struct
import zlib

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CMD_PATH = os.path.join(REPO_ROOT, "tmp", "csp_autobench_cmd.txt")
RES_PATH = os.path.join(REPO_ROOT, "tmp", "csp_autobench_result.txt")
DLL_MAP  = os.path.join(REPO_ROOT, "cpp", "csp_turbo", "build", "CSP-Turbo-Core.map")
CSP_MAP  = os.path.join(REPO_ROOT, "profiles", "csp_7bc7853a.map")


def bmp_to_png(bmp_path: str, png_path: str) -> bool:
    """Fast pure-Python 24-bit top-down/bottom-up BMP -> PNG converter (zero deps)."""
    if not os.path.exists(bmp_path):
        return False
    with open(bmp_path, "rb") as f:
        data = f.read()
    if len(data) < 54 or data[:2] != b"BM":
        return False
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp != 24:
        return False
    top_down = h < 0
    h = abs(h)
    row_stride = ((w * 3) + 3) & ~3
    raw = bytearray()
    for y in range(h):
        sy = y if top_down else (h - 1 - y)
        base = off + sy * row_stride
        row = data[base : base + w * 3]
        raw.append(0)  # PNG filter type 0
        # BGR -> RGB via slice swap
        rgb = bytearray(w * 3)
        rgb[0::3] = row[2::3]
        rgb[1::3] = row[1::3]
        rgb[2::3] = row[0::3]
        raw.extend(rgb)

    def chunk(tag: bytes, body: bytes) -> bytes:
        crc = zlib.crc32(tag + body) & 0xFFFFFFFF
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=3)
    png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    with open(png_path, "wb") as f:
        f.write(png)
    return True


def load_dll_map(path: str):
    if not os.path.exists(path):
        return []
    base = 0x180000000
    syms = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            if "Preferred load address is" in line:
                m = re.search(r"([0-9a-fA-F]+)\s*$", line)
                if m:
                    base = int(m.group(1), 16)
            m = re.match(r"\s*0001:[0-9a-fA-F]+\s+(\S+)\s+([0-9a-fA-F]{8,16})\s+f", line)
            if m:
                name = m.group(1)
                va = int(m.group(2), 16)
                rva = va - base
                if rva >= 0:
                    syms.append((rva, name))
    syms.sort()
    return syms


def load_csp_map(path: str):
    syms = {}
    if not os.path.exists(path):
        return syms
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#") or line.startswith("["):
                continue
            parts = line.split("|")
            if len(parts) >= 2 and parts[1].strip().startswith("0x"):
                try:
                    rva = int(parts[1].strip(), 16)
                    syms[rva] = parts[0].strip()
                except ValueError:
                    pass
    return syms


def lookup_dll(syms, rva: int) -> str:
    if not syms:
        return ""
    lo, hi = 0, len(syms) - 1
    best = -1
    while lo <= hi:
        mid = (lo + hi) // 2
        if syms[mid][0] <= rva:
            best = mid
            lo = mid + 1
        else:
            hi = mid - 1
    if best >= 0 and (rva - syms[best][0]) < 0x8000:
        sym = syms[best][1]
        # Clean MSVC mangled name into readable short form
        sym = re.sub(r"^\?+", "", sym)
        parts = [p for p in sym.split("@") if p and not p.startswith("$")]
        short = "::".join(reversed(parts[:3])) if len(parts) >= 2 else sym[:64]
        return f"[{short}+0x{rva - syms[best][0]:X}]"
    return ""


def resolve_hotspots(log_path: str):
    dll_syms = load_dll_map(DLL_MAP)
    csp_syms = load_csp_map(CSP_MAP)
    with open(log_path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()

    def repl_dll(m):
        rva = int(m.group(2), 16)
        lbl = lookup_dll(dll_syms, rva)
        return f"{m.group(0)} {lbl}" if lbl else m.group(0)

    def repl_csp(m):
        rva = int(m.group(1), 16)
        lbl = csp_syms.get(rva, "")
        return f"{m.group(0)} [{lbl}]" if lbl else m.group(0)

    text = re.sub(r"(CSP-Turbo-Core[^\s+]*\+0x)([0-9A-Fa-f]+)", repl_dll, text)
    text = re.sub(r"CSP\+0x([0-9A-Fa-f]+)\s+\(0x[0-9A-Fa-f]+\)", repl_csp, text)
    print(text)


def send_cmd(cmd: str, timeout: float = 20.0) -> str:
    if os.path.exists(RES_PATH):
        os.remove(RES_PATH)
    with open(CMD_PATH, "w", encoding="utf-8") as f:
        f.write(cmd.strip() + "\n")
    t0 = time.monotonic()
    while time.monotonic() - t0 < timeout:
        if os.path.exists(RES_PATH):
            time.sleep(0.05)
            with open(RES_PATH, "r", encoding="utf-8", errors="replace") as f:
                res = f.read()
            # Auto-convert any BMPs mentioned in result to PNG for easy viewing
            for m in re.finditer(r"(?:path|mid_bmp)=(L:\\[^\r\n]+\.bmp)", res):
                bmp = m.group(1)
                if os.path.exists(bmp):
                    png = bmp[:-4] + ".png"
                    if bmp_to_png(bmp, png):
                        res += f"png={png}\n"
            return res
        time.sleep(0.1)
    return "ERR timeout waiting for CSP AutoBench response"


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: py -3 scripts/autobench.py <cmd...> | resolve <hotspots.log> | bmp2png <in.bmp> <out.png>")
        sys.exit(1)
    if sys.argv[1] == "resolve":
        resolve_hotspots(sys.argv[2])
    elif sys.argv[1] == "bmp2png":
        ok = bmp_to_png(sys.argv[2], sys.argv[3])
        print("OK" if ok else "ERR")
    else:
        print(send_cmd(" ".join(sys.argv[1:])))
