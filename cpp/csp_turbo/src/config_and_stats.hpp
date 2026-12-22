#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "turbo_paths.hpp"
#include "text_sink.hpp"
#include "crash_shield.hpp"

namespace csp_turbo {

struct TurboConfig {
    bool     enabled                  = true;
    bool     accel_normal             = true;
    bool     accel_layer_color        = true;  // Light Table / Onion Skin / Layer Color AVX2+MT
    bool     accel_grayscale          = true;  // Grayscale / Monochrome animation cels AVX2+MT
    bool     accel_copy_mode30        = true;  // Mode 30 Copy (parallel memcpy + AVX2 blend)
    bool     accel_zoomout            = true;  // Zoomed-out NxN box-filter Normal & Copy AVX2+MT
    bool     accel_alpha_only         = true;  // Mask / selection alpha-only AVX2+MT
    bool     accel_multiply           = true;
    bool     accel_template_modes     = true;  // 10 template blend modes
    bool     accel_swap_lz4           = false; // Reserved Gen-0 ABI slot (removed v3.7.4: superseded by RFC-1950 exp_swap_fast_zlib)
    bool     accel_timeline_timer     = true;  // Scoped timeBeginPeriod(1) + tighter playback poll interval
    uint32_t playback_timer_ms        = 1;     // Tighten CSP's 10ms playback poll interval (1..10 ms)
    bool     accel_ui_d2d_cache       = true;  // Persistent ID2D1Bitmap dirty-rect cache
    bool     accel_sqlite_turbo       = true;  // SQLite RAM cache + mmap + safe tool-DB sync tuning
    uint32_t sqlite_cache_kb          = 65536; // 64 MB SQLite page cache per DB
    uint32_t sqlite_mmap_mb           = 512;   // 512 MB SQLite mmap_size (virtual mapping; zero ZwReadFile on large .clip chunks!)
    bool     sqlite_tool_sync_normal  = true;  // synchronous=NORMAL on non-.clip tool/material DBs only
    bool     sqlite_tool_wal          = true;  // journal_mode=WAL on non-.clip tool/material DBs only (eliminates GetFileAttributesExW!)
    bool     sqlite_clip_exclusive    = true;  // PRAGMA locking_mode=EXCLUSIVE on private extracted .clip CHNKSQLi temp DBs (kills 43% load lock churn!)
    // v2.2 measured-hotspot engines (all live-toggleable!)
    bool     accel_dyncast_cache      = true;  // Engine 9: RTDynamicCast vtable cache for 0x1411444E0 (~20% scrub CPU!)
    bool     accel_viewport_bilinear  = true;  // Engine 10: Zero-spill AVX2/SSE4.1 4px viewport bilinear resampler (0x143424790)
    bool     accel_gdi_text_cache     = true;  // Engine 11: Persistent GDI DC/DIB + 2048-entry LRU req_w x req_h text cache (0x141B69C59)
    bool     accel_gdi_measure_cache  = true;  // Engine 11b: Persistent GDI memDC + 2048-entry LRU text extent cache (0x141B6A1F0)
    bool     accel_win32_ui_guards    = true;  // Engine 12: Redundant ShowWindow guard (0x141B50625) + WindowFromPoint 2ms cache (0x141B45090)
    // v2.3 instant-scrub & instant-tool-switch engines (all live-toggleable!)
    bool     accel_descendant_dfs     = true;  // Engine 13: Zero-atomic pointer-only IsDescendantLayer DFS (0x1422A1100, 10% scrub!)
    bool     accel_parallel_for       = true;  // Engine 14: Lock-free work-stealing ParallelFor pool (0x1432E4170, replaces ConcRT 31.8%!)
    uint32_t parallel_for_threads     = 8;     // Worker cap for Engine 14 (1..12; fast cold scrub & render previews!)
    // v2.4 / v3.0 Animation-Safe Content-Keyed Composite Tile Cache (NOW ON BY DEFAULT!)
    bool     accel_composite_cache    = true;  // Engine 15 v5: Animation-safe 64-shard LZ4 tile cache (0x14250FF30)
    uint32_t composite_cache_mb       = 2048;  // RAM budget in MB for Engine 15 (64..4096; with LZ4 holds ~35k tiles!)
    bool     composite_cache_lz4      = true;  // Engine 15 v5: LZ4-compress cached tiles (5-7x more frames in half the RAM!)
    bool     composite_cache_3d_scrub = true;  // Engine 15 v6: Allow caching 0x14250E850 (3D/Vector) layers while scrubbing; Correction layers stay live!
    // v2.5 Instant Animation Preview & Tool-Switch engines (all live-toggleable!)
    bool     accel_line_alpha_zero    = true;  // Engine 16: Tile-coherent scanline/Bresenham alpha-zero (0x1433CE760, ~28% anim preview!)
    bool     accel_screen_blit_batch  = true;  // Engine 17: Single-BitBlt batched canvas/UI screen blit (0x141B443A0, ~15% anim / ~22% draw!)
    bool     playback_vsync           = true;  // Engine 17v3: Phase-aware DwmGetCompositionTimingInfo + DwmFlush VSync (tear-free, near-zero stall!)
    uint32_t playback_vsync_min_px    = 400000;// Min blit pixels (~632x632) to VSync during playback (canvas only; skips Navigator/Timeline!)
    uint32_t playback_vsync_coalesce_ms = 14;  // Min ms between DwmFlush calls (max 1 VBlank per 60Hz frame!)
    uint32_t playback_vsync_guard_ms  = 1;     // Only call DwmFlush if <= N ms remain before next VBlank (clamped to <=20% of refresh period!)
    bool     accel_bilinear4_helper   = true;  // Engine 10b: Zero-spill AVX2/SSE4.1 Bilinear4_Helper (0x14343CB20, ~10% anim preview!)
    bool     accel_sqlite_winaccess   = true;  // Engine 18: SQLite winAccess negative -journal cache (read-only DBs only!)
    uint32_t sqlite_winaccess_ttl_ms  = 500;   // Negative cache TTL in ms (50..5000)
    // v2.6 Copy/Paste & Undo Freeze Elimination engines (all live-toggleable!)
    bool     accel_invalidate_coalesce = true; // Engine 19: Burst-coalescing InvalidateRect guard (0x141B4EBB5, ~15% freeze!)
    uint32_t invalidate_burst_thresh   = 4;    // Upgrade to full-client invalidate after N sub-rects per 8ms burst
    uint32_t invalidate_window_ms      = 8;    // Coalescing window in ms (1..32)
    bool     accel_tooltip_storm_guard = true; // Engine 20: COMCTL32 Tooltip O(N^2) storm guard (0x141B42650, ~50% freeze!)
    uint32_t tooltip_max_per_window    = 64;   // Max tooltips per window (toolbars keep tooltips; 5000-row lists capped!)
    uint32_t tooltip_burst_limit_100ms = 32;   // Max tooltip adds per 100ms before burst suppression kicks in
    // v2.7 Copy/Paste & Undo Deep Freeze Killers (all live-toggleable!)
    bool     accel_pref_cache          = true; // Engine 21a: GetSlateDeviceUseScaling (0x140A22F60) TTL cache (~65-75% freeze!)
    uint32_t pref_cache_ttl_ms         = 1000; // Preference TTL in ms (50..10000; also invalidated instantly on PrefDB write!)
    bool     accel_schema_cache        = true; // Engine 21b: SQLiteConn::EnsureTableColumnsCached (0x143418CD0) bug fix (all 1488 callers!)
    bool     accel_symbol_id           = true; // Engine 22: Lock-free boost::call_once Symbol ID fast path (0x1419E58F0/870/8B0)
    bool     accel_find_layer_item     = true; // Engine 23: Zero-atomic FindLayerItem scan (0x143723840)
    // v3.0 Custom Hyper-Efficient Renderer Core Engines (all live-toggleable!)
    bool     accel_spinlock_ttas       = true; // Engine 24: Adaptive TTAS _mm_pause() SpinLock (0x1420F92E0, kills 12.3% SleepEx(0)!)
    uint32_t spinlock_pause_spins      = 256;  // _mm_pause() spins before SwitchToThread() (16..4096)
    bool     accel_direct_renderer     = true; // Engine 25: Direct Lock-Free AVX2 Multi-Layer Tile Compositor (0x14250FF30)
    bool     accel_viewport_nearest    = true; // Engine 26: Scanline-Coherent AVX2 Nearest/Affine Viewport Resampler (0x14343AD50, ~15.5%!)
    bool     accel_tile_slab_pool      = true; // Engine 27: Lock-Striped Virtual Memory Tile Slab Pool (0x1420FD360/380, ~12%!)
    uint32_t tile_slab_pool_mb         = 384;  // Max cached tile RAM in MB for Engine 27 (32..2048; pools 4KB..32MB!)
    // v3.1 + v3.2 Custom CSP Features (configured live in Window -> CSP Turbo & csp_turbo.ini!)
    bool     feature_turbo_prefs_ui     = false; // v3.5.14: Removed from File -> Preferences; all Turbo settings live in Window -> CSP Turbo -> Turbo Settings tab!
    bool     feature_auto_tool_switch   = false; // Deprecated (replaced by Expanded Auto-Actions; kept for Gen-0 ABI)
    uint32_t auto_tool_switch_mode      = 2;     // Legacy (kept for Gen-0 ABI)
    bool     feature_smart_fill         = true;  // Experimental: Smart Fill v6 (Clean-Room + Retro-Active Unfill)
    uint32_t smart_fill_mode            = 0;     // 0=Auto (opaque->SameOpaque Path-D, multi+trans->Below, single->SameTrans), 1=Below, 2=SameTrans, 3=SameOpaque
    uint32_t smart_fill_gap             = 0;     // 0=Use CSP sub-tool Close Gap, 1..20=Override gap closing pixels
    bool     smart_fill_use_csp_sliders = false; // false=Pure Smart Fill v6 (tol=0, scale=0); true=apply CSP Tolerance & Area Scaling
    // v3.3 Running File History for .clip
    bool     feature_file_history               = true;  // Hybrid SQLite WAL 256px tile journal + idle .clip checkpoints
    uint32_t history_debounce_ms                = 1000;  // Pen-lift debounce before WAL flush (250..10000 ms)
    uint32_t history_checkpoint_idle_sec        = 30;    // Idle seconds before structural .clip checkpoint (0=Ctrl+S only)
    uint32_t history_budget_mb                  = 2048;  // Total history store disk cap in MB (256..65536; default 2 GB)
    uint32_t history_retention_days             = 14;    // Retention window in days (0=until cap full)
    bool     history_atomic_save                = true;  // Atomic Ctrl+S pre-save backup guard
    bool     history_crash_prompt               = true;  // Crash recovery prompt on reopen
    bool     history_replace_stock_autorecovery = true;  // Suppress stock CSP 15-min AutoRecovery freeze during raster work
    wchar_t  history_dir[260]                   = L"";
    // v3.2 Faster Startup & .clip File Loading Engines (Engines 28 - 31)
    bool     accel_fast_inflate         = true;  // Engine 28: Zero-alloc table-driven RFC 1951 Inflate (PWZLib::InflateCore @ 0x3416270)
    bool     accel_avx2_adler32         = true;  // Engine 29: AVX2 SIMD Adler-32 for .clip tile load/save (PWZLib::Adler32 @ 0x3415DB0)
    bool     accel_seq_file_io          = true;  // Engine 30: FILE_FLAG_SEQUENTIAL_SCAN on RO PWFile opens (0x20FDD20 + CreateFileW IAT)
    bool     accel_startup_font_skip    = true;  // Engine 31a: Skip empty AddFontResourceExW_Loop double-nested GDI font scans (0x1B6B460)
    bool     accel_startup_prefetch     = true;  // Engine 31b: Async background prefetcher warming PlugIn/CFPI/SQLite DBs at startup
    // v3.3.5 / v3.5.50 3D OpenGL Render & Readback Accelerators (Engines 32v2 - 33, 38)
    bool     accel_gl_state_shadow      = true;  // Engine 32v2 (Experimental, ON by default: per-frame scalar reset + GLEW .bss re-verify)
    bool     accel_gl_readpixels_flush  = true;  // Engine 32b (Experimental, ON by default: paired with Engine 32v2)
    bool     accel_gl_unpremul_avx2     = true;  // Engine 33: Bit-exact AVX2 + 64 KB LUT 3D readback RGBA->BGRA+A un-premultiply @ 0x1426B6C30
    bool     accel_3d_macro_tile        = false; // Engine 38: Opt-in 3D Macro-Tile GPU FBO batching (OFF by default: >256px FBO stride causes thin horizontal strips on 3D layers!)
    uint32_t macro_tile_3d_max_dim      = 2048;  // Max 3D macro-tile dimension in px (512..2048, multiple of 256)
    // v3.4.0 Sub-Second File Load, Copy/Paste/Undo, Scrubbing & Native CSP Dockable Features Panel (Engines 34 - 35)
    bool     accel_extchunk_cache       = true;  // Engine 34a: In-RAM ExternalChunk(ExternalID->Offset) index cache (0x143B4B060)
    bool     accel_area_resample        = true;  // Engine 34b: Fast bit-exact area-box resampler (0x1433E3970, eliminates 4x memcpy/px!)
    bool     accel_ancestor_flag_walk   = true;  // Engine 35a: Lock-free ancestor flag-0x16C parent walk (0x1422A2250)
    bool     accel_bounds_scan_avx2     = true;  // Engine 35b: AVX2 offscreen bounding-box scanner (0x1433C29D0, kills per-pixel memcmp!)
    bool     accel_uniform_tile_avx2    = true;  // Engine 35c: AVX2 uniform-tile empty check (0x1433D6CD0)
    bool     accel_ui_tree_visible      = true;  // Engine 35d: Lock-free UIWidget::IsTreeVisible (0x1419CFD90)
    bool     accel_alpha_only_to_rgb    = true;  // Engine 1v3: AVX2 src_fmt=0x1 -> dst_fmt=0x21 monochrome/alpha-only compositor (0x1433FFAC0)
    bool     accel_toolopt_coalesce     = true;  // Engine 36: Coalesce Tool Property UI rebuild storms during Copy/Paste/Undo (0x1411C8100 / 0x1411A92E0)
    uint32_t features_panel_dock        = 2;     // Live dockable features panel: 0=Float, 1=Dock Left, 2=Dock Right
    uint32_t features_panel_width       = 400;   // Panel width in pixels (360..640)
    bool     features_panel_open_on_start = false; // Auto-open live dockable features panel on CSP startup
    uint32_t features_panel_vk          = 'T';   // Ctrl+Alt+T toggles the live dockable Turbo Features Panel
    // v3.5.0+ Smooth Viewport Zoom & Rotate + Drag-Start Pivot Rotation (Features 6 - 7)
    bool     smooth_zoom_rotate         = true;  // Smooth exponential zoom & rotate on wheel, shortcuts, clicks & buttons
    uint32_t smooth_zoom_speed          = 11;    // Responsiveness (4=dreamy, 11=silky snappy, 45=instant)
    bool     rotate_from_drag_start     = true;  // Feature 7 (v3.5.3): Pivot canvas rotation (R+Drag) around the exact drag-start point
    // v3.5.1 Multi-Core Canvas Zoom/Pan & Fast Overlay Line Engines (Engines 39 - 42)
    bool     accel_clear_rect_mt        = true;  // Engine 39: Parallel disjoint-band PWOffscreen::ClearRect (0x1433CE280, 24.7% zoom/pan!)
    bool     accel_overlay_pixel_fast   = true;  // Engine 40: Fast tile-coherent overlay DrawPixel (0x141AE6B10, 20.6% zoom/pan!)
    bool     accel_composite_rect_mt    = true;  // Engine 41: Parallel disjoint-band PWOffscreen::CompositeRect (0x1433CEEF0, 16.6% zoom/pan!)
    bool     accel_fill_rect_mt         = true;  // Engine 42: Parallel disjoint-band PWOffscreen::FillRect (0x1433D5160, 5.5% zoom/pan!)
    // v3.5.2 Secondary Zoom/Pan & Overlay Engines (Engines 43 - 45)
    bool     accel_prop_bag_int_fast    = true;  // Engine 43: Cached-vtable PropertyBag::GetInt32 (0x1405E34A0, 7.3% zoom/pan!)
    bool     accel_copy_rect_mt         = true;  // Engine 44: Parallel disjoint-band PWOffscreen::CopyRectSimple (0x1433D07C0, 4.9% zoom/pan!)
    bool     accel_overlay_line_fast    = true;  // Engine 45: Inline tile-coherent overlay DrawLine (0x141AE4730, eliminates per-pixel call overhead!)
    // v3.5.3 Engine 17v5: 8-Core Direct Parallel ScreenBlitOffscreenToHDC Staging (0x141B443A0, 20.8% UI CPU!)
    bool     accel_screen_blit_mt       = true;  // Engine 17v5: Parallel 8-core AVX2 NT-stream direct offscreen-to-DIB blit staging

