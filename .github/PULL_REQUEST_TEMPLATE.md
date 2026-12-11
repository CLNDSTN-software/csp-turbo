## Summary

Describe what this pull request changes and why.

## Verification

- [ ] Built cleanly with `pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1` (and `-ReleaseSingleDll` for release-affecting changes)
- [ ] `.\cpp\csp_turbo\build\csp_turbo_tests.exe` passed (`ALL TESTS PASSED BIT-EXACT!`)
- [ ] `py -3 .\scripts\verify_csp_turbo_dll.py` passed (including static guardrails and `LoadLibrary` smoke test)
- [ ] Verified live inside Clip Studio Paint (no regressions, native Dark/Light theme parity, clean Stock Mode revert)
- [ ] Updated docs (`README.md`, `docs/TURBO_ACTIONS_SCRIPT_REFERENCE.md`, or `CHANGELOG.md`) if user-facing behavior changed
