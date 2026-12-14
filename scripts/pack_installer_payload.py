"""Package CSP-Turbo.dll into an LZMS-compressed Win32 RCDATA resource, generate a flat
multi-resolution studio .ico, manifest, VERSIONINFO .rc, and C++ payload metadata header
for the standalone 1-click CSP-Turbo-Setup.exe installer.

Uses Python standard library + native Windows cabinet.dll only (zero third-party packages).
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import re
import struct
import zlib
from pathlib import Path

COMPRESS_ALGORITHM_LZMS = 5
RES_ID_APP_ICON = 101
RES_ID_TURBO_DLL = 201


def compress_lzms(raw: bytes) -> bytes:
    cab = ctypes.WinDLL("cabinet.dll")
    h_comp = ctypes.c_void_p()
    if not cab.CreateCompressor(COMPRESS_ALGORITHM_LZMS, None, ctypes.byref(h_comp)):
        raise OSError(f"CreateCompressor(LZMS) failed: {ctypes.GetLastError()}")
    try:
        comp_size = ctypes.c_size_t(0)
        raw_buf = (ctypes.c_ubyte * len(raw)).from_buffer_copy(raw)
        cab.Compress(h_comp, raw_buf, len(raw), None, 0, ctypes.byref(comp_size))
        if comp_size.value == 0:
            raise OSError(f"Compress size query failed: {ctypes.GetLastError()}")
        out_buf = (ctypes.c_ubyte * comp_size.value)()
        written = ctypes.c_size_t(0)
        ok = cab.Compress(h_comp, raw_buf, len(raw), out_buf, comp_size.value, ctypes.byref(written))
        if not ok:
            raise OSError(f"Compress(LZMS) failed: {ctypes.GetLastError()}")
        compressed = bytes(out_buf[: written.value])
    finally:
        cab.CloseCompressor(h_comp)

    # Round-trip verify with CreateDecompressor right at build time
    h_dec = ctypes.c_void_p()
    if not cab.CreateDecompressor(COMPRESS_ALGORITHM_LZMS, None, ctypes.byref(h_dec)):
        raise OSError(f"CreateDecompressor(LZMS) failed: {ctypes.GetLastError()}")
    try:
        dec_buf = (ctypes.c_ubyte * len(raw))()
        comp_buf = (ctypes.c_ubyte * len(compressed)).from_buffer_copy(compressed)
        dec_written = ctypes.c_size_t(0)
        ok = cab.Decompress(h_dec, comp_buf, len(compressed), dec_buf, len(raw), ctypes.byref(dec_written))
        if not ok or dec_written.value != len(raw) or bytes(dec_buf) != raw:
            raise RuntimeError("LZMS round-trip verification mismatch")
    finally:
        cab.CloseDecompressor(h_dec)
    return compressed


def _encode_png_rgba(w: int, h: int, rgba: bytes) -> bytes:
    def chunk(tag: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

    rows = bytearray()
    stride = w * 4
    for y in range(h):
        rows.append(0)  # filter type 0 (None)
        rows.extend(rgba[y * stride : (y + 1) * stride])
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(rows), 9)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def _point_in_poly(px: float, py: float, poly: list[tuple[float, float]]) -> bool:
    inside = False
    n = len(poly)
    j = n - 1
    for i in range(n):
        xi, yi = poly[i]
        xj, yj = poly[j]
        if ((yi > py) != (yj > py)) and (px < (xj - xi) * (py - yi) / (yj - yi + 1e-12) + xi):
            inside = not inside
        j = i
    return inside


def _rounded_rect_sdf(px: float, py: float, half: float, radius: float) -> float:
    qx = abs(px - 0.5) - (half - radius)
    qy = abs(py - 0.5) - (half - radius)
    dx = max(qx, 0.0)
    dy = max(qy, 0.0)
    return (dx * dx + dy * dy) ** 0.5 + min(max(qx, qy), 0.0) - radius


def _render_icon_png(size: int) -> bytes:
    # Supersampled 2x2 flat geometric CSP-Turbo studio mark matching installer_ui.hpp
    ss = 2 if size <= 48 else 1
    main_blade = [(0.25, 0.23), (0.44, 0.23), (0.66, 0.50), (0.44, 0.77), (0.25, 0.77), (0.47, 0.50)]
    accent_blade = [(0.54, 0.29), (0.68, 0.29), (0.84, 0.50), (0.68, 0.71), (0.54, 0.71), (0.70, 0.50)]
    border_w = max(0.035, 1.35 / size)
    half = 0.46
    rad = 0.11

    out = bytearray(size * size * 4)
    inv_n = 1.0 / (ss * ss)
    for y in range(size):
        for x in range(size):
            ar = ag = ab = aa = 0.0
            for sy in range(ss):
                py = (y + (sy + 0.5) / ss) / size
                for sx in range(ss):
                    px = (x + (sx + 0.5) / ss) / size
                    d = _rounded_rect_sdf(px, py, half, rad)
                    if d > 0.0:
                        continue
                    if _point_in_poly(px, py, main_blade):
                        r, g, b, a = 0xEF, 0xEF, 0xF3, 255
                    elif _point_in_poly(px, py, accent_blade):
                        r, g, b, a = 0x5E, 0x86, 0xC0, 255
                    elif d > -border_w:
                        r, g, b, a = 0x52, 0x52, 0x5E, 255
                    else:
                        r, g, b, a = 0x2E, 0x2E, 0x35, 255
                    ar += r
                    ag += g
                    ab += b
                    aa += a
            idx = (y * size + x) * 4
            if aa > 0.0:
                hits = aa / 255.0
                out[idx] = min(255, int(round(ar / hits)))
                out[idx + 1] = min(255, int(round(ag / hits)))
                out[idx + 2] = min(255, int(round(ab / hits)))
                out[idx + 3] = min(255, int(round(aa * inv_n)))
    return _encode_png_rgba(size, size, bytes(out))


def build_ico(out_path: Path) -> None:
    sizes = [16, 24, 32, 48, 256]
    frames = [(s, _render_icon_png(s)) for s in sizes]
    header = struct.pack("<HHH", 0, 1, len(frames))
    dir_entries = bytearray()
    offset = 6 + 16 * len(frames)
    for s, png in frames:
        bdim = 0 if s >= 256 else s
        dir_entries.extend(struct.pack("<BBBBHHII", bdim, bdim, 0, 0, 1, 32, len(png), offset))
        offset += len(png)
    payload = header + bytes(dir_entries) + b"".join(png for _, png in frames)
    if not out_path.exists() or out_path.read_bytes() != payload:
        out_path.write_bytes(payload)


def read_pe_file_version_py(dll_path: Path) -> str | None:
    try:
        ver_dll = ctypes.WinDLL("version.dll")
        dummy = ctypes.c_uint32(0)
        sz = ver_dll.GetFileVersionInfoSizeW(str(dll_path), ctypes.byref(dummy))
        if not sz:
            return None
        buf = (ctypes.c_ubyte * sz)()
        if not ver_dll.GetFileVersionInfoW(str(dll_path), 0, sz, buf):
            return None
        p_val = ctypes.c_void_p()
        v_len = ctypes.c_uint(0)
        if ver_dll.VerQueryValueW(buf, r"\StringFileInfo\040904b0\FileVersion", ctypes.byref(p_val), ctypes.byref(v_len)):
            if p_val.value and v_len.value > 0:
                return ctypes.wstring_at(p_val.value).strip()
    except Exception:
        return None
    return None


_RELEASE_VERSION_RE = re.compile(r"^(\d+)\.(\d+)\.(\d+)$")


class PayloadVersionError(ValueError):
    """The DLL about to be packed is not the clean release build for repo VERSION."""


def read_repo_version(repo_root: Path) -> str:
    version_file = repo_root / "VERSION"
    if not version_file.is_file():
        raise PayloadVersionError(f"Repo VERSION file not found: {version_file}")
    ver = version_file.read_text(encoding="utf-8").strip()
    if not _RELEASE_VERSION_RE.match(ver):
        raise PayloadVersionError(f"Invalid repo VERSION {ver!r} (expected X.Y.Z)")
    return ver


def resolve_payload_version(
    dll_version: str | None,
    override: str | None,
    repo_version: str,
    allow_mismatch: bool = False,
) -> str:
    """Return the version string to stamp into the installer, or raise PayloadVersionError.

    Guards against packing a stale or development DLL:
      * the DLL must carry a VERSIONINFO FileVersion (release builds always do);
      * dev builds ("X.Y.Z_dev_N") are always rejected, even with allow_mismatch;
      * the version must be a clean "X.Y.Z" equal to repo VERSION;
      * an explicit --version override must agree with the DLL's own FileVersion.
    allow_mismatch (tests only) relaxes the VERSION equality and the missing-VERSIONINFO checks.
    """
    candidates = [v.strip() for v in (dll_version, override) if v]
    for v in candidates:
        if "_dev" in v.lower() or "-dev" in v.lower():
            raise PayloadVersionError(
                f"Refusing to pack development build version {v!r}; build with -ReleaseSingleDll"
            )
    if dll_version is None and not allow_mismatch:
        raise PayloadVersionError("Payload DLL has no readable VERSIONINFO FileVersion (not a release build)")
    ver = (override or dll_version or repo_version).strip()
    if not _RELEASE_VERSION_RE.match(ver):
        raise PayloadVersionError(f"Invalid payload version {ver!r} (expected clean X.Y.Z)")
    if override and dll_version and override.strip() != dll_version.strip() and not allow_mismatch:
        raise PayloadVersionError(
            f"--version {override!r} does not match the DLL's FileVersion {dll_version!r}"
        )
    if ver != repo_version and not allow_mismatch:
        raise PayloadVersionError(
            f"Payload DLL version {ver!r} does not match repo VERSION {repo_version!r} "
            "(stale DLL? rebuild with -ReleaseSingleDll)"
        )
    return ver


def main() -> None:
    ap = argparse.ArgumentParser(description="Pack CSP-Turbo.dll payload + icon + RC metadata for CSP-Turbo-Setup.exe")
    ap.add_argument("--repo-root", type=Path, required=True)
    ap.add_argument("--build-dir", type=Path, required=True)
    ap.add_argument("--dll", type=Path, required=True, help="Path to standalone release CSP-Turbo.dll")
    ap.add_argument("--version", type=str, default=None, help="Override version string (must match the DLL VERSIONINFO and repo VERSION)")
    ap.add_argument(
        "--allow-version-mismatch",
        action="store_true",
        help="TEST ONLY: allow a payload whose version differs from repo VERSION (dev builds are still rejected)",
    )
    args = ap.parse_args()

    repo_root: Path = args.repo_root.resolve()
    build_dir: Path = args.build_dir.resolve()
    dll_path: Path = args.dll.resolve()
    if not dll_path.exists():
        raise FileNotFoundError(f"Release DLL not found: {dll_path}")

    build_dir.mkdir(parents=True, exist_ok=True)
    raw = dll_path.read_bytes()
    sha256 = hashlib.sha256(raw).hexdigest()

    # Determine exact payload version (DLL's embedded FileVersion so Setup UI matches DLL 1:1),
    # refusing dev builds and anything that is not the clean release for repo VERSION.
    try:
        ver_str = resolve_payload_version(
            read_pe_file_version_py(dll_path),
            args.version,
            read_repo_version(repo_root),
            allow_mismatch=args.allow_version_mismatch,
        )
    except PayloadVersionError as exc:
        raise SystemExit(f"[PACK] ERROR: {exc}") from None
    m_ver = _RELEASE_VERSION_RE.match(ver_str)
    assert m_ver is not None
    v_maj, v_min, v_pat = int(m_ver.group(1)), int(m_ver.group(2)), int(m_ver.group(3))

    # Extract supported Clip Studio Paint host SHA-256 from dllmain.cpp
    dllmain_text = (repo_root / "cpp" / "csp_turbo" / "src" / "dllmain.cpp").read_text(encoding="utf-8")
    m_csp_sha = re.search(r'kExpectedExeSha256\s*=\s*"([0-9a-fA-F]{64})"', dllmain_text)
    if not m_csp_sha:
        raise RuntimeError("Could not find kExpectedExeSha256 in dllmain.cpp")
    expected_csp_sha = m_csp_sha.group(1).lower()

    # Compress payload only if DLL changed or compressed file missing
    lzms_path = build_dir / "csp_turbo_payload.lzms"
    stamp_path = build_dir / "csp_turbo_payload.stamp"
    stamp_val = f"{sha256}:{len(raw)}"
    if lzms_path.exists() and stamp_path.exists() and stamp_path.read_text(encoding="utf-8").strip() == stamp_val:
        compressed = lzms_path.read_bytes()
    else:
        compressed = compress_lzms(raw)
        lzms_path.write_bytes(compressed)
        stamp_path.write_text(stamp_val, encoding="utf-8")

    # Generate crisp multi-resolution studio .ico
    ico_path = build_dir / "csp_turbo_setup.ico"
    build_ico(ico_path)

    # Write DPI-aware asInvoker XML manifest
    manifest_path = build_dir / "csp_turbo_setup.manifest"
    manifest_xml = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity version="1.0.0.0" processorArchitecture="amd64" name="CLNDSTN-software.CSPTurbo.Setup" type="win32"/>
  <description>CSP-Turbo Setup</description>
  <trustInfo xmlns="urn:schemas-microsoft-com:asm.v3">
    <security>
      <requestedPrivileges>
        <requestedExecutionLevel level="asInvoker" uiAccess="false"/>
      </requestedPrivileges>
    </security>
  </trustInfo>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1">
    <application>
      <supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
      <supportedOS Id="{1f676c76-80e1-4239-95bb-83d0f6d0da78}"/>
    </application>
  </compatibility>
  <application xmlns="urn:schemas-microsoft-com:asm.v3">
    <windowsSettings>
      <dpiAware xmlns="http://schemas.microsoft.com/SMI/2005/WindowsSettings">true/pm</dpiAware>
      <dpiAwareness xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">PerMonitorV2, PerMonitor</dpiAwareness>
    </windowsSettings>
  </application>
</assembly>
"""
    if not manifest_path.exists() or manifest_path.read_text(encoding="utf-8") != manifest_xml:
        manifest_path.write_text(manifest_xml, encoding="utf-8")

    # Write C++ payload metadata header
    meta_hpp = build_dir / "installer_payload_meta.hpp"
    meta_text = f"""#pragma once
// Auto-generated by scripts/pack_installer_payload.py — do not edit by hand.
#include <cstddef>

namespace csp_installer {{

inline constexpr int         kResIdAppIcon          = {RES_ID_APP_ICON};
inline constexpr int         kResIdTurboDll         = {RES_ID_TURBO_DLL};
inline constexpr const char* kPayloadVersion        = "{ver_str}";
inline constexpr const char* kPayloadSha256         = "{sha256}";
inline constexpr size_t      kPayloadRawSize        = {len(raw)}u;
inline constexpr size_t      kPayloadCompressedSize = {len(compressed)}u;
inline constexpr const char* kExpectedCspExeSha256  = "{expected_csp_sha}";
inline constexpr const char* kExpectedCspVersion    = "5.2.1.0";

}} // namespace csp_installer
"""
    if not meta_hpp.exists() or meta_hpp.read_text(encoding="utf-8") != meta_text:
        meta_hpp.write_text(meta_text, encoding="utf-8")

    # Write Win32 Resource script (.rc)
    rc_path = build_dir / "csp_turbo_installer.rc"
    ico_rc = str(ico_path).replace("\\", "\\\\")
    lzms_rc = str(lzms_path).replace("\\", "\\\\")
    man_rc = str(manifest_path).replace("\\", "\\\\")
    rc_text = f"""#include <winver.h>

{RES_ID_APP_ICON} ICON "{ico_rc}"
{RES_ID_TURBO_DLL} RCDATA "{lzms_rc}"
1 24 "{man_rc}"

VS_VERSION_INFO VERSIONINFO
 FILEVERSION {v_maj},{v_min},{v_pat},0
 PRODUCTVERSION {v_maj},{v_min},{v_pat},0
 FILEFLAGSMASK 0x3fL
 FILEFLAGS 0x0L
 FILEOS 0x40004L
 FILETYPE 0x1L
 FILESUBTYPE 0x0L
BEGIN
    BLOCK "StringFileInfo"
    BEGIN
        BLOCK "040904b0"
        BEGIN
            VALUE "CompanyName", "CLNDSTN-software"
            VALUE "FileDescription", "CSP-Turbo 1-Click Installer for Clip Studio Paint"
            VALUE "FileVersion", "{ver_str}"
            VALUE "InternalName", "CSP-Turbo-Setup"
            VALUE "LegalCopyright", "Copyright (c) CLNDSTN-software (MIT License)"
            VALUE "OriginalFilename", "CSP-Turbo-Setup.exe"
            VALUE "ProductName", "CSP-Turbo Setup"
            VALUE "ProductVersion", "{ver_str}"
        END
    END
    BLOCK "VarFileInfo"
    BEGIN
        VALUE "Translation", 0x409, 1200
    END
END
"""
    if not rc_path.exists() or rc_path.read_text(encoding="utf-8") != rc_text:
        rc_path.write_text(rc_text, encoding="utf-8")

    ratio = 100.0 * len(compressed) / max(1, len(raw))
    print(f"[PACK] CSP-Turbo.dll v{ver_str}: {len(raw):,} B -> {len(compressed):,} B LZMS ({ratio:.1f}%), sha256={sha256[:16]}...")


if __name__ == "__main__":
    main()