    bool     startup_title_tag        = true;  // Show [Turbo 3.2] in CSP custom title bar & OS window title
    bool     hotkey_beep              = true;  // Subtle 35ms tone on Ctrl+Alt+Home / Ctrl+Alt+End (confirms toggle even if title bar hidden!)
    bool     enable_hotkey_toggle     = true;  // Ctrl+Alt+Home toggles CSP-Turbo ON/OFF live inside CSP
    uint32_t toggle_vk                = 0;     // Legacy Gen-0 poller VK (0 = disabled; UI-thread turbo_toggle_hotkey handles Ctrl+Alt+Home!)
    uint32_t profile_vk               = VK_END;// Ctrl+Alt+End instantly saves the last 30s rolling flight-recorder capture
    bool     profile_hotspots         = false; // Set 1 in INI to immediately dump the last 30s flight-recorder capture
    bool     profile_ring_enabled     = false; // v3.7.33: Default OFF to avoid 100Hz UI-thread SuspendThread preemptions during drawing (enable live in INI or Ctrl+Alt+End!)
    bool     profile_auto_write       = false; // Auto-write csp_hotspot_live.log only when enabled in INI!
    uint32_t profile_duration_sec     = 30;    // Seconds of trailing history dumped by Ctrl+Alt+End (5..120; default 30s!)
    uint32_t profile_ring_interval_ms = 10;    // Sampling interval in ms for rolling flight recorder (4..50; default 10ms = 100Hz)
    uint32_t worker_threads           = 4;     // Multi-core strip threads for UI-thread PWBlockRender calls (lean thread/RAM footprint!)
    int32_t  mt_min_pixels            = 262144;// Minimum tile pixels (512x512); 256x256 runs inline (2.28 vs 1.93 Gpx/s live A/B!) while ParallelFor+E25 parallelizes across 8 cores!
    bool     enable_stats             = true;
    uint32_t stats_flush_interval_sec = 10;
    bool     verify_host_sha256       = true;
    // v3.5.6 Live Hot-Reload
    bool     auto_hot_reload          = true;  // Auto-reload newly built CSP-Turbo-Core.dll live without closing CSP
    // v3.5.28 Experimental Tab & Feature 8: Playback Mouse Scrubbing
    // (ABI-FROZEN END OF TurboConfig! NEVER append fields here because TurboFeaturesPanel
    // embeds TurboConfig cfg_{} by value before its std::vector members!
    // Put ALL v3.5.29+ settings in TurboConfigExt below, backed by PaddedTurboConfig::abi_pad.)
    bool     exp_panning_folder_cache     = false; // Reserved Gen-0 ABI slot (removed v3.7.4 pending rework)
    bool     exp_mark_rect_dirty_fast     = false; // Reserved Gen-0 ABI slot (removed v3.7.4 pending rework)
    bool     feature_playback_scrub       = true;  // Experimental Feature 8: Playback Mouse Scrubbing on canvas
    uint32_t playback_scrub_mode          = 0;     // 0=Current Layer, 1=All Layers, 2=All Timeline Frames
    uint32_t playback_scrub_kf_kind       = 1;     // 0=Cels+Keyframes, 1=Cels Only, 2=Keyframes Only
    uint32_t playback_scrub_trigger       = 1;     // 0=Left-Drag (Playback), 1=Alt+Left-Drag (Playback), 2=Alt+Left-Drag (Always)
    uint32_t playback_scrub_quick_switch  = 0;     // 0=Modifiers (Shift=All Layers, Ctrl=All Frames), 1=Off
    uint32_t playback_scrub_on_release    = 0;     // 0=Resume Playback, 1=Pause Here, 2=Snap Back
    uint32_t playback_scrub_edge          = 0;     // 0=Loop Wrap, 1=Clamp
    uint32_t playback_scrub_px_per_step   = 18;    // Horizontal drag pixels per cel/frame step (4..120)
    bool     playback_scrub_hud           = true;  // Compact HUD pill drawn on canvas while dragging
    bool     playback_scrub_mute_audio    = true;  // Pause playback advance while dragging
    bool     playback_scrub_invert        = false; // Invert horizontal drag direction
};

static constexpr size_t   kTurboConfigExtOffset = (sizeof(TurboConfig) + 7u) & ~static_cast<size_t>(7u);
static constexpr uint32_t kTurboConfigExtMagic  = 0x54434558u; // 'TCEX'

// v3.5.29+ Extended Settings stored inside PaddedTurboConfig::abi_pad right after TurboConfig.
// Append new fields ONLY at the end of TurboConfigExt (total must fit inside the +1024B pad).
struct TurboConfigExt {
    uint32_t magic                        = kTurboConfigExtMagic;
    uint32_t struct_size                  = sizeof(TurboConfigExt);
    // v3.5.30 Feature 9 (Experimental): Redo Recovery (Bidirectional Undo Tree)
    bool     feature_redo_recovery        = true;
    uint32_t redo_recovery_action         = 1;     // 0=Step1, 1=ApplyAll, 2=QueueOnly, 3=PickerPopup
    uint32_t redo_recovery_multi_mode     = 1;     // 0=Cycle, 1=PickerIf2+, 2=LatestOnly
    uint32_t redo_recovery_max_branches   = 64;    // Max archived branches per document (1..256)
    uint32_t redo_recovery_max_steps      = 500;   // Max steps per branch / undo reach back (10..5000)
    bool     redo_recovery_hud            = true;  // Brief canvas HUD pill on recovery
    bool     redo_recovery_panel          = true;  // Show archived branch status + Recover button in panel
    bool     redo_recovery_beep           = false; // Subtle audio cue on recovery
    wchar_t  redo_recovery_hotkey[40]     = L"Ctrl+Shift+Alt+Z";
    // v3.5.33 Experimental: Instant Brush Draw Mode (active-stroke fast path)
    bool     exp_brush_draw_turbo         = true;
    // v3.5.34 Feature 8b (Experimental): Mouse Left-Click Options During Playback
    uint32_t playback_lmb_action          = 1;     // 0=Off, 1=PauseKeep, 2=TogglePlayPause, 3=PauseStepNextCel, 4=JumpLoopStart
    bool     playback_lmb_drag_scrub      = false; // false=Key+Drag only, true=Plain Left-Drag scrubs past deadzone
    bool     playback_alt_click_resume    = false; // false=Draw normally once paused, true=Alt+Click toggles play/pause anytime
    uint32_t playback_click_deadzone_px   = 5;     // Click vs Drag threshold in px (3..24)
    uint32_t playback_rmb_action          = 0;     // 0=Off, 1=TogglePlayPause, 2=JumpLoopStart, 3=PauseStepPrevCel
    bool     playback_click_hud           = true;  // Show brief canvas HUD pill on playback click
    // v3.5.34 Feature 10 (Experimental): Temporary Timeline Loop Points
    bool     feature_temp_loop            = true;
    uint32_t temp_loop_btn_loc            = 0;     // Deprecated/removed: always 0 (Timeline Panel Header Bar); kept for Gen-0 ABI
    uint32_t temp_loop_init_mode          = 0;     // 0=RememberLast, 1=AlwaysCenterOnPlayhead
    uint32_t temp_loop_snap_mode          = 0;     // 0=Frames+ShiftCels, 1=Cels+ShiftFrames, 2=FramesOnly
    uint32_t temp_loop_scrub_mode         = 0;     // 0=WrapInsideLoop, 1=ClampInsideLoop, 2=PlaybackOnly
    uint32_t temp_loop_default_radius     = 12;    // Default half-width frames each side (6/12/24)
    bool     temp_loop_drag_band          = true;  // Allow dragging shaded loop bar to slide both In & Out together
    wchar_t  temp_loop_hotkey[40]         = L"Ctrl+Alt+L";
    // v3.5.34 Feature 8c (Experimental): Playback Scrubbing Modifier Key Selector
    uint32_t playback_scrub_modifier      = 0;     // 0=Alt, 1=Ctrl, 2=Shift, 3=Alt+Shift, 4=Ctrl+Alt, 5=Ctrl+Shift, 6=None
    // v3.5.35 Utility: Customizable Refresh Canvas & Turbo Toggle Hotkeys
    wchar_t  refresh_canvas_hotkey[40]    = L"Ctrl+Shift+Alt+R";
    wchar_t  turbo_toggle_hotkey[40]      = L"Ctrl+Alt+Home";
    // v3.5.43 / v3.5.48 Experimental: Decoupled 3D Layer Tile Cache (E51v4) + Byte-Identical .clip Save Speedup (E57)
    bool     exp_render3d_tile_cache      = true;
    bool     exp_fast_clip_save           = true;
    // Reserved Gen-0 ABI slot (Engine 62 folder paste removed v3.7.4 pending 5.2.1.0 rework)
    bool     exp_fast_folder_paste        = false;
    // v3.6.0 Feature 11 (Experimental): Expanded Auto-Actions Studio & Unified Auto-Tool Triggers
    bool     feature_expanded_actions     = true;
    bool     expanded_actions_toast       = true;
    // v3.7.0 Feature 12 (Experimental): Timeline Folder Ctrl/Alt Click (mirrors Layers Panel)
    bool     feature_timeline_folder_click = true;
    // v3.7.2 Experimental: 100% Standard RFC-1950 Fast Swap Zlib (10-25x faster undo/swap tile snapshots)
    bool     exp_swap_fast_zlib           = true;
    // v3.7.3 Wave B Experimental Engines (Brush AVX2 + Ink Cache, Mipmap AVX2, Timeline Strip, ICC TRC LUT)
    bool     exp_brush_engine_avx2        = true;
    bool     exp_mipmap_avx2              = true;
    bool     exp_timeline_ui_turbo        = true;
    bool     exp_color_math_avx2          = true;
    // v3.7.7 Experimental Engines (Timeline Cel Label Cache & Full-Scanline AVX2 Viewport Bilinear)
    bool     exp_timeline_cel_cache       = true;
    bool     exp_viewport_bilinear_scanline = true;
    // v3.7.31 Feature 13 (Experimental): Timeline <-> Layer Cel Selection Parity
    bool     exp_timeline_layer_sel_parity = true;
    // v3.7.34 Experimental: 120+ FPS Viewport Paint Pacer (Engine 69) & Full-Scanline AVX2 Area-Box Resampler (Engine 70)
    bool     exp_viewport_120fps_pacer     = true;
    bool     exp_viewport_areabox_scanline = true;
    // v3.7.36 Experimental: Full-Viewport Fast Single-Present Blit (Engine 71)
    bool     exp_viewport_fast_blit        = true;
    // v3.7.41 Experimental: DirectComposition + D3D11 Hardware Flip-Model Presenter (Engine 72)
    // Engine 72 (v3.7.41): DirectComposition + D3D11 Flip-Model Presenter.
    // Disabled by default (v3.7.64): live telemetry proved CreateSwapChainForComposition paces
    // Present1(0,0) to DWM VSync (4.98-6.45ms/blit + 2-frame swapchain queue delay), whereas
    // Engine 71 (GDI direct BitBlt) achieves 0.17ms brush / 1.44ms full-vp with 0-frame lag.
    bool     exp_viewport_d3d11_flip       = false;
    // v3.7.43 Experimental: PWCanvasGuideObjectView Structural Guide-Layer Filter Cache (Engine 73)
    bool     exp_guide_layer_cache         = true;
    // v3.7.62 Experimental (Brush & Input Turbo): Stale Wintab proximity auto-recovery threshold (ms)
    uint32_t exp_wt_prox_stale_ms          = 120u;
    // v3.7.65 Experimental (Smart Fill): Interactive Leak Dam, Let Through & Retro-Active Unfill
    bool     exp_smart_fill_retro_unfill   = true;
    // v3.8.0 Streamlined Settings Panel: bitmask of open folding sections (default: Smart Fill | Canvas&VP | Hotkeys | Panel)
    uint32_t panel_open_sections_mask      = 0x0C21u;
    // v3.8.1 Soft confirmation sound chimes for tools (Smart Fill leak actions, Temp Loop, Redo Recovery)
    bool     tool_sounds_enabled           = true;
    // v3.8.2 Redo Recovery Undo Tree: max child branches kept per branch point (1..64)
    uint32_t redo_recovery_max_children    = 16;
    // v3.8.3 Experimental (Tools): Quick Layer Selection Preview Popup when Layer palette is hidden
    bool     exp_layer_select_popup        = true;
    uint32_t layer_select_popup_pos        = 0u; // 0=TopCenter, 1=TopLeft, 2=TopRight, 3=BottomLeft, 4=NearCursor
    // v3.8.4 Experimental (Tools): Command Bar Groups (multiple named pinned item sets)
    bool     exp_command_bar_groups        = true;
    uint32_t cmdbar_group_pill_pos         = 0u; // 0=Left of Command Bar, 1=Right edge of Command Bar
    wchar_t  cmdbar_group_next_hotkey[40]  = L"Ctrl+Alt+G";
    wchar_t  cmdbar_group_menu_hotkey[40]  = L"";
    // v3.8.4 Experimental (Tools): Shift-drawn straight brush lines react to stylus pressure at each endpoint
    bool     exp_shift_line_pressure       = true;
    // v3.8.5 Experimental (Tools): Per-Tool Brush Size Lock icon beside Brush Size slider
    bool     exp_brush_size_lock           = true;
    wchar_t  brush_size_lock_hotkey[40]    = L"";
    // v3.8.5 Experimental (General): Side-by-Side Panel Docking with native vertical divider
    bool     exp_vertical_panel_dock       = true;
    uint32_t vertical_panel_dock_min_width = 120u; // 64..400 px @ 100% DPI
    // v3.8.5 Layer Preview Popup cursor side & fade speed
    uint32_t layer_select_popup_cursor_side = 0u; // 0=Right, 1=Left, 2=Above, 3=Below (used when pos=4 NearCursor)
    uint32_t layer_select_popup_fade_speed  = 2u; // 0=VeryFast (0.4s), 1=Fast (0.7s), 2=Normal (1.2s), 3=Slow (2.0s)
    // v3.8.5 Shift-Line Pressure min/max bounds (1..100%)
    uint32_t shift_line_min_pressure_pct    = 1u;   // 1..100 (default 1% = 0.01)
    uint32_t shift_line_max_pressure_pct    = 100u; // 1..100 (default 100% = 1.00)
    // v1.0.1 Smart Fill interactive leak detection max open-gap width (16..512 px, default 120 px)
    uint32_t smart_fill_max_gap_px          = 120u;
    // v1.0.1 Experimental (Performance): Bit-exact AVX2 PWOffscreen::BicubicResample (Engine 81)
    bool     exp_bicubic_resample_avx2      = true;
    // v1.0.1 Experimental (Performance): Persistent-VRAM D3D11 GPU Compute Offload for ResampleRect (Engine 81c)
    bool     exp_gpu_bicubic_resample       = true;
    int32_t  gpu_resample_vram_mb           = 512; // 64..2048 MB (512 MB = 2048 tiles = 15 full 4K layers)
    int32_t  gpu_resample_adapter_idx       = -1;  // -1 = auto primary hardware GPU, >=0 = explicit DXGI adapter index
    // v1.0.2 Experimental (Tools / Smart Fill): Ctrl+Shift Quick Unfill on Fill tool
    bool     exp_smart_fill_quick_unfill    = true;
    uint32_t smart_fill_unfill_mode         = 0u;  // 0=Transparent (default), 1=Secondary color
    // v1.0.2 (Tools / Smart Fill): Interactive gap-fill suggestion buttons/pins (1=ON default, 0=OFF)
    uint32_t smart_fill_gap_suggestions     = 1u;
    // v1.0.3 Experimental (Performance / Animation playback): Full GPU Playback Renderer (Engine 82)
    bool     exp_gpu_playback               = true;
    int32_t  gpu_playback_vram_mb           = 0;    // 0 = auto (clamp(dedicated/2, 1024..2048)), else 256..8192
    uint32_t gpu_playback_first_frame_ms    = 80u;  // 40..1000 ms cold Frame-0 upload deadline
    // v1.0.3 Experimental (Performance / Engine 82 Universal Renderer): per-feature kill switches.
    // Bit i = GP_LAYER_FEATURES IniBit i (gpu_playback/gp_lower.hpp); cleared bit forces that feature to Stock.
    uint32_t gpu_playback_feature_mask      = 0xFFFFFFFFu;
    uint32_t gpu_playback_mat_budget_ms     = 2u;   // 0..16 ms UI-thread materialize budget per frame (PR 1C+)
    uint32_t gpu_playback_lut_vram_mb       = 32u;  // 8..256 MB LutBank + proof LUT VRAM reserve (PR 2A+)
    // v1.0.3 Experimental (General / Layer palette): dim the eye icon of layers with no canvas data
    bool     exp_dim_empty_layer_eye        = true;
    // v1.0.4 Experimental (Tools / Shift-Line Pressure): hold a modifier to snap Point B to an angle step
    bool     shift_line_angle_snap          = true;
    uint32_t shift_line_snap_mod            = 0u;   // 0 = Ctrl, 1 = Alt
    uint32_t shift_line_snap_deg_x10        = 150u; // tenths of a degree, 10..900 (default 15.0 deg)
    // v1.0.4 Experimental (Performance / Animation playback): GPU Timeline renderer (Engine 83 PR 2, Strip rung).
    // Appended strictly at the tail of the Gen-0 headroom (TurboConfigExt is not in the ABI signature).
    bool     exp_gpu_timeline               = true;
    uint32_t gpu_timeline_vram_mb           = 64u;          // 16..128 MB (swapchain x2 + overscan Body + Ruler + Under + Compose)
    uint32_t gpu_timeline_settle_ms         = 120u;         // 40..1000 ms without scrub input before settling to CPU
    uint32_t gpu_timeline_kind_mask         = 0xFFFFFFFFu;  // bit per TLG_LANE_KINDS (PR 3 procedural rung)
    uint32_t gpu_timeline_parity_every      = 8u;           // ParityProbe every N settles (0 = off)
    uint32_t gpu_timeline_watchdog_ms       = 250u;         // 50..2000 ms settle watchdog (P0-4c)
    uint32_t gpu_timeline_idle_release_ms   = 45000u;       // 5000..600000 ms idle VRAM release
    // v1.0.4 Experimental (Tools / Animation and Timeline): Remember timeline scroll & zoom per file tab
    bool     exp_remember_timeline_view     = true;
    // v1.0.4 Experimental (Performance / Animation playback): render details pill beside CSP's playback FPS box
    // (render mode, frame time, LOD / tiles / Proof / VRAM). Appended strictly at the tail (not in the Gen-0 signature).
    bool     exp_fps_render_details         = true;
    uint32_t fps_details_refresh_ms         = 400u;         // 50..2000 ms display update cadence (keeps text readable)
    // v1.0.3 Experimental (Performance / Canvas and viewport): Wider double-tap to reset rotation while the
    // Rotate tool is active (R or Shift+Space). Appended strictly at the tail (not in the Gen-0 signature).
    uint8_t  exp_rotate_double_tap_reset    = 1;            // 1=ON (experimental default), 0=OFF
    int32_t  rotate_double_tap_radius_px    = 36;           // 8..120 canvas-view px between the two taps
    int32_t  rotate_double_tap_window_ms    = 400;          // 150..900 ms press-to-press
    // v1.0.3 Experimental (General / Docks): double-tap a docked panel's header bar to collapse or expand it.
    // Appended strictly at the tail (not in the Gen-0 signature).
    uint8_t  exp_double_tap_header_collapse = 1;
    // v1.0.4 (Performance / Engine 82): memo arena share of the PagePool headroom, percent (15..60, default 33 =
    // one third). Takes effect at the next engine init. Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  gpu_playback_memo_share_pct    = 33;
    // v1.0.4 Experimental (Performance / Animation playback): Engine 82 pose-keyed 3D cache in GPU memory.
    // Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  exp_gpu_playback_pose3d         = 1;    // 1=ON (experimental default), 0=OFF
    int32_t  gpu_playback_pose3d_vram_pct    = 50;   // 10..90: share of the GPU color pages 3D poses may use (half is their floor)
    int32_t  gpu_playback_pose3d_max_poses   = 2048; // 64..16384: pose directory cap
    int32_t  gpu_playback_pose3d_audit_every = 0;    // 0..100000: extra audit every N hit frames (0 = arm audit only)
    // v1.0.4 Experimental (Performance / Animation playback): Engine 82 canonical-space 3D cache (a 3D layer panned by
    // its folder is rendered once in film-plane space; each frame only the newly exposed strip) + pose hygiene.
    // Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  exp_gpu_playback_canon3d        = 1;     // 1=ON (experimental default), 0=OFF; needs exp_gpu_playback_pose3d
    int32_t  gpu_playback_canon3d_subpixel   = 1;     // 1: fractional frames shifted by the residual (Keys); 0: nearest pixel
    int32_t  gpu_playback_canon3d_snap       = 1;     // 1: phase-locked rendering when the self-test passes; 0: phase classes
    int32_t  gpu_playback_canon3d_phase_div  = 4;     // 1..8 classes per axis in phase-class mode
    int32_t  gpu_playback_canon3d_audit_every = 1;    // 0..1000 overlap audit every N strip commits (0 = sentinel only)
    int32_t  gpu_playback_canon3d_audit_lsb  = 2;     // 0..16 audit tolerance per channel
    int32_t  gpu_playback_idle_pressure_ms   = 20000; // 5000..60000 idle time before E82 VRAM is released under mild pressure
    // v1.0.4 Experimental (General / Hotkeys): a bare Alt tap (or an unbound Alt+letter) no longer puts CSP's window
    // into Windows' keyboard menu mode. Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  exp_disable_alt_menu            = 1;     // 1=ON (experimental default), 0=OFF (stock Alt menu activation)
    // v1.0.4 Experimental (Tools / Smart Fill): Shift+drag gap dam follows the drawn stroke (free-draw) instead of a
    // straight line. Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  smart_fill_freehand_dam         = 1;     // 1=ON (experimental default), 0=straight-line dams
    // v1.0.4 Experimental (General / Docks): target collapse state for Double-Tap Header Bar to Collapse Dock.
    // 0 = Fully collapsed thin bar (state 3, default), 1 = Semi-collapsed icon strip (state 2).
    // Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  double_tap_header_collapse_mode = 0;     // 0=full (state 3), 1=semi-collapsed (state 2)
    // v1.0.7 Experimental (Performance): master GPU / CPU drawing switch (gpu_health.hpp). 0 keeps every per-engine
    // choice above but lets none of them draw. Appended strictly at the tail (not in the Gen-0 signature).
    int32_t  gpu_rendering                   = 1;     // 1=GPU (default), 0=CPU only
    int32_t  gpu_auto_fallback               = 1;     // 1=switch this session to the CPU after repeated GPU failures
    int32_t  gpu_fallback_faults             = 3;     // 1..16 failures inside the window below
    int32_t  gpu_fallback_window_min         = 10;    // 1..240 minutes
    int32_t  gpu_playback_complete_frames    = 1;     // 1=never show a GPU frame with missing or old tiles, 0=show and sharpen later
};
static_assert(offsetof(TurboConfigExt, gpu_playback_memo_share_pct) == 840u,
              "gpu_playback_memo_share_pct must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, exp_gpu_playback_pose3d) == 844u,
              "exp_gpu_playback_pose3d must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, gpu_playback_pose3d_vram_pct) == 848u, "gpu_playback_pose3d_vram_pct offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_pose3d_max_poses) == 852u, "gpu_playback_pose3d_max_poses offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_pose3d_audit_every) == 856u, "gpu_playback_pose3d_audit_every offset unexpected");
static_assert(offsetof(TurboConfigExt, exp_gpu_playback_canon3d) == 860u, "exp_gpu_playback_canon3d must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, gpu_playback_canon3d_subpixel) == 864u, "gpu_playback_canon3d_subpixel offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_canon3d_snap) == 868u, "gpu_playback_canon3d_snap offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_canon3d_phase_div) == 872u, "gpu_playback_canon3d_phase_div offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_canon3d_audit_every) == 876u, "gpu_playback_canon3d_audit_every offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_canon3d_audit_lsb) == 880u, "gpu_playback_canon3d_audit_lsb offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_idle_pressure_ms) == 884u, "gpu_playback_idle_pressure_ms offset unexpected");
static_assert(offsetof(TurboConfigExt, exp_disable_alt_menu) == 888u, "exp_disable_alt_menu must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, smart_fill_freehand_dam) == 892u, "smart_fill_freehand_dam must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, double_tap_header_collapse_mode) == 896u, "double_tap_header_collapse_mode must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, gpu_rendering) == 900u, "gpu_rendering must be appended at the TurboConfigExt tail");
static_assert(offsetof(TurboConfigExt, gpu_auto_fallback) == 904u, "gpu_auto_fallback offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_fallback_faults) == 908u, "gpu_fallback_faults offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_fallback_window_min) == 912u, "gpu_fallback_window_min offset unexpected");
static_assert(offsetof(TurboConfigExt, gpu_playback_complete_frames) == 916u, "gpu_playback_complete_frames offset unexpected");
static_assert(sizeof(TurboConfigExt) == 920u, "TurboConfigExt size unexpected");
static_assert(kTurboConfigExtOffset + sizeof(TurboConfigExt) <= sizeof(TurboConfig) + 1024u,
              "TurboConfigExt exceeds PaddedTurboConfig +1KB ABI pad");

inline TurboConfigExt* turbo_config_ext_ptr(TurboConfig* padded_cfg) noexcept {
    if (!padded_cfg) return nullptr;
    return reinterpret_cast<TurboConfigExt*>(
        reinterpret_cast<uint8_t*>(padded_cfg) + kTurboConfigExtOffset);
}
inline const TurboConfigExt* turbo_config_ext_cptr(const TurboConfig* padded_cfg) noexcept {
    if (!padded_cfg) return nullptr;
    return reinterpret_cast<const TurboConfigExt*>(
        reinterpret_cast<const uint8_t*>(padded_cfg) + kTurboConfigExtOffset);
}

struct TurboStats {
    std::atomic<bool>     live_enabled{true};
    std::atomic<uint64_t> toggle_count{0};
    std::atomic<uint64_t> last_profile_samples{0};

