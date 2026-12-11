# Security policy

## Security and privacy model

CSP-Turbo is designed to run strictly locally inside Clip Studio Paint with minimal system footprint:

- **No network access:** CSP-Turbo does not open sockets, send telemetry, check for updates online, or transmit user files.
- **No disk modification of Clip Studio Paint:** `CLIPStudioPaint.exe` and its installed binaries are never modified on disk.
- **Host binary verification:** On startup, CSP-Turbo checks `CLIPStudioPaint.exe` against its verified SHA-256 symbol map (`profiles/csp_<sha8>.map` or the embedded map in release builds). If the binary does not match, CSP-Turbo enters stock passthrough mode without installing hooks.
- **OS-only imports:** Standalone release builds link only standard Windows system libraries (`kernel32.dll`, `user32.dll`, `gdi32.dll`, `shell32.dll`, `advapi32.dll`, `ole32.dll`, `dwmapi.dll`, `bcrypt.dll`, and related OS libraries), verified on every release build by `scripts/verify_csp_turbo_dll.py --isolated`.
- **Non-destructive backups:** Time-Travel History stores journals under `%LOCALAPPDATA%\CSP-Turbo\history\` and always writes recovered files to a new `.clip` copy rather than overwriting your original artwork.

## Supported versions

| Version | Supported |
| --- | --- |
| `1.0.x` | Yes |

## Reporting a vulnerability

If you find a security issue, memory corruption bug with untrusted `.clip` files, or a safety bypass in CSP-Turbo:

1. Do not post exploit details in a public issue.
2. Open a private security advisory through the GitHub repository's **Security -> Advisories -> Report a vulnerability** page.
3. Include your CSP-Turbo version (shown in the Clip Studio Paint title bar), Clip Studio Paint version, steps to reproduce, and any relevant log from `%LOCALAPPDATA%\CSP-Turbo\logs\`.
