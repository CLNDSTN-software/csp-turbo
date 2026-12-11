r"""Automated CSP Version Migrator & Prologue Safety Auditor.

Compares a newly installed CLIPStudioPaint.exe against a reference snapshot
(e.g. profiles/csp_5.1.5.0_ref.json) using a 4-stage pipeline:
  Stage 1: Exact instruction-normalized signature match across all .pdata functions
  Stage 2: Prefix + string/RTTI anchor + token-similarity match for modified functions
  Stage 3: Data/vtable RVA relocation via matched code xrefs (RIP-relative disp32)
  Stage 4: Hook prologue safety audit (14B+ clean instruction boundary, RIP-reloc check)

Outputs:
  - profiles/csp_<new_ver>_map.json
  - profiles/migration_report_<new_ver>.md
"""
from __future__ import annotations

import json
import struct
import sys
from collections import defaultdict
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Optional, Tuple

sys.path.insert(0, str(Path(__file__).parent))
from snapshot_csp_reference import (
    DEFAULT_EXE,
    PROFILES_DIR,
    PEImage,
    decode_x64_inst,
    get_exe_file_version,
    normalize_signature,
    scan_function_strings_and_calls,
)


def sig_tokens(sig: str) -> List[str]:
    return sig.split() if sig else []


def sig_match_score(ref_toks: List[str], cand_toks: List[str]) -> float:
    if not ref_toks or not cand_toks:
        return 0.0
    n = min(len(ref_toks), len(cand_toks))
    if n < 8:
        return 0.0
    compared = 0
    matched = 0
    for i in range(n):
        rt, ct = ref_toks[i], cand_toks[i]
        if rt == "??" or ct == "??":
            continue
        compared += 1
        if rt == ct:
            matched += 1
    if compared == 0:
        return 0.0
    return matched / compared


def audit_hook_prologue(pe: PEImage, rva: int) -> Dict:
    """Verify whether the first >=14 bytes at rva can be safely inline-hooked."""
    raw = pe.read_rva(rva, 32)
    if len(raw) < 16:
        return {"safe": False, "reason": "too_short", "stolen_len": 0, "hex": ""}
    pos = 0
    rip_mov_rax_offsets: List[int] = []
    other_rip_or_branch = False
    while pos < 14 and pos < len(raw):
        ilen, roff, rkind = decode_x64_inst(raw, pos)
        if ilen <= 0 or pos + ilen > len(raw):
            return {"safe": False, "reason": "decode_error", "stolen_len": pos, "hex": raw[:16].hex().upper()}
        op = raw[pos]
        if op in (0xEB, 0xE8, 0xE9, 0xC3, 0xCC) or (0x70 <= op <= 0x7F):
            other_rip_or_branch = True
        if rkind == "rel32":
            other_rip_or_branch = True
        elif rkind == "rip32":
            # Supported by install_reloc_rip_mov_rax if 48 8B 05 / 48 8D 05
            if ilen == 7 and raw[pos] == 0x48 and raw[pos + 1] in (0x8B, 0x8D) and raw[pos + 2] == 0x05:
                rip_mov_rax_offsets.append(pos)
            else:
                other_rip_or_branch = True
        pos += ilen

    stolen = pos
    hex_str = raw[:stolen].hex().upper()
    c_bytes = ", ".join(f"0x{b:02X}" for b in raw[:stolen])
    if stolen < 14 or stolen > 32:
        return {"safe": False, "reason": f"bad_len_{stolen}", "stolen_len": stolen, "hex": hex_str, "c_bytes": c_bytes}
    if other_rip_or_branch:
        return {"safe": False, "reason": "branch_or_unsupported_rip_in_prologue", "stolen_len": stolen, "hex": hex_str, "c_bytes": c_bytes}
    if len(rip_mov_rax_offsets) == 1:
        return {
            "safe": True,
            "mode": "install_reloc_rip_mov_rax",
            "rip_mov_offset": rip_mov_rax_offsets[0],
            "stolen_len": stolen,
            "hex": hex_str,
            "c_bytes": c_bytes,
        }
    if len(rip_mov_rax_offsets) > 1:
        return {"safe": False, "reason": "multiple_rip_movs", "stolen_len": stolen, "hex": hex_str, "c_bytes": c_bytes}
    return {
        "safe": True,
        "mode": "install",
        "stolen_len": stolen,
        "hex": hex_str,
        "c_bytes": c_bytes,
    }