    std::atomic<uint64_t> total_calls{0};
    std::atomic<uint64_t> mode_calls[40]{};
    std::atomic<uint64_t> mode_pixels[40]{};
    std::atomic<uint64_t> mode_qpc_ticks[40]{};
    std::atomic<uint64_t> accel_normal_calls{0};
    std::atomic<uint64_t> accel_layer_color_calls{0};
    std::atomic<uint64_t> accel_grayscale_calls{0};
    std::atomic<uint64_t> accel_copy_calls{0};
    std::atomic<uint64_t> accel_zoomout_calls{0};
    std::atomic<uint64_t> accel_alpha_only_calls{0};
    std::atomic<uint64_t> accel_multiply_calls{0};
    std::atomic<uint64_t> accel_template_calls{0};
    std::atomic<uint64_t> mt_dispatches{0};
    std::atomic<uint64_t> fallback_calls{0};
    std::atomic<uint64_t> bypass_stock_calls{0};

    // Fallback reason diagnostics
    std::atomic<uint64_t> fb_dst_fmt_or_mode{0};
    std::atomic<uint64_t> fb_not_rgb{0};
    std::atomic<uint64_t> fb_color_or_tone{0};
    std::atomic<uint64_t> fb_bpp_mismatch{0};
    std::atomic<uint64_t> fb_unaligned8{0};
    std::atomic<uint64_t> fb_mode_or_flags{0};

    // Swap LZ4 telemetry
    std::atomic<uint64_t> swap_lz4_compress_calls{0};
    std::atomic<uint64_t> swap_lz4_compress_fallbacks{0};
    std::atomic<uint64_t> swap_lz4_raw_bytes{0};
    std::atomic<uint64_t> swap_lz4_comp_bytes{0};
    std::atomic<uint64_t> swap_lz4_decompress_calls{0};
    std::atomic<uint64_t> swap_zlib_decompress_passthrough{0};

    // Timeline playback telemetry
    std::atomic<uint64_t> playback_starts{0};
    std::atomic<uint64_t> playback_stops{0};
    std::atomic<int64_t>  playback_active_timers{0};

    // UI Direct2D persistent bitmap cache telemetry
    std::atomic<uint64_t> ui_d2d_cache_hits{0};
    std::atomic<uint64_t> ui_d2d_cache_misses{0};
    std::atomic<uint64_t> ui_d2d_uploaded_bytes{0};
    std::atomic<uint64_t> ui_d2d_saved_bytes{0};

    // SQLite Turbo telemetry
    std::atomic<uint64_t> sqlite_dbs_tuned{0};
    std::atomic<uint64_t> sqlite_tool_sync_normal{0};
    std::atomic<uint64_t> sqlite_tool_wal_set{0};
    std::atomic<uint64_t> sqlite_clip_chunk_excl{0};
    std::atomic<uint64_t> sqlite_ro_clip_excl{0};

    // v2.2 + v2.3 + v2.4 Measured-Hotspot Engines telemetry
    std::atomic<uint64_t> dyn_cast_fast_loops{0};
    std::atomic<uint64_t> dyn_cast_items_scanned{0};
    std::atomic<uint64_t> bilinear_4px_calls{0};
    std::atomic<uint64_t> gdi_text_cache_hits{0};
    std::atomic<uint64_t> gdi_text_cache_misses{0};
    std::atomic<uint64_t> gdi_text_uncacheable{0};
    std::atomic<uint64_t> gdi_text_last_uncacheable_wh{0};
    std::atomic<uint64_t> gdi_measure_hits{0};
    std::atomic<uint64_t> gdi_measure_misses{0};
    std::atomic<uint64_t> show_window_skipped{0};
    std::atomic<uint64_t> show_window_called{0};
    std::atomic<uint64_t> win_from_pt_hits{0};
    std::atomic<uint64_t> win_from_pt_misses{0};
    std::atomic<uint64_t> descendant_fast_calls{0};
    std::atomic<uint64_t> descendant_nodes_visited{0};
    std::atomic<uint64_t> parallel_for_calls{0};
    std::atomic<uint64_t> parallel_for_items{0};
    std::atomic<uint64_t> parallel_for_nested_inline{0};

    // Engine 15: Content-Keyed Composite Tile Cache telemetry
    std::atomic<uint64_t> comp_cache_hits{0};
    std::atomic<uint64_t> comp_cache_misses{0};
    std::atomic<uint64_t> comp_cache_uncacheable{0};
    std::atomic<uint64_t> comp_cache_evictions{0};
    std::atomic<uint64_t> comp_cache_entries{0};
    std::atomic<uint64_t> comp_cache_bytes{0};
    std::atomic<uint64_t> comp_cache_key_drift{0};
    std::atomic<uint32_t> comp_cache_unc_mask{0};
    std::atomic<uint32_t> comp_cache_drift_mask{0};
    std::atomic<uint64_t> comp_cache_unc_cb20_rva{0};

    // Engine 12b: Redundant SetClassLongPtrW(GCLP_HCURSOR) Syscall Guard telemetry
    std::atomic<uint64_t> cursor_class_skipped{0};
    std::atomic<uint64_t> cursor_class_called{0};

    // v2.5 Instant Animation Preview & Tool-Switch Engines telemetry
    std::atomic<uint64_t> line_alpha_zero_calls{0};
    std::atomic<uint64_t> line_alpha_zero_pixels{0};
    std::atomic<uint64_t> screen_blit_batches{0};
    std::atomic<uint64_t> screen_blit_tiles_batched{0};
    std::atomic<uint64_t> screen_blit_bitblts{0};
    std::atomic<uint64_t> screen_blit_vsync_flushes{0};
    std::atomic<uint64_t> screen_blit_vsync_skipped_safe{0};
    std::atomic<uint64_t> bilinear4_helper_calls{0};
    std::atomic<uint64_t> sqlite_winaccess_hits{0};
    std::atomic<uint64_t> sqlite_winaccess_misses{0};

    // v2.6 Copy/Paste & Undo Freeze Elimination telemetry
    std::atomic<uint64_t> invalidate_skipped{0};
    std::atomic<uint64_t> invalidate_called{0};
    std::atomic<uint64_t> tooltip_add_suppressed{0};
    std::atomic<uint64_t> tooltip_add_allowed{0};

    // v2.7 Deep Freeze Killer telemetry
    std::atomic<uint64_t> pref_slate_hits{0};
    std::atomic<uint64_t> pref_slate_misses{0};
    std::atomic<uint64_t> schema_cache_hits{0};
    std::atomic<uint64_t> schema_cache_misses{0};
    std::atomic<uint64_t> find_layer_item_calls{0};
    std::atomic<uint64_t> find_layer_item_scanned{0};
    std::atomic<uint64_t> descendant_parent_walks{0};

    // v3.0 Custom Hyper-Efficient Renderer telemetry
    std::atomic<uint64_t> spinlock_fast_spins{0};
    std::atomic<uint64_t> spinlock_yield_fallbacks{0};
    std::atomic<uint64_t> direct_render_tiles{0};
    std::atomic<uint64_t> direct_render_pixels{0};
    std::atomic<uint64_t> direct_render_fallbacks{0};
    std::atomic<uint32_t> direct_reject_mask{0};
    std::atomic<uint64_t> viewport_nearest_calls{0};
    std::atomic<uint64_t> viewport_nearest_pixels{0};
    std::atomic<uint64_t> viewport_nearest_fallbacks{0};
    std::atomic<uint32_t> viewport_nearest_reject_mask{0};
    std::atomic<uint64_t> tile_write_invalidations{0};
    std::atomic<uint64_t> slab_pool_hits{0};
    std::atomic<uint64_t> slab_large_hits{0};
    std::atomic<uint64_t> slab_pool_misses{0};
    std::atomic<uint64_t> slab_pool_recycled{0};
    std::atomic<uint64_t> slab_pool_bytes{0};

    // v3.1 + v3.2 Custom CSP Features telemetry
    std::atomic<uint64_t> auto_tool_switches{0};
    std::atomic<uint64_t> auto_tool_rule_matches{0};
    std::atomic<uint64_t> auto_tool_learned_layers{0};
    std::atomic<uint64_t> auto_tool_learned_types{0};
    std::atomic<uint64_t> auto_tool_retries{0};
    std::atomic<uint64_t> auto_tool_posts{0};
    std::atomic<uint64_t> auto_tool_execs{0};
    std::atomic<uint64_t> auto_tool_drop_busy{0};
    std::atomic<uint64_t> auto_tool_drop_same{0};
    std::atomic<uint64_t> auto_tool_drop_notm{0};
    std::atomic<uint64_t> auto_tool_drop_resolve{0};
    std::atomic<uint64_t> auto_tool_drop_empty{0};
    std::atomic<uint64_t> auto_tool_drop_expired{0};
    std::atomic<uint64_t> auto_tool_drop_rc0{0};
    std::atomic<uint64_t> auto_tool_drop_seh{0};
    char                  auto_tool_last_layer_utf8[192]{};
    char                  auto_tool_last_tool_utf8[128]{};
    std::atomic<uint64_t> smart_fill_calls{0};
    std::atomic<uint64_t> smart_fill_tiles{0};
    std::atomic<uint64_t> smart_fill_fallbacks{0};
    std::atomic<uint32_t> smart_fill_last_seed{0};   // packed R|(G<<8)|(B<<16)|(A<<24)
    std::atomic<uint32_t> smart_fill_last_mode{0};   // packed solve_mode(8)|(out_mode<<8)|(is_multi<<16)|(gap<<24)
    std::atomic<uint64_t> turbo_prefs_opens{0};

    // v3.3 Running File History telemetry
    std::atomic<uint64_t> history_checkpoints{0};
    std::atomic<uint64_t> history_commits{0};
    std::atomic<uint64_t> history_tiles_journaled{0};
    std::atomic<uint64_t> history_tiles_deduped{0};
    std::atomic<uint64_t> history_bytes_written{0};
    std::atomic<uint64_t> history_disk_bytes{0};
    std::atomic<uint64_t> history_atomic_guards{0};
    std::atomic<uint64_t> history_autorec_suppressed{0};
    std::atomic<uint64_t> history_recoveries{0};

    // v3.2 Faster Startup & .clip File Load telemetry
    std::atomic<uint64_t> fast_inflate_calls{0};
    std::atomic<uint64_t> fast_inflate_bytes{0};
    std::atomic<uint64_t> fast_inflate_fallbacks{0};
    std::atomic<uint64_t> avx2_adler32_calls{0};
    std::atomic<uint64_t> avx2_adler32_bytes{0};
    std::atomic<uint64_t> seq_file_opens{0};
    std::atomic<uint64_t> startup_font_skips{0};
    std::atomic<uint64_t> startup_prefetch_files{0};
    std::atomic<uint64_t> startup_prefetch_bytes{0};

    // v3.3.5+ 3D OpenGL State Shadowing & Readback Un-Premultiply telemetry (E32 & E33)
    std::atomic<uint64_t> gl_is_texture_hits{0};
    std::atomic<uint64_t> gl_is_program_hits{0};
    std::atomic<uint64_t> gl_is_fbo_hits{0};
    std::atomic<uint64_t> gl_get_int_hits{0};
    std::atomic<uint64_t> gl_pixelstore_skips{0};
    std::atomic<uint64_t> gl_finish_downgraded{0};
    std::atomic<uint64_t> gl_query_misses{0};
    std::atomic<uint64_t> gl_wgl_make_current_calls{0};
    std::atomic<uint64_t> gl_wgl_make_current_skips{0};
    std::atomic<uint64_t> gl_readpixels_calls{0};
    std::atomic<uint64_t> gl_readpixels_qpc_ticks{0};
    std::atomic<uint64_t> gl_unpremul_calls{0};
    std::atomic<uint64_t> gl_unpremul_pixels{0};

    // v3.3.8 + v3.4.0 File-Load, Copy/Paste/Undo & Scrubbing telemetry (Engines 34 - 35)
    std::atomic<uint64_t> extchunk_tables_loaded{0};
    std::atomic<uint64_t> extchunk_rows_indexed{0};
    std::atomic<uint64_t> extchunk_cache_hits{0};
    std::atomic<uint64_t> extchunk_cache_neg_hits{0};
    std::atomic<uint64_t> area_resample_calls{0};
    std::atomic<uint64_t> area_resample_pixels{0};
    std::atomic<uint64_t> ancestor_flag_walks{0};
    std::atomic<uint64_t> bounds_scans_avx2{0};
    std::atomic<uint64_t> uniform_tile_checks{0};
    std::atomic<uint64_t> ui_widget_vis_walks{0};
    std::atomic<uint64_t> accel_alpha_only_rgb_calls{0};
    std::atomic<uint32_t> not_rgb_flag_mask{0}; // bit0=mask, bit1=use_lc, bit2=tone, bit3=no_sa, bit4=no_da, bit5=bmode!=0, bit6=dst_mod>1
    // v3.4.1 Engine 36 (ToolProperty UI rebuild coalescer) & Engine 15v8 timeline tracking telemetry
    std::atomic<uint64_t> toolopt_rebuild_immediate{0};
    std::atomic<uint64_t> toolopt_rebuild_coalesced{0};
    std::atomic<uint64_t> toolopt_rebuild_flushed{0};
    std::atomic<uint64_t> timeline_frame_sets{0};
    std::atomic<uint64_t> timeline_emit_frames{0};
    std::atomic<uint64_t> comp_cache_frame_mode_hits{0};
    // v3.4.2 + v3.4.3 Engine 34c (BilinearResample u8), Engine 37 (SqlSchemaPairHashCache), Engine 38 (3D Macro-Tile) telemetry
    std::atomic<uint64_t> bilinear_resample_calls{0};
    std::atomic<uint64_t> bilinear_resample_pixels{0};
    std::atomic<uint64_t> bilinear_resample_fallbacks{0};
    std::atomic<uint32_t> bilinear_fallback_mask{0};
    std::atomic<uint64_t> sql_schema_pair_hits{0};
    std::atomic<uint64_t> sql_schema_pair_misses{0};
    std::atomic<uint64_t> macro3d_renders{0};
    std::atomic<uint64_t> macro3d_stock_tiles{0};
    std::atomic<uint64_t> macro3d_batched_passes{0};
    std::atomic<uint64_t> macro3d_skipped_valid{0};
    std::atomic<uint64_t> auto_profile_flushes{0};
    // v3.5.0+ Smooth Viewport + Drag-Start Pivot Rotation + UI/Canvas FPS Engine telemetry
    std::atomic<uint64_t> smooth_zoom_events{0};
    std::atomic<uint64_t> smooth_zoom_drag_events{0};
    std::atomic<uint64_t> smooth_zoom_paint_defers{0};
    std::atomic<uint64_t> smooth_rotate_events{0};
    std::atomic<uint64_t> smooth_viewport_frames{0};
    std::atomic<uint64_t> smooth_zoom_skip_lbtn{0};
    std::atomic<uint64_t> smooth_zoom_skip_small{0};
    std::atomic<uint64_t> smooth_zoom_skip_new{0};
    std::atomic<uint64_t> rotate_drag_anchor_calls{0};
    std::atomic<uint64_t> screen_blit_direct_skips{0};
    std::atomic<uint64_t> screen_blit_mt_batches{0};
    std::atomic<uint64_t> screen_blit_clip_saved_px{0};
    std::atomic<uint64_t> screen_blit_clip_empty_skips{0};
    std::atomic<uint64_t> panel_clip_skips{0};
    // v3.5.1 Multi-Core Canvas Zoom/Pan & Overlay Engines (Engines 39 - 42) telemetry
    std::atomic<uint64_t> clear_rect_mt_calls{0};
    std::atomic<uint64_t> clear_rect_mt_bands{0};
    std::atomic<uint64_t> clear_rect_nt_tiles{0};
    std::atomic<uint64_t> composite_rect_mt_calls{0};
    std::atomic<uint64_t> composite_rect_mt_bands{0};
    std::atomic<uint64_t> fill_rect_mt_calls{0};
    std::atomic<uint64_t> fill_rect_mt_bands{0};
    std::atomic<uint64_t> overlay_pixel_fast_hits{0};
    std::atomic<uint64_t> overlay_pixel_tile_switches{0};
    std::atomic<uint64_t> overlay_pixel_clipped{0};
    // v3.5.2 - v3.5.4 Engines 43 - 46 telemetry
    std::atomic<uint64_t> prop_bag_int_fast_hits{0};
    std::atomic<uint64_t> prop_bag_int_misses{0};
    std::atomic<uint64_t> copy_rect_mt_calls{0};
    std::atomic<uint64_t> copy_rect_mt_bands{0};
    std::atomic<uint64_t> overlay_line_fast_calls{0};
    std::atomic<uint64_t> overlay_int_line_calls{0};
    std::atomic<uint64_t> viewport_nearest_oob_tiles{0};
    char                  sqlite_last_untuned_db[160]{};

    // Diagnostics: first not_rgb fallback signature + last detected main window info
    std::atomic<uint64_t> sample_not_rgb_sig{0}; // packed: src_fmt(16)|dst_fmt(16)|src_bpp(8)|dst_bpp(8)|bmode(8)|dst_mode(8)
    std::atomic<uint64_t> main_hwnd_seen{0};
    char                  main_title_utf8[256]{};
    // v3.5.6 Live Hot-Reload telemetry (appended at end for ABI stability!)
    std::atomic<uint32_t> hot_reload_gen{0};
    std::atomic<uint64_t> hot_reload_count{0};
    // v3.5.7 Engine 47 (ViewportAreaBox4Px @ 0x143425180) telemetry (appended at end!)
    std::atomic<uint64_t> viewport_area_box_4px_calls{0};
    // v3.5.8 Engine 48 (AVX2 FillTileSubRect/FillTileFull @ 0x14341B6E0/BFB0) telemetry (appended at end!)
    std::atomic<uint64_t> tile_fill_avx2_calls{0};
    // v3.5.9 Engine 49 (TileSlabBlock::LockSlot @ 0x143458940) & Engine 50 (ViewportBilinear1Px @ 0x143423AA0) telemetry (appended at end!)
    std::atomic<uint64_t> tile_slab_nt_zeros{0};
    std::atomic<uint64_t> viewport_bilinear_1px_calls{0};
    // v3.5.11 Engine 51 (3D Layer Offscreen Render Tile Cache @ 0x1425D6020) telemetry (appended at end!)
    std::atomic<uint64_t> render3d_cache_hits{0};
    std::atomic<uint64_t> render3d_cache_misses{0};
    std::atomic<uint64_t> render3d_cache_entries{0};
    std::atomic<uint64_t> render3d_cache_bytes{0};
    // v3.5.12 Window Drag Lag Elimination (E52-E54) & <1s Cold Playback Pre-Render (E51v2/E15v9) telemetry (appended at end!)
    std::atomic<uint64_t> drag_events_coalesced{0};
    std::atomic<uint64_t> mon_dpi_cache_hits{0};
    std::atomic<uint64_t> mon_dpi_cache_misses{0};
    std::atomic<uint64_t> move_win_fast_swp{0};
    std::atomic<uint64_t> move_win_noop_skips{0};
    std::atomic<uint64_t> render3d_static_hits{0};
    std::atomic<uint64_t> comp_cache_held_hits{0};
    // v3.5.13 Engine 15v10 (Per-Tile Sparse Cel & Empty-Folder Skipping) telemetry (appended at end!)
    std::atomic<uint64_t> comp_cache_sparse_skips{0};
};

// v1.0.3 Bug Reports & Logs: the process-lifetime recorder block pointer lives in the FIRST 8 bytes of the
// PaddedTurboStats headroom (right after TurboStats), exactly like TurboConfigExt lives in PaddedTurboConfig::abi_pad.
// sizeof(TurboStats) stays 3584, so the hot-reload ABI signature (_CSPTURBO_GEN0_ABI_SIZES, which includes
// sizeof(TurboStats)) is unchanged and every running Gen 0 keeps accepting hot reloads. A Gen 0 built before this
// slot existed has the headroom zeroed, so the slot reads as null and the first generation that needs it allocates.
inline constexpr size_t kTurboStatsBugReportSlotOffset = sizeof(TurboStats);
static_assert(sizeof(TurboStats) == 3584u, "Gen-0 ABI: TurboStats size must not change (hot-reload signature)");
static_assert(kTurboStatsBugReportSlotOffset % alignof(std::atomic<uint64_t>) == 0, "bug report slot must be 8-byte aligned");
inline std::atomic<uint64_t>* turbo_stats_bug_report_slot(TurboStats* padded_stats, size_t stats_cap_bytes) noexcept {
    if (!padded_stats || stats_cap_bytes < kTurboStatsBugReportSlotOffset + sizeof(std::atomic<uint64_t>)) return nullptr;
    return reinterpret_cast<std::atomic<uint64_t>*>(reinterpret_cast<uint8_t*>(padded_stats) + kTurboStatsBugReportSlotOffset);
}

inline constexpr size_t kTurboStatsCrashShieldSlotOffset =
    kTurboStatsBugReportSlotOffset + sizeof(std::atomic<uint64_t>);
static_assert(kTurboStatsCrashShieldSlotOffset % alignof(std::atomic<uint64_t>) == 0,
              "crash shield slot must be 8-byte aligned");
inline std::atomic<uint64_t>* turbo_stats_crash_shield_slot(TurboStats* padded_stats, size_t stats_cap_bytes) noexcept {
    if (!padded_stats || stats_cap_bytes < kTurboStatsCrashShieldSlotOffset + sizeof(std::atomic<uint64_t>)) return nullptr;
    return reinterpret_cast<std::atomic<uint64_t>*>(reinterpret_cast<uint8_t*>(padded_stats) + kTurboStatsCrashShieldSlotOffset);
}

