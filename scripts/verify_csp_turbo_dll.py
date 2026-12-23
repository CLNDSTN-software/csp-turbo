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


def verify_source_guardrails(repo_root: Path) -> None:
    """Enforce project-wide bug-prevention guardrails on C++ sources and INI configs."""
    src_dir = repo_root / "cpp" / "csp_turbo" / "src"
    inst_dir = repo_root / "cpp" / "csp_turbo" / "installer"
    test_dir = repo_root / "cpp" / "csp_turbo" / "tests"
    tlg_dir = src_dir / "timeline_gpu"
    src_files = sorted(
        f for f in src_dir.rglob("*")
        if f.is_file() and f.suffix in (".hpp", ".cpp", ".inl", ".h")
    )
    if inst_dir.exists():
        src_files += sorted(
            f for f in inst_dir.rglob("*")
            if f.is_file() and f.suffix in (".hpp", ".cpp", ".inl", ".h")
        )

    def strip_line_comment(line: str) -> str:
        # Remove // comments outside string literals
        in_str = False
        esc = False
        for idx, ch in enumerate(line):
            if esc:
                esc = False
                continue
            if ch == "\\" and in_str:
                esc = True
                continue
            if ch == '"':
                in_str = not in_str
            elif not in_str and ch == "/" and idx + 1 < len(line) and line[idx + 1] == "/":
                return line[:idx]
        return line

    # Guardrail 1: No raw Win32 MessageBox* / DialogBox* calls in production UI headers/sources.
    raw_dlg_re = re.compile(r"\b(?:MessageBox[AW]?|DialogBox(?:Param|Indirect|IndirectParam)?[AW]?)\s*\(")
    raw_dlg_hits: list[str] = []

    # Guardrail 2: Every RegisterClass* with a custom lpfnWndProc must use a per-generation unique class name
    # (never a static string literal that causes 0xC0000005 after DLL hot-reload).
    reg_cls_re = re.compile(r"\bRegisterClass(?:Ex)?[AW]\s*\(")
    static_cls_re = re.compile(r'lpszClassName\s*=\s*L?"[^"]+"\s*;')
    static_kcls_re = re.compile(r'kCls\s*\[\s*\]\s*=\s*L?"[^"]+"\s*;')
    bad_regcls_hits: list[str] = []

    # Guardrail 3: No hardcoded real user profile paths or local workspace paths in source/test files
    # (allows only generic synthetic placeholders like Users\a, Users\u, Users\user, Users\artist, Users\test).
    local_path_re = re.compile(
        r"(?:[A-Za-z]:\\\\Users\\\\(?!(?:a|u|user|artist|test)(?:\\\\|$))"
        r"|[A-Za-z]:/Users/(?!(?:a|u|user|artist|test)(?:/|$))"
        r"|[D-Z]:(?:\\\\|/)T3(?:\\\\|/))",
        re.I,
    )
    local_path_hits: list[str] = []

    for f in src_files:
        lines = f.read_text(encoding="utf-8", errors="ignore").splitlines()
        rel_f = f.relative_to(repo_root)
        for i, raw_ln in enumerate(lines, 1):
            if f.name != "paths.hpp" and local_path_re.search(raw_ln):
                local_path_hits.append(f"{rel_f}:{i}: {raw_ln.strip()}")
            code_ln = strip_line_comment(raw_ln)
            if not code_ln.strip():
                continue
            if raw_dlg_re.search(code_ln):
                raw_dlg_hits.append(f"{rel_f}:{i}: {code_ln.strip()}")
            if reg_cls_re.search(code_ln):
                ctx = "\n".join(strip_line_comment(x) for x in lines[max(0, i - 18) : i + 1])
                uses_def_wndproc = "DefWindowProcW" in ctx or "DefWindowProcA" in ctx
                if not uses_def_wndproc and (static_cls_re.search(ctx) or static_kcls_re.search(ctx)):
                    bad_regcls_hits.append(f"{rel_f}:{i}: static lpszClassName with custom WndProc (use _%p per-generation name)")

    if test_dir.exists():
        for tf in sorted(
            f for f in test_dir.rglob("*")
            if f.is_file() and f.suffix in (".hpp", ".cpp", ".inl", ".h")
        ):
            rel_tf = tf.relative_to(repo_root)
            for i, raw_ln in enumerate(tf.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
                if local_path_re.search(raw_ln):
                    local_path_hits.append(f"{rel_tf}:{i}: {raw_ln.strip()}")

    assert not raw_dlg_hits, (
        "Raw Win32 MessageBox/DialogBox forbidden (use show_csp_modal_dialog + query_csp_theme from csp_theme.hpp):\n  "
        + "\n  ".join(raw_dlg_hits)
    )
    assert not bad_regcls_hits, (
        "Static Win32 window class names crash CSP after hot-reload (format with _%p or _%llX):\n  "
        + "\n  ".join(bad_regcls_hits)
    )
    assert not local_path_hits, (
        "Hardcoded local user/dev paths forbidden in source/tests:\n  "
        + "\n  ".join(local_path_hits)
    )

    # Guardrail 3b: the FPS render readout header stays pure ASCII (no separator glyphs that decode only
    # under /utf-8; the readout draws 1 px column rules instead).
    fps_hdr = src_dir / "fps_render_details.hpp"
    if fps_hdr.exists():
        bad = [i for i, ln in enumerate(fps_hdr.read_bytes().splitlines(), 1) if any(c >= 0x80 for c in ln)]
        assert not bad, "fps_render_details.hpp must be pure ASCII (non-ASCII bytes on lines " + ", ".join(map(str, bad[:10])) + ")"

    # Guardrail 3c (v1.0.3 Bug Reports & Logs): the only file dialog is the COM IFileSaveDialog (CSP's own Save As
    # dialog, served by comdlg32.dll through COM at run time). Legacy comdlg32 entry points or <commdlg.h> would add a
    # static comdlg32.dll import.
    comdlg_re = re.compile(r"\b(?:GetSaveFileName|GetOpenFileName)[AW]?\s*\(|#\s*include\s*[<\"]commdlg\.h[>\"]", re.I)
    comdlg_hits: list[str] = []
    for f in src_files:
        for i, raw_ln in enumerate(f.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
            code_ln = strip_line_comment(raw_ln)
            if comdlg_re.search(code_ln):
                comdlg_hits.append(f"{f.name}:{i}: {code_ln.strip()}")
    assert not comdlg_hits, (
        "Legacy comdlg32 file dialogs forbidden (use bug_report::show_save_dialog / IFileSaveDialog):\n  "
        + "\n  ".join(comdlg_hits)
    )
    # Guardrail 3d: bug_report_log.hpp is a leaf header: from src/ it may include only text_sink.hpp and turbo_paths.hpp.
    brl = src_dir / "bug_report_log.hpp"
    if brl.exists():
        local_inc_re = re.compile(r'^\s*#\s*include\s*"([^"]+)"')
        bad_brl_incs = []
        for i, raw_ln in enumerate(brl.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
            m = local_inc_re.match(raw_ln)
            if m and m.group(1) not in ("text_sink.hpp", "turbo_paths.hpp"):
                bad_brl_incs.append(f"bug_report_log.hpp:{i}: {raw_ln.strip()}")
        assert not bad_brl_incs, (
            "bug_report_log.hpp must stay a leaf header (only text_sink.hpp and turbo_paths.hpp):\n  "
            + "\n  ".join(bad_brl_incs)
        )

    # Guardrail 3e (Hold Space to Scroll): panel_space_pan.hpp stays a static-only helper (no subclassing, OS hook,
    # window class, timer or raw message box), and every PanelSpacePan::pre_wndproc call sits behind the cheap
    # PanelSpacePan::wants gate in the same WndProc (keeps the zero-cost idle hover path).
    psp_hdr = src_dir / "panel_space_pan.hpp"
    if psp_hdr.exists():
        psp_banned_re = re.compile(r"\b(?:SetWindowSubclass|SetWindowsHookEx[AW]?|RegisterClass(?:Ex)?[AW]?|SetTimer|MessageBox[AW]?)\s*\(")
        psp_bad = []
        for i, raw_ln in enumerate(psp_hdr.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
            code_ln = strip_line_comment(raw_ln)
            if psp_banned_re.search(code_ln):
                psp_bad.append(f"panel_space_pan.hpp:{i}: {code_ln.strip()}")
        assert not psp_bad, (
            "panel_space_pan.hpp must not subclass, hook, register a class, start a timer or show a message box:\n  "
            + "\n  ".join(psp_bad)
        )
    psp_ungated = []
    for f in src_files:
        if f.name == "panel_space_pan.hpp":
            continue
        lines = f.read_text(encoding="utf-8", errors="ignore").splitlines()
        for i, raw_ln in enumerate(lines, 1):
            if "PanelSpacePan::pre_wndproc(" not in strip_line_comment(raw_ln):
                continue
            gated = False
            for j in range(i - 2, max(-1, i - 80), -1):
                prev = strip_line_comment(lines[j])
                if "PanelSpacePan::wants(" in prev:
                    gated = True
                    break
                if "CALLBACK" in prev:
                    break
            if not gated:
                psp_ungated.append(f"{f.name}:{i}: PanelSpacePan::pre_wndproc without a preceding PanelSpacePan::wants gate")
    assert not psp_ungated, "Hold Space to Scroll gate missing:\n  " + "\n  ".join(psp_ungated)

    # Guardrail 4: Every Timeline UI draw detour (detour_tl_*_draw) in dllmain.cpp must enter ScopedPureUiOverlayOp
    # so UI offscreen writes never poison is_active_brush_stroke(), GPU dirty flags, or RunningFileHistory.
    dll_lines = (src_dir / "dllmain.cpp").read_text(encoding="utf-8").splitlines()
    tl_draw_re = re.compile(r"^\s*static\s+void\s+__fastcall\s+(detour_tl_[a-z0-9_]*draw)\s*\(")
    missing_ui_scope: list[str] = []
    for i, raw_ln in enumerate(dll_lines, 1):
        m = tl_draw_re.match(raw_ln)
        if m:
            body_head = "\n".join(dll_lines[i : min(len(dll_lines), i + 10)])
            if "ScopedPureUiOverlayOp" not in body_head:
                missing_ui_scope.append(f"dllmain.cpp:{i} ({m.group(1)}) missing ScopedPureUiOverlayOp")
    assert not missing_ui_scope, (
        "Timeline UI draw detours must enter ScopedPureUiOverlayOp:\n  "
        + "\n  ".join(missing_ui_scope)
    )

    # Guardrail 4a (Engine 83, audit P1-4): every Engine 83 present entry point runs inside ScopedPureUiOverlayOp so
    # a GPU Timeline render / present driven from a hook, timer or overlay change never poisons is_active_brush_stroke(),
    # GPU dirty flags or RunningFileHistory. Checks (1) every e83_* timer / overlay / tick entry function and (2) every
    # g_timeline_gpu present call site's enclosing top-level function.
    e83_entry_re = re.compile(r"^static\s+[\w:<>\s\*&]*?\b(e83_(?:timer_proc|overlay_changed_cb|tick_from_msg))\s*\(")
    e83_call_re = re.compile(r"g_timeline_gpu\.(on_stock_draw|after_run_draw|run_engaged_draw|on_window_blit|on_window_blit_done|overlay_changed|tick)\s*\(")
    fn_start_re = re.compile(r"^static\s+[^=;]*\([^;]*$")
    missing_e83_scope: list[str] = []
    e83_entries = 0
    e83_calls = 0
    for i, raw_ln in enumerate(dll_lines, 1):
        m = e83_entry_re.match(raw_ln)
        if m:
            e83_entries += 1
            if "ScopedPureUiOverlayOp" not in "\n".join(dll_lines[i : min(len(dll_lines), i + 6)]):
                missing_e83_scope.append(f"dllmain.cpp:{i} ({m.group(1)}) missing ScopedPureUiOverlayOp")
        code_ln = strip_line_comment(raw_ln)
        if e83_call_re.search(code_ln):
            e83_calls += 1
            j = i - 1
            while j > 0 and not fn_start_re.match(dll_lines[j - 1]):
                j -= 1
            head = "\n".join(dll_lines[j - 1 : min(len(dll_lines), j + 12)]) if j > 0 else ""
            if "ScopedPureUiOverlayOp" not in head:
                missing_e83_scope.append(f"dllmain.cpp:{i} g_timeline_gpu present call outside a ScopedPureUiOverlayOp function")
    assert e83_entries >= 3 and e83_calls >= 6, (
        f"Engine 83 present entry points not found (entries={e83_entries}, calls={e83_calls}); lint would be vacuous"
    )
    assert not missing_e83_scope, (
        "Engine 83 present entry points must enter ScopedPureUiOverlayOp:\n  " + "\n  ".join(missing_e83_scope)
    )

    # Guardrail 4c (Engine 83 module layout): timeline_gpu/timeline_gpu.hpp is the ONLY header includable outside
    # timeline_gpu/; nothing outside may include timeline_gpu/detail/*.
    detail_inc_re = re.compile(r'#\s*include\s*[<"][^">]*timeline_gpu/detail/')
    bad_detail_inc: list[str] = []
    cpp_root = repo_root / "cpp" / "csp_turbo"
    for f in sorted(list(cpp_root.rglob("*.hpp")) + list(cpp_root.rglob("*.cpp")) + list(cpp_root.rglob("*.inl"))):
        if "build" in f.relative_to(cpp_root).parts[:1]:
            continue
        if tlg_dir in f.parents:
            continue
        for i, raw_ln in enumerate(f.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
            if detail_inc_re.search(strip_line_comment(raw_ln)):
                bad_detail_inc.append(f"{f.relative_to(repo_root)}:{i}: {raw_ln.strip()}")
    assert not bad_detail_inc, (
        "Only timeline_gpu/timeline_gpu.hpp may be included outside timeline_gpu/ (internal detail include):\n  "
        + "\n  ".join(bad_detail_inc)
    )

    # Guardrail 4b (Engine 82 I-VRAM-ORDER): every GPU allocation under gpu_playback/ goes through the
    # VramLedger RAII wrappers in gp_vram.hpp; raw CreateTexture2D / CreateTexture3D / CreateBuffer
    # anywhere else in that directory would escape the ledger, the fence-tracked frees and the budget floor.
    gp_src_dir = src_dir / "gpu_playback"
    raw_alloc_re = re.compile(r"(?:->|\.)\s*Create(?:Texture2D|Texture3D|Buffer)\s*\(")
    raw_alloc_hits: list[str] = []
    vram_hdr = gp_src_dir / "gp_vram.hpp"
    if gp_src_dir.exists():
        assert vram_hdr.exists(), "gpu_playback/gp_vram.hpp (VramLedger) is missing"
        for gf in sorted(list(gp_src_dir.glob("*.hpp")) + list(gp_src_dir.glob("*.inl")) + list(gp_src_dir.glob("*.cpp"))):
            if gf.name == "gp_vram.hpp":
                continue
            for i, raw_ln in enumerate(gf.read_text(encoding="utf-8", errors="ignore").splitlines(), 1):
                code_ln = strip_line_comment(raw_ln)
                if raw_alloc_re.search(code_ln):
                    raw_alloc_hits.append(f"{gf.name}:{i}: {code_ln.strip()}")
    assert not raw_alloc_hits, (
        "Raw D3D11 CreateTexture2D/CreateTexture3D/CreateBuffer forbidden under gpu_playback/ "
        "(allocate through GpuTex/GpuTex3D/GpuBuf in gp_vram.hpp so the VramLedger charges it):\n  "
        + "\n  ".join(raw_alloc_hits)
    )

    # Guardrail 5: Root csp_turbo.ini must exist, and bin/csp_turbo.ini must stay mirrored when present.
    ini_root = repo_root / "csp_turbo.ini"
    ini_bin = repo_root / "bin" / "csp_turbo.ini"
    assert ini_root.exists(), f"Missing tracked root INI file: {ini_root}"
    if ini_bin.exists():
        assert ini_root.read_text(encoding="utf-8") == ini_bin.read_text(encoding="utf-8"), (
            f"INI drift detected: {ini_root} != {ini_bin}. Mirror all INI changes to both files."
        )

    # Guardrail 5b: every INI key sits in the section the code reads it from (elsewhere it is silently ignored).
    read_from: dict[str, set[str]] = {}
    ini_read_re = re.compile(r'GetPrivateProfile(?:Int|String)W\(\s*L"(\w+)",\s*L"(\w+)"')
    for cf in (repo_root / "cpp" / "csp_turbo" / "src").rglob("*.hpp"):
        for sec_name, key in ini_read_re.findall(cf.read_text(encoding="utf-8", errors="ignore")):
            read_from.setdefault(key, set()).add(sec_name)
    ini_sec, misplaced = "", []
    for i, ln in enumerate(ini_root.read_text(encoding="utf-8").splitlines(), 1):
        ln = ln.strip()
        if ln.startswith("[") and ln.endswith("]"):
            ini_sec = ln[1:-1]
        elif "=" in ln and ln[0] not in ";#":
            key = ln.split("=", 1)[0].strip()
            if key in read_from and ini_sec not in read_from[key]:
                misplaced.append(f"line {i}: {key} is under [{ini_sec}], read from {sorted(read_from[key])}")
    assert not misplaced, (
        f"INI keys in a section the code never reads them from ({ini_root.name}):\n  " + "\n  ".join(misplaced)
    )

    # Guardrail 6: VERSION file exists and follows X.Y.Z semver (single source of truth).
    ver_file = repo_root / "VERSION"
    assert ver_file.exists(), f"Missing VERSION file at {ver_file}"
    base_ver = ver_file.read_text(encoding="utf-8").strip()
    assert re.fullmatch(r"\d+\.\d+\.\d+", base_ver), f"Invalid VERSION format: {base_ver!r}"

    # Guardrail 7: README.md covers every user-facing feature section from turbo_features_panel.hpp
    # (runs automatically when README.md and CHANGELOG.md exist in the repo root).
    readme_file = repo_root / "README.md"
    changelog_file = repo_root / "CHANGELOG.md"
    panel_file = src_dir / "turbo_features_panel.hpp"
    if readme_file.exists() and changelog_file.exists() and panel_file.exists():
        readme_text = readme_file.read_text(encoding="utf-8")
        readme_lower = readme_text.lower()
        panel_text = panel_file.read_text(encoding="utf-8", errors="ignore")
        non_feature_sections = {
            "canvas and viewport", "painting and layers", "animation playback",
            "interface", "files and startup", "hotkeys", "panel", "developer",
        }
        missing_readme_features: list[str] = []
        for sec_title in re.findall(r'begin_section\s*\(\s*kWSec\w+\s*,\s*L"([^"]+)"', panel_text):
            if sec_title.lower() in non_feature_sections:
                continue
            if sec_title.lower() not in readme_lower:
                missing_readme_features.append(sec_title)
        assert not missing_readme_features, (
            "README.md is missing user-facing feature sections from turbo_features_panel.hpp:\n  "
            + "\n  ".join(missing_readme_features)
        )
        # Also verify key experimental sub-features inside multi-control sections stay documented in README.md.
        required_readme_keywords = [
            "gpu animation playback",
            "gpu timeline",
            "remember timeline view between tabs",
            "render details beside fps",
            "dim eye on empty layers",
            "angle snap",
            "wider double-tap to reset rotation",
            "double-tap header bar to collapse dock",
        ]
        missing_kw = [kw for kw in required_readme_keywords if kw not in readme_lower]
        assert not missing_kw, (
            "README.md is missing documentation for shipped experimental features:\n  "
            + "\n  ".join(missing_kw)
        )
        assert not local_path_re.search(readme_text), "Hardcoded local user/dev path forbidden in README.md"

    # Guardrail 8: CrashShield fault circuit breaker + FatalCrashLatch integration
    crash_shield_hdr = src_dir / "crash_shield.hpp"
    assert crash_shield_hdr.exists(), f"Missing {crash_shield_hdr}"
    cs_hdr_text = crash_shield_hdr.read_text(encoding="utf-8", errors="ignore")
    assert "enum class ShieldEngine" in cs_hdr_text and "class FatalCrashLatch" in cs_hdr_text, (
        "crash_shield.hpp must define ShieldEngine and FatalCrashLatch"
    )
    dll_text = (src_dir / "dllmain.cpp").read_text(encoding="utf-8", errors="ignore")
    rfh_text = (src_dir / "running_file_history.hpp").read_text(encoding="utf-8", errors="ignore")
    assert "CrashShieldRegistry" in dll_text and "FatalCrashLatch" in rfh_text, (
        "CrashShieldRegistry must be wired in dllmain.cpp and FatalCrashLatch in running_file_history.hpp"
    )

    # Guardrail 9: Every LRESULT CALLBACK WndProc definition must declare noexcept and enter a try { ... } guard
    wndproc_re = re.compile(r"\bLRESULT\s+CALLBACK\s+(\w+)\s*\([^;{)]*\)\s*(?:noexcept\s*)?\{")
    unguarded_wndprocs: list[str] = []
    for f in sorted(list(src_dir.glob("*.hpp")) + list(src_dir.glob("*.cpp"))):
        txt = f.read_text(encoding="utf-8", errors="ignore")
        for m in wndproc_re.finditer(txt):
            body_head = txt[m.end() : m.end() + 240]
            has_noexcept = "noexcept" in m.group(0)
            if not has_noexcept or "try {" not in body_head:
                ln = txt.count("\n", 0, m.start()) + 1
                unguarded_wndprocs.append(f"{f.name}:{ln} ({m.group(1)} noexcept={has_noexcept})")
    assert not unguarded_wndprocs, (
        "Every LRESULT CALLBACK WndProc must be noexcept with an outer try/catch guard:\n  "
        + "\n  ".join(unguarded_wndprocs)
    )

    # Guardrail 10: CSP TileAcc stack buffers (`uint8_t acc[0x...]`) must be >= 0x180 bytes (prevents 0xC0000409 /GS crash)
    acc_buf_re = re.compile(r"\buint8_t\s+acc\s*\[\s*(0x[0-9a-fA-F]+|\d+)[uUlL]*\s*\]")
    small_acc_hits: list[str] = []
    for f in sorted(list(src_dir.glob("*.hpp")) + list(src_dir.glob("*.cpp"))):
        txt = f.read_text(encoding="utf-8", errors="ignore")
        for m in acc_buf_re.finditer(txt):
            sz = int(m.group(1), 0)
            if sz < 0x180:
                ln = txt.count("\n", 0, m.start()) + 1
                small_acc_hits.append(f"{f.name}:{ln}: acc[{m.group(1)}] < 0x180 bytes")
    assert not small_acc_hits, (
        "CSP TileAcc stack buffers must be >= 0x180 bytes:\n  " + "\n  ".join(small_acc_hits)
    )

    print(f"[PASS] Project guardrails verified (VERSION={base_ver}, 0 raw Win32 dialogs, per-gen RegisterClass, ScopedPureUiOverlayOp on Timeline draws + {e83_entries} E83 entries / {e83_calls} E83 present calls, 0 timeline_gpu/detail includes outside the module, INI mirrored, 0 local dev paths, 0 raw gpu_playback D3D11 allocations outside VramLedger, CrashShield+WndProc+TileAcc guards OK)")


def verify_release_docs(repo_root: Path) -> None:
    """Verify README.md and CHANGELOG.md are updated for the current VERSION before tagging a release."""
    base_ver = (repo_root / "VERSION").read_text(encoding="utf-8").strip()
    readme_file = repo_root / "README.md"
    changelog_file = repo_root / "CHANGELOG.md"
    assert readme_file.exists(), f"Missing {readme_file}"
    assert changelog_file.exists(), f"Missing {changelog_file}"
    readme_text = readme_file.read_text(encoding="utf-8")
    changelog_text = changelog_file.read_text(encoding="utf-8")
    assert f"## [{base_ver}]" in changelog_text, (
        f"CHANGELOG.md missing release heading '## [{base_ver}]' for VERSION={base_ver}"
    )
    expected_zip = f"CSP-Turbo-v{base_ver}-"
    assert expected_zip in readme_text, (
        f"README.md Installation section must reference '{expected_zip}...' for VERSION={base_ver}"
    )
    print(f"[PASS] Release docs verified for v{base_ver} (CHANGELOG.md + README.md download zip & feature coverage)")


def main() -> None:
    if sys.flags.optimize:
        sys.exit("[FAIL] verify_csp_turbo_dll.py relies on assertions; run without Python -O.")
    parser = argparse.ArgumentParser(description="Verify CSP-Turbo DLL hooks, symbol map, and LoadLibrary smoke test.")
    parser.add_argument("--dll", type=str, default=None, help="Path to DLL to smoke-test (default: bin/CSP-Turbo-Core.dll)")
    parser.add_argument("--isolated", action="store_true", help="Copy DLL to an empty temp folder with no profiles/ or INI before LoadLibrary smoke test")
    parser.add_argument("-q", "--quiet", action="store_true", help="Compact summary output (omit per-hook [PASS] lines)")
    parser.add_argument("--release-check", action="store_true", help="Also verify CHANGELOG.md and README.md are updated for VERSION before tagging a release")
    parser.add_argument("--installer", type=str, default=None, help="Optional path to CSP-Turbo-Setup.exe to verify PE hygiene & AV-clean imports")
    args = parser.parse_args()

    repo_root = Path(__file__).resolve().parent.parent
    verify_source_guardrails(repo_root)
    if args.release_check:
        verify_release_docs(repo_root)
    exe = Path(r"C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe")
    dll_src = (repo_root / "cpp" / "csp_turbo" / "src" / "dllmain.cpp").read_text(encoding="utf-8")
    pe = PE64Analyzer(exe)

    sha = hashlib.sha256(exe.read_bytes()).hexdigest()
    m_sha = re.search(r'kExpectedExeSha256\s*=\s*"([0-9a-f]+)"', dll_src)
    assert m_sha and m_sha.group(1) == sha, f"SHA mismatch: {sha}"
    print(f"[PASS] Host EXE SHA-256 matches exactly (CSP 5.2.1.0): {sha}")

    hooks = [
        ("URApp::ApplyWorkspace", 0x033D440, "kPrologueApplyWorkspace"),
        ("URApp::SaveDockPlacementBlob", 0x03DFC30, "kPrologueSaveDockPlacementBlob"),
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
        ("PWFont::DrawTextCore", 0x1B85A50, "kPrologueDrawTextCore"),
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
        ("QuerySystemAndProcessMemory", 0x2193D20, "kPrologueQuerySysProcMem"),
        ("PWApp_ActivateMenuBarByAlt", 0x1A36590, "kProloguePWAppActivateMenuBarByAlt"),
        ("PWApp_SetAltMenuUnderline", 0x1A35230, "kProloguePWAppSetAltMenuUnderline"),
        ("VirtAllocWrap", 0x2193E20, "kPrologueVirtAllocWrap"),
        ("VirtFreeWrap", 0x2193E40, "kPrologueVirtFreeWrap"),
        ("PWFile::CreateFileW_Wrapper", 0x21947D0, "kProloguePWFileCreateWrap"),
        ("IsDescendantLayer", 0x233AB90, "kPrologueIsDescendantLayer"),
        ("PWLayer::HasAncestorFlag16C", 0x233BD60, "kPrologueAncestorFlag16C"),
        ("PWLayerManager::SetCurrentLayer", 0x2349C30, "kPrologueLayerMgrSetCur"),
        ("Render3DPreview", 0x2425640, "kPrologueRender3DPreview"),
        ("Render3DToOffscreen", 0x2425F00, "kPrologueRender3DToOffscreen"),
        ("Cam3DExtract2DSimilarity", 0x4702410, "kPrologueCam3DExtract2DSimilarity"),
        ("CompositeLayerStackIntoOffscreen", 0x25AC550, "kPrologueCompositeStack"),
        ("Copy3DReadback", 0x26C3290, "kPrologueCopy3DReadback"),
        ("C3DReadbackMgr::Begin", 0x26C41F0, "kPrologueReadbackMgrBegin"),
        ("PWFloodFill::Execute", 0x278D080, "kPrologueFloodFillExecute"),
        ("PWFillTool::CommitFill", 0x319A820, "kPrologueFillToolCommit"),
        ("PWModifierKeyTable::LookupActions", 0x2C0A470, "kPrologueModifierLookupActions"),
        ("PWModifierKeyTable::LookupShiftAction", 0x2C0A610, "kPrologueModifierLookupShiftAction"),
        ("PWModifierKeyTable::ResolveToolShift", 0x2C0AB70, "kPrologueModifierResolveToolShift"),
        ("PWCanvasModel::~PWCanvasModel", 0x2A604E0, "kPrologueCanvasModelDtor"),
        ("PWCanvasModel::SetCurrentLayer", 0x2AB7E30, "kPrologueCanvasModelSetCur"),
        ("CanvasView::GetScale", 0x2ADE4E0, "kPrologueCanvasGetScale"),
        ("CanvasView::RenderPreCacheFrame", 0x2AE5D80, "kPrologueRenderPreCacheFrame"),
        ("CanvasView::SetRotationCore", 0x2AEA6A0, "kPrologueCanvasSetRotationCore"),
        ("CanvasView::SetZoomCore", 0x2AEC5A0, "kPrologueCanvasSetZoomCore"),
        ("PWToolManager::SelectSubTool", 0x2B210C0, "kPrologueSelectSubTool"),
        ("URToolBarModel::SaveDefault", 0x11378F0, "kPrologueToolBarSaveDefault"),
        ("URToolBarModel::NotifyChanged", 0x1138120, "kPrologueToolBarNotifyChanged"),
        ("URToolBarView::PlaceButtons", 0x1142690, "kPrologueToolBarPlaceButtons"),
        ("PWVectorStroke::FinishPoints", 0x2412A90, "kPrologueStrokeFinishPoints"),
        ("PWBrushTool::MouseDrag", 0x3006730, "kPrologueBrushMouseDrag"),
        ("PWBrushTool::UpdateStraightLinePreview", 0x2FF8820, "kPrologueBrushUpdateStraightLinePreview"),
        ("PWToolManager::UpdateCursor", 0x2B1C510, "kPrologueToolMgrUpdateCursor"),
        ("PWBrushToolStroke::DrawStraightLine", 0x326A270, "kPrologueBrushDrawStraightLine"),
        ("ToolCtx::IsModifierActive", 0x2B0CCF0, "kPrologueToolCtxIsModActive"),
        ("CanvasViewRenderer::ClearPreCache", 0x2508500, "kPrologueClearPreCache"),
        ("CanvasViewRenderer::LoadPreCachedFrame", 0x2508870, "kPrologueLoadPreCachedFrame"),
        ("PlayMgr::Start", 0x2EE2BF0, "kProloguePlayMgrStart"),
        ("PlayMgr::Stop", 0x2EE3C00, "kProloguePlayMgrStop"),
        ("PlayMgr::PlayStartCmd", 0x2EE4CF0, "kProloguePlayStartCmd"),
        ("PWTimeLineController::StartPlayback", 0x2BB4190, "kPrologueTimelineCtrlStart"),
        ("PWTimeLineController::SetTrackOpenImpl", 0x2BBDDA0, "kPrologueTlSetTrackOpenImpl"),
        ("AutoActionMgr::GetAutoActionMenu", 0x2BE2E50, "kPrologueGetAutoActionMenu"),
        ("AutoActionMgr::RunAutoAction", 0x2BE7300, "kPrologueRunAutoAction"),
        ("PWTimeLineLayoutView::Draw", 0x2E05500, "kPrologueTlLayoutDraw"),
        ("URLayerListView::Draw", 0xAD6200, "kPrologueLayerListDraw"),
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
        ("PWOffscreen::BicubicResample", 0x3472C60, "kPrologueBicubicResample"),
        ("PWOffscreen::BilinearResample", 0x3473E50, "kPrologueBilinearResample"),
        ("PWOffscreen::ResampleRect", 0x3474E60, "kPrologueResampleRect"),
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
        ("PWTrackListView::ScrollImpl", 0x323FC30, "kPrologueTlScrollImpl"),
        ("PWTimeLineView::UpdateDirtyFlags", 0x2E02BE0, "kPrologueTlUpdateDirtyFlags"),
        ("PWTimeLineController::OnModelChanged", 0x2DF3870, "kPrologueTlCtrlOnModelChanged"),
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
        ("PWDBSQLiteChunk::ExecChunkSqlRw", 0x426A110, "kPrologueExecChunkSqlRw"),
        ("Resize3DFboMain", 0x45A8DD0, "kPrologue3DResizeFboMain"),
        ("Resize3DFboSimple", 0x45AAAD0, "kPrologue3DResizeFboSimple"),
        ("UXSurface::Dtor", 0x4783DE0, "kPrologueUXSurfaceDtor"),
        ("UXSurface::Draw", 0x4784AE0, "kPrologueUXSurfaceDraw"),
        ("PWToolManager::NotifyVariantPropChanged", 0x2B20240, "kPrologueNotifyVariantPropChanged"),
        ("PWLayerIter::Next", 0x24320C0, "kPrologueLayerIterNext"),
        ("PWRulerGuideObject::Draw", 0x2E87350, "kPrologueGuideRulerDraw"),
        ("PWFrameLineGuideObject::Draw", 0x2E90BB0, "kPrologueGuideFrameLineDraw"),
        ("PW2DCameraGuideObject::Draw", 0x2E95A90, "kPrologueGuide2DCamDraw"),
        ("PWCanvasGuideObjectView::Draw", 0x2E81E70, "kPrologueGuideViewDraw"),
        ("PWAnimationAllLayerFrameGuideObject::Draw", 0x2E990B0, "kPrologueGuideAnimFrameDraw"),
        ("PWAnimationLocusGuideObject::Draw", 0x2E961F0, "kPrologueGuideAnimLocusDraw"),
        ("PWInputStabilizer::PushPoint", 0x1B7EB20, "kPrologueInputStabilizerPush"),
        ("LayerPropSet::Contains", 0x25A6F50, "kPrologueLayerPropSetContains"),
        ("LayerPropSet::CollectTree", 0x25AA1E0, "kPrologueLayerPropSetCollect"),
        ("TileCursor::LockCurrentTile", 0x34AE200, "kPrologueTileCursorLockCurrent"),
        ("CanvasViewRenderer::Paint", 0x2508AE0, "kPrologueCanvasViewPaint"),
        ("CanvasRulerView::RebuildCache", 0x2FEF6C0, "kPrologueCanvasRulerRebuild"),
        ("PWBooth::ExecuteDrop", 0x1CA2010, "kPrologueBoothExecuteDrop"),
        ("PWBooth::OnDropView", 0x1CAC4D0, "kPrologueBoothOnDropView"),
        ("PWBooth::SetCollapseState", 0x1CA7340, "kPrologueBoothSetCollapseState"),
        ("PWDock::OnChildRemoved", 0x1C7A2E0, "kPrologueDockOnChildRemoved"),
        ("PWToolManager::SetParamSLength", 0x04A8190, "kPrologueSetParamSLength"),
        ("PWToolManager::SetParamSLengthOnVData", 0x04A83B0, "kPrologueSetParamSLengthOnVData"),
        ("PWBrushSizeChange::MouseDrag", 0x30F3CE0, "kPrologueBrushSizeChangeDrag"),
        ("PWToolOptionControl::DoLayout", 0x2E60CA0, "kPrologueToolOptCtrlDoLayout"),
        ("ViewportAreaBoxDownscale", 0x34C6590, "kPrologueViewportAreaBoxDownscale"),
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
        if not args.quiet:
            print(f"[PASS] {name:34s} @ RVA 0x{rva:07X} ({len(expected)} bytes verified byte-for-byte)")

    # The CSP functions behind the light table steps are called, not hooked; the engine checks their first 16 bytes before it calls.
    aa_src = (repo_root / "cpp" / "csp_turbo" / "src" / "expanded_auto_actions.hpp").read_text(encoding="utf-8")
    called = re.findall(r"static constexpr Entry (k\w+)\s*\{ (0x[0-9A-Fa-f]+)u, \{ ([^}]+) \} \};", aa_src)
    assert len(called) == 8, f"Expected 8 light table entry points, found {len(called)}"
    for name, rva_s, body in called:
        expected = bytes(int(x, 16) for x in body.split(","))
        off = pe.rva_to_off(int(rva_s, 16))
        assert len(expected) == 16 and off is not None and pe.data[off : off + 16] == expected, f"Light table entry {name} mismatch at {rva_s}"
    # The same for pen dynamics (first 8 bytes).
    called = re.findall(r"\{ (0x[0-9A-Fa-f]+)ULL, \{ ((?:0x[0-9A-F]{2}, ){7}0x[0-9A-F]{2}) \} \}, // (PW\w+::\w+)", aa_src)
    assert len(called) == 8, f"Expected 8 pen dynamics entry points, found {len(called)}"
    for rva_s, body, name in called:
        off = pe.rva_to_off(int(rva_s, 16))
        assert off is not None and pe.data[off : off + 8] == bytes(int(x, 16) for x in body.split(",")), f"Pen dynamics entry {name} mismatch at {rva_s}"

    # The brush stroke guard reads two globals of CSP; it trusts their addresses only while these code sites match.
    guard_src = (repo_root / "cpp" / "csp_turbo" / "src" / "brush_stroke_guard.hpp").read_text(encoding="utf-8")
    sites = re.findall(r"\{ (0x[0-9A-F]+)u,\s+(\d+), \{ ([^}]+) \} \}", guard_src)
    assert len(sites) == 9, f"Expected 9 brush stroke guard sites, found {len(sites)}"
    for rva_s, n_s, body in sites:
        expected = bytes(int(x, 16) for x in body.split(","))
        off = pe.rva_to_off(int(rva_s, 16))
        assert len(expected) == int(n_s) and off is not None and pe.data[off : off + len(expected)] == expected, (
            f"Brush stroke guard site mismatch at {rva_s}"
        )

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
    # Cross-check every symbol referenced in dllmain.cpp require_engine(...) exists in its EXACT section of csp_<sha8>.map!
    map_by_sec = {"hooks": set(), "helpers": set(), "globals": set(), "structs": set(), "vtables": set()}
    _cur_sec = ""
    for _raw in map_path.read_text(encoding="utf-8").splitlines():
        _ln = _raw.strip()
        if not _ln or _ln.startswith("#"):
            continue
        if _ln.startswith("[") and _ln.endswith("]"):
            _cur_sec = _ln[1:-1]
            continue
        _k, _eq, _ = _ln.partition("=")
        if _eq and _cur_sec in map_by_sec:
            map_by_sec[_cur_sec].add(_k.strip())
    _slot_secs = ("hooks", "helpers", "globals", "structs", "vtables")
    for m_req in re.finditer(r"require_engine\((.*?)\)\s*(?:&&|\))", dll_src, re.S):
        body = m_req.group(1)
        m_eng = re.search(r'"([^"]+)"', body)
        eng_name = m_eng.group(1) if m_eng else "?"
        brace_groups = re.findall(r"\{([^{}]*)\}", body)
        assert len(brace_groups) <= len(_slot_secs), f"Unexpected require_engine brace count in {eng_name}"
        for idx, grp in enumerate(brace_groups):
            sec_name = _slot_secs[idx]
            syms = re.findall(r'"([^"]+)"', grp)
            bad_syms = [s for s in syms if s not in map_by_sec[sec_name]]
            assert not bad_syms, (
                f"require_engine slot mismatch in {eng_name}: expected [{sec_name}] symbols, invalid/misplaced: {bad_syms}"
            )
    print(f"[PASS] Symbol map {map_path.name} verified byte-for-byte (hooks={map_hooks}, helpers={map_helpers}, structs={map_structs}) + all require_engine gates validated")

    if args.dll:
        dll_file = Path(args.dll)
    elif args.release_check:
        dll_file = repo_root / "bin" / "CSP-Turbo.dll"
    else:
        dll_file = repo_root / "bin" / "CSP-Turbo-Core.dll"
    assert dll_file.exists(), f"DLL not found: {dll_file}"

    # Verify embedded version matches dev ("X.Y.Z_dev_N") vs release ("X.Y.Z") convention
    base_ver = (repo_root / "VERSION").read_text(encoding="utf-8").strip()
    dll_bytes = dll_file.read_bytes()
    dev_prefix = f"{base_ver}_dev_".encode("ascii")
    rel_exact = f"{base_ver}\x00".encode("ascii")
    is_release_dll = (dll_file.name.lower() == "csp-turbo.dll")
    if args.release_check:
        assert is_release_dll, f"--release-check requires release CSP-Turbo.dll (got {dll_file.name})"
        ini_bin = repo_root / "bin" / "csp_turbo.ini"
        assert ini_bin.exists(), f"--release-check requires mirrored {ini_bin}"
    # Verify precompiled Engine 82 GPU playback DXBC header matches shader sources byte-for-byte
    gp_dir = repo_root / "cpp" / "csp_turbo" / "src" / "gpu_playback"
    dxbc_hdr = gp_dir / "gp_shaders_dxbc.hpp"
    blend_inl = gp_dir / "gp_blend_kernels.inl"
    shader_gen = repo_root / "scripts" / "compile_gpu_playback_shaders.py"
    if dxbc_hdr.exists():
        assert blend_inl.exists() and shader_gen.exists(), "Missing GPU playback shader sources!"
        import importlib.util
        _spec = importlib.util.spec_from_file_location("_gp_shader_gen", str(shader_gen))
        _mod = importlib.util.module_from_spec(_spec)
        _spec.loader.exec_module(_mod)
        _ksrc = blend_inl.read_text(encoding="utf-8")
        expected_sh = hashlib.sha256(
            (_ksrc + _mod.HLSL_PAGE_HELPERS + _mod.HLSL_TILE_VM_CS_BODY + _mod.HLSL_RESAMPLE_AFFINE_CS_BODY +
             getattr(_mod, "HLSL_VP_PROOF_PS_BODY", "") +
             getattr(_mod, "HLSL_VP_STD_BODY", "") +
             getattr(_mod, "HLSL_LINE_BODY", "") +
             getattr(_mod, "HLSL_OVERLAY_TEX_BODY", "") +
             getattr(_mod, "HLSL_EDGE_MIP_CS_BODY", "")).encode("utf-8")
        ).hexdigest()
        m_sh = re.search(r'kSourceSha256(?:\[\])?\s*=\s*"([0-9a-fA-F]{64})"', dxbc_hdr.read_text(encoding="utf-8"))
        assert m_sh and m_sh.group(1).lower() == expected_sh, (
            f"gp_shaders_dxbc.hpp is STALE! Re-run: py -3 scripts/compile_gpu_playback_shaders.py "
            f"(expected {expected_sh[:12]}, got {m_sh.group(1)[:12] if m_sh else 'missing'})"
        )
        print(f"[PASS] gp_shaders_dxbc.hpp precompiled SM 5.0 DXBC matches sources (sha={expected_sh[:12]})")

    # Verify precompiled Engine 83 GPU Timeline DXBC header matches tlg_shaders.hlsl byte-for-byte
    tlg_hdr = repo_root / "cpp" / "csp_turbo" / "src" / "timeline_gpu" / "detail" / "tlg_shaders_dxbc.hpp"
    tlg_gen = repo_root / "scripts" / "compile_timeline_gpu_shaders.py"
    if tlg_hdr.exists() or tlg_gen.exists():
        assert tlg_hdr.exists() and tlg_gen.exists(), "Missing Engine 83 shader header or compile script!"
        import importlib.util
        _tspec = importlib.util.spec_from_file_location("_tlg_shader_gen", str(tlg_gen))
        assert _tspec is not None and _tspec.loader is not None
        _tmod = importlib.util.module_from_spec(_tspec)
        _tspec.loader.exec_module(_tmod)
        tlg_sha = _tmod.source_sha256()
        m_tsh = re.search(r'kSourceSha256\s*=\s*"([0-9a-fA-F]{64})"', tlg_hdr.read_text(encoding="utf-8"))
        assert m_tsh and m_tsh.group(1).lower() == tlg_sha, (
            f"tlg_shaders_dxbc.hpp is STALE! Re-run: py -3 scripts/compile_timeline_gpu_shaders.py "
            f"(expected {tlg_sha[:12]}, got {m_tsh.group(1)[:12] if m_tsh else 'missing'})"
        )
        print(f"[PASS] tlg_shaders_dxbc.hpp precompiled SM 5.0 DXBC matches tlg_shaders.hlsl (sha={tlg_sha[:12]})")

    if is_release_dll:
        assert rel_exact in dll_bytes, f"Release {dll_file.name} missing clean version '{base_ver}'"
        assert dev_prefix not in dll_bytes, f"Release {dll_file.name} must not contain dev suffix '{base_ver}_dev_'"
        print(f"[PASS] {dll_file.name} embedded release version = {base_ver}")
    else:
        m_dev = re.search(rf"{re.escape(base_ver)}_dev_(\d+)\x00".encode("ascii"), dll_bytes)
        assert m_dev, f"Dev {dll_file.name} missing '{base_ver}_dev_<N>' version string"
        print(f"[PASS] {dll_file.name} embedded dev version = {base_ver}_dev_{m_dev.group(1).decode('ascii')}")

    # Verify the compiled DLL imports ONLY built-in Windows OS DLLs (zero external VC++ runtime dependencies)
    dll_pe = PE64Analyzer(dll_file)
    imported_dlls = sorted({v.split("!")[0].lower() for v in dll_pe.iat_map.values()})
    allowed_prefixes = ("kernel32.dll", "user32.dll", "gdi32.dll", "shell32.dll", "winmm.dll",
                        "msimg32.dll", "version.dll", "bcrypt.dll", "ole32.dll", "advapi32.dll",
                        "api-ms-win-")
    bad_imports = [d for d in imported_dlls if not d.startswith(allowed_prefixes)]
    assert not bad_imports, f"Unexpected non-OS DLL imports in {dll_file.name}: {bad_imports}"
    assert "comdlg32.dll" not in imported_dlls, (
        f"{dll_file.name} statically imports comdlg32.dll; the Bug Reports & Logs save dialog must stay COM-only (IFileSaveDialog)"
    )
    print(f"[PASS] {dll_file.name} imports only built-in Windows OS DLLs ({len(imported_dlls)} DLLs, {dll_file.stat().st_size / (1024*1024):.2f} MB)")

    # Verify PE header CheckSum (/RELEASE) and VS_VERSION_INFO resource directory
    pe_off = struct.unpack_from("<I", dll_pe.data, 0x3C)[0]
    pe_checksum = struct.unpack_from("<I", dll_pe.data, pe_off + 24 + 64)[0]
    rsrc_rva, rsrc_sz = dll_pe.data_dirs[2] if len(dll_pe.data_dirs) > 2 else (0, 0)
    assert pe_checksum != 0, f"{dll_file.name} missing PE CheckSum (/RELEASE linker flag)"
    assert rsrc_rva != 0 and rsrc_sz > 0, f"{dll_file.name} missing .rsrc VS_VERSION_INFO resource"
    if is_release_dll:
        # Release single-DLL must NEVER import dev-only thread-hijacking or subprocess-spawning APIs
        # that trigger Windows Defender / AV false positives.
        imported_fns = {v.split("!", 1)[1] for v in dll_pe.iat_map.values() if "!" in v}
        forbidden_release_apis = {
            "CreateToolhelp32Snapshot", "Thread32First", "Thread32Next",
            "OpenThread", "SuspendThread", "ResumeThread", "GetThreadContext", "SetThreadContext",
            "CreateProcessW", "CreateProcessA", "WriteProcessMemory", "CreateRemoteThread",
        }
        leaked_av_apis = sorted(imported_fns & forbidden_release_apis)
        assert not leaked_av_apis, (
            f"Release {dll_file.name} leaked dev-only AV-trigger imports: {leaked_av_apis}"
        )
        print(f"[PASS] {dll_file.name} AV-hygiene verified (0 forbidden thread/process imports, CheckSum=0x{pe_checksum:08X}, VERSIONINFO={rsrc_sz} B)")
    else:
        print(f"[PASS] {dll_file.name} PE metadata verified (CheckSum=0x{pe_checksum:08X}, VERSIONINFO={rsrc_sz} B)")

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

    inst_exe = Path(args.installer) if args.installer else (repo_root / "bin" / "CSP-Turbo-Setup.exe")
    if args.installer or args.release_check or inst_exe.exists():
        assert inst_exe.exists(), f"Installer EXE not found: {inst_exe}"
        inst_pe = PE64Analyzer(inst_exe)
        inst_dlls = sorted({v.split("!")[0].lower() for v in inst_pe.iat_map.values()})
        inst_allowed = (
            "kernel32.dll", "user32.dll", "gdi32.dll", "gdiplus.dll", "dwmapi.dll",
            "shell32.dll", "ole32.dll", "advapi32.dll", "bcrypt.dll", "version.dll",
            "cabinet.dll", "uxtheme.dll", "comctl32.dll", "shlwapi.dll", "api-ms-win-",
        )
        bad_inst_dlls = [d for d in inst_dlls if not d.startswith(inst_allowed)]
        assert not bad_inst_dlls, f"Unexpected non-OS DLL imports in {inst_exe.name}: {bad_inst_dlls}"
        inst_pe_off = struct.unpack_from("<I", inst_pe.data, 0x3C)[0]
        inst_csum = struct.unpack_from("<I", inst_pe.data, inst_pe_off + 24 + 64)[0]
        inst_rsrc_rva, inst_rsrc_sz = inst_pe.data_dirs[2] if len(inst_pe.data_dirs) > 2 else (0, 0)
        assert inst_csum != 0, f"{inst_exe.name} missing PE CheckSum (/RELEASE)"
        assert inst_rsrc_rva != 0 and inst_rsrc_sz > 100_000, f"{inst_exe.name} missing embedded .rsrc payload/icon/VERSIONINFO"
        inst_fns = {v.split("!", 1)[1] for v in inst_pe.iat_map.values() if "!" in v}
        forbidden_inst_apis = {
            "CreateToolhelp32Snapshot", "Process32FirstW", "Process32NextW",
            "Thread32First", "Thread32Next", "OpenProcess", "OpenThread",
            "SuspendThread", "ResumeThread", "VirtualAllocEx", "WriteProcessMemory",
            "CreateRemoteThread", "CreateProcessW", "CreateProcessA",
        }
        leaked_inst_apis = sorted(inst_fns & forbidden_inst_apis)
        assert not leaked_inst_apis, f"{inst_exe.name} leaked AV-sensitive process/thread APIs: {leaked_inst_apis}"
        print(
            f"[PASS] {inst_exe.name} PE & AV hygiene verified ({len(inst_dlls)} OS-only DLLs, "
            f"{inst_exe.stat().st_size / (1024*1024):.2f} MB, CheckSum=0x{inst_csum:08X}, 0 forbidden APIs)"
        )


if __name__ == "__main__":
    main()
