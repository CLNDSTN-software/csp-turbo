# CSP-Turbo Migration Report: `5.1.5.0` -> `5.1.5.0`

- **Target EXE:** `C:\Program Files\CELSYS\CLIP STUDIO 1.5\CLIP STUDIO PAINT\CLIPStudioPaint.exe`
- **Target SHA-256:** `6a80a8ff77f1b58cfbab73af6b7b3319706e0a6cbbbc44e87f09845ff5a31946`
- **PE TimeDateStamp:** `0x6AA92D65`
- **Total Unique RVAs:** 283

## Summary
- **EXACT:** 266
- **PROLOGUE_CHANGED:** 0
- **NEEDS_REVIEW:** 0
- **PROLOGUE_UNSAFE:** 0
- **MISSING:** 17

## Hooked Functions Needing Action (PROLOGUE_CHANGED / PROLOGUE_UNSAFE / MISSING / NEEDS_REVIEW) (0)

None — 100% clean!

## Non-Hooked Helper/Global RVAs Needing Review or Missing (17)

| Status | Hook / Ref | Old RVA | New RVA | Method | Notes |
|---|---|---|---|---|---|
| `MISSING` | `ux_d2d_cache.hpp:51` | `0x6D3090` | `-` | `none` |  |
| `MISSING` | `freeze_killers_v27.hpp:107` | `0x8A14C0` | `-` | `none` |  |
| `MISSING` | `ux_d2d_cache.hpp:53` | `0x8A14F0` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:934` | `0xDB3420` | `-` | `none` |  |
| `MISSING` | `anim_preview_turbo.hpp:935` | `0xFAB410` | `-` | `none` |  |
| `MISSING` | `file_load_turbo.hpp:92` | `0x20F87B0` | `-` | `none` |  |
| `MISSING` | `timeline_temp_loop.hpp:76` | `0x55D8F94` | `-` | `none` |  |
| `MISSING` | `playback_scrub_turbo.hpp:125` | `0x56279D0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:288` | `0x5640C20` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:289` | `0x5640CD0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:290` | `0x5640DA0` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:291` | `0x5641968` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:292` | `0x5641988` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:293` | `0x56419E8` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:294` | `0x5643878` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:295` | `0x5643890` | `-` | `none` |  |
| `MISSING` | `gl_state_turbo.hpp:296` | `0x56438E8` | `-` | `none` |  |