// save_config_to_ini() writes string values as UTF-8 into a BOM-less file, but GetPrivateProfileStringW decodes such a
// file through the ANSI code page: a non-ASCII value (e.g. a history folder under a Japanese user name) comes back as
// mojibake. Re-reads the raw [csp_turbo] line and, when its bytes are valid UTF-8 containing non-ASCII, re-decodes it.
inline void ini_redecode_utf8_value(const wchar_t* ini_path, const char* key, wchar_t* io, size_t cap) {
    if (!ini_path || !ini_path[0] || !key || !io || cap == 0) return;
    HANDLE h = CreateFileW(ini_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string raw;
    LARGE_INTEGER fsz{};
    if (GetFileSizeEx(h, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 2 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(fsz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr)) got = 0;
        raw.resize(got);
    }
    CloseHandle(h);
    if (raw.size() >= 3 && static_cast<uint8_t>(raw[0]) == 0xEF && static_cast<uint8_t>(raw[1]) == 0xBB &&
        static_cast<uint8_t>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
    bool in_section = false;
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        size_t b = pos, e = nl;
        pos = nl + 1;
        while (b < e && (raw[b] == ' ' || raw[b] == '\t')) ++b;
        while (e > b && (raw[e - 1] == '\r' || raw[e - 1] == ' ' || raw[e - 1] == '\t')) --e;
        if (b >= e) continue;
        if (raw[b] == '[') {
            const size_t rb = raw.find(']', b + 1);
            const std::string sec = (rb != std::string::npos && rb < e) ? raw.substr(b + 1, rb - b - 1) : std::string();
            in_section = (_stricmp(sec.c_str(), "csp_turbo") == 0);
            continue;
        }
        if (!in_section || raw[b] == ';') continue;
        const size_t eq = raw.find('=', b);
        if (eq == std::string::npos || eq >= e) continue;
        size_t ke = eq;
        while (ke > b && (raw[ke - 1] == ' ' || raw[ke - 1] == '\t')) --ke;
        if (_stricmp(raw.substr(b, ke - b).c_str(), key) != 0) continue;
        size_t vb = eq + 1;
        while (vb < e && (raw[vb] == ' ' || raw[vb] == '\t')) ++vb;
        if (e - vb >= 2 && ((raw[vb] == '"' && raw[e - 1] == '"') || (raw[vb] == '\'' && raw[e - 1] == '\''))) { ++vb; --e; }
        bool high = false;
        for (size_t i = vb; i < e; ++i) high = high || (static_cast<uint8_t>(raw[i]) >= 0x80u);
        if (!high) return;   // pure ASCII: the profile API already decoded it exactly
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data() + vb, static_cast<int>(e - vb), nullptr, 0);
        if (n <= 0 || static_cast<size_t>(n) >= cap) return;   // not UTF-8 (a hand-edited ANSI file): keep the ANSI decode
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, raw.data() + vb, static_cast<int>(e - vb), io, n);
        io[n] = L'\0';
        return;   // first occurrence wins, like GetPrivateProfileStringW
    }
}

// A single NUL byte in a small BOM-less ini (a crash / power-loss tail, a stray editor write) can make the profile
// API's text-encoding sniffing decide the file is UTF-16: EVERY key then silently reads as its default, and the next
// save would overwrite the user's real values with those defaults. Strip NUL bytes (atomic tmp + replace) before
// reading so the user's settings are honoured.
inline void ini_strip_nul_bytes(const wchar_t* ini_path) {
    if (!ini_path || !ini_path[0]) return;
    HANDLE h = CreateFileW(ini_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string raw;
    LARGE_INTEGER fsz{};
    if (GetFileSizeEx(h, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 2 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(fsz.QuadPart));
        DWORD got = 0;
        if (!ReadFile(h, raw.data(), static_cast<DWORD>(raw.size()), &got, nullptr)) got = 0;
        raw.resize(got);
    }
    CloseHandle(h);
    if (raw.size() >= 2 && ((static_cast<uint8_t>(raw[0]) == 0xFF && static_cast<uint8_t>(raw[1]) == 0xFE) ||
                            (static_cast<uint8_t>(raw[0]) == 0xFE && static_cast<uint8_t>(raw[1]) == 0xFF))) {
        return;   // a real UTF-16 ini: NUL bytes are part of its encoding
    }
    if (raw.find('\0') == std::string::npos) return;
    raw.erase(std::remove(raw.begin(), raw.end(), '\0'), raw.end());
    wchar_t tmp_path[MAX_PATH]{};
    std::swprintf(tmp_path, MAX_PATH, L"%s.tmp", ini_path);
    HANDLE hw = CreateFileW(tmp_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hw == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const BOOL ok = WriteFile(hw, raw.data(), static_cast<DWORD>(raw.size()), &written, nullptr) &&
                    written == static_cast<DWORD>(raw.size());
    CloseHandle(hw);
    if (!ok || !MoveFileExW(tmp_path, ini_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) DeleteFileW(tmp_path);
}

inline TurboConfig load_config(const wchar_t* ini_path) {
    ini_strip_nul_bytes(ini_path);
    TurboConfig cfg;
    cfg.enabled                  = GetPrivateProfileIntW(L"csp_turbo", L"enabled", 1, ini_path) != 0;
    cfg.accel_normal             = GetPrivateProfileIntW(L"csp_turbo", L"accel_normal", 1, ini_path) != 0;
    cfg.accel_layer_color        = GetPrivateProfileIntW(L"csp_turbo", L"accel_layer_color", 1, ini_path) != 0;
    cfg.accel_grayscale          = GetPrivateProfileIntW(L"csp_turbo", L"accel_grayscale", 1, ini_path) != 0;
    cfg.accel_copy_mode30        = GetPrivateProfileIntW(L"csp_turbo", L"accel_copy_mode30", 1, ini_path) != 0;
    cfg.accel_zoomout            = GetPrivateProfileIntW(L"csp_turbo", L"accel_zoomout", 1, ini_path) != 0;
    cfg.accel_alpha_only         = GetPrivateProfileIntW(L"csp_turbo", L"accel_alpha_only", 1, ini_path) != 0;
    cfg.accel_multiply           = GetPrivateProfileIntW(L"csp_turbo", L"accel_multiply", 1, ini_path) != 0;
    cfg.accel_template_modes     = GetPrivateProfileIntW(L"csp_turbo", L"accel_template_modes", 1, ini_path) != 0;
    cfg.accel_swap_lz4           = false; // Removed v3.7.4: superseded by RFC-1950 exp_swap_fast_zlib
    cfg.accel_timeline_timer     = GetPrivateProfileIntW(L"csp_turbo", L"accel_timeline_timer", 1, ini_path) != 0;
    cfg.playback_timer_ms        = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"playback_timer_ms", 1, ini_path)
    );
    if (cfg.playback_timer_ms < 1)  cfg.playback_timer_ms = 1;
    if (cfg.playback_timer_ms > 10) cfg.playback_timer_ms = 10;
    cfg.accel_ui_d2d_cache       = GetPrivateProfileIntW(L"csp_turbo", L"accel_ui_d2d_cache", 1, ini_path) != 0;
    cfg.accel_sqlite_turbo       = GetPrivateProfileIntW(L"csp_turbo", L"accel_sqlite_turbo", 1, ini_path) != 0;
    cfg.sqlite_cache_kb          = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"sqlite_cache_kb", 65536, ini_path)
    );
    cfg.sqlite_mmap_mb           = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"sqlite_mmap_mb", 512, ini_path)
    );
    cfg.sqlite_tool_sync_normal  = GetPrivateProfileIntW(L"csp_turbo", L"sqlite_tool_sync_normal", 1, ini_path) != 0;
    cfg.sqlite_tool_wal          = GetPrivateProfileIntW(L"csp_turbo", L"sqlite_tool_wal", 1, ini_path) != 0;
    cfg.sqlite_clip_exclusive    = GetPrivateProfileIntW(L"csp_turbo", L"sqlite_clip_exclusive", 1, ini_path) != 0;
    cfg.accel_dyncast_cache      = GetPrivateProfileIntW(L"csp_turbo", L"accel_dyncast_cache", 1, ini_path) != 0;
    cfg.accel_viewport_bilinear  = GetPrivateProfileIntW(L"csp_turbo", L"accel_viewport_bilinear", 1, ini_path) != 0;
    cfg.accel_gdi_text_cache     = GetPrivateProfileIntW(L"csp_turbo", L"accel_gdi_text_cache", 1, ini_path) != 0;
    cfg.accel_gdi_measure_cache  = GetPrivateProfileIntW(L"csp_turbo", L"accel_gdi_measure_cache", 1, ini_path) != 0;
    cfg.accel_win32_ui_guards    = GetPrivateProfileIntW(L"csp_turbo", L"accel_win32_ui_guards", 1, ini_path) != 0;
    cfg.accel_descendant_dfs     = GetPrivateProfileIntW(L"csp_turbo", L"accel_descendant_dfs", 1, ini_path) != 0;
    cfg.accel_parallel_for       = GetPrivateProfileIntW(L"csp_turbo", L"accel_parallel_for", 1, ini_path) != 0;
    cfg.parallel_for_threads     = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"parallel_for_threads", 8, ini_path)
    );
    if (cfg.parallel_for_threads < 1)  cfg.parallel_for_threads = 1;
    if (cfg.parallel_for_threads > 12) cfg.parallel_for_threads = 12;
    cfg.accel_composite_cache    = GetPrivateProfileIntW(L"csp_turbo", L"accel_composite_cache", 1, ini_path) != 0;
    cfg.composite_cache_mb       = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"composite_cache_mb", 2048, ini_path)
    );
    if (cfg.composite_cache_mb < 64)   cfg.composite_cache_mb = 64;
    if (cfg.composite_cache_mb > 4096) cfg.composite_cache_mb = 4096;
    cfg.composite_cache_lz4      = GetPrivateProfileIntW(L"csp_turbo", L"composite_cache_lz4", 1, ini_path) != 0;
    cfg.composite_cache_3d_scrub = GetPrivateProfileIntW(L"csp_turbo", L"composite_cache_3d_scrub", 1, ini_path) != 0;
    cfg.accel_line_alpha_zero    = GetPrivateProfileIntW(L"csp_turbo", L"accel_line_alpha_zero", 1, ini_path) != 0;
    cfg.accel_screen_blit_batch  = GetPrivateProfileIntW(L"csp_turbo", L"accel_screen_blit_batch", 1, ini_path) != 0;
    cfg.playback_vsync           = GetPrivateProfileIntW(L"csp_turbo", L"playback_vsync", 1, ini_path) != 0;
    cfg.playback_vsync_min_px    = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"playback_vsync_min_px", 400000, ini_path)
    );
    if (cfg.playback_vsync_min_px < 4096) cfg.playback_vsync_min_px = 4096;
    cfg.playback_vsync_coalesce_ms = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"playback_vsync_coalesce_ms", 14, ini_path)
    );
    if (cfg.playback_vsync_coalesce_ms > 32) cfg.playback_vsync_coalesce_ms = 32;
    cfg.playback_vsync_guard_ms  = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"playback_vsync_guard_ms", 1, ini_path)
    );
    if (cfg.playback_vsync_guard_ms > 16) cfg.playback_vsync_guard_ms = 16;
    cfg.accel_bilinear4_helper   = GetPrivateProfileIntW(L"csp_turbo", L"accel_bilinear4_helper", 1, ini_path) != 0;
    cfg.accel_sqlite_winaccess   = GetPrivateProfileIntW(L"csp_turbo", L"accel_sqlite_winaccess", 1, ini_path) != 0;
    cfg.sqlite_winaccess_ttl_ms  = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"sqlite_winaccess_ttl_ms", 500, ini_path)
    );
    if (cfg.sqlite_winaccess_ttl_ms < 50)   cfg.sqlite_winaccess_ttl_ms = 50;
    if (cfg.sqlite_winaccess_ttl_ms > 5000) cfg.sqlite_winaccess_ttl_ms = 5000;
    cfg.accel_invalidate_coalesce = GetPrivateProfileIntW(L"csp_turbo", L"accel_invalidate_coalesce", 1, ini_path) != 0;
    cfg.invalidate_burst_thresh   = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"invalidate_burst_thresh", 4, ini_path)
    );
    if (cfg.invalidate_burst_thresh < 2)  cfg.invalidate_burst_thresh = 2;
    if (cfg.invalidate_burst_thresh > 32) cfg.invalidate_burst_thresh = 32;
    cfg.invalidate_window_ms      = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"invalidate_window_ms", 8, ini_path)
    );
    if (cfg.invalidate_window_ms < 1)  cfg.invalidate_window_ms = 1;
    if (cfg.invalidate_window_ms > 32) cfg.invalidate_window_ms = 32;
    cfg.accel_tooltip_storm_guard = GetPrivateProfileIntW(L"csp_turbo", L"accel_tooltip_storm_guard", 1, ini_path) != 0;
    cfg.tooltip_max_per_window    = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"tooltip_max_per_window", 64, ini_path)
    );
    cfg.tooltip_burst_limit_100ms = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"tooltip_burst_limit_100ms", 32, ini_path)
    );
    cfg.accel_pref_cache          = GetPrivateProfileIntW(L"csp_turbo", L"accel_pref_cache", 1, ini_path) != 0;
    cfg.pref_cache_ttl_ms         = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"pref_cache_ttl_ms", 1000, ini_path)
    );
    if (cfg.pref_cache_ttl_ms < 50)    cfg.pref_cache_ttl_ms = 50;
    if (cfg.pref_cache_ttl_ms > 10000) cfg.pref_cache_ttl_ms = 10000;
    cfg.accel_schema_cache        = GetPrivateProfileIntW(L"csp_turbo", L"accel_schema_cache", 1, ini_path) != 0;
    cfg.accel_symbol_id           = GetPrivateProfileIntW(L"csp_turbo", L"accel_symbol_id", 1, ini_path) != 0;
    cfg.accel_find_layer_item     = GetPrivateProfileIntW(L"csp_turbo", L"accel_find_layer_item", 1, ini_path) != 0;
    cfg.accel_spinlock_ttas       = GetPrivateProfileIntW(L"csp_turbo", L"accel_spinlock_ttas", 1, ini_path) != 0;
    cfg.spinlock_pause_spins      = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"spinlock_pause_spins", 256, ini_path)
    );
    if (cfg.spinlock_pause_spins < 16)   cfg.spinlock_pause_spins = 16;
    if (cfg.spinlock_pause_spins > 4096) cfg.spinlock_pause_spins = 4096;
    cfg.accel_direct_renderer     = GetPrivateProfileIntW(L"csp_turbo", L"accel_direct_renderer", 1, ini_path) != 0;
    cfg.accel_viewport_nearest    = GetPrivateProfileIntW(L"csp_turbo", L"accel_viewport_nearest", 1, ini_path) != 0;
    cfg.accel_tile_slab_pool      = GetPrivateProfileIntW(L"csp_turbo", L"accel_tile_slab_pool", 1, ini_path) != 0;
    cfg.tile_slab_pool_mb         = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"tile_slab_pool_mb", 384, ini_path)
    );
    if (cfg.tile_slab_pool_mb < 32)   cfg.tile_slab_pool_mb = 32;
    if (cfg.tile_slab_pool_mb > 2048) cfg.tile_slab_pool_mb = 2048;
    cfg.feature_turbo_prefs_ui    = GetPrivateProfileIntW(L"csp_turbo", L"feature_turbo_prefs_ui", 0, ini_path) != 0;
    cfg.feature_auto_tool_switch  = GetPrivateProfileIntW(L"csp_turbo", L"feature_auto_tool_switch", 1, ini_path) != 0;
    cfg.auto_tool_switch_mode     = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"auto_tool_switch_mode", 2, ini_path)
    );
    if (cfg.auto_tool_switch_mode > 3) cfg.auto_tool_switch_mode = 2;
    cfg.feature_smart_fill        = GetPrivateProfileIntW(L"csp_turbo", L"feature_smart_fill", 1, ini_path) != 0;
    cfg.smart_fill_mode           = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_mode", 0, ini_path)
    );
    if (cfg.smart_fill_mode > 3) cfg.smart_fill_mode = 0;
    cfg.smart_fill_gap             = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_gap", 0, ini_path)
    );
    if (cfg.smart_fill_gap > 20) cfg.smart_fill_gap = 20;
    cfg.smart_fill_use_csp_sliders = GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_use_csp_sliders", 0, ini_path) != 0;
    cfg.feature_file_history       = GetPrivateProfileIntW(L"csp_turbo", L"feature_file_history", 1, ini_path) != 0;
    cfg.history_debounce_ms        = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"history_debounce_ms", 1000, ini_path)
    );
    if (cfg.history_debounce_ms < 250)   cfg.history_debounce_ms = 250;
    if (cfg.history_debounce_ms > 10000) cfg.history_debounce_ms = 10000;
    cfg.history_checkpoint_idle_sec = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"history_checkpoint_idle_sec", 30, ini_path)
    );
    if (cfg.history_checkpoint_idle_sec > 600) cfg.history_checkpoint_idle_sec = 600;
    cfg.history_budget_mb = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"history_budget_mb", 2048, ini_path)
    );
    if (cfg.history_budget_mb < 256)   cfg.history_budget_mb = 256;
    if (cfg.history_budget_mb > 65536) cfg.history_budget_mb = 65536;
    cfg.history_retention_days = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"history_retention_days", 14, ini_path)
    );
    if (cfg.history_retention_days > 365) cfg.history_retention_days = 365;
    cfg.history_atomic_save                = GetPrivateProfileIntW(L"csp_turbo", L"history_atomic_save", 1, ini_path) != 0;
    cfg.history_crash_prompt               = GetPrivateProfileIntW(L"csp_turbo", L"history_crash_prompt", 1, ini_path) != 0;
    cfg.history_replace_stock_autorecovery = GetPrivateProfileIntW(L"csp_turbo", L"history_replace_stock_autorecovery", 1, ini_path) != 0;
    GetPrivateProfileStringW(L"csp_turbo", L"history_dir", L"", cfg.history_dir, 260, ini_path);
    ini_redecode_utf8_value(ini_path, "history_dir", cfg.history_dir, 260);
    if (cfg.history_dir[0] == L'\0') {
        wcsncpy_s(cfg.history_dir, paths::history_dir(), _TRUNCATE);
    }
    cfg.accel_fast_inflate         = GetPrivateProfileIntW(L"csp_turbo", L"accel_fast_inflate", 1, ini_path) != 0;
    cfg.accel_avx2_adler32         = GetPrivateProfileIntW(L"csp_turbo", L"accel_avx2_adler32", 1, ini_path) != 0;
    cfg.accel_seq_file_io          = GetPrivateProfileIntW(L"csp_turbo", L"accel_seq_file_io", 1, ini_path) != 0;
    cfg.accel_startup_font_skip    = GetPrivateProfileIntW(L"csp_turbo", L"accel_startup_font_skip", 1, ini_path) != 0;
    cfg.accel_startup_prefetch     = GetPrivateProfileIntW(L"csp_turbo", L"accel_startup_prefetch", 1, ini_path) != 0;
    cfg.accel_gl_state_shadow      = GetPrivateProfileIntW(L"csp_turbo", L"accel_gl_state_shadow", 1, ini_path) != 0;
    cfg.accel_gl_readpixels_flush  = GetPrivateProfileIntW(L"csp_turbo", L"accel_gl_readpixels_flush", 1, ini_path) != 0;
    cfg.accel_gl_unpremul_avx2     = GetPrivateProfileIntW(L"csp_turbo", L"accel_gl_unpremul_avx2", 1, ini_path) != 0;
    cfg.accel_3d_macro_tile        = GetPrivateProfileIntW(L"csp_turbo", L"accel_3d_macro_tile", 0, ini_path) != 0;
    cfg.macro_tile_3d_max_dim      = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"macro_tile_3d_max_dim", 2048, ini_path)
    );
    if (cfg.macro_tile_3d_max_dim < 512)  cfg.macro_tile_3d_max_dim = 512;
    if (cfg.macro_tile_3d_max_dim > 8192) cfg.macro_tile_3d_max_dim = 8192;
    cfg.macro_tile_3d_max_dim = (cfg.macro_tile_3d_max_dim / 256u) * 256u;
    cfg.accel_extchunk_cache       = GetPrivateProfileIntW(L"csp_turbo", L"accel_extchunk_cache", 1, ini_path) != 0;
    cfg.accel_area_resample        = GetPrivateProfileIntW(L"csp_turbo", L"accel_area_resample", 1, ini_path) != 0;
    cfg.accel_ancestor_flag_walk   = GetPrivateProfileIntW(L"csp_turbo", L"accel_ancestor_flag_walk", 1, ini_path) != 0;
    cfg.accel_bounds_scan_avx2     = GetPrivateProfileIntW(L"csp_turbo", L"accel_bounds_scan_avx2", 1, ini_path) != 0;
    cfg.accel_uniform_tile_avx2    = GetPrivateProfileIntW(L"csp_turbo", L"accel_uniform_tile_avx2", 1, ini_path) != 0;
    cfg.accel_ui_tree_visible      = GetPrivateProfileIntW(L"csp_turbo", L"accel_ui_tree_visible", 1, ini_path) != 0;
    cfg.accel_alpha_only_to_rgb    = GetPrivateProfileIntW(L"csp_turbo", L"accel_alpha_only_to_rgb", 1, ini_path) != 0;
    cfg.accel_toolopt_coalesce     = GetPrivateProfileIntW(L"csp_turbo", L"accel_toolopt_coalesce", 1, ini_path) != 0;
    cfg.features_panel_dock        = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"features_panel_dock", 2, ini_path)
    );
    if (cfg.features_panel_dock > 2) cfg.features_panel_dock = 2;
    cfg.features_panel_width       = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"features_panel_width", 400, ini_path)
    );
    if (cfg.features_panel_width < 360) cfg.features_panel_width = 360;
    if (cfg.features_panel_width > 640) cfg.features_panel_width = 640;
    cfg.features_panel_open_on_start = GetPrivateProfileIntW(L"csp_turbo", L"features_panel_open_on_start", 0, ini_path) != 0;
    cfg.features_panel_vk            = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"features_panel_vk", 'T', ini_path)
    );
    cfg.smooth_zoom_rotate           = GetPrivateProfileIntW(L"csp_turbo", L"smooth_zoom_rotate", 1, ini_path) != 0;
    cfg.smooth_zoom_speed            = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"smooth_zoom_speed", 11, ini_path)
    );
    if (cfg.smooth_zoom_speed < 4)  cfg.smooth_zoom_speed = 4;
    if (cfg.smooth_zoom_speed > 45) cfg.smooth_zoom_speed = 45;
    cfg.rotate_from_drag_start       = GetPrivateProfileIntW(L"csp_turbo", L"rotate_from_drag_start", 1, ini_path) != 0;
    cfg.accel_clear_rect_mt          = GetPrivateProfileIntW(L"csp_turbo", L"accel_clear_rect_mt", 1, ini_path) != 0;
    cfg.accel_overlay_pixel_fast     = GetPrivateProfileIntW(L"csp_turbo", L"accel_overlay_pixel_fast", 1, ini_path) != 0;
    cfg.accel_composite_rect_mt      = GetPrivateProfileIntW(L"csp_turbo", L"accel_composite_rect_mt", 1, ini_path) != 0;
    cfg.accel_fill_rect_mt           = GetPrivateProfileIntW(L"csp_turbo", L"accel_fill_rect_mt", 1, ini_path) != 0;
    cfg.accel_prop_bag_int_fast      = GetPrivateProfileIntW(L"csp_turbo", L"accel_prop_bag_int_fast", 1, ini_path) != 0;
    cfg.accel_copy_rect_mt           = GetPrivateProfileIntW(L"csp_turbo", L"accel_copy_rect_mt", 1, ini_path) != 0;
    cfg.accel_overlay_line_fast      = GetPrivateProfileIntW(L"csp_turbo", L"accel_overlay_line_fast", 1, ini_path) != 0;
    cfg.accel_screen_blit_mt         = GetPrivateProfileIntW(L"csp_turbo", L"accel_screen_blit_mt", 1, ini_path) != 0;
    cfg.startup_title_tag        = GetPrivateProfileIntW(L"csp_turbo", L"startup_title_tag", 1, ini_path) != 0;
    cfg.hotkey_beep              = GetPrivateProfileIntW(L"csp_turbo", L"hotkey_beep", 1, ini_path) != 0;
    cfg.enable_hotkey_toggle     = GetPrivateProfileIntW(L"csp_turbo", L"enable_hotkey_toggle", 1, ini_path) != 0;
    // Legacy Gen-0 background poller VK is permanently disarmed (0) because UI-thread
    // turbo_toggle_hotkey (default Ctrl+Alt+Home) owns live toggling without double-toggle races!
    cfg.toggle_vk                = 0;
    cfg.profile_vk               = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"profile_vk", VK_END, ini_path)
    );
    cfg.profile_hotspots         = GetPrivateProfileIntW(L"csp_turbo", L"profile_hotspots", 0, ini_path) != 0;
    cfg.profile_ring_enabled     = GetPrivateProfileIntW(L"csp_turbo", L"profile_ring_enabled", 0, ini_path) != 0;
    cfg.profile_auto_write       = GetPrivateProfileIntW(L"csp_turbo", L"profile_auto_write", 0, ini_path) != 0;
    cfg.profile_duration_sec     = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"profile_duration_sec", 30, ini_path)
    );
    if (cfg.profile_duration_sec < 5)   cfg.profile_duration_sec = 5;
    if (cfg.profile_duration_sec > 120) cfg.profile_duration_sec = 120;
    cfg.profile_ring_interval_ms = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"profile_ring_interval_ms", 10, ini_path)
    );
    if (cfg.profile_ring_interval_ms < 4)  cfg.profile_ring_interval_ms = 4;
    if (cfg.profile_ring_interval_ms > 50) cfg.profile_ring_interval_ms = 50;
    cfg.worker_threads           = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"worker_threads", 4, ini_path)
    );
    cfg.mt_min_pixels            = static_cast<int32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"mt_min_pixels", 262144, ini_path)
    );
