# Maintenance and Verification Scripts

Run with Python 3 (py -3 on Windows):

- erify_csp_turbo_dll.py - Verifies all hook prologues byte-for-byte against the installed CLIPStudioPaint.exe, validates the active symbol map, and runs a popup-free LoadLibrary smoke test.
- uild_csp_symbol_map.py - Builds versioned SHA-256-pinned symbol maps (profiles/csp_<sha8>.map) from verified JSON tables.
- migrate_csp_version.py - Matches hook and helper RVAs across Clip Studio Paint updates.
- snapshot_csp_reference.py - Captures reference instruction signatures from a verified Clip Studio Paint binary for future version migrations.
- udit_active_rvas.py - Audits active hook and helper RVAs referenced in the plugin sources.
- csp_history_recover.py - Command-line inspector and recovery tool for Time-Travel History journals.
- utobench.py - Automated benchmark runner for Clip Studio Paint performance comparisons.