def main() -> None:
    exe = DEFAULT_EXE
    ref_path = PROFILES_DIR / "csp_5.1.5.0_ref.json"
    args = sys.argv[1:]
    i = 0
    while i < len(args):
        if args[i] == "--exe" and i + 1 < len(args):
            exe = Path(args[i + 1])
            i += 2
        elif args[i] == "--ref" and i + 1 < len(args):
            ref_path = Path(args[i + 1])
            i += 2
        else:
            i += 1

    assert ref_path.exists(), f"Reference snapshot not found: {ref_path}. Run snapshot_csp_reference.py first!"
    ref = json.loads(ref_path.read_text(encoding="utf-8"))
    pe = PEImage(exe)
    new_ver = get_exe_file_version(exe)

    print(f"[Migrate] Reference: {ref['file_version']} ({ref['sha256'][:12]}..., {ref['rva_count']} RVAs)")
    print(f"[Migrate] Target   : {new_ver} ({pe.sha256[:12]}..., {len(pe.pdata)} .pdata funcs)")

    # Build fast prefix index over ALL .pdata functions in target EXE (first 8 bytes, masking rel32/rip32 -> key on raw 4-byte prefix + exact normalized sig)
    # To make Stage 1 super fast (~1-2s), index by exact normalized first 16 tokens AND by first 6 non-wildcard bytes!
    print("[Migrate] Indexing target .pdata functions...")
    exact_sig_map: Dict[str, List[int]] = defaultdict(list)
    prefix8_map: Dict[str, List[int]] = defaultdict(list)
    func_sig_cache: Dict[int, str] = {}

    for fstart, fend in pe.pdata:
        raw = pe.read_rva(fstart, 64)
        if len(raw) < 6:
            continue
        # Quick normalized first 32 bytes for indexing
        sig_info = normalize_signature(pe, fstart, 64)
        s = sig_info["sig"]
        if not s:
            continue
        func_sig_cache[fstart] = s
        toks = s.split()
        if len(toks) >= 16:
            exact_sig_map[" ".join(toks[:24])].append(fstart)
        non_wild = [t for t in toks[:24] if t != "??"]
        if len(non_wild) >= 8:
            prefix8_map[" ".join(non_wild[:8])].append(fstart)

    print(f"[Migrate] Indexed {len(func_sig_cache)} functions ({len(exact_sig_map)} unique 24B keys)")

    # Pass 1: Find high-confidence unique anchor points to build a piecewise-linear RVA shift curve!
    anchors: List[Tuple[int, int]] = []
    for entry in ref["entries"]:
        if entry["section"] != ".text" or entry.get("offset_in_func", 0) != 0:
            continue
        ref_toks = sig_tokens(entry.get("sig", ""))
        if len(ref_toks) < 24:
            continue
        cands = exact_sig_map.get(" ".join(ref_toks[:24]), [])
        if len(cands) == 1:
            cf = cands[0]
            csig = normalize_signature(pe, cf, 96)["sig"]
            if sig_match_score(ref_toks, sig_tokens(csig)) >= 0.96:
                anchors.append((entry["rva"], cf))
    anchors.sort()
    print(f"[Migrate] Pass 1 found {len(anchors)} exact monotonic shift anchors.")

    def predict_rva(old_rva: int) -> int:
        if not anchors:
            return old_rva
        import bisect
        xs = [a[0] for a in anchors]
        idx = bisect.bisect_left(xs, old_rva)
        if idx == 0:
            return old_rva + (anchors[0][1] - anchors[0][0])
        if idx >= len(anchors):
            return old_rva + (anchors[-1][1] - anchors[-1][0])
        x0, y0 = anchors[idx - 1]
        x1, y1 = anchors[idx]
        d0 = y0 - x0
        d1 = y1 - x1
        if abs(d1 - d0) < 0x100000:
            t = (old_rva - x0) / max(1, x1 - x0)
            return int(old_rva + d0 + t * (d1 - d0))
        return old_rva + (d0 if (old_rva - x0) < (x1 - old_rva) else d1)

    # Helper to scan a local window of .pdata functions around predicted_rva
    import bisect
    pdata_starts = pe.pdata_starts

    def window_pdata_funcs(center_rva: int, radius: int = 0x120000) -> List[int]:
        lo = bisect.bisect_left(pdata_starts, max(0, center_rva - radius))
        hi = bisect.bisect_right(pdata_starts, center_rva + radius)
        return pdata_starts[lo:hi]

    results: List[Dict] = []
    counts = defaultdict(int)

    for entry in ref["entries"]:
        old_rva = entry["rva"]
        sec = entry["section"]
        hook_name = entry.get("hook_name")
        rec: Dict = {
            "old_rva": f"0x{old_rva:X}",
            "new_rva": None,
            "section": sec,
            "hook_name": hook_name,
            "status": "MISSING",
            "confidence": 0.0,
            "method": "none",
            "refs": entry.get("refs", []),
        }

        if sec == ".text":
            ref_sig = entry.get("sig", "")
            ref_toks = sig_tokens(ref_sig)
            offset_in_func = entry.get("offset_in_func", 0)
            ref_strs = set(entry.get("strings", []))
            pred = predict_rva(old_rva)

            # Fast path 0: same RVA exact match (self-test / unchanged binary)
            cand_same = normalize_signature(pe, old_rva, 96)["sig"]
            if ref_toks and cand_same and sig_match_score(ref_toks, sig_tokens(cand_same)) == 1.0 and len(ref_toks) >= 8 and pe.sha256 == ref["sha256"]:
                rec["new_rva"] = f"0x{old_rva:X}"
                rec["status"] = "EXACT"
                rec["confidence"] = 1.0
                rec["method"] = "same_rva_exact"
            else:
                # Stage 1: exact 24-token match, sorted by proximity to predicted RVA (NO [:64] blind truncation!)
                cands: List[int] = []
                if offset_in_func == 0 and len(ref_toks) >= 16:
                    cands = list(exact_sig_map.get(" ".join(ref_toks[:24]), []))
                if not cands and offset_in_func == 0:
                    non_wild = [t for t in ref_toks[:24] if t != "??"]
                    if len(non_wild) >= 8:
                        cands = list(prefix8_map.get(" ".join(non_wild[:8]), []))

                # Sort candidates by distance from predicted RVA so nearby matches are always evaluated first!
                cands.sort(key=lambda cf: abs(cf - pred))

                best_rva: Optional[int] = None
                best_score = 0.0
                best_dist = 1 << 60
                tie_count = 0

                def eval_candidates(cand_list: List[int], max_eval: int = 256) -> None:
                    nonlocal best_rva, best_score, best_dist, tie_count
                    for cf in cand_list[:max_eval]:
                        target_cf = cf + offset_in_func if offset_in_func else cf
                        csig = normalize_signature(pe, target_cf, 96)["sig"]
                        sc = sig_match_score(ref_toks, sig_tokens(csig))
                        if sc < 0.72:
                            continue
                        if ref_strs:
                            pf = pe.find_pdata_func(cf)
                            if pf:
                                cstrs, _ = scan_function_strings_and_calls(pe, pf[0], pf[1])
                                overlap = len(ref_strs.intersection(cstrs))
                                if overlap > 0:
                                    sc = min(1.0, sc + 0.12 * overlap)
                        dist = abs(target_cf - pred)
                        # Small tie-break bonus if within 256 KB of interpolated shift curve
                        eff = sc + (0.02 if dist < 0x40000 else 0.0)
                        best_eff = best_score + (0.02 if best_dist < 0x40000 else 0.0)
                        if eff > best_eff + 1e-6:
                            best_score = sc
                            best_rva = target_cf
                            best_dist = dist
                            tie_count = 1
                        elif abs(eff - best_eff) <= 1e-6:
                            if dist < best_dist:
                                best_rva = target_cf
                                best_dist = dist
                            tie_count += 1

                eval_candidates(cands, 256)

                # Stage 2: If Stage 1 missed or had weak score, scan local .pdata window around predicted RVA!
                if best_rva is None or best_score < 0.88:
                    win = window_pdata_funcs(pred, 0x100000)
                    # Filter quickly by checking 2nd/3rd instruction or mid-body bytes (handles changed stack frame size!)
                    if offset_in_func == 0 and len(ref_toks) >= 12:
                        # Scan functions in window using cached first-64B normalized sig
                        win_scored: List[Tuple[float, int, int]] = []
                        ref_slice = ref_toks[4:32]  # skip stack-frame sub rsp byte if changed!
                        for cf in win:
                            cs = func_sig_cache.get(cf)
                            if not cs:
                                continue
                            ct = cs.split()
                            if len(ct) < 10:
                                continue
                            # Quick sliding alignment (-4..+6 bytes) for changed prologue size!
                            best_s = 0.0
                            for shift in (0, 1, -1, 2, -2, 3, -3, 4, -4):
                                s0 = max(0, 4 + shift)
                                sc_loc = sig_match_score(ref_slice, ct[s0 : s0 + len(ref_slice)])
                                if sc_loc > best_s:
                                    best_s = sc_loc
                                    if best_s >= 0.96:
                                        break
                            if best_s >= 0.82:
                                win_scored.append((best_s, -abs(cf - pred), cf))
                        win_scored.sort(reverse=True)
                        for best_s, _, cf in win_scored[:16]:
                            if ref_strs:
                                pf = pe.find_pdata_func(cf)
                                if pf:
                                    cstrs, _ = scan_function_strings_and_calls(pe, pf[0], pf[1])
                                    if ref_strs.intersection(cstrs):
                                        best_s = min(1.0, best_s + 0.12)
                            dist = abs(cf - pred)
                            if best_s > best_score + 1e-6 or (abs(best_s - best_score) <= 1e-6 and dist < best_dist):
                                best_score = best_s
                                best_rva = cf
                                best_dist = dist
                                tie_count = 1
                    elif offset_in_func > 0 and len(ref_toks) >= 10:
                        # Mid-function hook (e.g. InvalidateRectInner, ShowWindowInner, GDITextRenderInner):
                        # scan raw bytes in local window for exact non-wildcarded 10B sequence!
                        raw_need = bytes(int(t, 16) for t in ref_toks[:12] if t != "??")
                        if len(raw_need) >= 6:
                            lo_rva = max(0x1000, pred - 0x80000)
                            hi_rva = pred + 0x80000
                            chunk = pe.read_rva(lo_rva, hi_rva - lo_rva)
                            # Find first 5 consecutive non-wildcard bytes
                            anchor_b = bytearray()
                            anchor_off = 0
                            for i_t, t in enumerate(ref_toks):
                                if t != "??":
                                    if not anchor_b:
                                        anchor_off = i_t
                                    anchor_b.append(int(t, 16))
                                    if len(anchor_b) == 6:
                                        break
                                else:
                                    anchor_b.clear()
                            if len(anchor_b) >= 5:
                                pos_c = 0
                                while True:
                                    pos_c = chunk.find(bytes(anchor_b), pos_c)
                                    if pos_c == -1:
                                        break
                                    cand_rva = lo_rva + pos_c - anchor_off
                                    csig = normalize_signature(pe, cand_rva, 64)["sig"]
                                    sc = sig_match_score(ref_toks[:32], sig_tokens(csig))
                                    if sc >= 0.88:
                                        dist = abs(cand_rva - pred)
                                        if sc > best_score + 1e-6 or (abs(sc - best_score) <= 1e-6 and dist < best_dist):
                                            best_score = sc
                                            best_rva = cand_rva
                                            best_dist = dist
                                            tie_count = 1
                                    pos_c += 1

                if best_rva is not None and best_score >= 0.90 and (tie_count == 1 or best_dist < 0x40000):
                    rec["new_rva"] = f"0x{best_rva:X}"
                    rec["status"] = "EXACT"
                    rec["confidence"] = round(best_score, 3)
                    rec["method"] = "sig_local" if best_dist < 0x100000 else "sig_unique"
                elif best_rva is not None and best_score >= 0.80:
                    rec["new_rva"] = f"0x{best_rva:X}"
                    rec["status"] = "NEEDS_REVIEW"
                    rec["confidence"] = round(best_score, 3)
                    rec["method"] = f"sig_fuzzy_ties={tie_count}"

                # Stage 2b: Caller-graph relocation for tiny (<24B) code functions!
                if rec["new_rva"] is None and entry.get("code_callers"):
                    found_callees: Dict[int, int] = defaultdict(int)
                    for cr in entry["code_callers"]:
                        ftoks = sig_tokens(cr.get("func_sig", ""))
                        if len(ftoks) < 16:
                            continue
                        cc = exact_sig_map.get(" ".join(ftoks[:24]), [])
                        if len(cc) == 1:
                            site = cc[0] + cr["func_offset"]
                            raw5 = pe.read_rva(site, 5)
                            if len(raw5) == 5 and raw5[0] == 0xE8:
                                disp = struct.unpack_from("<i", raw5, 1)[0]
                                tgt = site + 5 + disp
                                if 0x1000 <= tgt < pe.size_of_image:
                                    found_callees[tgt] += 1
                    if len(found_callees) == 1:
                        ntgt = next(iter(found_callees.keys()))
                        rec["new_rva"] = f"0x{ntgt:X}"
                        rec["status"] = "EXACT"
                        rec["confidence"] = 0.98
                        rec["method"] = "caller_graph"

            # Stage 4: Hook prologue audit if hooked and relocated!
            if hook_name and rec["new_rva"]:
                nrva = int(rec["new_rva"], 16)
                old_pro = entry.get("prologue_hex")
                if old_pro:
                    old_len = len(old_pro) // 2
                    cur_hex = pe.read_rva(nrva, old_len).hex().upper()
                    if cur_hex == old_pro:
                        rec["prologue_audit"] = {"safe": True, "mode": "unchanged", "stolen_len": old_len, "hex": cur_hex}
                    else:
                        audit = audit_hook_prologue(pe, nrva)
                        rec["prologue_audit"] = audit
                        rec["status"] = "PROLOGUE_CHANGED" if audit.get("safe") else "PROLOGUE_UNSAFE"
                else:
                    audit = audit_hook_prologue(pe, nrva)
                    rec["prologue_audit"] = audit
                    if not audit.get("safe"):
                        rec["status"] = "PROLOGUE_UNSAFE"
        else:
            # Stage 3: Data/vtable relocation via code xrefs (verify valid opcode & target inside image!)
            xrefs = entry.get("code_xrefs", [])
            found_targets: Dict[int, int] = defaultdict(int)
            for xr in xrefs:
                fsig = xr.get("func_sig", "")
                ftoks = sig_tokens(fsig)
                if len(ftoks) < 12:
                    continue
                cands = exact_sig_map.get(" ".join(ftoks[:24]), [])
                if len(cands) == 1:
                    nf = cands[0]
                    site = nf + xr["func_offset"]
                    disp_off = xr.get("disp_off", 3)
                    inst_len = xr.get("inst_len", 7)
                    raw_i = pe.read_rva(site, inst_len)
                    if len(raw_i) == inst_len:
                        # Sanity-check opcode still has RIP-relative addressing before trusting disp32
                        valid_op = (
                            (inst_len == 7 and raw_i[0] in (0x48, 0x4C, 0x44) and (raw_i[2] & 0xC7) == 0x05) or
                            (inst_len == 6 and raw_i[0] == 0xFF and raw_i[1] in (0x15, 0x25)) or
                            (inst_len == 6 and (raw_i[1] & 0xC7) == 0x05)
                        )
                        if valid_op:
                            disp = struct.unpack_from("<i", raw_i, disp_off)[0]
                            ntgt = site + inst_len + disp
                            if 0x1000 <= ntgt < pe.size_of_image:
                                found_targets[ntgt] += 1
            if len(found_targets) == 1:
                ntgt = next(iter(found_targets.keys()))
                rec["new_rva"] = f"0x{ntgt:X}"
                rec["status"] = "EXACT"
                rec["confidence"] = 1.0
                rec["method"] = "data_xref"
            elif pe.sha256 == ref["sha256"] and entry.get("raw_hex") and pe.read_rva(old_rva, 32).hex().upper() == entry.get("raw_hex", "")[:64]:
                rec["new_rva"] = f"0x{old_rva:X}"
                rec["status"] = "EXACT"
                rec["confidence"] = 0.95
                rec["method"] = "same_rva_data"

        counts[rec["status"]] += 1
        results.append(rec)

    PROFILES_DIR.mkdir(parents=True, exist_ok=True)
    map_path = PROFILES_DIR / f"csp_{new_ver}_map.json"
    report_path = PROFILES_DIR / f"migration_report_{new_ver}.md"

    out_doc = {
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "ref_version": ref["file_version"],
        "target_version": new_ver,
        "target_sha256": pe.sha256,
        "target_pe_timestamp": f"0x{pe.timestamp:08X}",
        "summary": dict(counts),
        "results": results,
    }
    map_path.write_text(json.dumps(out_doc, indent=2), encoding="utf-8")

    # Write concise, actionable Markdown migration report
    lines = [
        f"# CSP-Turbo Migration Report: `{ref['file_version']}` -> `{new_ver}`",
        "",
        f"- **Target EXE:** `{exe}`",
        f"- **Target SHA-256:** `{pe.sha256}`",
        f"- **PE TimeDateStamp:** `0x{pe.timestamp:08X}`",
        f"- **Total Unique RVAs:** {len(results)}",
        "",
        "## Summary",
    ]
    for st in ("EXACT", "PROLOGUE_CHANGED", "NEEDS_REVIEW", "PROLOGUE_UNSAFE", "MISSING"):
        lines.append(f"- **{st}:** {counts.get(st, 0)}")

    for sec_title, want in [
        ("Hooked Functions Needing Action (PROLOGUE_CHANGED / PROLOGUE_UNSAFE / MISSING / NEEDS_REVIEW)",
         lambda r: r["hook_name"] and r["status"] != "EXACT"),
        ("Non-Hooked Helper/Global RVAs Needing Review or Missing",
         lambda r: (not r["hook_name"]) and r["status"] != "EXACT"),
    ]:
        bad = [r for r in results if want(r)]
        lines += ["", f"## {sec_title} ({len(bad)})", ""]
        if not bad:
            lines.append("None — 100% clean!")
        else:
            lines.append("| Status | Hook / Ref | Old RVA | New RVA | Method | Notes |")
            lines.append("|---|---|---|---|---|---|")
            for r in bad:
                label = r["hook_name"] or (r["refs"][0]["file"] + ":" + str(r["refs"][0]["line"]) if r["refs"] else "-")
                note = ""
                if "prologue_audit" in r:
                    pa = r["prologue_audit"]
                    note = pa.get("reason") or f"{pa.get('mode')} len={pa.get('stolen_len')}"
                lines.append(f"| `{r['status']}` | `{label}` | `{r['old_rva']}` | `{r['new_rva'] or '-'}` | `{r['method']}` | {note} |")

    report_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"[DONE] Summary: {dict(counts)}")
    print(f"[DONE] Map    : {map_path}")
    print(f"[DONE] Report : {report_path}")


if __name__ == "__main__":
    main()