#ifdef CSP_TURBO_SINGLE_DLL
    cfg.enable_stats             = GetPrivateProfileIntW(L"csp_turbo", L"enable_stats", 0, ini_path) != 0;
#else
    cfg.enable_stats             = GetPrivateProfileIntW(L"csp_turbo", L"enable_stats", 1, ini_path) != 0;
#endif
    cfg.stats_flush_interval_sec = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"stats_flush_interval_sec", 10, ini_path)
    );
    cfg.verify_host_sha256       = GetPrivateProfileIntW(L"csp_turbo", L"verify_host_sha256", 1, ini_path) != 0;
#ifdef CSP_TURBO_SINGLE_DLL
    cfg.auto_hot_reload          = false;
#else
    cfg.auto_hot_reload          = GetPrivateProfileIntW(L"csp_turbo", L"auto_hot_reload", 1, ini_path) != 0;
#endif
    cfg.exp_panning_folder_cache = false; // Removed v3.7.4 pending rework
    cfg.exp_mark_rect_dirty_fast = false; // Removed v3.7.4 pending rework
    cfg.feature_playback_scrub   = GetPrivateProfileIntW(L"csp_turbo", L"feature_playback_scrub", 1, ini_path) != 0;
    cfg.playback_scrub_mode      = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_mode", 0, ini_path));
    if (cfg.playback_scrub_mode > 2) cfg.playback_scrub_mode = 0;
    cfg.playback_scrub_kf_kind   = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_kf_kind", 1, ini_path));
    if (cfg.playback_scrub_kf_kind > 2) cfg.playback_scrub_kf_kind = 1;
    cfg.playback_scrub_trigger   = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_trigger", 1, ini_path));
    if (cfg.playback_scrub_trigger > 2) cfg.playback_scrub_trigger = 1;
    cfg.playback_scrub_quick_switch = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_quick_switch", 0, ini_path));
    if (cfg.playback_scrub_quick_switch > 1) cfg.playback_scrub_quick_switch = 0;
    cfg.playback_scrub_on_release = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_on_release", 0, ini_path));
    if (cfg.playback_scrub_on_release > 2) cfg.playback_scrub_on_release = 0;
    cfg.playback_scrub_edge      = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_edge", 0, ini_path));
    if (cfg.playback_scrub_edge > 1) cfg.playback_scrub_edge = 0;
    cfg.playback_scrub_px_per_step = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_px_per_step", 18, ini_path));
    if (cfg.playback_scrub_px_per_step < 4)   cfg.playback_scrub_px_per_step = 4;
    if (cfg.playback_scrub_px_per_step > 120) cfg.playback_scrub_px_per_step = 120;
    cfg.playback_scrub_hud        = GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_hud", 1, ini_path) != 0;
    cfg.playback_scrub_mute_audio = GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_mute_audio", 1, ini_path) != 0;
    cfg.playback_scrub_invert     = GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_invert", 0, ini_path) != 0;
    return cfg;
}

