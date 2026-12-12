# Contributing to CSP-Turbo

Thank you for contributing to CSP-Turbo. This guide covers building, running tests, and following the safety guardrails enforced by the repository verifier.

## Prerequisites

- Windows 10 or Windows 11 (x64)
- Visual Studio 2022 or newer with the **Desktop development with C++** x64 toolset
- PowerShell (`pwsh`)
- Python 3 (`py -3`)

## Build and test workflow

Run all three gates before opening a pull request.

### 1. Build

Developer build (stamps `{VERSION}_dev_{build}` automatically):

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1
```

Standalone single-file release build (stamps clean `{VERSION}`):

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File .\cpp\csp_turbo\build.ps1 -ReleaseSingleDll
```

### 2. Run unit and parity tests

```powershell
.\cpp\csp_turbo\build\csp_turbo_tests.exe
```

All tests must print `ALL TESTS PASSED BIT-EXACT!` and write only to `%TEMP%`.

### 3. Run the DLL and guardrail verifier

For a developer build:

```powershell
py -3 .\scripts\verify_csp_turbo_dll.py
```

For a standalone release build:

```powershell
py -3 .\scripts\verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --isolated
```

The verifier checks:

- All active hook prologues byte-for-byte against the installed `CLIPStudioPaint.exe` and `profiles/csp_<sha8>.map`.
- Embedded version string matches `VERSION`.
- Zero raw Win32 `MessageBox*` or `DialogBox*` calls and zero static `RegisterClass*` class names.
- `ScopedPureUiOverlayOp` coverage on every `detour_tl_*_draw` timeline draw detour.
- Zero personal usernames or local machine drive paths in source files.
- OS-only DLL imports, `.tls` size within the 16 KB FLS/TLS safety limit, and a clean `LoadLibrary` smoke test.

## Coding guardrails

1. **Never modify `CLIPStudioPaint.exe` on disk.** All hooks attach strictly in memory and must uninstall or pass through cleanly when Stock Mode is enabled.
2. **Preserve Gen-0 hot-reload ABI layouts.** Keep `TurboConfig`, `TurboStats`, `TurboFeaturesPanel`, and `HotReloadHostContext` ABI-compatible by appending new fields only inside existing padded headroom.
3. **Protect stock user state.** Any feature that modifies Clip Studio Paint user state (Command Bar, docks, tool settings, backups) must retain an immutable stock default snapshot and revert cleanly when Turbo is turned off.
4. **Match native Clip Studio Paint theming and input.** Custom panels, dialogs, and controls must pull live colors from `cpp/csp_turbo/src/csp_theme.hpp`, support mouse, Windows Ink, Wintab stylus, and keyboard navigation (`Enter`, `Escape`, `Tab`), and format every `RegisterClass*` class name with a per-generation unique address (`_%p` or `_%llX`) plus `UnregisterClassW` on teardown.
5. **Keep UI and background work off hot paths.** Wrap every `detour_tl_*_draw` detour in `ScopedPureUiOverlayOp`, keep UI-thread backup work within a 2 ms micro-budget, and never run blocking synchronous Clip Studio Paint commands during painting or dragging.
6. **Keep tests isolated.** Headless `init(nullptr)` and mock bindings must clear all live user data paths so `csp_turbo_tests.exe` never touches real Clip Studio Paint databases or `%LOCALAPPDATA%\CSP-Turbo\`.

## Versioning and releases

- Root `VERSION` holds the next release version (`X.Y.Z`).
- Developer builds (`build.ps1`) automatically stamp `X.Y.Z_dev_<build>`.
- Release builds (`build.ps1 -ReleaseSingleDll`) stamp clean `X.Y.Z`.
- Before tagging a release, update `README.md` (new features, installation zip name, shortcuts, caveats) and `CHANGELOG.md`, then run `py -3 .\scripts\verify_csp_turbo_dll.py --dll .\bin\CSP-Turbo.dll --isolated --release-check`.
- After cutting a release, bump `VERSION` to the next target version.

## Migrating to a new Clip Studio Paint version

See [docs/CSP_VERSION_MIGRATION_PLAYBOOK.md](docs/CSP_VERSION_MIGRATION_PLAYBOOK.md) for the full symbol-map generation and verification workflow.
