# Maintenance and verification scripts

Run all scripts with Python 3 (`py -3` on Windows):

- `verify_csp_turbo_dll.py` - Verifies all hook prologues byte-for-byte against the installed `CLIPStudioPaint.exe`, enforces static coding guardrails, checks the embedded version string, and runs a popup-free `LoadLibrary` smoke test (add `--dll .\bin\CSP-Turbo.dll --isolated` for standalone single-file releases).
- `build_csp_symbol_map.py` - Builds versioned SHA-256-pinned symbol maps (`profiles/csp_<sha8>.map`) from verified JSON tables.
- `migrate_csp_version.py` - Matches hook and helper RVAs across Clip Studio Paint updates.
- `snapshot_csp_reference.py` - Captures reference instruction signatures from a verified Clip Studio Paint binary for future version migrations.
- `audit_active_rvas.py` - Audits active hook and helper RVAs referenced in the plugin sources.
- `map_vtables.py` - Maps Clip Studio Paint MSVC x64 RTTI vtables and slot RVAs.
- `csp_history_recover.py` - Command-line inspector and recovery tool for Time-Travel History journals.
- `autobench.py` - Automated benchmark runner for Clip Studio Paint performance comparisons.