inline TurboConfigExt load_config_ext(const wchar_t* ini_path) {
    TurboConfigExt ext{};
    ext.magic       = kTurboConfigExtMagic;
    ext.struct_size = sizeof(TurboConfigExt);
    if (!ini_path || !ini_path[0]) return ext;
    ini_strip_nul_bytes(ini_path);

    ext.feature_redo_recovery      = GetPrivateProfileIntW(L"csp_turbo", L"feature_redo_recovery", 1, ini_path) != 0;
    ext.redo_recovery_action       = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_action", 1, ini_path));
    if (ext.redo_recovery_action > 3) ext.redo_recovery_action = 1;
    ext.redo_recovery_multi_mode   = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_multi_mode", 1, ini_path));
    if (ext.redo_recovery_multi_mode > 2) ext.redo_recovery_multi_mode = 1;
    ext.redo_recovery_max_branches = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_max_branches", 64, ini_path));
    if (ext.redo_recovery_max_branches < 1)   ext.redo_recovery_max_branches = 1;
    if (ext.redo_recovery_max_branches > 256) ext.redo_recovery_max_branches = 256;
    ext.redo_recovery_max_steps    = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_max_steps", 500, ini_path));
    if (ext.redo_recovery_max_steps < 10)   ext.redo_recovery_max_steps = 10;
    if (ext.redo_recovery_max_steps > 5000) ext.redo_recovery_max_steps = 5000;
    ext.redo_recovery_hud          = GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_hud", 1, ini_path) != 0;
    ext.redo_recovery_panel        = GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_panel", 1, ini_path) != 0;
    ext.redo_recovery_beep         = GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_beep", 0, ini_path) != 0;

    wchar_t hk_buf[40]{};
    GetPrivateProfileStringW(L"csp_turbo", L"redo_recovery_hotkey", L"Ctrl+Shift+Alt+Z", hk_buf, 40, ini_path);
    if (hk_buf[0]) {
        wcsncpy_s(ext.redo_recovery_hotkey, hk_buf, _TRUNCATE);
    }
    ext.exp_brush_draw_turbo       = GetPrivateProfileIntW(L"csp_turbo", L"exp_brush_draw_turbo", 1, ini_path) != 0;

    // v3.5.34 Feature 8b: Playback Click Options
    ext.playback_lmb_action        = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_lmb_action", 1, ini_path));
    if (ext.playback_lmb_action > 4) ext.playback_lmb_action = 1;
    ext.playback_lmb_drag_scrub    = GetPrivateProfileIntW(L"csp_turbo", L"playback_lmb_drag_scrub", 0, ini_path) != 0;
    ext.playback_alt_click_resume  = GetPrivateProfileIntW(L"csp_turbo", L"playback_alt_click_resume", 0, ini_path) != 0;
    ext.playback_click_deadzone_px = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_click_deadzone_px", 5, ini_path));
    if (ext.playback_click_deadzone_px < 3)  ext.playback_click_deadzone_px = 3;
    if (ext.playback_click_deadzone_px > 24) ext.playback_click_deadzone_px = 24;
    ext.playback_rmb_action        = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_rmb_action", 0, ini_path));
    if (ext.playback_rmb_action > 3) ext.playback_rmb_action = 0;
    ext.playback_click_hud         = GetPrivateProfileIntW(L"csp_turbo", L"playback_click_hud", 1, ini_path) != 0;

    // v3.5.34 Feature 10: Temporary Timeline Loop Points
    ext.feature_temp_loop          = GetPrivateProfileIntW(L"csp_turbo", L"feature_temp_loop", 1, ini_path) != 0;
    // temp_loop_btn_loc retired (the "pill over header" placement was removed): old INI values are ignored.
    ext.temp_loop_btn_loc          = 0;
    ext.temp_loop_init_mode        = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"temp_loop_init_mode", 0, ini_path));
    if (ext.temp_loop_init_mode > 1) ext.temp_loop_init_mode = 0;
    ext.temp_loop_snap_mode        = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"temp_loop_snap_mode", 0, ini_path));
    if (ext.temp_loop_snap_mode > 2) ext.temp_loop_snap_mode = 0;
    ext.temp_loop_scrub_mode       = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"temp_loop_scrub_mode", 0, ini_path));
    if (ext.temp_loop_scrub_mode > 2) ext.temp_loop_scrub_mode = 0;
    ext.temp_loop_default_radius   = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"temp_loop_default_radius", 12, ini_path));
    if (ext.temp_loop_default_radius < 2)   ext.temp_loop_default_radius = 2;
    if (ext.temp_loop_default_radius > 240) ext.temp_loop_default_radius = 240;
    ext.temp_loop_drag_band        = GetPrivateProfileIntW(L"csp_turbo", L"temp_loop_drag_band", 1, ini_path) != 0;

    wchar_t tl_hk_buf[40]{};
    GetPrivateProfileStringW(L"csp_turbo", L"temp_loop_hotkey", L"Ctrl+Alt+L", tl_hk_buf, 40, ini_path);
    wcsncpy_s(ext.temp_loop_hotkey, tl_hk_buf, _TRUNCATE);
    ext.playback_scrub_modifier    = static_cast<uint32_t>(GetPrivateProfileIntW(L"csp_turbo", L"playback_scrub_modifier", 0, ini_path));
    if (ext.playback_scrub_modifier > 6) ext.playback_scrub_modifier = 0;

    wchar_t ref_hk_buf[40]{};
    GetPrivateProfileStringW(L"csp_turbo", L"refresh_canvas_hotkey", L"Ctrl+Shift+Alt+R", ref_hk_buf, 40, ini_path);
    wcsncpy_s(ext.refresh_canvas_hotkey, ref_hk_buf, _TRUNCATE);

    wchar_t tog_hk_buf[40]{};
    GetPrivateProfileStringW(L"csp_turbo", L"turbo_toggle_hotkey", L"Ctrl+Alt+Home", tog_hk_buf, 40, ini_path);
    wcsncpy_s(ext.turbo_toggle_hotkey, tog_hk_buf, _TRUNCATE);

    ext.exp_render3d_tile_cache    = GetPrivateProfileIntW(L"csp_turbo", L"exp_render3d_tile_cache", 1, ini_path) != 0;
    ext.exp_fast_clip_save         = GetPrivateProfileIntW(L"csp_turbo", L"exp_fast_clip_save", 1, ini_path) != 0;
    ext.exp_fast_folder_paste      = false; // Removed v3.7.4 pending 5.2.1.0 rework
    ext.feature_expanded_actions      = GetPrivateProfileIntW(L"csp_turbo", L"feature_expanded_actions", 1, ini_path) != 0;
    ext.expanded_actions_toast        = GetPrivateProfileIntW(L"csp_turbo", L"expanded_actions_toast", 1, ini_path) != 0;
    ext.feature_timeline_folder_click = GetPrivateProfileIntW(L"csp_turbo", L"feature_timeline_folder_click", 1, ini_path) != 0;
    ext.exp_swap_fast_zlib            = GetPrivateProfileIntW(L"csp_turbo", L"exp_swap_fast_zlib", 1, ini_path) != 0;
    ext.exp_brush_engine_avx2         = GetPrivateProfileIntW(L"csp_turbo", L"exp_brush_engine_avx2", 1, ini_path) != 0;
    ext.exp_mipmap_avx2               = GetPrivateProfileIntW(L"csp_turbo", L"exp_mipmap_avx2", 1, ini_path) != 0;
    ext.exp_timeline_ui_turbo         = GetPrivateProfileIntW(L"csp_turbo", L"exp_timeline_ui_turbo", 1, ini_path) != 0;
    ext.exp_color_math_avx2           = GetPrivateProfileIntW(L"csp_turbo", L"exp_color_math_avx2", 1, ini_path) != 0;
    ext.exp_timeline_cel_cache        = GetPrivateProfileIntW(L"csp_turbo", L"exp_timeline_cel_cache", 1, ini_path) != 0;
    ext.exp_viewport_bilinear_scanline = GetPrivateProfileIntW(L"csp_turbo", L"exp_viewport_bilinear_scanline", 1, ini_path) != 0;
    ext.exp_timeline_layer_sel_parity  = GetPrivateProfileIntW(L"csp_turbo", L"exp_timeline_layer_sel_parity", 1, ini_path) != 0;
    ext.exp_viewport_120fps_pacer      = GetPrivateProfileIntW(L"csp_turbo", L"exp_viewport_120fps_pacer", 1, ini_path) != 0;
    ext.exp_viewport_areabox_scanline  = GetPrivateProfileIntW(L"csp_turbo", L"exp_viewport_areabox_scanline", 1, ini_path) != 0;
    ext.exp_viewport_fast_blit         = GetPrivateProfileIntW(L"csp_turbo", L"exp_viewport_fast_blit", 1, ini_path) != 0;
    ext.exp_viewport_d3d11_flip        = GetPrivateProfileIntW(L"csp_turbo", L"exp_viewport_d3d11_flip", 0, ini_path) != 0;
    ext.exp_guide_layer_cache          = GetPrivateProfileIntW(L"csp_turbo", L"exp_guide_layer_cache", 1, ini_path) != 0;
    ext.exp_wt_prox_stale_ms           = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"exp_wt_prox_stale_ms", 120, ini_path), 40, 5000));
    ext.exp_smart_fill_retro_unfill    = GetPrivateProfileIntW(L"csp_turbo", L"exp_smart_fill_retro_unfill", 1, ini_path) != 0;
    ext.panel_open_sections_mask       = static_cast<uint32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"panel_open_sections_mask", 0x0C21, ini_path));
    ext.tool_sounds_enabled            = GetPrivateProfileIntW(L"csp_turbo", L"tool_sounds_enabled", 1, ini_path) != 0;
    ext.redo_recovery_max_children     = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"redo_recovery_max_children", 16, ini_path), 1, 64));
    ext.exp_layer_select_popup         = GetPrivateProfileIntW(L"csp_turbo", L"exp_layer_select_popup", 1, ini_path) != 0;
    ext.layer_select_popup_pos         = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"layer_select_popup_pos", 0, ini_path), 0, 4));
    ext.layer_select_popup_cursor_side = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"layer_select_popup_cursor_side", 0, ini_path), 0, 3));
    ext.layer_select_popup_fade_speed  = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"layer_select_popup_fade_speed", 2, ini_path), 0, 3));
    ext.exp_command_bar_groups         = GetPrivateProfileIntW(L"csp_turbo", L"exp_command_bar_groups", 1, ini_path) != 0;
    ext.cmdbar_group_pill_pos          = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"cmdbar_group_pill_pos", 0, ini_path), 0, 1));
    {
        wchar_t cbg_next_buf[40]{};
        GetPrivateProfileStringW(L"csp_turbo", L"cmdbar_group_next_hotkey", L"Ctrl+Alt+G", cbg_next_buf, 40, ini_path);
        wcsncpy_s(ext.cmdbar_group_next_hotkey, cbg_next_buf, _TRUNCATE);
        wchar_t cbg_menu_buf[40]{};
        GetPrivateProfileStringW(L"csp_turbo", L"cmdbar_group_menu_hotkey", L"", cbg_menu_buf, 40, ini_path);
        wcsncpy_s(ext.cmdbar_group_menu_hotkey, cbg_menu_buf, _TRUNCATE);
    }
    ext.exp_shift_line_pressure        = GetPrivateProfileIntW(L"csp_turbo", L"exp_shift_line_pressure", 1, ini_path) != 0;
    ext.shift_line_min_pressure_pct    = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"shift_line_min_pressure_pct", 1, ini_path), 1, 100));
    ext.shift_line_max_pressure_pct    = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"shift_line_max_pressure_pct", 100, ini_path), 1, 100));
    if (ext.shift_line_min_pressure_pct > ext.shift_line_max_pressure_pct) {
        const uint32_t tmp = ext.shift_line_min_pressure_pct;
        ext.shift_line_min_pressure_pct = ext.shift_line_max_pressure_pct;
        ext.shift_line_max_pressure_pct = tmp;
    }
    ext.smart_fill_max_gap_px          = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_max_gap_px", 120, ini_path), 16, 512));
    ext.exp_brush_size_lock            = GetPrivateProfileIntW(L"csp_turbo", L"exp_brush_size_lock", 1, ini_path) != 0;
    {
        wchar_t bsl_hk_buf[40]{};
        GetPrivateProfileStringW(L"csp_turbo", L"brush_size_lock_hotkey", L"", bsl_hk_buf, 40, ini_path);
        wcsncpy_s(ext.brush_size_lock_hotkey, bsl_hk_buf, _TRUNCATE);
    }
    ext.exp_vertical_panel_dock        = GetPrivateProfileIntW(L"csp_turbo", L"exp_vertical_panel_dock", 1, ini_path) != 0;
    ext.vertical_panel_dock_min_width  = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"vertical_panel_dock_min_width", 120, ini_path), 64, 400));
    ext.exp_bicubic_resample_avx2      = GetPrivateProfileIntW(L"csp_turbo", L"exp_bicubic_resample_avx2", 1, ini_path) != 0;
    ext.exp_gpu_bicubic_resample       = GetPrivateProfileIntW(L"csp_turbo", L"exp_gpu_bicubic_resample", 1, ini_path) != 0;
    ext.gpu_resample_vram_mb           = std::clamp<int32_t>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_resample_vram_mb", 512, ini_path), 64, 4096);
    ext.gpu_resample_adapter_idx       = std::clamp<int32_t>(
        static_cast<int32_t>(GetPrivateProfileIntW(L"csp_turbo", L"gpu_resample_adapter_idx", -1, ini_path)), -1, 15);
    ext.exp_smart_fill_quick_unfill    = GetPrivateProfileIntW(L"csp_turbo", L"exp_smart_fill_quick_unfill", 1, ini_path) != 0;
    ext.smart_fill_unfill_mode         = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_unfill_mode", 0, ini_path), 0, 1));
    ext.smart_fill_gap_suggestions     =
        (GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_gap_suggestions", 1, ini_path) != 0) ? 1u : 0u;
    ext.exp_gpu_playback               =
        GetPrivateProfileIntW(L"csp_turbo", L"exp_gpu_playback", 1, ini_path) != 0;
    {
        const int vram = static_cast<int>(GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_vram_mb", 0, ini_path));
        ext.gpu_playback_vram_mb = (vram <= 0) ? 0 : std::clamp<int32_t>(vram, 256, 8192);
    }
    ext.gpu_playback_first_frame_ms    = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_first_frame_ms", 80, ini_path), 40, 1000));
    {
        // Accepts decimal or 0x-prefixed hex (GetPrivateProfileIntW cannot parse 0xFFFFFFFF).
        wchar_t buf[32]{};
        GetPrivateProfileStringW(L"csp_turbo", L"gpu_playback_feature_mask", L"0xFFFFFFFF", buf, 32, ini_path);
        wchar_t* end = nullptr;
        const unsigned long v = std::wcstoul(buf, &end, 0);
        ext.gpu_playback_feature_mask = (end && end != buf) ? static_cast<uint32_t>(v) : 0xFFFFFFFFu;
    }
    ext.gpu_playback_mat_budget_ms     = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_mat_budget_ms", 2, ini_path), 0, 16));
    ext.gpu_playback_lut_vram_mb       = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_lut_vram_mb", 32, ini_path), 8, 256));
    ext.gpu_playback_memo_share_pct    = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_memo_share_pct", 33, ini_path), 15, 60));
    ext.exp_gpu_playback_pose3d        =
        (GetPrivateProfileIntW(L"csp_turbo", L"exp_gpu_playback_pose3d", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_playback_pose3d_vram_pct   = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_pose3d_vram_pct", 50, ini_path), 10, 90));
    ext.gpu_playback_pose3d_max_poses  = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_pose3d_max_poses", 2048, ini_path), 64, 16384));
    ext.gpu_playback_pose3d_audit_every = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_pose3d_audit_every", 0, ini_path), 0, 100000));
    ext.exp_gpu_playback_canon3d        =
        (GetPrivateProfileIntW(L"csp_turbo", L"exp_gpu_playback_canon3d", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_playback_canon3d_subpixel   =
        (GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_canon3d_subpixel", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_playback_canon3d_snap       =
        (GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_canon3d_snap", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_playback_canon3d_phase_div  = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_canon3d_phase_div", 4, ini_path), 1, 8));
    ext.gpu_playback_canon3d_audit_every = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_canon3d_audit_every", 1, ini_path), 0, 1000));
    ext.gpu_playback_canon3d_audit_lsb  = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_canon3d_audit_lsb", 2, ini_path), 0, 16));
    ext.gpu_playback_idle_pressure_ms   = static_cast<int32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_idle_pressure_ms", 20000, ini_path), 5000, 60000));
    ext.exp_dim_empty_layer_eye        = GetPrivateProfileIntW(L"csp_turbo", L"exp_dim_empty_layer_eye", 1, ini_path) != 0;
    ext.shift_line_angle_snap          = GetPrivateProfileIntW(L"csp_turbo", L"shift_line_angle_snap", 1, ini_path) != 0;
    ext.shift_line_snap_mod            = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"shift_line_snap_mod", 0, ini_path), 0, 1));
    ext.shift_line_snap_deg_x10        = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"shift_line_snap_deg_x10", 150, ini_path), 10, 900));
    ext.exp_gpu_timeline               = GetPrivateProfileIntW(L"csp_turbo", L"exp_gpu_timeline", 1, ini_path) != 0;
    ext.gpu_timeline_vram_mb           = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_timeline_vram_mb", 64, ini_path), 16, 128));
    ext.gpu_timeline_settle_ms         = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_timeline_settle_ms", 120, ini_path), 40, 1000));
    {
        wchar_t buf[32]{};
        GetPrivateProfileStringW(L"csp_turbo", L"gpu_timeline_kind_mask", L"0xFFFFFFFF", buf, 32, ini_path);
        wchar_t* end = nullptr;
        const unsigned long v = std::wcstoul(buf, &end, 0);
        ext.gpu_timeline_kind_mask = (end && end != buf) ? static_cast<uint32_t>(v) : 0xFFFFFFFFu;
    }
    ext.gpu_timeline_parity_every      = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_timeline_parity_every", 8, ini_path), 0, 1000));
    ext.gpu_timeline_watchdog_ms       = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_timeline_watchdog_ms", 250, ini_path), 50, 2000));
    ext.gpu_timeline_idle_release_ms   = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_timeline_idle_release_ms", 45000, ini_path), 5000, 600000));
    ext.exp_remember_timeline_view     = GetPrivateProfileIntW(L"csp_turbo", L"exp_remember_timeline_view", 1, ini_path) != 0;
    ext.exp_fps_render_details         = GetPrivateProfileIntW(L"csp_turbo", L"exp_fps_render_details", 1, ini_path) != 0;
    ext.fps_details_refresh_ms         = static_cast<uint32_t>(std::clamp<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"fps_details_refresh_ms", 400, ini_path), 50, 2000));
    ext.exp_rotate_double_tap_reset    = GetPrivateProfileIntW(L"csp_turbo", L"exp_rotate_double_tap_reset", 1, ini_path) != 0 ? 1u : 0u;
    ext.rotate_double_tap_radius_px    = std::clamp<int>(static_cast<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"rotate_double_tap_radius_px", 36, ini_path)), 8, 120);
    ext.rotate_double_tap_window_ms    = std::clamp<int>(static_cast<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"rotate_double_tap_window_ms", 400, ini_path)), 150, 900);
    ext.exp_double_tap_header_collapse = GetPrivateProfileIntW(
        L"csp_turbo", L"exp_double_tap_header_collapse", 1, ini_path) != 0 ? 1u : 0u;
    ext.double_tap_header_collapse_mode = std::clamp<int>(static_cast<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"double_tap_header_collapse_mode", 0, ini_path)), 0, 1);
    ext.exp_disable_alt_menu           =
        (GetPrivateProfileIntW(L"csp_turbo", L"exp_disable_alt_menu", 1, ini_path) != 0) ? 1 : 0;
    ext.smart_fill_freehand_dam        =
        (GetPrivateProfileIntW(L"csp_turbo", L"smart_fill_freehand_dam", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_rendering                  = (GetPrivateProfileIntW(L"csp_turbo", L"gpu_rendering", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_auto_fallback              = (GetPrivateProfileIntW(L"csp_turbo", L"gpu_auto_fallback", 1, ini_path) != 0) ? 1 : 0;
    ext.gpu_fallback_faults            = std::clamp<int>(static_cast<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_fallback_faults", 3, ini_path)), 1, 16);
    ext.gpu_fallback_window_min        = std::clamp<int>(static_cast<int>(
        GetPrivateProfileIntW(L"csp_turbo", L"gpu_fallback_window_min", 10, ini_path)), 1, 240);
    ext.gpu_playback_complete_frames   =
        (GetPrivateProfileIntW(L"csp_turbo", L"gpu_playback_complete_frames", 1, ini_path) != 0) ? 1 : 0;
    return ext;
}

// Fast single-write atomic INI updater: preserves all comments & untouched keys while
// replacing 50+ slow WritePrivateProfileStringW open/write/close cycles (~2-4s freeze!)
// with ONE file read + ONE atomic temp-file write + MoveFileExW (<0.5 ms!).
// One key/value pair exactly as save_config_to_ini() writes it (is_string marks UTF-8 string values such as paths
// and hotkeys, so callers that publish settings can withhold them).
struct ConfigKv { std::string key; std::string val; bool is_string = false; };

// The single INI serializer: save_config_to_ini() writes these pairs, and the Bug Reports & Logs report prints them.
inline void serialize_config_kv(const TurboConfig& cfg, const TurboConfigExt* ext, std::vector<ConfigKv>& kvs) {
    kvs.reserve(kvs.size() + 256);
    auto add_bool = [&](const char* k, bool v) {
        kvs.push_back({ k, v ? "1" : "0", false });
    };
    auto add_u32 = [&](const char* k, uint32_t v) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%u", v);
        kvs.push_back({ k, buf, false });
    };
    auto add_wstr = [&](const char* k, const wchar_t* ws) {
        char u8[MAX_PATH * 3]{};
        if (ws && ws[0]) {
            WideCharToMultiByte(CP_UTF8, 0, ws, -1, u8, static_cast<int>(sizeof(u8)), nullptr, nullptr);
        }
        kvs.push_back({ k, u8, true });
    };

    add_bool("enabled",                             cfg.enabled);
    add_bool("feature_turbo_prefs_ui",              cfg.feature_turbo_prefs_ui);
    add_bool("feature_auto_tool_switch",            cfg.feature_auto_tool_switch);
    add_u32 ("auto_tool_switch_mode",               cfg.auto_tool_switch_mode);
    add_bool("feature_smart_fill",                  cfg.feature_smart_fill);
    add_u32 ("smart_fill_mode",                     cfg.smart_fill_mode);
    add_u32 ("smart_fill_gap",                      cfg.smart_fill_gap);
    add_bool("smart_fill_use_csp_sliders",          cfg.smart_fill_use_csp_sliders);
    add_bool("feature_file_history",                cfg.feature_file_history);
    add_u32 ("history_debounce_ms",                 cfg.history_debounce_ms);
    add_u32 ("history_checkpoint_idle_sec",         cfg.history_checkpoint_idle_sec);
    add_u32 ("history_budget_mb",                   cfg.history_budget_mb);
    add_u32 ("history_retention_days",              cfg.history_retention_days);
    add_bool("history_atomic_save",                 cfg.history_atomic_save);
    add_bool("history_crash_prompt",                cfg.history_crash_prompt);
    add_bool("history_replace_stock_autorecovery",  cfg.history_replace_stock_autorecovery);
    const wchar_t* hist_dir_out =
        (_wcsicmp(cfg.history_dir, paths::history_dir()) == 0) ? L"" : cfg.history_dir;
    add_wstr("history_dir",                         hist_dir_out);
    add_bool("playback_vsync",                      cfg.playback_vsync);
    add_bool("accel_fast_inflate",                  cfg.accel_fast_inflate);
    add_bool("accel_gl_state_shadow",               cfg.accel_gl_state_shadow);
    add_bool("accel_gl_readpixels_flush",           cfg.accel_gl_readpixels_flush);
    add_bool("accel_gl_unpremul_avx2",              cfg.accel_gl_unpremul_avx2);
    add_bool("accel_3d_macro_tile",                 cfg.accel_3d_macro_tile);
    add_u32 ("macro_tile_3d_max_dim",               cfg.macro_tile_3d_max_dim);
    add_bool("accel_avx2_adler32",                  cfg.accel_avx2_adler32);
    add_bool("accel_extchunk_cache",                cfg.accel_extchunk_cache);
    add_bool("accel_area_resample",                 cfg.accel_area_resample);
    add_bool("accel_ancestor_flag_walk",            cfg.accel_ancestor_flag_walk);
    add_bool("accel_bounds_scan_avx2",              cfg.accel_bounds_scan_avx2);
    add_bool("accel_uniform_tile_avx2",             cfg.accel_uniform_tile_avx2);
    add_bool("accel_ui_tree_visible",               cfg.accel_ui_tree_visible);
    add_bool("accel_toolopt_coalesce",              cfg.accel_toolopt_coalesce);
    add_bool("sqlite_clip_exclusive",               cfg.sqlite_clip_exclusive);
    add_bool("accel_seq_file_io",                   cfg.accel_seq_file_io);
    add_bool("accel_startup_font_skip",             cfg.accel_startup_font_skip);
    add_bool("accel_startup_prefetch",              cfg.accel_startup_prefetch);
    add_u32 ("features_panel_dock",                 cfg.features_panel_dock);
    add_u32 ("features_panel_width",                cfg.features_panel_width);
    add_bool("features_panel_open_on_start",        cfg.features_panel_open_on_start);
    add_bool("smooth_zoom_rotate",                  cfg.smooth_zoom_rotate);
    add_u32 ("smooth_zoom_speed",                   cfg.smooth_zoom_speed);
    add_bool("rotate_from_drag_start",              cfg.rotate_from_drag_start);
    add_bool("accel_screen_blit_mt",                cfg.accel_screen_blit_mt);
    add_bool("accel_composite_cache",               cfg.accel_composite_cache);
    add_u32 ("composite_cache_mb",                  cfg.composite_cache_mb);
    add_bool("accel_direct_renderer",               cfg.accel_direct_renderer);
    add_bool("accel_spinlock_ttas",                 cfg.accel_spinlock_ttas);
    add_bool("accel_viewport_nearest",              cfg.accel_viewport_nearest);
    add_bool("accel_tile_slab_pool",                cfg.accel_tile_slab_pool);
    add_u32 ("tile_slab_pool_mb",                   cfg.tile_slab_pool_mb);
    add_bool("accel_timeline_timer",                cfg.accel_timeline_timer);
    add_u32 ("playback_timer_ms",                   cfg.playback_timer_ms);
    add_bool("accel_pref_cache",                    cfg.accel_pref_cache);
    add_bool("accel_schema_cache",                  cfg.accel_schema_cache);
    add_bool("accel_invalidate_coalesce",           cfg.accel_invalidate_coalesce);
    add_bool("accel_tooltip_storm_guard",           cfg.accel_tooltip_storm_guard);
    add_bool("startup_title_tag",                   cfg.startup_title_tag);
    add_bool("hotkey_beep",                         cfg.hotkey_beep);
    add_u32 ("toggle_vk",                           0u); // Keep legacy Gen-0 poller disarmed; turbo_toggle_hotkey handles toggle
    add_bool("auto_hot_reload",                     cfg.auto_hot_reload);
    add_bool("feature_playback_scrub",              cfg.feature_playback_scrub);
    add_u32 ("playback_scrub_mode",                 cfg.playback_scrub_mode);
    add_u32 ("playback_scrub_kf_kind",              cfg.playback_scrub_kf_kind);
    add_u32 ("playback_scrub_trigger",              cfg.playback_scrub_trigger);
    add_u32 ("playback_scrub_quick_switch",         cfg.playback_scrub_quick_switch);
    add_u32 ("playback_scrub_on_release",           cfg.playback_scrub_on_release);
    add_u32 ("playback_scrub_edge",                 cfg.playback_scrub_edge);
    add_u32 ("playback_scrub_px_per_step",          cfg.playback_scrub_px_per_step);
    add_bool("playback_scrub_hud",                  cfg.playback_scrub_hud);
    add_bool("playback_scrub_mute_audio",           cfg.playback_scrub_mute_audio);
    add_bool("playback_scrub_invert",               cfg.playback_scrub_invert);
    if (ext && ext->magic == kTurboConfigExtMagic) {
        add_bool("feature_redo_recovery",               ext->feature_redo_recovery);
        add_u32 ("redo_recovery_action",                ext->redo_recovery_action);
        add_u32 ("redo_recovery_multi_mode",            ext->redo_recovery_multi_mode);
        add_u32 ("redo_recovery_max_branches",          ext->redo_recovery_max_branches);
        add_u32 ("redo_recovery_max_steps",             ext->redo_recovery_max_steps);
        add_bool("redo_recovery_hud",                   ext->redo_recovery_hud);
        add_bool("redo_recovery_panel",                 ext->redo_recovery_panel);
        add_bool("redo_recovery_beep",                  ext->redo_recovery_beep);
        add_wstr("redo_recovery_hotkey",                ext->redo_recovery_hotkey);
        add_bool("exp_brush_draw_turbo",                ext->exp_brush_draw_turbo);
        add_u32 ("playback_lmb_action",                 ext->playback_lmb_action);
        add_bool("playback_lmb_drag_scrub",             ext->playback_lmb_drag_scrub);
        add_bool("playback_alt_click_resume",           ext->playback_alt_click_resume);
        add_u32 ("playback_click_deadzone_px",          ext->playback_click_deadzone_px);
        add_u32 ("playback_rmb_action",                 ext->playback_rmb_action);
        add_bool("playback_click_hud",                  ext->playback_click_hud);
        add_bool("feature_temp_loop",                   ext->feature_temp_loop);
        add_u32 ("temp_loop_init_mode",                 ext->temp_loop_init_mode);
        add_u32 ("temp_loop_snap_mode",                 ext->temp_loop_snap_mode);
        add_u32 ("temp_loop_scrub_mode",                ext->temp_loop_scrub_mode);
        add_u32 ("temp_loop_default_radius",            ext->temp_loop_default_radius);
        add_bool("temp_loop_drag_band",                 ext->temp_loop_drag_band);
        add_wstr("temp_loop_hotkey",                    ext->temp_loop_hotkey);
        add_u32 ("playback_scrub_modifier",             ext->playback_scrub_modifier);
        add_wstr("refresh_canvas_hotkey",               ext->refresh_canvas_hotkey);
        add_wstr("turbo_toggle_hotkey",                 ext->turbo_toggle_hotkey);
        add_bool("exp_render3d_tile_cache",             ext->exp_render3d_tile_cache);
        add_bool("exp_fast_clip_save",                  ext->exp_fast_clip_save);
        add_bool("feature_expanded_actions",            ext->feature_expanded_actions);
        add_bool("expanded_actions_toast",              ext->expanded_actions_toast);
        add_bool("feature_timeline_folder_click",       ext->feature_timeline_folder_click);
        add_bool("exp_swap_fast_zlib",                  ext->exp_swap_fast_zlib);
        add_bool("exp_brush_engine_avx2",               ext->exp_brush_engine_avx2);
        add_bool("exp_mipmap_avx2",                     ext->exp_mipmap_avx2);
        add_bool("exp_timeline_ui_turbo",               ext->exp_timeline_ui_turbo);
        add_bool("exp_color_math_avx2",                 ext->exp_color_math_avx2);
        add_bool("exp_timeline_cel_cache",              ext->exp_timeline_cel_cache);
        add_bool("exp_viewport_bilinear_scanline",      ext->exp_viewport_bilinear_scanline);
        add_bool("exp_timeline_layer_sel_parity",       ext->exp_timeline_layer_sel_parity);
        add_bool("exp_viewport_120fps_pacer",           ext->exp_viewport_120fps_pacer);
        add_bool("exp_viewport_areabox_scanline",       ext->exp_viewport_areabox_scanline);
        add_bool("exp_viewport_fast_blit",              ext->exp_viewport_fast_blit);
        add_bool("exp_viewport_d3d11_flip",             ext->exp_viewport_d3d11_flip);
        add_bool("exp_guide_layer_cache",               ext->exp_guide_layer_cache);
        add_u32 ("exp_wt_prox_stale_ms",                ext->exp_wt_prox_stale_ms);
        add_bool("exp_smart_fill_retro_unfill",         ext->exp_smart_fill_retro_unfill);
        add_u32 ("panel_open_sections_mask",            ext->panel_open_sections_mask);
        add_bool("tool_sounds_enabled",                 ext->tool_sounds_enabled);
        add_u32 ("redo_recovery_max_children",          ext->redo_recovery_max_children);
        add_bool("exp_layer_select_popup",              ext->exp_layer_select_popup);
        add_u32 ("layer_select_popup_pos",              ext->layer_select_popup_pos);
        add_u32 ("layer_select_popup_cursor_side",      ext->layer_select_popup_cursor_side);
        add_u32 ("layer_select_popup_fade_speed",       ext->layer_select_popup_fade_speed);
        add_bool("exp_command_bar_groups",              ext->exp_command_bar_groups);
        add_u32 ("cmdbar_group_pill_pos",               ext->cmdbar_group_pill_pos);
        add_wstr("cmdbar_group_next_hotkey",            ext->cmdbar_group_next_hotkey);
        add_wstr("cmdbar_group_menu_hotkey",            ext->cmdbar_group_menu_hotkey);
        add_bool("exp_shift_line_pressure",             ext->exp_shift_line_pressure);
        add_u32 ("shift_line_min_pressure_pct",         ext->shift_line_min_pressure_pct);
        add_u32 ("shift_line_max_pressure_pct",         ext->shift_line_max_pressure_pct);
        add_u32 ("smart_fill_max_gap_px",               ext->smart_fill_max_gap_px == 0u ? 120u : std::clamp<uint32_t>(ext->smart_fill_max_gap_px, 16u, 512u));
        add_bool("exp_brush_size_lock",                 ext->exp_brush_size_lock);
        add_wstr("brush_size_lock_hotkey",              ext->brush_size_lock_hotkey);
        add_bool("exp_vertical_panel_dock",             ext->exp_vertical_panel_dock);
        add_u32 ("vertical_panel_dock_min_width",       ext->vertical_panel_dock_min_width);
        add_bool("exp_bicubic_resample_avx2",           ext->exp_bicubic_resample_avx2);
        add_bool("exp_gpu_bicubic_resample",            ext->exp_gpu_bicubic_resample);
        {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(ext->gpu_resample_vram_mb));
            kvs.push_back({ "gpu_resample_vram_mb", buf, false });
            std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(ext->gpu_resample_adapter_idx));
            kvs.push_back({ "gpu_resample_adapter_idx", buf, false });
        }
        add_bool("exp_smart_fill_quick_unfill",         ext->exp_smart_fill_quick_unfill);
        add_u32 ("smart_fill_unfill_mode",              std::min<uint32_t>(ext->smart_fill_unfill_mode, 1u));
        add_u32 ("smart_fill_gap_suggestions",          ext->smart_fill_gap_suggestions != 0u ? 1u : 0u);
        add_bool("exp_gpu_playback",                    ext->exp_gpu_playback);
        {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(ext->gpu_playback_vram_mb));
            kvs.push_back({ "gpu_playback_vram_mb", buf, false });
        }
        add_u32 ("gpu_playback_first_frame_ms",         std::clamp<uint32_t>(ext->gpu_playback_first_frame_ms, 40u, 1000u));
        {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(ext->gpu_playback_feature_mask));
            kvs.push_back({ "gpu_playback_feature_mask", buf, false });
        }
        add_u32 ("gpu_playback_mat_budget_ms",          std::min<uint32_t>(ext->gpu_playback_mat_budget_ms, 16u));
        add_u32 ("gpu_playback_lut_vram_mb",            std::clamp<uint32_t>(ext->gpu_playback_lut_vram_mb, 8u, 256u));
        add_u32 ("gpu_playback_memo_share_pct",         static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_memo_share_pct, 15, 60)));
        add_u32 ("exp_gpu_playback_pose3d",             ext->exp_gpu_playback_pose3d != 0 ? 1u : 0u);
        add_u32 ("gpu_playback_pose3d_vram_pct",        static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_pose3d_vram_pct, 10, 90)));
        add_u32 ("gpu_playback_pose3d_max_poses",       static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_pose3d_max_poses, 64, 16384)));
        add_u32 ("gpu_playback_pose3d_audit_every",     static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_pose3d_audit_every, 0, 100000)));
        add_u32 ("exp_gpu_playback_canon3d",            ext->exp_gpu_playback_canon3d != 0 ? 1u : 0u);
        add_u32 ("gpu_playback_canon3d_subpixel",       ext->gpu_playback_canon3d_subpixel != 0 ? 1u : 0u);
        add_u32 ("gpu_playback_canon3d_snap",           ext->gpu_playback_canon3d_snap != 0 ? 1u : 0u);
        add_u32 ("gpu_playback_canon3d_phase_div",      static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_canon3d_phase_div, 1, 8)));
        add_u32 ("gpu_playback_canon3d_audit_every",    static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_canon3d_audit_every, 0, 1000)));
        add_u32 ("gpu_playback_canon3d_audit_lsb",      static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_canon3d_audit_lsb, 0, 16)));
        add_u32 ("gpu_playback_idle_pressure_ms",       static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_playback_idle_pressure_ms, 5000, 60000)));
        add_bool("exp_dim_empty_layer_eye",             ext->exp_dim_empty_layer_eye);
        add_bool("shift_line_angle_snap",               ext->shift_line_angle_snap);
        add_u32 ("shift_line_snap_mod",                 std::min<uint32_t>(ext->shift_line_snap_mod, 1u));
        add_u32 ("shift_line_snap_deg_x10",             std::clamp<uint32_t>(ext->shift_line_snap_deg_x10, 10u, 900u));
        add_bool("exp_gpu_timeline",                    ext->exp_gpu_timeline);
        add_u32 ("gpu_timeline_vram_mb",                std::clamp<uint32_t>(ext->gpu_timeline_vram_mb, 16u, 128u));
        add_u32 ("gpu_timeline_settle_ms",              std::clamp<uint32_t>(ext->gpu_timeline_settle_ms, 40u, 1000u));
        {
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(ext->gpu_timeline_kind_mask));
            kvs.push_back({ "gpu_timeline_kind_mask", buf, false });
        }
        add_u32 ("gpu_timeline_parity_every",           std::min<uint32_t>(ext->gpu_timeline_parity_every, 1000u));
        add_u32 ("gpu_timeline_watchdog_ms",            std::clamp<uint32_t>(ext->gpu_timeline_watchdog_ms, 50u, 2000u));
        add_u32 ("gpu_timeline_idle_release_ms",        std::clamp<uint32_t>(ext->gpu_timeline_idle_release_ms, 5000u, 600000u));
        add_bool("exp_remember_timeline_view",          ext->exp_remember_timeline_view);
        add_bool("exp_fps_render_details",              ext->exp_fps_render_details);
        add_u32 ("fps_details_refresh_ms",              std::clamp<uint32_t>(ext->fps_details_refresh_ms, 50u, 2000u));
        add_bool("exp_rotate_double_tap_reset",         ext->exp_rotate_double_tap_reset != 0);
        add_u32 ("rotate_double_tap_radius_px",         static_cast<uint32_t>(std::clamp<int32_t>(ext->rotate_double_tap_radius_px, 8, 120)));
        add_u32 ("rotate_double_tap_window_ms",         static_cast<uint32_t>(std::clamp<int32_t>(ext->rotate_double_tap_window_ms, 150, 900)));
        add_bool("exp_double_tap_header_collapse",      ext->exp_double_tap_header_collapse != 0);
        add_u32 ("double_tap_header_collapse_mode",     static_cast<uint32_t>(std::clamp<int32_t>(ext->double_tap_header_collapse_mode, 0, 1)));
        add_bool("exp_disable_alt_menu",                ext->exp_disable_alt_menu != 0);
        add_bool("smart_fill_freehand_dam",             ext->smart_fill_freehand_dam != 0);
        add_bool("gpu_rendering",                       ext->gpu_rendering != 0);
        add_bool("gpu_auto_fallback",                   ext->gpu_auto_fallback != 0);
        add_u32 ("gpu_fallback_faults",                 static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_fallback_faults, 1, 16)));
        add_u32 ("gpu_fallback_window_min",             static_cast<uint32_t>(std::clamp<int32_t>(ext->gpu_fallback_window_min, 1, 240)));
        add_bool("gpu_playback_complete_frames",        ext->gpu_playback_complete_frames != 0);
    }
}

inline void save_config_to_ini(const TurboConfig& cfg, const wchar_t* ini_path, const TurboConfigExt* ext = nullptr) {
    if (!ini_path || !ini_path[0]) return;

    struct Kv { std::string key; std::string val; bool written = false; };
    std::vector<Kv> kvs;
    {
        std::vector<ConfigKv> ser;
        serialize_config_kv(cfg, ext, ser);
        kvs.reserve(ser.size());
        for (auto& kv : ser) kvs.push_back({ std::move(kv.key), std::move(kv.val), false });
    }

    std::string existing;
    {
        HANDLE hr = CreateFileW(ini_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hr != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER fsz{};
            if (GetFileSizeEx(hr, &fsz) && fsz.QuadPart > 0 && fsz.QuadPart < 2 * 1024 * 1024) {
                existing.resize(static_cast<size_t>(fsz.QuadPart));
                DWORD got = 0;
                if (!ReadFile(hr, existing.data(), static_cast<DWORD>(existing.size()), &got, nullptr)) {
                    existing.clear();
                } else {
                    existing.resize(got);
                }
            }
            CloseHandle(hr);
        }
    }
    // A NUL byte anywhere (e.g. the zero-filled tail NTFS leaves after a power loss mid-write) makes the profile
    // API treat the whole BOM-less file as UTF-16, so EVERY key reads back as its default. Saving drops them, so
    // the first save repairs the file instead of writing settings nobody can read.
    existing.erase(std::remove(existing.begin(), existing.end(), '\0'), existing.end());

    auto emit_remaining = [&](std::string& out) {
        for (auto& kv : kvs) {
            if (!kv.written) {
                out.append(kv.key);
                out.push_back('=');
                out.append(kv.val);
                out.append("\r\n");
                kv.written = true;
            }
        }
    };

    std::string out;
    out.reserve(existing.size() + 2048);

    bool in_section = false;
    bool saw_section = false;
    size_t pos = 0;
    while (pos < existing.size()) {
        size_t nl = existing.find('\n', pos);
        size_t line_end = (nl == std::string::npos) ? existing.size() : nl;
        size_t content_end = line_end;
        if (content_end > pos && existing[content_end - 1] == '\r') --content_end;
        const std::string line = existing.substr(pos, content_end - pos);
        pos = (nl == std::string::npos) ? existing.size() : (nl + 1);

        size_t t0 = 0;
        while (t0 < line.size() && (line[t0] == ' ' || line[t0] == '\t')) ++t0;
        if (t0 < line.size() && line[t0] == '[') {
            if (in_section) {
                emit_remaining(out);
            }
            size_t rb = line.find(']', t0 + 1);
            std::string sec = (rb != std::string::npos) ? line.substr(t0 + 1, rb - (t0 + 1)) : "";
            in_section = (_stricmp(sec.c_str(), "csp_turbo") == 0);
            if (in_section) saw_section = true;
            out.append(line);
            out.append("\r\n");
            continue;
        }

        if (in_section && t0 < line.size() && line[t0] != ';' && line[t0] != '#') {
            size_t eq = line.find('=', t0);
            if (eq != std::string::npos) {
                size_t k_end = eq;
                while (k_end > t0 && (line[k_end - 1] == ' ' || line[k_end - 1] == '\t')) --k_end;
                const std::string key = line.substr(t0, k_end - t0);
                bool replaced = false;
                for (auto& kv : kvs) {
                    if (_stricmp(kv.key.c_str(), key.c_str()) == 0) {
                        out.append(kv.key);
                        out.push_back('=');
                        out.append(kv.val);
                        out.append("\r\n");
                        kv.written = true;
                        replaced = true;
                        break;
                    }
                }
                if (replaced) continue;
            }
        }

        out.append(line);
        out.append("\r\n");
    }

    if (!saw_section) {
        if (!out.empty() && out.back() != '\n') out.append("\r\n");
        out.append("[csp_turbo]\r\n");
    }
    emit_remaining(out);

    wchar_t tmp_path[MAX_PATH]{};
    std::swprintf(tmp_path, MAX_PATH, L"%s.tmp", ini_path);
    HANDLE hw = CreateFileW(tmp_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hw != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        const BOOL ok = WriteFile(hw, out.data(), static_cast<DWORD>(out.size()), &written, nullptr) &&
                        written == static_cast<DWORD>(out.size());
        CloseHandle(hw);
        if (ok) {
            if (!MoveFileExW(tmp_path, ini_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                MoveFileExW(tmp_path, ini_path, MOVEFILE_REPLACE_EXISTING);
            }
        } else {
            DeleteFileW(tmp_path);
        }
    }
}

// Emits the csp_turbo_stats.log text into any TextSink (file or memory). Read-only over `st`: no counter is reset,
// so a memory emit never changes what the next file emit writes.
inline void emit_stats_snapshot(TextSink& f, const TurboStats& st, const char* version_str = "3.5.17") {
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double ms_per_tick = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    tsink_printf(f, "# CSP-Turbo v%s Startup + File-Load + Custom Renderer + Live Hot-Reload Telemetry\n",
                 (version_str && version_str[0]) ? version_str : "3.5.17");
    tsink_printf(f, "[status]\n");
    tsink_printf(f, "live_enabled=%d\n", st.live_enabled.load(std::memory_order_relaxed) ? 1 : 0);
    tsink_printf(f, "toggle_count=%llu\n", st.toggle_count.load(std::memory_order_relaxed));
    tsink_printf(f, "hot_reload_gen=%u | hot_reload_count=%llu\n",
                 st.hot_reload_gen.load(std::memory_order_relaxed),
                 st.hot_reload_count.load(std::memory_order_relaxed));
    tsink_printf(f, "last_profile_samples=%llu\n", st.last_profile_samples.load(std::memory_order_relaxed));
    tsink_printf(f, "main_hwnd=0x%llX | main_title=%s\n\n",
                 st.main_hwnd_seen.load(std::memory_order_relaxed),
                 st.main_title_utf8[0] ? st.main_title_utf8 : "(none)");

    tsink_printf(f, "[v3.3.8_file_load_copy_scrub_turbo]\n");
    tsink_printf(f, "extchunk_index_cache (E34a): tables=%llu rows=%llu hits=%llu neg_hits=%llu\n",
                 st.extchunk_tables_loaded.load(std::memory_order_relaxed),
                 st.extchunk_rows_indexed.load(std::memory_order_relaxed),
                 st.extchunk_cache_hits.load(std::memory_order_relaxed),
                 st.extchunk_cache_neg_hits.load(std::memory_order_relaxed));
    tsink_printf(f, "copy_undo_scrub_avx2 (E35): ancestor_walks=%llu bounds_scans=%llu uniform_checks=%llu ui_vis_walks=%llu alpha_to_rgb=%llu\n",
                 st.ancestor_flag_walks.load(std::memory_order_relaxed),
                 st.bounds_scans_avx2.load(std::memory_order_relaxed),
                 st.uniform_tile_checks.load(std::memory_order_relaxed),
                 st.ui_widget_vis_walks.load(std::memory_order_relaxed),
                 st.accel_alpha_only_rgb_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "area_resample_u8 (E34b): calls=%llu pixels=%llu\n",
                 st.area_resample_calls.load(std::memory_order_relaxed),
                 st.area_resample_pixels.load(std::memory_order_relaxed));
    tsink_printf(f, "bilinear_resample_u8 (E34c): calls=%llu pixels=%llu fallbacks=%llu fb_mask=0x%X\n",
                 st.bilinear_resample_calls.load(std::memory_order_relaxed),
                 st.bilinear_resample_pixels.load(std::memory_order_relaxed),
                 st.bilinear_resample_fallbacks.load(std::memory_order_relaxed),
                 st.bilinear_fallback_mask.load(std::memory_order_relaxed));
    tsink_printf(f, "sql_schema_pair_cache (E37): hits=%llu misses=%llu | auto_profile_flushes=%llu\n",
                 st.sql_schema_pair_hits.load(std::memory_order_relaxed),
                 st.sql_schema_pair_misses.load(std::memory_order_relaxed),
                 st.auto_profile_flushes.load(std::memory_order_relaxed));
    tsink_printf(f, "toolopt_rebuild_coalescer (E36): immediate=%llu coalesced=%llu flushed=%llu\n",
                 st.toolopt_rebuild_immediate.load(std::memory_order_relaxed),
                 st.toolopt_rebuild_coalesced.load(std::memory_order_relaxed),
                 st.toolopt_rebuild_flushed.load(std::memory_order_relaxed));
    tsink_printf(f, "timeline_frame_tracker (E15v10): set_frames=%llu emit_frames=%llu frame_mode_hits=%llu held_dedup_hits=%llu sparse_cel_skips=%llu\n",
                 st.timeline_frame_sets.load(std::memory_order_relaxed),
                 st.timeline_emit_frames.load(std::memory_order_relaxed),
                 st.comp_cache_frame_mode_hits.load(std::memory_order_relaxed),
                 st.comp_cache_held_hits.load(std::memory_order_relaxed),
                 st.comp_cache_sparse_skips.load(std::memory_order_relaxed));
    const uint64_t md_h = st.mon_dpi_cache_hits.load(std::memory_order_relaxed);
    const uint64_t md_m = st.mon_dpi_cache_misses.load(std::memory_order_relaxed);
    const double   md_r = (md_h + md_m > 0) ? (100.0 * static_cast<double>(md_h) / static_cast<double>(md_h + md_m)) : 0.0;
    tsink_printf(f, "window_drag_turbo (v3.5.12 E52-54): drag_coalesced=%llu | mon_dpi_cache: hits=%llu miss=%llu (%.1f%%) | move_win: fast_swp=%llu noop=%llu\n\n",
                 st.drag_events_coalesced.load(std::memory_order_relaxed),
                 md_h, md_m, md_r,
                 st.move_win_fast_swp.load(std::memory_order_relaxed),
                 st.move_win_noop_skips.load(std::memory_order_relaxed));

    tsink_printf(f, "[v3.3.5_3d_opengl_turbo]\n");
    const uint64_t gl_tex_h = st.gl_is_texture_hits.load(std::memory_order_relaxed);
    const uint64_t gl_prg_h = st.gl_is_program_hits.load(std::memory_order_relaxed);
    const uint64_t gl_fbo_h = st.gl_is_fbo_hits.load(std::memory_order_relaxed);
    const uint64_t gl_int_h = st.gl_get_int_hits.load(std::memory_order_relaxed);
    const uint64_t gl_tot_h = gl_tex_h + gl_prg_h + gl_fbo_h + gl_int_h;
    const uint64_t gl_mis   = st.gl_query_misses.load(std::memory_order_relaxed);
    const double   gl_rate  = (gl_tot_h + gl_mis > 0) ? (100.0 * static_cast<double>(gl_tot_h) / static_cast<double>(gl_tot_h + gl_mis)) : 0.0;
    tsink_printf(f, "gl_state_shadow (E32): hits=%llu (tex=%llu prog=%llu fbo=%llu geti=%llu) misses=%llu (%.1f%% hit rate) pstore_skips=%llu finish_to_flush=%llu\n",
                 gl_tot_h, gl_tex_h, gl_prg_h, gl_fbo_h, gl_int_h, gl_mis, gl_rate,
                 st.gl_pixelstore_skips.load(std::memory_order_relaxed),
                 st.gl_finish_downgraded.load(std::memory_order_relaxed));
    tsink_printf(f, "gl_unpremul_avx2 (E33): calls=%llu pixels=%llu\n",
                 st.gl_unpremul_calls.load(std::memory_order_relaxed),
                 st.gl_unpremul_pixels.load(std::memory_order_relaxed));
    tsink_printf(f, "gl_3d_macro_tile (E38): renders=%llu stock_tiles=%llu batched_passes=%llu skipped_valid=%llu\n",
                 st.macro3d_renders.load(std::memory_order_relaxed),
                 st.macro3d_stock_tiles.load(std::memory_order_relaxed),
                 st.macro3d_batched_passes.load(std::memory_order_relaxed),
                 st.macro3d_skipped_valid.load(std::memory_order_relaxed));
    const uint64_t r3d_h = st.render3d_cache_hits.load(std::memory_order_relaxed);
    const uint64_t r3d_m = st.render3d_cache_misses.load(std::memory_order_relaxed);
    const double   r3d_r = (r3d_h + r3d_m > 0) ? (100.0 * static_cast<double>(r3d_h) / static_cast<double>(r3d_h + r3d_m)) : 0.0;
    tsink_printf(f, "render3d_tile_cache (E51v2): hits=%llu (static=%llu) misses=%llu (%.1f%% hit rate) entries=%llu ram_mb=%.1f\n",
                 r3d_h,
                 st.render3d_static_hits.load(std::memory_order_relaxed),
                 r3d_m, r3d_r,
                 st.render3d_cache_entries.load(std::memory_order_relaxed),
                 static_cast<double>(st.render3d_cache_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
    const uint64_t gl_rp_calls = st.gl_readpixels_calls.load(std::memory_order_relaxed);
    const double   gl_rp_ms    = static_cast<double>(st.gl_readpixels_qpc_ticks.load(std::memory_order_relaxed)) * ms_per_tick;
    const double   gl_rp_avg   = (gl_rp_calls > 0) ? (gl_rp_ms / static_cast<double>(gl_rp_calls)) : 0.0;
    tsink_printf(f, "gl_readpixels_diag: calls=%llu total_ms=%.1f avg_ms=%.3f | wglMakeCurrent=%llu (skips=%llu)\n\n",
                 gl_rp_calls, gl_rp_ms, gl_rp_avg,
                 st.gl_wgl_make_current_calls.load(std::memory_order_relaxed),
                 st.gl_wgl_make_current_skips.load(std::memory_order_relaxed));

    tsink_printf(f, "[v3.2_startup_and_file_load]\n");
    tsink_printf(f, "fast_inflate (E28): calls=%llu mb=%.1f fallbacks=%llu\n",
                 st.fast_inflate_calls.load(std::memory_order_relaxed),
                 static_cast<double>(st.fast_inflate_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 st.fast_inflate_fallbacks.load(std::memory_order_relaxed));
    tsink_printf(f, "avx2_adler32 (E29): calls=%llu mb=%.1f\n",
                 st.avx2_adler32_calls.load(std::memory_order_relaxed),
                 static_cast<double>(st.avx2_adler32_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));
    tsink_printf(f, "seq_file_io (E30): ro_seq_opens=%llu\n",
                 st.seq_file_opens.load(std::memory_order_relaxed));
    tsink_printf(f, "startup_turbo (E31): font_scan_skips=%llu prefetch_files=%llu prefetch_mb=%.1f\n\n",
                 st.startup_font_skips.load(std::memory_order_relaxed),
                 st.startup_prefetch_files.load(std::memory_order_relaxed),
                 static_cast<double>(st.startup_prefetch_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0));

    tsink_printf(f, "[v3.2_custom_features]\n");
    tsink_printf(f, "auto_tool_switch: switches=%llu rule_matches=%llu learned_layers=%llu learned_types=%llu posts=%llu execs=%llu retries=%llu drops(busy=%llu same=%llu notm=%llu resolve=%llu empty=%llu exp=%llu rc0=%llu seh=%llu)\n",
                 st.auto_tool_switches.load(std::memory_order_relaxed),
                 st.auto_tool_rule_matches.load(std::memory_order_relaxed),
                 st.auto_tool_learned_layers.load(std::memory_order_relaxed),
                 st.auto_tool_learned_types.load(std::memory_order_relaxed),
                 st.auto_tool_posts.load(std::memory_order_relaxed),
                 st.auto_tool_execs.load(std::memory_order_relaxed),
                 st.auto_tool_retries.load(std::memory_order_relaxed),
                 st.auto_tool_drop_busy.load(std::memory_order_relaxed),
                 st.auto_tool_drop_same.load(std::memory_order_relaxed),
                 st.auto_tool_drop_notm.load(std::memory_order_relaxed),
                 st.auto_tool_drop_resolve.load(std::memory_order_relaxed),
                 st.auto_tool_drop_empty.load(std::memory_order_relaxed),
                 st.auto_tool_drop_expired.load(std::memory_order_relaxed),
                 st.auto_tool_drop_rc0.load(std::memory_order_relaxed),
                 st.auto_tool_drop_seh.load(std::memory_order_relaxed));
    tsink_printf(f, "auto_tool_last: layer=[%s] tool=[%s]\n",
                 st.auto_tool_last_layer_utf8[0] ? st.auto_tool_last_layer_utf8 : "(none)",
                 st.auto_tool_last_tool_utf8[0] ? st.auto_tool_last_tool_utf8 : "(none)");
    const uint32_t sf_sd = st.smart_fill_last_seed.load(std::memory_order_relaxed);
    const uint32_t sf_md = st.smart_fill_last_mode.load(std::memory_order_relaxed);
    tsink_printf(f, "smart_fill: calls=%llu tiles=%llu fallbacks=%llu last_seed=(%u,%u,%u,%u) solve=%u out=%u multi=%u gap=%u\n",
                 st.smart_fill_calls.load(std::memory_order_relaxed),
                 st.smart_fill_tiles.load(std::memory_order_relaxed),
                 st.smart_fill_fallbacks.load(std::memory_order_relaxed),
                 sf_sd & 0xFFu, (sf_sd >> 8) & 0xFFu, (sf_sd >> 16) & 0xFFu, (sf_sd >> 24) & 0xFFu,
                 sf_md & 0xFFu, (sf_md >> 8) & 0xFFu, (sf_md >> 16) & 0xFFu, (sf_md >> 24) & 0xFFu);
    tsink_printf(f, "turbo_preferences_ui: opens=%llu\n",
                 st.turbo_prefs_opens.load(std::memory_order_relaxed));
    tsink_printf(f, "running_file_history: checkpoints=%llu commits=%llu tiles=%llu deduped=%llu written_mb=%.2f disk_mb=%.1f atomic_guards=%llu autorec_suppressed=%llu recoveries=%llu\n",
                 st.history_checkpoints.load(std::memory_order_relaxed),
                 st.history_commits.load(std::memory_order_relaxed),
                 st.history_tiles_journaled.load(std::memory_order_relaxed),
                 st.history_tiles_deduped.load(std::memory_order_relaxed),
                 static_cast<double>(st.history_bytes_written.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 static_cast<double>(st.history_disk_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 st.history_atomic_guards.load(std::memory_order_relaxed),
                 st.history_autorec_suppressed.load(std::memory_order_relaxed),
                 st.history_recoveries.load(std::memory_order_relaxed));
    tsink_printf(f, "smooth_viewport (v3.5.5): zoom_ev=%llu drag_ev=%llu rot_ev=%llu frames=%llu defer=%llu skip(lbtn=%llu small=%llu new=%llu) | rot_drag_pivot=%llu | blit_direct_skips=%llu blit_mt_batches=%llu clip_saved_mpx=%.2f clip_empty=%llu panel_clip_skips=%llu\n",
                 st.smooth_zoom_events.load(std::memory_order_relaxed),
                 st.smooth_zoom_drag_events.load(std::memory_order_relaxed),
                 st.smooth_rotate_events.load(std::memory_order_relaxed),
                 st.smooth_viewport_frames.load(std::memory_order_relaxed),
                 st.smooth_zoom_paint_defers.load(std::memory_order_relaxed),
                 st.smooth_zoom_skip_lbtn.load(std::memory_order_relaxed),
                 st.smooth_zoom_skip_small.load(std::memory_order_relaxed),
                 st.smooth_zoom_skip_new.load(std::memory_order_relaxed),
                 st.rotate_drag_anchor_calls.load(std::memory_order_relaxed),
                 st.screen_blit_direct_skips.load(std::memory_order_relaxed),
                 st.screen_blit_mt_batches.load(std::memory_order_relaxed),
                 static_cast<double>(st.screen_blit_clip_saved_px.load(std::memory_order_relaxed)) / 1e6,
                 st.screen_blit_clip_empty_skips.load(std::memory_order_relaxed),
                 st.panel_clip_skips.load(std::memory_order_relaxed));
    tsink_printf(f, "canvas_mt_turbo (v3.5.4 E39-46): clear_mt=%llu(%llu nt_tiles=%llu) comp_mt=%llu(%llu) fill_mt=%llu(%llu) copy_mt=%llu(%llu) | lines=%llu int_lines=%llu px(fast=%llu sw=%llu clip=%llu) | prop_int: hits=%llu miss=%llu\n\n",
                 st.clear_rect_mt_calls.load(std::memory_order_relaxed),
                 st.clear_rect_mt_bands.load(std::memory_order_relaxed),
                 st.clear_rect_nt_tiles.load(std::memory_order_relaxed),
                 st.composite_rect_mt_calls.load(std::memory_order_relaxed),
                 st.composite_rect_mt_bands.load(std::memory_order_relaxed),
                 st.fill_rect_mt_calls.load(std::memory_order_relaxed),
                 st.fill_rect_mt_bands.load(std::memory_order_relaxed),
                 st.copy_rect_mt_calls.load(std::memory_order_relaxed),
                 st.copy_rect_mt_bands.load(std::memory_order_relaxed),
                 st.overlay_line_fast_calls.load(std::memory_order_relaxed),
                 st.overlay_int_line_calls.load(std::memory_order_relaxed),
                 st.overlay_pixel_fast_hits.load(std::memory_order_relaxed),
                 st.overlay_pixel_tile_switches.load(std::memory_order_relaxed),
                 st.overlay_pixel_clipped.load(std::memory_order_relaxed),
                 st.prop_bag_int_fast_hits.load(std::memory_order_relaxed),
                 st.prop_bag_int_misses.load(std::memory_order_relaxed));

    tsink_printf(f, "[v3.0_custom_renderer_engines]\n");
    tsink_printf(f, "ttas_spinlock (E24): fast_spins=%llu yield_fallbacks=%llu\n",
                 st.spinlock_fast_spins.load(std::memory_order_relaxed),
                 st.spinlock_yield_fallbacks.load(std::memory_order_relaxed));
    tsink_printf(f, "direct_tile_renderer (E25): tiles=%llu pixels=%llu fallbacks=%llu reject_mask=0x%X\n",
                 st.direct_render_tiles.load(std::memory_order_relaxed),
                 st.direct_render_pixels.load(std::memory_order_relaxed),
                 st.direct_render_fallbacks.load(std::memory_order_relaxed),
                 st.direct_reject_mask.load(std::memory_order_relaxed));
    tsink_printf(f, "viewport_nearest_avx2 (E26): calls=%llu pixels=%llu oob_tiles=%llu fallbacks=%llu reject_mask=0x%X\n",
                 st.viewport_nearest_calls.load(std::memory_order_relaxed),
                 st.viewport_nearest_pixels.load(std::memory_order_relaxed),
                 st.viewport_nearest_oob_tiles.load(std::memory_order_relaxed),
                 st.viewport_nearest_fallbacks.load(std::memory_order_relaxed),
                 st.viewport_nearest_reject_mask.load(std::memory_order_relaxed));
    tsink_printf(f, "tile_write_invalidations (E15v4): writes=%llu\n",
                 st.tile_write_invalidations.load(std::memory_order_relaxed));
    const uint64_t sp_h = st.slab_pool_hits.load(std::memory_order_relaxed);
    const uint64_t sp_m = st.slab_pool_misses.load(std::memory_order_relaxed);
    const double   sp_r = (sp_h + sp_m > 0) ? (100.0 * static_cast<double>(sp_h) / static_cast<double>(sp_h + sp_m)) : 0.0;
    tsink_printf(f, "tile_slab_pool (E27): hits=%llu (large=%llu) misses=%llu recycled=%llu ram_mb=%.1f (%.1f%% hit rate)\n\n",
                 sp_h,
                 st.slab_large_hits.load(std::memory_order_relaxed),
                 sp_m,
                 st.slab_pool_recycled.load(std::memory_order_relaxed),
                 static_cast<double>(st.slab_pool_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 sp_r);

    tsink_printf(f, "[v2.7_deep_freeze_killers]\n");
    const uint64_t ps_h = st.pref_slate_hits.load(std::memory_order_relaxed);
    const uint64_t ps_m = st.pref_slate_misses.load(std::memory_order_relaxed);
    const double   ps_r = (ps_h + ps_m > 0) ? (100.0 * static_cast<double>(ps_h) / static_cast<double>(ps_h + ps_m)) : 0.0;
    tsink_printf(f, "pref_slate_cache (E21a): hits=%llu misses=%llu (%.1f%% hit rate)\n", ps_h, ps_m, ps_r);
    const uint64_t sc_h = st.schema_cache_hits.load(std::memory_order_relaxed);
    const uint64_t sc_m = st.schema_cache_misses.load(std::memory_order_relaxed);
    const double   sc_r = (sc_h + sc_m > 0) ? (100.0 * static_cast<double>(sc_h) / static_cast<double>(sc_h + sc_m)) : 0.0;
    tsink_printf(f, "sqlite_schema_fast_skip (E21b): hits=%llu misses=%llu (%.1f%% hit rate)\n", sc_h, sc_m, sc_r);
    tsink_printf(f, "find_layer_item (E23): calls=%llu items_scanned=%llu\n",
                 st.find_layer_item_calls.load(std::memory_order_relaxed),
                 st.find_layer_item_scanned.load(std::memory_order_relaxed));
    tsink_printf(f, "descendant_parent_walks (E13v2): walks=%llu\n\n",
                 st.descendant_parent_walks.load(std::memory_order_relaxed));

    tsink_printf(f, "[v2.6_freeze_elimination_engines]\n");
    const uint64_t inv_s = st.invalidate_skipped.load(std::memory_order_relaxed);
    const uint64_t inv_c = st.invalidate_called.load(std::memory_order_relaxed);
    const double   inv_r = (inv_s + inv_c > 0) ? (100.0 * static_cast<double>(inv_s) / static_cast<double>(inv_s + inv_c)) : 0.0;
    tsink_printf(f, "invalidate_coalesce (E19): skipped=%llu called=%llu (%.1f%% syscalls eliminated)\n", inv_s, inv_c, inv_r);
    const uint64_t tt_s = st.tooltip_add_suppressed.load(std::memory_order_relaxed);
    const uint64_t tt_a = st.tooltip_add_allowed.load(std::memory_order_relaxed);
    tsink_printf(f, "tooltip_storm_guard (E20): suppressed=%llu allowed=%llu\n\n", tt_s, tt_a);

    tsink_printf(f, "[v2.5_anim_preview_and_toolswitch_engines]\n");
    tsink_printf(f, "line_alpha_zero (E16): calls=%llu pixels=%llu\n",
                 st.line_alpha_zero_calls.load(std::memory_order_relaxed),
                 st.line_alpha_zero_pixels.load(std::memory_order_relaxed));
    tsink_printf(f, "screen_blit_batch (E17): batches=%llu tiles_batched=%llu bitblts=%llu vsync_flushes=%llu vsync_safe_skips=%llu\n",
                 st.screen_blit_batches.load(std::memory_order_relaxed),
                 st.screen_blit_tiles_batched.load(std::memory_order_relaxed),
                 st.screen_blit_bitblts.load(std::memory_order_relaxed),
                 st.screen_blit_vsync_flushes.load(std::memory_order_relaxed),
                 st.screen_blit_vsync_skipped_safe.load(std::memory_order_relaxed));
    tsink_printf(f, "bilinear4_helper (E10b): calls=%llu\n",
                 st.bilinear4_helper_calls.load(std::memory_order_relaxed));
    const uint64_t wa_h = st.sqlite_winaccess_hits.load(std::memory_order_relaxed);
    const uint64_t wa_m = st.sqlite_winaccess_misses.load(std::memory_order_relaxed);
    const double   wa_r = (wa_h + wa_m > 0) ? (100.0 * static_cast<double>(wa_h) / static_cast<double>(wa_h + wa_m)) : 0.0;
    tsink_printf(f, "sqlite_winaccess_neg_cache (E18): hits=%llu misses=%llu (%.1f%% hit rate)\n\n", wa_h, wa_m, wa_r);

    tsink_printf(f, "[v2.4_measured_engines]\n");
    const uint64_t cc_h = st.comp_cache_hits.load(std::memory_order_relaxed);
    const uint64_t cc_m = st.comp_cache_misses.load(std::memory_order_relaxed);
    const double   cc_r = (cc_h + cc_m > 0) ? (100.0 * static_cast<double>(cc_h) / static_cast<double>(cc_h + cc_m)) : 0.0;
    tsink_printf(f, "composite_tile_cache: hits=%llu misses=%llu uncacheable=%llu (unc_mask=0x%X unc_cb20=0x%llX drift=%llu drift_mask=0x%X) evictions=%llu entries=%llu ram_mb=%.1f (%.1f%% hit rate)\n",
                 cc_h, cc_m,
                 st.comp_cache_uncacheable.load(std::memory_order_relaxed),
                 st.comp_cache_unc_mask.load(std::memory_order_relaxed),
                 st.comp_cache_unc_cb20_rva.load(std::memory_order_relaxed),
                 st.comp_cache_key_drift.load(std::memory_order_relaxed),
                 st.comp_cache_drift_mask.load(std::memory_order_relaxed),
                 st.comp_cache_evictions.load(std::memory_order_relaxed),
                 st.comp_cache_entries.load(std::memory_order_relaxed),
                 static_cast<double>(st.comp_cache_bytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0),
                 cc_r);
    tsink_printf(f, "dyncast_fast_loops=%llu | items_scanned=%llu\n",
                 st.dyn_cast_fast_loops.load(std::memory_order_relaxed),
                 st.dyn_cast_items_scanned.load(std::memory_order_relaxed));
    tsink_printf(f, "descendant_fast_calls=%llu | nodes_visited=%llu\n",
                 st.descendant_fast_calls.load(std::memory_order_relaxed),
                 st.descendant_nodes_visited.load(std::memory_order_relaxed));
    tsink_printf(f, "parallel_for: calls=%llu items=%llu nested_inline=%llu\n",
                 st.parallel_for_calls.load(std::memory_order_relaxed),
                 st.parallel_for_items.load(std::memory_order_relaxed),
                 st.parallel_for_nested_inline.load(std::memory_order_relaxed));
    tsink_printf(f, "viewport_bilinear_4px_calls=%llu | viewport_area_box_4px_calls (E47)=%llu | tile_fill_avx2_calls (E48)=%llu | tile_slab_nt_zeros (E49)=%llu | viewport_bilinear_1px (E50)=%llu\n",
                 st.bilinear_4px_calls.load(std::memory_order_relaxed),
                 st.viewport_area_box_4px_calls.load(std::memory_order_relaxed),
                 st.tile_fill_avx2_calls.load(std::memory_order_relaxed),
                 st.tile_slab_nt_zeros.load(std::memory_order_relaxed),
                 st.viewport_bilinear_1px_calls.load(std::memory_order_relaxed));
    const uint64_t gdi_h = st.gdi_text_cache_hits.load(std::memory_order_relaxed);
    const uint64_t gdi_m = st.gdi_text_cache_misses.load(std::memory_order_relaxed);
    const double   gdi_r = (gdi_h + gdi_m > 0) ? (100.0 * static_cast<double>(gdi_h) / static_cast<double>(gdi_h + gdi_m)) : 0.0;
    const uint64_t unc_wh = st.gdi_text_last_uncacheable_wh.load(std::memory_order_relaxed);
    tsink_printf(f, "gdi_text_cache: hits=%llu misses=%llu uncacheable=%llu (%.1f%% hit rate) last_unc=%ux%u(off=%ux%u)\n",
                 gdi_h, gdi_m, st.gdi_text_uncacheable.load(std::memory_order_relaxed), gdi_r,
                 static_cast<unsigned>(unc_wh & 0xFFFFu), static_cast<unsigned>((unc_wh >> 16) & 0xFFFFu),
                 static_cast<unsigned>((unc_wh >> 32) & 0xFFFFu), static_cast<unsigned>((unc_wh >> 48) & 0xFFFFu));
    const uint64_t gm_h = st.gdi_measure_hits.load(std::memory_order_relaxed);
    const uint64_t gm_m = st.gdi_measure_misses.load(std::memory_order_relaxed);
    const double   gm_r = (gm_h + gm_m > 0) ? (100.0 * static_cast<double>(gm_h) / static_cast<double>(gm_h + gm_m)) : 0.0;
    tsink_printf(f, "gdi_measure_cache: hits=%llu misses=%llu (%.1f%% hit rate)\n", gm_h, gm_m, gm_r);
    tsink_printf(f, "show_window_guard: skipped=%llu called=%llu | cursor_class_guard: skipped=%llu called=%llu\n",
                 st.show_window_skipped.load(std::memory_order_relaxed),
                 st.show_window_called.load(std::memory_order_relaxed),
                 st.cursor_class_skipped.load(std::memory_order_relaxed),
                 st.cursor_class_called.load(std::memory_order_relaxed));
    const uint64_t wfp_h = st.win_from_pt_hits.load(std::memory_order_relaxed);
    const uint64_t wfp_m = st.win_from_pt_misses.load(std::memory_order_relaxed);
    const double   wfp_r = (wfp_h + wfp_m > 0) ? (100.0 * static_cast<double>(wfp_h) / static_cast<double>(wfp_h + wfp_m)) : 0.0;
    tsink_printf(f, "win_from_point_cache: hits=%llu misses=%llu (%.1f%% hit rate)\n\n", wfp_h, wfp_m, wfp_r);

    tsink_printf(f, "[compositor]\n");
    tsink_printf(f, "total_calls=%llu\n", st.total_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "bypass_stock_calls=%llu\n", st.bypass_stock_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_normal_calls=%llu\n", st.accel_normal_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_layer_color_calls=%llu\n", st.accel_layer_color_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_grayscale_calls=%llu\n", st.accel_grayscale_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_copy_calls=%llu\n", st.accel_copy_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_zoomout_calls=%llu\n", st.accel_zoomout_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_alpha_only_calls=%llu\n", st.accel_alpha_only_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_multiply_calls=%llu\n", st.accel_multiply_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "accel_template_calls=%llu\n", st.accel_template_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "mt_dispatches=%llu\n", st.mt_dispatches.load(std::memory_order_relaxed));
    tsink_printf(f, "fallback_calls=%llu\n", st.fallback_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "fallback_breakdown: dst_fmt_mode=%llu not_rgb=%llu color_tone=%llu bpp=%llu unaligned8=%llu mode_flags=%llu\n",
                 st.fb_dst_fmt_or_mode.load(std::memory_order_relaxed),
                 st.fb_not_rgb.load(std::memory_order_relaxed),
                 st.fb_color_or_tone.load(std::memory_order_relaxed),
                 st.fb_bpp_mismatch.load(std::memory_order_relaxed),
                 st.fb_unaligned8.load(std::memory_order_relaxed),
                 st.fb_mode_or_flags.load(std::memory_order_relaxed));
    const uint64_t nrs = st.sample_not_rgb_sig.load(std::memory_order_relaxed);
    if (nrs != 0) {
        tsink_printf(f, "sample_not_rgb: src_fmt=0x%X dst_fmt=0x%X src_bpp=%u dst_bpp=%u bmode=%u dst_mode=%u flags=0x%X\n",
                     static_cast<unsigned>(nrs & 0xFFFFu),
                     static_cast<unsigned>((nrs >> 16) & 0xFFFFu),
                     static_cast<unsigned>((nrs >> 32) & 0xFFu),
                     static_cast<unsigned>((nrs >> 40) & 0xFFu),
                     static_cast<unsigned>((nrs >> 48) & 0xFFu),
                     static_cast<unsigned>((nrs >> 56) & 0xFFu),
                     st.not_rgb_flag_mask.load(std::memory_order_relaxed));
    }
    tsink_printf(f, "\n");

    tsink_printf(f, "[sqlite_turbo]\n");
    tsink_printf(f, "dbs_tuned=%llu\n", st.sqlite_dbs_tuned.load(std::memory_order_relaxed));
    tsink_printf(f, "tool_sync_normal=%llu\n", st.sqlite_tool_sync_normal.load(std::memory_order_relaxed));
    tsink_printf(f, "tool_wal_set=%llu\n", st.sqlite_tool_wal_set.load(std::memory_order_relaxed));
    tsink_printf(f, "clip_chunk_exclusive=%llu\n", st.sqlite_clip_chunk_excl.load(std::memory_order_relaxed));
    tsink_printf(f, "ro_clip_exclusive=%llu\n", st.sqlite_ro_clip_excl.load(std::memory_order_relaxed));
    if (st.sqlite_last_untuned_db[0]) {
        tsink_printf(f, "last_untuned_db=%s\n", st.sqlite_last_untuned_db);
    }
    tsink_printf(f, "\n");

    tsink_printf(f, "[swap_lz4]\n");
    tsink_printf(f, "compress_calls=%llu\n", st.swap_lz4_compress_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "decompress_calls=%llu\n", st.swap_lz4_decompress_calls.load(std::memory_order_relaxed));
    tsink_printf(f, "zlib_passthrough=%llu\n\n", st.swap_zlib_decompress_passthrough.load(std::memory_order_relaxed));

    tsink_printf(f, "[timeline_playback]\n");
    tsink_printf(f, "starts=%llu\n", st.playback_starts.load(std::memory_order_relaxed));
    tsink_printf(f, "stops=%llu\n", st.playback_stops.load(std::memory_order_relaxed));
    tsink_printf(f, "active_1ms_boost=%lld\n\n", st.playback_active_timers.load(std::memory_order_relaxed));

    tsink_printf(f, "mode,calls,pixels,total_ms\n");
    for (int i = 0; i < 40; ++i) {
        const uint64_t c = st.mode_calls[i].load(std::memory_order_relaxed);
        if (c == 0) continue;
        const uint64_t px = st.mode_pixels[i].load(std::memory_order_relaxed);
        const uint64_t tk = st.mode_qpc_ticks[i].load(std::memory_order_relaxed);
        tsink_printf(f, "%d,%llu,%llu,%.3f\n", i, c, px, static_cast<double>(tk) * ms_per_tick);
    }
}

inline void write_stats_snapshot(const wchar_t* log_path, const TurboStats& st, const char* version_str = "3.5.17") {
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, log_path, L"w") != 0 || !fp) return;
    TextSink f = make_file_sink(fp);
    emit_stats_snapshot(f, st, version_str);
    std::fclose(fp);
}

} // namespace csp_turbo
